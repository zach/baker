// Whole fields in the merge: a field a #shape marks (@whole) is replaced by the layer
// that restates it, under the rules declared below that layer, at every merge site.
#include <doctest.h>
#include <baker/config.hpp>
#include <baker/image.hpp>
#include <baker/parse.hpp>
#include <baker/project.hpp>
#include <baker/std_interop.hpp>
#include <baker/write.hpp>

#include "dev_only.hpp"
#include "ok.hpp"
#include "temp_dir.hpp"

#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

using namespace baker;
using baker::test::ok;

namespace {

const char* const kRules = "#shape (rule (cond any (@whole)) (other any))\n";

// The array at a '/'-separated path of tags, or null.
const Array* find(const Array& root, std::string_view path) {
    const Array* a = &root;
    while (a && !path.empty()) {
        const size_t slash = path.find('/');
        a = a->try_find(Symbol(path.substr(0, slash)));
        path = slash == std::string_view::npos ? std::string_view() : path.substr(slash + 1);
    }
    return a;
}

// A Config of text layers, bottom to top.
struct Stack {
    Config cfg{{.tweaks = nullptr}};
    explicit Stack(std::initializer_list<std::pair<const char*, std::string>> layers) {
        for (const auto& [name, text] : layers) REQUIRE(cfg.push_layer_text(name, text));
    }
    [[nodiscard]] std::string at(std::string_view path) const {
        const Array* a = find(*cfg.root(), path);
        return a ? to_string(*a) : std::string("<none>");
    }
};

}  // namespace

TEST_CASE("a restated expression replaces the one below, not merges into it") {
    Stack s{{"rules", kRules},
            {"base", "(rule (cond (all a (not b))))"},
            {"mod", "(rule (cond (any c d)))"}};
    CHECK(s.at("rule/cond") == "(cond (any c d))");
    // Without the rule, the expression merges as a record would.
    Stack plain{{"base", "(rule (cond (all a (not b))))"}, {"mod", "(rule (cond (any c d)))"}};
    CHECK(plain.at("rule/cond") == "(cond (all a (not b)) (any c d))");
}

TEST_CASE("an undeclared field merges by tag as before, beside a whole one") {
    Stack s{{"rules", kRules},
            {"base", "(rule (other (all a)) (cond (all a)))"},
            {"mod", "(rule (other (any b)) (cond (any b)))"}};
    CHECK(s.at("rule/other") == "(other (all a) (any b))");
    CHECK(s.at("rule/cond") == "(cond (any b))");
    // A field of that name under another tag is not the shape's.
    Stack elsewhere{
        {"rules", kRules}, {"base", "(gate (cond (all a)))"}, {"mod", "(gate (cond (any b)))"}};
    CHECK(elsewhere.at("gate/cond") == "(cond (all a) (any b))");
}

BAKER_DEV_TEST_CASE("a rule declared by layer k governs the layers above k, not k or below") {
    Stack s{{"one", "(rule (cond (all a)))"},
            {"two", std::string(kRules) + "(rule (cond (any b)))"},
            {"three", "(rule (cond (not c)))"}};
    CHECK(s.at("rule/cond") == "(cond (not c))");
    REQUIRE(s.cfg.set_layer_enabled("three", false));
    // Layer two declared the rule and wrote the field: its own merge is not governed.
    CHECK(s.at("rule/cond") == "(cond (all a) (any b))");
}

BAKER_DEV_TEST_CASE("scratch obeys the rules of every layer") {
    Stack s{{"rules", kRules}, {"base", "(rule (cond (all a (not b))))"}};
    Ref<Array> any = ok(read_string("(any c d)", "v.dta"));
    REQUIRE(s.cfg.set(Path("rule.cond"), std::span<const Node>(any->nodes())));
    s.cfg.apply_edits();
    CHECK(s.at("rule/cond") == "(cond (any c d))");
}

TEST_CASE("metadata of a whole field merges key by key") {
    Stack s{{"rules", kRules},
            {"base", "(rule (cond (all a) (@desc \"kept\") (@kind expr)))"},
            {"mod", "(rule (cond (any b) (@kind other)))"}};
    CHECK(s.at("rule/cond") == "(cond (any b) (@desc \"kept\") (@kind other))");
}

TEST_CASE("#remove, #append and #drop on a whole field") {
    const auto with = [](const char* layer) {
        Stack s{{"rules", kRules}, {"base", "(rule (cond (all a) (not b)))"}, {"mod", layer}};
        return s.at("rule/cond");
    };
    CHECK(with("(rule (cond #remove))") == "<none>");
    CHECK(with("(rule (cond #append (any z)))") == "(cond (all a) (not b) (any z))");
    CHECK(with("(rule (cond #drop (all a)))") == "(cond (not b))");
    // A verb deeper inside a whole field resolves against nothing, as in a new key.
    CHECK(with("(rule (cond (all #append x)))") == "(cond (all x))");
}

TEST_CASE("a typed list of records marked whole is restated in its new order") {
    const char* shapes =
        "#shape (reward_item (item symbol))\n#shape (quest (reward (list reward_item) (@whole)))\n";
    Stack s{{"rules", shapes},
            {"base", "(quest (reward (reward_item (item gold)) (reward_item (item gem))))"},
            {"mod", "(quest (reward (reward_item (item gem)) (reward_item (item gold))))"}};
    CHECK(s.at("quest/reward") == "(reward (reward_item (item gem)) (reward_item (item gold)))");
    Stack more{{"rules", shapes},
               {"base", "(quest (reward (reward_item (item gold))))"},
               {"mod", "(quest (reward #append (reward_item (item gem))))"}};
    CHECK(more.at("quest/reward") == "(reward (reward_item (item gold)) (reward_item (item gem)))");
}

TEST_CASE("a keyed shape at a path governs its records' whole fields there only") {
    const char* shapes = "#shape (trigger (@at quests * triggers) (@keyed) (when any (@whole)))\n";
    Stack s{{"rules", shapes},
            {"base", "(quests (q1 (triggers (t1 (when (all a))))))\n(notes (t1 (when (all a))))"},
            {"mod", "(quests (q1 (triggers (t1 (when (any b))))))\n(notes (t1 (when (any b))))"}};
    CHECK(s.at("quests/q1/triggers/t1/when") == "(when (any b))");
    CHECK(s.at("notes/t1/when") == "(when (all a) (any b))");
}

TEST_CASE("a whole field of a shape that is another field's type is whole where it is reached") {
    // `condition` is reached only as the type of a quest rule's `when` and of its list
    // `alts`, and through `book`'s `rule` field, a record of `rule` by its tag.
    const char* shapes =
        "#shape (condition (expr any (@whole)) (all (list condition)))\n"
        "#shape (rule (@at quests) (@keyed) (when condition) (alts (list condition)))\n"
        "#shape (book (rule rule))\n";
    Stack s{{"rules", shapes},
            {"base",
             "(quests (q1 (when (expr (all a b))) (alts (x (expr (all c))) (y (expr (not d))))))\n"
             "(book (rule (when (expr (all e)))))\n"
             "(loose (when (expr (all f))))"},
            {"mod",
             "(quests (q1 (when (expr (any z))) (alts (x (expr (any w))))))\n"
             "(book (rule (when (expr (any v)))))\n"
             "(loose (when (expr (any u))))"}};
    CHECK(s.at("quests/q1/when/expr") == "(expr (any z))");
    CHECK(s.at("quests/q1/alts/x/expr") == "(expr (any w))");
    CHECK(s.at("quests/q1/alts/y/expr") == "(expr (not d))");
    CHECK(s.at("book/rule/when/expr") == "(expr (any v))");
    // Not a place the type reaches: merged by tag.
    CHECK(s.at("loose/when/expr") == "(expr (all f) (any u))");
}

TEST_CASE("a recursive shape type is followed once, and the stack still merges") {
    // `condition` holds itself; the rules reach its first level under `when`.
    const char* shapes =
        "#shape (condition (expr any (@whole)) (inner condition))\n"
        "#shape (rule (when condition))\n";
    Stack s{{"rules", shapes},
            {"base", "(rule (when (expr (all a)) (inner (expr (all b)))))"},
            {"mod", "(rule (when (expr (any c)) (inner (expr (any d)))))"}};
    CHECK(s.at("rule/when/expr") == "(expr (any c))");
    CHECK(s.at("rule/when/inner/expr") == "(expr (all b) (any d))");
}

TEST_CASE("a layer pushed disabled declares no rules") {
    Stack s{{"base", "(rule (cond (all a)))"}};
    REQUIRE(s.cfg.push_layer_text("rules", kRules, {.enabled = false}));
    REQUIRE(s.cfg.push_layer_text("mod", "(rule (cond (any b)))"));
    CHECK(s.at("rule/cond") == "(cond (all a) (any b))");
    // Its forms are still read: another layer's (@when) or a toggle may enable it.
    Stack on{
        {"base", "(rule (cond (all a)))"}, {"rules", kRules}, {"mod", "(rule (cond (any b)))"}};
    CHECK(on.at("rule/cond") == "(cond (any b))");
}

BAKER_DEV_TEST_CASE(
    "toggling a layer off takes its rules out of the merge, and on puts them back") {
    Stack s{{"rules", kRules},
            {"base", "(rule (cond (all a)) (other (all a)))"},
            {"mod", "(rule (cond (any b)))"}};
    CHECK(s.at("rule/cond") == "(cond (any b))");
    REQUIRE(s.cfg.set_layer_enabled("rules", false));
    CHECK(s.at("rule/cond") == "(cond (all a) (any b))");
    REQUIRE(s.cfg.set_layer_enabled("rules", true));
    CHECK(s.at("rule/cond") == "(cond (any b))");
    // A rule two layers declare holds while either is enabled.
    Stack two{{"rules", kRules},
              {"again", kRules},
              {"base", "(rule (cond (all a)))"},
              {"mod", "(rule (cond (any b)))"}};
    REQUIRE(two.cfg.set_layer_enabled("rules", false));
    CHECK(two.at("rule/cond") == "(cond (any b))");
    REQUIRE(two.cfg.set_layer_enabled("again", false));
    CHECK(two.at("rule/cond") == "(cond (all a) (any b))");
    // A layer's (when ...) condition is the same toggle.
    Stack when{{"base", "(rule (cond (all a)))"}};
    REQUIRE(when.cfg.push_layer_text("rules", kRules, {.when = "STRICT"}));
    REQUIRE(when.cfg.push_layer_text("mod", "(rule (cond (any b)))"));
    CHECK(when.at("rule/cond") == "(cond (all a) (any b))");
    const std::string_view strict[] = {"STRICT"};
    REQUIRE(when.cfg.set_defines(strict));
    CHECK(when.at("rule/cond") == "(cond (any b))");
    // A check against the stack merges under the enabled layers' rules only.
    REQUIRE(s.cfg.set_layer_enabled("rules", false));
    std::string seen;
    s.cfg.add_validator(
        [&](const ValidatorStack& stack, const Callback<void(const Error&)>&) {
            if (const Array* a = find(stack.root, "rule/cond")) seen = to_string(*a);
        },
        {.any_thread = true});
    REQUIRE(ok(s.cfg.check_layer_text("hotfix", "(rule (cond (not c)))")).ok());
    CHECK(seen == "(cond (all a) (any b) (not c))");
    const LayerChecker checker = s.cfg.checker();
    REQUIRE(ok(checker.check_text("hotfix", "(rule (cond (not x)))")).ok());
    CHECK(seen == "(cond (all a) (any b) (not x))");
}

TEST_CASE("a cached layer and the stack image give the tree the text gives") {
    test::TempDir dir;
    const std::string rules =
        dir.write("rules.dta", std::string(kRules) + "(rule (cond (all a (not b))))\n");
    const std::string mod = dir.write("mod.dta", "(rule (cond (any c d)))\n");
    std::string text_tree, image;
    {
        Config text({.tweaks = nullptr});
        REQUIRE(text.push_layer("rules", rules));
        REQUIRE(text.push_layer("mod", mod));
        text_tree = to_string(*text.root());
        CHECK(find(*text.root(), "rule/cond")->size() == 2);  // (cond (any c d))
        const Symbol contract[] = {Symbol("rules"), Symbol("mod")};
        REQUIRE(write_stack_image(text, contract, string_out(image)));
    }
    // Through caches: the second Config replays each layer's.
    const std::string caches = dir.path("cache");
    (void)dir.write("cache/.keep", "");
    for (int pass = 0; pass < (kShipping ? 0 : 2); ++pass) {  // shipping writes no cache
        Config cached({.edit_mode = false, .tweaks = nullptr, .cache_dir = caches});
        REQUIRE(cached.push_layer("rules", rules));
        REQUIRE(cached.push_layer("mod", mod));
        CHECK(to_string(*cached.root()) == text_tree);
    }
    const std::string path = dir.write("game.datb", image);
    Config shipped({.tweaks = nullptr, .stack_image = path});
    std::vector<ProjectLayer> layers;
    for (const auto& [name, file] : {std::pair<const char*, std::string>{"rules", rules},
                                     std::pair<const char*, std::string>{"mod", mod}}) {
        ProjectLayer l;
        l.name = Symbol(name);
        l.path = Symbol(std::string_view(file));
        layers.push_back(l);
    }
    REQUIRE(ok(shipped.push_image_layers({layers.data(), layers.size()})) == 2);
    CHECK(to_string(*shipped.root()) == text_tree);
    // A layer above the image's obeys the rules the image's layer declared.
    REQUIRE(shipped.push_layer_text("over", "(rule (cond (not e)))"));
    CHECK(to_string(*find(*shipped.root(), "rule/cond")) == "(cond (not e))");
}

TEST_CASE("a candidate's check merges it under the rules below its place") {
    Stack s{{"rules", kRules}, {"base", "(rule (cond (all a (not b))))"}};
    std::string seen;
    s.cfg.add_validator(
        [&](const ValidatorStack& stack, const Callback<void(const Error&)>&) {
            if (const Array* a = find(stack.root, "rule/cond")) seen = to_string(*a);
        },
        {.any_thread = true});
    REQUIRE(ok(s.cfg.check_layer_text("mod", "(rule (cond (any c d)))")).ok());
    CHECK(seen == "(cond (any c d))");
    // A checker, which keeps the rules above the stack it was made from.
    const LayerChecker checker = s.cfg.checker();
    REQUIRE(ok(checker.check_text("mod", "(rule (cond (not x)))")).ok());
    CHECK(seen == "(cond (not x))");
}

BAKER_DEV_TEST_CASE("promote merges the stack under the source under the rules") {
    test::TempDir dir;
    Config cfg({.edit_mode = true, .tweaks = nullptr});
    REQUIRE(cfg.push_layer(
        "rules", dir.write("rules.dta", std::string(kRules) + "(rule (cond (all a)) (n 1))\n")));
    REQUIRE(cfg.push_layer("mid", dir.write("mid.dta", "(rule (cond (any b)))\n")));
    REQUIRE(cfg.push_layer("top", dir.write("top.dta", "(rule (n 2))\n")));
    CHECK(to_string(*find(*cfg.root(), "rule/cond")) == "(cond (any b))");
    // promote merges the stack under the source with the source on top, under the rules.
    auto report = cfg.promote("mid", "top");
    REQUIRE(report);
    CHECK(to_string(*find(*cfg.root(), "rule/cond")) == "(cond (any b))");
}

// --- The tools. ---

TEST_CASE("a check shows a whole field as one row, and warns of no fold inside one") {
    Stack s{{"rules", kRules}, {"base", "(rule (cond (all a) (all b)) (other (all a) (all b)))"}};
    const LayerReport r =
        ok(s.cfg.check_layer_text("mod", "(rule (cond (all c) (any d) (any e)) (other (all c)))"));
    REQUIRE(r.ok());
    std::vector<std::string> rows;
    for (const LayerEffectEntry& e : r.effect) {
        std::string row(e.path->view());
        for (const Node& v : e.values.nodes()) row += " " + to_string(v);
        if (e.below) {
            row += " /";
            for (const Node& v : e.below->nodes()) row += " " + to_string(v);
        }
        rows.push_back(row);
    }
    CHECK(rows == std::vector<std::string>{"rule.cond (all c) (any d) (any e) / (all a) (all b)",
                                           "rule.other.all c / a"});
    // The undeclared field's list folds, and is warned of; the whole field's is its value. A
    // fold warning is for the tools: a shipping build gives none.
    std::vector<std::string> warned;
    for (const Error& w : r.warnings) warned.emplace_back(w.path());
    if constexpr (!kShipping) CHECK(warned == std::vector<std::string>{"rule.other.all"});
    if constexpr (kShipping) CHECK(warned.empty());
}

BAKER_DEV_TEST_CASE("config.set sets a whole field whole, and refuses a path inside one") {
    Stack s{{"rules", kRules}, {"base", "(rule (cond (all a (not b))) (other (all a)))"}};
    const auto inside = s.cfg.set(Path("rule.cond.all"), Node(int64_t{1}));
    REQUIRE_FALSE(inside);
    CHECK(std::string(inside.error().message()) ==
          "'rule/cond/all' is inside 'cond', which is one value ((@whole)): set 'cond' whole");
    CHECK_FALSE(s.cfg.set("rule.cond.all.not", Node(int64_t{1})));
    // An undeclared field's keys are set as before.
    CHECK(s.cfg.set("rule.other.all", Node(Symbol("z"))));
    Ref<Array> any = ok(read_string("(any c d)", "v.dta"));
    REQUIRE(s.cfg.set(Path("rule.cond"), std::span<const Node>(any->nodes())));
    s.cfg.apply_edits();
    CHECK(s.at("rule/cond") == "(cond (any c d))");
    CHECK(s.at("rule/other") == "(other (all z))");
}

BAKER_DEV_TEST_CASE("write-back writes a whole field whole, and refuses a path inside one") {
    test::TempDir dir;
    Config cfg({.edit_mode = true, .tweaks = nullptr});
    REQUIRE(cfg.push_layer("rules", dir.write("rules.dta", kRules)));
    REQUIRE(cfg.push_layer("base",
                           dir.write("base.dta", "(rule (cond (all a (not b)) (@desc \"d\")))\n")));
    Ref<Array> any = ok(read_string("(any c d) e", "v.dta"));
    REQUIRE(cfg.set(Path("rule.cond"), std::span<const Node>(any->nodes())));
    REQUIRE(ok(cfg.write_back(Path("rule.cond"))).refused.empty());
    CHECK(dir.read("base.dta") == "(rule (cond (any c d) e (@desc \"d\")))\n");
    CHECK(to_string(*find(*cfg.root(), "rule/cond")) == "(cond (any c d) e (@desc \"d\"))");
    const auto inside = cfg.write_back_to(Path("rule.cond.any"), "base");
    REQUIRE_FALSE(inside);
    CHECK(std::string(inside.error().message()).find("is inside 'cond', which is one value") !=
          std::string::npos);
}

BAKER_DEV_TEST_CASE("promote writes a whole field whole") {
    test::TempDir dir;
    Config cfg({.edit_mode = true, .tweaks = nullptr});
    REQUIRE(cfg.push_layer("rules", dir.write("rules.dta", kRules)));
    REQUIRE(cfg.push_layer("base", dir.write("base.dta", "(rule (cond (all a (not b))))\n")));
    REQUIRE(cfg.push_layer("mod", dir.write("mod.dta", "(rule (cond (any c) (all d)))\n")));
    auto report = cfg.promote("mod", "base");
    REQUIRE(report);
    CHECK(report->refused.empty());
    CHECK(dir.read("base.dta") == "(rule (cond (any c) (all d)))\n");
    REQUIRE(cfg.set_layer_enabled("mod", false));
    CHECK(to_string(*find(*cfg.root(), "rule/cond")) == "(cond (any c) (all d))");
}
