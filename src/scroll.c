#include "kops_internal.h"
#if defined(_MSC_VER)
#include <intrin.h>
typedef volatile long long kops_atomic_u64;
static inline uint64_t kops_atomic_load_u64(const kops_atomic_u64 *p)
{
    return (uint64_t)_InterlockedCompareExchange64((kops_atomic_u64 *)p, 0, 0);
}
static inline void kops_atomic_store_u64(kops_atomic_u64 *p, uint64_t v)
{
    (void)_InterlockedExchange64(p, (long long)v);
}
#elif defined(__GNUC__) || defined(__clang__)
typedef uint64_t kops_atomic_u64;
static inline uint64_t kops_atomic_load_u64(const kops_atomic_u64 *p)
{
    return __atomic_load_n(p, __ATOMIC_RELAXED);
}
static inline void kops_atomic_store_u64(kops_atomic_u64 *p, uint64_t v)
{
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
}
#else
#include <stdatomic.h>
typedef atomic_uint_fast64_t kops_atomic_u64;
static inline uint64_t kops_atomic_load_u64(const kops_atomic_u64 *p)
{
    return (uint64_t)atomic_load_explicit((kops_atomic_u64 *)p, memory_order_relaxed);
}
static inline void kops_atomic_store_u64(kops_atomic_u64 *p, uint64_t v)
{
    atomic_store_explicit(p, v, memory_order_relaxed);
}
#endif
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define KOPS_SCROLL_NEON64 1
#endif

static kops_atomic_u64 g_kops_last_scroll_hint = 0;
static kops_atomic_u64 g_kops_prev_scroll_hint = 0;

static bool kops_scroll_wide_hint_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("KOPS_SCROLL_WIDE_HINT");
        cached = (env && env[0] == '0') ? 0 : 1;
    }
    return cached == 1;
}

static inline void kops_hint_push(int32_t *dx_arr, int32_t *dy_arr, int32_t *n, int32_t cap,
                                  int32_t dx, int32_t dy)
{
    int32_t i;
    if ((dx == 0 && dy == 0) || *n >= cap) {
        return;
    }
    for (i = 0; i < *n; ++i) {
        if (dx_arr[i] == dx && dy_arr[i] == dy) {
            return;
        }
    }
    dx_arr[*n] = dx;
    dy_arr[*n] = dy;
    (*n)++;
}

static inline void kops_hint_record(int32_t dx, int32_t dy)
{
    const uint64_t packed = ((uint64_t)(uint32_t)dy << 32) | (uint64_t)(uint32_t)dx;
    const uint64_t cur = kops_atomic_load_u64(&g_kops_last_scroll_hint);
    if (cur != packed) {
        if (cur != 0u) {
            kops_atomic_store_u64(&g_kops_prev_scroll_hint, cur);
        }
        kops_atomic_store_u64(&g_kops_last_scroll_hint, packed);
    }
}

static bool kops_shift_diff_force_scalar(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("KOPS_SCALAR_SHIFT_DIFF");
        cached = (env && env[0] == '1') ? 1 : 0;
    }
    return cached == 1;
}

static inline bool kops_memeq_fast(const uint8_t *a, const uint8_t *b, size_t bytes, bool force_scalar)
{
#ifdef KOPS_SCROLL_NEON64
    if (!force_scalar) {
        size_t i = 0;
        if (bytes >= 64u) {
            uint8x16_t acc0 = vdupq_n_u8(0);
            uint8x16_t acc1 = vdupq_n_u8(0);
            for (; i + 64u <= bytes; i += 64u) {
                const uint8x16_t x0 = veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i));
                const uint8x16_t x1 = veorq_u8(vld1q_u8(a + i + 16u), vld1q_u8(b + i + 16u));
                const uint8x16_t x2 = veorq_u8(vld1q_u8(a + i + 32u), vld1q_u8(b + i + 32u));
                const uint8x16_t x3 = veorq_u8(vld1q_u8(a + i + 48u), vld1q_u8(b + i + 48u));
                acc0 = vorrq_u8(acc0, vorrq_u8(x0, x1));
                acc1 = vorrq_u8(acc1, vorrq_u8(x2, x3));
                if (vmaxvq_u32(vreinterpretq_u32_u8(vorrq_u8(acc0, acc1))) != 0u) {
                    return false;
                }
            }
        }
        if (i + 32u <= bytes) {
            const uint8x16_t x0 = veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i));
            const uint8x16_t x1 = veorq_u8(vld1q_u8(a + i + 16u), vld1q_u8(b + i + 16u));
            if (vmaxvq_u32(vreinterpretq_u32_u8(vorrq_u8(x0, x1))) != 0u) {
                return false;
            }
            i += 32u;
        }
        if (i + 16u <= bytes) {
            const uint8x16_t x0 = veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i));
            if (vmaxvq_u32(vreinterpretq_u32_u8(x0)) != 0u) {
                return false;
            }
            i += 16u;
        }
        for (; i < bytes; ++i) {
            if (a[i] != b[i]) {
                return false;
            }
        }
        return true;
    }
#else
    (void)force_scalar;
#endif
    return memcmp(a, b, bytes) == 0;
}

static bool kops_scroll_disable_fast(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("KOPS_SCALAR_SCROLL_FAST");
        cached = (env && env[0] == '1') ? 1 : 0;
    }
    return cached == 1;
}

static inline uint32_t kops_load_rgb24_fast(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v & 0x00FFFFFFu;
}

/*
 * Fast 1D/2D scroll detector (~15-30 us at 1080p) + shifted multi-rect diff.
 *
 * Strategy:
 *   1. Sample 8-pixel-strided row fingerprints across the middle 60% of the ROI
 *      in `prev` and `curr` (avoiding HUD/status bars at the outer 20% edges).
 *   2. Ignore solid/uniform rows (e.g. black letterbox or flat white margin) so
 *      blank background bands never vote for bogus shifts.
 *   3. Match sampled `curr` row hashes against `prev` rows within dy in [-h/2, h/2]
 *      to find the dominant vertical shift `dy`, and similarly sample columns to
 *      detect horizontal scroll `dx` (side-scrollers like Metal Slug).
 *   4. Verify the top candidate `(dx, dy)` by direct pixel comparison across 16
 *      evenly spaced verification rows inside the overlapped interior; require
 *      >= 60% pixel match (and significantly better than unshifted (0,0)).
 */

static inline bool kops_row_fingerprint(const uint8_t *fb, int32_t fb_w, int32_t bpp,
                                        int32_t x0, int32_t x1, int32_t y,
                                        uint64_t *out_hash)
{
    const uint8_t *row = fb + ((size_t)y * (size_t)fb_w + (size_t)x0) * (size_t)bpp;
    const int32_t w = x1 - x0;
    const int32_t step = w >= 256 ? 8 : (w >= 64 ? 4 : 2);
    uint64_t h = 0xcbf29ce484222325ULL;
    uint32_t first_px = 0;
    int32_t transitions = 0;
    int32_t x;

    for (x = 0; x < w; x += step) {
        const uint8_t *p = row + (size_t)x * (size_t)bpp;
        const uint32_t px = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
        if (x == 0) {
            first_px = px;
        } else if (px != first_px) {
            transitions++;
        }
        h = (h ^ (uint64_t)px) * 0x100000001b3ULL;
    }
    *out_hash = h ^ (h >> 33);
    /* Reject uniform solid rows (e.g. blank white webpage margin / black sky) */
    return transitions >= 3;
}

static bool kops_scroll_force_colmajor(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("KOPS_COLMAJOR_SCROLL");
        cached = (env && env[0] == '1') ? 1 : 0;
    }
    return cached == 1;
}

static void kops_col_fingerprints_rowmajor(const uint8_t *fb, int32_t fb_w, int32_t bpp,
                                           int32_t x0, int32_t x1, int32_t y0, int32_t y1,
                                           uint64_t *out_h, uint8_t *out_ok)
{
    const size_t stride = (size_t)fb_w * (size_t)bpp;
    const int32_t h_span = y1 - y0;
    const int32_t step = h_span >= 512 ? 4 : (h_span >= 128 ? 2 : 1);
    uint32_t first_px[4096];
    uint8_t trans[4096];
    int32_t x, y;

    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    const int32_t safe_end = (x1 > x0) ? (x1 - 1) : x0;
    const bool use_fast = !kops_scroll_disable_fast();
    /* First sampled row initializes hash + first_px linearly along row memory */
    {
        const uint8_t *row = fb + (size_t)y0 * stride;
        const uint8_t *p = row + (size_t)x0 * (size_t)bpp;
        if (use_fast) {
            for (x = x0; x < safe_end; ++x, p += bpp) {
                const uint32_t px = kops_load_rgb24_fast(p);
                first_px[x] = px;
                trans[x] = 0u;
                out_h[x] = (0x9e3779b97f4a7c15ULL ^ (uint64_t)px) * 0x100000001b3ULL;
            }
            for (; x < x1; ++x, p += bpp) {
                const uint32_t px = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
                first_px[x] = px;
                trans[x] = 0u;
                out_h[x] = (0x9e3779b97f4a7c15ULL ^ (uint64_t)px) * 0x100000001b3ULL;
            }
        } else {
            for (x = x0; x < x1; ++x, p += bpp) {
                const uint32_t px = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
                first_px[x] = px;
                trans[x] = 0u;
                out_h[x] = (0x9e3779b97f4a7c15ULL ^ (uint64_t)px) * 0x100000001b3ULL;
            }
        }
    }
    for (y = y0 + step; y < y1; y += step) {
        const uint8_t *row = fb + (size_t)y * stride;
        const uint8_t *p = row + (size_t)x0 * (size_t)bpp;
        if (use_fast) {
            for (x = x0; x < safe_end; ++x, p += bpp) {
                const uint32_t px = kops_load_rgb24_fast(p);
                trans[x] += (uint8_t)(px != first_px[x] && trans[x] < 2u);
                out_h[x] = (out_h[x] ^ (uint64_t)px) * 0x100000001b3ULL;
            }
            for (; x < x1; ++x, p += bpp) {
                const uint32_t px = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
                if (px != first_px[x] && trans[x] < 2u) {
                    trans[x]++;
                }
                out_h[x] = (out_h[x] ^ (uint64_t)px) * 0x100000001b3ULL;
            }
        } else {
            for (x = x0; x < x1; ++x, p += bpp) {
                const uint32_t px = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
                if (px != first_px[x] && trans[x] < 2u) {
                    trans[x]++;
                }
                out_h[x] = (out_h[x] ^ (uint64_t)px) * 0x100000001b3ULL;
            }
        }
    }
    for (x = x0; x < x1; ++x) {
        out_h[x] ^= (out_h[x] >> 33);
        out_ok[x] = (trans[x] >= 2u) ? 1u : 0u;
    }
}

static void kops_col_fingerprints_subset_rowmajor(const uint8_t *fb, int32_t fb_w, int32_t bpp,
                                                  const int32_t *xs, int32_t n_xs,
                                                  int32_t y0, int32_t y1,
                                                  uint64_t *out_h, uint8_t *out_ok)
{
    const size_t stride = (size_t)fb_w * (size_t)bpp;
    const int32_t h_span = y1 - y0;
    const int32_t step = h_span >= 512 ? 4 : (h_span >= 128 ? 2 : 1);
    uint32_t first_px[256];
    uint8_t trans[256];
    int32_t i, y;

    if (n_xs <= 0 || n_xs > 256 || y0 >= y1) {
        return;
    }
    {
        const uint8_t *row = fb + (size_t)y0 * stride;
        for (i = 0; i < n_xs; ++i) {
            const int32_t x = xs[i];
            const uint8_t *p = row + (size_t)x * (size_t)bpp;
            const uint32_t px = (x + 1 < fb_w) ? kops_load_rgb24_fast(p)
                                               : ((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
            first_px[i] = px;
            trans[i] = 0u;
            out_h[i] = (0x9e3779b97f4a7c15ULL ^ (uint64_t)px) * 0x100000001b3ULL;
        }
    }
    for (y = y0 + step; y < y1; y += step) {
        const uint8_t *row = fb + (size_t)y * stride;
        for (i = 0; i < n_xs; ++i) {
            const int32_t x = xs[i];
            const uint8_t *p = row + (size_t)x * (size_t)bpp;
            const uint32_t px = (x + 1 < fb_w) ? kops_load_rgb24_fast(p)
                                               : ((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
            trans[i] += (uint8_t)(px != first_px[i] && trans[i] < 2u);
            out_h[i] = (out_h[i] ^ (uint64_t)px) * 0x100000001b3ULL;
        }
    }
    for (i = 0; i < n_xs; ++i) {
        out_h[i] ^= (out_h[i] >> 33);
        out_ok[i] = (trans[i] >= 2u) ? 1u : 0u;
    }
}

static inline bool kops_col_fingerprint(const uint8_t *fb, int32_t fb_w, int32_t bpp,
                                        int32_t y0, int32_t y1, int32_t x,
                                        uint64_t *out_hash)
{
    const size_t stride = (size_t)fb_w * (size_t)bpp;
    const int32_t h_span = y1 - y0;
    const int32_t step = h_span >= 512 ? 4 : (h_span >= 128 ? 2 : 1);
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    uint32_t first_px = 0;
    int32_t transitions = 0;
    int32_t y;

    for (y = y0; y < y1; y += step) {
        const uint8_t *p = fb + (size_t)y * stride + (size_t)x * (size_t)bpp;
        const uint32_t px = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
        if (y == y0) {
            first_px = px;
        } else if (px != first_px) {
            transitions++;
        }
        h = (h ^ (uint64_t)px) * 0x100000001b3ULL;
    }
    *out_hash = h ^ (h >> 33);
    return transitions >= 2;
}

static float kops_verify_shift(const uint8_t *prev, const uint8_t *curr,
                               int32_t fb_w, int32_t fb_h, int32_t bpp,
                               int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                               int32_t dx, int32_t dy)
{
    const size_t stride = (size_t)fb_w * (size_t)bpp;
    const int32_t ox0 = (x0 > x0 + dx) ? x0 : (x0 + dx);
    const int32_t ox1 = (x1 < x1 + dx) ? x1 : (x1 + dx);
    const int32_t oy0 = (y0 > y0 + dy) ? y0 : (y0 + dy);
    const int32_t oy1 = (y1 < y1 + dy) ? y1 : (y1 + dy);
    const int32_t ow = ox1 - ox0;
    const int32_t oh = oy1 - oy0;
    int32_t s, x;
    size_t matched = 0, total = 0;
    const int32_t n_rows = (oh >= 64) ? 32 : 16;
    const int32_t xstep = ow >= 512 ? 4 : (ow >= 128 ? 2 : 1);

    if (ow < 32 || oh < 32) {
        return 0.0f;
    }
    for (s = 0; s < n_rows; ++s) {
        const int32_t cy = oy0 + ((s * oh) / n_rows);
        const int32_t py = cy - dy;
        const uint8_t *crow = curr + (size_t)cy * stride;
        const uint8_t *prow = prev + (size_t)py * stride;
        if (py < 0 || py >= fb_h || cy < 0 || cy >= fb_h) {
            continue;
        }
        for (x = ox0 + (s & (xstep - 1)); x < ox1; x += xstep) {
            const int32_t px = x - dx;
            const uint8_t *cp = crow + (size_t)x * (size_t)bpp;
            const uint8_t *pp = prow + (size_t)px * (size_t)bpp;
            total++;
            if (cp[0] == pp[0] && cp[1] == pp[1] && cp[2] == pp[2]) {
                matched++;
            }
        }
    }
    return total > 0 ? (float)((double)matched / (double)total) : 0.0f;
}

static inline bool kops_shift_accept(float conf, float zero_conf)
{
    const float zero_mis = 1.0f - zero_conf;
    const float cand_mis = 1.0f - conf;
    if (conf < 0.60f) {
        return false;
    }
    /* Dense scene: classic +15% absolute improvement over unshifted (0,0) */
    if (conf > zero_conf + 0.15f) {
        return true;
    }
    /* Sparse dark/light scene (charts, terminals, TUIs): shifting cuts mismatches by >= 55% */
    return (zero_mis >= 0.01f) && (cand_mis <= zero_mis * 0.45f);
}

static bool kops_scroll_multiseg_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("KOPS_SCROLL_MULTISEG");
        cached = (env && env[0] == '0') ? 0 : 1;
    }
    return cached == 1;
}

static bool kops_detect_scroll_vertical_band(const uint8_t *prev, const uint8_t *curr,
                                             int32_t fb_w, int32_t fb_h, int32_t bpp,
                                             int32_t rx0, int32_t ry0, int32_t rx1, int32_t ry1,
                                             int32_t bx0, int32_t bx1, int32_t iy0, int32_t iy1,
                                             float zero_conf, int32_t *best_dy, float *best_conf)
{
    uint64_t prev_h[2048];
    uint8_t prev_ok[2048];
    const int32_t max_y = (fb_h <= 2048) ? fb_h : 2048;
    const int32_t max_dy = (ry1 - ry0) / 2;
    int32_t votes_dy[32];
    int32_t votes_cnt[32];
    int32_t n_votes = 0;
    int32_t y, s;

    if (bx1 - bx0 < 32 || iy1 - iy0 < 16 || max_dy < 1) {
        return false;
    }
    for (y = ry0; y < ry1 && y < max_y; ++y) {
        prev_ok[y] = kops_row_fingerprint(prev, fb_w, bpp, bx0, bx1, y, &prev_h[y]) ? 1u : 0u;
    }
    {
        uint64_t curr_h[2048];
        uint8_t curr_ok[2048];
        int32_t edge_rows[48];
        int32_t n_edges = 0;
        const int32_t stride_y = ((iy1 - iy0) >= 96) ? ((iy1 - iy0) / 96) : 1;

        for (y = iy0; y < iy1 && y < max_y; y += stride_y) {
            curr_ok[y] = kops_row_fingerprint(curr, fb_w, bpp, bx0, bx1, y, &curr_h[y]) ? 1u : 0u;
            if (curr_ok[y] && n_edges < 48) {
                uint64_t above_h = 0;
                const bool above_ok = (y > ry0) &&
                                      kops_row_fingerprint(curr, fb_w, bpp, bx0, bx1, y - 1, &above_h);
                if (!above_ok || above_h != curr_h[y]) {
                    edge_rows[n_edges++] = y;
                }
            }
        }
        if (n_edges < 4) {
            for (s = 0; s < 24 && n_edges < 48; ++s) {
                const int32_t cy = iy0 + ((s * (iy1 - iy0)) / 24);
                if (cy < max_y && kops_row_fingerprint(curr, fb_w, bpp, bx0, bx1, cy, &curr_h[cy])) {
                    edge_rows[n_edges++] = cy;
                }
            }
        }
        for (s = 0; s < n_edges; ++s) {
            const int32_t cy = edge_rows[s];
            const uint64_t ch = curr_h[cy];
            int32_t d;
            for (d = 1; d <= max_dy; ++d) {
                int32_t sign;
                bool matched = false;
                for (sign = 1; sign >= -1; sign -= 2) {
                    const int32_t dy = d * sign;
                    const int32_t py = cy - dy;
                    if (py >= ry0 && py < ry1 && py < max_y && prev_ok[py] && prev_h[py] == ch &&
                        (py == ry0 || !prev_ok[py - 1] || prev_h[py - 1] != ch)) {
                        int32_t vi;
                        for (vi = 0; vi < n_votes; ++vi) {
                            if (votes_dy[vi] == dy) {
                                votes_cnt[vi]++;
                                break;
                            }
                        }
                        if (vi == n_votes && n_votes < 32) {
                            votes_dy[n_votes] = dy;
                            votes_cnt[n_votes] = 1;
                            n_votes++;
                        }
                        matched = true;
                        break;
                    }
                }
                if (matched) {
                    break;
                }
            }
        }
    }
    {
        int32_t best_vi = -1, best_vc = 2;
        int32_t vi;
        for (vi = 0; vi < n_votes; ++vi) {
            const int32_t abs_cur = votes_dy[vi] >= 0 ? votes_dy[vi] : -votes_dy[vi];
            const int32_t abs_best = best_vi >= 0 ? (votes_dy[best_vi] >= 0 ? votes_dy[best_vi] : -votes_dy[best_vi]) : 0x7FFFFFFF;
            if (votes_cnt[vi] > best_vc ||
                (votes_cnt[vi] == best_vc && best_vi >= 0 && abs_cur < abs_best)) {
                best_vc = votes_cnt[vi];
                best_vi = vi;
            }
        }
        if (best_vi >= 0) {
            const int32_t dy = votes_dy[best_vi];
            const float c = kops_verify_shift(prev, curr, fb_w, fb_h, bpp, rx0, ry0, rx1, ry1, 0, dy);
            if (c > zero_conf && c > *best_conf) {
                *best_conf = c;
                *best_dy = dy;
                return true;
            }
        }
    }
    return false;
}

static bool kops_detect_scroll_horizontal_band(const uint8_t *prev, const uint8_t *curr,
                                               int32_t fb_w, int32_t fb_h, int32_t bpp,
                                               int32_t rx0, int32_t ry0, int32_t rx1, int32_t ry1,
                                               int32_t ix0, int32_t ix1, int32_t by0, int32_t by1,
                                               float zero_conf, int32_t *best_dx, float *best_conf)
{
    uint64_t prev_h[4096];
    uint8_t prev_ok[4096];
    const int32_t max_x = (fb_w <= 4096) ? fb_w : 4096;
    const int32_t max_dx = (rx1 - rx0) / 3;
    const int32_t x_end = (rx1 < max_x) ? rx1 : max_x;
    int32_t votes_dx[32];
    int32_t votes_cnt[32];
    int32_t n_votes = 0;
    int32_t x, s;

    if (by1 - by0 < 32 || ix1 - ix0 < 16 || max_dx < 1) {
        return false;
    }
    if (!kops_scroll_force_colmajor()) {
        kops_col_fingerprints_rowmajor(prev, fb_w, bpp, rx0, x_end, by0, by1, prev_h, prev_ok);
    } else {
        for (x = rx0; x < x_end; ++x) {
            prev_ok[x] = kops_col_fingerprint(prev, fb_w, bpp, by0, by1, x, &prev_h[x]) ? 1u : 0u;
        }
    }
    {
        uint64_t curr_h[4096];
        int32_t edge_cols[48];
        int32_t n_edges = 0;
        const int32_t stride_x = ((ix1 - ix0) >= 96) ? ((ix1 - ix0) / 96) : 1;

        if (!kops_scroll_disable_fast()) {
            int32_t sample_xs[256];
            uint64_t sample_h[256];
            uint8_t sample_ok[256];
            int32_t n_sx = 0;
            for (x = ix0; x < ix1 && x < max_x && n_sx + 2 <= 256; x += stride_x) {
                sample_xs[n_sx++] = x;
                if (x > rx0) {
                    sample_xs[n_sx++] = x - 1;
                }
            }
            kops_col_fingerprints_subset_rowmajor(curr, fb_w, bpp, sample_xs, n_sx,
                                                  by0, by1, sample_h, sample_ok);
            {
                int32_t si = 0;
                for (x = ix0; x < ix1 && x < max_x && si < n_sx; x += stride_x) {
                    const uint64_t ch_x = sample_h[si];
                    const uint8_t ok_x = sample_ok[si];
                    bool left_ok = false;
                    uint64_t left_h = 0;
                    si++;
                    if (x > rx0 && si < n_sx) {
                        left_h = sample_h[si];
                        left_ok = sample_ok[si] != 0u;
                        si++;
                    }
                    curr_h[x] = ch_x;
                    if (ok_x && n_edges < 48 && (!left_ok || left_h != ch_x)) {
                        edge_cols[n_edges++] = x;
                    }
                }
            }
        } else {
            for (x = ix0; x < ix1 && x < max_x; x += stride_x) {
                if (kops_col_fingerprint(curr, fb_w, bpp, by0, by1, x, &curr_h[x]) && n_edges < 48) {
                    uint64_t left_h = 0;
                    const bool left_ok = (x > rx0) &&
                                         kops_col_fingerprint(curr, fb_w, bpp, by0, by1, x - 1, &left_h);
                    if (!left_ok || left_h != curr_h[x]) {
                        edge_cols[n_edges++] = x;
                    }
                }
            }
        }
        if (n_edges < 4) {
            for (s = 0; s < 24 && n_edges < 48; ++s) {
                const int32_t cx = ix0 + ((s * (ix1 - ix0)) / 24);
                if (cx < max_x && kops_col_fingerprint(curr, fb_w, bpp, by0, by1, cx, &curr_h[cx])) {
                    edge_cols[n_edges++] = cx;
                }
            }
        }
        for (s = 0; s < n_edges; ++s) {
            const int32_t cx = edge_cols[s];
            const uint64_t ch = curr_h[cx];
            int32_t d;
            for (d = 1; d <= max_dx; ++d) {
                int32_t sign;
                bool matched = false;
                for (sign = 1; sign >= -1; sign -= 2) {
                    const int32_t dx = d * sign;
                    const int32_t px = cx - dx;
                    if (px >= rx0 && px < rx1 && px < max_x && prev_ok[px] && prev_h[px] == ch &&
                        (px == rx0 || !prev_ok[px - 1] || prev_h[px - 1] != ch)) {
                        int32_t vi;
                        for (vi = 0; vi < n_votes; ++vi) {
                            if (votes_dx[vi] == dx) {
                                votes_cnt[vi]++;
                                break;
                            }
                        }
                        if (vi == n_votes && n_votes < 32) {
                            votes_dx[n_votes] = dx;
                            votes_cnt[n_votes] = 1;
                            n_votes++;
                        }
                        matched = true;
                        break;
                    }
                }
                if (matched) {
                    break;
                }
            }
        }
    }
    {
        int32_t best_vi = -1, best_vc = 2;
        int32_t vi;
        for (vi = 0; vi < n_votes; ++vi) {
            const int32_t abs_cur = votes_dx[vi] >= 0 ? votes_dx[vi] : -votes_dx[vi];
            const int32_t abs_best = best_vi >= 0 ? (votes_dx[best_vi] >= 0 ? votes_dx[best_vi] : -votes_dx[best_vi]) : 0x7FFFFFFF;
            if (votes_cnt[vi] > best_vc ||
                (votes_cnt[vi] == best_vc && best_vi >= 0 && abs_cur < abs_best)) {
                best_vc = votes_cnt[vi];
                best_vi = vi;
            }
        }
        if (best_vi >= 0) {
            const int32_t dx = votes_dx[best_vi];
            const float c = kops_verify_shift(prev, curr, fb_w, fb_h, bpp, rx0, ry0, rx1, ry1, dx, 0);
            if (c > zero_conf && c > *best_conf) {
                *best_conf = c;
                *best_dx = dx;
                return true;
            }
        }
    }
    return false;
}

bool kops_detect_scroll(const uint8_t *prev, const uint8_t *curr,
                        int32_t fb_w, int32_t fb_h, int32_t bpp,
                        const kops_rect *roi,
                        int32_t *out_dx, int32_t *out_dy,
                        float *out_confidence)
{
    int32_t rx0 = 0, ry0 = 0, rx1 = fb_w, ry1 = fb_h;
    int32_t rw, rh;
    int32_t ix0, ix1, iy0, iy1;
    int32_t cand_dx = 0, cand_dy = 0;
    float best_conf = 0.0f;
    float zero_conf = 0.0f;

    if (out_dx) { *out_dx = 0; }
    if (out_dy) { *out_dy = 0; }
    if (out_confidence) { *out_confidence = 0.0f; }
    if (!prev || !curr || fb_w < 64 || fb_h < 64 || (bpp != 3 && bpp != 4)) {
        return false;
    }

    if (roi) {
        if (roi->x > rx0) { rx0 = roi->x; }
        if (roi->y > ry0) { ry0 = roi->y; }
        if (roi->x + roi->w < rx1) { rx1 = roi->x + roi->w; }
        if (roi->y + roi->h < ry1) { ry1 = roi->y + roi->h; }
    }
    rw = rx1 - rx0;
    rh = ry1 - ry0;
    if (rw < 64 || rh < 64) {
        return false;
    }

    /* Inner band trims static chrome/HUD margins */
    ix0 = rx0 + rw / 8;
    ix1 = rx1 - rw / 8;
    iy0 = ry0 + rh / 8;
    iy1 = ry1 - rh / 8;

    /* Quick reject: if >= 99.5% of pixels are already identical at (0,0), not a scroll. */
    zero_conf = kops_verify_shift(prev, curr, fb_w, fb_h, bpp, rx0, ry0, rx1, ry1, 0, 0);
    if (zero_conf >= 0.995f) {
        return false;
    }

    /* --- 0. Temporal scroll-hint fast path (~13 us on steady scrolling) --- */
    {
        const uint64_t hint = kops_atomic_load_u64(&g_kops_last_scroll_hint);
        const int32_t hdx = (int32_t)(uint32_t)(hint & 0xFFFFFFFFu);
        const int32_t hdy = (int32_t)(uint32_t)(hint >> 32);
        if (hdx != 0 || hdy != 0) {
            int32_t tries_dx[10];
            int32_t tries_dy[10];
            int32_t n_tries = 0;
            int32_t ti;
            int32_t best_hdx = 0, best_hdy = 0;
            float best_hc = 0.0f;
            const bool wide_hint = kops_scroll_wide_hint_enabled();

            kops_hint_push(tries_dx, tries_dy, &n_tries, 10, hdx, hdy);
            if (wide_hint) {
                const uint64_t prev_hint = kops_atomic_load_u64(&g_kops_prev_scroll_hint);
                const int32_t pdx = (int32_t)(uint32_t)(prev_hint & 0xFFFFFFFFu);
                const int32_t pdy = (int32_t)(uint32_t)(prev_hint >> 32);
                kops_hint_push(tries_dx, tries_dy, &n_tries, 10, pdx, pdy);
            }
            if (hdx != 0 && hdy == 0) {
                kops_hint_push(tries_dx, tries_dy, &n_tries, 10, hdx - 1, 0);
                kops_hint_push(tries_dx, tries_dy, &n_tries, 10, hdx + 1, 0);
                if (wide_hint) {
                    kops_hint_push(tries_dx, tries_dy, &n_tries, 10, hdx * 2, 0);
                    kops_hint_push(tries_dx, tries_dy, &n_tries, 10, hdx / 2, 0);
                    kops_hint_push(tries_dx, tries_dy, &n_tries, 10, hdx - 2, 0);
                    kops_hint_push(tries_dx, tries_dy, &n_tries, 10, hdx + 2, 0);
                }
            } else if (hdy != 0 && hdx == 0) {
                kops_hint_push(tries_dx, tries_dy, &n_tries, 10, 0, hdy - 1);
                kops_hint_push(tries_dx, tries_dy, &n_tries, 10, 0, hdy + 1);
                if (wide_hint) {
                    kops_hint_push(tries_dx, tries_dy, &n_tries, 10, 0, hdy * 2);
                    kops_hint_push(tries_dx, tries_dy, &n_tries, 10, 0, hdy / 2);
                    kops_hint_push(tries_dx, tries_dy, &n_tries, 10, 0, hdy - 2);
                    kops_hint_push(tries_dx, tries_dy, &n_tries, 10, 0, hdy + 2);
                }
            }
            for (ti = 0; ti < n_tries; ++ti) {
                const int32_t tdx = tries_dx[ti];
                const int32_t tdy = tries_dy[ti];
                if ((tdx == 0 && tdy == 0) ||
                    (tdx != 0 && (tdx <= -rw / 2 || tdx >= rw / 2)) ||
                    (tdy != 0 && (tdy <= -rh / 2 || tdy >= rh / 2))) {
                    continue;
                }
                {
                    const float hc = kops_verify_shift(prev, curr, fb_w, fb_h, bpp, rx0, ry0, rx1, ry1, tdx, tdy);
                    if (hc > best_hc) {
                        best_hc = hc;
                        best_hdx = tdx;
                        best_hdy = tdy;
                    }
                    if (hc >= 0.985f) {
                        break;
                    }
                }
            }
            if ((best_hdx != 0 || best_hdy != 0) && kops_shift_accept(best_hc, zero_conf) &&
                (best_hc >= 0.90f || (best_hc >= 0.80f && (1.0f - best_hc) <= (1.0f - zero_conf) * 0.25f))) {
                kops_hint_record(best_hdx, best_hdy);
                if (out_dx) { *out_dx = best_hdx; }
                if (out_dy) { *out_dy = best_hdy; }
                if (out_confidence) { *out_confidence = best_hc; }
                return true;
            }
            if (best_hc > zero_conf && best_hc > best_conf) {
                best_conf = best_hc;
                cand_dx = best_hdx;
                cand_dy = best_hdy;
            }
        }
    }

    /* --- 1. Vertical scroll search (full inner band) --- */
    {
        int32_t dy = 0;
        if (kops_detect_scroll_vertical_band(prev, curr, fb_w, fb_h, bpp,
                                             rx0, ry0, rx1, ry1, ix0, ix1, iy0, iy1,
                                             zero_conf, &dy, &best_conf)) {
            cand_dx = 0;
            cand_dy = dy;
        }
    }

    /* --- 2. Horizontal scroll search (full inner band) unless vertical was decisive --- */
    if (!(cand_dy != 0 && kops_shift_accept(best_conf, zero_conf) &&
          (1.0f - best_conf) <= (1.0f - zero_conf) * 0.25f)) {
        int32_t dx = 0;
        if (kops_detect_scroll_horizontal_band(prev, curr, fb_w, fb_h, bpp,
                                               rx0, ry0, rx1, ry1, ix0, ix1, iy0, iy1,
                                               zero_conf, &dx, &best_conf)) {
            cand_dx = dx;
            cand_dy = 0;
        }
    }

    /* --- 3. Multi-segment fallback when an animated sprite/HUD/clock spans the center --- */
    if (!((cand_dx != 0 || cand_dy != 0) && kops_shift_accept(best_conf, zero_conf)) &&
        kops_scroll_multiseg_enabled()) {
        const int32_t mid_x = rx0 + rw / 2;
        const int32_t mid_y = ry0 + rh / 2;
        const int32_t pad_x = rw / 16;
        const int32_t pad_y = rh / 16;
        int32_t seg;
        /* Vertical: probe left half and right half independently */
        const int32_t vx0[2] = { rx0 + pad_x, mid_x };
        const int32_t vx1[2] = { mid_x, rx1 - pad_x };
        for (seg = 0; seg < 2; ++seg) {
            int32_t dy = 0;
            if (kops_detect_scroll_vertical_band(prev, curr, fb_w, fb_h, bpp,
                                                 rx0, ry0, rx1, ry1, vx0[seg], vx1[seg], iy0, iy1,
                                                 zero_conf, &dy, &best_conf)) {
                cand_dx = 0;
                cand_dy = dy;
                if (kops_shift_accept(best_conf, zero_conf)) {
                    break;
                }
            }
        }
        /* Horizontal: probe top half and bottom half independently */
        if (!((cand_dx != 0 || cand_dy != 0) && kops_shift_accept(best_conf, zero_conf))) {
            const int32_t hy0[2] = { ry0 + pad_y, mid_y };
            const int32_t hy1[2] = { mid_y, ry1 - pad_y };
            for (seg = 0; seg < 2; ++seg) {
                int32_t dx = 0;
                if (kops_detect_scroll_horizontal_band(prev, curr, fb_w, fb_h, bpp,
                                                       rx0, ry0, rx1, ry1, ix0, ix1, hy0[seg], hy1[seg],
                                                       zero_conf, &dx, &best_conf)) {
                    cand_dx = dx;
                    cand_dy = 0;
                    if (kops_shift_accept(best_conf, zero_conf)) {
                        break;
                    }
                }
            }
        }
    }

    if ((cand_dx != 0 || cand_dy != 0) && kops_shift_accept(best_conf, zero_conf)) {
        kops_hint_record(cand_dx, cand_dy);
        if (out_dx) { *out_dx = cand_dx; }
        if (out_dy) { *out_dy = cand_dy; }
        if (out_confidence) { *out_confidence = best_conf; }
        return true;
    }
    return false;
}

/*
 * Shifted tile diff: compares curr(x, y) against prev(x - dx, y - dy) inside
 * the shifted overlap region (row-major streaming + full-row memcmp fast-skip),
 * and automatically marks the newly exposed edge strip(s) dirty as well.
 */
static int32_t kops_diff_shifted_band(const uint8_t *prev, const uint8_t *curr,
                                      int32_t fb_w, int32_t fb_h, int32_t bpp,
                                      int32_t rx0, int32_t ry0, int32_t rx1, int32_t ry1,
                                      int32_t dx, int32_t dy,
                                      int32_t tile, int32_t tiles_x,
                                      int32_t ty, int32_t th,
                                      uint32_t *tile_spans)
{
    const size_t stride = (size_t)fb_w * (size_t)bpp;
    uint8_t t_sy0[512], t_sy1[512], t_sx0[512], t_sx1[512];
    int32_t tx_idx, ry;
    int32_t dirty_count = 0;
    (void)fb_h;

    if (tiles_x <= 512) {
        for (tx_idx = 0; tx_idx < tiles_x; ++tx_idx) {
            const int32_t tx = tx_idx * tile;
            const int32_t tw = (tx + tile <= fb_w) ? tile : (fb_w - tx);
            t_sy0[tx_idx] = (uint8_t)th;
            t_sy1[tx_idx] = 0u;
            t_sx0[tx_idx] = (uint8_t)tw;
            t_sx1[tx_idx] = 0u;
        }

        const bool force_sc = kops_shift_diff_force_scalar();
        for (ry = 0; ry < th; ++ry) {
            const int32_t cy = ty + ry;
            const uint8_t *crow = curr + (size_t)cy * stride;
            const bool row_in_roi = (cy >= ry0 && cy < ry1);

            /* Whole-row fast skip when row lies outside scroll_roi and matches prev. */
            if (!row_in_roi) {
                const uint8_t *prow = prev + (size_t)cy * stride;
                if (kops_memeq_fast(crow, prow, stride, force_sc)) {
                    continue;
                }
            }

            const int32_t py = cy - dy;
            const bool py_in_roi = row_in_roi && (py >= ry0 && py < ry1);

            for (tx_idx = 0; tx_idx < tiles_x; ++tx_idx) {
                const int32_t tx = tx_idx * tile;
                const int32_t tw = (tx + tile <= fb_w) ? tile : (fb_w - tx);
                int32_t sx0 = (int32_t)t_sx0[tx_idx];
                int32_t sx1 = (int32_t)t_sx1[tx_idx];
                bool row_dirty = false;

                if (!row_in_roi || tx + tw <= rx0 || tx >= rx1) {
                    const uint8_t *prow = prev + (size_t)cy * stride;
                    const uint8_t *cp = crow + (size_t)tx * (size_t)bpp;
                    const uint8_t *pp = prow + (size_t)tx * (size_t)bpp;
                    int32_t lx;
                    if (kops_memeq_fast(cp, pp, (size_t)tw * (size_t)bpp, force_sc)) {
                        continue;
                    }
                    for (lx = 0; lx < tw; ++lx) {
                        const uint8_t *cpx = cp + (size_t)lx * (size_t)bpp;
                        const uint8_t *ppx = pp + (size_t)lx * (size_t)bpp;
                        if (cpx[0] != ppx[0] || cpx[1] != ppx[1] || cpx[2] != ppx[2] ||
                            (bpp == 4 && cpx[3] != ppx[3])) {
                            row_dirty = true;
                            if (lx < sx0) { sx0 = lx; }
                            if (lx + 1 > sx1) { sx1 = lx + 1; }
                        }
                    }
                } else if (tx >= rx0 && tx + tw <= rx1) {
                    if (!py_in_roi) {
                        row_dirty = true;
                        sx0 = 0;
                        sx1 = tw;
                    } else {
                        const uint8_t *prow = prev + (size_t)py * stride;
                        const int32_t px0 = tx - dx;
                        const int32_t px1 = px0 + tw;
                        int32_t lx;
                        if (px0 >= rx0 && px1 <= rx1) {
                            const uint8_t *cp = crow + (size_t)tx * (size_t)bpp;
                            const uint8_t *pp = prow + (size_t)px0 * (size_t)bpp;
                            if (kops_memeq_fast(cp, pp, (size_t)tw * (size_t)bpp, force_sc)) {
                                continue;
                            }
                        }
                        for (lx = 0; lx < tw; ++lx) {
                            const int32_t cx = tx + lx;
                            const int32_t px = cx - dx;
                            bool diff = (px < rx0 || px >= rx1);
                            if (!diff) {
                                const uint8_t *cp = crow + (size_t)cx * (size_t)bpp;
                                const uint8_t *pp = prow + (size_t)px * (size_t)bpp;
                                diff = (cp[0] != pp[0] || cp[1] != pp[1] || cp[2] != pp[2] ||
                                        (bpp == 4 && cp[3] != pp[3]));
                            }
                            if (diff) {
                                row_dirty = true;
                                if (lx < sx0) { sx0 = lx; }
                                if (lx + 1 > sx1) { sx1 = lx + 1; }
                            }
                        }
                    }
                } else {
                    const uint8_t *prow_same = prev + (size_t)cy * stride;
                    const uint8_t *prow_shift = py_in_roi ? (prev + (size_t)py * stride) : NULL;
                    int32_t lx;
                    for (lx = 0; lx < tw; ++lx) {
                        const int32_t cx = tx + lx;
                        bool diff;
                        if (cx >= rx0 && cx < rx1) {
                            const int32_t px = cx - dx;
                            diff = (!prow_shift || px < rx0 || px >= rx1);
                            if (!diff) {
                                const uint8_t *cp = crow + (size_t)cx * (size_t)bpp;
                                const uint8_t *pp = prow_shift + (size_t)px * (size_t)bpp;
                                diff = (cp[0] != pp[0] || cp[1] != pp[1] || cp[2] != pp[2] ||
                                        (bpp == 4 && cp[3] != pp[3]));
                            }
                        } else {
                            const uint8_t *cp = crow + (size_t)cx * (size_t)bpp;
                            const uint8_t *pp = prow_same + (size_t)cx * (size_t)bpp;
                            diff = (cp[0] != pp[0] || cp[1] != pp[1] || cp[2] != pp[2] ||
                                    (bpp == 4 && cp[3] != pp[3]));
                        }
                        if (diff) {
                            row_dirty = true;
                            if (lx < sx0) { sx0 = lx; }
                            if (lx + 1 > sx1) { sx1 = lx + 1; }
                        }
                    }
                }

                if (row_dirty) {
                    if ((uint8_t)ry < t_sy0[tx_idx]) { t_sy0[tx_idx] = (uint8_t)ry; }
                    t_sy1[tx_idx] = (uint8_t)(ry + 1);
                    t_sx0[tx_idx] = (uint8_t)sx0;
                    t_sx1[tx_idx] = (uint8_t)sx1;
                }
            }
        }

        for (tx_idx = 0; tx_idx < tiles_x; ++tx_idx) {
            if (t_sy0[tx_idx] < t_sy1[tx_idx] && t_sx0[tx_idx] < t_sx1[tx_idx]) {
                tile_spans[tx_idx] = ((uint32_t)t_sy0[tx_idx] << 24) |
                                     ((uint32_t)t_sy1[tx_idx] << 16) |
                                     ((uint32_t)t_sx0[tx_idx] << 8) |
                                     (uint32_t)t_sx1[tx_idx];
                dirty_count++;
            } else {
                tile_spans[tx_idx] = 0u;
            }
        }
        return dirty_count;
    }

    for (tx_idx = 0; tx_idx < tiles_x; ++tx_idx) {
        const int32_t tx = tx_idx * tile;
        const int32_t tw = (tx + tile <= fb_w) ? tile : (fb_w - tx);
        int32_t sy0 = th, sy1 = 0, sx0 = tw, sx1 = 0;
        bool tile_dirty = false;

        for (ry = 0; ry < th; ++ry) {
            const int32_t cy = ty + ry;
            const uint8_t *crow = curr + (size_t)cy * stride;
            const bool row_in_roi = (cy >= ry0 && cy < ry1);
            const int32_t py = cy - dy;
            const uint8_t *prow_same = prev + (size_t)cy * stride;
            const uint8_t *prow_shift = (row_in_roi && py >= ry0 && py < ry1) ? (prev + (size_t)py * stride) : NULL;
            int32_t lx;
            for (lx = 0; lx < tw; ++lx) {
                const int32_t cx = tx + lx;
                bool diff;
                if (row_in_roi && cx >= rx0 && cx < rx1) {
                    const int32_t px = cx - dx;
                    diff = (!prow_shift || px < rx0 || px >= rx1);
                    if (!diff) {
                        const uint8_t *cp = crow + (size_t)cx * (size_t)bpp;
                        const uint8_t *pp = prow_shift + (size_t)px * (size_t)bpp;
                        diff = (cp[0] != pp[0] || cp[1] != pp[1] || cp[2] != pp[2] ||
                                (bpp == 4 && cp[3] != pp[3]));
                    }
                } else {
                    const uint8_t *cp = crow + (size_t)cx * (size_t)bpp;
                    const uint8_t *pp = prow_same + (size_t)cx * (size_t)bpp;
                    diff = (cp[0] != pp[0] || cp[1] != pp[1] || cp[2] != pp[2] ||
                            (bpp == 4 && cp[3] != pp[3]));
                }
                if (diff) {
                    tile_dirty = true;
                    if (ry < sy0) { sy0 = ry; }
                    sy1 = ry + 1;
                    if (lx < sx0) { sx0 = lx; }
                    if (lx + 1 > sx1) { sx1 = lx + 1; }
                }
            }
        }
        if (tile_dirty && sy0 < sy1 && sx0 < sx1) {
            tile_spans[tx_idx] = ((uint32_t)(uint8_t)sy0 << 24) |
                                 ((uint32_t)(uint8_t)sy1 << 16) |
                                 ((uint32_t)(uint8_t)sx0 << 8) |
                                 (uint32_t)(uint8_t)sx1;
            dirty_count++;
        } else {
            tile_spans[tx_idx] = 0u;
        }
    }
    return dirty_count;
}

typedef struct kops_par_shift_ctx {
    const uint8_t *prev;
    const uint8_t *curr;
    int32_t fb_w, fb_h, bpp, rx0, ry0, rx1, ry1, dx, dy, tile, tiles_x, num_bands, n_workers;
    uint32_t *all_spans;
    int32_t *band_counts;
} kops_par_shift_ctx;

static void kops_par_shift_worker(void *arg, size_t widx)
{
    kops_par_shift_ctx *ctx = (kops_par_shift_ctx *)arg;
    const int32_t b0 = ((int32_t)widx * ctx->num_bands) / ctx->n_workers;
    const int32_t b1 = (((int32_t)widx + 1) * ctx->num_bands) / ctx->n_workers;
    int32_t b;
    for (b = b0; b < b1; ++b) {
        const int32_t ty = b * ctx->tile;
        const int32_t th = (ty + ctx->tile <= ctx->fb_h) ? ctx->tile : (ctx->fb_h - ty);
        ctx->band_counts[b] = kops_diff_shifted_band(
            ctx->prev, ctx->curr, ctx->fb_w, ctx->fb_h, ctx->bpp,
            ctx->rx0, ctx->ry0, ctx->rx1, ctx->ry1,
            ctx->dx, ctx->dy, ctx->tile, ctx->tiles_x, ty, th,
            ctx->all_spans + (size_t)b * (size_t)ctx->tiles_x);
    }
}

kops_diff_outcome kops_diff_shifted_rects_roi(const uint8_t *prev, const uint8_t *curr,
                                              int32_t fb_w, int32_t fb_h, int32_t bpp,
                                              const kops_rect *scroll_roi,
                                              int32_t dx, int32_t dy,
                                              int32_t tile, float cover_limit,
                                              kops_rect *rects_out, int32_t max_rects,
                                              int32_t *out_count, kops_rect *bbox_out)
{
    uint32_t stack_spans[4096];
    int32_t stack_counts[256];
    uint32_t *all_spans = stack_spans;
    int32_t *band_counts = stack_counts;
    int32_t rx0 = 0, ry0 = 0, rx1 = fb_w, ry1 = fb_h;
    int32_t tiles_x, num_bands;
    size_t total_tiles;
    kops_rect acc[64];
    int32_t n_acc = 0;
    bool overflow = false;
    int32_t min_x = fb_w, min_y = fb_h, max_x = 0, max_y = 0;
    size_t dirty_px = 0;
    int32_t b, tx_idx;
    kops_rect bbox;

    if (out_count) { *out_count = 0; }
    if (!prev || !curr || fb_w <= 0 || fb_h <= 0 || (bpp != 3 && bpp != 4) || tile <= 0) {
        return KOPS_DIFF_FULL;
    }
    if (dx == 0 && dy == 0) {
        return kops_tile_diff_rects(prev, curr, fb_w, fb_h, bpp, tile, cover_limit,
                                    rects_out, max_rects, out_count, bbox_out);
    }
    if (scroll_roi) {
        if (scroll_roi->x > rx0) { rx0 = scroll_roi->x; }
        if (scroll_roi->y > ry0) { ry0 = scroll_roi->y; }
        if (scroll_roi->x + scroll_roi->w < rx1) { rx1 = scroll_roi->x + scroll_roi->w; }
        if (scroll_roi->y + scroll_roi->h < ry1) { ry1 = scroll_roi->y + scroll_roi->h; }
        if (rx1 <= rx0 || ry1 <= ry0) {
            return kops_tile_diff_rects(prev, curr, fb_w, fb_h, bpp, tile, cover_limit,
                                        rects_out, max_rects, out_count, bbox_out);
        }
    }
    if (tile > 128) { tile = 128; }

    tiles_x = (fb_w + tile - 1) / tile;
    num_bands = (fb_h + tile - 1) / tile;
    total_tiles = (size_t)num_bands * (size_t)tiles_x;
    if (total_tiles > 4096u) {
        all_spans = (uint32_t *)malloc(total_tiles * sizeof(uint32_t));
        if (!all_spans) { return KOPS_DIFF_FULL; }
    }
    if (num_bands > 256) {
        band_counts = (int32_t *)malloc((size_t)num_bands * sizeof(int32_t));
        if (!band_counts) {
            if (all_spans != stack_spans) { free(all_spans); }
            return KOPS_DIFF_FULL;
        }
    }

    if ((size_t)fb_w * (size_t)fb_h >= (size_t)640 * 480 && num_bands >= 4) {
        kops_par_shift_ctx ctx;
        ctx.prev = prev;
        ctx.curr = curr;
        ctx.fb_w = fb_w;
        ctx.fb_h = fb_h;
        ctx.bpp = bpp;
        ctx.rx0 = rx0;
        ctx.ry0 = ry0;
        ctx.rx1 = rx1;
        ctx.ry1 = ry1;
        ctx.dx = dx;
        ctx.dy = dy;
        ctx.tile = tile;
        ctx.tiles_x = tiles_x;
        ctx.num_bands = num_bands;
        {
            static int sw_override = -1;
            if (sw_override < 0) {
                const char *env = getenv("KOPS_SHIFT_WORKERS");
                const int v = (env && env[0]) ? atoi(env) : 0;
                sw_override = (v >= 1 && v <= 16) ? v : 0;
            }
            if (sw_override > 0) {
                ctx.n_workers = (sw_override <= num_bands) ? sw_override : num_bands;
            } else {
                /* Cap at 6 P-core workers: memory-bandwidth-bound diff saturates DRAM
                 * at 6 P-cores; spawning 10 workers wakes E-cores and hurts tail latency. */
                ctx.n_workers = ((size_t)fb_w * (size_t)fb_h >= (size_t)1280 * 720 && num_bands >= 6) ? 6 : 4;
            }
        }
        ctx.all_spans = all_spans;
        ctx.band_counts = band_counts;
        kops_parallel_for((size_t)ctx.n_workers, kops_par_shift_worker, &ctx);
    } else {
        for (b = 0; b < num_bands; ++b) {
            const int32_t ty = b * tile;
            const int32_t th = (ty + tile <= fb_h) ? tile : (fb_h - ty);
            band_counts[b] = kops_diff_shifted_band(
                prev, curr, fb_w, fb_h, bpp, rx0, ry0, rx1, ry1,
                dx, dy, tile, tiles_x, ty, th,
                all_spans + (size_t)b * (size_t)tiles_x);
        }
    }

    for (b = 0; b < num_bands; ++b) {
        const int32_t ty = b * tile;
        const int32_t th = (ty + tile <= fb_h) ? tile : (fb_h - ty);
        const uint32_t *tile_span = all_spans + (size_t)b * (size_t)tiles_x;
        int32_t run_x0 = -1, run_x1 = 0, run_y0 = th, run_y1 = 0;
        if (band_counts[b] == 0) {
            continue;
        }
        for (tx_idx = 0; tx_idx <= tiles_x; ++tx_idx) {
            const uint32_t sp = (tx_idx < tiles_x) ? tile_span[tx_idx] : 0u;
            if (sp != 0u) {
                const int32_t tx = tx_idx * tile;
                const int32_t sy0 = (int32_t)((sp >> 24) & 0xFFu);
                const int32_t sy1 = (int32_t)((sp >> 16) & 0xFFu);
                const int32_t sx0 = tx + (int32_t)((sp >> 8) & 0xFFu);
                const int32_t sx1 = tx + (int32_t)(sp & 0xFFu);
                if (sx0 < min_x) { min_x = sx0; }
                if (sx1 > max_x) { max_x = sx1; }
                if (ty + sy0 < min_y) { min_y = ty + sy0; }
                if (ty + sy1 > max_y) { max_y = ty + sy1; }
                if (run_x0 < 0) {
                    run_x0 = sx0; run_x1 = sx1; run_y0 = sy0; run_y1 = sy1;
                } else {
                    run_x1 = sx1;
                    if (sy0 < run_y0) { run_y0 = sy0; }
                    if (sy1 > run_y1) { run_y1 = sy1; }
                }
            } else if (run_x0 >= 0) {
                const int32_t run_w = run_x1 - run_x0;
                const int32_t run_ry0 = ty + run_y0;
                const int32_t run_rh = (ty + run_y1) - run_ry0;
                dirty_px += (size_t)run_w * (size_t)run_rh;
                if (!overflow) {
                    bool extended = false;
                    int32_t k;
                    for (k = n_acc - 1; k >= 0; --k) {
                        if (acc[k].x == run_x0 && acc[k].w == run_w && acc[k].y + acc[k].h == run_ry0) {
                            acc[k].h += run_rh;
                            extended = true;
                            break;
                        }
                    }
                    if (!extended) {
                        if (n_acc < 64) {
                            acc[n_acc].x = run_x0;
                            acc[n_acc].y = run_ry0;
                            acc[n_acc].w = run_w;
                            acc[n_acc].h = run_rh;
                            n_acc++;
                        } else {
                            overflow = true;
                        }
                    }
                }
                run_x0 = -1; run_x1 = 0; run_y0 = th; run_y1 = 0;
            }
        }
    }

    if (band_counts != stack_counts) { free(band_counts); }
    if (all_spans != stack_spans) { free(all_spans); }

    if (dirty_px == 0) {
        if (bbox_out) { bbox_out->x = bbox_out->y = bbox_out->w = bbox_out->h = 0; }
        return KOPS_DIFF_NONE;
    }

    bbox.x = min_x;
    bbox.y = min_y;
    bbox.w = max_x - min_x;
    bbox.h = max_y - min_y;
    if (bbox_out) { *bbox_out = bbox; }

    {
        const double fb_area = (double)fb_w * (double)fb_h;
        const float cov = fb_area > 0.0 ? (float)((double)dirty_px / fb_area) : 1.0f;
        if (cov >= cover_limit) {
            if (rects_out && max_rects > 0) { rects_out[0] = bbox; }
            if (out_count) { *out_count = (rects_out && max_rects > 0) ? 1 : 0; }
            return KOPS_DIFF_FULL;
        }
    }

    if (rects_out && max_rects > 0) {
        if (overflow) {
            rects_out[0] = bbox;
            if (out_count) { *out_count = 1; }
        } else if (n_acc > max_rects) {
            const int32_t cn = kops_coalesce_rects(fb_w, fb_h, acc, n_acc, tile, 0u, rects_out, max_rects);
            if (cn > 0) {
                if (out_count) { *out_count = cn; }
            } else {
                rects_out[0] = bbox;
                if (out_count) { *out_count = 1; }
            }
        } else {
            int32_t i;
            for (i = 0; i < n_acc; ++i) { rects_out[i] = acc[i]; }
            if (out_count) { *out_count = n_acc; }
        }
    }
    return KOPS_DIFF_RECT;
}

kops_diff_outcome kops_diff_shifted_rects(const uint8_t *prev, const uint8_t *curr,
                                          int32_t fb_w, int32_t fb_h, int32_t bpp,
                                          int32_t dx, int32_t dy,
                                          int32_t tile, float cover_limit,
                                          kops_rect *rects_out, int32_t max_rects,
                                          int32_t *out_count, kops_rect *bbox_out)
{
    return kops_diff_shifted_rects_roi(prev, curr, fb_w, fb_h, bpp, NULL,
                                       dx, dy, tile, cover_limit,
                                       rects_out, max_rects, out_count, bbox_out);
}

int32_t kops_inplace_scroll_strip_count(const kops_rect *shift_box, int32_t dx, int32_t dy)
{
    int32_t step, copy_len;
    if (!shift_box || shift_box->w <= 0 || shift_box->h <= 0) {
        return 0;
    }
    if ((dx == 0) == (dy == 0)) {
        return 0;
    }
    if (dx != 0) {
        step = dx > 0 ? dx : -dx;
        copy_len = shift_box->w - step;
    } else {
        step = dy > 0 ? dy : -dy;
        copy_len = shift_box->h - step;
    }
    if (step <= 0 || copy_len <= 0) {
        return 0;
    }
    return (copy_len + step - 1) / step;
}

size_t kops_emit_inplace_scroll_apcs(char *dst, size_t dst_cap,
                                     uint32_t image_id, uint32_t frame_num,
                                     const kops_rect *shift_box, int32_t dx, int32_t dy)
{
    size_t pos = 0;
    if (!dst || dst_cap == 0 || image_id == 0 || frame_num == 0 ||
        kops_inplace_scroll_strip_count(shift_box, dx, dy) <= 0) {
        return 0;
    }
    if (dx < 0) {
        const int32_t step = -dx;
        const int32_t copy_w = shift_box->w - step;
        int32_t off;
        for (off = 0; off < copy_w; off += step) {
            const int32_t sw = (off + step <= copy_w) ? step : (copy_w - off);
            const int32_t dx_i = shift_box->x + off;
            const int32_t sx_i = dx_i + step;
            const size_t n = kops_format_compose_apc(dst + pos, dst_cap - pos, image_id,
                                                     frame_num, frame_num, sx_i, shift_box->y,
                                                     dx_i, shift_box->y, sw, shift_box->h);
            if (n == 0) { return 0; }
            pos += n;
        }
    } else if (dx > 0) {
        const int32_t step = dx;
        int32_t rem = shift_box->w - step;
        while (rem > 0) {
            const int32_t sw = (rem >= step) ? step : rem;
            const int32_t sx_i = shift_box->x + (rem - sw);
            const int32_t dx_i = sx_i + step;
            const size_t n = kops_format_compose_apc(dst + pos, dst_cap - pos, image_id,
                                                     frame_num, frame_num, sx_i, shift_box->y,
                                                     dx_i, shift_box->y, sw, shift_box->h);
            if (n == 0) { return 0; }
            pos += n;
            rem -= sw;
        }
    } else if (dy < 0) {
        const int32_t step = -dy;
        const int32_t copy_h = shift_box->h - step;
        int32_t off;
        for (off = 0; off < copy_h; off += step) {
            const int32_t sh = (off + step <= copy_h) ? step : (copy_h - off);
            const int32_t dy_i = shift_box->y + off;
            const int32_t sy_i = dy_i + step;
            const size_t n = kops_format_compose_apc(dst + pos, dst_cap - pos, image_id,
                                                     frame_num, frame_num, shift_box->x, sy_i,
                                                     shift_box->x, dy_i, shift_box->w, sh);
            if (n == 0) { return 0; }
            pos += n;
        }
    } else {
        const int32_t step = dy;
        int32_t rem = shift_box->h - step;
        while (rem > 0) {
            const int32_t sh = (rem >= step) ? step : rem;
            const int32_t sy_i = shift_box->y + (rem - sh);
            const int32_t dy_i = sy_i + step;
            const size_t n = kops_format_compose_apc(dst + pos, dst_cap - pos, image_id,
                                                     frame_num, frame_num, shift_box->x, sy_i,
                                                     shift_box->x, dy_i, shift_box->w, sh);
            if (n == 0) { return 0; }
            pos += n;
            rem -= sh;
        }
    }
    return pos;
}
