// An atomic evaluation (EvalLimits::atomic): on failure, each script change it made is undone,
// newest first; on success, all of them stay.
#include <doctest.h>
#include <baker/config.hpp>
#include <baker/object.hpp>
#include <baker/parse.hpp>
#include <baker/script.hpp>
#include <baker/std_interop.hpp>
#include <baker/task.hpp>
#include <baker/tools/console.hpp>

#include "alloc_counter.hpp"
#include "ok.hpp"

#include <string>
#include <vector>

using namespace baker;
using baker::test::ok;

namespace {

struct Unit : Object<Unit> {
    int64_t hp = 10;
    static void bind(Binder<Unit>& b) { b.property("hp", &Unit::hp); }
};

// Parsed once, kept alive with its tree.
struct Parsed {
    Ref<Array> tree;
    const Node& node() const { return (*tree)[0]; }
    std::span<const Node> nodes() const { return tree->nodes(); }
};
Parsed parse(std::string_view text) {
    return {ok(read_string(text, "atomic.dta"))};
}

// `text` atomically, which must fail; with a small `steps`, by running out of them.
Error failing(Context& ctx, std::string_view text, uint64_t steps = UINT64_MAX) {
    const Parsed p = parse(text);
    auto r = ctx.run(p.nodes(), {.steps = steps, .atomic = true});
    REQUIRE_FALSE(r);
    return r.error();
}

Node value(Context& ctx, std::string_view text) {
    return ok(ctx.eval(text));
}

int64_t integer(Context& ctx, std::string_view text) {
    return value(ctx, text).try_int().value_or(-999);
}

// Each change of `changes`, undone both after an ordinary error and after a Limit.
const char* const kEndings[] = {"{not_defined}", "{func spin () {spin}} {spin}"};

}  // namespace

TEST_CASE("a store to a variable is undone; one a call of the evaluation bound is its own") {
    for (const char* ending : kEndings) {
        INFO(ending);
        Context ctx;
        ok(ctx.eval("{set $g 1} {func bump ($x) {set $x 5} {set $g {+ $g $x}}}"));
        const std::string text = std::string("{set $g 2} {set $fresh 3} {bump 1} ") + ending;
        failing(ctx, text, std::string(ending).find("spin") != std::string::npos ? 50 : UINT64_MAX);
        CHECK(integer(ctx, "$g") == 1);
        CHECK_FALSE(ctx.var("fresh").is_set());  // unset again
        CHECK_FALSE(ctx.var("x").is_set());      // the call's binding is gone
    }
}

TEST_CASE("a store from inside a call to a variable bound outside the evaluation is undone") {
    // A native running an atomic evaluation while its own caller has $x bound.
    Context ctx;
    REQUIRE(ctx.func("inner", [](Args a) -> Expected<Node> {
        const Parsed p = parse("{set $x 9} {not_defined}");
        CHECK_FALSE(a.context().run(p.nodes(), {.atomic = true}));
        return a.eval(0);
    }));
    ok(ctx.eval("{func outer ($x) {inner $x}}"));
    CHECK(integer(ctx, "{outer 4}") == 4);
}

TEST_CASE("properties and parameters set on objects are undone, or removed if new") {
    for (const char* ending : kEndings) {
        INFO(ending);
        Context ctx;
        ctx.add_type<Unit>();
        Unit u;
        ok(ctx.add(u, "u"));
        ok(
            ctx.eval("{class Crate (open () {set [state] open} {set [loot] 3})}"
                     "{new Crate c (state shut)} {u set mood calm}"));
        const std::string text =
            std::string("{c open} {u set mood angry} {u set fresh 1} ") + ending;
        failing(ctx, text, std::string(ending).find("spin") != std::string::npos ? 50 : UINT64_MAX);
        CHECK(value(ctx, "{c get state}").try_sym() == Symbol("shut"));
        CHECK_FALSE(ctx.eval("{c get loot}"));
        CHECK(value(ctx, "{u get mood}").try_sym() == Symbol("calm"));
        CHECK_FALSE(ctx.eval("{u get fresh}"));
    }
}

TEST_CASE("a native object's typed property is the host's: an atomic evaluation leaves it") {
    Context ctx;
    ctx.add_type<Unit>();
    Unit u;
    ok(ctx.add(u, "u"));
    failing(ctx, "{u set hp 3} {not_defined}");
    CHECK(u.hp == 3);
}

TEST_CASE("objects {new} made are removed, and {delete}s dropped") {
    for (const char* ending : kEndings) {
        INFO(ending);
        Context ctx;
        ok(ctx.eval("{class Crate (open () 1)} {new Crate old}"));
        const std::string text = std::string("{new Crate made} {new Crate} {delete old} ") + ending;
        failing(ctx, text, std::string(ending).find("spin") != std::string::npos ? 50 : UINT64_MAX);
        CHECK(ctx.object("made").type() == Type::Int);  // no such object
        CHECK(ctx.object("old").type() == Type::Object);
        CHECK(integer(ctx, "{old open}") == 1);
    }
}

TEST_CASE("definitions are restored: {func}, {override}, {class}, {extend}") {
    for (const char* ending : kEndings) {
        INFO(ending);
        Context ctx;
        ctx.add_type<Unit>();
        Unit u;
        ok(ctx.add(u, "u"));
        REQUIRE(ctx.func("native", [] { return int64_t{7}; }));
        ok(ctx.eval("{func kept () 1} {class Crate (open () 1)}"));
        const std::string text = std::string(
                                     "{func kept () 2} {func added () 3} {override native () 8}"
                                     "{class Crate (open () 2)} {class Added (x () 1)}"
                                     "{extend Unit (shout () loud)} ") +
                                 ending;
        failing(ctx, text, std::string(ending).find("spin") != std::string::npos ? 50 : UINT64_MAX);
        CHECK(integer(ctx, "{kept}") == 1);
        CHECK_FALSE(ctx.eval("{added}"));
        CHECK(integer(ctx, "{native}") == 7);
        CHECK(integer(ctx, "{{new Crate} open}") == 1);
        CHECK_FALSE(ctx.eval("{new Added}"));  // no such class
        CHECK_FALSE(ctx.eval("{u shout}"));
        CHECK_FALSE(ctx.eval("{spin}"));  // the ending's own definition is gone too
    }
}

TEST_CASE("tasks it spawned are cancelled; one it cancels is cancelled only if it succeeds") {
    Context ctx;
    const int64_t before = integer(ctx, "{scheduler delay_task 5 1}");
    const auto running = [&ctx](int64_t h) {
        return ctx.scheduler().running(TaskHandle{static_cast<uint64_t>(h)});
    };
    REQUIRE(running(before));
    ok(ctx.eval("{set $before " + std::to_string(before) + "}"));
    // Spawned, then a cancel that never happens: the spawn is cancelled, the cancel dropped.
    failing(ctx, "{set $made {scheduler delay_task 1 1}} {scheduler cancel $before} {not_defined}");
    CHECK(running(before));
    CHECK(ctx.scheduler().stats().live == 1);
    // A cancel waits for the evaluation's end.
    const Parsed p = parse("{scheduler cancel $before} 1");
    auto r = ctx.run(p.nodes(), {.atomic = true});
    REQUIRE(r);
    CHECK_FALSE(running(before));
}

TEST_CASE("Args::on_rollback: undone if it fails, released if it succeeds, at once outside") {
    Context ctx;
    std::vector<std::string> calls;
    REQUIRE(ctx.func("change", [&calls](Args a) -> Expected<Node> {
        const Symbol what = a.raw(0).try_sym().value_or(Symbol());
        struct Note {
            std::vector<std::string>* calls;
            std::string what;
        };
        a.on_rollback(
            [](void* user, bool undo) {
                auto* n = static_cast<Note*>(user);
                n->calls->push_back((undo ? "undo " : "keep ") + n->what);
                delete n;  // NOLINT: the test's own
            },
            new Note{&calls, std::string(what.str())});  // NOLINT
        return Node(what);
    }));
    failing(ctx, "{change a} {change b} {not_defined}");
    CHECK(calls == std::vector<std::string>{"undo b", "undo a"});
    calls.clear();
    ok(ctx.run(parse("{change c}").nodes(), {.atomic = true}));
    CHECK(calls == std::vector<std::string>{"keep c"});
    calls.clear();
    ok(ctx.eval("{change d}"));
    CHECK(calls == std::vector<std::string>{"keep d"});
}

TEST_CASE("a success keeps every change") {
    Context ctx;
    ok(ctx.eval("{class Crate (open () 1)} {new Crate old} {set $g 1}"));
    ok(ctx.run(parse("{set $g 2} {new Crate made} {func added () 3} {old set lid 1}").nodes(),
               {.atomic = true}));
    CHECK(integer(ctx, "$g") == 2);
    CHECK(ctx.object("made").type() == Type::Object);
    CHECK(integer(ctx, "{added}") == 3);
    CHECK(integer(ctx, "{old get lid}") == 1);
}

TEST_CASE("nested: an inner failure undoes its own changes; an outer one undoes both") {
    Context ctx;
    REQUIRE(ctx.func("nested", [](Args a) -> Expected<Node> {
        const Parsed p = parse(a.raw(0).try_sym() == Symbol("fail") ? "{set $in 2} {not_defined}"
                                                                    : "{set $in 2}");
        auto r = a.context().run(p.nodes(), {.atomic = true});
        return Node(int64_t{r ? 1 : 0});
    }));
    ok(ctx.eval("{set $in 1} {set $out 1}"));
    // The inner fails, the outer goes on and succeeds.
    ok(ctx.run(parse("{set $out 2} {nested fail}").nodes(), {.atomic = true}));
    CHECK(integer(ctx, "$in") == 1);
    CHECK(integer(ctx, "$out") == 2);
    // The inner succeeds, the outer fails: both undone.
    ok(ctx.eval("{set $out 1}"));
    failing(ctx, "{set $out 3} {nested ok} {not_defined}");
    CHECK(integer(ctx, "$in") == 1);
    CHECK(integer(ctx, "$out") == 1);
}

TEST_CASE("a request runs atomically when its limits say so") {
    Context ctx;
    ok(ctx.eval("{set $g 1}"));
    std::string reply;
    eval_request(ctx, "(1 {do {set $g 2} {not_defined}})", string_out(reply), {.atomic = true});
    CHECK(reply.find(R"("ok":false)") != std::string::npos);
    CHECK(integer(ctx, "$g") == 1);
    eval_request(ctx, "(2 {do {set $g 2} {not_defined}})", string_out(reply));
    CHECK(integer(ctx, "$g") == 2);
}

TEST_CASE("an atomic evaluation allocates nothing once warm") {
    Context ctx;
    ok(ctx.eval("{class Crate (open () {set [state] open})} {new Crate c} {set $g 1}"));
    // A failure builds its error, which allocates; the journal itself does not, so a
    // warm success records and forgets its changes in storage kept from the last.
    const Parsed fail = parse("{set $g 2} {c open} {c set lid 1} {not_defined}");
    const Parsed pass = parse("{set $g 2} {c open} {c set lid 1}");
    for (int k = 0; k < 3; ++k) {
        CHECK_FALSE(ctx.run(fail.nodes(), {.atomic = true}));
        CHECK(ctx.run(pass.nodes(), {.atomic = true}));
    }
    if (!test::counting_allocations()) return;
    int failed = 0;
    test::AllocationScope scope;
    for (int k = 0; k < 100; ++k) failed += !ctx.run(pass.nodes(), {.atomic = true});
    const size_t count = scope.count();
    CHECK(count == 0);
    CHECK(failed == 0);
}

TEST_CASE("config.set registers its undo: the path's scratch value, or none") {
    if constexpr (!kShipping) {
        Config cfg({.tweaks = nullptr});
        REQUIRE(cfg.push_layer_text("base", "(speed 1) (hp 10)"));
        Context ctx;
        REQUIRE(tools::bind_config_tools(ctx, cfg));
        ok(ctx.eval("{config.set speed 2}"));
        failing(ctx, "{config.set speed 3} {config.set hp 20} {not_defined}");
        CHECK(cfg.get<int64_t>(Path("speed")).value_or(0) == 2);  // the scratch value before
        CHECK(cfg.get<int64_t>(Path("hp")).value_or(0) == 10);    // out of scratch again
        CHECK(cfg.unsaved().size() == 1);
        ok(ctx.run(parse("{config.set hp 30}").nodes(), {.atomic = true}));
        CHECK(cfg.get<int64_t>(Path("hp")).value_or(0) == 30);
    }
}
