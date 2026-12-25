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
        return args_[static_cast<size_t>(index)].c_str();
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
using ConCommandCompleteFn = void (*)(const CommandArgs& args,
                                      const std::string& raw_line,
                                      std::vector<std::string>& out_suggestions);

// Auto-registering console command descriptor
struct ConCommandReg {
    const char* name;
    const char* help;
    ConCommandFn fn;
    ConCommandReg(const char* n, const char* h, ConCommandFn f);
};

// Auto-registering console autocomplete callback descriptor
struct ConCommandCompleterReg {
    const char* name;
    ConCommandCompleteFn fn;
    ConCommandCompleterReg(const char* n, ConCommandCompleteFn f);
};

#define HINAWW_CON_COMMAND(name, help)                                     \
    static void hinaww_cmd_##name(const ::hinaww::CommandArgs& args);       \
    static ::hinaww::ConCommandReg hinaww_reg_##name(#name, help,           \
                                                   &hinaww_cmd_##name);    \
    static void hinaww_cmd_##name(const ::hinaww::CommandArgs& args)

#define HINAWW_CON_COMMAND_COMPLETER(name)                                                  \
    static void hinaww_complete_##name(const ::hinaww::CommandArgs& args,                   \
                                       const std::string& raw_line,                         \
                                       std::vector<std::string>& out_suggestions);          \
    static ::hinaww::ConCommandCompleterReg hinaww_compreg_##name(#name,                    \
                                                                  &hinaww_complete_##name); \
    static void hinaww_complete_##name(const ::hinaww::CommandArgs& args,                   \
                                       const std::string& raw_line,                         \
                                       std::vector<std::string>& out_suggestions)

namespace console {

// Console spam mitigation (CS2 SceneSystem shadow atlas allocation spam — enabled by default)
bool is_shadow_atlas_spam_message(const char* msg);
void set_shadow_atlas_spam_filter(bool enabled);
bool shadow_atlas_spam_filter_enabled();
uint64_t shadow_atlas_spam_suppressed_count();

// Bind to CS2 tier0/cvar pointers when loaded
void attach_tier0(void* tier0_handle, void* icvar_ptr);
void register_all_commands();
void unregister_all_commands();

// Autocomplete helpers
struct CompletionContext {
    int active_arg = 0;       // index of the argument currently being typed (>= 1 for subcommands)
    std::string prefix;       // partially typed text of active_arg (empty after trailing space)
    std::string cmd_prefix;   // preserved command line prefix ending in a single space
};

CompletionContext parse_completion_context(const CommandArgs& args, const std::string& raw_line);
void suggest_candidates(const CompletionContext& ctx, int target_arg_idx,
                        const std::vector<std::string>& candidates,
                        std::vector<std::string>& out_suggestions);
std::vector<std::string> complete_local(const std::string& partial_line);
bool query_cs2_autocomplete(const std::string& partial_line, std::vector<std::string>& out_suggestions);
int count_visible_cvar_commands(const char* prefix);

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

#ifdef HINAWW_UNIT_TEST
// Unit-test hooks for exercising Source 2 CUtlVector<CUtlString> ABI growth paths offline
struct Tier0AllocTestHooks {
    void* (*alloc_fn)(size_t) = nullptr;
    void* (*realloc_fn)(void*, size_t) = nullptr;
    void (*free_fn)(void*) = nullptr;
    void (*utlstr_set_fn)(cs2::CUtlString*, const char*) = nullptr;
};
void set_tier0_test_hooks(const Tier0AllocTestHooks* hooks);
void push_s2_suggestions_for_test(cs2::CUtlVectorStr* out, const std::vector<std::string>& items);
#endif

} // namespace console
} // namespace hinaww
