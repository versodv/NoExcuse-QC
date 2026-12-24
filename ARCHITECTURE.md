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

## 4. Event-Driven GPU Backlog Watcher & PI Queue Controller

A critical flaw of naive CPU-to-submit low-latency timers (and of D3DKMT `gpuPct` gates) in modern DX12 games is that:
1. Main Thread (Frame `N` input) and Render Thread (Frame `N-1` submit) run asynchronously, so `tSubmit - tInput` measures a random cross-thread offset rather than true CPU work time.
2. Many fully GPU-bound DX12 engines report `88–94%` on D3DKMT due to internal command-buffer barriers — gating low-latency control behind a static `gpuPct` threshold accidentally disables QueueCut.
3. Some Anti-Lag 2 integrations issue pre-input ticks via `APIData_v2` (`signalGetUserInputIdx = 0x10`) rather than `UpdateAntiLagState(nullptr)`.

QueueCut solves all three with a hardware-accurate, event-driven architecture:

### 4.1 Lazy-Arm Safety & Full Anti-Lag 2 Input Coverage
- QueueCut intercepts **both** `UpdateAntiLagState(nullptr)` and `APIData_v2` `kFlagInputIdx` (`0x10`).
- **Lazy-Arm Safety:** `attachExt()` does **not** disable AMD `Delag` (`eMode=2`) until an actual per-frame input tick arrives on the hooked interface. If a title uses a separate Anti-Lag 2 instance that never routes input ticks through the SwapChain interface, native Anti-Lag 2 remains untouched automatically.

### 4.2 0%-CPU Event-Driven GPU Fence Watcher (`gpuFenceWatcherProc`)
- Every real base frame submission signals `m_fence` on the game's Graphics Queue (`gameQueue`).
- A dedicated kernel-event watcher thread wakes on the exact microsecond the GPU completes each frame via `ID3D12Fence::SetEventOnCompletion`, measuring exact hardware timing with zero polling overhead:
  - `T_gpu_period = tGpuDone(k) - tGpuDone(k-1)`
  - `T_in_gpu_queue = tGpuDone(k) - tSubmit(k)`
  - `QueueBacklogMs = (T_in_gpu_queue + syncMlfgMs) - T_gpu_period`

### 4.3 Hardware `inFlight <= 1` Clamp + Closed-Loop PI Controller
- Right before input polling (`onGameInputTick`), whenever `inFlight > 1`, QueueCut clamps via `m_fence` on `submitted - 1` so Frame `submitted` keeps the GPU 100% fed while 2–3 frame backlogs can never starve MFG `G0`.
- On top of `inFlight <= 1`, a gentle PI controller holds `QueueBacklogMs` at a target cushion:
  - **`Conservative`:** `+2.5 ms` cushion (max GPU%, max 1% Low, `~0.28–0.35 ms` MFG jitter).
  - **`Auto`:** Starts at `+2.5 ms`, gently tightens to `+1.5 ms` after sustained bubble-free frames, and relaxes immediately on any real hardware bubble (`inFlight == 0`) or VRR Cap activity (`vrrWaitMs >= 0.5 ms`).
  - **`Aggressive`:** `+0.5 ms` cushion for lowest possible input latency.
- Pre-input sleep uses thread-local `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)` + brief `YieldProcessor()` spin, while honoring any game-requested `maxFPS > 0`.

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
