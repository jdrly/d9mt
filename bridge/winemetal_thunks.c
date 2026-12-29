/*
 * Derived from DXMT src/winemetal/winemetal_thunks.c (https://github.com/3Shain/dxmt)
 * Copyright (c) 2023-2026 Feifan He for CodeWeavers
 * SPDX-License-Identifier: LGPL-2.1-or-later (see bridge/LICENSE, bridge/COPYING.LIB)
 *
 * Changed for d9mt by:
 *   neo773 (d9mt-v2), 2026-07 to 2026-08
 *   Jan Drlý and contributors (d9mt), 2026-10
 * The changes are listed in bridge/UPSTREAM; the git history has each one with its date.
 */

#ifdef _WIN32
#define WINEMETAL_API __declspec(dllexport)
#else
#define WINEMETAL_API
#endif

#include "winemetal_thunks.h"
#include <wineunixlib.h>
#include "assert.h"
#include "string.h"

#ifdef NDEBUG
#define UNIX_CALL(code, params) WINE_UNIX_CALL(code, params)
#else
#include <stdio.h>
#define UNIX_CALL(code, params)                                                                                        \
  {                                                                                                                    \
    NTSTATUS status = WINE_UNIX_CALL(code, params);                                                                    \
    if (status) {                                                                                                      \
      fprintf(stderr, "winemetal: unix call %d FAILED status=0x%x\n", (int)(code), (unsigned)status);                  \
      fflush(stderr);                                                                                                  \
      /* retain/release (0/1) failing at teardown leaks instead of aborting. */                                        \
      assert(((code) == 0 || (code) == 1) && "unix call failed");                                                      \
    }                                                                                                                  \
  }
#endif

#define PtrToUInt64(v) ((uint64_t)(uintptr_t)(v))

WINEMETAL_API void
NSObject_retain(obj_handle_t obj) {
  UNIX_CALL(0, &obj);
}

WINEMETAL_API void
NSObject_release(obj_handle_t obj) {
  UNIX_CALL(1, &obj);
}

WINEMETAL_API obj_handle_t
NSArray_object(obj_handle_t array, uint64_t index) {
  struct unixcall_generic_obj_uint64_obj_ret params;
  params.handle = array;
  params.arg = index;
  params.ret = 0;
  UNIX_CALL(2, &params);
  return params.ret;
}

WINEMETAL_API uint64_t
NSArray_count(obj_handle_t array) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = array;
  params.ret = 0;
  UNIX_CALL(3, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
WMTCopyAllDevices() {
  struct unixcall_generic_obj_ret params;
  params.ret = 0;
  UNIX_CALL(4, &params);
  return params.ret;
}

WINEMETAL_API uint64_t
MTLDevice_recommendedMaxWorkingSetSize(obj_handle_t device) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = device;
  params.ret = 0;
  UNIX_CALL(5, &params);
  return params.ret;
}

WINEMETAL_API uint64_t
MTLDevice_currentAllocatedSize(obj_handle_t device) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = device;
  params.ret = 0;
  UNIX_CALL(6, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLDevice_name(obj_handle_t device) {
  struct unixcall_generic_obj_obj_ret params;
  params.handle = device;
  params.ret = 0;
  UNIX_CALL(7, &params);
  return params.ret;
}

WINEMETAL_API uint32_t
NSString_getCString(obj_handle_t str, char *buffer, uint64_t maxLength, enum WMTStringEncoding encoding) {
  struct unixcall_nsstring_getcstring params;
  params.str = str;
  params.buffer_ptr = PtrToUInt64(buffer);
  params.max_length = maxLength;
  params.encoding = encoding;
  UNIX_CALL(8, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLDevice_newSharedEvent(obj_handle_t device) {
  struct unixcall_generic_obj_obj_ret params;
  params.handle = device;
  params.ret = 0;
  UNIX_CALL(15, &params);
  return params.ret;
}

WINEMETAL_API uint64_t
MTLSharedEvent_signaledValue(obj_handle_t event) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = event;
  params.ret = 0;
  UNIX_CALL(16, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLDevice_newBuffer(obj_handle_t device, struct WMTBufferInfo *info) {
  struct unixcall_mtldevice_newbuffer params;
  params.device = device;
  WMT_MEMPTR_SET(params.info, info);
  UNIX_CALL(18, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLDevice_newSamplerState(obj_handle_t device, struct WMTSamplerInfo *info) {
  struct unixcall_mtldevice_newsamplerstate params;
  params.device = device;
  WMT_MEMPTR_SET(params.info, info);
  UNIX_CALL(19, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLDevice_newDepthStencilState(obj_handle_t device, const struct WMTDepthStencilInfo *info) {
  struct unixcall_mtldevice_newdepthstencilstate params;
  params.device = device;
  WMT_MEMPTR_SET(params.info, info);
  UNIX_CALL(20, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLDevice_newTexture(obj_handle_t device, struct WMTTextureInfo *info) {
  struct unixcall_mtldevice_newtexture params;
  params.device = device;
  WMT_MEMPTR_SET(params.info, info);
  UNIX_CALL(21, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLBuffer_newTexture(obj_handle_t buffer, struct WMTTextureInfo *info, uint64_t offset, uint64_t bytes_per_row) {
  struct unixcall_mtlbuffer_newtexture params;
  params.buffer = buffer;
  WMT_MEMPTR_SET(params.info, info);
  params.offset = offset;
  params.bytes_per_row = bytes_per_row;
  UNIX_CALL(22, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLTexture_newTextureView(
    obj_handle_t texture, enum WMTPixelFormat format, enum WMTTextureType texture_type, uint16_t level_start,
    uint16_t level_count, uint16_t slice_start, uint16_t slice_count, struct WMTTextureSwizzleChannels swizzle,
    uint64_t *out_gpu_resource_id
) {
  struct unixcall_mtltexture_newtextureview params;
  params.texture = texture;
  params.format = format;
  params.texture_type = texture_type;
  params.level_start = level_start;
  params.level_count = level_count;
  params.slice_start = slice_start;
  params.slice_count = slice_count;
  params.swizzle = swizzle;
  UNIX_CALL(23, &params);
  *out_gpu_resource_id = params.gpu_resource_id;
  return params.ret;
}

WINEMETAL_API uint64_t
MTLDevice_minimumLinearTextureAlignmentForPixelFormat(obj_handle_t device, enum WMTPixelFormat format) {
  struct unixcall_generic_obj_uint64_uint64_ret params;
  params.handle = device;
  params.arg = (uint64_t)format;
  params.ret = 0;
  UNIX_CALL(24, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLDevice_newLibrary(
    obj_handle_t device, obj_handle_t data, obj_handle_t *err_out
) {
  struct unixcall_mtldevice_newlibrary params;
  params.device = device;
  params.data = data;
  params.ret_error = 0;
  params.ret_library = 0;
  UNIX_CALL(25, &params);
  if (err_out)
    *err_out = params.ret_error;
  return params.ret_library;
}

WINEMETAL_API uint64_t
NSString_lengthOfBytesUsingEncoding(obj_handle_t str, enum WMTStringEncoding encoding) {
  struct unixcall_generic_obj_uint64_uint64_ret params;
  params.handle = str;
  params.arg = (uint64_t)(encoding);
  params.ret = 0;
  UNIX_CALL(27, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
NSObject_description(obj_handle_t nserror) {
  struct unixcall_generic_obj_obj_ret params;
  params.handle = nserror;
  UNIX_CALL(28, &params);
  return params.ret;
}

WINEMETAL_API void
MTLCommandEncoder_endEncoding(obj_handle_t encoder) {
  struct unixcall_generic_obj_noret params;
  params.handle = encoder;
  UNIX_CALL(33, &params);
  return;
}

WINEMETAL_API enum WMTPixelFormat
MTLTexture_pixelFormat(obj_handle_t texture) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = texture;
  params.ret = 0;
  UNIX_CALL(39, &params);
  return (enum WMTPixelFormat)params.ret;
}

WINEMETAL_API enum WMTTextureUsage
MTLTexture_usage(obj_handle_t texture) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = texture;
  params.ret = 0;
  UNIX_CALL(83, &params);
  return (enum WMTTextureUsage)params.ret;
}

WINEMETAL_API uint64_t
MTLTexture_width(obj_handle_t texture) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = texture;
  params.ret = 0;
  UNIX_CALL(40, &params);
  return params.ret;
}
WINEMETAL_API uint64_t
MTLTexture_height(obj_handle_t texture) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = texture;
  params.ret = 0;
  UNIX_CALL(41, &params);
  return params.ret;
}
WINEMETAL_API uint64_t
MTLTexture_depth(obj_handle_t texture) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = texture;
  params.ret = 0;
  UNIX_CALL(42, &params);
  return params.ret;
}
WINEMETAL_API uint64_t
MTLTexture_arrayLength(obj_handle_t texture) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = texture;
  params.ret = 0;
  UNIX_CALL(43, &params);
  return params.ret;
}
WINEMETAL_API uint64_t
MTLTexture_mipmapLevelCount(obj_handle_t texture) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = texture;
  params.ret = 0;
  UNIX_CALL(44, &params);
  return params.ret;
}
WINEMETAL_API void
MTLTexture_replaceRegion(
    obj_handle_t texture, struct WMTOrigin origin, struct WMTSize size, uint64_t level, uint64_t slice,
    struct WMTMemoryPointer data, uint64_t bytes_per_row, uint64_t bytes_per_image
) {
  struct unixcall_mtltexture_replaceregion params;
  params.texture = texture;
  params.origin = origin;
  params.size = size;
  params.level = level;
  params.slice = slice;
  params.data = data;
  params.bytes_per_row = bytes_per_row;
  params.bytes_per_image = bytes_per_image;
  UNIX_CALL(45, &params);
}

WINEMETAL_API void
MTLBuffer_didModifyRange(obj_handle_t buffer, uint64_t start, uint64_t length) {
  struct unixcall_generic_obj_uint64_uint64_ret params;
  params.handle = buffer;
  params.arg = start;
  params.ret = length;
  UNIX_CALL(46, &params);
}

WINEMETAL_API bool
MTLDevice_supportsFamily(obj_handle_t device, enum WMTGPUFamily gpu_family) {
  struct unixcall_generic_obj_uint64_uint64_ret params;
  params.handle = device;
  params.arg = gpu_family;
  params.ret = 0;
  UNIX_CALL(49, &params);
  return params.ret;
}

WINEMETAL_API bool
MTLDevice_supportsBCTextureCompression(obj_handle_t device) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = device;
  params.ret = 0;
  UNIX_CALL(50, &params);
  return params.ret;
}

WINEMETAL_API bool
MTLDevice_supportsTextureSampleCount(obj_handle_t device, uint8_t sample_count) {
  struct unixcall_generic_obj_uint64_uint64_ret params;
  params.handle = device;
  params.arg = sample_count;
  params.ret = 0;
  UNIX_CALL(51, &params);
  return params.ret;
}

WINEMETAL_API bool
MTLDevice_hasUnifiedMemory(obj_handle_t device) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = device;
  params.ret = 0;
  UNIX_CALL(52, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLCaptureManager_sharedCaptureManager() {
  struct unixcall_generic_obj_ret params;
  params.ret = NULL_OBJECT_HANDLE;
  UNIX_CALL(53, &params);
  return params.ret;
}

WINEMETAL_API bool
MTLCaptureManager_startCapture(obj_handle_t mgr, struct WMTCaptureInfo *info) {
  struct unixcall_mtlcapturemanager_startcapture params;
  params.capture_manager = mgr;
  WMT_MEMPTR_SET(params.info, info);
  UNIX_CALL(54, &params);
  return params.ret;
}

WINEMETAL_API void
MTLCaptureManager_stopCapture(obj_handle_t mgr) {
  struct unixcall_generic_obj_noret params;
  params.handle = mgr;
  UNIX_CALL(55, &params);
}

WINEMETAL_API obj_handle_t
NSString_string(const char *data, enum WMTStringEncoding encoding) {
  struct unixcall_nsstring_string params;
  WMT_MEMPTR_SET(params.buffer_ptr, data);
  params.encoding = encoding;
  params.ret = NULL_OBJECT_HANDLE;
  UNIX_CALL(60, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
NSString_alloc_init(const char *data, enum WMTStringEncoding encoding) {
  struct unixcall_nsstring_string params;
  WMT_MEMPTR_SET(params.buffer_ptr, data);
  params.encoding = encoding;
  params.ret = NULL_OBJECT_HANDLE;
  UNIX_CALL(61, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MetalDrawable_textureInfo(obj_handle_t drawable, bool *framebuffer_only, uint32_t *format) {
  struct unixcall_drawable_texture params = {drawable, 0, 1, 0};
  UNIX_CALL(66, &params);
  if (framebuffer_only)
    *framebuffer_only = params.framebuffer_only;
  if (format)
    *format = params.format;
  return params.ret;
}

WINEMETAL_API obj_handle_t
MetalLayer_nextDrawable(obj_handle_t layer) {
  struct unixcall_generic_obj_obj_ret params;
  params.handle = layer;
  params.ret = NULL_OBJECT_HANDLE;
  UNIX_CALL(67, &params);
  return params.ret;
}

WINEMETAL_API void
MetalLayer_setProps(obj_handle_t layer, const struct WMTLayerProps *props) {
  struct unixcall_generic_obj_constptr_noret params;
  params.handle = layer;
  WMT_MEMPTR_SET(params.arg, props);
  UNIX_CALL(70, &params);
}

WINEMETAL_API void
MetalLayer_getProps(obj_handle_t layer, struct WMTLayerProps *props) {
  struct unixcall_generic_obj_ptr_noret params;
  params.handle = layer;
  WMT_MEMPTR_SET(params.arg, props);
  UNIX_CALL(71, &params);
}

WINEMETAL_API obj_handle_t
CreateMetalViewFromHWND(intptr_t hwnd, obj_handle_t device, obj_handle_t *layer) {
  struct unixcall_create_metal_view_from_hwnd params;
  params.hwnd = (uint64_t)(uintptr_t)hwnd;
  params.device = device;
  params.ret_layer = NULL_OBJECT_HANDLE;
  params.ret_view = NULL_OBJECT_HANDLE;
  UNIX_CALL(72, &params);
  *layer = params.ret_layer;
  return params.ret_view;
}

WINEMETAL_API void
ReleaseMetalView(obj_handle_t view) {
  struct unixcall_generic_obj_noret params;
  params.handle = view;
  UNIX_CALL(73, &params);
}

WINEMETAL_API void
MTLCommandEncoder_setLabel(obj_handle_t encoder, obj_handle_t label) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = encoder;
  params.arg = label;
  UNIX_CALL(86, &params);
}

WINEMETAL_API void
MTLDevice_setShouldMaximizeConcurrentCompilation(obj_handle_t device, bool value) {
  struct unixcall_generic_obj_uint64_noret params;
  params.handle = device;
  params.arg = value;
  UNIX_CALL(87, &params);
}

WINEMETAL_API obj_handle_t
MTLDevice_newFence(obj_handle_t device) {
  struct unixcall_generic_obj_obj_ret params;
  params.handle = device;
  params.ret = 0;
  UNIX_CALL(109, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLDevice_newEvent(obj_handle_t device) {
  struct unixcall_generic_obj_obj_ret params;
  params.handle = device;
  params.ret = 0;
  UNIX_CALL(110, &params);
  return params.ret;
}

WINEMETAL_API void
MTLBuffer_updateContents(obj_handle_t buffer, uint64_t offset, struct WMTConstMemoryPointer data, uint64_t length) {
  struct unixcall_mtlbuffer_updatecontents params;
  params.buffer = buffer;
  params.offset = offset;
  params.data = data;
  params.length = length;
  UNIX_CALL(111, &params);
}

WINEMETAL_API void
WMTGetOSVersion(uint64_t *major, uint64_t *minor, uint64_t *patch) {
  struct unixcall_get_os_version params;
  UNIX_CALL(115, &params);
  if (major)
    *major = params.ret_major;
  if (minor)
    *minor = params.ret_minor;
  if (patch)
    *patch = params.ret_patch;
}

WINEMETAL_API obj_handle_t
DispatchData_alloc_init(uint64_t native_ptr, uint64_t length) {
  struct unixcall_generic_obj_uint64_obj_ret params;
  params.handle = native_ptr;
  params.arg = length;
  UNIX_CALL(118, &params);
  return params.ret;
}

WINEMETAL_API bool
WMTSetMetalShaderCachePath(const char *path) {
  struct unixcall_setmetalcachepath params;
  WMT_MEMPTR_SET(params.path, path);
  params.ret_success = 0;
  UNIX_CALL(123, &params);
  return params.ret_success;
}

WINEMETAL_API uint64_t
MTLDevice_registryID(obj_handle_t device) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = device;
  params.ret = 0;
  UNIX_CALL(129, &params);
  return params.ret;
}

WINEMETAL_API bool
MTLSharedEvent_waitUntilSignaledValue(obj_handle_t event, uint64_t value, uint64_t timeout) {
  struct unixcall_mtlsharedevent_waituntilsignaledvalue params;
  params.event = event;
  params.value = value;
  params.timeout_ms = timeout;
  params.ret_timeout = 0;
  UNIX_CALL(130, &params);
  return params.ret_timeout;
}

static obj_handle_t
wmt_mtl4_device_new(obj_handle_t device, uint32_t code) {
  struct unixcall_generic_obj_obj_ret params;
  params.handle = device;
  params.ret = 0;
  UNIX_CALL(code, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLDevice_newMTL4CommandQueue(obj_handle_t device) {
  return wmt_mtl4_device_new(device, 157);
}

WINEMETAL_API obj_handle_t
MTLDevice_newCommandAllocator(obj_handle_t device) {
  return wmt_mtl4_device_new(device, 158);
}

WINEMETAL_API obj_handle_t
MTLDevice_newMTL4CommandBuffer(obj_handle_t device) {
  return wmt_mtl4_device_new(device, 159);
}

WINEMETAL_API obj_handle_t
MTLDevice_newArgumentTable(obj_handle_t device, const struct WMTArgTableInfo *info) {
  struct unixcall_mtl4_new_from_desc params;
  params.device = device;
  WMT_MEMPTR_SET(params.info, info);
  params.ret = 0;
  UNIX_CALL(160, &params);
  return params.ret;
}

WINEMETAL_API obj_handle_t
MTLDevice_newMTL4Compiler(obj_handle_t device) {
  return wmt_mtl4_device_new(device, 161);
}

WINEMETAL_API obj_handle_t
MTLDevice_newResidencySet(obj_handle_t device, const struct WMTResidencySetInfo *info) {
  struct unixcall_mtl4_new_from_desc params;
  params.device = device;
  WMT_MEMPTR_SET(params.info, info);
  params.ret = 0;
  UNIX_CALL(162, &params);
  return params.ret;
}

WINEMETAL_API void
MTL4CommandAllocator_reset(obj_handle_t allocator) {
  struct unixcall_generic_obj_noret params;
  params.handle = allocator;
  UNIX_CALL(163, &params);
}

WINEMETAL_API void
MTL4CommandBuffer_beginCommandBuffer(obj_handle_t cmdbuf, obj_handle_t allocator) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = cmdbuf;
  params.arg = allocator;
  UNIX_CALL(164, &params);
}

WINEMETAL_API void
MTL4CommandBuffer_endCommandBuffer(obj_handle_t cmdbuf) {
  struct unixcall_generic_obj_noret params;
  params.handle = cmdbuf;
  UNIX_CALL(165, &params);
}

WINEMETAL_API void
MTL4CommandQueue_commit(obj_handle_t queue, const obj_handle_t *cmdbufs, uint64_t count) {
  MTL4CommandQueue_commitTimed(queue, cmdbufs, count, NULL);
}

WINEMETAL_API void
MTL4CommandQueue_commitTimed(obj_handle_t queue, const obj_handle_t *cmdbufs, uint64_t count,
                             struct WMTOverlayTiming *timing) {
  struct unixcall_mtl4_queue_commit params;
  WMT_MEMPTR_SET(params.timing, timing);
  params.queue = queue;
  WMT_MEMPTR_SET(params.cmdbufs, cmdbufs);
  params.count = count;
  UNIX_CALL(167, &params);
}

WINEMETAL_API void
MTL4CommandQueue_waitForDrawable(obj_handle_t queue, obj_handle_t drawable) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = queue;
  params.arg = drawable;
  UNIX_CALL(168, &params);
}

WINEMETAL_API void
MTL4CommandQueue_signalDrawable(obj_handle_t queue, obj_handle_t drawable) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = queue;
  params.arg = drawable;
  UNIX_CALL(169, &params);
}

WINEMETAL_API void
MTL4CommandQueue_signalEvent(obj_handle_t queue, obj_handle_t event, uint64_t value) {
  struct unixcall_generic_obj_obj_uint64_noret params;
  params.handle = queue;
  params.arg0 = event;
  params.arg1 = value;
  UNIX_CALL(170, &params);
}

WINEMETAL_API void
MTL4ArgumentTable_setAddress(obj_handle_t table, uint64_t gpu_address, uint64_t index) {
  struct unixcall_mtl4_argtable_setaddress params;
  params.table = table;
  params.gpu_address = gpu_address;
  params.stride = 0;
  params.index = index;
  UNIX_CALL(172, &params);
}

WINEMETAL_API void
MTL4ArgumentTable_setTexture(obj_handle_t table, uint64_t gpu_resource_id, uint64_t index) {
  struct unixcall_mtl4_argtable_setresource params;
  params.table = table;
  params.gpu_resource_id = gpu_resource_id;
  params.index = index;
  UNIX_CALL(174, &params);
}

WINEMETAL_API void
MTL4ArgumentTable_setSamplerState(obj_handle_t table, uint64_t gpu_resource_id, uint64_t index) {
  struct unixcall_mtl4_argtable_setresource params;
  params.table = table;
  params.gpu_resource_id = gpu_resource_id;
  params.index = index;
  UNIX_CALL(175, &params);
}

WINEMETAL_API obj_handle_t
MTL4CommandBuffer_renderCommandEncoder(obj_handle_t cmdbuf, struct WMTRenderPassInfo *info) {
  struct unixcall_generic_obj_uint64_obj_ret params;
  params.handle = cmdbuf;
  params.arg = PtrToUInt64(info);
  params.ret = 0;
  UNIX_CALL(176, &params);
  return params.ret;
}

WINEMETAL_API void
MTL4RenderCommandEncoder_setArgumentTable(obj_handle_t encoder, obj_handle_t table, uint64_t stages) {
  struct unixcall_mtl4_setargumenttable params;
  params.encoder = encoder;
  params.table = table;
  params.stages = stages;
  UNIX_CALL(177, &params);
}

WINEMETAL_API void
MTL4RenderCommandEncoder_setRenderPipelineState(obj_handle_t encoder, obj_handle_t pso) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = encoder;
  params.arg = pso;
  UNIX_CALL(178, &params);
}

WINEMETAL_API void
MTL4RenderCommandEncoder_setViewport(obj_handle_t encoder, struct WMTViewport viewport) {
  struct unixcall_mtl4_setviewport params;
  params.encoder = encoder;
  params.viewport = viewport;
  UNIX_CALL(179, &params);
}

WINEMETAL_API void
MTL4RenderCommandEncoder_setScissorRect(obj_handle_t encoder, struct WMTScissorRect rect) {
  struct unixcall_mtl4_setscissorrect params;
  params.encoder = encoder;
  params.rect = rect;
  UNIX_CALL(180, &params);
}

WINEMETAL_API void
MTL4RenderCommandEncoder_setDepthStencilState(obj_handle_t encoder, obj_handle_t dss) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = encoder;
  params.arg = dss;
  UNIX_CALL(181, &params);
}

WINEMETAL_API void
MTL4RenderCommandEncoder_setStencilReferenceValue(obj_handle_t encoder, uint32_t reference) {
  struct unixcall_generic_obj_uint64_noret params;
  params.handle = encoder;
  params.arg = (uint64_t)reference;
  UNIX_CALL(186, &params);
}

WINEMETAL_API void
MTL4RenderCommandEncoder_drawPrimitives(
    obj_handle_t encoder, enum WMTPrimitiveType primitive, uint64_t vertex_start, uint64_t vertex_count,
    uint64_t instance_count, uint64_t base_instance
) {
  struct unixcall_mtl4_draw params;
  params.encoder = encoder;
  params.primitive = (uint64_t)primitive;
  params.vertex_start = vertex_start;
  params.vertex_count = vertex_count;
  params.instance_count = instance_count;
  params.base_instance = base_instance;
  UNIX_CALL(187, &params);
}

WINEMETAL_API obj_handle_t
MTL4CommandBuffer_computeCommandEncoder(obj_handle_t cmdbuf) {
  struct unixcall_generic_obj_obj_ret params;
  params.handle = cmdbuf;
  params.ret = 0;
  UNIX_CALL(189, &params);
  return params.ret;
}

WINEMETAL_API void
MTL4ComputeCommandEncoder_copyFromBufferToBuffer(
    obj_handle_t encoder, obj_handle_t src, uint64_t src_offset, obj_handle_t dst, uint64_t dst_offset, uint64_t size
) {
  struct unixcall_mtl4_copy_buf_buf params;
  params.encoder = encoder;
  params.src = src;
  params.dst = dst;
  params.src_offset = src_offset;
  params.dst_offset = dst_offset;
  params.size = size;
  UNIX_CALL(190, &params);
}

WINEMETAL_API void
MTL4ComputeCommandEncoder_copyFromBufferToTexture(
    obj_handle_t encoder, obj_handle_t src_buffer, uint64_t src_offset, uint64_t src_bytes_per_row,
    uint64_t src_bytes_per_image, struct WMTSize src_size, obj_handle_t dst_texture, uint64_t dst_slice,
    uint64_t dst_level, struct WMTOrigin dst_origin
) {
  struct unixcall_mtl4_copy_buf_tex params;
  params.encoder = encoder;
  params.src_buffer = src_buffer;
  params.dst_texture = dst_texture;
  params.src_offset = src_offset;
  params.src_bytes_per_row = src_bytes_per_row;
  params.src_bytes_per_image = src_bytes_per_image;
  params.src_size = src_size;
  params.dst_slice = dst_slice;
  params.dst_level = dst_level;
  params.dst_origin = dst_origin;
  UNIX_CALL(191, &params);
}

WINEMETAL_API void
MTL4ComputeCommandEncoder_copyFromTextureToTexture(
    obj_handle_t encoder, obj_handle_t src, uint64_t src_slice, uint64_t src_level, struct WMTOrigin src_origin,
    struct WMTSize src_size, obj_handle_t dst, uint64_t dst_slice, uint64_t dst_level, struct WMTOrigin dst_origin
) {
  struct unixcall_mtl4_copy_tex_tex params;
  params.encoder = encoder;
  params.src = src;
  params.dst = dst;
  params.src_slice = src_slice;
  params.src_level = src_level;
  params.src_origin = src_origin;
  params.src_size = src_size;
  params.dst_slice = dst_slice;
  params.dst_level = dst_level;
  params.dst_origin = dst_origin;
  UNIX_CALL(192, &params);
}

WINEMETAL_API void
MTL4ComputeCommandEncoder_copyFromTextureToBuffer(
    obj_handle_t encoder, obj_handle_t src_texture, uint64_t src_slice, uint64_t src_level, struct WMTOrigin src_origin,
    struct WMTSize src_size, obj_handle_t dst_buffer, uint64_t dst_offset, uint64_t dst_bytes_per_row,
    uint64_t dst_bytes_per_image
) {
  struct unixcall_mtl4_copy_tex_buf params;
  params.encoder = encoder;
  params.src_texture = src_texture;
  params.dst_buffer = dst_buffer;
  params.src_slice = src_slice;
  params.src_level = src_level;
  params.src_origin = src_origin;
  params.src_size = src_size;
  params.dst_offset = dst_offset;
  params.dst_bytes_per_row = dst_bytes_per_row;
  params.dst_bytes_per_image = dst_bytes_per_image;
  UNIX_CALL(193, &params);
}

WINEMETAL_API void
MTL4ComputeCommandEncoder_fillBuffer(obj_handle_t encoder, obj_handle_t buffer, uint64_t offset, uint64_t length, uint32_t value) {
  struct unixcall_mtl4_fillbuffer params;
  params.encoder = encoder;
  params.buffer = buffer;
  params.offset = offset;
  params.length = length;
  params.value = value;
  params.padding = 0;
  UNIX_CALL(194, &params);
}

WINEMETAL_API void
MTL4ComputeCommandEncoder_generateMipmaps(obj_handle_t encoder, obj_handle_t texture) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = encoder;
  params.arg = texture;
  UNIX_CALL(195, &params);
}

WINEMETAL_API obj_handle_t
MTL4Compiler_newRenderPipelineState(obj_handle_t compiler, const struct WMTMtl4RenderPipelineInfo *info, obj_handle_t *err_out) {
  struct unixcall_mtl4_newrenderpso params;
  params.compiler = compiler;
  WMT_MEMPTR_SET(params.info, info);
  params.ret_error = 0;
  params.ret_pso = 0;
  UNIX_CALL(196, &params);
  if (err_out)
    *err_out = params.ret_error;
  return params.ret_pso;
}

WINEMETAL_API void
MTLResidencySet_addAllocation(obj_handle_t residency_set, obj_handle_t resource) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = residency_set;
  params.arg = resource;
  UNIX_CALL(197, &params);
}

WINEMETAL_API void
MTLResidencySet_commit(obj_handle_t residency_set) {
  struct unixcall_generic_obj_noret params;
  params.handle = residency_set;
  UNIX_CALL(198, &params);
}

WINEMETAL_API void
MTLResidencySet_requestResidency(obj_handle_t residency_set) {
  struct unixcall_generic_obj_noret params;
  params.handle = residency_set;
  UNIX_CALL(199, &params);
}

WINEMETAL_API void
MetalDrawable_present(obj_handle_t drawable) {
  struct unixcall_generic_obj_noret params;
  params.handle = drawable;
  UNIX_CALL(201, &params);
}

WINEMETAL_API uint64_t
MetalView_visibility(obj_handle_t view) {
  struct unixcall_generic_obj_uint64_ret params;
  params.handle = view;
  params.ret = 0;
  UNIX_CALL(212, &params);
  return params.ret;
}

WINEMETAL_API void
MetalDrawable_presentTracked(obj_handle_t drawable, obj_handle_t stream, double after, uint32_t flags) {
  struct unixcall_present_tracked params;
  params.drawable = drawable;
  params.stream = stream;
  params.after = after;
  params.flags = flags;
  params.pad = 0;
  UNIX_CALL(213, &params);
}

WINEMETAL_API uint32_t
MetalPresentStream_drain(obj_handle_t stream, struct WMTPresentRecord *out, uint32_t max, uint64_t *pending,
                         uint64_t *lost_new) {
  struct unixcall_present_drain params;
  params.stream = stream;
  WMT_MEMPTR_SET(params.out, out);
  params.max = max;
  params.ret = 0;
  params.pending = 0;
  params.lost_new = 0;
  UNIX_CALL(214, &params);
  if (pending)
    *pending = params.pending;
  if (lost_new)
    *lost_new = params.lost_new;
  return params.ret;
}

WINEMETAL_API void
MetalView_presentInfo(obj_handle_t view, struct WMTViewPresentInfo *info) {
  struct unixcall_generic_obj_ptr_noret params;
  params.handle = view;
  WMT_MEMPTR_SET(params.arg, info);
  UNIX_CALL(215, &params);
}

WINEMETAL_API obj_handle_t
MetalPresentStream_create(void) {
  struct unixcall_present_stream params;
  params.stream = 0;
  UNIX_CALL(216, &params);
  return params.stream;
}

WINEMETAL_API void
MetalPresentStream_release(obj_handle_t stream) {
  struct unixcall_present_stream params;
  params.stream = stream;
  UNIX_CALL(217, &params);
}

WINEMETAL_API void
MetalDrawable_presentAfterMinimumDuration(obj_handle_t drawable, double after) {
  struct unixcall_generic_obj_obj_double_noret params;
  params.handle = drawable;
  params.arg0 = 0;
  params.arg1 = after;
  UNIX_CALL(211, &params);
}

WINEMETAL_API void
MTL4CommandEncoder_barrier(obj_handle_t encoder, uint64_t after_stages,
                           uint64_t before_queue_stages, uint64_t visibility_options) {
  struct unixcall_mtl4_barrier params;
  params.encoder = encoder;
  params.after_stages = after_stages;
  params.before_stages = before_queue_stages;
  params.visibility = visibility_options;
  UNIX_CALL(203, &params);
}

WINEMETAL_API void
MTLResidencySet_removeAllocation(obj_handle_t residency_set, obj_handle_t resource) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = residency_set;
  params.arg = resource;
  UNIX_CALL(204, &params);
}

WINEMETAL_API obj_handle_t
MetalLayer_residencySet(obj_handle_t layer) {
  struct unixcall_generic_obj_obj_ret params;
  params.handle = layer;
  params.ret = NULL_OBJECT_HANDLE;
  UNIX_CALL(205, &params);
  return params.ret;
}

WINEMETAL_API void
MTL4CommandQueue_addResidencySet(obj_handle_t queue, obj_handle_t residency_set) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = queue;
  params.arg = residency_set;
  UNIX_CALL(206, &params);
}

WINEMETAL_API void
MTL4CommandQueue_removeResidencySet(obj_handle_t queue, obj_handle_t residency_set) {
  struct unixcall_generic_obj_obj_noret params;
  params.handle = queue;
  params.arg = residency_set;
  UNIX_CALL(207, &params);
}

WINEMETAL_API void
MTL4RenderCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *cmd_head) {
  struct unixcall_generic_obj_cmd_noret params;
  params.encoder = encoder;
  WMT_MEMPTR_SET(params.cmd_head, cmd_head);
  UNIX_CALL(208, &params);
}

WINEMETAL_API enum WMTFXStatus
MTLDevice_newMTL4SpatialScaler(obj_handle_t device, obj_handle_t compiler, struct WMTFXSlot *slot) {
  struct unixcall_mtldevice_new_mtl4fxspatialscaler params;
  params.device = device;
  params.compiler = compiler;
  WMT_MEMPTR_SET(params.slot, slot);
  params.status = WMTFXCreationFailed;
  UNIX_CALL(209, &params);
  return params.status;
}

WINEMETAL_API bool
MTL4CommandBuffer_encodeSpatialScale(
    obj_handle_t cmdbuf, obj_handle_t allocator, obj_handle_t scaler, obj_handle_t color, obj_handle_t output
) {
  struct unixcall_mtl4commandbuffer_spatial_scale params;
  params.allocator = allocator;
  params.cmdbuf = cmdbuf;
  params.scaler = scaler;
  params.color = color;
  params.output = output;
  params.success = 0;
  UNIX_CALL(210, &params);
  return params.success;
}

WINEMETAL_API void
MTLDevice_newOverlayPipeline(obj_handle_t device, obj_handle_t compiler, struct WMTOverlayPipeline *out) {
  struct unixcall_overlay_pipeline params;
  params.device = device;
  params.compiler = compiler;
  WMT_MEMPTR_SET(params.out, out);
  UNIX_CALL(220, &params);
}

WINEMETAL_API float
MetalDrawable_overlayScale(obj_handle_t drawable) {
  struct unixcall_overlay_scale params = { drawable, 1 };
  UNIX_CALL(221, &params);
  return (float)params.scale;
}

WINEMETAL_API uint32_t
D9MT_flushCaches(void) {
  struct unixcall_flush_caches params = { 0 };
  UNIX_CALL(222, &params);
  return (uint32_t)params.flushed;
}

WINEMETAL_API uint32_t
D9MT_powerState(void) {
  struct unixcall_power_state params = { 0 };
  UNIX_CALL(223, &params);
  return (uint32_t)params.state;
}

WINEMETAL_API void
D9MT_setPsoCompilers(uint32_t count) {
  struct unixcall_pso_compilers params = { count };
  UNIX_CALL(224, &params);
}
