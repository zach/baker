// Load-time checking: it reads a Context's registrations and evaluates nothing. The
// generated reference, which reads them too, is baker::tools' (src/tools/reference.cpp).

#include <baker/config.hpp>
#include <baker/write.hpp>

#include "common/containers.hpp"
#include "data/config_impl.hpp"
#include "internal.hpp"
#include "tools/access.hpp"

#include <algorithm>
#include <cstdio>

namespace baker {
namespace {

bool evaluable(const Node& n) noexcept {
    return n.type() == Type::Command || n.type() == Type::Var || n.type() == Type::Property;
}

struct Checker {
    // A function defined by {func} or {override} in the checked tree.
    struct Defined {
        uint32_t arity = 0;
        bool stub = false;
        Symbol file;
    };

    // What check() accumulates, as growable lists; it becomes the CheckReport at the end.
    struct DemandBuild {
        Symbol name;
        bool stub;
        Vec<CheckReport::Site> sites;
        Symbol on;
    };
    struct SendBuild {
        Symbol name;
        Vec<CheckReport::SendSite> sites;
    };
    struct Build {
        Vec<Error> errors;
        Vec<DemandBuild> demand;
        Vec<Error> warnings;
        Vec<SendBuild> sends;
    };

    Context::Impl& impl;
    Build& report;
    const LoadSession* packs;
    HashMap<Symbol, Defined> defined;
    // A {class} or {extend} in the trees: its handlers, and its (@handles ...) names.
    struct ClassInfo {
        Vec<Symbol> handlers;
        Vec<Symbol> handles;
        bool declares = false;
    };
    // A handler written in the trees, for the first (@handles ...) finding, or a name a
    // (@handles ...) form lists, for the second: in written order.
    struct HandlerSite {
        Symbol cls;
        Symbol name;
        const Array* at;
    };
    HashMap<Symbol, ClassInfo> classes;
    Vec<HandlerSite> handler_sites;
    Vec<HandlerSite> declared_sites;
    HashMap<Symbol, size_t> send_index;
    HashMap<Symbol, Symbol> objects;  // {new Class name} in the tree
    HashMap<Str, size_t> demand_index;
    Vec<std::pair<Symbol, Symbol>> warned;  // (pack, function)

    static Str key(Symbol name, Symbol on) { return Str(on.str()) + "." + Str(name.str()); }

    void demand(Symbol name, bool stub, const Array& at, Symbol on = {}) {
        auto [it, inserted] = demand_index.try_emplace(key(name, on), report.demand.size());
        if (inserted) report.demand.push_back({name, stub, {}, on});
        report.demand[it->second].sites.push_back({at.file(), at.line()});
    }

    void error(const Array& at, std::string_view message) {
        report.errors.push_back(make_error(ErrorCode::Type, message, at.file(), at.line()));
    }

    void collect(const Array& a, bool is_command) {
        if (a.height() > 1)
            for (const Node& n : a.nodes())
                if (const Array* c = n.array()) collect(*c, n.type() == Type::Command);
        if (!is_command || a.size() < 2) return;
        if ((a[0].is("class") || a[0].is("extend")) && a[1].try_sym()) {
            const Symbol cls = *a[1].try_sym();
            ClassInfo& info = classes[cls];
            for (size_t i = 2; i < a.size(); ++i) {
                const Array* h = a[i].try_array();
                if (!h || h->empty() || !(*h)[0].try_sym()) continue;
                if (h->tag().is_meta()) {  // metadata, as read_handlers reads it
                    if (h->tag() != Symbol("@handles")) continue;
                    info.declares = true;
                    for (size_t k = 1; k < h->size(); ++k)
                        if (const auto n = (*h)[k].try_sym()) {
                            info.handles.push_back(*n);
                            declared_sites.push_back({cls, *n, h});
                        }
                    continue;
                }
                info.handlers.push_back(h->tag());
                handler_sites.push_back({cls, h->tag(), h});
            }
            return;
        }
        if (a[0].is("new") && a.size() >= 3 && a[1].try_sym() && a[2].try_sym()) {
            objects[*a[2].try_sym()] = *a[1].try_sym();
            return;
        }
        if (a.size() < 3 || (!a[0].is("func") && !a[0].is("override"))) return;
        const auto name = a[1].try_sym();
        const Array* params = a[2].try_array();
        if (!name || !params) return;
        bool stub = false;
        for (size_t i = 3; i < a.size(); ++i) {
            const Array* m = a[i].try_array();
            if (!m || m->size() < 2 || !m->tag().is_meta()) break;  // as define() reads it
            if ((*m)[0].is("@status")) stub = (*m)[1].is("stub");
        }
        defined[*name] = {params->size(), stub, a.file()};
    }

    // A literal argument against the value types of a parameter of a type only described,
    // as Values::read reads a compound value: an array as its contents, else the one value.
    static bool reads_values(const detail::ParamInfo& p, const Node& n) {
        const Array* a = n.try_array();
        // A list's elements, unless one is evaluated: that is left to the call.
        if (!p.element().type.empty())
            return a && (std::any_of(a->begin(), a->end(), evaluable) ||
                         detail::reads_list(p.element(), Values(a->nodes(), a)));
        return detail::reads_as(
            p.values(), p.count(),
            a ? Values(a->nodes(), a) : Values(std::span<const Node>(&n, 1), nullptr));
    }

    // Whether `o` accepts every literal argument of `command`, from index `first`.
    static bool fits(const detail::Overload& o, const Array& command, size_t first) {
        const size_t n = command.size() - first;
        for (size_t i = 0; i < n && i < o.params.size(); ++i) {
            const detail::ParamInfo& p = o.params[i];
            if (p.kind == detail::ParamKind::Rest) {
                // A typed rest (`number...`) holds every remaining literal to its type.
                for (size_t k = i; p.match && k < n; ++k)
                    if (!evaluable(command[k + first]) && !p.match(command[k + first], true))
                        return false;
                return true;
            }
            if (evaluable(command[i + first])) continue;
            const Node& arg = command[i + first];
            if (p.match
                    ? !p.match(arg, true)
                    : (!p.values().empty() || !p.element().values.empty()) && !reads_values(p, arg))
                return false;
            // A literal list's elements, when none is evaluated: a native's too.
            if (p.match && !p.element().values.empty())
                if (const Array* a = arg.try_array();
                    a && std::none_of(a->begin(), a->end(), evaluable) &&
                    !detail::reads_list(p.element(), Values(a->nodes(), a)))
                    return false;
        }
        return true;
    }

    // Arity and literal types against an overload set.
    void overloads(Symbol name, const Vec<detail::Overload>& set, const Array& command,
                   size_t first) {
        const uint32_t n = command.size() - static_cast<uint32_t>(first);
        const detail::Overload* arity_ok = nullptr;
        for (const detail::Overload& o : set) {
            if (n < o.min_args || n > o.max_args) continue;
            if (fits(o, command, first)) return;
            arity_ok = &o;
        }
        if (!arity_ok) {
            if (set.size() == 1)
                error(command, arity_message(name, set[0].min_args, set[0].max_args, n));
            else
                error(command, "no overload of " + quoted(name) + " takes " + arity_text(n, n));
            return;
        }
        Str given;
        for (size_t i = first; i < command.size(); ++i) {
            if (i > first) given += ' ';
            given += evaluable(command[i]) ? "?" : type_name(command[i].type());
        }
        Str have;
        for (const detail::Overload& o : set)
            if (n >= o.min_args && n <= o.max_args) have += " " + signature_text(o);
        error(command, quoted(name) + " is given (" + given + "); it takes" + have);
    }

    // {object method ...} where the object's class is known: a named object, or one the
    // tree creates with {new Class name}.
    void send(const Array& command, Symbol cls, const detail::TypeRecord* type) {
        const auto method = command.size() > 1 ? command[1].try_sym() : std::nullopt;
        if (!method) return;
        for (const char* m : {"get", "set", "type", "name"})
            if (*method == Symbol(m)) return;
        auto handles = [&](Symbol c) {
            if (auto it = classes.find(c); it != classes.end())
                for (Symbol h : it->second.handlers)
                    if (h == *method) return true;
            const ScriptClass* sc = impl.script_class(c);
            return sc && sc->handler(*method);
        };
        if (handles(cls)) return;
        if (type) {
            for (const detail::TypeRecord* b : type->bases)
                if (handles(b->symbol)) return;
            if (const detail::MethodEntry* m = type->method(*method)) {
                if (m->status == Status::Stub) demand(*method, true, command, cls);
                overloads(*method, m->overloads, command, 2);
                return;
            }
        }
        demand(*method, false, command, cls);
    }

    // The one-way rule: softer may call harder, never the reverse.
    void one_way(const Array& command, Symbol name, Symbol defined_in) {
        const Pack* mine = packs->pack_of(command.file());
        const Pack* theirs = mine ? packs->pack_of(defined_in) : nullptr;
        if (!theirs || theirs->rank <= mine->rank) return;
        const std::pair<Symbol, Symbol> key{mine->name, name};
        if (std::find(warned.begin(), warned.end(), key) != warned.end()) return;
        warned.push_back(key);
        report.warnings.push_back(
            make_error(ErrorCode::Refused,
                       "pack " + quoted(mine->name) + " (level " + Str(mine->level.str()) +
                           ") calls " + quoted(name) + " from the softer pack " +
                           quoted(theirs->name) + " (level " + Str(theirs->level.str()) + ")",
                       command.file(), command.line()));
    }

    // {object name ...}: `name` is sent, from `by`.
    void sent(const Array& command, Symbol by) {
        const auto name = command.size() > 1 ? command[1].try_sym() : std::nullopt;
        if (!name) return;
        auto [it, inserted] = send_index.try_emplace(*name, report.sends.size());
        if (inserted) report.sends.push_back({*name, {}});
        report.sends[it->second].sites.push_back({command.file(), command.line(), by});
    }

    void call(const Array& command, Symbol by) {
        const auto name = command[0].try_sym();
        const Type t = command[0].type();
        if (!name && t != Type::Command && t != Type::Var && t != Type::Object) {
            // A head no call can have, as evaluation finds; in malformed infix, `{0.3 $v <= 1}`.
            const bool op = std::any_of(command.begin(), command.end(), detail::quoted_in_command);
            error(command, "a command starts with a function or an object, not a " +
                               Str(type_name(t)) +
                               (op ? ": infix needs an operator between every two operands" : ""));
        }
        if (!name) {  // an object computed at run time: still a send of its second element
            if (t == Type::Command || t == Type::Var || t == Type::Object) sent(command, by);
            return;
        }
        const uint32_t n = command.size() - 1;
        const Function* f = impl.find(*name);
        if (packs) {
            if (auto it = defined.find(*name); it != defined.end())
                one_way(command, *name, it->second.file);
            else if (f && f->tier == Tier::Script)
                one_way(command, *name, f->file);
        }
        if (f && !f->overloads.empty()) {
            if (f->status == Status::Stub) demand(*name, true, command);
            overloads(*name, f->overloads, command, 1);
            return;
        }
        if (const Context::Impl::Slot* s = impl.slot(impl.named(*name))) {
            sent(command, by);
            send(command, Symbol(impl.class_name(*s)), s->script ? nullptr : &s->object->type());
            return;
        }
        if (const Symbol type = impl.declared_object(*name); !type.empty()) {
            sent(command, by);
            send(command, type, impl.type_named(type));
            return;
        }
        if (auto it = objects.find(*name); it != objects.end()) {
            sent(command, by);
            send(command, it->second, impl.type_named(it->second));
            return;
        }
        if (auto it = defined.find(*name); it != defined.end()) {
            if (it->second.stub) demand(*name, true, command);
            if (n != it->second.arity)
                error(command, arity_message(*name, it->second.arity, it->second.arity, n));
            return;
        }
        demand(*name, false, command);
    }

    // Whether class `c`'s (@handles ...) forms in the trees list `name`.
    bool tree_lists(Symbol c, Symbol name) const {
        const auto it = classes.find(c);
        return it != classes.end() &&
               std::find(it->second.handles.begin(), it->second.handles.end(), name) !=
                   it->second.handles.end();
    }

    // The first (@handles ...) finding: a handler in the trees that its class, which
    // declares, does not list, nor a base of it: in the trees, or as the Context has it
    // (Impl::lists, with typed handlers). A class that declares nothing gets none.
    void undeclared_handlers() {
        for (const HandlerSite& h : handler_sites) {
            const auto it = classes.find(h.cls);
            const ScriptClass* sc = impl.script_class(h.cls);
            if (!(it != classes.end() && it->second.declares) && !(sc && sc->declares)) continue;
            if (tree_lists(h.cls, h.name) || impl.lists(h.cls, h.name)) continue;
            const detail::TypeRecord* t = impl.type_named(h.cls);
            if (t && std::any_of(t->bases.begin(), t->bases.end(),
                                 [&](const auto* b) { return tree_lists(b->symbol, h.name); }))
                continue;
            report.warnings.push_back(make_error(ErrorCode::NotFound,
                                                 Str(h.cls.str()) + " handles " + quoted(h.name) +
                                                     ", which its (@handles ...) does not list",
                                                 h.at->file(), h.at->line()));
        }
    }

    // The second (@handles ...) finding: a name a class in the trees declares that
    // nothing sends: no command in the trees (this call's, or a call before into the same
    // report), and nothing in the message registry: no C++ message type of that name
    // (add_message, a typed handler), no type's Binder::sends, no Context::sends. Once for
    // each class and name, at its first (@handles ...).
    void unsent_declarations() {
        if (declared_sites.empty()) return;
        HashMap<Symbol, bool> cpp;
        for (const MessageInfo& m : impl.message_list()) cpp[m.name] = true;
        Vec<std::pair<Symbol, Symbol>> told;
        for (const HandlerSite& d : declared_sites) {
            if (send_index.find(d.name) != send_index.end() || cpp.find(d.name) != cpp.end())
                continue;
            const std::pair<Symbol, Symbol> key{d.cls, d.name};
            if (std::find(told.begin(), told.end(), key) != told.end()) continue;
            told.push_back(key);
            report.warnings.push_back(make_error(
                ErrorCode::NotFound,
                Str(d.cls.str()) + " declares it handles " + quoted(d.name) +
                    ", which nothing sends: no script sends it, no C++ message type is named "
                    "so, and no type declares it sends it",
                d.at->file(), d.at->line()));
        }
    }

    // `by`: the class whose handler, or the function whose body, holds the command.
    void walk(const Array& a, bool is_command, Symbol by) {
        if (is_command && !a.empty()) call(a, by);
        if (a.height() <= 1) return;
        Symbol inner = by;
        if (is_command && a.size() >= 2 && a[1].try_sym() &&
            (a[0].is("class") || a[0].is("extend") || a[0].is("func") || a[0].is("override")))
            inner = *a[1].try_sym();
        for (const Node& n : a.nodes())
            if (const Array* c = n.array()) walk(*c, n.type() == Type::Command, inner);
    }
};

}  // namespace

void check(std::span<const Array* const> trees, const Context& ctx, CheckReport& report,
           const CheckOptions& options) {
    // The report accumulates: start from what it holds.
    Checker::Build b;
    b.errors.assign(report.errors.begin(), report.errors.end());
    b.warnings.assign(report.warnings.begin(), report.warnings.end());
    for (const CheckReport::Demand& d : report.demand)
        b.demand.push_back({d.name, d.stub, {d.sites.begin(), d.sites.end()}, d.on});
    for (const CheckReport::Send& sd : report.sends)
        b.sends.push_back({sd.name, {sd.sites.begin(), sd.sites.end()}});
    Checker c{ctx.impl(), b, options.packs, {}, {}, {}, {}, {}, {}, {}, {}};
    for (size_t i = 0; i < b.demand.size(); ++i)
        c.demand_index[Checker::key(b.demand[i].name, b.demand[i].on)] = i;
    for (size_t i = 0; i < b.sends.size(); ++i) c.send_index[b.sends[i].name] = i;
    // Every tree's definitions first, so a call in one file to a function another defines
    // counts as defined. The session's #shape forms are read too: a rule's calls are demand.
    Vec<const Array*> all(trees.data(), trees.data() + trees.size());
    if (options.packs)
        for (const ShapeDecl& d : options.packs->shapes()) all.push_back(d.form.get());
    for (const Array* tree : all)
        if (tree) c.collect(*tree, false);
    for (const Array* tree : all)
        if (tree) c.walk(*tree, false, {});
    c.undeclared_handlers();
    c.unsent_declarations();
    Vec<CheckReport::Demand> demand;
    for (const Checker::DemandBuild& d : b.demand)
        demand.push_back({d.name, d.stub, List<CheckReport::Site>(d.sites), d.on});
    report.unresolved_fails = report.unresolved_fails || options.unresolved_fails;
    report.errors = List<Error>(b.errors);
    report.warnings = List<Error>(b.warnings);
    report.demand = List<CheckReport::Demand>(demand);
    Vec<CheckReport::Send> sends;
    for (const Checker::SendBuild& sd : b.sends)
        sends.push_back({sd.name, List<CheckReport::SendSite>(sd.sites)});
    report.sends = List<CheckReport::Send>(sends);
    // Each script function's bound, after the ones an earlier call found.
    if (options.costs) {
        Vec<CheckReport::Cost> costs(report.costs.begin(), report.costs.end());
        collect_costs(ctx.impl(), trees, options, costs);
        report.costs = List<CheckReport::Cost>(costs);
    }

    // Repetition, across this call's trees.
    const List<Repeat> found = find_repeats(trees, options.repeats);
    if (!found.empty()) {
        Vec<Repeat> repeats(report.repeats.begin(), report.repeats.end());
        repeats.insert(repeats.end(), found.begin(), found.end());
        report.repeats = List<Repeat>(std::span<const Repeat>(repeats.data(), repeats.size()));
    }
    // Packs one person keeps: the single-gardener finding, once a pack.
    if (options.packs) {
        Vec<Error> findings(report.findings.begin(), report.findings.end());
        for (const Pack& p : options.packs->packs()) {
            if (p.owners.size() != 1) continue;  // none declared, or enough
            if (std::any_of(findings.begin(), findings.end(),
                            [&](const Error& f) { return f.file() == p.file; }))
                continue;
            findings.push_back(make_error(ErrorCode::Refused,
                                          "pack " + quoted(p.name) + " has one owner, " +
                                              Str(p.owners[0].str()) + ": no one else keeps it",
                                          p.file));
        }
        report.findings = List<Error>(findings);
    }
}

void check(const Array& tree, const Context& ctx, CheckReport& report,
           const CheckOptions& options) {
    const Array* trees[1] = {&tree};
    check(std::span<const Array* const>(trees, 1), ctx, report, options);
}

CheckReport check(const Array& tree, const Context& ctx, const CheckOptions& options) {
    CheckReport report;
    check(tree, ctx, report, options);
    return report;
}

void check(const Config& cfg, const Context& ctx, CheckReport& report, const CheckOptions& options,
           std::span<const Array* const> extra) {
    // The #autorun commands, as one tree: each keeps its own file and line.
    const List<Node> commands = cfg.autorun();
    const Ref<Array> autorun = Array::make_copy(commands.items());
    Vec<const Array*> trees;
    trees.push_back(cfg.root().get());
    trees.push_back(autorun.get());
    for (const Array* t : extra) trees.push_back(t);
    CheckOptions o = options;
    if (!o.packs) o.packs = &cfg.read_session();
    check(std::span<const Array* const>(trees.data(), trees.size()), ctx, report, o);
    // Each enabled layer over the ones below it: a list of same-tagged records it folds into
    // one. A merge a layer, as the Config's root is built; for the tools, not a
    // shipped game.
    if constexpr (!kShipping) {
        Vec<Error> folds(report.warnings.begin(), report.warnings.end());
        const size_t before = folds.size();
        // Each under the merge rules in force below it, as the root is.
        const auto& impl = detail::ToolsAccess::impl(cfg);
        detail::MergeScratch scratch;
        Ref<Array> stack = Array::make(0);
        for (size_t i = 0; i < impl.layers.size(); ++i) {
            const auto& l = impl.layers[i];
            if (!l.options.enabled || !l.root) continue;
            config_internal::fold_warnings(*stack, *l.root, impl.rules_below(i), folds);
            stack = detail::merge_layer(*stack, *l.root, impl.rules_below(i), scratch);
        }
        if (folds.size() != before) report.warnings = List<Error>(folds);
    }
    // The data against the tweaks the Config binds: what the game declares tunable.
    if (const TweakRegistry* tweaks = cfg.tweak_registry()) {
        TweakFindings f = check_tweaks(*cfg.root(), *tweaks);
        report.tweak_errors = std::move(f.errors);
        report.tweak_warnings = std::move(f.warnings);
    }
}

Callback<void(const ValidatorStack&, const Callback<void(const Error&)>&)> check_validator(
    const Context& ctx, const CheckOptions& options) {
    CheckOptions o = options;
    o.repeats.min_repeats = 0;  // the repetition report is for tools
    return [&ctx, o](const ValidatorStack& stack, const Callback<void(const Error&)>& warn) {
        if (!warn) return;
        CheckReport report;
        CheckOptions with = o;
        if (!with.packs) with.packs = &stack.session;
        check(stack.root, ctx, report, with);
        for (const Error& e : report.errors) warn(e);
        for (const Error& w : report.warnings) warn(w);
    };
}

void write(const CheckReport& report, TextSink text) {
    Str out;
    for (const Error& e : report.load) out += "load: " + Str(baker::to_string(e)) + "\n";
    for (const Error& e : report.errors) out += Str(baker::to_string(e)) + "\n";
    for (const Error& e : report.shape_errors) out += "shape: " + Str(baker::to_string(e)) + "\n";
    for (const Error& e : report.shape_warnings)
        out += "shape warning: " + Str(baker::to_string(e)) + "\n";
    for (const Error& e : report.tweak_errors) out += "tweak: " + Str(baker::to_string(e)) + "\n";
    for (const Error& e : report.tweak_warnings)
        out += "tweak warning: " + Str(baker::to_string(e)) + "\n";
    for (const Error& w : report.warnings) out += "warning: " + Str(baker::to_string(w)) + "\n";
    for (const CheckReport::Demand& d : report.demand) {
        out += "demand: " + quoted(d.name);
        if (!d.on.empty()) out += " on " + Str(d.on.str());
        out += Str(d.stub ? " is a stub" : " is not defined") + ", called at";
        for (size_t i = 0; i < d.sites.size(); ++i) {
            out += i ? ", " : " ";
            out += Str(d.sites[i].file.str()) + ":" + detail::decimal(d.sites[i].line);
        }
        out += "\n";
    }
    for (const Repeat& r : report.repeats) {
        Str form;
        write(r.form, str_out(form));
        if (form.size() > 60) form = form.substr(0, 57) + "...";
        out += "repeat: " + detail::decimal(static_cast<int64_t>(r.sites.size())) + " times, " +
               detail::decimal(r.nodes) + " nodes: " + form + " at";
        for (size_t i = 0; i < r.sites.size(); ++i) {
            out += i ? ", " : " ";
            out += Str(r.sites[i].file.str()) + ":" + detail::decimal(r.sites[i].line);
        }
        out += "\n";
    }
    for (const Error& f : report.findings) out += "finding: " + Str(baker::to_string(f)) + "\n";
    for (const CheckReport::Cost& c : report.costs) {
        out += "cost: " + quoted(c.name) + " (" + Str(c.file.str()) + ":" +
               detail::decimal(c.line) + "): ";
        if (c.bound.bounded)
            out += "at most " + detail::decimal(static_cast<int64_t>(c.bound.steps)) + " steps\n";
        else
            out += "unbounded: " + Str(baker::to_string(c.bound.why)) + "\n";
    }
    text(out);
}

}  // namespace baker
