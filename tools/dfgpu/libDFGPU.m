// DarwinFire Stage G3: libDFGPU.dylib — QuartzCore CA::OGL::SWContext -> Mali-G52 GPU interceptor.
// Loaded inside backboardd when CA::OGL::SWContext::new() runs (via /Applications/DemoApp.app/PkgInfo).
// Hooks CA::OGL::SWContext vtable (0x1d5b317c8 + dsc_slide) via mach_vm_protect(VM_PROT_COPY):
//   - slot  32 (+0x100): draw_elements
//   - slot  80 (+0x280): copy_rects
//   - slot  98 (+0x310): blur_surface
//   - slot 106 (+0x350): clear
//   - slot 107 (+0x358): set_destination_surface
//   - slot 122 (+0x3d0): set_destination
// G3 v1: proves live vtable interception + IOAcceleratorES connection + captures exact per-frame
// SWContext call telemetry into /private/var/tmp/dfgpu.log for G4 Mali-G52 offloading.

#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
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

#define QC_VTABLE_VA  0x1d5b317c8ULL
#define SLOT_DRAW     32
#define SLOT_COPY     80
#define SLOT_BLUR     98
#define SLOT_CLEAR    106
#define SLOT_SET_SURF 107
#define SLOT_SET_DST  122

typedef void (*fn_draw_elements)(void *ctx, uint32_t mode, uint32_t count,
    const void *indices, const void *verts, uint64_t a5, uint64_t a6, uint64_t a7);
typedef void (*fn_copy_rects)(void *ctx, void *a1, void *a2, void *a3, uint64_t a4);
typedef void (*fn_blur_surface)(void *ctx, void *surf, void *params, void *a3, float s0, float s1);
typedef void (*fn_clear)(void *ctx, const void *rect, const void *color);
typedef void (*fn_set_surf)(void *ctx, void *surf);
typedef void (*fn_set_dst)(void *ctx, void *base, int64_t stride, uint32_t bpp,
    void *a4, int64_t a5, int32_t x, int32_t y, int32_t w, int32_t h);

static fn_draw_elements orig_draw_elements;
static fn_copy_rects    orig_copy_rects;
static fn_blur_surface  orig_blur_surface;
static fn_clear         orig_clear;
static fn_set_surf      orig_set_surf;
static fn_set_dst       orig_set_dst;

static uint32_t g_acc_conn;
static fn_IOConnectCallMethod g_io_call;
static FILE *g_log;

static uint64_t g_frames;
static uint64_t g_cnt_draw, g_cnt_copy, g_cnt_blur, g_cnt_clear, g_cnt_surf;
static uint32_t g_shader_hist[64];
static uint32_t g_blend_hist[64];
static uint32_t g_texfmt_hist[32];
static uint32_t g_prim_hist[16];
static uint64_t g_draw_us_acc, g_blur_us_acc, g_clear_us_acc, g_copy_us_acc;
static mach_timebase_info_data_t g_tb = {1, 1};

static inline uint64_t now_us(void)
{
    return (mach_absolute_time() * g_tb.numer / g_tb.denom) / 1000ULL;
}

static void dfgpu_flush_log(const char *tag)
{
    if (!g_log) return;
    fprintf(g_log,
        "=== DFGPU %s frame=%llu surf=%llu clear=%llu(%lluus) draw=%llu(%lluus) copy=%llu(%lluus) blur=%llu(%lluus) ===\n",
        tag, g_frames, g_cnt_surf,
        g_cnt_clear, g_clear_us_acc,
        g_cnt_draw, g_draw_us_acc,
        g_cnt_copy, g_copy_us_acc,
        g_cnt_blur, g_blur_us_acc);
    fprintf(g_log, "  shaders:");
    for (int i = 0; i < 64; i++) if (g_shader_hist[i]) fprintf(g_log, " s%d=%u", i, g_shader_hist[i]);
    fprintf(g_log, "\n  blends:");
    for (int i = 0; i < 64; i++) if (g_blend_hist[i]) fprintf(g_log, " b%d=%u", i, g_blend_hist[i]);
    fprintf(g_log, "\n  prims:");
    for (int i = 0; i < 16; i++) if (g_prim_hist[i]) fprintf(g_log, " p%d=%u", i, g_prim_hist[i]);
    fprintf(g_log, "\n  texfmt:");
    for (int i = 0; i < 32; i++) if (g_texfmt_hist[i]) fprintf(g_log, " f%d=%u", i, g_texfmt_hist[i]);
    fprintf(g_log, "\n");
    fflush(g_log);
}

static void hook_draw_elements(void *ctx, uint32_t mode, uint32_t count,
    const void *indices, const void *verts, uint64_t a5, uint64_t a6, uint64_t a7)
{
    g_cnt_draw++;
    if (mode < 16) g_prim_hist[mode]++;
    if (ctx) {
        uint8_t *state = *(uint8_t **)((uint8_t *)ctx + 0x10);
        if (state) {
            uint8_t st = state[0x10];
            uint8_t bm = state[0x1b0];
            if (st < 64) g_shader_hist[st]++;
            if (bm < 64) g_blend_hist[bm]++;
            uint16_t t0type = *(uint16_t *)(state + 0x90);
            if (t0type == 1 || t0type == 2) {
                uint8_t *swimg = *(uint8_t **)(state + 0xb0);
                if (swimg) {
                    uint8_t *rimg = *(uint8_t **)(swimg + 8);
                    if (rimg) {
                        uint8_t fmt = rimg[0x90];
                        if (fmt < 32) g_texfmt_hist[fmt]++;
                    }
                }
            }
        }
    }
    uint64_t t0 = now_us();
    orig_draw_elements(ctx, mode, count, indices, verts, a5, a6, a7);
    g_draw_us_acc += (now_us() - t0);
}

static void hook_copy_rects(void *ctx, void *a1, void *a2, void *a3, uint64_t a4)
{
    g_cnt_copy++;
    uint64_t t0 = now_us();
    orig_copy_rects(ctx, a1, a2, a3, a4);
    g_copy_us_acc += (now_us() - t0);
}

static void hook_blur_surface(void *ctx, void *surf, void *params, void *a3, float s0, float s1)
{
    g_cnt_blur++;
    uint64_t t0 = now_us();
    orig_blur_surface(ctx, surf, params, a3, s0, s1);
    g_blur_us_acc += (now_us() - t0);
}

static void hook_clear(void *ctx, const void *rect, const void *color)
{
    g_cnt_clear++;
    uint64_t t0 = now_us();
    orig_clear(ctx, rect, color);
    g_clear_us_acc += (now_us() - t0);
}

static void hook_set_surf(void *ctx, void *surf)
{
    g_cnt_surf++;
    orig_set_surf(ctx, surf);
    if (ctx) {
        int32_t w = *(int32_t *)((uint8_t *)ctx + 0x73c) - *(int32_t *)((uint8_t *)ctx + 0x738);
        int32_t h = *(int32_t *)((uint8_t *)ctx + 0x744) - *(int32_t *)((uint8_t *)ctx + 0x740);
        if (w >= 1000 && h >= 2000) {
            g_frames++;
            if (g_frames == 2 || g_frames == 5 || g_frames == 15 || (g_frames % 50) == 0) {
                dfgpu_flush_log("FRAME");
            }
        }
    }
}

static void hook_set_dst(void *ctx, void *base, int64_t stride, uint32_t bpp,
    void *a4, int64_t a5, int32_t x, int32_t y, int32_t w, int32_t h)
{
    orig_set_dst(ctx, base, stride, bpp, a4, a5, x, y, w, h);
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
        fprintf(g_log, "DFGPU: init in %s (pid=%d)\n", prog, getpid());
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
                if (kr == KERN_SUCCESS && g_log) {
                    uint64_t info[6] = {0};
                    uint32_t oc = 6;
                    g_io_call(g_acc_conn, 0x100, NULL, 0, NULL, 0, info, &oc, NULL, NULL);
                    fprintf(g_log, "DFGPU: IOAcceleratorES UP gid=0x%llx mhz=%llu armed=%llu\n",
                            (unsigned long long)info[0], (unsigned long long)info[1], (unsigned long long)info[2]);
                    fflush(g_log);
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
    orig_copy_rects    = (fn_copy_rects)vt[SLOT_COPY];
    orig_blur_surface  = (fn_blur_surface)vt[SLOT_BLUR];
    orig_clear         = (fn_clear)vt[SLOT_CLEAR];
    orig_set_surf      = (fn_set_surf)vt[SLOT_SET_SURF];
    orig_set_dst       = (fn_set_dst)vt[SLOT_SET_DST];

    vt[SLOT_DRAW]     = (void *)hook_draw_elements;
    vt[SLOT_COPY]     = (void *)hook_copy_rects;
    vt[SLOT_BLUR]     = (void *)hook_blur_surface;
    vt[SLOT_CLEAR]    = (void *)hook_clear;
    vt[SLOT_SET_SURF] = (void *)hook_set_surf;
    vt[SLOT_SET_DST]  = (void *)hook_set_dst;

    if (g_log) {
        fprintf(g_log, "DFGPU: hooked SWContext vtable @ 0x%lx (slide=0x%lx) draw=%p blur=%p clear=%p\n",
                vt_addr, (unsigned long)qc_slide, (void *)orig_draw_elements,
                (void *)orig_blur_surface, (void *)orig_clear);
        fflush(g_log);
    }
}
