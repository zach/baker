# Baker

Baker is a focused, MIT-licensed C++20 library for data and scripting, in the spirit of
Harmonix's DataArray (Eric Malafeew, *Data-Driven Programming Made Easy*, GDC 2005). It
reads a Lisp-like text format into trees, stacks files into layers that reload while the
program runs, and evaluates commands written in the same format.

Its first promise: turning a hardcoded constant into a configured, hot-reloadable,
designer-editable value costs one line.

```cpp
// Before:
const float kBoxWidth = 2.0f;

// After: read from data, reloaded when the file changes, tunable live and saved back.
static baker::Tweak<float> kBoxWidth{"box.width", 2.0f, {.range = {0, 10}, .desc = "Box width"}};

float w = kBoxWidth;  // one relaxed atomic load
```

## Five minutes to a working tweak

You need CMake 3.20, Ninja or Make, and a C++20 compiler (GCC 13, Clang 18, or MSVC 2022).

**1. Build Baker.** This builds the library, its tests, and the examples:

```sh
git clone https://github.com/zach/baker.git && cd baker
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

**2. Write the data.** `examples/quickstart/default.dta` holds one value, with the metadata
a tuning panel would show. `;` starts a comment; an array is `(tag values...)`, and a path
like `player.speed` walks tags from the top.

<!-- file: examples/quickstart/default.dta -->
```dta
; The values the game reads, by path: player.speed is 4.5 here.
(player
   (speed 4.5 (@range 0 10) (@desc "Run speed, in m/s")))
```

**3. Replace the constant.** `examples/quickstart/main.cpp` is the whole program. A
`Tweak` registers itself when the program starts; the `Config` binds every tweak to the
value at its path, and binds them again on each reload. A missing path is not an error:
the default stands.

<!-- file: examples/quickstart/main.cpp -->
```cpp
// The five-minute path: a constant becomes a tweak, read from default.dta and reloaded.
#include <baker/config.hpp>

#include <cstdio>
#include <iostream>
#include <string>

// Before: const float kPlayerSpeed = 4.0f;
static baker::Tweak<float> kPlayerSpeed{"player.speed", 4.0f};

int main() {
    baker::Config cfg;  // binds every Tweak in the program
    if (auto r = cfg.push_layer("default", "default.dta"); !r) {
        std::printf("%s\n", baker::to_string(r.error()).data());
        return 1;
    }
    std::printf("player speed %g\n", double(kPlayerSpeed));

    // Edit default.dta, save, and press Enter. A game calls reload() once a frame instead.
    for (std::string line; std::getline(std::cin, line);) {
        if (auto r = cfg.reload(); !r) std::printf("%s\n", baker::to_string(r.error()).data());
        std::printf("player speed %g\n", double(kPlayerSpeed));
    }
    return 0;
}
```

Every call that can fail returns `Expected<T>`, which holds the value or a located
`Error`; Baker never throws.

**4. Run it, then change the data.**

```sh
cd examples/quickstart
../../build/examples/baker_example_quickstart
```

It prints `player speed 4.5`. Change `4.5` to `6` in `default.dta`, save, and press
Enter: it prints `player speed 6`. Break the file (delete a parenthesis) and press Enter:
the reload reports the file and line, and the old value stays. Your program never
restarted.

**5. Use it in your own project.**

```cmake
include(FetchContent)
FetchContent_Declare(baker GIT_REPOSITORY https://github.com/zach/baker.git GIT_TAG v0.10.0)
FetchContent_MakeAvailable(baker)
target_link_libraries(game PRIVATE baker::baker)
```

Call `cfg.reload()` once a frame, or when a file watcher fires. That is the loop: edit,
save, see it.

## What else is there

### Data and layers

- **Lookup.** `find_float("price")`, `get<int>("menu.eggs.price")`, and `Convert<T>` for
  your own types; every failure says what, where, and how it got there:
  `baker: 'price' is float, not int  (menu.dta:3, at menu/eggs)`.
  [Language guide](docs/language.md#data).
- **Layers and write-back.** Stack `default`, `platform`, a per-user `local` layer, and
  live-ops overlays; ask any value where it came from (`source()`); tune it live and write
  it back to its file as a one-line diff; flip experiment layers A/B; snapshot and restore.
  [Cookbook](docs/cookbook.md), [`examples/config`](examples/config).
- **Live ops.** Overlays pushed into a shipped build, frozen except for what
  `live_layers` allows, rolled back with one call. [Cookbook: live ops](docs/cookbook.md#live-ops),
  [`examples/live-ops`](examples/live-ops).
- **Shapes.** `#shape (boss_phase (enter_at float (@range 0 1)) ...)` declares what data
  should look like; a Config validator reports violations at load, located.
  [Language guide](docs/language.md#shapes).
- **Whole fields.** `(when any (@whole))` in a shape makes an expression or list written as
  data one value: a layer that writes it replaces it instead of merging by tag.
  [Language guide](docs/language.md#a-field-that-is-one-value-whole).
- **Record identity and renames.** `(@id ...)` gives a record an ID that survives a rename;
  `(@aka old)` keeps an old key answering in overlays; `rename` moves a key and everything
  that names it; `(asset KIND)` fields are checked against the files on disk.
  [Cookbook](docs/cookbook.md#renaming-a-record-a-field-and-naming-a-file).
- **Views.** A shape marked `(@view)` generates a C++ struct, its reader and a digest of
  its layout; `baker_generate_views` keeps them current in the build, and `check` reports
  a struct compiled against another layout.
  [Baker from C++](docs/cpp.md#views-a-c-struct-from-a-shape),
  [`examples/content-tables`](examples/content-tables).
- **Baked tables.** `Table<T>` holds a viewed table's records as plain structs, rebuilt
  from the merged data at each change and read by index (one load), key, path, record ID
  or parent; a stack image ships the contract layers and the tables in one file.
  [Baker from C++](docs/cpp.md#tables-a-keyed-shapes-records-packed).
- **The binary cache.** A tree written as it lies in memory and loaded in one read; a
  Config with `cache_dir` keeps one per layer, and `baker_bake` makes them in a build step.
  [Cookbook](docs/cookbook.md#the-binary-cache-in-a-build-step).

### Script

- **Script.** Commands like `{* $x 2}` evaluate lazily, so `if` is an ordinary function.
  Native functions bind in one line with types deduced; `{func}` defines script ones;
  `check` finds bad calls before anything runs; `eval` serves consoles.
  [Language guide](docs/language.md#script), [reference](docs/script-reference.md),
  [`examples/scripting`](examples/scripting), [`examples/remote-console`](examples/remote-console).
- **Objects and messages.** `Object<T>` makes a C++ type callable from script, with
  methods, properties, and script handlers attached by `{class}`; typed messages go C++ to
  C++ without building a node. [`examples/objects`](examples/objects).
- **Events in data.** A class declares what it handles, `(@handles damage repair)`, and C++
  registers what it sends; `check` warns at a handler nothing sends, and the kit's
  `messages NAME` shows both sides.
  [Cookbook](docs/cookbook.md#events-in-data-who-handles-and-who-sends).
- **Budgets and bounds.** A step budget for one evaluation,
  `ctx.eval(node, {.steps = 5'000})`; declared native costs; `cost_bound` before running;
  and atomic evaluation that undoes a failed command.
  [Cookbook](docs/cookbook.md#budgets-for-script-you-did-not-write).
- **Tasks.** C++20 coroutines (`co_await delay(t)`) whose frames come from a pool, and
  script tasks (`delay_task`, `interp_task`, `thread_task`); the host calls `tick(dt)`.
  [`examples/tasks`](examples/tasks).
- **Packs and levels.** `#require` reads a shared file once per session; a pack declares
  its level (`engine`, `game`, `task`), and a harder pack using a softer one's macro or
  function is warned about. [Language guide](docs/language.md#packs-and-levels).

### Tools and the pipeline

- **The host kit.** `baker::host` gives a game the loop every host writes the same way:
  it watches the stack's files and reloads on a save (reading and parsing on the game's job
  system if it has one), serves a remote console on loopback within a per-frame budget,
  and runs `check`, `reference`, `eval`, `diff`, `promote` and the other tool commands from
  the game's own binary.
  [Baker and your tools](docs/tools.md#the-host-kit), [`examples/host`](examples/host).
- **A tuning harness.** Dear ImGui panels generated from the tweaks and shapes, an `eval`
  console, provenance on hover, write-back, and reload telemetry.
  [`examples/harness-imgui`](examples/harness-imgui).
- **Harness instrumentation.** Edit-to-see time per file and per layer (`loop_stats`), a
  journal of every live edit and whether it was kept, a change log with undo and redo,
  pack owners and stages, `origin` for
  generated files, a repetition report, and `check` output as versioned JSON.
  [Cookbook](docs/cookbook.md#reload-callbacks-migrate-or-punt),
  [language guide](docs/language.md#checking-before-running).
- **Upgrading data.** `baker_migrate` rewrites data written for an older Baker, in `.dta`
  files, C++ string literals and Markdown; `tools::migrate_text` gives each old form with
  its fix, for an editor or a CI step. A layer check warns when a layer would fold a list
  of same-tagged records into one. [Baker and your tools](docs/tools.md).

Public headers include no standard containers or strings (an engine that bans the STL can
use them); text comes out through a `TextSink`. `<baker/std_interop.hpp>`,
`<baker/std_script.hpp>` and `<baker/tools/std_tools.hpp>` add `std::string` forms for
hosts that want them. `<baker/fwd.hpp>` declares Baker's types and includes only
`<cstdint>`, for a header of yours that only names them: it compiles in a few
milliseconds, where any other Baker header takes about half a second.

## Measured

Release builds, GCC 13 on the development container (Xeon, 2.8 GHz); the benchmarks are
in `bench/` (`-DBAKER_BUILD_BENCH=ON`).

| | | |
|---|---:|---|
| Reading a `Tweak<float>` | one load | checked in the generated assembly |
| `find_float` on a 20-child array, warm | ~9 ns | no allocation |
| A native call, `{add 1 2}` | ~31 ns | no allocation |
| A typed message, `bob.handle(HitMsg{1})` | ~9 ns | no allocation |
| `tick` with 10,000 tasks asleep | 5–7 ns | |
| Parsing text | 121–131 MB/s | |
| A 6.2 MB tree from the binary cache | 2.3–2.5 ms | one allocation |
| An 18 MB layer from text into a Config | 45 ms | |
| Checking 50,000 shaped instances | 6.5 ms | |
| A baked table's row by index, one field | ~0.7 ns | a load |
| A baked table's row by record ID | ~7 ns | |

## Building

```sh
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

Targets: `baker::data` (data, lookup, config, tweaks, the cache, baked tables; usable
alone), `baker::script` (evaluation, objects, tasks), `baker::shape` (shapes, and the views
they generate), and `baker::baker` (all of them). `baker::tools` holds what only tools call
(the reference, the layer tools, the console's commands, checking without the game), and
`baker::host`, the host kit, is a separate library over them: the file watcher, the
remote console, the edit-to-see loop, and the tool commands a game runs from its `main`
([Baker and your tools](docs/tools.md#the-host-kit)).

| Option | Default | Effect |
|--------|---------|--------|
| `BAKER_BUILD_SCRIPT` | `ON` | Build `baker::script` |
| `BAKER_BUILD_SHAPE` | `ON` | Build `baker::shape` |
| `BAKER_BUILD_HOST` | `ON` with `BAKER_BUILD_SCRIPT` | Build `baker::host`, the host kit |
| `BAKER_BUILD_TESTS` | `ON` when top-level | The test suite |
| `BAKER_BUILD_EXAMPLES` | `ON` when top-level | `examples/`, each run by CTest |
| `BAKER_BUILD_HARNESS` | `OFF` | `examples/harness-imgui`; fetches Dear ImGui and GLFW |
| `BAKER_BUILD_TOOLS` | `ON` when top-level | `baker_parse_corpus`, `baker_migrate`; `baker_bake` is always built |
| `BAKER_BUILD_BENCH` | `OFF` | `bench/` |
| `BAKER_BUILD_FUZZERS` | `OFF` | libFuzzer targets (Clang) |
| `BAKER_ATOMIC_REFCOUNT` | `ON` | `OFF` for single-threaded programs |
| `BAKER_SHIPPING` | `OFF` | Reload and live edits inert; `dev_only` tweaks keep defaults |
| `BAKER_USE_EASTL` | `OFF` | Internal containers from EASTL (fetched) |
| `BAKER_RTTI` | `ON` | `OFF` builds Baker without RTTI (`-fno-rtti`, `/GR-`), for a game built without it, or one that never derives from `baker::ObjectBase` with RTTI on: such a class needs the typeinfo Baker otherwise emits |
| `BAKER_STEP_BUDGET` | `ON` | `OFF` compiles out the step count behind `Context::set_step_budget`, five instructions a call, for a game that runs no script it did not write |
| `BAKER_SANITIZE` | empty | e.g. `address,undefined` |

Android: CMake builds get C++20 from the targets; with `ndk-build`, add
`APP_CPPFLAGS += -std=c++20`.

## Documentation

- [`docs/language.md`](docs/language.md): the language, from data to script.
- [`docs/cookbook.md`](docs/cookbook.md): patterns, live ops among them.
- [`docs/cpp.md`](docs/cpp.md): Baker from C++: views, tables and the stack image.
- [`docs/tools.md`](docs/tools.md): what Baker gives tools, and what it leaves to your game.
- [`docs/script-reference.md`](docs/script-reference.md): every built-in, generated.
- [`docs/reply-json.md`](docs/reply-json.md): one-line JSON replies for tools and consoles.
- [`docs/reference-json.md`](docs/reference-json.md): the vocabulary, tweaks and shapes as JSON.
- [`docs/sim-json.md`](docs/sim-json.md): scenarios, objectives, and their results as JSON.
- [`docs/check-json.md`](docs/check-json.md): the `check` report as JSON.
- [`docs/assets-json.md`](docs/assets-json.md): the assets the data names, as JSON.
- [`docs/changes-json.md`](docs/changes-json.md): the change log and a promotion's changes as JSON.
- [`docs/format-json.md`](docs/format-json.md): `format`'s edits to each file, as JSON.
- [`CHANGELOG.md`](CHANGELOG.md): what each release changed.

## License

MIT. See `LICENSE` and `THIRD_PARTY.md`.
