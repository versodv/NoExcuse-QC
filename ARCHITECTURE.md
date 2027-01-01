# NoExcuse-QC (QueueCut) - Technical Architecture

This document describes the architecture, DirectX 12 synchronization model, passive AMD Anti-Lag 2 and NVIDIA Reflex observers, pre-input Reflex/Streamline PCL detour layer, 2-thread Bresenham phase controller, and closed-loop fallback paths of **QueueCut** (shipped inside **NoExcuse-FG** as `src/noexcuse_qc.h` and `src/noexcuse_reflex_hook.h`, with the standalone headers in [`include/noexcuse_qc.h`](./include/noexcuse_qc.h) and [`include/noexcuse_reflex_hook.h`](./include/noexcuse_reflex_hook.h)).

---

## 1. Design Goal & Routing Topology

In DirectX 12 games that do **not** run native hardware AMD Radeon Anti-Lag 2 or native hardware NVIDIA Reflex, rendered frames can queue ahead of swapchain presentation, adding several milliseconds of input-to-photon latency (especially under `2×-6×` or Fractional Adaptive `1.0×-6.0×` Multi-Frame Generation).

**QueueCut** eliminates excess render-queue buildup while enforcing an absolute **zero-conflict policy** against native hardware low-latency pipelines:

```mermaid
flowchart LR
    Game["DX12 Game Loop"] --> Obs["Passive Observers<br/>(AL2 vtable[3] + System32 nvapi64)"]
    Obs -->|"Live Native AL2"| AL2["QC_PATH_NATIVE_AL2<br/>Passive Standby (0.00 ms)<br/>amdxc64.dll untouched"]
    Obs -->|"Real Hardware NV Reflex"| NV["QC_PATH_NATIVE_REFLEX<br/>Passive Standby (0.00 ms)<br/>System32 nvapi64 untouched"]
    Obs -->|"No Native HW LL +<br/>Reflex / PCL Hook Active"| Reflex["QC_PATH_REFLEX<br/>Pre-Input Reflex/PCL Binding<br/>2-Thread Smooth Pace Clock +<br/>Bresenham Phase Cushion"]
    Obs -->|"No Native HW LL +<br/>FFX-SC FG ON"| Pxy["QC_PATH_PXY<br/>Post-Present Asymmetric Pxy-Shift<br/>+ Bresenham Phase Compensation"]
    Obs -->|"No Native HW LL +<br/>Direct-SC / FG OFF"| Fence["QC_PATH_FENCE<br/>0%-CPU Kernel-Event ID3D12Fence Watcher<br/>(inFlight <= 1 + Backlog Controller)"]
    VRR["MFG VRR Cap Gate<br/>(vrrWait >= 0.5 ms)"] --> Reflex
    VRR --> Pxy
    VRR --> Fence
```

---

## 2. Passive Hardware Low-Latency Observers (`NativeAL2` & `NativeReflex`)

### 2.1 Passive AMD Anti-Lag 2 Observer (`QC_PATH_NATIVE_AL2`)
- **Read-Only Observation:** QueueCut hooks `IAmdExtAntiLagApi::UpdateAntiLagState` (`vtable[3]`, IID `{44085fbe-e839-40c5-bf38-0ebc5ab4d0a6}`) and inspects SwapChain PrivateData (`{5083AE5B-8070-4FCA-8EE5-3582DD367D13}`) strictly as a passive observer (`v1.eMode == 1`, `nullptr`, or `v2` `kFlagInputIdx`/`kFlagEndOfFrame` ticks).
- **Zero Driver Interference:** QueueCut **never** sends `eMode = 2`, never swallows input ticks, and never alters `amdxc64.dll` behavior.
- **Live Tick Verification & Idle Timeout:** When the native `amdxc64.dll` observer hook is attached, stale SwapChain PrivateData alone (such as OptiScaler `LowLatencyOutput=7` FPS Limiter) does **not** falsely lock QueueCut. If live AL2 ticks stop for `>= 60` presented real frames AND `>= 1500 ms` (for example, a live switch away from Anti-Lag 2 without an explicit `eMode = 2` call), QueueCut automatically unlocks; loading screens (`< 60` frames) and pause menus that keep sending `UpdateAntiLagState(nullptr)` never trigger false unlocks.
- **ESC / Pause `0x20` Dropout Safeguard (`Al2PauseFix`):** Some titles stop sending `v2` `kFlagEndOfFrame` (`0x20`) in pause menus while continuing `nullptr` ticks, causing `amdxc64.dll` Delag to stall (~26 ms/frame). `evaluateAl2EndOfFrameDropout` applies a strict multi-signal gate (native AL2 active, `maxFPS == 0`, FG ON, GPU `< 60%` to arm, `0x20` absent `>= 300 ms`, `nullptr` sleep `>= 8 ms` and `> 75%` of frame time, `Present < 1 ms`, 15 consecutive frames) before injecting a safe `0x20` fallback via `callOriginal`, and yields immediately on the first game `0x20` or `v1` call.

### 2.2 Real Hardware NVIDIA Reflex Detection (`QC_PATH_NATIVE_REFLEX`)
- `ReflexHookManager::isRealSystem32Nvapi` verifies whether `nvapi64.dll` resides under `System32` or `DriverStore` on an NVIDIA GPU (or whether OptiScaler reports `LowLatencyOutput == 6`).
- Whenever real hardware NVIDIA Reflex is enabled, QueueCut routes to `QC_PATH_NATIVE_REFLEX` (`0.00 ms` intervention), never modifies `bLowLatencyMode`, and locks its HUD indicator to `Reflex Active`.

---

## 3. Pre-Input Reflex / Streamline PCL Binding (`QC_PATH_REFLEX`)

When neither native AMD Anti-Lag 2 nor real hardware NVIDIA Reflex is active, and `QueueCutReflex=1` (default), QueueCut binds directly to the game's simulation/input boundary via [`include/noexcuse_reflex_hook.h`](./include/noexcuse_reflex_hook.h):

### 3.1 Zero-Dependency x64 Inline Detour Engine
- **Pure Win32 Implementation:** Uses `VirtualQuery`, `VirtualAlloc`, `VirtualProtect`, and `FlushInstructionCache` with no external hook library (MinHook/Detours-free).
- **Near Relay + RIP Relocation:** Allocates an executable page within `+/-1.75 GB` of the target function to place a minimal 5-byte `E9 rel32` patch (with 14-byte `FF 25` fallback only when safe), decoding full x64 instructions and relocating RIP-relative `ModRM` displacements and `rel32` branches (`E8`, `E9`, `0F 8x`). Refuses to patch unrecognized opcodes or short-branch-crossing prologues, and restores exact original bytes on `shutdown()`.
- **Dual-Layer Targets (Late-Load Safe):**
  - **Layer 1 (NVAPI / OptiScaler `fakenvapi`):** `nvapi_QueryInterface(0x852CD1D2)` (`NvAPI_D3D_Sleep`), `0xAC1CA9E0` (`NvAPI_D3D_SetSleepMode`), and `0xD9984C05` (`NvAPI_D3D_SetLatencyMarker`).
  - **Layer 2 (NVIDIA Streamline):** `sl.reflex.dll!slGetPluginFunction("slReflexSleep" / "slReflexSetOptions")` and `sl.pcl.dll!slGetPluginFunction("slPCLSetMarker")`.
- **Nested Call Deduplication & Fallbacks:**
  - Thread-local `tls_sleepDepth` suppresses nested Streamline -> NVAPI sleep double-execution.
  - **PCL-Only Fallback:** Titles that emit `SIMULATION_START` (`markerType == 0`) without calling `Sleep()` are paced right before `SIMULATION_START` so simulation latency bars never inflate.
  - **Silence Timeout:** If Reflex/PCL ticks stop for `>= 3` real frames AND `>= 500 ms` (e.g., user disables Reflex in-game), QueueCut falls back cleanly to `QC_PATH_PXY` or `QC_PATH_FENCE`.

### 3.2 OptiScaler `fakenvapi` Takeover, Mode 7 Cooperation & Live Handback
- **Clean Takeover:** Under OptiScaler (`LowLatencyOutput` set to `auto`, `AL2`, `LatencyFleX`, or `XeLL`), QueueCut disarms the host `fakenvapi` low-latency flag (`bLowLatencyMode = 0` / `sl::ReflexOptions::mode = 0`) and swallows host `Sleep()` while honoring OptiScaler `FramerateLimit` and `minimumIntervalUs` caps.
- **Mode 7 (`LowLatencyOutput=7`, FPS Limiter):** Calls the original host `Sleep()`, measures `hostSleepMs`, and subtracts it from QueueCut's sleep budget so native FPS limiting stays intact.
- **Instant Handback:** Switching QueueCut to `Off` (or shutting down) immediately replays the game's saved original `NV_SET_SLEEP_MODE_PARAMS` / `sl::ReflexOptions` to the host.

### 3.3 2-Thread Smooth Pace Clock & Bresenham Phase Cushion
Many modern DX12 engines (RE Engine, UE5, REDengine) execute Reflex `Sleep()` on a dedicated **Game / Simulation Thread (GT)** separate from the **Render / Present Thread (RT)**:
- **Thread-Role Separation:** QueueCut detects `m_reflexTid != m_presentTid`. On 2-thread engines, `getShiftedPresentMs()` and `consumeLastReflexSleepMs()` return `0.0`, preventing parallel GT sleep from contaminating RT `emaGameEngineMs` or Adaptive FG `effBaseMs` throttling.
- **Flow-Anchored Smooth Clock:** GT wakes at `m_reflexPrevWakeQpc + T_clk + deltaPhaseMs`, where `T_clk` tracks the true end-to-end flowing period `periodMs` (covering both `gameQueue` and separate `presentQueue` MLFG). Because GT does not anchor to raw `t_exit` of each `Present()`, it is immune to `K=2` vs `K=3` burst exit jumps and integrator windup.
- **Bresenham Sawtooth Phase Cushion:** Under Fractional Adaptive MFG (`1.02 < R < 5.995`), `FFX-SC` Presenter backpressure lags `Dispatch(K, phase)` by 2 frames and follows the exact Bresenham invariant `Q_i + phase_i * subDt = const`. QueueCut tracks a 2-frame delayed `(K, phase)` ring to compute the mandatory sawtooth cushion:
  - `kPhaseBufMs = (1.0 - effPhase) * subDt` during fractional sawtooth ratios.
  - Near integer ratios (`m_pxyZeroPhaseStreak >= 2` consecutive `phase == 0.0`), constant-`K` snapping is detected and `kPhaseBufMs = 0.0` so no artificial `+subDt` target is invented.
- **Hardware `inFlight <= 1` Clamp & Early Wake:** Signals a lightweight `ID3D12Fence` on `gameQueue` (`< 5 us`) to enforce `inFlight <= 1` before sleeping and wakes GT early if RT submits a new frame that the GPU already completes (protecting sudden scene speedups from starvation).
- **Symmetric Cushion Recovery & Starvation Backoff:** Genuine Presenter starvation (`r2gExcessMs > 0.35 ms`), GPU bubbles (`inFlight == 0`), or eroded sawtooth cushion immediately apply negative `deltaPhaseMs`, while healthy excess `Present` backlog trims smoothly (`<= +0.30..+0.55 ms/frame`).

---

## 4. Fallback Control Paths & VRR Gate

### 4.1 `QC_PATH_PXY` - Post-Present Asymmetric Queue Shift (FFX-SC + FG ON)
When Reflex/PCL hooks are absent and FFX Frame Generation SwapChain is active:
- Measures blocking proxy wait (`origProxyMs`) inside `origProxyPresent`, subtracts the Bresenham phase cushion (`kPhaseBufMs`), and shifts excess wait immediately after `Present()` (right before next-frame input polling).
- **Asymmetric Slew-Rate Control:** Collapses quickly on GPU utilization dips, repeated underflows, or single-frame hitches, while ramping upward gently only after warmup when GPU saturation is confirmed.
- **Base `targetPxyMs` Floors (plus dynamic CPU-jitter term):**
  - `Conservative`: `2.10 ms` (`2.00 ms` with sawtooth cushion)
  - `Auto`: starts at `2.20 ms`, gently tightens toward `1.75 ms` after 24 healthy GPU-bound frames, relaxes up to `3.50 ms` on underflow or starvation
  - `Aggressive`: `1.20 ms`

### 4.2 `QC_PATH_FENCE` - 0%-CPU Event-Driven GPU Fence Controller (Direct-SC or FG OFF)
When running on a Direct SwapChain or with Frame Generation disabled (without Reflex):
- **`gameQueue` Fence Isolation:** Signals a lightweight `ID3D12Fence` strictly on the game's Graphics Queue (`scGameQueue` / `directGameQueue`).
- **0%-CPU Kernel-Event Watcher (`gpuFenceWatcherProc`):** Waits on `ID3D12Fence::SetEventOnCompletion` to measure true GPU execution duration (excluding idle bubbles) and zero-frame-lag hardware queue wait (`tGpuDone(k-1) - tSubmit(k)`).
- **`inFlight <= 1` Clamp + GPU-Start-Anchored Wakeup:** Schedules wakeup relative to live `tGpuStart(k) = max(tGpuDone(k-1), tSubmit(k))` with an early-wake interrupt if the GPU finishes early (`Conservative: +1.40 ms`, `Auto: +1.20 ms -> +0.55 ms`, `Aggressive: +0.25 ms`).

### 4.3 VRR Cap Coordination Gate
Whenever the host Frame Generation VRR Cap is actively pacing frames (`vrrWaitMs >= 0.5 ms`), QueueCut yields automatically across `QC_PATH_REFLEX`, `QC_PATH_PXY`, and `QC_PATH_FENCE` so two frame limiters never compete.

---

## 5. Thread Safety & Concurrency Model

- **Lock-Free Hot Path:** Live state and telemetry (`liveActive`, `activePath`, `liveRenderLatencyMs`, `liveSleepMs`, `liveEmaSleepMs`, `liveInFlight`, `autoEffectiveProfile`, `starveCount`, `reflexLive`, `reflexOverridingOpti`, `realNvidiaReflexActive`) use `std::atomic` so overlays and telemetry threads never contend with Game or Render threads.
- **High-Resolution Wait:** Uses thread-local `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)` with a `0.25 ms` `YieldProcessor()` tail spin and exact `targetQpc` anchoring (within `1.2 ms`) to avoid OS timer drift.

---

## 6. Verification

Build and run the standalone DX12 hardware & Reflex detour verification suite (`tests/test_queuecut.cpp`) with MinGW-w64:

```powershell
g++ -O2 -std=c++17 -Iinclude tests/test_queuecut.cpp -o build/test_queuecut.exe -ld3d12 -ldxgi
.\build\test_queuecut.exe
```
