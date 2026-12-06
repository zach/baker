#pragma once

// Config's internals, shared by its files: config.cpp (layers, reading, reload,
// merging, scratch, snapshots), config_loop.cpp (the reload history and loop statistics)
// and config_write.cpp (write-back, promote, and the layer tools).

#include <baker/cache.hpp>
#include <baker/config.hpp>
#include <baker/write.hpp>
#include "common/containers.hpp"
#include "merge.hpp"
#include "session.hpp"
#include "table_build.hpp"
#include "text.hpp"
#include "tweak_index.hpp"
#include "whole.hpp"

#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace baker {
// Named, not anonymous, as three files share them; kept out of baker's own names.
namespace config_internal {

inline const Symbol& scratch_name() {
    static const Symbol s("scratch");
    return s;
}

// A file a layer was built from (or looked for), as it was when the layer was read.
struct Dep {
    Str path;
    bool present = false;
    uint64_t hash = 0;  // of its text; for a directory, of its listing
    bool directory = false;
    // The session's stamper's, as of the last read or scan that found this text; 0: none.
    // A scan that reads the file and finds the same text brings it up to date.
    mutable uint64_t stamp = 0;
};

// What reading the stack's files uses beyond the Config's settings: the session the stack
// reads from, the buffers a read fills, and where its warnings go. The Config keeps one for
// its own thread (Impl::own()); a ReloadJob has its own, so that it can run on another
// thread.
struct ReadContext {
    const LoadSession& base;
    Str& scan;
    Vec<Str>& listed;
    Vec<Error>* deferred = nullptr;  // warnings kept here, not given to the warning handler
};

struct LayerState {
    LayerState() = default;
    // A record the Config makes: its own containers from its allocator. A copy keeps
    // its source's.
    explicit LayerState(const Allocator& a)
        : name(a), path(a), file(a), deps(a), tested(a), dir(a), group(a), shapes(a) {}

    Str name;
    Str path;      // as given; empty for an overlay; the name, for text
    Str file;      // the main file, normalized; empty for an overlay
    Rc<Str> text;  // pushed as text (push_layer_text): read from this, never a file; shared
    LayerOptions options;
    Ref<Array> root;
    Rc<SourceMap> map;  // edit mode; shared with snapshots, read-only once built
    Vec<Dep> deps;
    Rc<LoadSession> after;  // macros and defines after this layer; read-only
    bool missing = false;   // optional, and its file is absent (a directory: not listed)
    // The names its read's #ifdef, #ifndef, #define and #undef named: set_defines reads it
    // again only if one changed. Unknown when a cache replayed it, which parses nothing.
    Vec<Symbol> tested;
    bool tested_known = false;
    // Its tree holds an (@aka ...) or an (@id ...), or it was replayed from a cache written
    // before the count: the merge then resolves a key the stack lacks against the aliases
    // and IDs below it.
    bool aliases = false;
    // A directory of layers (push_layer_dir): its own layer, which holds nothing, is `dir`'s
    // marker, and the layers found in it stand directly above, each with `group` its name.
    // The marker's deps are the directory itself, its order.dta, and the layer.dta files its
    // subdirectories lacked.
    Str dir;
    Str group;
    bool broken = false;  // a found layer that did not read: empty until its files change
    // LayerOptions::when: the condition, the one node of `when`, and the enabled the
    // host asked for; options.enabled is that and the condition holding. Null: no condition.
    Ref<Array> when;
    bool wanted = true;
    // A layer pushed from a stack image: the #shape forms its section recorded, which its
    // session adds to the one below whenever it is rebuilt. Empty for any other.
    Vec<ShapeDecl> shapes;
};

// One path in scratch. The array is owned by scratch alone, so set() may change it in
// place without allocating.
constexpr uint64_t kNoEdit = UINT64_MAX;

struct ScratchEntry {
    Symbol key;               // the path, '/'-separated, interned once: the journal's name for it
    Path path;                // names only
    Ref<Array> values;        // (last_name value...)
    uint64_t edit = kNoEdit;  // its latest journal entry, by sequence
};

// A planned write: the new text of one file.
struct Plan {
    Symbol file;
    Str text;
    bool changed = false;
};

inline Symbol trigger_name(const char* name) {
    return Symbol(name);
}

inline Error refused(std::string_view message, Symbol file = {}, int32_t line = 0) {
    return make_error(ErrorCode::Refused, message, file, line);
}

[[maybe_unused]] inline Error shipping(std::string_view what) {
    return refused(Str(what) + " is disabled in a shipping build");
}

inline bool is_tagged(const Node& n) noexcept {
    return !detail::tag_of(n).empty();
}

inline bool has_values(const Array& a) noexcept {
    for (size_t i = 1; i < a.size(); ++i)
        if (!is_tagged(a[i])) return true;
    return false;
}

inline bool last_is_index(const Path& path) noexcept {
    return !path.empty() && path[path.size() - 1].is_index;
}

// Whether `path` is `base` plus one index segment.
inline bool is_element_of(const Path& path, const Path& base) noexcept {
    if (path.size() != base.size() + 1 || !last_is_index(path)) return false;
    for (size_t i = 0; i < base.size(); ++i)
        if (!(path[i] == base[i])) return false;
    return true;
}

bool write_disk_file(std::string_view where, std::string_view text);

// One node for a value: itself, or (v1 v2 ...) for several.
Node pack(const Vec<Node>& values);

Str quoted(const Path& path);

Path parent_of(const Path& path);

// The nodes a path's value consists of: the values of the array it names, or the one node
// an index selects. False if the path does not resolve.
bool value_nodes(const Array& root, const Path& path, Vec<Node>& out);
// A whole field's value: the children of the array at `path`, tagged or not, its
// metadata apart.
void whole_nodes(const Array& field, Vec<Node>& out);
// The list a layer row's verb changes at `path` in `root`: every child of the array there up
// to its metadata, records too, which an #append adds after and a #drop removes from. False
// if the path does not name an array.
bool list_nodes(const Array& root, const Path& path, Vec<Node>& out);
// What `row`, a layer's row at `path`, stands over in `root`: the list its verb changes if it
// composes, else the path's values.
inline bool below_nodes(const Array& root, const Path& path, const Array& row, Vec<Node>& out) {
    return detail::composes(row) ? list_nodes(root, path, out) : value_nodes(root, path, out);
}

bool same_nodes(std::span<const Node> a, std::span<const Node> b);

// A tagged array with values in some tree, found by walking tags (first occurrence of
// each tag, as find and merge use).
struct Leaf {
    Str path;  // dotted
    const Array* holder;
    Vec<Node> values;
    // leaves_of: the children after the holder in its array with its tag, which merge into the
    // holder's record, and that array.
    uint32_t folded = 0;
    bool whole = false;  // a whole field: `values` are its children, tagged or not
    const Array* parent = nullptr;
};

// The path texts of a layer report (LayerEffectEntry::path), in one arena made at the first:
// a report interns no path, so a candidate checked again and again leaves the symbol table as
// it was. From the default allocator, as List's items are: a result outlives whoever
// made it. `count` texts of `chars` in all size its first block.
class ReportTexts {
public:
    ReportTexts(size_t count, size_t chars) noexcept;
    ~ReportTexts();
    ReportTexts(const ReportTexts&) = delete;
    ReportTexts& operator=(const ReportTexts&) = delete;
    [[nodiscard]] Ref<String> operator()(std::string_view text);

private:
    detail::Arena* arena_ = nullptr;
    size_t expected_;
};

// What a check was made against (CheckStamp): a layer's name with its text, or with its
// tree's address; and a policy's rules.
[[nodiscard]] uint64_t text_subject(std::string_view name, std::string_view text) noexcept;
[[nodiscard]] uint64_t tree_subject(std::string_view name, const Array* tree) noexcept;
[[nodiscard]] uint64_t policy_hash(const LayerPolicy& policy) noexcept;

// A layer row's values, as every reader of a layer's own tree takes them: its children that
// are not tagged arrays; a verb's operands, whatever their kind, up to its metadata; a
// removal's #remove. Appended to `out`. A merged tree holds no verb, so there it is the
// row's values.
void leaf_values(const Array& a, Vec<Node>& out);
Vec<Node> leaf_values(const Array& a);
// The array holding `path`'s value in `root` (its parent's, for an element), or null.
const Array* row_at(const Array& root, const Path& path, const Array* merged = nullptr);
// A layer row's verb as LayerEffectEntry::op names it: empty for a plain row.
inline Symbol op_of(const Array& row) {
    const detail::Marker m = detail::verb_of(row);
    return m == detail::Marker::None ? Symbol() : detail::marker_symbol(m);
}
// Whether `row`'s (@was ...) pin no longer names `below`, the stack's value without the
// row's layer (null: the stack lacks the key). False for a row without a pin.
bool stale(const Array& row, const Vec<Node>* below);
// What a check says of layer row `path` over the stack below it, `stack`, whose value there
// is `below`: a stale pin, an appended operand the value already holds, a dropped one it
// lacks (a keyed tuple among them). Each located at the row.
void row_warnings(const Array& row, std::string_view path, const Vec<Node>* below,
                  const Array& stack, Vec<Error>& out);
// Each tag's first child only, as lookup sees it, depth first. A field `rules` name whole
// is one leaf, whose values are its children, one node each (its metadata apart, which are
// leaves of their own), and the walk does not enter it.
Vec<Leaf> leaves_of(const Array& root, const detail::WholeRules* rules = nullptr);
// Where `layer`, merged over `below`, folds children into one record. At each key the
// layer shares with the stack: a tag the array below holds more than once, a list of records
// of which the layer reaches only the first; or a tag the layer writes more than once with
// values, which overwrite one another in one record. A warning for each, at the layer's first
// child with the tag. Quiet for a key new to the stack (added whole), a table split across
// rows (keys without values merge key by key, as written), a composing row and metadata.
void fold_warnings(const Array& below, const Array& layer, const detail::WholeRules* rules,
                   Vec<Error>& out);

// A declaration a layer's read made: #shape (NAME ...), #pack (NAME ...) or
// #origin ("source" ...), which the layer's tree does not hold, as the layer tools list it.
struct Declaration {
    Symbol directive;  // #shape, #pack, #origin
    Symbol name;       // the shape's or pack's name; the file an origin describes
    Node form;         // as written for a shape; (NAME (level L)) and ("source" (tool T))
    Symbol file;
    int32_t line = 0;
};
// The declarations of the read whose root is `root`, its files `files` (a layer's deps), in
// `session`: shapes by their read's root, packs and origins by their file.
void declarations_of(const LoadSession& session, Symbol root, std::span<const Dep> files,
                     Vec<Declaration>& out);

}  // namespace config_internal
using namespace config_internal;

struct ConfigSnapshot::State {
    explicit State(const Allocator& a) : alloc(with_kind(a, MemoryKind::Config)) {}
    const Allocator alloc;  // the Config's, which outlives its snapshots
    Vec<LayerState> layers{alloc};
    Vec<ScratchEntry> scratch{alloc};
    bool scratch_enabled = true;
    mutable std::atomic<uint32_t> refs{1};
};

// Loop statistics' samples: a fixed table, allocated by the first reload
// that changes a file. A name gets the row it had, or a free one, or the least recently
// fed one in its half.
struct LoopTable {
    static constexpr uint32_t kFiles = 32, kLayers = 16, kWindow = 32;
    struct Row {
        Symbol name;
        uint64_t used = 0;        // when last fed, by `clock`; 0: free
        uint32_t generation = 0;  // incremented when the row changes hands
        uint32_t reloads = 0, failures = 0;
        uint32_t edits = 0, times = 0;  // samples pushed, ever; the window keeps the last 32
        uint32_t edit_us[kWindow] = {};
        uint32_t time_us[kWindow] = {};
    };
    Row rows[kFiles + kLayers];
    uint64_t clock = 0;

    uint32_t row(Symbol name, bool layer) {
        const uint32_t first = layer ? kFiles : 0, end = first + (layer ? kLayers : kFiles);
        uint32_t pick = first;
        for (uint32_t i = first; i < end; ++i) {
            if (rows[i].used && rows[i].name == name) {
                rows[i].used = ++clock;
                return i;
            }
            if (rows[i].used < rows[pick].used) pick = i;
        }
        const uint32_t generation = rows[pick].generation + 1;
        rows[pick] = Row{};
        rows[pick].name = name;
        rows[pick].generation = generation;
        rows[pick].used = ++clock;
        return pick;
    }
    [[nodiscard]] static uint32_t micros(uint64_t ns) noexcept {
        const uint64_t us = (ns + 500) / 1000;
        return us > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(us);
    }
};

struct Config::Impl {
    struct Subscriber {
        ReloadId id;
        Path group;
        Callback<void()> rebuild;
        Callback<Reload()> migrate;
    };
    struct Completion {
        ReloadId id;
        Callback<void(const ReloadRecord&)> fn;
    };

    explicit Impl(const Allocator& a) : alloc(with_kind(a, MemoryKind::Config)) {
        base.allocator = &alloc;  // every layer's tree is the Config's
    }

    const Allocator alloc;  // first: the containers below take it
    ConfigOptions options;
    bool registry_refused = false;   // options.tweaks was another live Config's
    WriteOptions layout{};           // of the text it writes
    Str cache_dir{alloc};            // options.cache_dir views this
    Str stack_image{alloc};          // options.stack_image views this
    bool hold_tables = false;        // while an image's layers push: no build per push
    mutable Str scan{alloc};         // changed()'s buffer, kept so that a poll allocates nothing
    mutable Vec<Str> listed{alloc};  // the same for a directory's listing
    // Every merge's temporaries, reused: a merge allocates only the arrays it keeps.
    mutable detail::MergeScratch merge_scratch{alloc};
    // Merge rules gathered from the forms of the enabled layers in a session, while a layer
    // below is disabled: by the session and the disabled layers' files, a few kept.
    struct GatheredRules {
        explicit GatheredRules(const Allocator& a) : off(a) {}
        Rc<LoadSession> session;
        Vec<Symbol> off;
        Rc<detail::WholeRules> rules;
    };
    mutable Vec<GatheredRules> gathered{alloc};
    // The tweaks by path, for a change to rebind only those under what changed;
    // retune() marks what it binds.
    mutable detail::TweakIndex tweak_index{alloc};
    // The merged tree as of the last commit or apply_edits: what a per-layer lookup consults
    // for a renamed record's aliases, only while some layer has one.
    Ref<Array> merged_root;
    [[nodiscard]] const Array* alias_root() const noexcept {
        return merge_scratch.aliases ? merged_root.get() : nullptr;
    }
    LoadSession base{alloc};  // the sessions the Config keeps are on its allocator
    LoadSession as_read{
        alloc};  // read_session(): the last file layer's session, as of the last merge
    Rc<LoadSession> as_read_from;       // the session as_read copies; held, so it is not reused
    Vec<StackFile> stack_files{alloc};  // stack_files(), as of the last merge
    uint64_t stack_files_epoch = 0;
    Writer writer = write_disk_file;
    Callback<void(const Error&)> warn;
    struct Check {
        ValidatorId id;
        Validator fn;
        ValidatorOptions options;
    };
    Vec<Check> validators{alloc};
    // A merge with the live edits not yet applied, for get() above them, kept until the next
    // change (by epoch): reads between two edits share one merge.
    Ref<Array> pending_merge;
    uint64_t pending_epoch = 0;
    // Baked tables: each registered spec, its current block, and the arrays it was
    // built from, so a change that shares them rebuilds nothing.
    Vec<detail::TableSlot> tables{alloc};
    // Builds or rebuilds each table from `root`: all of them when `all`, else those whose
    // source arrays `root` does not share.
    void build_tables(const Array& root, bool all);
    // The enabled layers' trees, for the validators' stack (ValidatorStack::layers): refilled
    // at each merge, its capacity kept.
    mutable Vec<Ref<Array>> enabled_roots{alloc};
    Vec<LayerState> layers{alloc};
    Vec<ScratchEntry> scratch{alloc};
    bool scratch_enabled = true;
    Vec<Subscriber> subscribers{alloc};
    Vec<Completion> completions{alloc};
    ReloadId next_id = 1;
    // Incremented on every change that can change a check's verdict (CheckStamp): a merge, a
    // validator added or removed, a set(), a call of session(). Each Config starts its own
    // range, so a report never holds for another Config at the same address.
    uint64_t generation = 0;
    uint64_t commits = 0;  // full merges: a ReloadJob begun before one is refused

    TimeSource clock = steady_now;
    void* clock_user = nullptr;
    Vec<ReloadRecord> ring{alloc};  // reserved once, at its capacity
    size_t ring_cap = 256;
    size_t ring_next = 0;

    // Loop statistics. The reloads that wait for mark_visible: at most kPending; more
    // between two frames keep the edit-to-see their reload's end gave them.
    struct Pending {
        size_t slot;  // in the ring; SIZE_MAX: none
        uint64_t start_ns, epoch, origin_ns;
        uint32_t rows[2];  // file, layer; UINT32_MAX: none
        uint32_t generation[2];
        uint32_t seq[2];  // the edit-to-see sample each row was given; UINT32_MAX: none
    };
    static constexpr uint32_t kPending = 8;
    Own<LoopTable> loop;
    Pending pending[kPending] = {};
    uint32_t pending_n = 0;
    uint32_t loop_reloads = 0, loop_unchanged = 0, loop_failures = 0;

    // The edit journal: a ring, reserved by the first edit, written in place after.
    // Entry n of the session is in slot n % journal_cap while the ring holds it. A scratch
    // entry knows its latest entry, so giving one its fate never searches the ring.
    Vec<JournalEntry> journal{alloc};
    size_t journal_cap = 256;
    uint64_t journal_count = 0;  // entries ever made

    [[nodiscard]] JournalEntry* journal_entry(uint64_t n, Symbol key) noexcept {
        if (n == kNoEdit || n >= journal_count || journal_count - n > journal.size())
            return nullptr;
        JournalEntry& e = journal[n % journal_cap];
        return e.path == key ? &e : nullptr;
    }
    // Records a live change of `owner`'s value, from `before` (its first four nodes of
    // `before_count`, sourced at `source`) to `after`; its previous entry, if still unsaved,
    // is superseded. Allocates only the ring, once.
    void log_edit(ScratchEntry& owner, const Node* before, uint32_t before_count,
                  std::span<const Node> after, const Source& source);
    // The change log: a ring of transactions, the one being built aside until its
    // end; `open` counts the begin_transaction nesting.
    struct Kept {  // a transaction with the states before and after it, for undo and redo
        Transaction t;
        ConfigSnapshot before, after;
    };
    struct Changes {
        explicit Changes(const Allocator& a) : ring(a), pending(a), pending_written(a) {}
        Vec<Kept> ring;  // oldest first; ring[0, done) applied, the rest undone
        size_t cap = 0;
        size_t done = 0;
        uint64_t count = 0;  // transactions ever finished
        uint32_t open = 0;
        bool quiet = false;  // an undo or redo in progress: not recorded
        Symbol name;
        uint64_t time_ns = 0;
        ConfigSnapshot origin;  // the state when the log was turned on
        Vec<ChangeRecord> pending;
        Vec<WrittenLine> pending_written;
    } changes{alloc};
    [[nodiscard]] bool logging() const noexcept { return changes.cap != 0 && !changes.quiet; }
    bool from_image = false;  // push_image_layers is pushing a section's tree
    [[nodiscard]] ConfigSnapshot snapshot() const;
    // Opens a transaction if none is, named `name`; a change then records into it, and
    // close() finishes it unless begin_transaction keeps it open.
    void begin_change(Symbol name);
    void add_change(ChangeRecord record);
    void close_change();
    // A Set record for `path`, valued `before` (sourced at `source`) then `after`, written
    // to `layer`: the values copied into trees of their own.
    void record_set(const Path& path, std::span<const Node> before, std::span<const Node> after,
                    const Source& source, Symbol layer);
    // A commit's records: the walk of the previous root and the new one where they
    // differ, into the open transaction or one named `trigger`.
    void record_commit(const Config& c, const Array& before, const Array& after, Symbol trigger);
    // The walk itself, into the open transaction. `layer` empty: the merged tree, each
    // record's layer being the one that supplies the value; else one layer's own tree before
    // and after a write into it (a write-back, a promotion), every record written to
    // `layer`, since what the merged tree read need not change when the layer above
    // supplied the values already.
    void walk_changes(const Config& c, const Array& before, const Array& after, Symbol layer);
    // Gives `owner`'s latest entry its fate, if it is still unsaved.
    void settle(const ScratchEntry& owner, EditFate fate, WrittenLine written) noexcept {
        if (JournalEntry* e = journal_entry(owner.edit, owner.key);
            e && e->fate == EditFate::Unsaved) {
            e->fate = fate;
            e->written = written;
        }
    }

    // --- Telemetry ---

    [[nodiscard]] uint64_t now() const {
        if constexpr (kShipping)
            return 0;
        else
            return clock(clock_user);
    }
    [[nodiscard]] ReloadRecord begin(Symbol trigger, uint64_t origin = 0) const {
        ReloadRecord r;
        r.trigger = trigger;
        r.origin_ns = origin;
        r.start_ns = now();
        return r;
    }
    void lap(uint64_t& field, uint64_t& t) const {
        const uint64_t n = now();
        field += n - t;
        t = n;
    }
    // Ends the record at `end` (the end of its last stage, so the stages tile the whole
    // change), keeps it in the history, and hands it to the completion callbacks; returns
    // its slot in the history (SIZE_MAX: none). No allocation once the ring is reserved.
    size_t finish(const Config& c, ReloadRecord& r, uint64_t end);

    // Feeds a reload's record to the loop statistics.
    void feed(Config& c, const ReloadRecord& r, size_t slot);

    // --- Reading layers ---

    [[nodiscard]] ReadContext own() const { return {base, scan, listed, nullptr}; }
    // A warning from reading: to the context's list, or to the warning handler.
    void tell(const ReadContext& io, const Error& e) const {
        if (io.deferred)
            io.deferred->push_back(e);
        else if (warn)
            warn(e);
    }

    [[nodiscard]] Rc<LoadSession> session_below(const ReadContext& io, const Vec<LayerState>& ls,
                                                size_t i) const {
        return i == 0 ? Rc<LoadSession>::make(alloc, io.base) : ls[i - 1].after;
    }
    [[nodiscard]] Rc<LoadSession> session_below(const Vec<LayerState>& ls, size_t i) const {
        return session_below(own(), ls, i);
    }

    // A fresh cache of `path`, or the text and a new cache, written through the writer: a
    // cache that cannot be written costs the next read a parse, not this one its tree.
    // `from_disk`: the Config reads through the disk's reader, so the cache file is read
    // straight into its arena rather than copied through the session's reader.
    Expected<Ref<Array>> read_through_cache(std::string_view path, const Str& cache,
                                            LoadSession& session, bool from_disk) const;

    // Reads a file layer, recording every file it reads (or looks for) for reload, and the
    // time spent reading them into `read_ns`; or a layer pushed as text, from its text only.
    // The read's warnings go to the warning handler, and to `warnings` if given.
    Expected<void> read(const ReadContext& io, LayerState& layer, const LoadSession& before,
                        uint64_t* read_ns = nullptr, Vec<Error>* warnings = nullptr) const;
    Expected<void> read(LayerState& layer, const LoadSession& before, uint64_t* read_ns = nullptr,
                        Vec<Error>* warnings = nullptr) const {
        return read(own(), layer, before, read_ns, warnings);
    }
    // A layer pushed under a policy: the verdict of the report it brings if that still holds
    // (`subject` names it; 0 for a file), with the validators a LayerChecker left out run
    // now; else of a check.
    [[nodiscard]] Expected<void> admit(const Config& c, const LayerOptions& opts,
                                       std::string_view name, const Ref<Array>& tree,
                                       uint64_t subject, bool on_top,
                                       std::span<const Node> commands, const LoadSession& session,
                                       std::span<const Error> read_warnings,
                                       bool* held = nullptr) const;
    // What the next commit's validators are told: the pushed layer's tree, for a
    // push (ValidatorStack::changed), and whether the push's report held, when the
    // any_thread validators do not run again. Set around the push's change(), then cleared.
    const Array* pushed = nullptr;
    bool pushed_held = false;
    // change() for a push of `tree`, whose report held if `held`.
    void change_pushed(Config& c, const Array* tree, bool held);
    // push_layer by path or text, once the layer is named.
    Expected<void> push_read(Config& c, LayerState&& layer, LayerOptions opts);
    // A pushed layer's options: its condition read, and options.enabled from it.
    Expected<void> take_options(LayerState& layer, LayerOptions opts) const;
    // options.enabled from what the host asked and the layer's condition, over `base`'s
    // defines. Whether it changed.
    bool apply_condition(LayerState& l) const;

    bool changed(const ReadContext& io, const LayerState& layer, Symbol& first) const;
    // Whether reload() must read `layer` again: a file of it changed, or, for a directory of
    // layers, its listing or order.dta.
    bool stale(const ReadContext& io, const LayerState& layer, Symbol& first) const;
    bool stale(const LayerState& layer, Symbol& first) const { return stale(own(), layer, first); }

    // --- Directories of layers ---

    // A layer the directory holds: its name, and the file it is read from.
    struct Found {
        Str name;
        Str path;
    };
    // Lists the directory of `marker`, filling its deps, and `found` with its
    // layers in order.dta's order. Warns of a name order.dta lists that the directory lacks.
    [[nodiscard]] Expected<void> list_dir(const ReadContext& io, LayerState& marker,
                                          Vec<Found>& found) const;
    // Lists the directory of the marker at `ls[at]` again and puts the layers it holds above
    // it, in place of those that were: one that stays keeps its state (its enabled flag).
    // Returns how many layers the group now has above the marker.
    [[nodiscard]] Expected<size_t> relist(const ReadContext& io, Vec<LayerState>& ls,
                                          size_t at) const;
    [[nodiscard]] Expected<size_t> relist(Vec<LayerState>& ls, size_t at) const {
        return relist(own(), ls, at);
    }
    // How many layers of `ls[at]`'s directory stand above it (0 for a layer that is not one).
    [[nodiscard]] static size_t members(const Vec<LayerState>& ls, size_t at) noexcept {
        if (ls[at].dir.empty()) return 0;
        size_t n = 0;
        while (at + 1 + n < ls.size() && ls[at + 1 + n].group == ls[at].name) ++n;
        return n;
    }

    // Re-reads `layers[from..]` as the read and parse stages of `rec`, from `t`, which it
    // moves to their end; a failure marks the record a parse error.
    Expected<void> reread_stages(ReloadRecord& rec, size_t from, uint64_t& t) {
        return reread_stages(own(), rec, layers, from, t);
    }
    // The same over `ls`, a stack to replace `layers` with.
    Expected<void> reread_stages(ReloadRecord& rec, Vec<LayerState>& ls, size_t from,
                                 uint64_t& t) const {
        return reread_stages(own(), rec, ls, from, t);
    }
    Expected<void> reread_stages(const ReadContext& io, ReloadRecord& rec, Vec<LayerState>& ls,
                                 size_t from, uint64_t& t) const {
        auto r = reread(io, ls, from, &rec.read_ns, &rec.files_reloaded);
        const uint64_t parsed = now();
        rec.parse_ns = parsed - t - rec.read_ns;
        t = parsed;
        if (!r) rec.outcome = ReloadOutcome::ParseError;
        return r;
    }

    // Re-reads `ls[from..]` in order (each sees the macros of the ones below), all or
    // nothing.
    Expected<void> reread(const ReadContext& io, Vec<LayerState>& ls, size_t from,
                          uint64_t* read_ns = nullptr, uint32_t* files = nullptr) const;
    Expected<void> reread(Vec<LayerState>& ls, size_t from, uint64_t* read_ns = nullptr,
                          uint32_t* files = nullptr) const {
        return reread(own(), ls, from, read_ns, files);
    }

    // Where push_layer puts a layer: its index in the stack, from opts.below or .above, which
    // it clears.
    [[nodiscard]] Expected<size_t> placement(LayerOptions& opts) const;

    [[nodiscard]] std::optional<size_t> find_layer(std::string_view name) const {
        for (size_t i = 0; i < layers.size(); ++i)
            if (layers[i].name == name) return i;
        return std::nullopt;
    }

    // --- Scratch ---

    // (a (b (c values...))) for every scratch path, or null when scratch is empty.
    [[nodiscard]] Ref<Array> scratch_root() const;

    // The scratch entry for `path`, or for the value `path` is an element of.
    [[nodiscard]] const ScratchEntry* scratch_entry(const Path& path) const noexcept {
        if (!scratch_enabled) return nullptr;
        for (const ScratchEntry& e : scratch)
            if (e.path == path || is_element_of(path, e.path)) return &e;
        return nullptr;
    }

    // Whether a live edit waits in scratch at a path below `path`: a record or table read
    // there would miss it in the last full merge.
    [[nodiscard]] bool edits_beneath(const Path& path) const noexcept {
        if (!scratch_enabled) return false;
        for (const ScratchEntry& e : scratch) {
            if (e.path.size() <= path.size()) continue;
            bool under = true;
            for (size_t i = 0; under && i < path.size(); ++i) under = e.path[i] == path[i];
            if (under) return true;
        }
        return false;
    }

    // The current value at `path`: scratch first, then the merged tree.
    bool current(const Config& c, const Path& path, Vec<Node>& out) const;
    // The same for a whole field: every child of the merged array, metadata apart.
    bool current_whole(const Config& c, const Path& path, Vec<Node>& out) const;

    // Updates the tweaks bound to `e`'s path (or to one of its elements) from scratch,
    // without a merge, and fires only their on_change. Allocates nothing for up to 16
    // affected tweaks. A disabled scratch layer waits: the merge that enables it retunes.
    void retune(const ScratchEntry& e) const;

    // Sets `target`'s value in scratch (a names-only path), in place when the entry exists
    // with as many values.
    void put(Config& c, const Path& target, std::span<const Node> values);

    // --- Merging ---

    [[nodiscard]] Ref<Array> merged() const;
    // The merge rules in force for the merge of layer `i`: those the enabled layers
    // under `i` declare, as the session below `i` holds them when every one is
    // enabled; `layers.size()`: scratch's. Null when no field is (@whole), which costs a test
    // of the session below. The pointer lasts until the next call.
    [[nodiscard]] const detail::WholeRules* rules_below(size_t i) const {
        return shared_rules_below(i).get();
    }
    [[nodiscard]] const Rc<detail::WholeRules>& shared_rules_below(size_t i) const {
        static const Rc<detail::WholeRules> none;
        const size_t n = std::min(i, layers.size());
        size_t k = n;
        while (k > 0 && !layers[k - 1].after) --k;
        if (k == 0) return detail::SessionAccess::whole_rules_ref(base);
        const Rc<LoadSession>& s = layers[k - 1].after;
        if (!detail::SessionAccess::whole_marked(*s)) return none;
        return gather_rules(n, s);
    }
    // The rules of `s`'s forms but those of the disabled layers under `n`.
    [[nodiscard]] const Rc<detail::WholeRules>& gather_rules(size_t n,
                                                             const Rc<LoadSession>& s) const;
    // The stack as the enabled layers below `i` merge (`layers.size()`: all of them), each
    // under the rules in force below it, as merged() builds the root: what write-back, a
    // layer's check and the tools merge against.
    [[nodiscard]] Ref<Array> merged_below(size_t i, size_t skip = SIZE_MAX) const {
        Ref<Array> r = Array::make(0);
        for (size_t k = 0; k < std::min(i, layers.size()); ++k)
            if (layers[k].options.enabled && k != skip)
                r = detail::merge_layer(*r, *layers[k].root, rules_below(k), merge_scratch);
        return r;
    }
    // A layer pushed as a tree, from a stack image, keeps the #shape forms its section
    // recorded (LayerState::shapes): its session is the one below with those forms added,
    // so that its rules govern the layers above it; any other tree's is `below`.
    [[nodiscard]] Rc<LoadSession> overlay_session(const Rc<LoadSession>& below,
                                                  const LayerState& l) const {
        if (l.shapes.empty()) return below;
        auto s = Rc<LoadSession>::make(alloc, *below);
        for (const ShapeDecl& d : l.shapes) detail::SessionAccess::add_shape(*s, d);
        return s;
    }

    // read_session(): the session after the last file layer, which carries every layer's
    // packs and origins (each layer reads over a copy of the one below).
    void refresh_read();
    void refresh_files();

    // Installs a new merged tree, rebinds tweaks, then fires the reload callbacks, timing
    // the merge, bind, and notify stages from `t`.
    void commit(Config& c, ReloadRecord& rec, uint64_t& t);

    // A change with no files to read (a layer change, a restore): merge, bind, notify,
    // record.
    void change(Config& c, Symbol trigger);

    [[nodiscard]] Expected<void> may_change(const Config& c) const;

    // The enabled layer below `top` (skipping `skip`) whose own tree has `path`'s value:
    // overwrite merging means its values won. A row that composes (#append, #drop) supplies
    // none: the value it changes does. With `list`, the list a verb changes: an array with
    // any element, records too (list_nodes).
    [[nodiscard]] std::optional<size_t> supplier(const Path& path, size_t top,
                                                 size_t skip = SIZE_MAX, bool list = false) const {
        const bool index = last_is_index(path);
        for (size_t i = top; i-- > 0;) {
            if (i == skip || !layers[i].options.enabled || composes_at(i, path)) continue;
            detail::Resolved r;
            if (detail::resolve_in_layer(*layers[i].root, path, alias_root(), r) !=
                detail::ResolveStatus::Ok)
                continue;
            if (index || (r.array && (list ? !r.array->values().empty() : has_values(*r.array))))
                return i;
        }
        return std::nullopt;
    }
    // Whether layer `i` composes `path`'s value: one flag test for a layer with no verb.
    [[nodiscard]] bool composes_at(size_t i, const Path& path) const {
        const Array* row =
            layers[i].root->has_marker() ? row_at(*layers[i].root, path, alias_root()) : nullptr;
        return row && detail::composes(*row);
    }
    // A write of `path` into layer `from` would be appended to or dropped from again by a
    // composing row in an enabled layer at or above it, `skip` apart: the refusal naming
    // that row.
    [[nodiscard]] std::optional<Error> composed(const Path& path, size_t from,
                                                size_t skip = SIZE_MAX) const {
        for (size_t i = layers.size(); i-- > from;)
            if (i != skip && layers[i].options.enabled && composes_at(i, path)) {
                const Array& row = *row_at(*layers[i].root, path, alias_root());
                return refused(quoted(path) + " is composed by layer '" + layers[i].name + "': " +
                                   detail::preview(Node(Ref<Array>(const_cast<Array*>(&row)))) +
                                   "; write the layer below it, or promote the layer",
                               row.file(), row.line());
            }
        return std::nullopt;
    }

    [[nodiscard]] Source source_in(const LayerState& l, const Path& path) const {
        detail::Resolved r;
        if (detail::resolve_in_layer(*l.root, path, alias_root(), r) != detail::ResolveStatus::Ok)
            return {Symbol(l.name), {}, 0};
        return located(l, *r.values.source());
    }
    // The source of a value `holder` holds in layer `l`: with its file's origin, if the
    // file declared one.
    [[nodiscard]] static Source located(const LayerState& l, const Array& holder) {
        Source s{Symbol(l.name), holder.file(), holder.line()};
        if (const Origin* o = l.after ? l.after->origin_of(holder.file()) : nullptr) {
            s.origin = o->source;
            s.tool = o->tool;
        }
        return s;
    }
    [[nodiscard]] Source located(std::string_view layer, const Array& holder) const {
        if (const auto i = find_layer(layer)) return located(layers[*i], holder);
        return {Symbol(layer), holder.file(), holder.line()};
    }

    // --- Checking a candidate layer (Config::check_layer) ---

    // The candidate `tree` (with a file layer's #autorun `commands`, read with `session`) on
    // top of the stack, or of its first `below` layers (set_layer_text's replacement, without
    // the layer it replaces and scratch): its effect, the policy's refusals, and the
    // validators' warnings, `read_warnings` added.
    [[nodiscard]] LayerReport check_candidate(const Config& c, std::string_view name,
                                              const Ref<Array>& tree,
                                              std::span<const Node> commands,
                                              const LoadSession& session, const LayerPolicy& policy,
                                              std::span<const Error> read_warnings,
                                              size_t below = SIZE_MAX) const;
    // A held report from a LayerChecker: the validators it left out (not any_thread), over
    // the stack with `candidate` on top, read with `session`; their warnings refuse under
    // the policy's warnings_refuse.
    [[nodiscard]] LayerReport check_left_out(const Config& c, const Ref<Array>& candidate,
                                             const LoadSession& session,
                                             const LayerPolicy& policy) const;
    // Fills enabled_roots: the enabled layers' trees among the first `count`, then
    // `candidate` if given.
    std::span<const Ref<Array>> stack_layers(const Ref<Array>& candidate = nullptr,
                                             size_t count = SIZE_MAX) const;

    // --- Write-back ---

    // `pin`: a (@was ...) array the row carries after its values, replacing one it has.
    // `whole`: the path is a whole field, whose value is every child but its metadata, tagged
    // or not.
    [[nodiscard]] Expected<Plan> plan(const LayerState& layer, const Path& path,
                                      const Vec<Node>& values, bool insert,
                                      const LoadSession::Reader& read_file,
                                      const Node* pin = nullptr, bool whole = false) const;
    Expected<WriteReport> write_into(Config& c, size_t li, const Path& path,
                                     const Vec<Node>& values, bool insert,
                                     const Node* pin = nullptr, bool whole = false);
    // Whole fields, under the rules of every enabled layer: whether `path` names one,
    // and the refusal of a path inside one, which is set or written whole.
    [[nodiscard]] bool whole_at(const Path& path) const;
    [[nodiscard]] std::optional<Error> inside_whole(const Path& path) const;
};

}  // namespace baker
