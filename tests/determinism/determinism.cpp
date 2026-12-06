// Evaluation is a function of its inputs: the same data, script, arguments and bound
// functions give the same bytes on the same build, whatever the allocator, the thread, the
// order names were interned in, or the process.
//
// baker_determinism LAYOUT OUT runs a fixed corpus twice in one process, under two
// allocators and on two threads, fails unless both transcripts are byte for byte the same,
// and writes the transcript to OUT. check_determinism.cmake runs two layouts, each its own
// process, and compares their files:
//
//   plain      the library's own default allocator; the first pass on the main thread with
//              the default allocator, the second on a fresh worker thread with a scrambling
//              one.
//   scrambled  the scrambling allocator is the default too (symbols, curve copies, every
//              allocation without an owner), a thousand unrelated names and then the
//              corpus's own words, backwards, are interned before anything runs, and the
//              first pass runs on a worker thread with the scrambling allocator, the second
//              on the main thread with the default.
//
// So the two processes differ in every address, in each name's intern index and address
// order, in the symbol table's per-process seed, and in which thread ran first.

#include <baker/allocator.hpp>
#include <baker/config.hpp>
#include <baker/object.hpp>
#include <baker/parse.hpp>
#include <baker/repeats.hpp>
#include <baker/script.hpp>
#include <baker/std_interop.hpp>
#include <baker/task.hpp>
#include <baker/tools/console.hpp>
#include <baker/tools/reference.hpp>
#include <baker/write.hpp>

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

// Hands out memory from the top of large blocks downward, each allocation after a padding
// that a fixed generator picks, and never reuses it: addresses, their order, and the gaps
// between them differ from the default allocator's.
struct Scrambler {
    std::mutex mutex;
    std::vector<char*> blocks;  // kept, so a leak checker sees the memory reachable
    char* floor = nullptr;
    char* top = nullptr;
    uint64_t state = 0x2545f4914f6cdd1dull;

    static void* alloc(void* user, size_t size, size_t align, baker::MemoryKind) {
        auto& s = *static_cast<Scrambler*>(user);
        const std::lock_guard lock(s.mutex);
        s.state ^= s.state << 13;
        s.state ^= s.state >> 7;
        s.state ^= s.state << 17;
        const size_t pad = 16 * (1 + (s.state % 24));
        if (align < alignof(std::max_align_t)) align = alignof(std::max_align_t);
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (s.top && static_cast<size_t>(s.top - s.floor) >= size + pad + align) {
                const auto at = reinterpret_cast<uintptr_t>(s.top) - pad - size;
                char* p = reinterpret_cast<char*>(at & ~(static_cast<uintptr_t>(align) - 1));
                if (p >= s.floor) {
                    s.top = p;
                    return p;
                }
            }
            const size_t bytes =
                size + pad + align > (size_t{8} << 20) ? size + pad + align : (size_t{8} << 20);
            char* block = static_cast<char*>(std::malloc(bytes));
            if (!block) return nullptr;
            s.blocks.push_back(block);
            s.floor = block;
            s.top = block + bytes;
        }
        return nullptr;
    }
    static void free(void*, void*, size_t, baker::MemoryKind) {}  // never reused

    baker::Allocator allocator() { return {&Scrambler::alloc, &Scrambler::free, this}; }
};

Scrambler g_scrambler;

// The data: two layers, with macros, a define, commands read as values, a curve, a list
// composed by the layer above, records that repeat, a whole field the layer above replaces,
// and a call nobody has written.
constexpr std::string_view kBase = R"(
[RED 1 0 0]
[LOOT (loot coin gem 'cut ruby')]
#define HARD
#autorun {func helper ($a) {* $a 2.5}}
#autorun {class Turret (@handles damage repair overheat) (damage ($p) {-= [hp] $p}) (repiar ($a) 0)}
(enemy
   (grunt (hp {* 30 $difficulty}) (color RED) LOOT (speed 2.5))
   (brute (damage {if {> $difficulty 2} 12 9}) (color RED) (speed 0.1))
#ifdef HARD
   (boss (hp {+ 1000 {* 0.1 3}}) (phases 1 2 3) (rage {/ 1 3}))
#endif
)
(falloff (0 1) (5 3) (10 8))
(difficulty_curve catmull-rom loop (0 1) (30 4) (60 1))
(squads
   (north (unit (hp 10) (armor 2) (speed 1.5)))
   (south (unit (hp 10) (armor 2) (speed 1.5)))
   (east (unit (hp 10) (armor 2) (speed 1.5))))
(names zeta alpha mid 'with space' "a string\nwith a newline \qquoted\q")
(numbers 0.1 0.2 0.30000000000000004 1e21 1e-7 -0.0 123456789012345678 5e-324 1.7976931348623157e308)
(items climbing_gloves glider lamp_oil)
#shape (gate (when any (@whole)))
(gate (when (all lit (not wet))))
(rules (on_hit {spawn_fx spark}) (on_die {spawn_fx {not_written_yet 1}}))
)";

constexpr std::string_view kOver = R"(
(enemy (grunt (speed 3.75) (hp {* 31 $difficulty})) (archer (range 12.5) (color RED)))
(items #append rope torch)
(names #drop mid)
(gate (when (any key (all lit dry))))
)";

// Script, one form a line, each evaluated in turn and its value or error written down.
constexpr std::string_view kForms[] = {
    "{+ 1 2 3}",
    "{- 10 2 3}",
    "{* 9223372036854775807 2}",
    "{/ 7 2}",
    "{/ 1 3}",
    "{* 0.1 3}",
    "{+ 0.1 0.2}",
    "{/ 1 0}",
    "{- {/ 1 0}}",
    "{/ 0.0 0.0}",
    "{* 1e308 10}",
    "{/ 5e-324 2}",
    "{% -7 3}",
    "{< 1 2.5 3}",
    "{== 1 1.0}",
    "{half 0.1}",
    "{half 16777217}",
    "{scale 3 0.7}",
    "{spawn_fx spark}",
    "'a symbol'",
    "\"a string\"",
    "(1 2.5 three \"four\" (five 6))",
    "{func fib ($n) {if {< $n 2} $n {+ {fib {- $n 1}} {fib {- $n 2}}}}}",
    "{fib 20}",
    "{func average ($a $b) {{$a + $b} / 2}}",
    "{average 1 2}",
    "{helper 4}",
    "{set $total 0}",
    "{do (($i 0)) {set $total {+ $total 0.1}} {set $total {+ $total 0.1}} $total}",
    "{class Ball (@handles bounce describe) (bounce ($h) {+ $h [lift]}) (describe () \"ball\")}",
    "{new Ball b1 (lift 0.25)}",
    "{b1 bounce 3}",
    "{b1 describe}",
    "{new Ball b2 (lift 1)}",
    "{delete b1}",
    "{new Ball b3 (lift 2)}",
    "{b3 bounce 1}",
    "{u1 hit 20}",
    "{u1 move 3 4.5 walk}",
    "{u1 get hp}",
    "{class Unit (hit ($points) {+= [hp] {* $points -2}})}",
    "{u1 hit 5}",
    "{u1 get x}",
    "{config.get enemy.grunt.speed}",
    "{config.get enemy.boss.phases}",
    "{config.get items}",
    "{config.get names}",
    "{config.get numbers}",
    "{config.digest}",
    "{config.source enemy.grunt.hp}",
    "{config.explain enemy.grunt.speed}",
    "{curve.sample falloff 2.5}",
    "{curve.sample falloff 7.25}",
    "{curve.sample difficulty_curve 75.5}",
    "{curve.sample difficulty_curve 0.1}",
    "{not_written_yet 1}",
    "{fib}",
    "{+ 1 nope}",
    "{scheduler delay_task 2 {log \"delay 2\" $total}}",
    "{scheduler interp_task $fade 0 1.5 {log \"fade\" $fade}}",
    "{scheduler thread_task {log \"thread a\"} {wait_tick} {log \"thread b\"} {wait_for 0.5} "
    "{log \"thread c\" {b3 bounce 0.125}}}",
    "{scheduler delay_task 0.75 {log \"delay 0.75\"} {u1 hit 1}}",
};

struct HitMsg {
    static constexpr auto name = "hit";
    int points;
};
struct MoveMsg {
    static constexpr auto name = "move";
    float x;
    float y;
    baker::Symbol how;
};

struct Unit : baker::Object<Unit> {
    int hp = 100;
    float x = 0, y = 0;
    baker::Symbol how;
    int on_hit(const HitMsg& m) { return hp -= m.points; }
    void on_move(const MoveMsg& m) {
        x = m.x;
        y = m.y;
        how = m.how;
    }
    static void bind(baker::Binder<Unit>& b) {
        b.on<HitMsg>(&Unit::on_hit);
        b.on<MoveMsg>(&Unit::on_move);
        b.property("hp", &Unit::hp);
        b.property("x", &Unit::x);
        b.sends<MoveMsg>();
        b.sends("taunt");
    }
};

void append_node(std::string& out, const baker::Node& n) {
    baker::write(n, baker::string_out(out));
}

void append_error(std::string& out, const baker::Error& e) {
    out += "error: ";
    out += baker::to_string(e);
}

void append_hex(std::string& out, uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016" PRIx64, v);
    out += buf;
}

baker::Task cpp_task(baker::Scheduler&, std::string* out) {
    for (int i = 0; i < 3; ++i) {
        *out += "cpp task " + std::to_string(i) + "\n";
        co_await baker::delay(0.4);
    }
}

// The corpus, under `alloc`, on the calling thread: the transcript.
std::string run(const baker::Allocator& alloc) {
    std::string out;
    baker::Config cfg({.tweaks = nullptr}, alloc);
    baker::Context ctx(alloc);
    const baker::Context::Scope scope(ctx);
    ctx.global("difficulty", baker::Node(int64_t{3}));
    ctx.add_type<Unit>();
    ctx.add_message<HitMsg>("Damage dealt.");
    ctx.sends("repair");
    Unit u1;
    if (!ctx.add(u1, "u1")) return "cannot add u1";
    if (!ctx.func("half", [](float v) { return v * 0.5f; })) return "cannot bind half";
    if (!ctx.func("scale", [](double a, double b) { return a * b; })) return "cannot bind scale";
    if (!ctx.func("spawn_fx", [](baker::Symbol s) { return s; })) return "cannot bind spawn_fx";
    auto log = ctx.func("log", [&out](baker::Args a) {
        out += "log:";
        for (size_t i = 0; i < a.size(); ++i) {
            auto v = a.eval(i);
            out += ' ';
            if (v)
                append_node(out, *v);
            else
                append_error(out, v.error());
        }
        out += '\n';
        return baker::Node(int64_t{0});
    });
    if (!log) return "cannot bind log";
    log->evaluates_once();
    if (!baker::tools::bind_config_tools(ctx, cfg)) return "cannot bind the config tools";

    // The data, merged.
    for (const auto& [name, text] : {std::pair{"base", kBase}, std::pair{"over", kOver}})
        if (auto r = cfg.push_layer_text(name, text); !r) {
            append_error(out, r.error());
            out += '\n';
        }
    for (const baker::Error& e : ctx.run_autorun(cfg.autorun().items())) {
        append_error(out, e);
        out += '\n';
    }
    out += "== merged\n";
    baker::write_dta(*cfg.root(), baker::string_out(out));
    out += "\n== digests ";
    append_hex(out, cfg.digest());
    out += ' ';
    append_hex(out, cfg.stack_digest());
    out += "\n== reads\n";
    for (const char* path : {"enemy/grunt/hp", "enemy/brute/damage", "enemy/boss/hp",
                             "enemy/boss/rage", "enemy/grunt/speed", "numbers/7"}) {
        out += path;
        out += " = ";
        if (auto v = cfg.get<double>(baker::Path(path)))
            out += baker::to_string(baker::Node(*v));
        else
            append_error(out, v.error());
        out += '\n';
    }

    // Script. Each form's static bound (cost_bound) and what it spent: never more, and on
    // straight-line code that runs to the end, the same.
    out += "== eval\n";
    for (const std::string_view form : kForms) {
        out += "> ";
        out += form;
        out += "\n";
        auto tree = baker::read_string(form, "corpus.dta");
        if (!tree) return "cannot read a form";
        const baker::Node& node = (**tree)[0];
        const baker::CostBound bound = baker::cost_bound(ctx, node);
        constexpr uint64_t kLarge = 1'000'000'000;
        ctx.set_step_budget(kLarge);
        auto r = ctx.eval(node);
        const uint64_t spent = kLarge - ctx.steps_left();
        ctx.set_step_budget(baker::Context::kUnlimitedSteps);
        if (r)
            append_node(out, *r);
        else
            append_error(out, r.error());
        out += "\nbound ";
        out += bound.bounded ? std::to_string(bound.steps) : std::string("none");
        if constexpr (baker::kStepBudget) {
            out += ", spent " + std::to_string(spent);
            const bool straight = form.find("fib") == std::string_view::npos &&
                                  form.find("{if") == std::string_view::npos;
            if (bound.bounded && (spent > bound.steps || (straight && r && spent != bound.steps)))
                out += " MISMATCH";
        }
        out += '\n';
    }
    {
        std::string reply;
        baker::eval_request(ctx, "(7 {config.source enemy.grunt.speed})", baker::string_out(reply));
        baker::eval_request(ctx, "(8 {config.get numbers})", baker::string_out(reply));
        // A request's own budget: what it spends, and where it runs out.
        baker::eval_request(ctx, "(9 {fib 12})", baker::string_out(reply), {.steps = 10'000});
        baker::eval_request(ctx, "(10 {fib 20})", baker::string_out(reply), {.steps = 500});
        // An atomic request that fails leaves nothing it changed.
        baker::eval_request(ctx, "(11 {do {set $total 99} {new Ball b9 (lift 9)} {fib}})",
                            baker::string_out(reply), {.atomic = true});
        baker::eval_request(ctx, "(12 {do $total})", baker::string_out(reply));
        baker::eval_request(ctx, "(13 {b9 bounce 0})", baker::string_out(reply));
        out += "== replies\n" + reply;
    }

    // Tasks, ticked with fixed steps, some of them not exact in binary.
    out += "== tasks\n";
    if (auto h = ctx.scheduler().spawn(cpp_task(ctx.scheduler(), &out), "cpp"); !h) {
        append_error(out, h.error());
        out += '\n';
    }
    const double steps[] = {0.25, 0.25, 0.25, 0.25, 1.0 / 3, 1.0 / 3, 1.0 / 3, 0.1, 0.1, 1.0, 1.0};
    for (const double dt : steps) {
        ctx.scheduler().tick(dt);
        out += "tick, now ";
        out += baker::to_string(baker::Node(ctx.scheduler().now()));
        out += '\n';
    }
    out += "u1: hp " + std::to_string(u1.hp) + ", ";
    append_node(out, baker::Node(static_cast<double>(u1.x)));
    out += ", ";
    out += u1.how.str();
    out += '\n';

    // check(), its JSON, the repetition report, and the reference.
    out += "== check\n";
    baker::CheckReport report;
    baker::check(cfg, ctx, report);
    baker::tools::write_json(report, baker::string_out(out), &cfg.read_session());
    out += "\n== repeats\n";
    for (const baker::Repeat& r : baker::find_repeats(*cfg.root())) {
        append_node(out, r.form);
        out += ' ' + std::to_string(r.nodes) + ' ' + std::to_string(r.sites.size()) + '\n';
    }
    out += "== reference\n";
    baker::tools::write_reference_json(ctx, baker::string_out(out));
    out += '\n';
    return out;
}

// The corpus on a thread started for it.
std::string run_on_worker(const baker::Allocator& alloc) {
    std::string out;
    std::thread worker([&] { out = run(alloc); });
    worker.join();
    return out;
}

// Every word of the corpus, interned backwards, after names it never uses: each corpus name
// gets another index and another place in the table than a fresh process gives it.
void intern_out_of_order() {
    for (int i = 0; i < 1000; ++i) (void)baker::Symbol("unrelated_" + std::to_string(i));
    std::vector<std::string> words;
    auto collect = [&](std::string_view text) {
        std::string word;
        for (const char c : text) {
            if (c == ' ' || c == '\n' || c == '(' || c == ')' || c == '{' || c == '}' || c == '[' ||
                c == ']' || c == '$' || c == '#' || c == '"' || c == '\'') {
                if (!word.empty()) words.push_back(word);
                word.clear();
            } else {
                word += c;
            }
        }
        if (!word.empty()) words.push_back(word);
    };
    collect(kBase);
    collect(kOver);
    for (const std::string_view f : kForms) collect(f);
    for (auto it = words.rbegin(); it != words.rend(); ++it) (void)baker::Symbol(*it);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: baker_determinism plain|scrambled OUT\n");
        return 2;
    }
    const std::string_view layout = argv[1];
    std::string first, second;
    if (layout == "plain") {
        first = run(baker::default_allocator());
        second = run_on_worker(g_scrambler.allocator());
    } else if (layout == "scrambled") {
        if (!baker::set_default_allocator(g_scrambler.allocator())) {
            std::fprintf(stderr, "Baker allocated before main\n");
            return 1;
        }
        intern_out_of_order();
        first = run_on_worker(g_scrambler.allocator());
        second = run(baker::default_allocator());
    } else {
        std::fprintf(stderr, "unknown layout '%s'\n", argv[1]);
        return 2;
    }
    std::FILE* f = std::fopen(argv[2], "wb");
    if (!f || std::fwrite(first.data(), 1, first.size(), f) != first.size()) {
        std::fprintf(stderr, "cannot write %s\n", argv[2]);
        if (f) std::fclose(f);
        return 1;
    }
    std::fclose(f);
    if (first != second) {
        size_t at = 0;
        while (at < first.size() && at < second.size() && first[at] == second[at]) ++at;
        const size_t from = at > 80 ? at - 80 : 0;
        std::fprintf(stderr, "the two passes differ at byte %zu:\n--- first\n%s\n--- second\n%s\n",
                     at, first.substr(from, 240).c_str(), second.substr(from, 240).c_str());
        return 1;
    }
    if (const size_t at = first.find(" MISMATCH"); at != std::string::npos) {
        const size_t from = first.rfind("\n> ", at);
        std::fprintf(stderr, "a form spent more than its bound, or not its exact bound:\n%s\n",
                     first.substr(from == std::string::npos ? 0 : from, at - from + 9).c_str());
        return 1;
    }
    std::printf("%s: %zu bytes, the same in both passes\n", argv[1], first.size());
    return 0;
}
