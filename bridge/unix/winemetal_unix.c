/*
 * Derived from DXMT src/winemetal/unix/winemetal_unix.c (https://github.com/3Shain/dxmt)
 * Copyright (c) 2023-2026 Feifan He for CodeWeavers
 * SPDX-License-Identifier: LGPL-2.1-or-later (see bridge/LICENSE, bridge/COPYING.LIB)
 *
 * Changed for d9mt by:
 *   neo773 (d9mt-v2), 2026-07 to 2026-08
 *   Jan Drlý and contributors (d9mt), 2026-10
 * The changes are listed in bridge/UPSTREAM; the git history has each one with its date.
 */

#include <stdatomic.h>
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#import <Cocoa/Cocoa.h>
#import <CoreFoundation/CFRunLoop.h>
#import <Metal/Metal.h>
#import <Metal/MTL4CommandQueue.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/QuartzCore.h>
#include "objc/objc-runtime.h"
#include <pthread.h>
#define WINEMETAL_API
#include "../winemetal_thunks.h"
#include "present_ring.h"
#include "overlay_timing.h"
#include "exit_trace.h"
#include "heat_prof.h"
#include "pso_health.h"
#include "pso_rotation.h"
#include "metal_cache.h"
#include "air_cache_lineage.h"
#include "cache_paths.h"
#include "air_checkpoint.h"
#include "../../airlib/d9mtair.h"

typedef int NTSTATUS;
#define STATUS_SUCCESS 0
#define STATUS_UNSUCCESSFUL 0xC0000001

/* d9mt PSO archives (see "Persistent Metal 4 pipeline archives" below): while capture is on, a
 * build on the driver's compiler goes through the leased generation's compiler instead. */
struct pso_pair {
  id<MTL4Compiler> compiler;
  id<MTL4PipelineDataSetSerializer> serializer;
};
static struct pso_pair     g_pso_pair[2][PSO_ROTATION_MAX_COMPILERS]; /* changed only by the generation's writer */
static struct pso_rotation g_pso_rotation = PSO_ROTATION_INIT;
static id<MTLDevice>       g_pso_device;   /* the pairs' device; nil while capture is off */

struct pso_lease {
  id<MTL4Compiler> compiler;
  struct pso_seat seat;
  bool captured;
};

static struct pso_lease
pso_lease_compiler(id<MTL4Compiler> handle) {
  struct pso_lease lease = { .compiler = handle };
  if (g_pso_device && handle.device == g_pso_device) {
    lease.captured = true;
    lease.seat = pso_rotation_lease(&g_pso_rotation);
    lease.compiler = g_pso_pair[lease.seat.generation][lease.seat.compiler].compiler;
  }
  return lease;
}

static void
pso_release_compiler(struct pso_lease lease, bool built) {
  if (lease.captured)
    pso_rotation_release(&g_pso_rotation, lease.seat, built);
}

/* Writes only what differs: even a same-value set of a window/layer property
 * dirties the layer tree and can make the WindowServer re-composite. */
static void
dxmt_set_layer_black_opaque(CALayer *layer, CGColorRef black) {
  if (!layer)
    return;
  if (!layer.backgroundColor || !CGColorEqualToColor(layer.backgroundColor, black))
    layer.backgroundColor = black;
  if (!layer.opaque)
    layer.opaque = YES;
}

static void
dxmt_set_layer_background_black(CAMetalLayer *layer) {
  CGColorRef black = CGColorGetConstantColor(kCGColorBlack);
  dxmt_set_layer_black_opaque(layer, black);

  NSView *view = [layer.delegate isKindOfClass:NSView.class] ? (NSView *)layer.delegate : nil;
  for (NSView *ancestor = view; ancestor; ancestor = ancestor.superview)
    dxmt_set_layer_black_opaque(ancestor.layer, black);

  NSWindow *window = view.window;
  if (window) {
    if (![window.backgroundColor isEqual:NSColor.blackColor])
      window.backgroundColor = NSColor.blackColor;
    if (!window.opaque)
      window.opaque = YES;

    dxmt_set_layer_black_opaque(window.contentView.layer, black);
  }
}

/* ---- present-path diagnostics (always on, rate-limited, stderr = wine log) ---- */

static uint64_t
d9mt_now_ns(void) {
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

/* local wall clock "HH:MM:SS.mmm" to match the PE side's log stamps */
static void
d9mt_wallstamp(char buf[16]) {
  struct timespec ts;
  struct tm tm;
  clock_gettime(CLOCK_REALTIME, &ts);
  localtime_r(&ts.tv_sec, &tm);
  snprintf(buf, 16, "%02d:%02d:%02d.%03ld", tm.tm_hour, tm.tm_min, tm.tm_sec,
           (long)(ts.tv_nsec / 1000000));
}

struct d9mt_log_limit {
  _Atomic uint64_t window_start;
  _Atomic unsigned count;
  _Atomic unsigned dropped;
};

/* at most 30 lines per 10 s per category; returns lines dropped before this one, or -1 to drop */
static int
d9mt_log_allow(struct d9mt_log_limit *l) {
  const uint64_t window = 10ull * 1000000000ull;
  uint64_t now = d9mt_now_ns();
  uint64_t start = atomic_load(&l->window_start);
  if (now - start >= window && atomic_compare_exchange_strong(&l->window_start, &start, now))
    atomic_store(&l->count, 0);
  if (atomic_fetch_add(&l->count, 1) >= 30) {
    atomic_fetch_add(&l->dropped, 1);
    return -1;
  }
  return (int)atomic_exchange(&l->dropped, 0);
}

#define D9MT_DIAG(limit, fmt, ...) do { \
    int d9mt_dropped_ = d9mt_log_allow(limit); \
    if (d9mt_dropped_ >= 0) { \
      char d9mt_ts_[16]; \
      d9mt_wallstamp(d9mt_ts_); \
      fprintf(stderr, "D9MT-WSI %s " fmt "%s\n", d9mt_ts_, ##__VA_ARGS__, \
              d9mt_dropped_ ? " [earlier lines suppressed]" : ""); \
    } \
  } while (0)

/* D9MT_FORCE_COMPOSITED=1 (diagnostic, d9mt #153; off by default): requests composition, i.e.
 * asks macOS to keep the layer off the direct-to-display path, by giving it overlapping content of
 * its own: a 1x1-point opaque black sublayer at the layer's bottom-left corner. Whether macOS
 * then composites is not guaranteed: verify with the Metal HUD's present mode. Apple: "When you are composited, there may be some
 * additional buffering and display latency due to system UI elements or your own additional
 * layers overlapping" (Metal HUD tech talk 110339). The layer itself stays opaque, so no part of
 * the game turns see-through (layer.opaque = NO would blend the drawable's alpha). Main thread. */
static int
d9mt_force_composited(void) {
  static int on = -1;
  if (on < 0) {
    const char *v = getenv("D9MT_FORCE_COMPOSITED");
    on = v && v[0] == '1' && v[1] == 0;
  }
  return on;
}

static void
d9mt_apply_force_composited(CAMetalLayer *layer) {
  static NSString *const name = @"d9mt-force-composited";
  if (!d9mt_force_composited())
    return;
  for (CALayer *sub in layer.sublayers)
    if ([sub.name isEqualToString:name])
      return;
  CALayer *dot = [CALayer layer]; /* autoreleased; the layer retains it */
  dot.name = name;
  dot.frame = CGRectMake(0, 0, 1, 1);
  dot.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
  dot.opaque = YES;
  [layer addSublayer:dot];
  static struct d9mt_log_limit fc_log;
  D9MT_DIAG(&fc_log, "layer %p: D9MT_FORCE_COMPOSITED=1, a 1x1-point sublayer requests composition (verify with the Metal HUD)",
            (void *)layer);
}

/* Main-thread responsiveness probe. Core Animation commits and the AppKit
 * notifications that feed MetalView_visibility only run when wine's main
 * thread spins its run loop in a common mode; winemac blocks it in a private
 * mode while it waits on a Win32 thread (queries) and during synchronous
 * OnMainThread work. Piggybacks on the per-frame visibility call: at most one
 * block in flight, posted at most every 100 ms; no thread of its own. */
static _Atomic uint64_t g_probe_posted_ns;
static _Atomic uint64_t g_probe_last_post_ns;
static struct d9mt_log_limit g_main_log;

static void
d9mt_main_probe(void) {
  uint64_t now = d9mt_now_ns();
  if (atomic_load(&g_probe_posted_ns))
    return;
  if (now - atomic_load(&g_probe_last_post_ns) < 100ull * 1000000ull)
    return;
  uint64_t expected = 0;
  if (!atomic_compare_exchange_strong(&g_probe_posted_ns, &expected, now))
    return;
  atomic_store(&g_probe_last_post_ns, now);
  dispatch_async(dispatch_get_main_queue(), ^{
    uint64_t posted = atomic_exchange(&g_probe_posted_ns, 0);
    uint64_t ms = posted ? (d9mt_now_ns() - posted) / 1000000ull : 0;
    if (ms >= 100)
      D9MT_DIAG(&g_main_log, "main thread did not service its run loop for %llu ms",
                (unsigned long long)ms);
  });
}

/* ms the outstanding probe has been waiting for the main thread (0 = none) */
static uint64_t
d9mt_main_probe_age_ms(void) {
  uint64_t posted = atomic_load(&g_probe_posted_ns);
  return posted ? (d9mt_now_ns() - posted) / 1000000ull : 0;
}

void
execute_on_main(dispatch_block_t block) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), block);
  }
}

static NTSTATUS
_NSObject_retain(NSObject **obj) {
  [*obj retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSObject_release(NSObject **obj) {
  [*obj release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSArray_object(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(NSArray *)params->handle objectAtIndex:params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSArray_count(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(NSArray *)params->handle count];
  return STATUS_SUCCESS;
}

/* d9mt image map: "d9mt: image <when> <name> <start>-<end>" lines for the system images a Metal
 * fault comes from, each with its __TEXT range, and the dyld shared cache's range ("d9mt: image
 * <when> dyld-shared-cache …"), so libsystem, libc++ or libdispatch addresses map too. A D9MT-FATAL
 * address that no PE module holds (d3d9.dll's fatal-exception log) then maps to an image and an
 * offset offline, symbolized with atos on a Mac of the same macOS build.
 *
 * Twice per process, each once: at the first device enumeration ("devices") and before the first
 * render pipeline build ("first-pso": an image Metal loads late). Ordinary unix-call context only:
 * no dyld callback, nothing in an exception handler.
 *
 * No walk of dyld's image list (an image another thread unloads in the middle would be read after
 * its unmapping). Each image is found from an address it holds: Metal (MTLCreateSystemDefaultDevice),
 * each device's driver (AGXMetal…: the device's class object), IOGPU, MetalTools and GPUCompiler
 * (an exported symbol, dlsym; absent ones are skipped). An image is logged only if its header lies
 * inside the shared cache, which is mapped for the life of the process, headers and names included
 * (on macOS 26 and 27 all of these are in it; the AGX drivers exist nowhere else). dladdr gives the
 * image's header and path.
 * D9MT_IMAGE_MAP=0 turns it off (and the device info below). */
static _Atomic int image_map_state = 0; /* 0 unknown, 1 on, -1 off */
static _Atomic(const void *) image_map_driver_anchor[4];

static int
image_map_on(void) {
  int state = atomic_load_explicit(&image_map_state, memory_order_relaxed);
  if (state == 0) {
    const char *off = getenv("D9MT_IMAGE_MAP");
    state = (off && !strcmp(off, "0")) ? -1 : 1;
    atomic_store_explicit(&image_map_state, state, memory_order_relaxed);
  }
  return state > 0;
}

static uint64_t
image_text_size(const struct mach_header *mh) {
  if (!mh || mh->magic != MH_MAGIC_64)
    return 0;
  const struct mach_header_64 *h = (const struct mach_header_64 *)mh;
  const struct load_command *lc = (const struct load_command *)(h + 1);
  for (uint32_t i = 0; i < h->ncmds; i++) {
    if (lc->cmd == LC_SEGMENT_64 && !strncmp(((const struct segment_command_64 *)lc)->segname, "__TEXT", 16))
      return ((const struct segment_command_64 *)lc)->vmsize;
    lc = (const struct load_command *)((const char *)lc + lc->cmdsize);
  }
  return 0;
}

/* The image that holds anchor, if it's in the shared cache. */
static void
image_map_log_image(const char *when, const void *anchor, uintptr_t cache_start, uintptr_t cache_end) {
  Dl_info info;
  if (!anchor || !dladdr(anchor, &info) || !info.dli_fbase || !info.dli_fname)
    return;
  const uintptr_t base = (uintptr_t)info.dli_fbase;
  if (!(base >= cache_start && base < cache_end))
    return;
  const char *leaf = strrchr(info.dli_fname, '/');
  leaf = leaf ? leaf + 1 : info.dli_fname;
  fprintf(stderr, "d9mt: image %s %s 0x%016llx-0x%016llx\n", when, leaf, (unsigned long long)base,
          (unsigned long long)(base + image_text_size((const struct mach_header *)info.dli_fbase)));
}

static void
image_map_log(const char *when) {
  typedef const void *(*shared_cache_range_fn)(size_t *);
  shared_cache_range_fn range = (shared_cache_range_fn)dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_range");
  size_t length = 0;
  const void *start = range ? range(&length) : NULL;
  const uintptr_t cache_start = (uintptr_t)start, cache_end = start ? cache_start + length : 0;
  if (!start)
    return;
  fprintf(stderr, "d9mt: image %s dyld-shared-cache 0x%016llx-0x%016llx\n", when,
          (unsigned long long)cache_start, (unsigned long long)cache_end);

  image_map_log_image(when, (const void *)&MTLCreateSystemDefaultDevice, cache_start, cache_end);
  for (size_t i = 0; i < sizeof(image_map_driver_anchor) / sizeof(*image_map_driver_anchor); i++) {
    const void *anchor = atomic_load_explicit(&image_map_driver_anchor[i], memory_order_acquire);
    int dup = 0;
    for (size_t k = 0; k < i && !dup; k++)
      dup = atomic_load_explicit(&image_map_driver_anchor[k], memory_order_acquire) == anchor;
    if (anchor && !dup)
      image_map_log_image(when, anchor, cache_start, cache_end);
  }
  static const char *const cached[] = { "IOGPUCommandQueueCreate", "MTLToolsGetAssociatedObject", "AIRCreateNativeScript" };
  for (size_t i = 0; i < sizeof(cached) / sizeof(*cached); i++)
    image_map_log_image(when, dlsym(RTLD_DEFAULT, cached[i]), cache_start, cache_end);
}

/* At the first device enumeration: remembers each device's class (in its driver's image; only the
 * pointer is kept, and only an address inside the shared cache is ever looked at), then logs. */
static void
image_map_devices(NSArray *devices) {
  static _Atomic int done = 0;
  if (!image_map_on() || atomic_exchange(&done, 1))
    return;
  size_t n = 0;
  for (id d in devices) {
    if (n >= sizeof(image_map_driver_anchor) / sizeof(*image_map_driver_anchor))
      break;
    atomic_store_explicit(&image_map_driver_anchor[n++], (const void *)object_getClass(d), memory_order_release);
  }
  image_map_log("devices");
}

/* Before the first render pipeline build. */
static void
image_map_first_pso(void) {
  static _Atomic int done = 0;
  if (atomic_load_explicit(&done, memory_order_relaxed) || !image_map_on() || atomic_exchange(&done, 1))
    return;
  image_map_log("first-pso");
}

/* d9mt device info: once per process, after the first device enumeration, one "d9mt: device …"
 * line per Metal device with the limits and families a Metal routine could divide by or branch
 * on, so a fault in Metal's own code (a player's M1 Pro on macOS 26.1: an integer divide by zero
 * in Metal.framework during the first render pipeline build) can be held against them: a 0
 * among them is a divisor candidate. Logged with the image map (D9MT_IMAGE_MAP=0 turns both off). */
static void
device_info_log(NSArray *devices) {
  static _Atomic int logged = 0;
  if (!image_map_on() || atomic_exchange(&logged, 1))
    return;
  for (id<MTLDevice> d in devices) {
    MTLSize tg = d.maxThreadsPerThreadgroup;
    fprintf(stderr,
            "d9mt: device \"%s\" arch %s registryID 0x%llx: maxThreadsPerThreadgroup %lux%lux%lu, "
            "maxThreadgroupMemoryLength %lu, maxBufferLength %lu, recommendedMaxWorkingSetSize %llu, "
            "maxArgumentBufferSamplerCount %lu, sparseTileSizeInBytes %lu, maximumConcurrentCompilationTaskCount %lu, "
            "shouldMaximizeConcurrentCompilation %d, argumentBuffersSupport %lu, readWriteTextureSupport %lu, "
            "unifiedMemory %d, families Apple7 %d Apple8 %d Apple9 %d Apple10 %d Metal3 %d Metal4 %d\n",
            d.name.UTF8String ?: "?", d.architecture.name.UTF8String ?: "?", (unsigned long long)d.registryID,
            (unsigned long)tg.width, (unsigned long)tg.height, (unsigned long)tg.depth,
            (unsigned long)d.maxThreadgroupMemoryLength, (unsigned long)d.maxBufferLength,
            (unsigned long long)d.recommendedMaxWorkingSetSize, (unsigned long)d.maxArgumentBufferSamplerCount,
            (unsigned long)d.sparseTileSizeInBytes, (unsigned long)d.maximumConcurrentCompilationTaskCount,
            (int)d.shouldMaximizeConcurrentCompilation, (unsigned long)d.argumentBuffersSupport,
            (unsigned long)d.readWriteTextureSupport, (int)d.hasUnifiedMemory,
            (int)[d supportsFamily:(MTLGPUFamily)1007], (int)[d supportsFamily:(MTLGPUFamily)1008],
            (int)[d supportsFamily:(MTLGPUFamily)1009], (int)[d supportsFamily:(MTLGPUFamily)1010],
            (int)[d supportsFamily:(MTLGPUFamily)5001], (int)[d supportsFamily:(MTLGPUFamily)5002]);
  }
}

static NTSTATUS
_MTLCopyAllDevices(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret = (obj_handle_t)MTLCopyAllDevices();
  image_map_devices((NSArray *)params->ret);
  device_info_log((NSArray *)params->ret);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_recommendedMaxWorkingSetSize(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLDevice>)params->handle recommendedMaxWorkingSetSize];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_currentAllocatedSize(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLDevice>)params->handle currentAllocatedSize];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_name(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[[(id<MTLDevice>)params->handle name] retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_getCString(void *obj) {
  struct unixcall_nsstring_getcstring *params = obj;
  params->ret = (uint32_t)[(NSString *)params->str getCString:(char *)params->buffer_ptr
                                                    maxLength:params->max_length
                                                     encoding:params->encoding];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newSharedEvent(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newSharedEvent];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLSharedEvent_signaledValue(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLSharedEvent>)params->handle signaledValue];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newBuffer(void *obj) {
  struct unixcall_mtldevice_newbuffer *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTBufferInfo *info = params->info.ptr;
  id<MTLBuffer> buffer;
  if (info->memory.ptr) {
    buffer = [device newBufferWithBytesNoCopy:info->memory.ptr
                                       length:info->length
                                      options:(enum MTLResourceOptions)info->options
                                  deallocator:NULL];
  } else {
    buffer = [device newBufferWithLength:info->length options:(enum MTLResourceOptions)info->options];
    info->memory.ptr = [buffer storageMode] == MTLStorageModePrivate ? NULL : [buffer contents];
  }
  params->ret = (obj_handle_t)buffer;
  info->gpu_address = [buffer gpuAddress];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newSamplerState(void *obj) {
  struct unixcall_mtldevice_newsamplerstate *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTSamplerInfo *info = params->info.ptr;

  MTLSamplerDescriptor *sampler_desc = [[MTLSamplerDescriptor alloc] init];
  sampler_desc.borderColor = (MTLSamplerBorderColor)info->border_color;
  sampler_desc.rAddressMode = (MTLSamplerAddressMode)info->r_address_mode;
  sampler_desc.sAddressMode = (MTLSamplerAddressMode)info->s_address_mode;
  sampler_desc.tAddressMode = (MTLSamplerAddressMode)info->t_address_mode;
  sampler_desc.magFilter = (MTLSamplerMinMagFilter)info->mag_filter;
  sampler_desc.minFilter = (MTLSamplerMinMagFilter)info->min_filter;
  sampler_desc.mipFilter = (MTLSamplerMipFilter)info->mip_filter;
  sampler_desc.compareFunction = (MTLCompareFunction)info->compare_function;
  sampler_desc.lodMaxClamp = info->lod_max_clamp;
  sampler_desc.lodMinClamp = info->lod_min_clamp;
  sampler_desc.maxAnisotropy = info->max_anisotroy;
  sampler_desc.lodAverage = info->lod_average;
  sampler_desc.normalizedCoordinates = info->normalized_coords;
  sampler_desc.supportArgumentBuffers = info->support_argument_buffers;
  if (info->lod_bias != 0.0f)
    sampler_desc.lodBias = info->lod_bias;

  id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sampler_desc];
  info->gpu_resource_id = info->support_argument_buffers ? [sampler gpuResourceID]._impl : 0;
  params->ret = (obj_handle_t)sampler;
  [sampler_desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newDepthStencilState(void *obj) {
  struct unixcall_mtldevice_newdepthstencilstate *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  const struct WMTDepthStencilInfo *info = params->info.ptr;

  MTLDepthStencilDescriptor *desc = [[MTLDepthStencilDescriptor alloc] init];
  desc.depthCompareFunction = (MTLCompareFunction)info->depth_compare_function;
  desc.depthWriteEnabled = info->depth_write_enabled;

  if (info->front_stencil.enabled) {
    desc.frontFaceStencil.depthStencilPassOperation = (MTLStencilOperation)info->front_stencil.depth_stencil_pass_op;
    desc.frontFaceStencil.depthFailureOperation = (MTLStencilOperation)info->front_stencil.depth_fail_op;
    desc.frontFaceStencil.stencilFailureOperation = (MTLStencilOperation)info->front_stencil.stencil_fail_op;
    desc.frontFaceStencil.stencilCompareFunction = (MTLCompareFunction)info->front_stencil.stencil_compare_function;
    desc.frontFaceStencil.writeMask = info->front_stencil.write_mask;
    desc.frontFaceStencil.readMask = info->front_stencil.read_mask;
  }

  if (info->back_stencil.enabled) {
    desc.backFaceStencil.depthStencilPassOperation = (MTLStencilOperation)info->back_stencil.depth_stencil_pass_op;
    desc.backFaceStencil.depthFailureOperation = (MTLStencilOperation)info->back_stencil.depth_fail_op;
    desc.backFaceStencil.stencilFailureOperation = (MTLStencilOperation)info->back_stencil.stencil_fail_op;
    desc.backFaceStencil.stencilCompareFunction = (MTLCompareFunction)info->back_stencil.stencil_compare_function;
    desc.backFaceStencil.writeMask = info->back_stencil.write_mask;
    desc.backFaceStencil.readMask = info->back_stencil.read_mask;
  }

  params->ret = (obj_handle_t)[device newDepthStencilStateWithDescriptor:desc];
  [desc release];
  return STATUS_SUCCESS;
}

MTLPixelFormat to_metal_pixel_format(enum WMTPixelFormat format) {
  return (MTLPixelFormat)ORIGINAL_FORMAT(format);
}

void
fill_texture_descriptor(MTLTextureDescriptor *desc, struct WMTTextureInfo *info) {
  desc.textureType = (MTLTextureType)info->type;
  desc.pixelFormat = to_metal_pixel_format(info->pixel_format);
  desc.width = info->width;
  desc.height = info->height;
  desc.depth = info->depth;
  desc.arrayLength = info->array_length;
  desc.mipmapLevelCount = info->mipmap_level_count;
  desc.sampleCount = info->sample_count;
  desc.usage = (MTLTextureUsage)info->usage;
  desc.resourceOptions = (MTLResourceOptions)info->options;
  if (info->reserved & WMTTextureInfoFlagPlacementSparse) {
    if (@available(macOS 26.0, *)) {
      desc.placementSparsePageSize = MTLSparsePageSize64;
    }
  }
};

void
extract_texture_descriptor(id<MTLTexture> desc, struct WMTTextureInfo *info) {
  info->type = desc.textureType;
  info->pixel_format = desc.pixelFormat;
  info->width = desc.width;
  info->height = desc.height;
  info->depth = desc.depth;
  info->array_length = desc.arrayLength;
  info->mipmap_level_count = desc.mipmapLevelCount;
  info->sample_count = desc.sampleCount;
  info->usage = desc.usage;
  info->options = (enum WMTResourceOptions)desc.resourceOptions;
  info->reserved = 0;
};

static NTSTATUS
_MTLDevice_newTexture(void *obj) {
  struct unixcall_mtldevice_newtexture *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTTextureInfo *info = params->info.ptr;
  MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
  fill_texture_descriptor(desc, info);

  id<MTLTexture> ret = [device newTextureWithDescriptor:desc];
  params->ret = (obj_handle_t)ret;
  info->gpu_resource_id = ret ? [ret gpuResourceID]._impl : 0;
  info->mach_port = 0;

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBuffer_newTexture(void *obj) {
  struct unixcall_mtlbuffer_newtexture *params = obj;
  id<MTLBuffer> buffer = (id<MTLBuffer>)params->buffer;
  struct WMTTextureInfo *info = params->info.ptr;
  MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
  fill_texture_descriptor(desc, info);

  id<MTLTexture> ret = [buffer newTextureWithDescriptor:desc offset:params->offset bytesPerRow:params->bytes_per_row];
  params->ret = (obj_handle_t)ret;
  info->gpu_resource_id = [ret gpuResourceID]._impl;
  info->mach_port = 0;

  [desc release];
  return STATUS_SUCCESS;
}

static inline MTLTextureSwizzleChannels
to_metal_swizzle(struct WMTTextureSwizzleChannels swizzle, enum WMTPixelFormat format) {
  if (format & WMTPixelFormatRGB1Swizzle) {
    return MTLTextureSwizzleChannelsMake(
        (MTLTextureSwizzle)swizzle.r, (MTLTextureSwizzle)swizzle.g, (MTLTextureSwizzle)swizzle.b, MTLTextureSwizzleOne
    );
  }
  if (format & WMTPixelFormatR001Swizzle) {
    return MTLTextureSwizzleChannelsMake(
        (MTLTextureSwizzle)swizzle.r, MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleOne
    );
  }
  if (format & WMTPixelFormat0R01Swizzle) {
    return MTLTextureSwizzleChannelsMake(
        MTLTextureSwizzleOne, (MTLTextureSwizzle)swizzle.r, MTLTextureSwizzleOne, MTLTextureSwizzleOne
    );
  }
  if (format & WMTPixelFormatGBARSwizzle) {
    return MTLTextureSwizzleChannelsMake(
        (MTLTextureSwizzle)swizzle.g, (MTLTextureSwizzle)swizzle.b, (MTLTextureSwizzle)swizzle.a,
        (MTLTextureSwizzle)swizzle.r
    );
  }
  return MTLTextureSwizzleChannelsMake(
      (MTLTextureSwizzle)swizzle.r, (MTLTextureSwizzle)swizzle.g, (MTLTextureSwizzle)swizzle.b,
      (MTLTextureSwizzle)swizzle.a
  );
}

static NTSTATUS
_MTLTexture_newTextureView(void *obj) {
  struct unixcall_mtltexture_newtextureview *params = obj;
  id<MTLTexture> texture = (id<MTLTexture>)params->texture;

  id<MTLTexture> ret = [texture
      newTextureViewWithPixelFormat:to_metal_pixel_format(params->format)
                        textureType:(MTLTextureType)params->texture_type
                             levels:NSMakeRange(params->level_start, params->level_count)
                             slices:NSMakeRange(params->slice_start, params->slice_count)
                            swizzle:to_metal_swizzle(params->swizzle, params->format)];
  params->ret = (obj_handle_t)ret;
  params->gpu_resource_id = [ret gpuResourceID]._impl;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_minimumLinearTextureAlignmentForPixelFormat(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  params->ret = [(id<MTLDevice>)params->handle minimumLinearTextureAlignmentForPixelFormat:to_metal_pixel_format(params->arg)];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newLibrary(void *obj) {
  struct unixcall_mtldevice_newlibrary *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  NSError *err = NULL;
  params->ret_library = (obj_handle_t)[device newLibraryWithData:(dispatch_data_t)params->data error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_lengthOfBytesUsingEncoding(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  params->ret = (uint64_t)[(NSString *)params->handle lengthOfBytesUsingEncoding:(NSStringEncoding)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSObject_description(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[[(NSObject *)params->handle description] retain];
  return STATUS_SUCCESS;
}

static void
_wm_apply_ds_resolve(MTLRenderPassDepthAttachmentDescriptor *depth,
                     MTLRenderPassStencilAttachmentDescriptor *stencil,
                     const struct WMTRenderPassInfo *info) {
  const struct WMTDepthStencilResolveInfo *r = &info->ds_resolve;
  if (r->depth_texture && info->depth.texture) {
    depth.resolveTexture = (id<MTLTexture>)r->depth_texture;
    depth.resolveLevel = r->level;
    depth.resolveSlice = r->slice;
    depth.depthResolveFilter = (MTLMultisampleDepthResolveFilter)r->depth_filter;
  }
  if (r->stencil_texture && info->stencil.texture) {
    stencil.resolveTexture = (id<MTLTexture>)r->stencil_texture;
    stencil.resolveLevel = r->level;
    stencil.resolveSlice = r->slice;
    stencil.stencilResolveFilter = (MTLMultisampleStencilResolveFilter)r->stencil_filter;
  }
}

static NTSTATUS
_MTLCommandEncoder_endEncoding(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(id<MTLCommandEncoder>)params->handle endEncoding];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_pixelFormat(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLTexture>)params->handle pixelFormat];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_usage(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLTexture>)params->handle usage];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_width(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLTexture>)params->handle width];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_height(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLTexture>)params->handle height];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_depth(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLTexture>)params->handle depth];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_arrayLength(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLTexture>)params->handle arrayLength];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_mipmapLevelCount(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLTexture>)params->handle mipmapLevelCount];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_replaceRegion(void *obj) {
  struct unixcall_mtltexture_replaceregion *params = obj;
  [(id<MTLTexture>)params->texture replaceRegion:MTLRegionMake3D(
                                                     params->origin.x, params->origin.y, params->origin.z,
                                                     params->size.width, params->size.height, params->size.depth
                                                 )
                                     mipmapLevel:params->level
                                           slice:params->slice
                                       withBytes:params->data.ptr
                                     bytesPerRow:params->bytes_per_row
                                   bytesPerImage:params->bytes_per_image];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBuffer_didModifyRange(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  [(id<MTLBuffer>)params->handle didModifyRange:NSMakeRange(params->arg, params->ret)];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsFamily(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  params->ret = [(id<MTLDevice>)params->handle supportsFamily:(MTLGPUFamily)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsBCTextureCompression(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLDevice>)params->handle supportsBCTextureCompression];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsTextureSampleCount(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  params->ret = [(id<MTLDevice>)params->handle supportsTextureSampleCount:params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_hasUnifiedMemory(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLDevice>)params->handle hasUnifiedMemory];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCaptureManager_sharedCaptureManager(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret = (obj_handle_t)[MTLCaptureManager sharedCaptureManager];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCaptureManager_startCapture(void *obj) {
  struct unixcall_mtlcapturemanager_startcapture *params = obj;
  MTLCaptureDescriptor *desc = [[MTLCaptureDescriptor alloc] init];
  const struct WMTCaptureInfo *info = params->info.ptr;
  desc.destination = (MTLCaptureDestination)info->destination;
  desc.captureObject = (id)info->capture_object;
  NSString *path_str = [[NSString alloc] initWithCString:info->output_url.ptr encoding:NSUTF8StringEncoding];
  NSURL *url = [[NSURL alloc] initFileURLWithPath:path_str];
  desc.outputURL = url;
  NSError *error = nil;
  params->ret = [(MTLCaptureManager *)params->capture_manager startCaptureWithDescriptor:desc error:&error];
  if (!params->ret)
    fprintf(stderr, "D9MT: GPU capture did not start: %s\n", error.localizedDescription.UTF8String ?: "no reason given");
  [url release];
  [path_str release];
  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCaptureManager_stopCapture(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(MTLCaptureManager *)params->handle stopCapture];
  return STATUS_SUCCESS;
}

static enum WMTFXStatus
new_fx_slot(id<MTLDevice> device, id<MTL4Compiler> compiler, struct WMTFXSlot *slot) {
  const struct WMTFXSpatialScalerInfo *info = &slot->info;
  if (!device || !compiler || compiler.device != device ||
      info->color_format != WMTPixelFormatBGRA8Unorm || info->output_format != WMTPixelFormatBGRA8Unorm ||
      !info->input_width || !info->input_height ||
      info->input_width >= info->output_width || info->input_height >= info->output_height ||
      info->output_width > 2ull * info->input_width || info->output_height > 2ull * info->input_height)
    return WMTFXInvalid;

  Class cls = [MTLFXSpatialScalerDescriptor class];
  if (![cls respondsToSelector:@selector(supportsDevice:)] || ![cls supportsDevice:device] ||
      ![cls respondsToSelector:@selector(supportsMetal4FX:)] || ![cls supportsMetal4FX:device] ||
      ![cls instancesRespondToSelector:@selector(newSpatialScalerWithDevice:compiler:)])
    return WMTFXUnsupported;

  MTLFXSpatialScalerDescriptor *desc = nil;
  MTLHeapDescriptor *heapDesc = nil;
  id<MTLTexture> directOutput = (id<MTLTexture>)slot->output;
  slot->output = 0;
  id<MTL4FXSpatialScaler> scaler = [(id<MTL4FXSpatialScaler>)slot->scaler retain];
  id<MTLHeap> heap = directOutput ? nil : (id<MTLHeap>)slot->heap;
  id<MTLTexture> output = nil;
  @try {
    if (!scaler) {
      desc = [[cls alloc] init];
      if (!desc)
        return WMTFXCreationFailed;
      desc.colorTextureFormat = MTLPixelFormatBGRA8Unorm;
      desc.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
      desc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
      desc.inputWidth = info->input_width;
      desc.inputHeight = info->input_height;
      desc.outputWidth = info->output_width;
      desc.outputHeight = info->output_height;
      const struct pso_lease lease = pso_lease_compiler(compiler);
      @try {
        scaler = [desc newSpatialScalerWithDevice:device compiler:lease.compiler];
      } @finally {
        pso_release_compiler(lease, false);
      }
    }
    if (!scaler)
      return WMTFXCreationFailed;
    if (![scaler respondsToSelector:@selector(encodeToCommandBuffer:)])
      return WMTFXUnsupported;
    if (directOutput) {
      if (directOutput.framebufferOnly || directOutput.storageMode != MTLStorageModePrivate ||
          directOutput.textureType != MTLTextureType2D || directOutput.sampleCount != 1 ||
          directOutput.pixelFormat != scaler.outputTextureFormat ||
          directOutput.width != scaler.outputWidth || directOutput.height != scaler.outputHeight ||
          (directOutput.usage & scaler.outputTextureUsage) != scaler.outputTextureUsage)
        return WMTFXInvalid;
      slot->resource_id = 0;
      slot->bytes = 0;
      slot->usage = (uint32_t)scaler.outputTextureUsage;
      slot->scaler = (obj_handle_t)scaler;
      scaler = nil;
      return WMTFXSuccess;
    }

    MTLTextureDescriptor *tex = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:scaler.outputTextureFormat
        width:scaler.outputWidth height:scaler.outputHeight mipmapped:NO];
    tex.storageMode = MTLStorageModePrivate;
    tex.usage = scaler.outputTextureUsage | MTLTextureUsageShaderRead;
    if (!tex || !WMTFXFits(heap.usedSize, [device heapTextureSizeAndAlignWithDescriptor:tex].size))
      return WMTFXPressure;
    if (!heap) {
      heapDesc = [[MTLHeapDescriptor alloc] init];
      if (!heapDesc)
        return WMTFXPressure;
      heapDesc.size = WMT_FX_HEAP_BYTES;
      heapDesc.storageMode = MTLStorageModePrivate;
      heap = [device newHeapWithDescriptor:heapDesc];
    }
    if (!heap || heap.size > WMT_FX_HEAP_BYTES)
      return WMTFXPressure;
    output = [heap newTextureWithDescriptor:tex];
    if (!output || !output.gpuResourceID._impl)
      return WMTFXPressure;
    slot->resource_id = output.gpuResourceID._impl;
    slot->bytes = output.allocatedSize;
    slot->usage = (uint32_t)output.usage;
    slot->heap = (obj_handle_t)heap;
    slot->output = (obj_handle_t)output;
    slot->scaler = (obj_handle_t)scaler;
    output = nil;
    scaler = nil;
    return WMTFXSuccess;
  } @finally {
    [output release];
    if (!slot->heap)
      [heap release];
    [heapDesc release];
    [scaler release];
    [desc release];
  }
}

static NTSTATUS
_MTLDevice_newMTL4SpatialScaler(void *obj) {
  struct unixcall_mtldevice_new_mtl4fxspatialscaler *params = obj;
  @try {
    params->status = params->slot.ptr ? new_fx_slot((id<MTLDevice>)params->device,
        (id<MTL4Compiler>)params->compiler, params->slot.ptr) : WMTFXInvalid;
  } @catch (NSException *exception) {
    params->status = WMTFXCreationFailed;
  }
  return STATUS_SUCCESS;
}

static bool
fx_barrier(id<MTL4CommandBuffer> cmdbuf) {
  id<MTL4ComputeCommandEncoder> encoder = [cmdbuf computeCommandEncoder];
  if (!encoder)
    return false;
  [encoder barrierAfterStages:(MTLStages)WMTStageAll beforeQueueStages:(MTLStages)WMTStageAll
            visibilityOptions:(MTL4VisibilityOptions)WMTVisibilityOptionDevice];
  [encoder endEncoding];
  return true;
}

static NTSTATUS
_MTL4CommandBuffer_encodeSpatialScale(void *obj) {
  struct unixcall_mtl4commandbuffer_spatial_scale *params = obj;
  id<MTL4CommandBuffer> cmdbuf = (id<MTL4CommandBuffer>)params->cmdbuf;
  id<MTL4FXSpatialScaler> scaler = (id<MTL4FXSpatialScaler>)params->scaler;
  id<MTLTexture> color = (id<MTLTexture>)params->color;
  id<MTLTexture> output = (id<MTLTexture>)params->output;
  params->success = 0;
  @try {
    if (!cmdbuf || !params->allocator || !scaler || !color || !output || color == output ||
        color.framebufferOnly || output.framebufferOnly || output.storageMode != MTLStorageModePrivate ||
        color.textureType != MTLTextureType2D || output.textureType != MTLTextureType2D ||
        color.sampleCount != 1 || output.sampleCount != 1 ||
        color.pixelFormat != scaler.colorTextureFormat || output.pixelFormat != scaler.outputTextureFormat ||
        color.width != scaler.inputWidth || color.height != scaler.inputHeight ||
        output.width != scaler.outputWidth || output.height != scaler.outputHeight ||
        (color.usage & scaler.colorTextureUsage) != scaler.colorTextureUsage ||
        (output.usage & scaler.outputTextureUsage) != scaler.outputTextureUsage)
      return STATUS_SUCCESS;
    scaler.inputContentWidth = color.width;
    scaler.inputContentHeight = color.height;
    @try {
      scaler.colorTexture = color;
      scaler.outputTexture = output;
      [cmdbuf beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)params->allocator];
      if (fx_barrier(cmdbuf)) {
        [scaler encodeToCommandBuffer:cmdbuf];
        params->success = fx_barrier(cmdbuf);
      }
      if (!params->success)
        [cmdbuf endCommandBuffer];
    } @finally {
      scaler.colorTexture = nil;
      scaler.outputTexture = nil;
    }
  } @catch (NSException *exception) {
    params->success = 0;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_string(void *obj) {
  struct unixcall_nsstring_string *params = obj;
  NSString *str = [NSString stringWithCString:params->buffer_ptr.ptr encoding:(NSStringEncoding)params->encoding];
  params->ret = (obj_handle_t)str;
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_alloc_init(void *obj) {
  struct unixcall_nsstring_string *params = obj;
  NSString *str = [[NSString alloc] initWithCString:params->buffer_ptr.ptr encoding:(NSStringEncoding)params->encoding];
  params->ret = (obj_handle_t)str;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalDrawable_overlayScale(void *obj) {
  struct unixcall_overlay_scale *params = obj;
  params->scale = [(id<CAMetalDrawable>)params->drawable layer].contentsScale;
  return STATUS_SUCCESS;
}

static uint32_t
overlay_build(void) {
#ifdef D9MT_OVERLAY_BUILD
  return D9MT_OVERLAY_BUILD;
#else
  Dl_info info;
  if (!dladdr((void *)&overlay_build, &info))
    return 0;
  const struct mach_header_64 *header = info.dli_fbase;
  const struct load_command *cmd = (const struct load_command *)(header + 1);
  for (uint32_t i = 0; i < header->ncmds; ++i) {
    if (cmd->cmd == LC_UUID) {
      const uint8_t *u = ((const struct uuid_command *)cmd)->uuid;
      return ((uint32_t)u[0] << 24) | (u[1] << 16) | (u[2] << 8) | u[3];
    }
    cmd = (const struct load_command *)((const char *)cmd + cmd->cmdsize);
  }
  return 0;
#endif
}

static id<MTLTexture>
overlay_atlas(id<MTLDevice> device) {
  static const uint8_t columns[91][5] = {
    ['%'] = {3,67,56,100,96}, ['.'] = {0,96,96}, ['/'] = {64,48,8,6,1},
    ['0'] = {62,81,73,69,62}, ['1'] = {0,66,127,64}, ['2'] = {98,81,73,73,70},
    ['3'] = {34,65,73,73,54}, ['4'] = {24,20,18,127,16}, ['5'] = {39,69,69,69,57},
    ['6'] = {62,73,73,73,50}, ['7'] = {1,113,9,5,3}, ['8'] = {54,73,73,73,54},
    ['9'] = {38,73,73,73,62},
    ['A'] = {126,9,9,9,126}, ['B'] = {127,73,73,73,54}, ['C'] = {62,65,65,65,34},
    ['D'] = {127,65,65,65,62}, ['E'] = {127,73,73,73,65}, ['F'] = {127,9,9,9,1},
    ['G'] = {62,65,73,73,58}, ['H'] = {127,8,8,8,127}, ['I'] = {0,65,127,65},
    ['J'] = {32,64,65,63,1}, ['K'] = {127,8,20,34,65}, ['L'] = {127,64,64,64,64},
    ['M'] = {127,2,12,2,127}, ['N'] = {127,4,8,16,127}, ['O'] = {62,65,65,65,62},
    ['P'] = {127,9,9,9,6}, ['Q'] = {62,65,81,33,94}, ['R'] = {127,9,25,41,70},
    ['S'] = {38,73,73,73,50}, ['T'] = {1,1,127,1,1}, ['U'] = {63,64,64,64,63},
    ['V'] = {31,32,64,32,31}, ['W'] = {127,32,24,32,127}, ['X'] = {99,20,8,20,99},
    ['Y'] = {3,4,120,4,3}, ['Z'] = {97,81,73,69,67}
  };
  uint8_t pixels[7][91 * 5];
  for (unsigned y = 0; y < 7; ++y)
    for (unsigned x = 0; x < sizeof(pixels[0]); ++x)
      pixels[y][x] = (columns[x / 5][x % 5] >> y) & 1 ? 255 : 0;
  MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
      width:sizeof(pixels[0]) height:7 mipmapped:NO];
  desc.storageMode = MTLStorageModeShared;
  desc.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> atlas = [device newTextureWithDescriptor:desc];
  [atlas replaceRegion:MTLRegionMake2D(0, 0, desc.width, desc.height) mipmapLevel:0
             withBytes:pixels bytesPerRow:sizeof(pixels[0])];
  return atlas;
}

static NTSTATUS
_MTLDevice_newOverlayPipeline(void *obj) {
  struct unixcall_overlay_pipeline *params = obj;
  struct WMTOverlayPipeline *out = params->out.ptr;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  NSString *source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 position [[position]]; float2 uv; float glyph [[flat]]; };\n"
    "vertex V overlayVS(uint v [[vertex_id]], uint i [[instance_id]], device const float4 *q [[buffer(0)]]) {\n"
    "  float2 corner = float2(v & 1, v >> 1);\n"
    "  float2 p = i ? (q[i].xy + corner * float2(5,7)) / q[0].xy : corner;\n"
    "  return V{float4(p * float2(2,-2) + float2(-1,1), 0, 1), corner, q[i].z};\n"
    "}\n"
    "fragment float4 overlayFS(V in [[stage_in]], texture2d<float, access::read> atlas [[texture(0)]]) {\n"
    "  if (in.glyph == 0) return float4(0.01,0.02,0.04,0.76);\n"
    "  uint2 t = uint2(clamp(in.uv * float2(5,7), float2(0), float2(4,6)));\n"
    "  float a = atlas.read(t + uint2(uint(in.glyph)*5,0)).r;\n"
    "  return float4(1,1,1,a);\n"
    "}\n";
  NSError *err = nil;
  id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&err];
  if (library) {
    MTL4RenderPipelineDescriptor *desc = [[MTL4RenderPipelineDescriptor alloc] init];
    MTL4LibraryFunctionDescriptor *vs = [[MTL4LibraryFunctionDescriptor alloc] init];
    MTL4LibraryFunctionDescriptor *fs = [[MTL4LibraryFunctionDescriptor alloc] init];
    vs.library = fs.library = library;
    vs.name = @"overlayVS";
    fs.name = @"overlayFS";
    desc.vertexFunctionDescriptor = vs;
    desc.fragmentFunctionDescriptor = fs;
    desc.rasterizationEnabled = YES;
    desc.rasterSampleCount = 1;
    desc.colorAttachments[0].pixelFormat = to_metal_pixel_format(out->format);
    desc.colorAttachments[0].blendingState = MTL4BlendStateEnabled;
    desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    const struct pso_lease lease = pso_lease_compiler((id<MTL4Compiler>)params->compiler);
    @try {
      out->pipeline = (obj_handle_t)[lease.compiler newRenderPipelineStateWithDescriptor:desc
          compilerTaskOptions:nil error:&err];
    } @finally {
      pso_release_compiler(lease, false);
    }
    [fs release];
    [vs release];
    [desc release];
    [library release];
  }
  if (out->pipeline) {
    id<MTLTexture> atlas = overlay_atlas(device);
    out->atlas = (obj_handle_t)atlas;
    out->texture_id = atlas.gpuResourceID._impl;
    out->build = overlay_build();
  } else {
    fprintf(stderr, "D9MT: overlay pipeline unavailable: %s\n", err.localizedDescription.UTF8String);
  }
  return STATUS_SUCCESS;
}

static int d9mt_wsilog_enabled(void) {
  static _Atomic int cached = -1;
  int on = atomic_load_explicit(&cached, memory_order_relaxed);
  if (on < 0) {
    const char *v = getenv("D9MT_WSILOG");
    on = (v && v[0] == '1') ? 1 : 0;
    atomic_store_explicit(&cached, on, memory_order_relaxed);
  }
  return on;
}
#define D9MT_WSILOG(fmt, ...) do { \
    if (d9mt_wsilog_enabled()) \
      fprintf(stderr, "D9MT-WSI[unix] " fmt "\n", ##__VA_ARGS__); \
  } while (0)

static NTSTATUS
_MetalDrawable_texture(void *obj) {
  struct unixcall_drawable_texture *params = obj;
  id<MTLTexture> texture = [(id<CAMetalDrawable>)params->handle texture];
  params->ret = (obj_handle_t)texture;
  params->framebuffer_only = texture.framebufferOnly;
  params->format = texture.pixelFormat;
  D9MT_WSILOG("drawable_texture drawable=%p -> tex=%p",
              (void *)params->handle, (void *)texture);
  return STATUS_SUCCESS;
}

static _Atomic uint64_t g_vis_last; /* the flags read last, of any view: for the line below */

static NTSTATUS
_MetalLayer_nextDrawable(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  static struct d9mt_log_limit slow_log;
  uint64_t t0 = d9mt_now_ns();
  params->ret = (obj_handle_t)[[(CAMetalLayer *)params->handle nextDrawable] retain];
  uint64_t ms = (d9mt_now_ns() - t0) / 1000000ull;
  if (ms >= 50)
    D9MT_DIAG(&slow_log, "nextDrawable blocked %llu ms (got=%d) main-thread probe pending %llu ms, visibility 0x%llx",
              (unsigned long long)ms, params->ret != 0,
              (unsigned long long)d9mt_main_probe_age_ms(),
              (unsigned long long)atomic_load(&g_vis_last));
  static _Atomic unsigned n_next;
  unsigned k = n_next++;
  if (k < 16 || (k % 100) == 0)
    D9MT_WSILOG("nextDrawable #%u layer=%p -> %p", k,
                (void *)params->handle, (void *)params->ret);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalLayer_setProps(void *obj) {
  struct unixcall_generic_obj_constptr_noret *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  /* by-value copy: the block outlives this call, after the caller's params struct is gone. */
  const struct WMTLayerProps props = *(const struct WMTLayerProps *)params->arg.ptr;
  [layer retain];
  /* Only properties that differ are written (see dxmt_set_layer_black_opaque),
   * and every real change is logged: layer property churn re-composites. */
  void (^apply)(void) = ^{
    static struct d9mt_log_limit props_log;
    char changed[160] = "";
    if (layer.device != (id<MTLDevice>)props.device) {
      layer.device = (id<MTLDevice>)props.device;
      strlcat(changed, " device", sizeof(changed));
    }
    if (layer.opaque != (BOOL)props.opaque) {
      layer.opaque = props.opaque;
      strlcat(changed, " opaque", sizeof(changed));
    }
    dxmt_set_layer_background_black(layer);
    d9mt_apply_force_composited(layer);
    if (layer.framebufferOnly != (BOOL)props.framebuffer_only) {
      layer.framebufferOnly = props.framebuffer_only;
      strlcat(changed, " framebufferOnly", sizeof(changed));
    }
    if (props.contents_scale > 0.0 && layer.contentsScale != props.contents_scale) {
      layer.contentsScale = props.contents_scale;
      strlcat(changed, " contentsScale", sizeof(changed));
    }
    if (layer.displaySyncEnabled != (BOOL)props.display_sync_enabled) {
      layer.displaySyncEnabled = props.display_sync_enabled;
      strlcat(changed, props.display_sync_enabled ? " displaySync=1" : " displaySync=0", sizeof(changed));
    }
    CGSize old_size = layer.drawableSize;
    if (props.drawable_width > 0.0 && props.drawable_height > 0.0 &&
        (old_size.width != props.drawable_width || old_size.height != props.drawable_height)) {
      layer.drawableSize = CGSizeMake(props.drawable_width, props.drawable_height);
      strlcat(changed, " drawableSize", sizeof(changed));
    }
    MTLPixelFormat pf = to_metal_pixel_format(props.pixel_format);
    if (layer.pixelFormat != pf) {
      layer.pixelFormat = pf;
      strlcat(changed, " pixelFormat", sizeof(changed));
    }
    if (props.maximum_drawable_count != 0 &&
        layer.maximumDrawableCount != props.maximum_drawable_count) {
      layer.maximumDrawableCount = props.maximum_drawable_count;
      strlcat(changed, " maximumDrawableCount", sizeof(changed));
    }
    if (changed[0])
      D9MT_DIAG(&props_log, "layer %p props changed:%s (drawable %.0fx%.0f -> %.0fx%.0f, contentsScale %.1f)",
                (void *)layer, changed, old_size.width, old_size.height,
                layer.drawableSize.width, layer.drawableSize.height, layer.contentsScale);
    [layer release];
  };
  if ([NSThread isMainThread])
    apply();
  else
    /* never dispatch_sync here: wine's main thread can be blocked SendMessage'ing WM_DISPLAYCHANGE to the app thread, which sits in Reset waiting on this call with the device lock held. */
    dispatch_async(dispatch_get_main_queue(), apply);
  return STATUS_SUCCESS;
}

@interface D9mtLayerBacking : NSObject {
@public
  _Atomic bool pending;
  uint32_t generation;
}
@property(atomic) struct WMTLayerBacking snapshot;
@end

@implementation D9mtLayerBacking
@end

static NTSTATUS
_MetalLayer_getProps(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  struct WMTLayerProps *props = params->arg.ptr;
  props->device = (obj_handle_t)layer.device;
  props->opaque = layer.opaque;
  props->framebuffer_only = layer.framebufferOnly;
  props->contents_scale = layer.contentsScale;
  props->display_sync_enabled = layer.displaySyncEnabled;
  props->drawable_height = layer.drawableSize.height;
  props->drawable_width = layer.drawableSize.width;
  props->pixel_format = layer.pixelFormat;
  props->maximum_drawable_count = (uint32_t)layer.maximumDrawableCount;
  if (props->query_backing && layer) {
    static char backing_key;
    D9mtLayerBacking *backing = objc_getAssociatedObject(layer, &backing_key);
    if (!backing) {
      backing = [[[D9mtLayerBacking alloc] init] autorelease];
      objc_setAssociatedObject(layer, &backing_key, backing, OBJC_ASSOCIATION_RETAIN);
    }
    props->backing = backing.snapshot;
    if (!atomic_exchange(&backing->pending, true)) {
      dispatch_async(dispatch_get_main_queue(), ^{
        NSView *view = [layer.delegate isKindOfClass:NSView.class] ? (NSView *)layer.delegate : nil;
        CGSize bounds = layer.bounds.size;
        struct WMTLayerBacking next = {
          view.window.backingScaleFactor, bounds.width, bounds.height, {0}
        };
        @try {
          NSData *data = [layer valueForKey:@"d9mtMetalFXHost"];
          if ([data isKindOfClass:NSData.class] && data.length == sizeof(next.host)) {
            struct WMTMetalFXHostSnapshot host;
            [data getBytes:&host length:sizeof(host)];
            if (WMTFXValidHost(&host, backing->generation)) {
              backing->generation = host.generation;
              next.host = host;
            }
          }
        } @catch (NSException *exception) {
        }
        backing.snapshot = next;
        atomic_store(&backing->pending, false);
      });
    }
  }
  return STATUS_SUCCESS;
}

typedef struct macdrv_opaque_metal_device *macdrv_metal_device;
typedef struct macdrv_opaque_metal_view *macdrv_metal_view;
typedef struct macdrv_opaque_metal_layer *macdrv_metal_layer;
typedef struct macdrv_opaque_view *macdrv_view;
typedef struct macdrv_opaque_window *macdrv_window;
typedef struct macdrv_opaque_window_data *macdrv_window_data;
typedef struct opaque_window_surface *window_surface;
typedef struct opaque_HWND *HWND;
struct macdrv_win_data {
  HWND hwnd;
  macdrv_window cocoa_window;
  macdrv_view cocoa_view;
  macdrv_view client_cocoa_view;
};

struct macdrv_functions_t {
  void (*macdrv_init_display_devices)(BOOL);
  struct macdrv_win_data *(*get_win_data)(HWND hwnd);
  void (*release_win_data)(struct macdrv_win_data *data);
  macdrv_window (*macdrv_get_cocoa_window)(HWND hwnd, BOOL require_on_screen);
  macdrv_metal_device (*macdrv_create_metal_device)(void);
  void (*macdrv_release_metal_device)(macdrv_metal_device d);
  macdrv_metal_view (*macdrv_view_create_metal_view)(macdrv_view v, macdrv_metal_device d);
  macdrv_metal_layer (*macdrv_view_get_metal_layer)(macdrv_metal_view v);
  void (*macdrv_view_release_metal_view)(macdrv_metal_view v);
  void (*on_main_thread)(dispatch_block_t b);
};

static NTSTATUS
_CreateMetalViewFromHWND(void *obj) {
  struct unixcall_create_metal_view_from_hwnd *params = obj;

  struct macdrv_win_data *(*pfn_get_win_data)(HWND hwnd) = NULL;
  void (*pfn_release_win_data)(struct macdrv_win_data *data) = NULL;
  macdrv_metal_view (*pfn_macdrv_view_create_metal_view)(macdrv_view v, macdrv_metal_device d) = NULL;
  macdrv_metal_layer (*pfn_macdrv_view_get_metal_layer)(macdrv_metal_view v) = NULL;

  struct macdrv_functions_t *macdrv_functions;
  if ((macdrv_functions = dlsym(RTLD_DEFAULT, "macdrv_functions"))) {
    pfn_get_win_data = macdrv_functions->get_win_data;
    pfn_release_win_data = macdrv_functions->release_win_data;
    pfn_macdrv_view_create_metal_view = macdrv_functions->macdrv_view_create_metal_view;
    pfn_macdrv_view_get_metal_layer = macdrv_functions->macdrv_view_get_metal_layer;
  } else {
    pfn_get_win_data = dlsym(RTLD_DEFAULT, "get_win_data");
    pfn_release_win_data = dlsym(RTLD_DEFAULT, "release_win_data");
    pfn_macdrv_view_create_metal_view = dlsym(RTLD_DEFAULT, "macdrv_view_create_metal_view");
    pfn_macdrv_view_get_metal_layer = dlsym(RTLD_DEFAULT, "macdrv_view_get_metal_layer");
  }

  if (pfn_get_win_data && pfn_release_win_data && pfn_macdrv_view_create_metal_view &&
      pfn_macdrv_view_get_metal_layer) {
    struct macdrv_win_data *win_data = pfn_get_win_data((HWND)params->hwnd);
    if (!win_data) /* not a window of this process: no view, no layer */
      return STATUS_SUCCESS;
    macdrv_metal_view view =
        pfn_macdrv_view_create_metal_view(win_data->client_cocoa_view, (macdrv_metal_device)params->device);
    params->ret_view = (obj_handle_t)view;
    if (view) {
      params->ret_layer = (obj_handle_t)pfn_macdrv_view_get_metal_layer(view);
      execute_on_main(^{
        dxmt_set_layer_background_black((CAMetalLayer *)params->ret_layer);
      });
    }
    pfn_release_win_data(win_data);
  }

  return STATUS_SUCCESS;
}

/* CoreAnimation stops retiring drawables once a layer is uncomposited (occluded/different Space), so nextDrawable then blocks ~1s/frame unless gated on visibility read via this main-thread-fed atomic. */
@interface D9mtVisibility : NSObject {
@public
  _Atomic uint64_t flags;
  /* main thread only: not retained, valid while the observers are registered */
  NSView *view;
  NSMutableArray *observers; /* @[ centre, token ] each */
}
@end

@implementation D9mtVisibility
- (void)dealloc {
  [observers release];
  [super dealloc];
}
@end

/* Associated with its view, so a new view at a reused address starts afresh. */
static char g_vis_key;
static pthread_mutex_t g_vis_lock = PTHREAD_MUTEX_INITIALIZER;

static void
dxmt_vis_refresh(D9mtVisibility *vis, NSString *why) {
  static struct d9mt_log_limit vis_log;
  uint64_t flags = 0;
  NSView *view = vis->view;
  if (!view) /* released: a notification that was already on its way */
    return;
  NSWindow *win = view.window;
  if (win) {
    if (win.occlusionState & NSWindowOcclusionStateVisible)
      flags |= WMT_VISIBILITY_VISIBLE;
    if (win.isOnActiveSpace)
      flags |= WMT_VISIBILITY_ON_ACTIVE_SPACE;
    if (win.isMiniaturized)
      flags |= WMT_VISIBILITY_MINIATURIZED;
  } else {
    flags = WMT_VISIBILITY_VISIBLE | WMT_VISIBILITY_ON_ACTIVE_SPACE;
  }
  uint64_t old = atomic_exchange(&vis->flags, flags);
  if (old != flags)
    D9MT_DIAG(&vis_log, "visibility 0x%llx -> 0x%llx on %s (window %p visible=%d key=%d main=%d "
              "occlusionState=0x%lx level=%ld screen=%d)",
              (unsigned long long)old, (unsigned long long)flags,
              why ? why.UTF8String : "initial", (void *)win, win ? (int)win.isVisible : -1,
              win ? (int)win.isKeyWindow : -1, win ? (int)win.isMainWindow : -1,
              win ? (unsigned long)win.occlusionState : 0ul, win ? (long)win.level : 0l,
              win.screen != nil);
}

static void
d9mt_vis_observe(D9mtVisibility *vis, NSNotificationCenter *center, NSNotificationName name, id object) {
  id token = [center addObserverForName:name object:object queue:[NSOperationQueue mainQueue]
                             usingBlock:^(NSNotification *n) {
    dxmt_vis_refresh(vis, n.name);
  }];
  [vis->observers addObject:@[ center, token ]];
}

/* Two threads can ask first for the same view: one of them creates its state. */
static D9mtVisibility *
d9mt_vis_of(NSView *view) {
  D9mtVisibility *vis = objc_getAssociatedObject(view, &g_vis_key);
  if (vis)
    return vis;

  pthread_mutex_lock(&g_vis_lock);
  vis = objc_getAssociatedObject(view, &g_vis_key);
  if (!vis) {
    vis = [[[D9mtVisibility alloc] init] autorelease];
    atomic_store(&vis->flags, WMT_VISIBILITY_VISIBLE | WMT_VISIBILITY_ON_ACTIVE_SPACE);
    vis->observers = [[NSMutableArray alloc] init];
    objc_setAssociatedObject(view, &g_vis_key, vis, OBJC_ASSOCIATION_RETAIN);

    dispatch_async(dispatch_get_main_queue(), ^{
      NSWindow *win = view.window;
      NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
      vis->view = view;
      if (win) {
        d9mt_vis_observe(vis, nc, NSWindowDidChangeOcclusionStateNotification, win);
        d9mt_vis_observe(vis, nc, NSWindowDidMiniaturizeNotification, win);
        d9mt_vis_observe(vis, nc, NSWindowDidDeminiaturizeNotification, win);
      }
      d9mt_vis_observe(vis, [[NSWorkspace sharedWorkspace] notificationCenter],
                       NSWorkspaceActiveSpaceDidChangeNotification, nil);

      dxmt_vis_refresh(vis, nil);
    });
  }
  pthread_mutex_unlock(&g_vis_lock);
  return vis;
}

/* Clears the slot, so a view that is handed out again registers anew. The block
 * runs after the one that registered the observers, and the view stays until
 * they are gone. Not a dispatch_sync: the main thread can be waiting for the
 * thread that releases the view. */
static void
d9mt_vis_release(NSView *view) {
  D9mtVisibility *vis = objc_getAssociatedObject(view, &g_vis_key);
  if (!vis)
    return;
  objc_setAssociatedObject(view, &g_vis_key, nil, OBJC_ASSOCIATION_RETAIN);
  [view retain];
  dispatch_async(dispatch_get_main_queue(), ^{
    for (NSArray *observer in vis->observers)
      [(NSNotificationCenter *)observer[0] removeObserver:observer[1]];
    [vis->observers removeAllObjects]; /* their blocks hold vis */
    vis->view = nil;
    [view release];
  });
}

static NTSTATUS
_MetalView_visibility(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  NSView *view = (NSView *)params->handle;

  if (!view) {
    params->ret = WMT_VISIBILITY_VISIBLE | WMT_VISIBILITY_ON_ACTIVE_SPACE;
    return STATUS_SUCCESS;
  }

  d9mt_main_probe();

  params->ret = atomic_load(&d9mt_vis_of(view)->flags);
  atomic_store(&g_vis_last, params->ret);
  return STATUS_SUCCESS;
}

static NTSTATUS
_ReleaseMetalView(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;

  void (*pfn_macdrv_view_release_metal_view)(macdrv_metal_view v) = NULL;

  if (params->handle)
    d9mt_vis_release((NSView *)params->handle);

  struct macdrv_functions_t *macdrv_functions;
  if ((macdrv_functions = dlsym(RTLD_DEFAULT, "macdrv_functions"))) {
    pfn_macdrv_view_release_metal_view = macdrv_functions->macdrv_view_release_metal_view;
  } else {
    pfn_macdrv_view_release_metal_view = dlsym(RTLD_DEFAULT, "macdrv_view_release_metal_view");
  }

  if (pfn_macdrv_view_release_metal_view)
    pfn_macdrv_view_release_metal_view((macdrv_metal_view)params->handle);

  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandEncoder_setLabel(void *args) {
  struct unixcall_generic_obj_obj_noret *params = args;
  [(id<MTLCommandEncoder>)params->handle setLabel:(NSString *)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_setShouldMaximizeConcurrentCompilation(void *args) {
  struct unixcall_generic_obj_uint64_noret *params = args;
  [(id<MTLDevice>)params->handle setShouldMaximizeConcurrentCompilation:(BOOL)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newFence(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newFence];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newEvent(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newEvent];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBuffer_updateContents(void *obj) {
  struct unixcall_mtlbuffer_updatecontents *params = obj;
  memcpy((void *)((char *)[(id<MTLBuffer>)params->buffer contents] + params->offset), params->data.ptr, params->length);
  if ([(id<MTLBuffer>)params->buffer storageMode] == MTLStorageModeManaged)
    [(id<MTLBuffer>)params->buffer didModifyRange:NSMakeRange(params->offset, params->length)];
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTGetOSVersion(void *obj) {
  struct unixcall_get_os_version *params = obj;
  NSOperatingSystemVersion version = [NSProcessInfo processInfo].operatingSystemVersion;
  params->ret_major = version.majorVersion;
  params->ret_minor = version.minorVersion;
  params->ret_patch = version.patchVersion;
  return STATUS_SUCCESS;
}

static NTSTATUS
_DispatchData_alloc_init(void *obj) {
  /* explicit malloc+memcpy, not libdispatch's copy-on-DEFAULT: the latter has produced flaky AGX XPC failures at PSO link time. */
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  void *copy = malloc(params->arg);
  memcpy(copy, (void *)params->handle, params->arg);
  params->ret = (obj_handle_t)dispatch_data_create(
      copy, params->arg, NULL, DISPATCH_DATA_DESTRUCTOR_FREE);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_registryID(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLDevice>)params->handle registryID];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLSharedEvent_waitUntilSignaledValue(void *obj) {
  struct unixcall_mtlsharedevent_waituntilsignaledvalue *params = obj;
  D9MT_WSILOG("waitUntilSignaledValue value=%llu tmo=%llu ENTER (cur=%llu)",
              (unsigned long long)params->value, (unsigned long long)params->timeout_ms,
              (unsigned long long)[(id<MTLSharedEvent>)params->event signaledValue]);
  bool timeout = [(id<MTLSharedEvent>)params->event waitUntilSignaledValue:params->value timeoutMS:params->timeout_ms];
  params->ret_timeout = timeout;
  D9MT_WSILOG("waitUntilSignaledValue value=%llu EXIT signaled=%d",
              (unsigned long long)params->value, (int)timeout);
  return STATUS_SUCCESS;
}

NTSTATUS _WMTSetMetalShaderCachePath(void *obj);

#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

/* The AIR compile thunks and the persistent AIR metallib cache in front of
 * them live in air_cache.c: part of the AIR codegen id (ADR-0006), unlike
 * this file. */
NTSTATUS thunk_D9MTAirVersion(void *args);
NTSTATUS thunk_D9MTAirCompile(void *args);
NTSTATUS thunk_D9MTAirFree(void *args);

static NTSTATUS
_MTLDevice_newMTL4CommandQueue(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newMTL4CommandQueue];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newCommandAllocator(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newCommandAllocator];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newMTL4CommandBuffer(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newCommandBuffer];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newArgumentTable(void *obj) {
  struct unixcall_mtl4_new_from_desc *params = obj;
  const struct WMTArgTableInfo *info = params->info.ptr;
  MTL4ArgumentTableDescriptor *desc = [[MTL4ArgumentTableDescriptor alloc] init];
  desc.maxBufferBindCount = info->max_buffers;
  desc.maxTextureBindCount = info->max_textures;
  desc.maxSamplerStateBindCount = info->max_samplers;
  desc.initializeBindings = info->initialize_bindings ? YES : NO;
  desc.supportAttributeStrides = info->support_attribute_strides ? YES : NO;
  NSError *err = NULL;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->device newArgumentTableWithDescriptor:desc error:&err];
  if (!params->ret)
    fprintf(stderr, "winemetal: newArgumentTable FAILED: %s\n",
            err ? err.localizedDescription.UTF8String : "(no error)");
  [desc release];
  return STATUS_SUCCESS;
}

/* Persistent Metal 4 pipeline archives. Every PSO the d9mt compiler builds
 * (archive hits included) is captured by a pipeline data set serializer and
 * written out as an archive; archives of earlier sessions are passed to every
 * compile as lookupArchives, so PSOs seen in a previous run skip the backend
 * compile. Measured on macOS 27 / Metal 4:
 *  - serializeAsArchiveAndFlushToURL drains the serializer, so each flush
 *    goes to its own file (<unix-time>-<pid>-<seq>.mtl4archive);
 *  - flushing while another thread compiles through the same compiler
 *    crashes, and a flush of 256 PSOs takes 0.5-0.7 s (#11). So there are two
 *    generations, each a compiler with a serializer of its own
 *    (pso_rotation.h): every D9MT_PSO_FLUSH_EVERY new PSOs the builds move to
 *    the other one, and the flush thread writes the retired one once its last
 *    build has ended, then gives it a new pair. An offline prewarm has up to
 *    four such pairs per generation (D9MT_setPsoCompilers), because one
 *    compiler stops scaling near 8 builds at once; each pair writes a file of
 *    its own, and a generation takes that many times more PSOs, so the files
 *    don't get smaller. The compiler the driver
 *    holds has no serializer: it names the device and builds only while
 *    capture is off. The rest is written at exit, at DLL detach (only if
 *    uncontended: see _D9MT_processDetach);
 *  - newArchiveWithURL segfaults on a non-archive file and accepts a
 *    truncated one, so every archive carries a .sum (size + SHA-256) written
 *    after it and is only loaded when that matches; anything else is deleted.
 *  - a process killed inside serializeAsArchiveAndFlushToURL leaves a
 *    <UUID>.metallib next to the URL (macOS 27, #191; Metal's own temporary
 *    by its name, not traced), so a start removes .metallib files older than
 *    600 s with d9mt's own .tmp files.
 * Archives live under <user cache dir>/d9mt/pso/os-<build>-<gpu>-c<identity>-t<T>/
 * (pso-arm64/ for an arm64 bridge, cache_paths.h):
 * the OS build, the GPU, the effective AIR identity's first 8 bytes
 * (d9mt_air_effective_identity: the codegen id or its lineage's identity) and
 * the AIR target term T (d9mtair_air_target), so a new AIR codegen or another
 * AIR target starts a new partition. Other os-* directories (an OS, GPU, AIR
 * codegen or target change, and 0.1.7's os-<build>-<gpu>) are removed: a
 * retention and partition rule, not a correctness one (Metal's archive lookup
 * matches functions by content, so a stale archive can't return a wrong
 * shader, but it would be searched on every miss for up to 8 sessions).
 * A runtime switch that doesn't change the target (D9MT_AIR_INVARIANT)
 * isn't in the partition, and the AIR cache's state
 * (D9MT_AIR_CACHE=0, a failed prepare) doesn't matter: the identity opens no
 * database. A live process holds its partition's lease (<base>/.locks/<leaf>.lock,
 * flock shared); another partition is removed only under its lease taken
 * exclusively, so live instances with different targets or codegens keep each
 * other's. A build without a valid identity (cunknown) removes none. Below the
 * base, d9mt's own file operations go through opened directory fds, never
 * follow a link and never block on a non-regular entry: a linked partition is
 * refused, a linked stale entry is unlinked itself, a FIFO is rejected and
 * removed. Metal's two calls take a pathname, though (the serializer's output
 * and newArchiveWithURL), resolved again at each call.
 * Threat model: the cache lives in the user's own private cache folder.
 * Confinement holds against pre-existing links and stale or malformed
 * entries. Races against a same-user process actively renaming the cache
 * folder or swapping files between d9mt's check and Metal's open are out of
 * scope: such a process can already read and write everything d9mt can, so
 * it isn't a boundary d9mt defends. The newest
 * D9MT_PSO_KEEP_SESSIONS sessions are kept (a session's files hold every PSO
 * it used, hits included).
 *   D9MT_PSO_ARCHIVE=0             disable (no lookup, no capture)
 *   D9MT_PSO_ARCHIVE_DIR=<unix dir> base directory override (0 = disable)
 *   D9MT_PSO_FLUSH_EVERY=<n>        PSOs per flush (default 256; tests) */
#define D9MT_PSO_KEEP_SESSIONS 8u
#define D9MT_PSO_MAX_ARCHIVES  256u
#define D9MT_PSO_FLUSH_DEFAULT 256u

static MTL4CompilerTaskOptions          *g_pso_task_options;
static NSString                         *g_pso_dir;      /* the partition's real path (F_GETPATH) */
static int                               g_pso_dir_fd = -1; /* the partition, opened no-follow */
static NSString                         *g_pso_session;
static unsigned                          g_pso_seq;
static bool                              g_pso_health;
static _Atomic unsigned                  g_pso_backed, g_pso_miss;
static unsigned                          g_pso_flushed, g_pso_failed, g_pso_serialized;
static unsigned long long                g_pso_write_ns;
/* Setup runs under a lock and a synchronous flush waits for the write in progress, so neither may
 * block on a planted FIFO. */

/* "<size> <sha256>" of a regular file in the partition; nil if it isn't one. */
static NSString *
pso_sum_text(int dirfd, NSString *name) {
  const int fd = openat(dirfd, name.fileSystemRepresentation,
                        O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return nil;
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
    close(fd);
    return nil;
  }
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  unsigned char buf[65536];
  unsigned long long total = 0u;
  ssize_t n;
  while ((n = read(fd, buf, sizeof(buf))) > 0) {
    CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
    total += (unsigned long long)n;
  }
  close(fd);
  if (n < 0)
    return nil;
  unsigned char h[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256_Final(h, &ctx);
  NSMutableString *s = [NSMutableString stringWithFormat:@"%llu ", total];
  for (unsigned i = 0u; i < sizeof(h); i++)
    [s appendFormat:@"%02x", h[i]];
  return s;
}

static enum pso_outcome
pso_archive_valid(int dirfd, NSString *name) {
  NSString *sumName = [name stringByAppendingString:@".sum"];
  char buf[160];
  if (!pso_read_sum(dirfd, sumName.fileSystemRepresentation, buf, sizeof(buf)))
    return PSO_BAD_SUM;
  NSString *want = [NSString stringWithUTF8String:buf];
  NSString *have = pso_sum_text(dirfd, name);
  bool verified = want && have && [have isEqualToString:want];
  return pso_sum_outcome(verified, buf, have.UTF8String);
}

static void
pso_remove_archive(int dirfd, NSString *name) {
  unlinkat(dirfd, name.fileSystemRepresentation, 0);
  unlinkat(dirfd, [name stringByAppendingString:@".sum"].fileSystemRepresentation, 0);
}

static bool
pso_new_pair(id<MTLDevice> device, struct pso_pair *pair) {
  MTL4PipelineDataSetSerializerDescriptor *sd = [[MTL4PipelineDataSetSerializerDescriptor alloc] init];
  sd.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
  MTL4CompilerDescriptor *cd = [[MTL4CompilerDescriptor alloc] init];
  pair->serializer = [device newPipelineDataSetSerializerWithDescriptor:sd];
  cd.pipelineDataSetSerializer = pair->serializer;
  pair->compiler = pair->serializer ? [device newCompilerWithDescriptor:cd error:nil] : nil;
  [cd release];
  [sd release];
  return pair->compiler != nil;
}

static void
pso_free_pair(struct pso_pair pair) {
  [pair.compiler release];
  [pair.serializer release];
}

/* Caller owns the retired generation (pso_rotation.h). */
static enum exit_flush
pso_write_archive(id<MTL4PipelineDataSetSerializer> serializer) {
  const int dfd = g_pso_dir_fd;
  NSString *name = [NSString stringWithFormat:@"%@-%04u.mtl4archive", g_pso_session, g_pso_seq++];
  NSString *tmp = [name stringByAppendingString:@".tmp"];
  NSString *sumName = [name stringByAppendingString:@".sum"];
  NSString *sumTmp = [name stringByAppendingString:@".sum.tmp"];
  /* A leftover entry under this session's temporary names (not ours: names carry pid and seq) is
   * removed first, so neither Metal nor the sum writer opens it. */
  unlinkat(dfd, tmp.fileSystemRepresentation, 0);
  unlinkat(dfd, sumTmp.fileSystemRepresentation, 0);
  NSError *err = nil;
  if (![serializer serializeAsArchiveAndFlushToURL:
        [NSURL fileURLWithPath:[g_pso_dir stringByAppendingPathComponent:tmp]] error:&err]) {
    if (!g_pso_health)
      fprintf(stderr, "d9mt: PSO archive flush failed: %s\n",
              err ? err.localizedDescription.UTF8String : "(no error)");
    unlinkat(dfd, tmp.fileSystemRepresentation, 0);
    return EXIT_FAILED;
  }
  NSData *sumData = [pso_sum_text(dfd, tmp) dataUsingEncoding:NSUTF8StringEncoding];
  bool ok = false;
  if (sumData) {
    const int sfd = openat(dfd, sumTmp.fileSystemRepresentation,
                           O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (sfd >= 0) {
      ok = write(sfd, sumData.bytes, sumData.length) == (ssize_t)sumData.length;
      ok = !close(sfd) && ok;
    }
  }
  if (!ok
   || renameat(dfd, tmp.fileSystemRepresentation, dfd, name.fileSystemRepresentation)
   || renameat(dfd, sumTmp.fileSystemRepresentation, dfd, sumName.fileSystemRepresentation)) {
    unlinkat(dfd, tmp.fileSystemRepresentation, 0);
    unlinkat(dfd, sumTmp.fileSystemRepresentation, 0);
    pso_remove_archive(dfd, name);
    if (!g_pso_health)
      fprintf(stderr, "d9mt: PSO archive write failed (%s/%s)\n", g_pso_dir.UTF8String, name.UTF8String);
    return EXIT_FAILED;
  }
  return EXIT_COMPLETED;
}

static void
pso_report_writer(const char *event, unsigned pending) {
  fprintf(stderr, "d9mt: PSO_HEALTH event=%s flushes=%u failed=%u coalesced=%u serialized=%u pending=%u "
                  "writer_wait_ns=%llu write_ns=%llu archive_backed=%u miss=%u\n",
          event, g_pso_flushed, g_pso_failed, pso_rotation_coalesced(&g_pso_rotation), g_pso_serialized,
          pending, (unsigned long long)g_pso_rotation.wait_ns, g_pso_write_ns,
          atomic_load(&g_pso_backed), atomic_load(&g_pso_miss));
}

static enum exit_flush
pso_flush_generation(unsigned generation) {
  enum exit_flush result = EXIT_SKIPPED;
  unsigned pending = pso_rotation_pending(&g_pso_rotation);
  for (unsigned i = 0u; i < g_pso_rotation.compilers; i++) {
    const unsigned builds = g_pso_rotation.builds[generation][i];
    if (!builds)
      continue;
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    enum exit_flush written;
    @autoreleasepool {
      written = pso_write_archive(g_pso_pair[generation][i].serializer);
    }
    g_pso_write_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    if (written == EXIT_COMPLETED) {
      g_pso_flushed++;
      g_pso_serialized += builds;
    } else {
      g_pso_failed++;
    }
    if (result != EXIT_FAILED)
      result = written;
    pending -= builds;
    if (g_pso_health)
      pso_report_writer("flush", pending);
  }
  return result;
}

/* Keeps the old pair if Metal makes no new one: a written serializer is empty. */
static void
pso_renew_pairs(unsigned generation) {
  for (unsigned i = 0u; i < g_pso_rotation.compilers; i++) {
    if (!g_pso_rotation.builds[generation][i])
      continue;
    struct pso_pair fresh, old = g_pso_pair[generation][i];
    const bool made = pso_new_pair(g_pso_device, &fresh);
    if (made)
      g_pso_pair[generation][i] = fresh;
    pso_free_pair(made ? old : fresh);
  }
}

static void *
pso_flush_thread(void *arg) {
  (void)arg;
  pthread_setname_np("d9mt-pso-flush");
  int generation;
  while ((generation = pso_rotation_next(&g_pso_rotation)) >= 0) {
    @autoreleasepool {
      pso_flush_generation((unsigned)generation);
      pso_renew_pairs((unsigned)generation);
    }
    pso_rotation_finish(&g_pso_rotation);
  }
  return NULL;
}

#define D9MT_PSO_EXIT_WAIT_NS (5000000000ull)

static enum exit_flush
pso_flush_uncontended(void) {
  const int generation = pso_rotation_claim_exit(&g_pso_rotation, D9MT_PSO_EXIT_WAIT_NS);
  if (generation < 0)
    return EXIT_BUSY;
  if (g_pso_health)
    pso_report_writer("exit_tail", pso_rotation_pending(&g_pso_rotation));
  enum exit_flush result;
  @autoreleasepool {
    result = pso_flush_generation((unsigned)generation);
  }
  pso_rotation_finish(&g_pso_rotation);
  return result;
}

static _Atomic bool g_pso_exit_tried;  /* _D9MT_processDetach ran: no flush from atexit */

static void
pso_flush_atexit(void) {
  if (!atomic_load(&g_pso_exit_tried))
    pso_flush_uncontended();
}

static NSString *
pso_sanitize(NSString *s) {
  char out[49];
  NSUInteger n = 0u;
  for (; n < s.length && n < 48u; n++) {
    const unichar c = [s characterAtIndex:n];
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.';
    out[n] = ok ? (char)c : '_';
  }
  out[n] = '\0';
  return [NSString stringWithUTF8String:out];
}

extern uint32_t d9mtair_air_target(void);

static void
pso_archive_init(id<MTLDevice> device) {
  const bool health = pso_health_enabled(getenv("D9MT_PSO_HEALTH"));
  const char *off = getenv("D9MT_PSO_ARCHIVE");
  if (off && (!*off || !strcmp(off, "0")))
    return;
  const char *env = getenv("D9MT_PSO_ARCHIVE_DIR");
  if (env && (!*env || !strcmp(env, "0")))
    return;
  const char *every = getenv("D9MT_PSO_FLUSH_EVERY");
  g_pso_rotation.flush_every = (every && atoi(every) > 0 ? (unsigned)atoi(every) : D9MT_PSO_FLUSH_DEFAULT)
                             * g_pso_rotation.compilers;

  NSString *base;
  if (env) {
    base = [NSString stringWithUTF8String:env];
  } else {
    char buf[PATH_MAX];
    if (!confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf)))
      return;
    base = [[NSString stringWithUTF8String:buf] stringByAppendingPathComponent:@D9MT_PSO_ARCHIVE_DEFAULT];
  }
  if (!base)
    return;

  char osbuild[64] = "unknown";
  size_t oslen = sizeof(osbuild);
  if (sysctlbyname("kern.osversion", osbuild, &oslen, NULL, 0))
    strcpy(osbuild, "unknown");
  /* the AIR partition: c<the effective AIR identity's first 8 bytes>-t<T>;
   * cunknown for a build without a well-formed codegen id (its AIR cache is
   * off; its archives still work, by content, but it removes no other
   * partition: nothing says a valid codegen's archives are stale) */
  uint8_t ident[16];
  const struct d9mt_air_lineage *lineage;
  char cpart[2u * 8u + 1u] = "unknown";
  const bool haveIdentity = d9mt_air_effective_identity(ident, &lineage);
  if (haveIdentity) {
    for (unsigned i = 0u; i < 8u; i++)
      snprintf(cpart + 2u * i, 3u, "%02x", ident[i]);
  }
  NSString *leaf = [NSString stringWithFormat:@"os-%@-%@-c%s-t%x",
    pso_sanitize([NSString stringWithUTF8String:osbuild] ?: @"unknown"),
    pso_sanitize(device.name ?: @"gpu"), cpart, d9mtair_air_target()];
  NSString *dir = [base stringByAppendingPathComponent:leaf];
  struct pso_inventory counts;
  struct pso_inventory *inventory = health ? &counts : NULL;
  if (inventory) {
    memset(inventory, 0, sizeof(*inventory));
    fprintf(stderr, "d9mt: PSO_HEALTH partition=%s\n", leaf.UTF8String);
  }

  /* The base may be a link (a user's D9MT_PSO_ARCHIVE_DIR); below it, every step goes through
   * opened directory fds. */
  NSFileManager *fm = [NSFileManager defaultManager];
  [fm createDirectoryAtPath:base withIntermediateDirectories:YES attributes:nil error:nil];
  const int basefd = open(base.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_NONBLOCK | O_CLOEXEC);
  if (basefd < 0) {
    fprintf(stderr, "d9mt: PSO archives disabled (cannot open %s)\n", inventory ? "base" : base.UTF8String);
    return;
  }
  /* The lock files are never deleted: one deleted and created again would split a partition's lease
   * in two. A bridge from before the leases (0.1.7) takes none, so its partition can't be
   * protected. */
  mkdirat(basefd, ".locks", 0755);
  const int locksfd = openat(basefd, ".locks", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  const int lease = locksfd >= 0
    ? openat(locksfd, [leaf stringByAppendingString:@".lock"].fileSystemRepresentation,
             O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644) : -1;
  struct stat lst;
  bool leased = false;
  if (lease >= 0 && !fstat(lease, &lst) && S_ISREG(lst.st_mode)) {
    /* only contention is retried: a sweeper holds it exclusively while it removes a stale
     * copy; any other flock error is permanent */
    for (unsigned i = 0u; i < 300u; i++) {
      if (!flock(lease, LOCK_SH | LOCK_NB)) {
        leased = true;
        break;
      }
      if (errno != EWOULDBLOCK)
        break;
      usleep(10000);
    }
  }
  if (!leased) {
    fprintf(stderr, "d9mt: PSO archives disabled (no lease on %s)\n", leaf.UTF8String);
    if (lease >= 0)
      close(lease);
    if (locksfd >= 0)
      close(locksfd);
    close(basefd);
    return;
  }
  /* The partition itself: a plain directory, never a link (O_NOFOLLOW). */
  mkdirat(basefd, leaf.fileSystemRepresentation, 0755);
  const int dirfd = openat(basefd, leaf.fileSystemRepresentation,
                           O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  char realdir[MAXPATHLEN];
  if (dirfd < 0 || fcntl(dirfd, F_GETPATH, realdir) == -1) {
    fprintf(stderr, "d9mt: PSO archives disabled (%s is not a plain directory)\n",
            inventory ? leaf.UTF8String : dir.UTF8String);
    if (dirfd >= 0)
      close(dirfd);
    close(lease);
    close(locksfd);
    close(basefd);
    return;
  }
  dir = [NSString stringWithUTF8String:realdir] ?: dir;
  g_pso_health = health;

  /* The other partitions: removed when their lease is free, entry by entry without following
   * links (a stale entry that is a link is unlinked itself). Not without a valid identity. */
  if (haveIdentity || inventory) {
    const int lfd = dup(basefd);
    DIR *d = lfd >= 0 ? fdopendir(lfd) : NULL;
    NSMutableArray<NSString *> *stale = [NSMutableArray array];
    struct dirent *e;
    while (d && (e = readdir(d))) {
      NSString *name = [NSString stringWithUTF8String:e->d_name];
      if (name && [name hasPrefix:@"os-"] && ![name isEqualToString:leaf])
        [stale addObject:name];
    }
    if (d)
      closedir(d);
    else if (lfd >= 0)
      close(lfd);
    for (NSString *name in stale) {
      if (!haveIdentity) {
        pso_count_partition(inventory, basefd, name.fileSystemRepresentation, PSO_MISMATCH_KEPT);
        continue;
      }
      const int other = openat(locksfd, [name stringByAppendingString:@".lock"].fileSystemRepresentation,
                               O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644);
      struct stat ost;
      bool sweep = other >= 0 && !fstat(other, &ost) && S_ISREG(ost.st_mode) && !flock(other, LOCK_EX | LOCK_NB);
      if (inventory)
        pso_count_partition(inventory, basefd, name.fileSystemRepresentation,
                            sweep ? PSO_MISMATCH_PRUNED : PSO_MISMATCH_LEASE);
      if (other < 0)
        continue;
      if (sweep)
        metal_cache_remove_at(basefd, name.fileSystemRepresentation, 0u);
      close(other);  /* releases the lock; the lock file stays */
    }
  }
  close(locksfd);
  close(basefd);

  /* Collect archives, drop leftovers of interrupted writes (d9mt's .tmp, Metal's .metallib) and
   * orphans. */
  NSMutableArray<NSString *> *names = [NSMutableArray array];
  const time_t now = time(NULL);
  {
    const int lfd = dup(dirfd);
    DIR *d = lfd >= 0 ? fdopendir(lfd) : NULL;
    NSMutableArray<NSString *> *all = [NSMutableArray array];
    struct dirent *e;
    while (d && (e = readdir(d))) {
      NSString *name = [NSString stringWithUTF8String:e->d_name];
      if (name && strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
        [all addObject:name];
    }
    if (d)
      closedir(d);
    else if (lfd >= 0)
      close(lfd);
    for (NSString *name in all) {
      struct stat st;
      if ([name hasSuffix:@".mtl4archive"]) {
        [names addObject:name];
      } else if ([name hasSuffix:@".tmp"] || [name hasSuffix:@".metallib"]) {
        if (!fstatat(dirfd, name.fileSystemRepresentation, &st, AT_SYMLINK_NOFOLLOW) && now - st.st_mtime > 600)
          unlinkat(dirfd, name.fileSystemRepresentation, 0);
      } else if ([name hasSuffix:@".mtl4archive.sum"]) {
        if (fstatat(dirfd, [name stringByDeletingPathExtension].fileSystemRepresentation, &st, AT_SYMLINK_NOFOLLOW))
          unlinkat(dirfd, name.fileSystemRepresentation, 0);
      }
    }
  }
  /* "<unix-time>-<pid>-<seq>": lexical order == age; newest first. */
  [names sortUsingComparator:^NSComparisonResult(NSString *a, NSString *b) { return [b compare:a]; }];

  NSMutableArray *archives = [NSMutableArray array];
  NSMutableSet<NSString *> *sessions = [NSMutableSet set];
  for (NSString *name in names) {
    NSString *path = [dir stringByAppendingPathComponent:name];
    NSArray<NSString *> *parts = [name componentsSeparatedByString:@"-"];
    NSString *session = parts.count >= 3u ? [NSString stringWithFormat:@"%@-%@", parts[0], parts[1]] : nil;
    if (session && ![sessions containsObject:session] && sessions.count < D9MT_PSO_KEEP_SESSIONS)
      [sessions addObject:session];
    enum pso_outcome result = pso_candidate(session != nil, session && [sessions containsObject:session],
                                            archives.count >= D9MT_PSO_MAX_ARCHIVES);
    if (result == PSO_LOADED)
      result = pso_archive_valid(dirfd, name);
    if (result != PSO_LOADED) {
      if (inventory)
        pso_count_file(inventory, dirfd, name.fileSystemRepresentation, result);
      pso_remove_archive(dirfd, name);
      continue;
    }
    NSError *err = nil;
    id<MTL4Archive> a = [device newArchiveWithURL:[NSURL fileURLWithPath:path] error:&err];
    if (inventory)
      pso_count_file(inventory, dirfd, name.fileSystemRepresentation, a ? PSO_LOADED : PSO_METAL_REJECTED);
    if (a) {
      [archives addObject:a];
      [a release];
    } else {
      if (!inventory)
        fprintf(stderr, "d9mt: dropping PSO archive %s: %s\n", name.UTF8String,
                err ? err.localizedDescription.UTF8String : "(no error)");
      pso_remove_archive(dirfd, name);
    }
  }
  if (inventory) {
    static const char *const reason[] = {
      "loaded", "mismatch_pruned", "mismatch_lease", "mismatch_kept",
      "retention", "bad_sum", "malformed", "metal_rejected"
    };
    fprintf(stderr, "d9mt: PSO_HEALTH discovered=%u/%llu rejected=%u/%llu scan_errors=%u\n",
            counts.discovered.files, counts.discovered.bytes,
            counts.discovered.files - counts.by_reason[PSO_LOADED].files,
            counts.discovered.bytes - counts.by_reason[PSO_LOADED].bytes, counts.scan_errors);
    for (unsigned i = 0; i < PSO_OUTCOMES; i++)
      if (i == PSO_LOADED || counts.by_reason[i].files)
        fprintf(stderr, "d9mt: PSO_HEALTH %s=%u/%llu\n", reason[i],
                counts.by_reason[i].files, counts.by_reason[i].bytes);
  }
  if (archives.count) {
    g_pso_task_options = [[MTL4CompilerTaskOptions alloc] init];
    g_pso_task_options.lookupArchives = archives;
  }

  /* the partition's lease (lease) stays open, and so held, for the life of the process (lookup and
   * capture) */
  pthread_t thread;
  bool made = true;
  for (unsigned i = 0u; made && i < 2u * g_pso_rotation.compilers; i++)
    made = pso_new_pair(device, &g_pso_pair[i % 2u][i / 2u]);
  if (made && !pthread_create(&thread, NULL, pso_flush_thread, NULL)) {
    pthread_detach(thread);
    g_pso_dir = [dir retain];
    g_pso_dir_fd = dirfd;
    g_pso_session = [[NSString stringWithFormat:@"%010llu-%d", (unsigned long long)now, (int)getpid()] retain];
    g_pso_device = [device retain];
  } else {
    for (unsigned i = 0u; i < 2u * g_pso_rotation.compilers; i++)
      pso_free_pair(g_pso_pair[i % 2u][i / 2u]);
    close(dirfd);
  }
  if (g_pso_device || g_pso_health)
    atexit(pso_flush_atexit);
  fprintf(stderr, "d9mt: PSO archives: %lu loaded from %s, capture %s (flush every %u)%s\n",
          (unsigned long)archives.count, inventory ? leaf.UTF8String : dir.UTF8String, g_pso_device ? "on" : "off",
          g_pso_rotation.flush_every, haveIdentity ? "" : " (no AIR identity: other partitions kept)");
}

static pthread_mutex_t g_pso_setup_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool            g_pso_setup_done;

static void
pso_archive_setup(id<MTLDevice> device) {
  pthread_mutex_lock(&g_pso_setup_mutex);
  if (!g_pso_setup_done) {
    g_pso_setup_done = true;
    @autoreleasepool {
      pso_archive_init(device);
    }
  }
  pthread_mutex_unlock(&g_pso_setup_mutex);
}

static NTSTATUS
_D9MT_setPsoCompilers(void *obj) {
  const struct unixcall_pso_compilers *params = obj;
  pthread_mutex_lock(&g_pso_setup_mutex);
  if (!g_pso_setup_done && params->count >= 1u && params->count <= PSO_ROTATION_MAX_COMPILERS)
    g_pso_rotation.compilers = (unsigned)params->count;
  pthread_mutex_unlock(&g_pso_setup_mutex);
  return STATUS_SUCCESS;
}

/* Writes the archive's rest and reads back every archive of this session: one that an earlier
 * flush lost is missing here. */
static bool
pso_flush_verified(void) {
  if (!g_pso_device)
    return false;
  const unsigned generation = pso_rotation_claim(&g_pso_rotation);
  const enum exit_flush result = pso_flush_generation(generation);
  pso_renew_pairs(generation);
  bool ok = result != EXIT_FAILED;
  for (unsigned seq = 0u; ok && seq < g_pso_seq; seq++)
    ok = pso_archive_valid(g_pso_dir_fd,
      [NSString stringWithFormat:@"%@-%04u.mtl4archive", g_pso_session, seq]) == PSO_LOADED;
  pso_rotation_finish(&g_pso_rotation);
  return ok;
}

/* The file and the table air_cache_init() (air_cache.c) opens. A session whose cache it had to
 * turn off usually has no such table. */
static bool
air_cache_flush(void) {
  const char *env = getenv("D9MT_AIR_CACHE");
  uint8_t ident[16];
  const struct d9mt_air_lineage *lineage;
  if ((env && (!*env || !strcmp(env, "0"))) || !d9mt_air_effective_identity(ident, &lineage))
    return false;
  uint64_t version;
  memcpy(&version, ident, sizeof(version));
  version = (version ^ ((uint64_t)D9MT_AIR_ABI_VERSION << 56) ^ ((uint64_t)d9mtair_air_target() << 24))
            & 0x7fffffffffffffffull;
  NSString *path = env ? [NSString stringWithUTF8String:env] : @D9MT_AIR_CACHE_DEFAULT;
  if (path && ![path hasPrefix:@"/"]) {
    char buf[PATH_MAX];
    if (!confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf)))
      return false;
    path = [[NSString stringWithUTF8String:buf] stringByAppendingPathComponent:path];
  }
  return path && air_checkpoint(path.fileSystemRepresentation, version);
}

static NTSTATUS
_D9MT_flushCaches(void *obj) {
  struct unixcall_flush_caches *params = obj;
  params->flushed = (pso_flush_verified() ? D9MTFlushedPsoArchive : 0)
                  | (air_cache_flush() ? D9MTFlushedAirCache : 0);
  return STATUS_SUCCESS;
}

static NTSTATUS
_D9MT_powerState(void *obj) {
  struct unixcall_power_state *params = obj;
  NSProcessInfo *info = NSProcessInfo.processInfo;
  params->state = ((uint64_t)info.thermalState & D9MTPowerThermalMask)
                | (info.lowPowerModeEnabled ? D9MTPowerLowPowerMode : 0);
  return STATUS_SUCCESS;
}

/* The exit flush (#191, #164): bridge/main.c calls it at DLL_PROCESS_DETACH of the process's
 * exit. In Wine's ExitProcess that comes after the process's other Windows threads were
 * terminated and before its last one ends; about 0.5 s after that, wineserver kills the process
 * (SIGKILL) while its atexit handlers run, so an archive flushed only from atexit was lost and
 * left Metal's temporary file behind. The flush runs on a thread of its own, and the detach waits
 * for it at most D9MT_PSO_EXIT_WAIT_NS: a thread terminated inside Metal may hold a lock the
 * flush needs, and the process must still exit. It lets the flush thread end its write first; a
 * terminated thread's unfinished build keeps its generation, and then nothing more is written. A
 * flush still running then ends with the process, and the next start removes what it left. The
 * atexit flush stays for a process that ends without DLL detach (TerminateProcess of itself, or no
 * Wine); once this one was tried it does nothing, so the exit stays bounded even when this flush
 * didn't start or didn't finish.
 * Nothing is printed on a timeout: a terminated thread may hold stderr's lock. */
static pthread_mutex_t g_pso_exit_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_pso_exit_cond = PTHREAD_COND_INITIALIZER;
static bool            g_pso_exit_done;

static struct exit_trace g_exit_trace;

static inline void exit_mark(const char *event) {
  if (g_exit_trace.lines)
    exit_record(&g_exit_trace, clock_gettime_nsec_np(CLOCK_UPTIME_RAW),
                getpid(), pthread_mach_thread_np(pthread_self()), event);
}

static inline void exit_archive(enum exit_flush result) {
  exit_mark(exit_flush_result(result));
}

static NTSTATUS
_D9MT_exitTrace(void *obj) {
  if (!obj) {
    char path[] = "/tmp/d9mt-exit-XXXXXX";
    if (exit_trace_open(&g_exit_trace, path))
      return STATUS_UNSUCCESSFUL;
    exit_mark("dll-attach");
  } else {
    exit_mark(obj);
  }
  return STATUS_SUCCESS;
}

static void *
pso_exit_flush_thread(void *arg) {
  (void)arg;
  pthread_setname_np("d9mt-pso-exit");
  exit_archive(pso_flush_uncontended());
  pthread_mutex_lock(&g_pso_exit_mutex);
  g_pso_exit_done = true;
  pthread_cond_signal(&g_pso_exit_cond);
  pthread_mutex_unlock(&g_pso_exit_mutex);
  return NULL;
}

static void
pso_exit_wait(void) {
  if (!g_pso_device && !g_pso_health) {
    exit_archive(EXIT_DISABLED);
    return;
  }
  atomic_store(&g_pso_exit_tried, true);
  if (!pso_rotation_pending(&g_pso_rotation) && !g_pso_health) {
    exit_archive(EXIT_EMPTY);
    return;
  }
  pthread_t thread;
  exit_archive(EXIT_ATTEMPTED);
  if (pthread_create(&thread, NULL, pso_exit_flush_thread, NULL)) {
    exit_archive(EXIT_START_FAILED);
    return;
  }
  pthread_detach(thread);
  const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + D9MT_PSO_EXIT_WAIT_NS;
  pthread_mutex_lock(&g_pso_exit_mutex);
  while (!g_pso_exit_done) {
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now >= end)
      break;
    const struct timespec ts = { (time_t)((end - now) / 1000000000ull), (long)((end - now) % 1000000000ull) };
    pthread_cond_timedwait_relative_np(&g_pso_exit_cond, &g_pso_exit_mutex, &ts);
  }
  bool done = g_pso_exit_done;
  pthread_mutex_unlock(&g_pso_exit_mutex);
  exit_archive(done ? EXIT_DONE : EXIT_TIMEOUT);
}

static NTSTATUS
_D9MT_processDetach(void *obj) {
  (void)obj;
  exit_mark("unix-detach enter");
  pso_exit_wait();
  exit_mark("unix-detach leave");
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newMTL4Compiler(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  MTL4CompilerDescriptor *desc = [[MTL4CompilerDescriptor alloc] init];
  pso_archive_setup((id<MTLDevice>)params->handle);
  NSError *err = NULL;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newCompilerWithDescriptor:desc error:&err];
  if (!params->ret)
    fprintf(stderr, "winemetal: newMTL4Compiler FAILED: %s\n",
            err ? err.localizedDescription.UTF8String : "(no error)");
  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newResidencySet(void *obj) {
  struct unixcall_mtl4_new_from_desc *params = obj;
  const struct WMTResidencySetInfo *info = params->info.ptr;
  MTLResidencySetDescriptor *desc = [[MTLResidencySetDescriptor alloc] init];
  desc.initialCapacity = info->initial_capacity;
  NSError *err = NULL;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->device newResidencySetWithDescriptor:desc error:&err];
  if (!params->ret)
    fprintf(stderr, "winemetal: newResidencySet FAILED: %s\n",
            err ? err.localizedDescription.UTF8String : "(no error)");
  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandAllocator_reset(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(id<MTL4CommandAllocator>)params->handle reset];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandBuffer_beginCommandBuffer(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  [(id<MTL4CommandBuffer>)params->handle beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandBuffer_endCommandBuffer(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(id<MTL4CommandBuffer>)params->handle endCommandBuffer];
  return STATUS_SUCCESS;
}

/* A failed commit's own error as a "D9MT-GPU-ERROR" line in wine.log. macOS's unified log has it
 * only as "IOGPUMetalError: <private>", so a player's GPU fault couldn't be named (a page fault, a
 * timeout, an invalid resource). Metal 4 reports it through MTL4CommitFeedback, in
 * MTLCommandBufferErrorDomain or MTL4CommandQueueErrorDomain (both named); it has no
 * MTLCommandBufferErrorOption, so the encoders' execution status is in the line only when Metal
 * puts MTLCommandBufferEncoderInfoErrorKey into the error's userInfo: each encoder that faulted or
 * was affected, by its index in recorded order (and label, if it has one). The other userInfo
 * keys are named, so whatever Metal adds shows up. The handler block is built once; the options
 * object is made per commit: Metal runs a reused MTL4CommitOptions' handlers for its first commit
 * only (measured 2026-10-24: 10 commits with one shared options object, 1 call; with one each,
 * 10). The feedback names no commit, so the line gives the GPU times, the host time now (the same
 * clock) and the commits so far. One line per failed commit, through the diagnostic limit (30 per
 * 10 s, then a count of the suppressed): a dead queue fails every later commit.
 *   D9MT_COMMIT_FEEDBACK_TEST=n  tests only: every commit's feedback reads as error n, with one
 *                                faulted and one affected encoder in its userInfo; q<n>: error n of
 *                                MTL4CommandQueueErrorDomain (named with a "queue " prefix) */
static _Atomic unsigned long g_commits;
static struct d9mt_log_limit g_gpu_error_log;

static const char *
gpu_error_name(long code) {
  switch (code) {
  case MTLCommandBufferErrorInternal: return "Internal";
  case MTLCommandBufferErrorTimeout: return "Timeout";
  case MTLCommandBufferErrorPageFault: return "PageFault";
  case MTLCommandBufferErrorAccessRevoked: return "AccessRevoked";
  case MTLCommandBufferErrorNotPermitted: return "NotPermitted";
  case MTLCommandBufferErrorOutOfMemory: return "OutOfMemory";
  case MTLCommandBufferErrorInvalidResource: return "InvalidResource";
  case MTLCommandBufferErrorMemoryless: return "Memoryless";
  case MTLCommandBufferErrorStackOverflow: return "StackOverflow";
  default: return "unknown";
  }
}

static const char *
queue_error_name(long code) {
  switch (code) {
  case MTL4CommandQueueErrorTimeout: return "Timeout";
  case MTL4CommandQueueErrorNotPermitted: return "NotPermitted";
  case MTL4CommandQueueErrorOutOfMemory: return "OutOfMemory";
  case 4: return "DeviceRemoved";
  case MTL4CommandQueueErrorAccessRevoked: return "AccessRevoked";
  case MTL4CommandQueueErrorInternal: return "Internal";
  default: return "unknown";
  }
}

static const char *
encoder_state_name(MTLCommandEncoderErrorState state) {
  switch (state) {
  case MTLCommandEncoderErrorStateCompleted: return "completed";
  case MTLCommandEncoderErrorStateAffected: return "affected";
  case MTLCommandEncoderErrorStatePending: return "pending";
  case MTLCommandEncoderErrorStateFaulted: return "faulted";
  default: return "unknown";
  }
}

/* D9MT_COMMIT_FEEDBACK_TEST's encoders (never in a real error) */
@interface D9mtTestEncoderInfo : NSObject <MTLCommandBufferEncoderInfo>
@property (readwrite, nonatomic, retain) NSString *label;
@property (readwrite, nonatomic, retain) NSArray<NSString *> *debugSignposts;
@property (readwrite, nonatomic) MTLCommandEncoderErrorState errorState;
@end
@implementation D9mtTestEncoderInfo
@synthesize label, debugSignposts, errorState;
- (void)dealloc {
  [label release];
  [debugSignposts release];
  [super dealloc];
}
@end

static NSError *
commit_feedback_test_error(long code, BOOL queue) {
  D9mtTestEncoderInfo *done = [[D9mtTestEncoderInfo new] autorelease];
  done.errorState = MTLCommandEncoderErrorStateCompleted;
  D9mtTestEncoderInfo *bad = [[D9mtTestEncoderInfo new] autorelease];
  bad.label = @"test";
  bad.errorState = MTLCommandEncoderErrorStateFaulted;
  D9mtTestEncoderInfo *after = [[D9mtTestEncoderInfo new] autorelease];
  after.errorState = MTLCommandEncoderErrorStateAffected;
  return [NSError errorWithDomain:queue ? MTL4CommandQueueErrorDomain : MTLCommandBufferErrorDomain code:code
                         userInfo:@{ NSLocalizedDescriptionKey: @"(test)",
                                     MTLCommandBufferEncoderInfoErrorKey: @[ done, bad, after ],
                                     @"D9mtTestKey": @1 }];
}

/* " encoders=3 #1 faulted 'label' #2 affected" (only the ones that didn't complete, at most 8),
 * then " userInfo=<other keys>" */
/* appends to buf (size bytes, always terminated); a full buffer drops the rest */
static void __attribute__((format(printf, 4, 5)))
gpu_error_append(char *buf, size_t size, size_t *used, const char *fmt, ...) {
  if (*used + 1 >= size)
    return;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf + *used, size - *used, fmt, ap);
  va_end(ap);
  if (n > 0)
    *used = *used + (size_t)n < size ? *used + (size_t)n : size - 1;
}

static void
gpu_error_details(NSError *err, char *buf, size_t size) {
  size_t used = 0;
  buf[0] = '\0';
  id infos = err.userInfo[MTLCommandBufferEncoderInfoErrorKey];
  if ([infos isKindOfClass:[NSArray class]]) {
    NSArray *list = infos;
    gpu_error_append(buf, size, &used, " encoders=%lu", (unsigned long)list.count);
    unsigned shown = 0;
    for (NSUInteger i = 0; i < list.count; i++) {
      id<MTLCommandBufferEncoderInfo> e = list[i];
      if (![e conformsToProtocol:@protocol(MTLCommandBufferEncoderInfo)]
       || e.errorState == MTLCommandEncoderErrorStateCompleted)
        continue;
      if (++shown > 8) {
        gpu_error_append(buf, size, &used, " ...");
        break;
      }
      gpu_error_append(buf, size, &used, " #%lu %s", (unsigned long)i, encoder_state_name(e.errorState));
      if (e.label.length)
        gpu_error_append(buf, size, &used, " '%.40s'", e.label.UTF8String);
    }
  }
  for (id key in err.userInfo) {
    if (![key isKindOfClass:[NSString class]]
     || [key isEqualToString:MTLCommandBufferEncoderInfoErrorKey]
     || [key isEqualToString:NSLocalizedDescriptionKey])
      continue;
    gpu_error_append(buf, size, &used, " userInfo.%.48s", ((NSString *)key).UTF8String);
    id v = err.userInfo[key];
    if ([v isKindOfClass:[NSError class]])
      gpu_error_append(buf, size, &used, "=%.48s/%ld", ((NSError *)v).domain.UTF8String, (long)((NSError *)v).code);
    else if ([v isKindOfClass:[NSNumber class]])
      gpu_error_append(buf, size, &used, "=%.24s", ((NSNumber *)v).stringValue.UTF8String);
  }
}

static MTL4CommitFeedbackHandler
commit_feedback_handler(void) {
  static dispatch_once_t once;
  static MTL4CommitFeedbackHandler handler;
  dispatch_once(&once, ^{
    const char *test = getenv("D9MT_COMMIT_FEEDBACK_TEST");
    const BOOL fake_queue = test && test[0] == 'q';
    const long fake = test ? strtol(test + (fake_queue ? 1 : 0), NULL, 10) : 0;
    handler = Block_copy(^(id<MTL4CommitFeedback> fb) {
      NSError *err = fb.error;
      if (!err && !fake)
        return;
      const int dropped = d9mt_log_allow(&g_gpu_error_log);
      if (dropped < 0)
        return;
      @autoreleasepool {
        if (!err)
          err = commit_feedback_test_error(fake, fake_queue);
        const long code = (long)err.code;
        const BOOL cmdbuf = [err.domain isEqualToString:MTLCommandBufferErrorDomain];
        const BOOL queue = [err.domain isEqualToString:MTL4CommandQueueErrorDomain];
        const BOOL metal = cmdbuf || queue;
        char ts[16], more[48] = "", details[512];
        d9mt_wallstamp(ts);
        gpu_error_details(err, details, sizeof(details));
        if (dropped)
          snprintf(more, sizeof(more), " [%d earlier lines suppressed]", dropped);
        /* the whole record in one stdio call: another callback's or a WSI line can't land inside it */
        fprintf(stderr, "D9MT-GPU-ERROR %s %s%s (%ld)%s%s: %.200s gpu=%.3f-%.3f now=%.3f commits=%lu%s%s\n",
                ts, queue ? "queue " : "", cmdbuf ? gpu_error_name(code) : queue ? queue_error_name(code) : "error",
                code, metal ? "" : " domain=",
                metal ? "" : err.domain.UTF8String, err.localizedDescription.UTF8String,
                fb.GPUStartTime, fb.GPUEndTime, CACurrentMediaTime(), atomic_load(&g_commits),
                details, more);
      }
    });
  });
  return handler;
}

static void
overlay_feedback(MTL4CommitOptions *options, struct WMTOverlayTiming *sample) {
  sample->done_count = 0;
  if (!sample->storage)
    sample->storage = (obj_handle_t)[[NSMutableData alloc] initWithLength:sizeof(struct OverlayTiming)];
  NSMutableData *owner = (NSMutableData *)sample->storage;
  struct OverlayTiming *timing = owner.mutableBytes;
  if (!timing)
    return;
  sample->done_count = overlay_take(timing, sample->frame, sample->done);
  sample->ms = overlay_span(timing, sample->frame);
  struct OverlayFrame *frame = &timing->frames[sample->frame % 8];
  struct OverlayCommit *commit = overlay_reserve(frame, sample->frame);
  frame->number = sample->number;
  if (commit) {
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
      (void)owner;
      if (fb.error)
        overlay_fail(frame);
      overlay_complete(frame, commit, fb.error ? 0 : fb.GPUStartTime, fb.GPUEndTime);
    }];
  }
}

static NTSTATUS
_MTL4CommandQueue_commit(void *obj) {
  struct unixcall_mtl4_queue_commit *params = obj;
  const obj_handle_t *handles = params->cmdbufs.ptr;
  NSUInteger count = (NSUInteger)params->count;
  atomic_fetch_add_explicit(&g_commits, 1, memory_order_relaxed);
  if (d9mt_wsilog_enabled()) {
    static _Atomic unsigned n_commit;
    unsigned k = n_commit++;
    if (k < 24 || (k % 100) == 0)
      fprintf(stderr, "D9MT-WSI[unix] queue_commit #%u count=%lu\n", k, (unsigned long)count);
  }
  /* One options object per commit, on purpose: a reused MTL4CommitOptions runs its handlers
   * for its first commit only (measured, not in the SDK), so a shared one would report the
   * session's first commit and stay silent on every later fault. Don't hoist this. */
  MTL4CommitOptions *options = [[MTL4CommitOptions alloc] init];
  [options addFeedbackHandler:commit_feedback_handler()];
  if (params->timing.ptr)
    overlay_feedback(options, params->timing.ptr);
  [(id<MTL4CommandQueue>)params->queue commit:(const id<MTL4CommandBuffer> _Nonnull *)handles count:count
                                      options:options];
  [options release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandQueue_waitForDrawable(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  static _Atomic unsigned n_wait;
  unsigned k = n_wait++;
  if (k < 16 || (k % 100) == 0)
    D9MT_WSILOG("waitForDrawable #%u drawable=%p", k, (void *)params->arg);
  [(id<MTL4CommandQueue>)params->handle waitForDrawable:(id<MTLDrawable>)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandQueue_signalDrawable(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  static _Atomic unsigned n_sig;
  unsigned k = n_sig++;
  if (k < 16 || (k % 100) == 0)
    D9MT_WSILOG("signalDrawable #%u drawable=%p", k, (void *)params->arg);
  [(id<MTL4CommandQueue>)params->handle signalDrawable:(id<MTLDrawable>)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandQueue_signalEvent(void *obj) {
  struct unixcall_generic_obj_obj_uint64_noret *params = obj;
  [(id<MTL4CommandQueue>)params->handle signalEvent:(id<MTLEvent>)params->arg0 value:params->arg1];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ArgumentTable_setAddress(void *obj) {
  struct unixcall_mtl4_argtable_setaddress *params = obj;
  [(id<MTL4ArgumentTable>)params->table setAddress:(MTLGPUAddress)params->gpu_address atIndex:(NSUInteger)params->index];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ArgumentTable_setTexture(void *obj) {
  struct unixcall_mtl4_argtable_setresource *params = obj;
  MTLResourceID rid = { params->gpu_resource_id };
  [(id<MTL4ArgumentTable>)params->table setTexture:rid atIndex:(NSUInteger)params->index];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ArgumentTable_setSamplerState(void *obj) {
  struct unixcall_mtl4_argtable_setresource *params = obj;
  MTLResourceID rid = { params->gpu_resource_id };
  [(id<MTL4ArgumentTable>)params->table setSamplerState:rid atIndex:(NSUInteger)params->index];
  return STATUS_SUCCESS;
}

static MTL4RenderPassDescriptor *
_wm_mtl4_render_pass_descriptor(const struct WMTRenderPassInfo *info) {
  MTL4RenderPassDescriptor *descriptor = [[MTL4RenderPassDescriptor alloc] init];
  for (unsigned i = 0; i < 8; i++) {
    if (!info->colors[i].texture)
      continue;
    descriptor.colorAttachments[i].clearColor = MTLClearColorMake(
        info->colors[i].clear_color.r, info->colors[i].clear_color.g, info->colors[i].clear_color.b,
        info->colors[i].clear_color.a
    );
    descriptor.colorAttachments[i].level = info->colors[i].level;
    descriptor.colorAttachments[i].slice = info->colors[i].slice;
    descriptor.colorAttachments[i].depthPlane = info->colors[i].depth_plane;
    descriptor.colorAttachments[i].texture = (id<MTLTexture>)info->colors[i].texture;
    descriptor.colorAttachments[i].loadAction = (MTLLoadAction)info->colors[i].load_action;
    descriptor.colorAttachments[i].storeAction = (MTLStoreAction)info->colors[i].store_action;
    descriptor.colorAttachments[i].resolveTexture = (id<MTLTexture>)info->colors[i].resolve_texture;
    descriptor.colorAttachments[i].resolveLevel = info->colors[i].resolve_level;
    descriptor.colorAttachments[i].resolveSlice = info->colors[i].resolve_slice;
    descriptor.colorAttachments[i].resolveDepthPlane = info->colors[i].resolve_depth_plane;
  }
  if (info->depth.texture) {
    descriptor.depthAttachment.clearDepth = info->depth.clear_depth;
    descriptor.depthAttachment.depthPlane = info->depth.depth_plane;
    descriptor.depthAttachment.level = info->depth.level;
    descriptor.depthAttachment.slice = info->depth.slice;
    descriptor.depthAttachment.texture = (id<MTLTexture>)info->depth.texture;
    descriptor.depthAttachment.loadAction = (MTLLoadAction)info->depth.load_action;
    descriptor.depthAttachment.storeAction = (MTLStoreAction)info->depth.store_action;
  }
  if (info->stencil.texture) {
    descriptor.stencilAttachment.clearStencil = info->stencil.clear_stencil;
    descriptor.stencilAttachment.depthPlane = info->stencil.depth_plane;
    descriptor.stencilAttachment.level = info->stencil.level;
    descriptor.stencilAttachment.slice = info->stencil.slice;
    descriptor.stencilAttachment.texture = (id<MTLTexture>)info->stencil.texture;
    descriptor.stencilAttachment.loadAction = (MTLLoadAction)info->stencil.load_action;
    descriptor.stencilAttachment.storeAction = (MTLStoreAction)info->stencil.store_action;
  }
  _wm_apply_ds_resolve(descriptor.depthAttachment, descriptor.stencilAttachment, info);
  descriptor.defaultRasterSampleCount = info->default_raster_sample_count;
  descriptor.renderTargetArrayLength = info->render_target_array_length;
  descriptor.renderTargetHeight = info->render_target_height;
  descriptor.renderTargetWidth = info->render_target_width;
  descriptor.visibilityResultBuffer = (id<MTLBuffer>)info->visibility_buffer;
  /* d9mt attaches the buffer to every pass and a D3D9 occlusion query can span
   * several encoders; Reset would let each encoder overwrite the slot. The
   * driver zeroes a slot when the query begins. */
  if (info->visibility_buffer)
    descriptor.visibilityResultType = MTLVisibilityResultTypeAccumulate;
  if (info->tile_height && info->tile_width) {
    descriptor.tileWidth = info->tile_width;
    descriptor.tileHeight = info->tile_height;
  }
  return descriptor;
}

static NTSTATUS
_MTL4CommandBuffer_renderCommandEncoder(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  const struct WMTRenderPassInfo *info = (const struct WMTRenderPassInfo *)params->arg;
  MTL4RenderPassDescriptor *descriptor = _wm_mtl4_render_pass_descriptor(info);
  D9MT_WSILOG("renderPass c0tex=%p load=%u clear=(%.2f,%.2f,%.2f,%.2f)",
              (void *)info->colors[0].texture, (unsigned)info->colors[0].load_action,
              info->colors[0].clear_color.r, info->colors[0].clear_color.g,
              info->colors[0].clear_color.b, info->colors[0].clear_color.a);
  params->ret = (obj_handle_t)[[(id<MTL4CommandBuffer>)params->handle renderCommandEncoderWithDescriptor:descriptor] retain];
  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_setArgumentTable(void *obj) {
  struct unixcall_mtl4_setargumenttable *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->encoder setArgumentTable:(id<MTL4ArgumentTable>)params->table
                                                        atStages:(MTLRenderStages)params->stages];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_setRenderPipelineState(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->handle setRenderPipelineState:(id<MTLRenderPipelineState>)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_setViewport(void *obj) {
  struct unixcall_mtl4_setviewport *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->encoder setViewport:*(MTLViewport *)&params->viewport];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_setScissorRect(void *obj) {
  struct unixcall_mtl4_setscissorrect *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->encoder setScissorRect:*(MTLScissorRect *)&params->rect];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_setDepthStencilState(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->handle setDepthStencilState:(id<MTLDepthStencilState>)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_setStencilReferenceValue(void *obj) {
  struct unixcall_generic_obj_uint64_noret *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->handle setStencilReferenceValue:(uint32_t)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_drawPrimitives(void *obj) {
  struct unixcall_mtl4_draw *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->encoder drawPrimitives:(MTLPrimitiveType)params->primitive
                                                   vertexStart:(NSUInteger)params->vertex_start
                                                   vertexCount:(NSUInteger)params->vertex_count
                                                 instanceCount:(NSUInteger)params->instance_count
                                                  baseInstance:(NSUInteger)params->base_instance];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandBuffer_computeCommandEncoder(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[[(id<MTL4CommandBuffer>)params->handle computeCommandEncoder] retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ComputeCommandEncoder_copyFromBufferToBuffer(void *obj) {
  struct unixcall_mtl4_copy_buf_buf *params = obj;
  [(id<MTL4ComputeCommandEncoder>)params->encoder copyFromBuffer:(id<MTLBuffer>)params->src
                                                   sourceOffset:(NSUInteger)params->src_offset
                                                       toBuffer:(id<MTLBuffer>)params->dst
                                              destinationOffset:(NSUInteger)params->dst_offset
                                                           size:(NSUInteger)params->size];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ComputeCommandEncoder_copyFromBufferToTexture(void *obj) {
  struct unixcall_mtl4_copy_buf_tex *params = obj;
  MTLSize src_size = { (NSUInteger)params->src_size.width, (NSUInteger)params->src_size.height, (NSUInteger)params->src_size.depth };
  MTLOrigin dst_origin = { (NSUInteger)params->dst_origin.x, (NSUInteger)params->dst_origin.y, (NSUInteger)params->dst_origin.z };
  [(id<MTL4ComputeCommandEncoder>)params->encoder copyFromBuffer:(id<MTLBuffer>)params->src_buffer
                                                   sourceOffset:(NSUInteger)params->src_offset
                                              sourceBytesPerRow:(NSUInteger)params->src_bytes_per_row
                                            sourceBytesPerImage:(NSUInteger)params->src_bytes_per_image
                                                     sourceSize:src_size
                                                      toTexture:(id<MTLTexture>)params->dst_texture
                                               destinationSlice:(NSUInteger)params->dst_slice
                                               destinationLevel:(NSUInteger)params->dst_level
                                              destinationOrigin:dst_origin];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ComputeCommandEncoder_copyFromTextureToTexture(void *obj) {
  struct unixcall_mtl4_copy_tex_tex *params = obj;
  MTLOrigin src_origin = { (NSUInteger)params->src_origin.x, (NSUInteger)params->src_origin.y, (NSUInteger)params->src_origin.z };
  MTLSize src_size = { (NSUInteger)params->src_size.width, (NSUInteger)params->src_size.height, (NSUInteger)params->src_size.depth };
  MTLOrigin dst_origin = { (NSUInteger)params->dst_origin.x, (NSUInteger)params->dst_origin.y, (NSUInteger)params->dst_origin.z };
  D9MT_WSILOG("copyTexTex enc=%p src=%p dst=%p %lux%lu ENTER",
              (void *)params->encoder, (void *)params->src, (void *)params->dst,
              (unsigned long)src_size.width, (unsigned long)src_size.height);
  [(id<MTL4ComputeCommandEncoder>)params->encoder copyFromTexture:(id<MTLTexture>)params->src
                                                     sourceSlice:(NSUInteger)params->src_slice
                                                     sourceLevel:(NSUInteger)params->src_level
                                                    sourceOrigin:src_origin
                                                      sourceSize:src_size
                                                       toTexture:(id<MTLTexture>)params->dst
                                                destinationSlice:(NSUInteger)params->dst_slice
                                                destinationLevel:(NSUInteger)params->dst_level
                                               destinationOrigin:dst_origin];
  D9MT_WSILOG("copyTexTex EXIT");
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ComputeCommandEncoder_copyFromTextureToBuffer(void *obj) {
  struct unixcall_mtl4_copy_tex_buf *params = obj;
  MTLOrigin src_origin = { (NSUInteger)params->src_origin.x, (NSUInteger)params->src_origin.y, (NSUInteger)params->src_origin.z };
  MTLSize src_size = { (NSUInteger)params->src_size.width, (NSUInteger)params->src_size.height, (NSUInteger)params->src_size.depth };
  D9MT_WSILOG("copyTexBuf tex=%p %lux%lu -> buf=%p off=%llu bpr=%llu ENTER",
              (void *)params->src_texture,
              (unsigned long)src_size.width, (unsigned long)src_size.height,
              (void *)params->dst_buffer,
              (unsigned long long)params->dst_offset,
              (unsigned long long)params->dst_bytes_per_row);
  [(id<MTL4ComputeCommandEncoder>)params->encoder copyFromTexture:(id<MTLTexture>)params->src_texture
                                                     sourceSlice:(NSUInteger)params->src_slice
                                                     sourceLevel:(NSUInteger)params->src_level
                                                    sourceOrigin:src_origin
                                                      sourceSize:src_size
                                                        toBuffer:(id<MTLBuffer>)params->dst_buffer
                                               destinationOffset:(NSUInteger)params->dst_offset
                                          destinationBytesPerRow:(NSUInteger)params->dst_bytes_per_row
                                        destinationBytesPerImage:(NSUInteger)params->dst_bytes_per_image];
  D9MT_WSILOG("copyTexBuf EXIT");
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ComputeCommandEncoder_fillBuffer(void *obj) {
  struct unixcall_mtl4_fillbuffer *params = obj;
  NSRange range = NSMakeRange((NSUInteger)params->offset, (NSUInteger)params->length);
  [(id<MTL4ComputeCommandEncoder>)params->encoder fillBuffer:(id<MTLBuffer>)params->buffer
                                                     range:range
                                                     value:(uint8_t)params->value];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ComputeCommandEncoder_generateMipmaps(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  [(id<MTL4ComputeCommandEncoder>)params->handle generateMipmapsForTexture:(id<MTLTexture>)params->arg];
  return STATUS_SUCCESS;
}

static void
pso_probe_archive(MTL4RenderPipelineDescriptor *descriptor) {
  for (id<MTL4Archive> archive in g_pso_task_options.lookupArchives) {
    id<MTLRenderPipelineState> probe = [archive newRenderPipelineStateWithDescriptor:descriptor error:NULL];
    if (probe) {
      [probe release];
      atomic_fetch_add_explicit(&g_pso_backed, 1u, memory_order_relaxed);
      return;
    }
  }
  atomic_fetch_add_explicit(&g_pso_miss, 1u, memory_order_relaxed);
}

static NTSTATUS
_MTL4Compiler_newRenderPipelineState(void *obj) {
  struct unixcall_mtl4_newrenderpso *params = obj;
  image_map_first_pso();
  const struct WMTMtl4RenderPipelineInfo *info = params->info.ptr;
  MTL4RenderPipelineDescriptor *descriptor = [[MTL4RenderPipelineDescriptor alloc] init];

  MTL4LibraryFunctionDescriptor *vfd = [[MTL4LibraryFunctionDescriptor alloc] init];
  vfd.library = (id<MTLLibrary>)info->vertex_library;
  vfd.name = [NSString stringWithUTF8String:(const char *)info->vertex_entry_name.ptr];
  descriptor.vertexFunctionDescriptor = vfd;
  [vfd release];

  if (info->fragment_library && info->fragment_entry_name.ptr) {
    MTL4LibraryFunctionDescriptor *ffd = [[MTL4LibraryFunctionDescriptor alloc] init];
    ffd.library = (id<MTLLibrary>)info->fragment_library;
    ffd.name = [NSString stringWithUTF8String:(const char *)info->fragment_entry_name.ptr];
    descriptor.fragmentFunctionDescriptor = ffd;
    [ffd release];
  }

  /* Only the colour attachments the pipeline has. Reading colorAttachments[i] creates that
   * slot's descriptor, so writing all eight (Invalid ones included) handed Metal eight existing
   * attachments where a native app has one. A player's M1 Pro on macOS 26.1 ends the first render
   * pipeline build (the FF ubershader, colour 0 BGRA8Unorm) in an x86 integer divide by zero in
   * Metal's adjustPixelFormatForiOSDevice (+66: divq by the pixel format info's per-pixel
   * divisor), which render pipeline validation reaches through the colour attachments
   * (_MTLPixelFormatComputeiOSTotalSizeUsed); macOS 27.2's validation skips slots without a
   * format, 26.1's is the suspect. An absent slot now stays untouched: Metal's default is the
   * same Invalid format, no blending, which is what we wrote. */
  for (unsigned i = 0; i < 8; i++) {
    if (info->colors[i].pixel_format == WMTPixelFormatInvalid)
      continue;
    descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->colors[i].pixel_format);
    descriptor.colorAttachments[i].blendingState =
        info->colors[i].blending_enabled ? MTL4BlendStateEnabled : MTL4BlendStateDisabled;
    descriptor.colorAttachments[i].writeMask = (MTLColorWriteMask)info->colors[i].write_mask;
    descriptor.colorAttachments[i].rgbBlendOperation = (MTLBlendOperation)info->colors[i].rgb_blend_operation;
    descriptor.colorAttachments[i].alphaBlendOperation = (MTLBlendOperation)info->colors[i].alpha_blend_operation;
    descriptor.colorAttachments[i].sourceRGBBlendFactor = (MTLBlendFactor)info->colors[i].src_rgb_blend_factor;
    descriptor.colorAttachments[i].sourceAlphaBlendFactor = (MTLBlendFactor)info->colors[i].src_alpha_blend_factor;
    descriptor.colorAttachments[i].destinationRGBBlendFactor = (MTLBlendFactor)info->colors[i].dst_rgb_blend_factor;
    descriptor.colorAttachments[i].destinationAlphaBlendFactor = (MTLBlendFactor)info->colors[i].dst_alpha_blend_factor;
  }

  const struct WMTRenderPipelineVertexInfo *vertex_info = &info->vertex;
  if (vertex_info->num_attributes || vertex_info->num_layouts) {
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    for (unsigned i = 0; i < vertex_info->num_attributes && i < 31; i++) {
      const struct WMTVertexAttributeInfo *attr = &vertex_info->attributes[i];
      vd.attributes[i].format = (MTLVertexFormat)attr->format;
      vd.attributes[i].offset = attr->offset;
      vd.attributes[i].bufferIndex = attr->buffer_index;
    }
    for (unsigned i = 0; i < vertex_info->num_layouts && i < 31; i++) {
      const struct WMTVertexBufferLayoutInfo *layout = &vertex_info->layouts[i];
      if (!layout->stride && layout->step_function == WMTVertexStepFunctionPerVertex)
        continue;
      vd.layouts[i].stride =
          layout->stride == WMTBufferLayoutStrideDynamic ? MTLBufferLayoutStrideDynamic : layout->stride;
      vd.layouts[i].stepFunction = (MTLVertexStepFunction)layout->step_function;
      vd.layouts[i].stepRate = layout->step_function == WMTVertexStepFunctionConstant ? 0 : layout->step_rate;
    }
    descriptor.vertexDescriptor = vd;
  }

  descriptor.rasterSampleCount = info->raster_sample_count ? info->raster_sample_count : 1;
  descriptor.alphaToCoverageState =
      info->alpha_to_coverage_enabled ? MTL4AlphaToCoverageStateEnabled : MTL4AlphaToCoverageStateDisabled;
  descriptor.rasterizationEnabled = info->rasterization_enabled ? YES : NO;
  descriptor.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)info->input_primitive_topology;

  NSError *err = NULL;
  const struct pso_lease lease = pso_lease_compiler((id<MTL4Compiler>)params->compiler);
  params->ret_pso = (obj_handle_t)[lease.compiler newRenderPipelineStateWithDescriptor:descriptor
                                                                   compilerTaskOptions:g_pso_task_options
                                                                                 error:&err];
  if (g_pso_health && params->ret_pso)
    pso_probe_archive(descriptor);
  pso_release_compiler(lease, params->ret_pso != 0);
  params->ret_error = (obj_handle_t)[err retain];
  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLResidencySet_addAllocation(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  [(id<MTLResidencySet>)params->handle addAllocation:(id<MTLAllocation>)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLResidencySet_removeAllocation(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  [(id<MTLResidencySet>)params->handle removeAllocation:(id<MTLAllocation>)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLResidencySet_commit(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(id<MTLResidencySet>)params->handle commit];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLResidencySet_requestResidency(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(id<MTLResidencySet>)params->handle requestResidency];
  return STATUS_SUCCESS;
}

__attribute__((constructor)) static void
heat_prof_load(void) {
  heat_prof_init();
}

static NTSTATUS
_MetalDrawable_present(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  static _Atomic unsigned n_pres;
  unsigned k = n_pres++;
  if (k < 16 || (k % 100) == 0)
    D9MT_WSILOG("present #%u drawable=%p", k, (void *)params->handle);
  [(id<MTLDrawable>)params->handle present];
  heat_prof_presented();
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalDrawable_presentAfterMinimumDuration(void *obj) {
  struct unixcall_generic_obj_obj_double_noret *params = obj;
  [(id<MTLDrawable>)params->handle presentAfterMinimumDuration:params->arg1];
  heat_prof_presented();
  return STATUS_SUCCESS;
}

/* D9MT_PROFILE's SCREEN line (d9mt #153): when each tracked drawable reached the screen.
 * One stream per presenter (MetalPresentStream_create/_release); the ring, its positions by
 * present seq, slot ownership, in-order retirement, loss accounting and lifetime are in
 * present_ring.h (natively tested, also under TSan). The
 * driver uses MetalDrawable_presentTracked instead of the plain present only while profiling.
 * The presented handler (a Metal thread) only claims, fills and publishes a slot: no lock, no
 * log, no allocation (the last reference's free aside). Times are host time in seconds
 * (CACurrentMediaTime, the clock of presentedTime). */
static NTSTATUS
_MetalPresentStream_create(void *obj) {
  struct unixcall_present_stream *params = obj;
  params->stream = (obj_handle_t)d9mt_present_ring_create();
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalPresentStream_release(void *obj) {
  struct unixcall_present_stream *params = obj;
  if (params->stream)
    d9mt_present_ring_unref((struct d9mt_present_ring *)params->stream);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalDrawable_presentTracked(void *obj) {
  struct unixcall_present_tracked *params = obj;
  id<MTLDrawable> drawable = (id<MTLDrawable>)params->drawable;
  struct d9mt_present_ring *ring = (struct d9mt_present_ring *)params->stream;
  if (ring) {
    if (params->flags & WMT_PRESENT_TRACKED_BREAK) {
      /* a break marker at the next position, written here at once (both times -1) */
      const uint64_t mark = d9mt_present_ring_issue(ring);
      d9mt_present_ring_record(ring, mark, -1.0, -1.0);
    }
    const uint64_t seq = d9mt_present_ring_issue(ring); /* the handler's reference */
    const double submit_s = CACurrentMediaTime();
    [drawable addPresentedHandler:^(id<MTLDrawable> d) {
      d9mt_present_ring_record(ring, seq, submit_s, d.presentedTime);
    }];
  }
  if (params->after > 0.0)
    [drawable presentAfterMinimumDuration:params->after];
  else
    [drawable present];
  heat_prof_presented();
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalPresentStream_drain(void *obj) {
  struct unixcall_present_drain *params = obj;
  struct d9mt_present_ring *ring = (struct d9mt_present_ring *)params->stream;
  struct WMTPresentRecord *out = params->out.ptr;
  uint32_t n = 0;
  uint64_t pending = 0, lost_new = 0;
  const double now_s = CACurrentMediaTime();
  if (ring) {
    _Static_assert(sizeof(struct d9mt_present_rec) == sizeof(struct WMTPresentRecord), "record layout");
    n = d9mt_present_ring_drain(ring, (struct d9mt_present_rec *)out, params->max, now_s, &pending, &lost_new);
  }
  params->ret = n;
  params->pending = pending;
  params->lost_new = lost_new;
  return STATUS_SUCCESS;
}

/* The window's present-relevant state, read on the main thread (AppKit) and published here;
 * each call returns the last published values and asks the main thread for fresh ones
 * (never a synchronous hop: see MetalLayer_setProps). */
static _Atomic uint32_t g_pinfo_valid, g_pinfo_fullscreen, g_pinfo_pending;
static _Atomic double g_pinfo_max_fps, g_pinfo_min_iv, g_pinfo_max_iv;

static NTSTATUS
_MetalView_presentInfo(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  NSView *view = (NSView *)params->handle;
  struct WMTViewPresentInfo *info = params->arg.ptr;
  info->valid = atomic_load(&g_pinfo_valid);
  info->fullscreen = atomic_load(&g_pinfo_fullscreen);
  info->screen_max_fps = atomic_load(&g_pinfo_max_fps);
  info->screen_min_interval_s = atomic_load(&g_pinfo_min_iv);
  info->screen_max_interval_s = atomic_load(&g_pinfo_max_iv);
  if (view && atomic_exchange(&g_pinfo_pending, 1) == 0) {
    dispatch_async(dispatch_get_main_queue(), ^{
      NSWindow *win = view.window;
      NSScreen *screen = win.screen;
      atomic_store(&g_pinfo_fullscreen, (win.styleMask & NSWindowStyleMaskFullScreen) ? 1u : 0u);
      atomic_store(&g_pinfo_max_fps, screen ? (double)screen.maximumFramesPerSecond : 0.0);
      atomic_store(&g_pinfo_min_iv, screen ? (double)screen.minimumRefreshInterval : 0.0);
      atomic_store(&g_pinfo_max_iv, screen ? (double)screen.maximumRefreshInterval : 0.0);
      atomic_store(&g_pinfo_valid, win ? 1u : 0u);
      atomic_store(&g_pinfo_pending, 0);
    });
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandEncoder_barrier(void *obj) {
  struct unixcall_mtl4_barrier *params = obj;
  [(id<MTL4CommandEncoder>)params->encoder
      barrierAfterStages:(MTLStages)params->after_stages
       beforeQueueStages:(MTLStages)params->before_stages
       visibilityOptions:(MTL4VisibilityOptions)params->visibility];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalLayer_residencySet(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(CAMetalLayer *)params->handle residencySet];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandQueue_addResidencySet(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  [(id<MTL4CommandQueue>)params->handle addResidencySet:(id<MTLResidencySet>)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandQueue_removeResidencySet(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  [(id<MTL4CommandQueue>)params->handle removeResidencySet:(id<MTLResidencySet>)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  id<MTL4RenderCommandEncoder> encoder = (id<MTL4RenderCommandEncoder>)params->encoder;
  while (next) {
    switch ((enum WMTMtl4RenderCommandType)next->type) {
    default:
      assert(!next->type && "unhandled mtl4 render command type");
      break;
    case WMTMtl4RenderCommandNop:
      break;
    case WMTMtl4RenderCommandSetPSO: {
      struct wmtcmd_mtl4_setpso *body = (struct wmtcmd_mtl4_setpso *)next;
      [encoder setRenderPipelineState:(id<MTLRenderPipelineState>)body->pso];
      break;
    }
    case WMTMtl4RenderCommandSetArgumentTable: {
      struct wmtcmd_mtl4_setargtable *body = (struct wmtcmd_mtl4_setargtable *)next;
      [encoder setArgumentTable:(id<MTL4ArgumentTable>)body->table
                       atStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTMtl4RenderCommandTableSetAddress: {
      struct wmtcmd_mtl4_table_setaddress *body = (struct wmtcmd_mtl4_table_setaddress *)next;
      if (body->attribute_stride)
        [(id<MTL4ArgumentTable>)body->table setAddress:(MTLGPUAddress)body->gpu_address
                                       attributeStride:(NSUInteger)body->attribute_stride
                                               atIndex:(NSUInteger)body->index];
      else
        [(id<MTL4ArgumentTable>)body->table setAddress:(MTLGPUAddress)body->gpu_address
                                               atIndex:(NSUInteger)body->index];
      break;
    }
    case WMTMtl4RenderCommandTableSetTexture: {
      struct wmtcmd_mtl4_table_setresource *body = (struct wmtcmd_mtl4_table_setresource *)next;
      MTLResourceID rid = { body->gpu_resource_id };
      [(id<MTL4ArgumentTable>)body->table setTexture:rid atIndex:(NSUInteger)body->index];
      break;
    }
    case WMTMtl4RenderCommandTableSetSamplerState: {
      struct wmtcmd_mtl4_table_setresource *body = (struct wmtcmd_mtl4_table_setresource *)next;
      MTLResourceID rid = { body->gpu_resource_id };
      [(id<MTL4ArgumentTable>)body->table setSamplerState:rid atIndex:(NSUInteger)body->index];
      break;
    }
    case WMTMtl4RenderCommandSetViewport: {
      struct wmtcmd_mtl4_setviewport *body = (struct wmtcmd_mtl4_setviewport *)next;
      [encoder setViewport:*(MTLViewport *)&body->viewport];
      break;
    }
    case WMTMtl4RenderCommandSetScissorRect: {
      struct wmtcmd_mtl4_setscissorrect *body = (struct wmtcmd_mtl4_setscissorrect *)next;
      [encoder setScissorRect:*(MTLScissorRect *)&body->rect];
      break;
    }
    case WMTMtl4RenderCommandSetDepthStencilState: {
      struct wmtcmd_mtl4_setdsso *body = (struct wmtcmd_mtl4_setdsso *)next;
      [encoder setDepthStencilState:(id<MTLDepthStencilState>)body->dsso];
      break;
    }
    case WMTMtl4RenderCommandSetCullMode: {
      struct wmtcmd_mtl4_setcullmode *body = (struct wmtcmd_mtl4_setcullmode *)next;
      [encoder setCullMode:(MTLCullMode)body->mode];
      break;
    }
    case WMTMtl4RenderCommandSetFrontFacingWinding: {
      struct wmtcmd_mtl4_setwinding *body = (struct wmtcmd_mtl4_setwinding *)next;
      [encoder setFrontFacingWinding:(MTLWinding)body->winding];
      break;
    }
    case WMTMtl4RenderCommandSetDepthBias: {
      struct wmtcmd_mtl4_setdepthbias *body = (struct wmtcmd_mtl4_setdepthbias *)next;
      [encoder setDepthBias:body->bias slopeScale:body->slope_scale clamp:body->clamp];
      break;
    }
    case WMTMtl4RenderCommandSetBlendColor: {
      struct wmtcmd_mtl4_setblendcolor *body = (struct wmtcmd_mtl4_setblendcolor *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      break;
    }
    case WMTMtl4RenderCommandSetStencilReferenceValue: {
      struct wmtcmd_mtl4_setstencilref *body = (struct wmtcmd_mtl4_setstencilref *)next;
      [encoder setStencilReferenceValue:(uint32_t)body->reference];
      break;
    }
    case WMTMtl4RenderCommandSetVisibilityResultMode: {
      struct wmtcmd_mtl4_setvisibilitymode *body = (struct wmtcmd_mtl4_setvisibilitymode *)next;
      [encoder setVisibilityResultMode:(MTLVisibilityResultMode)body->mode
                                offset:(NSUInteger)body->offset];
      break;
    }
    case WMTMtl4RenderCommandDraw: {
      struct wmtcmd_mtl4_draw *body = (struct wmtcmd_mtl4_draw *)next;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive
                  vertexStart:(NSUInteger)body->vertex_start
                  vertexCount:(NSUInteger)body->vertex_count
                instanceCount:(NSUInteger)body->instance_count
                 baseInstance:(NSUInteger)body->base_instance];
      break;
    }
    case WMTMtl4RenderCommandDrawIndexed: {
      struct wmtcmd_mtl4_draw_indexed *body = (struct wmtcmd_mtl4_draw_indexed *)next;
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive
                          indexCount:(NSUInteger)body->index_count
                           indexType:(MTLIndexType)body->index_type
                         indexBuffer:(MTLGPUAddress)body->index_buffer
                   indexBufferLength:(NSUInteger)body->index_buffer_length
                       instanceCount:(NSUInteger)body->instance_count
                          baseVertex:(NSInteger)body->base_vertex
                        baseInstance:(NSUInteger)body->base_instance];
      break;
    }
    case WMTMtl4RenderCommandSetDepthClipMode: {
      struct wmtcmd_mtl4_setdepthclipmode *body = (struct wmtcmd_mtl4_setdepthclipmode *)next;
      [encoder setDepthClipMode:(MTLDepthClipMode)body->mode];
      break;
    }
    case WMTMtl4RenderCommandSetTriangleFillMode: {
      struct wmtcmd_mtl4_settrianglefillmode *body = (struct wmtcmd_mtl4_settrianglefillmode *)next;
      [encoder setTriangleFillMode:(MTLTriangleFillMode)body->mode];
      break;
    }
    }

    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

extern NSString *MTLGetShaderCachePath();

static NTSTATUS
_WMTSetMetalShaderCachePath_pooled(void *obj) {
  struct unixcall_setmetalcachepath *params = obj;
  params->ret_success = 0;
  @autoreleasepool {
    if (!params->path.ptr || ![NSString stringWithUTF8String:params->path.ptr])
      return STATUS_SUCCESS;
    _WMTSetMetalShaderCachePath(obj);
    if (params->ret_success) {
      static struct metal_cache cache;
      static dispatch_once_t once;
      dispatch_once(&once, ^{
        if (!metal_cache_open(MTLGetShaderCachePath().fileSystemRepresentation, &cache))
          return;
        if (cache.trimmed)
          fprintf(stderr, "d9mt: trimmed Metal archiveUsage.db (%lld bytes)\n", cache.trimmed);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
          metal_cache_finish(&cache);
        });
      });
    }
  }
  return STATUS_SUCCESS;
}

/* The slot of a call that was cut. */
static NTSTATUS
_removed_call(void *obj) {
  return STATUS_UNSUCCESSFUL;
}

/* Every unix call, in slot order. The PE side hard-codes the slots (UNIX_CALL and WINE_UNIX_CALL),
 * so they are never renumbered: a call that goes leaves _removed_call behind. Both tables hold the
 * same functions, because every params struct has one layout for 32- and 64-bit callers.
 * wine threads have no NSAutoreleasePool, so a POOLED call wraps its own; returned handles must
 * survive the drain (creation calls return +1, getters return objects owned by a longer-lived
 * parent). A RAW call goes into the tables as it is. */
#define D9MT_UNIX_CALLS(POOLED, RAW) \
  /*   0 */ RAW(_NSObject_retain) \
  /*   1 */ RAW(_NSObject_release) \
  /*   2 */ POOLED(_NSArray_object) \
  /*   3 */ POOLED(_NSArray_count) \
  /*   4 */ POOLED(_MTLCopyAllDevices) \
  /*   5 */ POOLED(_MTLDevice_recommendedMaxWorkingSetSize) \
  /*   6 */ POOLED(_MTLDevice_currentAllocatedSize) \
  /*   7 */ POOLED(_MTLDevice_name) \
  /*   8 */ POOLED(_NSString_getCString) \
  /*   9 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /*  14 */ RAW(_removed_call) \
  /*  15 */ POOLED(_MTLDevice_newSharedEvent) \
  /*  16 */ POOLED(_MTLSharedEvent_signaledValue) \
  /*  17 */ RAW(_removed_call) \
  /*  18 */ POOLED(_MTLDevice_newBuffer) \
  /*  19 */ POOLED(_MTLDevice_newSamplerState) \
  /*  20 */ POOLED(_MTLDevice_newDepthStencilState) \
  /*  21 */ POOLED(_MTLDevice_newTexture) \
  /*  22 */ POOLED(_MTLBuffer_newTexture) \
  /*  23 */ POOLED(_MTLTexture_newTextureView) \
  /*  24 */ POOLED(_MTLDevice_minimumLinearTextureAlignmentForPixelFormat) \
  /*  25 */ POOLED(_MTLDevice_newLibrary) \
  /*  26 */ RAW(_removed_call) \
  /*  27 */ POOLED(_NSString_lengthOfBytesUsingEncoding) \
  /*  28 */ POOLED(_NSObject_description) \
  /*  29 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /*  33 */ POOLED(_MTLCommandEncoder_endEncoding) \
  /*  34 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /*  39 */ POOLED(_MTLTexture_pixelFormat) \
  /*  40 */ POOLED(_MTLTexture_width) \
  /*  41 */ POOLED(_MTLTexture_height) \
  /*  42 */ POOLED(_MTLTexture_depth) \
  /*  43 */ POOLED(_MTLTexture_arrayLength) \
  /*  44 */ POOLED(_MTLTexture_mipmapLevelCount) \
  /*  45 */ POOLED(_MTLTexture_replaceRegion) \
  /*  46 */ POOLED(_MTLBuffer_didModifyRange) \
  /*  47 */ RAW(_removed_call) RAW(_removed_call) \
  /*  49 */ POOLED(_MTLDevice_supportsFamily) \
  /*  50 */ POOLED(_MTLDevice_supportsBCTextureCompression) \
  /*  51 */ POOLED(_MTLDevice_supportsTextureSampleCount) \
  /*  52 */ POOLED(_MTLDevice_hasUnifiedMemory) \
  /*  53 */ POOLED(_MTLCaptureManager_sharedCaptureManager) \
  /*  54 */ POOLED(_MTLCaptureManager_startCapture) \
  /*  55 */ POOLED(_MTLCaptureManager_stopCapture) \
  /*  56 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /*  60 */ POOLED(_NSString_string) \
  /*  61 */ POOLED(_NSString_alloc_init) \
  /*  62 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /*  66 */ POOLED(_MetalDrawable_texture) \
  /*  67 */ POOLED(_MetalLayer_nextDrawable) \
  /*  68 */ RAW(_removed_call) RAW(_removed_call) \
  /*  70 */ POOLED(_MetalLayer_setProps) \
  /*  71 */ POOLED(_MetalLayer_getProps) \
  /*  72 */ POOLED(_CreateMetalViewFromHWND) \
  /*  73 */ POOLED(_ReleaseMetalView) \
  /*  74 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /*  79 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /*  83 */ POOLED(_MTLTexture_usage) \
  /*  84 */ RAW(_removed_call) RAW(_removed_call) \
  /*  86 */ POOLED(_MTLCommandEncoder_setLabel) \
  /*  87 */ POOLED(_MTLDevice_setShouldMaximizeConcurrentCompilation) \
  /*  88 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /*  93 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /*  98 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 103 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 108 */ RAW(_removed_call) \
  /* 109 */ POOLED(_MTLDevice_newFence) \
  /* 110 */ POOLED(_MTLDevice_newEvent) \
  /* 111 */ POOLED(_MTLBuffer_updateContents) \
  /* 112 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 115 */ POOLED(_WMTGetOSVersion) \
  /* 116 */ RAW(_removed_call) RAW(_removed_call) \
  /* 118 */ POOLED(_DispatchData_alloc_init) \
  /* 119 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 123 */ RAW(_WMTSetMetalShaderCachePath_pooled) \
  /* 124 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 129 */ POOLED(_MTLDevice_registryID) \
  /* 130 */ POOLED(_MTLSharedEvent_waitUntilSignaledValue) \
  /* 131 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 136 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 141 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 146 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 151 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 154 */ POOLED(thunk_D9MTAirVersion) \
  /* 155 */ POOLED(thunk_D9MTAirCompile) \
  /* 156 */ POOLED(thunk_D9MTAirFree) \
  /* 157 */ POOLED(_MTLDevice_newMTL4CommandQueue) \
  /* 158 */ POOLED(_MTLDevice_newCommandAllocator) \
  /* 159 */ POOLED(_MTLDevice_newMTL4CommandBuffer) \
  /* 160 */ POOLED(_MTLDevice_newArgumentTable) \
  /* 161 */ POOLED(_MTLDevice_newMTL4Compiler) \
  /* 162 */ POOLED(_MTLDevice_newResidencySet) \
  /* 163 */ POOLED(_MTL4CommandAllocator_reset) \
  /* 164 */ POOLED(_MTL4CommandBuffer_beginCommandBuffer) \
  /* 165 */ POOLED(_MTL4CommandBuffer_endCommandBuffer) \
  /* 166 */ RAW(_removed_call) \
  /* 167 */ POOLED(_MTL4CommandQueue_commit) \
  /* 168 */ POOLED(_MTL4CommandQueue_waitForDrawable) \
  /* 169 */ POOLED(_MTL4CommandQueue_signalDrawable) \
  /* 170 */ POOLED(_MTL4CommandQueue_signalEvent) \
  /* 171 */ RAW(_removed_call) \
  /* 172 */ POOLED(_MTL4ArgumentTable_setAddress) \
  /* 173 */ RAW(_removed_call) \
  /* 174 */ POOLED(_MTL4ArgumentTable_setTexture) \
  /* 175 */ POOLED(_MTL4ArgumentTable_setSamplerState) \
  /* 176 */ POOLED(_MTL4CommandBuffer_renderCommandEncoder) \
  /* 177 */ POOLED(_MTL4RenderCommandEncoder_setArgumentTable) \
  /* 178 */ POOLED(_MTL4RenderCommandEncoder_setRenderPipelineState) \
  /* 179 */ POOLED(_MTL4RenderCommandEncoder_setViewport) \
  /* 180 */ POOLED(_MTL4RenderCommandEncoder_setScissorRect) \
  /* 181 */ POOLED(_MTL4RenderCommandEncoder_setDepthStencilState) \
  /* 182 */ RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) RAW(_removed_call) \
  /* 186 */ POOLED(_MTL4RenderCommandEncoder_setStencilReferenceValue) \
  /* 187 */ POOLED(_MTL4RenderCommandEncoder_drawPrimitives) \
  /* 188 */ RAW(_removed_call) \
  /* 189 */ POOLED(_MTL4CommandBuffer_computeCommandEncoder) \
  /* 190 */ POOLED(_MTL4ComputeCommandEncoder_copyFromBufferToBuffer) \
  /* 191 */ POOLED(_MTL4ComputeCommandEncoder_copyFromBufferToTexture) \
  /* 192 */ POOLED(_MTL4ComputeCommandEncoder_copyFromTextureToTexture) \
  /* 193 */ POOLED(_MTL4ComputeCommandEncoder_copyFromTextureToBuffer) \
  /* 194 */ POOLED(_MTL4ComputeCommandEncoder_fillBuffer) \
  /* 195 */ POOLED(_MTL4ComputeCommandEncoder_generateMipmaps) \
  /* 196 */ POOLED(_MTL4Compiler_newRenderPipelineState) \
  /* 197 */ POOLED(_MTLResidencySet_addAllocation) \
  /* 198 */ POOLED(_MTLResidencySet_commit) \
  /* 199 */ POOLED(_MTLResidencySet_requestResidency) \
  /* 200 */ RAW(_removed_call) \
  /* 201 */ POOLED(_MetalDrawable_present) \
  /* 202 */ RAW(_removed_call) \
  /* 203 */ POOLED(_MTL4CommandEncoder_barrier) \
  /* 204 */ POOLED(_MTLResidencySet_removeAllocation) \
  /* 205 */ POOLED(_MetalLayer_residencySet) \
  /* 206 */ POOLED(_MTL4CommandQueue_addResidencySet) \
  /* 207 */ POOLED(_MTL4CommandQueue_removeResidencySet) \
  /* 208 */ POOLED(_MTL4RenderCommandEncoder_encodeCommands) \
  /* 209 */ POOLED(_MTLDevice_newMTL4SpatialScaler) \
  /* 210 */ POOLED(_MTL4CommandBuffer_encodeSpatialScale) \
  /* 211 */ POOLED(_MetalDrawable_presentAfterMinimumDuration) \
  /* 212 */ POOLED(_MetalView_visibility) \
  /* 213 */ POOLED(_MetalDrawable_presentTracked) \
  /* 214 */ POOLED(_MetalPresentStream_drain) \
  /* 215 */ POOLED(_MetalView_presentInfo) \
  /* 216 */ POOLED(_MetalPresentStream_create) \
  /* 217 */ POOLED(_MetalPresentStream_release) \
  /* 218 */ RAW(_D9MT_processDetach) \
  /* 219 */ RAW(_D9MT_exitTrace) \
  /* 220 */ POOLED(_MTLDevice_newOverlayPipeline) \
  /* 221 */ POOLED(_MetalDrawable_overlayScale) \
  /* 222 */ POOLED(_D9MT_flushCaches) \
  /* 223 */ POOLED(_D9MT_powerState) \
  /* 224 */ RAW(_D9MT_setPsoCompilers)

#define D9MT_POOLED(fn) \
  static NTSTATUS fn##_pooled(void *obj) { \
    NTSTATUS status; \
    @autoreleasepool { status = fn(obj); } \
    return status; \
  }
#define D9MT_NOTHING(fn)
D9MT_UNIX_CALLS(D9MT_POOLED, D9MT_NOTHING)

#define D9MT_POOLED_ROW(fn) &fn##_pooled,
#define D9MT_RAW_ROW(fn) &fn,

const void *__wine_unix_call_funcs[] = {
    D9MT_UNIX_CALLS(D9MT_POOLED_ROW, D9MT_RAW_ROW)
};

#ifndef DXMT_NATIVE
const void *__wine_unix_call_wow64_funcs[] = {
    D9MT_UNIX_CALLS(D9MT_POOLED_ROW, D9MT_RAW_ROW)
};
#endif
