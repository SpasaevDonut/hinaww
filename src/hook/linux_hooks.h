#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hinaww {

// ---------------------------------------------------------------------------
// Minimalist pure-C++ x86-64 inline detour & vtable hook engine
// ---------------------------------------------------------------------------
class InlineHook {
public:
    InlineHook() = default;
    ~InlineHook();

    InlineHook(const InlineHook&) = delete;
    InlineHook& operator=(const InlineHook&) = delete;

    // Install detour at `target` redirecting to `detour`.
    // Returns true on success; call trampoline<Fn>() to invoke original.
    bool install(void* target, void* detour);
    void uninstall();

    bool is_installed() const { return installed_; }
    void* trampoline_raw() const { return trampoline_; }

    template <typename Fn>
    Fn trampoline() const {
        return reinterpret_cast<Fn>(trampoline_);
    }

private:
    void* target_ = nullptr;
    void* trampoline_ = nullptr;
    size_t trampoline_alloc_size_ = 0;
    uint8_t orig_bytes_[32] = {};
    size_t patch_len_ = 0;
    bool installed_ = false;
};

class VTableHook {
public:
    VTableHook() = default;
    ~VTableHook();

    VTableHook(const VTableHook&) = delete;
    VTableHook& operator=(const VTableHook&) = delete;

    // Swaps vtable[index] with detour.
    bool install(void** vtable, size_t index, void* detour);
    void uninstall();

    bool is_installed() const { return installed_; }
    void* original_raw() const { return original_; }

    template <typename Fn>
    Fn original() const {
        return reinterpret_cast<Fn>(original_);
    }

private:
    void** slot_ = nullptr;
    void* original_ = nullptr;
    bool installed_ = false;
};

// x86-64 single instruction length decoder (returns 0 on invalid/unknown opcode).
size_t x64_insn_length(const uint8_t* code, size_t max_len);

// ---------------------------------------------------------------------------
// ELF64 Runtime & File Introspection (Itanium C++ RTTI, String Xrefs, Patterns)
// ---------------------------------------------------------------------------
struct ElfVTableResult {
    int64_t top_offset = 0;
    uintptr_t vtable_va = 0; // Runtime address (base + file VA)
    std::vector<uintptr_t> entries;
};

class ElfModule {
public:
    ElfModule() = default;

    // Load metadata for an already-mapped shared object via dl_iterate_phdr matching `soname_substr`.
    bool open_loaded(const char* soname_substr);

    // Load an ELF file directly from disk (for offline unit/integration tests, base_addr = 0).
    bool open_file(const std::string& path, uintptr_t base_addr = 0);

    bool is_valid() const { return valid_; }
    uintptr_t base() const { return base_; }
    const std::string& path() const { return path_; }

    // Find Itanium C++ RTTI vtable(s) by mangled typeinfo name (e.g. "14CSource2Client").
    std::vector<ElfVTableResult> find_vtable(const char* rtti_name) const;

    // Find primary (top_offset == 0) vtable pointer, or nullptr.
    void** find_primary_vtable(const char* rtti_name) const;

    // Find exact string VA(s) in .rodata* sections (returns runtime VAs).
    std::vector<uintptr_t> find_strings(const char* exact_or_substr, bool exact = true) const;

    // Find RIP-relative LEA/MOV xrefs in .text pointing to any VA in `targets` (returns runtime instruction VAs).
    std::vector<uintptr_t> find_rip_xrefs(const std::vector<uintptr_t>& targets) const;

    // Find IDA-style masked byte pattern in .text (e.g. "48 8B 05 ? ? ? ? 48 85 C0").
    // Returns runtime VAs of matches.
    std::vector<uintptr_t> find_pattern(const char* pattern, size_t max_results = 16) const;

    // Search backwards from `runtime_va` in .text for function prologue (`push rbp; mov rbp, rsp`).
    uintptr_t find_function_start(uintptr_t runtime_va, size_t max_back = 0x4000) const;

    // Decode a RIP-relative 32-bit displacement at `runtime_va + disp_offset`,
    // where instruction ends at `runtime_va + insn_len`.
    uintptr_t resolve_rip_rel(uintptr_t runtime_va, size_t disp_offset, size_t insn_len) const;

    // Read raw bytes from file image at runtime VA (safe even offline).
    bool read_bytes(uintptr_t runtime_va, void* out, size_t len) const;

    // Helper: read a runtime pointer at a .data/.data.rel.ro VA (resolves R_X86_64_RELATIVE offline too).
    bool read_ptr(uintptr_t runtime_va, uintptr_t& out) const;

private:
    struct Section {
        std::string name;
        uint32_t type = 0;
        uint64_t flags = 0;
        uint64_t addr = 0;
        uint64_t offset = 0;
        uint64_t size = 0;
        uint64_t entsize = 0;
    };

    bool parse_elf_file(const std::string& path);
    bool va_to_file_offset(uint64_t file_va, size_t& out_off) const;

    bool valid_ = false;
    uintptr_t base_ = 0;
    std::string path_;
    std::vector<uint8_t> data_;
    std::vector<Section> sections_;
    const Section* text_ = nullptr;
    const Section* rodata_ = nullptr;

    // R_X86_64_RELATIVE map: file r_offset -> file r_addend, plus reverse lookup
    struct RelaEntry {
        uint64_t offset;
        uint64_t addend;
    };
    std::vector<RelaEntry> relas_by_offset_;
    std::vector<RelaEntry> relas_by_addend_;
};

// Utility to temporarily change memory protection for patching.
bool set_mem_prot(void* addr, size_t len, int prot);

} // namespace hinaww
