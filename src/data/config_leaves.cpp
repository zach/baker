// The leaves of a layer's tree (leaves_of), which the layer tools, check_layer and promote
// read. A file of its own: the walk is hot in a check, and config_write.cpp is at the
// inlining budget for a unit, so code added there would move the walk's inlining.

#include "config_impl.hpp"

#include <algorithm>

namespace baker::config_internal {

void leaf_values(const Array& a, Vec<Node>& out) {
    if (detail::composes(a)) {
        const Values v = a.values();
        for (size_t i = 1; i < v.size(); ++i) out.push_back(v[i]);
        return;
    }
    for (size_t i = 1; i < a.size(); ++i)
        if (!is_tagged(a[i])) out.push_back(a[i]);
}
Vec<Node> leaf_values(const Array& a) {
    Vec<Node> out;
    leaf_values(a, out);
    return out;
}

// Each tag's first child only, as lookup sees it: found by the tag run's scan in a small
// array, and by a set past kIndexed children, so a wide layer is linear.
// How many children of `a` from `first` have `tag`, a row that composes left out.
static uint32_t rows_tagged(const Array& a, size_t first, Symbol tag, bool marked) {
    uint32_t n = 0;
    for (size_t k = first; k < a.size(); ++k)
        if (const Array* s = a[k].try_array();
            s && (*s)[0].is(tag) && !(marked && detail::composes(*s)))
            ++n;
    return n;
}

// A whole field, `child` at `path`: one leaf, whose values are its children but its
// metadata, which are leaves of their own; nothing inside it is a key.
static void whole_leaf(const Array& child, const Str& path, uint32_t folded, const Array& a,
                       Vec<Leaf>& out) {
    Vec<Node> values;
    for (size_t k = 1; k < child.size(); ++k)
        if (const Array* m = child[k].try_array(); !(m && !m->tag().empty() && m->tag().is_meta()))
            values.push_back(child[k]);
    out.push_back({path, &child, std::move(values), folded, true, &a});
    for (size_t k = 1; k < child.size(); ++k) {
        const Array* m = child[k].try_array();
        if (!m || m->tag().empty() || !m->tag().is_meta() || m->tag() == detail::was_tag() ||
            !has_values(*m))
            continue;
        Str at = path + '.';
        detail::append_path_name(at, m->tag().str());
        out.push_back({at, m, leaf_values(*m), 0, false, &child});
    }
}

// `Ruled`: under merge rules, `rules`, with `chain` the tags from the root's child down to
// `a`'s own; without, the walk as it was, both unread.
template <bool Ruled>
static void collect_leaves(const Array& a, size_t first, const Str& prefix, Vec<Leaf>& out,
                           const detail::WholeRules* rules, Vec<Symbol>& chain) {
    constexpr size_t kIndexed = 32;
    constexpr uint32_t kEmitted = 0x80000000U;
    const bool indexed = a.size() > kIndexed;
    const bool marked = a.has_marker();  // a verb or a pin below: one test for all children
    // A long array that repeats no tag, the usual case, has each child as its key's first
    // row: its tags sorted tell, which costs less than a hash of them. One that repeats gets
    // its rows by tag, counted in one pass: the first of each is the leaf, and the rest fold
    // into it. kEmitted marks a tag whose first row is out.
    HashMap<Symbol, uint32_t> rows;
    bool repeats = false;
    if (indexed) {
        Vec<const void*> ids;
        ids.reserve(a.size());
        for (size_t k = first; k < a.size(); ++k)
            if (is_tagged(a[k])) ids.push_back((*a[k].try_array())[0].try_sym()->id());
        std::sort(ids.begin(), ids.end());
        repeats = std::adjacent_find(ids.begin(), ids.end()) != ids.end();
    }
    if (repeats)
        for (size_t k = first; k < a.size(); ++k)
            if (is_tagged(a[k])) {
                const Array& s = *a[k].try_array();
                rows[*s[0].try_sym()] += marked && detail::composes(s) ? 0 : 1;
            }
    for (size_t i = first; i < a.size(); ++i) {
        if (!is_tagged(a[i])) continue;
        const Array& child = *a[i].try_array();
        const Symbol tag = *child[0].try_sym();
        if (marked && tag.is_meta() && tag == detail::was_tag()) continue;  // the layer's own pin
        // A key's later rows are leaves too when they compose: each applies, in order.
        uint32_t* count = repeats ? &rows[tag] : nullptr;
        const bool first_row = count     ? (*count & kEmitted) == 0
                               : indexed ? true
                                         : a.try_find(tag) == &child;
        if (count) *count |= kEmitted;
        const bool composes = marked && detail::composes(child);
        if (!first_row && !composes) continue;
        Str path = prefix;
        if (!path.empty()) path += '.';
        detail::append_path_name(path, tag.str());
        if constexpr (Ruled) {
            if (rules->mentions(tag) &&
                (!marked || detail::verb_of(child) == detail::Marker::None) &&
                rules->governs({chain.data(), chain.size()}, tag)) {
                uint32_t folded = 0;
                if constexpr (!kShipping)
                    if (!composes)
                        folded = count     ? (*count & ~kEmitted) - 1
                                 : indexed ? 0
                                           : rows_tagged(a, i, tag, marked) - 1;
                whole_leaf(child, path, folded, a, out);
                continue;
            }
        }
        if (has_values(child)) {
            // Its later siblings of the same tag fold into it; tools only.
            uint32_t folded = 0;
            if constexpr (!kShipping)
                if (!composes)
                    folded = count     ? (*count & ~kEmitted) - 1
                             : indexed ? 0
                                       : rows_tagged(a, i, tag, marked) - 1;
            out.push_back({path, &child, leaf_values(child), folded, false, &a});
        }
        if (!composes) {  // operands are not keys
            if constexpr (Ruled) chain.push_back(tag);
            collect_leaves<Ruled>(child, 1, path, out, rules, chain);
            if constexpr (Ruled) chain.pop_back();
        }
    }
}

Vec<Leaf> leaves_of(const Array& root, const detail::WholeRules* rules) {
    Vec<Leaf> out;
    Vec<Symbol> chain;
    if (rules)
        collect_leaves<true>(root, 0, "", out, rules, chain);
    else
        collect_leaves<false>(root, 0, "", out, rules, chain);
    return out;
}

}  // namespace baker::config_internal
