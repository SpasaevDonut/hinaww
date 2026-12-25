#include "common/string_tools.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <sstream>

namespace hinaww {

int stricmp_ascii(const char* a, const char* b) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && *b) {
        int ca = std::tolower(static_cast<unsigned char>(*a));
        int cb = std::tolower(static_cast<unsigned char>(*b));
        if (ca != cb) return ca - cb;
        ++a;
        ++b;
    }
    return std::tolower(static_cast<unsigned char>(*a)) -
           std::tolower(static_cast<unsigned char>(*b));
}

int strnicmp_ascii(const char* a, const char* b, size_t n) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    for (size_t i = 0; i < n; ++i) {
        int ca = std::tolower(static_cast<unsigned char>(a[i]));
        int cb = std::tolower(static_cast<unsigned char>(b[i]));
        if (ca != cb || ca == 0) return ca - cb;
    }
    return 0;
}

bool iequals(const char* a, const char* b) {
    return stricmp_ascii(a, b) == 0;
}

bool iequals(const std::string& a, const char* b) {
    return stricmp_ascii(a.c_str(), b) == 0;
}

bool istarts_with(const char* str, const char* prefix) {
    if (!str || !prefix) return false;
    return strnicmp_ascii(str, prefix, std::strlen(prefix)) == 0;
}

bool starts_with(const char* str, const char* prefix) {
    if (!str || !prefix) return false;
    return std::strncmp(str, prefix, std::strlen(prefix)) == 0;
}

bool ends_with(const char* str, const char* suffix) {
    if (!str || !suffix) return false;
    size_t slen = std::strlen(str);
    size_t suflen = std::strlen(suffix);
    if (suflen > slen) return false;
    return std::memcmp(str + slen - suflen, suffix, suflen) == 0;
}

bool iends_with(const char* str, const char* suffix) {
    if (!str || !suffix) return false;
    size_t slen = std::strlen(str);
    size_t suflen = std::strlen(suffix);
    if (suflen > slen) return false;
    return strnicmp_ascii(str + slen - suflen, suffix, suflen) == 0;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim_whitespace(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::vector<std::string> split_string(const std::string& s, char delim) {
    std::vector<std::string> out;
    std::string item;
    std::istringstream iss(s);
    while (std::getline(iss, item, delim)) {
        out.push_back(item);
    }
    return out;
}

bool string_is_empty(const char* s) {
    return !s || *s == '\0';
}

bool string_is_alphas(const char* s) {
    if (!s || *s == '\0') return false;
    for (; *s; ++s) {
        if (!std::isalpha(static_cast<unsigned char>(*s))) return false;
    }
    return true;
}

// Matches HLAE's StringWildCard1Matched: \* is any sequence, \\ is literal '\'
static bool wildcard_match_impl(const char* p, const char* t) {
    while (*p) {
        if (p[0] == '\\') {
            if (p[1] == '*') {
                p += 2;
                if (*p == '\0') return true;
                while (*t) {
                    if (wildcard_match_impl(p, t)) return true;
                    ++t;
                }
                return wildcard_match_impl(p, t);
            } else if (p[1] == '\\') {
                if (*t != '\\') return false;
                p += 2;
                ++t;
                continue;
            }
        }
        if (*t == '\0') return false;
        if (std::tolower(static_cast<unsigned char>(*p)) !=
            std::tolower(static_cast<unsigned char>(*t))) {
            return false;
        }
        ++p;
        ++t;
    }
    return *t == '\0';
}

bool wildcard_match(const char* pattern, const char* text) {
    if (!pattern || !text) return false;
    return wildcard_match_impl(pattern, text);
}

uint32_t rgba_to_abgr_u32(const RgbaColor& c) {
    return (static_cast<uint32_t>(c.a) << 24) |
           (static_cast<uint32_t>(c.b) << 16) |
           (static_cast<uint32_t>(c.g) << 8) |
           static_cast<uint32_t>(c.r);
}

bool parse_rgba_hex(const std::string& s, uint32_t& out) {
    std::istringstream iss(s);
    int r = 0, g = 0, b = 0, a = 255;
    if (!(iss >> r >> g >> b >> a)) return false;
    RgbaColor c{
        static_cast<uint8_t>(std::clamp(r, 0, 255)),
        static_cast<uint8_t>(std::clamp(g, 0, 255)),
        static_cast<uint8_t>(std::clamp(b, 0, 255)),
        static_cast<uint8_t>(std::clamp(a, 0, 255)),
    };
    out = rgba_to_abgr_u32(c);
    return true;
}

std::string xml_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::string xml_unescape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            auto semi = s.find(';', i + 1);
            if (semi != std::string::npos) {
                std::string ent = s.substr(i + 1, semi - i - 1);
                if (ent == "amp") { out.push_back('&'); i = semi; continue; }
                if (ent == "lt") { out.push_back('<'); i = semi; continue; }
                if (ent == "gt") { out.push_back('>'); i = semi; continue; }
                if (ent == "quot") { out.push_back('"'); i = semi; continue; }
                if (ent == "apos") { out.push_back('\''); i = semi; continue; }
                if (!ent.empty() && ent[0] == '#') {
                    int code = (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X'))
                        ? std::stoi(ent.substr(2), nullptr, 16)
                        : std::stoi(ent.substr(1), nullptr, 10);
                    out.push_back(static_cast<char>(code));
                    i = semi;
                    continue;
                }
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

const std::string* XmlNode::find_attr(const char* name) const {
    for (const auto& kv : attrs) {
        if (kv.first == name) return &kv.second;
    }
    return nullptr;
}

const XmlNode* XmlNode::find_child(const char* name) const {
    for (const auto& ch : children) {
        if (ch.tag == name) return &ch;
    }
    return nullptr;
}

namespace {

struct XmlParser {
    const std::string& src;
    size_t pos = 0;

    void skip_ws() {
        while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) ++pos;
    }

    void skip_misc() {
        while (pos < src.size()) {
            skip_ws();
            if (pos + 2 <= src.size() && src[pos] == '<' && src[pos + 1] == '?') {
                auto end = src.find("?>", pos + 2);
                if (end == std::string::npos) { pos = src.size(); return; }
                pos = end + 2;
            } else if (pos + 4 <= src.size() && src.compare(pos, 4, "<!--") == 0) {
                auto end = src.find("-->", pos + 4);
                if (end == std::string::npos) { pos = src.size(); return; }
                pos = end + 3;
            } else {
                break;
            }
        }
    }

    std::string parse_name() {
        size_t start = pos;
        while (pos < src.size()) {
            unsigned char c = static_cast<unsigned char>(src[pos]);
            if (std::isalnum(c) || c == '_' || c == '-' || c == ':' || c == '.') {
                ++pos;
            } else {
                break;
            }
        }
        return src.substr(start, pos - start);
    }

    bool parse_element(XmlNode& node) {
        skip_misc();
        if (pos >= src.size() || src[pos] != '<') return false;
        if (pos + 1 < src.size() && src[pos + 1] == '/') return false;
        ++pos; // '<'

        node.tag = parse_name();
        if (node.tag.empty()) return false;

        // Parse attributes
        while (pos < src.size()) {
            skip_ws();
            if (pos >= src.size()) return false;
            if (src[pos] == '/' && pos + 1 < src.size() && src[pos + 1] == '>') {
                pos += 2;
                return true;
            }
            if (src[pos] == '>') {
                ++pos;
                break;
            }
            std::string attr_name = parse_name();
            if (attr_name.empty()) return false;
            skip_ws();
            if (pos >= src.size() || src[pos] != '=') return false;
            ++pos;
            skip_ws();
            if (pos >= src.size() || (src[pos] != '"' && src[pos] != '\'')) return false;
            char quote = src[pos++];
            size_t vstart = pos;
            while (pos < src.size() && src[pos] != quote) ++pos;
            if (pos >= src.size()) return false;
            std::string attr_val = xml_unescape(src.substr(vstart, pos - vstart));
            ++pos; // closing quote
            node.attrs.emplace_back(std::move(attr_name), std::move(attr_val));
        }

        // Parse children / text until matching </tag>
        while (pos < src.size()) {
            if (src[pos] == '<') {
                if (pos + 1 < src.size() && src[pos + 1] == '/') {
                    pos += 2;
                    std::string close_tag = parse_name();
                    skip_ws();
                    if (pos >= src.size() || src[pos] != '>') return false;
                    ++pos;
                    return close_tag == node.tag;
                } else if (pos + 4 <= src.size() && src.compare(pos, 4, "<!--") == 0) {
                    auto end = src.find("-->", pos + 4);
                    if (end == std::string::npos) return false;
                    pos = end + 3;
                } else if (pos + 9 <= src.size() && src.compare(pos, 9, "<![CDATA[") == 0) {
                    auto end = src.find("]]>", pos + 9);
                    if (end == std::string::npos) return false;
                    node.text += src.substr(pos + 9, end - (pos + 9));
                    pos = end + 3;
                } else {
                    XmlNode child;
                    if (!parse_element(child)) return false;
                    node.children.push_back(std::move(child));
                }
            } else {
                size_t tstart = pos;
                while (pos < src.size() && src[pos] != '<') ++pos;
                std::string chunk = src.substr(tstart, pos - tstart);
                if (!node.children.empty()) {
                    // Ignore pure indentation whitespace between sibling elements
                    if (!trim_whitespace(chunk).empty()) {
                        node.text += xml_unescape(chunk);
                    }
                } else {
                    node.text += xml_unescape(chunk);
                }
            }
        }
        return false;
    }
};

void serialize_node(const XmlNode& node, std::string& out, int depth) {
    for (int i = 0; i < depth; ++i) out.push_back('\t');
    out.push_back('<');
    out += node.tag;
    for (const auto& kv : node.attrs) {
        out.push_back(' ');
        out += kv.first;
        out += "=\"";
        out += xml_escape(kv.second);
        out.push_back('"');
    }
    if (node.children.empty() && node.text.empty()) {
        out += "/>\n";
        return;
    }
    out.push_back('>');
    if (!node.children.empty()) {
        out.push_back('\n');
        for (const auto& ch : node.children) {
            serialize_node(ch, out, depth + 1);
        }
        for (int i = 0; i < depth; ++i) out.push_back('\t');
    } else {
        out += xml_escape(node.text);
    }
    out += "</";
    out += node.tag;
    out += ">\n";
}

} // namespace

bool xml_parse(const std::string& content, XmlNode& out_root) {
    // Strip UTF-8 BOM if present
    size_t start = 0;
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
        start = 3;
    }
    XmlParser parser{content, start};
    out_root = XmlNode{};
    return parser.parse_element(out_root);
}

std::string xml_serialize(const XmlNode& root, bool include_decl) {
    std::string out;
    if (include_decl) {
        out += "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
    }
    serialize_node(root, out, 0);
    return out;
}

bool ensure_directories(const std::string& path) {
    if (path.empty()) return true;
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}

std::string parent_directory(const std::string& path) {
    std::filesystem::path p(path);
    return p.parent_path().string();
}

std::string normalize_path(const std::string& path) {
    std::string out = path;
    for (char& c : out) {
        if (c == '\\') c = '/';
    }
    return out;
}

} // namespace hinaww
