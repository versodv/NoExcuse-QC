// Copyright (c) 2026 versodv. All Rights Reserved.
// Licensed under the Source-Available (All Rights Reserved) license in LICENSE.
//
// Standalone DirectX 12 hardware & Reflex/PCL detour verification suite for
// NoExcuse-QC (include/noexcuse_qc.h + include/noexcuse_reflex_hook.h).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <atomic>

#include "noexcuse_qc.h"

// ============================================================================
// Mock IAmdExtAntiLagApi (vtable[3] = UpdateAntiLagState)
// ============================================================================
struct IMockAntiLagApi : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE UpdateAntiLagState(void* pData) = 0;
};

struct MockAntiLagApi : IMockAntiLagApi {
    HRESULT STDMETHODCALLTYPE UpdateAntiLagState(void* pData) override {
        if (pData == nullptr) {
            nullTicks.fetch_add(1, std::memory_order_relaxed);
            return S_OK;
        }
        const uint32_t sz = *(const uint32_t*)pData;
        const uint32_t ver = *((const uint32_t*)pData + 1);
        if (ver == 1u && sz >= sizeof(mfg::Al2ApiDataV1)) {
            const auto* v1 = reinterpret_cast<const mfg::Al2ApiDataV1*>(pData);
            if (v1->eMode == 2u) disableCalls.fetch_add(1, std::memory_order_relaxed);
            else if (v1->eMode == 1u) enableCalls.fetch_add(1, std::memory_order_relaxed);
        } else if (ver == 2u && sz >= sizeof(mfg::Al2ApiDataV2)) {
            v2Calls.fetch_add(1, std::memory_order_relaxed);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    std::atomic<int> nullTicks{0};
    std::atomic<int> disableCalls{0};
    std::atomic<int> enableCalls{0};
    std::atomic<int> v2Calls{0};
};

static HRESULT invokeAl2Vtable(IMockAntiLagApi* volatile api, void* pData) {
    IMockAntiLagApi* p = api;
    using PfnUpdate = HRESULT (STDMETHODCALLTYPE*)(void*, void*);
    void** vt = *(void***)p;
    return reinterpret_cast<PfnUpdate>(vt[3])(p, pData);
}

// ============================================================================
// Mock NVAPI / Streamline Reflex & PCL Targets (detoured via x64 InlineDetour)
// ============================================================================
static std::atomic<int>  g_nvSleepCalls{0};
static std::atomic<int>  g_slSleepCalls{0};
static std::atomic<int>  g_pclMarkerCalls{0};
static std::atomic<int>  g_lastNvLowLat{-1};
static std::atomic<int>  g_lastSlMode{-1};
static std::atomic<int>  g_mockHostSleepMs{0};
static std::atomic<bool> g_slCallsNv{false};

static __attribute__((noinline)) int32_t __cdecl mockNvD3DSleep(IUnknown* pDev) {
    volatile uintptr_t keep = reinterpret_cast<uintptr_t>(pDev);
    (void)keep;
    g_nvSleepCalls.fetch_add(1, std::memory_order_relaxed);
    const int ms = g_mockHostSleepMs.load(std::memory_order_relaxed);
    if (ms > 0) Sleep((DWORD)ms);
    return 0;
}

static __attribute__((noinline)) int32_t __cdecl mockNvSetSleepMode(IUnknown* pDev, void* pParams) {
    volatile uintptr_t keep = reinterpret_cast<uintptr_t>(pDev);
    (void)keep;
    if (pParams) {
        const auto* v = reinterpret_cast<const mfg::NvSetSleepModeParamsView*>(pParams);
        g_lastNvLowLat.store((int)v->bLowLatencyMode, std::memory_order_release);
    }
    return 0;
}

static __attribute__((noinline)) int32_t __cdecl mockNvSetLatencyMarker(IUnknown* pDev, void* pParams) {
    volatile uintptr_t keep = reinterpret_cast<uintptr_t>(pDev);
    (void)keep;
    if (pParams) {
        const auto* v = reinterpret_cast<const mfg::NvLatencyMarkerParamsView*>(pParams);
        if (v->markerType == 0u) g_pclMarkerCalls.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

static __attribute__((noinline)) int32_t mockSlReflexSleep(const void* frameToken) {
    volatile uintptr_t keep = reinterpret_cast<uintptr_t>(frameToken);
    (void)keep;
    g_slSleepCalls.fetch_add(1, std::memory_order_relaxed);
    if (g_slCallsNv.load(std::memory_order_relaxed)) {
        mockNvD3DSleep(reinterpret_cast<IUnknown*>(0x1234));
    }
    return 0;
}

static __attribute__((noinline)) int32_t mockSlReflexSetOptions(const void* options) {
    if (options) {
        const auto* v = reinterpret_cast<const mfg::SlReflexOptionsView*>(options);
        g_lastSlMode.store((int)v->mode, std::memory_order_release);
    }
    return 0;
}

static __attribute__((noinline)) int32_t mockSlPclSetMarker(uint32_t marker, const void* frameToken) {
    volatile uintptr_t keep = reinterpret_cast<uintptr_t>(frameToken);
    (void)keep;
    if (marker == 0u) g_pclMarkerCalls.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

// ============================================================================
// Suite 1: Passive Anti-Lag 2 Observer, Idle PrivateData & Live Timeout
// ============================================================================
static bool runPassiveAl2Suite() {
    MockAntiLagApi mockApi{};
    IMockAntiLagApi* api = &mockApi;
    void* origVt3 = (*(void***)api)[3];

    mfg::NoExcuseQC qc;
    qc.init(nullptr, mfg::QC_MODE_AUTO);
    qc.setPipelineContext(true, false, false);

    // 1) Attach passive observer + idle PrivateData -> stays unlocked (never sends eMode=2!)
    const bool attached = qc.attachExt(api, true);
    qc.notifyExternalAl2State(true);
    const bool idleUnlocked = attached &&
        !qc.amdDelagBypassed.load() &&
        (mockApi.disableCalls.load() == 0) &&
        !qc.gameAl2Enabled.load() &&
        !qc.yieldedToNativeAl2.load() &&
        (qc.activePath.load() == mfg::QC_PATH_PXY);

    // 2) Live AL2 activation (v1 eMode=1) -> passive yield to QC_PATH_NATIVE_AL2
    mfg::Al2ApiDataV1 v1On{};
    v1On.uiSize = sizeof(v1On);
    v1On.uiVersion = 1u;
    v1On.eMode = 1u;
    invokeAl2Vtable(api, &v1On);
    const bool liveLocked = qc.gameAl2Enabled.load() &&
                            qc.yieldedToNativeAl2.load() &&
                            (qc.activePath.load() == mfg::QC_PATH_NATIVE_AL2) &&
                            (mockApi.enableCalls.load() == 1) &&
                            (mockApi.disableCalls.load() == 0);

    // 3) Ongoing nullptr ticks pass through untouched and keep AL2 locked
    const uint64_t tBase = GetTickCount64();
    bool pauseLocked = true;
    for (int f = 0; f < 65; ++f) {
        invokeAl2Vtable(api, nullptr);
        if (qc.tickAl2ActivityTimeout(tBase + (uint64_t)f * 10ULL)) pauseLocked = false;
    }
    pauseLocked &= qc.gameAl2Enabled.load() && (mockApi.nullTicks.load() == 65);

    // 4) Loading screen (<60 frames even past >1500ms) does NOT falsely unlock
    bool loadSafe = true;
    for (int f = 0; f < (int)mfg::NoExcuseQC::kAl2IdleTimeoutFrames - 1; ++f) {
        if (qc.tickAl2ActivityTimeout(tBase + 5000ULL + (uint64_t)f * 16ULL)) loadSafe = false;
    }
    loadSafe &= qc.gameAl2Enabled.load();

    // 5) 60th silent frame past >=1500ms -> unlocks QueueCut automatically
    const bool timedOut = qc.tickAl2ActivityTimeout(tBase + 6500ULL);
    const bool unlockedAfterTimeout = timedOut &&
        !qc.gameAl2Enabled.load() &&
        !qc.yieldedToNativeAl2.load() &&
        (qc.activePath.load() == mfg::QC_PATH_PXY);

    // 6) Resuming live nullptr tick immediately re-locks
    invokeAl2Vtable(api, nullptr);
    const bool relocked = qc.gameAl2Enabled.load() &&
                          qc.yieldedToNativeAl2.load() &&
                          (qc.activePath.load() == mfg::QC_PATH_NATIVE_AL2);

    qc.shutdown();
    const bool vtRestored = ((*(void***)&mockApi)[3] == origVt3);

    const bool ok = idleUnlocked && liveLocked && pauseLocked && loadSafe &&
                    unlockedAfterTimeout && relocked && vtRestored;
    printf("[Suite 1: Passive AL2 Observer] idleUnlock=%d liveLock=%d pausePass=%d loadSafe=%d timeout=%d relock=%d vtRest=%d -> %s\n",
           idleUnlocked ? 1 : 0, liveLocked ? 1 : 0, pauseLocked ? 1 : 0,
           loadSafe ? 1 : 0, unlockedAfterTimeout ? 1 : 0, relocked ? 1 : 0,
           vtRestored ? 1 : 0, ok ? "PASS" : "FAIL");
    return ok;
}

// ============================================================================
// Suite 2: Direct-SC / FG=OFF Hardware DX12 ID3D12Fence Watcher & VRR Gate
// ============================================================================
static bool runDx12FenceSuite() {
    IDXGIFactory4* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) || !fac) {
        fprintf(stderr, "[Suite 2: DX12 Fence] CreateDXGIFactory1 failed\n");
        return false;
    }

    ID3D12Device* dev = nullptr;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))) || !dev) {
        fprintf(stderr, "[Suite 2: DX12 Fence] D3D12CreateDevice failed\n");
        fac->Release();
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* cq = nullptr;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&cq))) || !cq) {
        fprintf(stderr, "[Suite 2: DX12 Fence] CreateCommandQueue failed\n");
        dev->Release();
        fac->Release();
        return false;
    }

    mfg::NoExcuseQC qc;
    qc.init(nullptr, mfg::QC_MODE_AUTO);
    qc.setReflexEnabled(false);

    for (int f = 0; f < 24; ++f) {
        if (f == 8)  qc.setMode(mfg::QC_MODE_CONSERVATIVE);
        if (f == 16) qc.setMode(mfg::QC_MODE_AGGRESSIVE);
        qc.onRealFrameSubmitted(cq, 95.0f, true, 0.0f, false, 1, false, 0.0f, 0, 0.0f, 0.0f, true);
        Sleep(2);
        qc.onPostDirectPresent(0.0f);
        Sleep(2);
    }
    Sleep(15);

    const bool pathFenceOk = (qc.activePath.load() == mfg::QC_PATH_FENCE) && qc.liveActive.load();
    const uint64_t subs = qc.submitCount.load();
    const uint64_t ticks = qc.inputTickCount.load();
    const float latMs = qc.liveRenderLatencyMs.load();

    // VRR Cap Gate: when vrrWaitMs >= 0.5ms, QueueCut yields sleep immediately
    qc.onPostDirectPresent(1.5f);
    const bool vrrYieldOk = (qc.liveSleepMs.load() == 0.0f);

    qc.shutdown();
    HRESULT devRem = dev->GetDeviceRemovedReason();
    cq->Release();
    dev->Release();
    fac->Release();

    const bool ok = pathFenceOk && (subs == 24ULL) && (ticks == 24ULL) &&
                    (latMs > 0.2f) && vrrYieldOk && SUCCEEDED(devRem);
    printf("[Suite 2: DX12 Fence & VRR Gate] pathFence=%d subs=%llu ticks=%llu lat=%.2fms vrrYield=%d devRem=0x%08lX -> %s\n",
           pathFenceOk ? 1 : 0, (unsigned long long)subs, (unsigned long long)ticks,
           latMs, vrrYieldOk ? 1 : 0, (unsigned long)devRem, ok ? "PASS" : "FAIL");
    return ok;
}

// ============================================================================
// Suite 3: Pre-Input Reflex/PCL Binding, OptiScaler Takeover & 2-Thread Clock
// ============================================================================
static bool runReflexAndTwoThreadSuite() {
    g_nvSleepCalls.store(0);
    g_slSleepCalls.store(0);
    g_pclMarkerCalls.store(0);
    g_lastNvLowLat.store(-1);
    g_lastSlMode.store(-1);
    g_mockHostSleepMs.store(0);
    g_slCallsNv.store(true);

    LARGE_INTEGER qpcFreq{};
    QueryPerformanceFrequency(&qpcFreq);
    const double qpcMs = (qpcFreq.QuadPart > 0) ? ((double)qpcFreq.QuadPart / 1000.0) : 10000.0;
    IUnknown* fakeDev = reinterpret_cast<IUnknown*>(0x1234);
    uint32_t fakeTok = 1u;

    // Part A: OptiScaler fakenvapi takeover, pre-input sleep, handback, Mode 7 deduct, silence timeout
    bool hookedOk = false, optiDisarmed = false, preInputActive = false, postPresentZeroMs = true;
    bool swallowVerified = false, dedupOk = false, reflexSlept = false;
    bool handbackRestored = false, mode7HostDeductOk = false, timeoutFallbackOk = false;
    {
        mfg::NoExcuseQC qc;
        qc.init(nullptr, mfg::QC_MODE_AGGRESSIVE);
        qc.setOptiHostContext(true, mfg::NoExcuseQC::kOptiLlAuto, 0.0f, false);
        qc.setPipelineContext(true, false, false);
        hookedOk = qc.installDirectReflexHooksForTest(
            reinterpret_cast<void*>(&mockNvD3DSleep),
            reinterpret_cast<void*>(&mockNvSetSleepMode),
            reinterpret_cast<void*>(&mockNvSetLatencyMarker),
            reinterpret_cast<void*>(&mockSlReflexSleep),
            reinterpret_cast<void*>(&mockSlReflexSetOptions),
            reinterpret_cast<void*>(&mockSlPclSetMarker),
            false, "mock-opti");

        alignas(8) uint8_t nvParams[48] = {};
        const uint32_t ver = (1u << 16) | 48u;
        memcpy(nvParams, &ver, 4);
        nvParams[4] = 1u;
        nvParams[5] = 1u;
        mockNvSetSleepMode(fakeDev, nvParams);
        optiDisarmed = (g_lastNvLowLat.load() == 0) && qc.reflexOverridingOpti.load();

        double maxPostPresentMs = 0.0;
        double sumReflexSleepMs = 0.0;
        for (int f = 1; f <= 10; ++f) {
            fakeTok = (uint32_t)f;
            LARGE_INTEGER p0{}, p1{};
            QueryPerformanceCounter(&p0);
            qc.onPostProxyPresent(nullptr, true, 9.0, 5.0, 14.0, 0.0f, 0);
            QueryPerformanceCounter(&p1);
            const double ppMs = (double)(p1.QuadPart - p0.QuadPart) / qpcMs;
            if (f >= 2 && ppMs > maxPostPresentMs) maxPostPresentMs = ppMs;
            mockSlReflexSleep(&fakeTok);
            mockSlPclSetMarker(0u, &fakeTok);
            sumReflexSleepMs += qc.consumeLastReflexSleepMs();
        }
        preInputActive    = (qc.activePath.load() == mfg::QC_PATH_REFLEX) && qc.liveActive.load() && qc.reflexLive.load();
        postPresentZeroMs = (maxPostPresentMs < 1.0);
        swallowVerified   = (g_nvSleepCalls.load() == 0) && (g_slSleepCalls.load() == 0);
        dedupOk           = (qc.reflexSleepCount.load() == 10ULL) && (qc.reflexMarkerFallbackCount.load() == 0ULL);
        reflexSlept       = (sumReflexSleepMs > 3.0);

        // Live handback on QueueCut=Off
        qc.setMode(mfg::QC_MODE_OFF);
        const bool restoredMode = (g_lastNvLowLat.load() == 1);
        g_slCallsNv.store(false);
        mockSlReflexSleep(&fakeTok);
        handbackRestored = restoredMode && (g_slSleepCalls.load() == 1) && !qc.reflexOverridingOpti.load();

        // Mode 7 (FPS Limiter): calls origSleep & subtracts hostSleepMs
        qc.setMode(mfg::QC_MODE_AGGRESSIVE);
        qc.setOptiHostContext(true, mfg::NoExcuseQC::kOptiLlFpsLimiter, 120.0f, false);
        g_mockHostSleepMs.store(6);
        for (int f = 0; f < 4; ++f) {
            qc.onPostProxyPresent(nullptr, true, 9.0, 5.0, 14.0, 0.0f, 0);
            mockNvD3DSleep(fakeDev);
        }
        const double extraQcSlp = qc.consumeLastReflexSleepMs();
        mode7HostDeductOk = (g_nvSleepCalls.load() >= 4) &&
                            (qc.liveHostSleepMs.load() >= 4.0f) &&
                            (extraQcSlp < 1.5);
        g_mockHostSleepMs.store(0);

        // Silence timeout (>=3 frames & >=500ms) -> fallback to QC_PATH_PXY
        const uint64_t tNow = GetTickCount64() + 1000ULL;
        qc.tickReflexActivityTimeout(tNow);
        qc.tickReflexActivityTimeout(tNow + 16ULL);
        const bool timedOut = qc.tickReflexActivityTimeout(tNow + 32ULL);
        timeoutFallbackOk = timedOut && !qc.reflexLive.load() && (qc.activePath.load() == mfg::QC_PATH_PXY);

        qc.shutdown();
    }

    // Part B: PCL-Only SIMULATION_START fallback
    bool pclFallbackOk = false;
    {
        g_pclMarkerCalls.store(0);
        mfg::NoExcuseQC qc;
        qc.init(nullptr, mfg::QC_MODE_AGGRESSIVE);
        qc.setOptiHostContext(false, mfg::NoExcuseQC::kOptiLlAuto, 0.0f, false);
        qc.setPipelineContext(true, false, false);
        qc.installDirectReflexHooksForTest(
            nullptr, nullptr, nullptr,
            nullptr, nullptr, reinterpret_cast<void*>(&mockSlPclSetMarker),
            false, "mock-pcl");
        for (int f = 1; f <= 4; ++f) {
            fakeTok = (uint32_t)f;
            qc.onPostProxyPresent(nullptr, true, 8.5, 4.5, 13.0, 0.0f, 0);
            mockSlPclSetMarker(0u, &fakeTok);
        }
        pclFallbackOk = (qc.activePath.load() == mfg::QC_PATH_REFLEX) &&
                        (qc.reflexMarkerFallbackCount.load() >= 3ULL) &&
                        (g_pclMarkerCalls.load() >= 4);
        qc.shutdown();
    }

    // Part C: Real Hardware NVIDIA Reflex -> strict passive yield (QC_PATH_NATIVE_REFLEX)
    bool realNvYieldOk = false;
    {
        g_nvSleepCalls.store(0);
        g_lastNvLowLat.store(-1);
        mfg::NoExcuseQC qc;
        qc.init(nullptr, mfg::QC_MODE_AUTO);
        qc.setOptiHostContext(false, mfg::NoExcuseQC::kOptiLlAuto, 0.0f, true);
        qc.setPipelineContext(true, false, false);
        qc.installDirectReflexHooksForTest(
            reinterpret_cast<void*>(&mockNvD3DSleep),
            reinterpret_cast<void*>(&mockNvSetSleepMode),
            nullptr, nullptr, nullptr, nullptr,
            true, "mock-real-nvapi");
        alignas(8) uint8_t nvParams[48] = {};
        const uint32_t ver = (1u << 16) | 48u;
        memcpy(nvParams, &ver, 4);
        nvParams[4] = 1u;
        mockNvSetSleepMode(fakeDev, nvParams);
        mockNvD3DSleep(fakeDev);
        realNvYieldOk = qc.realNvidiaReflexActive.load() &&
                        qc.yieldedToRealReflex.load() &&
                        (qc.activePath.load() == mfg::QC_PATH_NATIVE_REFLEX) &&
                        (g_lastNvLowLat.load() == 1) &&
                        (g_nvSleepCalls.load() == 1);
        qc.shutdown();
    }

    // Part D: 2-Thread Smooth Pace Clock + Bresenham Sawtooth Cushion
    bool twoThreadSmoothOk = false;
    {
        g_nvSleepCalls.store(0);
        mfg::NoExcuseQC qc;
        qc.init(nullptr, mfg::QC_MODE_CONSERVATIVE);
        qc.setOptiHostContext(true, mfg::NoExcuseQC::kOptiLlFpsLimiter, 0.0f, false);
        qc.setPipelineContext(true, false, false);
        qc.installDirectReflexHooksForTest(
            reinterpret_cast<void*>(&mockNvD3DSleep),
            reinterpret_cast<void*>(&mockNvSetSleepMode),
            nullptr, nullptr, nullptr, nullptr,
            false, "mock-2t-smooth");

        HANDLE hGt = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
            IUnknown* d = reinterpret_cast<IUnknown*>(p);
            for (int i = 0; i < 6; ++i) {
                Sleep(3);
                mockNvD3DSleep(d);
            }
            return 0;
        }, fakeDev, 0, nullptr);
        for (int f = 0; f < 6; ++f) {
            qc.onPostProxyPresent(nullptr, true, 5.4, 5.0, 12.3, 0.0f, 3, 4.32, 95.0f, 0.15f, 2.85f, 0.0f);
            Sleep(4);
        }
        if (hGt) { WaitForSingleObject(hGt, 2000); CloseHandle(hGt); }

        const bool sepOk      = qc.isReflexSeparateThread();
        const bool shiftZero  = (qc.getShiftedPresentMs() == 0.0f) && (qc.getShiftedPresentEmaMs() == 0.0f);
        const bool consZero   = (qc.consumeLastReflexSleepMs() == 0.0);
        const bool noTrimSaw  = (std::fabs(qc.getLiveReflexOffsetMs()) < 0.05f);

        qc.onRealFrameSubmitted(nullptr, 95.0f, true, 0.0f, true, 100, false, 1.8f, 0, 2.2f, 0.0f, false);
        qc.onPostProxyPresent(nullptr, true, 2.2, 5.0, 12.3, 0.0f, 3, 4.32, 95.0f, 0.15f, 2.85f, 0.0f);
        const bool cushionRecoverOk = (qc.getLiveReflexOffsetMs() <= -0.50f);

        qc.onRealFrameSubmitted(nullptr, 92.0f, true, 0.0f, true, 100, false, 1.8f, 0, 7.5f, 0.0f, false);
        qc.onPostProxyPresent(nullptr, true, 7.5, 5.0, 12.3, 0.0f, 3, 4.32, 96.0f, 0.15f, 2.85f, 0.0f);
        const bool midGpuTrimOk = (qc.getLiveReflexOffsetMs() >= 0.15f);

        qc.onPostProxyPresent(nullptr, true, 1.0, 5.0, 12.3, 0.0f, 3, 4.32, 95.0f, 0.85f, 2.85f, 1.8f);
        const bool starveBackoffOk = (qc.getLiveReflexOffsetMs() <= -0.5f);

        qc.onRealFrameSubmitted(nullptr, 87.0f, true, 0.0f, true, 100, false, 1.8f, 0, 5.2f, 0.0f, false);
        qc.onPostProxyPresent(nullptr, true, 5.2, 5.0, 13.5, 0.0f, 3, 4.32, 95.0f, 0.85f, 3.03f, 0.0f);
        const bool gpuPullNeg = (qc.getLiveReflexOffsetMs() <= -0.20f);
        qc.onPostProxyPresent(nullptr, true, 11.0, 5.0, 13.5, 0.0f, 3, 4.32, 95.0f, 0.85f, 3.03f, 0.0f);
        const bool heavyTrimOk = (qc.getLiveReflexOffsetMs() >= 0.25f);
        const bool clkFollowsFlow = (qc.getLiveReflexClockMs() >= 11.5f && qc.getLiveReflexClockMs() <= 14.5f);

        qc.onRealFrameSubmitted(nullptr, 94.0f, true, 0.0f, true, 100, false, 1.8f, 0, 4.8f, 0.0f, false);
        for (int zf = 0; zf < 4; ++zf) {
            qc.onPostProxyPresent(nullptr, true, 4.8, 5.0, 13.0, 0.0f, 3, 4.32, 95.0f, 0.00f, 3.03f, 0.0f);
        }
        const bool snapIntKNoFalseBackoff = (qc.getLiveReflexOffsetMs() >= 0.15f);

        twoThreadSmoothOk = sepOk && shiftZero && consZero && noTrimSaw && cushionRecoverOk &&
                            midGpuTrimOk && starveBackoffOk && gpuPullNeg && heavyTrimOk &&
                            clkFollowsFlow && snapIntKNoFalseBackoff;
        qc.shutdown();
    }

    // Part E: Clean inline detour restoration after shutdown()
    const int beforeCall = g_nvSleepCalls.load();
    mockNvD3DSleep(fakeDev);
    const bool cleanRestored = (g_nvSleepCalls.load() == beforeCall + 1);

    const bool ok = hookedOk && optiDisarmed && preInputActive && postPresentZeroMs &&
                    swallowVerified && dedupOk && reflexSlept && handbackRestored &&
                    mode7HostDeductOk && timeoutFallbackOk && pclFallbackOk &&
                    realNvYieldOk && twoThreadSmoothOk && cleanRestored;
    printf("[Suite 3: Reflex/PCL & 2-Thread Clock] hook=%d disarm=%d preIn=%d pp0=%d swl=%d dedup=%d slp=%d handback=%d m7=%d to=%d pcl=%d realNv=%d twoT=%d rest=%d -> %s\n",
           hookedOk ? 1 : 0, optiDisarmed ? 1 : 0, preInputActive ? 1 : 0, postPresentZeroMs ? 1 : 0,
           swallowVerified ? 1 : 0, dedupOk ? 1 : 0, reflexSlept ? 1 : 0, handbackRestored ? 1 : 0,
           mode7HostDeductOk ? 1 : 0, timeoutFallbackOk ? 1 : 0, pclFallbackOk ? 1 : 0,
           realNvYieldOk ? 1 : 0, twoThreadSmoothOk ? 1 : 0, cleanRestored ? 1 : 0,
           ok ? "PASS" : "FAIL");
    return ok;
}

int main() {
    const bool s1 = runPassiveAl2Suite();
    const bool s2 = runDx12FenceSuite();
    const bool s3 = runReflexAndTwoThreadSuite();
    if (s1 && s2 && s3) {
        printf("QUEUECUT_DX12_TEST_PASSED\n");
        return 0;
    }
    fprintf(stderr, "QUEUECUT_DX12_TEST_FAILED\n");
    return 1;
}
