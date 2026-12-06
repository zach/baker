// baker::shape: shape declarations, checking, and enumeration.

#include <baker/shape.hpp>

#include <baker/curve.hpp>

#include "common/containers.hpp"
#include "data/markers.hpp"
#include "data/text.hpp"
#include "shape/impl.hpp"
#include "shape/view_members.hpp"

#include <algorithm>
#include <atomic>
#include <optional>

#if defined(_MSC_VER)
#define BAKER_NOINLINE __declspec(noinline)
#define BAKER_COLD __declspec(noinline)
#else
#define BAKER_NOINLINE [[gnu::noinline]]
#define BAKER_COLD [[gnu::noinline, gnu::cold]]
#endif

namespace baker::shape {

namespace {

// The grammar's words. Its metadata carry the sigil, so a field may be named at, kind, desc
// or rule, and an unknown @word is an error instead of silence.
struct Names {
    baker::Symbol at{"@at"}, range{"@range"}, step{"@step"}, kind{"@kind"}, desc{"@desc"},
        note{"@note"}, optional{"@optional"}, list{"list"}, any_tag{"*"}, keyed{"@keyed"},
        one_of{"@one_of"}, key_of{"key_of"}, rule{"@rule"}, warn{"@warn"}, view{"@view"},
        cxx{"@cxx"}, cxx_name{"@cxx_name"}, renamed_from{"@renamed_from"}, no{"no"}, asset{"asset"},
        by_id{"by_id"}, whole{"@whole"};
};
const Names& names() {
    static const Names n;
    return n;
}

using baker::detail::quoted;

// The built-in type a symbol names, or Shape: another shape's name.
Type type_named(baker::Symbol s) {
    static const std::pair<baker::Symbol, Type> builtins[] = {
        {"int", Type::Int},       {"float", Type::Float},   {"bool", Type::Bool},
        {"symbol", Type::Symbol}, {"string", Type::String}, {"any", Type::Any},
        {"curve", Type::Curve}};
    for (const auto& [name, t] : builtins)
        if (name == s) return t;
    return Type::Shape;
}

// The segments of a path written as symbols, each perhaps dotted: `bosses.*.phases` and
// `bosses * phases` both name a path.
void path_of(Values v, Vec<baker::Symbol>& out) {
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

// (asset KIND): the kind, or false if `a` is not that form.
bool asset_of(const Array& a, baker::Symbol& kind) {
    if (a.size() != 2 || !a[0].is(names().asset)) return false;
    const auto k = a[1].try_sym();
    if (!k || k->empty() || k->is_meta()) return false;
    kind = *k;
    return true;
}

// (key_of TABLE): the table's path, or false if `a` is not that form.
bool key_of(const Array& a, List<baker::Symbol>& table) {
    if (a.size() < 2 || !a[0].is(names().key_of)) return false;
    for (uint32_t i = 1; i < a.size(); ++i)
        if (!a[i].try_sym()) return false;  // every segment a symbol
    Vec<baker::Symbol> path;
    path_of(a.values(), path);
    table = List<baker::Symbol>({path.data(), path.size()});
    return true;
}

}  // namespace

namespace impl {

std::string_view type_text(Type t) {
    switch (t) {
        case Type::Int: return "int";
        case Type::Float: return "float";
        case Type::Bool: return "bool";
        case Type::Symbol: return "symbol";
        case Type::String: return "string";
        case Type::List: return "list";
        case Type::Shape: return "shape";
        case Type::Key: return "key";
        case Type::Any: return "any";
        case Type::Curve: return "curve";
        case Type::Asset: return "asset";
    }
    return "any";
}

Str table_path(const Field& f) {
    Str out;
    for (const baker::Symbol seg : f.table) {
        if (!out.empty()) out += '.';
        out += seg.str();
    }
    return out;
}

}  // namespace impl

using impl::table_path;
using impl::type_text;

const Field* Shape::field(baker::Symbol field_name) const noexcept {
    for (const Field& f : fields)
        if (f.name == field_name) return &f;
    return nullptr;
}

const Field* Shape::renamed(baker::Symbol old) const noexcept {
    for (const Field& f : fields)
        for (const baker::Symbol r : f.renamed_from)
            if (r == old) return &f;
    return nullptr;
}

struct Set::State {
    Vec<Shape> shapes;
    Vec<Vec<Field>> fields;    // parallel to shapes; Shape::fields is rebuilt from it
    Vec<Vec<Rule>> rules;      // likewise, Shape::rules
    Vec<Ref<Array>> keep;      // the declarations the fields' text points into
    Vec<AssetKind> kinds;      // the project's (assets ...)
    bool kinds_known = false;  // add_asset_kinds was called: a kind the set lacks is an error
};

void Set::add_asset_kinds(std::span<const AssetKind> kinds) {
    st_->kinds_known = true;
    for (const AssetKind& k : kinds) {
        auto old = std::find_if(st_->kinds.begin(), st_->kinds.end(),
                                [&](const AssetKind& x) { return x.name == k.name; });
        if (old == st_->kinds.end())
            st_->kinds.push_back(k);
        else
            *old = k;
    }
}

bool Set::kinds_known() const noexcept {
    return st_->kinds_known;
}

std::span<const AssetKind> Set::asset_kinds() const noexcept {
    return {st_->kinds.data(), st_->kinds.size()};
}

const AssetKind* Set::asset_kind(baker::Symbol name) const noexcept {
    for (const AssetKind& k : st_->kinds)
        if (k.name == name) return &k;
    return nullptr;
}

Set::Set() : st_(detail::create<State>(default_allocator(MemoryKind::Config))) {}
Set::~Set() {
    detail::destroy(default_allocator(MemoryKind::Config), st_);
}
Set::Set(const Set& other)
    : st_(detail::create<State>(default_allocator(MemoryKind::Config), *other.st_)) {}
Set& Set::operator=(const Set& other) {
    if (this != &other) *st_ = *other.st_;
    return *this;
}
Set::Set(Set&& other) noexcept : st_(detail::create<State>(default_allocator(MemoryKind::Config))) {
    std::swap(st_, other.st_);
}
Set& Set::operator=(Set&& other) noexcept {
    std::swap(st_, other.st_);
    return *this;
}

std::span<const Shape> Set::shapes() const noexcept {
    return {st_->shapes.data(), st_->shapes.size()};
}

const Shape* Set::find(baker::Symbol name) const noexcept {
    for (const Shape& s : st_->shapes)
        if (s.name == name) return &s;
    return nullptr;
}

namespace {

// Reads one field declaration: (name type (@range lo hi) (@step s) (@kind k) (@desc "")
// (@note "") (@optional) (@one_of a b ...)).
// (@view) or (@view no): true, false; anything else is not a view flag.
std::optional<bool> view_flag(const Values& v) {
    if (v.empty()) return true;
    if (v.size() == 1 && v[0].is(names().no)) return false;
    return std::nullopt;
}

// A C++ identifier: a letter or underscore, then letters, digits and underscores. Keywords
// and collisions are generation's to find, since they depend on the whole set.
bool identifier(std::string_view s) {
    if (s.empty()) return false;
    const auto word = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };
    if (!word(s[0])) return false;
    for (const char c : s)
        if (!word(c) && !(c >= '0' && c <= '9')) return false;
    return true;
}

// The (@cxx T) a field's type allows: a closed list.
bool cxx_allowed(Type type, baker::Symbol cxx) {
    static const baker::Symbol ints[] = {"int8",  "int16",  "int32",  "int64",
                                         "uint8", "uint16", "uint32", "uint64"};
    static const baker::Symbol floats[] = {"float", "double"};
    const auto in = [&](std::span<const baker::Symbol> set) {
        return std::find(set.begin(), set.end(), cxx) != set.end();
    };
    return (type == Type::Int && in(ints)) || (type == Type::Float && in(floats));
}

bool read_field(const Array& a, Field& f, Vec<Error>& errors) {
    auto bad = [&](std::string_view why) {
        errors.push_back(make_error(ErrorCode::Syntax, why, a.file(), a.line()));
        return false;
    };
    f.name = a[0].try_sym().value_or(baker::Symbol());
    f.file = a.file();
    f.line = a.line();
    if (a.size() < 2) return bad("field " + quoted(f.name) + " needs a type");
    f.shape = {};
    f.table = {};
    f.element = Type::Any;
    f.min_count = 0;
    f.max_count = UINT32_MAX;
    const Array* l = a[1].try_array();
    // (list T), (list T N) for exactly N values, (list T N M) for N to M.
    const bool list = l && l->size() >= 2 && l->size() <= 4 && (*l)[0].is(names().list);
    if (list && l->size() > 2) {
        const auto lo = (*l)[2].try_int();
        const auto hi = l->size() > 3 ? (*l)[3].try_int() : lo;
        if (!lo || !hi || *lo < 0 || *hi < *lo || *hi >= int64_t{UINT32_MAX})
            return bad("field " + quoted(f.name) +
                       " counts its list as (list T N) or (list T N M), 0 <= N <= M");
        f.min_count = static_cast<uint32_t>(*lo);
        f.max_count = static_cast<uint32_t>(*hi);
    }
    const Array* elem = list ? (*l)[1].try_array() : nullptr;
    if (const auto t = a[1].try_sym()) {
        f.type = type_named(*t);
        if (f.type == Type::Shape) f.shape = *t;
    } else if (l && key_of(*l, f.table)) {
        f.type = Type::Key;
    } else if (elem && key_of(*elem, f.table)) {
        f.type = Type::List;
        f.element = Type::Key;
    } else if (l && asset_of(*l, f.asset)) {
        f.type = Type::Asset;
    } else if (elem && asset_of(*elem, f.asset)) {
        f.type = Type::List;
        f.element = Type::Asset;
    } else if (list && (*l)[1].try_sym()) {
        f.type = Type::List;
        f.element = type_named(*(*l)[1].try_sym());
        if (f.element == Type::Shape) f.shape = *(*l)[1].try_sym();
    } else {
        return bad("field " + quoted(f.name) +
                   " has a type that is not a symbol, (list T), (key_of TABLE) or (asset KIND)");
    }
    const Names& n = names();
    for (uint32_t i = 2; i < a.size(); ++i) {
        const Array* m = a[i].try_array();
        const auto tag = m && !m->empty() ? (*m)[0].try_sym() : std::nullopt;
        if (!tag) return bad("field " + quoted(f.name) + " has metadata that is not (@tag ...)");
        if (!tag->is_meta())
            return bad("field " + quoted(f.name) + " has (" + Str(tag->str()) +
                       " ...) after its type, which is not metadata: write (@" + Str(tag->str()) +
                       " ...)");
        const Values v = m->values();
        if (*tag == n.range) {
            const auto lo = v.size() == 2 ? v[0].try_float() : std::nullopt;
            const auto hi = v.size() == 2 ? v[1].try_float() : std::nullopt;
            if (!lo || !hi || *lo > *hi)
                return bad("field " + quoted(f.name) + " needs (@range low high), low <= high");
            f.ranged = true;
            f.min = *lo;
            f.max = *hi;
        } else if (*tag == n.step) {
            f.step = v.size() == 1 ? v[0].try_float().value_or(0) : 0;
        } else if (*tag == n.kind) {
            f.kind = v.size() == 1 ? v[0].try_sym().value_or(baker::Symbol()) : baker::Symbol();
        } else if (*tag == n.desc) {
            f.desc = v.size() == 1 ? v[0].try_str().value_or("") : "";
        } else if (*tag == n.note) {
            f.note = v.size() == 1 ? v[0].try_str().value_or("") : "";
        } else if (*tag == n.optional) {
            f.optional = true;
        } else if (*tag == n.whole) {
            if (!v.empty())
                return bad("field " + quoted(f.name) + " is (@whole), which takes nothing");
            f.whole = true;
        } else if (*tag == n.view) {
            const auto flag = view_flag(v);
            if (!flag) return bad("field " + quoted(f.name) + " is (@view) or (@view no)");
            f.view = *flag;
        } else if (*tag == n.cxx) {
            const auto t = v.size() == 1 ? v[0].try_sym() : std::nullopt;
            if (!t || !cxx_allowed(f.type, *t))
                return bad("field " + quoted(f.name) +
                           " (@cxx T): T is int8, int16, int32, "
                           "int64, uint8, uint16, uint32 or uint64 for an int field, float or "
                           "double for a float field");
            f.cxx = *t;
        } else if (*tag == n.cxx_name) {
            const auto id = v.size() == 1 ? v[0].try_sym() : std::nullopt;
            if (!id || !identifier(id->str()))
                return bad("field " + quoted(f.name) + " (@cxx_name N): N is a C++ identifier");
            f.cxx_name = *id;
        } else if (*tag == n.renamed_from) {
            // Declared again, a field keeps the old names it had and adds the new list's.
            Vec<baker::Symbol> all(f.renamed_from.begin(), f.renamed_from.end());
            if (v.empty())
                return bad("field " + quoted(f.name) +
                           " (@renamed_from OLD ...) names the field's earlier names");
            for (const Node& s : v) {
                const auto old = s.try_sym();
                if (!old || old->empty() || old->is_meta())
                    return bad("field " + quoted(f.name) +
                               "'s (@renamed_from ...) holds field names, as symbols");
                if (*old == f.name)
                    return bad("field " + quoted(f.name) + " is (@renamed_from " + Str(old->str()) +
                               "), its own name");
                if (std::find(all.begin(), all.end(), *old) == all.end()) all.push_back(*old);
            }
            f.renamed_from = List<baker::Symbol>({all.data(), all.size()});
        } else if (*tag == n.one_of) {
            const bool symbols =
                f.type == Type::Symbol || (f.type == Type::List && f.element == Type::Symbol);
            if (!symbols || v.empty())
                return bad("field " + quoted(f.name) +
                           " lists (@one_of ...) symbols, so its type is symbol or (list symbol)");
            // Declared again, a field adds what the new list names, in the order written.
            Vec<baker::Symbol> all(f.one_of.begin(), f.one_of.end());
            for (const Node& s : v) {
                const auto sym = s.try_sym();
                if (!sym) return bad("field " + quoted(f.name) + "'s (@one_of ...) holds symbols");
                if (std::find(all.begin(), all.end(), *sym) == all.end()) all.push_back(*sym);
            }
            f.one_of = List<baker::Symbol>({all.data(), all.size()});
        } else {
            return bad("field " + quoted(f.name) + " has unknown metadata " + quoted(*tag));
        }
    }
    return true;
}

}  // namespace

namespace {
// Whether `next`, a field declared again, loosens `held`: another type, a range or a list's
// count widened or dropped, a required field made optional, a symbol added to its
// (@one_of ...), or (@whole) added: how the layers above merge it is the harder pack's.
bool loosens(const Field& held, const Field& next) noexcept {
    if (next.type != held.type || next.element != held.element || next.shape != held.shape ||
        next.asset != held.asset ||
        !std::equal(next.table.begin(), next.table.end(), held.table.begin(), held.table.end()))
        return true;
    if (next.optional && !held.optional) return true;
    if (next.whole != held.whole) return true;
    // A view's layout is the harder pack's: a softer one may not leave a field out, change
    // its C++ type, or rename its member.
    if (next.view != held.view || next.cxx != held.cxx || next.cxx_name != held.cxx_name)
        return true;
    if (next.min_count < held.min_count || next.max_count > held.max_count) return true;
    if (!held.one_of.empty() && next.one_of.size() > held.one_of.size()) return true;
    return held.ranged && (!next.ranged || next.min < held.min || next.max > held.max);
}
// The rank of the pack `file` declares, or none: a file without a pack is unconstrained.
std::optional<uint32_t> rank_of(const LoadSession* packs, baker::Symbol file) noexcept {
    const Pack* p = packs ? packs->pack_of(file) : nullptr;
    return p ? std::optional<uint32_t>(p->rank) : std::nullopt;
}
}  // namespace

namespace {

// (@rule "message" {expression} (@warn)) into `r`; false, with a located error, if malformed.
bool read_rule(const Array& a, Rule& r, Vec<Error>& errors) {
    auto bad = [&](const Str& why) {
        errors.push_back(make_error(ErrorCode::Syntax, why, a.file(), a.line()));
        return false;
    };
    const auto message = a.size() >= 2 ? a[1].try_str() : std::nullopt;
    if (!message || message->empty() || a.size() < 3)
        return bad("a rule is declared as (@rule \"message\" {expression}), optionally (@warn)");
    if (a[2].type() != baker::Type::Command)
        return bad("rule \"" + Str(*message) + "\" holds " + detail::preview(a[2]) +
                   ", not an {expression}");
    r = Rule{*message, a[2], false, a.file(), a.line()};
    for (uint32_t i = 3; i < a.size(); ++i) {
        const Array* m = a[i].try_array();
        if (!m || m->size() != 1 || !(*m)[0].is(names().warn))
            return bad("rule \"" + Str(*message) + "\" has " + detail::preview(a[i]) +
                       " after its expression; only (@warn) may follow");
        r.warn = true;
    }
    return true;
}

// The first row in `a` that holds a layer verb, or null: one flag test for an array with none.
const Array* verb_in(const Array& a) {
    if (!a.has_marker()) return nullptr;
    if (detail::verb_of(a) != detail::Marker::None) return &a;
    for (const Node& n : a)
        if (const Array* c = n.try_array())
            if (const Array* found = verb_in(*c)) return found;
    return nullptr;
}

}  // namespace

void Set::add(const LoadSession& session, Report& report, baker::Symbol root) {
    Vec<Error> errors(report.errors.begin(), report.errors.end());
    Vec<Error> warnings(report.warnings.begin(), report.warnings.end());
    const Names& n = names();
    const LoadSession* packs = &session;
    for (const ShapeDecl& decl : session.shapes()) {
        if (!root.empty() && decl.root != root) continue;
        st_->keep.push_back(decl.form);
        {
            const Array* a = decl.form.get();
            const auto name = (*a)[0].try_sym();  // the parser took only a named form
            // A shape is declared whole: a verb would compose one past the one-way rule,
            // since each layer's shapes are read alone.
            if (const Array* v = verb_in(*a)) {
                errors.push_back(make_error(
                    ErrorCode::Syntax,
                    "shape '" + Str(name->str()) + "' holds " +
                        detail::preview(Node(Ref<Array>(const_cast<Array*>(v)))) +
                        ": a shape is declared whole, so a layer writes its fields, not verbs",
                    v->file(), v->line()));
                continue;
            }
            size_t i = 0;
            while (i < st_->shapes.size() && st_->shapes[i].name != *name) ++i;
            if (i == st_->shapes.size()) {
                st_->shapes.emplace_back();
                st_->fields.emplace_back();
                st_->rules.emplace_back();
                st_->shapes[i].name = *name;
            }
            Shape& s = st_->shapes[i];
            s.file = a->file();
            s.line = a->line();
            // Every child after the name: its fields, and its own metadata, which values()
            // leaves out.
            for (const Node& c : a->nodes().subspan(1)) {
                const Array* f = c.try_array();
                const auto tag = f && !f->empty() ? (*f)[0].try_sym() : std::nullopt;
                if (!tag) {
                    errors.push_back(make_error(
                        ErrorCode::Syntax,
                        "shape " + quoted(*name) + " has something other than a (field ...)",
                        a->file(), a->line()));
                    continue;
                }
                if (*tag == n.keyed) {
                    s.keyed = true;
                    continue;
                }
                if (*tag == n.at) {
                    Vec<baker::Symbol> path;
                    path_of(f->values(), path);
                    s.at = List<baker::Symbol>({path.data(), path.size()});
                    continue;
                }
                if (*tag == n.rule) {
                    // Declared again (the same message), a rule is replaced, as a field is;
                    // a softer pack may make a harder pack's rule an error, nothing more.
                    Rule rule;
                    if (!read_rule(*f, rule, errors)) continue;
                    Vec<Rule>& rs = st_->rules[i];
                    auto old = std::find_if(rs.begin(), rs.end(), [&](const Rule& x) {
                        return x.message == rule.message;
                    });
                    if (old == rs.end()) {
                        rs.push_back(rule);
                        continue;
                    }
                    const auto held = rank_of(packs, old->file);
                    const auto next = rank_of(packs, rule.file);
                    if (held && next && *next > *held &&
                        ((rule.warn && !old->warn) ||
                         detail::text_of(rule.expression) != detail::text_of(old->expression))) {
                        warnings.push_back(make_error(
                            ErrorCode::Refused,
                            "shape " + quoted(*name) + ": rule \"" + Str(rule.message) +
                                "\" is declared by a harder pack; a softer one may make it an "
                                "error, not soften or change it, so that declaration holds",
                            rule.file, rule.line));
                        continue;
                    }
                    *old = rule;
                    continue;
                }
                if (*tag == n.view) {
                    const Values v = f->values();
                    const bool by_id = v.size() == 1 && v[0].is(n.by_id);
                    const auto flag = by_id ? std::optional<bool>(true) : view_flag(v);
                    if (!flag) {
                        errors.push_back(make_error(
                            ErrorCode::Syntax,
                            "shape " + quoted(*name) + " is (@view), (@view by_id) or (@view no)",
                            f->file(), f->line()));
                    } else {
                        s.view = *flag;
                        s.by_id = by_id;
                    }
                    continue;
                }
                if (*tag == n.cxx_name) {
                    const Values v = f->values();
                    const auto id = v.size() == 1 ? v[0].try_sym() : std::nullopt;
                    if (!id || !identifier(id->str()))
                        errors.push_back(make_error(
                            ErrorCode::Syntax,
                            "shape " + quoted(*name) + " (@cxx_name N): N is a C++ identifier",
                            f->file(), f->line()));
                    else
                        s.cxx_name = *id;
                    continue;
                }
                if (tag->is_meta()) {  // a shape's own (@desc ...) and (@note ...) describe it
                    if (*tag != n.desc && *tag != n.note)
                        errors.push_back(make_error(
                            ErrorCode::Syntax,
                            "shape " + quoted(*name) + " has unknown metadata " + quoted(*tag) +
                                ": (@at ...), (@keyed), (@rule ...), (@desc ...), (@note ...), "
                                "(@view) or (@cxx_name N)",
                            f->file(), f->line()));
                    continue;
                }
                // Declared again, a field takes the new type and whatever metadata the new
                // declaration gives, as a merge of the two would.
                Vec<Field>& fs = st_->fields[i];
                auto old = std::find_if(fs.begin(), fs.end(),
                                        [&](const Field& x) { return x.name == *tag; });
                Field field = old != fs.end() ? *old : Field{};
                if (!read_field(*f, field, errors)) continue;
                if (old != fs.end()) {
                    const auto held = rank_of(packs, old->file);
                    const auto next = rank_of(packs, field.file);
                    if (held && next && *next > *held && loosens(*old, field)) {
                        warnings.push_back(make_error(
                            ErrorCode::Refused,
                            "shape " + quoted(*name) + ": " + quoted(field.name) +
                                " is declared by a harder pack; a softer one may narrow it, "
                                "not loosen it, so that declaration holds",
                            field.file, field.line));
                        continue;
                    }
                    *old = field;
                } else {
                    fs.push_back(field);
                }
            }
        }
    }
    for (size_t i = 0; i < st_->shapes.size(); ++i) {
        Shape& s = st_->shapes[i];
        s.fields = List<Field>({st_->fields[i].data(), st_->fields[i].size()});
        s.rules = List<Rule>({st_->rules[i].data(), st_->rules[i].size()});
        // An old name that is a field's name now: a record spelling it could mean either.
        for (const Field& f : s.fields)
            for (const baker::Symbol old : f.renamed_from)
                if (const Field* other = s.field(old))
                    errors.push_back(make_error(ErrorCode::Syntax,
                                                "shape " + quoted(s.name) + ": " + quoted(f.name) +
                                                    " is (@renamed_from " + Str(old.str()) +
                                                    "), and " + quoted(other->name) +
                                                    " is a field of the shape",
                                                f.file, f.line));
        if (s.keyed && s.at.empty())
            errors.push_back(make_error(
                ErrorCode::Syntax,
                "shape " + quoted(s.name) + " is (@keyed) but has no (@at ...): keyed under what?",
                s.file, s.line));
    }
    report.errors = List<Error>({errors.data(), errors.size()});
    report.warnings = List<Error>({warnings.data(), warnings.size()});
}

namespace {

// The keys a scoped check's candidate removes, and the records that name one: a walk
// notes each key field's value against them, and keeps, for each record found, the path of
// arrays it walked to it from the root.
struct Follow {
    HashMap<baker::Symbol, bool> keys;                     // every removed key: a quick miss
    Vec<std::pair<baker::Symbol, baker::Symbol>> removed;  // each removal: its table's tag, key
    Vec<const Array*> paths;  // the records' paths, one after another, the root first
    Vec<size_t> ends;         // where each path ends in `paths`

    void note(const Field& field, baker::Symbol key, const Vec<const Array*>& arrays,
              size_t walked) {
        if (field.table.size() == 0 || keys.find(key) == keys.end()) return;
        // The table a key resolves to is tagged with its path's last segment, wherever the
        // lookup outward from the record finds it.
        const baker::Symbol table = field.table[field.table.size() - 1];
        const auto hit = std::find(removed.begin(), removed.end(), std::pair(table, key));
        if (hit == removed.end()) return;
        const size_t n = std::min(walked, arrays.size());
        paths.insert(paths.end(), arrays.begin(), arrays.begin() + static_cast<std::ptrdiff_t>(n));
        ends.push_back(paths.size());
    }
};

struct Checker {
    const Set& set;
    Vec<Error>& errors;
    Vec<Error>& warnings;
    // The tags of the arrays from the root to here: chain[0, depth). The Vec only grows, to
    // the deepest walk, so a step down is a store, not a push_back the compiler may leave out
    // of line.
    Vec<baker::Symbol> chain;
    size_t depth = 0;
    // The (@keyed) shapes, which match by place, not by tag, by the length of their (@at ...),
    // each list in the set's order: an array tests only those of its own depth.
    Vec<Vec<const Shape*>> keyed_at;
    Vec<const Shape*> by_name;  // by Symbol::index(): the shape of that name
    // Arrays checked already as a field's value, below the instance being walked: a stack,
    // emptied as the walk leaves that instance.
    Vec<const Array*> nested;
    // The fields each instance on the stack has, a bit each by its index in the shape: in a
    // word of instance() for a shape of up to 64 fields, here past that, from the instance's
    // mark: marks[0, marks_n). As the chain, the Vec only grows.
    Vec<uint64_t> marks;
    size_t marks_n = 0;
    // The arrays from the root to the record being checked, the root first: where a key's
    // table is looked up, outward from the record that refers to it. A field's own array is
    // not one: its children are its values.
    Vec<const Array*> arrays;
    const LoadSession* packs = nullptr;  // for the one-way rule over keys
    // Each table a key names, its keys indexed the first time: a check's lookups into one
    // table cost its size once, not once per lookup.
    HashMap<const Array*, HashMap<baker::Symbol, const Array*>> tables;
    bool keys = false;  // whether any field is a key: `arrays` is kept only then
    // For unused(): each shape of the set that governed an instance, by its index.
    Vec<bool>* used = nullptr;

    [[nodiscard]] const Shape* shape_named(baker::Symbol name) const noexcept {
        return name.index() < by_name.size() ? by_name[name.index()] : nullptr;
    }

    void enter_tag(baker::Symbol tag) {
        if (depth == chain.size())
            grow(tag);
        else
            chain[depth] = tag;
        ++depth;
    }
    BAKER_NOINLINE void grow(baker::Symbol tag) { chain.push_back(tag); }
    // An instance's marks past 64 fields: `words` of them, cleared, from marks_n.
    BAKER_NOINLINE void mark_wide(size_t words) {
        if (marks.size() < marks_n + words) marks.resize(marks_n + words);
        std::fill_n(marks.begin() + static_cast<std::ptrdiff_t>(marks_n), words, uint64_t{0});
        marks_n += words;
    }
    // The index of the field named `tag` among a shape's `n` names, or `n`.
    static uint32_t find_name(const baker::Symbol* names, uint32_t n, baker::Symbol tag) {
        uint32_t i = 0;
        while (i < n && names[i] != tag) ++i;
        return i;
    }

    // The common field, one number or symbol of its type within its range, checked here and
    // inline; anything else, and every error, is value()'s, out of line.
    [[nodiscard]] static bool plain(const Array& f, const Field& field) {
        if (field.type != Type::Int && field.type != Type::Float && field.type != Type::Symbol)
            return false;
        if (f.size() != 2 || !field.one_of.empty()) return false;  // one value, no metadata
        const Node& n = f[1];
        if (!fits(n, field.type)) return false;
        if (!field.ranged) return true;
        const auto x = n.try_float();
        return !x || (*x >= field.min && *x <= field.max);
    }

    [[nodiscard]] Str path() const {
        Str p;
        for (size_t i = 0; i < depth; ++i) p += (p.empty() ? "" : "/") + Str(chain[i].str());
        return p;
    }
    void report(Vec<Error>& to, ErrorCode code, std::string_view message, const Array& at) const {
        Error e = make_error(code, message, at.file(), at.line());
        e.set_path(path());
        to.push_back(std::move(e));
    }

    // The keyed shapes that govern the children of the array the walk is at, chain[0, depth):
    // pushed onto `governing`, from its end, in the set's order.
    void govern_children() {
        for (const Shape* s : keyed_at[depth]) {
            size_t i = 0;
            while (i < depth && (s->at[i] == names().any_tag || s->at[i] == chain[i])) ++i;
            if (i < depth) continue;
            if (governing_n == governing.size())
                governing.push_back(s);
            else
                governing[governing_n] = s;
            ++governing_n;
        }
    }

    [[nodiscard]] bool governs(const Shape& s) const {
        if (s.at.empty()) return true;
        if (s.at.size() != depth - 1) return false;  // the last is the array's own tag
        for (size_t i = 0; i < s.at.size(); ++i)
            if (s.at[i] != names().any_tag && s.at[i] != chain[i]) return false;
        return true;
    }

    // `a`'s fields, from `first`, against `s`.
    void instance(const Array& a, const Shape& s, uint32_t first) {
        const size_t index = static_cast<size_t>(&s - set.shapes().data());
        if (used) (*used)[index] = true;
        const Array* const outer = record;
        record = &a;
        const Fields& fs = fields_of[index];
        const uint32_t nf = fs.count;
        const baker::Symbol* const names = field_names.data() + fs.names;
        // The fields the record has: bits of `mine` up to 64, words of `marks` past that.
        uint64_t mine = 0;
        const size_t mark = marks_n;
        if (nf > 64) mark_wide((nf + 63) / 64);
        const auto note = [&](size_t k) {
            if (nf <= 64)
                mine |= uint64_t{1} << k;
            else
                marks[mark + k / 64] |= uint64_t{1} << (k % 64);
        };
        uint32_t next = 0;  // the field after the last found: a record in order has it next
        for (uint32_t i = first; i < a.size(); ++i) {
            const Array* f = a[i].try_array();
            // '' is no tag.
            const auto tag = f && !f->tag().empty() ? std::optional(f->tag()) : std::nullopt;
            if (!tag) {
                report(warnings, ErrorCode::NotFound,
                       "a value that is not a field of shape " + quoted(s.name), a);
                continue;
            }
            if (tag->is_meta()) continue;  // a record's own (@note ...), (@id ...): never a field
            enter_tag(*tag);
            const uint32_t k = next < nf && names[next] == *tag ? next : find_name(names, nf, *tag);
            if (k < nf) {
                next = k + 1;
                note(k);
                const Field& field = s.fields[k];
                if (!plain(*f, field)) value(*f, field);
                if (field.whole) sealed.push_back(f);
            } else if (const Field* renamed = s.renamed(*tag)) {
                // The field under a name the shape renamed: checked as the field, and
                // listed for `format` to rewrite. With the new name in the record too, the
                // value under the old one reaches no reader: an error.
                renames.push_back({f->file(), f->line(), *tag, renamed->name});
                const Array* twice = a.try_find(renamed->name);
                if (twice)
                    report(errors, ErrorCode::Syntax,
                           quoted(*tag) + " was renamed " + quoted(renamed->name) +
                               ", and the record has both (" + Str(twice->file().str()) + ":" +
                               detail::decimal(twice->line()) + "): remove one, or run format",
                           *f);
                else
                    report(
                        warnings, ErrorCode::Syntax,
                        quoted(*tag) + " is now " + quoted(renamed->name) + " (format rewrites it)",
                        *f);
                note(static_cast<size_t>(renamed - s.fields.items().data()));
                value(*f, *renamed);
                if (renamed->whole) sealed.push_back(f);
            } else {
                not_a_field(s, *tag, *f);
            }
            --depth;
        }
        // The required fields the record lacks: a word's test up to 64 fields.
        const uint64_t* const required = required_bits.data() + fs.required;
        if (nf <= 64) {
            if (nf != 0 && (required[0] & ~mine) != 0) {
                const uint64_t missing = required[0] & ~mine;
                lacks(a, s, &missing, nf);
            }
        } else {
            const size_t words = (nf + 63) / 64;
            bool any = false;
            for (size_t w = 0; w < words; ++w) {
                marks[mark + w] = required[w] & ~marks[mark + w];
                any = any || marks[mark + w] != 0;
            }
            if (any) lacks(a, s, marks.data() + mark, nf);
        }
        marks_n = mark;
        record = outer;
    }
    // An error for each missing required field, in the shape's order: the set bits of
    // `missing`, a word per 64 of the shape's `n` fields.
    BAKER_COLD void lacks(const Array& a, const Shape& s, const uint64_t* missing, size_t n) {
        for (size_t i = 0; i < n; ++i)
            if (((missing[i / 64] >> (i % 64)) & 1) != 0)
                report(errors, ErrorCode::NotFound,
                       quoted(s.name) + " has no " + quoted(s.fields[i].name), a);
    }

    // A nested shape's instance, `e`, from `first`: out of line, so that what it adds to the
    // ancestors for keys does not change how value() is compiled for the common fields.
    BAKER_NOINLINE void enter(const Array& e, const Shape& s, uint32_t first) {
        nested.push_back(&e);
        if (scope) scope->visited.try_emplace(&e, true);
        const size_t outer = walked;
        if (follow && walked == kAll) walked = arrays.size();  // `e` is a value, not walked to
        if (keys) arrays.push_back(&e);
        instance(e, s, first);
        if (keys) arrays.pop_back();
        walked = outer;
    }

    // One field's array: its values against the field's type and range.
    void value(const Array& f, const Field& field) {
        const Values v = f.values();
        if (field.type == Type::Any) return;
        if (field.type == Type::Shape) {
            if (const Shape* s = known(f, field)) {
                enter(f, *s, 1);
            }
            return;
        }
        if (field.type == Type::Curve) {
            curve(f, v, field);
            return;
        }
        if (field.type != Type::List && v.size() != 1) {
            report(errors, ErrorCode::Type,
                   quoted(field.name) + " takes one " + Str(type_text(field.type)) + ", given " +
                       detail::decimal(static_cast<int64_t>(v.size())) + " values",
                   f);
            return;
        }
        if (field.type == Type::List &&
            (v.size() < field.min_count || v.size() > field.max_count)) {
            count(f, v, field);
            return;
        }
        const Type t = field.type == Type::List ? field.element : field.type;
        for (const Node& n : v) {
            if (n.type() == baker::Type::Command || n.type() == baker::Type::Var ||
                n.type() == baker::Type::Property)
                continue;  // known only when run
            if (t == Type::Shape) {
                const Array* e = n.try_array();
                const Shape* s = known(f, field);
                if (!s) return;
                if (!e) {
                    report(errors, ErrorCode::Type,
                           quoted(field.name) + " holds " + quoted(s->name) + " arrays", f);
                    continue;
                }
                enter(*e, *s, e->tag().empty() ? 0 : 1);
                continue;
            }
            if (!fits(n, t)) {
                if (t == Type::Key) {  // checked against its table, not here
                    key(n, f, field);
                    continue;
                }
                report(errors, ErrorCode::Type,
                       quoted(field.name) + " is " + Str(type_name(n.type())) + ", not " +
                           Str(type_text(t)),
                       f);
                continue;
            }
            if (t == Type::Asset) {
                asset(n, f, field);
                continue;
            }
            const auto x = n.try_float();
            if (field.ranged && x && (*x < field.min || *x > field.max))
                report(errors, ErrorCode::Range,
                       quoted(field.name) + " is " + detail::text_of(n) + ", outside " +
                           detail::text_of(Node(field.min)) + " to " +
                           detail::text_of(Node(field.max)),
                       f);
            if (!field.one_of.empty())
                if (const auto sym = n.try_sym(); sym && !one_of(field, *sym))
                    report(errors, ErrorCode::Range,
                           quoted(field.name) + " is " + quoted(*sym) + ", not one of " +
                               names_text(field.one_of),
                           f);
        }
    }

    // A list of the wrong count: "'pos' holds 2 values, not 3".
    BAKER_COLD void count(const Array& f, const Values& v, const Field& field) {
        const Str want =
            field.min_count == field.max_count
                ? detail::decimal(field.min_count)
                : detail::decimal(field.min_count) + " to " + detail::decimal(field.max_count);
        report(errors, ErrorCode::Range,
               quoted(field.name) + " holds " + detail::decimal(static_cast<int64_t>(v.size())) +
                   " values, not " + want,
               f);
    }

    // A curve field: its values a curve, and each point's y in the field's range.
    BAKER_COLD void curve(const Array& f, const Values& v, const Field& field) {
        Curve c;
        if (const CurveProblem p = read_curve(v, c)) {
            const Str what =
                p.at < v.size() ? detail::text_of(v[p.at]) + " " + Str(p.what) : Str(p.what);
            report(errors, ErrorCode::Type, quoted(field.name) + " is not a curve: " + what, f);
            return;
        }
        if (!field.ranged) return;
        for (size_t i = 0; i < c.size(); ++i) {
            const double y = c.point(i).y;
            if (y < field.min || y > field.max)
                report(errors, ErrorCode::Range,
                       quoted(field.name) + "'s point " +
                           detail::text_of(v[v.size() - c.size() + i]) + " has y outside " +
                           detail::text_of(Node(field.min)) + " to " +
                           detail::text_of(Node(field.max)),
                       f);
        }
    }

    // An asset's path against its kind: the kind declared, the extension one it lists.
    BAKER_COLD void asset(const Node& n, const Array& f, const Field& field) {
        const std::string_view target = *n.try_str();  // fits() took a string
        if (asset_uses)
            asset_uses->push_back({f.file(), f.line(), field.name, field.asset, target,
                                   baker::Symbol(path()),
                                   record ? record->record_id() : RecordId{}});
        const AssetKind* kind = set.asset_kind(field.asset);
        if (!kind) {
            if (!set.kinds_known()) return;  // a validator's set: the kit's check knows them
            report(errors, ErrorCode::NotFound,
                   quoted(field.name) + " is an (asset " + Str(field.asset.str()) +
                       "), and the project declares no kind " + quoted(field.asset) +
                       ": (assets (" + Str(field.asset.str()) + " \".ext\" ...))",
                   f);
            return;
        }
        if (kind->extensions.empty()) return;
        const size_t slash = target.find_last_of("/\\");
        const std::string_view name =
            slash == std::string_view::npos ? target : target.substr(slash + 1);
        const size_t dot = name.rfind('.');
        const std::string_view ext =
            dot == std::string_view::npos ? std::string_view() : name.substr(dot);
        for (const baker::Symbol e : kind->extensions)
            if (e.str() == ext) return;
        Str listed;
        for (const baker::Symbol e : kind->extensions)
            listed += (listed.empty() ? "" : " or ") + Str(e.str());
        report(errors, ErrorCode::Type,
               quoted(field.name) + " is \"" + Str(target) + "\", not a " + Str(field.asset.str()) +
                   " (" + listed + ")",
               f);
    }

    // A key against its table: the nearest enclosing table of that path, the root last.
    BAKER_COLD void key(const Node& n, const Array& f, const Field& field) {
        const auto sym = n.try_sym();
        if (sym && key_uses)
            key_uses->push_back({f.file(), f.line(), field.name, field.table, *sym});
        if (sym && follow) follow->note(field, *sym, arrays, walked);
        if (!sym) {
            report(errors, ErrorCode::Type,
                   quoted(field.name) + " is " + Str(type_name(n.type())) + ", not a key of " +
                       table_path(field),
                   f);
            return;
        }
        const Array* table = table_for(field);
        if (!table) {
            report(errors, ErrorCode::NotFound,
                   quoted(field.name) + " names a key of " + table_path(field) + ", and no table " +
                       table_path(field) + " encloses it",
                   f);
            return;
        }
        const Array* entry = in(*table, *sym);
        if (!entry) {
            Str message = quoted(*sym) + " is not a key of " + table_path(field);
            if (const auto near = nearest(*table, sym->str())) message += " (" + Str(*near) + "?)";
            report(errors, ErrorCode::NotFound, message, f);
            return;
        }
        // The one-way rule: a harder pack may not refer to a softer pack's key.
        const Pack* mine = packs ? packs->pack_of(f.file()) : nullptr;
        const Pack* theirs = mine ? packs->pack_of(entry->file()) : nullptr;
        if (theirs && theirs->rank > mine->rank)
            report(warnings, ErrorCode::Refused,
                   "pack '" + Str(mine->name.str()) + "' (level " + Str(mine->level.str()) +
                       ") names key " + quoted(*sym) + " of " + table_path(field) +
                       " from the softer pack '" + Str(theirs->name.str()) + "' (level " +
                       Str(theirs->level.str()) + ")",
                   f);
    }
    // The innermost array that holds the path's first segment, the root last, then the rest
    // of the path below it; none if nothing holds the first, or the rest is missing there.
    [[nodiscard]] const Array* table_for(const Field& field) {
        for (size_t k = arrays.size(); k-- > 0;) {
            const Array* at = holding(*arrays[k], field.table[0]);
            if (!at) continue;
            for (size_t i = 1; at && i < field.table.size(); ++i) at = at->try_find(field.table[i]);
            return at;
        }
        return nullptr;
    }
    // `a`'s first child tagged `seg`, as try_find() finds it: a scan of a narrow array, and
    // remembered for a wide one, which every record below it would otherwise scan as it
    // looks outward past it for its table.
    const Array* holding(const Array& a, baker::Symbol seg) {
        if (a.size() <= kScanHolder) return a.try_find(seg);
        Vec<std::pair<baker::Symbol, const Array*>>& known = holders[&a];
        for (const auto& [s, found] : known)
            if (s == seg) return found;
        const Array* found = a.try_find(seg);
        known.emplace_back(seg, found);
        return found;
    }
    static constexpr uint32_t kScanHolder = 16;
    // The table's child tagged `key`, the first as try_find() finds it, or the child that
    // still answers to it, (@aka key): keys first, then aliases, so a key wins.
    const Array* in(const Array& table, baker::Symbol key) {
        // A scoped check makes a few lookups: a scan of the table's tags finds a key for less
        // than indexing the table would cost. A miss may be an alias: the index finds those.
        if (linear > 0 && !key.is_meta() && tables.find(&table) == tables.end()) {
            --linear;
            if (const Array* e = table.try_find(key)) return e;
        }
        auto [it, added] = tables.try_emplace(&table);
        if (added) {
            for (const Node& c : table.values())
                if (const Array* e = c.try_array(); e && !e->tag().empty())
                    it->second.try_emplace(e->tag(), e);
            for (const Node& c : table.values())
                if (const Array* e = c.try_array(); e && e->meta_first())
                    if (const Array* aka = e->meta(baker::detail::aka_tag()))
                        for (const Node& old : aka->values())
                            if (const auto s = old.try_sym()) it->second.try_emplace(*s, e);
        }
        const auto found = it->second.find(key);
        if (found == it->second.end()) return nullptr;
        if (found->second->tag() != key) aliases_used.push_back(key);
        return found->second;
    }
    Vec<baker::Symbol> aliases_used;      // keys that resolved through an alias
    Vec<Renamed> renames;                 // fields spelled by an old name
    Vec<KeyUse>* key_uses = nullptr;      // for key_uses(): every key named
    Vec<AssetUse>* asset_uses = nullptr;  // for asset_uses(): every asset named
    const Array* record = nullptr;        // the instance being checked, for its ID
    // Fields a shape does not declare: one warning for each shape and tag, at the first
    // record that has it, with a count of the others added at the end. Few kinds in
    // any stack, so a scan finds one.
    struct Undeclared {
        const Shape* shape;
        baker::Symbol tag;
        size_t warning;     // its index in `warnings`
        uint32_t more = 0;  // the records after the first that have it
    };
    Vec<Undeclared> undeclared;
    // A scoped check: the arrays an instance has checked, and the subtrees walked
    // whole, so that two paths to one array check it once.
    struct Visited {
        HashMap<const Array*, bool> visited;
        HashMap<const Array*, bool> covered;
    };
    Visited* scope = nullptr;
    Follow* follow = nullptr;  // a walk that finds the records naming removed keys
    // With `follow`: how much of `arrays` the walk reached, the rest being the values of an
    // instance's fields; kAll while it is all walked.
    static constexpr size_t kAll = SIZE_MAX;
    size_t walked = kAll;
    uint32_t linear = 0;  // in(): lookups left that scan a table rather than index it
    // The keyed shapes that govern the children of each array on the walk's path, the
    // root's first: governing[0, governing_n), a stack, as the chain is.
    Vec<const Shape*> governing;
    size_t governing_n = 0;
    // Each shape's field names and required fields, by its index in the set, in flat arrays
    // that instance() reads in place of the Fields: a lookup by name scans names, not Fields.
    struct Fields {
        uint32_t names = 0;     // where its names begin in field_names
        uint32_t required = 0;  // where its bits begin in required_bits, a word per 64 fields
        uint32_t count = 0;
    };
    Vec<Fields> fields_of;
    Vec<baker::Symbol> field_names;
    Vec<uint64_t> required_bits;
    // holding(): each wide array's children found by tag, as keys look outward for tables.
    HashMap<const Array*, Vec<std::pair<baker::Symbol, const Array*>>> holders;
    // The arrays of whole fields among `nested`'s instances' fields, which the walk does not
    // enter: a whole field is checked by its type, and what it holds is its value, not
    // records. A stack, as `nested` is.
    Vec<const Array*> sealed;
    [[nodiscard]] bool is_sealed(const Array* c) const noexcept {
        return !sealed.empty() && std::find(sealed.begin(), sealed.end(), c) != sealed.end();
    }

    // `tag` in an instance of `s` that does not declare it.
    void not_a_field(const Shape& s, baker::Symbol tag, const Array& f) {
        for (Undeclared& u : undeclared)
            if (u.shape == &s && u.tag == tag) {
                ++u.more;
                return;
            }
        undeclared.push_back({&s, tag, warnings.size()});
        report(warnings, ErrorCode::NotFound,
               quoted(tag) + " is not a field of shape " + quoted(s.name) +
                   " (extra fields are allowed)",
               f);
    }
    // The counts, once the walk is done.
    void count_undeclared() {
        for (const Undeclared& u : undeclared) {
            if (u.more == 0) continue;
            const Error& first = warnings[u.warning];
            Error e = make_error(first.code(),
                                 Str(first.message()) + "; also in " + detail::decimal(u.more) +
                                     (u.more == 1 ? " more record" : " more records"),
                                 first.file(), first.line());
            e.set_path(first.path());
            if (first.column() > 0) e.set_column(first.column());
            warnings[u.warning] = std::move(e);
        }
    }
    // The table's key, or alias, nearest `wrong` by edits, within two, or none: what a typo
    // meant.
    static std::optional<std::string_view> nearest(const Array& table, std::string_view wrong) {
        std::optional<std::string_view> best;
        size_t best_cost = 3;
        const auto consider = [&](std::string_view name) {
            const size_t cost = edits(wrong, name, best_cost);
            if (cost < best_cost) {
                best_cost = cost;
                best = name;
            }
        };
        for (const Node& c : table.values())
            if (const Array* e = c.try_array(); e && !e->tag().empty()) {
                consider(e->tag().str());
                if (e->meta_first())
                    if (const Array* aka = e->meta(baker::detail::aka_tag()))
                        for (const Node& old : aka->values())
                            if (const auto s = old.try_sym()) consider(s->str());
            }
        return best;
    }
    // The edit distance between `a` and `b`, or `cap` once it reaches it.
    static size_t edits(std::string_view a, std::string_view b, size_t cap) {
        if ((a.size() > b.size() ? a.size() - b.size() : b.size() - a.size()) >= cap) return cap;
        Vec<size_t> row(b.size() + 1);
        for (size_t j = 0; j <= b.size(); ++j) row[j] = j;
        for (size_t i = 1; i <= a.size(); ++i) {
            size_t diag = row[0];
            row[0] = i;
            for (size_t j = 1; j <= b.size(); ++j) {
                const size_t up = row[j];
                row[j] = std::min({row[j] + 1, row[j - 1] + 1, diag + (a[i - 1] != b[j - 1])});
                diag = up;
            }
        }
        return std::min(row[b.size()], cap);
    }

    // A symbol against the field's list: pointer compares of interned symbols.
    static bool one_of(const Field& field, baker::Symbol s) noexcept {
        for (const baker::Symbol x : field.one_of)
            if (x == s) return true;
        return false;
    }
    static Str names_text(const List<baker::Symbol>& names) {
        Str out;
        for (const baker::Symbol x : names) {
            if (!out.empty()) out += ", ";
            out += x.str();
        }
        return out;
    }

    const Shape* known(const Array& f, const Field& field) {
        const Shape* s = shape_named(field.shape);
        if (!s)
            report(errors, ErrorCode::NotFound,
                   quoted(field.name) + " is of the unknown shape " + quoted(field.shape), f);
        return s;
    }

    static bool fits(const Node& n, Type t) {
        switch (t) {
            case Type::Int: return n.type() == baker::Type::Int;
            case Type::Float: return n.is_number();
            case Type::Bool: {
                bool b = false;
                return Values({&n, 1}, nullptr).read(0, b);
            }
            case Type::Symbol: return n.type() == baker::Type::Symbol;
            case Type::String:
            case Type::Asset: return n.type() == baker::Type::String;
            case Type::Key: return false;
            default: return true;
        }
    }

    // Keys: whether to keep `arrays`, a template argument so a set with no key field pays
    // nothing for it per array.
    template <bool Keys>
    void walk(const Array& a) {
        const size_t from = governing_n;
        if (depth < keyed_at.size()) govern_children();
        const size_t to = governing_n;
        for (const Node& n : a) {
            const Array* c = n.array();
            if (!c) continue;
            const baker::Symbol tag = c->tag();  // empty: untagged
            if (!tag.empty()) enter_tag(tag);
            if constexpr (Keys) arrays.push_back(c);
            const size_t mark = nested.size();
            const size_t shut = sealed.size();
            const bool whole = is_sealed(c);
            if (!tag.empty() && !whole &&
                std::find(nested.begin(), nested.end(), c) == nested.end()) {
                const Shape* by_tag = shape_named(tag);
                if (by_tag && !by_tag->keyed && governs(*by_tag)) instance(*c, *by_tag, 1);
                for (size_t i = from; i < to; ++i) instance(*c, *governing[i], 1);
            }
            if (c->height() > 1 && !whole) walk<Keys>(*c);
            nested.resize(mark);  // what this array's instance checked lies below it
            sealed.resize(shut);
            if constexpr (Keys) arrays.pop_back();
            if (!tag.empty()) --depth;
        }
        governing_n = from;
    }

    // --- A scoped check, its own walk, so that walk() is compiled as it was. ---

    // An array a scoped walk meets, as walk() meets one: checked by the shapes that govern
    // it, unless an instance above checked it as a field's value, or this check already has.
    void here(const Array& c, baker::Symbol tag) {
        if (tag.empty() || std::find(nested.begin(), nested.end(), &c) != nested.end() ||
            is_sealed(&c))
            return;
        if (!scope->visited.try_emplace(&c, true).second) return;
        const Shape* by_tag = shape_named(tag);
        if (by_tag && !by_tag->keyed && governs(*by_tag)) instance(c, *by_tag, 1);
        if (depth - 1 < keyed_at.size())
            for (const Shape* s : keyed_at[depth - 1])
                if (governs(*s)) instance(c, *s, 1);
    }

    // A step down to `m`, a child of the array the walk is at: `m` checked, then the paths
    // below it that `named` names, or, with none, all of it, as walk() checks it.
    template <bool Keys>
    void step(const Array& m, const Array* named) {
        const baker::Symbol tag = m.tag();  // empty: untagged
        if (!tag.empty()) enter_tag(tag);
        if constexpr (Keys) arrays.push_back(&m);
        const size_t mark = nested.size();
        const size_t shut = sealed.size();
        const bool whole = is_sealed(&m);
        here(m, tag);
        if (whole) {
        } else if (named) {
            if (named->height() > 1 && m.height() > 1) walk_named<Keys>(m, *named);
        } else if (m.height() > 1 && scope->covered.try_emplace(&m, true).second) {
            walk<Keys>(m);
        }
        nested.resize(mark);
        sealed.resize(shut);
        if constexpr (Keys) arrays.pop_back();
        if (!tag.empty()) --depth;
    }

    // A child of a layer's array that names a child of the merged array: tagged, not
    // metadata, not a removal (which leaves nothing to check there).
    static const Array* naming(const Node& n) {
        const Array* c = n.try_array();
        if (!c || c->tag().empty() || c->tag().is_meta()) return nullptr;
        return detail::is_removal(*c) ? nullptr : c;
    }
    // The child of `merged` that a layer's child tagged `tag` merged into when no child has
    // the tag: the one that answers to it by an alias or by its ID. A scan, on
    // a miss only.
    BAKER_COLD static const Array* answering(const Array& merged, baker::Symbol tag) {
        for (const Node& n : merged.nodes()) {
            const Array* e = n.try_array();
            if (!e || e->tag().empty()) continue;
            if (detail::id_symbol(*e) == tag) return e;
            if (e->meta_first())
                if (const Array* aka = e->meta(baker::detail::aka_tag()))
                    for (const Node& old : aka->values())
                        if (old.try_sym() && *old.try_sym() == tag) return e;
        }
        return nullptr;
    }

    // The children of `merged` that `named`'s children name, each found as a layer's child
    // merges: the first child with its tag, or the one that answers to it. A tag `named`
    // writes twice (a list of records) checks every child of `merged` with it, whole.
    template <bool Keys>
    void walk_named(const Array& merged, const Array& named) {
        size_t wanted = 0;
        for (const Node& n : named.nodes()) wanted += naming(n) ? 1 : 0;
        if (wanted == 0) return;
        if (wanted <= kScan) {
            // A scan of the merged array's tags each: few names, or a narrow array.
            const Array* met[kScan];
            size_t k = 0;
            for (const Node& n : named.nodes()) {
                const Array* c = naming(n);
                if (!c) continue;
                const baker::Symbol tag = c->tag();
                bool again = false, twice = false;
                for (size_t i = 0; i < k; ++i) again = again || met[i]->tag() == tag;
                met[k++] = c;
                if (again) continue;  // walked at the first
                for (const Node& later : named.nodes())
                    if (const Array* o = naming(later); o && o != c && o->tag() == tag)
                        twice = true;
                if (twice) {
                    for (const Node& m : merged.nodes())
                        if (const Array* e = m.try_array(); e && e->tag() == tag)
                            step<Keys>(*e, nullptr);
                    continue;
                }
                const Array* m = merged.try_find(tag);
                if (!m) m = answering(merged, tag);
                if (m) step<Keys>(*m, c);
            }
            return;
        }
        // Many names: one pass over the merged array finds them all, where a scan for each
        // would read a wide table once a name.
        HashMap<baker::Symbol, uint32_t> count;
        for (const Node& n : named.nodes())
            if (const Array* c = naming(n)) ++count[c->tag()];
        HashMap<baker::Symbol, const Array*> found;
        for (const Node& m : merged.nodes()) {
            const Array* e = m.try_array();
            if (!e || e->tag().empty()) continue;
            const auto it = count.find(e->tag());
            if (it == count.end()) continue;
            if (it->second > 1)
                step<Keys>(*e, nullptr);
            else
                found.try_emplace(e->tag(), e);
        }
        for (const Node& n : named.nodes()) {
            const Array* c = naming(n);
            if (!c || count[c->tag()] > 1) continue;
            const auto it = found.find(c->tag());
            const Array* m = it != found.end() ? it->second : answering(merged, c->tag());
            if (m) step<Keys>(*m, c);
        }
    }
    static constexpr size_t kScan = 8;

    // A record a removal's key names, by the arrays walked to it below the root: each
    // checked as walk() checks it on the way down, once in the check.
    void along(const Array* const* path, size_t n) {
        if (n == 0) return;
        const Array& c = *path[0];
        if (scope->covered.find(&c) != scope->covered.end()) return;  // walked whole already
        const baker::Symbol tag = c.tag();                            // empty: untagged
        if (!tag.empty()) enter_tag(tag);
        arrays.push_back(&c);
        const size_t mark = nested.size();
        const size_t shut = sealed.size();
        here(c, tag);
        along(path + 1, n - 1);
        nested.resize(mark);
        sealed.resize(shut);
        arrays.pop_back();
        if (!tag.empty()) --depth;
    }
};

}  // namespace

namespace {

// The records shapes with rules govern, found as Checker finds instances; a walk of its own
// so that Checker::walk, which every shape check runs, is compiled as it was.
struct RuleWalker {
    using Visit = Callback<void(const Array&, const Shape&, std::string_view)>;
    const Visit& visit;
    Vec<const Shape*> keyed, by_tag;  // shapes with rules, keyed at a path or by their tag
    Vec<baker::Symbol> chain;
    Str path;

    [[nodiscard]] bool governs(const Shape& s) const {
        if (s.at.empty()) return true;
        if (s.at.size() != chain.size() - 1) return false;
        for (size_t i = 0; i < s.at.size(); ++i)
            if (s.at[i] != names().any_tag && s.at[i] != chain[i]) return false;
        return true;
    }
    // The whole fields of the records the walk passes, which it does not enter: those
    // of `whole_keyed` and `whole_by_tag`, the shapes that mark one, rules or not.
    Vec<const Shape*> whole_keyed, whole_by_tag;
    Vec<const Array*> sealed;
    void seal(const Array& record, const Shape& s) {
        for (const Field& f : s.fields)
            if (f.whole)
                if (const Array* w = record.try_find(f.name)) sealed.push_back(w);
    }
    void walk(const Array& a) {
        for (const Node& n : a) {
            const Array* c = n.array();
            if (!c) continue;
            if (!sealed.empty() && std::find(sealed.begin(), sealed.end(), c) != sealed.end())
                continue;
            const auto tag = !c->tag().empty() ? std::optional(c->tag()) : std::nullopt;
            const size_t len = path.size();
            const size_t shut = sealed.size();
            if (tag) {
                chain.push_back(*tag);
                if (!path.empty()) path += '/';
                path += tag->str();
                for (const Shape* s : by_tag)
                    if (s->name == *tag && governs(*s)) visit(*c, *s, path);
                for (const Shape* s : keyed)
                    if (governs(*s)) visit(*c, *s, path);
                for (const Shape* s : whole_by_tag)
                    if (s->name == *tag && governs(*s)) seal(*c, *s);
                for (const Shape* s : whole_keyed)
                    if (governs(*s)) seal(*c, *s);
            }
            if (c->height() > 1) walk(*c);
            sealed.resize(shut);
            if (tag) {
                chain.pop_back();
                path.resize(len);
            }
        }
    }
};

}  // namespace

void each_ruled(const Array& tree, const Set& shapes, const RuleWalker::Visit& visit) {
    RuleWalker w{visit, {}, {}, {}, {}, {}, {}, {}};
    for (const Shape& s : shapes.shapes()) {
        const bool keyed = s.keyed && !s.at.empty();
        if (std::any_of(s.fields.begin(), s.fields.end(), [](const Field& f) { return f.whole; }))
            (keyed ? w.whole_keyed : w.whole_by_tag).push_back(&s);
        if (s.rules.empty()) continue;
        (keyed ? w.keyed : w.by_tag).push_back(&s);
    }
    if (!w.keyed.empty() || !w.by_tag.empty()) w.walk(tree);
}

namespace {
// A checker's lookups by shape, from its set, whether any field is a key, and the root.
void prepare(Checker& checker, const Array& tree) {
    checker.arrays.push_back(&tree);
    for (const Shape& s : checker.set.shapes()) {
        if (s.keyed && !s.at.empty()) {
            if (checker.keyed_at.size() <= s.at.size()) checker.keyed_at.resize(s.at.size() + 1);
            checker.keyed_at[s.at.size()].push_back(&s);
        }
        const auto n = static_cast<uint32_t>(s.fields.size());
        const auto bits = static_cast<uint32_t>(checker.required_bits.size());
        checker.fields_of.push_back({static_cast<uint32_t>(checker.field_names.size()), bits, n});
        checker.required_bits.resize(bits + (n + 63) / 64, 0);
        for (uint32_t i = 0; i < n; ++i) {
            checker.field_names.push_back(s.fields[i].name);
            if (!s.fields[i].optional)
                checker.required_bits[bits + i / 64] |= uint64_t{1} << (i % 64);
        }
        if (s.name.index() >= checker.by_name.size()) checker.by_name.resize(s.name.index() + 1);
        if (!checker.by_name[s.name.index()]) checker.by_name[s.name.index()] = &s;  // as find()
        for (const Field& f : s.fields)
            checker.keys |= f.type == Type::Key || f.element == Type::Key;
    }
}

}  // namespace

namespace impl {
void run(const Array& tree, const Set& shapes, Vec<Error>& errors, Vec<Error>& warnings,
         const LoadSession* packs, Vec<bool>* used, Vec<baker::Symbol>* aliases_used,
         Vec<Renamed>* renames, Vec<KeyUse>* key_uses, Vec<AssetUse>* asset_uses) {
    Checker checker{shapes, errors,   warnings,   {},      0,  {},      {},      {},
                    {},     0,        {},         packs,   {}, false,   used,    {},
                    {},     key_uses, asset_uses, nullptr, {}, nullptr, nullptr, Checker::kAll,
                    0,      {},       0,          {},      {}, {},      {},      {}};
    prepare(checker, tree);
    if (checker.keys)
        checker.walk<true>(tree);
    else
        checker.walk<false>(tree);
    checker.count_undeclared();
    if (aliases_used)
        aliases_used->insert(aliases_used->end(), checker.aliases_used.begin(),
                             checker.aliases_used.end());
    if (renames) renames->insert(renames->end(), checker.renames.begin(), checker.renames.end());
}
}  // namespace impl

namespace {

// Every (key #remove) in a layer's tree, each as the tags down to it, one after another in
// `paths`, ending where `ends` says.
void find_removals(const Array& layer, Vec<baker::Symbol>& tags, Vec<baker::Symbol>& paths,
                   Vec<size_t>& ends) {
    for (const Node& n : layer.nodes()) {
        const Array* c = n.try_array();
        if (!c || c->tag().empty() || c->tag().is_meta()) continue;
        tags.push_back(c->tag());
        if (detail::is_removal(*c)) {
            paths.insert(paths.end(), tags.begin(), tags.end());
            ends.push_back(paths.size());
        } else if (c->height() > 1) {
            find_removals(*c, tags, paths, ends);
        }
        tags.pop_back();
    }
}

// The record a removal at `path` removed, in a layer below: found by its key, an alias or
// its ID; null when the layer does not hold it.
const Array* removed_in(const Array& layer, std::span<const baker::Symbol> path) {
    const Array* at = &layer;
    for (size_t i = 0; at && i + 1 < path.size(); ++i) at = at->try_find(path[i]);
    if (!at) return nullptr;
    if (const Array* e = at->try_find(path.back())) return e;
    return Checker::answering(*at, path.back());
}

// check() with a scope. False when the scope does not hold, and nothing was checked:
// a removal of a table a key field names, or of what holds one.
bool run_scoped(const Array& tree, const Set& shapes, const Scope& scope, Vec<Error>& errors,
                Vec<Error>& warnings, const LoadSession* packs, Vec<baker::Symbol>& aliases_used,
                Vec<Renamed>& renames) {
    Vec<baker::Symbol> tags, paths;
    Vec<size_t> ends;
    find_removals(*scope.changed, tags, paths, ends);
    Follow follow;
    size_t begin = 0;
    for (const size_t end : ends) {
        const std::span<const baker::Symbol> path(paths.data() + begin, end - begin);
        begin = end;
        for (const Shape& s : shapes.shapes())
            for (const Field& f : s.fields)
                if (f.type == Type::Key || f.element == Type::Key)
                    for (const baker::Symbol seg : f.table)
                        if (seg == path.back()) return false;  // what the key's table is in
        if (path.size() < 2) continue;                         // a top-level key: in no table
        const baker::Symbol table = path[path.size() - 2];
        auto removes = [&](baker::Symbol key) {
            follow.keys.try_emplace(key, true);
            follow.removed.emplace_back(table, key);
        };
        removes(path.back());
        // The names the record answered to below: its key, when the removal spelled an alias
        // or ID, and its aliases.
        for (const Ref<Array>& layer : scope.below)
            if (const Array* e = removed_in(*layer, path)) {
                if (e->tag() != path.back()) removes(e->tag());
                if (e->meta_first())
                    if (const Array* aka = e->meta(baker::detail::aka_tag()))
                        for (const Node& old : aka->values())
                            if (const auto sym = old.try_sym()) removes(*sym);
            }
    }

    Checker checker{shapes, errors,  warnings, {},      0,  {},      {},      {},
                    {},     0,       {},       packs,   {}, false,   nullptr, {},
                    {},     nullptr, nullptr,  nullptr, {}, nullptr, nullptr, Checker::kAll,
                    0,      {},      0,        {},      {}, {},      {},      {}};
    prepare(checker, tree);
    Checker::Visited visited;
    checker.scope = &visited;
    // Lookups into a key's table, few in a scoped check, scan before they index (in()).
    checker.linear = 64;
    if (checker.keys)
        checker.walk_named<true>(tree, *scope.changed);
    else
        checker.walk_named<false>(tree, *scope.changed);
    if (checker.keys && !follow.removed.empty()) {
        // The records that name a removed key: one walk of the tree finds them, its findings
        // set aside, and each is then checked here, as the walk down to it meets it.
        Vec<Error> set_aside, also;
        Checker finder{shapes, set_aside, also,    {},      0,  {},      {},      {},
                       {},     0,         {},      packs,   {}, false,   nullptr, {},
                       {},     nullptr,   nullptr, nullptr, {}, nullptr, &follow, Checker::kAll,
                       0,      {},        0,       {},      {}, {},      {},      {}};
        prepare(finder, tree);
        finder.walk<true>(tree);
        size_t from = 0;
        for (const size_t to : follow.ends) {
            if (to > from + 1) checker.along(follow.paths.data() + from + 1, to - from - 1);
            from = to;
        }
    }
    checker.count_undeclared();
    aliases_used.insert(aliases_used.end(), checker.aliases_used.begin(),
                        checker.aliases_used.end());
    renames.insert(renames.end(), checker.renames.begin(), checker.renames.end());
    return true;
}

}  // namespace

void check(const Array& tree, const Set& shapes, Report& report, const LoadSession* packs,
           const Scope& scope) {
    Vec<Error> errors(report.errors.begin(), report.errors.end());
    Vec<Error> warnings(report.warnings.begin(), report.warnings.end());
    Vec<baker::Symbol> aliases_used(report.aliases_used.begin(), report.aliases_used.end());
    Vec<Renamed> renames(report.renames.begin(), report.renames.end());
    if (!scope.changed ||
        !run_scoped(tree, shapes, scope, errors, warnings, packs, aliases_used, renames))
        impl::run(tree, shapes, errors, warnings, packs, nullptr, &aliases_used, &renames);
    report.errors = List<Error>({errors.data(), errors.size()});
    report.aliases_used = List<baker::Symbol>({aliases_used.data(), aliases_used.size()});
    report.renames = List<Renamed>({renames.data(), renames.size()});
    report.warnings = List<Error>({warnings.data(), warnings.size()});
}

// --- Views: the contract set and the digest. ---

namespace {

void append_hex16(Str& out, uint64_t v) {
    static constexpr char digits[] = "0123456789abcdef";
    char buf[16];
    for (int i = 15; i >= 0; --i, v >>= 4) buf[i] = digits[v & 0xF];
    out += std::string_view(buf, 16);
}

void append_type_text(const Set& set, const Field& f, Str& out, Vec<baker::Symbol>& visiting);

// The alignment of a view's member, as the generator orders them: a pointer, and what
// holds one, counts as 8; a nested view as its largest member. `visiting` stops a shape
// that nests itself, which view_shapes refuses.
uint32_t member_align(const Set& set, const Field& f, Vec<baker::Symbol>& visiting) {
    switch (f.type) {
        case Type::Int: {
            const std::string_view c = f.cxx.str();
            if (c == "int8" || c == "uint8") return 1;
            if (c == "int16" || c == "uint16") return 2;
            if (c == "int64" || c == "uint64") return 8;
            return 4;
        }
        case Type::Float: return f.cxx.str() == "double" ? 8 : 4;
        case Type::Bool: return 1;
        case Type::Shape: {
            const Shape* nested = set.find(f.shape);
            if (!nested || std::find(visiting.begin(), visiting.end(), f.shape) != visiting.end())
                return 1;
            visiting.push_back(f.shape);
            uint32_t align = 1;
            for (const Field& g : nested->fields)
                if (g.view) align = std::max(align, member_align(set, g, visiting));
            visiting.pop_back();
            return align;
        }
        case Type::Symbol:
        case Type::Key:
        case Type::String:
        case Type::Asset:
        case Type::Curve:
        case Type::List:
        case Type::Any: return 8;
    }
    return 8;
}

}  // namespace

Vec<const Field*> view_members(const Set& set, const Shape& s) {
    Vec<const Field*> members;
    Vec<uint32_t> aligns;
    Vec<baker::Symbol> visiting{s.name};
    for (const Field& f : s.fields) {
        if (!f.view) continue;
        members.push_back(&f);
        aligns.push_back(member_align(set, f, visiting));
    }
    // A stable insertion sort: a shape has a handful of fields.
    for (size_t i = 1; i < members.size(); ++i)
        for (size_t j = i; j > 0 && aligns[j - 1] < aligns[j]; --j) {
            std::swap(aligns[j - 1], aligns[j]);
            std::swap(members[j - 1], members[j]);
        }
    return members;
}

namespace {

// The canonical text view_digest hashes, or empty for a shape the set lacks. `visiting`
// holds the shapes being spelled, so a shape that nests itself ends as `shape(NAME,cycle)`.
// The fields are spelled in the struct's order, so the digest is of the struct's layout.
void digest_text(const Set& set, const Shape& s, Str& out, Vec<baker::Symbol>& visiting) {
    visiting.push_back(s.name);
    out += s.name.str();
    if (s.keyed) out += "\nkeyed";
    if (s.by_id) out += "\nby_id";
    for (const Field* fp : view_members(set, s)) {
        const Field& f = *fp;
        out += '\n';
        out += f.name.str();
        out += '\n';
        append_type_text(set, f, out, visiting);
        if (!f.cxx.empty()) {
            out += '\n';
            out += f.cxx.str();
        }
    }
    visiting.pop_back();
}

void append_shape_ref(const Set& set, baker::Symbol name, Str& out, Vec<baker::Symbol>& visiting) {
    out += "shape(";
    out += name.str();
    out += ',';
    const Shape* nested = set.find(name);
    if (!nested) {
        out += "unknown";
    } else if (std::find(visiting.begin(), visiting.end(), name) != visiting.end()) {
        out += "cycle";
    } else {
        Str text;
        digest_text(set, *nested, text, visiting);
        append_hex16(out, baker::symbol_hash(text));
    }
    out += ')';
}

void append_element_text(const Set& set, const Field& f, Type t, Str& out,
                         Vec<baker::Symbol>& visiting) {
    switch (t) {
        case Type::Shape: append_shape_ref(set, f.shape, out, visiting); return;
        case Type::Key:
            out += "key_of(";
            out += table_path(f);
            out += ')';
            return;
        case Type::Asset:
            out += "asset(";
            out += f.asset.str();
            out += ')';
            return;
        default: out += type_text(t); return;
    }
}

void append_type_text(const Set& set, const Field& f, Str& out, Vec<baker::Symbol>& visiting) {
    if (f.type != Type::List) {
        append_element_text(set, f, f.type, out, visiting);
        return;
    }
    out += "list(";
    append_element_text(set, f, f.element, out, visiting);
    if (f.min_count != 0 || f.max_count != UINT32_MAX) {
        out += ',';
        out += detail::decimal(f.min_count);
        if (f.max_count != f.min_count) {
            out += ',';
            out += detail::decimal(f.max_count);
        }
    }
    out += ')';
}

}  // namespace

uint64_t view_digest(const Set& shapes, baker::Symbol shape) noexcept {
    const Shape* s = shapes.find(shape);
    if (!s) return 0;
    Str text;
    Vec<baker::Symbol> visiting;
    digest_text(shapes, *s, text, visiting);
    return baker::symbol_hash(text);
}

Set contract_set(const LoadSession& session, std::span<const baker::Symbol> roots, Report& report) {
    Set set;
    for (const baker::Symbol root : roots) set.add(session, report, root);
    Vec<Error> errors(report.errors.begin(), report.errors.end());
    const auto in_contract = [&](baker::Symbol root) {
        return std::find(roots.begin(), roots.end(), root) != roots.end();
    };
    // A declaration read inside a branch the read took: its line lies in a section of its
    // file. The sections the session records are the branches taken.
    for (const ShapeDecl& d : session.shapes()) {
        if (!in_contract(d.root)) continue;
        for (const ConditionalSection& c : session.conditional_sections()) {
            if (c.file != d.file || d.line <= c.begin || d.line >= c.end) continue;
            errors.push_back(make_error(
                ErrorCode::Refused,
                "shape " + quoted(d.form->tag()) + " is declared inside #" +
                    (c.negated ? "ifndef " : "ifdef ") + Str(c.name.str()) +
                    ": a view's shape set is one per build, so a contract layer declares "
                    "its shapes outside every #ifdef",
                d.file, d.line));
            break;
        }
    }
    for (const SkippedShape& s : session.skipped_shapes()) {
        if (!in_contract(s.root)) continue;
        errors.push_back(make_error(
            ErrorCode::Refused,
            "a #shape inside an #ifdef branch this build skipped: a view's shape set is one "
            "per build, so a contract layer declares its shapes outside every #ifdef",
            s.file, s.line));
    }
    report.errors = List<Error>({errors.data(), errors.size()});
    return set;
}

Config::Validator validator() {
    return [](const ValidatorStack& stack, const Callback<void(const Error&)>& warn) {
        Set set;
        Report report;
        for (const Ref<Array>& tree : stack.layers) set.add(stack.session, report, tree->file());
        // Only what changed, unless it declares a shape, which may govern any record.
        Scope scope;
        if (const Array* changed = stack.changed) {
            const auto& decls = stack.session.shapes();
            const bool declares = !changed->file().empty() &&
                                  std::any_of(decls.begin(), decls.end(), [&](const ShapeDecl& d) {
                                      return d.root == changed->file();
                                  });
            if (!declares) {
                scope.changed = changed;
                size_t below = 0;
                while (below < stack.layers.size() && stack.layers[below].get() != changed) ++below;
                scope.below = stack.layers.first(below);
            }
        }
        check(stack.root, set, report, &stack.session, scope);
        if (!warn) return;
        for (const Error& e : report.errors) warn(e);
        for (const Error& w : report.warnings) warn(w);
#if defined(BAKER_SHAPE_NO_SCRIPT)
        // Nothing in this build can evaluate a rule: say so once, not at every reload.
        static std::atomic<bool> told{false};
        size_t rules = 0;
        for (const Shape& s : set.shapes()) rules += s.rules.size();
        if (rules != 0 && !told.exchange(true))
            warn(make_error(ErrorCode::Refused,
                            "the shapes hold " + detail::decimal(static_cast<int64_t>(rules)) +
                                " rules, and this build has no baker::script to check them"));
#endif
    };
}

}  // namespace baker::shape
