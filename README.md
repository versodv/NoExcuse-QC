# NoExcuse-QC (QueueCut)

> **NoExcuse Ecosystem:** [NoExcuse Launcher](https://github.com/versodv/noexcuse-launcher) · [NoExcuse-FG (Auto / 2×-6× Frame Gen)](https://github.com/versodv/noexcuse-fg) · [NoExcuse-SR (FSR4+ / FSR4−)](https://github.com/versodv/noexcuse-sr) · **NoExcuse-QC (QueueCut)** · [Troubleshooting & FAQ](https://github.com/versodv/noexcuse-launcher/blob/main/docs/TROUBLESHOOTING.md)

**Automatic input-latency reduction for DirectX 12 games, built into [NoExcuse-FG](https://github.com/versodv/noexcuse-fg) with pre-input Reflex/PCL pacing, a 2-thread Bresenham phase clock, and smooth Adaptive (`1.0×-6.0×`) and `2×-6×` Frame Generation support.**

> **Want the engineering internals?** See [ARCHITECTURE.md](./ARCHITECTURE.md).

---

## What Is QueueCut?

In DirectX 12 games (especially with **Multi-Frame Generation**), mouse and keyboard input can feel floaty when extra frames pile up in the render queue before reaching your monitor.

**QueueCut** fixes this automatically in games that do **not** have native hardware **AMD Radeon Anti-Lag 2** or **NVIDIA Reflex** active. When a game exposes Reflex or Streamline PCL hooks (including via OptiScaler's `fakenvapi`), QueueCut binds directly to the game's pre-input simulation boundary so sleep happens right before input polling instead of post-`Present()`, while keeping GPU utilization, 1% Low FPS, and frame pacing smooth:

| Game Situation | What QueueCut Does |
| :--- | :--- |
| **Native AMD Anti-Lag 2 ON** | Automatically stays in passive standby (`NativeAL2`, `0.00 ms` overhead) so AMD's native low-latency pipeline runs untouched with zero conflict. Unlocks automatically if live AL2 ticks stop (no false locks from idle SwapChain PrivateData). |
| **Real Hardware NVIDIA Reflex ON** | Automatically yields in passive standby (`NativeReflex`, `0.00 ms` overhead) whenever genuine driver `nvapi64.dll` Reflex or OptiScaler `LowLatencyOutput=6` is active. |
| **Reflex / Streamline PCL Available (Non-Native / OptiScaler `fakenvapi`)** | Binds directly to `NvAPI_D3D_Sleep`, `sl.reflex`, or `sl.pcl` (`SIMULATION_START` fallback) for true pre-input pacing (`QC_PATH_REFLEX`). Uses a smooth 2-thread pace clock with a Bresenham sawtooth phase cushion on pipelined engines and spends `0.00 ms` sleeping inside `Present()`. |
| **Frame Generation ON (No Reflex / No Anti-Lag 2)** | Trims idle render-queue wait via asymmetric post-Present shift (`QC_PATH_PXY`) with Adaptive `1.0×-6.0×` Bresenham phase-buffer compensation. |
| **Frame Generation OFF / Direct SwapChain (No AL2 / No Reflex)** | Uses a `0%`-CPU kernel-event `ID3D12Fence` watcher (`QC_PATH_FENCE`) to clamp `inFlight <= 1` and hold a razor-thin GPU-start-anchored backlog cushion. |

---

## Key Features

- **Pre-Input Reflex & Streamline PCL Binding (`QC_PATH_REFLEX`):** Pure Win32 x64 inline detour engine (`include/noexcuse_reflex_hook.h`, zero external dependencies) hooks `NvAPI_D3D_Sleep`, `NvAPI_D3D_SetSleepMode`, `NvAPI_D3D_SetLatencyMarker`, `sl.reflex.dll`, and `sl.pcl.dll` even when late-loaded as an OptiScaler plugin.
- **Smooth 2-Thread Pace Clock & Bresenham Phase Cushion:** Separates Game Thread simulation timing from Render Thread `Present()` backpressure on multi-threaded engines (RE Engine, UE5, REDengine, etc.), preserving the exact fractional Adaptive MFG sawtooth cushion (`Q_i + phase_i * subDt = const`) to eliminate `Present` queue drift and frame-time spikes without starving the GPU.
- **Clean OptiScaler (`fakenvapi`) Takeover & Handback:** Takes over OptiScaler `fakenvapi` low-latency pacing (`auto` / `AL2` / `LatencyFleX` / `XeLL`), cooperates with `LowLatencyOutput=7` (FPS Limiter) via `hostSleepMs` deduction, yields to real NVIDIA Reflex (`LowLatencyOutput=6`), and replays the game's original `SetSleepMode` / `slReflexSetOptions` live if you switch QueueCut to `Off`.
- **Zero Conflict With Native Anti-Lag 2 & Real NVIDIA Reflex:** Uses a read-only passive observer on `IAmdExtAntiLagApi::UpdateAntiLagState` (never sends `eMode=2`, never alters `amdxc64.dll` behavior) and verifies live runtime ticks with an idle timeout (`60` real frames + `>= 1500 ms`). Includes an opt-in ESC/pause `0x20` dropout safeguard (`Al2PauseFix`).
- **VRR Cap Friendly:** Yields automatically whenever the Frame Generation VRR FPS cap is actively limiting frames (`vrrWaitMs >= 0.5 ms`) so limiters never fight each other.
- **Zero Setup:** Built right into **NoExcuse-FG** and enabled by default in **`Auto`** mode.

---

## Modes (`[Home]` Menu - Live Toggle)

Change **QueueCut** live in-game from the **`[Home]`** overlay (under `IMAGE & LATENCY`) or inside OptiScaler's **NoExcuse-FG** plugin tab:

| Mode | Best For | What It Does |
| :--- | :--- | :--- |
| **`Auto`** *(Default)* | Everyday play | Starts safely to protect FPS (`2.20 ms` Pxy / `1.20 ms` Fence), smoothly tightens input latency when frames are steady (`1.75 ms` Pxy / `0.55 ms` Fence), and backs off immediately on GPU dips or Presenter starvation. |
| **`Conservative`** | Maximum FPS & 1% Low | Keeps a wider safety margin (`2.10 ms` Pxy / `1.40 ms` Fence) to prioritize maximum GPU utilization and 1% Low stability while still trimming excess queue delay. |
| **`Aggressive`** | Lowest Possible Input Lag | Keeps the render queue as tight as possible (`1.20 ms` Pxy / `0.25 ms` Fence) for the snappiest mouse response. |
| **`Off`** | Disabled | Turns QueueCut off completely (`0.00 ms` intervention) and hands back any intercepted OptiScaler `fakenvapi` Reflex state immediately. |

---

## Verified Real-Game Results

*Pragmata (`RX 7800 XT`, `1440p`, `MLFG 6×`, `VRR Cap=OFF`, `HUDLess=YES`, no native Anti-Lag 2):*

| QueueCut Mode | Queue Delay Cut (`2×-6×`) | `6×` Base / Out FPS | `6×` 1% Low | `6×` Jitter | `6×` GPU% | Present Queue |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Off** *(Baseline)* | `0.00 ms` | `82.2` / `492.2 FPS` | `371.6 FPS` | `0.13 ms` | `96%` | `5.44 ms` |
| **Conservative** | `1.39 - 3.33 ms` | `82.0` / `489.1 FPS` | `351.7 FPS` | `0.17 ms` | `96%` | `4.31 ms` |
| **Auto** *(Default)* | `3.65 - 4.88 ms` | `87.1` / **`519.6 FPS`** | `348.4 FPS` | `0.15 ms` | `96%` | **`3.51 ms`** |
| **Aggressive** | **`6.25 - 7.57 ms`** | `81.3` / `486.2 FPS` | `312.1 FPS` | `0.19 ms` | `95%` | **`1.94 ms`** |

---

## Configuration (`rdna3_mlfg.ini`)

When bundled with **NoExcuse-FG**, QueueCut reads its settings from `rdna3_mlfg.ini`:

```ini
[Settings]
; QueueCut modes: Auto (default), Conservative, Aggressive, Off
QueueCut=Auto
; Pre-input Reflex / Streamline PCL binding: 1=Enabled (default), 0=Disabled (use Pxy/Fence only)
QueueCutReflex=1
```

You can also override both via environment variables for testing:
```powershell
$env:MLFG_QUEUECUT = "Auto"       # Off | Auto | Conservative | Aggressive
$env:MLFG_QUEUECUT_REFLEX = "1"   # 1 | 0
```

---

## Repository Layout

- [`include/noexcuse_qc.h`](./include/noexcuse_qc.h) - Header-only C++17 QueueCut controller (`NativeAL2`, `NativeReflex`, `Reflex`, `Pxy`, and `Fence` paths).
- [`include/noexcuse_reflex_hook.h`](./include/noexcuse_reflex_hook.h) - Zero-dependency x64 inline detour & dual-layer NVAPI / Streamline PCL hook engine.
- [`ARCHITECTURE.md`](./ARCHITECTURE.md) - Technical specification (passive observers, pre-input Reflex/PCL binding, 2-thread Bresenham phase cushion, `Pxy` & `Fence` routing, and VRR coordination).
- [`tests/test_queuecut.cpp`](./tests/test_queuecut.cpp) - Standalone DirectX 12 hardware & Reflex detour verification suite.
- [`LICENSE`](./LICENSE) - Source-Available (All Rights Reserved) license.

---

## License

**Source-Available - All Rights Reserved.** Copyright © 2026 **versodv**.  
You may read, audit, and compile the source code for personal, non-commercial use. Redistribution, re-uploading, copying into third-party projects, or commercial use without written permission is prohibited. See [LICENSE](./LICENSE) for full terms.
