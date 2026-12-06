// (@whole) fields: the shape metadata, and the merge rules the session reads straight
// from the #shape forms, which must agree with shape::Set's flags. White-box: the rules are
// internal to baker::data (src/data/whole.hpp).
#include <doctest.h>
#include <baker/cache.hpp>
#include <baker/parse.hpp>
#include <baker/shape.hpp>
#include <baker/std_interop.hpp>

#include "data/session.hpp"
#include "data/whole.hpp"
#include "ok.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace baker;
using baker::test::ok;

namespace {

// A rule spelled for comparison: "^" for a path from the root, the path's tags joined by
// "/", and the field: "^quests/*/triggers/* when", or "trigger when" for a tag anywhere.
std::string spelled(const std::vector<std::string>& path, bool anchored, Symbol field) {
    std::string s = anchored ? "^" : "";
    for (size_t i = 0; i < path.size(); ++i) s += (i ? "/" : "") + path[i];
    return s + " " + std::string(field.str());
}

std::vector<std::string> session_rules(const LoadSession& session) {
    std::vector<std::string> out;
    if (const detail::WholeRules* rules = detail::SessionAccess::whole_rules(session))
        for (const detail::WholeRule& r : rules->rules) {
            std::vector<std::string> path;
            for (const Symbol t : r.path) path.emplace_back(t.str());
            out.push_back(spelled(path, r.anchored, r.field));
        }
    std::sort(out.begin(), out.end());
    return out;
}

// The places a shape of the Set governs, found independently of the session's rules: its own
// place, and the places of each field of another shape whose type it is, with the field's
// tag (and any tag, for a list of it); a shape the walk is inside adds nothing.
struct Place {
    std::vector<std::string> path;
    bool anchored = false;
};
void places_of(const shape::Set& set, const shape::Shape& s, std::vector<Symbol>& inside,
               std::vector<Place>& out) {
    Place own;
    for (const Symbol a : s.at) own.path.emplace_back(a.str());
    own.path.emplace_back(s.keyed ? "*" : std::string(s.name.str()));
    own.anchored = s.keyed || !s.at.empty();
    out.push_back(own);
    inside.push_back(s.name);
    for (const shape::Shape& p : set.shapes()) {
        if (std::find(inside.begin(), inside.end(), p.name) != inside.end()) continue;
        for (const shape::Field& g : p.fields) {
            const bool list = g.type == shape::Type::List && g.element == shape::Type::Shape;
            if (g.whole || (g.type != shape::Type::Shape && !list) || g.shape != s.name) continue;
            std::vector<Place> outer;
            places_of(set, p, inside, outer);
            for (Place& q : outer) {
                q.path.emplace_back(g.name.str());
                if (list) q.path.emplace_back("*");
                out.push_back(q);
            }
        }
    }
    inside.pop_back();
}

std::vector<std::string> set_rules(const shape::Set& set) {
    std::vector<std::string> out;
    for (const shape::Shape& s : set.shapes()) {
        std::vector<Place> places;
        std::vector<Symbol> inside;
        bool any = false;
        for (const shape::Field& f : s.fields) any = any || f.whole;
        if (any) places_of(set, s, inside, places);
        for (const shape::Field& f : s.fields)
            if (f.whole)
                for (const Place& p : places) out.push_back(spelled(p.path, p.anchored, f.name));
    }
    std::sort(out.begin(), out.end());
    return out;
}

// The session's rules and the Set's flags, for the shapes `session` read.
void agree(const LoadSession& session, const std::string& what) {
    shape::Set set;
    shape::Report report;
    set.add(session, report);
    INFO(what);
    CHECK(session_rules(session) == set_rules(set));
}

bool has(const List<Error>& list, std::string_view part) {
    return std::any_of(list.begin(), list.end(), [&](const Error& e) {
        return to_string(e).find(part) != std::string::npos;
    });
}

const char* const kTrigger =
    "#shape (reward_item (item symbol) (count int))\n"
    "#shape (trigger (@at quests * triggers) (@keyed)\n"
    "   (when any (@whole))\n"
    "   (reward (list reward_item) (@whole))\n"
    "   (cooldown float))\n";

}  // namespace

TEST_CASE("(@whole) is metadata on any field type, read and stored") {
    LoadSession session;
    (void)ok(read_string(std::string(kTrigger) + "#shape (counter (n int (@whole)) (m int))\n",
                         "t.dta", session));
    shape::Set set;
    shape::Report report;
    set.add(session, report);
    CHECK(report.errors.empty());
    const shape::Shape* t = set.find("trigger");
    REQUIRE(t);
    CHECK(t->field("when")->whole);
    CHECK(t->field("when")->type == shape::Type::Any);
    CHECK(t->field("reward")->whole);
    CHECK(t->field("reward")->type == shape::Type::List);
    CHECK_FALSE(t->field("cooldown")->whole);
    CHECK(set.find("counter")->field("n")->whole);
    CHECK_FALSE(set.find("counter")->field("m")->whole);
    CHECK_FALSE(set.find("reward_item")->field("item")->whole);
}

TEST_CASE("(@whole) takes nothing") {
    LoadSession session;
    (void)ok(read_string("#shape (s (x any (@whole yes)))", "t.dta", session));
    shape::Set set;
    shape::Report report;
    set.add(session, report);
    CHECK(has(report.errors, "field 'x' is (@whole), which takes nothing"));
}

TEST_CASE("a whole field in a view is (@view no)") {
    const auto view_errors = [](std::string_view text) {
        LoadSession session;
        (void)ok(read_string(text, "t.dta", session));
        shape::Set set;
        shape::Report report;
        set.add(session, report);
        REQUIRE(report.errors.empty());
        (void)shape::view_shapes(set, {}, report);
        return report.errors;
    };
    CHECK(has(view_errors("#shape (s (@view) (when int (@whole)))"),
              "field 'when' of shape 's' is (@whole)"));
    CHECK(view_errors("#shape (s (@view) (when int (@whole) (@view no)) (n int))").empty());
}

TEST_CASE("a softer pack may not add (@whole) to a harder pack's field") {
    LoadSession session;
    session.set_pack_levels({"game", "mod"});
    (void)ok(read_string("#pack (core (level game))\n#shape (rule (when any) (then any (@whole)))",
                         "core.dta", session));
    (void)ok(
        read_string("#pack (mod (level mod) (requires core))\n"
                    "#shape (rule (when any (@whole)) (then any) (extra any (@whole)))",
                    "mod.dta", session));
    shape::Set set;
    shape::Report report;
    set.add(session, report);
    CHECK(has(report.warnings, "'when' is declared by a harder pack"));
    CHECK_FALSE(set.find("rule")->field("when")->whole);
    // Restated without (@whole), a whole field stays whole: there is nothing to drop.
    CHECK(set.find("rule")->field("then")->whole);
    // A field the softer pack declares first is its own.
    CHECK(set.find("rule")->field("extra")->whole);
    CHECK(session_rules(session) == set_rules(set));
    CHECK(session_rules(session) == std::vector<std::string>{"rule extra", "rule then"});

    // A harder pack's (@whole) on a softer pack's field is the harder pack's to add.
    LoadSession up;
    up.set_pack_levels({"game", "mod"});
    (void)ok(read_string("#pack (mod (level mod))\n#shape (r (when any))", "mod.dta", up));
    (void)ok(
        read_string("#pack (core (level game))\n#shape (r (when any (@whole)))", "core.dta", up));
    agree(up, "harder after softer");
    CHECK(session_rules(up) == std::vector<std::string>{"r when"});
}

TEST_CASE("the rules follow the shape's place as declarations combine") {
    LoadSession session;
    (void)ok(read_string("#shape (trigger (when any))\n", "a.dta", session));
    CHECK(detail::SessionAccess::whole_rules(session) == nullptr);
    (void)ok(read_string("#shape (trigger (when any (@whole)))\n", "b.dta", session));
    CHECK(session_rules(session) == std::vector<std::string>{"trigger when"});
    // A later (@at ...) and (@keyed), with no (@whole) in the form, move the rule.
    (void)ok(read_string("#shape (trigger (@at quests * triggers) (@keyed))\n", "c.dta", session));
    CHECK(session_rules(session) == std::vector<std::string>{"^quests/*/triggers/* when"});
    agree(session, "combined");
    // Dotted paths split as the shape library splits them.
    LoadSession dotted;
    (void)ok(read_string("#shape (t (@at quests.*.triggers) (@keyed) (when any (@whole)))\n",
                         "d.dta", dotted));
    CHECK(session_rules(dotted) == std::vector<std::string>{"^quests/*/triggers/* when"});
    agree(dotted, "dotted");
}

TEST_CASE("the rules follow shapes used as field types, in either order, cycles once") {
    const char* const condition =
        "#shape (condition (expr any (@whole)) (all (list condition)) (neg condition))\n";
    const char* const users =
        "#shape (rule (@at rules) (@keyed) (when condition) (alts (list condition)))\n"
        "#shape (book (rule rule))\n";
    const std::vector<std::string> want{"^rules/*/alts/* expr", "^rules/*/when expr",
                                        "book/rule/alts/* expr", "book/rule/when expr",
                                        "condition expr"};
    for (const bool first : {true, false}) {
        LoadSession s;
        (void)ok(read_string(first ? condition : users, "a.dta", s));
        (void)ok(read_string(first ? users : condition, "b.dta", s));
        INFO("condition first " << first);
        CHECK(session_rules(s) == want);
        agree(s, "nested");
    }
    // Two shapes that hold each other: each reached once through the other.
    LoadSession pair;
    (void)ok(read_string("#shape (a (b b) (v any (@whole)))\n#shape (b (a a) (w any (@whole)))\n",
                         "p.dta", pair));
    CHECK(session_rules(pair) == std::vector<std::string>{"a v", "a/b w", "b w", "b/a v"});
    agree(pair, "pair");
    // A whole field of a shape type is replaced: the shape's own whole fields add no place
    // under it.
    LoadSession inside;
    (void)ok(read_string("#shape (c (x any (@whole)))\n#shape (r (when c (@whole)))\n", "i.dta",
                         inside));
    CHECK(session_rules(inside) == std::vector<std::string>{"c x", "r when"});
    agree(inside, "inside");
    // A later form that gives a field a shape type moves the rules, though it marks nothing.
    LoadSession later;
    (void)ok(read_string("#shape (c (x any (@whole)))\n#shape (r (when int))\n", "l.dta", later));
    CHECK(session_rules(later) == std::vector<std::string>{"c x"});
    (void)ok(read_string("#shape (r (when c))\n", "m.dta", later));
    CHECK(session_rules(later) == std::vector<std::string>{"c x", "r/when x"});
}

TEST_CASE("a session marks (@whole) whether or not a rule came of it") {
    LoadSession plain;
    (void)ok(read_string("#shape (unit (hp int))\n", "u.dta", plain));
    CHECK_FALSE(detail::SessionAccess::whole_marked(plain));
    LoadSession refused;
    refused.set_pack_levels({"game", "mod"});
    (void)ok(read_string("#pack (core (level game))\n#shape (r (when any))", "core.dta", refused));
    (void)ok(read_string("#pack (mod (level mod) (requires core))\n#shape (r (when any (@whole)))",
                         "mod.dta", refused));
    CHECK(detail::SessionAccess::whole_rules(refused) == nullptr);
    CHECK(detail::SessionAccess::whole_marked(refused));
}

TEST_CASE("a session without (@whole) holds no rules; sessions copied share them") {
    LoadSession plain;
    (void)ok(read_string("#shape (unit (hp int) (tags (list symbol)))\n", "u.dta", plain));
    CHECK(detail::SessionAccess::whole_rules(plain) == nullptr);
    LoadSession ruled;
    (void)ok(read_string(kTrigger, "t.dta", ruled));
    const LoadSession copy = ruled;
    REQUIRE(detail::SessionAccess::whole_rules(ruled));
    CHECK(detail::SessionAccess::whole_rules(copy) == detail::SessionAccess::whole_rules(ruled));
    // A form that touches no rule keeps the same rules.
    LoadSession more = ruled;
    (void)ok(read_string("#shape (other (x int))\n", "o.dta", more));
    CHECK(detail::SessionAccess::whole_rules(more) == detail::SessionAccess::whole_rules(ruled));
}

TEST_CASE("the shape walk checks a whole field by its type and does not enter it") {
    const auto checked = [](const std::string& text) {
        LoadSession session;
        const Ref<Array> tree = ok(read_string(text, "w.dta", session));
        shape::Set set;
        shape::Report report;
        set.add(session, report);
        REQUIRE(report.errors.empty());
        shape::check(*tree, set, report);
        return report;
    };
    // `all` is a shape by its tag; inside the expression, `all` is an operator, not one.
    const char* const by_tag = "#shape (all (x int))\n";
    const std::string data = "(rule (cond (all a b) (all (x nope))))\n";
    const auto open = checked(std::string(by_tag) + "#shape (rule (cond any))\n" + data);
    CHECK_FALSE(open.ok());  // without (@whole), the walk checks each (all ...)
    const auto whole = checked(std::string(by_tag) + "#shape (rule (cond any (@whole)))\n" + data);
    CHECK(whole.ok());
    CHECK(whole.warnings.empty());
    // A keyed shape at a path inside a whole field governs nothing there.
    const auto keyed = checked(
        "#shape (op (@at rule cond) (@keyed) (n int))\n#shape (rule (cond any (@whole)))\n"
        "(rule (cond (all (n x))))\n");
    CHECK(keyed.ok());
    CHECK(keyed.warnings.empty());
    // The type still holds: a whole list of records is checked element by element.
    const auto typed = checked(
        "#shape (item (n int))\n#shape (quest (reward (list item) (@whole)))\n"
        "(quest (reward (gold (n 1)) (gem (n two))))\n");
    REQUIRE(typed.errors.size() == 1);
    CHECK(to_string(typed.errors[0]).find("'n' is symbol, not int") != std::string::npos);
}

TEST_CASE("a cache keeps the rules: its replay records the forms again") {
    for (const bool drop : {false, true}) {
        LoadSession s;
        s.record_for_cache = true;
        const Ref<Array> root = ok(read_string(
            std::string(kTrigger) + "(quests (q1 (triggers (t1 (when (all a (not b)))))))\n",
            "q.dta", s));
        s.drop_metadata = drop;
        std::string bytes;
        REQUIRE(write_cache(*root, string_out(bytes), &s));
        LoadSession back;
        (void)ok(read_cache_bytes(bytes, "q.datb", back));
        INFO("drop_metadata " << drop);
        CHECK(session_rules(back) == session_rules(s));
        CHECK(session_rules(back).size() == 2);
    }
}

TEST_CASE("the session's rules agree with shape::Set for every shape in the tests and stacks") {
    // Each file that declares a #shape, read alone; a file that needs its project (packs,
    // includes) and does not read alone is skipped, and enough must read.
    namespace fs = std::filesystem;
    size_t read = 0, ruled = 0;
    for (const char* dir : {"tests", "stacks", "examples"}) {
        // The game stacks are in the development tree only: a released tree has the rest.
        const fs::path root = fs::path(BAKER_SOURCE_DIR) / dir;
        std::error_code ec;
        if (!fs::is_directory(root, ec)) continue;
        for (const auto& e : fs::recursive_directory_iterator(root)) {
            if (!e.is_regular_file() || e.path().extension() != ".dta") continue;
            std::ifstream in(e.path());
            std::stringstream text;
            text << in.rdbuf();
            if (text.str().find("#shape") == std::string::npos) continue;
            LoadSession session;
            session.set_pack_levels({"engine", "game", "dlc", "mod", "user"});
            if (!read_file(e.path().string(), session)) continue;
            ++read;
            ruled += detail::SessionAccess::whole_rules(session) ? 1 : 0;
            agree(session, e.path().string());
        }
    }
    CHECK(read >= 10);
    // And the fixtures here, which mark fields whole.
    for (const char* text :
         {kTrigger, "#shape (a (x any (@whole)))\n#shape (a (@at p q) (y int (@whole)))\n",
          "#shape (k (@at m *) (@keyed) (e any (@whole)) (f (list int) (@whole)))\n",
          "#shape (c (x any (@whole)) (all (list c)) (neg c))\n"
          "#shape (r (@at rs) (@keyed) (when c) (alts (list c)) (r2 r))\n#shape (b (r r))\n",
          "#shape (a (b b) (v any (@whole)))\n#shape (b (a a) (c c))\n"
          "#shape (c (a (list a)) (w any (@whole)))\n"}) {
        LoadSession session;
        (void)ok(read_string(text, "f.dta", session));
        agree(session, text);
    }
    MESSAGE(read << " files with shapes read; " << ruled << " with (@whole)");
}
