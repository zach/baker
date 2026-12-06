#pragma once

// A small JSON reader for tests that parse Baker's JSON back: objects, arrays, strings (the
// escapes Baker writes), numbers, true, false and null. Test code only; it uses the standard
// library freely.

#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace baker::test {

struct Json {
    enum class Kind { Null, Bool, Number, String, Array, Object };
    Kind kind = Kind::Null;
    bool boolean = false;
    double number = 0;
    std::string string;
    std::vector<Json> array;
    std::map<std::string, Json> object;

    [[nodiscard]] bool is_null() const { return kind == Kind::Null; }
    // The member `key`; a null value if there is none.
    [[nodiscard]] const Json& operator[](const std::string& key) const {
        static const Json none;
        const auto it = object.find(key);
        return it == object.end() ? none : it->second;
    }
    [[nodiscard]] const Json& operator[](size_t i) const { return array.at(i); }
    [[nodiscard]] size_t size() const { return kind == Kind::Array ? array.size() : object.size(); }
    // The elements of an array of strings.
    [[nodiscard]] std::vector<std::string> strings() const {
        std::vector<std::string> out;
        for (const Json& j : array) out.push_back(j.string);
        return out;
    }
    // The first element of an array whose member `key` is the string `value`; null if none.
    [[nodiscard]] const Json* find(const std::string& key, std::string_view value) const {
        for (const Json& j : array)
            if (j[key].string == value) return &j;
        return nullptr;
    }
};

namespace detail_json {

struct Reader {
    std::string_view s;
    size_t i = 0;
    bool ok = true;

    void space() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\t' || s[i] == '\r')) ++i;
    }
    bool take(char c) {
        space();
        if (i < s.size() && s[i] == c) {
            ++i;
            return true;
        }
        return false;
    }
    std::string string() {
        std::string out;
        if (!take('"')) {
            ok = false;
            return out;
        }
        while (i < s.size() && s[i] != '"') {
            char c = s[i++];
            if (c == '\\' && i < s.size()) {
                c = s[i++];
                switch (c) {
                    case 'n': out += '\n'; break;
                    case 't': out += '\t'; break;
                    case 'r': out += '\r'; break;
                    case 'u':
                        out += static_cast<char>(
                            std::strtol(std::string(s.substr(i, 4)).c_str(), nullptr, 16));
                        i += 4;
                        break;
                    default: out += c;
                }
            } else {
                out += c;
            }
        }
        ok = ok && take('"');
        return out;
    }
    Json value() {
        Json j;
        space();
        if (i >= s.size()) {
            ok = false;
        } else if (s[i] == '{') {
            ++i;
            j.kind = Json::Kind::Object;
            if (!take('}')) {
                do {
                    std::string key = string();
                    if (!take(':')) ok = false;
                    j.object[key] = value();
                } while (ok && take(','));
                ok = ok && take('}');
            }
        } else if (s[i] == '[') {
            ++i;
            j.kind = Json::Kind::Array;
            if (!take(']')) {
                do j.array.push_back(value());
                while (ok && take(','));
                ok = ok && take(']');
            }
        } else if (s[i] == '"') {
            j.kind = Json::Kind::String;
            j.string = string();
        } else if (s.substr(i, 4) == "true" || s.substr(i, 5) == "false") {
            j.kind = Json::Kind::Bool;
            j.boolean = s[i] == 't';
            i += j.boolean ? 4 : 5;
        } else if (s.substr(i, 4) == "null") {
            i += 4;
        } else {
            j.kind = Json::Kind::Number;
            char* end = nullptr;
            const std::string rest(s.substr(i, 64));
            j.number = std::strtod(rest.c_str(), &end);
            if (end == rest.c_str()) ok = false;
            i += static_cast<size_t>(end - rest.c_str());
        }
        return j;
    }
};

}  // namespace detail_json

// The JSON document `text`, or nothing if it does not parse whole.
inline std::optional<Json> parse_json(std::string_view text) {
    detail_json::Reader r{text};
    Json j = r.value();
    r.space();
    if (!r.ok || r.i != text.size()) return std::nullopt;
    return j;
}

}  // namespace baker::test
