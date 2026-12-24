# NoExcuse-QC (QueueCut) — Technical Architecture

This document describes the internal architecture, DirectX 12 synchronization model, AMD Anti-Lag 2 interception protocol, and closed-loop control algorithm of **QueueCut** (`include/noexcuse_qc.h`).

---

## 1. Problem Statement

AMD Radeon Anti-Lag 2 (`amdxc64.dll` internal `Delag` subsystem) integrates into DX12 games via `IAmdExtAntiLagApi::UpdateAntiLagState(void* pData)` (`vtable[3]`, IID `{44085fbe-e839-40c5-bf38-0ebc5ab4d0a6}`):

- The game calls `UpdateAntiLagState(nullptr)` once per frame immediately before polling user input.
- The game calls `UpdateAntiLagState(&v1)` (`APIData_v1`, 32 bytes) when toggling `eMode` (`1 = enabled`, `2 = disabled`) or changing `maxFPS`.
- Under Frame Generation, the game/runtime calls `UpdateAntiLagState(&v2)` (`APIData_v2`, 176 bytes) with `signalEndOfFrameIdx` (`0x20`) and `signalFgFrameType` / `isInterpolatedFrame` (`0x04` / `0x08`).

Because AMD's stock `Delag` state machine assumes **at most 2× Frame Generation** with a fixed 6-slot presenter ring:
1. Under 3×–6× Multi-Frame Generation (MFG), `Delag` misestimates present cadence and injects overly conservative CPU sleeps, starving the GPU (`~82–88%` utilization) and reducing base FPS.
2. Even when extra sub-frames are masked via `0x0C + 0x04` keepalive packets to avoid 100 ms `Delag::WaitForSlotFence` stalls, stock `Delag` cannot coordinate with a custom 3×–6× MFG Presenter or VRR Cap limiter.

**QueueCut** resolves this by cleanly bypassing `amdxc64.dll`'s internal `Delag` while preserving the game's exact pre-input and end-of-frame hook points, then running an MFG-aware closed-loop low-latency pacer.

---

## 2. High-Level Pipeline & Interception Flow

```mermaid
flowchart LR
    Game["Game Main Loop<br/>UpdateAntiLagState(nullptr)<br/>(pre-input)"] --> Hook["QueueCut vtable[3] Hook<br/>hookUpdateAntiLagState()"]
    Hook -->|"QueueCut Active<br/>(Auto / Cons / Aggr)"| Pacer["QueueCut Closed-Loop Pacer<br/>(gameQueue Fence + Slew JIT)"]
    Hook -->|"QueueCut OFF or<br/>In-Game AL2 OFF"| AMD["Original amdxc64.dll<br/>UpdateAntiLagState()"]
    GameSub["Real Base Frame Submit<br/>(proxyPresent / Direct R_n)"] --> Fence["gameQueue->Signal(fence, seq)<br/>(Isolated from Presenter Queue)"]
    Fence --> Pacer
    VRR["MFG VRR Cap &<br/>Async D3DKMT GPU% Probe"] --> Pacer
```

### 2.1 Discovery & Safe `vtable[3]` Interception
1. The host wrapper discovers `IAmdExtAntiLagApi*` via official SwapChain PrivateData (`{5083AE5B-8070-4FCA-8EE5-3582DD367D13}`) on `realSC` or `proxySC`, or via `AmdExtD3DCreateInterface` (`amdxc64.dll`).
2. `attachExt(pExt, assumeGameAl2Enabled)` patches only `vtable[3]` (`UpdateAntiLagState`) under `VirtualProtect` (`PAGE_READWRITE` → restore) while holding `m_hookMtx`, saving the original function pointer `m_origUpdateFn`.
3. `isOurHookFn(vt[3])` allows the host's native-driver verification checks (`amdxc64.dll` origin validation) to recognize QueueCut's own hook cleanly.
4. On `shutdown()` (DLL unload / device teardown), if `amdDelagBypassed` is true, QueueCut sends `APIData_v1` to restore the game's original `eMode` / `maxFPS` and atomically restores `m_hookedVt[3] = m_origUpdateFn`.

### 2.2 Clean AMD `Delag` Bypass
When `mode != QC_MODE_OFF` and the game has Anti-Lag 2 enabled (`gameAl2Enabled == true`):
- QueueCut invokes `m_origUpdateFn(m_ext, &v1)` once with `v1.eMode = 2` (disabled) and `v1.maxFPS = 0`, setting `amdDelagBypassed = true`.
- While `amdDelagBypassed == true`:
  - Per-frame `UpdateAntiLagState(nullptr)` calls are handled entirely by `onGameInputTick()` and return `S_OK` (zero passthrough to `amdxc64.dll`).
  - `APIData_v2` calls capture `kFlagEndOfFrame` (`0x20`) timestamps into `m_lastRenderEndQpc` for accurate CPU work measurement and return `S_OK`.
  - Host-side `0x0C + 0x04` keepalive calls are skipped because `Delag` is inactive.
- Switching QueueCut to `QC_MODE_OFF` immediately sends `v1.eMode = 1` (with the game's original `maxFPS`) and restores full native passthrough.

---

## 3. `gameQueue` Fence Isolation (Why Not `presentQueue`?)

In FFX-SC and DirectProxy-SC Multi-Frame Generation, AMD's Presenter Thread typically runs on a dedicated high-priority `presentQueue` (`sameAsGame == 0`) that emits `N-1` interpolated sub-frames (`G0..G_{N-2}`) plus `R_n` per base frame.

Signaling QueueCut's latency fence on `presentQueue` would measure Presenter burst backlog instead of the game's actual 3D render queue, injecting jitter into `G0..G4` scanout pacing.

Instead, `onRealFrameSubmitted(...)` signals `m_fence` strictly on the game's own Graphics Queue (`scGameQueue` / `directGameQueue`, falling back to `presentQueue` only when `sameAsGame == 1`):

- **Before `Signal(m_fence, nextSeq)`:** QueueCut reads `completedNow = m_fence->GetCompletedValue()`.
  - `inFlightBeforeSubmit = prevSubmitted - completedNow`.
  - If `inFlightBeforeSubmit <= 0`, the GPU ran completely out of queued work between frames (a real GPU bubble / starvation event), incrementing `m_starveStreak` and `starveCount`.
- **Completion Latency Measurement:** An 8-slot ring (`m_slots[seq & 7]`) records `{seq, tInputQpc, tSubmitQpc}`. When `completedNow` advances, QueueCut computes true **input-exit → GPU-complete** render latency (`liveRenderLatencyMs`).

---

## 4. Closed-Loop Zero-Jitter Pacing Algorithm

Every frame inside `onGameInputTick()` (right before game input polling):

### 4.1 Hard Queue Depth Clamp & `syncHighMult` Protection
- QueueCut computes `inFlight = submitted - completed`.
- Under `Async=ON` or `2×–3×`, `Aggressive` enforces `maxQueueDepth = 1`, while `Auto` / `Conservative` enforce `maxQueueDepth = 2`.
- **Special Case (`syncHighMult`: `fgActive && !allowAsync && mult >= 4`):** When `Async=OFF`, MLFG shares the exact same Graphics Queue (`gameQueue`) as the game's 3D render pass. A hard 1-frame fence block under 4×–6× causes discrete `±1.2 ms` `dtR2G0` / `gapG2R` hops and drops GPU utilization to ~87–89%. When `syncHighMult` is true, QueueCut keeps `maxQueueDepth = 2` and relies on smooth JIT pacing with tighter slew-rate bounds instead of hard-blocking at 1.

### 4.2 Adaptive Safety Margin (`m_safetyMarginMs`)
QueueCut detects GPU underfeeding via:
```cpp
bool cpuBound    = (m_emaFrameMs > 1.0 && m_emaCpuWorkMs >= m_emaFrameMs * 0.88);
bool gpuUnderfed = (starveSt > 0)
                || (inFlight == 0 && submitted >= 4)
                || (gpuTrust && gpuPct < 95.0f && !cpuBound && !vrrPacingActive);
```
- **Immediate Backoff on Starvation:** Whenever `gpuUnderfed` is true, `m_safetyMarginMs` increases rapidly (`+0.45 ms/frame` in `Auto`/`Conservative`, `+0.20 ms/frame` in `Aggressive`), reducing pre-input sleep so the GPU immediately refills to 96–99%.
- **Gentle Tightening in `Auto`:** `Auto` starts in Conservative posture (`2.6 ms` margin). Only after sustained GPU saturation (`gpuPct >= 96.5%` and `inFlight >= 2` with zero starvation) does `m_autoTightenScore` ramp and gently narrow `m_safetyMarginMs` down toward `1.40 ms` (`1.75 ms` under `syncHighMult`).

### 4.3 Slew-Rate Limited JIT Sleep & VRR Coordination
Unfiltered Just-In-Time (JIT) sleep formulas (`T_frame - T_cpu - margin`) oscillate frame-to-frame when `inFlight` flips `1 ↔ 2`, injecting sawtooth base frame-time jitter into the MFG Presenter.

QueueCut prevents this with three guards:
1. **VRR & Fence Yield:** If `vrrWaitMs >= 0.5 ms` (MFG VRR Cap is already pacing the base frame rate) or `didFenceWait == true` (the GPU fence already waited this frame), raw JIT sleep yields to `0.0 ms` so two pacers never fight.
2. **Asymmetric Slew-Rate Limiter:** `m_smoothSleepMs` is clamped to at most `+0.25 ms` up / `-0.45 ms` down per frame (`+0.18 / -0.30 ms` under `syncHighMult`), keeping base frame periods rock-steady for 3×–6× Presenter `subDt` subdivision.
3. **High-Resolution Hybrid Wait:** Uses a thread-local `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)` until `0.25 ms` before `targetQpc`, followed by a brief `YieldProcessor()` spin for sub-100 µs wake precision without wasting CPU.
4. **Game `maxFPS` Passthrough:** If the game explicitly passed `maxFPS > 0` in `APIData_v1`, QueueCut honors that frame-rate ceiling cleanly.

---

## 5. Thread Safety & Concurrency Model

- **Lock-Free Hot Path:** All live telemetry (`liveActive`, `liveRenderLatencyMs`, `liveSleepMs`, `liveCpuWorkMs`, `liveFrameMs`, `liveInFlight`, `autoEffectiveProfile`, `starveCount`) uses `std::atomic` with relaxed/acquire-release semantics so UI overlays and telemetry threads never contend with the game's render/input thread.
- **Mutex Scope:** `m_hookMtx` is acquired only during one-time `attachExt`, `setMode`, or `shutdown`. `m_fenceMtx` is acquired only on lazy fence creation (`ensureFence`) or `releaseGpuResources` during SwapChain resize/destroy.

---

## 6. Verification

Build and run the standalone DX12 hardware test (`tests/test_queuecut.cpp`) with MinGW-w64:

```powershell
g++ -O2 -std=c++17 -Iinclude tests/test_queuecut.cpp -o build/test_queuecut.exe -ld3d12 -ldxgi
.\build\test_queuecut.exe
```

The test creates a real `ID3D12Device` + `ID3D12CommandQueue` and verifies:
1. `vtable[3]` interception on `IAmdExtAntiLagApi` and immediate `eMode=2` AMD Delag disable.
2. Zero passthrough to AMD during `Auto` → `Conservative` → `Aggressive` frame loops.
3. Real `ID3D12Fence` signaling and positive `liveRenderLatencyMs` measurement on GPU.
4. Clean `QC_MODE_OFF` passthrough restoration (`eMode=1`) and exact `vtable[3]` restoration on `shutdown()` with `GetDeviceRemovedReason() == S_OK`.
