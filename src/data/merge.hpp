#pragma once

// The one merge routine behind #merge (fill-missing) and Config layers (overwrite).

#include <baker/config.hpp>
#include <baker/source_map.hpp>

#include "common/containers.hpp"
#include "markers.hpp"

namespace baker::detail {

class Arena;
struct WholeRules;

// What a merge reuses from one call to the next: for each depth of the recursion, buffers
// for the arrays it rebuilds and an index of a wide array's tags. Once warm,
// a merge allocates only the arrays it keeps. An owner that merges often (a Config) keeps
// one on its allocator; it is not for two merges at once.
class MergeScratch {
public:
    explicit MergeScratch(const Allocator& alloc = default_allocator()) : alloc_(alloc) {}
    // Some array below carries an (@aka ...) or an (@id ...): a key the lower array lacks is
    // then looked for among its children's aliases and IDs, and merges into the record that
    // answers to it, which keeps its key. A stack with neither never pays the
    // scan: the owner sets it from what its reads counted.
    bool aliases = false;
    // The merge rules in force below the layer being merged: a matched child they
    // name whole is replaced, not merged into. Tested once per merge, which then runs the
    // merge without rules as it was, for a stack with no (@whole); set only through
    // merge_layer (whole.hpp).
    const WholeRules* whole = nullptr;

private:
    friend struct WholeMerge;  // merge.cpp's merge under rules
    friend bool merge_into(Vec<Node>&, Vec<SourceSpan>*, size_t, const Array&, size_t, MergePolicy,
                           SourceMap*, MergeScratch&, Arena*);
    struct Level {
        explicit Level(const Allocator& a) : nodes(a), spans(a), keys(a), slots(a) {}
        Vec<Node> nodes;        // the array being rebuilt, or tagged children set aside
        Vec<SourceSpan> spans;  // parallel to nodes, with a source map
        Vec<const void*> keys;  // the index: open addressing by symbol, power-of-two sized
        Vec<uint32_t> slots;    // where each key's array is in dst
        Symbol tag;             // under merge rules: the tag of the child being merged into
    };
    Level& level(size_t depth);
    const Allocator& alloc_;
    Vec<Own<Level>> levels_{alloc_};  // owned one by one: a deeper level never moves one
    size_t depth_ = 0;
    // Under merge rules, for a field name a rule mentions: the levels' tags, from the root's
    // child down, which the rule's (@at ...) path is matched against.
    Vec<Symbol> chain_{alloc_};
};

// Merges the nodes of `src` from `src_first` into `dst` from `dst_first` under `policy`
// (see baker::merge). Arrays along the way are rebuilt, never mutated, because they may be
// shared. With a `map`, `spans` runs parallel to `dst` and is kept in step, and rebuilt
// arrays are recorded in the map. Rebuilt arrays go into `arena` if given: a #merge
// inside a load must not make solo arrays that point back into the arena being built,
// which would then count each other. Returns whether `dst` changed.
bool merge_into(Vec<Node>& dst, Vec<SourceSpan>* spans, size_t dst_first, const Array& src,
                size_t src_first, MergePolicy policy, SourceMap* map, MergeScratch& scratch,
                Arena* arena = nullptr);
// baker::merge with the caller's scratch.
[[nodiscard]] Ref<Array> merge(const Array& base, const Array& over, MergePolicy policy,
                               MergeScratch& scratch);

}  // namespace baker::detail
