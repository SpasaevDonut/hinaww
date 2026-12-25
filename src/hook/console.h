#pragma once

#include "hook/cs2_sdk.h"

#include <cstdarg>
#include <cstdint>
#include <string>
#include <vector>

namespace hinaww {

// ---------------------------------------------------------------------------
// Command argument wrapper (exact HLAE ICommandArgs / CSubCommandArgs parity)
// ---------------------------------------------------------------------------
class CommandArgs {
public:
    virtual ~CommandArgs() = default;
    virtual int argc() const = 0;
    virtual const char* argv(int index) const = 0;
};

class VecCommandArgs : public CommandArgs {
public:
    explicit VecCommandArgs(std::vector<std::string> args) : args_(std::move(args)) {}
    static VecCommandArgs from_line(const std::string& line);

    int argc() const override { return static_cast<int>(args_.size()); }
    const char* argv(int index) const override {
        if (index < 0 || index >= static_cast<int>(args_.size())) return "";
        return args_[index].c_str();
    }

private:
    std::vector<std::string> args_;
};

class SubCommandArgs : public CommandArgs {
public:
    SubCommandArgs(const CommandArgs& parent, int offset);
    int argc() const override;
    const char* argv(int index) const override;

private:
    const CommandArgs& parent_;
    int offset_;
    std::string prefix_;
};

using ConCommandFn = void (*)(const CommandArgs& args);

// Auto-registering console command descriptor
struct ConCommandReg {
    const char* name;
    const char* help;
    ConCommandFn fn;
    ConCommandReg(const char* n, const char* h, ConCommandFn f);
};

#define HINAWW_CON_COMMAND(name, help)                                     \
    static void hinaww_cmd_##name(const ::hinaww::CommandArgs& args);       \
    static ::hinaww::ConCommandReg hinaww_reg_##name(#name, help,           \
                                                   &hinaww_cmd_##name);    \
    static void hinaww_cmd_##name(const ::hinaww::CommandArgs& args)

namespace console {

// Bind to CS2 tier0/cvar pointers when loaded
void attach_tier0(void* tier0_handle, void* icvar_ptr);
void register_all_commands();
void unregister_all_commands();

// Dispatch a command locally (useful for unit tests and internal calls)
bool dispatch_local(const std::string& command_line);

// Execute a command string inside CS2 engine (or capture in unit tests)
void exec_engine_cmd(const char* cmd);

// Console output (forwards to CS2 tier0 Msg/Warning + optional log file + unit-test sink)
void message(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void warning(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void log_info(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// ConVar helpers (via CCvar vtable)
cs2::ConVarData* find_convar(const char* name);
float get_convar_float(const char* name, float fallback = 0.0f);
int get_convar_int(const char* name, int fallback = 0);
bool get_convar_bool(const char* name, bool fallback = false);
const char* get_convar_string(const char* name, const char* fallback = "");
bool set_convar_float(const char* name, float val);
bool set_convar_int(const char* name, int val);
bool set_convar_bool(const char* name, bool val);
bool set_convar_string(const char* name, const char* val);

// Unhide all hidden/dev ConVars & ConCommands; unlock FCVAR_CHEAT
int unhide_all_cvars();
int unlock_sv_cheats();

// Optional log file & test output capture
void set_log_file(const std::string& path);
void set_test_sink(std::string* sink);

} // namespace console
} // namespace hinaww
