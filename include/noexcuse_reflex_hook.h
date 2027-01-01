// Copyright (c) 2026 versodv. All Rights Reserved.
// Licensed under the Source-Available (All Rights Reserved) license in LICENSE.
#pragma once
// ============================================================================
// NoExcuse-QC Reflex / PCL Dual-Layer Hook Engine (Zero External Dependencies)
// ============================================================================
// Hooks NVIDIA Reflex & Streamline PCL entry points safely even when NoExcuse-FG
// is late-loaded (e.g. as an OptiScaler custom FG plugin):
//   Layer 1 (NVAPI / OptiScaler fakenvapi):
//     - nvapi_QueryInterface(0x852CD1D2) -> NvAPI_D3D_Sleep
//     - nvapi_QueryInterface(0xAC1CA9E0) -> NvAPI_D3D_SetSleepMode
//     - nvapi_QueryInterface(0xD9984C05) -> NvAPI_D3D_SetLatencyMarker
//   Layer 2 (NVIDIA Streamline):
//     - sl.reflex.dll!slGetPluginFunction("slReflexSleep")
//     - sl.reflex.dll!slGetPluginFunction("slReflexSetOptions")
//     - sl.pcl.dll!slGetPluginFunction("slPCLSetMarker")
//
// Safety invariants:
//   - Zero external hook libraries (pure Win32 VirtualAlloc/VirtualProtect).
//   - Prefers +/-2 GB near trampoline + 5-byte E9 rel32 patch with exact RIP-rel
//     relocation (safe on short MSVC/Clang prologues & existing Detours jumps!).
//   - Refuses to patch unrecognized opcodes or short-branch-crossing prologues.
//   - Restores exact original bytes on shutdown().
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <atomic>
#include <mutex>

namespace mfg {

// Standard NVAPI Reflex interface IDs
static constexpr uint32_t kNvApiId_D3D_Sleep            = 0x852CD1D2u;
static constexpr uint32_t kNvApiId_D3D_SetSleepMode     = 0xAC1CA9E0u;
static constexpr uint32_t kNvApiId_D3D_SetLatencyMarker = 0xD9984C05u;

// Standard NVAPI / Streamline marker IDs
static constexpr uint32_t kReflexMarker_SimulationStart = 0u;
static constexpr uint32_t kReflexMarker_PresentStart    = 4u;
static constexpr uint32_t kReflexMarker_PresentEnd      = 5u;

static constexpr int32_t kNvApiOk   = 0;
static constexpr int32_t kSlResOk   = 0;

// Partial ABI views (we always copy caller's full version-encoded byte length!)
struct NvSetSleepModeParamsView {
    uint32_t version;               // +0x00: sizeof | (ver << 16)
    uint8_t  bLowLatencyMode;       // +0x04
    uint8_t  bLowLatencyBoost;      // +0x05
    uint8_t  pad0[2];               // +0x06
    uint32_t minimumIntervalUs;     // +0x08
    uint8_t  bUseMarkersToOptimize; // +0x0C
};
static_assert(offsetof(NvSetSleepModeParamsView, minimumIntervalUs) == 8, "NV_SET_SLEEP_MODE_PARAMS offset mismatch");

struct NvLatencyMarkerParamsView {
    uint32_t version;               // +0x00
    uint32_t pad0;                  // +0x04
    uint64_t frameID;               // +0x08
    uint32_t markerType;            // +0x10
};
static_assert(offsetof(NvLatencyMarkerParamsView, markerType) == 16, "NV_LATENCY_MARKER_PARAMS offset mismatch");

// Streamline sl::ReflexOptions (inherits sl::BaseStructure: 8B next + 16B GUID + 8B version = 32B)
struct SlReflexOptionsView {
    void*    next;                  // +0x00
    uint8_t  structType[16];        // +0x08
    uint64_t structVersion;         // +0x18
    uint32_t mode;                  // +0x20: 0=Off, 1=LowLatency, 2=LowLatencyWithBoost
    uint32_t frameLimitUs;          // +0x24
    uint8_t  useMarkersToOptimize;  // +0x28
    uint8_t  pad0[1];               // +0x29
    uint16_t virtualKey;            // +0x2A
    uint32_t idThread;              // +0x2C
};
static_assert(offsetof(SlReflexOptionsView, mode) == 0x20, "sl::ReflexOptions mode offset mismatch");
static_assert(offsetof(SlReflexOptionsView, frameLimitUs) == 0x24, "sl::ReflexOptions frameLimitUs offset mismatch");
static_assert(sizeof(SlReflexOptionsView) == 0x30, "sl::ReflexOptions size mismatch");

namespace x64_detour {

struct DecodedInsn {
    int  len           = 0;     // 0 = unsupported / decode failed
    int  disp32Off     = -1;    // offset of RIP-relative disp32 or rel32 (E8/E9/0F 8x) inside insn
    bool isRipRel      = false; // ModRM mod==0 && rm==5
    bool isRel32Branch = false; // E8 call rel32, E9 jmp rel32, 0F 8x jcc rel32
    bool isShortBranch = false; // 70..7F, EB, E0..E3 (cannot safely cross stolen boundary)
    bool isRet         = false; // C2, C3, CB, CA
};

// Compact, table-validated x64 instruction length + RIP-relocation decoder covering standard
// MSVC / Clang / MinGW function prologues and Detours/MinHook thunks.
static inline DecodedInsn decodeInsn(const uint8_t* p, int maxLen) {
    DecodedInsn r{};
    if (!p || maxLen <= 0) return r;
    int i = 0;
    bool pfx66 = false;
    bool pfxF2 = false;
    bool pfxF3 = false;
    uint8_t rex = 0;

    // 1. Legacy prefixes (max 4)
    while (i < maxLen && i < 4) {
        const uint8_t b = p[i];
        if (b == 0x66) { pfx66 = true; ++i; continue; }
        if (b == 0xF2) { pfxF2 = true; ++i; continue; }
        if (b == 0xF3) { pfxF3 = true; ++i; continue; }
        if (b == 0x67 || b == 0xF0 || b == 0x2E || b == 0x3E || b == 0x26 || b == 0x36 || b == 0x64 || b == 0x65) {
            ++i;
            continue;
        }
        break;
    }
    if (i >= maxLen) return r;

    // 2. Optional REX prefix (0x40..0x4F)
    if ((p[i] & 0xF0u) == 0x40u) {
        rex = p[i++];
        if (i >= maxLen) return r;
    }
    const bool rexW = (rex & 0x08u) != 0;

    auto decodeModRm = [&](int immBytes) -> bool {
        if (i >= maxLen) return false;
        const uint8_t modrm = p[i++];
        const uint8_t mod = (modrm >> 6) & 3u;
        const uint8_t rm  = modrm & 7u;
        if (mod != 3u && rm == 4u) {
            if (i >= maxLen) return false;
            const uint8_t sib = p[i++];
            const uint8_t base = sib & 7u;
            if (mod == 0u && base == 5u) {
                if (i + 4 > maxLen) return false;
                i += 4;
            }
        }
        if (mod == 0u && rm == 5u) {
            if (i + 4 > maxLen) return false;
            r.disp32Off = i;
            r.isRipRel = true;
            i += 4;
        } else if (mod == 1u) {
            if (i + 1 > maxLen) return false;
            i += 1;
        } else if (mod == 2u) {
            if (i + 4 > maxLen) return false;
            i += 4;
        }
        if (i + immBytes > maxLen) return false;
        i += immBytes;
        return true;
    };

    const uint8_t op = p[i++];

    // Two-byte 0F xx opcodes
    if (op == 0x0F) {
        if (i >= maxLen) return r;
        const uint8_t op2 = p[i++];
        // CET ENDBR64 (F3 0F 1E FA) / multi-byte NOP (0F 1F /0)
        if (op2 == 0x1E && pfxF3) {
            if (i >= maxLen) return r;
            ++i; // modrm (0xFA)
            r.len = i;
            return r;
        }
        if (op2 == 0x1F || op2 == 0x18 || op2 == 0x0D) {
            if (!decodeModRm(0)) return r;
            r.len = i;
            return r;
        }
        // Jcc rel32 (0F 80..8F)
        if (op2 >= 0x80 && op2 <= 0x8F) {
            if (i + 4 > maxLen) return r;
            r.disp32Off = i;
            r.isRel32Branch = true;
            i += 4;
            r.len = i;
            return r;
        }
        // Common SSE/MOV/CMOV/SETcc/MOVZX/MOVSX/IMUL/BTx (ModRM, no imm)
        if ((op2 >= 0x10 && op2 <= 0x17) ||
            (op2 >= 0x28 && op2 <= 0x2F) ||
            (op2 >= 0x40 && op2 <= 0x4F) ||
            (op2 >= 0x50 && op2 <= 0x7E) ||
            (op2 >= 0x90 && op2 <= 0x9F) ||
            op2 == 0xAF || op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF ||
            op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB || op2 == 0xBC || op2 == 0xBD ||
            op2 == 0xD6) {
            if (!decodeModRm(0)) return r;
            r.len = i;
            return r;
        }
        // SSE/SHLD/SHRD/BT imm8 (ModRM + imm8)
        if (op2 == 0x70 || op2 == 0x71 || op2 == 0x72 || op2 == 0x73 ||
            op2 == 0xA4 || op2 == 0xAC || op2 == 0xBA || op2 == 0xC2 || op2 == 0xC4 || op2 == 0xC5 || op2 == 0xC6) {
            if (!decodeModRm(1)) return r;
            r.len = i;
            return r;
        }
        // 3-byte 0F 38 xx / 0F 3A xx
        if (op2 == 0x38 || op2 == 0x3A) {
            if (i >= maxLen) return r;
            ++i; // op3
            if (!decodeModRm(op2 == 0x3A ? 1 : 0)) return r;
            r.len = i;
            return r;
        }
        return r;
    }

    // 1-byte opcodes
    // PUSH/POP reg (50..5F), NOP/XCHG (90..97), CDQE/CQO (98/99), INT3 (CC), LEAVE (C9)
    if ((op >= 0x50 && op <= 0x5F) || (op >= 0x90 && op <= 0x99) || op == 0xC9 || op == 0xCC) {
        r.len = i;
        return r;
    }
    // RET (C3, CB) / RET imm16 (C2, CA)
    if (op == 0xC3 || op == 0xCB) {
        r.isRet = true;
        r.len = i;
        return r;
    }
    if (op == 0xC2 || op == 0xCA) {
        if (i + 2 > maxLen) return r;
        i += 2;
        r.isRet = true;
        r.len = i;
        return r;
    }
    // Short branches (70..7F, EB, E0..E3)
    if ((op >= 0x70 && op <= 0x7F) || op == 0xEB || (op >= 0xE0 && op <= 0xE3)) {
        if (i + 1 > maxLen) return r;
        i += 1;
        r.isShortBranch = true;
        r.len = i;
        return r;
    }
    // CALL rel32 (E8) / JMP rel32 (E9)
    if (op == 0xE8 || op == 0xE9) {
        if (i + 4 > maxLen) return r;
        r.disp32Off = i;
        r.isRel32Branch = true;
        i += 4;
        r.len = i;
        return r;
    }
    // ALU r/m, r & r, r/m (00..03, 08..0B, 10..13, 18..1B, 20..23, 28..2B, 30..33, 38..3B)
    if ((op & 0xC4u) == 0x00u && (op & 0x07u) <= 3u) {
        if (!decodeModRm(0)) return r;
        r.len = i;
        return r;
    }
    // ALU AL, imm8 (x4) / ALU rAX, imm32 (x5)
    if ((op & 0xC7u) == 0x04u) {
        if (i + 1 > maxLen) return r;
        r.len = i + 1;
        return r;
    }
    if ((op & 0xC7u) == 0x05u) {
        const int imm = (pfx66 && !rexW) ? 2 : 4;
        if (i + imm > maxLen) return r;
        r.len = i + imm;
        return r;
    }
    // MOVSXD (63), TEST/XCHG/MOV/LEA (84..8B, 8D), POP r/m (8F), D0..D3 shifts
    if (op == 0x63 || (op >= 0x84 && op <= 0x8B) || op == 0x8D || op == 0x8F || (op >= 0xD0 && op <= 0xD3)) {
        if (!decodeModRm(0)) return r;
        r.len = i;
        return r;
    }
    // PUSH imm8 (6A) / PUSH imm32 (68)
    if (op == 0x6A) {
        if (i + 1 > maxLen) return r;
        r.len = i + 1;
        return r;
    }
    if (op == 0x68) {
        const int imm = (pfx66 && !rexW) ? 2 : 4;
        if (i + imm > maxLen) return r;
        r.len = i + imm;
        return r;
    }
    // IMUL r, r/m, imm32 (69) / imm8 (6B)
    if (op == 0x69 || op == 0x6B) {
        const int imm = (op == 0x6B) ? 1 : ((pfx66 && !rexW) ? 2 : 4);
        if (!decodeModRm(imm)) return r;
        r.len = i;
        return r;
    }
    // Grp1 ALU r/m, imm8 (80, 83) / imm32 (81)
    if (op == 0x80 || op == 0x83) {
        if (!decodeModRm(1)) return r;
        r.len = i;
        return r;
    }
    if (op == 0x81) {
        const int imm = (pfx66 && !rexW) ? 2 : 4;
        if (!decodeModRm(imm)) return r;
        r.len = i;
        return r;
    }
    // TEST AL, imm8 (A8) / rAX, imm32 (A9)
    if (op == 0xA8) {
        if (i + 1 > maxLen) return r;
        r.len = i + 1;
        return r;
    }
    if (op == 0xA9) {
        const int imm = (pfx66 && !rexW) ? 2 : 4;
        if (i + imm > maxLen) return r;
        r.len = i + imm;
        return r;
    }
    // MOV reg8, imm8 (B0..B7) / MOV reg, imm32 or imm64 (B8..BF)
    if (op >= 0xB0 && op <= 0xB7) {
        if (i + 1 > maxLen) return r;
        r.len = i + 1;
        return r;
    }
    if (op >= 0xB8 && op <= 0xBF) {
        const int imm = rexW ? 8 : (pfx66 ? 2 : 4);
        if (i + imm > maxLen) return r;
        r.len = i + imm;
        return r;
    }
    // Shift r/m, imm8 (C0, C1) / MOV r/m8, imm8 (C6) / MOV r/m, imm32 (C7)
    if (op == 0xC0 || op == 0xC1 || op == 0xC6) {
        if (!decodeModRm(1)) return r;
        r.len = i;
        return r;
    }
    if (op == 0xC7) {
        const int imm = (pfx66 && !rexW) ? 2 : 4;
        if (!decodeModRm(imm)) return r;
        r.len = i;
        return r;
    }
    // Grp3 F6 (TEST has imm8 when reg==0/1), F7 (TEST has imm32 when reg==0/1)
    if (op == 0xF6 || op == 0xF7) {
        if (i >= maxLen) return r;
        const uint8_t reg = (p[i] >> 3) & 7u;
        int imm = 0;
        if (reg == 0u || reg == 1u) {
            imm = (op == 0xF6) ? 1 : ((pfx66 && !rexW) ? 2 : 4);
        }
        if (!decodeModRm(imm)) return r;
        r.len = i;
        return r;
    }
    // Grp4/5 FE, FF (INC/DEC/CALL/JMP/PUSH r/m)
    if (op == 0xFE || op == 0xFF) {
        if (!decodeModRm(0)) return r;
        r.len = i;
        return r;
    }
    (void)pfxF2;
    return r;
}

static inline uint8_t* allocNearExecutablePage(void* target) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = std::max<uintptr_t>(si.dwAllocationGranularity, 0x10000u);
    const uintptr_t base = reinterpret_cast<uintptr_t>(target);
    const uintptr_t maxSpan = 0x70000000ULL; // +/-1.75 GB (safely inside +/-2 GB rel32)
    const uintptr_t minAddr = (base > maxSpan) ? (base - maxSpan) : gran;
    const uintptr_t maxAddr = base + maxSpan;

    // Search outward from target (+/- gran, +/- 2*gran, ...) for a free region
    for (int dir = 0; dir < 2; ++dir) {
        uintptr_t cur = (dir == 0) ? ((base + gran) & ~(gran - 1u)) : ((base & ~(gran - 1u)) - gran);
        for (int steps = 0; steps < 4096; ++steps) {
            if (cur < minAddr || cur > maxAddr) break;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) break;
            if (mbi.State == MEM_FREE && mbi.RegionSize >= 4096) {
                uintptr_t tryAddr = (dir == 0)
                    ? ((reinterpret_cast<uintptr_t>(mbi.BaseAddress) + gran - 1u) & ~(gran - 1u))
                    : ((reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize - gran) & ~(gran - 1u));
                if (tryAddr >= minAddr && tryAddr <= maxAddr) {
                    void* p = VirtualAlloc(reinterpret_cast<LPVOID>(tryAddr), 4096,
                                           MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                    if (p) return reinterpret_cast<uint8_t*>(p);
                }
            }
            if (dir == 0) {
                uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                if (next <= cur) break;
                cur = (next + gran - 1u) & ~(gran - 1u);
            } else {
                uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                if (regionBase <= gran) break;
                cur = (regionBase - gran) & ~(gran - 1u);
            }
        }
    }
    return nullptr;
}

class InlineDetour {
public:
    bool install(void* targetFn, void* detourFn) {
        if (!targetFn || !detourFn || m_active) return false;
        uint8_t* target = reinterpret_cast<uint8_t*>(targetFn);

        // Allocate a +/-2GB near page so we only overwrite 5 bytes (E9 rel32) at target!
        // Layout inside the 4096-byte page:
        //   [0x00..0x0D] Relay jump: FF 25 00 00 00 00 [detourFn (8B)]
        //   [0x10..0x5F] Trampoline: stolen instructions (relocated) + FF 25 00 00 00 00 [target + stolenLen (8B)]
        uint8_t* page = allocNearExecutablePage(target);
        const bool useNear5 = (page != nullptr);
        if (!page) {
            page = reinterpret_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
            if (!page) return false;
        }
        const int minPatchLen = useNear5 ? 5 : 14;
        // Never overwrite an inline 14-byte FF 25 00 00 00 00 [addr64] jump using a 14-byte patch (would clobber [addr64])
        if (!useNear5 && target[0] == 0xFF && target[1] == 0x25 &&
            target[2] == 0x00 && target[3] == 0x00 && target[4] == 0x00 && target[5] == 0x00) {
            VirtualFree(page, 0, MEM_RELEASE);
            return false;
        }

        // Decode whole instructions covering >= minPatchLen bytes
        uint8_t* tramp = page + 0x10;
        int stolen = 0;
        int trampLen = 0;
        bool decodeOk = true;
        while (stolen < minPatchLen) {
            DecodedInsn ins = decodeInsn(target + stolen, 32);
            if (ins.len <= 0 || ins.len > 15 || ins.isShortBranch) {
                decodeOk = false;
                break;
            }
            if (ins.isRet && stolen + ins.len < minPatchLen) {
                decodeOk = false;
                break;
            }
            if (trampLen + ins.len + 16 > 96) {
                decodeOk = false;
                break;
            }
            memcpy(tramp + trampLen, target + stolen, (size_t)ins.len);
            if (ins.isRipRel || ins.isRel32Branch) {
                int32_t oldDisp = 0;
                memcpy(&oldDisp, target + stolen + ins.disp32Off, 4);
                const int64_t origNext = reinterpret_cast<int64_t>(target + stolen + ins.len);
                const int64_t absDest  = origNext + (int64_t)oldDisp;
                const int64_t newNext  = reinterpret_cast<int64_t>(tramp + trampLen + ins.len);
                const int64_t newDisp  = absDest - newNext;
                if (newDisp < INT32_MIN || newDisp > INT32_MAX) {
                    decodeOk = false;
                    break;
                }
                int32_t patchedDisp = (int32_t)newDisp;
                memcpy(tramp + trampLen + ins.disp32Off, &patchedDisp, 4);
            }
            stolen   += ins.len;
            trampLen += ins.len;
        }

        if (!decodeOk || stolen < minPatchLen || stolen > 32) {
            VirtualFree(page, 0, MEM_RELEASE);
            return false;
        }

        // Write relay jump at page+0x00 -> detourFn
        page[0] = 0xFF; page[1] = 0x25;
        page[2] = 0x00; page[3] = 0x00; page[4] = 0x00; page[5] = 0x00;
        uint64_t dAddr = reinterpret_cast<uint64_t>(detourFn);
        memcpy(page + 6, &dAddr, 8);

        // Append absolute jump at end of trampoline -> target + stolen
        uint8_t* tEnd = tramp + trampLen;
        tEnd[0] = 0xFF; tEnd[1] = 0x25;
        tEnd[2] = 0x00; tEnd[3] = 0x00; tEnd[4] = 0x00; tEnd[5] = 0x00;
        uint64_t resumeAddr = reinterpret_cast<uint64_t>(target + stolen);
        memcpy(tEnd + 6, &resumeAddr, 8);

        // Verify near rel32 range before patching target
        int32_t jmpRel32 = 0;
        if (useNear5) {
            const int64_t diff = reinterpret_cast<int64_t>(page) - reinterpret_cast<int64_t>(target + 5);
            if (diff < INT32_MIN || diff > INT32_MAX) {
                VirtualFree(page, 0, MEM_RELEASE);
                return false;
            }
            jmpRel32 = (int32_t)diff;
        }

        DWORD oldPgProt = 0;
        VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &oldPgProt);
        FlushInstructionCache(GetCurrentProcess(), page, 4096);

        memcpy(m_origBytes, target, (size_t)stolen);
        DWORD oldProt = 0;
        if (!VirtualProtect(target, (size_t)stolen, PAGE_EXECUTE_READWRITE, &oldProt)) {
            VirtualFree(page, 0, MEM_RELEASE);
            return false;
        }

        if (useNear5) {
            target[0] = 0xE9;
            memcpy(target + 1, &jmpRel32, 4);
            for (int k = 5; k < stolen; ++k) target[k] = 0x90;
        } else {
            target[0] = 0xFF; target[1] = 0x25;
            target[2] = 0x00; target[3] = 0x00; target[4] = 0x00; target[5] = 0x00;
            memcpy(target + 6, &dAddr, 8);
            for (int k = 14; k < stolen; ++k) target[k] = 0x90;
        }

        DWORD dummy = 0;
        VirtualProtect(target, (size_t)stolen, oldProt, &dummy);
        FlushInstructionCache(GetCurrentProcess(), target, (size_t)stolen);

        m_target   = target;
        m_page     = page;
        m_tramp    = tramp;
        m_stolen   = stolen;
        m_active   = true;
        return true;
    }

    void uninstall() {
        if (!m_active || !m_target) return;
        DWORD oldProt = 0;
        if (VirtualProtect(m_target, (size_t)m_stolen, PAGE_EXECUTE_READWRITE, &oldProt)) {
            memcpy(m_target, m_origBytes, (size_t)m_stolen);
            DWORD dummy = 0;
            VirtualProtect(m_target, (size_t)m_stolen, oldProt, &dummy);
            FlushInstructionCache(GetCurrentProcess(), m_target, (size_t)m_stolen);
        }
        // Keep m_page leaked? No — free cleanly on explicit uninstall/shutdown when no calls in-flight.
        if (m_page) {
            VirtualFree(m_page, 0, MEM_RELEASE);
            m_page = nullptr;
        }
        m_target = nullptr;
        m_tramp  = nullptr;
        m_stolen = 0;
        m_active = false;
    }

    bool active() const { return m_active; }
    void* target() const { return m_target; }
    void* trampoline() const { return m_tramp; }

private:
    uint8_t* m_target = nullptr;
    uint8_t* m_page   = nullptr;
    void*    m_tramp  = nullptr;
    uint8_t  m_origBytes[32]{};
    int      m_stolen = 0;
    bool     m_active = false;
};

} // namespace x64_detour

// Callback interface implemented by NoExcuseQC to decouple hook transport from QueueCut control logic
struct ReflexHookCallbacks {
    void* userCtx = nullptr;
    // Returns true if QueueCut wants to SWALLOW (override) origSleep() and handle pacing itself
    bool (*onSleepBegin)(void* ctx, bool fromStreamline, bool isRealNvidia, bool* outRunQueueCut) = nullptr;
    void (*onSleepEnd)(void* ctx, bool fromStreamline, bool isRealNvidia, double hostSleepMs, bool swallowed, bool runQueueCut) = nullptr;
    // Returns true if QueueCut wants to pass bLowLatencyMode=false to origSetSleepMode (OptiScaler takeover)
    bool (*onNvSetSleepMode)(void* ctx, IUnknown* pDev, const uint8_t* rawParams, uint32_t paramBytes,
                             bool lowLatencyOn, uint32_t minIntervalUs, bool isRealNvidia) = nullptr;
    bool (*onSlSetOptions)(void* ctx, const SlReflexOptionsView* opts) = nullptr;
    void (*onMarker)(void* ctx, uint32_t markerType, uint64_t frameId, bool fromStreamline) = nullptr;
};

// Manages dual-layer Reflex/PCL hooks (NVAPI/fakenvapi + Streamline sl.reflex/sl.pcl)
class ReflexHookManager {
public:
    using LogFn              = void(*)(const char*, ...);
    using PfnNvQueryIface    = void*   (__cdecl*)(uint32_t id);
    using PfnNvD3DSleep      = int32_t (__cdecl*)(IUnknown* pDev);
    using PfnNvSetSleepMode  = int32_t (__cdecl*)(IUnknown* pDev, void* pParams);
    using PfnNvSetMarker     = int32_t (__cdecl*)(IUnknown* pDev, void* pParams);
    using PfnSlGetPluginFn   = void*   (*)(const char* name);
    using PfnSlReflexSleep   = int32_t (*)(const void* frameToken);
    using PfnSlReflexSetOpt  = int32_t (*)(const void* options);
    using PfnSlPclSetMarker  = int32_t (*)(uint32_t marker, const void* frameToken);

    std::atomic<bool>     nvSleepHooked{false};
    std::atomic<bool>     nvModeHooked{false};
    std::atomic<bool>     nvMarkerHooked{false};
    std::atomic<bool>     slSleepHooked{false};
    std::atomic<bool>     slModeHooked{false};
    std::atomic<bool>     slMarkerHooked{false};
    std::atomic<bool>     nvModuleIsRealNvidia{false};

    ReflexHookManager() {
        QueryPerformanceFrequency(&m_qpcFreq);
        if (m_qpcFreq.QuadPart <= 0) m_qpcFreq.QuadPart = 10000000LL;
    }

    ~ReflexHookManager() {
        shutdown();
    }

    void init(LogFn logFn, const ReflexHookCallbacks& cb) {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_log = logFn;
        m_cb  = cb;
        s_inst.store(this, std::memory_order_release);
    }

    void setOptiModule(HMODULE hOpti) {
        if (hOpti) m_optiMod.store(hOpti, std::memory_order_release);
    }

    bool anyHookInstalled() const {
        return nvSleepHooked.load(std::memory_order_acquire) ||
               slSleepHooked.load(std::memory_order_acquire) ||
               nvMarkerHooked.load(std::memory_order_acquire) ||
               slMarkerHooked.load(std::memory_order_acquire);
    }

    // Throttled lazy discovery (safe to call from hot Present path; probes at most every 1500ms)
    void probeAndAttach(bool optiHosted, bool isNvidiaGpu) {
        const uint64_t now = GetTickCount64();
        const uint64_t prev = m_lastProbeTick.load(std::memory_order_relaxed);
        if (prev != 0ULL && (now - prev) < 1500ULL) return;
        m_lastProbeTick.store(now, std::memory_order_relaxed);

        // If all primary hooks are already active, skip lock
        if (nvSleepHooked.load(std::memory_order_acquire) &&
            slSleepHooked.load(std::memory_order_acquire) &&
            slMarkerHooked.load(std::memory_order_acquire)) {
            return;
        }

        std::lock_guard<std::mutex> lk(m_mtx);

        // Layer 1: NVAPI (OptiScaler built-in fakenvapi OR nvapi64.dll)
        if (!nvSleepHooked.load(std::memory_order_relaxed)) {
            HMODULE hNvMod = nullptr;
            bool isRealSysNvapi = false;
            if (optiHosted) {
                HMODULE hOpti = m_optiMod.load(std::memory_order_acquire);
                if (hOpti && GetProcAddress(hOpti, "nvapi_QueryInterface")) {
                    hNvMod = hOpti;
                }
            }
            if (!hNvMod) {
                HMODULE hNv64 = GetModuleHandleA("nvapi64.dll");
                if (hNv64 && GetProcAddress(hNv64, "nvapi_QueryInterface")) {
                    hNvMod = hNv64;
                    isRealSysNvapi = isRealSystem32Nvapi(hNv64, isNvidiaGpu);
                }
            }
            if (!hNvMod && optiHosted) {
                // Fallback scan for common OptiScaler proxy filenames if OptiPluginInit hasn't set hOpti yet
                static const char* kOptiNames[] = {
                    "dxgi.dll", "version.dll", "winmm.dll", "dbghelp.dll", "d3d12.dll", "OptiScaler.dll"
                };
                for (const char* nm : kOptiNames) {
                    HMODULE hm = GetModuleHandleA(nm);
                    if (hm && GetProcAddress(hm, "nvapi_QueryInterface")) {
                        hNvMod = hm;
                        break;
                    }
                }
            }
            if (hNvMod) {
                nvModuleIsRealNvidia.store(isRealSysNvapi, std::memory_order_release);
                auto pQi = reinterpret_cast<PfnNvQueryIface>(GetProcAddress(hNvMod, "nvapi_QueryInterface"));
                if (pQi) {
                    void* fnSleep  = pQi(kNvApiId_D3D_Sleep);
                    void* fnMode   = pQi(kNvApiId_D3D_SetSleepMode);
                    void* fnMarker = pQi(kNvApiId_D3D_SetLatencyMarker);
                    char modName[64] = {};
                    getModuleBaseName(hNvMod, modName, sizeof(modName));
                    attachNvTargetsLocked(fnSleep, fnMode, fnMarker, isRealSysNvapi, modName);
                }
            }
        }

        // Layer 2: Streamline sl.reflex.dll & sl.pcl.dll
        if (!slSleepHooked.load(std::memory_order_relaxed)) {
            if (HMODULE hSlR = GetModuleHandleA("sl.reflex.dll")) {
                auto pGet = reinterpret_cast<PfnSlGetPluginFn>(GetProcAddress(hSlR, "slGetPluginFunction"));
                if (pGet) {
                    void* fnSlSleep = pGet("slReflexSleep");
                    void* fnSlOpts  = pGet("slReflexSetOptions");
                    attachStreamlineReflexLocked(fnSlSleep, fnSlOpts);
                }
            }
        }
        if (!slMarkerHooked.load(std::memory_order_relaxed)) {
            if (HMODULE hSlP = GetModuleHandleA("sl.pcl.dll")) {
                auto pGet = reinterpret_cast<PfnSlGetPluginFn>(GetProcAddress(hSlP, "slGetPluginFunction"));
                if (pGet) {
                    void* fnPclMarker = pGet("slPCLSetMarker");
                    attachStreamlinePclLocked(fnPclMarker);
                }
            }
        }
    }

    // Direct hook installation helper (also used by synthetic stress tests Case 58!)
    bool installDirectTargets(void* fnNvSleep, void* fnNvMode, void* fnNvMarker,
                              void* fnSlSleep, void* fnSlOpts, void* fnSlPclMarker,
                              bool isRealNvidia, const char* label = "direct") {
        std::lock_guard<std::mutex> lk(m_mtx);
        nvModuleIsRealNvidia.store(isRealNvidia, std::memory_order_release);
        bool ok = false;
        if (fnNvSleep || fnNvMode || fnNvMarker) {
            ok |= attachNvTargetsLocked(fnNvSleep, fnNvMode, fnNvMarker, isRealNvidia, label);
        }
        if (fnSlSleep || fnSlOpts) {
            ok |= attachStreamlineReflexLocked(fnSlSleep, fnSlOpts);
        }
        if (fnSlPclMarker) {
            ok |= attachStreamlinePclLocked(fnSlPclMarker);
        }
        return ok;
    }

    // Cleanly disarm OptiScaler fakenvapi's internal AL2/LFX/XeLL once on late takeover
    void disarmHostSleepMode(IUnknown* pDev) {
        if (nvModuleIsRealNvidia.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lk(m_savedMtx);
        if (m_hostDisarmed) return;
        auto origMode = reinterpret_cast<PfnNvSetSleepMode>(m_detNvMode.trampoline());
        if (pDev && origMode) {
            uint8_t buf[128] = {};
            if (m_hasSavedNvMode && m_savedNvModeLen >= 16u && m_savedNvModeLen <= sizeof(buf)) {
                memcpy(buf, m_savedNvMode, m_savedNvModeLen);
            } else {
                // Default NV_SET_SLEEP_MODE_PARAMS_V1 layout (48 bytes: (1<<16)|48)
                const uint32_t ver = (1u << 16) | 48u;
                memcpy(buf, &ver, 4);
            }
            buf[4] = 0u; // bLowLatencyMode = false
            buf[5] = 0u; // bLowLatencyBoost = false
            origMode(pDev, buf);
            m_hostDisarmed = true;
            if (m_log) {
                m_log("[RDNA-MLFG] NoExcuse-QC (Reflex): Disarmed host fakenvapi LowLatencyMode (bLowLatencyMode=0) for clean QueueCut takeover\n");
            }
        }
        auto origSlOpt = reinterpret_cast<PfnSlReflexSetOpt>(m_detSlMode.trampoline());
        if (origSlOpt && m_hasSavedSlOpt) {
            SlReflexOptionsView copy = m_savedSlOpt;
            copy.mode = 0u; // eReflexModeOff
            origSlOpt(&copy);
            if (!m_hostDisarmed && m_log) {
                m_log("[RDNA-MLFG] NoExcuse-QC (Reflex): Disarmed Streamline ReflexOptions (mode=Off) for clean QueueCut takeover\n");
            }
            m_hostDisarmed = true;
        }
    }

    // Replay game's original saved SetSleepMode / slReflexSetOptions when user turns QueueCut -> Off live!
    void restoreSavedHostSleepMode() {
        std::lock_guard<std::mutex> lk(m_savedMtx);
        if (!m_hostDisarmed) return;
        m_hostDisarmed = false;
        auto origMode = reinterpret_cast<PfnNvSetSleepMode>(m_detNvMode.trampoline());
        if (origMode && m_hasSavedNvMode && m_savedNvDev) {
            uint8_t buf[128] = {};
            memcpy(buf, m_savedNvMode, m_savedNvModeLen);
            origMode(m_savedNvDev, buf);
            if (m_log) {
                m_log("[RDNA-MLFG] NoExcuse-QC (Reflex): Restored host fakenvapi SleepMode (QueueCut=Off handback)\n");
            }
        }
        auto origSlOpt = reinterpret_cast<PfnSlReflexSetOpt>(m_detSlMode.trampoline());
        if (origSlOpt && m_hasSavedSlOpt) {
            SlReflexOptionsView copy = m_savedSlOpt;
            origSlOpt(&copy);
        }
    }

    void shutdown() {
        restoreSavedHostSleepMode();
        std::lock_guard<std::mutex> lk(m_mtx);
        m_detNvSleep.uninstall();
        m_detNvMode.uninstall();
        m_detNvMarker.uninstall();
        m_detSlSleep.uninstall();
        m_detSlMode.uninstall();
        m_detSlMarker.uninstall();
        nvSleepHooked.store(false, std::memory_order_release);
        nvModeHooked.store(false, std::memory_order_release);
        nvMarkerHooked.store(false, std::memory_order_release);
        slSleepHooked.store(false, std::memory_order_release);
        slModeHooked.store(false, std::memory_order_release);
        slMarkerHooked.store(false, std::memory_order_release);
        m_lastProbeTick.store(0, std::memory_order_relaxed);
        if (s_inst.load(std::memory_order_relaxed) == this) {
            s_inst.store(nullptr, std::memory_order_release);
        }
    }

private:
    static inline std::atomic<ReflexHookManager*> s_inst{nullptr};
    static inline thread_local int tls_sleepDepth = 0;

    std::mutex               m_mtx;
    std::mutex               m_savedMtx;
    LogFn                    m_log = nullptr;
    ReflexHookCallbacks      m_cb{};
    LARGE_INTEGER            m_qpcFreq{};
    std::atomic<HMODULE>     m_optiMod{nullptr};
    std::atomic<uint64_t>    m_lastProbeTick{0};

    x64_detour::InlineDetour m_detNvSleep;
    x64_detour::InlineDetour m_detNvMode;
    x64_detour::InlineDetour m_detNvMarker;
    x64_detour::InlineDetour m_detSlSleep;
    x64_detour::InlineDetour m_detSlMode;
    x64_detour::InlineDetour m_detSlMarker;

    IUnknown*                m_savedNvDev = nullptr;
    uint8_t                  m_savedNvMode[128]{};
    uint32_t                 m_savedNvModeLen = 0;
    bool                     m_hasSavedNvMode = false;
    SlReflexOptionsView      m_savedSlOpt{};
    bool                     m_hasSavedSlOpt = false;
    bool                     m_hostDisarmed = false;

    static void getModuleBaseName(HMODULE hMod, char* out, size_t cap) {
        if (!out || cap == 0) return;
        out[0] = '\0';
        char path[MAX_PATH] = {};
        DWORD len = GetModuleFileNameA(hMod, path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) return;
        const char* base = path;
        for (const char* p = path; *p; ++p) {
            if (*p == '\\' || *p == '/') base = p + 1;
        }
        snprintf(out, cap, "%s", base);
    }

    static bool isRealSystem32Nvapi(HMODULE hNv, bool isNvidiaGpu) {
        if (!hNv || !isNvidiaGpu) return false;
        char modPath[MAX_PATH] = {};
        char sysDir[MAX_PATH]  = {};
        DWORD ml = GetModuleFileNameA(hNv, modPath, MAX_PATH);
        UINT  sl = GetSystemDirectoryA(sysDir, MAX_PATH);
        if (ml == 0 || sl == 0 || ml >= MAX_PATH || sl >= MAX_PATH) return false;
        // Real NVIDIA driver nvapi64.dll lives under System32 (or DriverStore\FileRepository)
        if (_strnicmp(modPath, sysDir, sl) == 0) return true;
        if (strstr(modPath, "\\DriverStore\\") != nullptr || strstr(modPath, "\\driverstore\\") != nullptr) return true;
        return false;
    }

    bool isAddrAlreadyHookedLocked(void* addr) const {
        if (!addr) return true;
        return m_detNvSleep.target()  == addr ||
               m_detNvMode.target()   == addr ||
               m_detNvMarker.target() == addr ||
               m_detSlSleep.target()  == addr ||
               m_detSlMode.target()   == addr ||
               m_detSlMarker.target() == addr;
    }

    bool attachNvTargetsLocked(void* fnSleep, void* fnMode, void* fnMarker, bool isRealSysNvapi, const char* modName) {
        bool any = false;
        if (fnSleep && !m_detNvSleep.active() && !isAddrAlreadyHookedLocked(fnSleep)) {
            if (m_detNvSleep.install(fnSleep, reinterpret_cast<void*>(&hookNvD3DSleep))) {
                nvSleepHooked.store(true, std::memory_order_release);
                any = true;
            }
        }
        if (fnMode && !m_detNvMode.active() && !isAddrAlreadyHookedLocked(fnMode)) {
            if (m_detNvMode.install(fnMode, reinterpret_cast<void*>(&hookNvSetSleepMode))) {
                nvModeHooked.store(true, std::memory_order_release);
                any = true;
            }
        }
        if (fnMarker && !m_detNvMarker.active() && !isAddrAlreadyHookedLocked(fnMarker)) {
            if (m_detNvMarker.install(fnMarker, reinterpret_cast<void*>(&hookNvSetLatencyMarker))) {
                nvMarkerHooked.store(true, std::memory_order_release);
                any = true;
            }
        }
        if (any && m_log) {
            m_log("[RDNA-MLFG] NoExcuse-QC (Reflex): Hooked NVAPI '%s' (realNvidia=%d sleep=%d mode=%d marker=%d)\n",
                  modName ? modName : "nvapi", isRealSysNvapi ? 1 : 0,
                  nvSleepHooked.load(std::memory_order_relaxed) ? 1 : 0,
                  nvModeHooked.load(std::memory_order_relaxed) ? 1 : 0,
                  nvMarkerHooked.load(std::memory_order_relaxed) ? 1 : 0);
        }
        return any;
    }

    bool attachStreamlineReflexLocked(void* fnSlSleep, void* fnSlOpts) {
        bool any = false;
        if (fnSlSleep && !m_detSlSleep.active() && !isAddrAlreadyHookedLocked(fnSlSleep)) {
            if (m_detSlSleep.install(fnSlSleep, reinterpret_cast<void*>(&hookSlReflexSleep))) {
                slSleepHooked.store(true, std::memory_order_release);
                any = true;
            }
        }
        if (fnSlOpts && !m_detSlMode.active() && !isAddrAlreadyHookedLocked(fnSlOpts)) {
            if (m_detSlMode.install(fnSlOpts, reinterpret_cast<void*>(&hookSlReflexSetOptions))) {
                slModeHooked.store(true, std::memory_order_release);
                any = true;
            }
        }
        if (any && m_log) {
            m_log("[RDNA-MLFG] NoExcuse-QC (Reflex): Hooked Streamline sl.reflex.dll (sleep=%d opts=%d)\n",
                  slSleepHooked.load(std::memory_order_relaxed) ? 1 : 0,
                  slModeHooked.load(std::memory_order_relaxed) ? 1 : 0);
        }
        return any;
    }

    bool attachStreamlinePclLocked(void* fnPclMarker) {
        bool any = false;
        if (fnPclMarker && !m_detSlMarker.active() && !isAddrAlreadyHookedLocked(fnPclMarker)) {
            if (m_detSlMarker.install(fnPclMarker, reinterpret_cast<void*>(&hookSlPclSetMarker))) {
                slMarkerHooked.store(true, std::memory_order_release);
                any = true;
            }
        }
        if (any && m_log) {
            m_log("[RDNA-MLFG] NoExcuse-QC (Reflex): Hooked Streamline sl.pcl.dll (marker=1)\n");
        }
        return any;
    }

    static int32_t __cdecl hookNvD3DSleep(IUnknown* pDev) {
        ReflexHookManager* self = s_inst.load(std::memory_order_acquire);
        if (!self) return kNvApiOk;
        auto orig = reinterpret_cast<PfnNvD3DSleep>(self->m_detNvSleep.trampoline());
        if (!orig) return kNvApiOk;

        // Deduplicate nested Streamline -> NVAPI sleep calls on the same stack!
        if (tls_sleepDepth > 0) {
            return orig(pDev);
        }
        ++tls_sleepDepth;
        const bool isRealNv = self->nvModuleIsRealNvidia.load(std::memory_order_acquire);
        bool runQc = false;
        bool swallow = false;
        if (self->m_cb.onSleepBegin) {
            swallow = self->m_cb.onSleepBegin(self->m_cb.userCtx, false, isRealNv, &runQc);
        }
        if (swallow && pDev) {
            self->disarmHostSleepMode(pDev);
        }
        double hostSleepMs = 0.0;
        int32_t res = kNvApiOk;
        if (!swallow) {
            LARGE_INTEGER t0{}, t1{};
            QueryPerformanceCounter(&t0);
            res = orig(pDev);
            QueryPerformanceCounter(&t1);
            const double qpcMs = (double)self->m_qpcFreq.QuadPart / 1000.0;
            hostSleepMs = std::max(0.0, (double)(t1.QuadPart - t0.QuadPart) / qpcMs);
        }
        if (self->m_cb.onSleepEnd) {
            self->m_cb.onSleepEnd(self->m_cb.userCtx, false, isRealNv, hostSleepMs, swallow, runQc);
        }
        --tls_sleepDepth;
        return res;
    }

    static int32_t __cdecl hookNvSetSleepMode(IUnknown* pDev, void* pParams) {
        ReflexHookManager* self = s_inst.load(std::memory_order_acquire);
        if (!self) return kNvApiOk;
        auto orig = reinterpret_cast<PfnNvSetSleepMode>(self->m_detNvMode.trampoline());
        if (!orig) return kNvApiOk;

        if (!pParams) return orig(pDev, pParams);
        const auto* view = reinterpret_cast<const NvSetSleepModeParamsView*>(pParams);
        uint32_t sz = view->version & 0xFFFFu;
        if (sz < 16u || sz > 128u) sz = 48u;
        const bool isRealNv = self->nvModuleIsRealNvidia.load(std::memory_order_acquire);

        {
            std::lock_guard<std::mutex> lk(self->m_savedMtx);
            self->m_savedNvDev = pDev;
            memcpy(self->m_savedNvMode, pParams, sz);
            self->m_savedNvModeLen = sz;
            self->m_hasSavedNvMode = true;
        }

        bool forceDisable = false;
        if (self->m_cb.onNvSetSleepMode) {
            forceDisable = self->m_cb.onNvSetSleepMode(
                self->m_cb.userCtx, pDev, reinterpret_cast<const uint8_t*>(pParams), sz,
                view->bLowLatencyMode != 0u, view->minimumIntervalUs, isRealNv);
        }

        if (forceDisable && !isRealNv) {
            uint8_t modBuf[128] = {};
            memcpy(modBuf, pParams, sz);
            modBuf[4] = 0u; // bLowLatencyMode = false
            modBuf[5] = 0u; // bLowLatencyBoost = false
            {
                std::lock_guard<std::mutex> lk(self->m_savedMtx);
                self->m_hostDisarmed = true;
            }
            return orig(pDev, modBuf);
        }
        return orig(pDev, pParams);
    }

    static int32_t __cdecl hookNvSetLatencyMarker(IUnknown* pDev, void* pParams) {
        ReflexHookManager* self = s_inst.load(std::memory_order_acquire);
        if (!self) return kNvApiOk;
        auto orig = reinterpret_cast<PfnNvSetMarker>(self->m_detNvMarker.trampoline());
        if (!orig) return kNvApiOk;

        if (pParams && self->m_cb.onMarker) {
            const auto* view = reinterpret_cast<const NvLatencyMarkerParamsView*>(pParams);
            // Run pre-input QueueCut BEFORE forwarding SIMULATION_START so Simulation bar never inflates!
            self->m_cb.onMarker(self->m_cb.userCtx, view->markerType, view->frameID, false);
        }
        return orig(pDev, pParams);
    }

    static int32_t hookSlReflexSleep(const void* frameToken) {
        ReflexHookManager* self = s_inst.load(std::memory_order_acquire);
        if (!self) return kSlResOk;
        auto orig = reinterpret_cast<PfnSlReflexSleep>(self->m_detSlSleep.trampoline());
        if (!orig) return kSlResOk;

        if (tls_sleepDepth > 0) {
            return orig(frameToken);
        }
        ++tls_sleepDepth;
        const bool isRealNv = self->nvModuleIsRealNvidia.load(std::memory_order_acquire);
        bool runQc = false;
        bool swallow = false;
        if (self->m_cb.onSleepBegin) {
            swallow = self->m_cb.onSleepBegin(self->m_cb.userCtx, true, isRealNv, &runQc);
        }
        if (swallow) {
            IUnknown* savedDev = nullptr;
            {
                std::lock_guard<std::mutex> lk(self->m_savedMtx);
                savedDev = self->m_savedNvDev;
            }
            self->disarmHostSleepMode(savedDev);
        }
        double hostSleepMs = 0.0;
        int32_t res = kSlResOk;
        if (!swallow) {
            LARGE_INTEGER t0{}, t1{};
            QueryPerformanceCounter(&t0);
            res = orig(frameToken);
            QueryPerformanceCounter(&t1);
            const double qpcMs = (double)self->m_qpcFreq.QuadPart / 1000.0;
            hostSleepMs = std::max(0.0, (double)(t1.QuadPart - t0.QuadPart) / qpcMs);
        }
        if (self->m_cb.onSleepEnd) {
            self->m_cb.onSleepEnd(self->m_cb.userCtx, true, isRealNv, hostSleepMs, swallow, runQc);
        }
        --tls_sleepDepth;
        return res;
    }

    static int32_t hookSlReflexSetOptions(const void* options) {
        ReflexHookManager* self = s_inst.load(std::memory_order_acquire);
        if (!self) return kSlResOk;
        auto orig = reinterpret_cast<PfnSlReflexSetOpt>(self->m_detSlMode.trampoline());
        if (!orig) return kSlResOk;

        if (!options) return orig(options);
        const auto* view = reinterpret_cast<const SlReflexOptionsView*>(options);
        if (view->structVersion > 4ULL) {
            return orig(options); // Unknown future struct layout -> safe passthrough
        }
        {
            std::lock_guard<std::mutex> lk(self->m_savedMtx);
            self->m_savedSlOpt = *view;
            self->m_hasSavedSlOpt = true;
        }
        bool forceDisable = false;
        if (self->m_cb.onSlSetOptions) {
            forceDisable = self->m_cb.onSlSetOptions(self->m_cb.userCtx, view);
        }
        if (forceDisable && !self->nvModuleIsRealNvidia.load(std::memory_order_acquire)) {
            SlReflexOptionsView copy = *view;
            copy.mode = 0u; // eReflexModeOff
            {
                std::lock_guard<std::mutex> lk(self->m_savedMtx);
                self->m_hostDisarmed = true;
            }
            return orig(&copy);
        }
        return orig(options);
    }

    static int32_t hookSlPclSetMarker(uint32_t marker, const void* frameToken) {
        ReflexHookManager* self = s_inst.load(std::memory_order_acquire);
        if (!self) return kSlResOk;
        auto orig = reinterpret_cast<PfnSlPclSetMarker>(self->m_detSlMarker.trampoline());
        if (!orig) return kSlResOk;

        if (self->m_cb.onMarker) {
            const uint64_t fid = frameToken ? *reinterpret_cast<const uint32_t*>(frameToken) : 0ULL;
            self->m_cb.onMarker(self->m_cb.userCtx, marker, fid, true);
        }
        return orig(marker, frameToken);
    }
};

} // namespace mfg
