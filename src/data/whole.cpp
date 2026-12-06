#include "whole.hpp"
#include "merge.hpp"

#include <algorithm>
#include <array>
#include <optional>

namespace baker::detail {

namespace {

struct Words {
    Symbol whole{"@whole"}, at{"@at"}, keyed{"@keyed"}, list{"list"}, any{"*"};
    std::array<Symbol, 7> builtins{Symbol("int"),    Symbol("float"),  Symbol("bool"),
                                   Symbol("symbol"), Symbol("string"), Symbol("any"),
                                   Symbol("curve")};
};
const Words& words() {
    static const Words w;
    return w;
}

// The (@at ...) path as shape::Set reads it: symbols, each perhaps dotted.
void path_of(Values v, Vec<Symbol>& out) {
    out.clear();
    for (const Node& p : v) {
        const auto seg = p.try_sym();
        if (!seg) continue;
        std::string_view text = seg->str();
        for (size_t dot; (dot = text.find('.')) != std::string_view::npos;) {
            out.emplace_back(text.substr(0, dot));
            text.remove_prefix(dot + 1);
        }
        out.emplace_back(text);
    }
}

// A field's declaration in a #shape form: a non-metadata tag and a type after it.
const Array* field_in(const Node& n) noexcept {
    const Array* f = n.try_array();
    if (!f || f->size() < 2) return nullptr;
    const Symbol tag = f->tag();
    return tag.empty() || tag.is_meta() ? nullptr : f;
}

bool marked(const Array& f) noexcept {
    return f.meta_first() && f.meta(words().whole);
}

// A field's type as far as the rules read it: the shape it names, if it may name one (a
// symbol that is no built-in type), and whether it is a (list SHAPE); `key` tells two types
// apart, for the pack rule.
struct TypeOf {
    Symbol shape;
    bool list = false;
    Symbol key;
};
TypeOf type_of(const Array& f) noexcept {
    const Words& w = words();
    const auto user = [&](Symbol t) {
        return std::find(w.builtins.begin(), w.builtins.end(), t) == w.builtins.end();
    };
    if (const auto t = f[1].try_sym()) return {user(*t) ? *t : Symbol(), false, *t};
    const Array* l = f[1].try_array();
    if (!l || l->empty()) return {};
    if (l->tag() == w.list && l->size() > 1)
        if (const auto e = (*l)[1].try_sym()) return {user(*e) ? *e : Symbol(), true, *e};
    return {Symbol(), false, l->tag()};
}

std::optional<uint32_t> rank_of(const LoadSession& packs, Symbol file) noexcept {
    const Pack* p = packs.pack_of(file);
    return p ? std::optional<uint32_t>(p->rank) : std::nullopt;
}

// Each shape as the forms so far declare it: its place, and every field it declares, with
// the file that declared it last, whether it is whole, and its type.
struct Held {
    Symbol field, file;
    bool whole = false;
    TypeOf type;
};
struct Declared {
    explicit Declared(const Allocator& a) : at(a), fields(a) {}
    Symbol name;
    Vec<Symbol> at;
    bool keyed = false;
    Vec<Held> fields;
};

// A place a shape's records are found: as WholeRule's path and anchored.
struct Place {
    explicit Place(const Allocator& a) : path(a) {}
    Vec<Symbol> path;
    bool anchored = false;
};

// Places past this many for one shape are not followed: a type graph that reaches a shape by
// so many routes is not data a person writes.
constexpr size_t kMaxPlaces = 256;

// The places of `declared[s]`: its own, and, for each field of another shape whose type it
// is, that shape's places and the field (and, for a list, any tag below it). `stack` holds
// the shapes the walk is inside: one reached again is a cycle, which adds nothing. `seen`
// marks every shape the walk passed through.
void places_of(const Vec<Declared>& declared, size_t s, Vec<size_t>& stack, Vec<Place>& out,
               Vec<uint8_t>& seen, const Allocator& alloc) {
    const Declared& d = declared[s];
    seen[s] = 1;
    if (out.size() >= kMaxPlaces) return;
    Place own(alloc);
    own.path = d.at;
    own.path.push_back(d.keyed ? words().any : d.name);
    own.anchored = d.keyed || !d.at.empty();
    out.push_back(std::move(own));
    stack.push_back(s);
    Vec<Place> outer(alloc);
    for (size_t p = 0; p < declared.size(); ++p) {
        if (std::find(stack.begin(), stack.end(), p) != stack.end()) continue;
        for (const Held& g : declared[p].fields) {
            // A whole field is replaced, never merged into: nothing below it is a rule's.
            if (g.whole || g.type.shape != d.name) continue;
            outer.clear();
            places_of(declared, p, stack, outer, seen, alloc);
            for (Place& q : outer) {
                if (out.size() >= kMaxPlaces) break;
                q.path.push_back(g.field);
                if (g.type.list) q.path.push_back(words().any);
                out.push_back(std::move(q));
            }
        }
    }
    stack.pop_back();
}

}  // namespace

bool marks_whole(const Array& form) noexcept {
    for (const Node& n : form.nodes().subspan(1))
        if (const Array* f = field_in(n); f && marked(*f)) return true;
    return false;
}

bool touches_rules(const Array& form, bool marked, const WholeRules* rules) noexcept {
    if (marks_whole(form)) return true;
    if (!marked) return false;
    if (!rules) return true;
    if (std::find(rules->shapes.begin(), rules->shapes.end(), form.tag()) != rules->shapes.end())
        return true;
    for (const Node& n : form.nodes().subspan(1))
        if (const Array* f = field_in(n); f && !type_of(*f).shape.empty()) return true;
    return false;
}

Rc<WholeRules> build_whole_rules(std::span<const ShapeDecl> shapes, const LoadSession& packs,
                                 const Allocator& alloc) {
    const Words& w = words();
    Vec<Declared> declared(alloc);
    bool any = false;
    for (const ShapeDecl& d : shapes) {
        const Array& form = *d.form;
        // A form holding a verb is refused whole by shape::Set; so here.
        if (form.has_marker()) continue;
        const Symbol name = form.tag();
        auto s = std::find_if(declared.begin(), declared.end(),
                              [&](const Declared& x) { return x.name == name; });
        if (s == declared.end()) {
            declared.emplace_back(alloc);
            s = declared.end() - 1;
            s->name = name;
        }
        for (const Node& n : form.nodes().subspan(1)) {
            const Array* c = n.try_array();
            if (!c || c->empty()) continue;
            const Symbol tag = c->tag();
            if (tag == w.keyed) {
                s->keyed = true;
            } else if (tag == w.at) {
                path_of(c->values(), s->at);
            } else if (const Array* f = field_in(n)) {
                const bool mark = marked(*f);
                const TypeOf type = type_of(*f);
                auto h = std::find_if(s->fields.begin(), s->fields.end(),
                                      [&](const Held& x) { return x.field == tag; });
                if (h == s->fields.end()) {
                    s->fields.push_back({tag, f->file(), mark, type});
                    any = any || mark;
                    continue;
                }
                const bool whole = h->whole || mark;
                const auto held = rank_of(packs, h->file);
                const auto next = rank_of(packs, f->file());
                // A softer pack may not add (@whole) to a harder pack's field, or change its
                // type.
                if (held && next && *next > *held &&
                    (whole != h->whole || type.key != h->type.key || type.list != h->type.list))
                    continue;
                h->file = f->file();
                h->whole = whole;
                h->type = type;
                any = any || whole;
            }
        }
    }
    if (!any) return nullptr;
    auto rules = Rc<WholeRules>::make(alloc, alloc);
    const auto mention = [&](Symbol name) {
        const uint32_t i = name.index();
        if ((i >> 6) >= rules->names.size()) rules->names.resize((i >> 6) + 1, 0);
        rules->names[i >> 6] |= uint64_t{1} << (i & 63);
    };
    Vec<size_t> stack(alloc);
    Vec<Place> places(alloc);
    Vec<uint8_t> seen(declared.size(), 0, alloc);
    for (size_t s = 0; s < declared.size(); ++s) {
        const Declared& d = declared[s];
        if (std::none_of(d.fields.begin(), d.fields.end(), [](const Held& h) { return h.whole; }))
            continue;
        places.clear();
        places_of(declared, s, stack, places, seen, alloc);
        for (const Held& h : d.fields) {
            if (!h.whole) continue;
            mention(h.field);
            for (const Place& p : places) {
                WholeRule r(alloc);
                r.path = p.path;
                r.anchored = p.anchored;
                r.field = h.field;
                rules->rules.push_back(std::move(r));
            }
        }
    }
    for (size_t s = 0; s < declared.size(); ++s)
        if (seen[s] != 0) rules->shapes.push_back(declared[s].name);
    return rules;
}

bool WholeRules::governs(std::span<const Symbol> chain, Symbol field) const noexcept {
    static const Symbol any("*");
    for (const WholeRule& r : rules) {
        if (r.field != field || r.path.size() > chain.size()) continue;
        if (r.anchored && r.path.size() != chain.size()) continue;
        const Symbol* c = chain.data() + (chain.size() - r.path.size());
        bool at = true;
        for (size_t i = 0; i < r.path.size() && at; ++i) at = r.path[i] == any || r.path[i] == c[i];
        if (at) return true;
    }
    return false;
}

Ref<Array> merge_layer(const Array& stack, const Array& layer, const WholeRules* rules,
                       MergeScratch& scratch) {
    scratch.whole = rules;
    Ref<Array> merged = merge(stack, layer, MergePolicy::Overwrite, scratch);
    scratch.whole = nullptr;
    return merged;
}

}  // namespace baker::detail
