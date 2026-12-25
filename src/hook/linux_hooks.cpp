#include "hook/linux_hooks.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

namespace hinaww {

// ===========================================================================
// Minimalist x86-64 Instruction Length Decoder
// Covers all System V AMD64 instructions produced by GCC/Clang in CS2.
// ===========================================================================
namespace {

bool has_modrm_1byte(uint8_t op) {
    if (op < 0x40) return (op & 0x07) < 4;
    if (op >= 0x62 && op <= 0x63) return true;
    if (op == 0x69 || op == 0x6B) return true;
    if (op >= 0x80 && op <= 0x8F) return true;
    if (op >= 0xC0 && op <= 0xC1) return true;
    if (op >= 0xC4 && op <= 0xC7) return true;
    if (op >= 0xD0 && op <= 0xD3) return true;
    if (op >= 0xD8 && op <= 0xDF) return true; // x87
    if (op == 0xF6 || op == 0xF7 || op == 0xFE || op == 0xFF) return true;
    return false;
}

bool has_modrm_0f(uint8_t op) {
    if (op <= 0x03 || op == 0x0D || op == 0x1F) return true;
    if (op >= 0x10 && op <= 0x17) return true;
    if (op >= 0x18 && op <= 0x1F) return true;
    if (op >= 0x20 && op <= 0x23) return true;
    if (op >= 0x28 && op <= 0x2F) return true;
    if (op >= 0x38 && op <= 0x3A) return true;
    if (op >= 0x40 && op <= 0x7F) return true; // CMOVcc, SSE, MMX (except 0x77 EMMS)
    if (op >= 0x90 && op <= 0x9F) return true; // SETcc
    if (op == 0xA3 || op == 0xA4 || op == 0xA5 || op == 0xAB || op == 0xAC || op == 0xAD || op == 0xAE || op == 0xAF) return true;
    if (op >= 0xB0 && op <= 0xBF) return true;
    if (op == 0xC0 || op == 0xC1 || (op >= 0xC2 && op <= 0xC7)) return true;
    if (op >= 0xD0) return true;
    return false;
}

size_t modrm_extra_bytes(const uint8_t* p, size_t avail, bool addr_size_override) {
    if (avail < 1) return 0;
    uint8_t modrm = p[0];
    uint8_t mod = (modrm >> 6) & 3;
    uint8_t rm = modrm & 7;
    size_t len = 1;
    if (addr_size_override) {
        // 32-bit addressing still uses SIB in 64-bit mode
    }
    if (mod == 3) return len;
    if (rm == 4) {
        if (avail < len + 1) return 0;
        uint8_t sib = p[len++];
        uint8_t base = sib & 7;
        if (mod == 0 && base == 5) len += 4;
    } else if (mod == 0 && rm == 5) {
        len += 4; // RIP-relative disp32
    }
    if (mod == 1) len += 1;
    else if (mod == 2) len += 4;
    return len <= avail ? len : 0;
}

} // namespace

size_t x64_insn_length(const uint8_t* code, size_t max_len) {
    if (!code || max_len == 0) return 0;
    size_t i = 0;
    bool op66 = false;
    bool op67 = false;
    uint8_t rex = 0;

    // Legacy prefixes
    while (i < max_len) {
        uint8_t b = code[i];
        if (b == 0x66) { op66 = true; ++i; }
        else if (b == 0x67) { op67 = true; ++i; }
        else if (b == 0xF0 || b == 0xF2 || b == 0xF3 ||
                 b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E ||
                 b == 0x64 || b == 0x65) { ++i; }
        else break;
    }
    if (i >= max_len) return 0;

    // VEX / EVEX prefixes
    if (code[i] == 0xC5 && i + 2 < max_len && (code[i + 1] & 0xC0) == 0xC0) {
        // 2-byte VEX: C5 byte1 opcode modrm ...
        i += 2;
        uint8_t op = code[i++];
        size_t m = modrm_extra_bytes(code + i, max_len - i, op67);
        if (!m) return 0;
        i += m;
        // Immediate for VEX ops like VSHUFPS (0xC6), VCMP* (0xC2), etc.
        if (op == 0xC2 || op == 0xC4 || op == 0xC5 || op == 0xC6 ||
            op == 0x70 || op == 0x71 || op == 0x72 || op == 0x73) {
            i += 1;
        }
        return i <= max_len ? i : 0;
    }
    if (code[i] == 0xC4 && i + 3 < max_len && (code[i + 1] & 0xC0) == 0xC0) {
        uint8_t map = code[i + 1] & 0x1F;
        i += 3;
        uint8_t op = code[i++];
        size_t m = modrm_extra_bytes(code + i, max_len - i, op67);
        if (!m) return 0;
        i += m;
        if (map == 3) i += 1; // 0F 3A map always has imm8
        else if (map == 1 && (op == 0xC2 || op == 0xC4 || op == 0xC5 || op == 0xC6 ||
                              op == 0x70 || op == 0x71 || op == 0x72 || op == 0x73)) {
            i += 1;
        }
        return i <= max_len ? i : 0;
    }

    // REX prefix (0x40..0x4F)
    if ((code[i] & 0xF0) == 0x40) {
        rex = code[i++];
        if (i >= max_len) return 0;
    }
    bool rex_w = (rex & 0x08) != 0;

    uint8_t op = code[i++];
    if (op == 0x0F) {
        if (i >= max_len) return 0;
        uint8_t op2 = code[i++];
        if (op2 == 0x38) {
            if (i >= max_len) return 0;
            ++i; // op3
            size_t m = modrm_extra_bytes(code + i, max_len - i, op67);
            if (!m) return 0;
            i += m;
            return i <= max_len ? i : 0;
        }
        if (op2 == 0x3A) {
            if (i >= max_len) return 0;
            ++i; // op3
            size_t m = modrm_extra_bytes(code + i, max_len - i, op67);
            if (!m) return 0;
            i += m + 1; // imm8
            return i <= max_len ? i : 0;
        }
        if (op2 >= 0x80 && op2 <= 0x8F) {
            i += 4; // Jcc rel32
            return i <= max_len ? i : 0;
        }
        if (op2 == 0x77) return i; // EMMS
        if (has_modrm_0f(op2)) {
            size_t m = modrm_extra_bytes(code + i, max_len - i, op67);
            if (!m) return 0;
            i += m;
            if (op2 == 0x70 || op2 == 0x71 || op2 == 0x72 || op2 == 0x73 ||
                op2 == 0xA4 || op2 == 0xAC || op2 == 0xBA ||
                op2 == 0xC2 || op2 == 0xC4 || op2 == 0xC5 || op2 == 0xC6) {
                i += 1;
            }
            return i <= max_len ? i : 0;
        }
        // Simple 2-byte instructions without ModRM (CPUID, RDTSC, SYSCALL, PUSH/POP FS/GS, BSWAP, etc.)
        return i <= max_len ? i : 0;
    }

    // 1-byte opcodes
    if (has_modrm_1byte(op)) {
        if (i >= max_len) return 0;
        uint8_t modrm_reg = (code[i] >> 3) & 7;
        size_t m = modrm_extra_bytes(code + i, max_len - i, op67);
        if (!m) return 0;
        i += m;

        if (op == 0x80 || op == 0x82 || op == 0x83 || op == 0x6B ||
            op == 0xC0 || op == 0xC1 || op == 0xC6) {
            i += 1;
        } else if (op == 0x81 || op == 0x69 || op == 0xC7) {
            i += (op66 && !rex_w) ? 2 : 4;
        } else if (op == 0xF6 && (modrm_reg == 0 || modrm_reg == 1)) {
            i += 1;
        } else if (op == 0xF7 && (modrm_reg == 0 || modrm_reg == 1)) {
            i += (op66 && !rex_w) ? 2 : 4;
        }
        return i <= max_len ? i : 0;
    }

    // Immediate-only 1-byte opcodes
    if (op < 0x40) {
        uint8_t lo = op & 7;
        if (lo == 4) i += 1;
        else if (lo == 5) i += (op66 && !rex_w) ? 2 : 4;
        return i <= max_len ? i : 0;
    }
    if (op >= 0x50 && op <= 0x5F) return i; // PUSH/POP r64
    if (op == 0x68) { i += (op66 && !rex_w) ? 2 : 4; return i <= max_len ? i : 0; }
    if (op == 0x6A) { i += 1; return i <= max_len ? i : 0; }
    if (op >= 0x70 && op <= 0x7F) { i += 1; return i <= max_len ? i : 0; } // Jcc rel8
    if (op >= 0x90 && op <= 0x9F) return i; // NOP/XCHG/CBW/CDQ/WAIT/PUSHF/POPF
    if (op >= 0xA0 && op <= 0xA3) { i += op67 ? 4 : 8; return i <= max_len ? i : 0; } // MOV moffs
    if (op >= 0xA4 && op <= 0xA7) return i;
    if (op == 0xA8) { i += 1; return i <= max_len ? i : 0; }
    if (op == 0xA9) { i += (op66 && !rex_w) ? 2 : 4; return i <= max_len ? i : 0; }
    if (op >= 0xAA && op <= 0xAF) return i;
    if (op >= 0xB0 && op <= 0xB7) { i += 1; return i <= max_len ? i : 0; } // MOV r8, imm8
    if (op >= 0xB8 && op <= 0xBF) {
        if (rex_w) i += 8;
        else if (op66) i += 2;
        else i += 4;
        return i <= max_len ? i : 0;
    }
    if (op == 0xC2 || op == 0xCA) { i += 2; return i <= max_len ? i : 0; } // RET imm16
    if (op == 0xC3 || op == 0xC9 || op == 0xCB || op == 0xCC || op == 0xCF) return i;
    if (op == 0xC8) { i += 3; return i <= max_len ? i : 0; } // ENTER
    if (op == 0xCD) { i += 1; return i <= max_len ? i : 0; } // INT imm8
    if (op >= 0xE0 && op <= 0xE7) { i += 1; return i <= max_len ? i : 0; } // LOOP/IN/OUT
    if (op == 0xE8 || op == 0xE9) { i += 4; return i <= max_len ? i : 0; } // CALL/JMP rel32
    if (op == 0xEB) { i += 1; return i <= max_len ? i : 0; } // JMP rel8
    if (op >= 0xEC && op <= 0xF9) return i;
    if (op >= 0xFA && op <= 0xFD) return i;

    return 0;
}

// ===========================================================================
// Memory Protection & Near-Allocation Helper
// ===========================================================================
bool set_mem_prot(void* addr, size_t len, int prot) {
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) page_size = 4096;
    uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~(static_cast<uintptr_t>(page_size) - 1);
    uintptr_t end = (reinterpret_cast<uintptr_t>(addr) + len + page_size - 1) &
                    ~(static_cast<uintptr_t>(page_size) - 1);
    return mprotect(reinterpret_cast<void*>(start), end - start, prot) == 0;
}

namespace {

bool fits_rel32(uintptr_t from, uintptr_t to) {
    int64_t diff = static_cast<int64_t>(to) - static_cast<int64_t>(from);
    return diff >= -0x7FFF0000LL && diff <= 0x7FFF0000LL;
}

void* alloc_exec_near(void* target, size_t size) {
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) page_size = 4096;
    size_t alloc_size = ((size + page_size - 1) / page_size) * page_size;

    uintptr_t t = reinterpret_cast<uintptr_t>(target);
    uintptr_t lo = (t > 0x60000000ULL) ? (t - 0x60000000ULL) : 0x100000ULL;
    uintptr_t hi = t + 0x60000000ULL;

    // Parse /proc/self/maps to find an unmapped gap within ±1.5GB
    std::ifstream maps("/proc/self/maps");
    std::vector<std::pair<uintptr_t, uintptr_t>> used;
    std::string line;
    while (std::getline(maps, line)) {
        uintptr_t a = 0, b = 0;
        if (std::sscanf(line.c_str(), "%lx-%lx", &a, &b) == 2) {
            if (b >= lo && a <= hi) used.emplace_back(a, b);
        }
    }
    std::sort(used.begin(), used.end());

    uintptr_t cand = (lo + page_size - 1) & ~(static_cast<uintptr_t>(page_size) - 1);
    for (const auto& seg : used) {
        if (cand + alloc_size <= seg.first) {
            void* p = mmap(reinterpret_cast<void*>(cand), alloc_size,
                           PROT_READ | PROT_WRITE | PROT_EXEC,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p != MAP_FAILED) return p;
        }
        if (seg.second > cand) {
            cand = (seg.second + page_size - 1) & ~(static_cast<uintptr_t>(page_size) - 1);
        }
    }
    if (cand + alloc_size <= hi) {
        void* p = mmap(reinterpret_cast<void*>(cand), alloc_size,
                       PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p != MAP_FAILED) return p;
    }

    // Fallback anywhere
    void* p = mmap(nullptr, alloc_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

// Emit 14-byte absolute indirect jump: jmp [rip+0]; dq addr
size_t emit_abs_jmp(uint8_t* dst, uintptr_t addr) {
    dst[0] = 0xFF;
    dst[1] = 0x25;
    uint32_t zero = 0;
    std::memcpy(dst + 2, &zero, 4);
    std::memcpy(dst + 6, &addr, 8);
    return 14;
}

// Relocate a single stolen instruction from `src_va` into `dst` (at `dst_va`).
// Returns bytes written to `dst`, or 0 on relocation failure.
size_t relocate_insn(const uint8_t* src, size_t len, uintptr_t src_va, uint8_t* dst, uintptr_t dst_va) {
    // Detect prefix length to locate primary opcode & ModRM
    size_t p = 0;
    while (p < len && (src[p] == 0x66 || src[p] == 0x67 || src[p] == 0xF0 ||
                       src[p] == 0xF2 || src[p] == 0xF3 || src[p] == 0x26 ||
                       src[p] == 0x2E || src[p] == 0x36 || src[p] == 0x3E ||
                       src[p] == 0x64 || src[p] == 0x65)) {
        ++p;
    }
    if (p < len && (src[p] & 0xF0) == 0x40) ++p; // REX

    if (p < len) {
        uint8_t op = src[p];
        // CALL rel32 / JMP rel32
        if ((op == 0xE8 || op == 0xE9) && len - p == 5) {
            int32_t rel = 0;
            std::memcpy(&rel, src + p + 1, 4);
            uintptr_t abs_target = src_va + len + rel;
            if (fits_rel32(dst_va + len, abs_target)) {
                std::memcpy(dst, src, len);
                int32_t new_rel = static_cast<int32_t>(abs_target - (dst_va + len));
                std::memcpy(dst + p + 1, &new_rel, 4);
                return len;
            }
            if (op == 0xE9) return emit_abs_jmp(dst, abs_target);
            return 0;
        }
        // JMP rel8 -> widen to JMP rel32 or abs jmp
        if (op == 0xEB && len - p == 2) {
            int8_t rel = static_cast<int8_t>(src[p + 1]);
            uintptr_t abs_target = src_va + len + rel;
            if (fits_rel32(dst_va + 5, abs_target)) {
                dst[0] = 0xE9;
                int32_t new_rel = static_cast<int32_t>(abs_target - (dst_va + 5));
                std::memcpy(dst + 1, &new_rel, 4);
                return 5;
            }
            return emit_abs_jmp(dst, abs_target);
        }
        // Jcc rel8 -> widen to 0F 8x rel32
        if (op >= 0x70 && op <= 0x7F && len - p == 2) {
            int8_t rel = static_cast<int8_t>(src[p + 1]);
            uintptr_t abs_target = src_va + len + rel;
            if (!fits_rel32(dst_va + 6, abs_target)) return 0;
            dst[0] = 0x0F;
            dst[1] = static_cast<uint8_t>(0x80 | (op & 0x0F));
            int32_t new_rel = static_cast<int32_t>(abs_target - (dst_va + 6));
            std::memcpy(dst + 2, &new_rel, 4);
            return 6;
        }
        // 0F 8x Jcc rel32
        if (op == 0x0F && p + 6 == len && src[p + 1] >= 0x80 && src[p + 1] <= 0x8F) {
            int32_t rel = 0;
            std::memcpy(&rel, src + p + 2, 4);
            uintptr_t abs_target = src_va + len + rel;
            if (!fits_rel32(dst_va + len, abs_target)) return 0;
            std::memcpy(dst, src, len);
            int32_t new_rel = static_cast<int32_t>(abs_target - (dst_va + len));
            std::memcpy(dst + p + 2, &new_rel, 4);
            return len;
        }
        // Check for RIP-relative ModRM (mod==0, rm==5)
        size_t modrm_off = 0;
        if (op == 0x0F && p + 2 < len) {
            uint8_t op2 = src[p + 1];
            if (op2 == 0x38 || op2 == 0x3A) modrm_off = p + 3;
            else if (has_modrm_0f(op2)) modrm_off = p + 2;
        } else if (has_modrm_1byte(op)) {
            modrm_off = p + 1;
        }
        if (modrm_off != 0 && modrm_off + 5 <= len) {
            uint8_t modrm = src[modrm_off];
            if ((modrm & 0xC7) == 0x05) {
                int32_t disp = 0;
                std::memcpy(&disp, src + modrm_off + 1, 4);
                uintptr_t abs_target = src_va + len + disp;
                if (!fits_rel32(dst_va + len, abs_target)) return 0;
                std::memcpy(dst, src, len);
                int32_t new_disp = static_cast<int32_t>(abs_target - (dst_va + len));
                std::memcpy(dst + modrm_off + 1, &new_disp, 4);
                return len;
            }
        }
    }

    std::memcpy(dst, src, len);
    return len;
}

} // namespace

// ===========================================================================
// InlineHook
// ===========================================================================
InlineHook::~InlineHook() {
    uninstall();
}

bool InlineHook::install(void* target, void* detour) {
    if (installed_ || !target || !detour) return false;

    const size_t tramp_alloc = 4096;
    void* mem = alloc_exec_near(target, tramp_alloc);
    if (!mem) return false;

    uintptr_t target_va = reinterpret_cast<uintptr_t>(target);
    uintptr_t tramp_va = reinterpret_cast<uintptr_t>(mem);
    uintptr_t detour_va = reinterpret_cast<uintptr_t>(detour);

    // If trampoline is within ±2GB of target, we only need 5 bytes at target
    // (a near JMP to a relay stub in the trampoline that jumps to detour).
    bool use_near = fits_rel32(target_va + 5, tramp_va);
    size_t min_patch = use_near ? 5 : 14;

    const uint8_t* code = static_cast<const uint8_t*>(target);
    size_t stolen = 0;
    uint8_t* dst = static_cast<uint8_t*>(mem);
    size_t dst_off = 0;

    while (stolen < min_patch) {
        size_t ilen = x64_insn_length(code + stolen, 32 - stolen);
        if (ilen == 0 || stolen + ilen > sizeof(orig_bytes_)) {
            munmap(mem, tramp_alloc);
            return false;
        }
        size_t w = relocate_insn(code + stolen, ilen, target_va + stolen, dst + dst_off, tramp_va + dst_off);
        if (w == 0) {
            munmap(mem, tramp_alloc);
            return false;
        }
        stolen += ilen;
        dst_off += w;
    }

    // Jump back to target + stolen
    dst_off += emit_abs_jmp(dst + dst_off, target_va + stolen);

    // Relay stub to detour (for 5-byte near jump)
    uintptr_t relay_va = tramp_va + dst_off;
    emit_abs_jmp(dst + dst_off, detour_va);

    std::memcpy(orig_bytes_, code, stolen);
    patch_len_ = stolen;

    if (!set_mem_prot(target, stolen, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        munmap(mem, tramp_alloc);
        return false;
    }

    uint8_t* patch = static_cast<uint8_t*>(target);
    if (use_near) {
        patch[0] = 0xE9;
        int32_t rel = static_cast<int32_t>(relay_va - (target_va + 5));
        std::memcpy(patch + 1, &rel, 4);
        for (size_t k = 5; k < stolen; ++k) patch[k] = 0x90;
    } else {
        emit_abs_jmp(patch, detour_va);
        for (size_t k = 14; k < stolen; ++k) patch[k] = 0x90;
    }

    __builtin___clear_cache(reinterpret_cast<char*>(patch), reinterpret_cast<char*>(patch + stolen));
    set_mem_prot(target, stolen, PROT_READ | PROT_EXEC);

    target_ = target;
    trampoline_ = mem;
    trampoline_alloc_size_ = tramp_alloc;
    installed_ = true;
    return true;
}

void InlineHook::uninstall() {
    if (!installed_) return;
    if (set_mem_prot(target_, patch_len_, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        std::memcpy(target_, orig_bytes_, patch_len_);
        __builtin___clear_cache(static_cast<char*>(target_), static_cast<char*>(target_) + patch_len_);
        set_mem_prot(target_, patch_len_, PROT_READ | PROT_EXEC);
    }
    if (trampoline_) {
        munmap(trampoline_, trampoline_alloc_size_);
        trampoline_ = nullptr;
    }
    installed_ = false;
}

// ===========================================================================
// VTableHook
// ===========================================================================
VTableHook::~VTableHook() {
    uninstall();
}

bool VTableHook::install(void** vtable, size_t index, void* detour) {
    if (installed_ || !vtable || !detour) return false;
    void** slot = vtable + index;
    if (!set_mem_prot(slot, sizeof(void*), PROT_READ | PROT_WRITE)) return false;
    original_ = *slot;
    *slot = detour;
    slot_ = slot;
    installed_ = true;
    return true;
}

void VTableHook::uninstall() {
    if (!installed_ || !slot_) return;
    if (set_mem_prot(slot_, sizeof(void*), PROT_READ | PROT_WRITE)) {
        *slot_ = original_;
    }
    slot_ = nullptr;
    original_ = nullptr;
    installed_ = false;
}

// ===========================================================================
// ElfModule
// ===========================================================================
bool ElfModule::open_loaded(const char* soname_substr) {
    struct FindCtx {
        const char* needle;
        uintptr_t base = 0;
        std::string path;
        bool found = false;
    } ctx{soname_substr};

    dl_iterate_phdr([](struct dl_phdr_info* info, size_t, void* data) -> int {
        auto* c = static_cast<FindCtx*>(data);
        if (info->dlpi_name && std::strstr(info->dlpi_name, c->needle) != nullptr) {
            c->base = static_cast<uintptr_t>(info->dlpi_addr);
            c->path = info->dlpi_name;
            c->found = true;
            return 1;
        }
        return 0;
    }, &ctx);

    if (!ctx.found || ctx.path.empty()) return false;
    return open_file(ctx.path, ctx.base);
}

bool ElfModule::open_file(const std::string& path, uintptr_t base_addr) {
    valid_ = false;
    base_ = base_addr;
    path_ = path;
    if (!parse_elf_file(path)) return false;
    valid_ = true;
    return true;
}

bool ElfModule::parse_elf_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    auto sz = f.tellg();
    if (sz < static_cast<std::streamoff>(sizeof(Elf64_Ehdr))) return false;
    data_.resize(static_cast<size_t>(sz));
    f.seekg(0);
    if (!f.read(reinterpret_cast<char*>(data_.data()), sz)) return false;

    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(data_.data());
    if (std::memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64) {
        return false;
    }

    if (eh->e_shoff == 0 || eh->e_shnum == 0 || eh->e_shstrndx >= eh->e_shnum) return false;
    if (eh->e_shoff + static_cast<uint64_t>(eh->e_shnum) * eh->e_shentsize > data_.size()) return false;

    sections_.clear();
    sections_.reserve(eh->e_shnum);
    for (uint16_t i = 0; i < eh->e_shnum; ++i) {
        const auto* sh = reinterpret_cast<const Elf64_Shdr*>(data_.data() + eh->e_shoff + i * eh->e_shentsize);
        Section s;
        s.type = sh->sh_type;
        s.flags = sh->sh_flags;
        s.addr = sh->sh_addr;
        s.offset = sh->sh_offset;
        s.size = sh->sh_size;
        s.entsize = sh->sh_entsize;
        sections_.push_back(std::move(s));
    }

    const Section& shstr = sections_[eh->e_shstrndx];
    text_ = nullptr;
    rodata_ = nullptr;
    for (uint16_t i = 0; i < eh->e_shnum; ++i) {
        const auto* sh = reinterpret_cast<const Elf64_Shdr*>(data_.data() + eh->e_shoff + i * eh->e_shentsize);
        if (shstr.offset + sh->sh_name < data_.size()) {
            sections_[i].name = reinterpret_cast<const char*>(data_.data() + shstr.offset + sh->sh_name);
        }
    }
    for (const auto& s : sections_) {
        if (s.name == ".text") text_ = &s;
        else if (s.name == ".rodata") rodata_ = &s;
    }

    // Parse R_X86_64_RELATIVE entries in .rela.dyn
    relas_by_offset_.clear();
    relas_by_addend_.clear();
    for (const auto& s : sections_) {
        if (s.name == ".rela.dyn" && s.entsize == sizeof(Elf64_Rela)) {
            size_t count = static_cast<size_t>(s.size / sizeof(Elf64_Rela));
            relas_by_offset_.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                const auto* r = reinterpret_cast<const Elf64_Rela*>(
                    data_.data() + s.offset + i * sizeof(Elf64_Rela));
                if (ELF64_R_TYPE(r->r_info) == R_X86_64_RELATIVE) {
                    relas_by_offset_.push_back({r->r_offset, static_cast<uint64_t>(r->r_addend)});
                }
            }
        }
    }
    relas_by_addend_ = relas_by_offset_;
    std::sort(relas_by_offset_.begin(), relas_by_offset_.end(),
              [](const RelaEntry& a, const RelaEntry& b) { return a.offset < b.offset; });
    std::sort(relas_by_addend_.begin(), relas_by_addend_.end(),
              [](const RelaEntry& a, const RelaEntry& b) { return a.addend < b.addend; });
    return text_ != nullptr;
}

bool ElfModule::va_to_file_offset(uint64_t file_va, size_t& out_off) const {
    for (const auto& s : sections_) {
        if (s.addr != 0 && s.type != SHT_NOBITS && file_va >= s.addr && file_va < s.addr + s.size) {
            out_off = static_cast<size_t>(s.offset + (file_va - s.addr));
            return out_off < data_.size();
        }
    }
    return false;
}

bool ElfModule::read_bytes(uintptr_t runtime_va, void* out, size_t len) const {
    if (!valid_ || runtime_va < base_) return false;
    size_t off = 0;
    if (!va_to_file_offset(runtime_va - base_, off)) return false;
    if (off + len > data_.size()) return false;
    std::memcpy(out, data_.data() + off, len);
    return true;
}

bool ElfModule::read_ptr(uintptr_t runtime_va, uintptr_t& out) const {
    if (!valid_ || runtime_va < base_) return false;
    uint64_t fva = runtime_va - base_;
    auto it = std::lower_bound(relas_by_offset_.begin(), relas_by_offset_.end(), fva,
                               [](const RelaEntry& e, uint64_t v) { return e.offset < v; });
    if (it != relas_by_offset_.end() && it->offset == fva) {
        out = base_ + static_cast<uintptr_t>(it->addend);
        return true;
    }
    uint64_t val = 0;
    if (!read_bytes(runtime_va, &val, sizeof(val))) return false;
    out = static_cast<uintptr_t>(val);
    return true;
}

std::vector<ElfVTableResult> ElfModule::find_vtable(const char* rtti_name) const {
    std::vector<ElfVTableResult> results;
    if (!valid_ || !rodata_ || !text_ || !rtti_name) return results;

    size_t nlen = std::strlen(rtti_name);
    std::vector<uint8_t> needle(nlen + 2);
    needle[0] = 0;
    std::memcpy(needle.data() + 1, rtti_name, nlen);
    needle[nlen + 1] = 0;

    const uint8_t* ro_begin = data_.data() + rodata_->offset;
    const uint8_t* ro_end = ro_begin + rodata_->size;
    auto it_name = std::search(ro_begin, ro_end, needle.begin(), needle.end());
    if (it_name == ro_end) return results;

    uint64_t name_fva = rodata_->addr + static_cast<uint64_t>((it_name - ro_begin) + 1);

    // Find all relocations pointing to `name_fva` (typeinfo::__type_name is at ti + 8)
    auto range1 = std::equal_range(
        relas_by_addend_.begin(), relas_by_addend_.end(), name_fva,
        [](const auto& a, const auto& b) {
            uint64_t va = 0, vb = 0;
            if constexpr (std::is_same_v<std::decay_t<decltype(a)>, RelaEntry>) va = a.addend; else va = a;
            if constexpr (std::is_same_v<std::decay_t<decltype(b)>, RelaEntry>) vb = b.addend; else vb = b;
            return va < vb;
        });

    for (auto r1 = range1.first; r1 != range1.second; ++r1) {
        if (r1->offset < 8) continue;
        uint64_t ti_fva = r1->offset - 8;

        // Find all relocations pointing to `ti_fva` (vtable[-1] == typeinfo*)
        auto range2 = std::equal_range(
            relas_by_addend_.begin(), relas_by_addend_.end(), ti_fva,
            [](const auto& a, const auto& b) {
                uint64_t va = 0, vb = 0;
                if constexpr (std::is_same_v<std::decay_t<decltype(a)>, RelaEntry>) va = a.addend; else va = a;
                if constexpr (std::is_same_v<std::decay_t<decltype(b)>, RelaEntry>) vb = b.addend; else vb = b;
                return va < vb;
            });

        for (auto r2 = range2.first; r2 != range2.second; ++r2) {
            if (r2->offset < 8) continue;
            int64_t top_off = 0;
            size_t top_file_off = 0;
            if (!va_to_file_offset(r2->offset - 8, top_file_off) || top_file_off + 8 > data_.size()) continue;
            std::memcpy(&top_off, data_.data() + top_file_off, 8);
            if (top_off < -0x8000 || top_off > 0) continue;

            uint64_t vt_fva = r2->offset + 8;
            ElfVTableResult res;
            res.top_offset = top_off;
            res.vtable_va = base_ + static_cast<uintptr_t>(vt_fva);

            for (size_t idx = 0; idx < 512; ++idx) {
                uintptr_t fn_va = 0;
                if (!read_ptr(res.vtable_va + idx * sizeof(void*), fn_va)) break;
                if (fn_va < base_ + text_->addr || fn_va >= base_ + text_->addr + text_->size) break;
                res.entries.push_back(fn_va);
            }
            if (!res.entries.empty()) {
                results.push_back(std::move(res));
            }
        }
    }

    return results;
}

void** ElfModule::find_primary_vtable(const char* rtti_name) const {
    auto vts = find_vtable(rtti_name);
    for (const auto& vt : vts) {
        if (vt.top_offset == 0) return reinterpret_cast<void**>(vt.vtable_va);
    }
    return nullptr;
}

std::vector<uintptr_t> ElfModule::find_strings(const char* needle_cstr, bool exact) const {
    std::vector<uintptr_t> out;
    if (!valid_ || !needle_cstr) return out;
    size_t nlen = std::strlen(needle_cstr);
    if (nlen == 0) return out;

    for (const auto& s : sections_) {
        if (s.addr == 0 || s.type == SHT_NOBITS) continue;
        if (s.name.rfind(".rodata", 0) != 0) continue;
        const uint8_t* begin = data_.data() + s.offset;
        const uint8_t* end = begin + s.size;
        const uint8_t* cur = begin;
        while (cur < end) {
            auto* found = static_cast<const uint8_t*>(::memmem(cur, static_cast<size_t>(end - cur), needle_cstr, nlen));
            if (!found) break;
            bool ok = true;
            if (exact) {
                bool start_ok = (found == begin || found[-1] == 0);
                bool end_ok = (found + nlen < end && found[nlen] == 0);
                ok = start_ok && end_ok;
            }
            if (ok) {
                const uint8_t* str_start = found;
                while (str_start > begin && str_start[-1] != 0) --str_start;
                uintptr_t va = base_ + static_cast<uintptr_t>(s.addr + static_cast<uint64_t>(str_start - begin));
                if (out.empty() || out.back() != va) out.push_back(va);
            }
            cur = found + 1;
        }
    }
    return out;
}

std::vector<uintptr_t> ElfModule::find_rip_xrefs(const std::vector<uintptr_t>& targets) const {
    std::vector<uintptr_t> hits;
    if (!valid_ || !text_ || targets.empty()) return hits;

    std::vector<uint64_t> fvas;
    fvas.reserve(targets.size());
    for (uintptr_t t : targets) {
        if (t >= base_) fvas.push_back(t - base_);
    }
    std::sort(fvas.begin(), fvas.end());

    const uint8_t* tb = data_.data() + text_->offset;
    const size_t tsz = static_cast<size_t>(text_->size);
    const uint64_t taddr = text_->addr;

    for (size_t i = 0; i + 6 <= tsz; ++i) {
        uint8_t op = tb[i];
        if ((op == 0x8D || op == 0x8B) && (tb[i + 1] & 0xC7) == 0x05) {
            int32_t disp = 0;
            std::memcpy(&disp, tb + i + 2, 4);
            uint64_t target_fva = taddr + i + 6 + disp;
            if (std::binary_search(fvas.begin(), fvas.end(), target_fva)) {
                // Include preceding REX prefix byte if present
                size_t insn_start = (i > 0 && (tb[i - 1] & 0xF0) == 0x40) ? (i - 1) : i;
                hits.push_back(base_ + static_cast<uintptr_t>(taddr + insn_start));
            }
        }
    }
    return hits;
}

std::vector<uintptr_t> ElfModule::find_pattern(const char* pattern, size_t max_results) const {
    std::vector<uintptr_t> hits;
    if (!valid_ || !text_ || !pattern) return hits;

    std::vector<int> bytes; // -1 = wildcard
    const char* p = pattern;
    while (*p) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        if (*p == '?') {
            bytes.push_back(-1);
            ++p;
            if (*p == '?') ++p;
        } else {
            char* endp = nullptr;
            unsigned long val = std::strtoul(p, &endp, 16);
            if (endp == p) break;
            bytes.push_back(static_cast<int>(val & 0xFF));
            p = endp;
        }
    }
    if (bytes.empty()) return hits;

    const uint8_t* tb = data_.data() + text_->offset;
    const size_t tsz = static_cast<size_t>(text_->size);
    const size_t plen = bytes.size();
    if (plen > tsz) return hits;

    int first = bytes[0];
    for (size_t i = 0; i + plen <= tsz; ++i) {
        if (first != -1 && tb[i] != static_cast<uint8_t>(first)) continue;
        bool match = true;
        for (size_t j = 1; j < plen; ++j) {
            if (bytes[j] != -1 && tb[i + j] != static_cast<uint8_t>(bytes[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            hits.push_back(base_ + static_cast<uintptr_t>(text_->addr + i));
            if (hits.size() >= max_results) break;
        }
    }
    return hits;
}

uintptr_t ElfModule::find_function_start(uintptr_t runtime_va, size_t max_back) const {
    if (!valid_ || !text_ || runtime_va < base_ + text_->addr) return 0;
    uint64_t fva = runtime_va - base_;
    if (fva < text_->addr || fva >= text_->addr + text_->size) return 0;

    size_t pos = static_cast<size_t>(fva - text_->addr);
    const uint8_t* tb = data_.data() + text_->offset;
    size_t stop = (pos > max_back) ? (pos - max_back) : 0;

    // Scan backwards for standard GCC/Clang frame prologue (`push rbp` followed by
    // `mov rbp, rsp` either immediately or after GCC-scheduled instructions, preceded
    // by padding/ret/int3 or sitting on a 16-byte function alignment boundary).
    const size_t tsz = static_cast<size_t>(text_->size);
    for (size_t i = pos; i > stop; --i) {
        if (tb[i] != 0x55) continue;
        bool boundary = (i == 0 || tb[i - 1] == 0xC3 || tb[i - 1] == 0x90 ||
                         tb[i - 1] == 0xCC || tb[i - 1] == 0x00 || tb[i - 1] == 0x66);
        bool aligned16 = (((text_->addr + i) & 0xFu) == 0);
        // Exact `push rbp; mov rbp, rsp`
        if ((boundary || aligned16) &&
            i + 4 <= tsz && tb[i + 1] == 0x48 && tb[i + 2] == 0x89 && tb[i + 3] == 0xE5) {
            return base_ + static_cast<uintptr_t>(text_->addr + i);
        }
        // GCC-scheduled prologue: `int3; int3; push rbp; ...; mov rbp, rsp` within 24 bytes
        if (i >= 2 && tb[i - 1] == 0xCC && tb[i - 2] == 0xCC) {
            size_t lim = std::min(tsz, i + 24);
            for (size_t j = i + 1; j + 3 <= lim; ++j) {
                if (tb[j] == 0x48 && tb[j + 1] == 0x89 && tb[j + 2] == 0xE5) {
                    return base_ + static_cast<uintptr_t>(text_->addr + i);
                }
            }
        }
    }
    return 0;
}

uintptr_t ElfModule::resolve_rip_rel(uintptr_t runtime_va, size_t disp_offset, size_t insn_len) const {
    int32_t disp = 0;
    if (!read_bytes(runtime_va + disp_offset, &disp, sizeof(disp))) return 0;
    return static_cast<uintptr_t>(static_cast<int64_t>(runtime_va + insn_len) + disp);
}

} // namespace hinaww
