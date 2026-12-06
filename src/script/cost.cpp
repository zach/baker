// cost_bound: the most steps a function or a command can spend, read from what check reads
// (the Context's registrations, then the trees' definitions over them), evaluating nothing.
// It charges what Context::Impl::call_body charges, where it charges it: a call its
// function's cost, a message one, and nothing for a literal, a variable or a property.

#include "common/containers.hpp"
#include "internal.hpp"

namespace baker {
namespace {

constexpr uint64_t kTooMany = uint64_t{1} << 63;  // a bound past it reads as unbounded

// A body to bound: the definition array, its first body node, and its name for the reasons.
struct Body {
    const Array* definition = nullptr;
    size_t first = 0;
    Str name;
};

struct Bounder {
    explicit Bounder(Context::Impl& i) : impl(i) {}
    Context::Impl& impl;
    // The trees' definitions, which stand over the Context's: {func} and {override} by name;
    // {class} and {extend} handlers by class, each (name, the handler's array).
    HashMap<Symbol, const Array*> funcs;
    Vec<Symbol> func_order;  // each name once, in the order first written
    struct TreeHandler {
        Symbol cls;
        Symbol name;
        const Array* form;
    };
    Vec<TreeHandler> handlers;  // in the order written, so the first reason is the same everywhere
    HashMap<Symbol, Symbol> objects;  // {new Class name}
    // Bodies being bounded (the path, for recursion) and bounded already.
    Vec<const Array*> path;
    Vec<Str> path_names;
    HashMap<const Array*, uint64_t> done;
    bool unbounded = false;
    Error why;

    // --- The trees' definitions, as check's collect reads them. ---

    void collect(const Array& a, bool is_command) {
        if (a.height() > 1)
            for (const Node& n : a.nodes())
                if (const Array* c = n.array()) collect(*c, n.type() == Type::Command);
        if (!is_command || a.size() < 2 || !a[1].try_sym()) return;
        const Symbol name = *a[1].try_sym();
        if (a[0].is("class") || a[0].is("extend")) {
            for (size_t i = 2; i < a.size(); ++i) {
                const Array* h = a[i].try_array();
                if (!h || h->size() < 2 || !(*h)[0].try_sym() || h->tag().is_meta()) continue;
                handlers.push_back({name, h->tag(), h});
            }
        } else if (a[0].is("new") && a.size() >= 3 && a[2].try_sym()) {
            objects[*a[2].try_sym()] = name;
        } else if ((a[0].is("func") || a[0].is("override")) && a.size() >= 3 && a[2].try_array()) {
            if (funcs.find(name) == funcs.end()) func_order.push_back(name);
            funcs[name] = &a;
        }
    }

    // --- Results. ---

    // The first reason it is unbounded, located at `at`; later ones are not looked for.
    uint64_t fail(const Array& at, ErrorCode code, const Str& message) {
        if (!unbounded) {
            unbounded = true;
            why = make_error(code, message, at.file(), at.line());
        }
        return 0;
    }
    uint64_t add(uint64_t a, uint64_t b, const Array& at) {
        if (unbounded) return 0;
        if (a >= kTooMany - b) return fail(at, ErrorCode::Limit, "the bound passes 2^63 steps");
        return a + b;
    }

    // --- Bodies. ---

    // A {func}'s body from the trees: after the name, the parameters and the leading
    // (@status ...) and (@doc ...) forms, as define() reads it.
    static Body tree_function(Symbol name, const Array& form) {
        size_t i = 3;
        while (i < form.size()) {
            const Array* m = form[i].try_array();
            if (!m || m->empty() || !m->tag().is_meta()) break;
            ++i;
        }
        return {&form, i, quoted(name)};
    }

    uint64_t body(const Body& b, const Array& at) {
        if (unbounded) return 0;
        if (auto it = done.find(b.definition); it != done.end()) return it->second;
        for (size_t i = 0; i < path.size(); ++i) {
            if (path[i] != b.definition) continue;
            Str message = b.name + " calls itself";
            if (i + 1 < path.size()) {
                message += ", through";
                for (size_t k = i + 1; k < path.size(); ++k)
                    message += (k > i + 1 ? ", " : " ") + path_names[k];
            }
            return fail(at, ErrorCode::Limit, message);
        }
        path.push_back(b.definition);
        path_names.push_back(b.name);
        uint64_t total = 0;
        for (size_t i = b.first; i < b.definition->size() && !unbounded; ++i)
            total = add(total, node((*b.definition)[i]), *b.definition);
        path.pop_back();
        path_names.pop_back();
        if (!unbounded) done[b.definition] = total;
        return total;
    }

    // --- Nodes. ---

    uint64_t node(const Node& n) {
        if (unbounded || n.type() != Type::Command) return 0;  // a literal, $var, [property]
        return command(*n.array());
    }

    uint64_t args(const Array& a, size_t first) {
        uint64_t total = 0;
        for (size_t i = first; i < a.size() && !unbounded; ++i) total = add(total, node(a[i]), a);
        return total;
    }

    uint64_t command(const Array& a) {
        if (a.empty()) return 0;  // fails before it charges
        const Node& head = a[0];
        if (const auto name = head.try_sym()) {
            if (auto it = funcs.find(*name); it != funcs.end())
                return add(add(1, args(a, 1), a), body(tree_function(*name, *it->second), a), a);
            const Function* f = impl.find(*name);
            if (f && !f->overloads.empty()) return function(*f, a);
            if (const Context::Impl::Slot* s = impl.slot(impl.named(*name)))
                return message(a, s->script ? s->script->name : s->object->type().symbol,
                               s->script ? nullptr : &s->object->type(), 0);
            if (const Symbol type = impl.declared_object(*name); !type.empty())
                return message(a, type, impl.type_named(type), 0);
            if (auto it = objects.find(*name); it != objects.end())
                return message(a, it->second, impl.type_named(it->second), 0);
            return fail(a, ErrorCode::NotFound, quoted(*name) + " is not defined");
        }
        if (head.type() == Type::Object) {
            const Context::Impl::Slot* s = impl.slot(head.object_handle());
            if (!s) return 1;  // a removed object: the call fails once charged
            return message(a, s->script ? s->script->name : s->object->type().symbol,
                           s->script ? nullptr : &s->object->type(), 0);
        }
        if (head.type() == Type::Command || head.type() == Type::Var)
            return message(a, {}, nullptr, node(head));  // an object computed at run time
        return 0;  // no call has such a head: it fails before it charges
    }

    // Whether a native reads an argument other than through its declared parameters, once
    // each: a raw one, or a rest it reads through Args. A declared function's rest is
    // evaluated once before its body, as a native's evaluated parameters are.
    static bool takes_raw(const Vec<detail::Overload>& overloads) {
        for (const detail::Overload& o : overloads)
            for (const detail::ParamInfo& p : o.params)
                if (p.raw || (p.kind == detail::ParamKind::Rest && !detail::is_declared(o)))
                    return true;
        return false;
    }

    uint64_t function(const Function& f, const Array& a) {
        if (f.tier == Tier::Script && f.overload_count == 1) {
            const auto* sb = static_cast<const ScriptBody*>(f.overloads[0].callable.get());
            return add(add(1, args(a, 1), a),
                       body({sb->definition.get(), sb->body, quoted(f.name)}, a), a);
        }
        if (f.cost_kind == CostKind::Unbounded)
            return fail(a, ErrorCode::Limit,
                        quoted(f.name) + " declares no bound (FuncRef::cost_unbounded)");
        const uint64_t cost = f.cost;
        // Baker's own special forms, by what they evaluate.
        if (f.tier == Tier::Native) {
            if (f.name == Symbol("if")) {  // the condition and the larger branch
                const uint64_t c = a.size() > 1 ? node(a[1]) : 0;
                const uint64_t t = a.size() > 2 ? node(a[2]) : 0;
                const uint64_t e = a.size() > 3 ? node(a[3]) : 0;
                return add(add(cost, c, a), t > e ? t : e, a);
            }
            for (const char* defines : {"func", "override", "class", "extend"})
                if (f.name == Symbol(defines)) return cost;  // a body is not run
            if (f.name == Symbol("do")) {                    // the bindings' values, then the body
                uint64_t total = cost;
                size_t first = 1;
                if (const Array* b = a.size() > 1 ? a[1].try_array() : nullptr;
                    b && a[1].type() == Type::Array) {
                    first = 2;
                    for (const Node& binding : b->nodes())
                        if (const Array* pair = binding.try_array(); pair && pair->size() == 2)
                            total = add(total, node((*pair)[1]), a);
                }
                return add(total, args(a, first), a);
            }
            if (f.name == Symbol("new")) {  // each (param value)'s value
                uint64_t total = cost;
                for (size_t i = 2; i < a.size(); ++i)
                    if (const Array* p = a[i].try_array(); p && p->size() == 2)
                        total = add(total, node((*p)[1]), a);
                return total;
            }
        }
        if (takes_raw(f.overloads) && !f.evaluates_once && f.cost_kind != CostKind::Declared)
            return fail(a, ErrorCode::Limit,
                        quoted(f.name) +
                            " takes its arguments unevaluated and declares no bound "
                            "(FuncRef::evaluates_once, FuncRef::cost)");
        return add(cost, args(a, 1), a);
    }

    // --- Messages. ---

    // Whether `m`, of type `t`, makes a task: a Scheduler's delay_task, interp_task or
    // thread_task, whose body runs in later ticks, each on its own count.
    bool makes_task(const detail::TypeRecord& t, const detail::MethodEntry& m) const {
        if (!impl.scheduler || !t.is(&impl.scheduler->type())) return false;
        for (const char* task : {"delay_task", "interp_task", "thread_task"})
            if (m.name == Symbol(task)) return true;
        return false;
    }

    // What a native method of type `t` reached by `a` spends after the message's step. One
    // that makes a task spends its evaluated arguments (a delay, a range), not its body.
    uint64_t method(const detail::TypeRecord& t, const detail::MethodEntry& m, const Array& a) {
        if (makes_task(t, m)) {
            uint64_t total = 0;
            const detail::Overload& o = m.overloads[0];
            for (size_t i = 2; i < a.size() && i - 2 < o.params.size(); ++i) {
                const detail::ParamInfo& p = o.params[i - 2];
                if (p.kind == detail::ParamKind::Rest) break;   // the body
                if (!p.raw) total = add(total, node(a[i]), a);  // a raw one names a $variable
            }
            return total;
        }
        if (takes_raw(m.overloads))
            return fail(a, ErrorCode::Limit,
                        quoted(m.name) + " takes its arguments unevaluated and declares no bound");
        return args(a, 2);
    }

    static Str qualified(Symbol cls, Symbol name) {
        return "'" + Str(cls.str()) + "." + Str(name.str()) + "'";
    }
    uint64_t handler(Symbol cls, Symbol name, const Array& h, const Array& a) {
        return add(args(a, 2), body({&h, 2, qualified(cls, name)}, a), a);
    }
    uint64_t handler(Symbol cls, const ScriptClass::Handler& h, const Array& a) {
        return add(args(a, 2),
                   body({h.body.definition.get(), h.body.body, qualified(cls, h.name)}, a), a);
    }

    // The larger of `best` and every handler of `name` class `cls` has, in the trees and in
    // the Context; whether there was one.
    bool class_handlers(Symbol cls, Symbol name, const Array& a, uint64_t& best) {
        bool found = false;
        auto take = [&](uint64_t v) {
            found = true;
            if (v > best) best = v;
        };
        for (const TreeHandler& h : handlers)
            if (h.cls == cls && h.name == name) take(handler(cls, name, *h.form, a));
        if (const ScriptClass* c = impl.script_class(cls))
            if (const ScriptClass::Handler* h = c->handler(name)) take(handler(cls, *h, a));
        return found;
    }

    // {object name args...}: one step, then the largest of what it can reach. With the class
    // known (`cls`, and `type` for a bound one): its handler, its bases', and its native
    // method; computed at run time (`cls` empty): every handler and method of that name.
    // `head`: what evaluating a computed head spent.
    uint64_t message(const Array& a, Symbol cls, const detail::TypeRecord* type, uint64_t head) {
        const auto name = a.size() > 1 ? a[1].try_sym() : std::nullopt;
        uint64_t best = 0;
        bool found = false;
        if (name) {
            for (const char* every : {"get", "set", "type", "name"})
                if (*name == Symbol(every)) {
                    best = args(a, 2);
                    found = true;
                }
            if (!cls.empty()) {
                found = class_handlers(cls, *name, a, best) || found;
                if (type) {
                    for (const detail::TypeRecord* b : type->bases)
                        found = class_handlers(b->symbol, *name, a, best) || found;
                    if (const detail::MethodEntry* m = type->method(*name)) {
                        const uint64_t v = method(*type, *m, a);
                        found = true;
                        if (v > best) best = v;
                    }
                }
            } else {
                for (const TreeHandler& h : handlers)
                    if (h.name == *name) {
                        const uint64_t v = handler(h.cls, h.name, *h.form, a);
                        found = true;
                        if (v > best) best = v;
                    }
                for (const auto& c : impl.classes)
                    if (const ScriptClass::Handler* h = c->handler(*name)) {
                        const uint64_t v = handler(c->name, *h, a);
                        found = true;
                        if (v > best) best = v;
                    }
                for (const detail::TypeRecord* t : impl.types)
                    if (const detail::MethodEntry* m = t->method(*name)) {
                        const uint64_t v = method(*t, *m, a);
                        found = true;
                        if (v > best) best = v;
                    }
            }
        }
        (void)found;  // nothing to reach: the message fails once charged
        return add(add(head, 1, a), best, a);
    }
};

CostBound result(Bounder& b, uint64_t steps) {
    CostBound r;
    r.bounded = !b.unbounded;
    r.steps = b.unbounded ? 0 : steps;
    if (b.unbounded) r.why = std::move(b.why);
    return r;
}

void prepare(Bounder& b, const CheckOptions& options, std::span<const Array* const> trees) {
    for (const Array* t : trees)
        if (t) b.collect(*t, false);
    if (options.packs)
        for (const ShapeDecl& d : options.packs->shapes()) b.collect(*d.form, false);
}

}  // namespace

void collect_costs(Context::Impl& impl, std::span<const Array* const> trees,
                   const CheckOptions& options, Vec<CheckReport::Cost>& out) {
    Bounder b(impl);
    prepare(b, options, trees);
    // One walker for every function, so each body is bounded once: what it remembers is
    // only ever a finite bound.
    for (const Symbol name : b.func_order) {
        const Array& form = *b.funcs.find(name)->second;
        b.unbounded = false;
        b.why = Error();
        Node head(name);
        const Ref<Array> call = Array::make_copy(std::span<const Node>(&head, 1));
        const uint64_t steps = b.command(*call);
        out.push_back({name, form.file(), form.line(), result(b, steps)});
    }
}

CostBound cost_bound(const Context& ctx, Symbol function, const CheckOptions& options,
                     std::span<const Array* const> trees) {
    Bounder b{ctx.impl()};
    prepare(b, options, trees);
    // As a call with no arguments: {function}.
    Node head(function);
    const Ref<Array> command = Array::make_copy(std::span<const Node>(&head, 1));
    const uint64_t steps = b.command(*command);
    if (!b.unbounded && b.funcs.find(function) == b.funcs.end()) {
        const Function* f = ctx.impl().find(function);
        if (!f || f->overloads.empty())
            return result(
                b, b.fail(*command, ErrorCode::NotFound, quoted(function) + " is not a function"));
    }
    return result(b, steps);
}

CostBound cost_bound(const Context& ctx, const Node& command, const CheckOptions& options,
                     std::span<const Array* const> trees) {
    Bounder b{ctx.impl()};
    prepare(b, options, trees);
    const uint64_t steps = b.node(command);
    return result(b, steps);
}

}  // namespace baker
