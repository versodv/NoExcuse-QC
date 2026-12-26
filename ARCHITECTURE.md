# NoExcuse-QC (QueueCut) — Technical Architecture

This document describes the architecture, DirectX 12 synchronization model, passive AMD Anti-Lag 2 observer protocol, and closed-loop control paths of **QueueCut** (shipped inside **NoExcuse-FG** as `src/noexcuse_qc.h`, with the standalone reference header in [`include/noexcuse_qc.h`](./include/noexcuse_qc.h)).

---

## 1. Design Goal & Zero-Conflict Policy

In DirectX 12 games that do **not** integrate native AMD Radeon Anti-Lag 2, rendered frames can queue ahead of swapchain presentation, adding several milliseconds of input-to-photon latency — especially under `2×–6×` or Adaptive (`1.0×–6.0×`) Multi-Frame Generation.

**QueueCut** reduces this render-queue buildup strictly when native Anti-Lag 2 is **absent**, while guaranteeing **zero interference** whenever native Anti-Lag 2 is active:

```mermaid
flowchart LR
    Game["DX12 Game Loop"] --> Probe["Passive AL2 Observer<br/>(SwapChain PrivateData + vtable[3] read-only)"]
    Probe -->|"Native AL2 Active"| AL2["QC_PATH_NATIVE_AL2<br/>Passive Standby (0.00 ms)<br/>amdxc64.dll untouched"]
    Probe -->|"AL2 Absent + FFX-SC FG ON"| Pxy["QC_PATH_PXY<br/>Post-Present Asymmetric Pxy-Shift<br/>+ Adaptive per-K Zero-Mean Centering"]
    Probe -->|"AL2 Absent + Direct-SC / FG OFF"| Fence["QC_PATH_FENCE<br/>0%-CPU Kernel-Event ID3D12Fence Watcher<br/>(inFlight <= 1 + Backlog Controller)"]
    VRR["MFG VRR Cap Gate<br/>(vrrWait >= 0.5 ms)"] --> Pxy
    VRR --> Fence
```

---

## 2. Passive AMD Anti-Lag 2 Observer (`QC_PATH_NATIVE_AL2`)

- **Read-Only Observation:** QueueCut hooks `IAmdExtAntiLagApi::UpdateAntiLagState` (`vtable[3]`, IID `{44085fbe-e839-40c5-bf38-0ebc5ab4d0a6}`) and inspects SwapChain PrivateData (`{5083AE5B-8070-4FCA-8EE5-3582DD367D13}`) **strictly as a passive observer** to detect whether the game (or an external wrapper such as OptiScaler / FakeNVAPI) has Anti-Lag 2 active (`v1.eMode == 1`, `nullptr` or `v2` ticks).
- **Zero Driver Interference:** QueueCut **never** sends `eMode = 2`, never swallows input ticks, and never modifies `amdxc64.dll` behavior.
- **Automatic Standby:** The moment native Anti-Lag 2 activity is observed, QueueCut routes to `QC_PATH_NATIVE_AL2` (`0.00 ms` intervention) and locks its HUD control to `NativeAL2` across all swapchain paths (FFX-SC Sync/Async, Direct-SC, and FG=OFF).

---

## 3. Active Control Paths (When Anti-Lag 2 Is Absent)

### 3.1 `QC_PATH_PXY` — Post-Present Asymmetric Queue Shift (FFX-SC + FG ON)
When AMD's FFX Frame Generation SwapChain is active without native Anti-Lag 2:
- Measures the blocking proxy wait (`pxy`) inside `origProxyPresent` and shifts wasted wait time immediately after `Present()` (right ahead of next-frame input polling) using `targetShift = pxy - margin`.
- **Asymmetric Slew-Rate Control:** Backs off immediately on GPU utilization dips or queue underflows while ramping back up gently, avoiding sawtooth jitter across `2×–6×` MFG bursts.
- **Adaptive FG Per-`K` Zero-Mean Compensation:** Under Fractional Adaptive FG (`1.0×–6.0×`), alternating `K=2 ↔ K=3` sub-frame bursts naturally vary `pxy` per burst size. QueueCut tracks recency-weighted per-`K` `pxy` baselines (`<= 24` frames) and applies zero-mean centering so mode transitions never trigger false starvation or `slp → 0` collapses.
- **Margins:**
  - `Conservative`: `3.20 ms` cushion (max GPU% & 1% Low)
  - `Auto`: starts at `2.60 ms`, smoothly tightens to `1.80 ms` when steady, backs off immediately on dips
  - `Aggressive`: `1.20 ms` cushion (lowest input latency)

### 3.2 `QC_PATH_FENCE` — 0%-CPU Event-Driven GPU Fence Controller (Direct-SC or FG OFF)
When running on a Direct SwapChain or with Frame Generation disabled:
- **`gameQueue` Fence Isolation:** Signals a lightweight `ID3D12Fence` strictly on the game's own Graphics Queue (`scGameQueue` / `directGameQueue`, never AMD's Presenter Queue).
- **0%-CPU Kernel-Event Watcher (`gpuFenceWatcherProc`):** A dedicated thread waits on `ID3D12Fence::SetEventOnCompletion`, waking on exact hardware GPU completion to measure `T_gpu_period` and `T_in_gpu_queue` with zero polling overhead.
- **`inFlight <= 1` Clamp + Backlog Margin:** Clamps queued work before input polling to prevent multi-frame backlogs while maintaining a GPU-start-anchored cushion (`Conservative: +1.40 ms`, `Auto: +1.20 ms → +0.55 ms`, `Aggressive: +0.25 ms`).

### 3.3 VRR Cap Coordination Gate
Whenever the host Frame Generation VRR Cap is actively pacing frames (`vrrWaitMs >= 0.5 ms`), QueueCut yields automatically so two independent frame limiters never compete or induce beat-frequency stutter.

---

## 4. Thread Safety & Concurrency Model

- **Lock-Free Hot Path:** All live telemetry (`liveActive`, `activePath`, `liveRenderLatencyMs`, `liveSleepMs`, `liveInFlight`, `autoEffectiveProfile`, `starveCount`) uses `std::atomic` so overlays and telemetry threads never contend with the render or input thread.
- **High-Resolution Wait:** Pre-input pacing uses thread-local `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)` with a short `YieldProcessor()` tail spin.

---

## 5. Verification

Build and run the standalone DX12 hardware test (`tests/test_queuecut.cpp`) with MinGW-w64:

```powershell
g++ -O2 -std=c++17 -Iinclude tests/test_queuecut.cpp -o build/test_queuecut.exe -ld3d12 -ldxgi
.\build\test_queuecut.exe
```
