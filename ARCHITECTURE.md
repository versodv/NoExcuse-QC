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

## 4. Hardware-Locked `inFlight <= 1` Fence Sync & Same-Thread JIT Lead

A critical flaw of naive CPU-to-submit low-latency timers (and of D3DKMT `gpuPct < 95.5%` gates) in modern DX12 games is that:
1. Main Thread (Frame `N` input) and Render Thread (Frame `N-1` submit) run asynchronously, so `tSubmit - tInput` measures a random cross-thread offset rather than true CPU work time.
2. Many fully GPU-bound DX12 engines report `88–94%` on D3DKMT due to internal command-buffer barriers — gating low-latency control behind `gpuPct >= 95.5%` accidentally disables QueueCut, letting `gameQueue` pile up 2–3 frames behind `Async=OFF` MLFG and causing `G0` scanout delays.

QueueCut eliminates both failure modes inside `onGameInputTick()`:

### 4.1 Hardware `inFlight <= 1` Fence Sync (`gameQueue`)
- Every real base frame submission signals `m_fence` on `gameQueue`.
- Right before input polling, whenever `inFlight > 1` (`submitted - completed > 1`), QueueCut waits on `m_fence` for `submitted - 1` via `SetEventOnCompletion` + `WaitForSingleObject`.
- Because Frame `submitted` is **still queued and executing on GPU**, waiting for `submitted - 1` guarantees:
  - **100% GPU feeding (zero base FPS loss)** regardless of D3DKMT GPU% readings (`88–99%`).
  - **Zero 2–3 frame backlog** so MFG `G0` completes immediately on GPU, keeping output pacing rock-steady (`~0.25–0.30 ms` jitter and high 1% Low).

### 4.2 Same-Thread Main-Loop JIT Lead (`Auto` & `Aggressive`)
- Active main-thread CPU time is measured strictly on the **same thread** (`tEnter(k) - tExit(k-1)`), completely eliminating cross-thread phase error.
- **`Conservative`:** Pure `inFlight <= 1` GPU fence sync (`0.00 ms` extra pre-input sleep) for maximum 1% Low, GPU%, and stability.
- **`Auto`:** Starts in `Conservative` posture (`0 ms` extra sleep); after 30+ consecutive bubble-free frames (`inFlight >= 1`, `starveStreak == 0`, `!vrrPacingActive`), smoothly adds up to `25%` of verified same-thread slack (slew-limited `+0.08 / -0.25 ms/frame`), and immediately backs off if a true hardware bubble (`inFlight == 0`) occurs.
- **`Aggressive`:** `inFlight <= 1` GPU fence sync + up to `50%` of same-thread slack above a `1.2 ms` margin (slew-limited `+0.12 / -0.30 ms/frame`) for minimum mouse latency.
- **VRR Cap Coordination & `maxFPS`:** Extra JIT sleep yields automatically when `vrrWaitMs >= 0.5 ms`, while honoring any game-requested `maxFPS > 0` via high-resolution `CreateWaitableTimerExW` + brief `YieldProcessor()` spin.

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
