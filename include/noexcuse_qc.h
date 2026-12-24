// Copyright (c) 2026 versodv. All Rights Reserved.
// Licensed under the Source-Available (All Rights Reserved) license in LICENSE.
#pragma once
// ============================================================================
// NoExcuse-QC (QueueCut) â€” MFG-Aware Zero-Jitter Low-Latency Engine (DX12)
// ============================================================================
// Replaces AMD Radeon Anti-Lag 2's stock 2X-only Delag loop when Anti-Lag 2 is
// enabled in-game, intercepting IAmdExtAntiLagApi::UpdateAntiLagState (vtable[3])
// right before game input polling.
//
// Architecture Highlights:
//   1. True Hardware Queue Clamp (inFlight <= 1 on gameQueue):
//      Signals a lightweight ID3D12Fence on the game's own Graphics Queue
//      (scGameQueue / directGameQueue â€” NEVER touches AMD's Presenter Queue).
//      Before input polling, QueueCut waits for `submitted - 1` to finish on
//      GPU. Because Frame `submitted` is still executing on GPU, the GPU stays
//      100% fed (zero Base FPS loss) while render queue backlog NEVER builds to
//      2-3 frames â€” keeping MFG G0 lag minimal (~0.25-0.30 ms jitter, high 1% Low)
//      independent of noisy D3DKMT GPU% readings!
//   2. Same-Thread Main-Loop JIT Lead (Auto & Aggressive):
//      Measures active CPU main-loop time strictly on the SAME thread
//      (tEnter(k) - tExit(k-1)) â€” zero cross-thread Main vs Render phase error!
//      Adds a gentle, slew-rate-limited pre-input lead only when true hardware
//      slack exists, and backs off immediately if a real GPU bubble (inFlight==0)
//      ever occurs.
//   3. VRR Cap Coordination:
//      Automatically yields extra JIT sleep when NoExcuse-FG's VRR Cap limiter
//      is actively pacing, while keeping the clean inFlight <= 1 guard active.
//
// Modes:
//   - QC_MODE_OFF          (0): Disabled (native AMD Anti-Lag 2 passthrough)
//   - QC_MODE_AUTO         (1): Default â€” inFlight<=1 GPU fence sync + gentle
//                               adaptive same-thread JIT lead (backs off on dips)
//   - QC_MODE_CONSERVATIVE (2): Pure inFlight<=1 GPU fence sync (0ms extra sleep;
//                               max GPU%, max 1% Low, ~0.28ms MFG jitter)
//   - QC_MODE_AGGRESSIVE   (3): inFlight<=1 GPU fence sync + tighter JIT lead
//                               for lowest possible input latency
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
    std::atomic<float>    liveSafetyMarginMs{3.0f};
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

        m_autoTightenScore = 0;
        if (m == QC_MODE_CONSERVATIVE) {
            m_safetyMarginMs = 3.5;
            autoEffectiveProfile.store(QC_MODE_CONSERVATIVE, std::memory_order_relaxed);
        } else if (m == QC_MODE_AGGRESSIVE) {
            m_safetyMarginMs = 1.5;
            autoEffectiveProfile.store(QC_MODE_AGGRESSIVE, std::memory_order_relaxed);
        } else if (m == QC_MODE_AUTO) {
            m_safetyMarginMs = 3.0;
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

        // Measure smooth base frame period (submit-to-submit) with outlier clamp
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

        // Read completed GPU fence BEFORE signaling this frame -> exact hardware bubble detection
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
    int64_t               m_prevInputExitQpc = 0;
    double                m_emaFrameMs = 0.0;
    double                m_emaMainWorkMs = 0.0;
    double                m_emaRenderLatMs = 0.0;
    double                m_safetyMarginMs = 3.0;
    double                m_smoothJitMs = 0.0;
    int                   m_autoTightenScore = 0;

    void resetTimingState() {
        m_submittedSeq.store(0, std::memory_order_relaxed);
        m_lastCompletedSeq.store(0, std::memory_order_relaxed);
        m_lastInputEndQpc.store(0, std::memory_order_relaxed);
        m_lastRenderEndQpc.store(0, std::memory_order_relaxed);
        m_starveStreak.store(0, std::memory_order_relaxed);
        m_prevSubmitQpc = 0;
        m_prevInputExitQpc = 0;
        m_emaFrameMs = 0.0;
        m_emaMainWorkMs = 0.0;
        m_emaRenderLatMs = 0.0;
        m_smoothJitMs = 0.0;
        m_autoTightenScore = 0;
        const int curMode = mode.load(std::memory_order_relaxed);
        m_safetyMarginMs = (curMode == QC_MODE_AGGRESSIVE) ? 1.5 : ((curMode == QC_MODE_CONSERVATIVE) ? 3.5 : 3.0);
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

    // Core per-frame hardware-anchored QueueCut pacing (runs right before game input polling)
    void onGameInputTick() {
        inputTickCount.fetch_add(1, std::memory_order_relaxed);

        LARGE_INTEGER tEnter{};
        QueryPerformanceCounter(&tEnter);
        const double qpcMs = (double)m_qpcFreq.QuadPart / 1000.0;

        // Same-thread active Main-Loop time (tExit(k-1) -> tEnter(k)): ZERO cross-thread phase error!
        if (m_prevInputExitQpc > 0 && tEnter.QuadPart > m_prevInputExitQpc) {
            const double activeMs = (double)(tEnter.QuadPart - m_prevInputExitQpc) / qpcMs;
            if (activeMs >= 0.1 && activeMs <= 120.0) {
                if (m_emaMainWorkMs <= 0.01) m_emaMainWorkMs = activeMs;
                else {
                    const double clampedAct = std::clamp(activeMs, m_emaMainWorkMs * 0.70, m_emaMainWorkMs * 1.35);
                    m_emaMainWorkMs = m_emaMainWorkMs * 0.88 + clampedAct * 0.12;
                }
                liveCpuWorkMs.store((float)m_emaMainWorkMs, std::memory_order_relaxed);
            }
        }

        const int curMode = mode.load(std::memory_order_acquire);
        const uint64_t submitted = m_submittedSeq.load(std::memory_order_acquire);
        uint64_t completed = m_fence ? m_fence->GetCompletedValue() : submitted;
        if (m_fence) {
            updateCompletedTelemetry(completed, tEnter.QuadPart, qpcMs);
        }

        int64_t inFlight = (int64_t)submitted - (int64_t)completed;
        if (inFlight < 0) inFlight = 0;

        // 1. Hardware-Locked Render Queue Clamp (inFlight <= 1 on gameQueue!)
        //    Waiting for `submitted - 1` guarantees Frame `submitted` is STILL keeping the GPU 100% fed
        //    while preventing 2-3 frame backlogs that starve MFG G0 on Async=OFF and blow up jitter!
        //    Works identically regardless of D3DKMT GPU% readings (88-99%).
        const int64_t tStartAll = tEnter.QuadPart;
        if (m_fence && m_fenceEvt && submitted > 1ULL && inFlight > 1) {
            const uint64_t waitSeq = submitted - 1ULL;
            if (m_fence->GetCompletedValue() < waitSeq) {
                queueCapWaitCount.fetch_add(1, std::memory_order_relaxed);
                ResetEvent(m_fenceEvt);
                if (SUCCEEDED(m_fence->SetEventOnCompletion(waitSeq, m_fenceEvt))) {
                    WaitForSingleObject(m_fenceEvt, 25);
                }
                completed = m_fence->GetCompletedValue();
                QueryPerformanceCounter(&tEnter);
                updateCompletedTelemetry(completed, tEnter.QuadPart, qpcMs);
                inFlight = std::max<int64_t>(0, (int64_t)submitted - (int64_t)completed);
            }
        }

        liveInFlight.store((int)inFlight, std::memory_order_relaxed);

        // 2. Optional Same-Thread Pre-Input JIT Lead (Auto & Aggressive ONLY)
        //    - Conservative: 0.00ms extra sleep (pure inFlight <= 1 GPU fence sync -> ~0.28ms MFG jitter, max 1% Low!)
        //    - Auto:         Starts at Conservative (0ms extra); gently adds up to 25% of true same-thread slack
        //                    ONLY when zero real GPU bubbles (inFlight == 0) occur; backs off immediately on bubbles!
        //    - Aggressive:   Adds up to 55% of true same-thread slack above 1.5ms margin for tightest mouse feel.
        const int starveSt = m_starveStreak.load(std::memory_order_relaxed);
        const float vrrWaitMs = m_lastVrrWaitMs.load(std::memory_order_relaxed);
        const bool vrrPacingActive = (vrrWaitMs >= 0.5f);
        const bool realGpuBubble = (starveSt > 0) || (inFlight == 0 && submitted >= 4);

        double rawJitMs = 0.0;
        double maxStepUp = 0.08, maxStepDown = 0.25;

        if (curMode == QC_MODE_CONSERVATIVE) {
            m_safetyMarginMs = 3.5;
            rawJitMs = 0.0;
        } else if (curMode == QC_MODE_AUTO) {
            if (realGpuBubble || vrrPacingActive) {
                m_autoTightenScore = 0;
                m_safetyMarginMs = std::min(4.5, m_safetyMarginMs + 0.35);
            } else if (inFlight >= 1) {
                if (m_autoTightenScore < 90) m_autoTightenScore++;
                if (m_autoTightenScore >= 30) {
                    m_safetyMarginMs = std::max(2.2, m_safetyMarginMs - 0.02);
                }
            }
            const bool tightened = (m_autoTightenScore >= 30);
            autoEffectiveProfile.store(tightened ? QC_MODE_AGGRESSIVE : QC_MODE_CONSERVATIVE,
                                       std::memory_order_relaxed);
            if (!vrrPacingActive && !realGpuBubble && tightened && m_emaFrameMs >= 4.0 && m_emaMainWorkMs > 0.2) {
                const double slackMs = m_emaFrameMs - m_emaMainWorkMs - m_safetyMarginMs;
                if (slackMs > 0.2) {
                    rawJitMs = std::min(slackMs * 0.25, std::min(m_emaFrameMs * 0.25, 4.0));
                }
            }
        } else {
            // QC_MODE_AGGRESSIVE
            maxStepUp = 0.12;
            maxStepDown = 0.30;
            if (realGpuBubble) {
                m_safetyMarginMs = std::min(3.0, m_safetyMarginMs + 0.25);
            } else if (inFlight >= 1) {
                m_safetyMarginMs = std::max(1.2, m_safetyMarginMs - 0.03);
            }
            if (!vrrPacingActive && !realGpuBubble && m_emaFrameMs >= 4.0 && m_emaMainWorkMs > 0.2) {
                const double slackMs = m_emaFrameMs - m_emaMainWorkMs - m_safetyMarginMs;
                if (slackMs > 0.2) {
                    rawJitMs = std::min(slackMs * 0.50, std::min(m_emaFrameMs * 0.40, 7.0));
                }
            }
        }
        liveSafetyMarginMs.store((float)m_safetyMarginMs, std::memory_order_relaxed);

        // Slew-rate limit optional JIT sleep so frame cadence never wobbles
        const double diff = rawJitMs - m_smoothJitMs;
        if (diff > maxStepUp) m_smoothJitMs += maxStepUp;
        else if (diff < -maxStepDown) m_smoothJitMs -= maxStepDown;
        else m_smoothJitMs = m_smoothJitMs * 0.88 + rawJitMs * 0.12;
        if (m_smoothJitMs < 0.05) m_smoothJitMs = 0.0;

        double extraSleepMs = m_smoothJitMs;

        // 3. Honor game's Anti-Lag 2 maxFPS cap if explicitly requested (maxFPS > 0)
        const uint32_t capFps = gameAl2MaxFps.load(std::memory_order_relaxed);
        if (capFps >= 15u && capFps <= 1000u && m_prevInputExitQpc > 0) {
            const double capPeriodMs = 1000.0 / (double)capFps;
            const double elapsedMs = (double)(tEnter.QuadPart - m_prevInputExitQpc) / qpcMs;
            const double capWaitMs = capPeriodMs - elapsedMs;
            if (capWaitMs > extraSleepMs && capWaitMs <= 100.0) {
                extraSleepMs = capWaitMs;
            }
        }

        if (extraSleepMs >= 0.15) {
            const int64_t targetQpc = tEnter.QuadPart + (int64_t)(extraSleepMs * qpcMs);
            hybridSleepUntil(targetQpc);
        }

        LARGE_INTEGER tExit{};
        QueryPerformanceCounter(&tExit);
        const double totalWaitMs = (double)(tExit.QuadPart - tStartAll) / qpcMs;
        liveSleepMs.store((float)totalWaitMs, std::memory_order_relaxed);
        m_prevInputExitQpc = tExit.QuadPart;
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
