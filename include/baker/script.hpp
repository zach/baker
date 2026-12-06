#pragma once

// baker::script: evaluating commands, binding native functions, and variables.
//
// Evaluation is lazy. Running {f a b} looks up f's handler and hands it the raw
// command; nothing evaluates `a` or `b` until the handler reads one by type. So `if`,
// `set`, `do`, `and` and `or` are ordinary registered functions, and the evaluator has no
// special forms. A parameter declared Raw<Node> is never evaluated unless the function
// asks; every other parameter is evaluated, then converted through Convert<T>.
//
//   baker::Context ctx;
//   ctx.func("hypot", [](double a, double b) { return std::sqrt(a * a + b * b); });
//   double h = ctx.eval("{hypot 3 4}").as_float();                   // 5
//
// Registering a name again with a different signature adds an overload. Overloads are
// tried in registration order, first on exact node types, then with Int read as Float.
//
// Variables are dynamically scoped, by shallow binding: each $name has one value cell per
// Context, and {do ($a) ...} saves $a, runs the body, and restores it, even on error. A
// function sees, and can change, the variables of whoever called it. That is deliberate:
// it is the original design, and it is why reading $a is a single load. Do not "fix" it
// into lexical scoping.
//
// Typed lookups in baker::data (find_int, get<T>, ...) evaluate a Command or Var value in
// the calling thread's current Context: the innermost Context::Scope, else the Context
// being evaluated, else the first Context created on the thread.
//
// A Context is single-threaded. Separate Contexts may evaluate the same trees at once,
// because evaluation never modifies a tree.

#include <baker/array.hpp>
#include <baker/clock.hpp>
#include <baker/list.hpp>
#include <baker/node.hpp>
#include <baker/parse.hpp>
#include <baker/repeats.hpp>
#include <baker/text.hpp>

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

namespace baker {

class Config;
struct ValidatorStack;
class Context;
class Scheduler;
class ObjectBase;
namespace detail {
struct TypeRecord;
struct ToolsAccess;  // baker::tools' way to the internals (src/tools/access.hpp)
}  // namespace detail

// Where a function comes from ("One namespace, three tiers"). Macros are expanded
// by the reader before evaluation, so no function record is ever a macro.
enum class Tier : uint8_t { Native, Script };

// A function's maturity, shown in the reference and the demand report.
enum class Status : uint8_t { Normal, Stub, Provisional, Deprecated };
inline constexpr Status Stub = Status::Stub;
inline constexpr Status Provisional = Status::Provisional;
inline constexpr Status Deprecated = Status::Deprecated;

// The arguments of one call, after the function name.
class Args {
public:
    [[nodiscard]] size_t size() const noexcept { return size_; }
    // Argument `i` (from 0, after the name), raw: never evaluated.
    [[nodiscard]] const Node& raw(size_t i) const noexcept { return base_[i]; }
    // Argument `i`, evaluated.
    [[nodiscard]] Expected<Node> eval(size_t i) const;
    // Argument `i`, evaluated, then converted through Convert<T>. A string_view stays valid
    // until the function returns.
    template <class T>
    [[nodiscard]] Expected<T> get(size_t i) const;
    // try_get for the binding layer: reads into `out`, or puts the error in `error`.
    template <class T>
    bool read_into(size_t i, T& out, Expected<Node>& error) const;
    // Argument `i`, evaluated, as an array (valid until the function returns).
    [[nodiscard]] Expected<const Array*> array(size_t i) const;

    // The arguments from `i` on.
    [[nodiscard]] Args rest(size_t i) const noexcept;
    [[nodiscard]] const Array& command() const noexcept { return *command_; }
    [[nodiscard]] Context& context() const noexcept { return *ctx_; }
    // The function's name, or a method's.
    [[nodiscard]] Symbol name() const noexcept;
    // The object a method was called on; null for a function.
    [[nodiscard]] ObjectBase* self() const noexcept { return self_; }
    // An error naming this function and located at this call.
    [[nodiscard]] Error error(std::string_view message, ErrorCode code = ErrorCode::Type) const;
    // Charges the evaluation `steps` more, for work that grows with the data: a native that
    // walks 10,000 entries spends 10,000, so a budget bounds it as it bounds script. Fails as
    // a call does when they are not there: a Limit error naming the budget, located at this
    // call, to be returned. Nothing with BAKER_STEP_BUDGET off.
    [[nodiscard]] Expected<void> spend(uint64_t steps) const;
    // Registers the undo of a change this native made, for an atomic evaluation
    // (EvalLimits::atomic): `undo(user, true)` runs if it fails, in its turn among the
    // evaluation's other undos, newest first; `undo(user, false)` when the outermost atomic
    // evaluation succeeds, to release `user`. Called exactly once: outside an atomic
    // evaluation, at once, with false.
    using Rollback = void (*)(void* user, bool undo);
    void on_rollback(Rollback undo, void* user) const;

    // `first` is the index in `command` of the first argument: 1 for {f ...}, 2 for
    // {object method ...}.
    Args(Context& ctx, const Array& command, const Node* base, size_t size, size_t offset,
         bool evaluated, size_t first = 1, ObjectBase* self = nullptr) noexcept
        : ctx_(&ctx),
          command_(&command),
          base_(base),
          self_(self),
          size_(static_cast<uint32_t>(size)),
          offset_(static_cast<uint32_t>(offset)),
          first_(static_cast<uint8_t>(first)),
          evaluated_(evaluated) {}

private:
    template <class T>
    [[nodiscard]] Expected<T> get_slow(size_t i) const;
    template <class T>
    bool read_slow(size_t i, T& out, Expected<Node>& error) const;
    [[nodiscard]] Expected<Node> eval_node(const Node& n) const;
    void keep(Node n) const;
    [[nodiscard]] Error type_error(size_t i, const Node& n, std::string_view want) const;

    Context* ctx_;
    const Array* command_;
    const Node* base_;
    ObjectBase* self_;
    uint32_t size_;
    uint32_t offset_;  // index of base_[0] among all the arguments, for messages
    uint8_t first_;
    bool evaluated_;  // base_ holds values already evaluated (an overload set's arguments)
};

// A parameter that is not evaluated before the call. Raw<Node> is the argument as
// written; Raw<Var> names a variable, for functions like `set`.
template <class T>
class Raw;

template <>
class Raw<Node> {
public:
    Raw(Context& ctx, const Node& node) noexcept : ctx_(&ctx), node_(&node) {}
    [[nodiscard]] const Node& node() const noexcept { return *node_; }
    [[nodiscard]] const Node& operator*() const noexcept { return *node_; }
    [[nodiscard]] const Node* operator->() const noexcept { return node_; }
    [[nodiscard]] Expected<Node> eval() const;

private:
    Context* ctx_;
    const Node* node_;
};

// A variable's value cell. Obtained from Context::var() or a Raw<Var> parameter; stays
// valid for the Context's lifetime.
class VarRef {
public:
    VarRef(Node* cell, Symbol name) noexcept : cell_(cell), name_(name) {}
    [[nodiscard]] Symbol name() const noexcept { return name_; }
    [[nodiscard]] bool is_set() const noexcept;
    // The value; Int 0 if the variable is not set.
    [[nodiscard]] const Node& value() const noexcept;
    [[nodiscard]] const Node* operator->() const noexcept { return &value(); }
    VarRef& operator=(Node v) noexcept {
        *cell_ = std::move(v);
        return *this;
    }
    void unset() noexcept;

private:
    Node* cell_;
    Symbol name_;
};

struct Var {};  // tag for Raw<Var>

// A place to store a value: a $variable, or a [property] of $this (in a method).
template <>
class Raw<Var> {
public:
    Raw(Context& ctx, Node* cell, Symbol name) noexcept : cell_(cell), name_(name), ctx_(&ctx) {}
    Raw(Context& ctx, const Array& property) noexcept : ctx_(&ctx), property_(&property) {}
    [[nodiscard]] bool is_property() const noexcept { return property_ != nullptr; }
    // The variable's name; empty for a property.
    [[nodiscard]] Symbol name() const noexcept { return name_; }
    // Stores `v`. Setting a property can fail: no $this, or a value of the wrong type.
    [[nodiscard]] Expected<void> store(Node v) const;
    // The variable's value (Int 0 if unset); for a property, its value or Int 0.
    [[nodiscard]] Node load() const;
    // Whether the variable is set; a property counts as set.
    [[nodiscard]] bool is_set() const noexcept;

private:
    Node* cell_ = nullptr;
    Symbol name_;
    Context* ctx_ = nullptr;
    const Array* property_ = nullptr;
};

namespace detail {

// Implicit: a parameter that takes no argument (Context&, the object of a method).
enum class ParamKind : uint8_t { Value, Raw, Optional, Rest, Implicit };

// What messages, the reference and check read of a parameter, and a call does not: kept
// apart, so the table a call reads stays small.
struct ParamText {
    std::string_view type;
    // Baker's type of each value the parameter reads (Convert<T>::values for a compound
    // type), for the reference and for check without the game; empty when it does not say.
    std::span<const std::string_view> values;
    ValueCount count = ValueCount::Exact;  // how many it reads (Convert<T>::count)
    ListElement element{};                 // a list's element and length (Convert<T>::element)
};
struct ParamInfo {
    const ParamText* text;
    ParamKind kind;
    // Whether an (evaluated, or literal) argument has the right node type; null: any.
    bool (*match)(const Node& n, bool promote) noexcept;
    bool raw;  // not evaluated before the call (Raw<T>, or an optional one)
    // A list whose elements are described (text->element): held to them. Beside raw, in
    // what was padding, so a declared call learns it without reaching the text.
    bool listed;

    [[nodiscard]] std::string_view type() const noexcept { return text->type; }
    [[nodiscard]] std::span<const std::string_view> values() const noexcept { return text->values; }
    [[nodiscard]] ValueCount count() const noexcept { return text->count; }
    [[nodiscard]] const ListElement& element() const noexcept { return text->element; }
};

template <class P>
inline constexpr bool is_raw = false;
template <class T>
inline constexpr bool is_raw<Raw<T>> = true;
template <class T>
inline constexpr bool is_raw<std::optional<Raw<T>>> = true;

// A callable to be copied or moved into a Shared out of line, so that a binding's
// registration inlines only these words. `construct` makes it at `to` from `from`;
// size 0 is an empty callable, which invoke makes where it calls it and nothing keeps.
struct ErasedCallable {
    void* from = nullptr;
    size_t size = 0;
    size_t align = 0;
    void (*construct)(void* to, void* from) = nullptr;
    void (*destroy)(void* object) noexcept = nullptr;
};

// A callable with no state, which invoke makes for each call instead of reading one. Trivially
// default-constructible, so it can be made as a constant: a functor whose default constructor
// its author wrote is boxed like one with state.
template <class Fn>
inline constexpr bool kStateless = std::is_empty_v<Fn> && std::is_trivially_copyable_v<Fn> &&
                                   std::is_trivially_default_constructible_v<Fn>;

template <class F>
ErasedCallable erase_callable(F&& f) noexcept {
    using Fn = std::remove_cvref_t<F>;
    if constexpr (kStateless<Fn>) {
        return {};
    } else {
        return {const_cast<void*>(static_cast<const void*>(&f)), sizeof(Fn), alignof(Fn),
                [](void* to, void* from) {
                    ::new (to) Fn(std::forward<F>(*static_cast<std::remove_reference_t<F>*>(from)));
                },
                [](void* object) noexcept { static_cast<Fn*>(object)->~Fn(); }};
    }
}

// A refcounted, type-erased, immutable object: the callable behind a function. get() is
// one load, as std::shared_ptr's is. From an owner's allocator, which must outlive it (a
// Context's natives and script bodies), else the default allocator.
class Shared {
public:
    Shared() noexcept = default;
    template <class T, class... A>
    [[nodiscard]] static Shared make_in(const Allocator& alloc, A&&... a) {
        auto* box = ::new (allocate(alloc, sizeof(Box<T>), alignof(Box<T>)))
            Box<T>(alloc, std::forward<A>(a)...);
        Shared s;
        s.base_ = box;
        s.object_ = &box->value;
        return s;
    }
    // Boxes the callable `c` describes, out of line: what a binding registers.
    [[nodiscard]] static Shared make_erased(const Allocator& alloc, const ErasedCallable& c);
    template <class T, class... A>
    [[nodiscard]] static Shared make(A&&... a) {
        return make_in<T>(default_allocator(), std::forward<A>(a)...);
    }
    Shared(const Shared& o) noexcept : base_(o.base_), object_(o.object_) {
        if (base_) base_->refs.fetch_add(1, std::memory_order_relaxed);
    }
    Shared(Shared&& o) noexcept : base_(o.base_), object_(o.object_) {
        o.base_ = nullptr;
        o.object_ = nullptr;
    }
    Shared& operator=(Shared o) noexcept {
        Base* b = base_;
        base_ = o.base_;
        o.base_ = b;
        const void* p = object_;
        object_ = o.object_;
        o.object_ = p;
        return *this;
    }
    ~Shared() {
        if (base_ && base_->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
            base_->destroy(base_);
    }
    [[nodiscard]] const void* get() const noexcept { return object_; }

private:
    struct Base {
        std::atomic<uint32_t> refs{1};
        void (*destroy)(Base*) = nullptr;
        const Allocator* alloc = nullptr;
    };
    template <class T>
    struct Box : Base {
        template <class... A>
        explicit Box(const Allocator& from, A&&... a) : value(std::forward<A>(a)...) {
            this->alloc = &from;
            this->destroy = [](Base* b) {
                const Allocator& owner = *b->alloc;
                static_cast<Box*>(b)->~Box();
                deallocate(owner, b, sizeof(Box));
            };
        }
        T value;
    };
    Base* base_ = nullptr;
    const void* object_ = nullptr;
};

// One signature of a function.
struct Overload {
    using Thunk = Expected<Node> (*)(const void* callable, Args& args);
    Thunk thunk = nullptr;
    Shared callable;
    std::span<const ParamInfo> params;  // excluding implicit ones; static, or owned by callable
    std::string_view result;
    uint32_t min_args = 0;
    uint32_t max_args = 0;  // UINT32_MAX: takes the rest
};

// A list of types, for a signature's parameters.
template <class... T>
struct TypeList {};

// Storage for one value per index, as std::tuple would hold them.
template <size_t I, class T>
struct Slot {
    T value;
};
template <class Seq, class... T>
struct Slots;
template <size_t... I, class... T>
struct Slots<std::index_sequence<I...>, T...> : Slot<I, T>... {};
template <size_t I, class T>
T& slot(Slot<I, T>& s) noexcept {
    return s.value;
}

// --- Signature deduction. ---

template <class F>
struct signature_of : signature_of<decltype(&std::remove_cvref_t<F>::operator())> {};
template <class R, class... A>
struct signature_of<R (*)(A...)> {
    using result = R;
    using params = TypeList<A...>;
};
template <class R, class... A>
struct signature_of<R (*)(A...) noexcept> : signature_of<R (*)(A...)> {};
template <class C, class R, class... A>
struct signature_of<R (C::*)(A...) const> : signature_of<R (*)(A...)> {};
template <class C, class R, class... A>
struct signature_of<R (C::*)(A...) const noexcept> : signature_of<R (*)(A...)> {};
template <class C, class R, class... A>
struct signature_of<R (C::*)(A...)> : signature_of<R (*)(A...)> {};
template <class C, class R, class... A>
struct signature_of<R (C::*)(A...) noexcept> : signature_of<R (*)(A...)> {};

template <class T>
bool match_value(const Node& n, bool promote) noexcept {
    if constexpr (std::is_same_v<T, bool> || std::is_integral_v<T>) {
        return n.type() == Type::Int;
    } else if constexpr (std::is_floating_point_v<T>) {
        return n.type() == Type::Float || (promote && n.type() == Type::Int);
    } else if constexpr (std::is_same_v<T, Symbol>) {
        return n.type() == Type::Symbol;
    } else if constexpr (std::is_same_v<T, std::string_view> || requires(const T& t) {
                             { t.c_str() } -> std::convertible_to<const char*>;
                         }) {
        return n.type() == Type::String;
    } else if constexpr (std::is_same_v<T, Node>) {
        return true;
    } else {
        T out{};
        return Values(std::span<const Node>(&n, 1), nullptr).read(0, out);
    }
}

// Moves a read's value into `out`, or its error into `result`.
template <class E, class H>
bool take(E&& r, std::optional<H>& out, Expected<Node>& result) {
    if (!r) {
        result = Unexpected(std::forward<E>(r).error());
        return false;
    }
    out.emplace(std::move(*r));
    return true;
}

// How a parameter of type P reads its argument. `Holder` is what is read; pass() turns it
// into the argument.
template <class P>
struct Param {
    using T = std::remove_cvref_t<P>;
    using Holder = T;
    static constexpr ParamKind kind = ParamKind::Value;
    static constexpr std::string_view type() {
        if constexpr (std::is_same_v<T, Node>)
            return "value";
        else
            return convert_info<T>().name;
    }
    static constexpr auto match = &match_value<T>;
    static bool read(const Args& a, size_t i, std::optional<T>& out, Expected<Node>& result) {
        return a.read_into(i, out.emplace(), result);
    }
    static T&& pass(T& h) noexcept { return std::move(h); }
};
template <>
struct Param<const Array&> {
    using Holder = const Array*;
    static constexpr ParamKind kind = ParamKind::Value;
    static constexpr std::string_view type() { return "array"; }
    static bool match_array(const Node& n, bool) noexcept { return n.type() == Type::Array; }
    static constexpr auto match = &match_array;
    static bool read(const Args& a, size_t i, std::optional<Holder>& out, Expected<Node>& result) {
        return take(a.array(i), out, result);
    }
    static const Array& pass(const Array* h) noexcept { return *h; }
};
template <>
struct Param<Raw<Node>> {
    using Holder = Raw<Node>;
    static constexpr ParamKind kind = ParamKind::Raw;
    static constexpr std::string_view type() { return "unevaluated"; }
    static constexpr bool (*match)(const Node&, bool) noexcept = nullptr;
    static bool read(const Args& a, size_t i, std::optional<Holder>& out, Expected<Node>&) {
        out.emplace(a.context(), a.raw(i));
        return true;
    }
    static Raw<Node> pass(Raw<Node>& h) noexcept { return h; }
};
Expected<Raw<Var>> read_var(const Args& a, size_t i);
template <>
struct Param<Raw<Var>> {
    using Holder = Raw<Var>;
    static constexpr ParamKind kind = ParamKind::Raw;
    static constexpr std::string_view type() { return "$variable"; }
    static bool match_var(const Node& n, bool) noexcept {
        return n.type() == Type::Var || n.type() == Type::Property;
    }
    static constexpr auto match = &match_var;
    static bool read(const Args& a, size_t i, std::optional<Holder>& out, Expected<Node>& result) {
        return take(read_var(a, i), out, result);
    }
    static Raw<Var> pass(Raw<Var>& h) noexcept { return h; }
};
template <class T>
struct Param<std::optional<T>> {
    using Holder = std::optional<T>;
    static constexpr ParamKind kind = ParamKind::Optional;
    static constexpr std::string_view type() { return Param<T>::type(); }
    static constexpr auto match = Param<T>::match;
    static bool read(const Args& a, size_t i, std::optional<Holder>& out, Expected<Node>& result) {
        if (i >= a.size()) {
            out.emplace();
            return true;
        }
        std::optional<typename Param<T>::Holder> inner;
        if (!Param<T>::read(a, i, inner, result)) return false;
        out.emplace(std::move(*inner));
        return true;
    }
    static std::optional<T>&& pass(std::optional<T>& h) noexcept { return std::move(h); }
};
template <>
struct Param<Args> {
    using Holder = Args;
    static constexpr ParamKind kind = ParamKind::Rest;
    static constexpr std::string_view type() { return "values..."; }
    static constexpr bool (*match)(const Node&, bool) noexcept = nullptr;
    static bool read(const Args& a, size_t i, std::optional<Holder>& out, Expected<Node>&) {
        out.emplace(a.rest(i));
        return true;
    }
    static Args pass(Args& h) noexcept { return h; }
};
template <>
struct Param<Context&> {
    using Holder = Context*;
    static constexpr ParamKind kind = ParamKind::Implicit;
    static constexpr std::string_view type() { return ""; }
    static constexpr bool (*match)(const Node&, bool) noexcept = nullptr;
    static bool read(const Args& a, size_t, std::optional<Holder>& out, Expected<Node>&) {
        out.emplace(&a.context());
        return true;
    }
    static Context& pass(Context* h) noexcept { return *h; }
};

template <class T>
struct is_expected : std::false_type {};
template <class U>
struct is_expected<expected<U, Error>> : std::true_type {};

// The return value as a Node.
template <class R>
Expected<Node> to_result(R&& r) {
    using T = std::remove_cvref_t<R>;
    if constexpr (std::is_same_v<T, Node>) {
        return std::forward<R>(r);
    } else if constexpr (is_expected<T>::value) {
        if (!r) return Unexpected(std::forward<R>(r).error());
        if constexpr (std::is_void_v<typename T::value_type>)
            return Node();
        else
            return to_result(*std::forward<R>(r));
    } else if constexpr (std::is_same_v<T, bool>) {
        return Node(r ? 1 : 0);
    } else if constexpr (std::is_same_v<T, float>) {
        return Node(float_to_decimal_double(r));
    } else if constexpr (std::is_arithmetic_v<T> || std::is_same_v<T, Symbol>) {
        return Node(r);
    } else if constexpr (std::is_same_v<T, Ref<Array>>) {
        return Node(std::forward<R>(r));
    } else {
        ValueList out;
        Convert<T>::to(r, out);
        if (out.nodes().size() == 1) return std::move(out.nodes()[0]);
        return Node(Array::make_from(out.nodes()));
    }
}

template <class R>
constexpr std::string_view result_name() {
    using T = std::remove_cvref_t<R>;
    if constexpr (std::is_void_v<T>) {
        return "nothing";
    } else if constexpr (std::is_same_v<T, Node>) {
        return "value";
    } else if constexpr (std::is_same_v<T, Ref<Array>>) {
        return "array";
    } else if constexpr (is_expected<T>::value) {
        return result_name<typename T::value_type>();
    } else {
        return convert_info<T>().name;
    }
}

// The argument index of parameter `k`: a Context& parameter takes no argument.
template <class... P>
struct ArgIndex {
    static constexpr size_t of(size_t k) {
        constexpr bool takes[] = {(Param<P>::kind != ParamKind::Implicit)..., false};
        size_t n = 0;
        for (size_t j = 0; j < k; ++j) n += takes[j] ? 1 : 0;
        return n;
    }
};

template <class F, class R, class... P, size_t... I>
Expected<Node> invoke(const void* callable, [[maybe_unused]] Args& args,
                      std::index_sequence<I...>) {
    // One Expected for the whole call, holding a read error or the result: frames here
    // nest once per script call, so they stay small.
    Expected<Node> result;
    [[maybe_unused]] Slots<std::index_sequence<I...>, std::optional<typename Param<P>::Holder>...>
        held;
    bool ok = true;
    if constexpr (sizeof...(P) > 0) {
        using Index = ArgIndex<P...>;
        // Each index a constant, so a debug build runs no loop for it.
        ok = (Param<P>::read(args, std::integral_constant<size_t, Index::of(I)>::value,
                             slot<I>(held), result) &&
              ...);
    }
    if (ok) {
        // A stateless callable is not kept, so nothing is read for it.
        const F& f = [&]() -> const F& {
            if constexpr (kStateless<F>) {
                static constexpr F kMade{};
                return kMade;
            } else {
                return *static_cast<const F*>(callable);
            }
        }();
        if constexpr (std::is_void_v<R>)
            f(Param<P>::pass(*slot<I>(held))...);
        else
            result = to_result(f(Param<P>::pass(*slot<I>(held))...));
    }
    return result;
}

// Baker's type of each value a parameter reads: an optional one's as its value's.
template <class T>
struct OptionalOf {
    using type = T;
};
template <class T>
struct OptionalOf<std::optional<T>> {
    using type = T;
};
template <class P>
[[nodiscard]] constexpr std::span<const std::string_view> param_values() noexcept {
    return value_types<typename OptionalOf<std::remove_cvref_t<P>>::type>();
}

template <class P>
inline constexpr ParamText kParamText{
    Param<P>::type(), param_values<P>(),
    value_count<typename OptionalOf<std::remove_cvref_t<P>>::type>(),
    list_element<typename OptionalOf<std::remove_cvref_t<P>>::type>()};

// The parameter descriptions of a signature, built at compile time: no allocation.
template <class... P>
struct ParamTable {
    static constexpr size_t kCount = (size_t{Param<P>::kind != ParamKind::Implicit} + ... + 0);
    struct Storage {
        ParamInfo items[kCount ? kCount : 1];
    };
    static constexpr Storage build() {
        Storage s{};
        [[maybe_unused]] size_t i = 0;
        (
            [&] {
                if constexpr (Param<P>::kind != ParamKind::Implicit)
                    s.items[i++] = {&kParamText<P>, Param<P>::kind, Param<P>::match, is_raw<P>,
                                    !kParamText<P>.element.values.empty()};
            }(),
            ...);
        return s;
    }
    static constexpr Storage kStorage = build();
};

// A native binding as its registration needs it: built inline, all constants but the
// callable's address, and made into an Overload out of line by make_native.
struct NativeDesc {
    Overload::Thunk thunk = nullptr;
    std::span<const ParamInfo> params;
    std::string_view result;
    ErasedCallable callable;
};

template <class F, class R, class... P>
NativeDesc describe_native(F&& f, TypeList<P...>*) noexcept {
    using Fn = std::remove_cvref_t<F>;
    using Table = ParamTable<P...>;
    return {[](const void* c, Args& a) {
                return invoke<Fn, R, P...>(c, a, std::index_sequence_for<P...>{});
            },
            std::span<const ParamInfo>(Table::kStorage.items, Table::kCount), result_name<R>(),
            erase_callable(std::forward<F>(f))};
}

// The Overload `native` describes, its callable boxed in `alloc`, and its arity counted.
[[nodiscard]] Overload make_native(const NativeDesc& native,
                                   const Allocator& alloc = default_allocator());

}  // namespace detail

// What func() returns: adds documentation and status to the function just registered.
class FuncRef {
public:
    explicit FuncRef(void* function) noexcept : f_(function) {}
    // Inline, and nothing under BAKER_SHIPPING: a shipping build carries no doc text, the
    // game's own included.
    FuncRef& doc(std::string_view text) {
        if constexpr (!kShipping) set_doc(text);
        return *this;
    }
    // How a special form is written, for the reference in place of the signature its
    // parameters give (`Args`, `Raw`): the whole call, a line a form, "{wait_for seconds}".
    // Dropped in shipping, as doc() is.
    FuncRef& usage(std::string_view text) {
        if constexpr (!kShipping) set_usage(text);
        return *this;
    }
    // `replacement` names what to use instead of a Deprecated function.
    FuncRef& status(Status status, Symbol replacement = {});
    // The steps a call spends, in place of one, charged before it runs: a native that does
    // the work of many calls (a path search, a sort) costs what it does, and cost_bound
    // counts the same. A native's arguments still spend their own steps. Kept in shipping.
    FuncRef& cost(uint32_t steps);
    // For cost_bound: no bound can be known, because the native calls back into script,
    // evaluates a raw argument more than once, or spends (Args::spend) what its data says.
    // A call still spends its cost, plus what it spends.
    FuncRef& cost_unbounded();
    // For cost_bound: a native that takes its arguments raw (Raw<...>, Args) evaluates each
    // at most once, so its bound is its cost plus its arguments'. Without it (or a cost),
    // such a native is unbounded.
    FuncRef& evaluates_once();

private:
    void set_doc(std::string_view text);
    void set_usage(std::string_view text);
    void* f_;
};

// The most steps a call can spend, before it runs (cost_bound).
struct CostBound {
    bool bounded = false;
    uint64_t steps = 0;  // when bounded: no run spends more
    Error why;           // when not: the first reason, located at the call that gives it
};

// The result of baker::check (below).
struct CheckReport {
    struct Site {
        Symbol file;
        int32_t line = 0;
    };
    // The push-up backlog: what the data asks for that nothing provides yet.
    struct Demand {
        Symbol name;
        bool stub = false;  // a call to a function whose status is Stub; else unresolved
        List<Site> sites;
        Symbol on;  // for a method: the class of the object it was sent to
    };
    List<Error> errors;
    List<Demand> demand;   // in order of first appearance
    List<Error> warnings;  // the one-way rule: never an error
    List<Repeat> repeats;  // subtrees repeated across the trees of one call (repeats.hpp)
    // Informational, never an error: each pack that declares fewer than two owners.
    List<Error> findings;
    // Every command the trees send to an object, {object name ...}, by the name sent: the
    // object named, made by {new}, a variable, $this, or a command's result. `by` is the
    // class whose handler holds the command, or the function, or empty at a file's top.
    struct SendSite {
        Symbol file;
        int32_t line = 0;
        Symbol by;
    };
    struct Send {
        Symbol name;
        List<SendSite> sites;
    };
    List<Send> sends;  // in order of first appearance
    // Under CheckOptions::costs: each script function the trees define ({func}, {override}),
    // in order of first appearance, with its bound (cost_bound) and where it is defined.
    struct Cost {
        Symbol name;
        Symbol file;
        int32_t line = 0;
        CostBound bound;
    };
    List<Cost> costs;
    // Filled by the host, not by check: what loading the data reported (a file that did not
    // parse, an #autorun command that failed), and its shape check (baker::shape, which this
    // library does not depend on). A shape warning is a field no shape declares.
    List<Error> load;
    List<Error> shape_errors;
    List<Error> shape_warnings;
    // The data against the registered tweaks (check_tweaks): filled by check() of a Config,
    // from the registry it binds. A value its tweak cannot take is an error; a tweak the data
    // lacks, or a key beside a group's tweaks that none reads, a warning.
    List<Error> tweak_errors;
    List<Error> tweak_warnings;
    // From CheckOptions: whether a call to a function nothing defines (not a stub) fails.
    bool unresolved_fails = false;

    // Passes: no errors, no load problems, no shape or tweak errors, and under
    // unresolved_fails, no unresolved demand. Warnings, findings, repeats, and stubs never
    // fail it.
    [[nodiscard]] bool ok() const noexcept {
        if (!errors.empty() || !load.empty() || !shape_errors.empty() || !tweak_errors.empty())
            return false;
        if (unresolved_fails)
            for (const Demand& d : demand)
                if (!d.stub) return false;
        return true;
    }
};

// What check reads besides the trees and the Context.
struct CheckOptions {
    // The session that loaded the trees: with it, check applies the one-way rule to
    // calls and reports packs with fewer than two owners.
    const LoadSession* packs = nullptr;
    RepeatOptions repeats{};  // repeats.min_repeats = 0: no repetition report
    // A call to a function nothing defines fails the check (CheckReport::ok), unless the
    // function is declared a stub: an agent's or CI's gate, where it is nearly always a typo.
    bool unresolved_fails = false;
    // The report lists each script function the trees define with its cost_bound
    // (CheckReport::costs).
    bool costs = false;
};

// The most steps a call of `function` with arguments that cost nothing, or an evaluation of
// `command`, can spend: in the run-time count's own units (Context::set_step_budget), so no
// run spends more. It reads what check reads, the Context's registrations and then the
// definitions in `trees` over them (and the session's #shape rules, from options.packs), and
// evaluates nothing: a mod loader can bound a script before running it. Per command: a
// literal, a $variable or a [property] costs nothing; a call costs its function's cost
// (FuncRef::cost) plus its arguments; {if} its condition and the larger branch; a script
// function or handler its arguments plus its body, each body bounded once; a message one step,
// its arguments, and the largest handler or method it can reach, of the object's class, or,
// for an object computed at run time ({$x hit 3}), of every class; a task's body runs later,
// on its own count. Unbounded, with the reason and where: a call back to a function on the
// current path (recursion), a name nothing defines, a native declared cost_unbounded(), a
// native that takes its arguments raw and declares neither evaluates_once() nor a cost, or a
// bound past 2^63. The bound holds for the definitions as they stand: a later {func},
// {extend} or run_autorun can change it. A native that sends messages from C++ counts only
// its own cost: declare what that costs, or cost_unbounded().
[[nodiscard]] CostBound cost_bound(const Context& ctx, Symbol function,
                                   const CheckOptions& options = {},
                                   std::span<const Array* const> trees = {});
[[nodiscard]] CostBound cost_bound(const Context& ctx, const Node& command,
                                   const CheckOptions& options = {},
                                   std::span<const Array* const> trees = {});

// Writes the report: errors, warnings, the demand report, repeats, then findings, one each.
// <baker/std_interop.hpp> has to_string(report).
void write(const CheckReport& report, TextSink out);

// What one function, or one script handler of a {class}, has cost: its call statistics.
// Times are in TimeSource nanoseconds: `total_ns` includes the calls it made,
// `self_ns` does not. A recursive function's total counts each level.
struct CallStats {
    Symbol name;
    Symbol on;  // the {class} of a script handler; empty for a function
    Tier tier{};
    uint64_t calls = 0;
    uint64_t total_ns = 0;
    uint64_t self_ns = 0;
};

// One call, as the trace hook sees it: on entry `result` is null; on exit it is the call's
// result or error.
struct TraceEvent {
    const Array* command;
    uint32_t depth;  // 0 for a call made from C++
    const Expected<Node>* result;
};

// A function's signature described as data, in the reference's terms (baker.reference,
// docs/reference-json.md), for Context::declare. A parameter's `type` is a type name as the
// reference writes it ("int", "float", "symbol", "string", "array", "value", ...), its
// `kind` "value", "raw", "optional" or "rest", and `raw` whether its argument is passed
// unevaluated. The views need last only for the call.
struct ParamDescription {
    std::string_view type;
    std::string_view kind = "value";
    bool raw = false;
    // Baker's type of each value, as the reference writes them: what lets a type of the
    // game's own ("vec2") be checked without the game; and how many it takes.
    std::span<const std::string_view> values{};
    ValueCount count = ValueCount::Exact;
    // A list's element and length, as the reference's "element" and "length" give them:
    // what lets a list of the game's own type ("vec2") be checked without the game.
    ListElement element{};
};
struct OverloadDescription {
    std::span<const ParamDescription> params;
    std::string_view result = "value";
};

// A call in progress, on the C++ stack: the frames of a Context form a list from the
// innermost call out (Context::top_frame). Read-only, and valid only while the call runs.
struct CallFrame {
    const Array* command;  // the call as written: its head, file, and line
    const CallFrame* parent;
};

// Whether calls count steps for Context::set_step_budget: CMake's BAKER_STEP_BUDGET, on
// unless a game turns it off.
#if defined(BAKER_STEP_BUDGET) && !BAKER_STEP_BUDGET
inline constexpr bool kStepBudget = false;
#else
inline constexpr bool kStepBudget = true;
#endif

// A budget for one evaluation: Context::eval, Context::run, eval_request. The evaluation
// runs on at most `steps` steps, and on no more than the Context has left (steps_left()):
// what it spends comes off the Context's count too, so a budget for one mod's command nests
// inside a budget for the frame. When this budget is what runs out, the call fails with a
// Limit error and the step hook is not asked: it is a hard limit. When the Context's runs
// out first, the hook is asked as for any call. Either way the Context keeps what it had
// beyond this budget, so the next call runs.
//
// `atomic`: when the evaluation fails, for running out of steps or any other error, the
// script changes it made are undone, newest first, and the Context is as it was before it
// began: stores to variables no call of it bound, property and parameter values set on
// script objects and objects' loose parameters, objects it made with {new} (removed and
// destroyed) and its {delete}s (dropped), its {func}, {override}, {class} and {extend}
// definitions, and the tasks it spawned (cancelled); a task it cancels is cancelled when it
// succeeds. A native undoes its own changes through Args::on_rollback. What native code did
// to the host's own state, a typed property's setter included, stays the host's to undo.
// Without `atomic` nothing is recorded; with it each change records one entry, in storage
// the Context reuses. Atomic evaluations nest: an inner one that fails undoes only its own
// changes, and one that succeeds leaves them to the outer one.
struct EvalLimits {
    uint64_t steps = UINT64_MAX;  // Context::kUnlimitedSteps
    bool atomic = false;
};

class Context {
public:
    // Everything the Context keeps comes from `allocator`, which must outlive it.
    explicit Context(const Allocator& allocator = default_allocator());
    // The allocator it was given: everything it keeps comes from it.
    [[nodiscard]] const Allocator& allocator() const noexcept;
    ~Context();
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // --- Evaluation. ---

    // A Command runs its function, a Var reads its variable, anything else is itself.
    [[nodiscard]] Expected<Node> eval(const Node& node);
    // As eval, on at most `limits.steps` steps (EvalLimits).
    [[nodiscard]] Expected<Node> eval(const Node& node, const EvalLimits& limits);
    // Parses `text` and evaluates each top-level node in order, returning the last value
    // (Int 0 if there is none). The entry point for consoles and remote commands. The
    // text's tree is built in an arena from the Context's allocator: a value kept from the
    // result, or a {func} the text defined, keeps that arena, so the allocator must outlive
    // it as well as the Context.
    [[nodiscard]] Expected<Node> eval(std::string_view text, std::string_view name = "<eval>");
    // Runs a Config's #autorun commands (Config::autorun()) after a stack change: first it
    // restores every function and class handler the previous run_autorun's commands
    // defined or replaced, then it runs `commands` in order. So script a removed layer
    // defined is gone, and what it replaced (a native, a lower layer's, or nothing) is back.
    // A command that fails does not stop the rest; the failures are returned.
    [[nodiscard]] List<Error> run_autorun(std::span<const Node> commands);

    // --- Tasks (task.hpp). ---

    // The default Scheduler, from the Context's allocator; scripts call it `scheduler`.
    [[nodiscard]] Scheduler& scheduler();
    // The sync point: applies the removals ({delete}, remove()) made while a
    // Scheduler was ticking. tick() calls it at its end; a host that ticks several
    // Schedulers can call it once after them all.
    void sync();
    // Evaluates each node of `nodes` in order and returns the last value: runs a script.
    [[nodiscard]] Expected<Node> run(std::span<const Node> nodes);
    // As run, on at most `limits.steps` steps for all of `nodes` (EvalLimits).
    [[nodiscard]] Expected<Node> run(std::span<const Node> nodes, const EvalLimits& limits);

    // --- Functions. ---

    // Registers `f` under `name`. Parameter and return types are deduced from its
    // signature ("Native function binding"); a registration that would make an
    // overload set ambiguous is an error.
    template <class F>
    [[nodiscard]] Expected<FuncRef> func(Symbol name, F&& f) {
        using Sig = detail::signature_of<F>;
        return add_native(name,
                          detail::describe_native<F, typename Sig::result>(
                              std::forward<F>(f), static_cast<typename Sig::params*>(nullptr)));
    }
    [[nodiscard]] bool has_func(Symbol name) const noexcept;
    // Registers `name` from a description of its overloads rather than from a C++ callable:
    // what a tool that checks data without the game registers from the game's reference.
    // check() then treats a call to it as one to the function described, counting its
    // arguments and checking its literal arguments' types, and it is in the reference and in
    // check's demand like a native function; set its status and documentation on the
    // FuncRef. A call to it fails: it has no body. A type this Context cannot check, neither
    // one of Baker's nor one that a native function or method registered here takes, is an
    // error naming the function, and nothing is registered; so is an unknown kind.
    [[nodiscard]] Expected<FuncRef> declare(Symbol name,
                                            std::span<const OverloadDescription> overloads);
    // As declare, with a body the host builds at runtime (a function of an embedded
    // scripting language): check and the reference see the described parameters, and a call
    // runs `body`. When no parameter is raw, each argument is evaluated once and held to its
    // parameter's type before the body runs, as a native's would be, and the body reads them
    // from `Args` already evaluated; with a raw one, the body gets them as written and
    // evaluates what it needs.
    [[nodiscard]] Expected<FuncRef> declare(Symbol name,
                                            std::span<const OverloadDescription> overloads,
                                            const Callback<Expected<Node>(Args&)>& body);

    // --- Variables. ---

    // The variable `name`, created unset if new.
    [[nodiscard]] VarRef var(Symbol name);
    // A documented global: sets `name` to `initial` and lists it in the reference.
    // `doc` is for the reference: a shipping build does not keep it.
    VarRef global(Symbol name, Node initial, std::string_view doc = {}) {
        if constexpr (kShipping) return add_global(name, std::move(initial), {});
        return add_global(name, std::move(initial), doc);
    }

    // --- Objects (object.hpp: Object<T>, Binder<T>). ---

    // Adds `object`, named `name` if given, and returns an Object node referring to it. The
    // object removes itself when destroyed. A name must not be a function's or another
    // object's; an object can be in one Context at a time.
    [[nodiscard]] Expected<Node> add(ObjectBase& object, Symbol name = {});
    // During a Scheduler's tick, waits for the sync point.
    void remove(ObjectBase& object) noexcept;
    // The object `object` (an Object node) refers to; null if it was removed (weak).
    [[nodiscard]] ObjectBase* try_resolve(const Node& object) const noexcept;
    // As try_resolve, and of type T or derived from it.
    template <class T>
    [[nodiscard]] T* try_get(const Node& object) const noexcept;
    // Strong resolution: as try_get, but an error saying why ("the Person object was
    // removed", "the object is a Hero, not a Person").
    template <class T>
    [[nodiscard]] Expected<T*> get(const Node& object) const;
    // The object named `name`, as an Object node; Int 0 if there is none.
    [[nodiscard]] Node object(Symbol name) const noexcept;
    // Makes T known before any T is added: for {class T ...}, {new T}, and the reference.
    template <class T>
    void add_type();
    // The message registry: what C++ sends, for check and the reference. Registration only:
    // sending a message never reads it. add_message<M> registers message type M (object.hpp):
    // its name, its fields' types, `doc`, and that C++ sends it. Each typed handler (on<M>)
    // of a type this Context knows registers M too, and so does a type's Binder::sends.
    // Registering M again replaces its doc. A shipping build keeps no doc.
    template <class M>
    void add_message(std::string_view doc = {});
    // Declares that the host sends `name` from C++ without a message type: its own loop's
    // `call(object, "tick")`.
    void sends(Symbol name);
    // Sends {object method args...}: script handlers, then native methods, then the
    // methods every object has (object.hpp). With up to 8 arguments, a message's most
    // fields, the command comes from the Context's own, reused once warm; with more, each
    // call allocates one.
    [[nodiscard]] Expected<Node> call(const Node& object, Symbol method,
                                      std::span<const Node> args = {});
    template <class... A>
    [[nodiscard]] Expected<Node> call(const ObjectBase& object, Symbol method, A&&... args);

    // Nesting deeper than 1,000 calls, or than `bytes` of stack below the outermost call, is
    // a Limit error rather than a stack overflow. The default, 256 KB, is safe on any common
    // thread; release builds nest about 400 calls in it, debug builds fewer. Raise it on a
    // thread with a larger stack.
    void set_stack_budget(size_t bytes) noexcept;

    // The execution budget: every call (of a native or script function, or a message to an
    // object) spends one step, or a native's declared cost (FuncRef::cost) and what it spends
    // for its data (Args::spend), so the count is the same on every run of the same script,
    // as a replay or a headless simulation needs. Script has no loop that is not a call, so a
    // runaway {func} from a mod or a live overlay spends it too. When a call needs more than
    // is left, the hook, if set, is asked for more: it returns how many it grants (it may
    // check the time, or sample the call stack, as a profiler would), and too few end the
    // call with a Limit error naming the budget ("the step budget of 10000 ran out", grants
    // included), which unwinds as any error does. The hook sees steps_left(), what is left,
    // and its grant adds to a budget it sets; a call it makes cannot ask it again. Without a hook
    // the call fails at once. The steps left stay at 0 until set again, so the scripts that
    // follow fail too: set them once a frame, or before each command a console runs, or give
    // each evaluation its own budget (EvalLimits), which leaves the Context's count usable.
    // A Scheduler's tick stops there: the task that ran out has the error, and the tasks
    // after it run at the next tick, in order. The default, kUnlimitedSteps, is never
    // spent in practice. Inside an evaluation with EvalLimits, steps_left() is what that
    // evaluation may still spend, and set_step_budget sets the Context's count beneath it.
    // Costs a compare and a subtract a call; a build with BAKER_STEP_BUDGET off (kStepBudget false)
    // compiles the check out, and then set_step_budget and set_step_hook do nothing,
    // steps_left is kUnlimitedSteps and EvalLimits::steps is not enforced.
    static constexpr uint64_t kUnlimitedSteps = UINT64_MAX;
    using StepHook = uint64_t (*)(void* user, Context& ctx);
    void set_step_budget(uint64_t steps) noexcept;
    [[nodiscard]] uint64_t steps_left() const noexcept;
    void set_step_hook(StepHook hook, void* user = nullptr) noexcept;

    // --- Debugging. ---

    // The innermost call in progress; null when nothing is running. Follow `parent` out.
    [[nodiscard]] const CallFrame* top_frame() const noexcept;
    // The calls in progress, innermost first, as an error's stack records them.
    [[nodiscard]] List<StackEntry> backtrace() const;
    [[nodiscard]] StackEntry stack_entry(const CallFrame& frame) const;

    // --- Call statistics and tracing. Development aids: under BAKER_SHIPPING they are
    // compiled out, stats() is empty, and the switches do nothing. ---

    // Calls are always counted (one increment each). Timing them takes two clock reads per
    // call, so it waits for set_profiling(true).
    void set_profiling(bool on) noexcept;
    void set_time_source(TimeSource fn, void* user = nullptr) noexcept;
    // Every function and script handler called since the last reset, by self time, then
    // by calls. Reading allocates; counting does not.
    [[nodiscard]] List<CallStats> stats() const;
    void reset_stats() noexcept;
    // The script functions and handlers whose self time is at least `threshold_ns`: the
    // measured list of what to move to C++.
    [[nodiscard]] List<CallStats> hardening_candidates(uint64_t threshold_ns) const;

    // While on, every call is reported to the trace sink, on entry and on exit. By default
    // the sink prints each call to stderr, indented by depth.
    using TraceSink = void (*)(void* user, const TraceEvent& event);
    void trace(bool on) noexcept;
    void set_trace_sink(TraceSink sink, void* user) noexcept;

    // --- Notices: things worth saying that are not errors, such as a native function
    // replacing a script one. By default they go to stderr. ---
    using NoticeSink = void (*)(void* user, const Error& notice);
    void set_notice_sink(NoticeSink sink, void* user) noexcept;
    void notice(const Error& notice) const;

    // Makes a Context current on this thread for typed lookups in baker::data.
    class Scope {
    public:
        explicit Scope(Context& ctx) noexcept;
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        Context* previous_;
    };
    [[nodiscard]] static Context* current() noexcept;

    struct Impl;
    [[nodiscard]] Impl& impl() const noexcept { return *impl_; }

private:
    friend struct detail::ToolsAccess;
    [[nodiscard]] Expected<FuncRef> add_overload(Symbol name, detail::Overload overload);
    VarRef add_global(Symbol name, Node initial, std::string_view doc);
    // func(), out of line: everything a binding does but describe itself.
    [[nodiscard]] Expected<FuncRef> add_native(Symbol name, const detail::NativeDesc& native);
    void add_type(const detail::TypeRecord& type);
    void add_message_record(Symbol name, std::string_view type,
                            std::span<const detail::ParamInfo> fields, std::string_view doc);
    [[nodiscard]] Error resolve_error(const Node& object, std::string_view type) const;

    Impl* impl_;
};

// Writes the script calls in progress on this thread's current Context
// (Context::current), one line each, innermost first; nothing if there are none. For an
// assert handler or crash reporter to print beside the C++ stack. Allocates nothing.
void script_backtrace(TextSink out);

// Walks `trees` without evaluating anything and reports, located, every call to a
// registered function with the wrong number of arguments for every overload, or a literal
// argument of the wrong type where the signature fixes one; plus the demand report, and the
// subtrees repeated across `trees` (find_repeats). Calls to functions defined by {func} in
// the checked trees count as registered. Unregistered heads, arguments that are commands or
// variables, and unevaluated or rest parameters are not checked: their types are unknown
// until run. Accumulates into `report`, so one report can cover many calls; repetition is
// found within one call, so give it every file to compare.
//
// Given `options.packs`, the session that loaded the trees, it also applies the one-way
// rule to calls: a call, in a pack's file, to a script function defined in a
// softer pack's file is a warning, once per pack and function; and each pack that declares
// (owners ...) with fewer than two is a finding. The #shape forms the session read are
// checked with the trees, so a rule's calls are demand too.
void check(std::span<const Array* const> trees, const Context& ctx, CheckReport& report,
           const CheckOptions& options = {});
void check(const Array& tree, const Context& ctx, CheckReport& report,
           const CheckOptions& options = {});
[[nodiscard]] CheckReport check(const Array& tree, const Context& ctx,
                                const CheckOptions& options = {});
// Checks a Config's data as it loads: its merged tree, and the #autorun commands of its
// enabled layers, which are not in the tree (so a {func} an #autorun defines is seen
// too), with the Config's read session as `packs` unless options give one. `extra` adds
// trees checked alongside, such as scenarios. The merged tree is also held to the tweaks
// the Config binds (check_tweaks), into tweak_errors and tweak_warnings.
void check(const Config& cfg, const Context& ctx, CheckReport& report,
           const CheckOptions& options = {}, std::span<const Array* const> extra = {});
// For Config::add_validator (the same type as Config::Validator): checks the merged root
// after every merge, and each candidate layer, and reports check's errors and one-way
// warnings through the Config's warning handler; the demand report, repeats, and
// findings are for tools. Without `options.packs`, the stack's session is the packs. `ctx`
// and `options.packs` must outlive the Config's use of it. Silent without a warning handler.
// It reads the Context, which is single-threaded: add it without ValidatorOptions::any_thread.
[[nodiscard]] Callback<void(const ValidatorStack& stack, const Callback<void(const Error&)>& warn)>
check_validator(const Context& ctx, const CheckOptions& options = {});

// Evaluates one line from a tool and writes one line of JSON (schema baker.reply/1.3,
// docs/reply-json.md). A request is (ID {command}), its ID an int, symbol or string that
// the reply echoes; any other line is evaluated whole, with a null id, as eval(text) would.
// The reply holds the result's printed form ("text", the authority) and a JSON projection
// of it ("value"), or the error with its script stack, and the steps the request spent
// ("steps"). The request runs within `limits` (EvalLimits), atomic if they say so. Never
// fails: a line that does not parse gets an error reply.
void eval_request(Context& ctx, std::string_view line, TextSink reply,
                  const EvalLimits& limits = {});

// --- Template definitions. ---

namespace detail {
// Whether argument `n` is read as written, not evaluated first: a literal, or anything once
// the arguments are evaluated. A command, a [property] or a $variable is evaluated.
// The test is made for a number too: leaving it to the read saved 14 instructions and made
// {add $x 1} 24% slower, a read that must fail first.
[[nodiscard]] constexpr bool evaluated_first(Type t) noexcept {
    return t == Type::Command || t == Type::Property || t == Type::Var;
}
template <class T>
[[nodiscard]] constexpr bool read_as_written(const Node& n, bool evaluated) noexcept {
    return evaluated || !evaluated_first(n.type());
}
}  // namespace detail

template <class T>
Expected<T> Args::get(size_t i) const {
    // The common case: a literal that converts.
    if (i < size_) {
        const Node& n = base_[i];
        if (detail::read_as_written<T>(n, evaluated_)) {
            T out{};
            if (Values(std::span<const Node>(&n, 1), command_).read(0, out)) return out;
        }
    }
    return get_slow<T>(i);
}

template <class T>
bool Args::read_into(size_t i, T& out, Expected<Node>& error) const {
    if (i < size_) {
        const Node& n = base_[i];
        if (detail::read_as_written<T>(n, evaluated_))
            if (Values(std::span<const Node>(&n, 1), command_).read(0, out)) return true;
    }
    return read_slow(i, out, error);
}

template <class T>
bool Args::read_slow(size_t i, T& out, Expected<Node>& error) const {
    auto r = get_slow<T>(i);
    if (!r) {
        error = Unexpected(std::move(r).error());
        return false;
    }
    out = std::move(*r);
    return true;
}

template <class T>
Expected<T> Args::get_slow(size_t i) const {
    static constexpr detail::ConvertInfo kInfo = detail::convert_info<T>();
    if (i >= size_) return Unexpected(type_error(i, Node(), kInfo.name));
    const Node* n = base_ + i;
    Node value;
    if (!evaluated_ && detail::evaluated_first(n->type())) {
        auto r = eval_node(*n);
        if (!r) return Unexpected(std::move(r).error());
        value = std::move(*r);
        n = &value;
    }
    T out{};
    if (!Values(std::span<const Node>(n, 1), command_).read(0, out))
        return Unexpected(type_error(i, *n, std::is_same_v<T, Node> ? "value" : kInfo.name));
    if constexpr (std::is_same_v<T, std::string_view>)
        if (n == &value) keep(std::move(value));
    return out;
}

}  // namespace baker
