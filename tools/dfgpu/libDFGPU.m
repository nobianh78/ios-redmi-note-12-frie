// DarwinFire Stage G4: libDFGPU.dylib — QuartzCore CA::OGL::SWContext -> Mali-G52 GPU Offloader.
// Loaded inside backboardd when CA::OGL::SWContext::new() runs (via /Applications/DemoApp.app/PkgInfo).
// Hooks CA::OGL::SWContext vtable (0x1d5b317c8 + dsc_slide) via mach_vm_protect(VM_PROT_COPY):
//   - slot  32 (+0x100): draw_elements (with clip planes a7)
//   - slot  33 (+0x108): draw_elements (a7 = 0)
//   - slot  80 (+0x280): copy_rects
//   - slot  83 (+0x298): delete_surface
//   - slot  91 (+0x2d8): bind_surface
//   - slot  98 (+0x310): blur_surface
//   - slot 106 (+0x350): clear
//   - slot 107 (+0x358): set_destination_surface
//   - slot 109 (+0x368): flush
//   - slot 122 (+0x3d0): set_destination
//
// Offloads eligible 2D/2.5D CoreAnimation quads (s0 solid, s1 tex, s3 tinted tex; b1 OPQ,
// b3 SrcOver, b12 ADD; BGRA8888/BGRX8888/A8/L8) directly to Mali-G52 MC2 @ 850 MHz via
// DFIOAcceleratorUC sel 0x104 (batched JS1 TILER chain + JS0 FRAGMENT with tight dirty bbox).
// Any unsupported shader/blend/format seamlessly flushes pending GPU quads first and executes
// on the original CPU SWContext implementation. Touch /private/var/tmp/dfgpu_off to disable.

#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern kern_return_t mach_vm_protect(vm_map_t target_task, mach_vm_address_t address,
    mach_vm_size_t size, boolean_t set_maximum, vm_prot_t new_protection);

typedef void *(*fn_IOServiceMatching)(const char *);
typedef uint32_t (*fn_IOServiceGetMatchingService)(uint32_t, void *);
typedef kern_return_t (*fn_IOServiceOpen)(uint32_t, task_port_t, uint32_t, uint32_t *);
typedef kern_return_t (*fn_IOConnectCallMethod)(uint32_t, uint32_t, const uint64_t *, uint32_t,
    const void *, size_t, uint64_t *, uint32_t *, void *, size_t *);
typedef kern_return_t (*fn_IOObjectRelease)(uint32_t);

#define QC_VTABLE_VA      0x1d5b317c8ULL
#define SLOT_DRAW         32
#define SLOT_DRAW_NO_A7   33
#define SLOT_COPY         80
#define SLOT_DEL_SURF     83
#define SLOT_BIND_SURF    91
#define SLOT_BLUR         98
#define SLOT_CLEAR        106
#define SLOT_SET_SURF     107
#define SLOT_FLUSH        109
#define SLOT_SET_DST      122

#define DF_GPU_G2_MAGIC      0x44464732U
#define DF_GPU_SID_USER_VA   0xFFFFFFFEU
#define DF_GPU_SID_STAGE     0xFFFFFFFDU
#define DF_GPU_SID_STAGE_DST 0xFFFFFFFCU
#define DF_BATCH_MAX         64U
#define DF_STAGE_DEDUP_MAX   32U

struct DFGpuQuadIn {
    uint32_t kind;        /* 0=SOLID, 1=TEX, 2=BLUR */
    uint32_t flags;       /* bits[1:0]=blend(0=OPQ,1=BLD,2=ADD), bit2=nearest */
    uint32_t src_sid;
    uint32_t src_fmt;     /* 0=BGRA, 1=BGRX, 2=A8, 3=L8 */
    uint64_t src_user_va;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t src_bpr;
    uint32_t reserved;
    uint16_t sc_x0, sc_y0, sc_x1, sc_y1;
    float pos[8];
    float ubo[16];
};

struct DFGpuQuadBatchHeader {
    uint32_t magic;
    uint32_t target_sid;
    uint32_t quad_count;
    uint32_t flags;       /* bit0=preserve_dst, bit1=clear_dst */
    uint32_t clear_argb;
    uint32_t dst_w;
    uint32_t dst_h;
    uint32_t dst_bpr;
    uint64_t dst_user_va;
    uint16_t dirty_x0, dirty_y0, dirty_x1, dirty_y1;
};

struct DFGpuBatchBuf {
    struct DFGpuQuadBatchHeader hdr;
    struct DFGpuQuadIn quads[DF_BATCH_MAX];
};

typedef void (*fn_draw_elements)(void *ctx, uint32_t mode, uint32_t count,
    const void *indices, const void *verts, uint64_t a5, uint64_t a6, uint64_t a7);
typedef uint64_t (*fn_copy_rects)(void *ctx, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7);
typedef uint64_t (*fn_del_surf)(void *ctx, void *surf);
typedef uint64_t (*fn_bind_surf)(void *ctx, void *surf);
typedef uint64_t (*fn_blur_surface)(void *ctx, void *surf, void *params, void *a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7, float s0, float s1);
typedef uint64_t (*fn_clear)(void *ctx, const void *rect, const void *color);
typedef uint64_t (*fn_set_surf)(void *ctx, void *surf);
typedef uint64_t (*fn_flush)(void *ctx);
typedef uint64_t (*fn_set_dst)(void *ctx, void *base, int64_t stride, uint32_t bpp,
    void *a4, int64_t a5, int32_t x, int32_t y, int32_t w, int32_t h);

static fn_draw_elements orig_draw_elements;
static fn_draw_elements orig_draw_no_a7;
static fn_copy_rects    orig_copy_rects;
static fn_del_surf      orig_del_surf;
static fn_bind_surf     orig_bind_surf;
static fn_blur_surface  orig_blur_surface;
static fn_clear         orig_clear;
static fn_set_surf      orig_set_surf;
static fn_flush         orig_flush;
static fn_set_dst       orig_set_dst;

static uint32_t g_acc_conn;
static fn_IOConnectCallMethod g_io_call;
static FILE *g_log;
static int g_mali_ready;
static int g_gpu_disabled;
static uint32_t g_gpu_err_cnt;
static uint32_t g_gpu_consec_err;

static struct DFGpuBatchBuf g_batch;
static uint32_t g_batch_cnt;
static uint64_t g_batch_dst_va;
static uint32_t g_batch_dst_w, g_batch_dst_h, g_batch_dst_bpr;
static int32_t  g_dirty_x0, g_dirty_y0, g_dirty_x1, g_dirty_y1;

static uint64_t g_frames;
static uint64_t g_gpu_batches, g_gpu_quads, g_gpu_us_acc, g_gpu_tiler_us, g_gpu_frag_us;
static uint64_t g_cpu_draws, g_cpu_draw_us_acc, g_cnt_blur, g_blur_us_acc, g_cnt_clear, g_clear_us_acc;
static uint64_t g_skip_dst_aln, g_skip_tex_aln, g_skip_shader, g_skip_blend, g_skip_fmt, g_skip_other;
static uint64_t g_staged_tex, g_staged_dst, g_staged_hit;
static uint64_t g_skip_bm_hist[64], g_skip_bm_ovf, g_skip_sh_hist[32];
static uint32_t g_blur_log_cnt, g_daln_log_cnt, g_taln_log_cnt;
static uint8_t *g_tex_stage, *g_dst_stage;
static uint32_t g_tex_stage_sz, g_dst_stage_sz, g_tex_stage_off;
static int g_batch_dst_staged;
struct DFStageDedup {
    uint64_t va;
    uint32_t w, h, bpr, fmt, off, abpr;
};
static struct DFStageDedup g_stage_dedup[DF_STAGE_DEDUP_MAX];
static uint32_t g_stage_dedup_cnt;
static mach_timebase_info_data_t g_tb = {1, 1};

static inline uint64_t now_us(void)
{
    return (mach_absolute_time() * g_tb.numer / g_tb.denom) / 1000ULL;
}

static inline float f16_to_f32(uint16_t h)
{
    uint32_t s = (uint32_t)(h >> 15) << 31;
    uint32_t e = (h >> 10) & 0x1fu;
    uint32_t m = h & 0x3ffu;
    uint32_t bits;
    if (e == 0u) {
        if (m == 0u) {
            bits = s;
        } else {
            e = 127u - 14u;
            while ((m & 0x400u) == 0u) { m <<= 1; e--; }
            m &= 0x3ffu;
            bits = s | (e << 23) | (m << 13);
        }
    } else if (e == 31u) {
        bits = s | 0x7f800000u | (m << 13);
    } else {
        bits = s | ((e + (127u - 15u)) << 23) | (m << 13);
    }
    float out;
    memcpy(&out, &bits, 4);
    return out;
}

static void dfgpu_check_mali_ready(void)
{
    if (g_mali_ready || g_gpu_disabled || !g_acc_conn || !g_io_call) return;
    if (access("/private/var/tmp/dfgpu_off", F_OK) == 0) {
        g_gpu_disabled = 1;
        return;
    }
    uint64_t info[6] = {0};
    uint32_t oc = 6;
    if (g_io_call(g_acc_conn, 0x100, NULL, 0, NULL, 0, info, &oc, NULL, NULL) == KERN_SUCCESS) {
        if (info[0] != 0 && info[2] != 0) {
            g_mali_ready = 1;
            if (g_log) {
                fprintf(g_log, "DFGPU: Mali-G52 ARMED gid=0x%llx mhz=%llu -> G4 GPU offload ACTIVE\n",
                        (unsigned long long)info[0], (unsigned long long)info[1]);
                fflush(g_log);
            }
        }
    }
}

static void dfgpu_flush_batch(void)
{
    int dst_staged = g_batch_dst_staged;
    g_batch_dst_staged = 0;
    if (g_batch_cnt == 0) {
        g_tex_stage_off = 0;
        g_stage_dedup_cnt = 0;
        return;
    }
    uint32_t n = g_batch_cnt;
    g_batch_cnt = 0;

    if (!g_acc_conn || !g_io_call || !g_mali_ready || g_gpu_disabled ||
        g_dirty_x0 > g_dirty_x1 || g_dirty_y0 > g_dirty_y1) {
        g_tex_stage_off = 0;
        g_stage_dedup_cnt = 0;
        return;
    }

    uint32_t target_sid = DF_GPU_SID_USER_VA;
    uint32_t submit_bpr = g_batch_dst_bpr;
    uint64_t submit_uva = g_batch_dst_va;
    int32_t ty0 = 0, ty1 = -1;
    uint32_t row_bytes = g_batch_dst_w * 4U;
    uint32_t dst_abpr = (row_bytes + 63U) & ~63U;

    if (dst_staged) {
        if (!g_dst_stage || (uint64_t)dst_abpr * (uint64_t)g_batch_dst_h > g_dst_stage_sz) {
            g_tex_stage_off = 0;
            g_stage_dedup_cnt = 0;
            return;
        }
        ty0 = g_dirty_y0 & ~15;
        ty1 = g_dirty_y1 | 15;
        if (ty0 < 0) ty0 = 0;
        if (ty1 >= (int32_t)g_batch_dst_h) ty1 = (int32_t)g_batch_dst_h - 1;
        const uint8_t *src_base = (const uint8_t *)(uintptr_t)g_batch_dst_va;
        for (int32_t y = ty0; y <= ty1; y++) {
            memcpy(g_dst_stage + (size_t)y * dst_abpr,
                   src_base + (size_t)y * g_batch_dst_bpr,
                   row_bytes);
        }
        target_sid = DF_GPU_SID_STAGE_DST;
        submit_bpr = dst_abpr;
        submit_uva = 0;
    }

    g_batch.hdr.magic       = DF_GPU_G2_MAGIC;
    g_batch.hdr.target_sid  = target_sid;
    g_batch.hdr.quad_count  = n;
    g_batch.hdr.flags       = 1U; /* preserve_dst (preload existing surface pixels) */
    g_batch.hdr.clear_argb  = 0;
    g_batch.hdr.dst_w       = g_batch_dst_w;
    g_batch.hdr.dst_h       = g_batch_dst_h;
    g_batch.hdr.dst_bpr     = submit_bpr;
    g_batch.hdr.dst_user_va = submit_uva;
    g_batch.hdr.dirty_x0    = (uint16_t)g_dirty_x0;
    g_batch.hdr.dirty_y0    = (uint16_t)g_dirty_y0;
    g_batch.hdr.dirty_x1    = (uint16_t)g_dirty_x1;
    g_batch.hdr.dirty_y1    = (uint16_t)g_dirty_y1;

    size_t sz = sizeof(struct DFGpuQuadBatchHeader) + (size_t)n * sizeof(struct DFGpuQuadIn);
    uint64_t res[4] = {0};
    uint32_t rcnt = 4;
    uint64_t t0 = now_us();
    kern_return_t kr = g_io_call(g_acc_conn, 0x104, NULL, 0, &g_batch, sz, res, &rcnt, NULL, NULL);
    uint64_t dt = now_us() - t0;

    if (kr == KERN_SUCCESS) {
        if (dst_staged) {
            uint8_t *dst_base = (uint8_t *)(uintptr_t)g_batch_dst_va;
            for (int32_t y = ty0; y <= ty1; y++) {
                memcpy(dst_base + (size_t)y * g_batch_dst_bpr,
                       g_dst_stage + (size_t)y * dst_abpr,
                       row_bytes);
            }
            g_staged_dst++;
        }
        g_gpu_batches++;
        g_gpu_quads += n;
        g_gpu_us_acc += dt;
        g_gpu_tiler_us += res[1];
        g_gpu_frag_us += res[2];
        g_gpu_consec_err = 0;
    } else {
        g_gpu_err_cnt++;
        g_gpu_consec_err++;
        if (g_gpu_err_cnt <= 8) {
            if (g_log) {
                fprintf(g_log, "DFGPU: batch err #%u (consec=%u) kr=0x%x n=%u dst=%ux%u bpr=%u va=0x%llx stg=%d dirty=(%d,%d)-(%d,%d)\n",
                        g_gpu_err_cnt, g_gpu_consec_err, kr, n,
                        g_batch_dst_w, g_batch_dst_h, submit_bpr,
                        (unsigned long long)g_batch_dst_va, dst_staged,
                        g_dirty_x0, g_dirty_y0, g_dirty_x1, g_dirty_y1);
                for (uint32_t qi = 0; qi < n && qi < 4U; qi++) {
                    const struct DFGpuQuadIn *qd = &g_batch.quads[qi];
                    fprintf(g_log, "DFGPU:   q[%u] k=%u fl=0x%x sid=0x%x fmt=%u %ux%u bpr=%u uva=0x%llx sc=(%u,%u)-(%u,%u) p=(%.1f,%.1f)-(%.1f,%.1f)\n",
                            qi, qd->kind, qd->flags, qd->src_sid, qd->src_fmt,
                            qd->src_w, qd->src_h, qd->src_bpr, (unsigned long long)qd->src_user_va,
                            qd->sc_x0, qd->sc_y0, qd->sc_x1, qd->sc_y1,
                            (double)qd->pos[0], (double)qd->pos[1], (double)qd->pos[6], (double)qd->pos[7]);
                }
                fflush(g_log);
            }
            if (g_gpu_err_cnt <= 3) {
                fprintf(stderr, "DFGPU: batch err #%u (consec=%u) kr=0x%x n=%u dst=%ux%u bpr=%u va=0x%llx stg=%d\n",
                        g_gpu_err_cnt, g_gpu_consec_err, kr, n,
                        g_batch_dst_w, g_batch_dst_h, submit_bpr,
                        (unsigned long long)g_batch_dst_va, dst_staged);
            }
        }
        if (g_gpu_consec_err >= 8) {
            g_gpu_disabled = 1;
            if (g_log) { fprintf(g_log, "DFGPU: %u consecutive GPU errors, falling back to CPU\n", g_gpu_consec_err); fflush(g_log); }
        }
    }
    g_tex_stage_off = 0;
    g_stage_dedup_cnt = 0;
}

static void dfgpu_log_stats(const char *tag)
{
    if (!g_log) return;
    fprintf(g_log,
        "=== DFGPU %s frame=%llu | GPU batches=%llu quads=%llu (%lluus: tiler=%llu frag=%llu) | "
        "CPU draw=%llu(%lluus) blur=%llu(%lluus) clear=%llu(%lluus) | "
        "skip(sh=%llu bl=%llu fmt=%llu daln=%llu taln=%llu oth=%llu) stg(tex=%llu dst=%llu hit=%llu) ===\n",
        tag, g_frames, g_gpu_batches, g_gpu_quads, g_gpu_us_acc, g_gpu_tiler_us, g_gpu_frag_us,
        g_cpu_draws, g_cpu_draw_us_acc, g_cnt_blur, g_blur_us_acc, g_cnt_clear, g_clear_us_acc,
        g_skip_shader, g_skip_blend, g_skip_fmt, g_skip_dst_aln, g_skip_tex_aln, g_skip_other,
        g_staged_tex, g_staged_dst, g_staged_hit);
    if (g_frames == 15 || (g_frames % 100) == 0) {
        fprintf(g_log, "DFGPU_HIST frame=%llu bm_ovf=%llu bm=[", g_frames, g_skip_bm_ovf);
        int first = 1;
        for (int i = 0; i < 64; i++) {
            if (g_skip_bm_hist[i]) {
                fprintf(g_log, "%s%d:%llu", first ? "" : " ", i, g_skip_bm_hist[i]);
                first = 0;
            }
        }
        fprintf(g_log, "] sh=[");
        first = 1;
        for (int i = 0; i < 32; i++) {
            if (g_skip_sh_hist[i]) {
                fprintf(g_log, "%s%d:%llu", first ? "" : " ", i, g_skip_sh_hist[i]);
                first = 0;
            }
        }
        fprintf(g_log, "]\n");
    }
    fflush(g_log);
}

/* Attempt to enqueue a draw_elements call into the Mali-G52 batch. Returns 1 if handled on GPU. */
static int try_gpu_draw_elements(void *ctx, uint32_t mode, uint32_t count,
    const void *indices, const void *verts, uint64_t a7)
{
    if (!g_mali_ready || g_gpu_disabled || !ctx || !verts || a7 != 0) {
        if (g_mali_ready && !g_gpu_disabled) g_skip_other++;
        return 0;
    }
    if (mode != 0 || count < 4 || (count & 3U) != 0 || count > 256) {
        g_skip_other++;
        return 0;
    }
    uint8_t *c = (uint8_t *)ctx;
    uint8_t *state = *(uint8_t **)(c + 0x10);
    if (!state) { g_skip_other++; return 0; }

    /* Destination check: 32-bit BGRA, no separate mask plane; stage non-64B dst when <= 11 MB */
    uint8_t *dst_ptr = *(uint8_t **)(c + 0x710);
    uint8_t *dst_msk = *(uint8_t **)(c + 0x718);
    int64_t dst_stride_s = *(int64_t *)(c + 0x720);
    uint32_t dst_bpp = *(uint32_t *)(c + 0x730);
    if (!dst_ptr || dst_bpp != 0x20U || (dst_msk && dst_msk != dst_ptr) || dst_stride_s == 0) {
        g_skip_other++;
        return 0;
    }
    int32_t min_x = *(int32_t *)(c + 0x738);
    int32_t max_x = *(int32_t *)(c + 0x73c);
    int32_t min_y = *(int32_t *)(c + 0x740);
    int32_t max_y = *(int32_t *)(c + 0x744);
    int32_t dw = max_x - min_x;
    int32_t dh = max_y - min_y;
    if (dw <= 0 || dh <= 0 || dw > 4096 || dh > 4096) {
        g_skip_other++;
        return 0;
    }
    int y_flip = (dst_stride_s < 0);
    uint32_t dst_bpr = (uint32_t)(y_flip ? -dst_stride_s : dst_stride_s);
    uint64_t dst_va = (uint64_t)(y_flip ? (dst_ptr + (int64_t)(dh - 1) * dst_stride_s) : dst_ptr);
    if (dst_bpr < (uint32_t)dw * 4U) {
        g_skip_other++;
        return 0;
    }
    int dst_needs_stage = ((dst_bpr & 63U) != 0 || (dst_va & 63ULL) != 0) ? 1 : 0;
    if (dst_needs_stage) {
        uint32_t dst_abpr = ((uint32_t)dw * 4U + 63U) & ~63U;
        uint64_t dst_asz = (uint64_t)dst_abpr * (uint64_t)dh;
        if (!g_dst_stage || dst_asz == 0 || dst_asz > g_dst_stage_sz) {
            if (g_log && g_daln_log_cnt < 5) {
                fprintf(g_log, "DFGPU: skip_daln #%u dst=%dx%d bpr=%u va=0x%llx asz=%llu\n",
                        g_daln_log_cnt, dw, dh, dst_bpr, (unsigned long long)dst_va, (unsigned long long)dst_asz);
                fflush(g_log);
                g_daln_log_cnt++;
            }
            g_skip_dst_aln++;
            return 0;
        }
    }

    /* Blend mode check: b1=OPQ(0), b3=SrcOver(1), b12=ADD(2) */
    uint8_t bm = state[0x1b0];
    uint32_t gpu_blend;
    if (bm == 1) gpu_blend = 0;
    else if (bm == 3) gpu_blend = 1;
    else if (bm == 12) gpu_blend = 2;
    else {
        if (bm < 64) g_skip_bm_hist[bm]++;
        g_skip_blend++;
        return 0;
    }

    /* Skip special per-context color blend/matrix overrides except OPQ (bm==1 is no-op in QC) */
    if ((state[0x1b1] & 1U) != 0 && bm != 1) {
        g_skip_bm_ovf++;
        g_skip_blend++;
        return 0;
    }

    /* Shader check: s0 (SOLID), s1 (TEX), s3 (TEX * vertex_color) */
    uint8_t sh = state[0x10];
    if (sh != 0 && sh != 1 && sh != 3) {
        if (sh < 32) g_skip_sh_hist[sh]++;
        g_skip_shader++;
        return 0;
    }

    /* Texture resolution for s1 / s3 */
    uint64_t tex_va = 0;
    uint32_t tex_w = 0, tex_h = 0, tex_bpr = 0, tex_fmt = 0, tex_nearest = 0;
    uint32_t row_bytes = 0, tex_abpr = 0;
    uint64_t tex_asz = 0;
    int tex_needs_stage = 0;
    float su = 1.0f, sv = 1.0f, bu = 0.0f, bv = 0.0f;
    if (sh != 0) {
        uint16_t t0type = *(uint16_t *)(state + 0x90);
        uint8_t *obj = *(uint8_t **)(state + 0xb0);
        if (!obj) { g_skip_other++; return 0; }
        /* Check color filter attached to tex0 (state+0x28 / state+0x30) */
        if (*(void **)(state + 0x28) != NULL) { g_skip_shader++; return 0; }

        uint8_t fmt_raw = 0xff;
        if (t0type == 1 || t0type == 2) {
            if (obj[0x70] == 0) { g_skip_other++; return 0; }
            /* Wrap mode must be CLAMP_TO_EDGE (swimg+0x34 bits 16..23 == 0) */
            uint32_t wrap_bits = *(uint32_t *)(obj + 0x34);
            if ((wrap_bits & 0x00ff0000U) != 0) { g_skip_other++; return 0; }
            uint8_t *rimg = *(uint8_t **)(obj + 8);
            if (!rimg) { g_skip_other++; return 0; }
            tex_va  = (uint64_t)(*(void **)(rimg + 0x58));
            tex_w   = *(uint32_t *)(rimg + 0x10);
            tex_h   = *(uint32_t *)(rimg + 0x14);
            int64_t rbpr = *(int64_t *)(rimg + 0x98);
            if (rbpr <= 0 || rbpr > 65536) { g_skip_other++; return 0; }
            tex_bpr = (uint32_t)rbpr;
            fmt_raw = rimg[0x90];
            if (t0type == 2 && fmt_raw >= 11 && fmt_raw <= 21) { g_skip_fmt++; return 0; }
        } else if (t0type == 3) {
            /* SWSurface (offscreen IOSurface / wallpaper / backdrop) */
            if (obj[0x70] != 0) { g_skip_other++; return 0; }
            tex_va  = (uint64_t)(*(void **)(obj + 0x50));
            int64_t sbpr = *(int64_t *)(obj + 0x48);
            if (sbpr <= 0 || sbpr > 65536) { g_skip_other++; return 0; }
            tex_bpr = (uint32_t)sbpr;
            tex_w   = *(uint32_t *)(obj + 0x28);
            tex_h   = *(uint32_t *)(obj + 0x2c);
            fmt_raw = (*(uint32_t *)(obj + 0x3c) & 7U) ? 1 : 9;
        } else {
            g_skip_other++;
            return 0;
        }
        if (!tex_va || tex_va == dst_va || tex_w == 0 || tex_h == 0 || tex_w > 4096 || tex_h > 4096) {
            g_skip_other++;
            return 0;
        }
        if (fmt_raw == 1) tex_fmt = 0;       /* BGRA8888 */
        else if (fmt_raw == 3) tex_fmt = 1;  /* BGRX8888 */
        else if (fmt_raw == 9) tex_fmt = 2;  /* A8 -> (a,a,a,a) */
        else if (fmt_raw == 10) tex_fmt = 3; /* L8 -> (l,l,l,1) */
        else { g_skip_fmt++; return 0; }

        row_bytes = tex_w * ((tex_fmt < 2U) ? 4U : 1U);
        if (row_bytes == 0 || row_bytes > tex_bpr) {
            g_skip_other++;
            return 0;
        }
        tex_abpr = (row_bytes + 63U) & ~63U;
        tex_asz = (uint64_t)tex_abpr * (uint64_t)tex_h;
        tex_needs_stage = ((tex_bpr & 63U) != 0 || (tex_va & 63ULL) != 0 ||
                           (g_tex_stage && tex_asz <= (256U * 1024U))) ? 1 : 0;
        if (tex_needs_stage && (!g_tex_stage || tex_asz == 0 || tex_asz > g_tex_stage_sz)) {
            if ((tex_bpr & 63U) != 0 || (tex_va & 63ULL) != 0) {
                if (g_log && g_taln_log_cnt < 5) {
                    fprintf(g_log, "DFGPU: skip_taln #%u tex=%ux%u bpr=%u va=0x%llx asz=%llu\n",
                            g_taln_log_cnt, tex_w, tex_h, tex_bpr, (unsigned long long)tex_va, (unsigned long long)tex_asz);
                    fflush(g_log);
                    g_taln_log_cnt++;
                }
                g_skip_tex_aln++;
                return 0;
            }
            tex_needs_stage = 0;
        }

        /* Texture filter mode at state+0x13: 0 = nearest */
        if (state[0x13] == 0) tex_nearest = 4U;

        su = *(const float *)(state + 0x60);
        sv = *(const float *)(state + 0x64);
        bu = *(const float *)(state + 0x68);
        bv = *(const float *)(state + 0x6c);
    }

    /* Scissor rect in destination-local inclusive pixels */
    int32_t cx0 = min_x, cy0 = min_y, cx1 = max_x, cy1 = max_y;
    if (c[0x40] != 0) {
        int32_t sx0 = *(int32_t *)(c + 0x20);
        int32_t sy0 = *(int32_t *)(c + 0x24);
        int32_t sx1 = sx0 + *(int32_t *)(c + 0x28);
        int32_t sy1 = sy0 + *(int32_t *)(c + 0x2c);
        if (sx0 > cx0) cx0 = sx0;
        if (sy0 > cy0) cy0 = sy0;
        if (sx1 < cx1) cx1 = sx1;
        if (sy1 < cy1) cy1 = sy1;
    }
    int32_t lx0 = cx0 - min_x;
    int32_t lx1 = cx1 - min_x - 1;
    int32_t ly0 = y_flip ? (dh - (cy1 - min_y)) : (cy0 - min_y);
    int32_t ly1 = y_flip ? (dh - 1 - (cy0 - min_y)) : (cy1 - min_y - 1);
    if (lx0 < 0) lx0 = 0;
    if (ly0 < 0) ly0 = 0;
    if (lx1 >= dw) lx1 = dw - 1;
    if (ly1 >= dh) ly1 = dh - 1;
    if (lx0 > lx1 || ly0 > ly1) {
        return 1; /* completely scissored out */
    }

    /* Validate & decode all quads before mutating batch state */
    uint32_t nquads = count >> 2;
    struct DFGpuQuadIn local_qs[DF_BATCH_MAX];
    if (nquads > DF_BATCH_MAX) { g_skip_other++; return 0; }

    const double *mat = *(const double **)(c + 0x2f8);
    float m00 = 1, m01 = 0, m02 = 0, m03 = 0;
    float m10 = 0, m11 = 1, m12 = 0, m13 = 0;
    float m30 = 0, m31 = 0, m32 = 0, m33 = 1;
    if (mat) {
        m00 = (float)mat[0];  m01 = (float)mat[4];  m02 = (float)mat[8];  m03 = (float)mat[12];
        m10 = (float)mat[1];  m11 = (float)mat[5];  m12 = (float)mat[9];  m13 = (float)mat[13];
        m30 = (float)mat[3];  m31 = (float)mat[7];  m32 = (float)mat[11]; m33 = (float)mat[15];
    }

    uint32_t valid_n = 0;
    int32_t q_bx0 = dw, q_by0 = dh, q_bx1 = -1, q_by1 = -1;
    const uint16_t *idx16 = (const uint16_t *)indices;
    const uint8_t *vbase = (const uint8_t *)verts;

    for (uint32_t qi = 0; qi < nquads; qi++) {
        float sx[4], sy[4], u[4], v[4];
        uint64_t col0 = 0;
        for (int k = 0; k < 4; k++) {
            uint32_t vi = idx16 ? (uint32_t)idx16[qi * 4 + k] : (qi * 4 + k);
            const uint8_t *vp = vbase + (size_t)vi * 0x30U;
            float vx = *(const float *)(vp + 0x00);
            float vy = *(const float *)(vp + 0x04);
            float vz = *(const float *)(vp + 0x08);
            float vw = *(const float *)(vp + 0x0c);
            float px, py, pw;
            if (mat) {
                px = vx * m00 + vy * m01 + vz * m02 + vw * m03;
                py = vx * m10 + vy * m11 + vz * m12 + vw * m13;
                pw = vx * m30 + vy * m31 + vz * m32 + vw * m33;
            } else {
                px = vx; py = vy; pw = vw;
            }
            if (!(pw > 0.999f && pw < 1.001f) || isnan(px) || isnan(py)) {
                g_skip_other++;
                return 0; /* perspective 3D or NaN -> CPU */
            }
            sx[k] = px - (float)min_x;
            sy[k] = y_flip ? ((float)dh - (py - (float)min_y)) : (py - (float)min_y);
            if (sh != 0) {
                u[k] = (*(const float *)(vp + 0x10)) * su + bu;
                v[k] = (*(const float *)(vp + 0x14)) * sv + bv;
            }
            uint64_t col_raw = *(const uint64_t *)(vp + 0x20);
            if (k == 0) {
                col0 = col_raw;
            } else if ((sh == 0 || sh == 3) && col_raw != col0) {
                g_skip_other++;
                return 0; /* per-vertex color gradient -> CPU */
            }
        }

        /* Bounding box clipped to scissor */
        float fx0 = sx[0], fx1 = sx[0], fy0 = sy[0], fy1 = sy[0];
        for (int k = 1; k < 4; k++) {
            if (sx[k] < fx0) fx0 = sx[k];
            if (sx[k] > fx1) fx1 = sx[k];
            if (sy[k] < fy0) fy0 = sy[k];
            if (sy[k] > fy1) fy1 = sy[k];
        }
        int32_t ix0 = (int32_t)floorf(fx0);
        int32_t iy0 = (int32_t)floorf(fy0);
        int32_t ix1 = (int32_t)ceilf(fx1);
        int32_t iy1 = (int32_t)ceilf(fy1);
        if (ix0 < lx0) ix0 = lx0;
        if (iy0 < ly0) iy0 = ly0;
        if (ix1 > lx1) ix1 = lx1;
        if (iy1 > ly1) iy1 = ly1;
        if (ix0 > ix1 || iy0 > iy1) continue; /* off-scissor quad */

        float cr = 1.0f, cg = 1.0f, cb = 1.0f, ca = 1.0f;
        if (sh == 0 || sh == 3) {
            uint16_t h[4];
            memcpy(h, &col0, 8);
            cr = f16_to_f32(h[0]);
            cg = f16_to_f32(h[1]);
            cb = f16_to_f32(h[2]);
            ca = f16_to_f32(h[3]);
        }

        struct DFGpuQuadIn *q = &local_qs[valid_n];
        memset(q, 0, sizeof(*q));
        q->flags = gpu_blend | tex_nearest;
        q->sc_x0 = (uint16_t)lx0;
        q->sc_y0 = (uint16_t)ly0;
        q->sc_x1 = (uint16_t)lx1;
        q->sc_y1 = (uint16_t)ly1;
        /* GL_QUADS loop order (0, 1, 2, 3) -> TRIANGLE_STRIP order (0, 1, 3, 2) */
        q->pos[0] = sx[0]; q->pos[1] = sy[0];
        q->pos[2] = sx[1]; q->pos[3] = sy[1];
        q->pos[4] = sx[3]; q->pos[5] = sy[3];
        q->pos[6] = sx[2]; q->pos[7] = sy[2];

        if (sh == 0) {
            q->kind = 0; /* FS_SOLID */
            q->ubo[0] = cr; q->ubo[1] = cg; q->ubo[2] = cb; q->ubo[3] = ca;
            q->ubo[8] = 0.0f; /* radius = 0 -> full quad coverage */
            q->ubo[9] = 1.0f;
        } else {
            /* Solve 2D affine UV(x, y) from (0, 1, 3) and verify corner 2 */
            float dx1 = sx[1] - sx[0], dy1 = sy[1] - sy[0];
            float dx2 = sx[3] - sx[0], dy2 = sy[3] - sy[0];
            float det = dx1 * dy2 - dx2 * dy1;
            if (fabsf(det) < 1e-4f) continue;
            float inv = 1.0f / det;
            float du1 = u[1] - u[0], du2 = u[3] - u[0];
            float dv1 = v[1] - v[0], dv2 = v[3] - v[0];
            float a00 = ( du1 * dy2 - du2 * dy1) * inv;
            float a01 = (-du1 * dx2 + du2 * dx1) * inv;
            float a02 = u[0] - a00 * sx[0] - a01 * sy[0];
            float a10 = ( dv1 * dy2 - dv2 * dy1) * inv;
            float a11 = (-dv1 * dx2 + dv2 * dx1) * inv;
            float a12 = v[0] - a10 * sx[0] - a11 * sy[0];
            float eu = fabsf(a00 * sx[2] + a01 * sy[2] + a02 - u[2]);
            float ev = fabsf(a10 * sx[2] + a11 * sy[2] + a12 - v[2]);
            if (eu > 0.02f || ev > 0.02f) {
                g_skip_other++;
                return 0; /* non-affine projective quad -> CPU */
            }
            q->kind = 1; /* FS_TEX */
            q->src_sid = DF_GPU_SID_USER_VA;
            q->src_fmt = tex_fmt;
            q->src_user_va = tex_va;
            q->src_w = tex_w;
            q->src_h = tex_h;
            q->src_bpr = tex_bpr;
            /* u0=(a00,a01,a02,a10), u1=(a11,a12,radius=0,aa=1), u2=(cr,cg,cb,ca), u3=rrect(0) */
            q->ubo[0] = a00; q->ubo[1] = a01; q->ubo[2] = a02; q->ubo[3] = a10;
            q->ubo[4] = a11; q->ubo[5] = a12; q->ubo[6] = 0.0f; q->ubo[7] = 1.0f;
            q->ubo[8] = cr;  q->ubo[9] = cg;  q->ubo[10] = cb;  q->ubo[11] = ca;
        }
        if (ix0 < q_bx0) q_bx0 = ix0;
        if (iy0 < q_by0) q_by0 = iy0;
        if (ix1 > q_bx1) q_bx1 = ix1;
        if (iy1 > q_by1) q_by1 = iy1;
        valid_n++;
    }

    if (valid_n == 0) return 1;

    int same_dst = (g_batch_cnt > 0 &&
                    g_batch_dst_va == dst_va && g_batch_dst_w == (uint32_t)dw &&
                    g_batch_dst_h == (uint32_t)dh && g_batch_dst_bpr == dst_bpr &&
                    g_batch_dst_staged == dst_needs_stage);

    uint32_t stage_off = 0, stage_abpr = tex_abpr;
    int dedup_hit = 0;
    if (tex_needs_stage && same_dst && g_batch_cnt + valid_n <= DF_BATCH_MAX) {
        for (uint32_t di = 0; di < g_stage_dedup_cnt; di++) {
            if (g_stage_dedup[di].va == tex_va && g_stage_dedup[di].w == tex_w &&
                g_stage_dedup[di].h == tex_h && g_stage_dedup[di].bpr == tex_bpr &&
                g_stage_dedup[di].fmt == tex_fmt) {
                stage_off = g_stage_dedup[di].off;
                stage_abpr = g_stage_dedup[di].abpr;
                dedup_hit = 1;
                break;
            }
        }
    }

    /* Flush if switching destination surface, batch full, or staging buffer full */
    if (g_batch_cnt > 0 &&
        (!same_dst || g_batch_cnt + valid_n > DF_BATCH_MAX ||
         (tex_needs_stage && !dedup_hit && (uint64_t)g_tex_stage_off + tex_asz > g_tex_stage_sz))) {
        dfgpu_flush_batch();
    }

    if (tex_needs_stage) {
        if (dedup_hit) {
            g_staged_hit++;
        } else {
            stage_off = g_tex_stage_off;
            stage_abpr = tex_abpr;
            const uint8_t *src_pix = (const uint8_t *)(uintptr_t)tex_va;
            uint8_t *dst_pix = g_tex_stage + stage_off;
            if (tex_bpr == tex_abpr) {
                memcpy(dst_pix, src_pix, (size_t)tex_abpr * tex_h);
            } else {
                for (uint32_t y = 0; y < tex_h; y++) {
                    memcpy(dst_pix + (size_t)y * tex_abpr,
                           src_pix + (size_t)y * tex_bpr,
                           row_bytes);
                }
            }
            if (g_stage_dedup_cnt < DF_STAGE_DEDUP_MAX) {
                struct DFStageDedup *de = &g_stage_dedup[g_stage_dedup_cnt++];
                de->va = tex_va;
                de->w = tex_w;
                de->h = tex_h;
                de->bpr = tex_bpr;
                de->fmt = tex_fmt;
                de->off = stage_off;
                de->abpr = tex_abpr;
            }
            g_tex_stage_off = (uint32_t)(((uint64_t)stage_off + tex_asz + 63ULL) & ~63ULL);
            g_staged_tex++;
        }
        for (uint32_t i = 0; i < valid_n; i++) {
            local_qs[i].src_sid = DF_GPU_SID_STAGE;
            local_qs[i].src_user_va = stage_off;
            local_qs[i].src_bpr = stage_abpr;
        }
    }

    if (g_batch_cnt == 0) {
        g_batch_dst_va  = dst_va;
        g_batch_dst_w   = (uint32_t)dw;
        g_batch_dst_h   = (uint32_t)dh;
        g_batch_dst_bpr = dst_bpr;
        g_batch_dst_staged = dst_needs_stage;
        g_dirty_x0 = q_bx0; g_dirty_y0 = q_by0;
        g_dirty_x1 = q_bx1; g_dirty_y1 = q_by1;
    } else {
        if (q_bx0 < g_dirty_x0) g_dirty_x0 = q_bx0;
        if (q_by0 < g_dirty_y0) g_dirty_y0 = q_by0;
        if (q_bx1 > g_dirty_x1) g_dirty_x1 = q_bx1;
        if (q_by1 > g_dirty_y1) g_dirty_y1 = q_by1;
    }
    memcpy(&g_batch.quads[g_batch_cnt], local_qs, valid_n * sizeof(struct DFGpuQuadIn));
    g_batch_cnt += valid_n;
    return 1;
}

static void hook_draw_elements(void *ctx, uint32_t mode, uint32_t count,
    const void *indices, const void *verts, uint64_t a5, uint64_t a6, uint64_t a7)
{
    if (try_gpu_draw_elements(ctx, mode, count, indices, verts, a7)) {
        return;
    }
    dfgpu_flush_batch();
    g_cpu_draws++;
    uint64_t t0 = now_us();
    orig_draw_elements(ctx, mode, count, indices, verts, a5, a6, a7);
    g_cpu_draw_us_acc += (now_us() - t0);
}

static void hook_draw_no_a7(void *ctx, uint32_t mode, uint32_t count,
    const void *indices, const void *verts, uint64_t a5, uint64_t a6, uint64_t a7)
{
    (void)a7;
    if (try_gpu_draw_elements(ctx, mode, count, indices, verts, 0)) {
        return;
    }
    dfgpu_flush_batch();
    g_cpu_draws++;
    uint64_t t0 = now_us();
    orig_draw_no_a7(ctx, mode, count, indices, verts, a5, a6, 0);
    g_cpu_draw_us_acc += (now_us() - t0);
}

static uint64_t hook_copy_rects(void *ctx, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
    dfgpu_flush_batch();
    return orig_copy_rects(ctx, a1, a2, a3, a4, a5, a6, a7);
}

static uint64_t hook_del_surf(void *ctx, void *surf)
{
    dfgpu_flush_batch();
    return orig_del_surf(ctx, surf);
}

static uint64_t hook_bind_surf(void *ctx, void *surf)
{
    dfgpu_flush_batch();
    return orig_bind_surf(ctx, surf);
}

static uint64_t hook_blur_surface(void *ctx, void *surf, void *params, void *a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7, float s0, float s1)
{
    dfgpu_flush_batch();
    if (g_log && g_blur_log_cnt < 5) {
        uint8_t *c = (uint8_t *)ctx;
        int32_t dw = c ? (*(int32_t *)(c + 0x73c) - *(int32_t *)(c + 0x738)) : 0;
        int32_t dh = c ? (*(int32_t *)(c + 0x744) - *(int32_t *)(c + 0x740)) : 0;
        fprintf(g_log, "DFGPU: blur #%u surf=%p params=%p a3=%p s0=%.2f s1=%.2f dst=%dx%d\n",
                g_blur_log_cnt, surf, params, a3, (double)s0, (double)s1, dw, dh);
        fflush(g_log);
        g_blur_log_cnt++;
    }
    g_cnt_blur++;
    uint64_t t0 = now_us();
    uint64_t r = orig_blur_surface(ctx, surf, params, a3, a4, a5, a6, a7, s0, s1);
    g_blur_us_acc += (now_us() - t0);
    return r;
}

static uint64_t hook_clear(void *ctx, const void *rect, const void *color)
{
    dfgpu_flush_batch();
    g_cnt_clear++;
    uint64_t t0 = now_us();
    uint64_t r = orig_clear(ctx, rect, color);
    g_clear_us_acc += (now_us() - t0);
    return r;
}

static uint64_t hook_set_surf(void *ctx, void *surf)
{
    dfgpu_flush_batch();
    uint64_t r = orig_set_surf(ctx, surf);
    if (ctx && r) {
        if (!g_mali_ready) {
            dfgpu_check_mali_ready();
        }
        int32_t w = *(int32_t *)((uint8_t *)ctx + 0x73c) - *(int32_t *)((uint8_t *)ctx + 0x738);
        int32_t h = *(int32_t *)((uint8_t *)ctx + 0x744) - *(int32_t *)((uint8_t *)ctx + 0x740);
        if (w >= 1000 && h >= 2000) {
            g_frames++;
            if (g_frames == 2 || g_frames == 5 || g_frames == 15 || (g_frames % 50) == 0) {
                dfgpu_log_stats("FRAME");
            }
        }
    }
    return r;
}

static uint64_t hook_flush(void *ctx)
{
    dfgpu_flush_batch();
    return orig_flush(ctx);
}

static uint64_t hook_ret_flush(uint64_t x0)
{
    if (g_batch_cnt) dfgpu_flush_batch();
    return x0;
}

static uint64_t hook_set_dst(void *ctx, void *base, int64_t stride, uint32_t bpp,
    void *a4, int64_t a5, int32_t x, int32_t y, int32_t w, int32_t h)
{
    dfgpu_flush_batch();
    return orig_set_dst(ctx, base, stride, bpp, a4, a5, x, y, w, h);
}

__attribute__((constructor))
static void dfgpu_init(void)
{
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "backboardd") != 0) {
        return;
    }
    mach_timebase_info(&g_tb);
    g_log = fopen("/private/var/tmp/dfgpu.log", "w");
    if (g_log) {
        fprintf(g_log, "DFGPU: Stage G4 init in %s (pid=%d)\n", prog, getpid());
        fflush(g_log);
    }

    /* 1. Open IOAcceleratorES (DFIOAcceleratorUC) */
    void *iok = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (iok) {
        fn_IOServiceMatching pMatch = (fn_IOServiceMatching)dlsym(iok, "IOServiceMatching");
        fn_IOServiceGetMatchingService pGet = (fn_IOServiceGetMatchingService)dlsym(iok, "IOServiceGetMatchingService");
        fn_IOServiceOpen pOpen = (fn_IOServiceOpen)dlsym(iok, "IOServiceOpen");
        fn_IOObjectRelease pRel = (fn_IOObjectRelease)dlsym(iok, "IOObjectRelease");
        g_io_call = (fn_IOConnectCallMethod)dlsym(iok, "IOConnectCallMethod");
        if (pMatch && pGet && pOpen && g_io_call) {
            uint32_t svc = pGet(0, pMatch("IOAcceleratorES"));
            if (svc) {
                kern_return_t kr = pOpen(svc, mach_task_self(), 0, &g_acc_conn);
                if (pRel) pRel(svc);
                if (kr == KERN_SUCCESS) {
                    dfgpu_check_mali_ready();
                    uint64_t stg[4] = {0};
                    uint32_t scnt = 4;
                    if (g_io_call(g_acc_conn, 0x105, NULL, 0, NULL, 0, stg, &scnt, NULL, NULL) == KERN_SUCCESS &&
                        stg[0] && stg[1] && stg[3]) {
                        g_tex_stage = (uint8_t *)(uintptr_t)stg[0];
                        g_tex_stage_sz = (uint32_t)stg[1];
                        g_dst_stage = g_tex_stage + stg[2];
                        g_dst_stage_sz = (uint32_t)stg[3];
                        if (g_log) {
                            fprintf(g_log, "DFGPU: staging mapped uva=0x%llx tex=%uKB dst=%uKB\n",
                                    (unsigned long long)stg[0], g_tex_stage_sz >> 10, g_dst_stage_sz >> 10);
                            fflush(g_log);
                        }
                    }
                }
            }
        }
    }

    /* 2. Locate QuartzCore DSC slide and patch CA::OGL::SWContext vtable via COW */
    intptr_t qc_slide = 0;
    int found_qc = 0;
    uint32_t nimg = _dyld_image_count();
    for (uint32_t i = 0; i < nimg; i++) {
        const char *name = _dyld_get_image_name(i);
        if (name && strstr(name, "/QuartzCore.framework/QuartzCore")) {
            qc_slide = _dyld_get_image_vmaddr_slide(i);
            found_qc = 1;
            break;
        }
    }
    if (!found_qc) {
        if (g_log) { fprintf(g_log, "DFGPU: QuartzCore image not found\n"); fflush(g_log); }
        return;
    }

    uintptr_t vt_addr = (uintptr_t)(QC_VTABLE_VA + (uint64_t)qc_slide);
    uintptr_t pg_addr = vt_addr & ~(uintptr_t)0x3fffULL;
    kern_return_t kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)pg_addr, 0x8000,
                                       FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (kr != KERN_SUCCESS) {
        if (g_log) { fprintf(g_log, "DFGPU: vm_protect(0x%lx) failed kr=0x%x\n", pg_addr, kr); fflush(g_log); }
        return;
    }

    void **vt = (void **)vt_addr;
    orig_draw_elements = (fn_draw_elements)vt[SLOT_DRAW];
    orig_draw_no_a7    = (fn_draw_elements)vt[SLOT_DRAW_NO_A7];
    orig_copy_rects    = (fn_copy_rects)vt[SLOT_COPY];
    orig_del_surf      = (fn_del_surf)vt[SLOT_DEL_SURF];
    orig_bind_surf     = (fn_bind_surf)vt[SLOT_BIND_SURF];
    orig_blur_surface  = (fn_blur_surface)vt[SLOT_BLUR];
    orig_clear         = (fn_clear)vt[SLOT_CLEAR];
    orig_set_surf      = (fn_set_surf)vt[SLOT_SET_SURF];
    orig_flush         = (fn_flush)vt[SLOT_FLUSH];
    orig_set_dst       = (fn_set_dst)vt[SLOT_SET_DST];

    vt[SLOT_DRAW]       = (void *)hook_draw_elements;
    vt[SLOT_DRAW_NO_A7] = (void *)hook_draw_no_a7;
    vt[SLOT_COPY]       = (void *)hook_copy_rects;
    vt[SLOT_DEL_SURF]   = (void *)hook_del_surf;
    vt[SLOT_BIND_SURF]  = (void *)hook_bind_surf;
    vt[SLOT_BLUR]       = (void *)hook_blur_surface;
    vt[SLOT_CLEAR]      = (void *)hook_clear;
    vt[SLOT_SET_SURF]   = (void *)hook_set_surf;
    vt[SLOT_FLUSH]      = (void *)hook_flush;
    vt[SLOT_SET_DST]    = (void *)hook_set_dst;

    /* Hook pure-ret lifecycle/flush/finish slots so GPU batch ALWAYS flushes before SwapEnd */
    static const int kRetFlushSlots[] = { 3, 5, 7, 10, 11, 17, 18, 19, 26, 27, 31 };
    for (unsigned i = 0; i < sizeof(kRetFlushSlots) / sizeof(kRetFlushSlots[0]); i++) {
        void *fn = vt[kRetFlushSlots[i]];
        if (fn && *(const uint32_t *)fn == 0xd65f03c0U) {
            vt[kRetFlushSlots[i]] = (void *)hook_ret_flush;
        }
    }

    if (g_log) {
        fprintf(g_log, "DFGPU: Stage G4 hooked 10 SWContext slots @ 0x%lx (slide=0x%lx)\n",
                vt_addr, (unsigned long)qc_slide);
        fflush(g_log);
    }
}
