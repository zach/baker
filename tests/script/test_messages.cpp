// Typed messages: the C++ path, the script path, and where they meet.
#include <doctest.h>
#include <baker/object.hpp>
#include <baker/parse.hpp>
#include <baker/script.hpp>
#include <baker/std_script.hpp>
#include <baker/tools/described.hpp>
#include <baker/tools/reference.hpp>
#include <baker/tools/std_tools.hpp>

#include "alloc_counter.hpp"
#include "json.hpp"
#include "ok.hpp"

#include <string>
#include <vector>

using namespace baker;
using namespace baker::tools;
using baker::test::ok;

namespace {

struct HitMsg {
    static constexpr auto name = "hit";
    int points;
};
struct MoveMsg {
    static constexpr auto name = "move";
    float x;
    float y;
    Symbol how;
};
struct PingMsg {
    static constexpr auto name = "ping";
};
struct WaveMsg {  // bound only as a plain method
    static constexpr auto name = "wave";
    int times;
};

static_assert(detail::field_count<HitMsg>() == 1);
static_assert(detail::field_count<MoveMsg>() == 3);
static_assert(detail::field_count<PingMsg>() == 0);
static_assert(std::is_same_v<detail::FieldTypes<MoveMsg>, detail::TypeList<float, float, Symbol>>);

struct Unit : Object<Unit> {
    int hp = 100;
    float x = 0, y = 0;
    Symbol last;
    int pings = 0;

    int on_hit(const HitMsg& m) { return hp -= m.points; }
    void on_move(const MoveMsg& m) {
        x = m.x;
        y = m.y;
        last = m.how;
    }
    static void bind(Binder<Unit>& b) {
        b.on<HitMsg>(&Unit::on_hit);
        b.on<MoveMsg>(&Unit::on_move);
        b.on<PingMsg>([](Unit& u, const PingMsg&) { ++u.pings; });
        b.method("wave", [](Unit&, int times) { return times * 2; });
        b.property("hp", &Unit::hp);
    }
};

// Inherits Unit's handlers, and replaces one.
struct Tank : Object<Tank, Unit> {
    static void bind(Binder<Tank>& b) {
        b.on<HitMsg>([](Tank& t, const HitMsg& m) { return t.hp -= m.points / 2; });
    }
};

struct Rock : Object<Rock> {};

}  // namespace

TEST_CASE("C++ to C++: a typed message reaches its handler with no Context") {
    Unit u;
    CHECK(ok(u.handle(HitMsg{.points = 20})).try_int() == 80);
    CHECK(ok(u.handle(MoveMsg{1.5f, -2.0f, Symbol("run")})).try_int() == 0);  // void: Int 0
    CHECK(u.x == 1.5f);
    CHECK(u.last == Symbol("run"));
    CHECK(ok(u.handle(PingMsg{})).try_int() == 0);
    CHECK(u.pings == 1);
    CHECK(u.handles<HitMsg>());
    CHECK_FALSE(u.handles<WaveMsg>());  // a plain method needs a Context to be called
}

TEST_CASE("the typed path allocates nothing, in a Context or not") {
    if (!test::counting_allocations()) return;
    Unit loose, placed;
    Context ctx;
    ok(ctx.add(placed, "u1"));
    (void)loose.handle(HitMsg{1});
    (void)placed.handle(HitMsg{1});
    test::AllocationScope scope;
    for (int i = 0; i < 100; ++i) {
        (void)loose.handle(HitMsg{1});
        (void)placed.handle(HitMsg{1});
        (void)placed.handles<MoveMsg>();
    }
    CHECK(scope.count() == 0);
}

TEST_CASE("script to C++: {u1 hit 20} reaches on<HitMsg>, fields in order") {
    Context ctx;
    Unit u;
    ok(ctx.add(u, "u1"));
    CHECK(ok(ctx.eval("{u1 hit 20}")).try_int() == 80);
    ok(ctx.eval("{u1 move 3 4.5 walk}"));
    CHECK(u.x == 3.0f);
    CHECK(u.y == 4.5f);
    CHECK(u.last == Symbol("walk"));
    const auto bad = ctx.eval("{u1 hit}", "m.dta");
    REQUIRE_FALSE(bad);
    CHECK(std::string(bad.error().message()) == "'hit' takes 1 argument, given 0");
}

TEST_CASE("C++ to script: a script handler for the message's name comes first") {
    Context ctx;
    Unit u, other;
    ok(ctx.add(u, "u1"));
    ok(ctx.eval("{class Unit (hit ($points) {set [hp] {- [hp] {* $points 2}}} -1)}"));
    CHECK(ok(u.handle(HitMsg{10})).try_int() == -1);          // the script's result
    CHECK(u.hp == 80);                                        // and the script's arithmetic
    CHECK(other.handle(HitMsg{10}).value().try_int() == 90);  // in no Context: typed path
    CHECK(u.handles<HitMsg>());
}

TEST_CASE("a message bound only as a method is reached through the Context") {
    Context ctx;
    Unit u;
    ok(ctx.add(u, "u1"));
    CHECK(u.handles<WaveMsg>());
    CHECK(ok(u.handle(WaveMsg{3})).try_int() == 6);
}

TEST_CASE("an unhandled message is a NotFound error naming the type and message") {
    Rock r;
    CHECK_FALSE(r.handles<HitMsg>());
    const auto e = r.handle(HitMsg{1});
    REQUIRE_FALSE(e);
    CHECK(e.error().code() == ErrorCode::NotFound);
    CHECK(std::string(e.error().message()) == "Rock does not handle the message 'hit'");
}

TEST_CASE("handlers are inherited; a derived handler replaces its base's") {
    Tank t;
    CHECK(ok(t.handle(HitMsg{20})).try_int() == 90);
    ok(t.handle(MoveMsg{7, 8, Symbol("roll")}));  // inherited from Unit
    CHECK(t.x == 7.0f);
    Context ctx;
    ok(ctx.add(t, "t1"));
    CHECK(ok(ctx.eval("{t1 hit 20}")).try_int() == 80);  // the script face is replaced too
}

TEST_CASE("handle_all sends to many, skipping objects that do not handle it") {
    Unit a, b;
    Tank t;
    Rock r;
    ObjectBase* all[] = {&a, &b, &t, &r};
    CHECK(ok(handle_all(std::span<ObjectBase* const>(all), HitMsg{10})) == 3);
    CHECK(a.hp == 90);
    CHECK(b.hp == 90);
    CHECK(t.hp == 95);
    if (!test::counting_allocations()) return;
    test::AllocationScope scope;
    (void)handle_all(std::span<ObjectBase* const>(all), HitMsg{1});
    CHECK(scope.count() == 0);
}

TEST_CASE("handle_all reaches script handlers and stops at the first error") {
    Context ctx;
    Unit a, b;
    ok(ctx.add(a, "a"));
    ok(ctx.add(b, "b"));
    ok(ctx.eval("{class Unit (hit ($p) {if {> $p 50} {nope} 0})}"));
    ObjectBase* both[] = {&a, &b};
    CHECK(ok(handle_all(std::span<ObjectBase* const>(both), HitMsg{10})) == 2);
    const auto r = handle_all(std::span<ObjectBase* const>(both), HitMsg{60});
    REQUIRE_FALSE(r);
    CHECK(r.error().code() == ErrorCode::NotFound);  // {nope} is not a function
}

TEST_CASE("the reference marks a message's method") {
    Context ctx;
    ctx.add_type<Unit>();
    const std::string ref = reference(ctx);
    CHECK(ref.find("- `{<Unit> hit int32}` → int32 (message `HitMsg`)\n") != std::string::npos);
    CHECK(ref.find("- `{<Unit> move float32 float32 symbol}` → nothing (message `MoveMsg`)\n") !=
          std::string::npos);
}

// --- Declared handlers: (@handles name...) in {class} and {extend} ---

namespace {

Ref<Array> tree_of(std::string_view text, std::string_view file = "turret.dta") {
    auto r = read_string(text, file);
    REQUIRE(r);
    return *r;
}

// The check warnings' text, one a line.
std::string warnings_of(const CheckReport& report) {
    std::string out;
    for (const Error& w : report.warnings) out += std::string(to_string(w)) + "\n";
    return out;
}

// Only the first (@handles ...) finding's warnings: a handler not declared.
std::string undeclared_of(const CheckReport& report) {
    std::string out;
    for (const Error& w : report.warnings)
        if (std::string(w.message()).find("does not list") != std::string::npos)
            out += std::string(to_string(w)) + "\n";
    return out;
}

}  // namespace

TEST_CASE("(@handles ...) is metadata: never a handler, and dispatch is unchanged") {
    Context ctx;
    ok(
        ctx.eval("{class Turret (@handles damage repair) (@note \"any other @ array is skipped\")"
                 "  (damage ($p) {set [hp] {- [hp] $p}})"
                 "  (repair ($a) {set [hp] {+ [hp] $a}})}"
                 "{new Turret t (hp 10)}"));
    CHECK(ok(ctx.eval("{t damage 3}")).try_int() == 7);
    CHECK(ok(ctx.eval("{t repair 1}")).try_int() == 8);
    const auto as_handler = ctx.eval("{t @handles}");
    REQUIRE_FALSE(as_handler);
    CHECK(std::string(as_handler.error().message()) == "Turret has no method '@handles'");
    // {extend} adds a declaration and a handler; dispatch reaches the handler as before.
    ok(ctx.eval("{extend Turret (@handles overheat) (overheat () -1)}"));
    CHECK(ok(ctx.eval("{t overheat}")).try_int() == -1);
    CHECK(ok(ctx.eval("{t damage 1}")).try_int() == 7);
    // Only names: anything else is a syntax error, and the class is not changed.
    const auto bad = ctx.eval("{extend Turret (@handles 3) (later () 0)}");
    REQUIRE_FALSE(bad);
    CHECK(bad.error().code() == ErrorCode::Syntax);
    CHECK(std::string(bad.error().message()) == "(@handles name...) lists message names");
    CHECK_FALSE(ctx.eval("{t later}"));
}

TEST_CASE("check: a handler its class does not declare is a warning, at the handler") {
    Context ctx;
    const auto tree = tree_of(
        "{class Turret\n"
        "  (@handles damage repair)\n"
        "  (damage ($p) 0)\n"
        "  (damge ($p) 0)\n"
        "  (repair ($a) 0)}\n"
        "{class Goblin (damge ($p) 0)}\n"  // declares nothing: no finding
        "{new Turret t}\n"
        "(on_hit {t damage 1} {t repair 1})\n");  // both sent: no second finding
    const CheckReport report = check(*tree, ctx);
    CHECK(warnings_of(report) ==
          "baker: Turret handles 'damge', which its (@handles ...) does not list  "
          "(turret.dta:4)\n");
    REQUIRE(report.warnings.size() == 1);
    CHECK(report.warnings[0].code() == ErrorCode::NotFound);
    CHECK(report.ok());  // a warning, never an error
    CHECK(report.demand.empty());
    const std::string json = to_json(report);
    CHECK(json.find("\"message\": \"Turret handles 'damge', which its (@handles ...) does not "
                    "list\"") != std::string::npos);
    CHECK(to_string(report) ==
          "warning: baker: Turret handles 'damge', which its (@handles ...) does not list  "
          "(turret.dta:4)\n");
}

TEST_CASE("check: {extend} adds declarations, in the trees or already run") {
    Context ctx;
    // In the trees: an {extend} declares for the class, wherever it is written.
    const auto tree = tree_of(
        "{class Turret (@handles damage) (damage ($p) 0)}\n"
        "{extend Turret (overheat () 0)}\n"
        "{extend Turret (@handles overheat)}\n"
        "{extend Turret (cool () 0)}\n");
    CHECK(undeclared_of(check(*tree, ctx)) ==
          "baker: Turret handles 'cool', which its (@handles ...) does not list  "
          "(turret.dta:4)\n");
    // Run in the Context: the class keeps the declaration, and a tree that extends the class
    // is checked against it. The class's own handlers, not in the tree, are not checked.
    ok(ctx.eval("{class Turret (@handles damage) (damage ($p) 0) (stray () 0)}"));
    ok(ctx.eval("{extend Turret (@handles power_lost)}"));
    const auto pack = tree_of("{extend Turret (power_lost () 0) (damge ($p) 0)}\n", "pack.dta");
    CHECK(undeclared_of(check(*pack, ctx)) ==
          "baker: Turret handles 'damge', which its (@handles ...) does not list  "
          "(pack.dta:1)\n");
    // A redefinition replaces the declarations with the handlers: this one declares none.
    ok(ctx.eval("{class Turret (damage ($p) 0)}"));
    CHECK(undeclared_of(check(*pack, ctx)).empty());
}

TEST_CASE("check: a bound type's typed handlers count as declared, and its bases' too") {
    Context ctx;
    ctx.add_type<Unit>();
    ctx.add_type<Tank>();
    // Unit binds on<HitMsg>, on<MoveMsg> and on<PingMsg>: those need no (@handles ...).
    // `wave` is a plain method, not a message's face: a script handler for it must be listed.
    const auto tree = tree_of(
        "{extend Unit (@handles taunt)\n"
        "  (hit ($p) 0)\n"
        "  (taunt () 0)\n"
        "  (wave ($n) 0)}\n");
    CHECK(undeclared_of(check(*tree, ctx)) ==
          "baker: Unit handles 'wave', which its (@handles ...) does not list  "
          "(turret.dta:4)\n");
    // A type with typed handlers but no (@handles ...) declares nothing for script: no
    // finding, as before.
    const auto plain = tree_of("{extend Unit (dance () 0)}\n");
    CHECK(undeclared_of(check(*plain, ctx)).empty());
    // Tank derives from Unit: Unit's declarations and typed handlers count for it.
    ok(ctx.eval("{extend Unit (@handles boost)}"));
    const auto derived = tree_of(
        "{extend Tank (@handles reload)\n"
        "  (boost () 0)\n"
        "  (move ($x $y $how) 0)\n"
        "  (reload () 0)\n"
        "  (dance () 0)}\n");
    CHECK(undeclared_of(check(*derived, ctx)) ==
          "baker: Tank handles 'dance', which its (@handles ...) does not list  "
          "(turret.dta:5)\n");
}

TEST_CASE("run_autorun restores a class's declarations with its handlers") {
    Context ctx;
    auto commands = [](const char* text) {
        auto root = ok(read_string(text, "layer.dta"));
        return std::vector<Node>(root->begin(), root->end());
    };
    const auto base = commands("{class Shop (@handles sell) (sell () base)}");
    const auto dlc = commands("{extend Shop (@handles haggle) (haggle () yes)}");
    std::vector<Node> both = base;
    both.insert(both.end(), dlc.begin(), dlc.end());
    const auto pack = tree_of("{extend Shop (haggle () 0)}\n", "pack.dta");
    CHECK(ctx.run_autorun(both).empty());
    CHECK(undeclared_of(check(*pack, ctx)).empty());  // the extension declares haggle
    CHECK(ctx.run_autorun(base).empty());             // gone: its declaration goes with it
    CHECK(undeclared_of(check(*pack, ctx)) ==
          "baker: Shop handles 'haggle', which its (@handles ...) does not list  "
          "(pack.dta:1)\n");
}

// --- Who sends: the message registry, Binder::sends, Context::sends, script senders ---

namespace {

struct AlarmMsg {
    static constexpr auto name = "alarm";
    int level;
    Symbol zone;
};

struct OverheatMsg {
    static constexpr auto name = "overheat";
};

// A type that sends from C++: one typed message and one untyped name, as Binder::sends says.
struct Cannon : Object<Cannon> {
    static void bind(Binder<Cannon>& b) {
        b.sends<HitMsg>();
        b.sends("reload");
    }
};
// Derives from Cannon: sends what Cannon sends.
struct BigCannon : Object<BigCannon, Cannon> {};

std::string reference_json_of(const Context& ctx) {
    std::string out;
    write_reference_json(ctx, string_out(out));
    return out;
}

test::Json parsed(const std::string& text) {
    auto j = test::parse_json(text);
    REQUIRE(j);
    return *j;
}

}  // namespace

TEST_CASE("check: a declared message nothing sends is a warning, at its (@handles ...)") {
    Context ctx;
    const auto tree = tree_of(
        "{class Turret\n"
        "  (@handles damage overheat)\n"
        "  (damage ($p) 0)\n"
        "  (overheat () 0)}\n"
        "{extend Turret (@handles overheat)}\n"  // once for the class and name
        "{class Goblin (taunt () 0)}\n"          // declares nothing: no finding
        "{new Turret t1}\n"
        "(on_hit {t1 damage 3})\n");
    const CheckReport report = check(*tree, ctx);
    CHECK(warnings_of(report) ==
          "baker: Turret declares it handles 'overheat', which nothing sends: no script sends "
          "it, no C++ message type is named so, and no type declares it sends it  "
          "(turret.dta:2)\n");
    CHECK(report.warnings[0].code() == ErrorCode::NotFound);
    CHECK(report.ok());  // a warning, never an error
}

TEST_CASE("check: what silences the second finding") {
    // Each sender of `overheat`, alone, quiets the declaration.
    const std::string decl = "{class Turret (@handles overheat) (overheat () 0)}\n";
    auto quiet = [&](Context& ctx, const std::string& more, std::string d = {}) {
        if (d.empty()) d = decl;
        const auto tree = tree_of(d + more);
        return check(*tree, ctx).warnings.empty();
    };
    Context bare;
    CHECK_FALSE(quiet(bare, ""));
    // Script: to a named object, one {new} made, a variable, $this, a computed object.
    Context named;
    Unit u;
    ok(named.add(u, "u1"));
    CHECK(quiet(named, "(on_tick {u1 overheat})\n"));
    CHECK(quiet(bare, "{new Turret t1}\n(on_tick {t1 overheat})\n"));
    CHECK(quiet(bare, "{func heat ($t) {$t overheat}}\n"));
    CHECK(quiet(bare, "{class Reactor (fail () {$this overheat})}\n"));
    CHECK(quiet(bare, "(on_tick {{find_turret} overheat})\n"));
    // Not a send: a function call, a symbol that names nothing.
    CHECK_FALSE(quiet(bare, "(on_tick {overheat} {nobody overheat})\n"));
    // C++: a registered message type, a typed handler of a known type, a type's sends, the
    // host's sends.
    Context registered;
    registered.add_message<OverheatMsg>("The reactor runs hot.");
    CHECK(quiet(registered, ""));
    Context typed;
    typed.add_type<Unit>();  // on<HitMsg>: `hit` is registered
    CHECK(quiet(typed, "", "{class Turret (@handles hit) (hit ($p) 0)}\n"));
    CHECK_FALSE(quiet(bare, "", "{class Turret (@handles hit) (hit ($p) 0)}\n"));
    Context sender;
    sender.add_type<Cannon>();  // sends("reload")
    CHECK(quiet(sender, "", "{class Turret (@handles reload) (reload () 0)}\n"));
    Context host;
    host.sends("overheat");
    CHECK(quiet(host, ""));
}

TEST_CASE("check's sends: every script site, with who sends, in its JSON (1.6)") {
    Context ctx;
    Unit u;
    ok(ctx.add(u, "u1"));
    const auto tree = tree_of(
        "{class Turret (@handles damage)\n"
        "  (damage ($p) {$this alarm 1 east})}\n"
        "{func strike ($t) {$t damage 2}}\n"
        "{new Turret t1}\n"
        "(on_hit {t1 damage 3} {u1 hit 1})\n");
    const CheckReport report = check(*tree, ctx);
    REQUIRE(report.sends.size() == 3);
    CHECK(report.sends[0].name == Symbol("alarm"));
    REQUIRE(report.sends[0].sites.size() == 1);
    CHECK(report.sends[0].sites[0].line == 2);
    CHECK(report.sends[0].sites[0].by == Symbol("Turret"));
    const test::Json j = parsed(to_json(report));
    CHECK(j["schema"].string == "baker.check/1.7");
    const test::Json& sends = j["sends"];
    REQUIRE(sends.size() == 3);
    CHECK(sends[0]["name"].string == "alarm");
    CHECK(sends[1]["name"].string == "damage");
    CHECK(sends[2]["name"].string == "hit");
    const test::Json& damage = sends[1]["sites"];
    REQUIRE(damage.size() == 2);
    CHECK(damage[0]["file"].string == "turret.dta");
    CHECK(damage[0]["line"].number == 3);
    CHECK(damage[0]["by"].string == "strike");
    CHECK(damage[1]["line"].number == 5);
    CHECK(damage[1]["by"].string == "");  // a file's top level
    // Reports accumulate: a second call adds its sites.
    CheckReport both;
    check(*tree, ctx, both);
    check(*tree_of("(later {u1 hit 9})\n", "later.dta"), ctx, both);
    REQUIRE(both.sends.size() == 3);
    CHECK(both.sends[2].sites.size() == 2);
}

TEST_CASE("the message registry: add_message, typed handlers, Binder::sends, Context::sends") {
    Context ctx;
    ctx.add_message<AlarmMsg>("Raised by a sensor.");
    ctx.add_message<AlarmMsg>("Raised by a sensor or a guard.");  // again: the doc is replaced
    ctx.add_type<Unit>();       // on<HitMsg>, on<MoveMsg>, on<PingMsg>
    ctx.add_type<BigCannon>();  // inherits Cannon's sends<HitMsg>() and sends("reload")
    ctx.sends("tick");
    ctx.sends("hit");  // a name also sent as a message type is that type's entry
    ok(ctx.eval("{class Turret (@handles alarm tick) (alarm ($l $z) 0) (hit ($p) 0)}"));
    const test::Json j = parsed(reference_json_of(ctx));
    CHECK(j["schema"].string == "baker.reference/1.8");
    const test::Json& ms = j["messages"];
    std::vector<std::string> names;
    for (const test::Json& m : ms.array) names.push_back(m["name"].string + "/" + m["type"].string);
    CHECK(names == std::vector<std::string>{"alarm/AlarmMsg", "hit/HitMsg", "move/MoveMsg",
                                            "ping/PingMsg", "reload/", "tick/"});
    const test::Json& alarm = *ms.find("name", "alarm");
    if constexpr (!kShipping)  // a shipping build keeps no doc
        CHECK(alarm["doc"].string == "Raised by a sensor or a guard.");
    else
        CHECK(alarm["doc"].string.empty());
    REQUIRE(alarm["fields"].size() == 2);
    CHECK(alarm["fields"][0]["type"].string == "int32");
    CHECK(alarm["fields"][1]["type"].string == "symbol");
    REQUIRE(alarm["handled_by"].size() == 1);
    CHECK(alarm["handled_by"][0]["type"].string == "Turret");
    CHECK(alarm["handled_by"][0]["from"].string == "script");
    CHECK(alarm["handled_by"][0]["declared"].boolean);
    // `hit`: Unit's typed handler, declared by its binding, and Turret's script handler, which
    // its (@handles ...) does not list.
    const test::Json& hit = *ms.find("name", "hit");
    REQUIRE(hit["handled_by"].size() == 2);
    CHECK(hit["handled_by"][0]["type"].string == "Turret");
    CHECK_FALSE(hit["handled_by"][0]["declared"].boolean);
    CHECK(hit["handled_by"][1]["type"].string == "Unit");
    CHECK(hit["handled_by"][1]["from"].string == "native");
    CHECK(hit["handled_by"][1]["declared"].boolean);
    CHECK(ms.find("name", "tick")->operator[]("fields").size() == 0);
    // Types: what they declare and what they send; a class that declares nothing is null.
    const test::Json& unit = *j["types"].find("name", "Unit");
    CHECK(unit["handles"].is_null());
    CHECK(unit["sends"].size() == 0);
    const test::Json& big = *j["types"].find("name", "BigCannon");
    CHECK(big["sends"].strings() == std::vector<std::string>{"hit", "reload"});
    CHECK(big["handles"].is_null());
    const test::Json& turret = *j["script_classes"].find("name", "Turret");
    CHECK(turret["handles"].strings() == std::vector<std::string>{"alarm", "tick"});
    // A bound type that declares lists its typed handlers too.
    ok(ctx.eval("{extend Unit (@handles taunt)}"));
    const test::Json again = parsed(reference_json_of(ctx));
    CHECK((*again["types"].find("name", "Unit"))["handles"].strings() ==
          std::vector<std::string>{"hit", "move", "ping", "taunt"});
    // The Markdown reference has the same.
    const std::string md = reference(ctx);
    CHECK(md.find("## Messages") != std::string::npos);
    CHECK(md.find("### `alarm`\n\nC++ type `AlarmMsg`, fields `(int32 symbol)`.") !=
          std::string::npos);
    CHECK(md.find("- handled by `Turret` (script, not declared)") != std::string::npos);
    CHECK(md.find("- handles: `hit`, `move`, `ping`, `taunt`") != std::string::npos);
    CHECK(md.find("- sends: `hit`, `reload`") != std::string::npos);
}

TEST_CASE("declared from the reference, a tool's check finds what the game's finds") {
    // The game: a type with typed handlers, a type that sends, a host that sends.
    Context game;
    game.add_type<Unit>();
    game.add_type<Cannon>();
    game.sends("tick");
    const auto tree = tree_of(
        "{extend Unit (@handles taunt reload tick lost) (hit ($p) 0) (taunt () 0) (wave ($n) 0)}\n"
        "{class Ghost (@handles boo) (boo () 0)}\n"
        "(on_turn {u1 taunt})\n");
    Unit u;
    ok(game.add(u, "u1"));
    const std::string expected = warnings_of(check(*tree, game));
    CHECK(expected ==
          "baker: Unit handles 'wave', which its (@handles ...) does not list  (turret.dta:1)\n"
          "baker: Unit declares it handles 'lost', which nothing sends: no script sends it, no "
          "C++ message type is named so, and no type declares it sends it  (turret.dta:1)\n"
          "baker: Ghost declares it handles 'boo', which nothing sends: no script sends it, no "
          "C++ message type is named so, and no type declares it sends it  (turret.dta:2)\n");

    // The tool reads the game's reference and declares what it says.
    const test::Json ref = parsed(reference_json_of(game));
    Context tool;
    std::vector<std::vector<OverloadDescription>> overloads;
    std::vector<std::vector<ParamDescription>> params;
    std::vector<std::string> types_text, results;
    overloads.reserve(1000);  // the descriptions point into these: they must not move
    params.reserve(1000);
    types_text.reserve(1000);
    results.reserve(1000);
    for (const test::Json& t : ref["types"].array) {
        if (has_type(tool, Symbol(t["name"].string))) continue;  // Baker's own (Scheduler)
        std::vector<MethodDescription> methods;
        for (const test::Json& m : t["methods"].array) {
            overloads.emplace_back();
            for (const test::Json& o : m["overloads"].array) {
                params.emplace_back();
                for (const test::Json& p : o["params"].array) {
                    types_text.push_back(p["type"].string);
                    params.back().push_back({.type = types_text.back()});
                }
                results.push_back(o["result"].string);
                overloads.back().push_back({.params = params.back(), .result = results.back()});
            }
            types_text.push_back(m["message"].string);
            methods.push_back(
                {Symbol(m["name"].string), overloads.back(), std::string_view(types_text.back())});
        }
        REQUIRE(declare_type(tool, Symbol(t["name"].string), {}, methods));
    }
    for (const test::Json& o : ref["objects"].array)
        if (o["name"].string != "scheduler")
            REQUIRE(declare_object(tool, Symbol(o["name"].string), Symbol(o["type"].string)));
    for (const test::Json& m : ref["messages"].array) tool.sends(Symbol(m["name"].string));
    CHECK(warnings_of(check(*tree, tool)) == expected);
}
