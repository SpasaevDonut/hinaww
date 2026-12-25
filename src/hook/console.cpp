#include "hook/console.h"
#include "hook/cs2_sdk.h"
#ifndef HINAWW_UNIT_TEST
#include "hook/linux_hooks.h"
#endif
#include "common/string_tools.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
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
// Exact Source 2 CS2 ABI structs for CCvar::RegisterConCommand & AutoComplete
// Verified directly against native Linux libtier0.so & libpanoramauiclient.so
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
static_assert(offsetof(S2CCommand, m_Args) == 0x438, "S2CCommand::m_Args must be at +0x438");

struct S2UtlString {
    char* m_pString = nullptr;
};
static_assert(sizeof(S2UtlString) == 8, "S2UtlString must be 8 bytes");

struct S2UtlVectorStr {
    int32_t m_Size = 0;
    int32_t m_Pad = 0;
    S2UtlString* m_pMemory = nullptr;
    int32_t m_nAllocationCount = 0;
    int32_t m_nGrowSize = 0;
};
static_assert(sizeof(S2UtlVectorStr) == 24, "S2UtlVectorStr must be 24 bytes");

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

class IS2CompletionCallback {
public:
    virtual void CommandCompletionCallback(const S2CCommand* partial, S2UtlVectorStr* out) = 0;
};

struct S2CCmd {
    const char* m_pszName = nullptr;                        // +0x00
    const char* m_pszHelpString = nullptr;                  // +0x08
    int64_t m_nFlags = 0;                                   // +0x10
    IS2CommandCallback* m_pCommandCallback = nullptr;       // +0x18
    size_t m_CommandCallbackFlags = 0x0101;                 // +0x20
    IS2CompletionCallback* m_pCompletionCallback = nullptr; // +0x28
    size_t m_CompletionCallbackFlags = 0x01;                // +0x30 (0 = fn ptr, 1 = interface*)
    S2CvarIterator m_NextCommand;                           // +0x38
};
static_assert(offsetof(S2CCmd, m_pCompletionCallback) == 0x28, "S2CCmd::m_pCompletionCallback must be at +0x28");
static_assert(offsetof(S2CCmd, m_CompletionCallbackFlags) == 0x30, "S2CCmd::m_CompletionCallbackFlags must be at +0x30");

using Tier0MsgFn = void (*)(const char*, ...);
using Tier0AllocFn = void* (*)(size_t);
using Tier0ReallocFn = void* (*)(void*, size_t);
using Tier0FreeFn = void (*)(void*);
using Tier0UtlStrSetFn = void (*)(S2UtlString*, const char*);
using Tier0UtlStrPurgeFn = void (*)(S2UtlString*);

void* g_icvar = nullptr;
Tier0MsgFn g_tier0_msg = nullptr;
Tier0MsgFn g_tier0_warning = nullptr;
Tier0AllocFn g_tier0_alloc = nullptr;
Tier0ReallocFn g_tier0_realloc = nullptr;
Tier0FreeFn g_tier0_free = nullptr;
Tier0UtlStrSetFn g_tier0_utlstr_set = nullptr;
Tier0UtlStrPurgeFn g_tier0_utlstr_purge = nullptr;
FILE* g_log_fp = nullptr;
std::string* g_test_sink = nullptr;
std::mutex g_log_mutex;
std::mutex g_print_mutex;
bool g_commands_registered = false;

std::atomic<bool> g_suppress_shadow_atlas_spam{true};
std::atomic<uint64_t> g_shadow_atlas_spam_suppressed{0};

#ifndef HINAWW_UNIT_TEST
InlineHook g_logging_internal_hook;
using LoggingSystemLogInternalFn = int (*)(void* self, int channel_id, int severity,
                                           const void* meta_or_rare, const char* fmt, void* va_args);

int detour_logging_system_internal(void* self, int channel_id, int severity,
                                   const void* meta_or_rare, const char* fmt, void* va_args) {
    if (g_suppress_shadow_atlas_spam.load(std::memory_order_relaxed) &&
        console::is_shadow_atlas_spam_message(fmt)) {
        g_shadow_atlas_spam_suppressed.fetch_add(1, std::memory_order_relaxed);
        return 0; // LR_CONTINUE
    }
    auto orig = g_logging_internal_hook.trampoline<LoggingSystemLogInternalFn>();
    return orig ? orig(self, channel_id, severity, meta_or_rare, fmt, va_args) : 0;
}

// Resolve CLoggingSystem::LogDirect internal entry point dynamically from tier0 exports
// (LoggingSystem_LogDirect ends with `jmp rel32`, LoggingSystem_Log ends with `call rel32; leave; ret`).
void* resolve_logging_internal_target(void* tier0_handle) {
    if (!tier0_handle) return nullptr;

    auto find_from_log_direct = [&]() -> uintptr_t {
        const auto* fn = reinterpret_cast<const uint8_t*>(dlsym(tier0_handle, "LoggingSystem_LogDirect"));
        if (!fn) return 0;
        const uintptr_t base = reinterpret_cast<uintptr_t>(fn);
        for (size_t i = 0; i + 5 <= 48; ++i) {
            if (fn[i] == 0xE9) {
                const uint8_t after = (i + 5 < 48) ? fn[i + 5] : 0xCC;
                if (after != 0xCC && after != 0x90 && after != 0x55) continue;
                int32_t rel = 0;
                std::memcpy(&rel, fn + i + 1, sizeof(rel));
                uintptr_t target = static_cast<uintptr_t>(static_cast<intptr_t>(base + i + 5) + rel);
                intptr_t dist = static_cast<intptr_t>(target) - static_cast<intptr_t>(base);
                if (dist > -0x100000 && dist < 0x100000 && *reinterpret_cast<const uint8_t*>(target) == 0x55) {
                    return target;
                }
            }
        }
        return 0;
    };

    auto find_from_log_variadic = [&]() -> uintptr_t {
        const auto* fn = reinterpret_cast<const uint8_t*>(dlsym(tier0_handle, "LoggingSystem_Log"));
        if (!fn) return 0;
        const uintptr_t base = reinterpret_cast<uintptr_t>(fn);
        for (size_t i = 0; i + 7 <= 192; ++i) {
            if (fn[i] == 0xE8 && fn[i + 5] == 0xC9 && fn[i + 6] == 0xC3) {
                int32_t rel = 0;
                std::memcpy(&rel, fn + i + 1, sizeof(rel));
                uintptr_t target = static_cast<uintptr_t>(static_cast<intptr_t>(base + i + 5) + rel);
                intptr_t dist = static_cast<intptr_t>(target) - static_cast<intptr_t>(base);
                if (dist > -0x100000 && dist < 0x100000 && *reinterpret_cast<const uint8_t*>(target) == 0x55) {
                    return target;
                }
            }
        }
        return 0;
    };

    uintptr_t t1 = find_from_log_direct();
    uintptr_t t2 = find_from_log_variadic();
    if (t1 != 0 && (t2 == 0 || t1 == t2)) return reinterpret_cast<void*>(t1);
    if (t2 != 0) return reinterpret_cast<void*>(t2);
    return nullptr;
}
#endif

constexpr size_t kMaxAutoCompleteResults = 64;

std::vector<ConCommandReg*>& pending_regs() {
    static std::vector<ConCommandReg*> v;
    return v;
}

std::vector<ConCommandCompleterReg*>& pending_completers() {
    static std::vector<ConCommandCompleterReg*> v;
    return v;
}

ConCommandCompleteFn find_completer_fn(const char* cmd_name) {
    if (!cmd_name) return nullptr;
    for (auto* c : pending_completers()) {
        if (c && c->name && c->fn && iequals(c->name, cmd_name)) {
            return c->fn;
        }
    }
    return nullptr;
}

std::string extract_raw_command_line(const S2CCommand* partial) {
    if (!partial) return {};
    if (partial->m_ArgSBuffer.base() && partial->m_ArgSBuffer.count() > 0) {
        const char* buf = partial->m_ArgSBuffer.base();
        size_t max_len = static_cast<size_t>(partial->m_ArgSBuffer.count());
        size_t len = strnlen(buf, max_len);
        if (len > 0) {
            return std::string(buf, len);
        }
    }
    std::string joined;
    const int argc = partial->m_Args.count();
    const char* const* argv = partial->m_Args.base();
    for (int i = 0; i < argc && argv; ++i) {
        if (!argv[i]) continue;
        if (!joined.empty()) joined.push_back(' ');
        joined += argv[i];
    }
    return joined;
}

void push_s2_suggestions(S2UtlVectorStr* out, const std::vector<std::string>& items) {
    if (!out || items.empty()) return;
    if (!g_tier0_alloc || !g_tier0_realloc || !g_tier0_utlstr_set) return;

    const int32_t cur_size = std::max(0, out->m_Size);
    const size_t max_add = (static_cast<size_t>(cur_size) < kMaxAutoCompleteResults)
                               ? std::min(items.size(), kMaxAutoCompleteResults - static_cast<size_t>(cur_size))
                               : 0;
    if (max_add == 0) return;

    const int32_t needed = cur_size + static_cast<int32_t>(max_add);
    if (out->m_nAllocationCount < needed || !out->m_pMemory) {
        int32_t new_cap = std::max(needed, std::max(16, out->m_nAllocationCount * 2));
        const size_t bytes = static_cast<size_t>(new_cap) * sizeof(S2UtlString);
        void* mem = out->m_pMemory ? g_tier0_realloc(out->m_pMemory, bytes) : g_tier0_alloc(bytes);
        if (!mem) return;
        out->m_pMemory = static_cast<S2UtlString*>(mem);
        out->m_nAllocationCount = new_cap;
    }

    for (size_t i = 0; i < max_add; ++i) {
        S2UtlString& slot = out->m_pMemory[out->m_Size];
        slot.m_pString = nullptr;
        g_tier0_utlstr_set(&slot, items[i].c_str());
        ++out->m_Size;
    }
}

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

class S2CompletionBridge : public IS2CompletionCallback {
public:
    explicit S2CompletionBridge(ConCommandCompleteFn fn) : fn_(fn) {}
    void CommandCompletionCallback(const S2CCommand* partial, S2UtlVectorStr* out) override {
        if (!fn_ || !partial || !out) return;
        S2CommandArgsWrap wrap(partial);
        std::string raw_line = extract_raw_command_line(partial);
        std::vector<std::string> suggestions;
        fn_(wrap, raw_line, suggestions);
        push_s2_suggestions(out, suggestions);
    }
private:
    ConCommandCompleteFn fn_;
};

struct RegisteredCmd {
    ConCommandReg* reg = nullptr;
    std::unique_ptr<S2CmdBridge> bridge;
    std::unique_ptr<S2CompletionBridge> comp_bridge;
    std::unique_ptr<S2CCmd> ccmd;
    S2CvarIterator handle;
    bool registered = false;
};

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

// Match HLAE CConsolePrinter: CS2's Panorama console silently drops lines longer
// than ~300 characters with no line-break, and tier0 Msg prefers <= 200-byte chunks.
void emit_tier0_chunked(Tier0MsgFn fn, const char* text) {
    if (!fn || !text || !*text) return;
    std::lock_guard<std::mutex> lk(g_print_mutex);

    constexpr size_t kChunkByteLimit = 200;
    constexpr size_t kLineCharLimit = 240;

    std::string chunk;
    chunk.reserve(kChunkByteLimit + 8);
    size_t line_chars = 0;

    const size_t total = std::strlen(text);
    size_t i = 0;
    while (i < total) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        size_t char_bytes = 1;
        if ((c & 0x80u) == 0) char_bytes = 1;
        else if ((c & 0xE0u) == 0xC0u) char_bytes = 2;
        else if ((c & 0xF0u) == 0xE0u) char_bytes = 3;
        else if ((c & 0xF8u) == 0xF0u) char_bytes = 4;
        if (i + char_bytes > total) char_bytes = 1;

        if (c == '\n') {
            if (chunk.size() + 1 > kChunkByteLimit) {
                fn("%s", chunk.c_str());
                chunk.clear();
            }
            chunk.push_back('\n');
            line_chars = 0;
            ++i;
            continue;
        }

        if (line_chars >= kLineCharLimit) {
            chunk.push_back('\n');
            fn("%s", chunk.c_str());
            chunk.clear();
            line_chars = 0;
        } else if (chunk.size() + char_bytes > kChunkByteLimit) {
            fn("%s", chunk.c_str());
            chunk.clear();
        }

        chunk.append(text + i, char_bytes);
        ++line_chars;
        i += char_bytes;
    }

    if (!chunk.empty()) {
        fn("%s", chunk.c_str());
    }
}

std::string format_vargs(const char* fmt, va_list ap) {
    char stack_buf[4096];
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int needed = std::vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
    if (needed < 0) {
        va_end(ap_copy);
        return {};
    }
    if (static_cast<size_t>(needed) < sizeof(stack_buf)) {
        va_end(ap_copy);
        return std::string(stack_buf, static_cast<size_t>(needed));
    }
    std::string heap_buf(static_cast<size_t>(needed) + 1, '\0');
    std::vsnprintf(heap_buf.data(), heap_buf.size(), fmt, ap_copy);
    va_end(ap_copy);
    heap_buf.resize(static_cast<size_t>(needed));
    return heap_buf;
}

bool icontains(const std::string& hay, const std::string& needle) {
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(hay[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

std::string quote_if_spaced(const std::string& token) {
    if (token.find_first_of(" \t") == std::string::npos) return token;
    return "\"" + token + "\"";
}

void register_one_command(RegisteredCmd& item) {
    if (!g_icvar || item.registered || !item.reg) return;
    item.bridge = std::make_unique<S2CmdBridge>(item.reg->fn);
    item.ccmd = std::make_unique<S2CCmd>();
    item.ccmd->m_pszName = item.reg->name;
    item.ccmd->m_pszHelpString = item.reg->help;
    item.ccmd->m_nFlags = 0;
    item.ccmd->m_pCommandCallback = item.bridge.get();

    if (auto comp_fn = find_completer_fn(item.reg->name)) {
        item.comp_bridge = std::make_unique<S2CompletionBridge>(comp_fn);
        item.ccmd->m_pCompletionCallback = item.comp_bridge.get();
        item.ccmd->m_CompletionCallbackFlags = 0x01;
    }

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

ConCommandCompleterReg::ConCommandCompleterReg(const char* n, ConCommandCompleteFn f)
    : name(n), fn(f) {
    pending_completers().push_back(this);
}

// ---------------------------------------------------------------------------
// console namespace
// ---------------------------------------------------------------------------
namespace console {

bool is_shadow_atlas_spam_message(const char* msg) {
    if (!msg) return false;
    // Fast-path reject for >99% of engine log calls (single byte check before strstr):
    // Matches CS2 SceneSystem atlas exhaustion spam:
    //   "Light %p: failed to allocate %ix%i shadow %s from atlas ..."
    //   "Cached Light %p (%s): failed to allocate %ix%i shadow from atlas ..."
    //   "View %s: failed to allocate %ix%i CSM %i for %s -- %s"
    //   "Too many cached shadows needed per frame, maximum is %i, failed to allocate %i this frame"
    const unsigned char c0 = static_cast<unsigned char>(msg[0]);
    if (c0 != 'L' && c0 != 'C' && c0 != 'V' && c0 != 'T' && c0 != '[') return false;
    if (std::strstr(msg, "failed to allocate") == nullptr) return false;
    return std::strstr(msg, "shadow") != nullptr ||
           std::strstr(msg, "CSM") != nullptr;
}

void set_shadow_atlas_spam_filter(bool enabled) {
    g_suppress_shadow_atlas_spam.store(enabled, std::memory_order_relaxed);
}

bool shadow_atlas_spam_filter_enabled() {
    return g_suppress_shadow_atlas_spam.load(std::memory_order_relaxed);
}

uint64_t shadow_atlas_spam_suppressed_count() {
    return g_shadow_atlas_spam_suppressed.load(std::memory_order_relaxed);
}

void attach_tier0(void* tier0_handle, void* icvar_ptr) {
    if (tier0_handle) {
        g_tier0_msg = reinterpret_cast<Tier0MsgFn>(dlsym(tier0_handle, "Msg"));
        g_tier0_warning = reinterpret_cast<Tier0MsgFn>(dlsym(tier0_handle, "Warning"));
        g_tier0_alloc = reinterpret_cast<Tier0AllocFn>(dlsym(tier0_handle, "MemAlloc_AllocFunc"));
        g_tier0_realloc = reinterpret_cast<Tier0ReallocFn>(dlsym(tier0_handle, "MemAlloc_ReallocFunc"));
        g_tier0_free = reinterpret_cast<Tier0FreeFn>(dlsym(tier0_handle, "MemAlloc_FreeFunc"));
        g_tier0_utlstr_set = reinterpret_cast<Tier0UtlStrSetFn>(dlsym(tier0_handle, "_ZN10CUtlString3SetEPKc"));
        g_tier0_utlstr_purge = reinterpret_cast<Tier0UtlStrPurgeFn>(dlsym(tier0_handle, "_ZN10CUtlString5PurgeEv"));
#ifndef HINAWW_UNIT_TEST
        if (!g_logging_internal_hook.is_installed()) {
            if (void* target = resolve_logging_internal_target(tier0_handle)) {
                if (g_logging_internal_hook.install(target, reinterpret_cast<void*>(&detour_logging_system_internal))) {
                    log_info("Hooked CLoggingSystem::LogDirect @ %p (shadowAtlasSpam filter enabled)\n", target);
                }
            }
        }
#endif
    }
    if (icvar_ptr) {
        g_icvar = icvar_ptr;
    }
}

void register_all_commands() {
    if (g_commands_registered || !g_icvar) return;
    g_commands_registered = true;
    size_t with_comp = 0;
    for (auto* reg : pending_regs()) {
        RegisteredCmd item;
        item.reg = reg;
        register_one_command(item);
        if (item.comp_bridge) ++with_comp;
        active_cmds().push_back(std::move(item));
    }
    const bool alloc_ok = (g_tier0_alloc && g_tier0_realloc && g_tier0_utlstr_set);
    log_info("Registered %zu mirv_* console commands (%zu with autosuggest, tier0_alloc=%s)\n",
             active_cmds().size(), with_comp, alloc_ok ? "OK" : "missing");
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

CompletionContext parse_completion_context(const CommandArgs& args, const std::string& raw_line) {
    CompletionContext ctx;
    const int argc = args.argc();
    if (argc <= 0) return ctx;

    const bool trailing_space = !raw_line.empty() &&
                                std::isspace(static_cast<unsigned char>(raw_line.back()));
    if (trailing_space) {
        ctx.active_arg = argc;
        ctx.prefix.clear();
    } else {
        ctx.active_arg = argc - 1;
        ctx.prefix = args.argv(ctx.active_arg);
    }

    for (int i = 0; i < ctx.active_arg && i < argc; ++i) {
        if (!ctx.cmd_prefix.empty()) ctx.cmd_prefix.push_back(' ');
        ctx.cmd_prefix += quote_if_spaced(args.argv(i));
    }
    if (!ctx.cmd_prefix.empty()) ctx.cmd_prefix.push_back(' ');
    return ctx;
}

void suggest_candidates(const CompletionContext& ctx, int target_arg_idx,
                        const std::vector<std::string>& candidates,
                        std::vector<std::string>& out_suggestions) {
    if (ctx.active_arg != target_arg_idx || target_arg_idx < 1) return;

    auto add_unique = [&](const std::string& cand) {
        if (out_suggestions.size() >= kMaxAutoCompleteResults) return;
        std::string full = ctx.cmd_prefix + quote_if_spaced(cand);
        for (const auto& existing : out_suggestions) {
            if (iequals(existing, full.c_str())) return;
        }
        out_suggestions.push_back(std::move(full));
    };

    // Prefix matches first (preserves candidate order, matching Valve console feel)
    for (const auto& cand : candidates) {
        if (ctx.prefix.empty() || istarts_with(cand.c_str(), ctx.prefix.c_str())) {
            add_unique(cand);
        }
    }
    // Case-insensitive substring matches second (helpful for options like "smoke" -> depthCompositeSmoke)
    if (!ctx.prefix.empty()) {
        for (const auto& cand : candidates) {
            if (!istarts_with(cand.c_str(), ctx.prefix.c_str()) && icontains(cand, ctx.prefix)) {
                add_unique(cand);
            }
        }
    }
}

std::vector<std::string> complete_local(const std::string& partial_line) {
    std::vector<std::string> out;
    VecCommandArgs args = VecCommandArgs::from_line(partial_line);
    const bool has_space = (partial_line.find_first_of(" \t") != std::string::npos);

    if (!has_space) {
        std::string prefix = (args.argc() >= 1) ? args.argv(0) : "";
        for (auto* reg : pending_regs()) {
            if (!reg || !reg->name) continue;
            if (prefix.empty() || istarts_with(reg->name, prefix.c_str())) {
                out.emplace_back(reg->name);
            }
        }
        if (!prefix.empty()) {
            for (auto* reg : pending_regs()) {
                if (!reg || !reg->name) continue;
                if (!istarts_with(reg->name, prefix.c_str()) && icontains(reg->name, prefix)) {
                    out.emplace_back(reg->name);
                }
            }
        }
        if (out.size() > kMaxAutoCompleteResults) out.resize(kMaxAutoCompleteResults);
        return out;
    }

    if (args.argc() < 1) return out;
    if (auto fn = find_completer_fn(args.argv(0))) {
        fn(args, partial_line, out);
    }
    return out;
}

bool query_cs2_autocomplete(const std::string& partial_line, std::vector<std::string>& out_suggestions) {
    out_suggestions.clear();
    if (!g_icvar || !g_tier0_free || !g_tier0_utlstr_purge) return false;

    // Build an ABI-identical S2CCommand on the stack (same fixed-growable layout as libpanoramauiclient.so)
    S2CCommand cmd{};
    cmd.m_ArgSBuffer.m_pMemory = cmd.m_ArgSBuffer.m_pFixedMemory;
    cmd.m_ArgSBuffer.m_nAllocationCount = 512;
    cmd.m_ArgSBuffer.m_nGrowSize = static_cast<int>(0x80000000u);
    cmd.m_ArgSBuffer.m_Size = 512;

    cmd.m_ArgvBuffer.m_pMemory = cmd.m_ArgvBuffer.m_pFixedMemory;
    cmd.m_ArgvBuffer.m_nAllocationCount = 512;
    cmd.m_ArgvBuffer.m_nGrowSize = static_cast<int>(0x80000000u);
    cmd.m_ArgvBuffer.m_Size = 512;

    cmd.m_Args.m_pMemory = cmd.m_Args.m_pFixedMemory;
    cmd.m_Args.m_nAllocationCount = 64;
    cmd.m_Args.m_nGrowSize = static_cast<int>(0x80000000u);
    cmd.m_Args.m_Size = 0;

    const size_t copy_len = std::min<size_t>(partial_line.size(), 511);
    std::memcpy(cmd.m_ArgSBuffer.m_pFixedMemory, partial_line.data(), copy_len);
    cmd.m_ArgSBuffer.m_pFixedMemory[copy_len] = '\0';

    VecCommandArgs parsed = VecCommandArgs::from_line(partial_line);
    size_t argv_off = 0;
    for (int i = 0; i < parsed.argc() && i < 64; ++i) {
        const char* tok = parsed.argv(i);
        const size_t tlen = std::strlen(tok);
        if (argv_off + tlen + 1 > 512) break;
        std::memcpy(cmd.m_ArgvBuffer.m_pFixedMemory + argv_off, tok, tlen + 1);
        cmd.m_Args.m_pFixedMemory[cmd.m_Args.m_Size++] = cmd.m_ArgvBuffer.m_pFixedMemory + argv_off;
        if (i == 0) cmd.m_nArgv0Size = static_cast<int>(tlen);
        argv_off += tlen + 1;
    }

    S2UtlVectorStr raw_out{};
    void** vt = *reinterpret_cast<void***>(g_icvar);
    auto fn_ac = reinterpret_cast<void (*)(void*, const S2CCommand*, S2UtlVectorStr*, bool*)>(
        vt[cs2::vidx::CCvar_AutoComplete]);
    fn_ac(g_icvar, &cmd, &raw_out, nullptr);

    for (int32_t i = 0; i < raw_out.m_Size && raw_out.m_pMemory; ++i) {
        if (raw_out.m_pMemory[i].m_pString) {
            out_suggestions.emplace_back(raw_out.m_pMemory[i].m_pString);
        }
        g_tier0_utlstr_purge(&raw_out.m_pMemory[i]);
    }
    if (raw_out.m_pMemory && raw_out.m_nGrowSize <= 0x3fffffff) {
        g_tier0_free(raw_out.m_pMemory);
    }
    return true;
}

int count_visible_cvar_commands(const char* prefix) {
    if (!g_icvar || !prefix) return 0;
    void** vt = *reinterpret_cast<void***>(g_icvar);
    auto fn_first = reinterpret_cast<uint64_t (*)(void*)>(vt[cs2::vidx::CCvar_FindFirstCommand]);
    auto fn_next = reinterpret_cast<uint64_t (*)(void*, uint64_t)>(vt[cs2::vidx::CCvar_FindNextCommand]);
    auto fn_get = reinterpret_cast<S2CCmd* (*)(void*, uint64_t)>(vt[cs2::vidx::CCvar_GetCmd]);
    int count = 0;
    uint64_t it = fn_first(g_icvar);
    int safety = 0;
    while ((it & 0xFFFFu) != 0xFFFFu && safety++ < 16384) {
        if (S2CCmd* cmd = fn_get(g_icvar, it)) {
            const uint64_t flags = static_cast<uint64_t>(cmd->m_nFlags);
            if ((flags & (cs2::FCVAR_DEVELOPMENTONLY | cs2::FCVAR_HIDDEN)) == 0 &&
                cmd->m_pszName && istarts_with(cmd->m_pszName, prefix)) {
                ++count;
            }
        }
        it = fn_next(g_icvar, it);
    }
    return count;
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
    va_list ap;
    va_start(ap, fmt);
    std::string text = format_vargs(fmt, ap);
    va_end(ap);

    if (g_tier0_msg) {
        emit_tier0_chunked(g_tier0_msg, text.c_str());
    }
    write_log_line(nullptr, text.c_str());
}

void warning(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::string text = format_vargs(fmt, ap);
    va_end(ap);

    if (g_tier0_warning) {
        emit_tier0_chunked(g_tier0_warning, text.c_str());
    } else if (g_tier0_msg) {
        emit_tier0_chunked(g_tier0_msg, text.c_str());
    }
    write_log_line("[WARN] ", text.c_str());
}

void log_info(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::string text = format_vargs(fmt, ap);
    va_end(ap);
    write_log_line("[hinaww] ", text.c_str());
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
