// Copyright (c) 2026 versodv. All Rights Reserved.
// Licensed under the Source-Available (All Rights Reserved) license in LICENSE.
#pragma once
// ============================================================================
// NoExcuse-QC (QueueCut) â€” MFG-Aware Zero-Jitter PLL Low-Latency Engine (DX12)
// ============================================================================
// Replaces AMD Radeon Anti-Lag 2's stock 2X-only Delag loop when Anti-Lag 2 is
// enabled in-game, intercepting IAmdExtAntiLagApi::UpdateAntiLagState (vtable[3])
// right before game input polling.
//
// Architecture Highlights:
//   1. Game-Queue Fence Isolation: Signals a lightweight ID3D12Fence on the
//      game's own Graphics Queue (scGameQueue / directGameQueue) â€” NEVER touches
//      AMD's dedicated Presenter Queue (zero interference with 3X-6X G0..G4 bursts!).
//   2. GPU-Cadence Phase-Locked Metronome (PLL): Does NOT guess cross-thread
//      T_cpu (Main Thread vs Render Thread), which causes false sleeps and base
//      FPS drops. Instead, QueueCut tracks the real base frame period and only
//      paces Main Thread when inFlight >= 2 (queue buildup), smoothly draining
//      excess frames with strict slew-rate limiting so MFG Presenter jitter stays
//      at ~0.2-0.3 ms with zero VRR tearing!
//   3. Zero Base FPS Loss & GPU% Protection: Whenever inFlight == 0 or GPU% drops
//      below 95.5% (or VRR Cap is actively pacing), QueueCut yields immediately
//      and keeps GPU utilization at 96-99%.
//
// Modes:
//   - QC_MODE_OFF          (0): Disabled (native AMD Anti-Lag 2 passthrough)
//   - QC_MODE_AUTO         (1): Default â€” starts Conservative, gently tightens
//                               when GPU is steadily saturated, yields on dips
//   - QC_MODE_CONSERVATIVE (2): Max GPU% (97-99%) & zero base FPS loss priority
//   - QC_MODE_AGGRESSIVE   (3): Lowest input latency (faster queue drain + tight cap)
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

namespace mfg {

static constexpr int QC_MODE_OFF          = 0;
static constexpr int QC_MODE_AUTO         = 1;
static constexpr int QC_MODE_CONSERVATIVE = 2;
static constexpr int QC_MODE_AGGRESSIVE   = 3;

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
    static constexpr uint32_t kFlagEndOfFrame     = 0x20u;

    struct FrameSlot {
        uint64_t seq         = 0;
        int64_t  tInputQpc   = 0;
        int64_t  tSubmitQpc  = 0;
        bool     completed   = false;
    };

    // Public live telemetry (read lock-free by overlay / OptiScaler / telemetry)
    std::atomic<int>      mode{QC_MODE_AUTO};          // 0=Off, 1=Auto, 2=Conservative, 3=Aggressive
    std::atomic<bool>     hookInstalled{false};
    std::atomic<bool>     gameAl2Enabled{false};
    std::atomic<uint32_t> gameAl2MaxFps{0};
    std::atomic<bool>     amdDelagBypassed{false};
    std::atomic<bool>     liveActive{false};           // true when QueueCut is actively managing Anti-Lag 2
    std::atomic<int>      autoEffectiveProfile{QC_MODE_CONSERVATIVE}; // 2=Conservative, 3=Aggressive-lean
    std::atomic<float>    liveSleepMs{0.0f};
    std::atomic<float>    liveCpuWorkMs{0.0f};
    std::atomic<float>    liveFrameMs{0.0f};
    std::atomic<float>    liveRenderLatencyMs{0.0f};
    std::atomic<float>    liveSafetyMarginMs{2.0f};
    std::atomic<int>      liveInFlight{0};
    std::atomic<uint64_t> inputTickCount{0};
    std::atomic<uint64_t> renderEndCount{0};
    std::atomic<uint64_t> submitCount{0};
    std::atomic<uint64_t> starveCount{0};
    std::atomic<uint64_t> queueCapWaitCount{0};

    NoExcuseQC() {
        QueryPerformanceFrequency(&m_qpcFreq);
        if (m_qpcFreq.QuadPart <= 0) m_qpcFreq.QuadPart = 10000000LL;
    }

    ~NoExcuseQC() {
        shutdown();
    }

    void init(LogFn logFn, int initialMode) {
        m_log = logFn;
        mode.store(clampQueueCutMode(initialMode), std::memory_order_release);
        QueryPerformanceFrequency(&m_qpcFreq);
        if (m_qpcFreq.QuadPart <= 0) m_qpcFreq.QuadPart = 10000000LL;
        resetTimingState();
    }

    void setMode(int newMode) {
        const int m = clampQueueCutMode(newMode);
        const int prev = mode.exchange(m, std::memory_order_acq_rel);
        if (prev == m) return;

        m_nextWakeQpc = 0;
        m_autoTightenScore = 0;
        if (m == QC_MODE_CONSERVATIVE) {
            m_safetyMarginMs = 2.4;
            autoEffectiveProfile.store(QC_MODE_CONSERVATIVE, std::memory_order_relaxed);
        } else if (m == QC_MODE_AGGRESSIVE) {
            m_safetyMarginMs = 0.75;
            autoEffectiveProfile.store(QC_MODE_AGGRESSIVE, std::memory_order_relaxed);
        } else if (m == QC_MODE_AUTO) {
            m_safetyMarginMs = 2.0;
            autoEffectiveProfile.store(QC_MODE_CONSERVATIVE, std::memory_order_relaxed);
        }
        liveSafetyMarginMs.store((float)m_safetyMarginMs, std::memory_order_relaxed);

        // Toggle AMD Delag bypass live if already hooked
        if (hookInstalled.load(std::memory_order_acquire)) {
            const bool wantBypass = (m != QC_MODE_OFF) && gameAl2Enabled.load(std::memory_order_acquire);
            applyAmdDelagBypassState(wantBypass);
            liveActive.store(wantBypass, std::memory_order_release);
        }
        if (m_log) {
            m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): Mode -> %s (al2Enabled=%d, bypass=%d)\n",
                  queueCutModeName(m),
                  gameAl2Enabled.load(std::memory_order_relaxed) ? 1 : 0,
                  amdDelagBypassed.load(std::memory_order_relaxed) ? 1 : 0);
        }
    }

    // Check whether a given vtable[3] pointer is our own hook (so isNativeAmdAntiLag2Ext stays true!)
    bool isOurHookFn(void* fnPtr) const {
        return fnPtr != nullptr && fnPtr == reinterpret_cast<void*>(&NoExcuseQC::hookUpdateAntiLagState);
    }

    // Attach vtable[3] hook onto IAmdExtAntiLagApi (discovered via SwapChain PrivateData or direct query).
    // Safe to call repeatedly; hooks only once per distinct vtable.
    bool attachExt(void* pExt, bool assumeGameAl2Enabled) {
        if (!pExt) return false;
        void** vt = *(void***)pExt;
        if (!vt || !vt[3]) return false;

        std::lock_guard<std::mutex> lk(m_hookMtx);
        if (vt[3] == reinterpret_cast<void*>(&NoExcuseQC::hookUpdateAntiLagState)) {
            m_ext = pExt;
            if (assumeGameAl2Enabled && !gameAl2Enabled.load(std::memory_order_relaxed)) {
                gameAl2Enabled.store(true, std::memory_order_release);
                const bool wantBypass = (mode.load(std::memory_order_acquire) != QC_MODE_OFF);
                applyAmdDelagBypassStateLocked(wantBypass);
                liveActive.store(wantBypass, std::memory_order_release);
            }
            return true;
        }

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
        m_hookedVt = vt;
        m_origUpdateFn = origFn;
        s_activeInstance.store(this, std::memory_order_release);
        hookInstalled.store(true, std::memory_order_release);

        if (assumeGameAl2Enabled) {
            gameAl2Enabled.store(true, std::memory_order_release);
        }

        const int curMode = mode.load(std::memory_order_acquire);
        const bool wantBypass = (curMode != QC_MODE_OFF) && gameAl2Enabled.load(std::memory_order_acquire);
        if (wantBypass) {
            applyAmdDelagBypassStateLocked(true);
            liveActive.store(true, std::memory_order_release);
        }

        if (m_log) {
            m_log("[RDNA-MLFG] NoExcuse-QC (QueueCut): Hooked IAmdExtAntiLagApi::UpdateAntiLagState (ext=%p vt=%p orig=%p mode=%s al2=%d bypass=%d)\n",
                  pExt, vt, (void*)origFn, queueCutModeName(curMode),
                  gameAl2Enabled.load(std::memory_order_relaxed) ? 1 : 0,
                  amdDelagBypassed.load(std::memory_order_relaxed) ? 1 : 0);
        }
        return true;
    }

    // Called when SwapChain is destroyed / re-created (keeps mode, releases GPU fence cleanly)
    void releaseGpuResources() {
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
        resetTimingState();
    }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lk(m_hookMtx);
            if (m_hookedVt && m_origUpdateFn) {
                if (amdDelagBypassed.load(std::memory_order_acquire) && m_ext) {
                    applyAmdDelagBypassStateLocked(false);
                }
                restoreVtableLocked();
            }
            hookInstalled.store(false, std::memory_order_release);
            liveActive.store(false, std::memory_order_release);
            m_ext = nullptr;
            if (s_activeInstance.load(std::memory_order_relaxed) == this) {
                s_activeInstance.store(nullptr, std::memory_order_release);
            }
        }
        releaseGpuResources();
    }

    // Called from mfg_swapchain.h on every REAL base frame submission (using the game's own Graphics Queue!)
    void onRealFrameSubmitted(
        ID3D12CommandQueue* gameQueue,
        float gpuUtilPct,
        bool gpuProbeTrustworthy,
        float vrrWaitMs,
        bool fgActive,
        int mult,
        bool allowAsync = false)
    {
        m_lastGpuUtilPct.store(gpuUtilPct, std::memory_order_relaxed);
        m_lastGpuProbeTrust.store(gpuProbeTrustworthy, std::memory_order_relaxed);
        m_lastVrrWaitMs.store(vrrWaitMs, std::memory_order_relaxed);
        m_lastFgActive.store(fgActive, std::memory_order_relaxed);
        m_lastMult.store(mult, std::memory_order_relaxed);
        m_lastAllowAsync.store(allowAsync, std::memory_order_relaxed);

        if (!gameQueue) return;
        if (!liveActive.load(std::memory_order_acquire)) return;

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const double qpcMs = (double)m_qpcFreq.QuadPart / 1000.0;

        // Measure smooth base frame period (submit-to-submit) with tight outlier clamp
        if (m_prevSubmitQpc > 0) {
            const double dtMs = (double)(now.QuadPart - m_prevSubmitQpc) / qpcMs;
            if (dtMs >= 2.0 && dtMs <= 125.0) {
                if (m_emaFrameMs <= 0.01) m_emaFrameMs = dtMs;
                else {
                    const double clampedDt = std::clamp(dtMs, m_emaFrameMs * 0.78, m_emaFrameMs * 1.25);
                    m_emaFrameMs = m_emaFrameMs * 0.90 + clampedDt * 0.10;
                }
                liveFrameMs.store((float)m_emaFrameMs, std::memory_order_relaxed);
            }
        }
        m_prevSubmitQpc = now.QuadPart;

        if (!ensureFence(gameQueue)) return;

        // Read completed GPU fence BEFORE signaling this frame -> true queue depth & bubble check
        const uint64_t prevSubmitted = m_submittedSeq.load(std::memory_order_relaxed);
        const uint64_t completedNow  = m_fence->GetCompletedValue();
        updateCompletedTelemetry(completedNow, now.QuadPart, qpcMs);

        if (prevSubmitted > 0) {
            const int64_t inFlightBeforeSubmit = (int64_t)prevSubmitted - (int64_t)completedNow;
            if (inFlightBeforeSubmit <= 0) {
                m_starveStreak.fetch_add(1, std::memory_order_relaxed);
                starveCount.fetch_add(1, std::memory_order_relaxed);
            } else {
                m_starveStreak.store(0, std::memory_order_relaxed);
            }
        }

        const int64_t tIn = m_lastInputEndQpc.load(std::memory_order_acquire);
        const uint64_t nextSeq = prevSubmitted + 1;
        if (SUCCEEDED(gameQueue->Signal(m_fence, nextSeq))) {
            FrameSlot& slot = m_slots[nextSeq & 7];
            slot.seq = nextSeq;
            slot.tInputQpc = (tIn > 0) ? tIn : now.QuadPart;
            slot.tSubmitQpc = now.QuadPart;
            slot.completed = false;
            m_submittedSeq.store(nextSeq, std::memory_order_release);
            submitCount.fetch_add(1, std::memory_order_relaxed);
            const int inFl = (int)std::max<int64_t>(0, (int64_t)nextSeq - (int64_t)completedNow);
            liveInFlight.store(inFl, std::memory_order_relaxed);
        }
    }

    // Convenience: call original UpdateAntiLagState bypassing our hook (for native fallback keepalive)
    HRESULT callOriginal(void* pExt, void* pData) const {
        PfnUpdateAntiLagState fn = m_origUpdateFn;
        if (!fn || !pExt) return E_POINTER;
        return fn(pExt, pData);
    }

private:
    static inline std::atomic<NoExcuseQC*> s_activeInstance{nullptr};

    LogFn                 m_log = nullptr;
    LARGE_INTEGER         m_qpcFreq{};
    std::mutex            m_hookMtx;
    void*                 m_ext = nullptr;
    void**                m_hookedVt = nullptr;
    PfnUpdateAntiLagState m_origUpdateFn = nullptr;

    std::mutex            m_fenceMtx;
    ID3D12Device*         m_fenceDev = nullptr;
    ID3D12Fence*          m_fence = nullptr;
    HANDLE                m_fenceEvt = nullptr;

    FrameSlot             m_slots[8]{};
    std::atomic<uint64_t> m_submittedSeq{0};
    std::atomic<uint64_t> m_lastCompletedSeq{0};
    std::atomic<int64_t>  m_lastInputEndQpc{0};
    std::atomic<int64_t>  m_lastRenderEndQpc{0};
    std::atomic<int>      m_starveStreak{0};

    std::atomic<float>    m_lastGpuUtilPct{0.0f};
    std::atomic<bool>     m_lastGpuProbeTrust{false};
    std::atomic<float>    m_lastVrrWaitMs{0.0f};
    std::atomic<bool>     m_lastFgActive{false};
    std::atomic<int>      m_lastMult{2};
    std::atomic<bool>     m_lastAllowAsync{false};

    int64_t               m_prevSubmitQpc = 0;
    int64_t               m_prevInputTickQpc = 0;
    int64_t               m_nextWakeQpc = 0;
    double                m_emaFrameMs = 0.0;
    double                m_emaRenderLatMs = 0.0;
    double                m_safetyMarginMs = 2.0;
    double                m_smoothSleepMs = 0.0;
    int                   m_queueExcessStreak = 0;
    int                   m_autoTightenScore = 0;

    void resetTimingState() {
        m_submittedSeq.store(0, std::memory_order_relaxed);
        m_lastCompletedSeq.store(0, std::memory_order_relaxed);
        m_lastInputEndQpc.store(0, std::memory_order_relaxed);
        m_lastRenderEndQpc.store(0, std::memory_order_relaxed);
        m_starveStreak.store(0, std::memory_order_relaxed);
        m_prevSubmitQpc = 0;
        m_prevInputTickQpc = 0;
        m_nextWakeQpc = 0;
        m_emaFrameMs = 0.0;
        m_emaRenderLatMs = 0.0;
        m_smoothSleepMs = 0.0;
        m_queueExcessStreak = 0;
        m_autoTightenScore = 0;
        const int curMode = mode.load(std::memory_order_relaxed);
        m_safetyMarginMs = (curMode == QC_MODE_AGGRESSIVE) ? 0.75 : ((curMode == QC_MODE_CONSERVATIVE) ? 2.4 : 2.0);
        liveSafetyMarginMs.store((float)m_safetyMarginMs, std::memory_order_relaxed);
        liveSleepMs.store(0.0f, std::memory_order_relaxed);
        liveCpuWorkMs.store(0.0f, std::memory_order_relaxed);
        liveFrameMs.store(0.0f, std::memory_order_relaxed);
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

    void applyAmdDelagBypassState(bool bypass) {
        std::lock_guard<std::mutex> lk(m_hookMtx);
        applyAmdDelagBypassStateLocked(bypass);
    }

    void applyAmdDelagBypassStateLocked(bool bypass) {
        if (!m_ext || !m_origUpdateFn) return;
        const bool currentlyBypassed = amdDelagBypassed.load(std::memory_order_acquire);
        if (bypass == currentlyBypassed) return;

        Al2ApiDataV1 v1{};
        v1.uiSize = sizeof(Al2ApiDataV1);
        v1.uiVersion = 1;
        if (bypass) {
            v1.eMode = 2u; // Disable AMD amdxc64.dll internal Delag!
            v1.maxFPS = 0u;
        } else {
            v1.eMode = gameAl2Enabled.load(std::memory_order_acquire) ? 1u : 2u;
            v1.maxFPS = gameAl2MaxFps.load(std::memory_order_acquire);
        }
        m_origUpdateFn(m_ext, &v1);
        amdDelagBypassed.store(bypass, std::memory_order_release);
    }

    bool ensureFence(ID3D12CommandQueue* queue) {
        if (!queue) return false;
        ID3D12Device* dev = nullptr;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return false;
        if (m_fence && m_fenceDev == dev) {
            dev->Release();
            return true;
        }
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
        if (!m_fenceEvt) {
            m_fenceEvt = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        }
        if (SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))) && m_fence) {
            m_fenceDev = dev;
            m_submittedSeq.store(0, std::memory_order_relaxed);
            m_lastCompletedSeq.store(0, std::memory_order_relaxed);
            for (auto& s : m_slots) s = FrameSlot{};
        }
        dev->Release();
        return m_fence != nullptr;
    }

    void updateCompletedTelemetry(uint64_t completedSeq, int64_t nowQpc, double qpcMs) {
        const uint64_t prevComp = m_lastCompletedSeq.load(std::memory_order_relaxed);
        if (completedSeq <= prevComp) return;
        m_lastCompletedSeq.store(completedSeq, std::memory_order_relaxed);

        const FrameSlot& s = m_slots[completedSeq & 7];
        if (s.seq == completedSeq && s.tInputQpc > 0 && nowQpc > s.tInputQpc) {
            const double latMs = (double)(nowQpc - s.tInputQpc) / qpcMs;
            if (latMs >= 1.0 && latMs <= 200.0) {
                if (m_emaRenderLatMs <= 0.01) m_emaRenderLatMs = latMs;
                else m_emaRenderLatMs = m_emaRenderLatMs * 0.85 + latMs * 0.15;
                liveRenderLatencyMs.store((float)m_emaRenderLatMs, std::memory_order_relaxed);
            }
        }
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

    void hybridSleepUntil(int64_t targetQpc) const {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= targetQpc) return;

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
                    WaitForSingleObject(hTimer, 30);
                }
            }
        }
        for (;;) {
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= targetQpc) break;
            YieldProcessor();
        }
    }

    // Core per-frame GPU-Cadence Phase-Locked Loop (PLL) QueueCut pacing
    // Never guesses cross-thread T_cpu: tracks true gameQueue inFlight depth + base period directly!
    void onGameInputTick() {
        inputTickCount.fetch_add(1, std::memory_order_relaxed);

        LARGE_INTEGER tEnter{};
        QueryPerformanceCounter(&tEnter);
        const double qpcMs = (double)m_qpcFreq.QuadPart / 1000.0;

        const int curMode = mode.load(std::memory_order_acquire);
        const uint64_t submitted = m_submittedSeq.load(std::memory_order_acquire);
        uint64_t completed = m_fence ? m_fence->GetCompletedValue() : submitted;
        if (m_fence) {
            updateCompletedTelemetry(completed, tEnter.QuadPart, qpcMs);
        }

        int64_t inFlight = (int64_t)submitted - (int64_t)completed;
        if (inFlight < 0) inFlight = 0;

        // 1. Emergency render-queue depth cap via gameQueue GPU fence
        //    Only triggers if queue runs away (>=3 in Auto/Conservative, >=2 in Aggressive syncHighMult).
        const bool fgActiveNow = m_lastFgActive.load(std::memory_order_relaxed);
        const bool syncHighMult = fgActiveNow &&
                                  !m_lastAllowAsync.load(std::memory_order_relaxed) &&
                                  (m_lastMult.load(std::memory_order_relaxed) >= 4);
        const int64_t maxQueueDepth = (curMode == QC_MODE_AGGRESSIVE)
            ? ((fgActiveNow && syncHighMult) ? 2 : 1)
            : 3;
        double fenceWaitMs = 0.0;
        if (m_fence && m_fenceEvt && submitted > (uint64_t)maxQueueDepth && inFlight > maxQueueDepth) {
            const uint64_t waitSeq = submitted - (uint64_t)maxQueueDepth;
            if (m_fence->GetCompletedValue() < waitSeq) {
                queueCapWaitCount.fetch_add(1, std::memory_order_relaxed);
                const int64_t tWaitStart = tEnter.QuadPart;
                ResetEvent(m_fenceEvt);
                if (SUCCEEDED(m_fence->SetEventOnCompletion(waitSeq, m_fenceEvt))) {
                    WaitForSingleObject(m_fenceEvt, 25);
                }
                completed = m_fence->GetCompletedValue();
                QueryPerformanceCounter(&tEnter);
                fenceWaitMs = (double)(tEnter.QuadPart - tWaitStart) / qpcMs;
                updateCompletedTelemetry(completed, tEnter.QuadPart, qpcMs);
                inFlight = std::max<int64_t>(0, (int64_t)submitted - (int64_t)completed);
            }
        }

        liveInFlight.store((int)inFlight, std::memory_order_relaxed);

        // 2. GPU-Cadence Phase-Locked Loop (PLL)
        //    - If VRR Cap is active, or GPU has headroom (inFlight == 0 or GPU% < 95.5%),
        //      NEVER slow down Main Thread -> guarantees ZERO base FPS loss and 96-99% GPU%!
        //    - Only when inFlight >= 2 (real render queue buildup ahead of GPU) does the PLL
        //      smoothly lock Main Thread to GPU cadence and drain the excess queued frame!
        const int starveSt = m_starveStreak.load(std::memory_order_relaxed);
        const float gpuPct = m_lastGpuUtilPct.load(std::memory_order_relaxed);
        const bool gpuTrust = m_lastGpuProbeTrust.load(std::memory_order_relaxed) && (gpuPct > 1.0f);
        const float vrrWaitMs = m_lastVrrWaitMs.load(std::memory_order_relaxed);
        const bool vrrPacingActive = (vrrWaitMs >= 0.5f);
        const bool gpuHeadroom = (starveSt > 0) || (inFlight == 0) || (gpuTrust && gpuPct < 95.5f);

        // Track Auto mode effective posture for HUD badge
        if (curMode == QC_MODE_AUTO) {
            if (gpuHeadroom || vrrPacingActive) {
                m_autoTightenScore = 0;
            } else if (inFlight >= 2 && (!gpuTrust || gpuPct >= 97.0f)) {
                if (m_autoTightenScore < 60) m_autoTightenScore++;
            } else if (inFlight == 1 && gpuTrust && gpuPct < 96.5f) {
                m_autoTightenScore = std::max(0, m_autoTightenScore - 3);
            }
            autoEffectiveProfile.store((m_autoTightenScore >= 30) ? QC_MODE_AGGRESSIVE : QC_MODE_CONSERVATIVE,
                                       std::memory_order_relaxed);
        }

        double desiredWaitMs = 0.0;
        const double maxStepUp   = (curMode == QC_MODE_AGGRESSIVE) ? 0.25 : 0.14;
        const double maxStepDown = (curMode == QC_MODE_AGGRESSIVE) ? 0.40 : 0.30;

        if (vrrPacingActive || m_emaFrameMs < 3.0) {
            // VRR Cap owns pacing cleanly -> decay smoothly to 0ms and resync metronome
            m_queueExcessStreak = 0;
            m_nextWakeQpc = tEnter.QuadPart;
            desiredWaitMs = 0.0;
        } else if (gpuHeadroom) {
            // GPU is NOT saturated -> never cap Base FPS! Pull metronome to now and ramp sleep down.
            m_queueExcessStreak = 0;
            m_nextWakeQpc = tEnter.QuadPart;
            desiredWaitMs = 0.0;
            m_safetyMarginMs = std::min(4.0, m_safetyMarginMs + 0.15);
        } else {
            // GPU is saturated (inFlight >= 1 and GPU% >= 95.5% or unknown).
            // Advance metronome smoothly locked to m_emaFrameMs:
            //   - inFlight >= 2: gently drain excess frame (>1.00x period)
            //   - inFlight == 1: hold steady just under 1.00x period so GPU stays 98-99% fed!
            if (inFlight >= 2) {
                if (m_queueExcessStreak < 30) m_queueExcessStreak++;
            } else {
                m_queueExcessStreak = 0;
            }

            double periodScale = 0.994; // hold steady at inFlight == 1 with zero starvation
            if (curMode == QC_MODE_CONSERVATIVE) {
                periodScale = (m_queueExcessStreak >= 3) ? 1.005 : 0.992;
                m_safetyMarginMs = std::max(2.0, m_safetyMarginMs - 0.02);
            } else if (curMode == QC_MODE_AGGRESSIVE) {
                periodScale = (inFlight >= 2) ? 1.015 : 0.999;
                m_safetyMarginMs = std::max(0.60, m_safetyMarginMs - 0.03);
            } else {
                // QC_MODE_AUTO
                const bool tightened = (m_autoTightenScore >= 30);
                periodScale = (m_queueExcessStreak >= 2) ? (tightened ? 1.010 : 1.007) : (tightened ? 0.997 : 0.994);
                m_safetyMarginMs = std::max(tightened ? 1.2 : 1.8, m_safetyMarginMs - 0.02);
            }

            const int64_t stepTicks = (int64_t)(m_emaFrameMs * periodScale * qpcMs);
            if (m_nextWakeQpc <= 0 || (tEnter.QuadPart - m_nextWakeQpc) > (int64_t)(m_emaFrameMs * 1.5 * qpcMs)) {
                m_nextWakeQpc = tEnter.QuadPart;
            } else {
                m_nextWakeQpc += stepTicks;
            }

            const double rawPllWaitMs = (double)(m_nextWakeQpc - tEnter.QuadPart) / qpcMs;
            const double maxCapMs = std::min(m_emaFrameMs * 0.45, 8.0);
            if (rawPllWaitMs > 0.0) {
                desiredWaitMs = std::min(rawPllWaitMs, maxCapMs);
            } else {
                // Main thread arrived on or after GPU cadence -> zero sleep needed, keep lock tight!
                m_nextWakeQpc = tEnter.QuadPart;
                desiredWaitMs = 0.0;
            }
        }
        liveSafetyMarginMs.store((float)m_safetyMarginMs, std::memory_order_relaxed);

        // Slew-rate limit sleep delta so base frame period handed to MFG Presenter stays ultra-flat!
        const double diff = desiredWaitMs - m_smoothSleepMs;
        if (diff > maxStepUp) m_smoothSleepMs += maxStepUp;
        else if (diff < -maxStepDown) m_smoothSleepMs -= maxStepDown;
        else m_smoothSleepMs = m_smoothSleepMs * 0.85 + desiredWaitMs * 0.15;
        if (m_smoothSleepMs < 0.05) m_smoothSleepMs = 0.0;

        double targetSleepMs = std::max(0.0, m_smoothSleepMs - fenceWaitMs);

        // 3. Honor game's Anti-Lag 2 maxFPS cap if explicitly requested (maxFPS > 0)
        const uint32_t capFps = gameAl2MaxFps.load(std::memory_order_relaxed);
        if (capFps >= 15u && capFps <= 1000u && m_prevInputTickQpc > 0) {
            const double capPeriodMs = 1000.0 / (double)capFps;
            const double elapsedMs = (double)(tEnter.QuadPart - m_prevInputTickQpc) / qpcMs;
            const double capWaitMs = capPeriodMs - elapsedMs;
            if (capWaitMs > targetSleepMs && capWaitMs <= 100.0) {
                targetSleepMs = capWaitMs;
            }
        }

        if (targetSleepMs >= 0.15) {
            const int64_t targetQpc = tEnter.QuadPart + (int64_t)(targetSleepMs * qpcMs);
            hybridSleepUntil(targetQpc);
        }

        LARGE_INTEGER tExit{};
        QueryPerformanceCounter(&tExit);
        const double actualSleepMs = (double)(tExit.QuadPart - tEnter.QuadPart) / qpcMs;
        liveSleepMs.store((float)actualSleepMs, std::memory_order_relaxed);
        m_prevInputTickQpc = tExit.QuadPart;
        m_lastInputEndQpc.store(tExit.QuadPart, std::memory_order_release);
    }

    static HRESULT STDMETHODCALLTYPE hookUpdateAntiLagState(void* pThis, void* pData) {
        NoExcuseQC* self = s_activeInstance.load(std::memory_order_acquire);
        if (!self || !self->m_origUpdateFn) {
            return S_OK;
        }

        const int curMode = self->mode.load(std::memory_order_acquire);

        // Case 1: Per-frame input-polling tick (pData == nullptr)
        if (pData == nullptr) {
            if (curMode != QC_MODE_OFF && self->gameAl2Enabled.load(std::memory_order_acquire)) {
                if (!self->amdDelagBypassed.load(std::memory_order_acquire)) {
                    self->applyAmdDelagBypassState(true);
                }
                self->liveActive.store(true, std::memory_order_release);
                self->onGameInputTick();
                return S_OK;
            }
            self->liveActive.store(false, std::memory_order_release);
            return self->m_origUpdateFn(pThis, nullptr);
        }

        // Case 2: Inspect versioned packet header (uiSize, uiVersion)
        const uint32_t uiSize = *(const uint32_t*)pData;
        const uint32_t uiVer  = *((const uint32_t*)pData + 1);

        if (uiVer == 1u && uiSize >= sizeof(Al2ApiDataV1)) {
            const auto* v1 = reinterpret_cast<const Al2ApiDataV1*>(pData);
            const bool en = (v1->eMode == 1u);
            self->gameAl2Enabled.store(en, std::memory_order_release);
            self->gameAl2MaxFps.store(v1->maxFPS, std::memory_order_release);

            if (curMode != QC_MODE_OFF && en) {
                if (!self->amdDelagBypassed.load(std::memory_order_acquire)) {
                    self->applyAmdDelagBypassState(true);
                }
                self->liveActive.store(true, std::memory_order_release);
                return S_OK;
            }
            // Game disabled Anti-Lag 2 or QueueCut is OFF -> pass straight through to AMD
            self->amdDelagBypassed.store(false, std::memory_order_release);
            self->liveActive.store(false, std::memory_order_release);
            return self->m_origUpdateFn(pThis, pData);
        }

        if (uiVer == 2u && uiSize >= sizeof(Al2ApiDataV2)) {
            const auto* v2 = reinterpret_cast<const Al2ApiDataV2*>(pData);
            if ((v2->flags & kFlagEndOfFrame) != 0u) {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                self->m_lastRenderEndQpc.store(now.QuadPart, std::memory_order_release);
                self->renderEndCount.fetch_add(1, std::memory_order_relaxed);
            }
            if (self->amdDelagBypassed.load(std::memory_order_acquire)) {
                // AMD Delag is disabled while QueueCut owns the frame loop
                return S_OK;
            }
            return self->m_origUpdateFn(pThis, pData);
        }

        return self->m_origUpdateFn(pThis, pData);
    }
};

} // namespace mfg
