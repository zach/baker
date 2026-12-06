// Many Configs and Contexts in one process, each with its own owner thread, and two Contexts
// on one thread. What they share is process-wide: the symbol table, the default
// allocator, the bound types' records, the global hooks. Run under ThreadSanitizer in CI.
//
// Each worker shares nothing with the others but that: its own TweakRegistry, its own files
// (served from memory by its session's reader), its own trees. So the test holds with plain
// reference counts too, which the cookbook's "Threads" section requires of a host.
#include <doctest.h>
#include <baker/config.hpp>
#include <baker/object.hpp>
#include <baker/parse.hpp>
#include <baker/script.hpp>
#include <baker/task.hpp>
#include <baker/tweak.hpp>
#if BAKER_TEST_SHAPE
#include <baker/shape.hpp>
#endif

#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace baker;

namespace {

struct BumpMsg {
    static constexpr auto name = "bump";
    int64_t n;
};

// A bound type: its record is built once, by whichever thread adds it first, and read by all.
struct Counter : Object<Counter> {
    int64_t count = 0;
    static void bind(Binder<Counter>& b) {
        b.on<BumpMsg>([](Counter& c, const BumpMsg& m) { return c.count += m.n; });
        b.property("count", &Counter::count);
    }
};

// What a worker found wrong, checked on the test's thread once it has joined: doctest's
// assertions stay on one thread.
struct Findings {
    std::vector<std::string> wrong;
    void expect(bool ok, const std::string& what) {
        if (!ok) wrong.push_back(what);
    }
    template <class T>
    T value(Expected<T> e, const std::string& what) {
        if (e) return std::move(*e);
        wrong.push_back(what + ": " + std::string(describe(e.error())));
        return T{};
    }
    template <class T>
    void done(const Expected<T>& e, const std::string& what) {
        if (!e) wrong.push_back(what + ": " + std::string(describe(e.error())));
    }
};

std::string num(int64_t v) {
    return std::to_string(v);
}

// One data stack: a pack two layers #require, macros, a shape, script its #autorun defines,
// a value that is a command, and names new to the process, which the symbol table inserts
// (and grows for) while the other workers read it.
std::map<std::string, std::string> stack_files(int64_t k, int round) {
    std::string fresh = "(fresh";
    for (int i = 0; i < 40; ++i) fresh += " name_" + num(k) + "_" + num(round) + "_" + num(i);
    fresh += ")\n";
    return {
        {"pack.dta", "[BASE_HP 100]\n[BASE_SPEED 2.5]\n"},
        {"base.dta",
         "#require \"pack.dta\"\n"
         "#shape (unit (hp int (@range 0 1000)) (speed float))\n"
         "(unit (hp BASE_HP) (speed BASE_SPEED))\n"
         "(game (seed " +
             num(k) + ") (lives 3) (bonus {score 2}))\n#autorun {func score ($x) {+ {* $x 10} " +
             num(k) + "}}\n"},
        {"level.dta", "#require \"pack.dta\"\n(level (hp_cap BASE_HP))\n" + fresh},
    };
}

// One owner: a Config, a Context, a registry and its tweaks, made, changed, read and
// destroyed on the calling thread.
struct Owner {
    int64_t k;
    TweakRegistry registry;
    Tweak<int64_t> lives{"game.lives", -1, {}, registry};
    Tweak<int64_t> seed{"game.seed", -1, {}, registry};
    Tweak<double> speed{"unit.speed", -1.0, {}, registry};
    Config cfg{ConfigOptions{.tweaks = &registry}};
    Context ctx;
    Counter counter;
    std::map<std::string, std::string> files;
    std::vector<std::string> warnings;
    int64_t noted = 0;

    Owner(int64_t key, int round) : k(key), files(stack_files(key, round)) {
        cfg.session().set_reader([this](std::string_view path, TextSink out) {
            const auto it = files.find(std::string(path));
            if (it == files.end()) return false;
            out(it->second);
            return true;
        });
        cfg.set_warning_handler(
            [this](const Error& e) { warnings.emplace_back(std::string(describe(e))); });
#if BAKER_TEST_SHAPE
        cfg.add_validator(shape::validator(), {.any_thread = true});
#endif
    }

    [[nodiscard]] std::string who() const { return "owner " + num(k) + ": "; }

    void run(Findings& f) {
        load(f);
        change(f);
        script(f);
    }

    // Two file layers, the second #require-ing the pack the first did.
    void load(Findings& f) {
        const std::string who = this->who();
        f.done(cfg.push_layer("base", "base.dta"), who + "base");
        f.done(cfg.push_layer("level", "level.dta"), who + "level");
        f.expect(cfg.root()->get<int64_t>(Path("level.hp_cap"), 0).value_or(0) == 100,
                 who + "the second #require's use of the pack's macro");
        f.expect(seed == k && lives == 3 && speed == 2.5, who + "the tweaks after the load");
    }

    // A layer from text, changed in place; a live edit; a value the shape refuses.
    void change(Findings& f) {
        const std::string who = this->who();
        f.done(cfg.push_layer_text("tune", "(game (lives 5)) (unit (speed 3.5))"), who + "tune");
        f.expect(lives == 5 && speed == 3.5, who + "the tweaks after a layer");
        f.done(cfg.set_layer_text("tune", "(game (lives " + num(10 + k) + "))"),
               who + "tune again");
        f.expect(lives == 10 + k && speed == 2.5, who + "the tweaks after the layer changed");
        if constexpr (!kShipping) {
            f.done(cfg.set("game.lives", Node(int64_t{100 + k})), who + "set");
            f.expect(lives == 100 + k, who + "the tweak after a live edit");
        }
#if BAKER_TEST_SHAPE
        warnings.clear();  // warned to this Config's handler alone
        f.done(cfg.push_layer_text("over", "(unit (hp 5000))"), who + "over");
        bool outside = false;
        for (const std::string& w : warnings) outside |= w.find("outside") != std::string::npos;
        f.expect(outside, who + "the shape's warning");
#endif
    }

    // What #autorun defined, a value that is a command, a class over a bound type and its
    // message, and a task.
    void script(Findings& f) {
        const std::string who = this->who();
        f.expect(ctx.run_autorun(cfg.autorun().items()).empty(), who + "autorun");
        f.expect(f.value(ctx.eval("{score 4}"), who + "score").try_int() == 40 + k,
                 who + "the function #autorun defined");
        // In the thread's current Context: its innermost Scope, else the first made on it.
        f.expect(cfg.root()->get<int64_t>(Path("game.bonus"), 0).value_or(0) == 20 + k,
                 who + "a value that is a command");
        f.done(ctx.func("note", [this](int64_t v) { noted += v; }), who + "note");
        f.value(ctx.add(counter, "counter"), who + "add");
        f.value(ctx.eval("{class Counter (bump ($n) {set [count] {+ [count] {* $n 2}}} [count])}"),
                who + "class");
        f.value(counter.handle(BumpMsg{k}), who + "message");
        f.value(ctx.eval("{counter bump 1}"), who + "message from script");
        f.expect(counter.count == 2 * k + 2, who + "the class's handler");
        f.value(ctx.eval("{scheduler delay_task 1 {note " + num(k) + "}}"), who + "task");
        for (int i = 0; i < 3; ++i) ctx.scheduler().tick(1);
        f.expect(noted == k, who + "the task ran once");
    }
};

constexpr int kThreads = 8;
constexpr int kRounds = 12;

}  // namespace

TEST_CASE("many Configs, each loaded, changed and evaluated on its own thread") {
    std::vector<Findings> found(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
        threads.emplace_back([t, &found] {
            for (int round = 0; round < kRounds; ++round) {
                Owner owner(t + 1, round);
                owner.run(found[t]);
            }
        });
    for (std::thread& t : threads) t.join();
    for (const Findings& f : found) {
        for (const std::string& w : f.wrong) MESSAGE(w);
        CHECK(f.wrong.empty());
    }
}

TEST_CASE("two Contexts on one thread, interleaved, one's native calling the other") {
    // On several threads at once, as a server's workers would.
    constexpr int kWorkers = 4;
    std::vector<Findings> found(kWorkers);
    std::vector<std::thread> threads;
    threads.reserve(kWorkers);
    for (int t = 0; t < kWorkers; ++t)
        threads.emplace_back([t, &found] {
            Findings& f = found[t];
            const int64_t ka = (10 * (t + 1)) + 1, kb = (10 * (t + 1)) + 2;
            Owner a(ka, 0);  // a's Context is the thread's first: the fallback for lookups
            Owner b(kb, 0);
            a.load(f);
            b.load(f);
            a.change(f);
            b.change(f);
            a.script(f);
            {
                Context::Scope in_b(b.ctx);  // b's typed lookups evaluate in b
                b.script(f);
            }

            // A native of a's that evaluates in b: b is current inside, a again after.
            bool current_ok = true;
            f.done(a.ctx.func("ask_b",
                              [&](int64_t x) {
                                  current_ok &= Context::current() == &a.ctx;
                                  const auto r = b.ctx.eval("{score " + num(x) + "}");
                                  current_ok &= Context::current() == &a.ctx;
                                  return r ? r->try_int().value_or(-1) : int64_t{-1};
                              }),
                   "ask_b");
            f.expect(f.value(a.ctx.eval("{+ {ask_b 3} {score 0}}"), "ask_b call").try_int() ==
                         30 + kb + ka,
                     "a's native calling b");
            f.expect(current_ok, "the current Context around the inner call");

            // Outside any Scope, a typed lookup of b's command value evaluates in the
            // thread's first Context, a: the host names b with a Scope.
            f.expect(b.cfg.root()->get<int64_t>(Path("game.bonus"), 0).value_or(0) == 20 + ka,
                     "b's command value outside a Scope evaluates in a");
            {
                Context::Scope in_b(b.ctx);
                f.expect(b.cfg.root()->get<int64_t>(Path("game.bonus"), 0).value_or(0) == 20 + kb,
                         "b's command value under b's Scope");
            }

            // Ticks interleaved: each Scheduler runs its own Context's tasks.
            f.value(a.ctx.eval("{scheduler delay_task 1 {note 1}}"), "a task");
            f.value(b.ctx.eval("{scheduler delay_task 1 {note 2}}"), "b task");
            for (int i = 0; i < 3; ++i) {
                a.ctx.scheduler().tick(1);
                b.ctx.scheduler().tick(1);
            }
            f.expect(a.noted == ka + 1 && b.noted == kb + 2, "each Scheduler ran its own task");
        });
    for (std::thread& t : threads) t.join();
    for (const Findings& f : found) {
        for (const std::string& w : f.wrong) MESSAGE(w);
        CHECK(f.wrong.empty());
    }
}
