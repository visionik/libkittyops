# libkittyops

High-performance, dependency-free **C99** pixel & protocol kernel for the [Kitty Graphics Protocol](https://sw.kovidgoyal.net/kitty/graphics-protocol/), shared by [`sdl-kitty`](https://github.com/visionik/sdl-kitty) and [`pixcell`](https://github.com/visionik/pixcell).

## Features
- **SIMD multi-rect tile diff** (`ARM64 NEON` 32px + runtime-dispatched `x86_64 AVX2`/`SSSE3` clean-tile fast paths with exact 1px X-trimming + 6-worker 1080p bands + fused `XRGB8888`/`ARGB8888 → RGB24`/`RGBA32`).
- **Coalesce with dead-area bloat guard** (merges nearby rects without inflating pillarboxed games + corner HUDs).
- **Scroll detection + ROI-scoped `a=c` frame compose** (`~20–50 µs` row/column-hash scroll matcher with sparse-canvas mismatch-reduction acceptance for dark/light charts and TUIs + `kops_diff_shifted_rects_roi` sub-region shifted diff → copies stationary chrome unshifted and shifts only the scrolling ROI inside terminal RAM, sending `a=f` solely for the newly exposed edge strip + moving sprites).
- **Hybrid parallel compression:** `libdeflate` for small/medium rects (`< 224 KB`) + zero-copy strided multi-slice parallel `zlib` / `zlib-ng` / `ISA-L` (`>= 224 KB`, up to 24 slices) + parallel multi-rect worker with `>= 256 KB` large-rect guard.
- **Kitty APC framing:** `a=t`, `a=T`, `a=f`, `a=c`, `a=a`, `a=p` (`U=1` virtual placements), `a=d`, `max_escape_bytes` chunking (omitting `m=0` on single-chunk for Rex compatibility), and POSIX `t=s` shared memory.
- **Thin Python binding** (`python/kittyops`) for optional `pixcell[fast]` acceleration.

## Build, Test & Benchmark

```bash
make check   # Build C99 library + run C and Python unit tests
make bench   # Run 1920x1080 diff, scroll-compose, and compression benchmarks
```

See [docs/architecture.md](docs/architecture.md) for API details and `sdl-kitty` / `pixcell` integration notes.
