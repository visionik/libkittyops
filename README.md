# libkittyops

High-performance, dependency-free **C99** pixel & protocol kernel for the [Kitty Graphics Protocol](https://sw.kovidgoyal.net/kitty/graphics-protocol/), shared by [`sdl-kitty`](https://github.com/visionik/sdl-kitty) and [`pixcell`](https://github.com/visionik/pixcell).

## Features
- **SIMD multi-rect tile diff** (`ARM64 NEON` 32px + runtime-dispatched `x86_64 AVX2`/`SSSE3` clean-tile fast paths with exact 1px X-trimming + 6-worker 1080p bands + fused `XRGB8888`/`ARGB8888 → RGB24`/`RGBA32`).
- **Coalesce with dead-area bloat guard** (merges nearby rects without inflating pillarboxed games + corner HUDs).
- **Scroll detection + ROI-scoped & single-frame `a=c` compose** (`~20–50 µs` row/column-hash scroll matcher with sparse-canvas mismatch-reduction acceptance + `kops_diff_shifted_rects_roi` sub-region shifted diff + single-frame disjoint-strip `a=c` for storage-capped terminals).
- **Placement-repositioned scroll-stripe layer (`kops_stripe_layer` / `kittyops.StripeLayer`)** — `128 px` document/viewport stripes uploaded on demand via `a=t` and repositioned with cropped/sub-cell `a=p` placements + LRU off-screen caching (`keep_screens` / `hidden_budget_bytes`) for 0-byte scroll-back.
- **Z-stacked `a=T` patch fallback (`KOPS_MODE_Z_PATCH`)** — stateful patch-ID reuse, compaction, and budget flattening for terminals without `a=f` frame edits.
- **Hybrid parallel compression & pooled SHM:** `libdeflate` (`< 224 KB`) + 24-slice parallel `zlib`/`zlib-ng`/`ISA-L` (`>= 224 KB`), background pre-faulted POSIX SHM pool (`kops_shm_pool`), auto-unlinked `t=t` temp-file fallback, `N=1` transient flag, and `\x1bPtmux;` DCS passthrough wrapping with single-rect coalescing.
- **Kitty APC framing:** `a=t`, `a=T`, `a=f`, `a=c`, `a=a`, `a=p` (`U=1` virtual placements), `a=d`, `max_escape_bytes` chunking (omitting `m=0` on single-chunk for Rex compatibility), and POSIX `t=s` shared memory.
- **Thin Python binding** (`python/kittyops`) for optional `pixcell[fast]` acceleration.

## Build, Test & Benchmark

```bash
make check   # Build C99 library + run C and Python unit tests
make bench   # Run 1920x1080 diff, scroll-compose, and compression benchmarks
```

See [docs/architecture.md](docs/architecture.md) for API details and `sdl-kitty` / `pixcell` integration notes.
