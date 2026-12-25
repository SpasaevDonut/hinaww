#include "hook/console.h"
#include "hook/cs2_sdk.h"
#include "common/string_tools.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <mutex>

namespace hinaww {

#ifndef HINAWW_UNIT_TEST
extern cs2::EngineClientWrap g_engine_client;
#endif

// ---------------------------------------------------------------------------
// Exact Source 2 CS2 ABI structs for CCvar::RegisterConCommand & CCommand
// ---------------------------------------------------------------------------
namespace {

template <typename T, size_t MAX_SIZE>
struct S2UtlVectorFixedGrowable {
    int m_Size;
    int m_Pad;
    T* m_pMemory;
    int m_nAllocationCount;
    int m_nGrowSize;
    T m_pFixedMemory[MAX_SIZE];

    int count() const { return m_Size; }
    const T* base() const { return m_pMemory; }
};

struct S2CCommand {
    int m_nArgv0Size;
    int m_Pad;
    S2UtlVectorFixedGrowable<char, 512> m_ArgSBuffer;
    S2UtlVectorFixedGrowable<char, 512> m_ArgvBuffer;
    S2UtlVectorFixedGrowable<char*, 64> m_Args;
};

struct S2ConVarHandle {
    uint32_t value = 0xFFFFFFFFu;
    uint32_t pad = 0;
    bool is_valid() const { return value != 0xFFFFFFFFu; }
};

struct S2CvarIterator {
    size_t index = static_cast<uint16_t>(-1);
    bool is_valid() const { return index != static_cast<uint16_t>(-1); }
};

class S2CommandArgsWrap : public CommandArgs {
public:
    explicit S2CommandArgsWrap(const S2CCommand* cmd) : cmd_(cmd) {}
    int argc() const override {
        return cmd_ ? cmd_->m_Args.count() : 0;
    }
    const char* argv(int index) const override {
        if (!cmd_ || index < 0 || index >= cmd_->m_Args.count()) return "";
        const char* const* base = cmd_->m_Args.base();
        return (base && base[index]) ? base[index] : "";
    }
private:
    const S2CCommand* cmd_;
};

class IS2CommandCallback {
public:
    virtual void CommandCallback(void* ctx, S2CCommand* args) = 0;
};

struct S2CCmd {
    const char* m_pszName = nullptr;
    const char* m_pszHelpString = nullptr;
    int64_t m_nFlags = 0;
    IS2CommandCallback* m_pCommandCallback = nullptr;
    size_t m_Unknown32 = 0x0101;
    size_t m_Unknown40 = 0;
    size_t m_Unknown48 = 0x01;
    S2CvarIterator m_NextCommand;
};

class S2CmdBridge : public IS2CommandCallback {
public:
    explicit S2CmdBridge(ConCommandFn fn) : fn_(fn) {}
    void CommandCallback(void* /*ctx*/, S2CCommand* args) override {
        if (fn_ && args) {
            S2CommandArgsWrap wrap(args);
            fn_(wrap);
        }
    }
private:
    ConCommandFn fn_;
};

struct RegisteredCmd {
    ConCommandReg* reg = nullptr;
    std::unique_ptr<S2CmdBridge> bridge;
    std::unique_ptr<S2CCmd> ccmd;
    S2CvarIterator handle;
    bool registered = false;
};

using Tier0MsgFn = void (*)(const char*, ...);

void* g_icvar = nullptr;
Tier0MsgFn g_tier0_msg = nullptr;
Tier0MsgFn g_tier0_warning = nullptr;
FILE* g_log_fp = nullptr;
std::string* g_test_sink = nullptr;
std::mutex g_log_mutex;
bool g_commands_registered = false;

std::vector<ConCommandReg*>& pending_regs() {
    static std::vector<ConCommandReg*> v;
    return v;
}

std::vector<RegisteredCmd>& active_cmds() {
    static std::vector<RegisteredCmd> v;
    return v;
}

void write_log_line(const char* prefix, const char* text) {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    if (g_test_sink) {
        g_test_sink->append(text);
    }
    if (g_log_fp) {
        if (prefix && *prefix) std::fputs(prefix, g_log_fp);
        std::fputs(text, g_log_fp);
        std::fflush(g_log_fp);
    }
}

void register_one_command(RegisteredCmd& item) {
    if (!g_icvar || item.registered || !item.reg) return;
    item.bridge = std::make_unique<S2CmdBridge>(item.reg->fn);
    item.ccmd = std::make_unique<S2CCmd>();
    item.ccmd->m_pszName = item.reg->name;
    item.ccmd->m_pszHelpString = item.reg->help;
    item.ccmd->m_nFlags = 0;
    item.ccmd->m_pCommandCallback = item.bridge.get();

    void** vt = *reinterpret_cast<void***>(g_icvar);
    auto fn_reg = reinterpret_cast<S2CvarIterator (*)(void*, S2CCmd*, int64_t)>(
        vt[cs2::vidx::CCvar_RegisterConCommand]);
    item.handle = fn_reg(g_icvar, item.ccmd.get(), 0);
    item.registered = true;
}

} // namespace

// ---------------------------------------------------------------------------
// CommandArgs helpers
// ---------------------------------------------------------------------------
VecCommandArgs VecCommandArgs::from_line(const std::string& line) {
    std::vector<std::string> tokens;
    size_t i = 0;
    const size_t n = line.size();
    while (i < n) {
        while (i < n && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
        if (i >= n) break;
        std::string tok;
        if (line[i] == '"') {
            ++i;
            while (i < n && line[i] != '"') {
                tok.push_back(line[i++]);
            }
            if (i < n && line[i] == '"') ++i;
        } else {
            while (i < n && !std::isspace(static_cast<unsigned char>(line[i]))) {
                tok.push_back(line[i++]);
            }
        }
        tokens.push_back(std::move(tok));
    }
    return VecCommandArgs(std::move(tokens));
}

SubCommandArgs::SubCommandArgs(const CommandArgs& parent, int offset)
    : parent_(parent), offset_(offset) {
    for (int i = 0; i < offset && i < parent.argc(); ++i) {
        if (!prefix_.empty()) prefix_.push_back(' ');
        prefix_ += parent.argv(i);
    }
}

int SubCommandArgs::argc() const {
    int p = parent_.argc();
    if (p <= offset_) return 1;
    return 1 + (p - offset_);
}

const char* SubCommandArgs::argv(int index) const {
    if (index == 0) return prefix_.c_str();
    if (index < 0 || index >= argc()) return "";
    return parent_.argv(offset_ + index - 1);
}

ConCommandReg::ConCommandReg(const char* n, const char* h, ConCommandFn f)
    : name(n), help(h), fn(f) {
    pending_regs().push_back(this);
}

// ---------------------------------------------------------------------------
// console namespace
// ---------------------------------------------------------------------------
namespace console {

void attach_tier0(void* tier0_handle, void* icvar_ptr) {
    if (tier0_handle) {
        g_tier0_msg = reinterpret_cast<Tier0MsgFn>(dlsym(tier0_handle, "Msg"));
        g_tier0_warning = reinterpret_cast<Tier0MsgFn>(dlsym(tier0_handle, "Warning"));
    }
    if (icvar_ptr) {
        g_icvar = icvar_ptr;
    }
}

void register_all_commands() {
    if (g_commands_registered || !g_icvar) return;
    g_commands_registered = true;
    for (auto* reg : pending_regs()) {
        RegisteredCmd item;
        item.reg = reg;
        register_one_command(item);
        active_cmds().push_back(std::move(item));
    }
    log_info("Registered %zu mirv_* console commands\n", active_cmds().size());
}

void unregister_all_commands() {
    if (!g_commands_registered || !g_icvar) return;
    void** vt = *reinterpret_cast<void***>(g_icvar);
    auto fn_unreg = reinterpret_cast<void (*)(void*, size_t)>(
        vt[cs2::vidx::CCvar_UnregisterConCommand]);
    for (auto& item : active_cmds()) {
        if (item.registered && item.handle.is_valid()) {
            fn_unreg(g_icvar, item.handle.index);
        }
    }
    active_cmds().clear();
    g_commands_registered = false;
}

bool dispatch_local(const std::string& command_line) {
    VecCommandArgs args = VecCommandArgs::from_line(command_line);
    if (args.argc() < 1) return false;
    const char* name = args.argv(0);
    for (auto* reg : pending_regs()) {
        if (iequals(reg->name, name)) {
            reg->fn(args);
            return true;
        }
    }
    return false;
}

void exec_engine_cmd(const char* cmd) {
    if (!cmd || !*cmd) return;
#ifndef HINAWW_UNIT_TEST
    if (g_engine_client) {
        g_engine_client.execute_client_cmd(0, cmd, true);
        return;
    }
#endif
    dispatch_local(cmd);
}

void message(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (g_tier0_msg) {
        g_tier0_msg("%s", buf);
    }
    write_log_line(nullptr, buf);
}

void warning(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (g_tier0_warning) {
        g_tier0_warning("%s", buf);
    } else if (g_tier0_msg) {
        g_tier0_msg("%s", buf);
    }
    write_log_line("[WARN] ", buf);
}

void log_info(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    write_log_line("[hinaww] ", buf);
}

cs2::ConVarData* find_convar(const char* name) {
    if (!g_icvar || !name) return nullptr;
    void** vt = *reinterpret_cast<void***>(g_icvar);
    auto fn_find = reinterpret_cast<S2ConVarHandle (*)(void*, const char*, bool)>(
        vt[cs2::vidx::CCvar_FindConVar]);
    auto fn_get = reinterpret_cast<cs2::ConVarData* (*)(void*, size_t)>(
        vt[cs2::vidx::CCvar_GetCvar]);
    S2ConVarHandle h = fn_find(g_icvar, name, false);
    if (!h.is_valid()) return nullptr;
    return fn_get(g_icvar, h.value);
}

static void notify_convar_changed(const char* name, const cs2::CVValue_t& new_val, const cs2::CVValue_t& old_val) {
    if (!g_icvar || !name) return;
    void** vt = *reinterpret_cast<void***>(g_icvar);
    auto fn_find = reinterpret_cast<S2ConVarHandle (*)(void*, const char*, bool)>(
        vt[cs2::vidx::CCvar_FindConVar]);
    S2ConVarHandle h = fn_find(g_icvar, name, false);
    if (!h.is_valid()) return;
    auto fn_cb = reinterpret_cast<void (*)(void*, S2ConVarHandle, int, const cs2::CVValue_t*, const cs2::CVValue_t*, void*)>(
        vt[cs2::vidx::CCvar_CallChangeCallback]);
    fn_cb(g_icvar, h, 0, &new_val, &old_val, nullptr);
}

float get_convar_float(const char* name, float fallback) {
    auto* cv = find_convar(name);
    if (!cv) return fallback;
    if (cv->m_eVarType == cs2::EConVarType::Float32) return cv->m_Value.m_flValue;
    if (cv->m_eVarType == cs2::EConVarType::Float64) return static_cast<float>(cv->m_Value.m_dbValue);
    if (cv->m_eVarType == cs2::EConVarType::Int32) return static_cast<float>(cv->m_Value.m_i32Value);
    return fallback;
}

int get_convar_int(const char* name, int fallback) {
    auto* cv = find_convar(name);
    if (!cv) return fallback;
    if (cv->m_eVarType == cs2::EConVarType::Int32) return cv->m_Value.m_i32Value;
    if (cv->m_eVarType == cs2::EConVarType::Bool) return cv->m_Value.m_bValue ? 1 : 0;
    if (cv->m_eVarType == cs2::EConVarType::Float32) return static_cast<int>(cv->m_Value.m_flValue);
    return fallback;
}

bool get_convar_bool(const char* name, bool fallback) {
    auto* cv = find_convar(name);
    if (!cv) return fallback;
    if (cv->m_eVarType == cs2::EConVarType::Bool) return cv->m_Value.m_bValue;
    if (cv->m_eVarType == cs2::EConVarType::Int32) return cv->m_Value.m_i32Value != 0;
    return fallback;
}

const char* get_convar_string(const char* name, const char* fallback) {
    auto* cv = find_convar(name);
    if (!cv) return fallback;
    if (cv->m_eVarType == cs2::EConVarType::String && cv->m_Value.m_szValue) return cv->m_Value.m_szValue;
    return fallback;
}

bool set_convar_float(const char* name, float val) {
    auto* cv = find_convar(name);
    if (!cv) return false;
    cs2::CVValue_t old_v = cv->m_Value;
    if (cv->m_eVarType == cs2::EConVarType::Float32) cv->m_Value.m_flValue = val;
    else if (cv->m_eVarType == cs2::EConVarType::Float64) cv->m_Value.m_dbValue = val;
    else return false;
    notify_convar_changed(name, cv->m_Value, old_v);
    return true;
}

bool set_convar_int(const char* name, int val) {
    auto* cv = find_convar(name);
    if (!cv) return false;
    cs2::CVValue_t old_v = cv->m_Value;
    if (cv->m_eVarType == cs2::EConVarType::Int32) cv->m_Value.m_i32Value = val;
    else if (cv->m_eVarType == cs2::EConVarType::Bool) cv->m_Value.m_bValue = (val != 0);
    else if (cv->m_eVarType == cs2::EConVarType::Float32) cv->m_Value.m_flValue = static_cast<float>(val);
    else return false;
    notify_convar_changed(name, cv->m_Value, old_v);
    return true;
}

bool set_convar_bool(const char* name, bool val) {
    return set_convar_int(name, val ? 1 : 0);
}

bool set_convar_string(const char* name, const char* val) {
    if (!name || !val) return false;
    std::string cmd = std::string(name) + " \"" + val + "\"";
    exec_engine_cmd(cmd.c_str());
    return true;
}

int unhide_all_cvars() {
    if (!g_icvar) return 0;
    void** vt = *reinterpret_cast<void***>(g_icvar);
    auto fn_get_cvar = reinterpret_cast<cs2::ConVarData* (*)(void*, size_t)>(vt[cs2::vidx::CCvar_GetCvar]);
    auto fn_get_cmd = reinterpret_cast<S2CCmd* (*)(void*, size_t)>(vt[cs2::vidx::CCvar_GetCmd]);
    int count = 0;
    const uint64_t mask = ~(cs2::FCVAR_HIDDEN | cs2::FCVAR_DEVELOPMENTONLY);
    for (size_t i = 0; i < 8192; ++i) {
        if (auto* cv = fn_get_cvar(g_icvar, i)) {
            if (cv->m_nFlags & (cs2::FCVAR_HIDDEN | cs2::FCVAR_DEVELOPMENTONLY)) {
                cv->m_nFlags &= mask;
                ++count;
            }
        }
        if (auto* cmd = fn_get_cmd(g_icvar, i)) {
            if (static_cast<uint64_t>(cmd->m_nFlags) & (cs2::FCVAR_HIDDEN | cs2::FCVAR_DEVELOPMENTONLY)) {
                cmd->m_nFlags &= static_cast<int64_t>(mask);
                ++count;
            }
        }
    }
    return count;
}

int unlock_sv_cheats() {
    if (!g_icvar) return 0;
    void** vt = *reinterpret_cast<void***>(g_icvar);
    auto fn_get_cvar = reinterpret_cast<cs2::ConVarData* (*)(void*, size_t)>(vt[cs2::vidx::CCvar_GetCvar]);
    auto fn_get_cmd = reinterpret_cast<S2CCmd* (*)(void*, size_t)>(vt[cs2::vidx::CCvar_GetCmd]);
    int count = 0;
    for (size_t i = 0; i < 8192; ++i) {
        if (auto* cv = fn_get_cvar(g_icvar, i)) {
            if (cv->m_nFlags & cs2::FCVAR_CHEAT) {
                cv->m_nFlags &= ~cs2::FCVAR_CHEAT;
                ++count;
            }
        }
        if (auto* cmd = fn_get_cmd(g_icvar, i)) {
            if (static_cast<uint64_t>(cmd->m_nFlags) & cs2::FCVAR_CHEAT) {
                cmd->m_nFlags &= ~static_cast<int64_t>(cs2::FCVAR_CHEAT);
                ++count;
            }
        }
    }
    return count;
}

void set_log_file(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    if (g_log_fp) {
        std::fclose(g_log_fp);
        g_log_fp = nullptr;
    }
    if (!path.empty()) {
        g_log_fp = std::fopen(path.c_str(), "a");
    }
}

void set_test_sink(std::string* sink) {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    g_test_sink = sink;
}

} // namespace console
} // namespace hinaww
