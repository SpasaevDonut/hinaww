#include "hook/output_path.h"
#include "common/string_tools.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <regex>
#include <vector>

namespace hinaww {

namespace {

struct VarInfo {
    OutputPathVariable var;
    const char* name;
    int default_width;
};

constexpr VarInfo kVariables[] = {
    {OPV_RecordPath, "RECORD_PATH", -1},
    {OPV_Take, "TAKE", -1},
    {OPV_TakeNumber, "TAKE_NUMBER", 4},
    {OPV_Tick, "TICK", 0},
    {OPV_Time, "TIME", -1},
    {OPV_StreamName, "STREAM_NAME", -1},
    {OPV_StreamPath, "STREAM_PATH", -1},
    {OPV_SettingName, "SETTING_NAME", -1},
    {OPV_SequenceNr, "SEQUENCE_NR", 5},
    {OPV_Ext, "EXT", -1},
    {OPV_EntityIndex, "ENTITY_INDEX", 0},
};

constexpr int kMaxWidth = 20;

const VarInfo* find_var(const std::string& name) {
    for (const auto& info : kVariables) {
        if (iequals(info.name, name.c_str())) return &info;
    }
    return nullptr;
}

struct Token {
    const VarInfo* var = nullptr;
    std::string text;
    int width = -1;
};

bool parse_template(const std::string& value, std::vector<Token>& out_tokens, std::string& out_error) {
    std::string literal;
    auto flush = [&]() {
        if (!literal.empty()) {
            out_tokens.push_back(Token{nullptr, literal, -1});
            literal.clear();
        }
    };

    size_t i = 0;
    const size_t n = value.size();
    while (i < n) {
        char c = value[i];
        if (c == '{') {
            if (i + 1 < n && value[i + 1] == '{') {
                literal.push_back('{');
                i += 2;
                continue;
            }
            size_t end = value.find('}', i + 1);
            if (end == std::string::npos) {
                out_error = "Missing } for { at position " + std::to_string(i) + ", use {{ for a literal {.";
                return false;
            }
            std::string content = value.substr(i + 1, end - i - 1);
            std::string name = content;
            int width = -1;
            size_t colon = content.find(':');
            if (colon != std::string::npos) {
                name = content.substr(0, colon);
                std::string wtxt = content.substr(colon + 1);
                bool wok = !wtxt.empty() && wtxt.size() <= 2;
                for (char d : wtxt) {
                    if (d < '0' || d > '9') wok = false;
                }
                if (wok) {
                    width = std::atoi(wtxt.c_str());
                    wok = (width <= kMaxWidth);
                }
                if (!wok) {
                    out_error = "Invalid width in {" + content + "}, must be 0 to " + std::to_string(kMaxWidth) + ".";
                    return false;
                }
            }
            const VarInfo* info = find_var(name);
            if (!info) {
                out_error = "Unknown variable {" + content + "}.";
                return false;
            }
            if (width != -1 && info->default_width < 0) {
                out_error = std::string("Variable {") + info->name + "} does not support a width.";
                return false;
            }
            flush();
            out_tokens.push_back(Token{info, {}, width});
            i = end + 1;
        } else if (c == '}') {
            if (i + 1 < n && value[i + 1] == '}') {
                literal.push_back('}');
                i += 2;
                continue;
            }
            out_error = "Unexpected } at position " + std::to_string(i) + ", use }} for a literal }.";
            return false;
        } else {
            literal.push_back(c);
            ++i;
        }
    }
    flush();
    return true;
}

void append_escaped(std::string& out, const std::string& value) {
    for (char c : value) {
        if (c == '{' || c == '}') out.push_back(c);
        out.push_back(c);
    }
}

void append_var(std::string& out, const Token& tok) {
    out.push_back('{');
    out += tok.var->name;
    if (tok.width >= 0) {
        out.push_back(':');
        out += std::to_string(tok.width);
    }
    out.push_back('}');
}

std::string format_number(long long value, int width) {
    bool neg = value < 0;
    unsigned long long mag = neg ? (0ull - static_cast<unsigned long long>(value))
                                 : static_cast<unsigned long long>(value);
    std::string digits = std::to_string(mag);
    if (width > 0 && digits.size() < static_cast<size_t>(width)) {
        digits.insert(0, static_cast<size_t>(width) - digits.size(), '0');
    }
    if (neg) digits.insert(0, 1, '-');
    return digits;
}

bool is_sep(char c) { return c == '/' || c == '\\'; }

} // namespace

void OutputPathValues::set_string(OutputPathVariable var, const std::string& val) {
    values_[var] = Value{ValueType::String, val, 0};
}

void OutputPathValues::set_number(OutputPathVariable var, long long val) {
    values_[var] = Value{ValueType::Number, {}, val};
}

void OutputPathValues::set_template(OutputPathVariable var, const std::string& val) {
    values_[var] = Value{ValueType::Template, val, 0};
}

std::string OutputPathValues::expand(const std::string& tmpl, unsigned keep_unset, unsigned* out_unset) const {
    std::string result;
    unsigned unset = 0;
    expand_impl(tmpl, keep_unset, 0, unset, result);
    if (out_unset) *out_unset = unset;
    return normalize_path(result);
}

void OutputPathValues::expand_impl(const std::string& tmpl, unsigned keep_unset, unsigned expanding,
                                   unsigned& out_unset, std::string& out_result) const {
    const bool escape = (keep_unset != 0);
    std::vector<Token> tokens;
    std::string err;
    if (!parse_template(tmpl, tokens, err)) {
        if (escape) append_escaped(out_result, tmpl);
        else out_result += tmpl;
        return;
    }

    for (const auto& tok : tokens) {
        if (!tok.var) {
            if (escape) append_escaped(out_result, tok.text);
            else out_result += tok.text;
            continue;
        }
        OutputPathVariable v = tok.var->var;
        auto it = values_.find(v);
        if (it == values_.end() || (expanding & v)) {
            out_unset |= v;
            if (keep_unset & v) append_var(out_result, tok);
            continue;
        }
        const Value& val = it->second;
        switch (val.type) {
            case ValueType::String:
                if (escape) append_escaped(out_result, val.str);
                else out_result += val.str;
                break;
            case ValueType::Number:
                out_result += format_number(val.num, tok.width >= 0 ? tok.width : std::max(0, tok.var->default_width));
                break;
            case ValueType::Template:
                expand_impl(val.str, keep_unset, expanding | v, out_unset, out_result);
                break;
        }
    }
}

bool output_path_validate(const char* value, unsigned allowed_vars, unsigned required_vars, std::string& out_error) {
    if (!value) {
        out_error = "Empty template.";
        return false;
    }
    std::vector<Token> tokens;
    if (!parse_template(value, tokens, out_error)) return false;

    unsigned used = 0;
    for (const auto& tok : tokens) {
        if (tok.var) used |= tok.var->var;
    }
    if (unsigned not_allowed = used & ~allowed_vars) {
        out_error = "Variables not allowed here: " + output_path_variable_names(not_allowed);
        return false;
    }
    if (unsigned missing = required_vars & ~used) {
        out_error = "Missing required variables: " + output_path_variable_names(missing);
        return false;
    }
    return true;
}

std::string output_path_escape(const std::string& value) {
    std::string out;
    append_escaped(out, value);
    return out;
}

unsigned output_path_get_variables(const std::string& value) {
    std::vector<Token> tokens;
    std::string err;
    if (!parse_template(value, tokens, err)) return 0;
    unsigned res = 0;
    for (const auto& tok : tokens) {
        if (tok.var) res |= tok.var->var;
    }
    return res;
}

std::string output_path_variable_names(unsigned variables) {
    std::string out;
    for (const auto& info : kVariables) {
        if ((variables & info.var) == 0) continue;
        if (!out.empty()) out.push_back(' ');
        out.push_back('{');
        out += info.name;
        out.push_back('}');
    }
    return out;
}

long long output_path_find_max_take_number(const std::string& value) {
    std::vector<Token> tokens;
    std::string err;
    if (!parse_template(value, tokens, err)) return -1;

    struct Elem {
        char ch;
        OutputPathVariable var;
    };
    std::vector<Elem> elems;
    for (const auto& tok : tokens) {
        if (!tok.var) {
            for (char c : tok.text) elems.push_back({c, OPV_None});
        } else {
            elems.push_back({'\0', tok.var->var});
        }
    }

    size_t take_idx = 0;
    while (take_idx < elems.size() && elems[take_idx].var != OPV_TakeNumber) ++take_idx;
    if (take_idx >= elems.size()) return -1;

    size_t comp_begin = 0;
    for (size_t i = 0; i < take_idx; ++i) {
        if (elems[i].var == OPV_None && is_sep(elems[i].ch)) comp_begin = i + 1;
    }
    size_t comp_end = elems.size();
    for (size_t i = take_idx + 1; i < elems.size(); ++i) {
        if (elems[i].var == OPV_None && is_sep(elems[i].ch)) {
            comp_end = i;
            break;
        }
    }

    std::string dir;
    for (size_t i = 0; i < comp_begin; ++i) {
        if (elems[i].var != OPV_None) return -1;
        dir.push_back(elems[i].ch == '\\' ? '/' : elems[i].ch);
    }
    if (dir.empty()) dir = ".";

    std::string pattern;
    bool first_take = true;
    for (size_t i = comp_begin; i < comp_end; ++i) {
        if (elems[i].var == OPV_None) {
            if (std::strchr("\\^$.|?*+()[]{}", elems[i].ch)) pattern.push_back('\\');
            pattern.push_back(elems[i].ch);
        } else if (elems[i].var == OPV_TakeNumber) {
            pattern += first_take ? "(\\d+)" : "\\d+";
            first_take = false;
        } else {
            pattern += ".*";
        }
    }

    std::regex rx;
    try {
        rx.assign(pattern, std::regex_constants::ECMAScript | std::regex_constants::icase);
    } catch (const std::regex_error&) {
        return -1;
    }

    DIR* d = opendir(dir.c_str());
    if (!d) return -1;

    long long max_num = -1;
    while (struct dirent* ent = readdir(d)) {
        std::string name(ent->d_name);
        if (name == "." || name == "..") continue;
        std::smatch m;
        if (std::regex_match(name, m, rx) && m.size() >= 2) {
            std::string digits = m[1].str();
            if (digits.size() <= 15) {
                long long num = std::strtoll(digits.c_str(), nullptr, 10);
                if (num > max_num) max_num = num;
            }
        }
    }
    closedir(d);
    return max_num;
}

OutputPathSetting::OutputPathSetting(const char* default_value, unsigned allowed_vars, unsigned required_vars)
    : default_value_(default_value), value_(default_value),
      allowed_vars_(allowed_vars), required_vars_(required_vars) {}

bool OutputPathSetting::set(const char* value) {
    std::string err;
    if (!output_path_validate(value, allowed_vars_, required_vars_, err)) {
        console::warning("AFXERROR: Invalid path template \"%s\": %s\n", value ? value : "", err.c_str());
        return false;
    }
    value_ = value;
    return true;
}

void OutputPathSetting::console(const CommandArgs& args, const char* description) {
    int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc == 2) {
        const char* arg1 = args.argv(1);
        if (iequals(arg1, "default")) value_ = default_value_;
        else set(arg1);
        return;
    } else if (argc > 2) {
        console::warning("AFXERROR: Too many arguments, put the path template in quotes.\n");
        return;
    }
    console::message(
        "%s default|\"<pathTemplate>\" - %s\n"
        "Variables: %s\n",
        arg0, description, output_path_variable_names(allowed_vars_).c_str());
    if (required_vars_) {
        console::message("Required variables: %s\n", output_path_variable_names(required_vars_).c_str());
    }
    console::message(
        "Numeric variables take an optional zero-padding width, e.g. {TAKE_NUMBER:4}, use {{ for { and }} for }.\n"
        "Default value: \"%s\"\n"
        "Current value: \"%s\"\n",
        default_value_.c_str(), value_.c_str());
}

} // namespace hinaww
