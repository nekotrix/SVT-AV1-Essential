/*
 * This source code is subject to the terms of the BSD 2 Clause License and
 * the Alliance for Open Media Patent License 1.0 in LICENSE and PATENTS.
 */

#include "EbConfigMacros.h"

#if CONFIG_ENABLE_FILM_GRAIN
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "film_grain_analysis.h"
#include "noise_util.h"
#include "aom_dsp_rtcd.h"

#define FGA_BLOCK_SIZE 32
#define FGA_MAX_BLOCKS 256
#define FGA_INTERVAL 11
#define FGA_HOLD_FRAMES 48

typedef struct SvtFgaFrame {
    const uint16_t* plane[3];
    int             stride[3];
    int             width, height, bit_depth;
} SvtFgaFrame;

typedef struct SvtFgaStats {
    int    flat_blocks, used_blocks, neighbours, scene_cut;
    double noise_std;
} SvtFgaStats;

typedef struct FgaMotion {
    int dx, dy;
    int sad;
} FgaMotion;

struct SvtFgaContext {
    int                width, height, bit_depth;
    int                blocks_w, blocks_h, motion_w, motion_h, coarse_w, coarse_h;
    uint16_t*          coarse[3];
    int16_t*           residual[3];
    uint8_t*           flat;
    uint8_t*           luma_bin;
    double*            variance;
    double*            scratch;
    FgaMotion*         motion[2];
    AomNoiseModel      model;
    AomFilmGrain       last_grain;
    double             last_variance;
    int                failures;
    int                variance_jump_pending;
    int                awaiting_estimate;
    uint16_t*          input[3];
    uint16_t*          future[3];
    uint16_t*          previous[3];
    uint16_t*          denoised[3];
    double             noise_std[3];
    int                have_previous;
    int                have_prev_frame;
    int                until_analysis;
    int                denoise;
    int                denoised_ready;
};

SvtFgaContext* svt_aom_fga_create(int width, int height, int bit_depth) {
    if (width < 32 || height < 32 || (width & 1) || (height & 1) || (bit_depth != 8 && bit_depth != 10)) {
        return NULL;
    }
    SvtFgaContext* ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    ctx->width       = width;
    ctx->height      = height;
    ctx->bit_depth   = bit_depth;
    ctx->blocks_w    = (width + 31) / 32;
    ctx->blocks_h    = (height + 31) / 32;
    ctx->motion_w    = (width + 15) / 16;
    ctx->motion_h    = (height + 15) / 16;
    ctx->coarse_w    = (width + 3) / 4;
    ctx->coarse_h    = (height + 3) / 4;
    const int blocks = ctx->blocks_w * ctx->blocks_h;
    ctx->flat        = calloc(blocks, 1);
    ctx->luma_bin    = calloc(blocks, 1);
    ctx->variance    = calloc(blocks, sizeof(*ctx->variance));
    ctx->scratch     = calloc(blocks, sizeof(*ctx->scratch));
    for (int i = 0; i < 3; ++i) {
        ctx->coarse[i]       = calloc((size_t)ctx->coarse_w * ctx->coarse_h, sizeof(uint16_t));
        const size_t samples = (size_t)(width >> (i > 0)) * (height >> (i > 0));
        ctx->residual[i]     = calloc(samples, sizeof(int16_t));
        ctx->input[i]        = calloc(samples, sizeof(uint16_t));
        ctx->future[i]       = calloc(samples, sizeof(uint16_t));
        ctx->previous[i]     = calloc(samples, sizeof(uint16_t));
        if (!ctx->coarse[i] || !ctx->residual[i] || !ctx->input[i] || !ctx->future[i] || !ctx->previous[i]) {
            goto fail;
        }
    }
    for (int i = 0; i < 2; ++i) {
        ctx->motion[i] = calloc((size_t)ctx->motion_w * ctx->motion_h, sizeof(FgaMotion));
        if (!ctx->motion[i]) {
            goto fail;
        }
    }
    const AomNoiseModelParams params = {AOM_NOISE_SHAPE_SQUARE, 3, bit_depth, 1};
    if (!ctx->flat || !ctx->luma_bin || !ctx->variance || !ctx->scratch ||
        !svt_aom_noise_model_init(&ctx->model, params)) {
        goto fail;
    }
    return ctx;
fail:
    svt_aom_fga_free(ctx);
    return NULL;
}

void svt_aom_fga_free(SvtFgaContext* ctx) {
    if (!ctx) {
        return;
    }
    for (int i = 0; i < 3; ++i) {
        free(ctx->coarse[i]);
        free(ctx->residual[i]);
        free(ctx->input[i]);
        free(ctx->future[i]);
        free(ctx->previous[i]);
        free(ctx->denoised[i]);
    }
    free(ctx->motion[0]);
    free(ctx->motion[1]);
    free(ctx->flat);
    free(ctx->luma_bin);
    free(ctx->variance);
    free(ctx->scratch);
    svt_aom_noise_model_free(&ctx->model);
    free(ctx);
}

static void downsample(const SvtFgaFrame* frame, uint16_t* dst, int stride) {
    const int       w4  = frame->width & ~3;
    const int       h4  = frame->height & ~3;
    const uint16_t* src = frame->plane[0];
    const int       ss  = frame->stride[0];
    for (int y = 0; y < h4; y += 4) {
        const uint16_t* r0  = src + y * ss;
        const uint16_t* r1  = r0 + ss;
        const uint16_t* r2  = r1 + ss;
        const uint16_t* r3  = r2 + ss;
        uint16_t*       out = dst + (y >> 2) * stride;
        for (int x = 0; x < w4; x += 4) {
            const int sum = r0[x] + r0[x + 1] + r0[x + 2] + r0[x + 3] + r1[x] + r1[x + 1] + r1[x + 2] + r1[x + 3] +
                r2[x] + r2[x + 1] + r2[x + 2] + r2[x + 3] + r3[x] + r3[x + 1] + r3[x + 2] + r3[x + 3];
            out[x >> 2] = (uint16_t)((sum + 8) >> 4);
        }
        if (w4 < frame->width) {
            int sum = 0, count = 0;
            for (int dy = y; dy < y + 4; ++dy) {
                for (int dx = w4; dx < frame->width; ++dx) {
                    sum += src[dy * ss + dx];
                    ++count;
                }
            }
            out[w4 >> 2] = (uint16_t)((sum + count / 2) / count);
        }
    }
    for (int y = h4; y < frame->height; y += 4) {
        for (int x = 0; x < frame->width; x += 4) {
            int sum = 0, count = 0;
            for (int dy = y; dy < AOMMIN(y + 4, frame->height); ++dy) {
                for (int dx = x; dx < AOMMIN(x + 4, frame->width); ++dx) {
                    sum += src[dy * ss + dx];
                    ++count;
                }
            }
            dst[(y >> 2) * stride + (x >> 2)] = (uint16_t)((sum + count / 2) / count);
        }
    }
}

static int read_luma_sample(const EbPictureBufferDesc* pic, int bit_depth, int x, int y) {
    int value = pic->buffer[0][y * pic->stride[0] + x];
    if (bit_depth > 8) {
        value = (value << 2) |
            ((pic->buffer_bit_inc[0][y * (pic->stride_bit_inc[0] >> 2) + (x >> 2)] >> (6 - 2 * (x & 3))) & 3);
    }
    return value;
}

static void downsample_picture(const SvtFgaContext* ctx, const EbPictureBufferDesc* pic, uint16_t* dst) {
    const int      w4  = ctx->width & ~3;
    const int      h4  = ctx->height & ~3;
    const int      ss  = pic->stride[0];
    const uint8_t* src = pic->buffer[0];
    if (ctx->bit_depth == 8) {
        for (int y = 0; y < h4; y += 4) {
            const uint8_t* r0  = src + y * ss;
            const uint8_t* r1  = r0 + ss;
            const uint8_t* r2  = r1 + ss;
            const uint8_t* r3  = r2 + ss;
            uint16_t*      out = dst + (y >> 2) * ctx->coarse_w;
            for (int x = 0; x < w4; x += 4) {
                const int sum = r0[x] + r0[x + 1] + r0[x + 2] + r0[x + 3] + r1[x] + r1[x + 1] + r1[x + 2] + r1[x + 3] +
                    r2[x] + r2[x + 1] + r2[x + 2] + r2[x + 3] + r3[x] + r3[x + 1] + r3[x + 2] + r3[x + 3];
                out[x >> 2] = (uint16_t)((sum + 8) >> 4);
            }
            if (w4 < ctx->width) {
                int sum = 0, count = 0;
                for (int dy = y; dy < y + 4; ++dy) {
                    for (int dx = w4; dx < ctx->width; ++dx) {
                        sum += src[dy * ss + dx];
                        ++count;
                    }
                }
                out[w4 >> 2] = (uint16_t)((sum + count / 2) / count);
            }
        }
    } else {
        const uint8_t* inc        = pic->buffer_bit_inc[0];
        const int      inc_stride = pic->stride_bit_inc[0] >> 2;
        for (int y = 0; y < h4; y += 4) {
            const uint8_t* r0  = src + y * ss;
            const uint8_t* r1  = r0 + ss;
            const uint8_t* r2  = r1 + ss;
            const uint8_t* r3  = r2 + ss;
            const uint8_t* i0  = inc + y * inc_stride;
            const uint8_t* i1  = i0 + inc_stride;
            const uint8_t* i2  = i1 + inc_stride;
            const uint8_t* i3  = i2 + inc_stride;
            uint16_t*      out = dst + (y >> 2) * ctx->coarse_w;
            for (int x = 0; x < w4; x += 4) {
                const int cx = x >> 2;
                const int hi = r0[x] + r0[x + 1] + r0[x + 2] + r0[x + 3] + r1[x] + r1[x + 1] + r1[x + 2] + r1[x + 3] +
                    r2[x] + r2[x + 1] + r2[x + 2] + r2[x + 3] + r3[x] + r3[x + 1] + r3[x + 2] + r3[x + 3];
                const uint8_t b0 = i0[cx], b1 = i1[cx], b2 = i2[cx], b3 = i3[cx];
                const int     lo = ((b0 >> 6) & 3) + ((b0 >> 4) & 3) + ((b0 >> 2) & 3) + (b0 & 3) + ((b1 >> 6) & 3) +
                    ((b1 >> 4) & 3) + ((b1 >> 2) & 3) + (b1 & 3) + ((b2 >> 6) & 3) + ((b2 >> 4) & 3) + ((b2 >> 2) & 3) +
                    (b2 & 3) + ((b3 >> 6) & 3) + ((b3 >> 4) & 3) + ((b3 >> 2) & 3) + (b3 & 3);
                out[cx] = (uint16_t)((((hi << 2) + lo) + 8) >> 4);
            }
            if (w4 < ctx->width) {
                int sum = 0, count = 0;
                for (int dy = y; dy < y + 4; ++dy) {
                    for (int dx = w4; dx < ctx->width; ++dx) {
                        sum += read_luma_sample(pic, ctx->bit_depth, dx, dy);
                        ++count;
                    }
                }
                out[w4 >> 2] = (uint16_t)((sum + count / 2) / count);
            }
        }
    }
    for (int y = h4; y < ctx->height; y += 4) {
        for (int x = 0; x < ctx->width; x += 4) {
            int sum = 0, count = 0;
            for (int dy = y; dy < AOMMIN(y + 4, ctx->height); ++dy) {
                for (int dx = x; dx < AOMMIN(x + 4, ctx->width); ++dx) {
                    sum += read_luma_sample(pic, ctx->bit_depth, dx, dy);
                    ++count;
                }
            }
            dst[(y >> 2) * ctx->coarse_w + (x >> 2)] = (uint16_t)((sum + count / 2) / count);
        }
    }
}

static int coarse_sad(const SvtFgaContext* ctx, const uint16_t* ref, int x, int y, int dx, int dy, int w, int h) {
    int sad = 0;
    for (int row = 0; row < h; ++row) {
        for (int col = 0; col < w; ++col) {
            sad += abs(ctx->coarse[0][(y + row) * ctx->coarse_w + x + col] -
                       ref[(y + row + dy) * ctx->coarse_w + x + col + dx]);
        }
    }
    return sad;
}

static int full_sad(const SvtFgaFrame* source, const SvtFgaFrame* ref, int x, int y, int dx, int dy, int w, int h) {
    int sad = 0;
    for (int row = 0; row < h; ++row) {
        for (int col = 0; col < w; ++col) {
            sad += abs(source->plane[0][(y + row) * source->stride[0] + x + col] -
                       ref->plane[0][(y + row + dy) * ref->stride[0] + x + col + dx]);
        }
    }
    return sad;
}

static double find_motion(SvtFgaContext* ctx, const SvtFgaFrame* source, const SvtFgaFrame* reference, int ref_index) {
    const uint16_t* ref     = ctx->coarse[ref_index + 1];
    double          sad_sum = 0;
    int             count   = 0;
    const int       range   = ctx->width > 2048 ? 5 : 3;
    for (int by = 0; by < ctx->motion_h; ++by) {
        for (int bx = 0; bx < ctx->motion_w; ++bx) {
            if (!ctx->flat[(by / 2) * ctx->blocks_w + bx / 2]) {
                continue;
            }
            const int x = bx * 4, y = by * 4;
            const int w = AOMMIN(4, ctx->coarse_w - x), h = AOMMIN(4, ctx->coarse_h - y);
            FgaMotion best  = {0, 0, coarse_sad(ctx, ref, x, y, 0, 0, w, h)};
            int       score = 17 * best.sad;
            for (int dy = -range; dy <= range; ++dy) {
                if (y + dy < 0 || y + dy + h > ctx->coarse_h) {
                    continue;
                }
                for (int dx = -range; dx <= range; ++dx) {
                    if ((!dx && !dy) || x + dx < 0 || x + dx + w > ctx->coarse_w) {
                        continue;
                    }
                    int sad = coarse_sad(ctx, ref, x, y, dx, dy, w, h);
                    if (sad * 20 < score) {
                        score = sad * 20;
                        best  = (FgaMotion){dx * 4, dy * 4, sad};
                    }
                }
            }
            {
                const int px = bx * 16, py = by * 16;
                const int pw = AOMMIN(16, ctx->width - px), ph = AOMMIN(16, ctx->height - py);
                const int zero_sad        = full_sad(source, reference, px, py, 0, 0, pw, ph);
                best.dx                   = AOMMAX(-px, AOMMIN(ctx->width - px - pw, best.dx));
                best.dy                   = AOMMAX(-py, AOMMIN(ctx->height - py - ph, best.dy));
                best.sad                  = full_sad(source, reference, px, py, best.dx, best.dy, pw, ph);
                const FgaMotion starts[2] = {best, {0, 0, zero_sad}};
                for (int start = 0; start < 2; ++start) {
                    FgaMotion candidate = starts[start];
                    for (int step = 2; step; step /= 2) {
                        const FgaMotion centre = candidate;
                        for (int dy = -step; dy <= step; dy += step) {
                            const int ry = py + centre.dy + dy;
                            if (ry < 0 || ry + ph > ctx->height) {
                                continue;
                            }
                            for (int dx = -step; dx <= step; dx += step) {
                                const int rx = px + centre.dx + dx;
                                if (rx < 0 || rx + pw > ctx->width) {
                                    continue;
                                }
                                const int value = full_sad(
                                    source, reference, px, py, centre.dx + dx, centre.dy + dy, pw, ph);
                                if (value < candidate.sad ||
                                    (value == candidate.sad &&
                                     abs(centre.dx + dx) + abs(centre.dy + dy) <
                                         abs(candidate.dx) + abs(candidate.dy))) {
                                    candidate = (FgaMotion){centre.dx + dx, centre.dy + dy, value};
                                }
                            }
                        }
                    }
                    if (candidate.sad < best.sad ||
                        (candidate.sad == best.sad &&
                         abs(candidate.dx) + abs(candidate.dy) < abs(best.dx) + abs(best.dy))) {
                        best = candidate;
                    }
                }
                if (20 * best.sad >= 17 * zero_sad) {
                    best = (FgaMotion){0, 0, zero_sad};
                }
            }
            ctx->motion[ref_index][by * ctx->motion_w + bx] = best;
            sad_sum += best.sad;
            count += AOMMIN(16, ctx->width - bx * 16) * AOMMIN(16, ctx->height - by * 16);
        }
    }
    return count ? sad_sum / count / (1 << (ctx->bit_depth - 8)) : 0;
}

// Exclude uniform near-black letterbox/pillarbox margins so static bars do not skew cut detection.
static void find_coarse_bounds(const SvtFgaContext* ctx, int ref_index, int* x0_out, int* y0_out, int* x1_out,
                               int* y1_out) {
    const int       cw      = ctx->coarse_w;
    const int       ch      = ctx->coarse_h;
    const int       s8      = 1 << (ctx->bit_depth - 8);
    const uint16_t  dark_hi = (uint16_t)(22 * s8);
    const uint16_t  span_hi = (uint16_t)(2 * s8);
    const uint16_t* a       = ctx->coarse[0];
    const uint16_t* b       = ctx->coarse[ref_index + 1];

    int y0 = 0, y1 = ch, x0 = 0, x1 = cw;
    while (y0 < y1) {
        uint16_t  min_a = UINT16_MAX, max_a = 0, min_b = UINT16_MAX, max_b = 0;
        const int off = y0 * cw;
        for (int x = 0; x < cw; ++x) {
            const uint16_t va = a[off + x], vb = b[off + x];
            if (va < min_a) {
                min_a = va;
            }
            if (va > max_a) {
                max_a = va;
            }
            if (vb < min_b) {
                min_b = vb;
            }
            if (vb > max_b) {
                max_b = vb;
            }
        }
        if (max_a <= dark_hi && max_b <= dark_hi && (max_a - min_a) <= span_hi && (max_b - min_b) <= span_hi) {
            ++y0;
        } else {
            break;
        }
    }
    while (y1 > y0) {
        uint16_t  min_a = UINT16_MAX, max_a = 0, min_b = UINT16_MAX, max_b = 0;
        const int off = (y1 - 1) * cw;
        for (int x = 0; x < cw; ++x) {
            const uint16_t va = a[off + x], vb = b[off + x];
            if (va < min_a) {
                min_a = va;
            }
            if (va > max_a) {
                max_a = va;
            }
            if (vb < min_b) {
                min_b = vb;
            }
            if (vb > max_b) {
                max_b = vb;
            }
        }
        if (max_a <= dark_hi && max_b <= dark_hi && (max_a - min_a) <= span_hi && (max_b - min_b) <= span_hi) {
            --y1;
        } else {
            break;
        }
    }
    while (x0 < x1) {
        uint16_t min_a = UINT16_MAX, max_a = 0, min_b = UINT16_MAX, max_b = 0;
        for (int y = y0; y < y1; ++y) {
            const uint16_t va = a[y * cw + x0], vb = b[y * cw + x0];
            if (va < min_a) {
                min_a = va;
            }
            if (va > max_a) {
                max_a = va;
            }
            if (vb < min_b) {
                min_b = vb;
            }
            if (vb > max_b) {
                max_b = vb;
            }
        }
        if (max_a <= dark_hi && max_b <= dark_hi && (max_a - min_a) <= span_hi && (max_b - min_b) <= span_hi) {
            ++x0;
        } else {
            break;
        }
    }
    while (x1 > x0) {
        uint16_t min_a = UINT16_MAX, max_a = 0, min_b = UINT16_MAX, max_b = 0;
        for (int y = y0; y < y1; ++y) {
            const uint16_t va = a[y * cw + x1 - 1], vb = b[y * cw + x1 - 1];
            if (va < min_a) {
                min_a = va;
            }
            if (va > max_a) {
                max_a = va;
            }
            if (vb < min_b) {
                min_b = vb;
            }
            if (vb > max_b) {
                max_b = vb;
            }
        }
        if (max_a <= dark_hi && max_b <= dark_hi && (max_a - min_a) <= span_hi && (max_b - min_b) <= span_hi) {
            --x1;
        } else {
            break;
        }
    }
    if (x1 - x0 < 8 || y1 - y0 < 8) {
        x0 = 0;
        y0 = 0;
        x1 = cw;
        y1 = ch;
    }
    *x0_out = x0;
    *y0_out = y0;
    *x1_out = x1;
    *y1_out = y1;
}

static double histogram_distance(const SvtFgaContext* ctx, int ref_index) {
    int       hist[2][32] = {{0}};
    int       x0, y0, x1, y1;
    find_coarse_bounds(ctx, ref_index, &x0, &y0, &x1, &y1);
    const int cw    = ctx->coarse_w;
    const int count = (x1 - x0) * (y1 - y0);
    for (int y = y0; y < y1; ++y) {
        const int off = y * cw;
        for (int x = x0; x < x1; ++x) {
            ++hist[0][ctx->coarse[0][off + x] >> (ctx->bit_depth - 5)];
            ++hist[1][ctx->coarse[ref_index + 1][off + x] >> (ctx->bit_depth - 5)];
        }
    }
    double distance = 0;
    for (int i = 0; i < 32; ++i) {
        distance += abs(hist[0][i] - hist[1][i]);
    }
    return distance / count;
}

static double coarse_correlation(const SvtFgaContext* ctx, int ref_index) {
    int x0, y0, x1, y1;
    find_coarse_bounds(ctx, ref_index, &x0, &y0, &x1, &y1);
    const int    cw    = ctx->coarse_w;
    const int    count = (x1 - x0) * (y1 - y0);
    const double s8_sq = (double)(1 << (2 * (ctx->bit_depth - 8)));
    double       sum_a = 0, sum_b = 0, sum_a2 = 0, sum_b2 = 0, sum_ab = 0;
    for (int y = y0; y < y1; ++y) {
        const int off = y * cw;
        for (int x = x0; x < x1; ++x) {
            const double a = ctx->coarse[0][off + x];
            const double b = ctx->coarse[ref_index + 1][off + x];
            sum_a += a;
            sum_b += b;
            sum_a2 += a * a;
            sum_b2 += b * b;
            sum_ab += a * b;
        }
    }
    const double mean_a = sum_a / count;
    const double mean_b = sum_b / count;
    const double va     = sum_a2 / count - mean_a * mean_a;
    const double vb     = sum_b2 / count - mean_b * mean_b;
    if (va <= 1e-6 * s8_sq || vb <= 1e-6 * s8_sq) {
        return 0.0;
    }
    return (sum_ab / count - mean_a * mean_b) / sqrt(va * vb);
}

static int is_scene_cut(const SvtFgaContext* ctx, int ref_index) {
    return histogram_distance(ctx, ref_index) > 0.5 && coarse_correlation(ctx, ref_index) < 0.70;
}

static int compare_double(const void* a, const void* b) {
    const double x = *(const double*)a, y = *(const double*)b;
    return (x > y) - (x < y);
}

// Use a median-deviation limit to reject texture outliers.
static double outlier_threshold(double* values, int count) {
    qsort(values, count, sizeof(*values), compare_double);
    const double center = values[count / 2];
    for (int i = 0; i < count; ++i) {
        values[i] = fabs(values[i] - center);
    }
    qsort(values, count, sizeof(*values), compare_double);
    return center + 4.5 * values[count / 2];
}

static int reset_model(SvtFgaContext* ctx) {
    const AomNoiseModelParams params = {AOM_NOISE_SHAPE_SQUARE, 3, ctx->bit_depth, 1};
    svt_aom_noise_model_free(&ctx->model);
    memset(&ctx->last_grain, 0, sizeof(ctx->last_grain));
    ctx->last_variance         = 0;
    ctx->failures              = 0;
    ctx->variance_jump_pending = 0;
    ctx->awaiting_estimate     = 0;
    ctx->noise_std[0]          = 0;
    ctx->noise_std[1]          = 0;
    ctx->noise_std[2]          = 0;
    return svt_aom_noise_model_init(&ctx->model, params);
}

static int valid_frame(const SvtFgaContext* ctx, const SvtFgaFrame* frame, int packed) {
    if (frame->width != ctx->width || frame->height != ctx->height || frame->bit_depth != ctx->bit_depth) {
        return 0;
    }
    for (int c = 0; c < 3; ++c) {
        const int width = ctx->width >> (c > 0);
        if (!frame->plane[c] || frame->stride[c] < width || (packed && frame->stride[c] != width)) {
            return 0;
        }
    }
    return 1;
}

typedef struct FgaBlockMetrics {
    double mean, var, hp_var, low_var, m4, trace, e1, e2;
} FgaBlockMetrics;

static void detrend_u16_block(const uint16_t* plane, int stride, int x0, int y0, int w, int h, double* d,
                              double* mean_out) {
    int64_t sum = 0, sx = 0, sy = 0;
    for (int y = 0; y < h; ++y) {
        const uint16_t* row     = plane + (y0 + y) * stride + x0;
        int64_t         row_sum = 0, row_sx = 0;
        for (int x = 0; x < w; ++x) {
            const int64_t raw = row[x];
            row_sum += raw;
            row_sx += (int64_t)(2 * x - w + 1) * raw;
        }
        sum += row_sum;
        sx += row_sx;
        sy += (int64_t)(2 * y - h + 1) * row_sum;
    }
    const double count  = (double)(w * h);
    const double mean   = (double)sum / count;
    const double norm_x = w > 1 ? 3.0 / (count * ((double)w * w - 1.0)) : 0.0;
    const double norm_y = h > 1 ? 3.0 / (count * ((double)h * h - 1.0)) : 0.0;
    const double sx_d   = (double)sx * norm_x;
    const double sy_d   = (double)sy * norm_y;
    const double step_x = 2.0 * sx_d;
    for (int y = 0; y < h; ++y) {
        const uint16_t* row  = plane + (y0 + y) * stride + x0;
        double*         dst  = d + y * w;
        double          pred = mean + sy_d * (2 * y - h + 1) + sx_d * (1 - w);
        for (int x = 0; x < w; ++x) {
            dst[x] = (double)row[x] - pred;
            pred += step_x;
        }
    }
    *mean_out = mean;
}

static double block_low_var_d(const double* d, int w, int h) {
    const int cw = w / 4, ch = h / 4;
    if (cw < 2 || ch < 2) {
        return 0.0;
    }
    double cell_sum = 0, cell_sq = 0;
    for (int cy = 0; cy < ch; ++cy) {
        for (int cx = 0; cx < cw; ++cx) {
            double s = 0;
            for (int dy = 0; dy < 4; ++dy) {
                const double* row = d + (cy * 4 + dy) * w + cx * 4;
                s += row[0] + row[1] + row[2] + row[3];
            }
            const double avg = s / 16.0;
            cell_sum += avg;
            cell_sq += avg * avg;
        }
    }
    const int cn = cw * ch;
    return AOMMAX(0.0, cell_sq / cn - (cell_sum / cn) * (cell_sum / cn));
}

static double block_hp_var_d(const double* d, int w, int h) {
    const int hp_n = (w - 1) * (h - 1);
    if (hp_n <= 0) {
        return 0.0;
    }
    double hp_sum = 0, hp_sq = 0;
    for (int y = 1; y < h; ++y) {
        for (int x = 1; x < w; ++x) {
            const int    p = y * w + x;
            const double v = (d[p] - d[p - 1] - d[p - w] + d[p - w - 1]) * 0.5;
            hp_sum += v;
            hp_sq += v * v;
        }
    }
    return AOMMAX(0.0, hp_sq / hp_n - (hp_sum / hp_n) * (hp_sum / hp_n));
}

static int check_grain_like_d(const double* d, int w, int h, int is_chroma, double s8_sq, FgaBlockMetrics* out) {
    const int n  = w * h;
    double    sq = 0, fourth = 0;
    for (int i = 0; i < n; ++i) {
        const double v2 = d[i] * d[i];
        sq += v2;
        fourth += v2 * v2;
    }
    const double var = sq / n;
    if (var > (is_chroma ? 25.0 : 64.0) * s8_sq) {
        return 0;
    }
    const double m4 = fourth / n;
    if (m4 > (is_chroma ? 6.0 : 5.5) * var * var + 1.0 * s8_sq * var) {
        return 0;
    }

    const double low_var = block_low_var_d(d, w, h);
    if (low_var > (is_chroma ? 0.60 : 0.58) * var + 0.15 * s8_sq) {
        return 0;
    }

    const double hp_var = block_hp_var_d(d, w, h);
    if (var > 18.0 * hp_var + 0.25 * s8_sq) {
        return 0;
    }

    double trace = 0.0, e1 = 0.0, e2 = 0.0;
    if (!is_chroma && var > 0.09 * s8_sq && w >= 3 && h >= 3) {
        double gxx = 0, gxy = 0, gyy = 0;
        for (int y = 1; y < h - 1; ++y) {
            for (int x = 1; x < w - 1; ++x) {
                const int    p  = y * w + x;
                const double gx = (d[p + 1] - d[p - 1]) * 0.5;
                const double gy = (d[p + w] - d[p - w]) * 0.5;
                gxx += gx * gx;
                gxy += gx * gy;
                gyy += gy * gy;
            }
        }
        const int gn = (w - 2) * (h - 2);
        gxx /= gn;
        gxy /= gn;
        gyy /= gn;
        trace             = gxx + gyy;
        const double disc = AOMMAX(0.0, (gxx - gyy) * (gxx - gyy) + 4.0 * gxy * gxy);
        e1                = 0.5 * (trace + sqrt(disc));
        e2                = AOMMAX(0.0, 0.5 * (trace - sqrt(disc)));
        if (trace > 64.0 * s8_sq || (trace > 0.25 * s8_sq && e1 > 2.8 * e2)) {
            return 0;
        }
    }

    if (out) {
        out->var     = var;
        out->hp_var  = hp_var;
        out->low_var = low_var;
        out->m4      = m4;
        out->trace   = trace;
        out->e1      = e1;
        out->e2      = e2;
    }
    return 1;
}

static int spatial_residual(SvtFgaContext* ctx, const SvtFgaFrame* source) {
    double       d[32 * 32];
    const double s8_sq = (double)(1 << (2 * (ctx->bit_depth - 8)));
    for (int c = 0; c < 3; ++c) {
        const int sub = c > 0, size = 32 >> sub;
        const int width = ctx->width >> sub, height = ctx->height >> sub;
        for (int by = 0; by < ctx->blocks_h; ++by) {
            for (int bx = 0; bx < ctx->blocks_w; ++bx) {
                const int i = by * ctx->blocks_w + bx;
                if (!ctx->flat[i]) {
                    continue;
                }
                const int w = AOMMIN(size, width - bx * size), h = AOMMIN(size, height - by * size);
                double    mean = 0;
                detrend_u16_block(source->plane[c], source->stride[c], bx * size, by * size, w, h, d, &mean);
                if (!c) {
                    const int n        = w * h;
                    double    variance = 0, third = 0, fourth = 0;
                    for (int j = 0; j < n; ++j) {
                        const double v  = d[j];
                        const double v2 = v * v;
                        variance += v2;
                        third += v2 * v;
                        fourth += v2 * v2;
                    }
                    variance /= n;
                    third /= n;
                    fourth /= n;
                    // Reject edges and regular patterns when spatial texture variance is significant.
                    if (variance > 0.5 * s8_sq &&
                        (fourth < 2.2 * variance * variance || fourth > 5.0 * variance * variance ||
                         fabs(third) > 0.6 * pow(variance, 1.5))) {
                        ctx->flat[i] = 0;
                        continue;
                    }
                }
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        ctx->residual[c][(by * size + y) * width + bx * size + x] = (int16_t)lrint(d[y * w + x] * 4.0);
                    }
                }
            }
        }
    }
    return 1;
}

static double channel_variance(const SvtFgaContext* ctx, int c, double scale) {
    const int sub = c > 0, width = ctx->width >> sub, height = ctx->height >> sub, size = 32 >> sub;
    double    total  = 0;
    int       blocks = 0;
    for (int by = 0; by < ctx->blocks_h; ++by) {
        for (int bx = 0; bx < ctx->blocks_w; ++bx) {
            if (!ctx->flat[by * ctx->blocks_w + bx]) {
                continue;
            }
            const int w = AOMMIN(size, width - bx * size), h = AOMMIN(size, height - by * size);
            double    sum = 0, squares = 0;
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const double value = ctx->residual[c][(by * size + y) * width + bx * size + x] * scale;
                    sum += value;
                    squares += value * value;
                }
            }
            total += AOMMAX(0, squares / (w * h) - (sum / (w * h)) * (sum / (w * h)));
            ++blocks;
        }
    }
    return total / AOMMAX(1, blocks);
}

static int denoise_frame(SvtFgaContext* ctx, const SvtFgaFrame* source) {
    const uint8_t* data[3];
    uint8_t*       denoised[3];
    float          psd[3];
    int32_t        sub[2]     = {1, 1};
    int32_t        strides[3] = {ctx->width, ctx->width / 2, ctx->width / 2};
    for (int c = 0; c < 3; ++c) {
        if (!ctx->denoised[c]) {
            ctx->denoised[c] = calloc((size_t)(ctx->width >> (c > 0)) * (ctx->height >> (c > 0)), sizeof(uint16_t));
            if (!ctx->denoised[c]) {
                return 0;
            }
        }
        data[c]     = (const uint8_t*)source->plane[c];
        denoised[c] = (uint8_t*)ctx->denoised[c];
        psd[c]      = svt_aom_noise_psd_get_default_value(32 >> (c > 0), (float)ctx->noise_std[c]);
    }
    return svt_aom_wiener_denoise_2d(data, denoised, ctx->width, ctx->height, strides, sub, psd, 32, ctx->bit_depth, 1);
}

// Remove brightness drift and reject blocks contaminated by non-grain structure.
static void detrend_residual(SvtFgaContext* ctx, const SvtFgaFrame* source, double scale, int temporal) {
    const double s8_sq = (double)(1 << (2 * (ctx->bit_depth - 8)));
    double       d[32 * 32];
    for (int c = 0; c < 3; ++c) {
        const int    sub = c > 0, size = 32 >> sub;
        const int    width = ctx->width >> sub, height = ctx->height >> sub;
        const double limit = c ? 2.5 : 1.6;
        const double slack = c ? 0.25 : 0.125;
        for (int by = 0; by < ctx->blocks_h; ++by) {
            for (int bx = 0; bx < ctx->blocks_w; ++bx) {
                const int i = by * ctx->blocks_w + bx;
                if (!ctx->flat[i]) {
                    continue;
                }
                const int w = AOMMIN(size, width - bx * size), h = AOMMIN(size, height - by * size);
                double    sum = 0, sx = 0, sy = 0, squares = 0;
                double    src_sum = 0, src_x = 0, src_y = 0, src_squares = 0;
                double    ref_sum = 0, ref_x = 0, ref_y = 0, ref_squares = 0;
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        const double v   = ctx->residual[c][(by * size + y) * width + bx * size + x];
                        const double wx  = 2 * x - w + 1;
                        const double wy  = 2 * y - h + 1;
                        squares += v * v;
                        sum += v;
                        sx += wx * v;
                        sy += wy * v;
                        if (temporal) {
                            const double raw_src =
                                source->plane[c][(by * size + y) * source->stride[c] + bx * size + x];
                            const double raw_ref = raw_src - v;
                            src_sum += raw_src;
                            src_x += wx * raw_src;
                            src_y += wy * raw_src;
                            src_squares += raw_src * raw_src;
                            ref_sum += raw_ref;
                            ref_x += wx * raw_ref;
                            ref_y += wy * raw_ref;
                            ref_squares += raw_ref * raw_ref;
                        }
                    }
                }
                const double count    = (double)(w * h);
                const double norm_x   = w > 1 ? 3.0 / (count * ((double)w * w - 1.0)) : 0.0;
                const double norm_y   = h > 1 ? 3.0 / (count * ((double)h * h - 1.0)) : 0.0;
                const double variance = AOMMAX(0.0, squares - sum * sum / count - sx * sx * norm_x - sy * sy * norm_y);
                double       min_raw_var = 0.0;
                if (temporal) {
                    const double src_var = AOMMAX(
                        0.0, src_squares - src_sum * src_sum / count - src_x * src_x * norm_x - src_y * src_y * norm_y);
                    const double ref_var = AOMMAX(
                        0.0, ref_squares - ref_sum * ref_sum / count - ref_x * ref_x * norm_x - ref_y * ref_y * norm_y);
                    min_raw_var = AOMMIN(src_var, ref_var);
                    if (variance * scale * scale > limit * min_raw_var + slack * count * s8_sq) {
                        ctx->flat[i] = 0;
                        continue;
                    }
                }
                const double factor      = (temporal && variance > 0.0)
                         ? sqrt(AOMMIN(1.0, limit * min_raw_var / (variance * scale * scale)))
                         : 1.0;
                const double mean        = sum / count;
                const double store_scale = temporal ? 4.0 : 1.0;
                sx *= norm_x;
                sy *= norm_y;
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        int16_t*     v         = &ctx->residual[c][(by * size + y) * width + bx * size + x];
                        const double detrended = (*v - mean - sx * (2 * x - w + 1) - sy * (2 * y - h + 1)) * factor;
                        *v                     = (int16_t)lrint(detrended * store_scale);
                        d[y * w + x]           = detrended * scale;
                    }
                }
                if (!check_grain_like_d(d, w, h, c > 0, s8_sq, NULL)) {
                    ctx->flat[i] = 0;
                }
            }
        }
    }
}

static int valid_grain_spectrum(const SvtFgaContext* ctx, const int32_t* coeffs, int unit) {
    DECLARE_ALIGNED(32, float, kernel[32 * 32]) = {0};
    DECLARE_ALIGNED(32, float, temp[2 * 32 * 32]);
    DECLARE_ALIGNED(32, float, spectrum[2 * 32 * 32]) = {0};
    double power[32 * 32];
    kernel[0] = 1;
    for (int i = 0; i < ctx->model.n; ++i) {
        const int x        = (ctx->model.coords[i][0] + 32) % 32;
        const int y        = (ctx->model.coords[i][1] + 32) % 32;
        kernel[y * 32 + x] = -(float)coeffs[i] / unit;
    }
    svt_aom_fft32x32_float(kernel, temp, spectrum);
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x <= 16; ++x) {
            const int    i    = y * 32 + x;
            const double real = spectrum[2 * i], imag = spectrum[2 * i + 1];
            power[i] = 1 / AOMMAX(real * real + imag * imag, 1e-12);
        }
    }
    for (int y = 0; y < 32; ++y) {
        for (int x = 17; x < 32; ++x) {
            power[y * 32 + x] = power[((32 - y) % 32) * 32 + 32 - x];
        }
    }
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
            // Do not flag the smooth DC low-pass lobe; blobbing/decay are bounded by impulse correlation limits.
            if ((x <= 1 || x >= 31) && (y <= 1 || y >= 31)) {
                continue;
            }
            double neighbours = 0;
            for (int dy = -2; dy <= 2; dy += 2) {
                for (int dx = -2; dx <= 2; dx += 2) {
                    if (dx || dy) {
                        neighbours += power[((y + dy + 32) % 32) * 32 + (x + dx + 32) % 32];
                    }
                }
            }
            if (power[y * 32 + x] > 3 * neighbours / 8) {
                return 0;
            }
        }
    }
    return 1;
}

// Check the quantized filter: rounding can turn a fitted model into a resonance.
static int constrain_grain(SvtFgaContext* ctx, AomFilmGrain* grain) {
    if (!svt_aom_noise_model_get_grain_parameters(&ctx->model, grain)) {
        return 0;
    }
    int32_t*  coeffs[3] = {grain->ar_coeffs_y, grain->ar_coeffs_cb, grain->ar_coeffs_cr};
    const int n         = ctx->model.n;
    for (;;) {
        const int unit = 1 << grain->ar_coeff_shift;
        for (int c = 0; c < 3; ++c) {
            AomNoiseState* state  = &ctx->model.combined_state[c];
            double         energy = 0, high = 0, target_high = 0, target_energy = 0;
            // Measure decay and correlation beyond the grain scale in every direction.
            for (;;) {
                double impulse[64][128] = {{0}}, tail = 0;
                energy = high = 0;
                for (int y = 0; y < 64; ++y) {
                    for (int x = 0; x < 128; ++x) {
                        double value = y == 0 && x == 64;
                        for (int i = 0; i < n; ++i) {
                            const int rx = x + ctx->model.coords[i][0], ry = y + ctx->model.coords[i][1];
                            if (ry >= 0 && rx >= 0 && rx < 128) {
                                value += coeffs[c][i] * impulse[ry][rx] / unit;
                            }
                        }
                        impulse[y][x] = value;
                        energy += value * value;
                        const double d = (value - (x ? impulse[y][x - 1] : 0) - (y ? impulse[y - 1][x] : 0) +
                                          (x && y ? impulse[y - 1][x - 1] : 0)) /
                            2;
                        high += d * d;
                        if (y >= 60 || x < 8 || x >= 120) {
                            tail += value * value;
                        }
                    }
                }
                int valid = isfinite(energy) && tail < 1e-4 * energy;
                for (int distance = 4; distance <= 8 && valid; distance *= 2) {
                    for (int dy = 0; dy <= distance && valid; ++dy) {
                        for (int dx = -distance; dx <= distance && valid; ++dx) {
                            if ((!dy && dx <= 0) || AOMMAX(abs(dx), dy) != distance) {
                                continue;
                            }
                            double correlation = 0;
                            for (int y = dy; y < 64; ++y) {
                                for (int x = AOMMAX(0, dx); x < AOMMIN(128, 128 + dx); ++x) {
                                    correlation += impulse[y][x] * impulse[y - dy][x - dx];
                                }
                            }
                            valid = fabs(correlation) < (distance == 4 ? 0.2 : 0.05) * energy;
                        }
                    }
                }
                if (valid && !valid_grain_spectrum(ctx, coeffs[c], unit)) {
                    if (!target_high) {
                        target_high   = high;
                        target_energy = energy;
                    }
                    valid = 0;
                }
                if (valid) {
                    break;
                }
                for (int i = 0; i < n; ++i) {
                    coeffs[c][i] = coeffs[c][i] * 3 / 4;
                }
            }
            // Preserve fine-scale power after removing a narrow resonance.
            const double gain  = sqrt(energy);
            const double ratio = target_high ? state->ar_gain * sqrt(target_high / (target_energy * high))
                                             : state->ar_gain / gain;
            state->ar_gain     = gain;
            for (int i = 0; i < n; ++i) {
                state->eqns.x[i] = (double)coeffs[c][i] / unit;
            }
            for (int i = 0; i < state->strength_solver.eqns.n; ++i) {
                state->strength_solver.eqns.x[i] *= ratio;
            }
        }
        if (!svt_aom_noise_model_get_grain_parameters(&ctx->model, grain)) {
            return 0;
        }
        // Strength changes can change the shared coefficient precision.
        int unchanged = 1;
        for (int c = 0; c < 3; ++c) {
            for (int i = 0; i < n; ++i) {
                unchanged &= ctx->model.combined_state[c].eqns.x[i] ==
                    (double)coeffs[c][i] / (1 << grain->ar_coeff_shift);
            }
        }
        if (unchanged) {
            return 1;
        }
    }
}

static int chroma_block_ok(const uint16_t* plane, int stride, int x0, int y0, int cw, int ch, double s8_sq,
                           double* dc) {
    const int cn = cw * ch;
    if (cw == 16 && ch == 16) {
        int64_t sum = 0, sq = 0;
        for (int y = 0; y < ch; ++y) {
            const uint16_t* row = plane + (y0 + y) * stride + x0;
            for (int x = 0; x < cw; ++x) {
                const int64_t v = row[x];
                sum += v;
                sq += v * v;
            }
        }
        const double raw_mean = (double)sum / cn;
        const double raw_var  = AOMMAX(0.0, (double)sq / cn - raw_mean * raw_mean);
        if (raw_var <= 0.25 * s8_sq) {
            return 1;
        }
    }
    double dummy_mean = 0;
    detrend_u16_block(plane, stride, x0, y0, cw, ch, dc, &dummy_mean);
    double sq = 0;
    for (int j = 0; j < cn; ++j) {
        sq += dc[j] * dc[j];
    }
    const double var = sq / cn;
    if (var > 25.0 * s8_sq) {
        return 0;
    }
    if (cw == 16 && ch == 16 && var <= 0.25 * s8_sq) {
        return 1;
    }
    const double low_var = block_low_var_d(dc, cw, ch);
    if (low_var > 0.65 * var + 0.25 * s8_sq) {
        return 0;
    }
    const double hp_var = block_hp_var_d(dc, cw, ch);
    if (var > 20.0 * hp_var + 0.50 * s8_sq) {
        return 0;
    }
    return 1;
}

static int select_blocks(SvtFgaContext* ctx, const SvtFgaFrame* source, SvtFgaStats* stats, int has_temporal) {
    const int      blocks  = ctx->blocks_w * ctx->blocks_h;
    const double   s8      = (double)(1 << (ctx->bit_depth - 8));
    const double   s8_sq   = s8 * s8;
    const uint16_t dark_hi = (uint16_t)(22 * (1 << (ctx->bit_depth - 8)));
    double         d[32 * 32], dc[16 * 16];
    memset(ctx->flat, 0, (size_t)blocks);

    // Mark dead near-black blocks (2) vs active candidates (1) vs edge slivers (0).
    for (int by = 0; by < ctx->blocks_h; ++by) {
        for (int bx = 0; bx < ctx->blocks_w; ++bx) {
            const int i = by * ctx->blocks_w + bx;
            const int w = AOMMIN(32, ctx->width - bx * 32), h = AOMMIN(32, ctx->height - by * 32);
            if (w < 16 || h < 16) {
                continue;
            }
            const int cx0 = bx * 8, cy0 = by * 8;
            const int cw = AOMMIN(8, ctx->coarse_w - cx0), ch = AOMMIN(8, ctx->coarse_h - cy0);
            int       bright = 0;
            for (int cy = 0; cy < ch && !bright; ++cy) {
                const uint16_t* crow = ctx->coarse[0] + (cy0 + cy) * ctx->coarse_w + cx0;
                for (int cx = 0; cx < cw; ++cx) {
                    if (crow[cx] > dark_hi) {
                        bright = 1;
                        break;
                    }
                }
            }
            if (bright) {
                ctx->flat[i] = 1;
                continue;
            }
            int64_t sum = 0, sq = 0;
            for (int y = 0; y < h; ++y) {
                const uint16_t* row = source->plane[0] + (by * 32 + y) * source->stride[0] + bx * 32;
                for (int x = 0; x < w; ++x) {
                    const int64_t v = row[x];
                    sum += v;
                    sq += v * v;
                }
            }
            const int    n    = w * h;
            const double mean = (double)sum / n;
            const double var  = AOMMAX(0.0, (double)sq / n - mean * mean);
            ctx->flat[i]      = (mean <= 20.0 * s8 && var < 0.02 * s8_sq) ? 2 : 1;
        }
    }

    // Trim contiguous dead letterbox and pillarbox margins.
    int y_lo = 0, y_hi = ctx->blocks_h, x_lo = 0, x_hi = ctx->blocks_w;
    while (y_lo < y_hi) {
        int non_sliver = 0, all_dead = 1;
        for (int bx = 0; bx < ctx->blocks_w; ++bx) {
            const uint8_t v = ctx->flat[y_lo * ctx->blocks_w + bx];
            if (v) {
                ++non_sliver;
                all_dead &= (v == 2);
            }
        }
        if (non_sliver && all_dead) {
            ++y_lo;
        } else {
            break;
        }
    }
    while (y_hi > y_lo) {
        int non_sliver = 0, all_dead = 1;
        for (int bx = 0; bx < ctx->blocks_w; ++bx) {
            const uint8_t v = ctx->flat[(y_hi - 1) * ctx->blocks_w + bx];
            if (v) {
                ++non_sliver;
                all_dead &= (v == 2);
            }
        }
        if (non_sliver && all_dead) {
            --y_hi;
        } else {
            break;
        }
    }
    while (x_lo < x_hi) {
        int non_sliver = 0, all_dead = 1;
        for (int by = y_lo; by < y_hi; ++by) {
            const uint8_t v = ctx->flat[by * ctx->blocks_w + x_lo];
            if (v) {
                ++non_sliver;
                all_dead &= (v == 2);
            }
        }
        if (non_sliver && all_dead) {
            ++x_lo;
        } else {
            break;
        }
    }
    while (x_hi > x_lo) {
        int non_sliver = 0, all_dead = 1;
        for (int by = y_lo; by < y_hi; ++by) {
            const uint8_t v = ctx->flat[by * ctx->blocks_w + x_hi - 1];
            if (v) {
                ++non_sliver;
                all_dead &= (v == 2);
            }
        }
        if (non_sliver && all_dead) {
            --x_hi;
        } else {
            break;
        }
    }
    if (y_lo >= y_hi || x_lo >= x_hi) {
        memset(ctx->flat, 0, (size_t)blocks);
        return 0;
    }

    int active_blocks = 0, dead_white = 0;
    for (int by = 0; by < ctx->blocks_h; ++by) {
        for (int bx = 0; bx < ctx->blocks_w; ++bx) {
            const int i = by * ctx->blocks_w + bx;
            if (by < y_lo || by >= y_hi || bx < x_lo || bx >= x_hi || ctx->flat[i] != 1) {
                ctx->flat[i] = 0;
                continue;
            }
            ++active_blocks;
            ctx->flat[i]      = 0;
            const int       w = AOMMIN(32, ctx->width - bx * 32), h = AOMMIN(32, ctx->height - by * 32);
            FgaBlockMetrics metrics;
            detrend_u16_block(source->plane[0], source->stride[0], bx * 32, by * 32, w, h, d, &metrics.mean);
            double raw_sq = 0;
            for (int j = 0; j < w * h; ++j) {
                raw_sq += d[j] * d[j];
            }
            const double raw_var = raw_sq / (w * h);
            if (metrics.mean >= 234.0 * s8 && raw_var < 0.02 * s8_sq) {
                ++dead_white;
                continue;
            }
            int bin       = (int)metrics.mean >> (ctx->bit_depth - 4);
            bin           = AOMMIN(15, AOMMAX(0, bin));
            int tier1     = check_grain_like_d(d, w, h, 0, s8_sq, &metrics);
            int chroma_ok = 1;
            if (tier1) {
                for (int c = 1; c < 3 && chroma_ok; ++c) {
                    const int cw = AOMMIN(16, (ctx->width >> 1) - bx * 16);
                    const int ch = AOMMIN(16, (ctx->height >> 1) - by * 16);
                    chroma_ok    = chroma_block_ok(
                        source->plane[c], source->stride[c], bx * 16, by * 16, cw, ch, s8_sq, dc);
                }
            }
            if (tier1 && chroma_ok) {
                ctx->flat[i]     = 1;
                ctx->variance[i] = metrics.low_var / AOMMAX(metrics.hp_var, 0.125 * s8_sq);
                ctx->luma_bin[i] = (uint8_t)bin;
                ++stats->flat_blocks;
            } else if (has_temporal && bin >= 2 && raw_var <= 256.0 * s8_sq) {
                // Allow moderate non-black static texture into temporal differencing, which cancels stationary detail.
                ctx->flat[i]     = 2;
                ctx->luma_bin[i] = (uint8_t)bin;
                ++stats->flat_blocks;
            }
        }
    }
    if (active_blocks > 0 && dead_white * 2 > active_blocks) {
        memset(ctx->flat, 0, (size_t)blocks);
        stats->flat_blocks = 0;
        return 0;
    }

    double threshold[16];
    for (int bin = 0; bin < 16; ++bin) {
        int n = 0;
        for (int i = 0; i < blocks; ++i) {
            if (ctx->flat[i] == 1 && ctx->luma_bin[i] == bin) {
                ctx->scratch[n++] = ctx->variance[i];
            }
        }
        if (n >= 8) {
            const double out_thr = outlier_threshold(ctx->scratch, n);
            threshold[bin]       = AOMMAX(out_thr, 1.0);
        } else {
            threshold[bin] = HUGE_VAL;
        }
    }
    int eligible_t1[16] = {0}, eligible_t2[16] = {0}, eligible[16] = {0};
    for (int i = 0; i < blocks; ++i) {
        const uint8_t f = ctx->flat[i];
        if (!f) {
            continue;
        }
        const int bin = ctx->luma_bin[i];
        if (f == 1) {
            if (ctx->variance[i] > threshold[bin]) {
                ctx->flat[i] = 0;
            } else {
                ++eligible_t1[bin];
            }
        } else {
            ++eligible_t2[bin];
        }
    }
    int nondark_t1 = 0;
    for (int bin = 2; bin < 16; ++bin) {
        nondark_t1 += eligible_t1[bin];
    }
    // Only fall back to Tier-2 textured blocks when clean non-dark flat blocks are scarce.
    if (nondark_t1 >= 96) {
        memset(eligible_t2, 0, sizeof(eligible_t2));
        for (int i = 0; i < blocks; ++i) {
            if (ctx->flat[i] == 2) {
                ctx->flat[i] = 0;
            }
        }
    }
    for (int bin = 0; bin < 16; ++bin) {
        eligible[bin] = eligible_t1[bin] + eligible_t2[bin];
    }

    // Balance quota across active luminance bins so dense dark backgrounds cannot starve brighter regions.
    int populated_sig = 0, populated_any = 0, total_eligible = 0;
    for (int bin = 0; bin < 16; ++bin) {
        if (eligible[bin] >= 4) {
            ++populated_sig;
        }
        if (eligible[bin] > 0) {
            ++populated_any;
            total_eligible += eligible[bin];
        }
    }
    if (populated_any == 0) {
        return 0;
    }
    const int denom     = populated_sig > 0 ? populated_sig : populated_any;
    const int bin_cap   = AOMMAX(16, (FGA_MAX_BLOCKS + denom - 1) / denom);
    int       quota[16] = {0};
    int       remaining = AOMMIN(FGA_MAX_BLOCKS, total_eligible);
    while (remaining > 0) {
        int active = 0;
        for (int bin = 0; bin < 16; ++bin) {
            if (quota[bin] < AOMMIN(eligible[bin], bin_cap)) {
                ++active;
            }
        }
        if (!active) {
            break;
        }
        const int step = AOMMAX(1, remaining / active);
        for (int bin = 0; bin < 16 && remaining > 0; ++bin) {
            const int cap_i = AOMMIN(eligible[bin], bin_cap);
            if (quota[bin] < cap_i) {
                const int add = AOMMIN(step, AOMMIN(cap_i - quota[bin], remaining));
                quota[bin] += add;
                remaining -= add;
            }
        }
    }

    int take_t1[16] = {0}, take_t2[16] = {0};
    int seen_t1[16] = {0}, seen_t2[16] = {0};
    for (int bin = 0; bin < 16; ++bin) {
        take_t1[bin] = AOMMIN(quota[bin], eligible_t1[bin]);
        take_t2[bin] = AOMMIN(quota[bin] - take_t1[bin], eligible_t2[bin]);
    }
    int selected = 0;
    for (int i = 0; i < blocks; ++i) {
        const uint8_t f = ctx->flat[i];
        if (!f) {
            continue;
        }
        const int bin  = ctx->luma_bin[i];
        int       keep = 0;
        if (f == 1) {
            keep = (seen_t1[bin] + 1) * take_t1[bin] / eligible_t1[bin] >
                seen_t1[bin] * take_t1[bin] / eligible_t1[bin];
            ++seen_t1[bin];
        } else {
            if (take_t2[bin] > 0) {
                keep = (seen_t2[bin] + 1) * take_t2[bin] / eligible_t2[bin] >
                    seen_t2[bin] * take_t2[bin] / eligible_t2[bin];
            }
            ++seen_t2[bin];
        }
        ctx->flat[i] = (uint8_t)keep;
        selected += keep;
    }
    return selected;
}

static int analyze(SvtFgaContext* ctx, const SvtFgaFrame* source, const SvtFgaFrame* previous, const SvtFgaFrame* next,
                   AomFilmGrain* grain, SvtFgaStats* stats, int* deferred) {
    const SvtFgaFrame* refs[2] = {previous, next};
    memset(stats, 0, sizeof(*stats));
    *deferred = 0;
    for (int i = 0; i < 2; ++i) {
        if (!refs[i]) {
            continue;
        }
        if (!valid_frame(ctx, refs[i], 0)) {
            return 0;
        }
        if (i == 1) {
            downsample(refs[1], ctx->coarse[2], ctx->coarse_w);
            if (is_scene_cut(ctx, 1)) {
                refs[1] = NULL;
            }
        }
    }
    if (stats->scene_cut && !reset_model(ctx)) {
        return 0;
    }
    int had_refs = 0, equal_refs = 0;
    for (int i = 0; i < 2; ++i) {
        if (!refs[i]) {
            continue;
        }
        ++had_refs;
        int equal = 1;
        for (int y = 0; y < ctx->height && equal; ++y) {
            equal = !memcmp(source->plane[0] + y * source->stride[0],
                            refs[i]->plane[0] + y * refs[i]->stride[0],
                            ctx->width * sizeof(uint16_t));
        }
        if (equal) {
            refs[i] = NULL;
            ++equal_refs;
        }
    }
    if (had_refs > 0 && !refs[0] && !refs[1] && equal_refs == had_refs) {
        const uint16_t seed = grain->random_seed;
        *grain              = ctx->last_grain;
        grain->random_seed  = seed;
        grain->bit_depth    = ctx->bit_depth;
        *deferred           = 1;
        return 1;
    }
    const int blocks     = ctx->blocks_w * ctx->blocks_h;
    const int min_blocks = AOMMIN(8, AOMMAX(2, blocks / 64));
    const int limit      = select_blocks(ctx, source, stats, refs[0] != NULL || refs[1] != NULL);
    if (limit < min_blocks) {
        goto no_estimate;
    }
    double sad[2] = {0};
    for (int i = 0; i < 2; ++i) {
        if (refs[i]) {
            sad[i] = find_motion(ctx, source, refs[i], i);
        }
    }
    if (refs[0] && refs[1]) {
        if (sad[0] > 2 * sad[1] + 1) {
            refs[0] = NULL;
        } else if (sad[1] > 2 * sad[0] + 1) {
            refs[1] = NULL;
        } else {
            refs[sad[0] <= sad[1] ? 1 : 0] = NULL;
        }
    }
    const int neighbours = (refs[0] != NULL) + (refs[1] != NULL);
    stats->neighbours    = neighbours;
    double scale         = 1.0 / sqrt(2.0);
    if (!neighbours) {
        if (!spatial_residual(ctx, source)) {
            return 0;
        }
        scale = 0.25;
    } else {
        for (int c = 0; c < 3; ++c) {
            const int sub = c > 0, width = ctx->width >> sub, height = ctx->height >> sub;
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    if (!ctx->flat[((y << sub) / 32) * ctx->blocks_w + (x << sub) / 32]) {
                        continue;
                    }
                    int residual = neighbours * source->plane[c][y * source->stride[c] + x];
                    for (int i = 0; i < 2; ++i) {
                        if (!refs[i]) {
                            continue;
                        }
                        const FgaMotion mv = ctx->motion[i][((y << sub) / 16) * ctx->motion_w + (x << sub) / 16];
                        const int       rx = AOMMAX(0, AOMMIN(width - 1, x + (mv.dx >> sub)));
                        const int       ry = AOMMAX(0, AOMMIN(height - 1, y + (mv.dy >> sub)));
                        residual -= refs[i]->plane[c][ry * refs[i]->stride[c] + rx];
                    }
                    ctx->residual[c][y * width + x] = (int16_t)residual;
                }
            }
        }
    }
    detrend_residual(ctx, source, scale, neighbours != 0);
    if (neighbours) {
        scale *= 0.25;
    }
    double total_variance = 0;
    for (int i = 0; i < blocks; ++i) {
        if (!ctx->flat[i]) {
            continue;
        }
        int    x = (i % ctx->blocks_w) * 32, y = (i / ctx->blocks_w) * 32;
        int    w = AOMMIN(32, ctx->width - x), h = AOMMIN(32, ctx->height - y);
        double sum = 0, squares = 0;
        for (int dy = 0; dy < h; ++dy) {
            for (int dx = 0; dx < w; ++dx) {
                double value = ctx->residual[0][(y + dy) * ctx->width + x + dx] * scale;
                sum += value;
                squares += value * value;
            }
        }
        ctx->variance[i] = AOMMAX(0, squares / (w * h) - (sum / (w * h)) * (sum / (w * h)));
    }
    double shape[FGA_MAX_BLOCKS];
    int    selected[FGA_MAX_BLOCKS], samples = 0;
    for (int by = 0; by < ctx->blocks_h; ++by) {
        for (int bx = 0; bx < ctx->blocks_w; ++bx) {
            const int i = by * ctx->blocks_w + bx;
            if (!ctx->flat[i]) {
                continue;
            }
            const int w = AOMMIN(32, ctx->width - bx * 32), h = AOMMIN(32, ctx->height - by * 32);
            double    sum = 0, squares = 0;
            for (int y = 1; y < h; ++y) {
                for (int x = 1; x < w; ++x) {
                    const int    p = (by * 32 + y) * ctx->width + bx * 32 + x;
                    const double v = (ctx->residual[0][p] - ctx->residual[0][p - 1] - ctx->residual[0][p - ctx->width] +
                                      ctx->residual[0][p - ctx->width - 1]) *
                        scale / 2;
                    sum += v;
                    squares += v * v;
                }
            }
            const int    n        = (w - 1) * (h - 1);
            const double high     = n ? squares / n - (sum / n) * (sum / n) : 0;
            shape[samples]        = ctx->variance[i] / AOMMAX(high, 0.125 * (1 << (2 * (ctx->bit_depth - 8))));
            ctx->scratch[samples] = shape[samples];
            selected[samples++]   = i;
        }
    }
    if (samples >= 16) {
        const double raw_thr   = outlier_threshold(ctx->scratch, samples);
        const double threshold = AOMMAX(raw_thr, 2.0);
        for (int i = 0; i < samples; ++i) {
            if (shape[i] > threshold) {
                ctx->flat[selected[i]] = 0;
            }
        }
    }

    for (int bin = 0; bin < 16; ++bin) {
        int count = 0;
        for (int i = 0; i < blocks; ++i) {
            if (!ctx->flat[i]) {
                continue;
            }
            if (ctx->luma_bin[i] == bin) {
                ctx->scratch[count++] = ctx->variance[i];
            }
        }
        if (count < 6) {
            continue;
        }
        const double threshold = outlier_threshold(ctx->scratch, count) + 0.125 * (1 << (2 * (ctx->bit_depth - 8)));
        for (int i = 0; i < blocks; ++i) {
            if (ctx->flat[i] && ctx->luma_bin[i] == bin && ctx->variance[i] > threshold) {
                ctx->flat[i] = 0;
            }
        }
    }
    for (int i = 0; i < blocks; ++i) {
        if (!ctx->flat[i]) {
            continue;
        }
        ++stats->used_blocks;
        total_variance += ctx->variance[i];
    }
    if (stats->used_blocks < min_blocks) {
        goto no_estimate;
    }
    total_variance /= stats->used_blocks;
    stats->noise_std = sqrt(total_variance) / (1 << (ctx->bit_depth - 8));
    if (total_variance < 1e-8) {
        if (!reset_model(ctx)) {
            return 0;
        }
        goto no_estimate;
    }
    const double s8_sq = (double)(1 << (2 * (ctx->bit_depth - 8)));
    if (stats->used_blocks >= 64 && ctx->last_variance > 0 &&
        (total_variance > 4 * ctx->last_variance || ctx->last_variance > 4 * total_variance)) {
        if (!ctx->have_previous || coarse_correlation(ctx, 0) < 0.70 || ctx->variance_jump_pending ||
            (ctx->last_variance < 0.05 * s8_sq && total_variance > 4 * ctx->last_variance)) {
            if (!reset_model(ctx)) {
                return 0;
            }
            ctx->last_variance = total_variance;
        } else {
            ctx->variance_jump_pending = 1;
        }
    } else {
        ctx->variance_jump_pending = 0;
        ctx->last_variance         = total_variance;
    }
    for (int c = 0; c < 3; ++c) {
        ctx->noise_std[c] = sqrt(channel_variance(ctx, c, scale)) / (1 << (ctx->bit_depth - 8));
    }
    if (ctx->denoise) {
        if (!denoise_frame(ctx, source)) {
            return 0;
        }
        ctx->denoised_ready = 1;
        for (int c = 0; c < 3; ++c) {
            const int width = ctx->width >> (c > 0), height = ctx->height >> (c > 0);
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    ctx->residual[c][y * width + x] = source->plane[c][y * source->stride[c] + x] -
                        ctx->denoised[c][y * width + x];
                }
            }
        }
        scale = 1.0;
    }
    {
        const uint8_t* data[3] = {
            (const uint8_t*)source->plane[0], (const uint8_t*)source->plane[1], (const uint8_t*)source->plane[2]};
        const int16_t* residual[3] = {ctx->residual[0], ctx->residual[1], ctx->residual[2]};
        int32_t        strides[3]  = {ctx->width, ctx->width / 2, ctx->width / 2};
        if (svt_aom_noise_model_update_residual(
                &ctx->model, data, residual, ctx->width, ctx->height, strides, ctx->flat, FGA_BLOCK_SIZE, scale, 0.5) ==
                AOM_NOISE_STATUS_OK &&
            constrain_grain(ctx, grain)) {
            int peak = 0;
            for (int i = 0; i < grain->num_y_points; ++i) {
                peak = AOMMAX(peak, grain->scaling_points_y[i][1]);
            }
            for (int i = 0; i < grain->num_cb_points; ++i) {
                peak = AOMMAX(peak, grain->scaling_points_cb[i][1]);
            }
            for (int i = 0; i < grain->num_cr_points; ++i) {
                peak = AOMMAX(peak, grain->scaling_points_cr[i][1]);
            }
            if (peak == 0) {
                grain->apply_grain = 0;
            }
            grain->bit_depth       = ctx->bit_depth;
            ctx->last_grain        = *grain;
            ctx->failures          = 0;
            ctx->awaiting_estimate = 0;
            return 1;
        }
    }
no_estimate:
    if (ctx->last_variance == 0) {
        ctx->awaiting_estimate = 1;
    }
    ctx->failures += FGA_INTERVAL;
    if (ctx->failures >= FGA_HOLD_FRAMES) {
        memset(&ctx->last_grain, 0, sizeof(ctx->last_grain));
    }
    const uint16_t seed = grain->random_seed;
    *grain              = ctx->last_grain;
    grain->random_seed  = seed;
    grain->bit_depth    = ctx->bit_depth;
    return 1;
}

static int valid_picture(const SvtFgaContext* ctx, const EbPictureBufferDesc* pic) {
    if (pic->width != ctx->width || pic->height != ctx->height || (int)pic->bit_depth != ctx->bit_depth ||
        pic->color_format != EB_YUV420) {
        return 0;
    }
    for (int c = 0; c < 3; ++c) {
        const int width = ctx->width >> (c > 0);
        if (!pic->buffer[c] || pic->stride[c] < width) {
            return 0;
        }
        if (ctx->bit_depth > 8 && (!pic->buffer_bit_inc[c] || (pic->stride_bit_inc[c] >> 2) < (width + 3) / 4)) {
            return 0;
        }
    }
    return 1;
}

static void read_picture(const SvtFgaContext* ctx, const EbPictureBufferDesc* pic, uint16_t* planes[3]) {
    for (int c = 0; c < 3; ++c) {
        const int width = ctx->width >> (c > 0), height = ctx->height >> (c > 0);
        const int stride = pic->stride[c];
        if (ctx->bit_depth == 8) {
            for (int y = 0; y < height; ++y) {
                const uint8_t* src = pic->buffer[c] + y * stride;
                uint16_t*      dst = planes[c] + y * width;
                for (int x = 0; x < width; ++x) {
                    dst[x] = src[x];
                }
            }
        } else {
            const int inc_stride = pic->stride_bit_inc[c] >> 2;
            for (int y = 0; y < height; ++y) {
                const uint8_t* src     = pic->buffer[c] + y * stride;
                const uint8_t* inc_row = pic->buffer_bit_inc[c] + y * inc_stride;
                uint16_t*      dst     = planes[c] + y * width;
                for (int x = 0; x < width; ++x) {
                    dst[x] = (uint16_t)((src[x] << 2) | ((inc_row[x >> 2] >> (6 - 2 * (x & 3))) & 3));
                }
            }
        }
    }
}

static void write_picture(const SvtFgaContext* ctx, EbPictureBufferDesc* pic) {
    for (int c = 0; c < 3; ++c) {
        const int width = ctx->width >> (c > 0), height = ctx->height >> (c > 0);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const uint16_t value                   = ctx->denoised[c][y * width + x];
                pic->buffer[c][y * pic->stride[c] + x] = (uint8_t)(value >> (ctx->bit_depth > 8 ? 2 : 0));
                if (ctx->bit_depth > 8) {
                    const int shift = 6 - 2 * (x & 3);
                    uint8_t*  low   = &pic->buffer_bit_inc[c][y * (pic->stride_bit_inc[c] >> 2) + x / 4];
                    *low            = (uint8_t)((*low & ~(3 << shift)) | ((value & 3) << shift));
                }
            }
        }
    }
}

void svt_aom_fga_apply_multiplier(AomFilmGrain* grain, float multiplier) {
    if (!grain->apply_grain || multiplier == 1) {
        return;
    }
    if (multiplier == 0) {
        grain->apply_grain = 0;
        return;
    }
    const int counts[]     = {grain->num_y_points, grain->num_cb_points, grain->num_cr_points};
    int32_t (*points[])[2] = {grain->scaling_points_y, grain->scaling_points_cb, grain->scaling_points_cr};
    int peak               = 0;
    for (int c = 0; c < 3; ++c) {
        for (int i = 0; i < counts[c]; ++i) {
            peak = AOMMAX(peak, points[c][i][1]);
        }
    }
    // Adjust the shared shift to retain precision without clipping stronger grain.
    double scale = multiplier;
    while (peak * scale > 255 && grain->scaling_shift > 8) {
        scale *= 0.5;
        --grain->scaling_shift;
    }
    while (peak * scale <= 127.5 && grain->scaling_shift < 11) {
        scale *= 2;
        ++grain->scaling_shift;
    }
    peak = 0;
    for (int c = 0; c < 3; ++c) {
        for (int i = 0; i < counts[c]; ++i) {
            points[c][i][1] = AOMMIN(255, (int)(points[c][i][1] * scale + 0.5));
            peak            = AOMMAX(peak, points[c][i][1]);
        }
    }
    grain->apply_grain = peak != 0;
}

int svt_aom_fga_run(SvtFgaContext* ctx, EbPictureBufferDesc* source, const EbPictureBufferDesc* next, bool scene_cut,
                    bool denoise, AomFilmGrain* grain) {
    if (!ctx || !source || !grain || !valid_picture(ctx, source) || (next && !valid_picture(ctx, next))) {
        return 0;
    }
    const uint16_t seed = grain->random_seed;
    if (ctx->have_previous) {
        uint16_t* tmp  = ctx->coarse[1];
        ctx->coarse[1] = ctx->coarse[0];
        ctx->coarse[0] = tmp;
    }
    downsample_picture(ctx, source, ctx->coarse[0]);
    if (ctx->have_previous) {
        scene_cut |= is_scene_cut(ctx, 0);
    }
    if (scene_cut) {
        if (!reset_model(ctx)) {
            return 0;
        }
        ctx->have_previous   = 0;
        ctx->have_prev_frame = 0;
        ctx->until_analysis  = 0;
    }
    if (ctx->awaiting_estimate && ctx->until_analysis > 0 && ctx->have_previous && histogram_distance(ctx, 0) > 0.15) {
        ctx->until_analysis = 0;
    }
    ctx->denoise        = denoise;
    ctx->denoised_ready = 0;
    int         input_loaded = 0;
    SvtFgaFrame input        = {{ctx->input[0], ctx->input[1], ctx->input[2]},
                                {ctx->width, ctx->width / 2, ctx->width / 2},
                                ctx->width,
                                ctx->height,
                                ctx->bit_depth};
    if (!ctx->until_analysis) {
        SvtFgaFrame previous = {{ctx->previous[0], ctx->previous[1], ctx->previous[2]},
                                {ctx->width, ctx->width / 2, ctx->width / 2},
                                ctx->width,
                                ctx->height,
                                ctx->bit_depth};
        SvtFgaFrame future   = {{ctx->future[0], ctx->future[1], ctx->future[2]},
                                {ctx->width, ctx->width / 2, ctx->width / 2},
                                ctx->width,
                                ctx->height,
                                ctx->bit_depth};
        SvtFgaStats stats;
        int         deferred = 0;
        read_picture(ctx, source, ctx->input);
        input_loaded = 1;
        if (next) {
            read_picture(ctx, next, ctx->future);
        }
        if (!analyze(ctx,
                     &input,
                     ctx->have_prev_frame ? &previous : NULL,
                     next ? &future : NULL,
                     grain,
                     &stats,
                     &deferred)) {
            return 0;
        }
        ctx->until_analysis = deferred ? 1 : FGA_INTERVAL;
    } else {
        *grain = ctx->last_grain;
    }
    --ctx->until_analysis;
    grain->random_seed = seed;
    grain->bit_depth   = ctx->bit_depth;
    if (denoise && grain->apply_grain && !ctx->denoised_ready) {
        if (!input_loaded) {
            read_picture(ctx, source, ctx->input);
            for (int c = 0; c < 3; ++c) {
                input.plane[c] = ctx->input[c];
            }
            input_loaded = 1;
        }
        if (!denoise_frame(ctx, &input)) {
            return 0;
        }
    }
    if (ctx->until_analysis == 0) {
        if (input_loaded) {
            for (int c = 0; c < 3; ++c) {
                uint16_t* tmp    = ctx->previous[c];
                ctx->previous[c] = ctx->input[c];
                ctx->input[c]    = tmp;
            }
        } else {
            read_picture(ctx, source, ctx->previous);
        }
        ctx->have_prev_frame = 1;
    } else {
        ctx->have_prev_frame = 0;
    }
    ctx->have_previous = 1;
    if (denoise && grain->apply_grain) {
        write_picture(ctx, source);
    }
    return 1;
}

#endif
