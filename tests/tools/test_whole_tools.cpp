// Whole fields in the tools: a field a #shape marks (@whole) is one row to
// layer_effect, diff and explain, its children the row's values, and the layout of an
// expression is a list's.
#include <doctest.h>
#include <baker/config.hpp>
#include <baker/parse.hpp>
#include <baker/std_interop.hpp>
#include <baker/tools/format.hpp>
#include <baker/tools/layers.hpp>

#include "ok.hpp"

#include <string>
#include <vector>

using namespace baker;
using baker::test::ok;

namespace {

const char* const kRules = "#shape (rule (cond any (@whole)) (other any))\n";

std::string values_text(const RowValues& values) {
    std::string s;
    for (size_t i = 0; i < values.size(); ++i) s += (i ? " | " : "") + to_string(values[i]);
    return s;
}

}  // namespace

TEST_CASE("layer_effect shows a whole field as one row, its children the values") {
    Config cfg({.tweaks = nullptr});
    REQUIRE(cfg.push_layer_text("rules", kRules));
    REQUIRE(cfg.push_layer_text("base", "(rule (cond (all a (not b))) (other (all a)))"));
    REQUIRE(cfg.push_layer_text("mod", "(rule (cond (any c) d (@desc \"x\")) (other (any c)))"));
    const auto effect = ok(tools::layer_effect(cfg, "mod"));
    std::vector<std::string> got;
    for (const LayerEffectEntry& e : effect) {
        std::string s(e.path->view());
        s += ": " + values_text(e.values);
        if (e.below) s += " / " + values_text(*e.below);
        got.push_back(s);
    }
    // The whole field is one row, with what it replaced; its metadata a row of its own; the
    // undeclared field's rows are its keys.
    CHECK(got == std::vector<std::string>{"rule.cond: (any c) | d / (all a (not b))",
                                          "rule.cond.@desc: \"x\"", "rule.other.any: c"});
}

TEST_CASE("diff compares a whole field as one value") {
    Config cfg({.tweaks = nullptr});
    REQUIRE(cfg.push_layer_text("rules", kRules));
    REQUIRE(cfg.push_layer_text("a", "(rule (cond (all a (not b))))"));
    REQUIRE(cfg.push_layer_text("b", "(rule (cond (all a (not c))))"));
    const auto d = ok(tools::diff(cfg, "a", "b"));
    REQUIRE(d.size() == 1);
    CHECK(d[0].path.str() == "rule.cond");
    REQUIRE(d[0].a);
    REQUIRE(d[0].b);
    CHECK(values_text(*d[0].a) == "(all a (not b))");
    CHECK(values_text(*d[0].b) == "(all a (not c))");
    // The same expression in both: no row.
    REQUIRE(cfg.set_layer_text("b", "(rule (cond (all a (not b))))"));
    CHECK(ok(tools::diff(cfg, "a", "b")).empty());
}

TEST_CASE("explain shows each layer's whole field, the top one winning") {
    Config cfg({.tweaks = nullptr});
    REQUIRE(cfg.push_layer_text("rules", kRules));
    REQUIRE(cfg.push_layer_text("base", "(rule (cond (all a (not b))))"));
    REQUIRE(cfg.push_layer_text("mod", "(rule (cond (any c d)))"));
    const auto e = ok(tools::explain(cfg, Path("rule.cond")));
    REQUIRE(e.size() == 2);
    CHECK(e[0].layer.str() == "base");
    CHECK(values_text(e[0].values) == "(all a (not b))");
    CHECK(e[0].standing == tools::Standing::Shadowed);
    CHECK(e[1].layer.str() == "mod");
    CHECK(values_text(e[1].values) == "(any c d)");
    CHECK(e[1].standing == tools::Standing::Wins);
}

TEST_CASE("an expression is laid out as a list is") {
    // format lays every array out alike: a whole field needs nothing of its own.
    std::string expr, list;
    const char* long_expr =
        "(gate (when (all (lit torch_room) (not (wet floor)) (any (key red) (key blue) (key "
        "green) (key yellow)))))\n";
    const char* long_list =
        "(gate (when (all (lit torch_room) (not (wet floor)) (any (key red) (key blue) (key "
        "green) (key yellow)))))\n";
    (void)tools::format_text("#shape (gate (when any (@whole)))\n" + std::string(long_expr),
                             string_out(expr), {.layout = {.indent = 2, .width = 60}});
    (void)tools::format_text("#shape (gate (when any))\n" + std::string(long_list),
                             string_out(list), {.layout = {.indent = 2, .width = 60}});
    CHECK(expr.substr(expr.find('\n')) == list.substr(list.find('\n')));
}
