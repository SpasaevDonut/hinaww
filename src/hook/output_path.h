#pragma once

#include "hook/console.h"

#include <cstdint>
#include <map>
#include <string>

namespace hinaww {

enum OutputPathVariable : unsigned {
    OPV_None = 0,
    OPV_RecordPath = 1u << 0,
    OPV_Take = 1u << 1,
    OPV_TakeNumber = 1u << 2,
    OPV_Tick = 1u << 3,
    OPV_Time = 1u << 4,
    OPV_StreamName = 1u << 5,
    OPV_StreamPath = 1u << 6,
    OPV_SettingName = 1u << 7,
    OPV_SequenceNr = 1u << 8,
    OPV_Ext = 1u << 9,
    OPV_EntityIndex = 1u << 10,
};

class OutputPathValues {
public:
    void set_string(OutputPathVariable var, const std::string& val);
    void set_number(OutputPathVariable var, long long val);
    void set_template(OutputPathVariable var, const std::string& val);

    std::string expand(const std::string& tmpl, unsigned keep_unset = 0, unsigned* out_unset = nullptr) const;

private:
    enum class ValueType { String, Number, Template };
    struct Value {
        ValueType type = ValueType::String;
        std::string str;
        long long num = 0;
    };

    void expand_impl(const std::string& tmpl, unsigned keep_unset, unsigned expanding,
                     unsigned& out_unset, std::string& out_result) const;

    std::map<OutputPathVariable, Value> values_;
};

bool output_path_validate(const char* value, unsigned allowed_vars, unsigned required_vars, std::string& out_error);
std::string output_path_escape(const std::string& value);
unsigned output_path_get_variables(const std::string& value);
std::string output_path_variable_names(unsigned variables);
long long output_path_find_max_take_number(const std::string& value);

class OutputPathSetting {
public:
    OutputPathSetting(const char* default_value, unsigned allowed_vars, unsigned required_vars = 0);

    const std::string& get() const { return value_; }
    const std::string& default_value() const { return default_value_; }
    bool set(const char* value);
    void reset() { value_ = default_value_; }
    void console(const CommandArgs& args, const char* description);

private:
    std::string default_value_;
    std::string value_;
    unsigned allowed_vars_;
    unsigned required_vars_;
};

} // namespace hinaww
