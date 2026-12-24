// Copyright (c) 2026 versodv. All Rights Reserved.
// Licensed under the Source-Available (All Rights Reserved) license in LICENSE.
//
// Standalone DirectX 12 hardware verification test for QueueCut (include/noexcuse_qc.h).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdio>
#include <cstdint>
#include <atomic>

#include "noexcuse_qc.h"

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

int main() {
    IDXGIFactory4* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) || !fac) {
        fprintf(stderr, "[FAIL] CreateDXGIFactory1 failed\n");
        return 1;
    }

    ID3D12Device* dev = nullptr;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))) || !dev) {
        fprintf(stderr, "[FAIL] D3D12CreateDevice failed\n");
        fac->Release();
        return 1;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* cq = nullptr;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&cq))) || !cq) {
        fprintf(stderr, "[FAIL] CreateCommandQueue failed\n");
        dev->Release();
        fac->Release();
        return 1;
    }

    MockAntiLagApi mockApi;
    IMockAntiLagApi* api = &mockApi;
    void* origVt3 = (*(void***)api)[3];

    mfg::NoExcuseQC qc;
    qc.init(nullptr, mfg::QC_MODE_AUTO);
    const bool attached = qc.attachExt(api, true);
    const bool lazyUnarmed = !qc.amdDelagBypassed.load() && (mockApi.disableCalls.load() == 0);

    mfg::Al2ApiDataV2 eofPkt{};
    eofPkt.uiSize = sizeof(mfg::Al2ApiDataV2);
    eofPkt.uiVersion = 2u;
    eofPkt.flags = mfg::NoExcuseQC::kFlagEndOfFrame;

    mfg::Al2ApiDataV2 inV2Pkt{};
    inV2Pkt.uiSize = sizeof(mfg::Al2ApiDataV2);
    inV2Pkt.uiVersion = 2u;
    inV2Pkt.flags = mfg::NoExcuseQC::kFlagInputIdx;

    for (int f = 0; f < 30; ++f) {
        if (f == 10) qc.setMode(mfg::QC_MODE_CONSERVATIVE);
        if (f == 20) qc.setMode(mfg::QC_MODE_AGGRESSIVE);

        if (f >= 10 && f < 20) invokeAl2Vtable(api, &inV2Pkt);
        else invokeAl2Vtable(api, nullptr);
        Sleep(2);
        invokeAl2Vtable(api, &eofPkt);
        qc.onRealFrameSubmitted(cq, 94.0f, true, 0.0f, true, 6, false, 2.5f);
        Sleep(4);
    }
    Sleep(15);

    const bool bypassedAfter = qc.amdDelagBypassed.load();
    const bool disabledAmdAfter = (mockApi.disableCalls.load() >= 1);
    const int amdNullWhileActive = mockApi.nullTicks.load();
    const uint64_t qcTicks = qc.inputTickCount.load();
    const uint64_t qcV2Ticks = qc.v2InputTickCount.load();
    const uint64_t qcRends = qc.renderEndCount.load();
    const uint64_t qcSubs  = qc.submitCount.load();
    const float qcLatMs    = qc.liveRenderLatencyMs.load();

    qc.setMode(mfg::QC_MODE_OFF);
    const bool restoredAmdOnOff = (mockApi.enableCalls.load() >= 1) && !qc.amdDelagBypassed.load();
    invokeAl2Vtable(api, nullptr);
    invokeAl2Vtable(api, nullptr);
    const int amdNullWhenOff = mockApi.nullTicks.load();

    qc.shutdown();
    void* afterVt3 = (*(void***)&mockApi)[3];
    const bool vtRestored = (afterVt3 == origVt3);
    HRESULT devRem = dev->GetDeviceRemovedReason();

    cq->Release();
    dev->Release();
    fac->Release();

    printf("[QueueCut DX12 Test] attached=%d lazy=%d bypass=%d amdDis=%d amdNullActive=%d qcTicks=%llu v2Ticks=%llu qcRends=%llu qcSubs=%llu lat=%.2fms offRestore=%d amdNullOff=%d vtRestored=%d devRem=0x%08lX\n",
           attached ? 1 : 0, lazyUnarmed ? 1 : 0, bypassedAfter ? 1 : 0, disabledAmdAfter ? 1 : 0, amdNullWhileActive,
           (unsigned long long)qcTicks, (unsigned long long)qcV2Ticks, (unsigned long long)qcRends, (unsigned long long)qcSubs,
           qcLatMs, restoredAmdOnOff ? 1 : 0, amdNullWhenOff, vtRestored ? 1 : 0, (unsigned long)devRem);

    const bool ok = attached && lazyUnarmed && bypassedAfter && disabledAmdAfter &&
                    (amdNullWhileActive == 0) && (qcTicks == 30) && (qcV2Ticks == 10) && (qcRends == 30) && (qcSubs == 30) &&
                    (qcLatMs > 0.5f) && restoredAmdOnOff && (amdNullWhenOff == 2) &&
                    vtRestored && SUCCEEDED(devRem);
    if (ok) {
        printf("QUEUECUT_DX12_TEST_PASSED\n");
        return 0;
    }
    fprintf(stderr, "QUEUECUT_DX12_TEST_FAILED\n");
    return 1;
}
