// cost_bound: the most steps a call can spend, before it runs, in the run-time count's units.
#include <doctest.h>
#include <baker/parse.hpp>
#include <baker/script.hpp>
#include <baker/std_interop.hpp>
#include <baker/tools/reference.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "ok.hpp"

using namespace baker;
using baker::test::ok;

namespace {

// The first node of `text`, kept alive with its tree.
struct Parsed {
    Ref<Array> tree;
    const Node& node() const { return (*tree)[0]; }
};
Parsed parse(std::string_view text, std::string_view file = "bound.dta") {
    return {ok(read_string(text, file))};
}

CostBound bound(const Context& ctx, std::string_view text) {
    const Parsed p = parse(text);
    return cost_bound(ctx, p.node());
}

// What evaluating `text` spends, from a budget large enough; 0 where steps are not counted
// (BAKER_STEP_BUDGET off), where it is still evaluated.
uint64_t spent(Context& ctx, std::string_view text) {
    const Parsed p = parse(text);
    ctx.set_step_budget(1'000'000'000);
    (void)ok(ctx.eval(p.node()));
    const uint64_t s = kStepBudget ? 1'000'000'000 - ctx.steps_left() : 0;
    ctx.set_step_budget(Context::kUnlimitedSteps);
    return s;
}

// The bound, which must hold, and on straight-line code be exact.
void exact(Context& ctx, std::string_view text, uint64_t steps) {
    INFO(text);
    const CostBound b = bound(ctx, text);
    REQUIRE(b.bounded);
    CHECK(b.steps == steps);
    const uint64_t s = spent(ctx, text);
    if constexpr (kStepBudget) CHECK(s == steps);
}

}  // namespace

TEST_CASE("the bound of each kind of node, and the count agrees on straight-line code") {
    Context ctx;
    exact(ctx, "1", 0);
    exact(ctx, "(a list {never run})", 0);  // a literal list is not evaluated
    exact(ctx, "{+ 1 2}", 1);
    exact(ctx, "{+ {* 2 3} {- 4 1}}", 3);
    ok(ctx.eval("{set $x 2}"));
    exact(ctx, "$x", 0);
    exact(ctx, "{+ $x {* $x 3}}", 2);
    exact(ctx, "{set $y {+ $x 1}}", 2);
    exact(ctx, "{do (($a {+ 1 1}) $b) {set $b $a} {+ $a $b}}", 4);
    exact(ctx, "{and {< 1 2} {> 3 2}}", 3);
    // {if}: the condition and the larger branch.
    const CostBound i = bound(ctx, "{if {< $x 3} {+ 1 2} {+ {+ 1 2} 3}}");
    REQUIRE(i.bounded);
    CHECK(i.steps == 1 + 1 + 2);
    CHECK(spent(ctx, "{if {< $x 3} {+ 1 2} {+ {+ 1 2} 3}}") <= i.steps);
    // A definition costs its call: the body is not run.
    exact(ctx, "{func add3 ($a $b $c) {+ $a {+ $b $c}}}", 1);
    // A script function: its call, its arguments, its body.
    exact(ctx, "{add3 1 {+ 1 1} 3}", 1 + 1 + 2);
    exact(ctx, "{func twice ($n) {add3 $n $n 0} {add3 $n 0 0}}", 1);
    exact(ctx, "{twice 4}", 1 + 2 * 3);
    // By name, as a call with no arguments.
    ok(ctx.eval("{func five () {+ 2 3}}"));
    const CostBound by_name = cost_bound(ctx, Symbol("five"));
    REQUIRE(by_name.bounded);
    CHECK(by_name.steps == 2);
}

TEST_CASE("natives: declared costs, evaluates_once, cost_unbounded, raw arguments") {
    Context ctx;
    ok(ctx.func("path_find", [](int64_t n) { return n; })).cost(40);
    exact(ctx, "{path_find {+ 1 2}}", 41);
    // A native taking raw arguments is unbounded unless it declares what it evaluates.
    ok(ctx.func("repeat", [](Args a) -> Expected<Node> {
        for (int i = 0; i < 3; ++i)
            if (auto r = a.eval(0); !r) return r;
        return Node();
    }));
    const CostBound raw = bound(ctx, "{repeat {+ 1 2}}");
    CHECK_FALSE(raw.bounded);
    CHECK(raw.why.message() ==
          "'repeat' takes its arguments unevaluated and declares no bound "
          "(FuncRef::evaluates_once, FuncRef::cost)");
    CHECK(raw.why.file() == "bound.dta");
    ok(ctx.func("first", [](Args a) { return a.eval(0); })).evaluates_once();
    exact(ctx, "{first {+ 1 2}}", 2);
    ok(ctx.func("walker", [](Raw<Node> n) { return n.eval(); })).cost(5);  // a cost will do
    exact(ctx, "{walker {+ 1 2}}", 6);
    ok(ctx.func("sort_all", [] { return 0; })).cost_unbounded();
    const CostBound u = bound(ctx, "{+ 1 {sort_all}}");
    CHECK_FALSE(u.bounded);
    CHECK(u.why.message() == "'sort_all' declares no bound (FuncRef::cost_unbounded)");
    // Baker's built-ins declare: none of these is unbounded.
    for (const char* text :
         {"{if 1 2 3}", "{set $v 1}", "{do 1}", "{+= $v 1}", "{< 1 2 3}", "{or 0 1}", "{not 0}"})
        CHECK(bound(ctx, text).bounded);
}

TEST_CASE("recursion, an unknown name, and a bound past 2^63 are unbounded, with the reason") {
    Context ctx;
    ok(ctx.eval("{func fib ($n) {if {< $n 2} $n {+ {fib {- $n 1}} {fib {- $n 2}}}}}", "fib.dta"));
    CostBound b = bound(ctx, "{fib 10}");
    CHECK_FALSE(b.bounded);
    CHECK(b.why.message() == "'fib' calls itself");
    CHECK(b.why.file() == "fib.dta");
    CHECK(b.why.code() == ErrorCode::Limit);
    ok(ctx.eval(
        "{func ping ($n) {pong $n}} {func pong ($n) {relay $n}} {func relay ($n) {ping $n}}"));
    b = bound(ctx, "{ping 1}");
    CHECK_FALSE(b.bounded);
    CHECK(b.why.message() == "'ping' calls itself, through 'pong', 'relay'");
    b = bound(ctx, "{+ 1 {nosuch 2}}");
    CHECK_FALSE(b.bounded);
    CHECK(b.why.message() == "'nosuch' is not defined");
    CHECK(b.why.code() == ErrorCode::NotFound);
    CHECK_FALSE(cost_bound(ctx, Symbol("nosuch")).bounded);
    // Each level calls the one below twice, from a native of cost 2^32 - 1: memoized, so the
    // walk is linear, and the sum saturates.
    ok(ctx.func("huge", [] { return 0; })).cost(UINT32_MAX);
    std::string defs = "{func l0 () {huge} {huge}}";
    for (int i = 1; i <= 33; ++i)
        defs += " {func l" + std::to_string(i) + " () {l" + std::to_string(i - 1) + "} {l" +
                std::to_string(i - 1) + "}}";
    ok(ctx.eval(defs));
    CHECK(cost_bound(ctx, Symbol("l20")).bounded);
    b = cost_bound(ctx, Symbol("l33"));
    CHECK_FALSE(b.bounded);
    CHECK(b.why.message() == "the bound passes 2^63 steps");
}

TEST_CASE("messages: a known class's handler or method, a computed object's largest") {
    Context ctx;
    ok(
        ctx.eval("{class Turret (hit ($p) {+ $p 1}) (repair () {+ 1 {+ 2 3}})}"
                 "{class Crate (hit ($p) {+ $p {+ 1 {+ 2 {+ 3 4}}}})}"
                 "{new Turret t1} {new Crate c1}"));
    exact(ctx, "{t1 hit 2}", 1 + 1);
    exact(ctx, "{c1 hit 2}", 1 + 4);
    exact(ctx, "{t1 type}", 1);
    // Computed at run time: the largest handler of that name in any class.
    ok(ctx.eval("{set $a {new Turret}} {set $b {new Crate}}"));
    const CostBound b = bound(ctx, "{{if 1 $a $b} hit 2}");
    REQUIRE(b.bounded);
    CHECK(b.steps == 1 + 1 + 4);  // the head's if, the message, Crate's hit
    CHECK(spent(ctx, "{{if 1 $a $b} hit 2}") <= b.steps);
    exact(ctx, "{$b hit 2}", 1 + 4);
    // A task's body runs later, on its own count: the message spends its evaluated arguments.
    exact(ctx, "{scheduler delay_task {+ 1 1} {+ 1 {+ 2 3}}}", 1 + 1);
    exact(ctx, "{scheduler thread_task {+ 1 2} {wait_tick} {+ 3 4}}", 1);
    exact(ctx, "{scheduler interp_task $fade 0 {+ 1 1} {+ 1 2}}", 1 + 1);
}

TEST_CASE("the trees' definitions stand over the Context's, as check reads them") {
    Context ctx;
    ok(ctx.eval("{func helper () 1}"));
    const Parsed mod = parse(
        "{func helper () {+ 1 {+ 2 3}}} {class Npc (talk () {helper})}"
        "{new Npc n1}",
        "mod.dta");
    const Array* trees[] = {mod.tree.get()};
    const Parsed call = parse("{helper}");
    CostBound b = cost_bound(ctx, call.node(), {}, trees);
    REQUIRE(b.bounded);
    CHECK(b.steps == 1 + 2);
    CHECK(cost_bound(ctx, call.node()).steps == 1);  // the Context's own
    const Parsed send = parse("{n1 talk}");
    b = cost_bound(ctx, send.node(), {}, trees);
    REQUIRE(b.bounded);
    CHECK(b.steps == 1 + 1 + 2);
}

TEST_CASE("a function declared from the reference bounds as the game's native does") {
    Context game;
    ok(game.func("path_find", [](int64_t n) { return n; })).cost(40);
    ok(game.func("once", [](Args a) { return a.eval(0); })).evaluates_once();
    ok(game.func("sort_all", [] { return 0; })).cost_unbounded();
    std::string json;
    tools::write_reference_json(game, string_out(json));
    CHECK(json.find(R"("name": "path_find", "tier": "native")") != std::string::npos);
    CHECK(json.find(R"("cost": 40)") != std::string::npos);
    CHECK(json.find(R"("cost": null)") != std::string::npos);
    CHECK(json.find(R"("evaluates_once": true)") != std::string::npos);
    // A tool declares them from the reference, with their costs, and gets the same bounds.
    Context tool;
    static constexpr ParamDescription kInt[] = {{.type = "int"}};
    static constexpr ParamDescription kRest[] = {{.type = "values...", .kind = "rest"}};
    const OverloadDescription one_int[] = {{kInt}}, rest[] = {{kRest}}, none[] = {{}};
    ok(tool.declare("path_find", one_int)).cost(40);
    ok(tool.declare("once", rest, [](Args& a) { return a.eval(0); })).evaluates_once();
    ok(tool.declare("sort_all", none)).cost_unbounded();
    for (const char* text : {"{path_find {+ 1 2}}", "{once {+ 1 2}}", "{sort_all}"}) {
        INFO(text);
        const CostBound g = bound(game, text), t = bound(tool, text);
        CHECK(g.bounded == t.bounded);
        CHECK(g.steps == t.steps);
    }
}

TEST_CASE("check's costs: each script function the trees define, in the text and the JSON") {
    Context ctx;
    const Parsed tree = parse(
        "{func small ($a) {+ $a 1}}\n"
        "{func loop ($n) {if {> $n 0} {loop {- $n 1}} 0}}\n"
        "{func both () {small 1} {small 2}}",
        "lib.dta");
    CheckReport report;
    check(*tree.tree, ctx, report, {.costs = true});
    REQUIRE(report.costs.size() == 3);
    CHECK(report.costs[0].name == "small");
    CHECK(report.costs[0].bound.bounded);
    CHECK(report.costs[0].bound.steps == 2);
    CHECK(report.costs[0].line == 1);
    CHECK(report.costs[1].name == "loop");
    CHECK_FALSE(report.costs[1].bound.bounded);
    CHECK(report.costs[1].bound.why.message() == "'loop' calls itself");
    CHECK(report.costs[2].bound.steps == 1 + 2 * 2);
    std::string text;
    write(report, string_out(text));
    CHECK(text.find("cost: 'small' (lib.dta:1): at most 2 steps\n") != std::string::npos);
    CHECK(text.find("cost: 'loop' (lib.dta:2): unbounded: baker: 'loop' calls itself") !=
          std::string::npos);
    std::string json;
    tools::write_json(report, string_out(json));
    CHECK(json.find(R"({"name": "small", "file": "lib.dta", "line": 1, "bounded": true, )"
                    R"("steps": 2, "why": null})") != std::string::npos);
    CHECK(json.find(R"({"name": "loop", "file": "lib.dta", "line": 2, "bounded": false, )"
                    R"("steps": null, "why": {"code": "limit", "file": "lib.dta", "line": 2, )"
                    R"("message": "'loop' calls itself"}})") != std::string::npos);
    // Without the option, none.
    CheckReport plain;
    check(*tree.tree, ctx, plain);
    CHECK(plain.costs.empty());
}

TEST_CASE("the stacks' metric tests: the bound is what they spend") {
    // Each (pass {...}) of every stack's metrics: straight-line code over $value. One that
    // calls the game's own natives, which this Context lacks, is unbounded for that reason.
    Context ctx;
    ok(ctx.eval("{set $value 10}"));
    size_t seen = 0;
    // The game stacks are in the development tree only: a released tree has none to bound.
    const std::filesystem::path stacks = std::filesystem::path(BAKER_SOURCE_DIR) / "stacks";
    std::error_code ec;
    if (!std::filesystem::is_directory(stacks, ec)) return;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(stacks)) {
        if (entry.path().extension() != ".dta" ||
            entry.path().parent_path().filename() != "metrics")
            continue;
        std::ifstream in(entry.path());
        std::stringstream text;
        text << in.rdbuf();
        const Ref<Array> tree = ok(read_string(text.str(), entry.path().filename().string()));
        for (const Node& n : tree->nodes()) {
            const Array* metric = n.try_array();
            const Array* pass = metric ? metric->try_find(Symbol("pass")) : nullptr;
            if (!pass || pass->size() != 2 || (*pass)[1].type() != Type::Command) continue;
            const CostBound b = cost_bound(ctx, (*pass)[1]);
            INFO(entry.path().string());
            if (!b.bounded) {
                CHECK(b.why.code() == ErrorCode::NotFound);
                continue;
            }
            if constexpr (kStepBudget) {
                ctx.set_step_budget(1000);
                (void)ok(ctx.eval((*pass)[1]));
                CHECK(1000 - ctx.steps_left() == b.steps);
                ctx.set_step_budget(Context::kUnlimitedSteps);
            }
            ++seen;
        }
    }
    CHECK(seen > 10);
}
