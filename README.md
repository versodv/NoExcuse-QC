# NoExcuse-QC (QueueCut)

> **NoExcuse Ecosystem:** [NoExcuse Launcher](https://github.com/versodv/noexcuse-launcher) · [NoExcuse-FG (Auto / 2×–6× Frame Gen)](https://github.com/versodv/noexcuse-fg) · [NoExcuse-SR (FSR4+ / FSR4−)](https://github.com/versodv/noexcuse-sr) · **NoExcuse-QC (QueueCut)** · [Troubleshooting & FAQ](https://github.com/versodv/noexcuse-launcher/blob/main/docs/TROUBLESHOOTING.md)

**Automatic input-latency reduction for DirectX 12 games — built into [NoExcuse-FG](https://github.com/versodv/noexcuse-fg) for smooth Adaptive (`1.0×–6.0×`) and `2×–6×` Frame Generation.**

> **Want the engineering internals?** See [ARCHITECTURE.md](./ARCHITECTURE.md).

---

## What Is QueueCut?

In DirectX 12 games (especially with **Multi-Frame Generation**), mouse and keyboard input can feel floaty when extra frames pile up in the render queue before reaching your monitor.

**QueueCut** fixes this automatically in games that do **not** have native **AMD Radeon Anti-Lag 2** active. It trims excess queue buildup right before the game reads your mouse/keyboard input — while keeping your GPU utilization, 1% Low FPS, and frame pacing smooth:

| Game Situation | What QueueCut Does |
| :--- | :--- |
| **Game has Native Anti-Lag 2 ON** | Automatically stays in passive standby (`NativeAL2`, `0.00 ms` overhead) so AMD's native low-latency pipeline runs untouched with zero conflict. |
| **Frame Generation ON (No Anti-Lag 2)** | Trims idle queue wait right before input polling and adapts smoothly across both fixed `2×–6×` and Adaptive `1.0×–6.0×` Frame Generation. |
| **Frame Generation OFF / Direct SwapChain (No Anti-Lag 2)** | Caps queued GPU frames cleanly so input stays responsive without hurting GPU usage. |

---

## Key Features

- **Snappier Input Feel:** Cuts excess render-queue delay in DX12 games without native low-latency support.
- **Zero Conflict With Anti-Lag 2:** Detects native AMD Anti-Lag 2 automatically and steps aside completely (`0.00 ms` overhead).
- **Protects FPS & GPU Usage:** Watches GPU load continuously and backs off immediately if GPU headroom dips, keeping GPU usage and 1% Low FPS high.
- **VRR Cap Friendly:** Yields automatically whenever your VRR FPS cap is actively limiting frames so limiters never fight each other.
- **Zero Setup:** Built right into **NoExcuse-FG** and enabled by default in **`Auto`** mode.

---

## Modes (`[Home]` Menu — Live Toggle)

Change **QueueCut** live in-game from the **`[Home]`** overlay (under `IMAGE & LATENCY`) or inside OptiScaler's **NoExcuse-FG** plugin tab:

| Mode | Best For | What It Does |
| :--- | :--- | :--- |
| **`Auto`** *(Default)* | Everyday play | Starts safely to protect FPS, smoothly tightens input latency when frames are steady, and backs off immediately on GPU dips. |
| **`Conservative`** | Maximum FPS & 1% Low | Keeps a wider safety margin to prioritize maximum GPU utilization and 1% Low stability while still trimming excess queue delay. |
| **`Aggressive`** | Lowest Possible Input Lag | Keeps the render queue as tight as possible for the snappiest mouse response. |
| **`Off`** | Disabled | Turns QueueCut off completely (`0.00 ms` intervention). |

---

## Verified Real-Game Results

*Pragmata (`RX 7800 XT`, `1440p`, `MLFG 6×`, `VRR Cap=OFF`, `HUDLess=YES`, no native Anti-Lag 2):*

| QueueCut Mode | Queue Delay Cut (`2×–6×`) | `6×` Base / Out FPS | `6×` 1% Low | `6×` Jitter | `6×` GPU% | Present Queue |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Off** *(Baseline)* | `0.00 ms` | `82.2` / `492.2 FPS` | `371.6 FPS` | `0.13 ms` | `96%` | `5.44 ms` |
| **Conservative** | `1.39 – 3.33 ms` | `82.0` / `489.1 FPS` | `351.7 FPS` | `0.17 ms` | `96%` | `4.31 ms` |
| **Auto** *(Default)* | `3.65 – 4.88 ms` | `87.1` / **`519.6 FPS`** | `348.4 FPS` | `0.15 ms` | `96%` | **`3.51 ms`** |
| **Aggressive** | **`6.25 – 7.57 ms`** | `81.3` / `486.2 FPS` | `312.1 FPS` | `0.19 ms` | `95%` | **`1.94 ms`** |

---

## Configuration (`rdna3_mlfg.ini`)

When bundled with **NoExcuse-FG**, QueueCut saves its setting in `rdna3_mlfg.ini`:

```ini
[Settings]
; QueueCut modes: Auto (default), Conservative, Aggressive, Off
QueueCut=Auto
```

You can also override it via environment variable for testing:
```powershell
$env:MLFG_QUEUECUT = "Auto" # Off | Auto | Conservative | Aggressive
```

---

## Repository Layout

- [`include/noexcuse_qc.h`](./include/noexcuse_qc.h) — Single-header C++17 implementation of QueueCut.
- [`ARCHITECTURE.md`](./ARCHITECTURE.md) — Technical specification (passive Anti-Lag 2 observer, `Pxy` & `Fence` routing, Adaptive FG `K`-compensation, and VRR coordination).
- [`tests/test_queuecut.cpp`](./tests/test_queuecut.cpp) — Standalone DirectX 12 hardware verification test.
- [`LICENSE`](./LICENSE) — Source-Available (All Rights Reserved) license.

---

## License

**Source-Available — All Rights Reserved.** Copyright © 2026 **versodv**.  
You may read, audit, and compile the source code for personal, non-commercial use. Redistribution, re-uploading, copying into third-party projects, or commercial use without written permission is prohibited. See [LICENSE](./LICENSE) for full terms.
