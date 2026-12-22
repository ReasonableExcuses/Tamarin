# Tamarin 2D Physics Sandbox

Real-time interactive 2D physics sandbox built with **Raylib 5.5**, **zero `unsafe`**, flat **SoA** memory buffers, a counting-sort uniform spatial grid, and a double-buffered `parallel for` solver whose disjoint writes are verified at compile time.

## Features
- **Thousands of bodies** (`1K`, `2K`, `4K`, `8K` presets; right-drag to spawn up to `8,192`) in a single pre-allocated ~740 KB pool with zero per-frame heap allocations.
- **Draggable objects**: left-drag any of the 3 heavy bumper spheres (with release momentum) or grab any dynamic body with a damped spring tether.
- **Collision visualization**: live contact points & normal vectors (`C`), spatial-hash grid density heatmap (`G`), velocity vectors (`V`), and `Speed` / `Thread` / `Mat` color modes (`M`).
- **Live performance stats**: FPS, frame time with rolling 120-frame sparkline, `Grid` / `Solve (par)` / `Render` breakdowns, contacts, broadphase checks, and pool memory usage.
- **Adjustable thread counts**: live `1`, `2`, `4`, `8`, `MAX`, `-`, `+` controls backed by `tamarin_concurrency_set_num_threads` (no OS thread respawn), plus an in-app **`Bench 1T vs NT [B]`** comparison.
- **3 scenes**: **Cascade** (bumpers + spinning paddles), **Dam** (dense fluid-like collapse), and **Orbital** (central gravity well).

## Controls
| Input | Action |
| :--- | :--- |
| Left-drag | Grab dynamic body (spring) or heavy bumper sphere |
| Right-drag | Spawn stream of dynamic bodies |
| Middle-drag / `E` | Radial impulse blast at cursor |
| `1` / `2` / `3` / `4` | Set body count (`1K` / `2K` / `4K` / `8K`) |
| `[` / `]` or `-` / `=` | Decrease / increase active worker threads |
| `C` / `G` / `V` | Toggle contacts / spatial grid / velocity vectors |
| `M` | Cycle color mode (`Speed` / `Thread` / `Mat`) |
| `S` / `W` / `R` / `Space` | Cycle scene / toggle gravity / reset / pause |
| `B` | Run quick 1T vs current-thread timing comparison |

## Measured Scaling (Windows 11, AMD64, 120 frames × 2 substeps/frame)

| Threads | 4,000 bodies (`solve_ms`/frame) | 8,000 bodies (`solve_ms`/frame) |
| :---: | :---: | :---: |
| `1` | `2.012 ms` (`245.22 ms` total) | `4.652 ms` (`565.77 ms` total) |
| `2` | `1.193 ms` (1.69×) | `2.921 ms` (1.59×) |
| `4` | `0.644 ms` (3.12×) | `1.517 ms` (3.07×) |
| `8` | `0.363 ms` (5.54×) | `0.813 ms` (5.72×) |
| `16` | **`0.250 ms`** (8.05×, `36.95 ms` total) | **`0.500 ms`** (9.30×, `71.29 ms` total) |

Determinism verified across all thread counts (`4K`: `contacts=7647 checks=162354`; `8K`: `contacts=18795 checks=535214`; `finite_ok=1`; `676 KB` pre-allocated SoA arena via `std.collections.vec::Vec`, zero `unsafe`, zero per-frame heap allocations).

## Build & Run

```bash
cd examples/physics_sandbox
troop run --release
```

Headless and console-only verification modes:
```bash
# Hidden Raylib window render check (10 frames, 2000 bodies)
troop run --release -- --headless 10 2000

# Console-only physics & thread-scaling check (steps, bodies, threads)
./bin/physics_sandbox --sim-only 60 8000 1
./bin/physics_sandbox --sim-only 60 8000 8
```
