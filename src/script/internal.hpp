#pragma once

// The inside of a Context, shared by the files of baker::script.

#include <baker/object.hpp>
#include <baker/script.hpp>
#include <baker/task.hpp>

#include "common/containers.hpp"
#include "data/text.hpp"

#include <algorithm>
#include <optional>
#include <utility>

namespace baker {

namespace detail {

struct MethodEntry {
    Symbol name;
    Vec<Overload> overloads;
    Str doc;
    Status status = Status::Normal;
    Symbol replacement;
    bool inherited = false;
    std::string_view message;  // the message type this method is the script face of
};

// A typed message handler (Binder::on), searched by key on the C++ path.
struct MessageEntry {
    const void* key;
    MessageThunk thunk;
    Shared callable;
};

// A message a type sends from C++ (Binder::sends): cold, for check and the reference.
struct SentMessage {
    Symbol name;
    std::string_view type;  // the C++ message type; empty for an untyped name
    std::span<const ParamInfo> fields;
};

struct PropertyEntry {
    Symbol name;
    std::string_view type;
    Shared accessor;
    PropertyGet get = nullptr;
    PropertySet set = nullptr;
    Str doc;
};

// An object's loose parameters: the Context's, from its allocator, for as long as the
// object is in it.
struct ObjectParams {
    explicit ObjectParams(const Allocator& a) : items(a) {}
    Vec<std::pair<Symbol, Node>> items;
};

struct TypeRecord {
    Str name;
    Symbol symbol;                 // `name`, interned
    Vec<const TypeRecord*> bases;  // every ancestor, nearest first
    Vec<MethodEntry> methods;      // sorted by symbol identity, for binary search
    Vec<MessageEntry> messages;    // sorted by key; a type has few
    Vec<PropertyEntry> properties;
    Vec<SentMessage> sends;         // Binder::sends, its bases' included; never read by dispatch
    CreateObject create = nullptr;  // for {new}; null if T is not default-constructible
    DestroyObject destroy = nullptr;
    Str error;  // a binding mistake, reported when T is first added

    [[nodiscard]] bool is(const TypeRecord* t) const noexcept {
        return t == this || std::find(bases.begin(), bases.end(), t) != bases.end();
    }
    [[nodiscard]] const MethodEntry* method(Symbol name) const noexcept;
    [[nodiscard]] const PropertyEntry* property(Symbol name) const noexcept;
    void sort();
};

}  // namespace detail

// A call statistics record, updated in place. Mutable: counting a call does not
// change what is called.
struct Counters {
    uint64_t calls = 0;
    uint64_t total_ns = 0;
    uint64_t self_ns = 0;
};

// How a function's cost was declared (FuncRef::cost), for the static bound and the reference.
enum class CostKind : uint8_t { Default, Declared, Unbounded };

struct Function : FuncRecord {
    explicit Function(const Allocator& a) : doc(a), usage(a), overloads(a) {}

    // Hot: what a call reads, first, beside the name. A function with one overload
    // is called from these without touching the overload list.
    detail::Overload::Thunk thunk = nullptr;  // the only overload's; null for none or a set
    const void* callable = nullptr;
    uint32_t min_args = 0, max_args = 0;
    uint32_t overload_count = 0;
    uint32_t cost = 1;  // the steps a call spends (FuncRef::cost): in what was padding
    mutable Counters counters;

    // Cold.
    Tier tier = Tier::Native;
    Status status = Status::Normal;
    Symbol replacement;  // for Deprecated
    Str doc;
    Str usage;  // FuncRef::usage: how a special form is written, a line a form
    Vec<detail::Overload> overloads;
    Symbol file;  // where a script function is defined
    int32_t line = 0;
    CostKind cost_kind = CostKind::Default;
    bool evaluates_once = false;  // FuncRef::evaluates_once: each raw argument at most once

    // Back to a call's step, declared nothing: what a script function, or none, costs.
    void reset_cost() noexcept {
        cost = 1;
        cost_kind = CostKind::Default;
        evaluates_once = false;
    }

    // Copies the hot fields from `overloads`: after every change to it.
    void refresh() noexcept {
        overload_count = static_cast<uint32_t>(overloads.size());
        const bool one = overloads.size() == 1;
        thunk = one ? overloads[0].thunk : nullptr;
        callable = one ? overloads[0].callable.get() : nullptr;
        min_args = one ? overloads[0].min_args : 0;
        max_args = one ? overloads[0].max_args : 0;
    }
};

// A {func} body: run with the parameters bound.
struct ScriptBody {
    explicit ScriptBody(const Allocator& a = default_allocator()) : params(a), param_info(a) {}
    Vec<Symbol> params;
    Vec<detail::ParamInfo> param_info;  // one "value" per parameter, for Overload
    Ref<Array> definition;
    size_t body = 0;  // index of the first body node in `definition`
};

// A {class}: script handlers for a native type or a script-only class.
struct ScriptClass {
    struct Handler {
        Symbol name;
        ScriptBody body;
        mutable Counters counters;
    };
    explicit ScriptClass(const Allocator& a) : handlers(a), handles(a) {}
    Symbol name;
    Vec<Handler> handlers;  // from the Context's allocator, as the class
    // Cold: the names its (@handles ...) forms declare, the union over {class} and every
    // {extend}; `declares` if any form had one. Read by check and the reference, never by
    // dispatch.
    Vec<Symbol> handles;
    bool declares = false;

    [[nodiscard]] const Handler* handler(Symbol method) const noexcept {
        for (const Handler& h : handlers)
            if (h.name == method) return &h;
        return nullptr;
    }
};

struct Global {
    Symbol name;
    Str doc;
};

// A message C++ sends, as the registry lists it (Context::Impl::message_list): one entry per
// name and C++ message type, or per name for one sent untyped.
struct MessageInfo {
    Symbol name;
    std::string_view type;  // the C++ message type; empty for an untyped name
    std::span<const detail::ParamInfo> fields;
    std::string_view doc;  // add_message's
};

// "(int float)", as the reference and messages write a signature.
[[nodiscard]] Str signature_text(const detail::Overload& o);
// "2 arguments", "1 to 2 arguments", "at least 1 argument".
[[nodiscard]] Str arity_text(uint32_t min, uint32_t max);
// "'name' takes 2 arguments, given 3": every arity error, at a call or in a check.
[[nodiscard]] Str arity_message(Symbol name, uint32_t min, uint32_t max, size_t given);
using detail::quoted;

// Errors are built out of line, so the evaluator's frames, which nest once per script call,
// hold no message temporaries.
#if defined(_MSC_VER)
#define BAKER_COLD __declspec(noinline)
#else
#define BAKER_COLD [[gnu::noinline, gnu::cold]]
#endif

// Records the current Context's live call frames in `e`, unless it already has a stack.
void record_stack(Error& e);
// An error located at `at`, with the call stack.
BAKER_COLD Expected<Node> fail(const Array& at, ErrorCode code, std::string_view message);

// A variable cell never set holds a Func node with no record, which nothing else makes. Made
// where it is needed, not kept in a static: a static Node costs every file that includes this
// a dynamic initializer and an exit-time destructor.
[[nodiscard]] inline Node unset_node() noexcept {
    return Node::func(nullptr);
}

// Where calls of more arguments than ArgValues holds inline put them: blocks that never
// move, used last in, first out as calls nest, and kept for the next call, so a call
// allocates nothing once the Context has made the deepest it needs. From the
// Context's allocator.
class SpillStack {
public:
    explicit SpillStack(const Allocator& alloc) noexcept : alloc_(&alloc) {}
    ~SpillStack() {
        while (first_) {
            Block* next = first_->next;
            detail::deallocate(*alloc_, first_, sizeof(Block) + first_->cap * sizeof(Node));
            first_ = next;
        }
    }
    SpillStack(const SpillStack&) = delete;
    SpillStack& operator=(const SpillStack&) = delete;

    // `n` unset nodes, after any taken and not yet given back.
    [[nodiscard]] Node* push(size_t n) {
        if (!top_ || top_->cap - top_->used < n) next_block(n);
        Node* p = nodes(top_) + top_->used;
        for (size_t i = 0; i < n; ++i) ::new (p + i) Node();
        top_->used += n;
        return p;
    }
    // Gives back the last `n` pushed.
    void pop(size_t n) noexcept {
        Node* p = nodes(top_) + top_->used - n;
        for (size_t i = 0; i < n; ++i) p[i].~Node();
        top_->used -= n;
        if (top_->used == 0 && top_->prev) top_ = top_->prev;
    }

private:
    struct alignas(Node) Block {
        Block* prev;
        Block* next;
        size_t cap;
        size_t used;
    };
    static Node* nodes(Block* b) noexcept { return reinterpret_cast<Node*>(b + 1); }
    // The block after the top if it is free and large enough, else a new one there.
    void next_block(size_t n) {
        Block* after = top_ ? top_->next : first_;
        if (!after || after->cap < n) {
            const size_t cap = n > kBlock ? n : kBlock;
            auto* b = static_cast<Block*>(
                detail::allocate(*alloc_, sizeof(Block) + cap * sizeof(Node), alignof(Block)));
            *b = Block{top_, after, cap, 0};
            if (after) after->prev = b;
            (top_ ? top_->next : first_) = b;
            after = b;
        }
        top_ = after;
    }
    static constexpr size_t kBlock = 64;
    const Allocator* alloc_;
    Block* first_ = nullptr;
    Block* top_ = nullptr;
};

// The arguments of a call that evaluates them all first (an overload set, a declared
// function): eight on the stack, more on the Context's spill stack.
class ArgValues {
public:
    ArgValues(SpillStack& spill, size_t n) : spill_(&spill), n_(n) {
        if (n > kInline) data_ = spill.push(n);
    }
    ~ArgValues() {
        if (data_ != inline_) spill_->pop(n_);
    }
    ArgValues(const ArgValues&) = delete;
    ArgValues& operator=(const ArgValues&) = delete;
    [[nodiscard]] Node* data() noexcept { return data_; }

private:
    static constexpr size_t kInline = 8;
    SpillStack* spill_;
    size_t n_;
    Node inline_[kInline];
    Node* data_ = inline_;
};
[[nodiscard]] inline bool is_unset(const Node& n) noexcept {
    return n.type() == Type::Func && !n.func_record();
}
// $this, bound in handlers and the tasks they make.
[[nodiscard]] inline const Symbol& sym_this() {
    static const Symbol s("this");
    return s;
}
// Registers the functions every Context starts with (builtins.cpp, object.cpp).
void register_builtins(Context& ctx);
void register_object_builtins(Context& ctx);
void register_task_builtins(Context& ctx);  // {wait}, {wait_for}, {wait_tick} (script_tasks.cpp)
// Parses a {func}-style parameter list and body from a definition array, starting at
// `params` (the index of the ($a ...) list).
[[nodiscard]] bool parse_params(const Array& params, ScriptBody& body);

struct Context::Impl {
    static constexpr uint32_t kPageBits = 10;
    static constexpr uint32_t kMaxDepth = 1000;

    Impl(Context& c, const Allocator& a) : alloc(with_kind(a, MemoryKind::Script)), self(c) {}
    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    [[nodiscard]] Function* find(Symbol name) const noexcept {
        const uint32_t i = name.index();
        return i < by_index.size() ? by_index[i] : nullptr;
    }
    [[nodiscard]] const Node* cell_if(Symbol name) const noexcept {
        const uint32_t i = name.index();
        const uint32_t page = i >> kPageBits;
        return page < pages.size() && pages[page] ? &pages[page][i & ((1u << kPageBits) - 1)]
                                                  : nullptr;
    }
    [[nodiscard]] Node* cell(Symbol name);
    [[nodiscard]] Function& function(Symbol name);

    [[nodiscard]] Expected<Node> eval(const Node& n);
    [[nodiscard]] Expected<Node> call(const Array& command);
    // Fewer than `cost` steps are left: true if the hook granted enough (Context::set_step_hook).
    bool more_steps(uint64_t cost);
    // Spends `n` steps for a native (Args::spend): false, with the budget in stopped_budget,
    // if they are not there.
    bool spend(uint64_t n) {
        if (steps < n) [[unlikely]]
            if (!more_steps(n)) return false;
        steps -= n;
        return true;
    }
    // The call itself. `counted`, if given, receives the counters of what was called.
    [[nodiscard]] Expected<Node> call_body(const Array& command, Counters** counted);
    // A call while profiling or tracing: times it, and reports it to the trace sink.
    [[nodiscard]] Expected<Node> call_instrumented(const Array& command);
    // Calls the overload set `overloads` of `name` with the arguments of `command` from
    // index `first` (2 for a method, whose object is `self`).
    [[nodiscard]] Expected<Node> invoke_set(Symbol name, const Vec<detail::Overload>& overloads,
                                            const Array& command, size_t first, ObjectBase* self);
    [[nodiscard]] Expected<Node> run(std::span<const Node> nodes);
    // Runs a script function or handler: arguments evaluated, then bound with $this.
    [[nodiscard]] Expected<Node> run_script(const ScriptBody& body, Args& args,
                                            const Node* this_node);

    // --- Objects (object.cpp). ---
    // Pointers first, then the small fields: 32 bytes, two to a cache line.
    struct Slot {
        ObjectBase* object = nullptr;
        ScriptClass* script = nullptr;  // the class of a script-only object
        Symbol name;
        uint32_t salt = 1;
        bool owned = false;  // created by {new}: the Context deletes it
    };
    static_assert(sizeof(Slot) == 4 * sizeof(void*), "Slot: two to a 64-byte cache line");
    [[nodiscard]] Slot* slot(ObjectHandle h) noexcept {
        const uint32_t i = h.index();
        return i < slots.size() && slots[i].object && slots[i].salt == h.salt() ? &slots[i]
                                                                                : nullptr;
    }
    [[nodiscard]] ObjectHandle named(Symbol name) const noexcept {
        const uint32_t i = name.index();
        return i < by_name.size() ? by_name[i] : ObjectHandle{};
    }
    [[nodiscard]] Expected<Node> add(ObjectBase& object, Symbol name, ScriptClass* script,
                                     bool owned);
    void forget(ObjectBase& o) noexcept;
    void remove(ObjectHandle h) noexcept;
    // A removal made during a tick, applied at the sync point.
    void defer_removal(ObjectHandle h);
    void remove_now(ObjectHandle h) noexcept;
    // Storage a redefinition replaces: kept while a call may still be running from it.
    void retire(Vec<detail::Overload>& overloads);
    void retire(Vec<ScriptClass::Handler>& handlers);
    // Called when the host's outermost eval or run has returned, if `unsettled`.
    void settle();
    // While run_autorun runs a layer's commands: records a function's or a class's state
    // before its first change, so that the next run_autorun can restore it.
    void note_function(Symbol name);
    void note_class(Symbol name);
    // Restores what the last run_autorun's commands changed, newest first.
    void retract_autorun();
    // A function's or a class's state, to restore (run_autorun, an atomic evaluation).
    struct SavedFunction;
    struct SavedClass;
    [[nodiscard]] SavedFunction save_function(Symbol name) const;
    [[nodiscard]] SavedClass save_class(Symbol name) const;
    void restore(SavedFunction& s);
    void restore(SavedClass& s, bool remove_new);

    // --- The journal of an atomic evaluation (EvalLimits::atomic). Each note_ is
    // called only while `journaling`, before the change it records. ---
    // Where the journal and what it reaches stood when an atomic evaluation began.
    struct JournalMark {
        size_t journal, deferred, functions, classes, saved;
    };
    [[nodiscard]] JournalMark open_journal();
    // Ends the innermost atomic evaluation: on failure, undoes its changes, newest first;
    // when the outermost succeeds, applies what waited for it and forgets the journal.
    void close_journal(const JournalMark& m, bool ok);
    // An atomic evaluation of `nodes` (one node for eval).
    [[nodiscard]] Expected<Node> run_atomic(std::span<const Node> nodes);
    void note_cell(Node* cell);
    void note_param(ObjectBase& object, Symbol name);
    void note_made(ObjectHandle h);
    void note_spawn(Scheduler& s, TaskHandle task);
    void note_cancel(Scheduler& s, TaskHandle task);
    void note_rollback(Args::Rollback undo, void* user);
    // Deletes an object {new} made: its type knows its size.
    void destroy_owned(ObjectBase* object) noexcept { object->type().destroy(alloc, object); }
    [[nodiscard]] Expected<Node> send(ObjectHandle target, const Array& command,
                                      Counters** counted = nullptr);
    [[nodiscard]] Expected<Node> property_path(const Array& path);
    [[nodiscard]] Expected<void> set_property(ObjectBase& object, Symbol name, const Node& value,
                                              const Array& at);
    [[nodiscard]] ScriptClass* script_class(Symbol name) const noexcept;
    // The script handler `method` sent to the object in `s` reaches, if any.
    [[nodiscard]] const ScriptClass::Handler* handler_for(const Slot& s, Symbol method) const;
    [[nodiscard]] const detail::TypeRecord* type_named(Symbol name) const noexcept;
    // The message registry: add_message's, every known type's typed handlers and
    // Binder::sends, and the host's sends(), sorted by name, then type. Cold: check, the
    // reference and the kit read it, never dispatch.
    [[nodiscard]] Vec<MessageInfo> message_list() const;
    // Whether class `cls` (a {class}, or a bound type) lists `name`: its (@handles ...), or
    // for a bound type a typed handler, or the same of a base. Whether it declares at all is
    // its own forms' (ScriptClass::declares).
    [[nodiscard]] bool lists(Symbol cls, Symbol name) const;
    // The name a type goes by in messages: a script class's, else the native type's.
    [[nodiscard]] Str class_name(const Slot& s) const;

    // Binds `name` to `value` until the innermost Rebind ends.
    void bind(Symbol name, Node value) {
        Node* c = cell(name);
        saved.emplace_back(c, std::move(*c));
        *c = std::move(value);
    }

    const Allocator alloc;  // first: the containers below take it
    Context& self;
    Vec<Function*> by_index{alloc};  // by Symbol::index()
    Vec<Own<Function>> functions{alloc};
    // Variable cells, by Symbol::index(): pages of 1 << kPageBits, owned. Plain pointers, as
    // they were before Baker's own containers: through a wrapper, GCC stopped merging
    // the stores that copy a cell, and a read of $x lost 4 ns to store forwarding.
    Vec<Node*> pages{alloc};
    Vec<std::pair<Node*, Node>> saved{alloc};  // values shadowed by bind()
    Vec<Node> kept{alloc};                     // evaluated values a call refers to
    Vec<Global> globals{alloc};
    // A bit for each global, by Symbol::index(): which names a task does not capture.
    Vec<uint64_t> global_bits{alloc};
    [[nodiscard]] bool is_global(Symbol name) const noexcept {
        const uint32_t i = name.index();
        return i / 64 < global_bits.size() && (global_bits[i / 64] >> (i % 64) & 1u) != 0;
    }
    Vec<Slot> slots{alloc};
    Vec<uint32_t> free_slots{alloc};
    Vec<ObjectHandle> by_name{alloc};  // by Symbol::index()
    Vec<const detail::TypeRecord*> types{alloc};
    // Types and objects a tool declared from the reference, for check(): the types are the
    // Context's to free; an object is a name and its type.
    Vec<detail::TypeRecord*> declared_types{alloc};
    SpillStack spill{alloc};  // ArgValues past eight
    Vec<std::pair<Symbol, Symbol>> declared_objects{alloc};
    [[nodiscard]] Symbol declared_object(Symbol name) const noexcept {
        for (const auto& [n, type] : declared_objects)
            if (n == name) return type;
        return {};
    }
    // The message registry's own entries: add_message's, and the host's sends().
    struct MessageRecord {
        Symbol name;
        std::string_view type;
        std::span<const detail::ParamInfo> fields;
        Str doc;
    };
    Vec<MessageRecord> messages{alloc};
    Vec<Symbol> host_sends{alloc};
    Vec<Own<ScriptClass>> classes{alloc};
    Vec<ScriptClass*> class_by_name{alloc};  // by Symbol::index()
    // Bit per Symbol::index(): some {class} has a handler of that name. The usual answer
    // for a message, "none", costs one load.
    Vec<uint64_t> handled_names{alloc};
    [[nodiscard]] bool handled(Symbol name) const noexcept {
        const uint32_t i = name.index();
        return i / 64 < handled_names.size() && (handled_names[i / 64] >> (i % 64) & 1);
    }
    const CallFrame* top = nullptr;  // the innermost call in progress
    uint32_t depth = 0;
    // What the innermost call may still spend: the Context's count (set_step_budget), or
    // less inside an evaluation with EvalLimits.
    uint64_t steps = Context::kUnlimitedSteps;
    Context::StepHook step_hook = nullptr;
    void* step_user = nullptr;
    bool in_step_hook = false;
    // The budget ran out and the hook gave none.
    bool steps_out = false;
    // Cold, for the Limit error: what the Context was given, grants included, and the budget
    // that ran out.
    uint64_t step_budget = Context::kUnlimitedSteps;
    uint64_t stopped_budget = 0;
    // An evaluation's own budget (EvalLimits), on the C++ stack, innermost first. The counts
    // nest: each level's count is the smaller of the level outside it and its own budget.
    // Only `steps`, the innermost count, is decremented; each level keeps how far it differs
    // from the one inside, which a decrement leaves alone, so a call pays nothing for them.
    struct StepScope {
        StepScope* outer;
        uint64_t limit;  // EvalLimits::steps
        uint64_t extra;  // the enclosing count's steps beyond this level's
        uint64_t slack;  // this budget's steps beyond this level's count
        uint64_t cap;    // scratch: this budget's steps left, while counts are recomputed
    };
    StepScope* step_scope = nullptr;
    // Sets the Context's own count beneath every evaluation's budget, or adds to it.
    void set_context_steps(uint64_t n, bool add);
    // No call can run until the host sets a budget: a Scheduler stops its tick.
    [[nodiscard]] bool steps_spent() const noexcept {
        return steps_out || (steps == 0 && !step_hook);
    }
    uintptr_t stack_base = 0;                        // the outermost call's stack address
    uintptr_t stack_budget = uintptr_t{256} * 1024;  // see Context::set_stack_budget
    NoticeSink sink = nullptr;
    void* sink_user = nullptr;

    // Statistics and tracing (not under BAKER_SHIPPING).
    bool profiling = false;
    bool tracing = false;
    bool instrumented = false;  // profiling || tracing: the one test on the call path
    TimeSource clock = steady_now;
    void* clock_user = nullptr;
    uint64_t* child_ns = nullptr;  // the innermost timed call's time spent in its callees
    Context::TraceSink trace_sink = nullptr;
    void* trace_user = nullptr;

    Own<Scheduler> scheduler;  // the default one, the object `scheduler`
    uint32_t ticking = 0;      // Schedulers ticking now: removals wait for the sync point
    // Removals made while a call runs wait for the host's outermost eval or run to return
    // (and while a Scheduler ticks, for its sync point), and so does what a redefinition
    // replaced: a call may still be running on the object, or from the definition.
    Vec<ObjectHandle> deferred{alloc};
    Vec<Vec<detail::Overload>> retired_overloads{alloc};
    Vec<Vec<ScriptClass::Handler>> retired_handlers{alloc};
    bool unsettled = false;

    // What run_autorun's commands replaced, to restore when they run again.
    struct SavedFunction {
        Symbol name;
        bool existed = false;  // false: undefined before, so undefined after
        Tier tier = Tier::Native;
        Status status = Status::Normal;
        Symbol replacement;
        Str doc;
        Vec<detail::Overload> overloads;
        Symbol file;
        int32_t line = 0;
        uint32_t cost = 1;
        CostKind cost_kind = CostKind::Default;
        bool evaluates_once = false;
    };
    struct SavedClass {
        Symbol name;
        Vec<ScriptClass::Handler> handlers;
        Vec<Symbol> handles;
        bool declares = false;
        bool existed = false;  // false: no class of that name before
    };
    Vec<SavedFunction> autorun_functions{alloc};
    Vec<SavedClass> autorun_classes{alloc};
    bool in_autorun = false;

    // The open atomic evaluations' journal, oldest first. Kept warm: an atomic
    // evaluation that changes no more than the last one allocates nothing.
    struct Undo {
        enum class Kind : uint8_t { Cell, Param, Made, Function, Class, Spawn, Cancel, Native };
        Kind kind = Kind::Cell;
        bool existed = false;            // Param: the object had the parameter
        uint32_t index = 0;              // Function, Class: into journal_functions, journal_classes
        size_t bound = SIZE_MAX;         // Cell: the `saved` entry of the call's binding it wrote
        Node* cell = nullptr;            // Cell
        ObjectHandle object;             // Param, Made
        Symbol name;                     // Param
        Node old;                        // Cell, Param: the value it replaced
        Scheduler* scheduler = nullptr;  // Spawn, Cancel
        TaskHandle task;                 // Spawn, Cancel
        Args::Rollback rollback = nullptr;  // Native
        void* user = nullptr;               // Native
    };
    Vec<Undo> journal{alloc};
    Vec<SavedFunction> journal_functions{alloc};
    Vec<SavedClass> journal_classes{alloc};
    // Classes an undo removed: kept while a call may still be running from them.
    Vec<Own<ScriptClass>> retired_classes{alloc};
    uint32_t journaling = 0;   // atomic evaluations open
    size_t journal_saved = 0;  // the outermost's mark in `saved`

    // Context::call's commands, {object method args...}, one for each argument count up
    // to a message's most fields, reused while nothing else holds them: a C++ call into
    // script, or a message sent to it, allocates nothing.
    static constexpr size_t kCallSizes = detail::kMaxMessageFields + 1;
    Ref<Array> call_arrays[kCallSizes];
};

// Restores every variable bound since it was made: dynamic scope, undone even on error.
class Rebind {
public:
    explicit Rebind(Context::Impl& impl) noexcept : impl_(impl), mark_(impl.saved.size()) {}
    ~Rebind() {
        while (impl_.saved.size() > mark_) {
            auto& [cell, old] = impl_.saved.back();
            *cell = std::move(old);
            impl_.saved.pop_back();
        }
    }
    Rebind(const Rebind&) = delete;
    Rebind& operator=(const Rebind&) = delete;

private:
    Context::Impl& impl_;
    size_t mark_;
};

// An evaluation's own budget (EvalLimits::steps), for as long as it lives: the innermost
// count becomes the smaller of what it was and `limit`, and on the way out the enclosing
// count is what it had beyond that, less nothing: what was spent came off both.
class StepLimit {
public:
    StepLimit(Context::Impl& impl, uint64_t limit) noexcept : impl_(impl) {
        if constexpr (kStepBudget) {
            const uint64_t n = impl.steps;
            const uint64_t count = n < limit ? n : limit;
            scope_ = {impl.step_scope, limit, n - count, limit - count, 0};
            impl.steps = count;
            impl.step_scope = &scope_;
        }
    }
    ~StepLimit() {
        if constexpr (kStepBudget) {
            impl_.steps += scope_.extra;
            impl_.step_scope = scope_.outer;
        }
    }
    StepLimit(const StepLimit&) = delete;
    StepLimit& operator=(const StepLimit&) = delete;
    // The steps spent since it began: its budget less what is left of it.
    [[nodiscard]] uint64_t spent() const noexcept {
        return kStepBudget ? scope_.limit - (impl_.steps + scope_.slack) : 0;
    }

private:
    Context::Impl& impl_;
    Context::Impl::StepScope scope_{};
};

// CheckOptions::costs: each script function the trees define, with its bound (cost.cpp).
void collect_costs(Context::Impl& impl, std::span<const Array* const> trees,
                   const CheckOptions& options, Vec<CheckReport::Cost>& out);

namespace detail {
// Whether `o` is a declared function's (Context::declare), whose arguments, when none is
// raw, are evaluated once before its body: a rest included.
[[nodiscard]] bool is_declared(const Overload& o) noexcept;
// Builds each overload of `name` from its description into `built`; why not, if one cannot
// be, and then `built` is not to be added. Context::declare's, and baker::tools'
// declare_type's.
std::optional<Str> build_described(Context::Impl& impl, Symbol name,
                                   std::span<const OverloadDescription> overloads,
                                   Vec<Overload>& built,
                                   const Callback<Expected<Node>(Args&)>& body = {});
}  // namespace detail

}  // namespace baker
