/*
 * Derived from DXMT src/winemetal/winemetal_thunks.h (https://github.com/3Shain/dxmt)
 * Copyright (c) 2023-2026 Feifan He for CodeWeavers
 * SPDX-License-Identifier: LGPL-2.1-or-later (see bridge/LICENSE, bridge/COPYING.LIB)
 *
 * Changed for d9mt by:
 *   neo773 (d9mt-v2), 2026-07 to 2026-08
 *   Jan Drlý and contributors (d9mt), 2026-10
 * The changes are listed in bridge/UPSTREAM; the git history has each one with its date.
 */

#ifndef __WINEMETAL_THUNKS_H
#define __WINEMETAL_THUNKS_H

#include "winemetal.h"

#pragma pack(push, 8)

struct unixcall_generic_obj_ret {
  obj_handle_t ret;
};

struct unixcall_generic_obj_noret {
  obj_handle_t handle;
};

struct unixcall_drawable_texture {
  obj_handle_t handle;
  obj_handle_t ret;
  uint32_t framebuffer_only;
  uint32_t format;
};

struct unixcall_generic_obj_obj_ret {
  obj_handle_t handle;
  obj_handle_t ret;
};

struct unixcall_generic_obj_uint64_obj_ret {
  obj_handle_t handle;
  uint64_t arg;
  obj_handle_t ret;
};

struct unixcall_generic_obj_uint64_ret {
  obj_handle_t handle;
  uint64_t ret;
};

struct unixcall_generic_obj_uint64_noret {
  obj_handle_t handle;
  uint64_t arg;
};

struct unixcall_generic_obj_ptr_noret {
  obj_handle_t handle;
  struct WMTMemoryPointer arg;
};

struct unixcall_generic_obj_constptr_noret {
  obj_handle_t handle;
  struct WMTConstMemoryPointer arg;
};

struct unixcall_generic_obj_obj_uint64_noret {
  obj_handle_t handle;
  obj_handle_t arg0;
  uint64_t arg1;
};

struct unixcall_generic_obj_uint64_uint64_ret {
  obj_handle_t handle;
  uint64_t arg;
  uint64_t ret;
};

struct unixcall_nsstring_getcstring {
  obj_handle_t str;
  uint64_t buffer_ptr;
  uint64_t max_length;
  enum WMTStringEncoding encoding;
  uint32_t ret;
};

struct unixcall_mtldevice_newbuffer {
  obj_handle_t device;
  struct WMTMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtldevice_newsamplerstate {
  obj_handle_t device;
  struct WMTMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtldevice_newdepthstencilstate {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtldevice_newtexture {
  obj_handle_t device;
  struct WMTMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtlbuffer_newtexture {
  obj_handle_t buffer;
  struct WMTMemoryPointer info;
  uint64_t offset;
  uint64_t bytes_per_row;
  obj_handle_t ret;
};

struct unixcall_mtltexture_newtextureview {
  obj_handle_t texture;
  enum WMTPixelFormat format;
  enum WMTTextureType texture_type;
  uint16_t level_start;
  uint16_t level_count;
  uint16_t slice_start;
  uint16_t slice_count;
  struct WMTTextureSwizzleChannels swizzle;
  obj_handle_t ret;
  uint64_t gpu_resource_id;
};

struct unixcall_mtldevice_newlibrary {
  obj_handle_t device;
  obj_handle_t data;
  obj_handle_t ret_error;
  obj_handle_t ret_library;
};

struct unixcall_generic_obj_cmd_noret {
  obj_handle_t encoder;
  struct WMTConstMemoryPointer cmd_head;
};

struct unixcall_mtltexture_replaceregion {
  obj_handle_t texture;
  struct WMTOrigin origin;
  struct WMTSize size;
  uint64_t level;
  uint64_t slice;
  struct WMTMemoryPointer data;
  uint64_t bytes_per_row;
  uint64_t bytes_per_image;
};

struct unixcall_generic_obj_obj_noret {
  obj_handle_t handle;
  obj_handle_t arg;
};

struct unixcall_generic_obj_obj_double_noret {
  obj_handle_t handle;
  obj_handle_t arg0;
  double arg1;
};

struct unixcall_present_stream {
  obj_handle_t stream;
};

struct unixcall_present_tracked {
  obj_handle_t drawable;
  obj_handle_t stream;
  double after;
  uint32_t flags;
  uint32_t pad;
};

struct unixcall_present_drain {
  obj_handle_t stream;
  struct WMTMemoryPointer out;
  uint32_t max;
  uint32_t ret;
  uint64_t pending;
  uint64_t lost_new;
};

struct unixcall_mtlcapturemanager_startcapture {
  obj_handle_t capture_manager;
  struct WMTMemoryPointer info;
  bool ret;
};

struct unixcall_mtldevice_new_mtl4fxspatialscaler {
  obj_handle_t device;
  obj_handle_t compiler;
  struct WMTMemoryPointer slot;
  enum WMTFXStatus status;
};

struct unixcall_mtl4commandbuffer_spatial_scale {
  obj_handle_t allocator;
  obj_handle_t cmdbuf;
  obj_handle_t scaler;
  obj_handle_t color;
  obj_handle_t output;
  uint32_t success;
};

struct unixcall_nsstring_string {
  struct WMTConstMemoryPointer buffer_ptr;
  enum WMTStringEncoding encoding;
  obj_handle_t ret;
};

struct unixcall_create_metal_view_from_hwnd {
  uint64_t hwnd;
  obj_handle_t device;
  obj_handle_t ret_view;
  obj_handle_t ret_layer;
};

struct unixcall_mtlbuffer_updatecontents {
  obj_handle_t buffer;
  uint64_t offset;
  struct WMTConstMemoryPointer data;
  uint64_t length;
};

struct unixcall_get_os_version {
  uint64_t ret_major;
  uint64_t ret_minor;
  uint64_t ret_patch;
};

struct unixcall_cache_alloc_init {
  struct WMTConstMemoryPointer path;
  uint64_t version;
  obj_handle_t ret_cache;
};

struct unixcall_cache_get {
  obj_handle_t cache;
  struct WMTConstMemoryPointer key;
  uint64_t key_length;
  obj_handle_t ret_data;
};

struct unixcall_cache_set {
  obj_handle_t cache;
  struct WMTConstMemoryPointer key;
  uint64_t key_length;
  obj_handle_t value_data;
};

struct unixcall_setmetalcachepath {
  struct WMTConstMemoryPointer path;
  uint64_t ret_success;
};

struct unixcall_mtlsharedevent_waituntilsignaledvalue {
  obj_handle_t event;
  uint64_t value;
  uint64_t timeout_ms;
  bool ret_timeout;
};

struct unixcall_mtl4_new_from_desc {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_overlay_pipeline {
  obj_handle_t device, compiler;
  struct WMTMemoryPointer out;
};

struct unixcall_overlay_scale {
  obj_handle_t drawable;
  double scale;
};

struct unixcall_flush_caches {
  uint64_t flushed;
};

struct unixcall_power_state {
  uint64_t state;
};

struct unixcall_pso_compilers {
  uint64_t count;
};

struct unixcall_mtl4_queue_commit {
  obj_handle_t queue;
  struct WMTConstMemoryPointer cmdbufs;
  uint64_t count;
  struct WMTMemoryPointer timing;
};

STATIC_ASSERT(sizeof(struct WMTOverlayPipeline) == 32);
STATIC_ASSERT(sizeof(struct WMTFrameTime) == 24);
STATIC_ASSERT(sizeof(struct WMTOverlayTiming) == 232);
STATIC_ASSERT(sizeof(struct unixcall_overlay_pipeline) == 24);
STATIC_ASSERT(sizeof(struct unixcall_overlay_scale) == 16);
STATIC_ASSERT(sizeof(struct unixcall_flush_caches) == 8);
STATIC_ASSERT(sizeof(struct unixcall_power_state) == 8);
STATIC_ASSERT(sizeof(struct unixcall_pso_compilers) == 8);
STATIC_ASSERT(sizeof(struct unixcall_mtl4_queue_commit) == 32);

struct unixcall_mtl4_argtable_setaddress {
  obj_handle_t table;
  uint64_t gpu_address;
  uint64_t stride;
  uint64_t index;
};

struct unixcall_mtl4_argtable_setresource {
  obj_handle_t table;
  uint64_t gpu_resource_id;
  uint64_t index;
};

struct unixcall_mtl4_setargumenttable {
  obj_handle_t encoder;
  obj_handle_t table;
  uint64_t stages;
};

struct unixcall_mtl4_setviewport {
  obj_handle_t encoder;
  struct WMTViewport viewport;
};

struct unixcall_mtl4_setscissorrect {
  obj_handle_t encoder;
  struct WMTScissorRect rect;
};

struct unixcall_mtl4_draw {
  obj_handle_t encoder;
  uint64_t primitive;
  uint64_t vertex_start;
  uint64_t vertex_count;
  uint64_t instance_count;
  uint64_t base_instance;
};

struct unixcall_mtl4_copy_buf_buf {
  obj_handle_t encoder;
  obj_handle_t src;
  obj_handle_t dst;
  uint64_t src_offset;
  uint64_t dst_offset;
  uint64_t size;
};

struct unixcall_mtl4_copy_buf_tex {
  obj_handle_t encoder;
  obj_handle_t src_buffer;
  obj_handle_t dst_texture;
  uint64_t src_offset;
  uint64_t src_bytes_per_row;
  uint64_t src_bytes_per_image;
  struct WMTSize src_size;
  uint64_t dst_slice;
  uint64_t dst_level;
  struct WMTOrigin dst_origin;
};

struct unixcall_mtl4_copy_tex_tex {
  obj_handle_t encoder;
  obj_handle_t src;
  obj_handle_t dst;
  uint64_t src_slice;
  uint64_t src_level;
  struct WMTOrigin src_origin;
  struct WMTSize src_size;
  uint64_t dst_slice;
  uint64_t dst_level;
  struct WMTOrigin dst_origin;
};

struct unixcall_mtl4_copy_tex_buf {
  obj_handle_t encoder;
  obj_handle_t src_texture;
  obj_handle_t dst_buffer;
  uint64_t src_slice;
  uint64_t src_level;
  struct WMTOrigin src_origin;
  struct WMTSize src_size;
  uint64_t dst_offset;
  uint64_t dst_bytes_per_row;
  uint64_t dst_bytes_per_image;
};

struct unixcall_mtl4_fillbuffer {
  obj_handle_t encoder;
  obj_handle_t buffer;
  uint64_t offset;
  uint64_t length;
  uint32_t value;
  uint32_t padding;
};

struct unixcall_mtl4_newrenderpso {
  obj_handle_t compiler;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret_error;
  obj_handle_t ret_pso;
};

struct unixcall_mtl4_barrier {
  obj_handle_t encoder;
  uint64_t after_stages;
  uint64_t before_stages;
  uint64_t visibility;
};

#pragma pack(pop)

#endif
