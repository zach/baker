#pragma once

// Merge rules: the fields #shape forms declare (@whole), which a Config's merge
// replaces whole instead of merging key by key. baker::data does not depend on baker::shape,
// so the rules are read straight from the forms a session records, combined as
// shape::Set::add combines declarations; a test holds the two equal.

#include <baker/parse.hpp>

#include "common/containers.hpp"

#include <span>

namespace baker::detail {

// One place a field marked (@whole) is found: the field `field` under an array whose
// ancestors' tags, from the root's child down to its own, end with `path` (anywhere), or are
// `path` (`anchored`); `*` in `path` matches any tag. A shape governs its own place: its tag
// anywhere, its (@at ...) path and its tag, or, keyed, its (@at ...) path and any tag. A shape
// that is another field's type is governed at that field's places too: the field's array is
// the record, or, for a (list SHAPE), each tagged child of it.
struct WholeRule {
    explicit WholeRule(const Allocator& a) : path(a) {}
    Vec<Symbol> path;
    bool anchored = false;
    Symbol field;  // the whole field's name
};

// The rules a session's #shape forms make, each whole field at each of its places, in the
// order their shapes were first declared. Built when a form changes them, then read-only:
// sessions copied from one another (a Config's layers) share it.
struct WholeRules {
    explicit WholeRules(const Allocator& a) : rules(a), names(a), shapes(a) {}
    Vec<WholeRule> rules;
    // A bit per symbol index for each field name a rule mentions: the merge's first test.
    Vec<uint64_t> names;
    // The shapes a rule's places pass through, which a later form for one of them may move.
    Vec<Symbol> shapes;

    // Whether the child `field` of the array whose ancestors' tags, from the root's child
    // down to the array's own, are `chain` is a whole field: a bit test on the field's name,
    // then a match of each rule naming it against the chain.
    [[nodiscard]] bool here(std::span<const Symbol> chain, Symbol field) const noexcept {
        return mentions(field) && governs(chain, field);
    }
    [[nodiscard]] bool mentions(Symbol field) const noexcept {
        const uint32_t i = field.index();
        return (i >> 6) < names.size() && ((names[i >> 6] >> (i & 63)) & 1) != 0;
    }
    [[nodiscard]] bool governs(std::span<const Symbol> chain, Symbol field) const noexcept;
};

// Whether a #shape form marks a field (@whole).
[[nodiscard]] bool marks_whole(const Array& form) noexcept;

// Whether `form`, a #shape's, might change the rules of a session some form of which marks a
// field (@whole) (`marked`): it marks one itself, or, in such a session, it names a shape a
// rule passes through (`rules`; null: every form might), or declares a field whose type may be
// another shape. One pass over the form's children; the parser asks it of each #shape.
[[nodiscard]] bool touches_rules(const Array& form, bool marked, const WholeRules* rules) noexcept;

// The rules `shapes` make, combined in order as shape::Set::add combines them: a shape's
// last (@at ...) holds, (@keyed) once is keyed, a field takes its last type, and a field
// marked (@whole) stays whole. A softer pack may not add (@whole) to a harder pack's field or
// change its type, as Set refuses it. Each whole field is placed where its shape is
// reached, through other shapes' field types; a shape reached again through its own fields
// (a recursive type) adds no further places. Null when no field is whole. `packs` ranks the
// files.
[[nodiscard]] Rc<WholeRules> build_whole_rules(std::span<const ShapeDecl> shapes,
                                               const LoadSession& packs, const Allocator& alloc);

class MergeScratch;

// A layer merged onto the stack below it, under the merge rules in force below the layer:
// a whole field the layer restates replaces the stack's. `rules` null: the plain
// Overwrite merge, as a stack with no (@whole) always has. Every merge of a Config's layers
// and of scratch goes through it; baker::merge stays shape-free.
[[nodiscard]] Ref<Array> merge_layer(const Array& stack, const Array& layer,
                                     const WholeRules* rules, MergeScratch& scratch);

}  // namespace baker::detail
