
/* fix-xcode16 P6: probe IOMobileFramebuffer for fire (appended to
 * IOPlatformExpert.cpp). Not a real display driver: the class is named
 * IOMobileFramebuffer so that IOServiceMatching("IOMobileFramebuffer") from
 * IOMobileFramebuffer.framework finds it. Every user-client call is logged
 * ("mfb sel ...") and answered with success and zeroed output, so the log shows
 * which selectors backboardd/QuartzCore need. clientMemoryForType hands out the
 * MT6768 framebuffer the df console draws into. */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include "df_apple_logo.h"

extern "C" int proc_selfpid(void);
extern "C" volatile uint32_t *df_fbva;
extern "C" volatile uint32_t *df_wdt;
extern "C" int df_gui_active;
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr,
                                            vm_size_t size);
extern "C" vm_offset_t ml_static_ptovirt(vm_offset_t paddr);
struct _vm_map;
typedef struct _vm_map *vm_map_t;
extern "C" vm_map_t get_task_map(task_t task);
extern "C" kern_return_t mach_vm_allocate(vm_map_t target,
                                          mach_vm_address_t *address,
                                          mach_vm_size_t size, int flags);
extern "C" mach_msg_return_t
mach_msg_send_from_kernel_proper(mach_msg_header_t *msg,
                                 mach_msg_size_t send_size);

#define DF_MFB_PHYS 0x7ce6a000ULL
/* Physical LCD panel buffer is 1080x2400 (top of 1080x2460 display);
 * iOS renders natively at 1080x2400 @3x (= 360x800 pt, razor-sharp 1:1 pixels) with
 * stride 1088 px (4352 B = 68 * 64 B, natively 64-byte aligned for Mali-G52!). */
#define DF_LCD_W 1080
#define DF_LCD_H 2400
#define DF_MFB_W 1080
#define DF_MFB_H 2400
#define DF_MFB_STRIDE_PX 1088   /* 4352 B = 68 * 64 B: natively 64-byte aligned for Mali-G52! */
#define DF_L0_PHYS 0x7c430000ULL
#define DF_L0_STRIDE 4352
#define DF_L0_H 2460

extern "C" volatile int df_mali_auto_arm;

static mach_vm_address_t g_user_fb_addr = 0;
static IOBufferMemoryDescriptor *g_sw_fb_md = NULL;
static uint32_t *g_sw_fb_kva = NULL;

#define DF_IOS_MAX_SURFACES 64
#define DF_IOS_MAX_POOL_BYTES (128u * 1024u * 1024u)

struct DFIOSurfaceSlot {
  bool in_use;
  uint32_t width;
  uint32_t height;
  uint32_t bytes_per_row;
  uint32_t bytes_per_elem;
  uint32_t pixel_format;
  uint32_t alloc_size;
  uint32_t seed;
  int32_t refcnt;
  IOBufferMemoryDescriptor *md;
  uint32_t *kva;
  task_t owner_task;
  mach_vm_address_t owner_uva;
};

static DFIOSurfaceSlot g_ios_surfaces[DF_IOS_MAX_SURFACES];
static IOLock *g_ios_lock = NULL;
static uint64_t g_ios_pool_bytes = 0;

static volatile uint32_t *df_l0va = NULL;
static volatile int g_boot_logo_done = 0;
static uint32_t g_boot_bar_ticks = 0;

/* Apple iOS 16 wallpaper (SydneyWallpaper.jpg), 540x1200 BGRA, made by tools/make_wallpaper.py.
 * PosterBoard needs Metal, so SpringBoard draws pure black where the wallpaper should be; SwapEnd
 * shows this image under every pure-black pixel instead. fix-xcode16.sh fills in the path. */
#define DF_WALL_W 544   /* 2176 B rows: 64-byte aligned for the Mali */
#define DF_WALL_H 1200
__asm__(".section __TEXT,__const\n"
        ".p2align 14\n"   /* page aligned: the Mali maps it with 4K PTEs from page-truncated PAs */
        ".globl _df_wall_px\n"
        "_df_wall_px:\n"
        ".incbin \"@DF_WALL_PATH@\"\n"
        ".text\n");
extern "C" const uint32_t df_wall_px[DF_WALL_W * DF_WALL_H];
/* xnu/df_mali.c: GPU compositor + G1 MMU/submit; returns 0 when the Mali drew the frame */
extern "C" int df_mali_compose(const uint32_t *swfb);
extern "C" int df_mali_map_surface(uint32_t sid, const void *kva, uint32_t alloc_size, uint64_t *out_gpu_va);
extern "C" int df_mali_unmap_surface(uint32_t sid);
extern "C" int df_mali_map_user_pages(uint32_t slot, const uint64_t *pas, uint32_t npages, uint64_t *out_gpu_va);
extern "C" void df_mali_unmap_user_pages(uint32_t slot, uint32_t npages);
extern "C" int df_mali_flush_pt(void);
extern "C" int df_mali_map_stage(const void *kva, uint32_t alloc_size, uint64_t *out_gpu_va);
extern "C" int df_mali_fill_rect(uint64_t target_gpu_va, uint32_t fb_w, uint32_t fb_h,
    uint32_t fb_stride, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
    uint32_t argb, void *target_kva, uint32_t target_alloc_sz);
extern "C" int df_mali_submit_raw(uint64_t job_va, uint32_t slot, uint32_t *out_raw);
struct df_mali_quad_desc {
  uint32_t kind;
  uint32_t flags;
  uint64_t src_gpu_va;
  uint32_t src_w;
  uint32_t src_h;
  uint32_t src_bpr;
  uint32_t src_fmt;
  uint16_t sc_x0, sc_y0, sc_x1, sc_y1;
  uint32_t pos_f32[8];
  uint32_t ubo_f32[16];
};
extern "C" int df_mali_submit_quads(uint64_t target_gpu_va, uint32_t fb_w, uint32_t fb_h,
    uint32_t fb_stride, uint32_t batch_flags, uint32_t clear_argb,
    uint32_t dirty_x0, uint32_t dirty_y0, uint32_t dirty_x1, uint32_t dirty_y1,
    const struct df_mali_quad_desc *quads, uint32_t count,
    void *target_kva, uint32_t target_alloc_sz,
    uint32_t *out_tiler_us, uint32_t *out_frag_us);
extern "C" void df_mali_get_stats(uint32_t *gpu_id, uint32_t *gpu_mhz, uint32_t *armed,
    uint32_t *irq_cnt, uint32_t *comp_frames, uint32_t *g1_jobs);

/* xnu/df_power.c: live SYV690 charger + battery telemetry */
extern "C" volatile int df_batt_valid;
extern "C" volatile uint32_t df_batt_pct;
extern "C" volatile uint32_t df_batt_mv;
extern "C" volatile uint32_t df_vbus_mv;
extern "C" volatile int32_t df_ichg_ma;
extern "C" volatile int df_batt_charging;
extern "C" volatile int df_batt_ext_conn;
extern "C" volatile int df_batt_full;

static IOLock *g_gpu_lock = NULL;
static IOLock *g_g2_io_lock = NULL;

/* G1 userspace GPU command buffer structs (DFIOAcceleratorUC sel 0x103) */
#define DF_GPU_MAGIC        0x44464731U /* "DFG1" */
#define DF_GPU_OP_FILL_RECT 1U
#define DF_GPU_OP_RAW_JOB   2U
#define DF_GPU_MAX_CMDS     64U

struct DFGpuCmd {
  uint32_t op;
  uint32_t arg0;      /* FILL_RECT: x | RAW_JOB: slot (0=JS0, 1=JS1) */
  uint32_t arg1;      /* FILL_RECT: y */
  uint32_t arg2;      /* FILL_RECT: w */
  uint32_t arg3;      /* FILL_RECT: h */
  uint32_t color;     /* FILL_RECT: 0xAARRGGBB */
  uint64_t job_va;    /* RAW_JOB: GPU VA of job descriptor */
};

struct DFGpuSubmitHeader {
  uint32_t magic;
  uint32_t target_sid; /* 0 = physical LCD FB, 1..63 = IOSurface slot */
  uint32_t cmd_count;
  uint32_t flags;
};

/* G2/G4 userspace quad batch structs (DFIOAcceleratorUC sel 0x104) */
#define DF_GPU_G2_MAGIC      0x44464732U /* "DFG2" */
#define DF_GPU_G2_MAX_QUADS  128U
#define DF_GPU_SID_WALL      0xFFFFFFFFU /* built-in 544x1200 wallpaper @ 0x30000000 */
#define DF_GPU_SID_USER_VA   0xFFFFFFFEU /* caller user-space buffer pinned via fTask */
#define DF_GPU_SID_STAGE     0xFFFFFFFDU /* permanent 4 MB GPU texture staging offset */
#define DF_GPU_SID_STAGE_DST 0xFFFFFFFCU /* permanent 11 MB GPU destination staging area */
#define DF_GPU_STAGE_TEX_SZ  (4u * 1024u * 1024u)
#define DF_GPU_STAGE_DST_OFF DF_GPU_STAGE_TEX_SZ
#define DF_GPU_STAGE_DST_SZ  (11u * 1024u * 1024u)
#define DF_GPU_STAGE_TOTAL   (DF_GPU_STAGE_TEX_SZ + DF_GPU_STAGE_DST_SZ)
#define DF_GPU_G2_MAX_PIN    64U
#define DF_GPU_G2_MAX_PAGES  4096U       /* 16 MB max single surface */

static IOBufferMemoryDescriptor *g_gpu_stage_md = NULL;
static uint8_t *g_gpu_stage_kva = NULL;

struct DFGpuQuadIn {
  uint32_t kind;        /* 0=SOLID, 1=TEX, 2=BLUR */
  uint32_t flags;       /* bits[1:0]=blend(0=OPQ,1=BLD,2=ADD), bit2=nearest */
  uint32_t src_sid;     /* 0, 1..63 IOSurface, DF_GPU_SID_WALL, or DF_GPU_SID_USER_VA */
  uint32_t src_fmt;     /* 0=BGRA8888, 1=BGRX8888, 2=A8->AAAA, 3=L8->LLL1 */
  uint64_t src_user_va; /* valid when src_sid == DF_GPU_SID_USER_VA */
  uint32_t src_w;
  uint32_t src_h;
  uint32_t src_bpr;     /* 64-byte aligned row stride */
  uint32_t reserved;
  uint16_t sc_x0, sc_y0, sc_x1, sc_y1;
  uint32_t pos_f32[8];  /* 4 (x,y) screen coords (TRIANGLE_STRIP) */
  uint32_t ubo_f32[16]; /* 64B shader uniform block */
};

struct DFGpuQuadBatchHeader {
  uint32_t magic;       /* DF_GPU_G2_MAGIC */
  uint32_t target_sid;  /* 0=LCD FB, 1..63=IOSurface, or DF_GPU_SID_USER_VA */
  uint32_t quad_count;  /* 1..128 */
  uint32_t flags;       /* bit0=preserve_dst (preload), bit1=clear_dst */
  uint32_t clear_argb;
  uint32_t dst_w;       /* valid when target_sid == DF_GPU_SID_USER_VA */
  uint32_t dst_h;
  uint32_t dst_bpr;     /* 64-byte aligned row stride */
  uint64_t dst_user_va; /* valid when target_sid == DF_GPU_SID_USER_VA */
  uint16_t dirty_x0, dirty_y0, dirty_x1, dirty_y1;
};

static struct df_mali_quad_desc g_g2_quads[DF_GPU_G2_MAX_QUADS];
static uint8_t g_g2_inbuf[20480] __attribute__((aligned(64)));
static uint64_t g_g2_pas[DF_GPU_G2_MAX_PAGES];

static void df_flush_fb(void) {
  if (df_wdt) {
    df_wdt[0x08 / 4] = 0x1971; /* WDT_RST reload */
  }
  if (!df_fbva)
    return;
  for (uintptr_t a = (uintptr_t)df_fbva;
       a < (uintptr_t)df_fbva + (uintptr_t)DF_LCD_W * DF_LCD_H * 4; a += 64) {
    __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static void df_clear_l0(void) {
  size_t bytes = (size_t)DF_L0_STRIDE * DF_L0_H;
  if (!df_l0va) {
    df_l0va = (volatile uint32_t *)ml_io_map_unmappable(DF_L0_PHYS,
                                                        (vm_size_t)bytes);
  }
  if (df_l0va) {
    size_t words = bytes / 4;
    for (size_t i = 0; i < words; i++) {
      df_l0va[i] = 0xff000000U;
    }
    for (uintptr_t a = (uintptr_t)df_l0va; a < (uintptr_t)df_l0va + bytes;
         a += 64) {
      __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    }
  }
  /* Also clear bottom 60 rows (2400..2459) of OVL0 L3 (1080x2460) so no blue strip remains */
  size_t tail_bytes = (size_t)DF_LCD_W * (DF_L0_H - DF_LCD_H) * 4;
  static volatile uint32_t *df_l3_tail = NULL;
  if (!df_l3_tail) {
    df_l3_tail = (volatile uint32_t *)ml_io_map_unmappable(
        DF_MFB_PHYS + (vm_offset_t)DF_LCD_W * DF_LCD_H * 4,
        (vm_size_t)tail_bytes);
  }
  if (df_l3_tail) {
    size_t tw = tail_bytes / 4;
    for (size_t i = 0; i < tw; i++) {
      df_l3_tail[i] = 0xff000000U;
    }
    for (uintptr_t a = (uintptr_t)df_l3_tail;
         a < (uintptr_t)df_l3_tail + tail_bytes; a += 64) {
      __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    }
  }
  __asm__ volatile("dsb sy" ::: "memory");
  if (df_wdt) {
    df_wdt[0x08 / 4] = 0x1971;
  }
}

#define DF_BAR_X 330
#define DF_BAR_Y 1480
#define DF_BAR_W 420
#define DF_BAR_H 8

static void df_draw_boot_bar(uint32_t fill_w, uint32_t pulse_x) {
  if (!df_fbva || g_boot_logo_done)
    return;
  if (fill_w > DF_BAR_W)
    fill_w = DF_BAR_W;
  for (uint32_t dy = 0; dy < DF_BAR_H; dy++) {
    volatile uint32_t *row = &df_fbva[(DF_BAR_Y + dy) * DF_LCD_W + DF_BAR_X];
    int edge = (dy == 0 || dy == DF_BAR_H - 1);
    for (uint32_t dx = 0; dx < DF_BAR_W; dx++) {
      if (edge && (dx < 2 || dx >= DF_BAR_W - 2)) {
        row[dx] = 0xff000000U;
      } else if (dx < fill_w) {
        row[dx] = 0xffffffffU;
      } else if (dx >= pulse_x && dx < pulse_x + 36) {
        row[dx] = 0xff707070U;
      } else {
        row[dx] = 0xff2c2c2eU;
      }
    }
    for (uintptr_t a = (uintptr_t)row; a < (uintptr_t)(row + DF_BAR_W);
         a += 64) {
      __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    }
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static void df_draw_apple_logo(void) {
  if (!df_fbva)
    return;
  const uint32_t x0 = (DF_LCD_W - DF_LOGO_W) / 2;
  const uint32_t y0 = (DF_LCD_H - DF_LOGO_H) / 2 - 40;
  uint32_t idx = 0;
  const uint32_t total = (uint32_t)DF_LOGO_W * DF_LOGO_H;
  for (uint32_t k = 0; k + 1 < DF_LOGO_RLE_LEN && idx < total; k += 2) {
    uint32_t run = df_apple_logo_rle[k];
    uint32_t v = df_apple_logo_rle[k + 1];
    if (v == 0) {
      idx += run;
      continue;
    }
    uint32_t col = 0xff000000U | (v << 16) | (v << 8) | v;
    while (run-- && idx < total) {
      uint32_t lx = idx % DF_LOGO_W;
      uint32_t ly = idx / DF_LOGO_W;
      df_fbva[(y0 + ly) * DF_LCD_W + (x0 + lx)] = col;
      idx++;
    }
  }
  df_draw_boot_bar(12, 0);
}

static void df_clear_fb(void) {
  df_clear_l0();
  if (!df_fbva)
    return;
  for (size_t i = 0; i < (size_t)DF_LCD_W * DF_LCD_H; i++) {
    df_fbva[i] = 0xff000000;
  }
  if (!g_boot_logo_done) {
    df_draw_apple_logo();
  }
  df_flush_fb();
}

class IOMobileFramebuffer : public IOService {
  OSDeclareDefaultStructors(IOMobileFramebuffer);

  IOWorkLoop *fBootWL;
  IOTimerEventSource *fWdtTimer;
  static void wdtTimerAction(OSObject *owner, IOTimerEventSource *sender);

public:
  virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
  virtual IOReturn newUserClient(task_t owningTask, void *securityID,
                                 UInt32 type,
                                 IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

struct DFAsyncSlot {
  bool active;
  uint32_t selector;
  OSAsyncReference64 ref;
};

class DFMobileFramebufferUC : public IOUserClient {
  OSDeclareDefaultStructors(DFMobileFramebufferUC);

  IOWorkLoop *fWL;
  IOTimerEventSource *fVsyncTimer;
  DFAsyncSlot fAsync[4];
  mach_port_t fNotifyPort;
  uint64_t fVsyncCount;
  static void vsyncTimerAction(OSObject *owner, IOTimerEventSource *sender);

public:
  virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
  virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
  virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
                                            io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
  virtual IOReturn externalMethod(uint32_t selector,
                                  IOExternalMethodArguments *args,
                                  IOExternalMethodDispatch *dispatch,
                                  OSObject *target,
                                  void *reference) APPLE_KEXT_OVERRIDE;
  virtual IOReturn
  clientMemoryForType(UInt32 type, IOOptionBits *options,
                      IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
  virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
};

class IOAccelerator : public IOService {
  OSDeclareDefaultStructors(IOAccelerator);

public:
  virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

class IOAcceleratorES : public IOAccelerator {
  OSDeclareDefaultStructors(IOAcceleratorES);

public:
  virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
  virtual OSObject *copyProperty(const char *aKey) const APPLE_KEXT_OVERRIDE;
  virtual IOReturn newUserClient(task_t owningTask, void *securityID,
                                 UInt32 type,
                                 IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

class DFIOAcceleratorUC : public IOUserClient {
  OSDeclareDefaultStructors(DFIOAcceleratorUC);
  task_t fTask;
  IOMemoryMap *fStageMap;
  mach_vm_address_t fStageUva;

public:
  virtual bool initWithTask(task_t owningTask, void *securityID,
                            UInt32 type) APPLE_KEXT_OVERRIDE;
  virtual IOReturn externalMethod(uint32_t selector,
                                  IOExternalMethodArguments *args,
                                  IOExternalMethodDispatch *dispatch,
                                  OSObject *target,
                                  void *reference) APPLE_KEXT_OVERRIDE;
  virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);
OSDefineMetaClassAndStructors(DFMobileFramebufferUC, IOUserClient);
OSDefineMetaClassAndStructors(IOAccelerator, IOService);
OSDefineMetaClassAndStructors(IOAcceleratorES, IOAccelerator);
OSDefineMetaClassAndStructors(DFIOAcceleratorUC, IOUserClient);

bool IOAccelerator::start(IOService *provider) {
  return IOService::start(provider);
}

bool IOAcceleratorES::start(IOService *provider) {
  if (!IOAccelerator::start(provider)) {
    return false;
  }
  setProperty("IOClass", "IOAcceleratorES");
  setProperty("IOMatchCategory", "IOAccelerator");
  setProperty("IOGLBundleName", "AppleMetalGLRenderer");
  setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
  setProperty("IOGLESDefaultDiagnosticMode", (uint64_t)0, 32);
  setProperty("IOGPUVendorId", (uint64_t)0x106b, 32);
  setProperty("IOGPUDeviceId", (uint64_t)0x0001, 32);
  setProperty("IOUserClientClass", "DFIOAcceleratorUC");
  registerService();
  printf("ios: IOAcceleratorES registered\n");
  return true;
}

OSObject *IOAcceleratorES::copyProperty(const char *aKey) const {
  static unsigned acc_prop_cnt = 0;
  if (acc_prop_cnt++ < 40) {
    printf("acc: copyProperty(%s)\n", aKey ? aKey : "null");
  }
  return IOService::copyProperty(aKey);
}

IOReturn IOAcceleratorES::newUserClient(task_t owningTask, void *securityID,
                                        UInt32 type, IOUserClient **handler) {
  DFIOAcceleratorUC *uc = OSTypeAlloc(DFIOAcceleratorUC);
  if (!uc || !uc->initWithTask(owningTask, securityID, type) ||
      !uc->attach(this) || !uc->start(this)) {
    if (uc) {
      uc->detach(this);
      uc->release();
    }
    printf("acc: newUserClient failed\n");
    return kIOReturnNoMemory;
  }
  printf("acc: open type %u by pid %d\n", (unsigned)type, proc_selfpid());
  *handler = uc;
  return kIOReturnSuccess;
}

bool DFIOAcceleratorUC::initWithTask(task_t owningTask, void *securityID,
                                     UInt32 type) {
  if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
    return false;
  }
  fTask = owningTask;
  fStageMap = NULL;
  fStageUva = 0;
  return true;
}

static void df_cache_op_pa(uint64_t pa, uint32_t len, bool inv) {
  if (!pa || !len) return;
  uintptr_t kva = (uintptr_t)ml_static_ptovirt((vm_offset_t)pa);
  if (!kva) return;
  uintptr_t a = kva & ~63UL, e = kva + len;
  if (inv) {
    for (; a < e; a += 64) {
      __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    }
  } else {
    for (; a < e; a += 64) {
      __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
    }
  }
}

struct DFPinnedUserBuf {
  uint64_t user_va;
  uint32_t byte_len;
  uint32_t npages;
  uint64_t gpu_va;
  IOMemoryDescriptor *md;
  bool is_target;
};

static DFPinnedUserBuf g_g2_pins[DF_GPU_G2_MAX_PIN];

static int df_pin_and_map_user(task_t utask, DFPinnedUserBuf *pins,
                               uint32_t *npins, bool *pt_dirty,
                               uint64_t uva, uint32_t len, bool is_tgt,
                               uint64_t *out_va) {
  for (uint32_t p = 0; p < *npins; p++) {
    if (pins[p].user_va == uva && pins[p].byte_len >= len) {
      *out_va = pins[p].gpu_va;
      return 0;
    }
  }
  if (*npins >= DF_GPU_G2_MAX_PIN || !uva || len == 0 ||
      len > (16u * 1024u * 1024u)) {
    return -1;
  }
  uint64_t pg_base = uva & ~0xfffULL;
  uint64_t pg_off  = uva & 0xfffULL;
  uint64_t pg_len  = (pg_off + (uint64_t)len + 0xfffULL) & ~0xfffULL;
  uint32_t npages  = (uint32_t)(pg_len >> 12);
  if (npages == 0 || npages > DF_GPU_G2_MAX_PAGES) {
    return -2;
  }
  IOOptionBits dir = is_tgt ? kIODirectionInOut : kIODirectionOut;
  IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
      (mach_vm_address_t)pg_base, (mach_vm_size_t)pg_len, dir, utask);
  if (!md) {
    return -3;
  }
  if (md->prepare(dir) != kIOReturnSuccess) {
    md->release();
    return -4;
  }
  uint32_t pi = 0;
  IOByteCount off = 0;
  while (off < pg_len && pi < npages) {
    IOByteCount seglen = 0;
    addr64_t pa = md->getPhysicalSegment(off, &seglen);
    if (!pa || seglen == 0) {
      md->complete(dir);
      md->release();
      return -5;
    }
    if (seglen > pg_len - off) seglen = pg_len - off;
    df_cache_op_pa((uint64_t)pa, (uint32_t)seglen, false);
    for (IOByteCount so = 0; so < seglen && pi < npages; so += 0x1000) {
      g_g2_pas[pi++] = ((uint64_t)pa + so) & ~0xfffULL;
    }
    off += seglen;
  }
  uint64_t slot_va = 0;
  uint32_t idx = *npins;
  if (pi != npages || df_mali_map_user_pages(idx, g_g2_pas, npages, &slot_va) != 0) {
    md->complete(dir);
    md->release();
    return -6;
  }
  pins[idx].user_va = uva;
  pins[idx].byte_len = len;
  pins[idx].npages = npages;
  pins[idx].gpu_va = slot_va + pg_off;
  pins[idx].md = md;
  pins[idx].is_target = is_tgt;
  *out_va = pins[idx].gpu_va;
  *npins = idx + 1;
  *pt_dirty = true;
  return 0;
}

IOReturn DFIOAcceleratorUC::externalMethod(uint32_t selector,
                                           IOExternalMethodArguments *a,
                                           IOExternalMethodDispatch *dispatch,
                                           OSObject *target, void *reference) {
  for (uint32_t i = 0; i < a->scalarOutputCount; i++) {
    a->scalarOutput[i] = 0;
  }
  if (a->structureOutput && a->structureOutputSize) {
    bzero(a->structureOutput, a->structureOutputSize);
  }
  if (selector < 0x100U) {
    static unsigned s_acc_logs = 0;
    if (s_acc_logs++ < 30) {
      printf("acc sel %u pid %d\n", selector, proc_selfpid());
    }
    return kIOReturnSuccess;
  }
  if (!g_gpu_lock) {
    g_gpu_lock = IOLockAlloc();
  }
  if (!g_g2_io_lock) {
    g_g2_io_lock = IOLockAlloc();
  }
  if (selector == 0x100U) { /* DF_GPU_GET_INFO */
    uint32_t gid = 0, mhz = 0, armed = 0, irqs = 0, frames = 0, jobs = 0;
    df_mali_get_stats(&gid, &mhz, &armed, &irqs, &frames, &jobs);
    if (a->scalarOutputCount >= 1) a->scalarOutput[0] = gid;
    if (a->scalarOutputCount >= 2) a->scalarOutput[1] = mhz;
    if (a->scalarOutputCount >= 3) a->scalarOutput[2] = armed;
    if (a->scalarOutputCount >= 4) a->scalarOutput[3] = irqs;
    if (a->scalarOutputCount >= 5) a->scalarOutput[4] = frames;
    if (a->scalarOutputCount >= 6) a->scalarOutput[5] = jobs;
    if (a->structureOutput && a->structureOutputSize >= 32) {
      uint32_t *o = (uint32_t *)a->structureOutput;
      o[0] = gid;
      o[1] = mhz;
      o[2] = DF_LCD_W;
      o[3] = DF_LCD_H;
      o[4] = DF_LCD_W * 4;
      o[5] = armed;
      o[6] = irqs;
      o[7] = jobs;
    }
    return kIOReturnSuccess;
  }
  if (selector == 0x101U) { /* DF_GPU_MAP_SURFACE: in[0]=sid -> out[0]=gpu_va, out[1..4]=w,h,bpr,sz */
    uint32_t sid = (a->scalarInputCount >= 1) ? (uint32_t)a->scalarInput[0] : 0U;
    uint64_t gpu_va = 0;
    uint32_t w = DF_LCD_W, h = DF_LCD_H, bpr = DF_LCD_W * 4, sz = DF_LCD_W * DF_LCD_H * 4;
    const void *kva = NULL;
    if (sid != 0) {
      if (sid >= DF_IOS_MAX_SURFACES || !g_ios_lock) {
        return kIOReturnBadArgument;
      }
      IOLockLock(g_ios_lock);
      if (!g_ios_surfaces[sid].in_use || !g_ios_surfaces[sid].kva) {
        IOLockUnlock(g_ios_lock);
        return kIOReturnNotFound;
      }
      kva = g_ios_surfaces[sid].kva;
      w = g_ios_surfaces[sid].width;
      h = g_ios_surfaces[sid].height;
      bpr = g_ios_surfaces[sid].bytes_per_row;
      sz = g_ios_surfaces[sid].alloc_size;
      IOLockUnlock(g_ios_lock);
    }
    IOLockLock(g_gpu_lock);
    int rc = df_mali_map_surface(sid, kva, sz, &gpu_va);
    IOLockUnlock(g_gpu_lock);
    if (rc != 0) {
      return kIOReturnError;
    }
    if (a->scalarOutputCount >= 1) a->scalarOutput[0] = gpu_va;
    if (a->scalarOutputCount >= 2) a->scalarOutput[1] = w;
    if (a->scalarOutputCount >= 3) a->scalarOutput[2] = h;
    if (a->scalarOutputCount >= 4) a->scalarOutput[3] = bpr;
    if (a->scalarOutputCount >= 5) a->scalarOutput[4] = sz;
    return kIOReturnSuccess;
  }
  if (selector == 0x102U) { /* DF_GPU_UNMAP_SURFACE: in[0]=sid */
    uint32_t sid = (a->scalarInputCount >= 1) ? (uint32_t)a->scalarInput[0] : 0U;
    IOLockLock(g_gpu_lock);
    (void)df_mali_unmap_surface(sid);
    IOLockUnlock(g_gpu_lock);
    return kIOReturnSuccess;
  }
  if (selector == 0x103U) { /* DF_GPU_SUBMIT: structureInput = DFGpuSubmitHeader + DFGpuCmd[] */
    if (!a->structureInput || a->structureInputSize < sizeof(DFGpuSubmitHeader)) {
      return kIOReturnBadArgument;
    }
    const DFGpuSubmitHeader *hdr = (const DFGpuSubmitHeader *)a->structureInput;
    if (hdr->magic != DF_GPU_MAGIC || hdr->cmd_count == 0 ||
        hdr->cmd_count > DF_GPU_MAX_CMDS) {
      return kIOReturnBadArgument;
    }
    size_t need = sizeof(DFGpuSubmitHeader) + (size_t)hdr->cmd_count * sizeof(DFGpuCmd);
    if (a->structureInputSize < need) {
      return kIOReturnBadArgument;
    }
    uint32_t sid = hdr->target_sid;
    uint32_t fb_w = DF_LCD_W, fb_h = DF_LCD_H, fb_bpr = DF_LCD_W * 4, fb_sz = DF_LCD_W * DF_LCD_H * 4;
    void *fb_kva = NULL;
    if (sid != 0) {
      if (sid >= DF_IOS_MAX_SURFACES || !g_ios_lock) {
        return kIOReturnBadArgument;
      }
      IOLockLock(g_ios_lock);
      if (!g_ios_surfaces[sid].in_use || !g_ios_surfaces[sid].kva) {
        IOLockUnlock(g_ios_lock);
        return kIOReturnNotFound;
      }
      fb_kva = g_ios_surfaces[sid].kva;
      fb_w = g_ios_surfaces[sid].width;
      fb_h = g_ios_surfaces[sid].height;
      fb_bpr = g_ios_surfaces[sid].bytes_per_row;
      fb_sz = g_ios_surfaces[sid].alloc_size;
      IOLockUnlock(g_ios_lock);
    }
    const DFGpuCmd *cmds = (const DFGpuCmd *)((const uint8_t *)a->structureInput + sizeof(DFGpuSubmitHeader));
    uint64_t target_va = 0;
    uint32_t done = 0;
    int last_rc = 0;
    IOLockLock(g_gpu_lock);
    if (df_mali_map_surface(sid, fb_kva, fb_sz, &target_va) != 0) {
      IOLockUnlock(g_gpu_lock);
      return kIOReturnNotReady;
    }
    for (uint32_t i = 0; i < hdr->cmd_count; i++) {
      if (cmds[i].op == DF_GPU_OP_FILL_RECT) {
        last_rc = df_mali_fill_rect(target_va, fb_w, fb_h, fb_bpr,
            cmds[i].arg0, cmds[i].arg1, cmds[i].arg2, cmds[i].arg3,
            cmds[i].color, fb_kva, fb_sz);
      } else if (cmds[i].op == DF_GPU_OP_RAW_JOB) {
        uint32_t raw = 0;
        last_rc = df_mali_submit_raw(cmds[i].job_va, cmds[i].arg0, &raw);
      } else {
        last_rc = -10;
      }
      if (last_rc != 0) {
        break;
      }
      done++;
    }
    IOLockUnlock(g_gpu_lock);
    if (a->scalarOutputCount >= 1) a->scalarOutput[0] = done;
    if (a->scalarOutputCount >= 2) a->scalarOutput[1] = (uint64_t)(int64_t)last_rc;
    return (last_rc == 0) ? kIOReturnSuccess : kIOReturnError;
  }
  if (selector == 0x105U) { /* DF_GPU_MAP_STAGE: map shared 15 MB GPU staging buffer into caller */
    IOLockLock(g_g2_io_lock);
    if (!g_gpu_stage_md) {
      IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
          kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
          (vm_size_t)DF_GPU_STAGE_TOTAL, page_size);
      if (!md) {
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnNoMemory;
      }
      uint8_t *kva = (uint8_t *)md->getBytesNoCopy();
      if (!kva) {
        md->release();
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnNoMemory;
      }
      bzero(kva, DF_GPU_STAGE_TOTAL);
      g_gpu_stage_md = md;
      g_gpu_stage_kva = kva;
    }
    if (!fStageMap) {
      task_t t = fTask ? fTask : current_task();
      IOMemoryMap *m = g_gpu_stage_md->createMappingInTask(t, 0, kIOMapAnywhere);
      if (!m) {
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnNoMemory;
      }
      fStageMap = m;
      fStageUva = m->getAddress();
    }
    mach_vm_address_t uva = fStageUva;
    IOLockUnlock(g_g2_io_lock);
    if (a->scalarOutputCount >= 1) a->scalarOutput[0] = (uint64_t)uva;
    if (a->scalarOutputCount >= 2) a->scalarOutput[1] = DF_GPU_STAGE_TEX_SZ;
    if (a->scalarOutputCount >= 3) a->scalarOutput[2] = DF_GPU_STAGE_DST_OFF;
    if (a->scalarOutputCount >= 4) a->scalarOutput[3] = DF_GPU_STAGE_DST_SZ;
    return kIOReturnSuccess;
  }
  if (selector == 0x104U) { /* DF_GPU_SUBMIT_QUADS (Stage G2/G4 batched Tiler+Fragment + OOL + user-VA) */
    if (!g_gpu_lock || !g_g2_io_lock) {
      return kIOReturnNotReady;
    }
    IOLockLock(g_g2_io_lock);
    const uint8_t *in_ptr = NULL;
    size_t in_sz = 0;
    if (a->structureInput && a->structureInputSize >= sizeof(DFGpuQuadBatchHeader)) {
      in_ptr = (const uint8_t *)a->structureInput;
      in_sz = a->structureInputSize;
    } else if (a->structureInputDescriptor) {
      IOByteCount dsz = a->structureInputDescriptor->getLength();
      if (dsz < sizeof(DFGpuQuadBatchHeader) || dsz > sizeof(g_g2_inbuf)) {
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnBadArgument;
      }
      if (a->structureInputDescriptor->prepare() != kIOReturnSuccess) {
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnVMError;
      }
      IOByteCount got = a->structureInputDescriptor->readBytes(0, g_g2_inbuf, dsz);
      a->structureInputDescriptor->complete();
      if (got != dsz) {
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnBadArgument;
      }
      in_ptr = g_g2_inbuf;
      in_sz = (size_t)dsz;
    } else {
      IOLockUnlock(g_g2_io_lock);
      return kIOReturnBadArgument;
    }
    const DFGpuQuadBatchHeader *hdr = (const DFGpuQuadBatchHeader *)in_ptr;
    if (hdr->magic != DF_GPU_G2_MAGIC || hdr->quad_count == 0 ||
        hdr->quad_count > DF_GPU_G2_MAX_QUADS) {
      IOLockUnlock(g_g2_io_lock);
      return kIOReturnBadArgument;
    }
    size_t need = sizeof(DFGpuQuadBatchHeader) + (size_t)hdr->quad_count * sizeof(DFGpuQuadIn);
    if (in_sz < need) {
      IOLockUnlock(g_g2_io_lock);
      return kIOReturnBadArgument;
    }
    uint32_t sid = hdr->target_sid;
    uint32_t fb_w = DF_LCD_W, fb_h = DF_LCD_H, fb_bpr = DF_LCD_W * 4, fb_sz = DF_LCD_W * DF_LCD_H * 4;
    void *fb_kva = NULL;
    bool dst_is_user = (sid == DF_GPU_SID_USER_VA);
    bool dst_is_stage = (sid == DF_GPU_SID_STAGE_DST);
    if (dst_is_stage) {
      if (!g_gpu_stage_kva || !fStageUva || hdr->dst_user_va != 0 ||
          hdr->dst_w == 0 || hdr->dst_h == 0 || hdr->dst_w > 4096 || hdr->dst_h > 4096 ||
          hdr->dst_bpr < hdr->dst_w * 4U || (hdr->dst_bpr & 63U) != 0) {
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnBadArgument;
      }
      uint64_t calc = (uint64_t)hdr->dst_bpr * (uint64_t)hdr->dst_h;
      if (calc == 0 || calc > DF_GPU_STAGE_DST_SZ) {
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnBadArgument;
      }
      fb_w = hdr->dst_w;
      fb_h = hdr->dst_h;
      fb_bpr = hdr->dst_bpr;
      fb_sz = (uint32_t)calc;
      fb_kva = g_gpu_stage_kva + DF_GPU_STAGE_DST_OFF;
    } else if (dst_is_user) {
      if (!hdr->dst_user_va || (hdr->dst_user_va & 63ULL) != 0 ||
          hdr->dst_w == 0 || hdr->dst_h == 0 ||
          hdr->dst_w > 8192 || hdr->dst_h > 8192 || hdr->dst_bpr < hdr->dst_w * 4U ||
          (hdr->dst_bpr & 63U) != 0) {
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnBadArgument;
      }
      uint64_t calc = (uint64_t)hdr->dst_bpr * (uint64_t)hdr->dst_h;
      if (calc == 0 || calc > (16u * 1024u * 1024u)) {
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnBadArgument;
      }
      fb_w = hdr->dst_w;
      fb_h = hdr->dst_h;
      fb_bpr = hdr->dst_bpr;
      fb_sz = (uint32_t)calc;
    } else if (sid != 0) {
      if (sid >= DF_IOS_MAX_SURFACES || !g_ios_lock) {
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnBadArgument;
      }
      IOLockLock(g_ios_lock);
      if (!g_ios_surfaces[sid].in_use || !g_ios_surfaces[sid].kva) {
        IOLockUnlock(g_ios_lock);
        IOLockUnlock(g_g2_io_lock);
        return kIOReturnNotFound;
      }
      fb_kva = g_ios_surfaces[sid].kva;
      fb_w = g_ios_surfaces[sid].width;
      fb_h = g_ios_surfaces[sid].height;
      fb_bpr = g_ios_surfaces[sid].bytes_per_row;
      fb_sz = g_ios_surfaces[sid].alloc_size;
      IOLockUnlock(g_ios_lock);
    }

    DFPinnedUserBuf *pins = g_g2_pins;
    uint32_t npins = 0;
    bool pt_dirty = false;
    task_t utask = fTask ? fTask : current_task();

    const DFGpuQuadIn *qin = (const DFGpuQuadIn *)(in_ptr + sizeof(DFGpuQuadBatchHeader));
    /* Fast-path: recognize backboardd IOSurface user VAs (e.g. sid=1 1080x2400 FB) before
     * taking g_gpu_lock so Mali reuses permanent AS0 mappings with zero pin/unpin overhead. */
    uint32_t src_ios_sid[DF_GPU_G2_MAX_QUADS];
    const void *src_ios_kva[DF_GPU_G2_MAX_QUADS];
    uint32_t src_ios_sz[DF_GPU_G2_MAX_QUADS];
    if (g_ios_lock) {
      IOLockLock(g_ios_lock);
      if (dst_is_user) {
        for (uint32_t s = 1; s < DF_IOS_MAX_SURFACES; s++) {
          DFIOSurfaceSlot *sl = &g_ios_surfaces[s];
          if (sl->in_use && sl->kva && sl->owner_task == utask &&
              sl->owner_uva == (mach_vm_address_t)hdr->dst_user_va &&
              sl->alloc_size >= fb_sz) {
            dst_is_user = false;
            sid = s;
            fb_kva = sl->kva;
            fb_sz = sl->alloc_size;
            break;
          }
        }
      }
      for (uint32_t i = 0; i < hdr->quad_count; i++) {
        src_ios_sid[i] = 0;
        src_ios_kva[i] = NULL;
        src_ios_sz[i] = 0;
        if (qin[i].kind != 0U && qin[i].src_sid == DF_GPU_SID_USER_VA && qin[i].src_user_va) {
          uint64_t slen = (uint64_t)qin[i].src_bpr * (uint64_t)qin[i].src_h;
          for (uint32_t s = 1; s < DF_IOS_MAX_SURFACES; s++) {
            DFIOSurfaceSlot *sl = &g_ios_surfaces[s];
            if (sl->in_use && sl->kva && sl->owner_task == utask &&
                sl->owner_uva == (mach_vm_address_t)qin[i].src_user_va &&
                (uint64_t)sl->alloc_size >= slen) {
              src_ios_sid[i] = s;
              src_ios_kva[i] = sl->kva;
              src_ios_sz[i] = sl->alloc_size;
              break;
            }
          }
        }
      }
      IOLockUnlock(g_ios_lock);
    } else {
      bzero(src_ios_sid, sizeof(src_ios_sid));
      bzero(src_ios_kva, sizeof(src_ios_kva));
      bzero(src_ios_sz, sizeof(src_ios_sz));
    }
    uint64_t target_va = 0;
    uint64_t stage_gpu_va = 0;
    uint64_t stage_tex_min = DF_GPU_STAGE_TEX_SZ, stage_tex_max = 0;
    uint32_t tiler_us = 0, frag_us = 0;
    uint64_t cleaned_mask = 0;
    int rc = 0;
    IOLockLock(g_gpu_lock);
    if (dst_is_stage) {
      if (df_mali_map_stage(g_gpu_stage_kva, DF_GPU_STAGE_TOTAL, &stage_gpu_va) != 0) {
        rc = -25;
      } else {
        target_va = stage_gpu_va + DF_GPU_STAGE_DST_OFF;
      }
    } else if (dst_is_user) {
      if (df_pin_and_map_user(utask, pins, &npins, &pt_dirty,
                              hdr->dst_user_va, fb_sz, true, &target_va) != 0) {
        rc = -20;
      }
    } else if (df_mali_map_surface(sid, fb_kva, fb_sz, &target_va) != 0) {
      rc = -21;
    }

    if (rc == 0) {
      for (uint32_t i = 0; i < hdr->quad_count; i++) {
        struct df_mali_quad_desc *qd = &g_g2_quads[i];
        qd->kind = qin[i].kind;
        qd->flags = qin[i].flags;
        qd->src_gpu_va = 0;
        qd->src_w = 0;
        qd->src_h = 0;
        qd->src_bpr = 0;
        qd->src_fmt = qin[i].src_fmt;
        qd->sc_x0 = qin[i].sc_x0;
        qd->sc_y0 = qin[i].sc_y0;
        qd->sc_x1 = qin[i].sc_x1;
        qd->sc_y1 = qin[i].sc_y1;
        memcpy(qd->pos_f32, qin[i].pos_f32, sizeof(qd->pos_f32));
        memcpy(qd->ubo_f32, qin[i].ubo_f32, sizeof(qd->ubo_f32));
        if (qd->kind != 0U) {
          uint32_t ssid = qin[i].src_sid;
          if (ssid == DF_GPU_SID_WALL) {
            qd->src_gpu_va = 0x30000000ULL; /* DF_MALI_WALL_VA */
            qd->src_w = DF_WALL_W;
            qd->src_h = DF_WALL_H;
            qd->src_bpr = DF_WALL_W * 4U;
            qd->src_fmt = 0U;
          } else if (ssid == DF_GPU_SID_STAGE) {
            uint64_t slen = (uint64_t)qin[i].src_bpr * (uint64_t)qin[i].src_h;
            uint64_t soff = qin[i].src_user_va;
            if (g_gpu_stage_kva && fStageUva && qin[i].src_w > 0 && qin[i].src_h > 0 &&
                (qin[i].src_bpr & 63U) == 0 && (soff & 63ULL) == 0 &&
                slen > 0 && soff <= DF_GPU_STAGE_TEX_SZ && slen <= (DF_GPU_STAGE_TEX_SZ - soff) &&
                (stage_gpu_va != 0 ||
                 df_mali_map_stage(g_gpu_stage_kva, DF_GPU_STAGE_TOTAL, &stage_gpu_va) == 0)) {
              qd->src_gpu_va = stage_gpu_va + soff;
              qd->src_w = qin[i].src_w;
              qd->src_h = qin[i].src_h;
              qd->src_bpr = qin[i].src_bpr;
              if (soff < stage_tex_min) stage_tex_min = soff;
              if (soff + slen > stage_tex_max) stage_tex_max = soff + slen;
            } else {
              rc = -26;
              break;
            }
          } else if (ssid == DF_GPU_SID_USER_VA && src_ios_sid[i] != 0U) {
            uint32_t msid = src_ios_sid[i];
            const void *skva = src_ios_kva[i];
            uint32_t ssz = src_ios_sz[i];
            uint64_t sva = 0;
            if (skva && df_mali_map_surface(msid, skva, ssz, &sva) == 0) {
              qd->src_gpu_va = sva;
              qd->src_w = qin[i].src_w;
              qd->src_h = qin[i].src_h;
              qd->src_bpr = qin[i].src_bpr;
              if (!(cleaned_mask & (1ULL << msid))) {
                cleaned_mask |= (1ULL << msid);
                uint64_t clen = (uint64_t)qin[i].src_bpr * (uint64_t)qin[i].src_h;
                if (clen > ssz) clen = ssz;
                for (uintptr_t ca = (uintptr_t)skva & ~63UL; ca < (uintptr_t)skva + clen; ca += 64) {
                  __asm__ volatile("dc cvac, %0" ::"r"(ca) : "memory");
                }
                __asm__ volatile("dsb sy" ::: "memory");
              }
            } else {
              rc = -24;
              break;
            }
          } else if (ssid == DF_GPU_SID_USER_VA) {
            uint64_t slen = (uint64_t)qin[i].src_bpr * (uint64_t)qin[i].src_h;
            uint64_t sva = 0;
            if (qin[i].src_user_va && (qin[i].src_user_va & 63ULL) == 0 &&
                qin[i].src_w > 0 && qin[i].src_h > 0 &&
                (qin[i].src_bpr & 63U) == 0 && slen > 0 && slen <= (16u * 1024u * 1024u) &&
                df_pin_and_map_user(utask, pins, &npins, &pt_dirty,
                                    qin[i].src_user_va, (uint32_t)slen, false, &sva) == 0) {
              qd->src_gpu_va = sva;
              qd->src_w = qin[i].src_w;
              qd->src_h = qin[i].src_h;
              qd->src_bpr = qin[i].src_bpr;
            } else {
              rc = -22;
              break;
            }
          } else if (ssid >= 1U && ssid < DF_IOS_MAX_SURFACES && g_ios_lock) {
            const void *skva = NULL;
            uint32_t sw = 0, sh = 0, sbpr = 0, ssz = 0;
            IOLockLock(g_ios_lock);
            if (g_ios_surfaces[ssid].in_use && g_ios_surfaces[ssid].kva) {
              skva = g_ios_surfaces[ssid].kva;
              sw = g_ios_surfaces[ssid].width;
              sh = g_ios_surfaces[ssid].height;
              sbpr = g_ios_surfaces[ssid].bytes_per_row;
              ssz = g_ios_surfaces[ssid].alloc_size;
            }
            IOLockUnlock(g_ios_lock);
            uint64_t sva = 0;
            if (skva && df_mali_map_surface(ssid, skva, ssz, &sva) == 0) {
              qd->src_gpu_va = sva;
              qd->src_w = sw;
              qd->src_h = sh;
              qd->src_bpr = sbpr;
              if (!(cleaned_mask & (1ULL << ssid))) {
                cleaned_mask |= (1ULL << ssid);
                for (uintptr_t ca = (uintptr_t)skva & ~63UL; ca < (uintptr_t)skva + ssz; ca += 64) {
                  __asm__ volatile("dc cvac, %0" ::"r"(ca) : "memory");
                }
                __asm__ volatile("dsb sy" ::: "memory");
              }
            }
          }
        }
      }
    }

    if (rc == 0) {
      if (pt_dirty) {
        __asm__ volatile("dsb sy" ::: "memory");
        if (df_mali_flush_pt() != 0) {
          rc = -23;
        }
      }
      if (rc == 0 && stage_tex_max > stage_tex_min) {
        uintptr_t sa = ((uintptr_t)g_gpu_stage_kva + (uintptr_t)stage_tex_min) & ~63UL;
        uintptr_t se = (uintptr_t)g_gpu_stage_kva + (uintptr_t)stage_tex_max;
        for (; sa < se; sa += 64) {
          __asm__ volatile("dc cvac, %0" ::"r"(sa) : "memory");
        }
        __asm__ volatile("dsb sy" ::: "memory");
      }
      if (rc == 0) {
        rc = df_mali_submit_quads(target_va, fb_w, fb_h, fb_bpr,
            hdr->flags, hdr->clear_argb,
            hdr->dirty_x0, hdr->dirty_y0, hdr->dirty_x1, hdr->dirty_y1,
            g_g2_quads, hdr->quad_count, fb_kva, fb_sz, &tiler_us, &frag_us);
      }
    }

    /* Invalidate CPU cache on user-VA target dirty rows after GPU writeback, then unpin all */
    if (npins > 0) {
      if (dst_is_user && rc == 0 && pins[0].is_target && pins[0].md) {
        uint32_t dy0 = hdr->dirty_y0 < fb_h ? (hdr->dirty_y0 & ~15U) : 0;
        uint32_t dy1 = (hdr->dirty_y1 < fb_h && hdr->dirty_y1 >= dy0) ? (hdr->dirty_y1 | 15U) : (fb_h - 1U);
        if (dy1 >= fb_h) dy1 = fb_h - 1U;
        uint64_t pg_off = pins[0].user_va & 0xfffULL;
        IOByteCount rstart = pg_off + (IOByteCount)dy0 * fb_bpr;
        IOByteCount rlen = (IOByteCount)(dy1 - dy0 + 1U) * fb_bpr;
        IOByteCount roff = 0;
        while (roff < rlen) {
          IOByteCount seglen = 0;
          addr64_t pa = pins[0].md->getPhysicalSegment(rstart + roff, &seglen);
          if (!pa || seglen == 0) break;
          if (seglen > rlen - roff) seglen = rlen - roff;
          df_cache_op_pa((uint64_t)pa, (uint32_t)seglen, true);
          roff += seglen;
        }
        __asm__ volatile("dsb sy" ::: "memory");
      }
      for (uint32_t p = 0; p < npins; p++) {
        df_mali_unmap_user_pages(p, pins[p].npages);
        if (pins[p].md) {
          pins[p].md->complete(pins[p].is_target ? kIODirectionInOut : kIODirectionOut);
          pins[p].md->release();
        }
      }
      (void)df_mali_flush_pt();
    }
    IOLockUnlock(g_gpu_lock);
    if (rc != 0 && rc != -11) {
      static unsigned s_g2_rc_logs = 0;
      if (s_g2_rc_logs++ < 16) {
        printf("acc: G2 0x104 fail rc=%d n=%u sid=0x%x dst=%ux%u bpr=%u\n",
               rc, hdr->quad_count, sid, fb_w, fb_h, fb_bpr);
      }
    }
    if (a->scalarOutputCount >= 1) a->scalarOutput[0] = (rc == 0) ? hdr->quad_count : 0;
    if (a->scalarOutputCount >= 2) a->scalarOutput[1] = tiler_us;
    if (a->scalarOutputCount >= 3) a->scalarOutput[2] = frag_us;
    if (a->scalarOutputCount >= 4) a->scalarOutput[3] = (uint64_t)(int64_t)rc;
    IOLockUnlock(g_g2_io_lock);
    return (rc == 0) ? kIOReturnSuccess : kIOReturnError;
  }
  return kIOReturnUnsupported;
}

IOReturn DFIOAcceleratorUC::clientClose(void) {
  if (g_g2_io_lock) IOLockLock(g_g2_io_lock);
  if (fStageMap) {
    fStageMap->release();
    fStageMap = NULL;
  }
  fStageUva = 0;
  if (g_g2_io_lock) IOLockUnlock(g_g2_io_lock);
  terminate();
  return kIOReturnSuccess;
}

static unsigned df_mfb_logs;

void IOMobileFramebuffer::wdtTimerAction(OSObject *owner,
                                         IOTimerEventSource *sender) {
  if (df_wdt) {
    df_wdt[0x08 / 4] = 0x1971; /* WDT_RST reload */
  }
  if (df_gui_active && !g_boot_logo_done && df_fbva) {
    g_boot_bar_ticks++;
    uint32_t fill = 12 + (g_boot_bar_ticks * (DF_BAR_W - 28)) / 360;
    if (fill > DF_BAR_W - 16)
      fill = DF_BAR_W - 16;
    uint32_t pulse = (g_boot_bar_ticks * 14) % (DF_BAR_W - 36);
    df_draw_boot_bar(fill, pulse);
  }
  if (sender) {
    sender->setTimeoutMS(500);
  }
}

bool IOMobileFramebuffer::start(IOService *provider) {
  if (!IOService::start(provider)) {
    return false;
  }
  fBootWL = IOWorkLoop::workLoop();
  fWdtTimer = NULL;
  if (fBootWL) {
    fWdtTimer = IOTimerEventSource::timerEventSource(
        this, &IOMobileFramebuffer::wdtTimerAction);
    if (fWdtTimer) {
      fBootWL->addEventSource(fWdtTimer);
      fWdtTimer->setTimeoutMS(500);
    }
  }
  setProperty("DisplayWidth", DF_MFB_W, 32);
  setProperty("DisplayHeight", DF_MFB_H, 32);
  setProperty("IOMFBBrightnessLevel", 0x10000, 32);
  setProperty("external", false);
  setProperty("IOUserClientClass", "DFMobileFramebufferUC");
  setName("disp0");
  setProperty("primary-display", kOSBooleanTrue);
  setProperty("display-id", (uint64_t)0, 32);
  setProperty("backlight-control", kOSBooleanTrue);
  setProperty("NormalModeEnable", kOSBooleanTrue);
  setProperty("dfr-supported", kOSBooleanFalse);
  setProperty("IOMFBSupportsPBuffer", kOSBooleanTrue);
  setProperty("is-main-display", kOSBooleanTrue);
  setProperty("display-type", "LCD");
  if (!g_sw_fb_md) {
    g_sw_fb_md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
        (vm_size_t)DF_MFB_STRIDE_PX * DF_MFB_H * 4, page_size);
    if (g_sw_fb_md) {
      g_sw_fb_kva = (uint32_t *)g_sw_fb_md->getBytesNoCopy();
      if (g_sw_fb_kva) {
        bzero(g_sw_fb_kva, (size_t)DF_MFB_STRIDE_PX * DF_MFB_H * 4);
      }
      printf("mfb: pre-allocated SW RAM fb kva=%p\n", (void *)g_sw_fb_kva);
    }
  }
  registerService();
  printf("mfb: IOMobileFramebuffer %dx%d at 0x%llx registered\n", DF_MFB_W,
         DF_MFB_H, DF_MFB_PHYS);
  return true;
}

IOReturn IOMobileFramebuffer::newUserClient(task_t owningTask, void *securityID,
                                            UInt32 type,
                                            IOUserClient **handler) {
  DFMobileFramebufferUC *uc = OSTypeAlloc(DFMobileFramebufferUC);
  if (!uc || !uc->initWithTask(owningTask, securityID, type) ||
      !uc->attach(this) || !uc->start(this)) {
    if (uc) {
      uc->detach(this);
      uc->release();
    }
    printf("mfb: newUserClient type %u failed\n", (unsigned)type);
    return kIOReturnNoMemory;
  }
  printf("mfb: open type %u by pid %d\n", (unsigned)type, proc_selfpid());
  if (!df_gui_active) {
    df_gui_active = 1;
    df_clear_fb();
  }
  *handler = uc;
  return kIOReturnSuccess;
}

bool DFMobileFramebufferUC::start(IOService *provider) {
  if (!IOUserClient::start(provider)) {
    return false;
  }
  fWL = NULL;
  fVsyncTimer = NULL;
  fNotifyPort = MACH_PORT_NULL;
  fVsyncCount = 0;
  bzero(fAsync, sizeof(fAsync));
  fWL = IOWorkLoop::workLoop();
  if (fWL) {
    fVsyncTimer = IOTimerEventSource::timerEventSource(
        this, &DFMobileFramebufferUC::vsyncTimerAction);
    if (fVsyncTimer) {
      fWL->addEventSource(fVsyncTimer);
      fVsyncTimer->setTimeoutMS(50);
    }
  }
  return true;
}

void DFMobileFramebufferUC::stop(IOService *provider) {
  fNotifyPort = MACH_PORT_NULL;
  if (fVsyncTimer) {
    fVsyncTimer->cancelTimeout();
    if (fWL) {
      fWL->removeEventSource(fVsyncTimer);
    }
    fVsyncTimer->release();
    fVsyncTimer = NULL;
  }
  if (fWL) {
    fWL->release();
    fWL = NULL;
  }
  IOUserClient::stop(provider);
}

void DFMobileFramebufferUC::vsyncTimerAction(OSObject *owner,
                                             IOTimerEventSource *sender) {
  DFMobileFramebufferUC *uc = OSDynamicCast(DFMobileFramebufferUC, owner);
  if (!uc) {
    return;
  }
  if (df_wdt) {
    df_wdt[0x08 / 4] = 0x1971; /* WDT_RST reload */
  }
  uc->fVsyncCount++;
  uint64_t now = 0;
  clock_get_uptime(&now);
  for (int i = 0; i < 4; i++) {
    if (uc->fAsync[i].active) {
      io_user_reference_t args[2] = { (io_user_reference_t)now,
                                      (io_user_reference_t)uc->fVsyncCount };
      IOReturn r = sendAsyncResult64(uc->fAsync[i].ref, kIOReturnSuccess, args, 2);
      if (uc->fVsyncCount <= 3) {
        printf("mfb: vsync #%llu sel=%u sendAsync -> 0x%x\n",
               (unsigned long long)uc->fVsyncCount, uc->fAsync[i].selector, r);
      }
    }
  }
  if (uc->fNotifyPort != MACH_PORT_NULL) {
    static uint32_t s_notify_cnt = 0;
    mach_msg_header_t msg;
    bzero(&msg, sizeof(msg));
    msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    msg.msgh_size = sizeof(msg);
    msg.msgh_remote_port = uc->fNotifyPort;
    msg.msgh_local_port = MACH_PORT_NULL;
    msg.msgh_voucher_port = 0;
    msg.msgh_id = 0;
    mach_msg_return_t mr = mach_msg_send_from_kernel_proper(&msg, sizeof(msg));
    if (++s_notify_cnt <= 3) {
      printf("mfb: notify type=3 #%u -> 0x%x\n", s_notify_cnt, (unsigned)mr);
    }
  }
  if (sender) {
    sender->setTimeoutMS(g_boot_logo_done ? 16 : 50);
  }
}

IOReturn DFMobileFramebufferUC::registerNotificationPort(
    mach_port_t port, UInt32 type, io_user_reference_t refCon) {
  printf("mfb: registerNotificationPort type=%u port=%p refCon=0x%llx pid=%d\n",
         (unsigned)type, (void *)port, (unsigned long long)refCon, proc_selfpid());
  if (type == 3 && port != MACH_PORT_NULL) {
    fNotifyPort = port;
  }
  return kIOReturnSuccess;
}

IOReturn DFMobileFramebufferUC::externalMethod(
    uint32_t selector, IOExternalMethodArguments *a,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) {
  if (df_mfb_logs++ < 60) {
    printf("mfb sel %u pid %d in %u/%u out %u/%u async=%d\n", selector,
           proc_selfpid(), a->scalarInputCount, a->structureInputSize,
           a->scalarOutputCount, a->structureOutputSize,
           a->asyncWakePort != MACH_PORT_NULL ? 1 : 0);
  }
  if (a->asyncWakePort != MACH_PORT_NULL && a->asyncReference) {
    printf("mfb: ASYNC sel %u pid %d refCnt=%u\n", selector, proc_selfpid(),
           a->asyncReferenceCount);
    int slot = -1;
    for (int i = 0; i < 4; i++) {
      if (fAsync[i].active && fAsync[i].selector == selector) {
        slot = i;
        break;
      }
      if (!fAsync[i].active && slot < 0) {
        slot = i;
      }
    }
    if (slot >= 0) {
      fAsync[slot].active = true;
      fAsync[slot].selector = selector;
      for (uint32_t i = 0; i < kOSAsyncRef64Count; i++) {
        fAsync[slot].ref[i] =
            (i < a->asyncReferenceCount) ? a->asyncReference[i] : 0;
      }
      fAsync[slot].ref[0] = (io_user_reference_t)(uintptr_t)a->asyncWakePort;
    }
  }
  for (uint32_t i = 0; i < a->scalarOutputCount; i++) {
    a->scalarOutput[i] = 0;
  }
  if (a->structureOutput && a->structureOutputSize) {
    bzero(a->structureOutput, a->structureOutputSize);
  }
  if (selector == 3 && a->scalarOutputCount >= 1) {
    /* GetLayerDefaultSurface: return surface_id = 1 */
    a->scalarOutput[0] = 1;
    printf("mfb: GetLayerDefaultSurface -> id 1\n");
    return kIOReturnSuccess;
  }
  if (selector == 4 && a->scalarOutputCount >= 1) {
    /* SwapBegin: return incremental swap token */
    static uint32_t s_swap_token = 1;
    a->scalarOutput[0] = ++s_swap_token;
  }
  if (selector == 8 && a->scalarOutputCount >= 2) { /* display size */
    a->scalarOutput[0] = DF_MFB_W;
    a->scalarOutput[1] = DF_MFB_H;
  }
  if (selector == 12 && a->scalarOutputCount >= 1) { /* power change */
    a->scalarOutput[0] = 1;
  }
  if (selector == 15 && a->scalarOutputCount >= 1) {
    a->scalarOutput[0] = 1;
  }
  if (selector == 18 && a->scalarOutputCount >= 1) { /* isMainDisplay */
    a->scalarOutput[0] = 1;
    printf("mfb: IsMainDisplay -> 1\n");
  }
  if (selector == 20 && a->scalarOutputCount >= 2) { /* canvas size */
    a->scalarOutput[0] = DF_MFB_W;
    a->scalarOutput[1] = DF_MFB_H;
  }
  if (selector == 28 && a->scalarOutputCount >= 1) { /* active flag */
    a->scalarOutput[0] = 1;
  }
  if (selector == 29 && a->structureOutput && a->structureOutputSize >= 8) {
    uint32_t *timing = (uint32_t *)a->structureOutput;
    timing[0] = 60; /* 60 Hz */
    timing[1] = 0;
  }
  if (selector == 57 && a->scalarOutputCount >= 1) { /* power state */
    a->scalarOutput[0] = 1;
  }
  if (selector == 22 || selector == 33) {
    if (a->scalarOutputCount >= 1) {
      a->scalarOutput[0] = 0;
    }
  }
  if (selector == 74) {
    /* Display Mode Information */
    if (a->scalarOutputCount >= 1) {
      a->scalarOutput[0] = 1;
    }
    if (a->structureOutput && a->structureOutputSize >= 24) {
      uint32_t *m = (uint32_t *)a->structureOutput;
      m[0] = DF_MFB_W;       /* 1080 */
      m[1] = DF_MFB_H;       /* 2400 */
      m[2] = 60;             /* 60 Hz */
      m[3] = DF_MFB_STRIDE_PX * 4;   /* 4352 bytes per row (64B aligned for the Mali) */
      m[4] = 32;             /* 32 bpp */
      m[5] = 0x42475241;     /* 'BGRA' */
    }
    printf("mfb: sel 74 (display mode) -> %dx%d@60\n", DF_MFB_W, DF_MFB_H);
  }
  if (selector == 79) {
    if (a->scalarOutputCount >= 1) {
      a->scalarOutput[0] = 1;
    }
    if (a->structureOutput && a->structureOutputSize >= 16) {
      uint32_t *m = (uint32_t *)a->structureOutput;
      m[0] = DF_MFB_W;
      m[1] = DF_MFB_H;
      m[2] = 60;
      m[3] = 0;
    }
    printf("mfb: sel 79 -> ok\n");
  }
  if (selector == 5) {
    /* SwapEnd */
    static uint32_t s_swap_cnt = 0;
    if (!df_fbva) {
      df_fbva = (volatile uint32_t *)ml_io_map_unmappable(
          DF_MFB_PHYS, (vm_size_t)DF_LCD_W * DF_LCD_H * 4);
    }
    s_swap_cnt++;
    uint32_t s0 = 0;
    if (a->structureInput && a->structureInputSize >= 0x60) {
      s0 = *(uint32_t *)((uint8_t *)a->structureInput + 0x54);
    }
    const uint32_t *present_kva = g_sw_fb_kva;
    if (s0 >= 1 && s0 < DF_IOS_MAX_SURFACES && g_ios_surfaces[s0].in_use &&
        g_ios_surfaces[s0].kva &&
        g_ios_surfaces[s0].width == DF_MFB_W &&
        g_ios_surfaces[s0].height == DF_MFB_H &&
        g_ios_surfaces[s0].bytes_per_row == DF_MFB_STRIDE_PX * 4) {
      present_kva = g_ios_surfaces[s0].kva;
    }
    uint32_t nonblack = 0;
    int gpu_done = 0;
    uint32_t nonzero = 0;
    if (present_kva && df_fbva) {
      size_t n = (size_t)DF_MFB_W * DF_MFB_H;
      if (!g_boot_logo_done || s_swap_cnt <= 10) {
        for (size_t i = 0; i < n; i++) {
          uint32_t px = present_kva[i];
          if (px != 0) {
            nonzero++;
            if ((px & 0x00ffffffU) != 0) {
              nonblack++;
            }
          }
        }
        if (nonblack > 2000) {
          g_boot_logo_done = 1;
          if (!df_mali_auto_arm) {
            df_mali_auto_arm = 1; /* auto-probe & arm Mali-G52 GPU compositor */
          }
        }
      }
      int mali_rc = -1;
      if (g_boot_logo_done) {
        if (g_gpu_lock) IOLockLock(g_gpu_lock);
        mali_rc = df_mali_compose(present_kva);
        if (g_gpu_lock) IOLockUnlock(g_gpu_lock);
      }
      if (g_boot_logo_done && mali_rc == 0) {
        gpu_done = 1;   /* Mali-G52 composited native 1080x2400 (stride 4352 B) straight into LCD */
      } else if (g_boot_logo_done) {
        /* CPU fallback before Mali auto-arms: native 1:1 1080x2400 + true premultiplied alpha */
        volatile uint32_t *dst = df_fbva;
        for (uint32_t y = 0; y < DF_LCD_H; y++) {
          const uint32_t *srow = present_kva + (size_t)y * DF_MFB_STRIDE_PX;
          const uint32_t *wrow = &df_wall_px[(y >> 1) * DF_WALL_W];
          for (uint32_t x = 0; x < DF_LCD_W; x++) {
            uint32_t px = srow[x];
            uint32_t a_ch = (px >> 24) & 0xffu;
            if (a_ch < 255u) {
              uint32_t w = wrow[x >> 1], k = 255u - a_ch;
              uint32_t r = ((px >> 16) & 0xffu) + ((((w >> 16) & 0xffu) * k) >> 8);
              uint32_t g = ((px >> 8) & 0xffu) + ((((w >> 8) & 0xffu) * k) >> 8);
              uint32_t b = (px & 0xffu) + (((w & 0xffu) * k) >> 8);
              if (r > 255u) r = 255u;
              if (g > 255u) g = 255u;
              if (b > 255u) b = 255u;
              px = (r << 16) | (g << 8) | b;
            }
            *dst++ = px | 0xff000000U;
          }
        }
      }
    }
    if (a->structureInput && a->structureInputSize >= 0x60) {
      static uint32_t s_last_nb = 0;
      static uint32_t s_nb_logs = 0;
      int diff = (int)nonblack - (int)s_last_nb;
      if (diff < 0) diff = -diff;
      if (s_swap_cnt <= 10 || (diff > 5000 && s_nb_logs++ < 30)) {
        s_last_nb = nonblack;
        printf("mfb: SwapEnd #%u sid=%u nz=%u nb=%u [0]=0x%x [mid]=0x%x\n",
               s_swap_cnt, s0, nonzero, nonblack,
               present_kva ? present_kva[0] : 0,
               present_kva ? present_kva[(DF_MFB_W * DF_MFB_H) / 2] : 0);
      }
    }
    if (g_boot_logo_done && !gpu_done) {
      df_flush_fb();
    }
  }
  return kIOReturnSuccess;
}

IOReturn
DFMobileFramebufferUC::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                           IOMemoryDescriptor **memory) {
  printf("mfb: clientMemoryForType %u\n", (unsigned)type);
  *memory = IOMemoryDescriptor::withPhysicalAddress(
      DF_MFB_PHYS, (IOByteCount)DF_LCD_W * DF_LCD_H * 4, kIODirectionInOut);
  return *memory ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn DFMobileFramebufferUC::clientClose(void) {
  terminate();
  return kIOReturnSuccess;
}

/* Multi-surface IOCoreSurfaceRoot (IOSurface.framework's kernel service on iOS).
 * Slot 1 is the primary 1080x2400 display framebuffer (g_sw_fb_md).
 * Slots 2..63 allocate independent cacheable RAM buffers for offscreen groups,
 * backdrops, double-buffering, and App Switcher cards so backboardd never aliases
 * an offscreen render target onto the live display framebuffer. */
class IOCoreSurfaceRoot : public IOService {
  OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
  virtual IOReturn newUserClient(task_t owningTask, void *securityID,
                                 UInt32 type,
                                 IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

class DFCoreSurfaceUC : public IOUserClient {
  OSDeclareDefaultStructors(DFCoreSurfaceUC);
  task_t fTask;

  IOMemoryMap *fCommMap;
  mach_vm_address_t fUserAddr;
  IOMemoryMap *fMaps[DF_IOS_MAX_SURFACES];
  mach_vm_address_t fMapAddr[DF_IOS_MAX_SURFACES];
  uint32_t fMapRef[DF_IOS_MAX_SURFACES];
  IOExternalTrap fTraps[6];

  IOReturn ensureCommMapped(void);
  IOReturn mapSlotLocked(uint32_t sid, mach_vm_address_t *out_va);
  void releaseSlotLocked(uint32_t sid);

public:
  virtual bool initWithTask(task_t owningTask, void *securityID,
                            UInt32 type) APPLE_KEXT_OVERRIDE;
  virtual IOReturn externalMethod(uint32_t selector,
                                  IOExternalMethodArguments *args,
                                  IOExternalMethodDispatch *dispatch,
                                  OSObject *target,
                                  void *reference) APPLE_KEXT_OVERRIDE;
  virtual IOExternalTrap *
  getTargetAndTrapForIndex(IOService **targetP,
                           UInt32 index) APPLE_KEXT_OVERRIDE;
  IOReturn trapReleaseNoop(void *p1, void *p2, void *p3, void *p4, void *p5,
                           void *p6);
  IOReturn trapReleaseSurface(void *p1, void *p2, void *p3, void *p4, void *p5,
                              void *p6);
  virtual IOReturn
  clientMemoryForType(UInt32 type, IOOptionBits *options,
                      IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
  virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);
OSDefineMetaClassAndStructors(DFCoreSurfaceUC, IOUserClient);

static unsigned df_ios_logs;
static uint8_t s_iosurface_comm[16384] __attribute__((aligned(16384)));

static bool df_ios_key_eq(const uint8_t *s, uint32_t slen, const char *lit) {
  while (slen > 0 && s[slen - 1] == 0) {
    slen--;
  }
  size_t llen = strlen(lit);
  return slen == llen && memcmp(s, lit, llen) == 0;
}

static void df_ios_parse_props(const uint8_t *buf, size_t len, uint32_t *out_w,
                               uint32_t *out_h, uint32_t *out_bpr,
                               uint32_t *out_bpe, uint32_t *out_fmt,
                               uint32_t *out_alloc) {
  if (!buf || len < 8) {
    return;
  }
  uint32_t magic = 0;
  memcpy(&magic, buf, 4);
  if (magic != 0x000000d3U) {
    return;
  }
  size_t pos = 4;
  while (pos + 4 <= len) {
    uint32_t hdr = 0;
    memcpy(&hdr, buf + pos, 4);
    pos += 4;
    uint32_t type = hdr & 0x7f000000U;
    uint32_t slen = hdr & 0x00ffffffU;
    if (type == 0x04000000U) { /* kOSSerializeNumber */
      if (pos + 8 > len) {
        break;
      }
      pos += 8;
    } else if (type == 0x08000000U || type == 0x09000000U) { /* Symbol/String */
      size_t padded = ((size_t)slen + 3U) & ~3UL;
      if (padded > len - pos) {
        break;
      }
      const uint8_t *kptr = buf + pos;
      pos += padded;
      if (pos + 12 <= len) {
        uint32_t vhdr = 0;
        memcpy(&vhdr, buf + pos, 4);
        if ((vhdr & 0x7f000000U) == 0x04000000U) {
          uint64_t val = 0;
          memcpy(&val, buf + pos + 4, 8);
          pos += 12;
          if (df_ios_key_eq(kptr, slen, "IOSurfaceWidth")) {
            *out_w = (uint32_t)val;
          } else if (df_ios_key_eq(kptr, slen, "IOSurfaceHeight")) {
            *out_h = (uint32_t)val;
          } else if (df_ios_key_eq(kptr, slen, "IOSurfaceBytesPerRow")) {
            *out_bpr = (uint32_t)val;
          } else if (df_ios_key_eq(kptr, slen, "IOSurfaceBytesPerElement")) {
            *out_bpe = (uint32_t)val;
          } else if (df_ios_key_eq(kptr, slen, "IOSurfacePixelFormat")) {
            *out_fmt = (uint32_t)val;
          } else if (df_ios_key_eq(kptr, slen, "IOSurfaceAllocSize")) {
            *out_alloc = (uint32_t)val;
          }
        }
      }
    } else if (type == 0x0a000000U) { /* kOSSerializeData */
      size_t padded = ((size_t)slen + 3U) & ~3UL;
      if (padded > len - pos) {
        break;
      }
      pos += padded;
    }
  }
}

static bool df_ios_ensure_slot1_locked(void) {
  if (g_ios_surfaces[1].in_use && g_ios_surfaces[1].md) {
    return true;
  }
  uint32_t sz = (uint32_t)DF_MFB_STRIDE_PX * DF_MFB_H * 4;
  if (!g_sw_fb_md) {
    g_sw_fb_md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
        (vm_size_t)sz, page_size);
    if (!g_sw_fb_md) {
      return false;
    }
    g_sw_fb_kva = (uint32_t *)g_sw_fb_md->getBytesNoCopy();
    if (g_sw_fb_kva) {
      bzero(g_sw_fb_kva, sz);
    }
    printf("ios: allocated SW RAM fb kva=%p\n", (void *)g_sw_fb_kva);
  }
  DFIOSurfaceSlot *s = &g_ios_surfaces[1];
  s->in_use = true;
  s->width = DF_MFB_W;
  s->height = DF_MFB_H;
  s->bytes_per_row = DF_MFB_STRIDE_PX * 4;
  s->bytes_per_elem = 4;
  s->pixel_format = 0x42475241; /* 'BGRA' */
  s->alloc_size = sz;
  s->seed = 1;
  s->refcnt = 1;
  s->md = g_sw_fb_md;
  s->kva = g_sw_fb_kva;
  *(uint32_t *)(s_iosurface_comm + 256 + 0x0c) = 1;
  *(uint32_t *)(s_iosurface_comm + 256 + 0x10) = 1;
  return true;
}

static void df_ios_fill_out(uint8_t *out, uint32_t sid,
                            const DFIOSurfaceSlot *s,
                            mach_vm_address_t user_fb_addr,
                            mach_vm_address_t user_comm_base) {
  /* IOSurfaceClient copies out+0x00.. to client+0x68..:
   *   out+0x00 -> client+0x68: BaseAddress
   *   out+0x08 -> client+0x70: mapped comm page (seed @ +0x0c / +0x10)
   *   out+0x18 -> client+0x80: surface_id
   *   out+0x1c -> client+0x84: alloc_size
   *   out+0x20 -> client+0x88: width
   *   out+0x24 -> client+0x8c: height
   *   out+0x28 -> client+0x90: bytes_per_row
   *   out+0x2c -> client+0x94: offset (0)
   *   out+0x30 -> client+0x98: pixel_format
   *   out+0x38 -> client+0xa0: plane_count (0 = single-plane)
   *   out+0x40 -> client+0xa8: bytes_per_element (uint16)
   *   out+0x42 -> client+0xaa: element_width (uint8)
   *   out+0x43 -> client+0xab: element_height (uint8) */
  *(uint64_t *)(out + 0x00) = (uint64_t)user_fb_addr;
  *(uint64_t *)(out + 0x08) = (uint64_t)(user_comm_base + (uint64_t)sid * 256U);
  *(uint64_t *)(out + 0x10) = 0;
  *(uint32_t *)(out + 0x18) = sid;
  *(uint32_t *)(out + 0x1c) = s->alloc_size;
  *(uint32_t *)(out + 0x20) = s->width;
  *(uint32_t *)(out + 0x24) = s->height;
  *(uint32_t *)(out + 0x28) = s->bytes_per_row;
  *(uint32_t *)(out + 0x2c) = 0;
  *(uint32_t *)(out + 0x30) = s->pixel_format;
  *(uint32_t *)(out + 0x34) = 0;
  *(uint32_t *)(out + 0x38) = 0;
  *(uint16_t *)(out + 0x40) = (uint16_t)s->bytes_per_elem;
  *(uint8_t *)(out + 0x42) = 1;
  *(uint8_t *)(out + 0x43) = 1;
  *(uint32_t *)(out + 0xdc) = 0;
  *(uint32_t *)(out + 0x124) = 0;
}

bool DFCoreSurfaceUC::initWithTask(task_t owningTask, void *securityID,
                                   UInt32 type) {
  if (!IOUserClient::initWithTask(owningTask, securityID, type))
    return false;
  fTask = owningTask;
  fCommMap = NULL;
  fUserAddr = 0;
  bzero(fMaps, sizeof(fMaps));
  bzero(fMapAddr, sizeof(fMapAddr));
  bzero(fMapRef, sizeof(fMapRef));
  bzero(fTraps, sizeof(fTraps));
  fTraps[4].object = this;
  fTraps[4].func = static_cast<IOTrap>(&DFCoreSurfaceUC::trapReleaseNoop);
  fTraps[5].object = this;
  fTraps[5].func = static_cast<IOTrap>(&DFCoreSurfaceUC::trapReleaseSurface);
  return true;
}

IOReturn DFCoreSurfaceUC::ensureCommMapped(void) {
  if (fUserAddr) {
    return kIOReturnSuccess;
  }
  task_t t = fTask ? fTask : current_task();
  IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
      (mach_vm_address_t)s_iosurface_comm, sizeof(s_iosurface_comm),
      kIODirectionInOut, kernel_task);
  if (md) {
    fCommMap = md->createMappingInTask(t, 0, kIOMapAnywhere);
    if (fCommMap) {
      fUserAddr = fCommMap->getAddress();
    }
    md->release();
  }
  if (!fUserAddr) {
    vm_map_t map = t ? get_task_map(t) : NULL;
    if (map) {
      mach_vm_allocate(map, &fUserAddr, sizeof(s_iosurface_comm), 1);
    }
  }
  return fUserAddr ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn DFCoreSurfaceUC::mapSlotLocked(uint32_t sid,
                                        mach_vm_address_t *out_va) {
  if (sid == 0 || sid >= DF_IOS_MAX_SURFACES || !g_ios_surfaces[sid].in_use ||
      !g_ios_surfaces[sid].md) {
    return kIOReturnNotFound;
  }
  if (!fMapAddr[sid]) {
    task_t t = fTask ? fTask : current_task();
    IOMemoryMap *m =
        g_ios_surfaces[sid].md->createMappingInTask(t, 0, kIOMapAnywhere);
    if (!m) {
      return kIOReturnNoMemory;
    }
    fMaps[sid] = m;
    fMapAddr[sid] = m->getAddress();
    g_ios_surfaces[sid].owner_task = t;
    g_ios_surfaces[sid].owner_uva = fMapAddr[sid];
  }
  fMapRef[sid]++;
  *out_va = fMapAddr[sid];
  if (sid == 1) {
    g_user_fb_addr = fMapAddr[1];
  }
  return kIOReturnSuccess;
}

void DFCoreSurfaceUC::releaseSlotLocked(uint32_t sid) {
  if (sid < 2 || sid >= DF_IOS_MAX_SURFACES) {
    return; /* never tear down primary display surface sid=1 */
  }
  if (fMapRef[sid] > 0) {
    fMapRef[sid]--;
    if (fMapRef[sid] == 0) {
      if (fMaps[sid]) {
        fMaps[sid]->release();
        fMaps[sid] = NULL;
      }
      fMapAddr[sid] = 0;
    }
  }
  DFIOSurfaceSlot *s = &g_ios_surfaces[sid];
  if (s->in_use) {
    s->refcnt--;
    if (s->refcnt <= 0) {
      if (g_gpu_lock) {
        IOLockLock(g_gpu_lock);
        (void)df_mali_unmap_surface(sid);
        IOLockUnlock(g_gpu_lock);
      }
      if (s->md) {
        s->md->release();
      }
      if (g_ios_pool_bytes >= s->alloc_size) {
        g_ios_pool_bytes -= s->alloc_size;
      } else {
        g_ios_pool_bytes = 0;
      }
      bzero(s, sizeof(*s));
    }
  }
}

IOExternalTrap *
DFCoreSurfaceUC::getTargetAndTrapForIndex(IOService **targetP, UInt32 index) {
  if (index == 4 || index == 5) {
    *targetP = this;
    return &fTraps[index];
  }
  return IOUserClient::getTargetAndTrapForIndex(targetP, index);
}

IOReturn DFCoreSurfaceUC::trapReleaseNoop(void *p1, void *p2, void *p3,
                                          void *p4, void *p5, void *p6) {
  (void)p1;
  (void)p2;
  (void)p3;
  (void)p4;
  (void)p5;
  (void)p6;
  return kIOReturnSuccess;
}

IOReturn DFCoreSurfaceUC::trapReleaseSurface(void *p1, void *p2, void *p3,
                                             void *p4, void *p5, void *p6) {
  (void)p2;
  (void)p3;
  (void)p4;
  (void)p5;
  (void)p6;
  uint32_t sid = (uint32_t)(uintptr_t)p1;
  if (g_ios_lock) {
    IOLockLock(g_ios_lock);
    releaseSlotLocked(sid);
    IOLockUnlock(g_ios_lock);
  }
  return kIOReturnSuccess;
}

IOReturn IOCoreSurfaceRoot::newUserClient(task_t owningTask, void *securityID,
                                          UInt32 type, IOUserClient **handler) {
  DFCoreSurfaceUC *uc = OSTypeAlloc(DFCoreSurfaceUC);
  if (!uc || !uc->initWithTask(owningTask, securityID, type) ||
      !uc->attach(this) || !uc->start(this)) {
    if (uc) {
      uc->detach(this);
      uc->release();
    }
    printf("ios: newUserClient type %u failed\n", (unsigned)type);
    return kIOReturnNoMemory;
  }
  printf("ios: open type %u by pid %d\n", (unsigned)type, proc_selfpid());
  *handler = uc;
  return kIOReturnSuccess;
}

IOReturn DFCoreSurfaceUC::externalMethod(uint32_t selector,
                                         IOExternalMethodArguments *a,
                                         IOExternalMethodDispatch *dispatch,
                                         OSObject *target, void *reference) {
  if (df_ios_logs++ < 40) {
    printf("ios sel %u pid %d in %u/%u out %u/%u\n", selector, proc_selfpid(),
           a->scalarInputCount, a->structureInputSize, a->scalarOutputCount,
           a->structureOutputSize);
  }
  for (uint32_t i = 0; i < a->scalarOutputCount; i++) {
    a->scalarOutput[i] = 0;
  }
  if (a->structureOutput && a->structureOutputSize) {
    bzero(a->structureOutput, a->structureOutputSize);
  }
  if (selector == 13 && a->structureOutput && a->structureOutputSize >= 24) {
    struct io_surface_limits {
      uint32_t align;
      uint32_t max_surface_count;
      uint32_t max_bytes_per_row;
      uint32_t max_width;
      uint32_t max_height;
      uint16_t reserved;
      uint16_t version;
    } *limits = (struct io_surface_limits *)a->structureOutput;
    limits->align = 64;
    limits->max_surface_count = 1024;
    limits->max_bytes_per_row = 16384;
    limits->max_width = 8192;
    limits->max_height = 8192;
    limits->reserved = 0;
    limits->version = 1;
    printf("ios: get_limits ok (ver=1)\n");
  }
  if ((selector == 0 || selector == 4 || selector == 34 ||
       a->structureOutputSize >= 0xa68) &&
      a->structureOutput && a->structureOutputSize >= 0xa68) {
    /* Only backboardd allocates/looks up IOSurfaces here; other processes
     * (SpringBoard, SBRendererService, Preferences) stay cleanly on CPU
     * CGImage / CA::Render::Shmem without needing cross-process Mach ports. */
    const char *pname = NULL;
    if (kernproc != NULL && current_task() != kernel_task) {
      proc_t curp = current_proc();
      if (curp != NULL && curp != kernproc) {
        pname = proc_best_name(curp);
      }
    }
    if (!pname || strcmp(pname, "backboardd") != 0) {
      static unsigned s_rej_logs = 0;
      if (s_rej_logs++ < 10) {
        printf("ios: reject sel %u from %s (pid %d)\n", selector,
               pname ? pname : "?", proc_selfpid());
      }
      return kIOReturnUnsupported;
    }
    if (!g_ios_lock) {
      g_ios_lock = IOLockAlloc();
    }
    IOLockLock(g_ios_lock);
    IOReturn kr = ensureCommMapped();
    if (kr != kIOReturnSuccess) {
      IOLockUnlock(g_ios_lock);
      return kr;
    }
    uint32_t target_sid = 0;
    if (selector == 0) {
      /* Create a new independent IOSurface */
      uint32_t req_w = 0, req_h = 0, req_bpr = 0, req_bpe = 0;
      uint32_t req_fmt = 0x42475241; /* 'BGRA' */
      uint32_t req_alloc = 0;
      if (a->structureInput && a->structureInputSize > 0) {
        df_ios_parse_props((const uint8_t *)a->structureInput,
                           a->structureInputSize, &req_w, &req_h, &req_bpr,
                           &req_bpe, &req_fmt, &req_alloc);
      }
      if (req_w == 0 || req_w > 8192) {
        req_w = DF_MFB_W;
      }
      if (req_h == 0 || req_h > 8192) {
        req_h = DF_MFB_H;
      }
      if (req_bpe == 0 || req_bpe > 16) {
        if (req_fmt == 0x4c303038U || req_fmt == 0x41303038U) { /* L008/A008 */
          req_bpe = 1;
        } else if (req_fmt == 0x4c353635U || req_fmt == 0x4c353535U) {
          req_bpe = 2;
        } else if (req_fmt == 0x62363461U || req_fmt == 0x52476841U) {
          req_bpe = 8;
        } else {
          req_bpe = 4;
        }
      }
      uint32_t min_bpr = req_w * req_bpe;
      if (req_bpr < min_bpr) {
        req_bpr = min_bpr;
      }
      req_bpr = (req_bpr + 63U) & ~63U; /* 64-byte row alignment */
      uint64_t calc_alloc = (uint64_t)req_bpr * (uint64_t)req_h;
      if (req_alloc < calc_alloc) {
        req_alloc = (uint32_t)calc_alloc;
      }
      if (req_alloc == 0 || req_alloc > (32u * 1024u * 1024u)) {
        IOLockUnlock(g_ios_lock);
        return kIOReturnNoMemory;
      }
      req_alloc = (uint32_t)(((uint64_t)req_alloc + page_size - 1U) &
                             ~((uint64_t)page_size - 1U));

      if (!g_ios_surfaces[1].in_use && req_w == DF_MFB_W && req_h == DF_MFB_H) {
        if (!df_ios_ensure_slot1_locked()) {
          IOLockUnlock(g_ios_lock);
          return kIOReturnNoMemory;
        }
        target_sid = 1;
      } else {
        for (uint32_t i = 2; i < DF_IOS_MAX_SURFACES; i++) {
          if (!g_ios_surfaces[i].in_use) {
            target_sid = i;
            break;
          }
        }
        if (target_sid == 0 ||
            g_ios_pool_bytes + req_alloc > DF_IOS_MAX_POOL_BYTES) {
          printf("ios: pool exhausted (sid=%u used=%llu req=%u)\n", target_sid,
                 (unsigned long long)g_ios_pool_bytes, req_alloc);
          IOLockUnlock(g_ios_lock);
          return kIOReturnNoMemory;
        }
        IOBufferMemoryDescriptor *md =
            IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
                (vm_size_t)req_alloc, page_size);
        if (!md) {
          IOLockUnlock(g_ios_lock);
          return kIOReturnNoMemory;
        }
        uint32_t *kva = (uint32_t *)md->getBytesNoCopy();
        if (kva) {
          bzero(kva, req_alloc);
        }
        DFIOSurfaceSlot *s = &g_ios_surfaces[target_sid];
        s->in_use = true;
        s->width = req_w;
        s->height = req_h;
        s->bytes_per_row = req_bpr;
        s->bytes_per_elem = req_bpe;
        s->pixel_format = req_fmt;
        s->alloc_size = req_alloc;
        s->seed = 1;
        s->refcnt = 1;
        s->md = md;
        s->kva = kva;
        g_ios_pool_bytes += req_alloc;
        *(uint32_t *)(s_iosurface_comm + target_sid * 256 + 0x0c) = 1;
        *(uint32_t *)(s_iosurface_comm + target_sid * 256 + 0x10) = 1;
      }
    } else {
      /* Lookup existing surface by id (sel 4 or sel 34) */
      target_sid = (a->scalarInputCount >= 1 && a->scalarInput[0] != 0)
                       ? (uint32_t)a->scalarInput[0]
                       : 1;
      if (target_sid == 1 && !g_ios_surfaces[1].in_use) {
        if (!df_ios_ensure_slot1_locked()) {
          IOLockUnlock(g_ios_lock);
          return kIOReturnNoMemory;
        }
      }
      if (target_sid == 0 || target_sid >= DF_IOS_MAX_SURFACES ||
          !g_ios_surfaces[target_sid].in_use) {
        IOLockUnlock(g_ios_lock);
        return kIOReturnNotFound;
      }
      g_ios_surfaces[target_sid].refcnt++;
    }

    mach_vm_address_t user_fb_addr = 0;
    kr = mapSlotLocked(target_sid, &user_fb_addr);
    if (kr != kIOReturnSuccess) {
      if (target_sid >= 2) {
        releaseSlotLocked(target_sid);
      }
      IOLockUnlock(g_ios_lock);
      return kr;
    }
    DFIOSurfaceSlot *s = &g_ios_surfaces[target_sid];
    df_ios_fill_out((uint8_t *)a->structureOutput, target_sid, s, user_fb_addr,
                    fUserAddr);
    if (a->scalarOutputCount >= 1) {
      a->scalarOutput[0] = target_sid;
    }
    static unsigned s_create_logs = 0;
    if (s_create_logs++ < 40) {
      printf("ios: sel %u -> id %u (%ux%u bpr=%u bpe=%u fmt=0x%x sz=%u) "
             "fb=0x%llx\n",
             selector, target_sid, s->width, s->height, s->bytes_per_row,
             s->bytes_per_elem, s->pixel_format, s->alloc_size,
             (uint64_t)user_fb_addr);
    }
    IOLockUnlock(g_ios_lock);
  }
  if (selector == 9) {
    uint32_t sid = 1;
    if (a->structureInput && a->structureInputSize >= 4) {
      uint32_t in_sid = 0;
      memcpy(&in_sid, a->structureInput, 4);
      if (in_sid >= 1 && in_sid < DF_IOS_MAX_SURFACES) {
        sid = in_sid;
      }
    }
    uint32_t seed = (g_ios_surfaces[sid].seed + 2U) | 3U;
    g_ios_surfaces[sid].seed = seed;
    *(uint32_t *)(s_iosurface_comm + sid * 256 + 0x0c) = seed;
    *(uint32_t *)(s_iosurface_comm + sid * 256 + 0x10) = seed;
    if (a->structureOutput && a->structureOutputSize >= 4) {
      *(uint32_t *)a->structureOutput = seed;
    }
    if (df_ios_logs <= 40) {
      printf("ios: sel 9 (set_value) sid=%u -> seed=%u\n", sid, seed);
    }
  }
  if (selector == 27 && df_ios_logs <= 40) {
    printf("ios: sel 27 (set_bulk_attachments)\n");
  }
  return kIOReturnSuccess;
}

IOReturn DFCoreSurfaceUC::clientMemoryForType(UInt32 type,
                                              IOOptionBits *options,
                                              IOMemoryDescriptor **memory) {
  printf("ios: clientMemoryForType %u\n", (unsigned)type);
  *memory = IOMemoryDescriptor::withPhysicalAddress(
      DF_MFB_PHYS, (IOByteCount)DF_LCD_W * DF_LCD_H * 4, kIODirectionInOut);
  return *memory ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn DFCoreSurfaceUC::clientClose(void) {
  if (g_ios_lock) {
    IOLockLock(g_ios_lock);
    for (uint32_t i = 1; i < DF_IOS_MAX_SURFACES; i++) {
      while (fMapRef[i] > 0) {
        if (i == 1) {
          fMapRef[1] = 0;
          if (fMaps[1]) {
            fMaps[1]->release();
            fMaps[1] = NULL;
          }
          fMapAddr[1] = 0;
        } else {
          releaseSlotLocked(i);
        }
      }
    }
    if (fCommMap) {
      fCommMap->release();
      fCommMap = NULL;
    }
    fUserAddr = 0;
    IOLockUnlock(g_ios_lock);
  }
  terminate();
  return kIOReturnSuccess;
}

/* fix-xcode16 P6: log IOKit matching dictionaries looked up by backboardd
 * (which display does QuartzCore want?) */
extern "C" void df_match_log(const char *where, OSDictionary *m);
static unsigned df_ml;

extern "C" void df_match_log(const char *where, OSDictionary *m) {
  if (!m) {
    return;
  }
  if (current_task() == kernel_task) {
    return; /* early boot / kernel callers: no proc yet (zone_require_ro panic)
             */
  }
  if (kernproc == NULL) {
    return; /* IOKit reads the device tree before bsd_init: current_proc()
               itself panics then */
  }
  proc_t df_p = current_proc();
  if (df_p == NULL || df_p == kernproc) {
    return; /* before bsd_init kernproc is NULL: proc_best_name(NULL) panics in
               zone_require_ro */
  }
  const char *n = proc_best_name(df_p);
  if (!n || strcmp(n, "backboardd") != 0 || df_ml++ > 80) {
    return;
  }
  OSSerialize *s = OSSerialize::withCapacity(512);
  if (s && m->serialize(s)) {
    printf("MATCH %s %s\n", where, s->text());
  }
  if (s) {
    s->release();
  }
}

extern "C" void df_path_log(const char *path);
extern "C" void df_path_log(const char *path) {
  if (current_task() == kernel_task) {
    return; /* early boot / kernel callers: no proc yet (zone_require_ro panic)
             */
  }
  if (kernproc == NULL) {
    return; /* IOKit reads the device tree before bsd_init: current_proc()
               itself panics then */
  }
  proc_t df_p = current_proc();
  if (df_p == NULL || df_p == kernproc) {
    return; /* before bsd_init kernproc is NULL: proc_best_name(NULL) panics in
               zone_require_ro */
  }
  const char *n = proc_best_name(df_p);
  if (path && n && strcmp(n, "backboardd") == 0 && df_ml++ < 160) {
    printf("MATCH path %s\n", path);
  }
}

/* Live Battery / Charger Power Source backed by xnu/df_power.c (SYV690 @ i2c6 0x6a) */
class DFSmartBattery : public IOPMPowerSource {
  OSDeclareDefaultStructors(DFSmartBattery);

  IOWorkLoop *fWL;
  IOTimerEventSource *fPollTimer;
  uint32_t fLastPct;
  int fLastChg;
  int fLastExt;
  uint32_t fTicks;

  static void pollTimerAction(OSObject *owner, IOTimerEventSource *sender);
  void syncState(bool force);

public:
  virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
  virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DFSmartBattery, IOPMPowerSource);

void DFSmartBattery::syncState(bool force) {
  uint32_t pct = df_batt_pct;
  if (pct > 100U) pct = 100U;
  uint32_t mv = df_batt_mv ? df_batt_mv : 4000U;
  if (pct < 2U && mv >= 3350U) pct = 2U;
  int32_t ma = df_ichg_ma;
  int chg = df_batt_charging ? 1 : 0;
  int ext = df_batt_ext_conn ? 1 : 0;
  int full = df_batt_full ? 1 : 0;
  if (!force && pct == fLastPct && chg == fLastChg && ext == fLastExt && (fTicks % 6U) != 0) {
    return;
  }
  fLastPct = pct;
  fLastChg = chg;
  fLastExt = ext;
  setBatteryInstalled(true);
  setMaxCapacity(100U);
  setCurrentCapacity(pct);
  setExternalConnected(ext != 0);
  setExternalChargeCapable(ext != 0);
  setIsCharging(chg != 0);
  setVoltage(mv);
  setAmperage((int)ma);
  setCycleCount(1U);
  setTimeRemaining(-1);
  setAtWarnLevel(pct <= 20U && !chg);
  setAtCriticalLevel(mv < 3250U && !chg);
  setProperty("FullyCharged", full ? kOSBooleanTrue : kOSBooleanFalse);
  setProperty("CapacityEstimated", kOSBooleanFalse);
  setProperty("AdapterInfo", (uint64_t)0U, 32);
  setProperty("InstantAmperage", (uint64_t)(int64_t)ma, 32);
  setProperty("AppleRawMaxCapacity", (uint64_t)5000U, 32);
  setProperty("AppleRawCurrentCapacity", (uint64_t)(pct * 50U), 32);
  setProperty("DesignCapacity", (uint64_t)5000U, 32);
  setProperty("Temperature", (uint64_t)2980U, 32);
  setProperty("AdapterVoltage", (uint64_t)df_vbus_mv, 32);
  if (ext) {
    OSDictionary *ad = OSDictionary::withCapacity(6);
    if (ad) {
      uint32_t cur_ma = (ma > 500) ? (uint32_t)ma : 1500U;
      uint32_t v_mv = df_vbus_mv ? df_vbus_mv : 5000U;
      uint32_t watts = (cur_ma * v_mv) / 1000000U;
      if (watts < 5U) watts = 5U;
      OSNumber *nWatts = OSNumber::withNumber(watts, 32);
      OSNumber *nCurr  = OSNumber::withNumber(cur_ma, 32);
      OSNumber *nVolt  = OSNumber::withNumber(v_mv, 32);
      OSNumber *nFam   = OSNumber::withNumber((uint64_t)0xe0004000U, 32);
      OSString *sDesc  = OSString::withCString("usb host");
      if (nWatts) { ad->setObject("Watts", nWatts); nWatts->release(); }
      if (nCurr)  { ad->setObject("Current", nCurr); nCurr->release(); }
      if (nVolt)  { ad->setObject("Voltage", nVolt); nVolt->release(); }
      if (nFam)   { ad->setObject("FamilyCode", nFam); nFam->release(); }
      if (sDesc)  { ad->setObject("Description", sDesc); sDesc->release(); }
      ad->setObject("IsWireless", kOSBooleanFalse);
      setProperty("AdapterDetails", ad);
      ad->release();
    }
  } else {
    removeProperty("AdapterDetails");
  }
  updateStatus();
  messageClients((UInt32)0xe0000130U /* kIOMessageServicePropertyChange */, NULL);
}

void DFSmartBattery::pollTimerAction(OSObject *owner, IOTimerEventSource *sender) {
  DFSmartBattery *b = OSDynamicCast(DFSmartBattery, owner);
  if (b) {
    b->fTicks++;
    b->syncState(false);
  }
  if (sender) {
    sender->setTimeoutMS(5000);
  }
}

bool DFSmartBattery::start(IOService *provider) {
  if (!IOPMPowerSource::start(provider)) {
    return false;
  }
  fWL = NULL;
  fPollTimer = NULL;
  fLastPct = 0xFFFFFFFFU;
  fLastChg = -1;
  fLastExt = -1;
  fTicks = 0;
  setName("AppleSmartBattery");
  syncState(true);
  registerService();
  fWL = IOWorkLoop::workLoop();
  if (fWL) {
    fPollTimer = IOTimerEventSource::timerEventSource(
        this, &DFSmartBattery::pollTimerAction);
    if (fPollTimer) {
      fWL->addEventSource(fPollTimer);
      fPollTimer->setTimeoutMS(3000);
    }
  }
  printf("pwr: DFSmartBattery (IOPMPowerSource) registered\n");
  return true;
}

void DFSmartBattery::stop(IOService *provider) {
  if (fPollTimer) {
    fPollTimer->cancelTimeout();
    if (fWL) fWL->removeEventSource(fPollTimer);
    fPollTimer->release();
    fPollTimer = NULL;
  }
  if (fWL) {
    fWL->release();
    fWL = NULL;
  }
  IOPMPowerSource::stop(provider);
}

extern "C" void df_hid_attach(IOService *provider);

extern "C" void df_mfb_attach(IOService *provider) {
  if (!g_ios_lock) {
    g_ios_lock = IOLockAlloc();
  }
  if (!g_gpu_lock) {
    g_gpu_lock = IOLockAlloc();
  }
  if (!g_g2_io_lock) {
    g_g2_io_lock = IOLockAlloc();
  }
  IOCoreSurfaceRoot *sr = OSTypeAlloc(IOCoreSurfaceRoot);
  if (sr && sr->init() && sr->attach(provider) && sr->start(provider)) {
    sr->registerService();
    printf("ios: IOCoreSurfaceRoot registered\n");
  } else {
    printf("ios: IOCoreSurfaceRoot attach failed\n");
  }
  IOMobileFramebuffer *fb = OSTypeAlloc(IOMobileFramebuffer);
  if (fb && fb->init() && fb->attach(provider) && fb->start(provider)) {
    printf("mfb: IOMobileFramebuffer registered\n");
  } else {
    printf("mfb: attach failed\n");
    if (fb) {
      fb->release();
    }
  }
  IOAcceleratorES *acc = OSTypeAlloc(IOAcceleratorES);
  if (acc && acc->init() && acc->attach(provider) && acc->start(provider)) {
    printf("ios: IOAcceleratorES registered\n");
  } else {
    printf("ios: IOAcceleratorES attach failed\n");
    if (acc) {
      acc->release();
    }
  }
  DFSmartBattery *bat = OSTypeAlloc(DFSmartBattery);
  if (bat && bat->init() && bat->attach(provider) && bat->start(provider)) {
    printf("pwr: AppleSmartBattery attached\n");
  } else {
    printf("pwr: AppleSmartBattery attach failed\n");
    if (bat) {
      bat->release();
    }
  }
  df_hid_attach(provider);
}
