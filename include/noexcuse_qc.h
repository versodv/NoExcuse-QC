// Copyright (c) 2026 versodv. All Rights Reserved.
// Licensed under the Source-Available (All Rights Reserved) license in LICENSE.
#pragma once
// ============================================================================
// NoExcuse-QC (QueueCut) — AL2-Absent Low-Latency Engine (DX12)
// ============================================================================
// Reduces render-queue input latency ONLY in games where AMD Radeon Anti-Lag 2
// is NOT active, with zero conflict against native Anti-Lag 2:
//   - Passive Observer Hook: hooks IAmdExtAntiLagApi::UpdateAntiLagState ONLY to
//     observe whether the game has Anti-Lag 2 active (v1 eMode=1, nullptr/v2 ticks).
//     NEVER sends eMode=2, NEVER swallows ticks, NEVER interferes with amdxc64.dll!
//   - Whenever Anti-Lag 2 is detected (SwapChain PrivateData, passive hook, or
//     external proxy like FakeNVAPI/OptiScaler), QueueCut stays 100% disabled
//     across ALL paths (FFX-SC Sync/Async, Direct-SC, FG=OFF) and locks Off in HUD.
//   - When Anti-Lag 2 is NOT active:
//       1) FFX-SC + FG=ON  -> Post-Present Asymmetric Pxy-Shift (QC_PATH_PXY):
//          Shifts wasted origProxyPresent block time to immediately after Present
//          (right before next-frame input polling) with warmup, mode-switch decay,
//          GPU-utilization headroom guards, and hard VRR coordination gate.
//       2) Direct-SC / FG=OFF -> Hardware GPU-Completion Fence Controller (QC_PATH_FENCE):
//          0% CPU kernel-event watcher + inFlight<=1 clamp + GPU-start-anchored wakeup.
//
// Modes:
//   - QC_MODE_OFF          (0): Disabled
//   - QC_MODE_AUTO         (1): Default — adaptive headroom with warmup, deadband & GPU guard
//   - QC_MODE_CONSERVATIVE (2): Max GPU% & 1% Low (+1.40ms fence / +3.20ms pxy cushion)
//   - QC_MODE_AGGRESSIVE   (3): Lowest possible input lag (+0.25ms fence / +1.20ms pxy cushion)
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include "noexcuse_reflex_hook.h"

namespace mfg {

static constexpr int QC_MODE_OFF          = 0;
static constexpr int QC_MODE_AUTO         = 1;
static constexpr int QC_MODE_CONSERVATIVE = 2;
static constexpr int QC_MODE_AGGRESSIVE   = 3;

static constexpr int QC_PATH_NONE          = 0; // Off / Standby
static constexpr int QC_PATH_NATIVE_AL2    = 1; // FFX-SC + FG=ON + AL2=ON (Native AL2 eMode=1 + 0x0C+0x04 preserved)
static constexpr int QC_PATH_PXY           = 2; // FFX-SC + FG=ON + AL2=OFF (Post-Present asymmetric pxy - margin shift)
static constexpr int QC_PATH_FENCE         = 3; // Direct-SC or FG=OFF (GPU-fence inFlight<=1 + backlog controller)
static constexpr int QC_PATH_REFLEX        = 4; // Pre-Input Reflex/PCL Sleep (sleep shifted out of Present to NvAPI_D3D_Sleep / SIMULATION_START)
static constexpr int QC_PATH_NATIVE_REFLEX = 5; // Real hardware NVIDIA Reflex (System32 nvapi64 / LowLatencyOutput=6 -> yielded)

static inline const char* queueCutPathName(int path) {
    switch (path) {
        case QC_PATH_NATIVE_AL2:    return "NativeAL2";
        case QC_PATH_PXY:           return "Pxy";
        case QC_PATH_FENCE:         return "Fence";
        case QC_PATH_REFLEX:        return "Reflex";
        case QC_PATH_NATIVE_REFLEX: return "NativeReflex";
        default:                    return "Off";
    }
}

static inline const char* queueCutModeName(int mode) {
    switch (mode) {
        case QC_MODE_OFF:          return "Off";
        case QC_MODE_AUTO:         return "Auto";
        case QC_MODE_CONSERVATIVE: return "Conservative";
        case QC_MODE_AGGRESSIVE:   return "Aggressive";
        default:                   return "Auto";
    }
}

static inline int clampQueueCutMode(int mode) {
    if (mode < QC_MODE_OFF || mode > QC_MODE_AGGRESSIVE) return QC_MODE_AUTO;
    return mode;
}

// Official AMD Anti-Lag 2 SDK v1/v2 packet layouts (from ffx_antilag2_dx12.h)
struct Al2ApiDataV1 {
    uint32_t    uiSize;             // 32
    uint32_t    uiVersion;          // 1
    uint32_t    eMode;              // 1 = enabled, 2 = disabled
    const char* sControlStr;
    uint32_t    uiControlStrLength;
    uint32_t    maxFPS;
};
static_assert(sizeof(Al2ApiDataV1) == 32, "Al2ApiDataV1 size mismatch");

struct Al2ApiDataV2 {
    uint32_t uiSize;                // 176 (0xB0)
    uint32_t uiVersion;             // 2
    uint32_t flags;                 // bit2=signalFgFrameType(0x04), bit3=isInterpolated(0x08), bit4=inputIdx(0x10), bit5=endOfFrame(0x20)
    uint32_t pad0;
    uint64_t iiFrameIdx;
    uint64_t uiiReserved[19];
};
static_assert(sizeof(Al2ApiDataV2) == 176, "Al2ApiDataV2 size mismatch");

class NoExcuseQC {
public:
    using LogFn = void(*)(const char*, ...);
    using PfnUpdateAntiLagState = HRESULT (STDMETHODCALLTYPE*)(void* pThis, void* pData);

    static constexpr uint32_t kFlagSignalFgType   = 0x04u;
    static constexpr uint32_t kFlagIsInterpolated = 0x08u;
    static constexpr uint32_t kFlagInputIdx       = 0x10u;
    static constexpr uint32_t kFlagEndOfFrame     = 0x20u;
    static constexpr uint32_t kAl2IdleTimeoutFrames = 60u;
    static constexpr uint64_t kAl2IdleTimeoutMs     = 1500ULL;
    static constexpr uint32_t kReflexTimeoutFrames  = 3u;
    static constexpr uint64_t kReflexTimeoutMs      = 500ULL;
    static constexpr int      kOptiLlAuto           = -1;
    static constexpr int      kOptiLlAntiLag2       = 3;
    static constexpr int      kOptiLlNvidiaReflex   = 6;
    static constexpr int      kOptiLlFpsLimiter     = 7;

    struct FrameSlot {
        uint64_t seq         = 0;
        int64_t  tInputQpc   = 0;
        int64_t  tSubmitQpc  = 0;
        float    origProxyMs = 0.0f;
    };

    // Public live telemetry (read lock-free by overlay / OptiScaler / telemetry)
    std::atomic<int>      mode{QC_MODE_AUTO};          // 0=Off, 1=Auto, 2=Conservative, 3=Aggressive
    std::atomic<bool>     hookInstalled{false};
    std::atomic<bool>     gameAl2Enabled{false};
    std::atomic<uint32_t> gameAl2MaxFps{0};
    std::atomic<bool>     amdDelagBypassed{false};     // Always false (zero-conflict policy: never sends eMode=2)
    std::atomic<bool>     liveActive{false};           // true when QueueCut Pxy or Fence engine is actively pacing
    std::atomic<bool>     yieldedToNativeAl2{false};   // true whenever AL2 is detected while mode != Off (ALL paths!)
    std::atomic<int>      activePath{QC_PATH_NONE};    // 0=Off, 1=NativeAL2, 2=Pxy, 3=Fence
    std::atomic<int>      autoEffectiveProfile{QC_MODE_CONSERVATIVE}; // 2=Conservative, 3=Aggressive-lean
    std::atomic<float>    liveSleepMs{0.0f};
    std::atomic<float>    liveEmaSleepMs{0.0f};
    std::atomic<float>    livePxyTargetMs{2.8f};
    std::atomic<float>    liveCpuWorkMs{0.0f};
    std::atomic<float>    liveFrameMs{0.0f};
    std::atomic<float>    liveBacklogMs{0.0f};
    std::atomic<float>    liveRenderLatencyMs{0.0f};
    std::atomic<float>    liveSafetyMarginMs{1.2f};
    std::atomic<int>      liveInFlight{0};
    std::atomic<uint64_t> inputTickCount{0};
    std::atomic<uint64_t> v2InputTickCount{0};
    std::atomic<uint64_t> pxyShiftCount{0};
    std::atomic<uint64_t> renderEndCount{0};
    std::atomic<uint64_t> submitCount{0};
    std::atomic<uint64_t> starveCount{0};
    std::atomic<uint64_t> queueCapWaitCount{0};
    std::atomic<uint64_t> al2PauseFallbackCount{0};
    std::atomic<bool>     al2PauseFallbackActive{false};
    std::atomic<bool>     al2PauseFixEnabled{true};

    // Reflex / PCL pre-input binding telemetry & state
    std::atomic<bool>     reflexEnabledCfg{true};
    std::atomic<bool>     reflexHookActive{false};
    std::atomic<bool>     reflexLive{false};
    std::atomic<bool>     reflexOverridingOpti{false};
    std::atomic<bool>     realNvidiaReflexActive{false};
    std::atomic<bool>     yieldedToRealReflex{false};
    std::atomic<uint64_t> reflexSleepCount{0};
    std::atomic<uint64_t> reflexMarkerFallbackCount{0};
    std::atomic<float>    liveHostSleepMs{0.0f};

    NoExcuseQC() {
        QueryPerformanceFrequency(&m_qpcFreq);
        if (m_qpcFreq.QuadPart <= 0) m_qpcFreq.QuadPart = 10000000LL;
    }

    ~NoExcuseQC() {
        shutdown();
        if (m_presentExitEvt) {
            CloseHandle(m_presentExitEvt);
            m_presentExitEvt = nullptr;
        }
    }

    void init(LogFn logFn, int initialMode) {
        m_log = logFn;
        m_shuttingDown.store(false, std::memory_order_release);
        if (!m_presentExitEvt) {
            m_presentExitEvt = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        }
        mode.store(clampQueueCutMode(initialMode), std::memory_order_release);
        QueryPerformanceFrequency(&m_qpcFreq);
        if (m_qpcFreq.QuadPart <= 0) m_qpcFreq.QuadPart = 10000000LL;
        ReflexHookCallbacks cb{};
        cb.userCtx          = this;
        cb.onSleepBegin     = &NoExcuseQC::sReflexSleepBegin;
        cb.onSleepEnd       = &NoExcuseQC::sReflexSleepEnd;
        cb.onNvSetSleepMode = &NoExcuseQC::sReflexNvSetSleepMode;
        cb.onSlSetOptions   = &NoExcuseQC::sReflexSlSetOptions;
        cb.onMarker         = &NoExcuseQC::sReflexMarker;
        m_reflexHooks.init(logFn, cb);
        resetTimingState();
    }

    void setReflexEnabled(bool enabled) {
        const bool prev = reflexEnabledCfg.exchange(enabled, std::memory_order_acq_rel);
        if (!enabled && prev) {
            m_reflexHooks.restoreSavedHostSleepMode();
            reflexLive.store(false, std::memory_order_release);
            reflexOverridingOpti.store(false, std::memory_order_release);
            syncAl2StateAndContext();
        }
    }

    void setOptiModule(HMODULE hOpti) {
        m_reflexHooks.setOptiModule(hOpti);
    }

    void setOptiHostContext(bool optiHosted, int lowLatencyOutputCode, float optiFpsLimit, bool isNvidiaGpu) {
        m_optiHosted.store(optiHosted, std::memory_order_release);
        m_optiLlOutput.store(lowLatencyOutputCode, std::memory_order_release);
        m_optiFpsLimit.store(optiFpsLimit, std::memory_order_release);
        m_isNvidiaGpu.store(isNvidiaGpu, std::memory_order_release);
        const bool optiRealNvReflex = optiHosted && isNvidiaGpu && (lowLatencyOutputCode == kOptiLlNvidiaReflex);
        if (optiRealNvReflex != m_optiRealNvReflex.exchange(optiRealNvReflex, std::memory_order_acq_rel)) {
            updateRealNvidiaReflexState();
        }
    }

    bool isReflexTakingOverOpti() const {
        return reflexEnabledCfg.load(std::memory_order_acquire) &&
               m_optiHosted.load(std::memory_order_acquire) &&
               !realNvidiaReflexActive.load(std::memory_order_acquire) &&
               mode.load(std::memory_order_acquire) != QC_MODE_OFF &&
               m_reflexObserved.load(std::memory_order_acquire);
    }

    bool isAnyExternalHardwareLlActive() const {
        return gameAl2Enabled.load(std::memory_order_acquire) ||
               realNvidiaReflexActive.load(std::memory_order_acquire);
    }

    void probeReflexHooks() {
        if (!reflexEnabledCfg.load(std::memory_order_acquire)) return;
        m_reflexHooks.probeAndAttach(
            m_optiHosted.load(std::memory_order_acquire),
            m_isNvidiaGpu.load(std::memory_order_acquire));
        reflexHookActive.store(m_reflexHooks.anyHookInstalled(), std::memory_order_release);
    }

    bool installDirectReflexHooksForTest(
        void* fnNvSleep, void* fnNvMode, void* fnNvMarker,
        void* fnSlSleep, void* fnSlOpts, void* fnSlPclMarker,
        bool isRealNvidia, const char* label = "test")
    {
        bool ok = m_reflexHooks.installDirectTargets(
            fnNvSleep, fnNvMode, fnNvMarker,
            fnSlSleep, fnSlOpts, fnSlPclMarker,
            isRealNvidia, label);
        reflexHookActive.store(m_reflexHooks.anyHookInstalled(), std::memory_order_release);
        return ok;
    }

    // True when Reflex Sleep runs on a dedicated Game/Simulation thread separate from Render/Present thread
    // (e.g. RE Engine, UE5, REDengine). Used for feedforward S_eq = T - C_game pacing and clean gameEngineMs.
    bool isReflexSeparateThread() const {
        const uint32_t rTid = m_reflexTid.load(std::memory_order_relaxed);
        const uint32_t pTid = m_presentTid.load(std::memory_order_relaxed);
        return (rTid != 0u && pTid != 0u && rTid != pTid);
    }

    bool isTwoThreadReflexActive() const {
        return (activePath.load(std::memory_order_relaxed) == QC_PATH_REFLEX) &&
               liveActive.load(std::memory_order_relaxed) &&
               isReflexSeparateThread();
    }

    float getHwGpuPeriodMs() const {
        if (m_hwSamples.load(std::memory_order_relaxed) < 4ULL) return 0.0f;
        const float hw = m_hwGpuPeriodMs.load(std::memory_order_relaxed);
        return (hw >= 3.0f && hw <= 80.0f) ? hw : 0.0f;
    }

    float getReflexSimCpuMs() const {
        return m_reflexEmaSimMs.load(std::memory_order_relaxed);
    }

    float getRawSleepEmaMs() const {
        return liveEmaSleepMs.load(std::memory_order_relaxed);
    }

    float getLiveReflexClockMs() const {
        return m_reflexClockPeriodMs.load(std::memory_order_relaxed);
    }

    float getLiveReflexSimMs() const {
        return m_reflexPeriodEstMs.load(std::memory_order_relaxed);
    }

    float getLiveReflexOffsetMs() const {
        return m_reflexPhaseOffsetMs.load(std::memory_order_relaxed);
    }

    // Returns the sleep duration that QueueCut ACTUALLY shifted out of Render Thread's Present().
    // - QC_PATH_PXY & single-thread QC_PATH_REFLEX: liveSleepMs / liveEmaSleepMs (1:1 shifted from Present).
    // - 2-thread QC_PATH_REFLEX (Game Thread != Render Thread): 0.0f! Game Thread's parallel T - C_sim
    //   wait is NOT Render Thread Present backpressure; adding it to emaOrigProxyMs falsely triggered
    //   Adaptive effBaseMs throttling (causing premature K=2 bursts & r2g=7.3ms spikes) and disabled
    //   GPU-Phase Alignment & adaptPeakBusyGpu calibration.
    float getShiftedPresentMs() const {
        const int p = activePath.load(std::memory_order_relaxed);
        if (p == QC_PATH_PXY) return liveSleepMs.load(std::memory_order_relaxed);
        if (p == QC_PATH_REFLEX && !isReflexSeparateThread()) return liveSleepMs.load(std::memory_order_relaxed);
        return 0.0f;
    }

    float getShiftedPresentEmaMs() const {
        const int p = activePath.load(std::memory_order_relaxed);
        if (p == QC_PATH_PXY) return liveEmaSleepMs.load(std::memory_order_relaxed);
        if (p == QC_PATH_REFLEX && !isReflexSeparateThread()) return liveEmaSleepMs.load(std::memory_order_relaxed);
        return 0.0f;
    }

    // Returns and clears QueueCut's Reflex sleep duration spent since the previous Present,
    // so mfg_proxy_present.h keeps gameEngineMs 100% pure CPU work on single-thread engines.
    // On 2-thread engines (Game Thread != Render Thread), Render Thread's t_enter(N+1) - t_exit(N)
    // does NOT include Game Thread's parallel ReflexSleep, so returning 0.0 keeps emaGameEngineMs
    // and targetPxyMs clean and free from phase-offset feedback oscillation.
    double consumeLastReflexSleepMs() {
        const double slp = (double)m_accumReflexSleepMs.exchange(0.0f, std::memory_order_acq_rel);
        if (!isReflexSeparateThread()) return slp;
        return 0.0;
    }

    // Live Reflex silence timeout check (called once per real frame):
    // If Reflex/PCL ticks stop for >= 3 real frames AND >= 500ms (e.g. user disabled Reflex in-game),
    // smoothly fall back from QC_PATH_REFLEX back to QC_PATH_PXY / QC_PATH_FENCE!
    bool tickReflexActivityTimeout(uint64_t nowTickMs = 0ULL) {
        if (!reflexLive.load(std::memory_order_acquire)) {
            m_reflexSilentFrames.store(0u, std::memory_order_relaxed);
            return false;
        }
        const uint64_t nowMs = (nowTickMs > 0ULL) ? nowTickMs : GetTickCount64();
        const uint64_t lastSeen = m_lastReflexTickMs.load(std::memory_order_acquire);
        if (lastSeen == 0ULL || nowMs < lastSeen || (nowMs - lastSeen) < kReflexTimeoutMs) {
            m_reflexSilentFrames.store(0u, std::memory_order_relaxed);
            return false;
        }
        const uint32_t silent = m_reflexSilentFrames.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        if (silent < kReflexTimeoutFrames) return false;
        m_reflexSilentFrames.store(0u, std::memory_order_relaxed);
        reflexLive.store(false, std::memory_order_release);
        reflexOverridingOpti.store(false, std::memory_order_release);
        m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
        if (m_log) {
            m_log("[RDNA-MLFG] NoExcuse-QC (Reflex): Reflex ticks silent (%u frames / %llums) -> falling back to %s\n",
                  (unsigned)silent, (unsigned long long)(nowMs - lastSeen),
                  (m_lastFgActive.load(std::memory_order_relaxed) && !m_isDirectSc.load(std::memory_order_relaxed)) ? "Pxy" : "Fence");
        }
        setPipelineContext(
            m_lastFgActive.load(std::memory_order_acquire),
            m_lastAllowAsync.load(std::memory_order_acquire),
            m_isDirectSc.load(std::memory_order_acquire));
        return true;
    }

    void setMode(int newMode) {
        const int m = clampQueueCutMode(newMode);
        const int prev = mode.exchange(m, std::memory_order_acq_rel);
        if (prev == m) return;

        m_autoTightenScore = 0;
        m_pxyAutoTightenScore = 0;
        m_pxyStableFrames = 0;
        m_pxyUnderflowStreak = 0;
        clearAdaptPxyState();
        if (m == QC_MODE_CONSERVATIVE) {
            m_targetBacklogMs = 1.40;
            m_pxyAutoBaseMs = 2.10;
            autoEffectiveProfile.store(QC_MODE_CONSERVATIVE, std::memory_order_relaxed);
        } else if (m == QC_MODE_AGGRESSIVE) {
            m_targetBacklogMs = 0.25;
            m_pxyAutoBaseMs = 1.20;
            autoEffectiveProfile.store(QC_MODE_AGGRESSIVE, std::memory_order_relaxed);
        } else if (m == QC_MODE_AUTO) {
            m_targetBacklogMs = 1.20;
            m_pxyAutoBaseMs = 2.20;
            autoEffectiveProfile.store(QC_MODE_CONSERVATIVE, std::memory_order_relaxed);
        } else {
            m_pxySleepMs = 0.0;
            m_gpuOffsetMs = 0.0;
            m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
            reflexOverridingOpti.store(false, std::memory_order_release);
            m_reflexHooks.restoreSavedHostSleepMode();
        }
        liveSafetyMarginMs.store((float)m_targetBacklogMs, std::memory_order_relaxed);
        livePxyTargetMs.store((float)m_pxyAutoBaseMs, std::memory_order_relaxed);

        // Zero-Conflict Rule: whenever Native Anti-Lag 2 or real hardware NVIDIA Reflex is active,
        // QueueCut ALWAYS stays completely disabled and yields!
        const bool fgNow      = m_lastFgActive.load(std::memory_order_acquire);
        const bool directNow  = m_isDirectSc.load(std::memory_order_acquire);
        const bool al2On      = gameAl2Enabled.load(std::memory_order_acquire);
        const bool realNvOn   = realNvidiaReflexActive.load(std::memory_order_acquire);
        const bool wantYield  = (m != QC_MODE_OFF) && al2On;
        const bool wantNvYld  = (m != QC_MODE_OFF) && !al2On && realNvOn;
        yieldedToNativeAl2.store(wantYield, std::memory_order_release);
        yieldedToRealReflex.store(wantNvYld, std::memory_order_release);
        amdDelagBypassed.store(false, std::memory_order_release);

        if (m == QC_MODE_OFF) {
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            liveEmaSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NONE, std::memory_order_release);
        } else if (wantYield) {
            m_pxySleepMs = 0.0;
            m_gpuOffsetMs = 0.0;
            m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NATIVE_AL2, std::memory_order_release);
        } else if (wantNvYld) {
            m_pxySleepMs = 0.0;
            m_gpuOffsetMs = 0.0;
            m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NATIVE_REFLEX, std::memory_order_release);
        } else if (reflexEnabledCfg.load(std::memory_order_acquire) && reflexLive.load(std::memory_order_acquire)) {
            activePath.store(QC_PATH_REFLEX, std::memory_order_release);
        } else if (fgNow && !directNow) {
            activePath.store(QC_PATH_PXY, std::memory_order_release);
        } else {
            activePath.store(QC_PATH_FENCE, std::memory_order_release);
        }
        if (m_log) {
            m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): Mode -> %s (path=%s, al2Detected=%d, realReflex=%d, yield=%d)\n",
                  queueCutModeName(m),
                  queueCutPathName(activePath.load(std::memory_order_relaxed)),
                  al2On ? 1 : 0,
                  realNvOn ? 1 : 0,
                  (wantYield || wantNvYld) ? 1 : 0);
        }
    }

    // External SwapChain PrivateData Anti-Lag 2 state update (covers native, OptiScaler, and FakeNVAPI proxies).
    // When our native amdxc64.dll passive observer hook is installed, PrivateData alone NEVER locks QueueCut
    // (live AL2 runtime ticks decide); when unhooked, PrivateData acts as a zero-conflict fail-safe.
    void notifyExternalAl2State(bool privDataEnabled) {
        const bool prev = m_al2PrivDataActive.exchange(privDataEnabled, std::memory_order_acq_rel);
        if (!privDataEnabled) {
            m_idlePrivDataLogged.store(false, std::memory_order_relaxed);
        } else if (hookInstalled.load(std::memory_order_acquire) &&
                   !m_hookAl2Enabled.load(std::memory_order_acquire) &&
                   !m_idlePrivDataLogged.exchange(true, std::memory_order_relaxed) && m_log) {
            m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): SwapChain AL2 PrivateData present but no live amdxc64.dll AL2 ticks -> keeping QueueCut unlocked\n");
        }
        if (prev != privDataEnabled) {
            syncAl2StateAndContext();
        }
    }

    // Live runtime staleness check (called per real Present frame):
    // If AL2 ticks stop completely for >=60 presented real frames AND >=1500ms (e.g. live OptiScaler
    // LowLatencyOutput switch from AntiLag 2 -> FPS Limiter without explicit eMode=2), unlock QueueCut.
    // Loading screens (0 presents -> counter does not advance) and CP2077 pause menus (Update(NULL)
    // continues every frame -> m_lastAl2SeenTick stays fresh) never falsely trigger this timeout.
    bool tickAl2ActivityTimeout(uint64_t nowTickMs = 0ULL) {
        if (!hookInstalled.load(std::memory_order_acquire)) return false;
        if (!m_hookAl2Enabled.load(std::memory_order_acquire)) {
            m_al2IdleFrames.store(0u, std::memory_order_relaxed);
            return false;
        }
        const uint64_t nowMs = (nowTickMs > 0ULL) ? nowTickMs : GetTickCount64();
        const uint64_t lastSeen = m_lastAl2SeenTick.load(std::memory_order_acquire);
        if (lastSeen == 0ULL || nowMs < lastSeen || (nowMs - lastSeen) < kAl2IdleTimeoutMs) {
            m_al2IdleFrames.store(0u, std::memory_order_relaxed);
            return false;
        }
        const uint32_t idle = m_al2IdleFrames.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        if (idle < kAl2IdleTimeoutFrames) return false;
        m_al2IdleFrames.store(0u, std::memory_order_relaxed);
        m_hookAl2Enabled.store(false, std::memory_order_release);
        m_sawExplicitAl2V1.store(false, std::memory_order_release);
        if (m_log) {
            m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): Anti-Lag 2 idle timeout (%u frames / %llums without ticks) -> QueueCut unlocked\n",
                  (unsigned)idle, (unsigned long long)(nowMs - lastSeen));
        }
        syncAl2StateAndContext();
        return true;
    }

    // Update live SwapChain/FG pipeline context:
    //   Rule 1 (Absolute Zero-Conflict): Whenever Anti-Lag 2 is active in the game (FFX-SC Sync/Async,
    //           Direct-SC, or FG=OFF), QueueCut stays 100% disabled & yields to Native Anti-Lag 2!
    //   Rule 2 (AL2 Absent):
    //           - FFX-SC + FG=ON -> Post-Present asymmetric pxy - margin shift (QC_PATH_PXY)
    //           - Direct-SC or FG=OFF -> Hardware GPU-fence controller (QC_PATH_FENCE)
    void setPipelineContext(bool fgActive, bool allowAsync, bool isDirectSc) {
        const bool prevFg = m_lastFgActive.exchange(fgActive, std::memory_order_acq_rel);
        m_lastAllowAsync.store(allowAsync, std::memory_order_release);
        m_isDirectSc.store(isDirectSc, std::memory_order_release);
        if (prevFg != fgActive) {
            m_pxyStableFrames = 0;
            m_pxyUnderflowStreak = 0;
            if (!fgActive) {
                m_pxySleepMs = 0.0;
                m_phaseOffsetMs = 0.0;
                m_reflexEmaPxyMs = 0.0;
                m_reflexEmaErrMs = 0.0;
                m_reflexEmaErrInit = false;
                m_reflexPhaseOffsetMs.store(0.0f, std::memory_order_release);
                m_reflexPeriodEstMs.store(0.0f, std::memory_order_relaxed);
                m_reflexHighPxyStreak.store(0u, std::memory_order_relaxed);
                liveEmaSleepMs.store(0.0f, std::memory_order_relaxed);
                clearAdaptPxyState();
            }
        }

        const int curMode = mode.load(std::memory_order_acquire);
        const bool al2On  = gameAl2Enabled.load(std::memory_order_acquire);
        const bool nvOn   = realNvidiaReflexActive.load(std::memory_order_acquire);
        const bool wantYield = (curMode != QC_MODE_OFF) && al2On;
        const bool wantNvYld = (curMode != QC_MODE_OFF) && !al2On && nvOn;
        const bool prevYield = yieldedToNativeAl2.exchange(wantYield, std::memory_order_acq_rel);
        const bool prevNvYld = yieldedToRealReflex.exchange(wantNvYld, std::memory_order_acq_rel);

        if (curMode == QC_MODE_OFF) {
            m_pxySleepMs = 0.0;
            m_gpuOffsetMs = 0.0;
            m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            liveEmaSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NONE, std::memory_order_release);
            return;
        }

        if (wantYield) {
            m_pxySleepMs = 0.0;
            m_gpuOffsetMs = 0.0;
            m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
            m_pxyStableFrames = 0;
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NATIVE_AL2, std::memory_order_release);
            if (!prevYield && !m_yieldLogged.exchange(true, std::memory_order_relaxed) && m_log) {
                m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): Yielding to Native Anti-Lag 2 (AL2 detected, direct=%d fg=%d async=%d; QueueCut locked Off)\n",
                      isDirectSc ? 1 : 0, fgActive ? 1 : 0, allowAsync ? 1 : 0);
            }
        } else if (wantNvYld) {
            m_pxySleepMs = 0.0;
            m_gpuOffsetMs = 0.0;
            m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
            m_pxyStableFrames = 0;
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NATIVE_REFLEX, std::memory_order_release);
            if (!prevNvYld && !m_nvYieldLogged.exchange(true, std::memory_order_relaxed) && m_log) {
                m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): Yielding to real hardware NVIDIA Reflex (QueueCut locked Off)\n");
            }
        } else if (reflexEnabledCfg.load(std::memory_order_acquire) && reflexLive.load(std::memory_order_acquire)) {
            activePath.store(QC_PATH_REFLEX, std::memory_order_release);
        } else if (fgActive && !isDirectSc) {
            activePath.store(QC_PATH_PXY, std::memory_order_release);
        } else {
            m_pxySleepMs = 0.0;
            activePath.store(QC_PATH_FENCE, std::memory_order_release);
        }
    }

    // Check whether a given vtable[3] pointer is our own passive observer hook (so isNativeAmdAntiLag2Ext stays true!)
    bool isOurHookFn(void* fnPtr) const {
        return fnPtr != nullptr && fnPtr == reinterpret_cast<void*>(&NoExcuseQC::hookUpdateAntiLagState);
    }

    // Attach passive observer vtable[3] hook onto IAmdExtAntiLagApi (discovered via SwapChain PrivateData or direct query).
    // Safe to call repeatedly; hooks only once per distinct vtable.
    // Passive-only guarantee: NEVER sends eMode=2 or swallows any call — strictly observes whether AL2 is enabled!
    bool attachExt(void* pExt, bool assumeGameAl2Enabled) {
        if (!pExt) return false;
        void** vt = *(void***)pExt;
        if (!vt || !vt[3]) return false;

        // Lock-free fast path on hot Presenter thread (G0) once already hooked
        if (hookInstalled.load(std::memory_order_acquire) &&
            vt[3] == reinterpret_cast<void*>(&NoExcuseQC::hookUpdateAntiLagState) &&
            m_extAtomic.load(std::memory_order_relaxed) == pExt)
        {
            if (assumeGameAl2Enabled) {
                notifyExternalAl2State(true);
            }
            return true;
        }

        bool needSync = false;
        {
            std::lock_guard<std::mutex> lk(m_hookMtx);
            if (vt[3] == reinterpret_cast<void*>(&NoExcuseQC::hookUpdateAntiLagState)) {
                m_ext = pExt;
                m_extAtomic.store(pExt, std::memory_order_release);
                if (assumeGameAl2Enabled) {
                    m_al2PrivDataActive.store(true, std::memory_order_release);
                    needSync = true;
                }
            } else {
                if (m_hookedVt && m_hookedVt != vt && m_origUpdateFn) {
                    restoreVtableLocked();
                }

                PfnUpdateAntiLagState origFn = reinterpret_cast<PfnUpdateAntiLagState>(vt[3]);
                DWORD oldProt = 0;
                if (!VirtualProtect(&vt[3], sizeof(void*), PAGE_READWRITE, &oldProt)) {
                    if (m_log) {
                        m_log("[RDNA-MLFG] NoExcuse-QC WARN: VirtualProtect failed on IAmdExtAntiLagApi vt=%p (err=%lu)\n",
                              vt, GetLastError());
                    }
                    return false;
                }
                vt[3] = reinterpret_cast<void*>(&NoExcuseQC::hookUpdateAntiLagState);
                DWORD dummy = 0;
                VirtualProtect(&vt[3], sizeof(void*), oldProt, &dummy);

                m_ext = pExt;
                m_extAtomic.store(pExt, std::memory_order_release);
                m_hookedVt = vt;
                m_origUpdateFn = origFn;
                s_activeInstance.store(this, std::memory_order_release);
                hookInstalled.store(true, std::memory_order_release);
                needSync = true;

                if (assumeGameAl2Enabled) {
                    m_al2PrivDataActive.store(true, std::memory_order_release);
                }

                if (m_log) {
                    m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): Hooked IAmdExtAntiLagApi::UpdateAntiLagState (ext=%p vt=%p orig=%p mode=%s privData=%d liveAl2=%d passiveObserver=1)\n",
                          pExt, vt, (void*)origFn, queueCutModeName(mode.load(std::memory_order_relaxed)),
                          assumeGameAl2Enabled ? 1 : 0,
                          m_hookAl2Enabled.load(std::memory_order_relaxed) ? 1 : 0);
                }
            }
        }
        if (assumeGameAl2Enabled && !m_hookAl2Enabled.load(std::memory_order_acquire) &&
            !m_idlePrivDataLogged.exchange(true, std::memory_order_relaxed) && m_log) {
            m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): SwapChain AL2 PrivateData present but no live amdxc64.dll AL2 ticks -> keeping QueueCut unlocked\n");
        }
        if (needSync) {
            syncAl2StateAndContext();
        }
        return true;
    }

    // Called when SwapChain is destroyed / re-created (keeps mode, stops watcher & releases GPU fence cleanly)
    void releaseGpuResources() {
        stopWatcherThread();
        std::lock_guard<std::mutex> lk(m_fenceMtx);
        if (m_fence) {
            m_fence->Release();
            m_fence = nullptr;
        }
        m_fenceDev = nullptr;
        if (m_fenceEvt) {
            CloseHandle(m_fenceEvt);
            m_fenceEvt = nullptr;
        }
        if (m_watchEvt) {
            CloseHandle(m_watchEvt);
            m_watchEvt = nullptr;
        }
        resetTimingState();
    }

    void shutdown() {
        m_shuttingDown.store(true, std::memory_order_release);
        if (m_presentExitEvt) SetEvent(m_presentExitEvt);
        m_reflexHooks.shutdown();
        reflexHookActive.store(false, std::memory_order_release);
        reflexLive.store(false, std::memory_order_release);
        reflexOverridingOpti.store(false, std::memory_order_release);
        realNvidiaReflexActive.store(false, std::memory_order_release);
        yieldedToRealReflex.store(false, std::memory_order_release);
        m_reflexObserved.store(false, std::memory_order_release);
        m_realNvLowLatencyFlag.store(false, std::memory_order_release);
        m_optiRealNvReflex.store(false, std::memory_order_release);
        m_nvYieldLogged.store(false, std::memory_order_relaxed);
        m_reflexLogged.store(false, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(m_hookMtx);
            if (m_hookedVt && m_origUpdateFn) {
                restoreVtableLocked();
            }
            hookInstalled.store(false, std::memory_order_release);
            gameAl2Enabled.store(false, std::memory_order_release);
            m_al2PrivDataActive.store(false, std::memory_order_release);
            m_hookAl2Enabled.store(false, std::memory_order_release);
            m_sawExplicitAl2V1.store(false, std::memory_order_release);
            m_al2IdleFrames.store(0u, std::memory_order_relaxed);
            m_idlePrivDataLogged.store(false, std::memory_order_relaxed);
            amdDelagBypassed.store(false, std::memory_order_release);
            liveActive.store(false, std::memory_order_release);
            yieldedToNativeAl2.store(false, std::memory_order_release);
            activePath.store(QC_PATH_NONE, std::memory_order_release);
            m_yieldLogged.store(false, std::memory_order_relaxed);
            m_pxyLogged.store(false, std::memory_order_relaxed);
            m_ext = nullptr;
            m_extAtomic.store(nullptr, std::memory_order_release);
            if (s_activeInstance.load(std::memory_order_relaxed) == this) {
                s_activeInstance.store(nullptr, std::memory_order_release);
            }
        }
        releaseGpuResources();
    }

    // Called from mfg_swapchain.h on every REAL base frame submission (using the game's own Graphics Queue!
    // In FFX-SC mode, called right AFTER origProxyPresent with submitStartQpc=p0 so Async=OFF MLFG work on
    // scGameQueue is included inside the hardware fence and never causes false GPU-starve alarms).
    void onRealFrameSubmitted(
        ID3D12CommandQueue* gameQueue,
        float gpuUtilPct,
        bool gpuProbeTrustworthy,
        float vrrWaitMs,
        bool fgActive,
        int mult,
        bool allowAsync = false,
        float mlfgGpuMs = 0.0f,
        int64_t submitStartQpc = 0,
        float origProxyMs = 0.0f,
        float g0ExcessLagMs = 0.0f,
        bool isDirectSc = false)
    {
        m_lastGpuUtilPct.store(gpuUtilPct, std::memory_order_relaxed);
        m_lastGpuProbeTrust.store(gpuProbeTrustworthy, std::memory_order_relaxed);
        m_lastVrrWaitMs.store(vrrWaitMs, std::memory_order_relaxed);
        m_lastMult.store(mult, std::memory_order_relaxed);
        m_lastMlfgGpuMs.store(mlfgGpuMs, std::memory_order_relaxed);
        m_lastOrigProxyMs.store(origProxyMs, std::memory_order_relaxed);
        m_lastG0ExcessLagMs.store(std::clamp(g0ExcessLagMs, 0.0f, 20.0f), std::memory_order_relaxed);
        tickAl2ActivityTimeout();
        tickReflexActivityTimeout();
        setPipelineContext(fgActive, allowAsync, isDirectSc);

        if (!gameQueue) return;
        const int curMode = mode.load(std::memory_order_acquire);
        if (curMode == QC_MODE_OFF) return;
        if (isAnyExternalHardwareLlActive() || yieldedToNativeAl2.load(std::memory_order_acquire) || yieldedToRealReflex.load(std::memory_order_acquire)) return;
        // Signal GPU fence for Direct-SC, FG=OFF, AND Pre-Input Reflex path (FFX-SC + FG=ON + Reflex):
        // <5us GPU signal gives 2-thread Smooth Pace Clock true hardware T_gpu (m_hwGpuPeriodMs),
        // inFlight<=1 hard queue cap, and zero-starvation early-wake on sudden scene speedups!
        const bool wantFence = isDirectSc || !fgActive ||
            (reflexEnabledCfg.load(std::memory_order_acquire) && reflexLive.load(std::memory_order_acquire));
        if (!wantFence) return;

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const int64_t effSubmitQpc = (submitStartQpc > 0 && submitStartQpc <= now.QuadPart)
            ? submitStartQpc : now.QuadPart;
        const double qpcMs = (double)m_qpcFreq.QuadPart / 1000.0;

        if (m_prevSubmitQpc > 0 && effSubmitQpc > m_prevSubmitQpc) {
            const double dtMs = (double)(effSubmitQpc - m_prevSubmitQpc) / qpcMs;
            if (dtMs >= 2.0 && dtMs <= 125.0) {
                if (m_emaSubmitPeriodMs <= 0.01) m_emaSubmitPeriodMs = dtMs;
                else {
                    const double clampedDt = std::clamp(dtMs, m_emaSubmitPeriodMs * 0.78, m_emaSubmitPeriodMs * 1.25);
                    m_emaSubmitPeriodMs = m_emaSubmitPeriodMs * 0.90 + clampedDt * 0.10;
                }
                if (liveFrameMs.load(std::memory_order_relaxed) <= 0.01f) {
                    liveFrameMs.store((float)m_emaSubmitPeriodMs, std::memory_order_relaxed);
                }
            }
        }
        m_prevSubmitQpc = effSubmitQpc;

        if (!ensureFence(gameQueue)) return;

        // Read completed GPU fence BEFORE signaling this frame -> true hardware bubble detection.
        // Ignore when origProxyPresent itself blocked >= 2.5ms (backpressure, NOT GPU starvation!).
        const uint64_t prevSubmitted = m_submittedSeq.load(std::memory_order_relaxed);
        const uint64_t completedNow  = m_fence->GetCompletedValue();

        if (prevSubmitted > 0) {
            const int64_t inFlightBeforeSubmit = (int64_t)prevSubmitted - (int64_t)completedNow;
            const bool genuineBubble = (inFlightBeforeSubmit <= 0) &&
                                       (origProxyMs < 2.5f) &&
                                       (!gpuProbeTrustworthy || gpuUtilPct < 94.0f);
            if (genuineBubble) {
                m_starveStreak.fetch_add(1, std::memory_order_relaxed);
                starveCount.fetch_add(1, std::memory_order_relaxed);
            } else {
                m_starveStreak.store(0, std::memory_order_relaxed);
            }
        }

        const int64_t tIn = m_lastInputEndQpc.load(std::memory_order_acquire);
        if (tIn > 0 && effSubmitQpc > tIn) {
            const double cpuMs = (double)(effSubmitQpc - tIn) / qpcMs;
            if (cpuMs >= 0.2 && cpuMs <= 80.0) {
                double prevCpu = m_emaCpuWorkMs.load(std::memory_order_relaxed);
                double nextCpu = (prevCpu <= 0.01) ? cpuMs : (prevCpu * 0.85 + cpuMs * 0.15);
                m_emaCpuWorkMs.store(nextCpu, std::memory_order_relaxed);
                liveCpuWorkMs.store((float)nextCpu, std::memory_order_relaxed);
            }
        }
        const uint64_t nextSeq = prevSubmitted + 1;
        FrameSlot& slot = m_slots[nextSeq & 7];
        slot.seq = nextSeq;
        slot.tInputQpc = (tIn > 0) ? tIn : effSubmitQpc;
        slot.tSubmitQpc = effSubmitQpc;
        slot.origProxyMs = origProxyMs;

        if (SUCCEEDED(gameQueue->Signal(m_fence, nextSeq))) {
            m_submittedSeq.store(nextSeq, std::memory_order_release);
            submitCount.fetch_add(1, std::memory_order_relaxed);
            const int inFl = (int)std::max<int64_t>(0, (int64_t)nextSeq - (int64_t)completedNow);
            liveInFlight.store(inFl, std::memory_order_relaxed);
            if (m_watchEvt) {
                // Arm next GPU completion interrupt if watcher is idle
                if (m_watchWaitingIdle.load(std::memory_order_acquire)) {
                    SetEvent(m_watchEvt);
                }
            }
        }
    }

    // Post-Present Pxy-Shift (FFX-SC + FG=ON + AL2=OFF) and AL2=OFF FG=OFF Fence Tick.
    // Runs right after origProxyPresent returns (the last stop before next-frame input polling,
    // matching Special K / RTSS / LatencyFlex) and BEFORE updating lastProxyExitQpc so gameEngineMs
    // stays 100% pure CPU work!
    void onPostProxyPresent(
        ID3D12CommandQueue* gameQueue,
        bool fgActive,
        double origProxyMs,
        double gameEngineMs,
        double baseDtMs,
        float vrrWaitMs,
        int adaptK = 0,
        double adaptSubDtMs = 0.0,
        float peakGpuPct = 95.0f,
        float adaptPhase = -1.0f,
        float adaptRatio = 0.0f,
        float r2gExcessMs = 0.0f)
    {
        LARGE_INTEGER tExitNow{};
        QueryPerformanceCounter(&tExitNow);
        m_lastPresentExitQpc.store(tExitNow.QuadPart, std::memory_order_release);
        m_presentTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        m_presentFrameSeq.fetch_add(1, std::memory_order_acq_rel);
        if (m_presentExitEvt) SetEvent(m_presentExitEvt);
        tickReflexActivityTimeout();

        const int curMode = mode.load(std::memory_order_acquire);
        if (curMode == QC_MODE_OFF) {
            m_pxySleepMs = 0.0;
            m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            liveEmaSleepMs.store(0.0f, std::memory_order_relaxed);
            liveActive.store(false, std::memory_order_release);
            activePath.store(QC_PATH_NONE, std::memory_order_release);
            return;
        }

        if (fgActive) {
            // Rule 1: Native AL2 or real hardware NVIDIA Reflex -> zero post-Present sleep!
            if (gameAl2Enabled.load(std::memory_order_acquire) || yieldedToNativeAl2.load(std::memory_order_acquire)) {
                m_pxySleepMs = 0.0;
                m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
                m_pxyStableFrames = 0;
                liveSleepMs.store(0.0f, std::memory_order_relaxed);
                liveEmaSleepMs.store(0.0f, std::memory_order_relaxed);
                liveActive.store(false, std::memory_order_release);
                activePath.store(QC_PATH_NATIVE_AL2, std::memory_order_release);
                return;
            }
            if (realNvidiaReflexActive.load(std::memory_order_acquire) || yieldedToRealReflex.load(std::memory_order_acquire)) {
                m_pxySleepMs = 0.0;
                m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
                m_pxyStableFrames = 0;
                liveSleepMs.store(0.0f, std::memory_order_relaxed);
                liveEmaSleepMs.store(0.0f, std::memory_order_relaxed);
                liveActive.store(false, std::memory_order_release);
                activePath.store(QC_PATH_NATIVE_REFLEX, std::memory_order_release);
                return;
            }

            const bool useReflexPath = reflexEnabledCfg.load(std::memory_order_acquire) &&
                                       reflexLive.load(std::memory_order_acquire);

            // Rule 2: FFX-SC + FG=ON + AL2=OFF -> Asymmetric pxy - margin closed-loop shift!
            activePath.store(useReflexPath ? QC_PATH_REFLEX : QC_PATH_PXY, std::memory_order_release);

            // Detect live multiplier change (e.g., DFG step or manual 2x->6x): decay stale sleep & re-settle briefly
            const int multNow = m_lastMult.load(std::memory_order_relaxed);
            if (m_pxyLastMult != 0 && multNow != m_pxyLastMult) {
                m_pxySleepMs *= 0.50;
                m_pxyStableFrames = 0;
                m_pxyAutoTightenScore = 0;
                clearAdaptPxyState();
            }
            m_pxyLastMult = multNow;

            // Hard VRR coordination gate: when VRR cap is actively sleeping (>= 0.5ms), disable Pxy sleep
            if (vrrWaitMs >= 0.5f) {
                m_pxySleepMs = 0.0;
                m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
                m_pxyStableFrames = 0;
                liveSleepMs.store(0.0f, std::memory_order_relaxed);
                liveEmaSleepMs.store(0.0f, std::memory_order_relaxed);
                liveActive.store(false, std::memory_order_release);
                return;
            }

            // Track pure game CPU work duration & CPU jitter for dynamic safety margin
            if (gameEngineMs >= 0.2 && gameEngineMs <= 60.0) {
                if (m_pxyEmaCpuMs <= 0.01) {
                    m_pxyEmaCpuMs = gameEngineMs;
                    m_pxyEmaCpuJitMs = 0.35;
                } else {
                    const double dev = std::min(std::fabs(gameEngineMs - m_pxyEmaCpuMs), 5.0);
                    m_pxyEmaCpuJitMs = m_pxyEmaCpuJitMs * 0.85 + dev * 0.15;
                    m_pxyEmaCpuMs    = m_pxyEmaCpuMs * 0.85 + gameEngineMs * 0.15;
                }
                liveCpuWorkMs.store((float)m_pxyEmaCpuMs, std::memory_order_relaxed);
            }

            if (baseDtMs >= 3.0 && baseDtMs <= 80.0) {
                if (m_pxyEmaPeriodMs <= 0.01) {
                    m_pxyEmaPeriodMs = baseDtMs;
                } else {
                    const double clampedDt = std::min(baseDtMs, m_pxyEmaPeriodMs * 1.50);
                    m_pxyEmaPeriodMs = m_pxyEmaPeriodMs * 0.88 + clampedDt * 0.12;
                }
            }

            // Compute mode-specific dynamic targetPxyMs (baseMargin + k * cpuJitter)
            double targetPxyMs = 2.20;
            const bool  twoThreadReflex = useReflexPath && isReflexSeparateThread();
            const float gpuPctNow   = m_lastGpuUtilPct.load(std::memory_order_relaxed);
            const bool  gpuTrusted  = m_lastGpuProbeTrust.load(std::memory_order_relaxed) && (gpuPctNow > 1.0f);
            const bool  gpuStarving = gpuTrusted && (gpuPctNow < ((curMode == QC_MODE_AUTO) ? 82.0f : 80.0f));
            const bool  gpuHasRoom  = gpuTrusted && (gpuPctNow < ((curMode == QC_MODE_AUTO) ? 88.0f : 86.0f));
            const bool  validSample = (origProxyMs >= 0.0 && origProxyMs <= 45.0) &&
                                      (baseDtMs <= 0.0 || baseDtMs <= 80.0);

            // Fractional Adaptive MFG (K=2..6) 2-frame delayed Bresenham phase-buffer model:
            // FFX-SC Presenter backpressure lags Dispatch(K, phase) by exactly 2 frames.
            // Under fractional ratio R = T_gpu / subDt (1.02 < R < 5.995), K_high frames accumulate
            // buffer and K_low frames drain (R - floor(R)) * subDt in a single step, following the
            // exact Bresenham invariant: Q_i + phase_i * subDt = const -> expected sawtooth buffer
            // kPhaseBufMs = (1.0 - effPhase) * subDt. Preserving this mandatory sawtooth cushion
            // eliminates K_low Presenter starvation (r2g = 6.3-7.3ms output ms peaks) across BOTH
            // QC_PATH_PXY and QC_PATH_REFLEX!
            const bool isAdaptK = (adaptK >= 2 && adaptK <= 6);
            int effAdaptK = adaptK;
            double effAdaptPhase = (double)adaptPhase;
            if (isAdaptK) {
                const uint64_t kSlot = m_pxyAdaptTick;
                const int prevK2 = m_pxyAdaptKDelay[kSlot & 1ULL];
                m_pxyAdaptKDelay[kSlot & 1ULL] = adaptK;
                if (prevK2 >= 2 && prevK2 <= 6) effAdaptK = prevK2;

                const double prevPh2 = m_pxyAdaptPhaseDelay[kSlot & 1ULL];
                if (adaptPhase >= 0.0f && adaptPhase <= 1.0f) {
                    m_pxyAdaptPhaseDelay[kSlot & 1ULL] = (double)adaptPhase;
                }
                if (prevPh2 >= 0.0 && prevPh2 <= 1.0) effAdaptPhase = prevPh2;
            }
            if (isAdaptK && effAdaptPhase >= 0.0 && effAdaptPhase < 0.01) {
                if (m_pxyZeroPhaseStreak < 16) m_pxyZeroPhaseStreak++;
            } else {
                m_pxyZeroPhaseStreak = 0;
            }

            const double rawPeriodMs = (baseDtMs >= 3.0 && baseDtMs <= 80.0)
                ? baseDtMs : (origProxyMs + m_pxyEmaCpuMs);
            const double periodMs = (m_pxyEmaPeriodMs >= 3.0) ? m_pxyEmaPeriodMs : rawPeriodMs;
            const double effPeakGpuPct = std::clamp((double)peakGpuPct, 86.0, 99.0);
            const double gpuRatio = gpuTrusted ? std::clamp((double)gpuPctNow / effPeakGpuPct, 0.50, 1.0) : 1.0;
            const double tGpuEstMs = periodMs * gpuRatio;
            const bool haveAdaptTiming = isAdaptK && (adaptSubDtMs >= 1.5 && adaptSubDtMs <= 25.0);
            const double burstDurMs = haveAdaptTiming ? ((double)effAdaptK * adaptSubDtMs) : 0.0;
            const bool isFastAdaptK = haveAdaptTiming && (burstDurMs < periodMs - 0.50);
            const double kBurstExcessMs = haveAdaptTiming ? std::clamp(burstDurMs - tGpuEstMs, 0.0, 6.0) : 0.0;
            // Near integer ratios (e.g. 2.91..3.09x), Adaptive snaps adaptLastIsReal=true -> adaptPhase=0.0
            // every frame (constant K, ZERO sawtooth!). Only treat ph==0 as peak-of-sawtooth for 1 frame;
            // >=2 consecutive ph==0 frames mean snapped constant-K (kPhaseBufMs = 0.0, no fake +subDt target!).
            const bool snappedIntegerK = (m_pxyZeroPhaseStreak >= 2);
            const bool hasPhaseSawtooth = haveAdaptTiming && !snappedIntegerK &&
                                          (effAdaptPhase >= 0.0 && effAdaptPhase <= 1.0) &&
                                          (adaptRatio > 1.02f && adaptRatio < 5.995f);
            const double kPhaseBufMs = hasPhaseSawtooth
                ? std::clamp((1.0 - effAdaptPhase) * adaptSubDtMs, 0.0, adaptSubDtMs)
                : (snappedIntegerK ? 0.0 : kBurstExcessMs);

            double effProxyMs = origProxyMs;
            if (isAdaptK && validSample) {
                const uint64_t tick = ++m_pxyAdaptTick;
                if (m_pxyAdaptSeenTick[effAdaptK] == 0 || (tick - m_pxyAdaptSeenTick[effAdaptK]) > 60ULL) {
                    m_pxyAdaptEmaByK[effAdaptK] = origProxyMs;
                } else {
                    m_pxyAdaptEmaByK[effAdaptK] = m_pxyAdaptEmaByK[effAdaptK] * 0.85 + origProxyMs * 0.15;
                }
                m_pxyAdaptSeenTick[effAdaptK] = tick;

                if (haveAdaptTiming) {
                    effProxyMs = std::clamp(origProxyMs - kPhaseBufMs, 0.0, 45.0);
                } else {
                    double minActiveK = 1e9;
                    int activeKCount = 0;
                    for (int k = 2; k <= 6; ++k) {
                        if (m_pxyAdaptSeenTick[k] != 0 && (tick - m_pxyAdaptSeenTick[k]) <= 24ULL) {
                            if (m_pxyAdaptEmaByK[k] < minActiveK) minActiveK = m_pxyAdaptEmaByK[k];
                            activeKCount++;
                        }
                    }
                    if (activeKCount >= 2 && minActiveK < 1e8) {
                        const double kSurplusMs = std::clamp(m_pxyAdaptEmaByK[effAdaptK] - minActiveK, 0.0, 5.50);
                        effProxyMs = std::clamp(origProxyMs - kSurplusMs, 0.0, 45.0);
                    }
                }
            }

            // Use clean GT simulation jitter on 2-thread Reflex (immune to RT GPU-fence wait swings)
            const double cpuJitForTarget = twoThreadReflex
                ? std::clamp((double)m_reflexEmaSimJitMs.load(std::memory_order_relaxed), 0.15, 2.0)
                : m_pxyEmaCpuJitMs;

            if (curMode == QC_MODE_CONSERVATIVE) {
                if (hasPhaseSawtooth) {
                    targetPxyMs = std::clamp(2.00 + 0.35 * cpuJitForTarget, 2.00, 2.70);
                } else {
                    targetPxyMs = twoThreadReflex
                        ? std::clamp(2.10 + 0.50 * cpuJitForTarget, 2.10, 2.90)
                        : std::clamp(2.10 + 0.75 * cpuJitForTarget, 2.10, 4.00);
                }
                autoEffectiveProfile.store(QC_MODE_CONSERVATIVE, std::memory_order_relaxed);
            } else if (curMode == QC_MODE_AGGRESSIVE) {
                if (hasPhaseSawtooth) {
                    targetPxyMs = std::clamp(1.20 + 0.25 * cpuJitForTarget, 1.20, 1.75);
                } else {
                    targetPxyMs = twoThreadReflex
                        ? std::clamp(1.20 + 0.40 * cpuJitForTarget, 1.20, 2.10)
                        : std::clamp(1.20 + 0.60 * cpuJitForTarget, 1.20, 3.20);
                }
                autoEffectiveProfile.store(QC_MODE_AGGRESSIVE, std::memory_order_relaxed);
            } else {
                // QC_MODE_AUTO: starts at 2.20ms, gently tightens toward 1.75ms after 24 healthy GPU-bound frames,
                // immediately relaxes up to 3.50ms on any real underflow or GPU starvation (never on healthy Fast-K!).
                const bool fastKHealthy = isFastAdaptK && (!gpuTrusted || (double)gpuPctNow >= effPeakGpuPct - 5.0);
                const bool autoUnderflow = (r2gExcessMs > 0.35f) ? true
                    : (fastKHealthy ? false
                        : (isAdaptK ? (origProxyMs < 0.50 || m_pxyUnderflowStreak >= 2) : (origProxyMs < 1.00)));
                if (!validSample) {
                    m_pxyAutoTightenScore = 0;
                } else if (autoUnderflow || gpuStarving) {
                    m_pxyAutoTightenScore = 0;
                    m_pxyAutoBaseMs = std::min(3.50, m_pxyAutoBaseMs + 0.35);
                } else if (!gpuHasRoom && effProxyMs >= m_pxyAutoBaseMs + 0.30 && origProxyMs <= 45.0) {
                    if (m_pxyAutoTightenScore < 60) m_pxyAutoTightenScore++;
                    if (m_pxyAutoTightenScore >= 24) {
                        m_pxyAutoBaseMs = std::max(1.75, m_pxyAutoBaseMs - 0.025);
                    }
                }
                if (hasPhaseSawtooth) {
                    const double baseFloor = std::clamp(m_pxyAutoBaseMs - 0.70, 1.05, 2.20);
                    targetPxyMs = std::clamp(baseFloor + 0.35 * cpuJitForTarget, 1.05, 2.50);
                } else {
                    targetPxyMs = twoThreadReflex
                        ? std::clamp(m_pxyAutoBaseMs + 0.50 * cpuJitForTarget, 1.75, 3.20)
                        : std::clamp(m_pxyAutoBaseMs + 0.85 * cpuJitForTarget, 1.75, 4.50);
                }
                autoEffectiveProfile.store((m_pxyAutoTightenScore >= 24) ? QC_MODE_AGGRESSIVE : QC_MODE_CONSERVATIVE,
                                           std::memory_order_relaxed);
            }
            livePxyTargetMs.store((float)targetPxyMs, std::memory_order_relaxed);
            liveSafetyMarginMs.store((float)targetPxyMs, std::memory_order_relaxed);

            // Asymmetric slew-rate PI update (decay cleanly on loading/PSO stall outliers > 45ms!)
            if (!validSample) {
                // Major stall / loading screen: only full-reset on genuine loading pauses (>150ms);
                // preserve smooth clock across brief 45..150ms traversal hitches so Present never spikes!
                m_pxyStableFrames = 0;
                m_pxyUnderflowStreak = 0;
                m_reflexEmaPxyMs = 0.0;
                m_reflexEmaErrMs = 0.0;
                m_reflexEmaErrInit = false;
                m_reflexHighPxyStreak.store(0u, std::memory_order_relaxed);
                m_reflexDeltaPhaseMs.store(0.0f, std::memory_order_release);
                const bool realPause = (baseDtMs > 150.0 || origProxyMs > 150.0);
                m_pxySleepMs = realPause ? 0.0 : (m_pxySleepMs * 0.80);
                m_phaseOffsetMs = 0.0;
                if (realPause) {
                    m_reflexClockPeriodMs.store(0.0f, std::memory_order_release);
                }
                m_reflexPhaseOffsetMs.store(0.0f, std::memory_order_release);
            } else if (twoThreadReflex) {
                // 2-Thread Pipelined Engine (Game Thread ReflexSleep + Render Thread Present):
                // Smooth Pace Clock + Hardware GPU-Fence + One-Shot Bresenham-Aware Phase Trim:
                //   - GT wakes at m_reflexPrevWakeQpc + T_clk + deltaPhaseMs (100% immune to K=2/K=3 t_exit jumps!)
                //   - ZERO integrator windup (no negative off<-4ms dead-zone pileup, no +15.2ms wall-hit spikes!)
                //   - GPU-bound normal frames (pxy <= targetPxyForK, r2g healthy, inFlight >= 1) apply delta = 0.0ms!
                //   - True Presenter starvation (r2gExcess > 0.35ms) or GPU bubble (inFlight == 0) backs off immediately!
                //   - Genuine excess Present queue trims smoothly at <= +0.30..+0.55ms/frame (zero dt spikes!).
                if (m_pxyStableFrames < 30) m_pxyStableFrames++;
                m_reflexPeriodEstMs.store((float)periodMs, std::memory_order_relaxed);

                const double targetPxyForK = targetPxyMs + kPhaseBufMs;
                const double hwGpuMs  = (double)m_hwGpuPeriodMs.load(std::memory_order_relaxed);
                const uint64_t hwN    = m_hwSamples.load(std::memory_order_relaxed);
                const bool haveHwGpu  = (hwN >= 4 && hwGpuMs >= 3.0 && hwGpuMs <= 80.0);
                const int  inFlNow    = liveInFlight.load(std::memory_order_relaxed);

                // Smooth flow-anchored base clock period:
                // Use the true end-to-end flowing period `periodMs` (covers BOTH gameQueue AND separate
                // presentQueue MLFG when sameAsGame=0!). Never lock tClkMs to gameQueue-only `hwGpuMs`
                // (which runs 0.5-1.5ms faster than true frame time and drains sleep monotonically to 0ms!).
                // Instead, gently pull GT faster via negative `deltaMs` ONLY when GPU utilization is genuinely
                // below peak (`gpuUnderPeak`), keeping GPU at 94-96% while preserving steady sleep!
                const double tClkMs = periodMs;
                m_reflexClockPeriodMs.store((float)std::clamp(tClkMs, 2.0, 80.0), std::memory_order_release);

                const bool presStarved    = (r2gExcessMs > 0.35f);
                const bool gpuBubble      = haveHwGpu && (inFlNow <= 0) && (origProxyMs < 1.2);
                const bool fixedUnderflow = !isAdaptK && (origProxyMs < 0.70);
                const bool adaptUnderflow = isAdaptK && (origProxyMs < 0.65) &&
                                            (!gpuTrusted || (double)gpuPctNow < effPeakGpuPct - 5.0);
                const bool gpuStarve      = gpuTrusted && (gpuPctNow < 80.0f) && (origProxyMs < 1.2);
                const bool gpuUnderPeak   = gpuTrusted && ((double)gpuPctNow < effPeakGpuPct - 4.0);
                const bool gpuHealthyTrim = !gpuTrusted || (gpuPctNow >= 85.0f);
                const double deadband     = (curMode == QC_MODE_AGGRESSIVE) ? 0.35 : 0.55;
                const double lowDeadband  = (curMode == QC_MODE_AGGRESSIVE) ? 0.65 : 0.90;

                double deltaMs = 0.0;
                const bool heavyPresentBacklog = (origProxyMs > targetPxyForK + 3.5);
                if (presStarved || gpuBubble || fixedUnderflow || adaptUnderflow || gpuStarve) {
                    starveCount.fetch_add(1, std::memory_order_relaxed);
                    double backMs = 0.60;
                    if (presStarved) backMs = std::max(backMs, std::clamp((double)r2gExcessMs * 0.75, 0.50, 2.50));
                    if (gpuBubble || gpuStarve) backMs = std::max(backMs, 1.20);
                    deltaMs = -backMs;
                } else if (origProxyMs < targetPxyForK - lowDeadband) {
                    // Symmetric cushion recovery: refill eroded sawtooth cushion BEFORE ph->0.9 starves G0!
                    const double deficit = targetPxyForK - origProxyMs;
                    deltaMs = -std::min(deficit * 0.35, 1.00);
                } else if (gpuUnderPeak && origProxyMs < targetPxyForK) {
                    // GPU has genuine headroom (e.g. 87% vs 95% peak) and Present isn't bloated -> gently speed up GT!
                    const double deficitPct = effPeakGpuPct - (double)gpuPctNow;
                    deltaMs = -std::clamp(deficitPct * 0.08, 0.25, 0.80);
                } else if (origProxyMs > targetPxyForK + deadband && (gpuHealthyTrim || heavyPresentBacklog) && (!haveHwGpu || inFlNow >= 1)) {
                    // Trim excess Present queue smoothly (even at 86-92% GPU when Adaptive holds target FPS!)
                    const double excess = origProxyMs - targetPxyForK;
                    const double maxStep = heavyPresentBacklog ? 0.55
                                         : ((curMode == QC_MODE_AGGRESSIVE) ? 0.40 : 0.30);
                    deltaMs = std::min(excess * 0.14, maxStep);
                }

                m_reflexDeltaPhaseMs.store((float)deltaMs, std::memory_order_release);
                m_phaseOffsetMs = deltaMs;
                m_reflexPhaseOffsetMs.store((float)deltaMs, std::memory_order_release);
                m_pxySleepMs = std::max(0.0, tClkMs - (double)m_reflexEmaSimMs.load(std::memory_order_relaxed));
            } else {
                if (m_pxyStableFrames < 30) m_pxyStableFrames++;
                const bool warmupDone = (curMode != QC_MODE_AUTO) || (m_pxyStableFrames >= 6);
                const double deadband = (curMode == QC_MODE_AUTO) ? 0.20 : 0.15;
                const double errMs = effProxyMs - targetPxyMs;

                if (origProxyMs < 0.50) {
                    if (m_pxyUnderflowStreak < 10) m_pxyUnderflowStreak++;
                } else {
                    m_pxyUnderflowStreak = 0;
                }

                if (gpuStarving) {
                    // GPU utilization dropped below guard -> immediately release post-Present sleep!
                    if (m_pxySleepMs > 0.50) {
                        starveCount.fetch_add(1, std::memory_order_relaxed);
                    }
                    const double dropMs = std::max(1.50, (84.0 - (double)gpuPctNow) * 0.28);
                    m_pxySleepMs = std::max(0.0, m_pxySleepMs - dropMs);
                } else if (m_pxyUnderflowStreak >= 2) {
                    // Repeated deep underflow -> fast proportional collapse to protect base FPS & 1% Low
                    if (m_pxySleepMs > 0.50) {
                        starveCount.fetch_add(1, std::memory_order_relaxed);
                    }
                    m_pxySleepMs = std::max(0.0, m_pxySleepMs * 0.50 - 1.50);
                } else if ((!isAdaptK && origProxyMs < 0.85) || (isAdaptK && origProxyMs < 0.50)) {
                    // Underflow / Presenter or GPU queue nearly drained -> immediate fast backoff!
                    if (m_pxySleepMs > 0.50) {
                        starveCount.fetch_add(1, std::memory_order_relaxed);
                    }
                    const double dropMs = std::max(1.25, (targetPxyMs - origProxyMs) * 1.50);
                    m_pxySleepMs = std::max(0.0, m_pxySleepMs - dropMs);
                } else if (curMode != QC_MODE_AGGRESSIVE && m_pxyEmaPeriodMs >= 4.0 && baseDtMs > m_pxyEmaPeriodMs * 1.35) {
                    // Single-frame hitch detected -> ease sleep slightly to protect 1% Low recovery
                    m_pxySleepMs *= 0.75;
                } else if (errMs < -deadband) {
                    // Fast downward trim to protect base FPS & 1% Low
                    m_pxySleepMs = std::max(0.0, m_pxySleepMs + std::max(errMs * 0.85, -3.00));
                } else if (warmupDone && errMs > deadband && !gpuHasRoom) {
                    // Gentle upward ramp ONLY after warmup & while GPU is genuinely saturated (or probe unavailable)
                    const double maxUp = (curMode == QC_MODE_AGGRESSIVE) ? 0.85
                                       : ((curMode == QC_MODE_AUTO) ? 0.55 : 0.45);
                    m_pxySleepMs += std::min(errMs * 0.22, maxUp);
                }
                const double rawPeriodMs = (baseDtMs >= 3.0 && baseDtMs <= 80.0)
                    ? baseDtMs : (origProxyMs + m_pxyEmaCpuMs + m_pxySleepMs);
                const double estPeriodMs = (m_pxyEmaPeriodMs >= 3.0)
                    ? std::min(rawPeriodMs, m_pxyEmaPeriodMs) : rawPeriodMs;
                // Physical maximum drainable queue per frame is (estPeriodMs - targetPxyMs).
                // Applying capFrac to maxDrainMs (instead of estPeriodMs * capFrac - targetPxyMs)
                // avoids double-subtracting targetPxyMs so pipelined engines can always drain
                // Present backlog down to targetPxyMs without hitting an artificial ceiling.
                const double capFrac = (curMode == QC_MODE_AGGRESSIVE) ? 0.96
                                     : ((curMode == QC_MODE_AUTO) ? 0.92 : 0.84);
                const double capAbs  = (curMode == QC_MODE_AGGRESSIVE) ? 35.0 : 28.0;
                const double maxDrainMs = std::max(0.0, estPeriodMs - targetPxyMs);
                const double maxSleepMs = std::clamp(maxDrainMs * capFrac, 0.0, capAbs);
                m_pxySleepMs = std::clamp(m_pxySleepMs, 0.0, maxSleepMs);
            }

            liveActive.store(true, std::memory_order_release);
            if (useReflexPath) {
                // Pre-Input Reflex Mode: publish closed-loop target sleep to onReflexSleepTick() and spend 0.0ms in Present!
                m_pendingReflexPxySleepMs.store((float)m_pxySleepMs, std::memory_order_release);
                if (!m_reflexLogged.exchange(true, std::memory_order_relaxed) && m_log) {
                    m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): Pre-Input Reflex Sync ACTIVE (mode=%s targetPxy=%.2fms overrideOpti=%d)\n",
                          queueCutModeName(curMode), targetPxyMs, reflexOverridingOpti.load(std::memory_order_relaxed) ? 1 : 0);
                }
                return;
            }

            m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
            if (!m_pxyLogged.exchange(true, std::memory_order_relaxed) && m_log) {
                m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): Post-Present Pxy-Shift ACTIVE (FFX-SC AL2=OFF; mode=%s targetPxy=%.2fms)\n",
                      queueCutModeName(curMode), targetPxyMs);
            }

            if (m_pxySleepMs >= 0.20) {
                const double qpcMs = (double)m_qpcFreq.QuadPart / 1000.0;
                LARGE_INTEGER t0{}, t1{};
                QueryPerformanceCounter(&t0);
                hybridSleepUntil(t0.QuadPart + (int64_t)(m_pxySleepMs * qpcMs), 0ULL);
                QueryPerformanceCounter(&t1);
                const double actualMs = (double)(t1.QuadPart - t0.QuadPart) / qpcMs;
                m_prevReflexSlept = (actualMs >= 1.00);
            liveSleepMs.store((float)actualMs, std::memory_order_relaxed);
                const float prevEma = liveEmaSleepMs.load(std::memory_order_relaxed);
                liveEmaSleepMs.store(prevEma * 0.80f + (float)actualMs * 0.20f, std::memory_order_relaxed);
                pxyShiftCount.fetch_add(1, std::memory_order_relaxed);
            } else {
                liveSleepMs.store(0.0f, std::memory_order_relaxed);
                liveEmaSleepMs.store(liveEmaSleepMs.load(std::memory_order_relaxed) * 0.80f, std::memory_order_relaxed);
            }
            return;
        }

        // FG=OFF path: reset Pxy state; if AL2/real Reflex NOT active, run GPU-fence controller (or defer to Reflex Sleep)
        m_pxySleepMs = 0.0;
        m_pendingReflexPxySleepMs.store(0.0f, std::memory_order_release);
        m_pxyStableFrames = 0;
        clearAdaptPxyState();
        if (gameAl2Enabled.load(std::memory_order_acquire) || yieldedToNativeAl2.load(std::memory_order_acquire)) {
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NATIVE_AL2, std::memory_order_release);
            return;
        }
        if (realNvidiaReflexActive.load(std::memory_order_acquire) || yieldedToRealReflex.load(std::memory_order_acquire)) {
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NATIVE_REFLEX, std::memory_order_release);
            return;
        }
        if (gameQueue && vrrWaitMs < 0.5f) {
            if (reflexEnabledCfg.load(std::memory_order_acquire) && reflexLive.load(std::memory_order_acquire)) {
                activePath.store(QC_PATH_REFLEX, std::memory_order_release);
                liveActive.store(true, std::memory_order_release);
                return; // Executed at pre-input Reflex Sleep instead of Present exit!
            }
            activePath.store(QC_PATH_FENCE, std::memory_order_release);
            liveActive.store(true, std::memory_order_release);
            onGameInputTick();
        } else {
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
        }
    }

    // Post-Present GPU-Fence tick for Direct-SC games without Anti-Lag 2 / real Reflex
    void onPostDirectPresent(float vrrWaitMs) {
        LARGE_INTEGER tExitNow{};
        QueryPerformanceCounter(&tExitNow);
        m_lastPresentExitQpc.store(tExitNow.QuadPart, std::memory_order_release);
        m_presentTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        m_presentFrameSeq.fetch_add(1, std::memory_order_acq_rel);
        if (m_presentExitEvt) SetEvent(m_presentExitEvt);
        tickReflexActivityTimeout();

        const int curMode = mode.load(std::memory_order_acquire);
        if (curMode == QC_MODE_OFF) {
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            liveEmaSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NONE, std::memory_order_release);
            return;
        }
        // Zero-Conflict Rule: whenever Anti-Lag 2 or real NVIDIA Reflex is active, NEVER run QueueCut on Direct-SC!
        if (gameAl2Enabled.load(std::memory_order_acquire) || yieldedToNativeAl2.load(std::memory_order_acquire)) {
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NATIVE_AL2, std::memory_order_release);
            return;
        }
        if (realNvidiaReflexActive.load(std::memory_order_acquire) || yieldedToRealReflex.load(std::memory_order_acquire)) {
            liveActive.store(false, std::memory_order_release);
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            activePath.store(QC_PATH_NATIVE_REFLEX, std::memory_order_release);
            return;
        }
        if (vrrWaitMs >= 0.5f) {
            liveSleepMs.store(0.0f, std::memory_order_relaxed);
            return;
        }
        if (reflexEnabledCfg.load(std::memory_order_acquire) && reflexLive.load(std::memory_order_acquire)) {
            activePath.store(QC_PATH_REFLEX, std::memory_order_release);
            liveActive.store(true, std::memory_order_release);
            return; // Executed at pre-input Reflex Sleep instead of Present exit!
        }
        activePath.store(QC_PATH_FENCE, std::memory_order_release);
        liveActive.store(true, std::memory_order_release);
        onGameInputTick();
    }

    // Convenience: call original UpdateAntiLagState bypassing our hook (for native fallback keepalive)
    HRESULT callOriginal(void* pExt, void* pData) const {
        PfnUpdateAntiLagState fn = m_origUpdateFn;
        if (!fn || !pExt) return E_POINTER;
        return fn(pExt, pData);
    }

    // Anti-Lag 2 Pause/ESC Menu 0x20 (kFlagEndOfFrame) dropout fallback (Issue #7):
    // Some games (e.g. Cyberpunk 2077) send v2 kFlagEndOfFrame (0x20) every gameplay frame while
    // Anti-Lag 2 is active, but stop sending 0x20 in pause/ESC menus while still calling
    // UpdateAntiLagState(NULL), causing amdxc64.dll Delag to sleep ~26 ms/frame (~35 real FPS).
    // Strict multi-signal guard prevents any false trigger on intentional FPS caps or GPU-bound scenes:
    //   - Enabled (`Al2PauseFix=1`), native AL2 active, gameAl2MaxFps == 0, FG ON, frameMs <= 100 ms
    //   - Known GPU utilization < 85% (and < 60% to arm), game previously sent 0x20 and NULL tick < 100 ms ago
    //   - Game's 0x20 absent >= 300 ms, NULL-tick driver sleep >= 8 ms & > 75% of frameMs, Present < 1 ms
    //   - 15 consecutive real frames to arm; yields immediately on first 0x20 or v1 mode change from game.
    bool evaluateAl2EndOfFrameDropout(
        double nowMs, bool al2Active, uint32_t maxFps, bool fgOn,
        double frameMs, double presentMs, float gpuPct,
        bool sawMark, double lastMarkMs, double lastTickMs, double nullSleepMs)
    {
        if (m_al2PauseResetReq.exchange(false, std::memory_order_acq_rel)) {
            m_missingRenderEndStreak = 0;
            if (al2PauseFallbackActive.exchange(false, std::memory_order_acq_rel) && m_log) {
                m_log("[RDNA-MLFG] AL2-PAUSE-FIX: Game resumed 0x20/v1 -> fallback yielded immediately (injected=%llu)\n",
                      (unsigned long long)al2PauseFallbackCount.load(std::memory_order_relaxed));
            }
            return false;
        }
        const bool usable = al2PauseFixEnabled.load(std::memory_order_acquire)
            && al2Active && (maxFps == 0u)
            && fgOn && (frameMs > 0.0 && frameMs <= 100.0)
            && (gpuPct > 1.0f && gpuPct < 85.0f)
            && sawMark && (nowMs - lastTickMs) >= 0.0 && (nowMs - lastTickMs) < 100.0;
        if (!usable) {
            m_missingRenderEndStreak = 0;
            if (al2PauseFallbackActive.exchange(false, std::memory_order_acq_rel) && m_log) {
                m_log("[RDNA-MLFG] AL2-PAUSE-FIX: 0x20 fallback deactivated (al2=%d maxFps=%u fg=%d gpu=%.0f%%)\n",
                      al2Active ? 1 : 0, maxFps, fgOn ? 1 : 0, gpuPct);
            }
            return false;
        }
        if (!al2PauseFallbackActive.load(std::memory_order_acquire)) {
            const bool stuck = (nowMs - lastMarkMs) >= 300.0
                && (nullSleepMs >= 8.0) && (nullSleepMs > 0.75 * frameMs)
                && (presentMs < 1.0) && (gpuPct < 60.0f);
            m_missingRenderEndStreak = stuck ? (m_missingRenderEndStreak + 1u) : 0u;
            if (m_missingRenderEndStreak < 15u) {
                return false;
            }
            if (!al2PauseFallbackActive.exchange(true, std::memory_order_acq_rel) && m_log) {
                m_log("[RDNA-MLFG] AL2-PAUSE-FIX: ESC/pause 0x20 dropout verified (markAge=%.0fms sleep=%.1fms frame=%.1fms pxy=%.2fms gpu=%.0f%%) -> injecting safe 0x20 fallback\n",
                      nowMs - lastMarkMs, nullSleepMs, frameMs, presentMs, gpuPct);
            }
        }
        return true;
    }

    bool maybeInjectAl2EndOfFrameFallback(bool fgOn, double frameMs, double presentMs, float gpuPct) {
        if (!al2PauseFixEnabled.load(std::memory_order_acquire)) return false;
        const bool al2On = gameAl2Enabled.load(std::memory_order_acquire) &&
                           !amdDelagBypassed.load(std::memory_order_acquire);
        const uint32_t maxFps = gameAl2MaxFps.load(std::memory_order_acquire);
        const bool sawMark = m_al2SawMark.load(std::memory_order_acquire);
        if (!sawMark && !al2PauseFallbackActive.load(std::memory_order_relaxed)) return false;
        const double qpcMs = (m_qpcFreq.QuadPart > 0) ? ((double)m_qpcFreq.QuadPart / 1000.0) : 10000.0;
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        const double nowMs      = (double)nowQpc.QuadPart / qpcMs;
        const double lastMarkMs = (double)m_al2LastMarkQpc.load(std::memory_order_acquire) / qpcMs;
        const double lastTickMs = (double)m_al2NullTickQpc.load(std::memory_order_acquire) / qpcMs;
        const double nullSlpMs  = (double)m_al2NullSleepMs.load(std::memory_order_acquire);
        if (!evaluateAl2EndOfFrameDropout(nowMs, al2On, maxFps, fgOn, frameMs, presentMs, gpuPct,
                                          sawMark, lastMarkMs, lastTickMs, nullSlpMs)) {
            return false;
        }
        void* ext = m_al2MarkExt.load(std::memory_order_acquire);
        if (!ext) ext = m_extAtomic.load(std::memory_order_acquire);
        if (!ext || !m_origUpdateFn) return false;
        alignas(16) uint8_t pkt[0xB0] = {};
        *(uint32_t*)(pkt + 0x00) = 0xB0u;
        *(uint32_t*)(pkt + 0x04) = 2u;
        *(uint32_t*)(pkt + 0x08) = kFlagEndOfFrame;
        HRESULT hr = callOriginal(ext, pkt);
        if (SUCCEEDED(hr)) {
            al2PauseFallbackCount.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

private:
    static inline std::atomic<NoExcuseQC*> s_activeInstance{nullptr};

    uint32_t              m_missingRenderEndStreak = 0;
    std::atomic<bool>     m_al2SawMark{false};
    std::atomic<bool>     m_al2PauseResetReq{false};
    std::atomic<void*>    m_al2MarkExt{nullptr};
    std::atomic<int64_t>  m_al2LastMarkQpc{0};
    std::atomic<int64_t>  m_al2NullTickQpc{0};
    std::atomic<float>    m_al2NullSleepMs{0.0f};

    LogFn                 m_log = nullptr;
    LARGE_INTEGER         m_qpcFreq{};
    std::mutex            m_hookMtx;
    void*                 m_ext = nullptr;
    std::atomic<void*>    m_extAtomic{nullptr};
    void**                m_hookedVt = nullptr;
    PfnUpdateAntiLagState m_origUpdateFn = nullptr;

    std::mutex            m_fenceMtx;
    ID3D12Device*         m_fenceDev = nullptr;
    ID3D12Fence*          m_fence = nullptr;
    HANDLE                m_fenceEvt = nullptr;
    HANDLE                m_watchEvt = nullptr;
    HANDLE                m_watchThread = nullptr;
    std::atomic<bool>     m_watchStop{false};
    std::atomic<bool>     m_watchWaitingIdle{false};

    FrameSlot             m_slots[8]{};
    std::atomic<uint64_t> m_submittedSeq{0};
    std::atomic<uint64_t> m_lastCompletedSeq{0};
    std::atomic<int64_t>  m_lastCompletedQpc{0};
    std::atomic<int64_t>  m_lastInputEndQpc{0};
    std::atomic<int64_t>  m_lastRenderEndQpc{0};
    std::atomic<int>      m_starveStreak{0};

    std::atomic<float>    m_lastGpuUtilPct{0.0f};
    std::atomic<bool>     m_lastGpuProbeTrust{false};
    std::atomic<float>    m_lastVrrWaitMs{0.0f};
    std::atomic<bool>     m_lastFgActive{false};
    std::atomic<int>      m_lastMult{2};
    std::atomic<bool>     m_lastAllowAsync{false};
    std::atomic<bool>     m_isDirectSc{false};
    std::atomic<bool>     m_yieldLogged{false};
    std::atomic<bool>     m_nvYieldLogged{false};
    std::atomic<bool>     m_pxyLogged{false};
    std::atomic<bool>     m_reflexLogged{false};
    std::atomic<bool>     m_al2PrivDataActive{false};
    std::atomic<bool>     m_hookAl2Enabled{false};
    std::atomic<bool>     m_sawExplicitAl2V1{false};
    std::atomic<uint64_t> m_lastAl2SeenTick{0};
    std::atomic<uint32_t> m_al2IdleFrames{0};
    std::atomic<bool>     m_idlePrivDataLogged{false};
    std::atomic<float>    m_lastMlfgGpuMs{0.0f};
    std::atomic<float>    m_lastOrigProxyMs{0.0f};
    std::atomic<float>    m_lastG0ExcessLagMs{0.0f};

    // Reflex / PCL hook bridge & per-frame synchronization state
    ReflexHookManager     m_reflexHooks;
    std::atomic<bool>     m_optiHosted{false};
    std::atomic<int>      m_optiLlOutput{kOptiLlAuto};
    std::atomic<float>    m_optiFpsLimit{0.0f};
    std::atomic<bool>     m_isNvidiaGpu{false};
    std::atomic<bool>     m_realNvLowLatencyFlag{false};
    std::atomic<bool>     m_optiRealNvReflex{false};
    std::atomic<bool>     m_reflexObserved{false};
    std::atomic<uint64_t> m_lastReflexTickMs{0};
    std::atomic<uint64_t> m_lastReflexSleepCallMs{0};
    std::atomic<uint32_t> m_reflexSilentFrames{0};
    std::atomic<uint32_t> m_reflexMinIntervalUs{0};
    std::atomic<uint64_t> m_presentFrameSeq{0};
    std::atomic<uint64_t> m_lastReflexConsumedSeq{UINT64_MAX};
    std::atomic<float>    m_pendingReflexPxySleepMs{0.0f};
    std::atomic<float>    m_accumReflexSleepMs{0.0f};
    std::atomic<uint32_t> m_presentTid{0};
    std::atomic<uint32_t> m_reflexTid{0};
    std::atomic<int64_t>  m_lastPresentExitQpc{0};
    std::atomic<float>    m_reflexPhaseOffsetMs{0.0f};
    std::atomic<float>    m_reflexPeriodEstMs{0.0f};
    std::atomic<float>    m_reflexClockPeriodMs{0.0f};
    std::atomic<float>    m_reflexDeltaPhaseMs{0.0f};
    std::atomic<float>    m_reflexEmaSimMs{0.0f};
    std::atomic<float>    m_reflexEmaSimJitMs{0.30f};
    std::atomic<uint32_t> m_reflexHighPxyStreak{0};
    std::atomic<bool>     m_reflexTrimAck{false};
    std::atomic<bool>     m_shuttingDown{false};
    HANDLE                m_presentExitEvt = nullptr;
    double                m_phaseOffsetMs = 0.0;
    double                m_reflexEmaPxyMs = 0.0;
    double                m_reflexEmaErrMs = 0.0;
    bool                  m_reflexEmaErrInit = false;
    int64_t               m_reflexPrevWakeQpc = 0;
    bool                  m_prevReflexSlept = false;
    uint64_t              m_reflexAnchorSeq = 0;

    // Watcher-updated hardware GPU completion metrics (atomic for lock-free reads on input thread)
    std::atomic<float>    m_hwGpuPeriodMs{0.0f};
    std::atomic<float>    m_hwBacklogMs{0.0f};
    std::atomic<uint64_t> m_hwSamples{0};
    std::atomic<double>   m_emaCpuWorkMs{0.0};

    int64_t               m_prevSubmitQpc = 0;
    int64_t               m_prevWakeQpc = 0;
    double                m_emaSubmitPeriodMs = 0.0;
    double                m_targetBacklogMs = 1.20;
    double                m_gpuOffsetMs = 0.0;
    int                   m_autoTightenScore = 0;
    double                m_pxySleepMs = 0.0;
    double                m_pxyAutoBaseMs = 2.20;
    double                m_pxyEmaCpuMs = 0.0;
    double                m_pxyEmaCpuJitMs = 0.35;
    double                m_pxyEmaPeriodMs = 0.0;
    int                   m_pxyAutoTightenScore = 0;
    int                   m_pxyStableFrames = 0;
    int                   m_pxyUnderflowStreak = 0;
    int                   m_pxyLastMult = 0;
    double                m_pxyAdaptEmaByK[7]{};
    uint64_t              m_pxyAdaptSeenTick[7]{};
    int                   m_pxyAdaptKDelay[2]{};
    double                m_pxyAdaptPhaseDelay[2]{-1.0, -1.0};
    int                   m_pxyZeroPhaseStreak = 0;
    uint64_t              m_pxyAdaptTick = 0;

    void clearAdaptPxyState() {
        for (int k = 0; k < 7; ++k) {
            m_pxyAdaptEmaByK[k] = 0.0;
            m_pxyAdaptSeenTick[k] = 0;
        }
        m_pxyAdaptKDelay[0] = 0;
        m_pxyAdaptKDelay[1] = 0;
        m_pxyAdaptPhaseDelay[0] = -1.0;
        m_pxyAdaptPhaseDelay[1] = -1.0;
        m_pxyZeroPhaseStreak = 0;
        m_pxyAdaptTick = 0;
    }

    void syncAl2StateAndContext() {
        const bool hooked = hookInstalled.load(std::memory_order_acquire);
        const bool al2On = hooked
            ? m_hookAl2Enabled.load(std::memory_order_acquire)
            : m_al2PrivDataActive.load(std::memory_order_acquire);
        const bool prevAl2 = gameAl2Enabled.exchange(al2On, std::memory_order_acq_rel);
        if (!al2On && prevAl2) {
            m_yieldLogged.store(false, std::memory_order_relaxed);
            if (m_log) {
                m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): Anti-Lag 2 no longer active -> QueueCut unlocked (mode=%s)\n",
                      queueCutModeName(mode.load(std::memory_order_relaxed)));
            }
        }
        setPipelineContext(
            m_lastFgActive.load(std::memory_order_acquire),
            m_lastAllowAsync.load(std::memory_order_acquire),
            m_isDirectSc.load(std::memory_order_acquire));
    }

    void updateRealNvidiaReflexState() {
        const bool realNv = m_realNvLowLatencyFlag.load(std::memory_order_acquire) ||
                            m_optiRealNvReflex.load(std::memory_order_acquire);
        const bool prev = realNvidiaReflexActive.exchange(realNv, std::memory_order_acq_rel);
        if (!realNv && prev) {
            m_nvYieldLogged.store(false, std::memory_order_relaxed);
        }
        if (prev != realNv) {
            setPipelineContext(
                m_lastFgActive.load(std::memory_order_acquire),
                m_lastAllowAsync.load(std::memory_order_acquire),
                m_isDirectSc.load(std::memory_order_acquire));
        }
    }

    bool shouldSwallowHostReflexLocked(bool isRealNvidia) const {
        if (!reflexEnabledCfg.load(std::memory_order_acquire)) return false;
        if (mode.load(std::memory_order_acquire) == QC_MODE_OFF) return false;
        if (isRealNvidia || realNvidiaReflexActive.load(std::memory_order_acquire)) return false;
        if (!m_optiHosted.load(std::memory_order_acquire)) return false;
        // Under OptiScaler fakenvapi:
        //   - LowLatencyOutput == 7 (FPS Limiter): call origSleep() and subtract hostSleepMs (keeps FramerateLimit native)
        //   - LowLatencyOutput == 6 (NVIDIA Reflex): never swallow real NVIDIA Reflex
        //   - LowLatencyOutput == auto / 3 (AL2) / 2,8 (LatencyFleX) / 4 (XeLL): cleanly take over & swallow origSleep()!
        const int llOut = m_optiLlOutput.load(std::memory_order_acquire);
        if (llOut == kOptiLlFpsLimiter || llOut == kOptiLlNvidiaReflex) return false;
        return true;
    }

    void executeReflexQueueCutSleep(double hostSleepMs, bool swallowed, bool fromMarkerFallback) {
        if (!reflexEnabledCfg.load(std::memory_order_acquire)) return;
        const int curMode = mode.load(std::memory_order_acquire);
        if (curMode == QC_MODE_OFF) return;
        if (realNvidiaReflexActive.load(std::memory_order_acquire) ||
            (!reflexOverridingOpti.load(std::memory_order_acquire) && gameAl2Enabled.load(std::memory_order_acquire))) {
            return;
        }

        // Deduplication:
        // - Nested Streamline -> NVAPI calls are already suppressed via tls_sleepDepth.
        // - On single-thread engines, deduplicate by m_presentFrameSeq so duplicate Sleep calls
        //   before Present cannot double-sleep.
        // - On 2-thread engines (Game Thread != Render Thread), Frame N+1 legitimately calls
        //   ReflexSleep right after Simulation(N) finishes BEFORE Present(N) exits (same m_presentFrameSeq!),
        //   so only suppress back-to-back duplicate calls within <0.25ms!
        m_reflexTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        const bool sepThread = isReflexSeparateThread();
        const double qpcMs = (double)m_qpcFreq.QuadPart / 1000.0;
        LARGE_INTEGER tEnterSlp{};
        QueryPerformanceCounter(&tEnterSlp);
        if (sepThread) {
            if (m_reflexPrevWakeQpc > 0 && tEnterSlp.QuadPart > m_reflexPrevWakeQpc) {
                const double sincePrevWakeMs = (double)(tEnterSlp.QuadPart - m_reflexPrevWakeQpc) / qpcMs;
                if (sincePrevWakeMs < 0.25) return;
            }
        } else {
            const uint64_t curSeq = m_presentFrameSeq.load(std::memory_order_acquire);
            const uint64_t prevSeq = m_lastReflexConsumedSeq.exchange(curSeq, std::memory_order_acq_rel);
            if (prevSeq == curSeq && curSeq > 0ULL) {
                return;
            }
        }

        liveHostSleepMs.store((float)hostSleepMs, std::memory_order_relaxed);
        const bool fgNow     = m_lastFgActive.load(std::memory_order_acquire);
        const bool directNow = m_isDirectSc.load(std::memory_order_acquire);
        const float vrrNow   = m_lastVrrWaitMs.load(std::memory_order_relaxed);

        // Compute optional FPS cap period when swallowing OptiScaler's Sleep (honors OptiScaler FramerateLimit & SetSleepMode.minimumIntervalUs)
        double capPeriodMs = 0.0;
        if (swallowed) {
            const float optiLim = m_optiFpsLimit.load(std::memory_order_relaxed);
            if (optiLim >= 15.0f && optiLim <= 1000.0f) {
                capPeriodMs = std::max(capPeriodMs, 1000.0 / (double)optiLim);
            }
            const uint32_t minUs = m_reflexMinIntervalUs.load(std::memory_order_relaxed);
            if (minUs >= 1000u && minUs <= 100000u) {
                capPeriodMs = std::max(capPeriodMs, (double)minUs / 1000.0);
            }
        }

        if (fgNow && !directNow) {
            const LARGE_INTEGER t0 = tEnterSlp;
            int64_t targetQpc = t0.QuadPart;
            bool capDominated = false;
            bool didFenceClamp = false;
            uint64_t safeGpuWakeAfterSub = 0ULL;

            // Measure pure Game Thread simulation duration (C_sim) on 2-thread engines.
            // Ignore frames where GT blocked on the engine's internal GT->RT sync (prev sleep=0 while RT was blocked in Present).
            if (sepThread && m_reflexPrevWakeQpc > 0 && t0.QuadPart > m_reflexPrevWakeQpc &&
                (m_prevReflexSlept || m_lastOrigProxyMs.load(std::memory_order_relaxed) < 1.5f)) {
                const double rawSimMs = (double)(t0.QuadPart - m_reflexPrevWakeQpc) / qpcMs;
                if (rawSimMs >= 0.2 && rawSimMs <= 50.0) {
                    const float prevSim = m_reflexEmaSimMs.load(std::memory_order_relaxed);
                    if (prevSim <= 0.01f) {
                        m_reflexEmaSimMs.store((float)rawSimMs, std::memory_order_relaxed);
                        m_reflexEmaSimJitMs.store(0.30f, std::memory_order_relaxed);
                    } else {
                        const double dev = std::min(std::fabs(rawSimMs - (double)prevSim), 4.0);
                        const float prevJit = m_reflexEmaSimJitMs.load(std::memory_order_relaxed);
                        m_reflexEmaSimJitMs.store(prevJit * 0.85f + (float)dev * 0.15f, std::memory_order_relaxed);
                        m_reflexEmaSimMs.store(prevSim * 0.85f + (float)rawSimMs * 0.15f, std::memory_order_relaxed);
                    }
                }
            }

            const bool useSmoothPaceClock = sepThread && (vrrNow < 0.5f) &&
                                            !m_shuttingDown.load(std::memory_order_acquire);
            if (useSmoothPaceClock) {
                // 1) Hard inFlight <= 1 hardware GPU queue cap (prevents +1 extra buffered frame pileup!)
                const uint64_t subAtEnter = m_submittedSeq.load(std::memory_order_acquire);
                if (m_fence && m_fenceEvt && subAtEnter > 1ULL) {
                    const uint64_t compNow = m_fence->GetCompletedValue();
                    if (subAtEnter > compNow + 1ULL) {
                        const uint64_t waitSeq = subAtEnter - 1ULL;
                        queueCapWaitCount.fetch_add(1, std::memory_order_relaxed);
                        didFenceClamp = true;
                        ResetEvent(m_fenceEvt);
                        if (SUCCEEDED(m_fence->SetEventOnCompletion(waitSeq, m_fenceEvt))) {
                            WaitForSingleObject(m_fenceEvt, 20);
                        }
                    }
                }
                safeGpuWakeAfterSub = subAtEnter;

                // 2) Smooth Pace Clock: targetQpc = m_reflexPrevWakeQpc + T_clk + deltaPhaseMs
                //    Completely immune to Adaptive K=2 (8.64ms) <-> K=3 (12.96ms) t_exit jumps!
                const float  clkMsF  = m_reflexClockPeriodMs.load(std::memory_order_acquire);
                const double tClkMs  = (clkMsF >= 2.0f && clkMsF <= 80.0f) ? (double)clkMsF : 0.0;
                const double deltaMs = (double)m_reflexDeltaPhaseMs.exchange(0.0f, std::memory_order_acq_rel);
                LARGE_INTEGER tAfterClamp{};
                QueryPerformanceCounter(&tAfterClamp);
                if (tClkMs >= 2.0 && m_reflexPrevWakeQpc > 0) {
                    const double stepMs = std::clamp(tClkMs + deltaMs, 1.0, 85.0);
                    const int64_t candQpc = m_reflexPrevWakeQpc + (int64_t)(stepMs * qpcMs);
                    const int64_t maxQpc  = tAfterClamp.QuadPart + (int64_t)(std::min(stepMs, 45.0) * qpcMs);
                    if (candQpc > tAfterClamp.QuadPart) {
                        targetQpc = std::min(candQpc, maxQpc);
                    } else {
                        targetQpc = tAfterClamp.QuadPart;
                    }
                } else {
                    targetQpc = tAfterClamp.QuadPart;
                }
            } else {
                // Single-thread engine (or VRR cap active): execute closed-loop Pxy duration sleep
                const double targetPxySleepMs = (vrrNow >= 0.5f) ? 0.0 : (double)m_pendingReflexPxySleepMs.load(std::memory_order_acquire);
                const double remSleepMs = (hostSleepMs >= 0.5) ? std::max(0.0, targetPxySleepMs - hostSleepMs) : targetPxySleepMs;
                targetQpc = t0.QuadPart + (int64_t)(remSleepMs * qpcMs);
            }

            if (capPeriodMs > 0.0 && m_reflexPrevWakeQpc > 0) {
                const int64_t capTargetQpc = m_reflexPrevWakeQpc + (int64_t)(capPeriodMs * qpcMs);
                const int64_t capMaxQpc    = t0.QuadPart + (int64_t)(100.0 * qpcMs);
                if (capTargetQpc > targetQpc && capTargetQpc <= capMaxQpc) {
                    targetQpc = capTargetQpc;
                    capDominated = true;
                    safeGpuWakeAfterSub = 0ULL;
                }
            }

            LARGE_INTEGER tNowPre{};
            QueryPerformanceCounter(&tNowPre);
            const double remMsToTarget = (double)(targetQpc - tNowPre.QuadPart) / qpcMs;
            double actualMs = 0.0;
            bool wokeEarlyGpu = false;
            if (remMsToTarget >= 0.20) {
                if (safeGpuWakeAfterSub > 0ULL && m_fence && !capDominated) {
                    // Safe GPU early-wake: only wakes early if RT submitted a NEW frame (> subAtEnter)
                    // AND the GPU already finished it (true inFlight == 0 on sudden scene speedup!).
                    HANDLE hTimer = getThreadTimer();
                    for (;;) {
                        if (m_shuttingDown.load(std::memory_order_acquire)) break;
                        const uint64_t latestSub = m_submittedSeq.load(std::memory_order_acquire);
                        if (latestSub > safeGpuWakeAfterSub && m_fence->GetCompletedValue() >= latestSub) {
                            wokeEarlyGpu = true;
                            break;
                        }
                        LARGE_INTEGER tCur{};
                        QueryPerformanceCounter(&tCur);
                        if (tCur.QuadPart >= targetQpc) break;
                        const double rem = (double)(targetQpc - tCur.QuadPart) / qpcMs;
                        if (hTimer && rem > 0.50) {
                            const double stepSleepMs = std::min(rem - 0.30, 1.50);
                            const int64_t wait100ns = (int64_t)(stepSleepMs * 10000.0);
                            if (wait100ns > 1000LL) {
                                LARGE_INTEGER due{};
                                due.QuadPart = -wait100ns;
                                if (SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE)) {
                                    WaitForSingleObject(hTimer, 5);
                                }
                            }
                        } else {
                            YieldProcessor();
                        }
                    }
                } else {
                    hybridSleepUntil(targetQpc, 0ULL);
                }
                LARGE_INTEGER t1{};
                QueryPerformanceCounter(&t1);
                actualMs = std::max(0.0, (double)(t1.QuadPart - t0.QuadPart) / qpcMs);
                // Anchor to exact targetQpc when wakeup landed within 1.2ms so OS timer jitter never drifts!
                m_reflexPrevWakeQpc = (!wokeEarlyGpu && std::fabs((double)(t1.QuadPart - targetQpc) / qpcMs) <= 1.2)
                    ? targetQpc : t1.QuadPart;
                pxyShiftCount.fetch_add(1, std::memory_order_relaxed);
            } else {
                actualMs = std::max(0.0, (double)(tNowPre.QuadPart - t0.QuadPart) / qpcMs);
                m_reflexPrevWakeQpc = tNowPre.QuadPart;
                if (didFenceClamp) pxyShiftCount.fetch_add(1, std::memory_order_relaxed);
            }
            m_prevReflexSlept = (actualMs >= 1.00);
            liveSleepMs.store((float)actualMs, std::memory_order_relaxed);
            const float prevEmaSlp = liveEmaSleepMs.load(std::memory_order_relaxed);
            liveEmaSleepMs.store(prevEmaSlp * 0.80f + (float)actualMs * 0.20f, std::memory_order_relaxed);
            if (actualMs > 0.0) {
                float curAcc = m_accumReflexSleepMs.load(std::memory_order_relaxed);
                m_accumReflexSleepMs.store(curAcc + (float)actualMs, std::memory_order_release);
            }
            reflexSleepCount.fetch_add(1, std::memory_order_relaxed);
            if (fromMarkerFallback) reflexMarkerFallbackCount.fetch_add(1, std::memory_order_relaxed);
        } else {
            // Direct-SC or FG=OFF: run GPU-fence controller directly at Reflex Sleep!
            if (vrrNow < 0.5f && hostSleepMs < 0.5) {
                onGameInputTick();
                const float slp = liveSleepMs.load(std::memory_order_relaxed);
                if (slp > 0.0f) {
                    float curAcc = m_accumReflexSleepMs.load(std::memory_order_relaxed);
                    m_accumReflexSleepMs.store(curAcc + slp, std::memory_order_release);
                }
            } else {
                liveSleepMs.store(0.0f, std::memory_order_relaxed);
            }
            reflexSleepCount.fetch_add(1, std::memory_order_relaxed);
            if (fromMarkerFallback) reflexMarkerFallbackCount.fetch_add(1, std::memory_order_relaxed);
        }
    }

    static bool sReflexSleepBegin(void* ctx, bool /*fromStreamline*/, bool isRealNvidia, bool* outRunQueueCut) {
        auto* self = reinterpret_cast<NoExcuseQC*>(ctx);
        if (outRunQueueCut) *outRunQueueCut = false;
        if (!self) return false;
        const uint64_t nowMs = GetTickCount64();
        self->m_lastReflexTickMs.store(nowMs, std::memory_order_release);
        self->m_lastReflexSleepCallMs.store(nowMs, std::memory_order_release);
        self->m_reflexSilentFrames.store(0u, std::memory_order_relaxed);
        self->m_reflexObserved.store(true, std::memory_order_release);

        if (!self->reflexEnabledCfg.load(std::memory_order_acquire)) return false;
        if (isRealNvidia) {
            if (!self->m_realNvLowLatencyFlag.exchange(true, std::memory_order_acq_rel)) {
                self->updateRealNvidiaReflexState();
            }
            return false;
        }
        if (self->mode.load(std::memory_order_acquire) == QC_MODE_OFF) {
            self->m_reflexHooks.restoreSavedHostSleepMode();
            self->reflexOverridingOpti.store(false, std::memory_order_release);
            return false;
        }
        if (self->realNvidiaReflexActive.load(std::memory_order_acquire)) {
            return false;
        }

        const bool swallow = self->shouldSwallowHostReflexLocked(isRealNvidia);
        const bool prevOv = self->reflexOverridingOpti.exchange(swallow, std::memory_order_acq_rel);
        const bool prevLive = self->reflexLive.exchange(true, std::memory_order_acq_rel);
        if (swallow) {
            // Taking over OptiScaler fakenvapi: clear stale OptiScaler non-native AL2 PrivateData lock!
            if (!self->hookInstalled.load(std::memory_order_acquire) &&
                self->m_al2PrivDataActive.load(std::memory_order_acquire)) {
                self->m_al2PrivDataActive.store(false, std::memory_order_release);
                self->syncAl2StateAndContext();
            }
        }
        if (!prevLive || prevOv != swallow) {
            self->setPipelineContext(
                self->m_lastFgActive.load(std::memory_order_acquire),
                self->m_lastAllowAsync.load(std::memory_order_acquire),
                self->m_isDirectSc.load(std::memory_order_acquire));
        }

        // Only run QueueCut if NOT yielded to native AMD AL2 (non-OptiScaler)
        const bool nativeAl2Block = !swallow && self->gameAl2Enabled.load(std::memory_order_acquire);
        if (outRunQueueCut) *outRunQueueCut = !nativeAl2Block;
        return swallow;
    }

    static void sReflexSleepEnd(void* ctx, bool /*fromStreamline*/, bool /*isRealNvidia*/,
                                double hostSleepMs, bool swallowed, bool runQueueCut) {
        auto* self = reinterpret_cast<NoExcuseQC*>(ctx);
        if (!self || !runQueueCut) return;
        self->executeReflexQueueCutSleep(hostSleepMs, swallowed, false);
    }

    static bool sReflexNvSetSleepMode(void* ctx, IUnknown* /*pDev*/, const uint8_t* /*rawParams*/, uint32_t /*paramBytes*/,
                                      bool lowLatencyOn, uint32_t minIntervalUs, bool isRealNvidia) {
        auto* self = reinterpret_cast<NoExcuseQC*>(ctx);
        if (!self) return false;
        self->m_reflexMinIntervalUs.store(minIntervalUs, std::memory_order_relaxed);
        self->m_reflexObserved.store(true, std::memory_order_release);
        if (isRealNvidia) {
            if (self->m_realNvLowLatencyFlag.exchange(lowLatencyOn, std::memory_order_acq_rel) != lowLatencyOn) {
                self->updateRealNvidiaReflexState();
            }
            return false;
        }
        if (lowLatencyOn && self->shouldSwallowHostReflexLocked(false)) {
            self->reflexOverridingOpti.store(true, std::memory_order_release);
            return true; // Force bLowLatencyMode=false into OptiScaler fakenvapi!
        }
        return false;
    }

    static bool sReflexSlSetOptions(void* ctx, const SlReflexOptionsView* opts) {
        auto* self = reinterpret_cast<NoExcuseQC*>(ctx);
        if (!self || !opts) return false;
        self->m_reflexMinIntervalUs.store(opts->frameLimitUs, std::memory_order_relaxed);
        self->m_reflexObserved.store(true, std::memory_order_release);
        const bool llOn = (opts->mode != 0u);
        if (self->m_reflexHooks.nvModuleIsRealNvidia.load(std::memory_order_acquire)) {
            if (self->m_realNvLowLatencyFlag.exchange(llOn, std::memory_order_acq_rel) != llOn) {
                self->updateRealNvidiaReflexState();
            }
            return false;
        }
        if (llOn && self->shouldSwallowHostReflexLocked(false)) {
            self->reflexOverridingOpti.store(true, std::memory_order_release);
            return true; // Force mode=Off into OptiScaler Streamline hook!
        }
        return false;
    }

    static void sReflexMarker(void* ctx, uint32_t markerType, uint64_t /*frameId*/, bool /*fromStreamline*/) {
        auto* self = reinterpret_cast<NoExcuseQC*>(ctx);
        if (!self || markerType != kReflexMarker_SimulationStart) return;
        if (!self->reflexEnabledCfg.load(std::memory_order_acquire)) return;
        if (self->mode.load(std::memory_order_acquire) == QC_MODE_OFF) return;
        if (self->realNvidiaReflexActive.load(std::memory_order_acquire) ||
            self->gameAl2Enabled.load(std::memory_order_acquire)) return;

        const uint64_t nowMs = GetTickCount64();
        // If explicit Sleep() is actively arriving, Sleep owns pre-input pacing (skip marker fallback)
        const uint64_t lastSlp = self->m_lastReflexSleepCallMs.load(std::memory_order_acquire);
        if (lastSlp > 0ULL && nowMs >= lastSlp && (nowMs - lastSlp) < 200ULL) {
            return;
        }

        // PCL-only title (sends SIMULATION_START without Sleep): sleep cleanly right BEFORE SIMULATION_START!
        self->m_lastReflexTickMs.store(nowMs, std::memory_order_release);
        self->m_reflexSilentFrames.store(0u, std::memory_order_relaxed);
        self->m_reflexObserved.store(true, std::memory_order_release);
        if (!self->reflexLive.exchange(true, std::memory_order_acq_rel)) {
            self->setPipelineContext(
                self->m_lastFgActive.load(std::memory_order_acquire),
                self->m_lastAllowAsync.load(std::memory_order_acquire),
                self->m_isDirectSc.load(std::memory_order_acquire));
        }
        self->executeReflexQueueCutSleep(0.0, false, true);
    }

    void resetTimingState() {
        m_submittedSeq.store(0, std::memory_order_relaxed);
        m_lastCompletedSeq.store(0, std::memory_order_relaxed);
        m_lastCompletedQpc.store(0, std::memory_order_relaxed);
        m_lastInputEndQpc.store(0, std::memory_order_relaxed);
        m_lastRenderEndQpc.store(0, std::memory_order_relaxed);
        m_starveStreak.store(0, std::memory_order_relaxed);
        m_lastOrigProxyMs.store(0.0f, std::memory_order_relaxed);
        m_lastG0ExcessLagMs.store(0.0f, std::memory_order_relaxed);
        m_hwGpuPeriodMs.store(0.0f, std::memory_order_relaxed);
        m_hwBacklogMs.store(0.0f, std::memory_order_relaxed);
        m_hwSamples.store(0, std::memory_order_relaxed);
        m_emaCpuWorkMs.store(0.0, std::memory_order_relaxed);
        m_prevSubmitQpc = 0;
        m_prevWakeQpc = 0;
        m_emaSubmitPeriodMs = 0.0;
        m_gpuOffsetMs = 0.0;
        m_autoTightenScore = 0;
        m_pxySleepMs = 0.0;
        m_pxyEmaCpuMs = 0.0;
        m_pxyEmaCpuJitMs = 0.35;
        m_pxyEmaPeriodMs = 0.0;
        m_pxyAutoTightenScore = 0;
        m_pxyStableFrames = 0;
        m_pxyUnderflowStreak = 0;
        m_pxyLastMult = 0;
        m_reflexPrevWakeQpc = 0;
        m_prevReflexSlept = false;
        m_reflexAnchorSeq = 0;
        m_phaseOffsetMs = 0.0;
        m_reflexEmaPxyMs = 0.0;
        m_reflexEmaErrMs = 0.0;
        m_reflexEmaErrInit = false;
        m_reflexPhaseOffsetMs.store(0.0f, std::memory_order_relaxed);
        m_reflexPeriodEstMs.store(0.0f, std::memory_order_relaxed);
        m_reflexClockPeriodMs.store(0.0f, std::memory_order_relaxed);
        m_reflexDeltaPhaseMs.store(0.0f, std::memory_order_relaxed);
        m_reflexEmaSimMs.store(0.0f, std::memory_order_relaxed);
        m_reflexEmaSimJitMs.store(0.30f, std::memory_order_relaxed);
        m_reflexHighPxyStreak.store(0u, std::memory_order_relaxed);
        m_reflexTrimAck.store(false, std::memory_order_relaxed);
        m_lastPresentExitQpc.store(0, std::memory_order_relaxed);
        liveEmaSleepMs.store(0.0f, std::memory_order_relaxed);
        clearAdaptPxyState();
        const int curMode = mode.load(std::memory_order_relaxed);
        m_targetBacklogMs = (curMode == QC_MODE_AGGRESSIVE) ? 0.25
                          : (curMode == QC_MODE_CONSERVATIVE ? 1.40 : 1.20);
        m_pxyAutoBaseMs = (curMode == QC_MODE_AGGRESSIVE) ? 1.20
                        : (curMode == QC_MODE_CONSERVATIVE ? 2.10 : 2.20);
        liveSafetyMarginMs.store((float)m_targetBacklogMs, std::memory_order_relaxed);
        livePxyTargetMs.store((float)m_pxyAutoBaseMs, std::memory_order_relaxed);
        liveSleepMs.store(0.0f, std::memory_order_relaxed);
        liveCpuWorkMs.store(0.0f, std::memory_order_relaxed);
        liveFrameMs.store(0.0f, std::memory_order_relaxed);
        liveBacklogMs.store(0.0f, std::memory_order_relaxed);
        liveRenderLatencyMs.store(0.0f, std::memory_order_relaxed);
        liveInFlight.store(0, std::memory_order_relaxed);
        for (auto& s : m_slots) s = FrameSlot{};
    }

    void restoreVtableLocked() {
        if (!m_hookedVt || !m_origUpdateFn) return;
        DWORD oldProt = 0;
        if (VirtualProtect(&m_hookedVt[3], sizeof(void*), PAGE_READWRITE, &oldProt)) {
            m_hookedVt[3] = reinterpret_cast<void*>(m_origUpdateFn);
            DWORD dummy = 0;
            VirtualProtect(&m_hookedVt[3], sizeof(void*), oldProt, &dummy);
        }
        m_hookedVt = nullptr;
        m_origUpdateFn = nullptr;
    }

    void stopWatcherThread() {
        HANDLE hThr = nullptr;
        {
            std::lock_guard<std::mutex> lk(m_fenceMtx);
            m_watchStop.store(true, std::memory_order_release);
            if (m_watchEvt) SetEvent(m_watchEvt);
            hThr = m_watchThread;
            m_watchThread = nullptr;
        }
        if (hThr) {
            WaitForSingleObject(hThr, 2000);
            CloseHandle(hThr);
        }
    }

    static DWORD WINAPI gpuFenceWatcherProc(LPVOID param) {
        auto* self = reinterpret_cast<NoExcuseQC*>(param);
        const double qpcMs = (double)self->m_qpcFreq.QuadPart / 1000.0;
        int64_t  prevDoneQpc = 0;
        uint64_t prevDoneSeq = 0;
        uint64_t lastRecordedWaitSeq = 0;
        double   emaGpuPeriod = 0.0;
        double   emaBacklog   = 0.0;
        double   emaRenderLat = 0.0;
        uint64_t nextWatchSeq = 1;

        auto pushQueueWait = [&](double qWaitMs) {
            const double clamped = std::clamp(qWaitMs, -20.0, 60.0);
            if (self->m_hwSamples.load(std::memory_order_relaxed) == 0) {
                emaBacklog = clamped;
            } else {
                // Fast ~2-frame response (alpha=0.35) so phase-locked trim tracks changes immediately without lag
                emaBacklog = emaBacklog * 0.65 + clamped * 0.35;
            }
            self->m_hwBacklogMs.store((float)emaBacklog, std::memory_order_relaxed);
            self->liveBacklogMs.store((float)emaBacklog, std::memory_order_relaxed);
            self->m_hwSamples.fetch_add(1, std::memory_order_relaxed);
        };

        while (!self->m_watchStop.load(std::memory_order_acquire)) {
            ID3D12Fence* fence = self->m_fence;
            HANDLE evt = self->m_watchEvt;
            if (!fence || !evt) {
                Sleep(5);
                continue;
            }
            const uint64_t submitted = self->m_submittedSeq.load(std::memory_order_acquire);
            if (submitted < nextWatchSeq) {
                self->m_watchWaitingIdle.store(true, std::memory_order_release);
                WaitForSingleObject(evt, 50);
                self->m_watchWaitingIdle.store(false, std::memory_order_release);
                continue;
            }
            // If we fell behind by > 4 frames, jump to latest submitted
            if (submitted > nextWatchSeq + 4ULL) {
                nextWatchSeq = submitted;
            }

            const uint64_t compNow = fence->GetCompletedValue();
            if (compNow < nextWatchSeq) {
                ResetEvent(evt);
                if (SUCCEEDED(fence->SetEventOnCompletion(nextWatchSeq, evt))) {
                    WaitForSingleObject(evt, 100);
                }
                if (self->m_watchStop.load(std::memory_order_acquire)) break;
                if (fence->GetCompletedValue() < nextWatchSeq) continue;
            }

            LARGE_INTEGER doneQpc{};
            QueryPerformanceCounter(&doneQpc);
            const uint64_t doneSeq = fence->GetCompletedValue();
            self->m_lastCompletedQpc.store(doneQpc.QuadPart, std::memory_order_release);
            self->m_lastCompletedSeq.store(doneSeq, std::memory_order_release);

            // 1. Update true GPU execution duration (EXCLUDING idle bubbles!), render latency & negative queue-wait
            const bool exactStep = (doneSeq == nextWatchSeq) && (prevDoneSeq + 1ULL == nextWatchSeq);
            const FrameSlot s = self->m_slots[nextWatchSeq & 7];
            if (exactStep && prevDoneQpc > 0 && doneQpc.QuadPart > prevDoneQpc) {
                const int64_t tStart = (s.seq == nextWatchSeq && s.tSubmitQpc > prevDoneQpc)
                    ? s.tSubmitQpc : prevDoneQpc;
                const double execMs = (doneQpc.QuadPart > tStart)
                    ? ((double)(doneQpc.QuadPart - tStart) / qpcMs) : 0.0;
                if (execMs >= 2.0 && execMs <= 125.0) {
                    if (emaGpuPeriod <= 0.01) {
                        emaGpuPeriod = execMs;
                    } else {
                        const double cl = std::clamp(execMs, emaGpuPeriod * 0.75, emaGpuPeriod * 1.30);
                        // Smooth GPU execution duration tracking (immune to idle bubbles & single-frame variance)
                        const double alpha = (cl < emaGpuPeriod) ? 0.22 : 0.14;
                        emaGpuPeriod = emaGpuPeriod * (1.0 - alpha) + cl * alpha;
                    }
                    self->m_hwGpuPeriodMs.store((float)emaGpuPeriod, std::memory_order_relaxed);
                    self->liveFrameMs.store((float)emaGpuPeriod, std::memory_order_relaxed);
                }
            }

            if (s.seq == nextWatchSeq) {
                if (s.tInputQpc > 0 && doneQpc.QuadPart > s.tInputQpc) {
                    const double latMs = (double)(doneQpc.QuadPart - s.tInputQpc) / qpcMs;
                    if (latMs >= 1.0 && latMs <= 200.0) {
                        if (emaRenderLat <= 0.01) emaRenderLat = latMs;
                        else emaRenderLat = emaRenderLat * 0.85 + latMs * 0.15;
                        self->liveRenderLatencyMs.store((float)emaRenderLat, std::memory_order_relaxed);
                    }
                }
                // If frame `nextWatchSeq` was not yet submitted when `nextWatchSeq - 1` completed (GPU bubble),
                // record exact negative wait `tGpuDone(k-1) - tSubmit(k)` now!
                if (exactStep && lastRecordedWaitSeq < nextWatchSeq && prevDoneQpc > 0 && s.tSubmitQpc > 0) {
                    const double qWaitMs = (double)(prevDoneQpc - s.tSubmitQpc) / qpcMs;
                    pushQueueWait(qWaitMs);
                    lastRecordedWaitSeq = nextWatchSeq;
                }
            }

            // 2. Zero-frame-lag positive queue-wait measurement:
            //    Right as `doneSeq` finishes on GPU, check if `doneSeq + 1` is ALREADY submitted!
            //    QueueWaitMs(doneSeq + 1) = tGpuDone(doneSeq) - tSubmit(doneSeq + 1)
            //    (exact hardware residency before GPU starts frame `doneSeq + 1`, immune to frame duration spikes!)
            const uint64_t nextFrameSeq = doneSeq + 1ULL;
            const uint64_t latestSub = self->m_submittedSeq.load(std::memory_order_acquire);
            if (latestSub >= nextFrameSeq && lastRecordedWaitSeq < nextFrameSeq) {
                const FrameSlot sNext = self->m_slots[nextFrameSeq & 7];
                if (sNext.seq == nextFrameSeq && sNext.tSubmitQpc > 0) {
                    const double qWaitMs = (double)(doneQpc.QuadPart - sNext.tSubmitQpc) / qpcMs;
                    pushQueueWait(qWaitMs);
                    lastRecordedWaitSeq = nextFrameSeq;
                }
            }

            prevDoneQpc = doneQpc.QuadPart;
            prevDoneSeq = doneSeq;
            nextWatchSeq = std::max(nextWatchSeq + 1ULL, doneSeq + 1ULL);
        }
        return 0;
    }

    bool ensureFence(ID3D12CommandQueue* queue) {
        if (!queue) return false;
        ID3D12Device* dev = nullptr;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return false;
        if (m_fence && m_fenceDev == dev) {
            dev->Release();
            return true;
        }
        stopWatcherThread();
        std::lock_guard<std::mutex> lk(m_fenceMtx);
        if (m_fence && m_fenceDev == dev) {
            dev->Release();
            return true;
        }
        if (m_fence) {
            m_fence->Release();
            m_fence = nullptr;
        }
        m_fenceDev = nullptr;
        if (!m_fenceEvt) m_fenceEvt = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        if (!m_watchEvt) m_watchEvt = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        if (SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))) && m_fence) {
            m_fenceDev = dev;
            m_submittedSeq.store(0, std::memory_order_relaxed);
            m_lastCompletedSeq.store(0, std::memory_order_relaxed);
            for (auto& s : m_slots) s = FrameSlot{};
            m_watchStop.store(false, std::memory_order_release);
            m_watchThread = CreateThread(nullptr, 0, &NoExcuseQC::gpuFenceWatcherProc, this, 0, nullptr);
        }
        dev->Release();
        return m_fence != nullptr;
    }

    static HANDLE getThreadTimer() {
        static thread_local HANDLE s_timer = nullptr;
        if (!s_timer) {
            // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION = 0x00000002 (Win10 1803+)
            s_timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002u, TIMER_ALL_ACCESS);
            if (!s_timer) {
                s_timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            }
        }
        return s_timer;
    }

    // Returns true if woken early because GPU finished `earlyWakeFenceSeq` (GPU became idle!)
    bool hybridSleepUntil(int64_t targetQpc, uint64_t earlyWakeFenceSeq = 0) const {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= targetQpc) return false;

        if (earlyWakeFenceSeq > 0 && m_fence && m_fence->GetCompletedValue() >= earlyWakeFenceSeq) {
            return true;
        }

        const double qpcMs = (double)m_qpcFreq.QuadPart / 1000.0;
        const int64_t spinMargin = (int64_t)(0.25 * qpcMs);
        HANDLE hTimer = getThreadTimer();
        if (hTimer && (targetQpc - now.QuadPart) > spinMargin) {
            const int64_t sleepTicks = (targetQpc - now.QuadPart) - spinMargin;
            const int64_t wait100ns = (int64_t)((double)sleepTicks * (10000000.0 / (double)m_qpcFreq.QuadPart));
            if (wait100ns > 1000LL) {
                LARGE_INTEGER due{};
                due.QuadPart = -wait100ns;
                if (SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE)) {
                    if (earlyWakeFenceSeq > 0 && m_fence && m_fenceEvt) {
                        ResetEvent(m_fenceEvt);
                        if (SUCCEEDED(m_fence->SetEventOnCompletion(earlyWakeFenceSeq, m_fenceEvt))) {
                            if (m_fence->GetCompletedValue() >= earlyWakeFenceSeq) {
                                CancelWaitableTimer(hTimer);
                                return true;
                            }
                            HANDLE hs[2] = { m_fenceEvt, hTimer };
                            DWORD w = WaitForMultipleObjects(2, hs, FALSE, 50);
                            if (w == WAIT_OBJECT_0 || m_fence->GetCompletedValue() >= earlyWakeFenceSeq) {
                                CancelWaitableTimer(hTimer);
                                return true;
                            }
                        } else {
                            WaitForSingleObject(hTimer, 50);
                        }
                    } else {
                        WaitForSingleObject(hTimer, 50);
                    }
                }
            }
        }
        for (;;) {
            if (earlyWakeFenceSeq > 0 && m_fence && m_fence->GetCompletedValue() >= earlyWakeFenceSeq) {
                return true;
            }
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= targetQpc) break;
            YieldProcessor();
        }
        return false;
    }

    // Core per-frame phase-locked hardware-backlog QueueCut pacing (runs right before game input polling)
    void onGameInputTick() {
        inputTickCount.fetch_add(1, std::memory_order_relaxed);

        LARGE_INTEGER tEnter{};
        QueryPerformanceCounter(&tEnter);
        const double qpcMs = (double)m_qpcFreq.QuadPart / 1000.0;
        const int64_t tStartAll = tEnter.QuadPart;

        const int curMode = mode.load(std::memory_order_acquire);
        const uint64_t submitted = m_submittedSeq.load(std::memory_order_acquire);
        uint64_t completed = m_fence ? m_fence->GetCompletedValue() : submitted;

        int64_t inFlight = std::max<int64_t>(0, (int64_t)submitted - (int64_t)completed);

        // 1. Hardware Render Queue Clamp (inFlight <= 1 on gameQueue)
        //    Prevents 2-3 frame backlogs ahead of MFG G0 while guaranteeing Frame `submitted`
        //    keeps the GPU 100% saturated (zero base FPS loss).
        //    Phase-locked pacing below NEVER blindly stacks extra sleep on top of this wait!
        bool didFenceClampWait = false;
        if (m_fence && m_fenceEvt && submitted > 1ULL && inFlight > 1) {
            const uint64_t waitSeq = submitted - 1ULL;
            if (m_fence->GetCompletedValue() < waitSeq) {
                queueCapWaitCount.fetch_add(1, std::memory_order_relaxed);
                didFenceClampWait = true;
                ResetEvent(m_fenceEvt);
                if (SUCCEEDED(m_fence->SetEventOnCompletion(waitSeq, m_fenceEvt))) {
                    WaitForSingleObject(m_fenceEvt, 25);
                }
                completed = m_fence->GetCompletedValue();
                QueryPerformanceCounter(&tEnter);
                inFlight = std::max<int64_t>(0, (int64_t)submitted - (int64_t)completed);
            }
        }
        liveInFlight.store((int)inFlight, std::memory_order_relaxed);

        // 2. Target Hardware Queue-Wait Cushion (ms)
        const int starveSt = m_starveStreak.load(std::memory_order_relaxed);
        const float vrrWaitMs = m_lastVrrWaitMs.load(std::memory_order_relaxed);
        const float origProxyMs = m_lastOrigProxyMs.load(std::memory_order_relaxed);
        const float g0ExcessLagMs = m_lastG0ExcessLagMs.load(std::memory_order_relaxed);
        const bool fgActiveNow = m_lastFgActive.load(std::memory_order_relaxed);
        const bool vrrPacingActive = (vrrWaitMs >= 0.5f);
        const bool gpuIdleNow = (inFlight == 0 && submitted >= 4 && origProxyMs < 2.5f);
        const bool sustainedBubble = (starveSt >= 2) || (starveSt >= 1 && gpuIdleNow);
        const uint64_t hwN = m_hwSamples.load(std::memory_order_relaxed);
        const double backlogMs = (double)m_hwBacklogMs.load(std::memory_order_relaxed);
        double gpuPeriodMs = (double)m_hwGpuPeriodMs.load(std::memory_order_relaxed);
        if (gpuPeriodMs < 2.0) gpuPeriodMs = m_emaSubmitPeriodMs;

        if (curMode == QC_MODE_CONSERVATIVE) {
            m_targetBacklogMs = 1.40;
            autoEffectiveProfile.store(QC_MODE_CONSERVATIVE, std::memory_order_relaxed);
        } else if (curMode == QC_MODE_AGGRESSIVE) {
            m_targetBacklogMs = 0.25;
            autoEffectiveProfile.store(QC_MODE_AGGRESSIVE, std::memory_order_relaxed);
        } else {
            // QC_MODE_AUTO: starts at +1.20ms cushion, smoothly tightens to +0.55ms when GPU stays fed;
            // only relaxes on sustained hardware bubbles (starveSt>=2 or deep negative wait), never on
            // isolated single-frame GPU variance!
            if (sustainedBubble || vrrPacingActive || backlogMs < -0.60) {
                m_autoTightenScore = 0;
                m_targetBacklogMs = std::min(1.50, m_targetBacklogMs + 0.15);
            } else if (hwN >= 6 && backlogMs >= 0.15) {
                if (m_autoTightenScore < 60) m_autoTightenScore++;
                if (m_autoTightenScore >= 15) {
                    m_targetBacklogMs = std::max(0.55, m_targetBacklogMs - 0.03);
                }
            }
            autoEffectiveProfile.store((m_autoTightenScore >= 15) ? QC_MODE_AGGRESSIVE : QC_MODE_CONSERVATIVE,
                                       std::memory_order_relaxed);
        }
        liveSafetyMarginMs.store((float)m_targetBacklogMs, std::memory_order_relaxed);

        // 3. Hardware GPU-Start-Anchored Queue-Cut Wakeup:
        //    Anchors wakeup directly to live hardware `tGpuStart(k) = max(tGpuDone(k-1), tSubmit(k))`:
        //      `targetQpc = tGpuStart(k) + m_gpuOffsetMs`
        //    - ZERO open-loop FPS limiting (never pads fast GPU frames or sleeps when backlog <= target!)
        //    - ZERO CPU-variance jitter (same hardware-locked target regardless of CPU arrival jitter!)
        //    - ZERO double-sleep after `inFlight > 1` clamp (clamp ends at tGpuStart(k), offset measured from there!)
        //    - ZERO double-waiting on FFX-SC Async=OFF (when origProxyPresent already holds hardware backlog <= 0,
        //      never stack pre-input sleep on top of negative backlog — preserves 95-99% GPU% & 0.18ms jitter!)
        int64_t targetQpc = tEnter.QuadPart;
        const bool haveGpuExec = (hwN >= 4 && gpuPeriodMs >= 3.0);
        const float fenceGpuPct   = m_lastGpuUtilPct.load(std::memory_order_relaxed);
        const bool  fenceGpuTrust = m_lastGpuProbeTrust.load(std::memory_order_relaxed) && (fenceGpuPct > 1.0f);
        const bool  fenceCpuBound = fenceGpuTrust && (curMode == QC_MODE_AUTO) && (fenceGpuPct < 82.0f);
        const bool  fenceStarving = fenceGpuTrust && (curMode == QC_MODE_AUTO) && (fenceGpuPct < 78.0f);

        if (vrrPacingActive || fenceStarving) {
            m_gpuOffsetMs = std::max(0.0, m_gpuOffsetMs - 1.50);
        } else if (gpuIdleNow) {
            // GPU is already idle -> gentle backoff (avoids sawtooth on 1-frame fast scenes) and NEVER sleep!
            m_gpuOffsetMs = std::max(0.0, m_gpuOffsetMs - ((starveSt >= 2) ? 1.50 : 0.60));
        } else if (haveGpuExec && inFlight == 1 && submitted > 0) {
            double errMs = backlogMs - m_targetBacklogMs;
            // MFG-Aware G0 GPU-Lag Feedback (only when GPU queue itself is non-negative!)
            if (fgActiveNow && g0ExcessLagMs > 0.35f && backlogMs >= 0.0) {
                const double g0Floor = (curMode == QC_MODE_CONSERVATIVE) ? 0.60 : 0.30;
                const double g0Err = (double)g0ExcessLagMs - g0Floor;
                if (g0Err > errMs) errMs = g0Err;
            }
            if (origProxyMs >= 3.0f && errMs >= -0.25) {
                errMs = std::max(errMs, std::min((double)origProxyMs * 0.30, 2.0));
            }

            if (errMs > 0.12 && !fenceCpuBound) {
                const double maxUp = (curMode == QC_MODE_AGGRESSIVE) ? 1.60 : 1.20;
                m_gpuOffsetMs += std::min(errMs * 0.30, maxUp);
            } else if (errMs < -0.10) {
                // Fast backoff whenever queue is already below target -> never starves GPU or Presenter FIFO!
                m_gpuOffsetMs += std::max(errMs * 0.60, -2.00);
            }
            const double maxOffsetMs = std::min(gpuPeriodMs * 0.85, 45.0);
            m_gpuOffsetMs = std::clamp(m_gpuOffsetMs, 0.0, maxOffsetMs);

            // HARD ZERO-QUEUE GATE: never sleep when backlog is already negative or offset decayed to 0!
            if (m_gpuOffsetMs >= 0.15 && backlogMs > -0.25) {
                const uint64_t doneSeq = m_lastCompletedSeq.load(std::memory_order_acquire);
                const int64_t doneQpc  = m_lastCompletedQpc.load(std::memory_order_acquire);
                const FrameSlot curSlot = m_slots[submitted & 7];
                const int64_t tSubCur  = (curSlot.seq == submitted && curSlot.tSubmitQpc > 0) ? curSlot.tSubmitQpc : tEnter.QuadPart;
                // Live hardware start time of Frame `submitted` currently running on GPU:
                int64_t tGpuStart = tSubCur;
                if (doneSeq == submitted - 1ULL && doneQpc > tGpuStart) {
                    tGpuStart = doneQpc;
                } else if (didFenceClampWait && tEnter.QuadPart > tGpuStart) {
                    tGpuStart = tEnter.QuadPart;
                }

                // Never schedule wakeup past `tGpuStart + gpuExecMs - targetBacklog` (live GPU finish ceiling!)
                const double safeCeilingMs = std::max(0.0, gpuPeriodMs - m_targetBacklogMs);
                const double effOffsetMs   = std::min(m_gpuOffsetMs, safeCeilingMs);
                const int64_t gpuTargetQpc = tGpuStart + (int64_t)(effOffsetMs * qpcMs);
                if (gpuTargetQpc > targetQpc) {
                    targetQpc = gpuTargetQpc;
                }
            }
        }

        // 4. Honor game's Anti-Lag 2 maxFPS cap if explicitly requested (maxFPS > 0)
        bool capDominated = false;
        const uint32_t capFps = gameAl2MaxFps.load(std::memory_order_relaxed);
        if (capFps >= 15u && capFps <= 1000u && m_prevWakeQpc > 0) {
            const double capPeriodMs = 1000.0 / (double)capFps;
            const int64_t capTargetQpc = m_prevWakeQpc + (int64_t)(capPeriodMs * qpcMs);
            const int64_t capMaxQpc = tEnter.QuadPart + (int64_t)(100.0 * qpcMs);
            if (capTargetQpc > targetQpc && capTargetQpc <= capMaxQpc) {
                targetQpc = capTargetQpc;
                capDominated = true;
            }
        }

        const double sleepNeededMs = (double)(targetQpc - tEnter.QuadPart) / qpcMs;
        if (sleepNeededMs >= 0.15) {
            const uint64_t earlyWakeSeq = (!capDominated && submitted > 0 && inFlight >= 1) ? submitted : 0ULL;
            hybridSleepUntil(targetQpc, earlyWakeSeq);
        }

        LARGE_INTEGER tExit{};
        QueryPerformanceCounter(&tExit);
        const double totalWaitMs = (double)(tExit.QuadPart - tStartAll) / qpcMs;
        liveSleepMs.store((float)totalWaitMs, std::memory_order_relaxed);
        m_prevWakeQpc = (capDominated && std::fabs((double)(tExit.QuadPart - targetQpc) / qpcMs) <= 1.5)
            ? targetQpc : tExit.QuadPart;
        m_lastInputEndQpc.store(tExit.QuadPart, std::memory_order_release);
    }

    // 100% Passive Observer Hook on IAmdExtAntiLagApi::UpdateAntiLagState (vtable[3]):
    // NEVER sends eMode=2, NEVER swallows ticks, NEVER alters arguments — strictly observes whether
    // the game has Anti-Lag 2 active so QueueCut stays completely out of the way (zero conflict)!
    static HRESULT STDMETHODCALLTYPE hookUpdateAntiLagState(void* pThis, void* pData) {
        NoExcuseQC* self = s_activeInstance.load(std::memory_order_acquire);
        if (!self || !self->m_origUpdateFn) {
            return S_OK;
        }

        // Case 1: Per-frame input-polling tick (pData == nullptr)
        if (pData == nullptr) {
            self->m_lastAl2SeenTick.store(GetTickCount64(), std::memory_order_release);
            self->m_al2IdleFrames.store(0u, std::memory_order_relaxed);
            if (!self->m_sawExplicitAl2V1.load(std::memory_order_acquire) &&
                !self->m_hookAl2Enabled.load(std::memory_order_acquire))
            {
                self->m_hookAl2Enabled.store(true, std::memory_order_release);
                self->syncAl2StateAndContext();
            }
            LARGE_INTEGER t0{}, t1{};
            QueryPerformanceCounter(&t0);
            HRESULT hr = self->m_origUpdateFn(pThis, nullptr);
            QueryPerformanceCounter(&t1);
            const double qpcMs = (self->m_qpcFreq.QuadPart > 0) ? ((double)self->m_qpcFreq.QuadPart / 1000.0) : 10000.0;
            const double slpMs = std::max(0.0, (double)(t1.QuadPart - t0.QuadPart) / qpcMs);
            self->m_al2NullSleepMs.store((float)slpMs, std::memory_order_release);
            self->m_al2NullTickQpc.store(t1.QuadPart, std::memory_order_release);
            return hr;
        }

        // Case 2: Inspect versioned packet header (uiSize, uiVersion)
        const uint32_t uiSize = *(const uint32_t*)pData;
        const uint32_t uiVer  = *((const uint32_t*)pData + 1);

        if (uiVer == 1u && uiSize >= sizeof(Al2ApiDataV1)) {
            const auto* v1 = reinterpret_cast<const Al2ApiDataV1*>(pData);
            const bool en = (v1->eMode == 1u);
            self->m_sawExplicitAl2V1.store(true, std::memory_order_release);
            self->gameAl2MaxFps.store(v1->maxFPS, std::memory_order_release);
            {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                self->m_al2LastMarkQpc.store(now.QuadPart, std::memory_order_release);
                self->m_al2PauseResetReq.store(true, std::memory_order_release);
            }
            if (en) {
                self->m_lastAl2SeenTick.store(GetTickCount64(), std::memory_order_release);
                self->m_al2IdleFrames.store(0u, std::memory_order_relaxed);
            } else {
                // Explicit eMode=2 from the game means the user turned Anti-Lag 2 OFF in-game!
                self->m_al2PrivDataActive.store(false, std::memory_order_release);
                self->m_al2IdleFrames.store(0u, std::memory_order_relaxed);
            }
            const bool prevHook = self->m_hookAl2Enabled.exchange(en, std::memory_order_acq_rel);
            if (prevHook != en || self->gameAl2Enabled.load(std::memory_order_acquire) != en) {
                self->syncAl2StateAndContext();
            }
            return self->m_origUpdateFn(pThis, pData);
        }

        if (uiVer == 2u && uiSize >= sizeof(Al2ApiDataV2)) {
            const auto* v2 = reinterpret_cast<const Al2ApiDataV2*>(pData);
            if ((v2->flags & kFlagEndOfFrame) != 0u) {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                self->m_lastRenderEndQpc.store(now.QuadPart, std::memory_order_release);
                self->m_al2MarkExt.store(pThis, std::memory_order_release);
                self->m_al2LastMarkQpc.store(now.QuadPart, std::memory_order_release);
                self->m_al2SawMark.store(true, std::memory_order_release);
                self->m_al2PauseResetReq.store(true, std::memory_order_release);
                self->m_lastAl2SeenTick.store(GetTickCount64(), std::memory_order_release);
                self->m_al2IdleFrames.store(0u, std::memory_order_relaxed);
                self->renderEndCount.fetch_add(1, std::memory_order_relaxed);
            }
            if ((v2->flags & kFlagInputIdx) != 0u) {
                self->v2InputTickCount.fetch_add(1, std::memory_order_relaxed);
                self->m_lastAl2SeenTick.store(GetTickCount64(), std::memory_order_release);
                self->m_al2IdleFrames.store(0u, std::memory_order_relaxed);
                if (!self->m_sawExplicitAl2V1.load(std::memory_order_acquire) &&
                    !self->m_hookAl2Enabled.load(std::memory_order_acquire))
                {
                    self->m_hookAl2Enabled.store(true, std::memory_order_release);
                    self->syncAl2StateAndContext();
                }
            }
            return self->m_origUpdateFn(pThis, pData);
        }

        return self->m_origUpdateFn(pThis, pData);
    }
};

} // namespace mfg
