# Baker cookbook

Patterns for using Baker well. The [language guide](language.md) says what each piece is;
this says how they fit a studio's day. Each pattern links the example that runs it.
Snippets leave out the handling of the `[[nodiscard]]` `Expected` results most calls return;
the examples handle each one.

- [Group parameters under the code that owns them](#group-parameters-under-the-code-that-owns-them)
- [Tweaks in practice](#tweaks-in-practice)
- [Reload callbacks: migrate or punt](#reload-callbacks-migrate-or-punt)
- [One project file for the game and its tools](#one-project-file-for-the-game-and-its-tools)
- [Personal layers: `local`](#personal-layers-local)
- [Experiments and A/B comparison](#experiments-and-ab-comparison)
- [Live ops](#live-ops)
- [The binary cache in a build step](#the-binary-cache-in-a-build-step)
- [Views in the build](#views-in-the-build)
- [Renaming a record, a field, and naming a file](#renaming-a-record-a-field-and-naming-a-file)
- [Content packages: patches, DLC, and mods](#content-packages-patches-dlc-and-mods)
- [Budgets for script you did not write](#budgets-for-script-you-did-not-write)
- [Linking a shipped game](#linking-a-shipped-game)
- [Memory budgets](#memory-budgets)
- [Harness packs](#harness-packs)
- [Events in data: who handles and who sends](#events-in-data-who-handles-and-who-sends)
- [A developer console over `eval`](#a-developer-console-over-eval)
- [Threads](#threads)
- [Agreeing on the data: lockstep, replays, saves](#agreeing-on-the-data-lockstep-replays-saves)
- [Stable IDs for names](#stable-ids-for-names)
- [Repro scripts](#repro-scripts)

## Group parameters under the code that owns them

Put a subsystem's parameters under one tag (`(renderer ...)`, `(audio ...)`) and have only
that subsystem read them. Reading another subsystem's parameters is bad form even though a
global database makes it possible. Baker enforces nothing, but hot reload depends on it:
`cfg.on_reload("renderer", rebuild)` fires when the `renderer` subtree changes, so a group
is the unit that gets refreshed and notified together.

## Tweaks in practice

A tweak replaces a constant where the constant was:

```cpp
static baker::Tweak<float> kJumpHeight{"player.jump.height", 1.2f,
                                       {.range = {0.5, 3}, .step = 0.1, .desc = "Peak, in m"}};
```

- **Declare tweaks at namespace scope.** A function-local static adds a guard check to
  every read. At namespace scope, reading a `Tweak<float>` is one relaxed atomic load,
  checked in the generated assembly by a test.
- **Read a tweak once into a local before a hot loop.** A read is an atomic load, which no
  compiler hoists out of a loop, so `for (...) v[i] *= speed;` multiplies one float at a
  time where `const float s = speed;` first lets the loop use SIMD (GCC and Clang, -O3).
  Reading once also gives the loop one value even if a reload lands meanwhile.

  ```cpp
  const float s = speed;                 // one read a frame
  for (float& v : velocities) v *= s;    // vectorized
  ```
- **The default is the old constant.** A path the data does not set keeps it, and that
  is never an error: a tweak can go in before anyone writes its data.
- **Metadata belongs in the data once someone tunes it.** The code's `TweakMeta` is a
  starting point; `(height 1.4 (@range 0.5 4) (@note "4 breaks the level 3 ceiling"))` in
  the data wins, and `@note` exists only there: a remark from whoever tuned the value for
  whoever tunes it next. A value of several numbers takes metadata the same way:
  `(tint 0.9 0.5 0.2 (@range 0 1))` is three numbers, which a tool shows as a color.
- **Types.** Any `T` with a `Convert<T>` works. One whose `std::atomic` is lock-free reads
  with a load; another (`std::string`, `std::vector<float>`) reads through `get()`, whose
  reference stays valid until the next reload.
- **Paths made at runtime.** A scripting host or an editor that makes tunables from its own
  scripts passes the path as a `Symbol`: `Tweak<float>(Symbol(path), 1.0f, {}, registry)`.
  A symbol lives as long as the program, so the path outlives the tweak; a `const char*`
  must, which is why code writes literals. Each new path stays interned, so make such
  tweaks once, at startup or at a load. `TweakMeta`'s strings must outlive the tweak too;
  a symbol's `str()` does.
- **`on_change`** runs after the value changes, on the thread that changed the Config,
  for the few values whose change must do something (resize a buffer).
- **`dev_only`** marks a tweak a shipped build must not take from data: under
  `BAKER_SHIPPING` it keeps its default, and `set()` is refused. Use it for cheats and
  debug switches.
- **`optional`** marks a tweak the data may leave out: its default, from your own content
  (an asset file's values bound as tweaks so layers can retune them by name), is the value,
  and a layer supplies one only to change it. `check` then does not warn that the data lacks
  it, which for a library of records would be a warning per field; it still holds a value a
  layer does supply to the tweak's type, range and allowed values, and still warns of a
  misspelt sibling. The reference's JSON names it. Leave it off for a constant the data
  must carry. It is for checking only: a shipping build keeps no flag.
- **Tests** give a tweak its own `TweakRegistry` and Config, so they do not share the
  global one.

`examples/one_line_tweak` and the
[README's five-minute path](../README.md#five-minutes-to-a-working-tweak) run them.

## Reload callbacks: migrate or punt

When a group's data changes, its subsystem either rebuilds from scratch (*punts*) or moves
its runtime state onto the new values (*migrates*). Punting is the default and needs no
code beyond the rebuild:

```cpp
cfg.on_reload("renderer", [&] { renderer.rebuild(); });   // punt
cfg.on_reload(
    "audio", [&] { audio.restart(); },                     // the punt, if migration declines
    [&] {                                                  // migrate first
        if (!audio.can_retune(cfg)) return baker::Reload::Punt;
        audio.retune(cfg);
        return baker::Reload::Migrated;
    });
```

- A callback fires only when its group's subtree changed, after every tweak has its new
  value, for a reload, a layer pushed, removed, or toggled, and a restore alike.
- Punt first. Migrate only where a rebuild loses state someone is looking at (a playing
  sound, a camera mid-move), and let migration decline when the change is too large.
- A reload that fails to parse changes nothing: no callback fires, and the old tree stays.
- `cfg.on_reload_complete(...)` sees each change's `ReloadRecord`: seven timed stages (scan,
  write-back's write, read, parse, merge, bind, notify), how many files reloaded and tweaks
  changed, and how many callbacks migrated or punted. Give it
  `ReloadRequest{.origin_ns = saved_at}` from a file watcher, and the record measures edit
  to effect.
- Call `cfg.mark_visible()` once a frame, when it presents: it costs one branch when
  nothing is waiting. `cfg.loop_stats()` then gives, per file and per layer, the median and
  worst time from a saved edit to the frame that showed it, over the last 32 edits, with
  failed reloads counted. Polling for changes does not dilute it.
- **Watching files.** The host kit's `baker::host::Live` does all of this: it watches the
  stack's files, reloads with the save's time, and marks the frame visible ([Baker and
  your tools](tools.md#the-host-kit)). To watch them yourself (an engine or editor that
  already watches files), `cfg.stack_files()` lists every file the layers were read from:
  each layer's file, the files its `#include`s reached, and those they looked for and
  missed, with the layer each belongs to and the path as the reader was given it. Call
  `reload()` only when one of these changes, with the save's time as `origin_ns`.
  `cfg.stack_files_epoch()` moves whenever the list does, so checking it costs one
  comparison a frame. `baker::host::Watcher` is the kit's watcher on its own.

`examples/config` runs a reload that rebuilds the audio group and leaves the renderer alone.

## One project file for the game and its tools

A game's layer stack, pack levels, include directories, and defines are usually set up in
its C++ `main`. A tool that opens the data (an editor checking as you type, a CI check, an
agent) then needs a second copy of that setup, which drifts. A project file holds it once,
and the game and every tool read it.

```dta
; baker-project.dta, at the root a tool opens
(project
   (pack_levels engine game task)     ; hardest first
   (include_dirs "data")              ; searched after an including file's directory
   (defines PC)                       ; flags, as #ifdef sees them
   (reference "build/reference.json") ; for tools: where the build writes the reference
   (tool "build/bin/my_game")         ; for tools: the binary that answers the commands
   (console 4555)                     ; for tools: the port the game's console listens on
   (format (indent 3) (width 100))    ; how its files are laid out, by format and write-back
   (assets (mesh ".glb" ".fbx"))      ; the kinds (asset KIND) fields name, and their files
   (scenarios "sim")                  ; for sim: scenarios and objectives (docs/sim-json.md)
   (objectives "metrics")
   (layers                            ; bottom to top
      (default "data/default.dta")
      (mods (dir "mods") optional)    ; a layer for each mod in mods/
      (handheld "data/handheld.dta" (when (and HANDHELD (not PC))))
      (local "data/local.dta" optional dev_only)
      (agent "data/agent.dta" optional dev_only)))
```

```cpp
auto project = baker::read_project("baker-project.dta");
if (!project) return report(project.error());
baker::Config cfg;
if (auto r = baker::open_project(cfg, *project); !r) return report(r.error());
```

- **Paths** are relative to the project file's directory unless absolute. A path that
  begins with a scheme, as an engine names its virtual roots (`"user://baker/local.dta"`),
  is absolute and kept exactly as written, through to the reader, the writer and
  `source()`. Serve it from your reader. A reader that cannot open it reads an optional
  layer as empty.
- **Layer flags:** `optional` makes a missing file an empty layer; `disabled` keeps a layer
  in the stack, skipped by the merge, for a panel to toggle; `dev_only` marks a layer for
  development only (one person's tuning, an agent's proposal awaiting review), which a
  shipping build never pushes even when its file is present. A `(dir "path")` entry is a
  directory of layers, one for each file or folder in it (see
  [Content packages](#content-packages-patches-dlc-and-mods)); its
  flags apply to every layer it finds.
- **A condition:** `(when COND)` keeps a layer in the merge only while the session's
  defines say so: a platform's differences, a demo build's store, an experiment for one
  build. COND is a define's name, `(not C)`, `(and C C...)` or `(or C C...)`, read as
  `#ifdef` reads names, unexpanded. The layer is pushed and read either way; while its
  condition does not hold it is skipped as a disabled one is. `set_defines` applies every
  condition again in its one merge, `explain` lists a layer's condition with its values,
  and `Config::layer_condition` gives it to a panel. With `disabled` too, it is off until
  enabled, and then still under its condition. In C++, `push_layer(name, path, {.when =
  "(not PC)"})`.
- **Packaging:** a build step that copies the data directory whole would ship those files
  too. It reads the project instead and leaves out each layer whose `dev_only` is set, by
  the path the project names; a file such a layer only `#include`s is the step's to know.
- **Leaving layers out:** `open_project(cfg, project, {.skip = {"local"}})` leaves out one
  person's own tuning, so a simulation or a check gives the same results on every machine;
  `{.skip_dev_only = true}` leaves out every `dev_only` layer, as a shipping build does.
- **Mistakes are located.** A key the format does not know is an error with its file,
  line and column, so a typo is found rather than ignored.
- **Every entry keeps where it is written:** each layer's name and path (`name_at`,
  `path_at`), each pack level, include directory and define (`at`), and the reference, as
  a line and a column in characters. A tool can underline a layer whose file is missing.
- **Every problem at once:** `open_project(cfg, project, {.go_on = true})` pushes every
  layer that reads and returns a `ProjectProblem` (the layer's name and its error) for each
  one that does not. A layer that does not read is left out, and the layers above it read
  over the ones below. Without `go_on`, as a game opens it, the first error stops it.
- **The reference** names the file the game's build writes with
  `tools::write_reference_json`, for tools that check data without the game.
  `read_project` returns the path in `Project::reference` and does not ask that it exist;
  a game ignores it.
- **Finding the project:** `find_project(path)` returns the nearest `baker-project.dta`
  in `path` or a directory above it, or nothing, so an editor opened on a folder holding
  several games finds each file's project. Give it a reader to look through the editor's
  files instead of the disk.
- **The project file reaches no other file:** an `#include` in it is refused.
- **An editor's unsaved buffer** reaches `read_project` through a reader, as it reaches the
  layers through `cfg.session().set_reader(...)`; set the reader before `open_project`.
- **A packaged game** may ship without the file and build the same `Project` in code,
  then call `open_project` with it, so both paths open one stack.

## Personal layers: `local`

Each developer gets a layer of their own, for tuning without touching shared files or
blocking anyone. It is a convention, not a mechanism: Baker never looks up user names.

```cpp
cfg.push_layer("default", "config/default.dta");
cfg.push_layer("platform", "config/ps5.dta");
cfg.push_layer("local", "config/local/" + user + ".dta", {.optional = true});
cfg.push_layer("patch-2026-10-11", overlay);   // live patches go above local
```

- Push it above the shared layers and below live patches.
  [Experiment layers](#experiments-and-ab-comparison) sit below the live overlays too, so a
  developer reproducing a live problem sees what players see, with their own tuning on top
  only if they enable it.
- `{.optional = true}` makes a missing file an empty layer. The next `reload()` picks the
  file up once it exists, and `write_back_to(path, "local")` creates it.
- Keep the directory out of version control:

  ```gitignore
  config/local/
  ```

- To keep a value for yourself, tune it, then `write_back_to(path, "local")`. To share an
  experiment, `promote("local", "default")` writes its entries into the shared file as one
  reviewable diff, or nothing if any entry cannot be written.

`examples/config` writes a value into a `local` layer that did not exist;
`examples/harness-imgui` pushes `local/<user>.dta` this way.

### Before quitting

Check what was tuned and not kept.

- **`cfg.unsaved()`** lists the paths.
- **The change history.** `cfg.set_change_history(n)` keeps the last `n` transactions of
  change records, each with its whole old and new values, the record's ID, the layer
  written and the old value's source. It is off unless asked for: with it on, a live edit
  allocates its values' trees and the merged tree is rebuilt at once.
- **What it records.** A layer pushed, removed or reloaded, a restore, a write-back and a
  promotion each record what changed in the merged tree: keyed records added, removed or
  renamed (by ID or alias), values set, lists appended to or dropped from, children
  reordered, and the lines a promotion wrote.
- **Transactions.** `begin_transaction`/`end_transaction` make a drag or a command one step.
- **Undo and redo.** `cfg.undo()` returns to before the latest transaction, in memory, as
  `restore` does, and `cfg.redo()` applies it again. A promotion is one step, and the files
  it wrote stay written, named in its transaction.
- **The journal.** `cfg.journal(fn)` visits every live edit of the session (up to the last
  256) with its old and new values, where the old one came from, and whether it was
  written, reverted, or superseded. A harness can warn at exit, and the journal's
  counts say how much tuning was kept.

## Experiments and A/B comparison

Put a variant in its own layer and flip it:

```cpp
cfg.push_layer("boss-slower", "config/experiments/boss-slower.dta");
cfg.push_layer("boss-faster", "config/experiments/boss-faster.dta");
cfg.toggle_layer("boss-faster");               // A
cfg.toggle_layer("boss-faster");               // B
auto changes = baker::tools::layer_effect(cfg, "boss-faster"); // what it actually changes
auto ab = baker::tools::diff(cfg, "boss-slower", "boss-faster");
```

A disabled layer keeps its place and is skipped by merging, provenance, and write-back.
Live tuning goes to the `scratch` layer, so "my tuning versus the files" is also a toggle:
`cfg.toggle_layer("scratch")`.

`source()` names the layer a value comes from; `tools::explain(cfg, path)` names every layer
that has a say, bottom to top. Each entry gives the layer, its values (one node each, so
`(aim 0 0)` is two and `(aim (0 0))` one), its file and line, and how it stands:

- `Wins`: it supplies the value `get` returns.
- `Shadowed`: a layer above overrides it.
- `Removes`: it holds `(key #remove)` for the key or an ancestor.
- `Composes`: it holds `(key #append ...)` or `(key #drop ...)`, which changes the value
  below it; its `op` names the verb.
- `Disabled`: a toggled-off layer that would bring the value back.

A tweak at the path adds a first entry, `code`, holding its default.

```
default      shadowed  2    default.dta:2
boss-faster  disabled  3    boss-faster.dta:1
scratch      wins      2.5
```

`cfg.snapshot()` and `cfg.restore(s)` capture and return to an exact state (the layer
stack, each layer's trees, and scratch) without reading files. Two snapshots make A/B
comparison of two tuned states one call each.

## Live ops

A shipped game changes its data without a new build by taking **overlays**: small files of
only what changes, each pushed as a layer of its own above everything shipped. A layer is
the whole mechanism: merging applies it, provenance names it, `layer_effect` says what it
changes, and removing it takes it back. An overlay's life is a flow: check it, stage it,
apply it at a boundary, and roll it back. `examples/live-ops` runs each step below.

### Environment boundaries

Development, QA, and live are separate layer stacks, built from separate directories, and
the difference between them is what each is allowed to change after it starts.

```
config/default.dta           shared, checked in, shipped
config/platform/ps5.dta      shipped
config/local/<user>.dta      development only, never checked in
overlays/qa/...              pushed to QA builds
overlays/live/...            pushed to players, after QA
```

- A development build reloads files, takes live edits, and writes back.
- A shipped build loads its data, then calls `freeze()`. After that, reloads, layer
  changes, and live edits are refused, unless `ConfigOptions::live_layers` allows layer
  changes: `Config({.live_layers = true})` is the one door overlays come through. Under
  `BAKER_SHIPPING`, reload, toggles, `set()`, write-back, and `promote()` are inert
  whatever the options say, and `dev_only` tweaks keep their defaults.
- An overlay arrives as text from the studio's server; push it with
  `cfg.push_layer_text("patch-2026-10-17", text)`, whose name labels its errors and its
  provenance, and which reads it as text only, refusing an `#include`
  ([Applying](#applying)).
- Do not push a QA overlay to live by copying it into the live directory by hand; promote
  it through the same review a code change gets ([Version history](#version-history)).

### Version history

- **Overlays are files in version control**, one per change, named by the date it ships
  and what it does: `overlays/live/2026-10-17-double-xp.dta`. A comment at the top says
  when it goes out and when it comes back. The history of live data is then `git log
  overlays/live`, and each change has its review.
- **The layer's name is the file's name**, so `source()` on any value in a player's game
  names the overlay that set it, and a bug report can carry it.
- **`snapshot()` beside a repro.** When QA captures a bug, capture the Config's state with
  it; restoring the snapshot gives back the exact values, overlays included, without
  reading files that may have changed since.

### An overlay is a pack

An overlay that leaves the studio is a file with a name, a version, and the base it was made
for. The shipped data declares itself a pack too, so an overlay can say which base it
needs:

```dta
; data/default.dta
#pack (game_data (level game) (version "1.0"))

; overlays/2026-10-17-double-xp.dta
#pack (double_xp_1017 (level live) (version 1) (requires (game_data "1.0")))
#origin ("liveops console, ticket 4412" (tool baker-publish))
(event (xp_multiplier 2) (banner "Double XP all weekend!"))
```

- With the pack levels set (`cfg.session().set_pack_levels({"game", "live"})`), an overlay
  made for game data `"1.1"` is warned about against `"1.0"`. Under `warnings_refuse` it is
  refused.
- `#origin` carries into provenance. `source("event.xp_multiplier")` names the
  overlay's layer, the ticket, and the publishing tool, so an operator can see what is live
  and why.
- The pack's `requires` and its `origin` are read with the text. A tree read separately
  and pushed directly carries neither.

### Checking an overlay

A shipped game should take an overlay only after checking it, and only within bounds it
declares. The same checks run in CI, before the overlay reaches the server.

- **Shapes.** Declare, in the shipped data, the shapes of everything an overlay may set,
  with ranges: `(event (drop_rate float (@range 0 1)))`. With
  `cfg.add_validator(baker::shape::validator(), {.any_thread = true})`, the shapes judge
  every push and every check of an overlay before it is pushed: `examples/live-ops` refuses
  an overlay that sets a 15% drop rate as `15`. They judge only the records the overlay
  names, and those that name a record it removes, so a warning that stands in the shipped
  data does not refuse every overlay under `warnings_refuse`.
- **Script.** An overlay that carries script (`(on_event {grant_xp 2})`) gets
  `baker::check` against a Context with the game's functions bound: a wrong call is an
  error before a player runs it. `cfg.add_validator(baker::check_validator(ctx))` checks
  every push in a development build.
- **Checks only, in shipping.** A validator only warns after a merge, so a shipping game
  that judges overlays can add it with `{.checks_only = true}`: it runs in every check and
  every push with a policy, where it can refuse, and never after a change, where its
  whole-tree walk would cost a frame for nothing. `baker::host::Live` does this in shipping.
- **In CI**, run both over every file under `overlays/`, stacked on the shipped data, on
  every change. An overlay that fails never reaches the server.

**The policy.** A `LayerPolicy` states the bounds:

| Rule | Refuses |
|---|---|
| `data_only` | commands, properties, variables, `#autorun`, and `#shape` |
| `scalars_only` | a value that is not a number, symbol or string, a removal, and `#shape` |
| `existing_only` | a new key, and a removal |
| `allow` | anything outside the listed paths |
| `warnings_refuse` | anything a validator, or the read, warns about |

Shapes are refused by both data rules because they change how the stack is checked: an
overlay that sent `#shape (item (price int (@range 0 99999)))` beside `(shop (sword (price
5000)))` would widen the range its own value is checked against.

**The check.** `cfg.check_layer_text(name, text, policy)` checks text received from
outside, changing nothing:
- it reads the text as text only, never a cache, and refuses an `#include` or `#merge`
  in it, so the overlay reaches no file of the game's;
- it reads it against the stack's packs, so an overlay whose `requires` names a newer base
  version is warned about;
- it runs the validators over the stack with the overlay;
- it reports the overlay's effect, refusals and warnings.

`cfg.check_layer(name, tree, policy)` does the same for a tree.

```cpp
const baker::Path tunable[] = {baker::Path("economy"), baker::Path("events")};
const baker::LayerPolicy hotfix{.data_only = true, .scalars_only = true,
                                .existing_only = true, .warnings_refuse = true,
                                .allow = tunable};
auto report = cfg.check_layer_text("hotfix_0412", downloaded, hotfix);  // show it, log it
```

### Staging

1. **Fetch and verify.** The host's transport fetches the overlay's text and verifies it,
   with a content hash and a signature checked before Baker sees any bytes. Baker's
   `Cipher` hides a cache's contents; it is not a signature.
2. **Check it at once,** with `check_layer_text` and the policy, changing nothing; log or
   show the report, and keep it.

To keep the check off the frame, take `cfg.checker()` on the game's thread, which costs
well under a microsecond, and call the `LayerChecker`'s `check_text` on a worker.

- The checker shares the stack's trees and never touches the Config again.
- It runs the validators added with `{.any_thread = true}`, such as
  `shape::validator()`. The push runs the rest on the game's thread, and, while the report
  holds, does not run the checker's again after the merge.

### Applying

Push the overlay at a moment the game chooses: a session's start, a lobby, never
mid-match. `push_layer_text(name, text, {.policy = &policy})` reads the text as the check
does, runs the same check, and refuses, changing nothing, if the policy refuses. The layer
is read as a file layer is, so its pack and `origin` are recorded, and the Config keeps the
text to read again when a layer below it changes. `push_layer` takes a policy too, by path
or with a tree.

Give the push the staged report too, under the same policy:

```cpp
cfg.push_layer_text("hotfix_0412", downloaded,
                    {.policy = &hotfix, .checked = &*report});  // refused: nothing changed
```

- If nothing in the Config changed since the stage, the push takes the report's verdict
  and costs what an unchecked push costs.
- If the stack moved, the push checks again, and refuses, changing nothing, if the
  policy does. A stale report is never used.
- Dedicated servers apply the same overlay at the same boundary, so a client and its
  server never disagree.
- **Keep the last good one.** Store each applied overlay's text, and re-stage it at the
  next start. If the store is unreachable, the game starts on what it last ran. If the
  stored overlay no longer passes against a patched base, it starts on the base.

### Rollback

```cpp
cfg.remove_layer("2026-10-17-double-xp");
```

The values below the overlay return, the tweaks rebind, and reload callbacks fire, as for
any layer change. Rollback leaves no trace because an overlay never modified anything: the
shipped trees are immutable, and the merged tree is recomputed without it. That is why
overlays are layers and not edits to a shipped file. Keep overlays independent (each
setting only its own values) so that removing one never needs another removed first.

The pack's `requires` guards rollbacks too. An overlay checked against the base it lands
on cannot meet data whose shape has moved since it was made.

### Retiring an overlay into source

An overlay that sticks belongs in the shipped data. Load the base checkout with the overlay
as a layer and `promote` it into `default`: a reviewed change, one line per value. Then
stop publishing the overlay for builds that contain it. Otherwise the next patch silently
drops values players have been playing with.

### A layer a server sends its clients

A server can hold a match's settings as a layer, and a lobby's host can tune them live
before the match starts. Every client must then hold the same layer.

- **Send it.** `cfg.layer_text(name, sink)` writes the layer's own tree as text, as it was
  read: includes spliced in, macros expanded, removals (`#remove`) kept. Comments and
  layout are not kept. `layer_text(cfg, name)` in `<baker/std_interop.hpp>` returns a
  `std::string`.
  - `"scratch"` writes the live edits as a layer: each edited path with its value, and
    nothing for an edit cleared since. A lobby host sends its edits and can go on editing.
  - The same tree always writes the same bytes, and floats are written exactly.
- **Receive it.** The first time, push it with `push_layer_text` under the client's own
  `LayerPolicy`, which decides what it accepts. A layer holding commands is refused by a
  `data_only` client, located in the text received.
- **Receive it again.** `cfg.set_layer_text(name, text, &policy)` replaces the layer's text
  in place: it keeps its place and options, and the layers above it are read again.
  - Text identical to what the layer holds changes nothing, so a server may resend its
    settings freely.
  - Under a policy, the new text is checked against the layers below it, without the
    version it replaces, and refused, changing nothing, if the policy refuses it.

```cpp
// Server, when the lobby's settings change:
std::string text = baker::layer_text(cfg, "scratch").value();
send_to_clients("lobby", text);

// Client, on each message (`have_lobby` is the client's: whether a push has succeeded):
const baker::LayerPolicy settings{.data_only = true, .existing_only = true};
auto taken = have_lobby ? cfg.set_layer_text("received/lobby", text, &settings)
                        : cfg.push_layer_text("received/lobby", text, {.policy = &settings});
have_lobby = have_lobby || taken.has_value();
```

The text is the layer's tree, not its file: promotion and write-back are how a change goes
back into source.

## The binary cache in a build step

Text is for people; a shipped game can load the same trees from binary caches, one read
and one allocation each: a 6.2 MB tree in 2.3–2.5 ms.

- **A file at a time:** `baker_bake [-D NAME]... [-I DIR]... in.dta out.datb` in the build,
  and `baker::read_cached(text_path, cache_path, session)` in the game, which uses the
  cache when it is fresh and the text otherwise. Give `baker_bake` the same defines as the
  game, or the cache is stale for it.
- **Leave the metadata at home:** `baker_bake --drop-metadata` writes a cache without any
  `(@...)` child of data (ranges, descriptions, notes, `(@was ...)` pins), which only
  development tools read; `ConfigOptions::cache_drop_metadata` does the same for a Config's
  `cache_dir`, and `baker::without_metadata(root)` gives the tree. Values read the same.
  Commands keep their own forms. A development build reading such a cache has no metadata
  either, so bake the shipped caches apart from the ones developers use.
- **A cache is a memory image**, for one byte order and pointer size: bake it with the
  target's layout. Today's consoles and PCs are all little-endian and 64-bit, so a bake
  on a development PC serves them. A cache from another layout is refused with an error
  naming it; `read_cached` then reads the text, if the game shipped it.
- **A Config's layers:** `ConfigOptions::cache_dir` keeps one cache per file layer, used
  outside edit mode. Each layer is read with the macros and defines of the layers below
  it, so bake the layers the way the game stacks them: a build step runs a development
  build's Config with the same layer paths and `cache_dir`, then the directory ships.

  ```cpp
  baker::Config bake({.edit_mode = false, .tweaks = nullptr, .cache_dir = "build/datb"});
  bake.session().define("PS5");
  for (auto& [name, path] : layers) bake.push_layer(name, path);   // writes the caches
  ```

  The shipped game builds the same Config with the same `cache_dir`. Under
  `BAKER_SHIPPING` it loads each layer from its cache without re-reading the files. It
  does check that the session begins as the bake did, in memory: the same macros, pack
  levels, and required files. A cache baked for another session is set aside for
  the text, with a warning, or refused if there is no text. Caches are named by the
  normalized layer path, so the bake and the game may spell paths differently.
- A cache holds the expanded tree and replays the defines, macros, and `#autorun` commands
  its load made. It is build output: it detects damage, not tampering, so text from a
  source you do not trust goes through the parser. A `Cipher` (`LoadSession::cipher`)
  enciphers caches, if a game wants players not to edit them.

## Views in the build

A shape marked `(@view)` becomes a C++ struct
([Views](cpp.md#views-a-c-struct-from-a-shape) in Baker from C++). The build makes it, and
keeps it current:

```dta
; baker-project.dta
(project
   (layers (core "core.dta") (content "content.dta") (mods (dir "mods") optional))
   (views (layers core content) (shapes item) (namespace game)))
```

```cmake
baker_generate_views(my_game PROJECT ${CMAKE_SOURCE_DIR}/data/baker-project.dta)
```

- **What it writes,** under the build tree and on `my_game`'s include path: for a shape
  `move`, `move.hpp` (the struct and its digest, reaching only `<baker/view.hpp>`),
  `move_read.hpp` (its reader, reaching `<baker/view_read.hpp>`, for the files that read),
  `views.hpp` (every view, and `game::kViews` for the drift check), and `tables.hpp`
  (`game::register_tables(cfg)`, which adds a baked table for every keyed view; include it
  where the Config is opened).
  Name a struct in many files and read it in one.
- **The contract** is the layers `(views (layers ...))` names: a mod, an overlay or a
  personal layer may add fields, which stay in the tree. `(shapes ...)` adds views for
  shapes not marked `(@view)`. The contract layers are the same in every build, so a
  `#shape` under `#ifdef` there, or a `dev_only` or `(when COND)` contract layer, is
  refused.
- **When it reruns.** `baker_bake --views` writes a depfile naming every file it read and
  rewrites a header only when its text changed, so a `@range` or `@desc` edit rebuilds
  nothing, and a new field rebuilds what includes the struct. A cross-compile sets
  `BAKER_BAKE_EXECUTABLE` to a `baker_bake` built for the host.
- **Drift.** In development, after the load:

  ```cpp
  baker::shape::Report report;
  const auto roots = baker::shape::contract_roots(cfg, project.views.layers.items());
  const auto contract = baker::shape::contract_set(cfg.read_session(), roots.items(), report);
  baker::shape::check_views(contract, game::kViews, report);   // warnings: regenerate
  ```

  A game using the host kit sets `CommandHooks::views = game::kViews`, and `check` reports
  the same as a shape warning; the farm runs `check --baker-strict-views`, which makes it
  an error, so a designer's change to a layout never ships against stale code. A shipping
  build keeps no view names, and matches by digest alone.

## Renaming a record, a field, and naming a file

Content changes its names. Baker keeps the old ones answering (the language guide's
[Identity](language.md#identity)), and the host kit's commands do the rewriting:

- **A record.** `game rename fighters.kestrel.moves.heavy slam --baker-write` gives the
  record its new key in the layer that declares it, keeps `(@aka heavy)` in it, mints an
  `(@id ...)` if it had none, and rewrites every `(key_of ...)` value naming it in every
  layer. An overlay that still says `(heavy (hint "Launches"))`, a mod you do not own,
  merges into `slam` through the alias. `check` lists an alias nothing names any more, as a
  finding, for the day you drop it.
- **A field.** Declare the old name on the shape, `(startup int (@renamed_from windup))`:
  a record that says `windup` is checked as `startup`, with a warning, and the generated
  view reads it. `game format` rewrites `windup` to `startup` in every file of the stack.
  Nothing is renamed at load.
- **An ID for every record.** `game format --baker-mint-ids fighters.kestrel.moves` writes
  an `(@id ...)` into each record of the table without one, or copied with another's, in
  the layer that declares it. Tools and change records anchor on the ID; references keep
  naming keys.
- **A file outside Baker.** A field `(icon (asset texture))` holds a path relative to the
  project file's directory; the project declares `(assets (texture ".png"))`. `check` fails
  on an extension the kind does not list or a file that is not there, and `game assets`
  writes every edge as `baker.assets/1` for the pipeline.

`examples/content-tables` does all four: `slam` was `heavy`, `startup` was `windup`, the
jab names its icon, and the output shows each. It also registers its moves as a baked
table, finds `slam` by path and by its old key, and, given a file name, writes the contract
layers and the table as a stack image and opens a second Config from it, as a shipped
build does ([Tables](cpp.md#tables-a-keyed-shapes-records-packed) in Baker from C++).

## Content packages: patches, DLC, and mods

How a game delivers content after it ships.

### Ordering packages

- **Each package is a layer:** the base game, then each DLC, then title updates, then live
  ops. A package installed later still goes in its place: `push_layer("pack3", path,
  {.below = "tu1"})` puts a new DLC under the title updates, so their fixes to it win.
- **A DLC that may be absent** is pushed with `LayerOptions::optional`. Code that reads its
  content takes a fallback (`get(path, fallback)`), so a save that names an uninstalled
  DLC's content still loads.
- **Declare what a package requires**, and at which version: `#pack (expansion (level dlc)
  (version "1.0") (requires (base_game "1.2") season_pass))`. A requirement that is not
  loaded once the pack's file is read is a located warning, forwarded to the Config's
  warning handler.
- **Run autorun with `Context::run_autorun(cfg.autorun().items())`** after every stack
  change. Script an uninstalled DLC defined goes with it, and what it replaced comes back.

### Mod directories

- **A directory of mods needs no list of them.** `push_layer_dir("mods", "mods")`, or
  `(mods (dir "mods"))` in the project's layers, makes a layer of each `*.dta` file in
  `mods/` and of each folder there that holds a `layer.dta` (a mod of several files, whose
  `layer.dta` `#include`s the rest).
- **Order.** They stand in the order `mods/order.dta` lists, `(order base_fixes
  hard_mode)`, then the rest by name; a listed name that is missing is a located warning.
- **Rescans.** Every `reload()` lists the directory again, so a mod dropped in, or deleted,
  or reordered in `order.dta` takes effect, and the kit's `Live` watches the directory.
- **A mod menu** turns one off with `set_layer_enabled`, which holds across a rescan, and
  `set_layer_enabled("mods", false)` turns them all off.
- **A broken mod.** A mod that does not parse is an empty layer, its error located and
  passed to the warning handler, until it is fixed; the rest stand.
- **Archives and virtual roots.** A host with an archive or a virtual root lists the
  directory with `LoadSession::set_lister`, as it reads with `set_reader`.

### Composing lists

- **Key what packages retune by name; mark what they extend in order.** Two layers that set
  one value list leave the top one's list, because Overwrite replaces values. Keyed
  children merge, so every package's entries survive, and each can retune one by its name.
  This is how Rock Band's `songs.dta` scaled to thousands of downloadable songs:

  ```dta
  ; base: (songs (song_a (bpm 120)) (song_b (bpm 90)))
  ; dlc_pack1.dta:
  (songs (song_c (bpm 140)))
  ; merged: (songs (song_a ...) (song_b ...) (song_c ...))
  ```

- **`#append` and `#drop`.** A list whose entries have no names of their own (items, a
  move's cancels, a room's furniture with two beds) takes `#append` and `#drop`:
  `(items #append rope)` adds to the list below without restating it, so packages compose
  in their stack order, and a title update drops one entry without reverting the rest. A
  list that one package owns stays a plain value list. `layer_effect` shows a layer that
  replaces another's list, and names each verb.
- **A mod directory is a stack of packages**: each mod that extends a list appends to
  it, and `order.dta` decides the order their entries take.
- **An overlay pins what it was written against.** A live-ops overlay or an agent's layer
  written with `write_back_to(path, layer, true)` carries `(@was v...)`, the value below it
  then. When a title update moves that value, checking the overlay warns at the row
  instead of silently reverting the update, and `warnings_refuse` refuses it.

### Title updates

- **A title update removes with `(key #remove)`**, a debug menu or an exploit's entry, and
  the key stays gone until the layer is removed.
- **A title update changes values, not the macros below it.** A layer reads with the macros
  of the layers below it. A macro a title update redefines reaches only the layers above
  it, never the base that already expanded it.
- **A cache patches about as small as its text**. It is laid out in source order,
  with no absolute offsets, so an edit changes the cache's bytes near the edit and a binary
  diff or a chunked store sends little more than the edit: inserting a section into a
  10 MB cache is a 352-byte xdelta patch. Bake an update under the same path as the base
  bake, since every array names its file.

### Untrusted content

- **Mods and user files are text, never caches.** A cache is a memory image that a forged
  file can point anywhere. A loader of content from outside the game's own packages sets
  `LoadSession::text_only`, which refuses every cache and parses the text, which no input
  can make crash the reader. The game's own packages are signed by their platform.
- **No includes.** Content that arrives as text, such as a live overlay, also sets
  `LoadSession::refuse_includes`, so it cannot `#include` the game's files;
  `Config::push_layer_text` sets both.
- **Bound the names outside text adds.** Symbols live until the program ends, so overlays
  read all session long, mods, or a console that uses unique IDs as symbols add to them with
  every read. `ParseLimits::max_new_symbols` (on the session's `limits`) caps the names a
  read may add that the program had not seen: past it the read fails with
  `ErrorCode::Limit`. The default, 1,048,576, suits the game's own data; set it far lower
  for text you do not trust: at the default, one read can keep about 74 MB of names for the
  rest of the session (about 74 bytes a name). A name already interned costs nothing, so
  reading the same overlay again counts none.
- **Bound what macros expand to.** A macro that uses a macro multiplies, so ten lines can
  ask for ten billion nodes. `ParseLimits::max_macro_nodes` caps the nodes a read takes
  from macros, each use counting all of its body, arrays and what they hold included, so
  the read fails with `ErrorCode::Limit` before it builds them. The default, 1,048,576,
  refuses such a text in about 20 ms and 20 MB; a project's colors and constants take a
  few thousand. For text you do not trust, lower it and `max_nodes` both.
- **Bound the script it runs** with the
  [budgets for script you did not write](#budgets-for-script-you-did-not-write).

## Budgets for script you did not write

A script from a mod, a live overlay or a console can recurse too deep or run too long. Two
budgets on the Context bound it, on one thread or many.

- **Depth.** `Context::set_stack_budget(bytes)` bounds how deep a script may nest before it
  gets a Limit error instead of a stack overflow. The default, 256 KB, suits a desktop or
  console thread; on a thread with a smaller stack (a handheld's worker, a fiber of a job
  system) set it to well under that thread's stack size.
- **Steps.** Depth bounds recursion, not work: a doubly recursive `{func}` in a mod or a
  live overlay can stay shallow and still hang a frame. `Context::set_step_budget(n)` gives
  the Context n steps; every call spends one, so a script spends the same on every run, as
  a replay or a headless simulation needs.
- **When the steps run out** the call fails with a Limit error that names the budget ("the
  step budget of 10000 ran out"), and so does every call after it until the budget is set
  again: set it once a frame, or before each console command. A Scheduler's tick stops at
  that point, so a runaway task ends with the error and the tasks after it wait for the
  next tick rather than fail with it.
- **A budget for one evaluation.** `ctx.eval(node, {.steps = 500})`, `ctx.run(nodes, {...})`
  and `eval_request(ctx, line, sink, {...})` take an `EvalLimits` and run one mod's command,
  one handler or one console request on at most that many steps. It nests inside the
  Context's budget: the evaluation runs on whichever is smaller, and what it spends comes off
  both, so a per-frame budget still bounds every mod together. When its own budget runs out the call fails and
  the hook is not asked, since a per-call limit is meant to be hard; the Context keeps what
  it had beyond it, so the next mod's command runs. `eval_request`'s reply says what the
  request spent (`"steps"`).

  ```cpp
  ctx.set_step_budget(200'000);                      // the frame, every mod together
  for (const Node& handler : mod_handlers)
      if (auto r = ctx.eval(handler, {.steps = 5'000}); !r) disable_mod(r.error());
  ```
- **All or nothing.** A command stopped halfway leaves what it did so far: half a quest
  given, an object made and never set up. `{.atomic = true}` undoes, when the evaluation
  fails for any reason, what its script changed, newest first: variables it stored (not
  those its own calls bound), parameters set on objects, objects it made with `{new}` and
  its `{delete}`s, its `{func}`, `{override}`, `{class}` and `{extend}` definitions, and
  the tasks it spawned. A task it cancels is cancelled when it succeeds. A native that
  changes Baker-owned state registers its own undo with `args.on_rollback(fn, user)`,
  called with `true` if the evaluation fails and `false` once it has succeeded, to release
  `user`; the console's `config.set` restores the path's live value this way. What a native
  does to the game's own state, a typed property's setter included, is the game's to undo.
  Without `atomic` nothing is recorded; with it each change records one entry in storage the
  Context keeps, so a warm evaluation that succeeds allocates nothing for it.

  ```cpp
  if (auto r = ctx.eval(handler, {.steps = 5'000, .atomic = true}); !r)
      disable_mod(r.error());  // and the world is as it was before the handler ran
  ```
- **Natives that do more than a call.** A native costs one step unless it says otherwise.
  Give one that does the work of many calls a cost, `ctx.func("path_find", f)->cost(40)`,
  and have one that walks data spend as it goes, `args.spend(entries.size())`, which fails
  with the same Limit error when the budget cannot cover it. A native that calls back into
  script, or evaluates a raw argument in a loop, spends through those calls already; mark it
  `cost_unbounded()`, and a raw-argument native that evaluates each argument once
  `evaluates_once()`, so that a bound computed before running (below) is honest. Baker's
  own built-ins declare theirs.
- **A bound before running.** `baker::cost_bound(ctx, command)` reads a command, or
  `cost_bound(ctx, name)` a function, against what the Context defines and evaluates
  nothing: it returns the most steps a run can spend, or that no bound exists and why (a
  recursion, a name nothing defines, a native that declares none). A mod loader can refuse a
  handler before running it, or give it a budget it is known to fit:

  ```cpp
  auto bound = baker::cost_bound(ctx, handler);
  if (!bound.bounded) return reject_mod(bound.why);   // "'spread' calls itself"
  if (bound.steps > 5'000) return reject_mod("too much work a frame");
  ```

  Pass the mod's own trees to bound its functions over the Context's, and
  `CheckOptions::costs` has `check` list each script function's bound (`cost:` lines, and
  `costs` in its JSON). Where both apply, the bound is never less than what a run spends,
  and on code with no `if` it is exactly that.
- **The step hook.** `set_step_hook(fn, user)` is asked first and may grant more, for a
  time limit (grant 10,000 steps and check the clock each time it is asked) or a sampling
  profiler (read `top_frame()` in it).
- **Cost.** The default step budget is unlimited; the check costs five instructions a call.
  A game that runs only its own script can build with `-DBAKER_STEP_BUDGET=OFF`,
  which compiles the check out.

## Linking a shipped game

Baker's libraries are static, and the tools share them with the runtime. A game
pays only for what it links:

- **Tools are a library of their own.** The reference, the check report's JSON, the layer
  tools (`explain`, `layer_effect`, `diff`), the console's `config.*` commands and the
  other functions only tools call are `baker::tools`, which a game links only with the host
  kit. `check` and `find_repeats` are in object files a game never references, so the
  linker leaves them out: 0 bytes.
- **Write-back comes with `Config`.** Write-back and `promote` share an object file with
  the loader. With GCC or Clang, compile with
  `-ffunction-sections -fdata-sections` and link with `-Wl,--gc-sections`, and the linker
  drops the ones the game never calls. MSVC's release defaults (`/O2` implies `/Gy`, and
  the linker uses `/OPT:REF` unless given `/DEBUG`) already do.

  ```cmake
  target_compile_options(baker_data PRIVATE -ffunction-sections -fdata-sections)
  target_compile_options(baker_script PRIVATE -ffunction-sections -fdata-sections)
  target_link_options(game PRIVATE -Wl,--gc-sections)
  ```

A minimal game (load, read, a tweak, a function, an object, `eval`) built with
`BAKER_SHIPPING` links about 910 KB of Baker code with GCC 13 at -O2, and about 595 KB
with sections.

A tweak's tool text stays out too. Under `BAKER_SHIPPING` a `Tweak` keeps only the
metadata that decides its value (`range`, `one_of`, `choices`, `dev_only`): its `desc`,
`kind`, `group` and `step` are not copied, so an optimized build drops their literals with
the copy, and a `Tweak<float>` is 128 bytes, not 184. Metadata in the data still applies.
So does doc text: under `BAKER_SHIPPING`, `.doc(...)` on a function or a method,
a property's and a global's doc, and the built-ins' docs are dropped where they are
written, and a cache baked with `--drop-metadata` keeps no shape's notes.

## Memory budgets

Baker's memory comes from the allocators you give it: one to each `Config` and `Context`,
and the default (`set_default_allocator`, before Baker first allocates) for what has no
owner. Each call says what the memory is for, so a game can hold Baker to a budget per
kind:

```cpp
void* game_alloc(void* user, size_t size, size_t align, baker::MemoryKind kind) {
    budgets[size_t(kind)] += size;  // symbols, trees, config, script, tasks, tweaks, errors...
    return engine_heap_alloc(size, align);
}
void game_free(void* user, void* p, size_t size, baker::MemoryKind kind) {
    budgets[size_t(kind)] -= size;  // the same kind its allocation named
    engine_heap_free(p);
}
```

Every owner tags the copy it keeps (a Context allocates as `Script`, its Schedulers as
`Tasks`, what a load builds as `Trees`), and a free names the kind its allocation did.
`memory_kind_name` gives each a name for a report.

## Harness packs

A harness is the set of data, macros, and functions a team builds to make one kind of work
fast: a boss-tuning harness, an economy harness. Packs give harnesses a structure:

```dta
; harness/combat_core.dta
#pack (combat_core (level game))
[combat.hit_pause 0.08]
{func combat.knockback ($force) {* $force 1.5}}
```

```dta
; harness/boss_tools.dta
#pack (boss_tools (level task) (requires combat_core))
#require "combat_core.dta"
[boss.restart_phase {boss_phase_restart}]
```

- **`#require`** a pack from every file that uses it: it is read once per session however
  many files require it, and its macros serve them all.
- **Levels** are the session's: `cfg.session().set_pack_levels({"engine", "game", "task"})`,
  before pushing layers. A game-level pack that expands a task pack's macro, or calls its
  function, is warned about, located: engine and game harnesses must not depend on one
  task's tools. Run `check` with the session to see calls:
  `baker::check(*cfg.root(), ctx, report, {.packs = &cfg.read_session()})`.
- **Prefix** a pack's names with its subject (`boss.`, `combat.`); the reference and
  tuning panels group by prefix.

## Events in data: who handles and who sends

Gameplay written as data is often event-driven: a turret handles `damage`, a door handles
`power_lost`. Dispatch only ever asks "does this object handle it?", so a handler for a
message nobody sends, or one spelled `damge`, does nothing and says nothing. Baker answers the
static questions about these couplings without adding anything to dispatch.

- **Classes declare what they handle,** with `(@handles name...)` in `{class}` or `{extend}`
  ([language](language.md#declaring-the-messages-a-class-handles-handles)). `check` warns at
  a handler its class does not list.
- **C++ declares what it sends.** Baker sees what script sends, but a `handle<M>()` call in
  C++ leaves no trace, so the game registers its senders:

  ```cpp
  struct DamageMsg { static constexpr auto name = "damage"; int points; };

  ctx.add_message<DamageMsg>("Dealt by weapons and hazards.");  // C++ sends it
  ctx.sends("tick");  // the game loop's own ctx.call(obj, "tick"), untyped

  struct Mine : baker::Object<Mine> {
      static void bind(baker::Binder<Mine>& b) {
          b.sends<DamageMsg>();  // optional: which types send it
          b.sends("armed");      // a name a Mine sends with Context::call
      }
  };
  ```

  Each typed handler (`b.on<M>(...)`) of a type the Context knows registers M too: a typed
  handler exists to be sent to. Registration is all it is: a message sent costs the same with
  it or without. The names stay in a shipping build, where only the doc is dropped.
- **`check` warns at a declared message nothing sends:** no script command sends it, no C++
  message type is named so, no type declares it sends it, and the host does not. The script
  senders are every `{object name ...}` in the trees given to one call whose object is a
  named object, one the trees `{new}`, a variable, `$this` or a command's result: a send to an
  object computed at run time counts. Give one call every file, so each send can silence a
  declaration in another. Both findings are warnings: a dead subscription is not a broken
  program.
- **Asking.** The reference lists the registry, each message with what handles it
  (`messages` in [its JSON](reference-json.md)); check's report lists the script sites that
  send each message (`sends` in [its JSON](check-json.md)); and the kit's
  [`messages NAME`](tools.md#messages) puts both together for a person at a shell.
- **Without the game.** A tool that checks with the game's reference rather than its code
  declares each entry of `messages` with `ctx.sends(name)`, and each method's `message` in
  `tools::declare_type`'s `MethodDescription`, and gets the same findings.

## A developer console over `eval`

`ctx.eval(text)` parses and runs a command and returns its value, or a located error with
the script stack. A console is that, fed from a text box or a socket:

- Poll the socket once a frame, on the thread that owns the Context, so commands run
  between frames like any other script. The host kit's `baker::host::Console`
  (`<baker/host/console.hpp>`) does it on BSD sockets and Winsock, listening on 127.0.0.1
  only: a console runs any command it is sent, so it is a development tool, not a shipped
  port, and under `BAKER_SHIPPING` it never listens. `examples/remote-console` uses it.
- Name the input (`ctx.eval(line, "<console>")`) so errors say where they came from, and
  print `describe(error)` for the stack.
- Bind what designers ask for as they ask for it; `check`'s demand report over the data
  lists what they have already written calls to.
- `examples/harness-imgui` has the same console as a panel.

### Consoles for tools and agents

A tool can drive the same console, but it should not have to parse text written for
people. Two calls give it what it needs:

- **`baker::eval_request(ctx, line, sink)`** answers a request, `(ID {command})`, with one
  line of JSON. The JSON holds the ID, the result's text, a JSON projection of the result,
  or the error with its script stack ([reply-json.md](reply-json.md)). `baker::host::Console`
  answers lines that begin with `(` this way and every other line as before. Every reply,
  JSON or not, is its lines, then an empty line.
- **`baker::tools::bind_config_tools(ctx, cfg)`** registers the Config's tooling as script
  functions, so a console, an editor or an agent can ask the running game directly:
  - `{config.explain player.speed}`: every layer that sets the value, and which one wins;
  - `{config.set player.speed 6}`, `{config.toggle experiment}` and
    `{config.snapshot a}`: live edits and A/B;
  - `{config.clear_scratch player.speed}`: drops that one live edit, so the value is the files'
    again. It returns 1 if there was an edit, 0 if not;
  - `{config.journal}` and `{config.unsaved}`: what was tuned, and what was not kept;
  - `{config.set_change_history 64}`, then `{config.undo}` and `{config.redo}`: each
    command that changes the data is one transaction of the change log, undone as one;
  - `{config.epoch}`: a number that moves on every reload, layer change and live edit. A
    tool showing the game's values asks for it, and for the values again only when it
    moved.

  They are documented, so `reference` lists them and `check` checks calls to them. A
  shipping build binds only the reading tools. `config.write_back` and `config.promote`
  write files, so they are bound only with `{.allow_write = true}`.

```
> (1 {config.explain player.speed})
{"schema":"baker.reply/1.3","id":1,"ok":true,"text":"...","value":[
  {"layer":"default","value":4.5,"standing":"shadowed","file":"default.dta","line":3},
  {"layer":"local","value":6,"standing":"wins","file":"local/me.dta","line":1}],"steps":1}
```

## Threads

One thread changes a Config, its Context and their trees: the game's thread, between
frames. Other threads may read, on these terms:

- **Read through references.** Lookups return references into the tree, and a tweak's
  read is one load, so a worker that reads by reference costs nothing extra.
- **Copy a Node to keep it, and copy on the game's thread.** Every node of one load shares
  one reference count, so copies made from several threads at once contend for one cache
  line. Measured on one machine: 11.6 ns a copy on one thread, 85 ns per thread with two
  threads, 158 ns with four. Copy what a worker needs before handing it over, then let it
  read by reference.
- **A reload's reading can run on a worker.** `cfg.begin_reload()` on the game's thread
  makes a `ReloadJob`; `job.run()` on any thread finds the files that changed, reads them
  and parses them, touching nothing of the Config's; `cfg.finish_reload(std::move(job))`
  back on the game's thread merges the result, or says `Refused` if the stack changed
  meanwhile, and you begin again. The game's thread then pays the merge alone: 1.7 ms of a
  3 MB reload's 54 ms, measured on one machine. `baker::host::Live` does this when given
  `run_async`.
- **A reload is the frame's swap point.** It replaces the trees, on the game's thread. A
  thread holding a raw `const Array&` across it reads a tree that has been freed; one
  holding the `Ref<Array>` from `cfg.root()` keeps the old tree alive and reads it whole.
  Each tweak is read atomically, but several tweaks read while a reload, a live edit or a
  layer change runs may mix old values and new. A worker reads a set that must agree inside
  `read_consistent`, which runs its reader again if the tweaks changed meanwhile:

  ```cpp
  float g, j;
  baker::TweakRegistry::global().read_consistent([&] { g = gravity; j = jump_speed; });
  ```

  It covers atomic tweaks (trivially copyable and lock-free: numbers, bools, symbols, small
  structs); a `std::string` or `std::vector` tweak is read on the game's thread only. The
  reader must only read, since it may run twice. It costs two loads and a fence when nothing
  changed, and a change costs the game's thread nothing it measurably did not before.
- **Checks off the game's thread** take `cfg.checker()` (see [Staging](#staging)).
- **Symbols** may be made from any thread; the symbol table's reads take no lock.
- **No fiber switch inside a Baker call.** A Context's current call, the symbol table's
  intern site and a few tools keep thread-local state, which a compiler may read once and
  keep across a call. A native function bound into script that waits on a job counter
  must not switch fibers, or resume on another thread, before it returns to Baker. A
  fiber-based job system waits outside the call: the native starts the job and returns,
  and the script picks up the result later (a task, or the next frame).
- **Script on a small stack.** On a thread with a smaller stack than a desktop's (a
  handheld's worker, a fiber of a job system), set the Context's stack budget to well under
  that thread's stack size ([Budgets for script you did not
  write](#budgets-for-script-you-did-not-write)).

### Many Configs, one owner each

A batch simulation, a server hosting many sessions, or a tool that checks many projects at
once keeps a Config and a Context per worker, each made, changed, read and destroyed on its
worker's thread, all running at once. That is safe, and it adds no lock to any lookup.
The workers share only what is process-wide:

- **The symbol table.** Any thread interns, and finding a name takes no lock; a name new to
  the process takes the table's lock once. Workers that load the same stack find its names
  already made after the first has. A load's `ParseLimits::max_new_symbols` counts names new
  to the process, so what the other workers interned first counts as known.
- **The default allocator**, which symbols, bound types and some small trees come from on
  every thread. A replacement (`set_default_allocator`) must be thread-safe, and is set
  before the first Baker call, so before the workers start.
- **The hooks**, `set_fatal_handler` and `set_symbol_collision_handler`: set them before
  starting the workers. A handler runs on the thread that failed, so it must be safe on any.
- **Bound types' records** (`Object<T>`): built once, by the first thread that uses T, and
  only read after. An object belongs to one Context.

Everything else belongs to one owner: a Config's layers, sessions, macros, packs and trees; a
Context's functions, variables, classes, Scheduler, budgets and sinks. The host's part:

- **Give each Config its own `TweakRegistry`, or none.** `ConfigOptions::tweaks` defaults to
  `TweakRegistry::global()`, and a registry is one live Config's: while one holds it,
  another made on it binds no tweaks, says so to its warning handler, and answers
  `tweaks_refused()`. Make each worker's tweaks in its registry:

  ```cpp
  baker::TweakRegistry registry;  // the worker's own
  baker::Tweak<float> gravity{"world.gravity", 9.8f, {}, registry};
  baker::Config cfg({.tweaks = &registry});  // or .tweaks = nullptr for no tweaks
  ```

- **With plain reference counts** (`BAKER_ATOMIC_REFCOUNT` off), **no tree crosses
  threads**: each worker loads its own. With the default atomic counts, workers may read a
  shared tree as above.
- **Files that are written are one worker's.** Workers that share a `cache_dir`, or write
  back to the same files, overwrite each other's writes: give each its own cache directory,
  or build the caches before the workers start. Reading the same files is safe.
- **A Context lives on one thread.** The first Context made on a thread is that thread's
  fallback for a typed lookup (`find_int`, `get<T>`) of a value that is a command. Destroyed
  on another thread, it leaves that fallback pointing at nothing.
- **Several Contexts on one thread** each run their own script: every call into a Context
  (`eval`, `run`, `call`, a message to a script handler, a script task) makes it the
  current one until the call returns, so a native of one may call into another. Outside any
  call, a typed lookup evaluates in the thread's first Context; name another with
  `baker::Context::Scope scope(ctx);`. Each Context counts its stack budget from its own
  outermost call, so one called from another's native adds to the stack the caller used:
  keep the budgets' sum under the thread's stack.
- **One console per port**: each `baker::host::Console` listens on its own.

## Agreeing on the data: lockstep, replays, saves

Peers in a lockstep match send only their inputs and each computes the outcome, so they
must hold the same data; a replay reproduces a match only on its data; a save may be loaded
under other data. `cfg.digest()` is a 64-bit digest of the merged tree as the game reads
it, live edits included, the same on every platform and build for the same values and
different when any value differs. Compare it at a session's start, send it with a replay,
store it in a save:

```cpp
if (peer.digest != cfg.digest()) refuse_match("the data differs");  // a layer, an edit
```

`cfg.stack_digest()` digests each enabled layer's name and tree in order: it tells two
stacks apart that merge to the same values. `baker::digest(tree)` digests any tree, and
`{config.digest}` gives the digest as 16 hex digits on the console. Values count by type
and value, not by file, layout or comments; the encoding is fixed and documented in
`array.hpp`. It finds a difference and is no defence against tampering: it is not a
cryptographic hash.

### Same inputs, same results

Agreeing on the data is half of it; the other half is that evaluating it gives the same
results. On the same build, everything Baker computes is a function of its inputs alone: the
data and its layers, the script, the arguments, the functions you bind and the `dt` you tick.
Parsing, merging, reads, script calls, objects and messages, tasks, the text of every value
and the tools' JSON (timestamps aside, below) do not depend on addresses, on the allocator, on
which thread runs them, on the order names were interned in, or on the clock. Baker's test
suite checks this by running one corpus under two allocators, on two threads, in two
processes that intern names in different orders, and comparing the output byte for byte.

- **No built-in reads a clock or a random source.** Script's built-ins are control,
  arithmetic, comparison and logic. A task waits on the `dt` you pass to `tick`. Clocks are
  read only for metadata, never for a value: the Config's time source stamps the change
  log and the journal (`time_ns`, `{config.journal}`) and times reloads (`{config.loop}`),
  and a Context's times its call statistics. Set either with `set_time_source` to a fixed
  clock when a replay compares those too. In the host kit, the console's `budget_ns` decides
  how many requests one poll answers, not what the answers are, and `format
  --baker-mint-ids`, which writes new IDs into data files, is the only user of a random
  source.
- **What is yours.** The functions you bind, and what they read (a native that reads a
  clock or a random generator breaks it; bind a seeded one instead), the `dt` you tick, and
  the step hook if it checks the time. The floating-point environment of the thread is
  yours too: Baker assumes round-to-nearest with subnormals kept, so a thread that sets
  flush-to-zero gets other results near zero.
- **Across platforms.** Baker's own arithmetic is IEEE addition, subtraction,
  multiplication and division (curves add an exact `fmod`), built without fused
  multiply-adds and with no math library calls, and numbers print as the shortest text
  that reads back exactly, the same on every platform and locale (every NaN as `nan`). So
  the same data and script give the same values on every 64-bit platform Baker supports.
  What can differ is what Baker does not compute: natives that call `sin` or `pow` get each
  platform's math library, and the depth at which a script runs out of its stack budget
  depends on each build's frame sizes.
- **Names.** A `Symbol`'s identity and `index()` follow this process's interning, so
  nothing Baker writes or orders depends on them, and a host that sends names writes their
  hashes ([Stable IDs for names](#stable-ids-for-names)).

## Stable IDs for names

A `Symbol` is a name's text and its identity in this process: comparing two is comparing
pointers, and its `index()` follows the order names were interned. Neither means anything to
another process, so a save file, a network message, a replay or a crash dump that names a
move, an item or an event writes its hash instead, and a `switch` dispatches on it:

```cpp
using namespace baker::literals;
switch (event.hash()) {            // the Symbol's hash, or symbol_hash(text) of a string
    case "jump"_hash: start_jump(); break;
    case "land"_hash: land(); break;
    default: break;
}
save.write_u64(player.weapon.hash());
```

- **What it is.** `baker::symbol_hash(text)`, `"name"_hash` and `Symbol::hash()` give one
  value: FNV-1a 64 over the name's bytes as written (UTF-8 for a non-ASCII name), with no
  normalisation. It is the same on every platform, compiler and build mode, and it is
  computed at compile time for a literal. Baker promises it: changing the algorithm would be
  a breaking change, announced in the changelog, and the library's build checks golden
  values.
- **What it is for.** Keys that must survive the process. Inside it, hold a `Symbol`, which
  is cheaper to compare and cannot collide.
- **What it is not.** A hash is an extra key for the game, never the name's replacement:
  data files and the binary cache keep the text, and reading them never depends on a hash.
- **Two names that share a hash.** It is very unlikely, about 3 in a million among ten
  million names, but a `switch` or a save keyed by hash would take one name for the other
  without an error. A build that is not shipping checks every name the first time it is
  interned, whether from code, a data file or a binary cache, and reports a pair that
  shares a hash: an `Error` with `ErrorCode::Collision`, naming both names and the hash, at
  the data file and line being read. The default writes it to stderr and aborts;
  `baker::set_symbol_collision_handler(fn)` takes it instead, to log it or fail a build
  step. Both names stay interned, distinct Symbols: only code keyed on the hash is at risk.
  A shipping build does not check, and pays nothing for it. A game that ships hash-keyed
  data runs that data through a build that is not shipping, in CI for example, so a
  collision is found before it ships.

## Repro scripts

A command is already a serialized, parseable, evaluable value, so a sequence of console
commands is a script that reproduces what was done:

- Log each command a console or tool runs, one per line, to a `.dta` file. Running it with
  `ctx.run((*baker::read_file("repro.dta"))->nodes())` replays it.
- Begin it with the state: the Config snapshot QA captured, or the overlays that were live
  (`cfg.layers()`). A repro of data that has since changed reproduces nothing.
- Drive time through the scheduler the script uses (`{wait_for 2}` in a `thread_task`), and
  tick it from the test with fixed steps, so a replay does not depend on frame timing.
- A repro that runs in CI against the fixed build is a regression test, written in the
  language the bug was found in.
