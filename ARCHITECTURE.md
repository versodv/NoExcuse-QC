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

## 4. GPU-Cadence Phase-Locked Loop (PLL) Pacing Algorithm

A critical flaw of naive CPU-to-submit low-latency timers in multi-threaded DirectX 12 engines (where Main Thread polls input for Frame `N` while Render Thread submits Frame `N-1`) is that `tSubmit - tInput` measures a random cross-thread phase offset rather than true CPU work time — causing false pre-input sleeps, base FPS drops, and VRR sub-frame tearing.

QueueCut eliminates cross-thread `T_cpu` guessing completely by using a **GPU-Cadence Phase-Locked Loop (PLL)** inside `onGameInputTick()`:

### 4.1 Emergency Fence Cap & `syncHighMult` Protection
- QueueCut tracks exact `inFlight = submitted - completed` on `gameQueue`.
- `Auto` and `Conservative` only engage a hard `WaitForSingleObject` fence block as an emergency runaway cap (`inFlight > 3`).
- `Aggressive` clamps at `inFlight > 1` under `Async=ON` or `2×–3×`, and `inFlight > 2` under `syncHighMult` (`fgActive && !allowAsync && mult >= 4`) where MLFG shares `gameQueue` with the game's 3D render pass.

### 4.2 Zero Base FPS Loss & VRR Yield
```cpp
bool vrrPacingActive = (vrrWaitMs >= 0.5f);
bool gpuHeadroom     = (starveSt > 0) || (inFlight == 0) || (gpuTrust && gpuPct < 95.5f);
```
- When `vrrPacingActive` is true (MFG VRR Cap is already pacing) or `gpuHeadroom` is true (GPU is not saturated), QueueCut resets its metronome (`m_nextWakeQpc = tEnter`) and smoothly decays pre-input sleep to `0.0 ms`, guaranteeing **zero base FPS loss** and **96–99% GPU utilization**.

### 4.3 Phase-Locked Queue Draining & Slew-Rate Limiting
- When the GPU is saturated (`inFlight >= 1` and `gpuPct >= 95.5%`):
  - If `inFlight >= 2` (excess render queue buildup ahead of the GPU), the metronome advances by `m_emaFrameMs * periodScale` (`1.005` Conservative / `1.007–1.010` Auto / `1.015` Aggressive), smoothly draining the extra queued frame over several frames without a step shock.
  - Once `inFlight` reaches **`1`**, `periodScale` holds just under `1.00` (`0.992–0.999`), locking `inFlight` at 1 frame with minimal latency and full GPU saturation.
- **Slew-Rate Limiter & Host Pacer Coordination:** Single-frame sleep changes are clamped (`+0.14 / -0.30 ms` in Auto/Conservative, `+0.25 / -0.40 ms` in Aggressive) and the host MFG pacer keeps its low-latency `ratchetUnwind` guard active (`lowLatActive = al2Active || qc.liveActive`) so `subDt` never dips below monitor VRR limits.
- **High-Resolution Hybrid Wait:** Uses thread-local `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)` until `0.25 ms` before target, followed by a brief `YieldProcessor()` spin, while honoring any game-requested `maxFPS > 0`.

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
