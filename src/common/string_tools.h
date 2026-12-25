#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hinaww {

// Case-insensitive ASCII comparison helpers (matching HLAE's _stricmp semantics)
int stricmp_ascii(const char* a, const char* b);
int strnicmp_ascii(const char* a, const char* b, size_t n);
bool iequals(const char* a, const char* b);
bool iequals(const std::string& a, const char* b);
bool istarts_with(const char* str, const char* prefix);
bool starts_with(const char* str, const char* prefix);
bool ends_with(const char* str, const char* suffix);
bool iends_with(const char* str, const char* suffix);

std::string to_lower_ascii(std::string s);
std::string trim_whitespace(const std::string& s);
std::vector<std::string> split_string(const std::string& s, char delim);
bool string_is_empty(const char* s);
bool string_is_alphas(const char* s);

// Exact 1-to-1 HLAE wildcard matcher: \* is wildcard, \\ is literal backslash.
bool wildcard_match(const char* pattern, const char* text);

// Exact 1-to-1 HLAE RGBA helpers
struct RgbaColor {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t a = 255;
};

uint32_t rgba_to_abgr_u32(const RgbaColor& c);
bool parse_rgba_hex(const std::string& s, uint32_t& out);

// Minimal XML helpers for 100% HLAE-compatible XML read/write (campath, cmd, input mem)
std::string xml_escape(const std::string& s);
std::string xml_unescape(const std::string& s);

struct XmlNode {
    std::string tag;
    std::string text;
    std::vector<std::pair<std::string, std::string>> attrs;
    std::vector<XmlNode> children;

    const std::string* find_attr(const char* name) const;
    const XmlNode* find_child(const char* name) const;
};

bool xml_parse(const std::string& content, XmlNode& out_root);
std::string xml_serialize(const XmlNode& root, bool include_decl = true);

// Filesystem helpers
bool ensure_directories(const std::string& path);
std::string parent_directory(const std::string& path);
std::string normalize_path(const std::string& path);

} // namespace hinaww
