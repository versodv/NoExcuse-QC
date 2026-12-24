# NoExcuse-QC (QueueCut)

**Snappier mouse feel, higher GPU usage, and smoother 3×–6× Multi-Frame Generation — without losing base FPS.**

> **Looking for technical deep-dive & engineering details?** See [ARCHITECTURE.md](./ARCHITECTURE.md).

---

## What is QueueCut?

When you play a DirectX 12 game with **Multi-Frame Generation (3×, 4×, 5×, 6×)**, your mouse can feel sluggish if frames pile up in the render queue.

Standard **AMD Radeon Anti-Lag 2** was built only for **2× Frame Generation**. When you run 3×–6× Frame Generation with Anti-Lag 2 enabled in-game, the driver's built-in pacing loop often misjudges the extra generated frames — causing:
- Lower GPU usage (e.g., 82–88% instead of 96–99%)
- Noticeable base FPS drops
- Uneven frame pacing and micro-stutters

**QueueCut** solves this automatically. Whenever a game has **Anti-Lag 2 enabled**, QueueCut steps in right before the game reads your mouse/keyboard input, trims the render queue cleanly for **2×–6×** Frame Generation, and protects your GPU utilization and base FPS at the same time.

If a game does **not** use Anti-Lag 2 (or you turn Anti-Lag 2 off in the game menu), QueueCut stays on **Standby** with **0.00 ms** overhead.

---

## Why Use QueueCut?

- **Responsive Mouse Feel even at 5×–6×:** Prevents frames from piling up ahead of the GPU, making camera movement feel noticeably tighter and more direct.
- **Protects GPU% & Base FPS:** Continuously watches your GPU load and render queue. The moment your GPU starts running dry, QueueCut backs off automatically so your GPU stays fed (95–99%).
- **Smooth Frame Pacing:** Smoothly ramps timing adjustments instead of making sudden frame-to-frame jumps, avoiding sawtooth jitter with Multi-Frame Generation.
- **VRR Cap Friendly:** Works hand-in-hand with Frame Generation VRR Caps so two limiters never fight each other.
- **Zero Setup Required:** Works out of the box inside **NoExcuse-FG** — just enable Anti-Lag 2 in your game's graphics settings.

---

## Modes

QueueCut appears as a single clean dropdown button at the bottom of the **`[Home]`** in-game overlay menu (and in the **OptiScaler** plugin tab). By default it starts in **`Auto`**; click it (or press **Enter**) to open the dropdown list and use the **Up/Down** keys or mouse to choose between **`Off`**, **`Auto`**, **`Conservative`**, and **`Aggressive`** at any time:

| Mode | Best For | Behavior |
| :--- | :--- | :--- |
| **`Auto`** *(Default)* | Everyone | Starts in **Conservative** posture to protect full GPU% and base FPS. When your GPU is steadily saturated, it gently tightens latency — and immediately backs off if GPU usage dips. |
| **`Conservative`** | Maximum FPS & GPU% | Prioritizes keeping GPU utilization at 96–99% with zero base FPS loss while still cutting excess render queue buildup. |
| **`Aggressive`** | Lowest Possible Input Lag | Targets the tightest possible render queue for the snappiest mouse response. |
| **`Off`** *(INI / OptiScaler)* | Native Comparison | Disables QueueCut and hands control directly back to standard AMD Anti-Lag 2. |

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
- [`ARCHITECTURE.md`](./ARCHITECTURE.md) — Engineering specification (Anti-Lag 2 vtable interception, `gameQueue` fence isolation, slew-rate limited JIT pacing, VRR coordination, and `Async=OFF` 4×–6× tuning).
- [`tests/test_queuecut.cpp`](./tests/test_queuecut.cpp) — Standalone DirectX 12 hardware verification test.
- [`LICENSE`](./LICENSE) — Source-Available (All Rights Reserved) license.

---

## License

**Source-Available — All Rights Reserved.** Copyright © 2026 **versodv**.  
You may read, audit, and compile the source code for personal, non-commercial use. Redistribution, re-uploading, copying into third-party projects, or commercial use without written permission is prohibited. See [LICENSE](./LICENSE) for full terms.
