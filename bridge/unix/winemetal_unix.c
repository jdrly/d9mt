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
#import <ColorSync/ColorSync.h>
#import <CoreFoundation/CFRunLoop.h>
#import <Metal/Metal.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4RenderCommandEncoder.h>
#import <Metal/MTL4ComputeCommandEncoder.h>
#import <Metal/MTL4RenderPass.h>
#import <Metal/MTL4Compiler.h>
#import <Metal/MTL4RenderPipeline.h>
#import <Metal/MTL4PipelineState.h>
#import <Metal/MTL4LibraryFunctionDescriptor.h>
#import <Metal/MTLResidencySet.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/QuartzCore.h>
#include "objc/objc-runtime.h"
#import <objc/runtime.h>
#include <bootstrap.h>
#include <mach/mach_port.h>
#include <pthread.h>
#define WINEMETAL_API
#include "../winemetal_thunks.h"
#include "../airconv_thunks.h"
#include "present_ring.h"
#include "present_deadline.h"
#include "overlay_timing.h"
#include "exit_trace.h"
#include "pso_health.h"
#include "metal_cache.h"
#include "air_cache_lineage.h"

#if DXMT_APITRACE_METAL
#include "apitrace/metal_capi.h"
#endif

typedef int NTSTATUS;
#define STATUS_SUCCESS 0
#define STATUS_UNSUCCESSFUL 0xC0000001

/* d9mt PSO archives: compiles through the serializer-attached MTL4Compiler
 * hold this shared, serializer flushes hold it exclusively (see below). */
static pthread_rwlock_t g_pso_lock = PTHREAD_RWLOCK_INITIALIZER;

#if DXMT_APITRACE_METAL
typedef NS_ENUM(uint32_t, DXMTApitraceEncoderKind) {
  DXMTApitraceEncoderKindRender = 1,
  DXMTApitraceEncoderKindCompute = 2,
  DXMTApitraceEncoderKindBlit = 3,
};

@interface DXMTApitraceCommandBufferState : NSObject
@property(nonatomic, assign) uint64_t beginSequence;
@property(nonatomic, retain) NSMutableData *blitCopyTextureOps;
@property(nonatomic, retain) NSMutableData *blitWaitFences;
@property(nonatomic, retain) NSMutableData *blitUpdateFences;
@end

@implementation DXMTApitraceCommandBufferState
-(instancetype)init {
  self = [super init];
  if (self) {
    _blitCopyTextureOps = [[NSMutableData alloc] init];
    _blitWaitFences = [[NSMutableData alloc] init];
    _blitUpdateFences = [[NSMutableData alloc] init];
  }
  return self;
}
@end

@interface DXMTApitraceEncoderState : NSObject
@property(nonatomic, assign) uint64_t beginSequence;
@property(nonatomic, assign) uint64_t commandBuffer;
@property(nonatomic, assign) uint64_t d3dSequence;
@property(nonatomic, assign) DXMTApitraceEncoderKind kind;
@property(nonatomic, assign) BOOL metalTraceBegan;
@property(nonatomic, retain) NSMutableArray *fenceOps;
@property(nonatomic, retain) NSMutableArray *blitOps;
@property(nonatomic, retain) NSMutableData *blitWaitFences;
@property(nonatomic, retain) NSMutableData *blitUpdateFences;
@end

@implementation DXMTApitraceEncoderState
-(instancetype)init {
  self = [super init];
  if (self) {
    _fenceOps = [[NSMutableArray alloc] init];
    _blitOps = [[NSMutableArray alloc] init];
    _blitWaitFences = [[NSMutableData alloc] init];
    _blitUpdateFences = [[NSMutableData alloc] init];
  }
  return self;
}
@end

static pthread_mutex_t dxmt_apitrace_lock = PTHREAD_MUTEX_INITIALIZER;
static apitrace_metal_session_t *dxmt_apitrace_session = NULL;
static NSMutableDictionary *dxmt_apitrace_command_buffers = nil;
static NSMutableDictionary *dxmt_apitrace_encoders = nil;
static NSMutableDictionary *dxmt_apitrace_functions = nil;
static __thread uint64_t dxmt_apitrace_current_d3d_sequence = 0;
static uint64_t dxmt_apitrace_blit_payload_count = 0;
static uint64_t dxmt_apitrace_blit_payload_ops = 0;
static uint64_t dxmt_apitrace_blit_payload_wait_fences = 0;
static uint64_t dxmt_apitrace_blit_payload_update_fences = 0;
static uint64_t dxmt_apitrace_blit_payload_bytes = 0;
static uint64_t dxmt_apitrace_blit_payload_build_ns = 0;
static uint64_t dxmt_apitrace_blit_payload_max_build_ns = 0;
static const NSUInteger dxmt_apitrace_command_buffer_blit_ops_flush_threshold = 256;

static uint32_t
dxmt_apitrace_command_buffer_copy_texture_count(DXMTApitraceCommandBufferState *state) {
  return state ? (uint32_t)(state.blitCopyTextureOps.length / sizeof(apitrace_metal_copy_texture_op_t)) : 0;
}

static bool
dxmt_apitrace_truthy_env_value(const char *value) {
  if (!value || !value[0])
    return false;
  return !strcmp(value, "1") || !strcmp(value, "true") || !strcmp(value, "yes") || !strcmp(value, "trace");
}

static bool
dxmt_apitrace_runtime_enabled(void) {
  const char *enabled = getenv("DXMT_APITRACE_ENBALED");
  if (!enabled || !enabled[0])
    enabled = getenv("DXMT_APITRACE_ENABLED");
  return dxmt_apitrace_truthy_env_value(enabled);
}

static apitrace_metal_session_t *
dxmt_apitrace_ensure_session_locked(void);

static const char *
dxmt_apitrace_bundle_root(void) {
  const char *bundle_root = getenv("APITRACE_TRACE_BUNDLE");
  if (bundle_root && bundle_root[0])
    return bundle_root;

  static bool warned = false;
  if (!warned) {
    warned = true;
    fprintf(stderr,
            "warn:  DXMT apitrace: APITRACE_TRACE_BUNDLE not set; PE side must "
            "initialize bundle root before opening unix session\n");
  }
  return NULL;
}

static bool
dxmt_apitrace_verbose_enabled(void) {
  static bool initialized = false;
  static bool enabled = false;
  if (!initialized) {
    const char *value = getenv("APITRACE_METAL_VERBOSE");
    enabled = dxmt_apitrace_truthy_env_value(value);
    initialized = true;
  }
  return enabled;
}

static void
dxmt_apitrace_log(const char *message, uint64_t arg0, uint64_t arg1) {
  if (!dxmt_apitrace_verbose_enabled())
    return;
  fprintf(stderr, "info:  DXMT apitrace: %s arg0=%llu arg1=%llu\n",
          message,
          (unsigned long long)arg0,
          (unsigned long long)arg1);
}

static uint64_t
dxmt_apitrace_monotonic_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void
dxmt_apitrace_record_blit_payload_stats(uint64_t build_ns, NSUInteger ops_count, NSUInteger wait_count, NSUInteger update_count, NSUInteger payload_bytes) {
  ++dxmt_apitrace_blit_payload_count;
  dxmt_apitrace_blit_payload_ops += (uint64_t)ops_count;
  dxmt_apitrace_blit_payload_wait_fences += (uint64_t)wait_count;
  dxmt_apitrace_blit_payload_update_fences += (uint64_t)update_count;
  dxmt_apitrace_blit_payload_bytes += (uint64_t)payload_bytes;
  dxmt_apitrace_blit_payload_build_ns += build_ns;
  if (build_ns > dxmt_apitrace_blit_payload_max_build_ns)
    dxmt_apitrace_blit_payload_max_build_ns = build_ns;
}

static void
dxmt_apitrace_log_blit_payload_stats(void) {
  if (!dxmt_apitrace_blit_payload_count)
    return;
  fprintf(stderr,
          "info:  DXMT apitrace blit payload stats: count=%llu ops=%llu wait_fences=%llu update_fences=%llu bytes=%llu build_ns=%llu max_build_ns=%llu\n",
          (unsigned long long)dxmt_apitrace_blit_payload_count,
          (unsigned long long)dxmt_apitrace_blit_payload_ops,
          (unsigned long long)dxmt_apitrace_blit_payload_wait_fences,
          (unsigned long long)dxmt_apitrace_blit_payload_update_fences,
          (unsigned long long)dxmt_apitrace_blit_payload_bytes,
          (unsigned long long)dxmt_apitrace_blit_payload_build_ns,
          (unsigned long long)dxmt_apitrace_blit_payload_max_build_ns);
}

static uint64_t
dxmt_apitrace_texture_region_bytes_size(const struct WMTSize *size, uint64_t bytes_per_row, uint64_t bytes_per_image) {
  if (!size || !size->width || !size->height || !size->depth || !bytes_per_row)
    return 0;
  if (size->depth > 1) {
    if (!bytes_per_image)
      return 0;
    return bytes_per_image * size->depth;
  }
  return bytes_per_row * size->height;
}

static NSNumber *
dxmt_apitrace_key(obj_handle_t handle) {
  return [NSNumber numberWithUnsignedLongLong:(unsigned long long)handle];
}

static NSDictionary *
dxmt_apitrace_function_state_locked(obj_handle_t handle) {
  if (!handle || !dxmt_apitrace_functions)
    return nil;
  return [dxmt_apitrace_functions objectForKey:dxmt_apitrace_key(handle)];
}

static size_t
dxmt_apitrace_constant_data_size(enum WMTDataType type) {
  switch (type) {
  case WMTDataTypeFloat:
  case WMTDataTypeInt:
  case WMTDataTypeUInt:
  case WMTDataTypeBool:
    return 4;
  case WMTDataTypeFloat2:
  case WMTDataTypeInt2:
  case WMTDataTypeUInt2:
    return 8;
  case WMTDataTypeFloat3:
  case WMTDataTypeInt3:
  case WMTDataTypeUInt3:
    return 12;
  case WMTDataTypeFloat4:
  case WMTDataTypeInt4:
  case WMTDataTypeUInt4:
    return 16;
  default:
    return 0;
  }
}

static NSArray *
dxmt_apitrace_function_constants_json(const struct WMTFunctionConstant *constants, uint64_t num_constants, uint64_t bool_values) {
  NSMutableArray *values = [NSMutableArray arrayWithCapacity:num_constants];
  for (uint64_t i = 0; i < num_constants; ++i) {
    const struct WMTFunctionConstant *constant = &constants[i];
    NSMutableDictionary *entry = [NSMutableDictionary dictionary];
    entry[@"index"] = @(constant->index);
    entry[@"type"] = @(constant->type);
    if (constant->type == WMTDataTypeBool) {
      entry[@"bool_value"] = @((bool_values & (UINT64_C(1) << i)) != 0);
    } else {
      const size_t size = dxmt_apitrace_constant_data_size(constant->type);
      const uint8_t *bytes = constant->data.ptr;
      NSMutableArray *byte_values = [NSMutableArray arrayWithCapacity:size];
      for (size_t byte_index = 0; byte_index < size; ++byte_index) {
        [byte_values addObject:@(bytes ? bytes[byte_index] : 0)];
      }
      entry[@"bytes"] = byte_values;
    }
    [values addObject:entry];
  }
  return values;
}

static void
dxmt_apitrace_track_function_locked(obj_handle_t function, obj_handle_t library, NSString *name) {
  if (!function || !library || !name)
    return;
  if (!dxmt_apitrace_functions)
    dxmt_apitrace_functions = [[NSMutableDictionary alloc] init];
  NSDictionary *state = @{
    @"library_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)library],
    @"function_name" : name,
  };
  [dxmt_apitrace_functions setObject:state forKey:dxmt_apitrace_key(function)];
  if (dxmt_apitrace_ensure_session_locked()) {
    NSData *payload_data = [NSJSONSerialization dataWithJSONObject:state options:0 error:nil];
    NSString *payload = payload_data ? [[NSString alloc] initWithData:payload_data encoding:NSUTF8StringEncoding] : nil;
    if (payload) {
      apitrace_metal_object_metadata(dxmt_apitrace_session, function, payload.UTF8String);
      [payload release];
    }
  }
}

static void
dxmt_apitrace_track_function_with_constants_locked(
    obj_handle_t function, obj_handle_t library, NSString *name, const struct WMTFunctionConstant *constants,
    uint64_t num_constants, uint64_t bool_values) {
  if (!function || !library || !name)
    return;
  if (!dxmt_apitrace_functions)
    dxmt_apitrace_functions = [[NSMutableDictionary alloc] init];
  NSDictionary *state = @{
    @"library_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)library],
    @"function_name" : name,
    @"function_constants" : dxmt_apitrace_function_constants_json(constants, num_constants, bool_values),
  };
  [dxmt_apitrace_functions setObject:state forKey:dxmt_apitrace_key(function)];
  if (dxmt_apitrace_ensure_session_locked()) {
    NSData *payload_data = [NSJSONSerialization dataWithJSONObject:state options:0 error:nil];
    NSString *payload = payload_data ? [[NSString alloc] initWithData:payload_data encoding:NSUTF8StringEncoding] : nil;
    if (payload) {
      apitrace_metal_object_metadata(dxmt_apitrace_session, function, payload.UTF8String);
      [payload release];
    }
  }
}

static apitrace_metal_session_t *
dxmt_apitrace_ensure_session_locked(void) {
  if (dxmt_apitrace_session)
    return dxmt_apitrace_session;

  if (!dxmt_apitrace_runtime_enabled())
    return NULL;

  const char *bundle_root = dxmt_apitrace_bundle_root();
  if (!bundle_root)
    return NULL;
  dxmt_apitrace_session = apitrace_metal_session_open(bundle_root);
  if (!dxmt_apitrace_session)
    return NULL;

  if (!dxmt_apitrace_command_buffers)
    dxmt_apitrace_command_buffers = [[NSMutableDictionary alloc] init];
  if (!dxmt_apitrace_encoders)
    dxmt_apitrace_encoders = [[NSMutableDictionary alloc] init];
  if (!dxmt_apitrace_functions)
    dxmt_apitrace_functions = [[NSMutableDictionary alloc] init];

  dxmt_apitrace_log("session opened", 0, 0);
  return dxmt_apitrace_session;
}

static void
dxmt_apitrace_close_session_locked(void) {
  if (dxmt_apitrace_session) {
    dxmt_apitrace_log_blit_payload_stats();
    apitrace_metal_session_close(dxmt_apitrace_session);
    dxmt_apitrace_session = NULL;
  }
  [dxmt_apitrace_command_buffers removeAllObjects];
  [dxmt_apitrace_encoders removeAllObjects];
  [dxmt_apitrace_functions removeAllObjects];
  dxmt_apitrace_current_d3d_sequence = 0;
}

static NSString *
dxmt_apitrace_json_string(id object) {
  if (!object)
    return @"{}";

  NSError *error = nil;
  NSData *data = [NSJSONSerialization dataWithJSONObject:object options:0 error:&error];
  if (!data || error)
    return @"{}";
  NSString *json = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
  return [json autorelease];
}

static NSNumber *
dxmt_apitrace_optional_handle(obj_handle_t handle) {
  return handle ? [NSNumber numberWithUnsignedLongLong:(unsigned long long)handle] : (NSNumber *)[NSNull null];
}

static NSString *
dxmt_apitrace_copy_texture_json(
    obj_handle_t source_texture,
    obj_handle_t destination_texture,
    const struct WMTOrigin *source_origin,
    const struct WMTSize *source_size,
    uint32_t source_slice,
    uint32_t source_level,
    const struct WMTOrigin *destination_origin,
    uint32_t destination_slice,
    uint32_t destination_level);

static void
dxmt_apitrace_append_fence_op(DXMTApitraceEncoderState *state, const char *op, obj_handle_t fence, uint32_t stages) {
  if (!state || !op)
    return;
  [state.fenceOps addObject:@[
    [NSString stringWithUTF8String:op],
    @(fence),
    @(stages),
  ]];
}

static void
dxmt_apitrace_flush_fence_ops(apitrace_metal_session_t *session, obj_handle_t encoder, DXMTApitraceEncoderState *state) {
  if (!session || !state || !state.fenceOps.count)
    return;
  NSString *payload = dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_fence_ops",
    @"ops" : state.fenceOps,
  });
  apitrace_metal_record_fence_ops(session, encoder, payload.UTF8String);
  [state.fenceOps removeAllObjects];
}

static void
dxmt_apitrace_flush_blit_ops(apitrace_metal_session_t *session, obj_handle_t encoder, DXMTApitraceEncoderState *state) {
  if (!session || !state ||
      (!state.blitOps.count && !state.blitWaitFences.length && !state.blitUpdateFences.length))
    return;
  const uint64_t build_start_ns = dxmt_apitrace_monotonic_ns();
  const NSUInteger ops_count = state.blitOps.count;
  const NSUInteger wait_count = state.blitWaitFences.length / sizeof(uint64_t);
  const NSUInteger update_count = state.blitUpdateFences.length / sizeof(uint64_t);
  if (!ops_count) {
    dxmt_apitrace_record_blit_payload_stats(
        dxmt_apitrace_monotonic_ns() - build_start_ns,
        ops_count,
        wait_count,
        update_count,
        0);
    apitrace_metal_blit_fence_batch(
        session,
        encoder,
        (const uint64_t *)state.blitWaitFences.bytes,
        (uint32_t)wait_count,
        (const uint64_t *)state.blitUpdateFences.bytes,
        (uint32_t)update_count);
    [state.blitWaitFences setLength:0];
    [state.blitUpdateFences setLength:0];
    return;
  }
  NSString *ops_json = state.blitOps.count ? dxmt_apitrace_json_string(state.blitOps) : @"[]";
  NSMutableString *payload = [NSMutableString stringWithFormat:@"{\"kind\":\"dxmt_blit_batch\",\"ops\":%@", ops_json];
  if (state.blitWaitFences.length || state.blitUpdateFences.length) {
    [payload appendString:@",\"fence_ops\":{\"schema\":\"blit-fence-v2\",\"stages\":0"];
    const uint64_t *wait_fences = (const uint64_t *)state.blitWaitFences.bytes;
    [payload appendString:@",\"wait_fences\":["];
    for (NSUInteger i = 0; i < wait_count; ++i) {
      if (i)
        [payload appendString:@","];
      [payload appendFormat:@"%llu", (unsigned long long)wait_fences[i]];
    }
    [payload appendString:@"]"];
    const uint64_t *update_fences = (const uint64_t *)state.blitUpdateFences.bytes;
    [payload appendString:@",\"update_fences\":["];
    for (NSUInteger i = 0; i < update_count; ++i) {
      if (i)
        [payload appendString:@","];
      [payload appendFormat:@"%llu", (unsigned long long)update_fences[i]];
    }
    [payload appendString:@"]}"];
  }
  [payload appendString:@"}"];
  dxmt_apitrace_record_blit_payload_stats(
      dxmt_apitrace_monotonic_ns() - build_start_ns,
      ops_count,
      wait_count,
      update_count,
      [payload lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
  apitrace_metal_blit_batch(session, encoder, payload.UTF8String);
  [state.blitOps removeAllObjects];
  [state.blitWaitFences setLength:0];
  [state.blitUpdateFences setLength:0];
}

static DXMTApitraceCommandBufferState *
dxmt_apitrace_command_buffer_state_for_id(obj_handle_t command_buffer) {
  if (!command_buffer || !dxmt_apitrace_command_buffers)
    return nil;
  return [dxmt_apitrace_command_buffers objectForKey:dxmt_apitrace_key(command_buffer)];
}

static void
dxmt_apitrace_flush_command_buffer_blit_batch(apitrace_metal_session_t *session, obj_handle_t command_buffer) {
  DXMTApitraceCommandBufferState *state = dxmt_apitrace_command_buffer_state_for_id(command_buffer);
  if (!session || !state || (!state.blitCopyTextureOps.length && !state.blitWaitFences.length && !state.blitUpdateFences.length))
    return;

  const uint32_t ops_count = dxmt_apitrace_command_buffer_copy_texture_count(state);
  const NSUInteger wait_count = state.blitWaitFences.length / sizeof(uint64_t);
  const NSUInteger update_count = state.blitUpdateFences.length / sizeof(uint64_t);
  apitrace_metal_blit_encoder_copy_texture_ops_batch(
      session,
      command_buffer,
      command_buffer,
      (const apitrace_metal_copy_texture_op_t *)state.blitCopyTextureOps.bytes,
      ops_count,
      (const uint64_t *)state.blitWaitFences.bytes,
      (uint32_t)wait_count,
      (const uint64_t *)state.blitUpdateFences.bytes,
      (uint32_t)update_count);
  dxmt_apitrace_record_blit_payload_stats(0, ops_count, wait_count, update_count, 0);
  [state.blitCopyTextureOps setLength:0];
  [state.blitWaitFences setLength:0];
  [state.blitUpdateFences setLength:0];
}

static void
dxmt_apitrace_accumulate_command_buffer_blit_fences(obj_handle_t command_buffer, DXMTApitraceEncoderState *encoder_state) {
  DXMTApitraceCommandBufferState *command_state = dxmt_apitrace_command_buffer_state_for_id(command_buffer);
  if (!command_state || !encoder_state)
    return;
  if (encoder_state.blitWaitFences.length)
    [command_state.blitWaitFences appendData:encoder_state.blitWaitFences];
  if (encoder_state.blitUpdateFences.length)
    [command_state.blitUpdateFences appendData:encoder_state.blitUpdateFences];
  [encoder_state.blitWaitFences setLength:0];
  [encoder_state.blitUpdateFences setLength:0];
}

static void
dxmt_apitrace_accumulate_command_buffer_blit_copy_texture(
    apitrace_metal_session_t *session,
    obj_handle_t command_buffer,
    const struct wmtcmd_blit_copy_from_texture_to_texture *cmd) {
  DXMTApitraceCommandBufferState *state = dxmt_apitrace_command_buffer_state_for_id(command_buffer);
  if (!state || !cmd)
    return;
  if (dxmt_apitrace_command_buffer_copy_texture_count(state) >= dxmt_apitrace_command_buffer_blit_ops_flush_threshold)
    dxmt_apitrace_flush_command_buffer_blit_batch(session, command_buffer);
  apitrace_metal_copy_texture_op_t op = {
    .source_texture_id = cmd->src,
    .destination_texture_id = cmd->dst,
    .source_origin_x = cmd->src_origin.x,
    .source_origin_y = cmd->src_origin.y,
    .source_origin_z = cmd->src_origin.z,
    .source_size_width = cmd->src_size.width,
    .source_size_height = cmd->src_size.height,
    .source_size_depth = cmd->src_size.depth,
    .source_slice = cmd->src_slice,
    .source_level = cmd->src_level,
    .destination_origin_x = cmd->dst_origin.x,
    .destination_origin_y = cmd->dst_origin.y,
    .destination_origin_z = cmd->dst_origin.z,
    .destination_slice = cmd->dst_slice,
    .destination_level = cmd->dst_level,
  };
  [state.blitCopyTextureOps appendBytes:&op length:sizeof(op)];
}

static void
dxmt_apitrace_begin_blit_encoder_if_needed(apitrace_metal_session_t *session, obj_handle_t encoder, DXMTApitraceEncoderState *state) {
  if (!session || !state || state.kind != DXMTApitraceEncoderKindBlit || state.metalTraceBegan)
    return;
  state.beginSequence = apitrace_metal_blit_encoder_begin(session, encoder, state.commandBuffer, "{}");
  state.metalTraceBegan = YES;
}

static void
dxmt_apitrace_emit_blit_encoder_batch(apitrace_metal_session_t *session, obj_handle_t encoder, DXMTApitraceEncoderState *state) {
  if (!session || !state ||
      (!state.blitOps.count && !state.blitWaitFences.length && !state.blitUpdateFences.length))
    return;
  const uint64_t build_start_ns = dxmt_apitrace_monotonic_ns();
  const NSUInteger ops_count = state.blitOps.count;
  const NSUInteger wait_count = state.blitWaitFences.length / sizeof(uint64_t);
  const NSUInteger update_count = state.blitUpdateFences.length / sizeof(uint64_t);
  if (!ops_count) {
    const uint64_t *wait_fences = (const uint64_t *)state.blitWaitFences.bytes;
    const uint64_t *update_fences = (const uint64_t *)state.blitUpdateFences.bytes;
    dxmt_apitrace_record_blit_payload_stats(
        dxmt_apitrace_monotonic_ns() - build_start_ns,
        ops_count,
        wait_count,
        update_count,
        0);
    apitrace_metal_blit_encoder_fence_batch(
        session,
        encoder,
        state.commandBuffer,
        wait_fences,
        (uint32_t)wait_count,
        update_fences,
        (uint32_t)update_count);
    [state.blitWaitFences setLength:0];
    [state.blitUpdateFences setLength:0];
    return;
  }
  NSString *ops_json = state.blitOps.count ? dxmt_apitrace_json_string(state.blitOps) : @"[]";
  NSMutableString *payload = [NSMutableString stringWithFormat:
      @"{\"command_buffer_id\":%llu,\"kind\":\"dxmt_blit_encoder_batch\",\"ops\":%@",
      (unsigned long long)state.commandBuffer,
      ops_json];
  if (state.blitWaitFences.length || state.blitUpdateFences.length) {
    [payload appendString:@",\"fence_ops\":{\"schema\":\"blit-fence-v2\",\"stages\":0"];
    const uint64_t *wait_fences = (const uint64_t *)state.blitWaitFences.bytes;
    [payload appendString:@",\"wait_fences\":["];
    for (NSUInteger i = 0; i < wait_count; ++i) {
      if (i)
        [payload appendString:@","];
      [payload appendFormat:@"%llu", (unsigned long long)wait_fences[i]];
    }
    [payload appendString:@"]"];
    const uint64_t *update_fences = (const uint64_t *)state.blitUpdateFences.bytes;
    [payload appendString:@",\"update_fences\":["];
    for (NSUInteger i = 0; i < update_count; ++i) {
      if (i)
        [payload appendString:@","];
      [payload appendFormat:@"%llu", (unsigned long long)update_fences[i]];
    }
    [payload appendString:@"]}"];
  }
  [payload appendString:@"}"];
  dxmt_apitrace_record_blit_payload_stats(
      dxmt_apitrace_monotonic_ns() - build_start_ns,
      ops_count,
      wait_count,
      update_count,
      [payload lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
  apitrace_metal_blit_encoder_batch_with_command_buffer(session, encoder, state.commandBuffer, payload.UTF8String);
  [state.blitOps removeAllObjects];
  [state.blitWaitFences setLength:0];
  [state.blitUpdateFences setLength:0];
}

static NSString *
dxmt_apitrace_texture_descriptor_json(const struct WMTTextureInfo *info) {
  NSMutableDictionary *dict = [NSMutableDictionary dictionary];
  dict[@"type"] = @(info->type);
  dict[@"pixel_format"] = @(info->pixel_format);
  dict[@"width"] = @(info->width);
  dict[@"height"] = @(info->height);
  dict[@"depth"] = @(info->depth);
  dict[@"array_length"] = @(info->array_length);
  dict[@"mipmap_level_count"] = @(info->mipmap_level_count);
  dict[@"sample_count"] = @(info->sample_count);
  dict[@"usage"] = @(info->usage);
  dict[@"options"] = @(info->options);
  dict[@"gpu_resource_id"] = @(info->gpu_resource_id);
  return dxmt_apitrace_json_string(dict);
}

static NSString *
dxmt_apitrace_render_pipeline_json(const struct WMTRenderPipelineInfo *info) {
  NSMutableDictionary *dict = [NSMutableDictionary dictionary];
  NSDictionary *vertex_state = dxmt_apitrace_function_state_locked(info->vertex_function);
  NSDictionary *fragment_state = dxmt_apitrace_function_state_locked(info->fragment_function);
  dict[@"rasterization_enabled"] = @(info->rasterization_enabled);
  dict[@"raster_sample_count"] = @(info->raster_sample_count);
  dict[@"depth_pixel_format"] = @(info->depth_pixel_format);
  dict[@"stencil_pixel_format"] = @(info->stencil_pixel_format);
  dict[@"color_pixel_format"] = @(info->colors[0].pixel_format);
  dict[@"alpha_to_coverage_enabled"] = @(info->alpha_to_coverage_enabled);
  dict[@"logic_operation_enabled"] = @(info->logic_operation_enabled);
  dict[@"logic_operation"] = @(info->logic_operation);
  dict[@"input_primitive_topology"] = @(info->input_primitive_topology);
  dict[@"immutable_vertex_buffers"] = @(info->immutable_vertex_buffers);
  dict[@"immutable_fragment_buffers"] = @(info->immutable_fragment_buffers);
  NSMutableArray *colors = [NSMutableArray arrayWithCapacity:8];
  for (unsigned i = 0; i < 8; i++) {
    const struct WMTColorAttachmentBlendInfo *color = &info->colors[i];
    [colors addObject:@{
      @"pixel_format" : @(color->pixel_format),
      @"blending_enabled" : @(color->blending_enabled),
      @"write_mask" : @(color->write_mask),
      @"rgb_blend_operation" : @(color->rgb_blend_operation),
      @"alpha_blend_operation" : @(color->alpha_blend_operation),
      @"src_rgb_blend_factor" : @(color->src_rgb_blend_factor),
      @"dst_rgb_blend_factor" : @(color->dst_rgb_blend_factor),
      @"src_alpha_blend_factor" : @(color->src_alpha_blend_factor),
      @"dst_alpha_blend_factor" : @(color->dst_alpha_blend_factor),
    }];
  }
  dict[@"colors"] = colors;
  if (vertex_state) {
    dict[@"vertex_library_id"] = vertex_state[@"library_id"];
    dict[@"vertex_function"] = vertex_state[@"function_name"];
  }
  if (fragment_state) {
    dict[@"fragment_library_id"] = fragment_state[@"library_id"];
    dict[@"fragment_function"] = fragment_state[@"function_name"];
    if (fragment_state[@"function_constants"])
      dict[@"fragment_function_constants"] = fragment_state[@"function_constants"];
  }
  return dxmt_apitrace_json_string(dict);
}

static NSString *
dxmt_apitrace_mesh_render_pipeline_json(const struct WMTMeshRenderPipelineInfo *info) {
  NSMutableDictionary *dict = [NSMutableDictionary dictionary];
  NSDictionary *object_state = dxmt_apitrace_function_state_locked(info->object_function);
  NSDictionary *mesh_state = dxmt_apitrace_function_state_locked(info->mesh_function);
  NSDictionary *fragment_state = dxmt_apitrace_function_state_locked(info->fragment_function);
  dict[@"pipeline_kind"] = @"mesh_render";
  dict[@"rasterization_enabled"] = @(info->rasterization_enabled);
  dict[@"raster_sample_count"] = @(info->raster_sample_count);
  dict[@"depth_pixel_format"] = @(info->depth_pixel_format);
  dict[@"stencil_pixel_format"] = @(info->stencil_pixel_format);
  dict[@"color_pixel_format"] = @(info->colors[0].pixel_format);
  dict[@"alpha_to_coverage_enabled"] = @(info->alpha_to_coverage_enabled);
  dict[@"logic_operation_enabled"] = @(info->logic_operation_enabled);
  dict[@"logic_operation"] = @(info->logic_operation);
  dict[@"immutable_object_buffers"] = @(info->immutable_object_buffers);
  dict[@"immutable_mesh_buffers"] = @(info->immutable_mesh_buffers);
  dict[@"immutable_fragment_buffers"] = @(info->immutable_fragment_buffers);
  dict[@"payload_memory_length"] = @(info->payload_memory_length);
  dict[@"mesh_tgsize_is_multiple_of_sgwidth"] = @(info->mesh_tgsize_is_multiple_of_sgwidth);
  dict[@"object_tgsize_is_multiple_of_sgwidth"] = @(info->object_tgsize_is_multiple_of_sgwidth);
  NSMutableArray *colors = [NSMutableArray arrayWithCapacity:8];
  for (unsigned i = 0; i < 8; i++) {
    const struct WMTColorAttachmentBlendInfo *color = &info->colors[i];
    [colors addObject:@{
      @"pixel_format" : @(color->pixel_format),
      @"blending_enabled" : @(color->blending_enabled),
      @"write_mask" : @(color->write_mask),
      @"rgb_blend_operation" : @(color->rgb_blend_operation),
      @"alpha_blend_operation" : @(color->alpha_blend_operation),
      @"src_rgb_blend_factor" : @(color->src_rgb_blend_factor),
      @"dst_rgb_blend_factor" : @(color->dst_rgb_blend_factor),
      @"src_alpha_blend_factor" : @(color->src_alpha_blend_factor),
      @"dst_alpha_blend_factor" : @(color->dst_alpha_blend_factor),
    }];
  }
  dict[@"colors"] = colors;
  if (object_state) {
    dict[@"object_library_id"] = object_state[@"library_id"];
    dict[@"object_function"] = object_state[@"function_name"];
    if (object_state[@"function_constants"])
      dict[@"object_function_constants"] = object_state[@"function_constants"];
  }
  if (mesh_state) {
    dict[@"mesh_library_id"] = mesh_state[@"library_id"];
    dict[@"mesh_function"] = mesh_state[@"function_name"];
    if (mesh_state[@"function_constants"])
      dict[@"mesh_function_constants"] = mesh_state[@"function_constants"];
  }
  if (fragment_state) {
    dict[@"fragment_library_id"] = fragment_state[@"library_id"];
    dict[@"fragment_function"] = fragment_state[@"function_name"];
    if (fragment_state[@"function_constants"])
      dict[@"fragment_function_constants"] = fragment_state[@"function_constants"];
  }
  return dxmt_apitrace_json_string(dict);
}

static NSString *
dxmt_apitrace_tile_render_pipeline_json(const struct WMTTileRenderPipelineInfo *info) {
  NSMutableDictionary *dict = [NSMutableDictionary dictionary];
  NSDictionary *tile_state = dxmt_apitrace_function_state_locked(info->tile_function);
  dict[@"pipeline_kind"] = @"tile_render";
  dict[@"raster_sample_count"] = @(info->raster_sample_count);
  dict[@"tgsize_matches_tile_size"] = @(info->tgsize_matches_tile_size);
  dict[@"immutable_tile_buffers"] = @(info->immutable_tile_buffers);
  NSMutableArray *colors = [NSMutableArray arrayWithCapacity:8];
  for (unsigned i = 0; i < 8; i++) {
    [colors addObject:@{@"pixel_format" : @(info->color_formats[i])}];
  }
  dict[@"colors"] = colors;
  if (tile_state) {
    dict[@"tile_library_id"] = tile_state[@"library_id"];
    dict[@"tile_function"] = tile_state[@"function_name"];
    if (tile_state[@"function_constants"])
      dict[@"tile_function_constants"] = tile_state[@"function_constants"];
  }
  return dxmt_apitrace_json_string(dict);
}

static NSDictionary *
dxmt_apitrace_stencil_json(const struct WMTStencilInfo *info) {
  return @{
    @"enabled" : @(info->enabled),
    @"depth_stencil_pass_op" : @(info->depth_stencil_pass_op),
    @"stencil_fail_op" : @(info->stencil_fail_op),
    @"depth_fail_op" : @(info->depth_fail_op),
    @"stencil_compare_function" : @(info->stencil_compare_function),
    @"write_mask" : @(info->write_mask),
    @"read_mask" : @(info->read_mask),
  };
}

static NSString *
dxmt_apitrace_depth_stencil_json(const struct WMTDepthStencilInfo *info, obj_handle_t dsso) {
  return dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_depth_stencil_state",
    @"depth_stencil_state_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)dsso],
    @"depth_compare_function" : @(info->depth_compare_function),
    @"depth_write_enabled" : @(info->depth_write_enabled),
    @"front_stencil" : dxmt_apitrace_stencil_json(&info->front_stencil),
    @"back_stencil" : dxmt_apitrace_stencil_json(&info->back_stencil),
  });
}

static NSString *
dxmt_apitrace_set_rasterizer_state_json(const struct wmtcmd_render_setrasterizerstate *cmd) {
  return dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_set_rasterizer_state",
    @"fill_mode" : @(cmd->fill_mode),
    @"cull_mode" : @(cmd->cull_mode),
    @"depth_clip_mode" : @(cmd->depth_clip_mode),
    @"winding" : @(cmd->winding),
    @"depth_bias" : @(cmd->depth_bias),
    @"slope_scale" : @(cmd->scole_scale),
    @"depth_bias_clamp" : @(cmd->depth_bias_clamp),
  });
}

static NSString *
dxmt_apitrace_set_depth_stencil_state_json(const struct wmtcmd_render_setdsso *cmd) {
  return dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_set_depth_stencil_state",
    @"depth_stencil_state_id" : dxmt_apitrace_optional_handle(cmd->dsso),
    @"stencil_ref" : @(cmd->stencil_ref),
  });
}

static NSString *
dxmt_apitrace_set_blend_factor_json(const struct wmtcmd_render_setblendcolor *cmd) {
  return dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_set_blend_factor",
    @"red" : @(cmd->red),
    @"green" : @(cmd->green),
    @"blue" : @(cmd->blue),
    @"alpha" : @(cmd->alpha),
    @"stencil_ref" : @(cmd->stencil_ref),
  });
}

static NSArray *
dxmt_apitrace_viewports_json(const struct WMTViewport *viewports, uint8_t count) {
  NSMutableArray *values = [NSMutableArray arrayWithCapacity:count];
  for (uint8_t i = 0; i < count; ++i) {
    const struct WMTViewport *viewport = &viewports[i];
    [values addObject:@[
      @(viewport->originX),
      @(viewport->originY),
      @(viewport->width),
      @(viewport->height),
      @(viewport->znear),
      @(viewport->zfar),
    ]];
  }
  return values;
}

static NSArray *
dxmt_apitrace_scissor_rects_json(const struct WMTScissorRect *rects, uint8_t count) {
  NSMutableArray *values = [NSMutableArray arrayWithCapacity:count];
  for (uint8_t i = 0; i < count; ++i) {
    const struct WMTScissorRect *rect = &rects[i];
    [values addObject:@[
      @(rect->x),
      @(rect->y),
      @(rect->width),
      @(rect->height),
    ]];
  }
  return values;
}

static NSString *
dxmt_apitrace_set_viewports_json(const struct WMTViewport *viewports, uint8_t count) {
  return dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_set_viewports",
    @"viewports" : dxmt_apitrace_viewports_json(viewports, count),
  });
}

static NSString *
dxmt_apitrace_set_scissor_rects_json(const struct WMTScissorRect *rects, uint8_t count) {
  return dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_set_scissor_rects",
    @"rects" : dxmt_apitrace_scissor_rects_json(rects, count),
  });
}

static NSString *
dxmt_apitrace_compute_pipeline_json(const struct WMTComputePipelineInfo *info) {
  NSMutableDictionary *dict = [NSMutableDictionary dictionary];
  NSDictionary *function_state = dxmt_apitrace_function_state_locked(info->compute_function);
  dict[@"immutable_buffers"] = @(info->immutable_buffers);
  dict[@"tgsize_is_multiple_of_sgwidth"] = @(info->tgsize_is_multiple_of_sgwidth);
  dict[@"fail_on_binary_archive_miss"] = @(info->fail_on_binary_archive_miss);
  dict[@"num_binary_archives_for_lookup"] = @(info->num_binary_archives_for_lookup);
  if (function_state) {
    dict[@"library_id"] = function_state[@"library_id"];
    dict[@"function"] = function_state[@"function_name"];
  }
  return dxmt_apitrace_json_string(dict);
}

static NSString *
dxmt_apitrace_render_pass_json(const struct WMTRenderPassInfo *info) {
  NSMutableDictionary *dict = [NSMutableDictionary dictionary];
  NSMutableArray *colors = [NSMutableArray array];
  for (unsigned i = 0; i < 8; i++) {
    if (!info->colors[i].texture && !info->colors[i].resolve_texture)
      continue;
    NSMutableDictionary *color = [NSMutableDictionary dictionary];
    color[@"slot"] = @(i);
    color[@"texture"] = dxmt_apitrace_optional_handle(info->colors[i].texture);
    color[@"resolve_texture"] = dxmt_apitrace_optional_handle(info->colors[i].resolve_texture);
    color[@"load_action"] = @(info->colors[i].load_action);
    color[@"store_action"] = @(info->colors[i].store_action);
    color[@"level"] = @(info->colors[i].level);
    color[@"slice"] = @(info->colors[i].slice);
    color[@"depth_plane"] = @(info->colors[i].depth_plane);
    color[@"clear_color"] = @[ @(info->colors[i].clear_color.r),
                               @(info->colors[i].clear_color.g),
                               @(info->colors[i].clear_color.b),
                               @(info->colors[i].clear_color.a) ];
    [colors addObject:color];
  }
  dict[@"colors"] = colors;
  if ([colors count] > 0) {
    NSDictionary *first_color = [colors objectAtIndex:0];
    id texture = first_color[@"texture"];
    if (texture && texture != [NSNull null])
      dict[@"color_texture_id"] = texture;
    dict[@"load_action"] = first_color[@"load_action"];
    dict[@"store_action"] = first_color[@"store_action"];
    dict[@"clear_color"] = first_color[@"clear_color"];
  }
  dict[@"default_raster_sample_count"] = @(info->default_raster_sample_count);
  dict[@"render_target_array_length"] = @(info->render_target_array_length);
  dict[@"tile_width"] = @(info->tile_width);
  dict[@"tile_height"] = @(info->tile_height);
  dict[@"render_target_width"] = @(info->render_target_width);
  dict[@"render_target_height"] = @(info->render_target_height);
  if (info->depth.texture) {
    dict[@"depth"] = @{
      @"texture" : dxmt_apitrace_optional_handle(info->depth.texture),
      @"load_action" : @(info->depth.load_action),
      @"store_action" : @(info->depth.store_action),
      @"level" : @(info->depth.level),
      @"slice" : @(info->depth.slice),
      @"depth_plane" : @(info->depth.depth_plane),
      @"clear_depth" : @(info->depth.clear_depth),
    };
  }
  if (info->stencil.texture) {
    dict[@"stencil"] = @{
      @"texture" : dxmt_apitrace_optional_handle(info->stencil.texture),
      @"load_action" : @(info->stencil.load_action),
      @"store_action" : @(info->stencil.store_action),
      @"level" : @(info->stencil.level),
      @"slice" : @(info->stencil.slice),
      @"depth_plane" : @(info->stencil.depth_plane),
      @"clear_stencil" : @(info->stencil.clear_stencil),
    };
  }
  if (info->visibility_buffer)
    dict[@"visibility_buffer"] = dxmt_apitrace_optional_handle(info->visibility_buffer);
  return dxmt_apitrace_json_string(dict);
}

static NSString *
dxmt_apitrace_copy_texture_json(
    obj_handle_t source_texture,
    obj_handle_t destination_texture,
    const struct WMTOrigin *source_origin,
    const struct WMTSize *source_size,
    uint32_t source_slice,
    uint32_t source_level,
    const struct WMTOrigin *destination_origin,
    uint32_t destination_slice,
    uint32_t destination_level) {
  NSMutableDictionary *dict = [NSMutableDictionary dictionary];
  dict[@"source_texture"] = dxmt_apitrace_optional_handle(source_texture);
  dict[@"destination_texture"] = dxmt_apitrace_optional_handle(destination_texture);
  if (source_origin) {
    dict[@"source_origin"] = @[ @(source_origin->x), @(source_origin->y), @(source_origin->z) ];
  }
  if (source_size) {
    dict[@"source_size"] = @[ @(source_size->width), @(source_size->height), @(source_size->depth) ];
  }
  dict[@"source_slice"] = @(source_slice);
  dict[@"source_level"] = @(source_level);
  if (destination_origin) {
    dict[@"destination_origin"] = @[ @(destination_origin->x), @(destination_origin->y), @(destination_origin->z) ];
  }
  dict[@"destination_slice"] = @(destination_slice);
  dict[@"destination_level"] = @(destination_level);
  return dxmt_apitrace_json_string(dict);
}

static NSString *
dxmt_apitrace_copy_buffer_to_texture_json(
    obj_handle_t source_buffer,
    uint64_t source_offset,
    uint32_t source_bytes_per_row,
    uint32_t source_bytes_per_image,
    const struct WMTSize *source_size,
    obj_handle_t destination_texture,
    uint32_t destination_slice,
    uint32_t destination_level,
    const struct WMTOrigin *destination_origin) {
  NSMutableDictionary *dict = [NSMutableDictionary dictionary];
  dict[@"kind"] = @"dxmt_copy_buffer_to_texture";
  dict[@"source_buffer"] = dxmt_apitrace_optional_handle(source_buffer);
  dict[@"source_offset"] = @(source_offset);
  dict[@"source_bytes_per_row"] = @(source_bytes_per_row);
  dict[@"source_bytes_per_image"] = @(source_bytes_per_image);
  if (source_size) {
    dict[@"source_size"] = @[ @(source_size->width), @(source_size->height), @(source_size->depth) ];
  }
  dict[@"destination_texture"] = dxmt_apitrace_optional_handle(destination_texture);
  dict[@"destination_slice"] = @(destination_slice);
  dict[@"destination_level"] = @(destination_level);
  if (destination_origin) {
    dict[@"destination_origin"] = @[ @(destination_origin->x), @(destination_origin->y), @(destination_origin->z) ];
  }
  return dxmt_apitrace_json_string(dict);
}

static NSString *
dxmt_apitrace_sampler_descriptor_json(const struct WMTSamplerInfo *info, obj_handle_t sampler) {
  return dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_sampler_gpu_resource_id",
    @"sampler_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)sampler],
    @"gpu_resource_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)info->gpu_resource_id],
    @"border_color" : @(info->border_color),
    @"r_address_mode" : @(info->r_address_mode),
    @"s_address_mode" : @(info->s_address_mode),
    @"t_address_mode" : @(info->t_address_mode),
    @"mag_filter" : @(info->mag_filter),
    @"min_filter" : @(info->min_filter),
    @"mip_filter" : @(info->mip_filter),
    @"compare_function" : @(info->compare_function),
    @"lod_max_clamp" : @(info->lod_max_clamp),
    @"lod_min_clamp" : @(info->lod_min_clamp),
    @"max_anisotropy" : @(info->max_anisotroy),
    @"lod_average" : @(info->lod_average),
    @"normalized_coordinates" : @(info->normalized_coords),
    @"support_argument_buffers" : @(info->support_argument_buffers),
    @"lod_bias" : @(info->lod_bias),
  });
}

static NSString *
dxmt_apitrace_texture_view_json(const struct unixcall_mtltexture_newtextureview *params) {
  return dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_texture_view",
    @"texture_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)params->ret],
    @"source_texture_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)params->texture],
    @"gpu_resource_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)params->gpu_resource_id],
    @"pixel_format" : @(params->format),
    @"texture_type" : @(params->texture_type),
    @"level_start" : @(params->level_start),
    @"level_count" : @(params->level_count),
    @"slice_start" : @(params->slice_start),
    @"slice_count" : @(params->slice_count),
    @"swizzle" : @[ @(params->swizzle.r), @(params->swizzle.g), @(params->swizzle.b), @(params->swizzle.a) ],
  });
}

static NSString *
dxmt_apitrace_memory_barrier_json(uint32_t scope, uint32_t stages_before, uint32_t stages_after) {
  return dxmt_apitrace_json_string(@{
    @"scope" : @(scope),
    @"stages_before" : @(stages_before),
    @"stages_after" : @(stages_after),
  });
}

static NSString *
dxmt_apitrace_dispatch_threads_json(const struct WMTSize *size, const struct WMTSize *threadgroup_size) {
  return dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_dispatch_threads",
    @"width" : @(size ? size->width : 1),
    @"height" : @(size ? size->height : 1),
    @"depth" : @(size ? size->depth : 1),
    @"threads_per_group_width" : @(threadgroup_size ? threadgroup_size->width : 1),
    @"threads_per_group_height" : @(threadgroup_size ? threadgroup_size->height : 1),
    @"threads_per_group_depth" : @(threadgroup_size ? threadgroup_size->depth : 1),
  });
}

static NSString *
dxmt_apitrace_bytes_json(const void *bytes, size_t length) {
  NSMutableArray *values = [NSMutableArray arrayWithCapacity:length];
  const uint8_t *raw = bytes;
  for (size_t i = 0; i < length; ++i) {
    [values addObject:@(raw ? raw[i] : 0)];
  }
  return dxmt_apitrace_json_string(@{ @"length" : @(length), @"bytes" : values });
}

static void
dxmt_apitrace_snapshot_buffer(apitrace_metal_session_t *session, obj_handle_t buffer_handle, NSMutableSet *seen) {
  if (!session || !buffer_handle)
    return;
  NSNumber *key = dxmt_apitrace_key(buffer_handle);
  if (seen && [seen containsObject:key])
    return;
  if (seen)
    [seen addObject:key];

  id<MTLBuffer> buffer = (id<MTLBuffer>)buffer_handle;
  if ([buffer storageMode] == MTLStorageModePrivate || ![buffer contents])
    return;

  NSString *address_payload = dxmt_apitrace_json_string(@{
    @"kind" : @"dxmt_buffer_gpu_address",
    @"buffer_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)buffer_handle],
    @"gpu_address" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)[buffer gpuAddress]],
  });
  apitrace_metal_object_metadata(session, buffer_handle, address_payload.UTF8String);
}

static void
dxmt_apitrace_record_render_commands(apitrace_metal_session_t *session, obj_handle_t encoder, const struct wmtcmd_base *head) {
  DXMTApitraceEncoderState *state = [dxmt_apitrace_encoders objectForKey:dxmt_apitrace_key(encoder)];
  for (const struct wmtcmd_base *base = head; base; base = (const struct wmtcmd_base *)base->next.ptr) {
    switch ((enum WMTRenderCommandType)base->type) {
    case WMTRenderCommandSetPSO: {
      const struct wmtcmd_render_setpso *cmd = (const struct wmtcmd_render_setpso *)base;
      apitrace_metal_set_render_pipeline_state(session, encoder, cmd->pso);
      break;
    }
    case WMTRenderCommandSetVertexBuffer: {
      const struct wmtcmd_render_setbuffer *cmd = (const struct wmtcmd_render_setbuffer *)base;
      apitrace_metal_set_vertex_buffer(session, encoder, cmd->buffer, cmd->offset, cmd->index);
      break;
    }
    case WMTRenderCommandSetFragmentBuffer: {
      const struct wmtcmd_render_setbuffer *cmd = (const struct wmtcmd_render_setbuffer *)base;
      apitrace_metal_set_fragment_buffer(session, encoder, cmd->buffer, cmd->offset, cmd->index);
      break;
    }
    case WMTRenderCommandSetVertexBufferOffset: {
      const struct wmtcmd_render_setbufferoffset *cmd = (const struct wmtcmd_render_setbufferoffset *)base;
      apitrace_metal_set_vertex_buffer_offset(session, encoder, cmd->offset, cmd->index);
      break;
    }
    case WMTRenderCommandSetFragmentBufferOffset: {
      const struct wmtcmd_render_setbufferoffset *cmd = (const struct wmtcmd_render_setbufferoffset *)base;
      apitrace_metal_set_fragment_buffer_offset(session, encoder, cmd->offset, cmd->index);
      break;
    }
    case WMTRenderCommandSetFragmentTexture: {
      const struct wmtcmd_render_settexture *cmd = (const struct wmtcmd_render_settexture *)base;
      apitrace_metal_set_fragment_texture(session, encoder, cmd->texture, cmd->index);
      break;
    }
    case WMTRenderCommandSetFragmentBytes: {
      const struct wmtcmd_render_setbytes *cmd = (const struct wmtcmd_render_setbytes *)base;
      NSString *payload = dxmt_apitrace_bytes_json(cmd->bytes.ptr, cmd->length);
      apitrace_metal_set_fragment_bytes(session, encoder, cmd->index, payload.UTF8String);
      break;
    }
    case WMTRenderCommandSetRasterizerState: {
      const struct wmtcmd_render_setrasterizerstate *cmd = (const struct wmtcmd_render_setrasterizerstate *)base;
      NSString *payload = dxmt_apitrace_set_rasterizer_state_json(cmd);
      apitrace_metal_encoder_state(session, encoder, payload.UTF8String);
      break;
    }
    case WMTRenderCommandSetDSSO: {
      const struct wmtcmd_render_setdsso *cmd = (const struct wmtcmd_render_setdsso *)base;
      NSString *payload = dxmt_apitrace_set_depth_stencil_state_json(cmd);
      apitrace_metal_encoder_state(session, encoder, payload.UTF8String);
      break;
    }
    case WMTRenderCommandSetBlendFactorAndStencilRef: {
      const struct wmtcmd_render_setblendcolor *cmd = (const struct wmtcmd_render_setblendcolor *)base;
      NSString *payload = dxmt_apitrace_set_blend_factor_json(cmd);
      apitrace_metal_encoder_state(session, encoder, payload.UTF8String);
      break;
    }
    case WMTRenderCommandSetViewports: {
      const struct wmtcmd_render_setviewports *cmd = (const struct wmtcmd_render_setviewports *)base;
      NSString *payload = dxmt_apitrace_set_viewports_json(cmd->viewports.ptr, cmd->viewport_count);
      apitrace_metal_encoder_state(session, encoder, payload.UTF8String);
      break;
    }
    case WMTRenderCommandSetScissorRects: {
      const struct wmtcmd_render_setscissorrects *cmd = (const struct wmtcmd_render_setscissorrects *)base;
      NSString *payload = dxmt_apitrace_set_scissor_rects_json(cmd->scissor_rects.ptr, cmd->rect_count);
      apitrace_metal_encoder_state(session, encoder, payload.UTF8String);
      break;
    }
    case WMTRenderCommandSetViewport: {
      const struct wmtcmd_render_setviewport *cmd = (const struct wmtcmd_render_setviewport *)base;
      NSString *payload = dxmt_apitrace_set_viewports_json(&cmd->viewport, 1);
      apitrace_metal_encoder_state(session, encoder, payload.UTF8String);
      break;
    }
    case WMTRenderCommandSetScissorRect: {
      const struct wmtcmd_render_setscissorrect *cmd = (const struct wmtcmd_render_setscissorrect *)base;
      NSString *payload = dxmt_apitrace_set_scissor_rects_json(&cmd->scissor_rect, 1);
      apitrace_metal_encoder_state(session, encoder, payload.UTF8String);
      break;
    }
    case WMTRenderCommandUseResource: {
      const struct wmtcmd_render_useresource *cmd = (const struct wmtcmd_render_useresource *)base;
      if ([(id)cmd->resource conformsToProtocol:@protocol(MTLBuffer)])
        dxmt_apitrace_snapshot_buffer(session, cmd->resource, NULL);
      apitrace_metal_use_resource(session, encoder, cmd->resource, cmd->usage, cmd->stages);
      break;
    }
    case WMTRenderCommandDraw: {
      const struct wmtcmd_render_draw *cmd = (const struct wmtcmd_render_draw *)base;
      apitrace_metal_draw_primitives(
          session, encoder, cmd->primitive_type, (uint32_t)cmd->vertex_start, (uint32_t)cmd->vertex_count,
          cmd->instance_count, cmd->base_instance);
      break;
    }
    case WMTRenderCommandDrawIndexed: {
      const struct wmtcmd_render_draw_indexed *cmd = (const struct wmtcmd_render_draw_indexed *)base;
      apitrace_metal_draw_indexed_primitives(
          session, encoder, cmd->primitive_type, (uint32_t)cmd->index_count, cmd->index_type,
          cmd->index_buffer, cmd->index_buffer_offset, cmd->instance_count, cmd->base_vertex, cmd->base_instance);
      break;
    }
    case WMTRenderCommandDrawIndirect: {
      const struct wmtcmd_render_draw_indirect *cmd = (const struct wmtcmd_render_draw_indirect *)base;
      apitrace_metal_draw_primitives_indirect(
          session, encoder, cmd->primitive_type, cmd->indirect_args_buffer, cmd->indirect_args_offset);
      break;
    }
    case WMTRenderCommandDrawIndexedIndirect: {
      const struct wmtcmd_render_draw_indexed_indirect *cmd = (const struct wmtcmd_render_draw_indexed_indirect *)base;
      apitrace_metal_draw_indexed_primitives_indirect(
          session, encoder, cmd->primitive_type, cmd->index_type, cmd->index_buffer, cmd->index_buffer_offset,
          cmd->indirect_args_buffer, cmd->indirect_args_offset);
      break;
    }
    case WMTRenderCommandWaitForFence:
    case WMTRenderCommandUpdateFence: {
      const struct wmtcmd_render_fence_op *cmd = (const struct wmtcmd_render_fence_op *)base;
      if (base->type == WMTRenderCommandWaitForFence)
        dxmt_apitrace_append_fence_op(state, "wait", cmd->fence, cmd->stages);
      else
        dxmt_apitrace_append_fence_op(state, "update", cmd->fence, cmd->stages);
      break;
    }
    case WMTRenderCommandMemoryBarrier: {
      const struct wmtcmd_render_memory_barrier *cmd = (const struct wmtcmd_render_memory_barrier *)base;
      NSString *payload = dxmt_apitrace_memory_barrier_json(cmd->scope, cmd->stages_before, cmd->stages_after);
      apitrace_metal_memory_barrier(session, encoder, payload.UTF8String);
      break;
    }
    default:
      break;
    }
  }
}

static void
dxmt_apitrace_record_compute_commands(apitrace_metal_session_t *session, obj_handle_t encoder, const struct wmtcmd_base *head) {
  DXMTApitraceEncoderState *state = [dxmt_apitrace_encoders objectForKey:dxmt_apitrace_key(encoder)];
  struct WMTSize threadgroup_size = {1, 1, 1};
  for (const struct wmtcmd_base *base = head; base; base = (const struct wmtcmd_base *)base->next.ptr) {
    switch ((enum WMTComputeCommandType)base->type) {
    case WMTComputeCommandSetPSO: {
      const struct wmtcmd_compute_setpso *cmd = (const struct wmtcmd_compute_setpso *)base;
      threadgroup_size = cmd->threadgroup_size;
      apitrace_metal_set_compute_pipeline_state(session, encoder, cmd->pso);
      break;
    }
    case WMTComputeCommandSetBuffer: {
      const struct wmtcmd_compute_setbuffer *cmd = (const struct wmtcmd_compute_setbuffer *)base;
      apitrace_metal_set_compute_buffer(session, encoder, cmd->buffer, cmd->offset, cmd->index);
      break;
    }
    case WMTComputeCommandSetBufferOffset: {
      const struct wmtcmd_compute_setbufferoffset *cmd = (const struct wmtcmd_compute_setbufferoffset *)base;
      apitrace_metal_set_compute_buffer_offset(session, encoder, cmd->offset, cmd->index);
      break;
    }
    case WMTComputeCommandSetBytes: {
      const struct wmtcmd_compute_setbytes *cmd = (const struct wmtcmd_compute_setbytes *)base;
      NSMutableDictionary *dict = [NSMutableDictionary dictionary];
      dict[@"kind"] = @"dxmt_set_compute_bytes";
      dict[@"index"] = @(cmd->index);
      dict[@"length"] = @(cmd->length);
      NSMutableArray *bytes = [NSMutableArray arrayWithCapacity:cmd->length];
      const uint8_t *raw = cmd->bytes.ptr;
      for (uint64_t i = 0; i < cmd->length; ++i)
        [bytes addObject:@(raw ? raw[i] : 0)];
      dict[@"bytes"] = bytes;
      NSString *payload = dxmt_apitrace_json_string(dict);
      apitrace_metal_set_compute_bytes(session, encoder, payload.UTF8String);
      break;
    }
    case WMTComputeCommandSetTexture: {
      const struct wmtcmd_compute_settexture *cmd = (const struct wmtcmd_compute_settexture *)base;
      apitrace_metal_set_compute_texture(session, encoder, cmd->texture, cmd->index);
      break;
    }
    case WMTComputeCommandUseResource: {
      const struct wmtcmd_compute_useresource *cmd = (const struct wmtcmd_compute_useresource *)base;
      if ([(id)cmd->resource conformsToProtocol:@protocol(MTLBuffer)])
        dxmt_apitrace_snapshot_buffer(session, cmd->resource, NULL);
      apitrace_metal_use_resource(session, encoder, cmd->resource, cmd->usage, 0);
      break;
    }
    case WMTComputeCommandDispatch: {
      const struct wmtcmd_compute_dispatch *cmd = (const struct wmtcmd_compute_dispatch *)base;
      apitrace_metal_dispatch_threadgroups(
          session, encoder, (uint32_t)cmd->size.width, (uint32_t)cmd->size.height, (uint32_t)cmd->size.depth,
          (uint32_t)threadgroup_size.width, (uint32_t)threadgroup_size.height, (uint32_t)threadgroup_size.depth);
      break;
    }
    case WMTComputeCommandDispatchThreads: {
      const struct wmtcmd_compute_dispatch *cmd = (const struct wmtcmd_compute_dispatch *)base;
      NSString *payload = dxmt_apitrace_dispatch_threads_json(&cmd->size, &threadgroup_size);
      apitrace_metal_dispatch_threads(session, encoder, payload.UTF8String);
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      const struct wmtcmd_compute_dispatch_indirect *cmd = (const struct wmtcmd_compute_dispatch_indirect *)base;
      apitrace_metal_dispatch_threadgroups_indirect(
          session, encoder, cmd->indirect_args_buffer, cmd->indirect_args_offset,
          (uint32_t)threadgroup_size.width, (uint32_t)threadgroup_size.height, (uint32_t)threadgroup_size.depth);
      break;
    }
    case WMTComputeCommandWaitForFence:
    case WMTComputeCommandUpdateFence: {
      const struct wmtcmd_compute_fence_op *cmd = (const struct wmtcmd_compute_fence_op *)base;
      if (base->type == WMTComputeCommandWaitForFence)
        dxmt_apitrace_append_fence_op(state, "wait", cmd->fence, 0);
      else
        dxmt_apitrace_append_fence_op(state, "update", cmd->fence, 0);
      break;
    }
    case WMTComputeCommandMemoryBarrier: {
      const struct wmtcmd_compute_memory_barrier *cmd = (const struct wmtcmd_compute_memory_barrier *)base;
      NSString *payload = dxmt_apitrace_memory_barrier_json(cmd->scope, 0, 0);
      apitrace_metal_memory_barrier(session, encoder, payload.UTF8String);
      break;
    }
    default:
      break;
    }
  }
}

static void
dxmt_apitrace_record_blit_commands(apitrace_metal_session_t *session, obj_handle_t encoder, const struct wmtcmd_base *head) {
  DXMTApitraceEncoderState *state = [dxmt_apitrace_encoders objectForKey:dxmt_apitrace_key(encoder)];
  for (const struct wmtcmd_base *base = head; base; base = (const struct wmtcmd_base *)base->next.ptr) {
    switch ((enum WMTBlitCommandType)base->type) {
    case WMTBlitCommandCopyFromBufferToBuffer: {
      dxmt_apitrace_begin_blit_encoder_if_needed(session, encoder, state);
      dxmt_apitrace_flush_blit_ops(session, encoder, state);
      dxmt_apitrace_flush_command_buffer_blit_batch(session, state.commandBuffer);
      const struct wmtcmd_blit_copy_from_buffer_to_buffer *cmd = (const struct wmtcmd_blit_copy_from_buffer_to_buffer *)base;
      apitrace_metal_copy_buffer(
          session, encoder, cmd->src, cmd->src_offset, cmd->dst, cmd->dst_offset, cmd->copy_length);
      break;
    }
    case WMTBlitCommandCopyFromBufferToTexture: {
      dxmt_apitrace_begin_blit_encoder_if_needed(session, encoder, state);
      dxmt_apitrace_flush_blit_ops(session, encoder, state);
      dxmt_apitrace_flush_command_buffer_blit_batch(session, state.commandBuffer);
      const struct wmtcmd_blit_copy_from_buffer_to_texture *cmd = (const struct wmtcmd_blit_copy_from_buffer_to_texture *)base;
      NSString *payload = dxmt_apitrace_copy_buffer_to_texture_json(
          cmd->src, cmd->src_offset, cmd->bytes_per_row, cmd->bytes_per_image, &cmd->size, cmd->dst, cmd->slice,
          cmd->level, &cmd->origin);
      apitrace_metal_copy_buffer_to_texture(session, encoder, cmd->src, cmd->dst, payload.UTF8String);
      break;
    }
    case WMTBlitCommandCopyFromTextureToTexture: {
      const struct wmtcmd_blit_copy_from_texture_to_texture *cmd = (const struct wmtcmd_blit_copy_from_texture_to_texture *)base;
      if (!state.blitOps.count) {
        dxmt_apitrace_accumulate_command_buffer_blit_fences(state.commandBuffer, state);
        dxmt_apitrace_accumulate_command_buffer_blit_copy_texture(session, state.commandBuffer, cmd);
      } else {
        [state.blitOps addObject:@{
          @"op" : @"copy_texture",
          @"source_texture_id" : @(cmd->src),
          @"destination_texture_id" : @(cmd->dst),
          @"payload" : dxmt_apitrace_copy_texture_json(
              cmd->src, cmd->dst, &cmd->src_origin, &cmd->src_size, cmd->src_slice, cmd->src_level,
              &cmd->dst_origin, cmd->dst_slice, cmd->dst_level),
        }];
      }
      break;
    }
    case WMTBlitCommandFillBuffer: {
      const struct wmtcmd_blit_fillbuffer *cmd = (const struct wmtcmd_blit_fillbuffer *)base;
      [state.blitOps addObject:@{
        @"op" : @"fill_buffer",
        @"buffer_id" : @(cmd->buffer),
        @"range_start" : @(cmd->offset),
        @"range_length" : @(cmd->length),
        @"value" : @(cmd->value),
      }];
      break;
    }
    case WMTBlitCommandWaitForFence:
    case WMTBlitCommandUpdateFence: {
      const struct wmtcmd_blit_fence_op *cmd = (const struct wmtcmd_blit_fence_op *)base;
      uint64_t fence = cmd->fence;
      if (base->type == WMTBlitCommandWaitForFence)
        [state.blitWaitFences appendBytes:&fence length:sizeof(fence)];
      else
        [state.blitUpdateFences appendBytes:&fence length:sizeof(fence)];
      break;
    }
    case WMTBlitCommandCopyFromTextureToBuffer:
    case WMTBlitCommandGenerateMipmaps:
    case WMTBlitCommandResolveCounters:
      dxmt_apitrace_begin_blit_encoder_if_needed(session, encoder, state);
      dxmt_apitrace_flush_blit_ops(session, encoder, state);
      dxmt_apitrace_flush_command_buffer_blit_batch(session, state.commandBuffer);
      break;
    default:
      break;
    }
  }
}

static void
dxmt_apitrace_begin_encoder_locked(
    apitrace_metal_session_t *session,
    DXMTApitraceEncoderKind kind,
    obj_handle_t encoder,
    obj_handle_t command_buffer,
    const struct WMTRenderPassInfo *render_pass_info) {
  if (!session || !dxmt_apitrace_current_d3d_sequence)
    return;
  if (![dxmt_apitrace_command_buffers objectForKey:dxmt_apitrace_key(command_buffer)])
    return;

  uint64_t begin_sequence = 0;
  BOOL metal_trace_began = YES;
  switch (kind) {
  case DXMTApitraceEncoderKindRender: {
    dxmt_apitrace_flush_command_buffer_blit_batch(session, command_buffer);
    NSString *payload = dxmt_apitrace_render_pass_json(render_pass_info);
    begin_sequence = apitrace_metal_render_encoder_begin(session, encoder, command_buffer, payload.UTF8String);
    break;
  }
  case DXMTApitraceEncoderKindCompute:
    dxmt_apitrace_flush_command_buffer_blit_batch(session, command_buffer);
    begin_sequence = apitrace_metal_compute_encoder_begin(session, encoder, command_buffer, "{}");
    break;
  case DXMTApitraceEncoderKindBlit:
    metal_trace_began = NO;
    break;
  }

  DXMTApitraceEncoderState *state = [[DXMTApitraceEncoderState alloc] init];
  state.beginSequence = begin_sequence;
  state.commandBuffer = command_buffer;
  state.d3dSequence = dxmt_apitrace_current_d3d_sequence;
  state.kind = kind;
  state.metalTraceBegan = metal_trace_began;
  [dxmt_apitrace_encoders setObject:state forKey:dxmt_apitrace_key(encoder)];
  [state release];
}

static void
dxmt_apitrace_end_encoder_locked(apitrace_metal_session_t *session, obj_handle_t encoder) {
  DXMTApitraceEncoderState *state = [dxmt_apitrace_encoders objectForKey:dxmt_apitrace_key(encoder)];
  if (!session || !state)
    return;

  if (state.kind == DXMTApitraceEncoderKindBlit) {
    if (state.metalTraceBegan) {
      dxmt_apitrace_flush_blit_ops(session, encoder, state);
    } else {
      if (state.blitOps.count) {
        dxmt_apitrace_flush_command_buffer_blit_batch(session, state.commandBuffer);
        dxmt_apitrace_emit_blit_encoder_batch(session, encoder, state);
      } else {
        dxmt_apitrace_accumulate_command_buffer_blit_fences(state.commandBuffer, state);
      }
    }
  }
  dxmt_apitrace_flush_fence_ops(session, encoder, state);

  switch (state.kind) {
  case DXMTApitraceEncoderKindRender:
    apitrace_metal_render_encoder_end(session, encoder);
    break;
  case DXMTApitraceEncoderKindCompute:
    apitrace_metal_compute_encoder_end(session, encoder);
    break;
  case DXMTApitraceEncoderKindBlit:
    if (state.metalTraceBegan)
      apitrace_metal_blit_encoder_end(session, encoder);
    break;
  }

  [dxmt_apitrace_encoders removeObjectForKey:dxmt_apitrace_key(encoder)];
}
#endif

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
 * image's header and path; dlopen(path, RTLD_NOLOAD) also holds the image (it loads nothing) while
 * dladdr is asked again and the header is read; then dlclose.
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

/* The image that holds anchor, if it's in the shared cache: held with dlopen(RTLD_NOLOAD) while its
 * header is read. */
static void
image_map_log_image(const char *when, const void *anchor, uintptr_t cache_start, uintptr_t cache_end) {
  Dl_info info;
  if (!anchor || !dladdr(anchor, &info) || !info.dli_fbase || !info.dli_fname)
    return;
  const uintptr_t base = (uintptr_t)info.dli_fbase;
  if (!(base >= cache_start && base < cache_end))
    return;
  void *held = dlopen(info.dli_fname, RTLD_NOLOAD | RTLD_LAZY | RTLD_LOCAL);
  if (!held)
    return;
  Dl_info again;
  if (dladdr(anchor, &again) && (uintptr_t)again.dli_fbase == base && again.dli_fname) {
    const char *leaf = strrchr(again.dli_fname, '/');
    leaf = leaf ? leaf + 1 : again.dli_fname;
    fprintf(stderr, "d9mt: image %s %s 0x%016llx-0x%016llx\n", when, leaf, (unsigned long long)base,
            (unsigned long long)(base + image_text_size((const struct mach_header *)again.dli_fbase)));
  }
  dlclose(held);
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
_MTLDevice_newCommandQueue(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newCommandQueueWithMaxCommandBufferCount:params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSAutoreleasePool_alloc_init(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret = (obj_handle_t)[[NSAutoreleasePool alloc] init];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandQueue_commandBuffer(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[[(id<MTLCommandQueue>)params->handle commandBuffer] retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_commit(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(id<MTLCommandBuffer>)params->handle commit];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_waitUntilCompleted(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(id<MTLCommandBuffer>)params->handle waitUntilCompleted];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_status(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLCommandBuffer>)params->handle status];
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
_MTLCommandBuffer_encodeSignalEvent(void *obj) {
  struct unixcall_generic_obj_obj_uint64_noret *params = obj;
  [(id<MTLCommandBuffer>)params->handle encodeSignalEvent:(id<MTLSharedEvent>)params->arg0 value:params->arg1];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newBuffer(void *obj) {
  struct unixcall_mtldevice_newbuffer *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTBufferInfo *info = params->info.ptr;
  id<MTLBuffer> buffer;
  const void *initial_bytes = info->memory.ptr;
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
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled()) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *address_payload = dxmt_apitrace_json_string(@{
        @"kind" : @"dxmt_buffer_gpu_address",
        @"buffer_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)params->ret],
        @"gpu_address" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)[buffer gpuAddress]],
      });
      apitrace_metal_object_metadata(dxmt_apitrace_session, params->ret, address_payload.UTF8String);
      apitrace_metal_register_buffer(
          dxmt_apitrace_session,
          params->ret,
          info->length,
          (uint32_t)[buffer storageMode],
          initial_bytes,
          initial_bytes ? info->length : 0);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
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
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && info->gpu_resource_id) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *payload = dxmt_apitrace_sampler_descriptor_json(info, params->ret);
      apitrace_metal_object_metadata(dxmt_apitrace_session, params->ret, payload.UTF8String);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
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
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && params->ret) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *payload = dxmt_apitrace_depth_stencil_json(info, params->ret);
      apitrace_metal_object_metadata(dxmt_apitrace_session, params->ret, payload.UTF8String);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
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
#if DXMT_APITRACE_METAL
  if (ret && dxmt_apitrace_runtime_enabled()) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *resource_payload = dxmt_apitrace_json_string(@{
        @"kind" : @"dxmt_texture_gpu_resource_id",
        @"texture_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)params->ret],
        @"gpu_resource_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)info->gpu_resource_id],
      });
      apitrace_metal_object_metadata(dxmt_apitrace_session, params->ret, resource_payload.UTF8String);
      NSString *descriptor_json = dxmt_apitrace_texture_descriptor_json(info);
      apitrace_metal_register_texture(dxmt_apitrace_session, params->ret, descriptor_json.UTF8String);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsPlacementSparse(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->handle;
  params->ret = 0;
  if (@available(macOS 26.4, *)) {
    params->ret = device.supportsPlacementSparse ? 1 : 0;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_sparseTileSize(void *obj) {
  struct unixcall_mtldevice_sparsetilesize *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  const struct WMTTextureInfo *info = params->info.ptr;
  struct WMTSparseTileSize *tile_size = params->tile_size.ptr;
  params->ret = 0;
  if (!info || !tile_size)
    return STATUS_SUCCESS;

  if (@available(macOS 26.0, *)) {
    const MTLPixelFormat format = to_metal_pixel_format(info->pixel_format);
    MTLSize size = [device sparseTileSizeWithTextureType:(MTLTextureType)info->type
                                             pixelFormat:format
                                             sampleCount:info->sample_count
                                          sparsePageSize:MTLSparsePageSize64];
    tile_size->width = size.width;
    tile_size->height = size.height;
    tile_size->depth = size.depth;
    tile_size->bytes = [device sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize64];
    params->ret = tile_size->width && tile_size->height && tile_size->depth && tile_size->bytes;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newPlacementHeap(void *obj) {
  struct unixcall_mtldevice_newplacementheap *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  const struct WMTPlacementHeapInfo *info = params->info.ptr;
  params->ret = 0;
  if (!info || !info->size)
    return STATUS_SUCCESS;

  if (@available(macOS 26.0, *)) {
    MTLHeapDescriptor *desc = [[MTLHeapDescriptor alloc] init];
    desc.type = MTLHeapTypePlacement;
    desc.size = info->size;
    desc.resourceOptions = (MTLResourceOptions)info->options;
    desc.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize64;
    params->ret = (obj_handle_t)[device newHeapWithDescriptor:desc];
    [desc release];
  }
  return STATUS_SUCCESS;
}

static MTLSparseTextureMappingMode
to_metal_sparse_texture_mapping_mode(enum WMTSparseTextureMappingMode mode) {
  switch (mode) {
  case WMTSparseTextureMappingModeUnmap:
    return MTLSparseTextureMappingModeUnmap;
  case WMTSparseTextureMappingModeMap:
  default:
    return MTLSparseTextureMappingModeMap;
  }
}

static NTSTATUS
_MTLDevice_updateSparseTextureMappings(void *obj) {
  struct unixcall_mtldevice_updatesparsetexturemappings *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  id<MTLTexture> texture = (id<MTLTexture>)params->texture;
  id<MTLHeap> heap = (id<MTLHeap>)params->heap;
  const struct WMTSparseTextureMappingOperation *operations = params->operations.ptr;
  params->ret = 0;
  if (!texture || !operations || !params->operation_count)
    return STATUS_SUCCESS;

  if (@available(macOS 26.0, *)) {
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTLSharedEvent> event = [device newSharedEvent];
    if (!queue || !event) {
      [queue release];
      [event release];
      return STATUS_SUCCESS;
    }

    MTL4UpdateSparseTextureMappingOperation *mtl_ops =
        calloc((size_t)params->operation_count, sizeof(*mtl_ops));
    if (!mtl_ops) {
      [queue release];
      [event release];
      return STATUS_SUCCESS;
    }

    for (uint64_t i = 0; i < params->operation_count; ++i) {
      const struct WMTSparseTextureMappingOperation *src = &operations[i];
      mtl_ops[i].mode = to_metal_sparse_texture_mapping_mode(src->mode);
      mtl_ops[i].textureRegion = MTLRegionMake3D(src->x, src->y, src->z,
                                                 src->width, src->height,
                                                 src->depth);
      mtl_ops[i].textureLevel = src->level;
      mtl_ops[i].textureSlice = src->slice;
      mtl_ops[i].heapOffset = src->heap_offset;
    }

    [queue updateTextureMappings:texture
                            heap:heap
                      operations:mtl_ops
                           count:(NSUInteger)params->operation_count];
    [queue signalEvent:event value:1];
    params->ret = [event waitUntilSignaledValue:1 timeoutMS:UINT64_MAX] ? 1 : 0;

    free(mtl_ops);
    [queue release];
    [event release];
  }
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
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled()) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *resource_payload = dxmt_apitrace_json_string(@{
        @"kind" : @"dxmt_texture_gpu_resource_id",
        @"texture_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)params->ret],
        @"gpu_resource_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)info->gpu_resource_id],
      });
      apitrace_metal_object_metadata(dxmt_apitrace_session, params->ret, resource_payload.UTF8String);
      NSString *descriptor_json = dxmt_apitrace_texture_descriptor_json(info);
      apitrace_metal_register_texture(dxmt_apitrace_session, params->ret, descriptor_json.UTF8String);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif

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
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && params->ret) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *resource_payload = dxmt_apitrace_json_string(@{
        @"kind" : @"dxmt_texture_gpu_resource_id",
        @"texture_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)params->ret],
        @"gpu_resource_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)params->gpu_resource_id],
      });
      apitrace_metal_object_metadata(dxmt_apitrace_session, params->ret, resource_payload.UTF8String);
      NSString *view_payload = dxmt_apitrace_texture_view_json(params);
      apitrace_metal_object_metadata(dxmt_apitrace_session, params->ret, view_payload.UTF8String);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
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
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && !err && params->ret_library) {
    const void *bytes = NULL;
    size_t size = 0;
    dispatch_data_t mapped = dispatch_data_create_map((dispatch_data_t)params->data, &bytes, &size);
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      apitrace_metal_register_library(dxmt_apitrace_session, params->ret_library, bytes, size);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
    (void)mapped;
  }
#endif
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLLibrary_newFunction(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  id<MTLLibrary> library = (id<MTLLibrary>)params->handle;
  NSString *name = [[NSString alloc] initWithCString:(char *)params->arg encoding:NSUTF8StringEncoding];
  params->ret = (obj_handle_t)[library newFunctionWithName:name];
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && params->ret) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    dxmt_apitrace_track_function_locked(params->ret, params->handle, name);
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  [name release];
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

static NTSTATUS
_MTLDevice_newComputePipelineState(void *obj) {
  struct unixcall_mtldevice_newcomputepso *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  const struct WMTComputePipelineInfo *info = params->info.ptr;
  MTLComputePipelineDescriptor *descriptor = [[MTLComputePipelineDescriptor alloc] init];
  NSError *err = NULL;
  descriptor.computeFunction = (id<MTLFunction>)info->compute_function;
  descriptor.threadGroupSizeIsMultipleOfThreadExecutionWidth = info->tgsize_is_multiple_of_sgwidth;
  for (unsigned i = 0; i < 31; i++) {
    if (info->immutable_buffers & (1 << i))
      descriptor.buffers[i].mutability = MTLMutabilityImmutable;
  }
  if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
    descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                    count:info->num_binary_archives_for_lookup];
  MTLPipelineOption options =
      info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  params->ret_pso =
      (obj_handle_t)[device newComputePipelineStateWithDescriptor:descriptor options:options reflection:nil error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  if (!err && info->binary_archive_for_serialization) {
    [(id<MTLBinaryArchive>)info->binary_archive_for_serialization addComputePipelineFunctionsWithDescriptor:descriptor
                                                                                                      error:&err];
  }
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && params->ret_pso) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *descriptor_json = dxmt_apitrace_compute_pipeline_json(info);
      apitrace_metal_register_compute_pipeline(
          dxmt_apitrace_session,
          params->ret_pso,
          descriptor_json.UTF8String,
          info->compute_function);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_blitCommandEncoder(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[[(id<MTLCommandBuffer>)params->handle blitCommandEncoder] retain];
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled()) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    dxmt_apitrace_begin_encoder_locked(
        dxmt_apitrace_ensure_session_locked(),
        DXMTApitraceEncoderKindBlit,
        params->ret,
        params->handle,
        NULL);
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_computeCommandEncoder(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  params->ret = (obj_handle_t)[[(id<MTLCommandBuffer>)params->handle computeCommandEncoderWithDispatchType:params->arg ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial] retain];
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled()) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    dxmt_apitrace_begin_encoder_locked(
        dxmt_apitrace_ensure_session_locked(),
        DXMTApitraceEncoderKindCompute,
        params->ret,
        params->handle,
        NULL);
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  return STATUS_SUCCESS;
}

/* render-target extent of the current pass, for scissor clamping; safe as a file-static since passes replay strictly in order on one thread. */
static uint32_t g_dxmt_pass_rt_w = 0;
static uint32_t g_dxmt_pass_rt_h = 0;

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
_MTLCommandBuffer_renderCommandEncoder(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  struct WMTRenderPassInfo *info = (struct WMTRenderPassInfo *)params->arg;
  MTLRenderPassDescriptor *descriptor = [[MTLRenderPassDescriptor alloc] init];
  /* a gap color slot must stay at the nil/DontCare descriptor default: stamping storeAction=Store on it trips MTL_DEBUG_LAYER_VALIDATE_LOAD_ACTIONS. */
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

  /* capture this pass's extent: an out-of-bounds scissor (e.g. from a mip-downsample blit) aborts Metal's debug layer, unlike Vulkan which auto-clamps. */
  {
    id<MTLTexture> c0 = (id<MTLTexture>)info->colors[0].texture;
    id<MTLTexture> dt = (id<MTLTexture>)info->depth.texture;
    unsigned eff_w = c0 ? (unsigned)([c0 width] >> info->colors[0].level)
                        : (dt ? (unsigned)([dt width] >> info->depth.level) : 0);
    unsigned eff_h = c0 ? (unsigned)([c0 height] >> info->colors[0].level)
                        : (dt ? (unsigned)([dt height] >> info->depth.level) : 0);
    g_dxmt_pass_rt_w = info->render_target_width ? info->render_target_width : eff_w;
    g_dxmt_pass_rt_h = info->render_target_height ? info->render_target_height : eff_h;
  }

  if (info->tile_height && info->tile_width) {
    descriptor.tileWidth = info->tile_width;
    descriptor.tileHeight = info->tile_height;
  }

  params->ret = (obj_handle_t)[[(id<MTLCommandBuffer>)params->handle renderCommandEncoderWithDescriptor:descriptor] retain];
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled()) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    dxmt_apitrace_begin_encoder_locked(
        dxmt_apitrace_ensure_session_locked(),
        DXMTApitraceEncoderKindRender,
        params->ret,
        params->handle,
        info);
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif

  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandEncoder_endEncoding(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(id<MTLCommandEncoder>)params->handle endEncoding];
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled()) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    dxmt_apitrace_end_encoder_locked(dxmt_apitrace_session, params->handle);
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  return STATUS_SUCCESS;
}

#ifndef DXMT_NO_PRIVATE_API

typedef NS_ENUM(NSUInteger, MTLLogicOperation) {
  MTLLogicOperationClear,
  MTLLogicOperationSet,
  MTLLogicOperationCopy,
  MTLLogicOperationCopyInverted,
  MTLLogicOperationNoop,
  MTLLogicOperationInvert,
  MTLLogicOperationAnd,
  MTLLogicOperationNand,
  MTLLogicOperationOr,
  MTLLogicOperationNor,
  MTLLogicOperationXor,
  MTLLogicOperationEquivalence,
  MTLLogicOperationAndReverse,
  MTLLogicOperationAndInverted,
  MTLLogicOperationOrReverse,
  MTLLogicOperationOrInverted,
};

@interface
MTLRenderPipelineDescriptor ()

- (void)setLogicOperationEnabled:(BOOL)enable;
- (void)setLogicOperation:(MTLLogicOperation)op;

@end

@interface
MTLMeshRenderPipelineDescriptor ()

- (void)setLogicOperationEnabled:(BOOL)enable;
- (void)setLogicOperation:(MTLLogicOperation)op;

@end

#endif

static MTLRenderPipelineDescriptor *
_wm_render_pipeline_descriptor(const struct WMTRenderPipelineInfo *info) {
  MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];

  for (unsigned i = 0; i < 8; i++) {
    descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->colors[i].pixel_format);
    descriptor.colorAttachments[i].blendingEnabled = info->colors[i].blending_enabled;
    descriptor.colorAttachments[i].writeMask = (MTLColorWriteMask)info->colors[i].write_mask;

    descriptor.colorAttachments[i].alphaBlendOperation = (MTLBlendOperation)info->colors[i].alpha_blend_operation;
    descriptor.colorAttachments[i].rgbBlendOperation = (MTLBlendOperation)info->colors[i].rgb_blend_operation;

    descriptor.colorAttachments[i].sourceRGBBlendFactor = (MTLBlendFactor)info->colors[i].src_rgb_blend_factor;
    descriptor.colorAttachments[i].sourceAlphaBlendFactor = (MTLBlendFactor)info->colors[i].src_alpha_blend_factor;
    descriptor.colorAttachments[i].destinationRGBBlendFactor = (MTLBlendFactor)info->colors[i].dst_rgb_blend_factor;
    descriptor.colorAttachments[i].destinationAlphaBlendFactor = (MTLBlendFactor)info->colors[i].dst_alpha_blend_factor;
  }

  for (unsigned i = 0; i < 31; i++) {
    if (info->immutable_fragment_buffers & (1 << i))
      descriptor.fragmentBuffers[i].mutability = MTLMutabilityImmutable;
    if (info->immutable_vertex_buffers & (1 << i))
      descriptor.vertexBuffers[i].mutability = MTLMutabilityImmutable;
  }

#ifndef DXMT_NO_PRIVATE_API
  [descriptor setLogicOperationEnabled:info->logic_operation_enabled];
  [descriptor setLogicOperation:(MTLLogicOperation)info->logic_operation];
#endif
  descriptor.depthAttachmentPixelFormat = to_metal_pixel_format(info->depth_pixel_format);
  descriptor.stencilAttachmentPixelFormat = to_metal_pixel_format(info->stencil_pixel_format);
  descriptor.alphaToCoverageEnabled = info->alpha_to_coverage_enabled;
  descriptor.rasterizationEnabled = info->rasterization_enabled;
  descriptor.rasterSampleCount = info->raster_sample_count;
  descriptor.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)info->input_primitive_topology;
  descriptor.tessellationPartitionMode = (MTLTessellationPartitionMode)info->tessellation_partition_mode;
  descriptor.tessellationFactorStepFunction = (MTLTessellationFactorStepFunction)info->tessellation_factor_step;
  descriptor.tessellationOutputWindingOrder = (MTLWinding)info->tessellation_output_winding_order;
  descriptor.maxTessellationFactor = info->max_tessellation_factor;

  descriptor.vertexFunction = (id<MTLFunction>)info->vertex_function;
  descriptor.fragmentFunction = (id<MTLFunction>)info->fragment_function;

  if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
    descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                    count:info->num_binary_archives_for_lookup];
  return descriptor;
}

static NTSTATUS
_MTLDevice_newRenderPipelineState(void *obj) {
  struct unixcall_mtldevice_newrenderpso *params = obj;
  const struct WMTRenderPipelineInfo *info = params->info.ptr;
  MTLRenderPipelineDescriptor *descriptor = _wm_render_pipeline_descriptor(info);
  NSError *err = NULL;
  MTLPipelineOption options =
      info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithDescriptor:descriptor
                                                                                              options:options
                                                                                           reflection:nil
                                                                                                error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  const BOOL pso_created = params->ret_pso != 0;
  if (pso_created && info->binary_archive_for_serialization) {
    [(id<MTLBinaryArchive>)info->binary_archive_for_serialization addRenderPipelineFunctionsWithDescriptor:descriptor
                                                                                                     error:&err];
  }
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && pso_created) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *descriptor_json = dxmt_apitrace_render_pipeline_json(info);
      apitrace_metal_register_render_pipeline(
          dxmt_apitrace_session,
          params->ret_pso,
          descriptor_json.UTF8String,
          info->vertex_function,
          info->fragment_function);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  [descriptor release];
  return STATUS_SUCCESS;
}

static id<MTLFunction>
DXMTGetNullFragmentFunction(id<MTLDevice> device) {
  static NSMutableDictionary *functions_by_device = nil;

  @synchronized([MTLMeshRenderPipelineDescriptor class]) {
    if (!functions_by_device)
      functions_by_device = [[NSMutableDictionary alloc] init];

    NSValue *key = [[NSValue alloc] initWithBytes:&device objCType:@encode(void *)];
    id<MTLFunction> function = [functions_by_device objectForKey:key];
    if (function) {
      [key release];
      return function;
    }

    NSString *source = @"using namespace metal;\n"
                       "fragment void dxmt_null_fragment() {}\n";
    NSError *err = NULL;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&err];
    if (!library) {
      fprintf(stderr,
              "err:   DXMT failed to create null fragment library: %s\n",
              [[err localizedDescription] UTF8String]);
      [key release];
      return nil;
    }

    function = [library newFunctionWithName:@"dxmt_null_fragment"];
    if (!function) {
      fprintf(stderr,
              "err:   DXMT failed to create null fragment function\n");
      [library release];
      [key release];
      return nil;
    }

    [functions_by_device setObject:function forKey:key];
    [function release];
    [library release];
    function = [functions_by_device objectForKey:key];
    [key release];
    return function;
  }
}

static NTSTATUS
_MTLDevice_newRenderPipelineStateWithVertexDescriptor(void *obj) {
  struct unixcall_mtldevice_newrenderpso_vtx *params = obj;
  const struct WMTRenderPipelineInfo *info = params->info.ptr;
  const struct WMTRenderPipelineVertexInfo *vertex_info = params->vertex_info.ptr;
  MTLRenderPipelineDescriptor *descriptor = _wm_render_pipeline_descriptor(info);

  if (vertex_info && (vertex_info->num_attributes || vertex_info->num_layouts)) {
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
      vd.layouts[i].stride = layout->stride;
      vd.layouts[i].stepFunction = (MTLVertexStepFunction)layout->step_function;
      vd.layouts[i].stepRate =
          layout->step_function == WMTVertexStepFunctionConstant ? 0 : layout->step_rate;
    }
    descriptor.vertexDescriptor = vd;
  }

  NSError *err = NULL;
  params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithDescriptor:descriptor
                                                                                              options:MTLPipelineOptionNone
                                                                                           reflection:nil
                                                                                                error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newMeshRenderPipelineState(void *obj) {
  struct unixcall_mtldevice_newmeshrenderpso *params = obj;
  const struct WMTMeshRenderPipelineInfo *info = params->info.ptr;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  MTLMeshRenderPipelineDescriptor *descriptor = [[MTLMeshRenderPipelineDescriptor alloc] init];

  for (unsigned i = 0; i < 8; i++) {
    descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->colors[i].pixel_format);
    descriptor.colorAttachments[i].blendingEnabled = info->colors[i].blending_enabled;
    descriptor.colorAttachments[i].writeMask = (MTLColorWriteMask)info->colors[i].write_mask;

    descriptor.colorAttachments[i].alphaBlendOperation = (MTLBlendOperation)info->colors[i].alpha_blend_operation;
    descriptor.colorAttachments[i].rgbBlendOperation = (MTLBlendOperation)info->colors[i].rgb_blend_operation;

    descriptor.colorAttachments[i].sourceRGBBlendFactor = (MTLBlendFactor)info->colors[i].src_rgb_blend_factor;
    descriptor.colorAttachments[i].sourceAlphaBlendFactor = (MTLBlendFactor)info->colors[i].src_alpha_blend_factor;
    descriptor.colorAttachments[i].destinationRGBBlendFactor = (MTLBlendFactor)info->colors[i].dst_rgb_blend_factor;
    descriptor.colorAttachments[i].destinationAlphaBlendFactor = (MTLBlendFactor)info->colors[i].dst_alpha_blend_factor;
  }

  for (unsigned i = 0; i < 31; i++) {
    if (info->immutable_fragment_buffers & (1 << i))
      descriptor.fragmentBuffers[i].mutability = MTLMutabilityImmutable;
    if (info->immutable_mesh_buffers & (1 << i))
      descriptor.meshBuffers[i].mutability = MTLMutabilityImmutable;
    if (info->immutable_object_buffers & (1 << i))
      descriptor.objectBuffers[i].mutability = MTLMutabilityImmutable;
  }

#ifndef DXMT_NO_PRIVATE_API
  [descriptor setLogicOperationEnabled:info->logic_operation_enabled];
  [descriptor setLogicOperation:(MTLLogicOperation)info->logic_operation];
#endif
  descriptor.depthAttachmentPixelFormat = to_metal_pixel_format(info->depth_pixel_format);
  descriptor.stencilAttachmentPixelFormat = to_metal_pixel_format(info->stencil_pixel_format);
  descriptor.alphaToCoverageEnabled = info->alpha_to_coverage_enabled;
  descriptor.rasterizationEnabled = info->rasterization_enabled;
  descriptor.rasterSampleCount = info->raster_sample_count;

  descriptor.objectFunction = (id<MTLFunction>)info->object_function;
  descriptor.meshFunction = (id<MTLFunction>)info->mesh_function;
  id<MTLFunction> fragment_function = (id<MTLFunction>)info->fragment_function;
  if (info->rasterization_enabled && !fragment_function)
    fragment_function = DXMTGetNullFragmentFunction(device);
  descriptor.fragmentFunction = fragment_function;
  descriptor.payloadMemoryLength = info->payload_memory_length;

  if (info->rasterization_enabled && !info->fragment_function) {
    fprintf(stderr,
            "warn:  DXMT diagnostic: Metal mesh render descriptor has rasterization enabled but no D3D pixel shader; "
            "using_null_fragment=%u; "
            "object=0x%llx mesh=0x%llx depth=%u stencil=%u samples=%u payload=%u rt=[%u,%u,%u,%u,%u,%u,%u,%u]\n",
            fragment_function ? 1 : 0,
            (unsigned long long)info->object_function,
            (unsigned long long)info->mesh_function,
            info->depth_pixel_format,
            info->stencil_pixel_format,
            info->raster_sample_count,
            info->payload_memory_length,
            info->colors[0].pixel_format,
            info->colors[1].pixel_format,
            info->colors[2].pixel_format,
            info->colors[3].pixel_format,
            info->colors[4].pixel_format,
            info->colors[5].pixel_format,
            info->colors[6].pixel_format,
            info->colors[7].pixel_format);
  }

  descriptor.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = info->mesh_tgsize_is_multiple_of_sgwidth;
  descriptor.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = info->object_tgsize_is_multiple_of_sgwidth;

  MTLPipelineOption options = MTLPipelineOptionNone;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
      descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                      count:info->num_binary_archives_for_lookup];
    options = info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  }
#endif
  NSError *err = NULL;
  params->ret_pso = (obj_handle_t)[device newRenderPipelineStateWithMeshDescriptor:descriptor
                                                                           options:options
                                                                        reflection:nil
                                                                             error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  const BOOL pso_created = params->ret_pso != 0;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    if (pso_created && info->binary_archive_for_serialization) {
      [(id<MTLBinaryArchive>)info->binary_archive_for_serialization
          addMeshRenderPipelineFunctionsWithDescriptor:descriptor
                                                 error:&err];
    }
  }
#endif
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && pso_created) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *descriptor_json = dxmt_apitrace_mesh_render_pipeline_json(info);
      apitrace_metal_register_mesh_render_pipeline(
          dxmt_apitrace_session,
          params->ret_pso,
          descriptor_json.UTF8String,
          info->object_function,
          info->mesh_function,
          info->fragment_function);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBlitCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  id<MTLBlitCommandEncoder> encoder = (id<MTLBlitCommandEncoder>)params->encoder;
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled()) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    DXMTApitraceEncoderState *state = [dxmt_apitrace_encoders objectForKey:dxmt_apitrace_key(params->encoder)];
    if (dxmt_apitrace_session && state) {
      dxmt_apitrace_record_blit_commands(dxmt_apitrace_session, params->encoder, next);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  while (next) {
    switch ((enum WMTBlitCommandType)next->type) {
    default:
      assert(!next->type && "unhandled blit command type");
      break;
    case WMTBlitCommandCopyFromBufferToBuffer: {
      struct wmtcmd_blit_copy_from_buffer_to_buffer *body = (struct wmtcmd_blit_copy_from_buffer_to_buffer *)next;
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
                     toBuffer:(id<MTLBuffer>)body->dst
            destinationOffset:body->dst_offset
                         size:body->copy_length];
      break;
    }
    case WMTBlitCommandCopyFromBufferToTexture: {
      struct wmtcmd_blit_copy_from_buffer_to_texture *body = (struct wmtcmd_blit_copy_from_buffer_to_texture *)next;
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
            sourceBytesPerRow:body->bytes_per_row
          sourceBytesPerImage:body->bytes_per_image
                   sourceSize:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
                    toTexture:(id<MTLTexture>)body->dst
             destinationSlice:body->slice
             destinationLevel:body->level
            destinationOrigin:MTLOriginMake(body->origin.x, body->origin.y, body->origin.z)];
      break;
    }
    case WMTBlitCommandCopyFromTextureToBuffer: {
      struct wmtcmd_blit_copy_from_texture_to_buffer *body = (struct wmtcmd_blit_copy_from_texture_to_buffer *)next;
      [encoder copyFromTexture:(id<MTLTexture>)body->src
                       sourceSlice:body->slice
                       sourceLevel:body->level
                      sourceOrigin:MTLOriginMake(body->origin.x, body->origin.y, body->origin.z)
                        sourceSize:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
                          toBuffer:(id<MTLBuffer>)body->dst
                 destinationOffset:body->offset
            destinationBytesPerRow:body->bytes_per_row
          destinationBytesPerImage:body->bytes_per_image];
      break;
    }
    case WMTBlitCommandCopyFromTextureToTexture: {
      struct wmtcmd_blit_copy_from_texture_to_texture *body = (struct wmtcmd_blit_copy_from_texture_to_texture *)next;
      [encoder copyFromTexture:(id<MTLTexture>)body->src
                   sourceSlice:body->src_slice
                   sourceLevel:body->src_level
                  sourceOrigin:MTLOriginMake(body->src_origin.x, body->src_origin.y, body->src_origin.z)
                    sourceSize:MTLSizeMake(body->src_size.width, body->src_size.height, body->src_size.depth)
                     toTexture:(id<MTLTexture>)body->dst
              destinationSlice:body->dst_slice
              destinationLevel:body->dst_level
             destinationOrigin:MTLOriginMake(body->dst_origin.x, body->dst_origin.y, body->dst_origin.z)];
      break;
    }
    case WMTBlitCommandGenerateMipmaps: {
      struct wmtcmd_blit_generate_mipmaps *body = (struct wmtcmd_blit_generate_mipmaps *)next;
      [encoder generateMipmapsForTexture:(id<MTLTexture>)body->texture];
      break;
    }
    case WMTBlitCommandUpdateFence: {
      struct wmtcmd_blit_fence_op *body = (struct wmtcmd_blit_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandWaitForFence: {
      struct wmtcmd_blit_fence_op *body = (struct wmtcmd_blit_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandFillBuffer: {
      struct wmtcmd_blit_fillbuffer *body = (struct wmtcmd_blit_fillbuffer *)next;
      [encoder fillBuffer:(id<MTLBuffer>)body->buffer range:NSMakeRange(body->offset, body->length) value:body->value];
      break;
    }
    case WMTBlitCommandResolveCounters: {
      struct wmtcmd_blit_resolvecounters *body = (struct wmtcmd_blit_resolvecounters *)next;
      [encoder resolveCounters:(id<MTLCounterSampleBuffer>)body->sample_buffer
                       inRange:NSMakeRange(body->start, body->len)
             destinationBuffer:(id<MTLBuffer>)body->dst_buffer
             destinationOffset:body->dst_offset];
      break;
    }
    }

    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLComputeCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  id<MTLComputeCommandEncoder> encoder = (id<MTLComputeCommandEncoder>)params->encoder;
  MTLSize threadgroup_size = {0, 0, 0};
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled()) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    DXMTApitraceEncoderState *state = [dxmt_apitrace_encoders objectForKey:dxmt_apitrace_key(params->encoder)];
    if (dxmt_apitrace_session && state) {
      dxmt_apitrace_record_compute_commands(dxmt_apitrace_session, params->encoder, next);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  while (next) {
    switch ((enum WMTComputeCommandType)next->type) {
    default:
      assert(!next->type && "unhandled compute command type");
      break;
    case WMTComputeCommandDispatch: {
      struct wmtcmd_compute_dispatch *body = (struct wmtcmd_compute_dispatch *)next;
      [encoder dispatchThreadgroups:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
              threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchThreads: {
      struct wmtcmd_compute_dispatch *body = (struct wmtcmd_compute_dispatch *)next;
      [encoder dispatchThreads:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
          threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      struct wmtcmd_compute_dispatch_indirect *body = (struct wmtcmd_compute_dispatch_indirect *)next;
      [encoder dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                                 indirectBufferOffset:body->indirect_args_offset
                                threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandSetPSO: {
      struct wmtcmd_compute_setpso *body = (struct wmtcmd_compute_setpso *)next;
      [encoder setComputePipelineState:(id<MTLComputePipelineState>)body->pso];
      threadgroup_size.width = body->threadgroup_size.width;
      threadgroup_size.height = body->threadgroup_size.height;
      threadgroup_size.depth = body->threadgroup_size.depth;
      break;
    }
    case WMTComputeCommandSetBuffer: {
      struct wmtcmd_compute_setbuffer *body = (struct wmtcmd_compute_setbuffer *)next;
      [encoder setBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetBufferOffset: {
      struct wmtcmd_compute_setbufferoffset *body = (struct wmtcmd_compute_setbufferoffset *)next;
      [encoder setBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetArgumentBuffer: {
      struct wmtcmd_compute_setargumentbuffer *body = (struct wmtcmd_compute_setargumentbuffer *)next;
      [encoder setBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetArgumentBufferOffset: {
      struct wmtcmd_compute_setargumentbufferoffset *body =
          (struct wmtcmd_compute_setargumentbufferoffset *)next;
      [encoder setBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandUseResource: {
      struct wmtcmd_compute_useresource *body = (struct wmtcmd_compute_useresource *)next;
      [encoder useResource:(id<MTLResource>)body->resource usage:(MTLResourceUsage)body->usage];
      break;
    }
    case WMTComputeCommandSetBytes: {
      struct wmtcmd_compute_setbytes *body = (struct wmtcmd_compute_setbytes *)next;
      [encoder setBytes:body->bytes.ptr length:body->length atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetTexture: {
      struct wmtcmd_compute_settexture *body = (struct wmtcmd_compute_settexture *)next;
      [encoder setTexture:(id<MTLTexture>)body->texture atIndex:body->index];
      break;
    }
    case WMTComputeCommandUpdateFence: {
      struct wmtcmd_compute_fence_op *body = (struct wmtcmd_compute_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTComputeCommandWaitForFence: {
      struct wmtcmd_compute_fence_op *body = (struct wmtcmd_compute_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTComputeCommandMemoryBarrier: {
      struct wmtcmd_compute_memory_barrier *body = (struct wmtcmd_compute_memory_barrier *)next;
      [encoder memoryBarrierWithScope:(MTLBarrierScope)body->scope];
      break;
    }
    }

    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLRenderCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  id<MTLRenderCommandEncoder> encoder = (id<MTLRenderCommandEncoder>)params->encoder;
  id<MTLRenderPipelineState> current_pso = nil;
  id<MTLDepthStencilState> current_dsso = nil;
  uint8_t current_stencil_ref = 0;
  bool current_stencil_ref_valid = false;
  bool current_rasterizer_state_valid = false;
  struct wmtcmd_render_setrasterizerstate current_rasterizer_state = {0};
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled()) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    DXMTApitraceEncoderState *state = [dxmt_apitrace_encoders objectForKey:dxmt_apitrace_key(params->encoder)];
    if (dxmt_apitrace_session && state) {
      dxmt_apitrace_record_render_commands(dxmt_apitrace_session, params->encoder, next);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  while (next) {
    switch ((enum WMTRenderCommandType)next->type) {
    default:
      assert(!next->type && "unhandled render command type");
      break;
    case WMTRenderCommandNop:
      break;
    case WMTRenderCommandUseResource: {
      struct wmtcmd_render_useresource *body = (struct wmtcmd_render_useresource *)next;
      [encoder useResource:(id<MTLResource>)body->resource
                     usage:(MTLResourceUsage)body->usage
                    stages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandSetVertexBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      [encoder setVertexBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetVertexBufferOffset: {
      struct wmtcmd_render_setbufferoffset *body = (struct wmtcmd_render_setbufferoffset *)next;
      [encoder setVertexBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      [encoder setFragmentBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentBufferOffset: {
      struct wmtcmd_render_setbufferoffset *body = (struct wmtcmd_render_setbufferoffset *)next;
      [encoder setFragmentBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetArgumentBuffer: {
      struct wmtcmd_render_setargumentbuffer *body = (struct wmtcmd_render_setargumentbuffer *)next;
      if (body->stages & WMTRenderStageVertex)
        [encoder setVertexBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      if (body->stages & WMTRenderStageFragment)
        [encoder setFragmentBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      if (body->stages & WMTRenderStageObject)
        [encoder setObjectBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      if (body->stages & WMTRenderStageMesh)
        [encoder setMeshBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetArgumentBufferOffset: {
      struct wmtcmd_render_setargumentbufferoffset *body =
          (struct wmtcmd_render_setargumentbufferoffset *)next;
      if (body->stages & WMTRenderStageVertex)
        [encoder setVertexBufferOffset:body->offset atIndex:body->index];
      if (body->stages & WMTRenderStageFragment)
        [encoder setFragmentBufferOffset:body->offset atIndex:body->index];
      if (body->stages & WMTRenderStageObject)
        [encoder setObjectBufferOffset:body->offset atIndex:body->index];
      if (body->stages & WMTRenderStageMesh)
        [encoder setMeshBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetMeshBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      [encoder setMeshBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetMeshBufferOffset: {
      struct wmtcmd_render_setbufferoffset *body = (struct wmtcmd_render_setbufferoffset *)next;
      [encoder setMeshBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetObjectBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetObjectBufferOffset: {
      struct wmtcmd_render_setbufferoffset *body = (struct wmtcmd_render_setbufferoffset *)next;
      [encoder setObjectBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentBytes: {
      struct wmtcmd_render_setbytes *body = (struct wmtcmd_render_setbytes *)next;
      [encoder setFragmentBytes:body->bytes.ptr length:body->length atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentTexture: {
      struct wmtcmd_render_settexture *body = (struct wmtcmd_render_settexture *)next;
      [encoder setFragmentTexture:(id<MTLTexture>)body->texture atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetRasterizerState: {
      struct wmtcmd_render_setrasterizerstate *body = (struct wmtcmd_render_setrasterizerstate *)next;
      if (!current_rasterizer_state_valid ||
          current_rasterizer_state.fill_mode != body->fill_mode ||
          current_rasterizer_state.cull_mode != body->cull_mode ||
          current_rasterizer_state.depth_clip_mode != body->depth_clip_mode ||
          current_rasterizer_state.winding != body->winding ||
          current_rasterizer_state.depth_bias != body->depth_bias ||
          current_rasterizer_state.scole_scale != body->scole_scale ||
          current_rasterizer_state.depth_bias_clamp != body->depth_bias_clamp) {
        [encoder setTriangleFillMode:(MTLTriangleFillMode)body->fill_mode];
        [encoder setCullMode:(MTLCullMode)body->cull_mode];
        [encoder setDepthClipMode:(MTLDepthClipMode)body->depth_clip_mode];
        [encoder setDepthBias:body->depth_bias slopeScale:body->scole_scale clamp:body->depth_bias_clamp];
        [encoder setFrontFacingWinding:(MTLWinding)body->winding];
        current_rasterizer_state = *body;
        current_rasterizer_state_valid = true;
      }
      break;
    }
    case WMTRenderCommandSetViewports: {
      struct wmtcmd_render_setviewports *body = (struct wmtcmd_render_setviewports *)next;
      [encoder setViewports:(const MTLViewport *)body->viewports.ptr count:body->viewport_count];
      break;
    }
    case WMTRenderCommandSetScissorRects: {
      struct wmtcmd_render_setscissorrects *body = (struct wmtcmd_render_setscissorrects *)next;
      [encoder setScissorRects:(const MTLScissorRect *)body->scissor_rects.ptr count:body->rect_count];
      break;
    }
    case WMTRenderCommandSetPSO: {
      struct wmtcmd_render_setpso *body = (struct wmtcmd_render_setpso *)next;
      id<MTLRenderPipelineState> pso = (id<MTLRenderPipelineState>)body->pso;
      if (current_pso != pso) {
        [encoder setRenderPipelineState:pso];
        current_pso = pso;
      }
      break;
    }
    case WMTRenderCommandSetDSSO: {
      struct wmtcmd_render_setdsso *body = (struct wmtcmd_render_setdsso *)next;
      id<MTLDepthStencilState> dsso = (id<MTLDepthStencilState>)body->dsso;
      if (current_dsso != dsso) {
        [encoder setDepthStencilState:dsso];
        current_dsso = dsso;
      }
      if (!current_stencil_ref_valid || current_stencil_ref != body->stencil_ref) {
        [encoder setStencilReferenceValue:body->stencil_ref];
        current_stencil_ref = body->stencil_ref;
        current_stencil_ref_valid = true;
      }
      break;
    }
    case WMTRenderCommandSetBlendFactorAndStencilRef: {
      struct wmtcmd_render_setblendcolor *body = (struct wmtcmd_render_setblendcolor *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      if (!current_stencil_ref_valid || current_stencil_ref != body->stencil_ref) {
        [encoder setStencilReferenceValue:body->stencil_ref];
        current_stencil_ref = body->stencil_ref;
        current_stencil_ref_valid = true;
      }
      break;
    }
    case WMTRenderCommandSetVisibilityMode: {
      struct wmtcmd_render_setvisibilitymode *body = (struct wmtcmd_render_setvisibilitymode *)next;
      [encoder setVisibilityResultMode:(MTLVisibilityResultMode)body->mode offset:body->offset];
      break;
    }
    case WMTRenderCommandDraw: {
      struct wmtcmd_render_draw *body = (struct wmtcmd_render_draw *)next;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
                  vertexStart:body->vertex_start
                  vertexCount:body->vertex_count
                instanceCount:body->instance_count
                 baseInstance:body->base_instance];
      break;
    }
    case WMTRenderCommandDrawIndexed: {
      struct wmtcmd_render_draw_indexed *body = (struct wmtcmd_render_draw_indexed *)next;
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                          indexCount:body->index_count
                           indexType:(MTLIndexType)body->index_type
                         indexBuffer:(id<MTLBuffer>)body->index_buffer
                   indexBufferOffset:body->index_buffer_offset
                       instanceCount:body->instance_count
                          baseVertex:body->base_vertex
                        baseInstance:body->base_instance];
      break;
    }
    case WMTRenderCommandDrawIndirect: {
      struct wmtcmd_render_draw_indirect *body = (struct wmtcmd_render_draw_indirect *)next;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
                indirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
          indirectBufferOffset:body->indirect_args_offset];
      break;
    }
    case WMTRenderCommandDrawIndexedIndirect: {
      struct wmtcmd_render_draw_indexed_indirect *body = (struct wmtcmd_render_draw_indexed_indirect *)next;
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                           indexType:(MTLIndexType)body->index_type
                         indexBuffer:(id<MTLBuffer>)body->index_buffer
                   indexBufferOffset:body->index_buffer_offset
                      indirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                indirectBufferOffset:body->indirect_args_offset];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroups: {
      struct wmtcmd_render_draw_meshthreadgroups *body = (struct wmtcmd_render_draw_meshthreadgroups *)next;
      [encoder drawMeshThreadgroups:MTLSizeMake(
                                        body->threadgroup_per_grid.width, body->threadgroup_per_grid.height,
                                        body->threadgroup_per_grid.depth
                                    )
          threadsPerObjectThreadgroup:MTLSizeMake(
                                          body->object_threadgroup_size.width, body->object_threadgroup_size.height,
                                          body->object_threadgroup_size.depth
                                      )
            threadsPerMeshThreadgroup:MTLSizeMake(
                                          body->mesh_threadgroup_size.width, body->mesh_threadgroup_size.height,
                                          body->mesh_threadgroup_size.depth
                                      )];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroupsIndirect: {
      struct wmtcmd_render_draw_meshthreadgroups_indirect *body =
          (struct wmtcmd_render_draw_meshthreadgroups_indirect *)next;
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                                 indirectBufferOffset:body->indirect_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(
                                                          body->object_threadgroup_size.width,
                                                          body->object_threadgroup_size.height,
                                                          body->object_threadgroup_size.depth
                                                      )
                            threadsPerMeshThreadgroup:MTLSizeMake(
                                                          body->mesh_threadgroup_size.width,
                                                          body->mesh_threadgroup_size.height,
                                                          body->mesh_threadgroup_size.depth
                                                      )];
      break;
    }
    case WMTRenderCommandMemoryBarrier: {
      struct wmtcmd_render_memory_barrier *body = (struct wmtcmd_render_memory_barrier *)next;
      [encoder memoryBarrierWithScope:(MTLBarrierScope)body->scope
                          afterStages:(MTLRenderStages)body->stages_after
                         beforeStages:(MTLRenderStages)body->stages_before];
      break;
    }
    case WMTRenderCommandDXMTGeometryDraw: {
      struct wmtcmd_render_dxmt_geometry_draw *body = (struct wmtcmd_render_dxmt_geometry_draw *)next;
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:21];
      [encoder drawMeshThreadgroups:MTLSizeMake(body->warp_count, body->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(body->vertex_per_warp, 1, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      break;
    }
    case WMTRenderCommandDXMTGeometryDrawIndexed: {
      struct wmtcmd_render_dxmt_geometry_draw_indexed *body = (struct wmtcmd_render_dxmt_geometry_draw_indexed *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer offset:body->index_buffer_offset atIndex:20];
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:21];
      [encoder drawMeshThreadgroups:MTLSizeMake(body->warp_count, body->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(body->vertex_per_warp, 1, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      break;
    }
    case WMTRenderCommandDXMTGeometryDrawIndirect: {
      struct wmtcmd_render_dxmt_geometry_draw_indirect *body = (struct wmtcmd_render_dxmt_geometry_draw_indirect *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer offset:body->indirect_args_offset atIndex:21];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->dispatch_args_buffer
                                 indirectBufferOffset:body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->vertex_per_warp, 1, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments offset:0 atIndex:21];
      break;
    }
    case WMTRenderCommandDXMTGeometryDrawIndexedIndirect: {
      struct wmtcmd_render_dxmt_geometry_draw_indexed_indirect *body =
          (struct wmtcmd_render_dxmt_geometry_draw_indexed_indirect *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer offset:body->index_buffer_offset atIndex:20];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer offset:body->indirect_args_offset atIndex:21];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->dispatch_args_buffer
                                 indirectBufferOffset:body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->vertex_per_warp, 1, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments offset:0 atIndex:21];
      break;
    }
    case WMTRenderCommandDXMTTessellationMeshDraw: {
      struct wmtcmd_render_dxmt_tessellation_mesh_draw *body = (struct wmtcmd_render_dxmt_tessellation_mesh_draw *)next;
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:21];
      [encoder drawMeshThreadgroups:MTLSizeMake(body->patch_per_mesh_instance, body->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }
    case WMTRenderCommandDXMTTessellationMeshDrawIndexed: {
      struct wmtcmd_render_dxmt_tessellation_mesh_draw_indexed *body = (struct wmtcmd_render_dxmt_tessellation_mesh_draw_indexed *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer offset:body->index_buffer_offset atIndex:20];
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:21];
      [encoder drawMeshThreadgroups:MTLSizeMake(body->patch_per_mesh_instance, body->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }

    case WMTRenderCommandDXMTTessellationMeshDrawIndirect: {
      struct wmtcmd_render_dxmt_tessellation_mesh_draw_indirect *body = (struct wmtcmd_render_dxmt_tessellation_mesh_draw_indirect *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer offset:body->indirect_args_offset atIndex:21];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->dispatch_args_buffer
                                 indirectBufferOffset:body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments offset:0 atIndex:21];
      break;
    }
    case WMTRenderCommandDXMTTessellationMeshDrawIndexedIndirect: {
      struct wmtcmd_render_dxmt_tessellation_mesh_draw_indexed_indirect *body =
          (struct wmtcmd_render_dxmt_tessellation_mesh_draw_indexed_indirect *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer offset:body->index_buffer_offset atIndex:20];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer offset:body->indirect_args_offset atIndex:21];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->dispatch_args_buffer
                                 indirectBufferOffset:body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments offset:0 atIndex:21];
      break;
    }
    case WMTRenderCommandUpdateFence: {
      struct wmtcmd_render_fence_op *body = (struct wmtcmd_render_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence afterStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandWaitForFence: {
      struct wmtcmd_render_fence_op *body = (struct wmtcmd_render_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence beforeStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandSetViewport: {
      struct wmtcmd_render_setviewport *body = (struct wmtcmd_render_setviewport *)next;
      union {
        struct WMTViewport src;
        MTLViewport dst;
      } u = {.src = body->viewport};
      [encoder setViewport:u.dst];
      break;
    }
    case WMTRenderCommandSetScissorRect: {
      struct wmtcmd_render_setscissorrect *body = (struct wmtcmd_render_setscissorrect *)next;
      struct WMTScissorRect r = body->scissor_rect;
      if (g_dxmt_pass_rt_w && g_dxmt_pass_rt_h) {
        if (r.x > g_dxmt_pass_rt_w)
          r.x = g_dxmt_pass_rt_w;
        if (r.y > g_dxmt_pass_rt_h)
          r.y = g_dxmt_pass_rt_h;
        if (r.x + r.width > g_dxmt_pass_rt_w)
          r.width = g_dxmt_pass_rt_w - r.x;
        if (r.y + r.height > g_dxmt_pass_rt_h)
          r.height = g_dxmt_pass_rt_h - r.y;
      }
      union {
        struct WMTScissorRect src;
        MTLScissorRect dst;
      } u = {.src = r};
      [encoder setScissorRect:u.dst];
      break;
    }
    case WMTRenderCommandDispatchThreadsPerTile: {
      struct wmtcmd_render_dispatch_threads_per_tile *body = (struct wmtcmd_render_dispatch_threads_per_tile *)next;
      [encoder dispatchThreadsPerTile:MTLSizeMake(body->width, body->height, 1)];
      break;
    }
    case WMTRenderCommandSetFragmentSamplerState: {
      struct wmtcmd_render_setsamplerstate *body = (struct wmtcmd_render_setsamplerstate *)next;
      [encoder setFragmentSamplerState:(id<MTLSamplerState>)body->sampler atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetVertexTexture: {
      struct wmtcmd_render_settexture *body = (struct wmtcmd_render_settexture *)next;
      [encoder setVertexTexture:(id<MTLTexture>)body->texture atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetVertexSamplerState: {
      struct wmtcmd_render_setsamplerstate *body = (struct wmtcmd_render_setsamplerstate *)next;
      [encoder setVertexSamplerState:(id<MTLSamplerState>)body->sampler atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetBlendColor: {
      struct wmtcmd_render_setblendcolor_only *body = (struct wmtcmd_render_setblendcolor_only *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      break;
    }
    }
    next = next->next.ptr;
  }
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
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && params->data.ptr) {
    const uint64_t bytes_size =
        dxmt_apitrace_texture_region_bytes_size(&params->size, params->bytes_per_row, params->bytes_per_image);
    if (bytes_size) {
      pthread_mutex_lock(&dxmt_apitrace_lock);
      if (dxmt_apitrace_ensure_session_locked()) {
        apitrace_metal_replace_texture_region(
            dxmt_apitrace_session,
            params->texture,
            params->origin.x,
            params->origin.y,
            params->origin.z,
            params->size.width,
            params->size.height,
            params->size.depth,
            (uint32_t)params->level,
            (uint32_t)params->slice,
            params->bytes_per_row,
            params->bytes_per_image,
            params->data.ptr,
            bytes_size);
      }
      pthread_mutex_unlock(&dxmt_apitrace_lock);
    }
  }
#endif
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBuffer_didModifyRange(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  [(id<MTLBuffer>)params->handle didModifyRange:NSMakeRange(params->arg, params->ret)];
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && [(id<MTLBuffer>)params->handle storageMode] != MTLStorageModePrivate) {
    const uint64_t offset = params->arg;
    const uint64_t length = params->ret;
    const uint64_t buffer_length = [(id<MTLBuffer>)params->handle length];
    const void *contents = [(id<MTLBuffer>)params->handle contents];
    if (contents && length && offset <= buffer_length && length <= buffer_length - offset) {
      pthread_mutex_lock(&dxmt_apitrace_lock);
      if (dxmt_apitrace_ensure_session_locked()) {
        apitrace_metal_update_buffer_contents(
            dxmt_apitrace_session,
            params->handle,
            offset,
            length,
            (uint32_t)[(id<MTLBuffer>)params->handle storageMode],
            (const uint8_t *)contents + offset,
            length);
      }
      pthread_mutex_unlock(&dxmt_apitrace_lock);
    }
  }
#endif
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_presentDrawable(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_presentDrawableAfterMinimumDuration(void *obj) {
  struct unixcall_generic_obj_obj_double_noret *params = obj;
  [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg0
                                   afterMinimumDuration:params->arg1];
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
  [(MTLCaptureManager *)params->capture_manager startCaptureWithDescriptor:desc error:nil];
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

#include <signal.h>

void
temp_handler(int signum) {
  fprintf(stderr, "received signal %d in temp_handler(), and it may cause problem!\n", signum);
}

static const int SIGNALS[] = {
    SIGHUP,
    SIGINT,
    SIGTERM,
    SIGUSR2,
    SIGILL,
    SIGTRAP,
    SIGABRT,
    SIGFPE,
    SIGBUS,
    SIGSEGV,
    SIGQUIT
#ifdef SIGSYS
    ,
    SIGSYS
#endif
#ifdef SIGXCPU
    ,
    SIGXCPU
#endif
#ifdef SIGXFSZ
    ,
    SIGXFSZ
#endif
#ifdef SIGEMT
    ,
    SIGEMT
#endif
    ,
    SIGUSR1
#ifdef SIGINFO
    ,
    SIGINFO
#endif
};

static NTSTATUS
_MTLDevice_newTemporalScaler(void *obj) {
  struct unixcall_mtldevice_newfxtemporalscaler *params = obj;
  MTLFXTemporalScalerDescriptor *desc = [[MTLFXTemporalScalerDescriptor alloc] init];
  const struct WMTFXTemporalScalerInfo *info = params->info.ptr;
  desc.colorTextureFormat = to_metal_pixel_format(info->color_format);
  desc.outputTextureFormat = to_metal_pixel_format(info->output_format);
  desc.depthTextureFormat = to_metal_pixel_format(info->depth_format);
  desc.motionTextureFormat = to_metal_pixel_format(info->motion_format);
  desc.inputWidth = info->input_width;
  desc.inputHeight = info->input_height;
  desc.outputWidth = info->output_width;
  desc.outputHeight = info->output_height;
  desc.inputContentMaxScale = info->input_content_max_scale;
  desc.inputContentMinScale = info->input_content_min_scale;
  desc.inputContentPropertiesEnabled = info->input_content_properties_enabled;
  #if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    desc.requiresSynchronousInitialization = info->requires_synchronous_initialization;
  }
  #endif
  desc.autoExposureEnabled = info->auto_exposure;

  struct sigaction old_action[sizeof(SIGNALS) / sizeof(int)], new_action;
  if (@available(macOS 16, *)) {} else {
    new_action.sa_handler = temp_handler;
    sigemptyset(&new_action.sa_mask);
    new_action.sa_flags = 0;
    for (unsigned int i = 0; i < sizeof(SIGNALS) / sizeof(int); i++)
      sigaction(SIGNALS[i], &new_action, &old_action[i]);
  }

  params->ret = (obj_handle_t)[desc newTemporalScalerWithDevice:(id<MTLDevice>)params->device];

  if (@available(macOS 16, *)) {} else {
    for (unsigned int i = 0; i < sizeof(SIGNALS) / sizeof(int); i++)
      sigaction(SIGNALS[i], &old_action[i], NULL);
  }

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newSpatialScaler(void *obj) {
  struct unixcall_mtldevice_newfxspatialscaler *params = obj;
  MTLFXSpatialScalerDescriptor *desc = [[MTLFXSpatialScalerDescriptor alloc] init];
  const struct WMTFXSpatialScalerInfo *info = params->info.ptr;
  desc.colorTextureFormat = to_metal_pixel_format(info->color_format);
  desc.outputTextureFormat = to_metal_pixel_format(info->output_format);
  desc.inputWidth = info->input_width;
  desc.inputHeight = info->input_height;
  desc.outputWidth = info->output_width;
  desc.outputHeight = info->output_height;
  params->ret = (obj_handle_t)[desc newSpatialScalerWithDevice:(id<MTLDevice>)params->device];
  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_encodeTemporalScale(void *obj) {
  struct unixcall_mtlcommandbuffer_temporal_scale *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->cmdbuf;
  id<MTLFXTemporalScaler> scaler = (id<MTLFXTemporalScaler>)params->scaler;
  scaler.colorTexture = (id<MTLTexture>)params->color;
  scaler.outputTexture = (id<MTLTexture>)params->output;
  scaler.depthTexture = (id<MTLTexture>)params->depth;
  scaler.motionTexture = (id<MTLTexture>)params->motion;
  scaler.exposureTexture = (id<MTLTexture>)params->exposure;
  scaler.fence = (id<MTLFence>)params->fence;
  const struct WMTFXTemporalScalerProps *props = params->props.ptr;
  scaler.inputContentWidth = props->input_content_width;
  scaler.inputContentHeight = props->input_content_height;
  scaler.reset = props->reset;
  scaler.depthReversed = props->depth_reversed;
  scaler.motionVectorScaleX = props->motion_vector_scale_x;
  scaler.motionVectorScaleY = props->motion_vector_scale_y;
  scaler.jitterOffsetX = props->jitter_offset_x;
  scaler.jitterOffsetY = props->jitter_offset_y;
  scaler.preExposure = props->pre_exposure;
  [scaler encodeToCommandBuffer:cmdbuf];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_encodeSpatialScale(void *obj) {
  struct unixcall_mtlcommandbuffer_spatial_scale *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->cmdbuf;
  id<MTLFXSpatialScaler> scaler = (id<MTLFXSpatialScaler>)params->scaler;
  scaler.colorTexture = (id<MTLTexture>)params->color;
  scaler.outputTexture = (id<MTLTexture>)params->output;
  scaler.fence = (id<MTLFence>)params->fence;
  [scaler encodeToCommandBuffer:cmdbuf];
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

  Class cls = NSClassFromString(@"MTLFXSpatialScalerDescriptor");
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
      pthread_rwlock_rdlock(&g_pso_lock);
      @try {
        scaler = [desc newSpatialScalerWithDevice:device compiler:compiler];
      } @finally {
        pthread_rwlock_unlock(&g_pso_lock);
      }
    }
    if (!scaler)
      return WMTFXCreationFailed;
    if (![scaler respondsToSelector:@selector(encodeToCommandBuffer:)])
      return WMTFXUnsupported;
    if (scaler.colorProcessingMode != MTLFXSpatialScalerColorProcessingModePerceptual ||
        scaler.colorTextureFormat != MTLPixelFormatBGRA8Unorm || scaler.outputTextureFormat != MTLPixelFormatBGRA8Unorm ||
        scaler.inputWidth != info->input_width || scaler.inputHeight != info->input_height ||
        scaler.outputWidth != info->output_width || scaler.outputHeight != info->output_height)
      return WMTFXInvalid;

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
_DeveloperHUDProperties_instance(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret =
      (obj_handle_t)((id(*)(id, SEL))objc_msgSend)(objc_lookUpClass("_CADeveloperHUDProperties"), @selector(instance));
  return STATUS_SUCCESS;
}

static NTSTATUS
_DeveloperHUDProperties_addLabel(void *obj) {
  struct unixcall_generic_obj_obj_obj_uint64_ret *params = obj;
  params->ret = ((bool (*)(id, SEL, id, id)
  )objc_msgSend)((id)params->handle, @selector(addLabel:after:), (id)params->arg0, (id)params->arg1);
  return STATUS_SUCCESS;
}

static NTSTATUS
_DeveloperHUDProperties_updateLabel(void *obj) {
  struct unixcall_generic_obj_obj_obj_noret *params = obj;
  ((void (*)(id, SEL, id, id)
  )objc_msgSend)((id)params->handle, @selector(updateLabel:value:), (id)params->arg0, (id)params->arg1);
  return STATUS_SUCCESS;
}

static NTSTATUS
_DeveloperHUDProperties_remove(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  ((void (*)(id, SEL, id))objc_msgSend)((id)params->handle, @selector(remove:), (id)params->arg);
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
    pthread_rwlock_rdlock(&g_pso_lock);
    @try {
      out->pipeline = (obj_handle_t)[(id<MTL4Compiler>)params->compiler newRenderPipelineStateWithDescriptor:desc
          compilerTaskOptions:nil error:&err];
    } @finally {
      pthread_rwlock_unlock(&g_pso_lock);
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

static NTSTATUS
_MetalDrawable_texture(void *obj) {
  struct unixcall_drawable_texture *params = obj;
  id<MTLTexture> texture = [(id<CAMetalDrawable>)params->handle texture];
  params->ret = (obj_handle_t)texture;
  params->framebuffer_only = texture.framebufferOnly;
  params->format = texture.pixelFormat;
  if (getenv("D9MT_WSILOG"))
    fprintf(stderr, "D9MT-WSI[unix] drawable_texture drawable=%p -> tex=%p\n",
            (void *)params->handle, (void *)texture);
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && texture) {
    struct WMTTextureInfo info;
    extract_texture_descriptor(texture, &info);
    info.gpu_resource_id = [texture gpuResourceID]._impl;
    info.mach_port = 0;
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *resource_payload = dxmt_apitrace_json_string(@{
        @"kind" : @"dxmt_texture_gpu_resource_id",
        @"texture_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)params->ret],
        @"gpu_resource_id" : [NSNumber numberWithUnsignedLongLong:(unsigned long long)info.gpu_resource_id],
      });
      apitrace_metal_object_metadata(dxmt_apitrace_session, params->ret, resource_payload.UTF8String);
      NSString *descriptor_json = dxmt_apitrace_texture_descriptor_json(&info);
      apitrace_metal_register_drawable_texture(
          dxmt_apitrace_session,
          params->ret,
          params->handle,
          descriptor_json.UTF8String);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  return STATUS_SUCCESS;
}

static int d9mt_wsilog_enabled(void) {
  static int cached = -1;
  if (cached < 0) {
    const char *v = getenv("D9MT_WSILOG");
    cached = (v && v[0] == '1') ? 1 : 0;
  }
  return cached;
}
#define D9MT_WSILOG(fmt, ...) do { \
    if (d9mt_wsilog_enabled()) \
      fprintf(stderr, "D9MT-WSI[unix] " fmt "\n", ##__VA_ARGS__); \
  } while (0)

static uint64_t d9mt_vis_flags_now(void);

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
              (unsigned long long)d9mt_vis_flags_now());
  static _Atomic unsigned n_next;
  unsigned k = n_next++;
  if (k < 16 || (k % 100) == 0)
    D9MT_WSILOG("nextDrawable #%u layer=%p -> %p", k,
                (void *)params->handle, (void *)params->ret);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsFXSpatialScaler(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [MTLFXSpatialScalerDescriptor supportsDevice:(id<MTLDevice>)params->handle];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsFXTemporalScaler(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [MTLFXTemporalScalerDescriptor supportsDevice:(id<MTLDevice>)params->handle];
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
static _Atomic(void *) g_vis_view;
static _Atomic uint64_t g_vis_flags;
static _Atomic int g_vis_observing;

static uint64_t
d9mt_vis_flags_now(void) {
  return atomic_load(&g_vis_flags);
}

static void
dxmt_vis_refresh(NSView *view, NSString *why) {
  static struct d9mt_log_limit vis_log;
  uint64_t flags = 0;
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
  uint64_t old = atomic_exchange(&g_vis_flags, flags);
  if (old != flags)
    D9MT_DIAG(&vis_log, "visibility 0x%llx -> 0x%llx on %s (window %p visible=%d key=%d main=%d "
              "occlusionState=0x%lx level=%ld screen=%d)",
              (unsigned long long)old, (unsigned long long)flags,
              why ? why.UTF8String : "initial", (void *)win, win ? (int)win.isVisible : -1,
              win ? (int)win.isKeyWindow : -1, win ? (int)win.isMainWindow : -1,
              win ? (unsigned long)win.occlusionState : 0ul, win ? (long)win.level : 0l,
              win.screen != nil);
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

  if (atomic_exchange(&g_vis_view, (void *)view) != (void *)view)
    atomic_store(&g_vis_observing, 0);

  if (atomic_exchange(&g_vis_observing, 1) == 0) {
    atomic_store(&g_vis_flags,
      WMT_VISIBILITY_VISIBLE | WMT_VISIBILITY_ON_ACTIVE_SPACE);

    dispatch_async(dispatch_get_main_queue(), ^{
      NSWindow *win = view.window;
      void (^update)(NSNotification *) = ^(NSNotification *n) {
        dxmt_vis_refresh(view, n.name);
      };
      NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
      if (win) {
        [nc addObserverForName:NSWindowDidChangeOcclusionStateNotification
                        object:win queue:[NSOperationQueue mainQueue] usingBlock:update];
        [nc addObserverForName:NSWindowDidMiniaturizeNotification
                        object:win queue:[NSOperationQueue mainQueue] usingBlock:update];
        [nc addObserverForName:NSWindowDidDeminiaturizeNotification
                        object:win queue:[NSOperationQueue mainQueue] usingBlock:update];
      }
      [[[NSWorkspace sharedWorkspace] notificationCenter]
        addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
                    object:nil queue:[NSOperationQueue mainQueue] usingBlock:update];

      dxmt_vis_refresh(view, nil);
    });
  }

  params->ret = atomic_load(&g_vis_flags);
  return STATUS_SUCCESS;
}

static NTSTATUS
_ReleaseMetalView(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;

  void (*pfn_macdrv_view_release_metal_view)(macdrv_metal_view v) = NULL;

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
thunk_SM50Initialize(void *args) {
  struct sm50_initialize_params *params = args;

  params->ret =
      SM50Initialize(params->bytecode, params->bytecode_size, params->shader, params->reflection, params->error);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50Destroy(void *args) {
  struct sm50_destroy_params *params = args;

  SM50Destroy(params->shader);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_DXSOInitialize(void *args) {
  struct dxso_initialize_params *params = args;

  params->ret = DXSOInitialize(params->bytecode, params->bytecode_size, params->shader);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_DXSODestroy(void *args) {
  struct dxso_destroy_params *params = args;

  DXSODestroy(params->shader);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_DXSOCompile(void *args) {
  struct dxso_compile_params *params = args;

  params->ret = DXSOCompile(params->shader, params->args, params->func_name, params->bitcode);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_DXSOGetCompiledBitcode(void *args) {
  struct dxso_get_compiled_bitcode_params *params = args;

  DXSOGetCompiledBitcode(params->bitcode, params->data_out);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_DXSODestroyBitcode(void *args) {
  struct dxso_destroy_bitcode_params *params = args;

  DXSODestroyBitcode(params->bitcode);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50Compile(void *args) {
  struct sm50_compile_params *params = args;

  params->ret = SM50Compile(params->shader, params->args, params->func_name, params->bitcode, params->error);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50GetCompiledBitcode(void *args) {
  struct sm50_get_compiled_bitcode_params *params = args;

  SM50GetCompiledBitcode(params->bitcode, params->data_out);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50DestroyBitcode(void *args) {
  struct sm50_destroy_bitcode_params *params = args;

  SM50DestroyBitcode(params->bitcode);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50GetErrorMessage(void *args) {
  struct sm50_get_error_message_params *params = args;

  params->ret_size = SM50GetErrorMessage(params->error, params->buffer, params->buffer_size);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50FreeError(void *args) {
  struct sm50_free_error_params *params = args;

  SM50FreeError(params->error);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileTessellationPipelineHull(void *args) {
  struct sm50_compile_tessellation_pipeline_hull_params *params = args;

  params->ret = SM50CompileTessellationPipelineHull(
      params->vertex, params->hull, params->hull_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileTessellationPipelineDomain(void *args) {
  struct sm50_compile_tessellation_pipeline_domain_params *params = args;

  params->ret = SM50CompileTessellationPipelineDomain(
      params->hull, params->domain, params->domain_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileGeometryPipelineVertex(void *args) {
  struct sm50_compile_geometry_pipeline_vertex_params *params = args;

  params->ret = SM50CompileGeometryPipelineVertex(
      params->vertex, params->geometry, params->vertex_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileGeometryPipelineGeometry(void *args) {
  struct sm50_compile_geometry_pipeline_geometry_params *params = args;

  params->ret = SM50CompileGeometryPipelineGeometry(
      params->vertex, params->geometry, params->geometry_args, params->func_name, params->bitcode, params->error
  );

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
thunk_SM50GetArgumentsInfo(void *args) {
  struct sm50_get_arguments_info_params *params = args;
  SM50GetArgumentsInfo(params->shader, params->constant_buffers, params->arguments);
  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_AirconvUnsupportedInitialize(void *args) {
  struct sm50_initialize_params *params = args;
  if (params->shader)
    *params->shader = 0;
  if (params->error)
    *params->error = 0;
  params->ret = -1;

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_AirconvUnsupportedDestroy(void *args) {
  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_AirconvUnsupportedCompile(void *args) {
  struct sm50_compile_params *params = args;
  if (params->bitcode)
    *params->bitcode = 0;
  if (params->error)
    *params->error = 0;
  params->ret = -1;

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_AirconvUnsupportedGetArgumentsInfo(void *args) {
  return STATUS_SUCCESS;
}

static inline void *
UInt32ToPtr(uint32_t v) {
  return (void *)(uint64_t)v;
}

#ifndef DXMT_NATIVE

static NTSTATUS
thunk32_SM50Initialize(void *args) {
  struct sm50_initialize_params32 *params = args;

  params->ret = SM50Initialize(
      UInt32ToPtr(params->bytecode), params->bytecode_size, UInt32ToPtr(params->shader),
      UInt32ToPtr(params->reflection), UInt32ToPtr(params->error)
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_DXSOInitialize(void *args) {
  struct dxso_initialize_params32 *params = args;

  params->ret = DXSOInitialize(
      UInt32ToPtr(params->bytecode), params->bytecode_size, UInt32ToPtr(params->shader)
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_DXSOGetCompiledBitcode(void *args) {
  struct dxso_get_compiled_bitcode_params32 *params = args;

  DXSOGetCompiledBitcode(params->bitcode, UInt32ToPtr(params->data_out));

  return STATUS_SUCCESS;
}

struct SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t num_output_slots;
  uint32_t num_elements;
  uint32_t strides[4];
  uint32_t elements;
};

struct SM50_SHADER_COMMON_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_SHADER_METAL_VERSION metal_version;
  enum SM50_SHADER_FLAG flag;
};

struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
};

struct SM50_SHADER_IA_INPUT_LAYOUT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_INDEX_BUFFER_FORMAT index_buffer_format;
  uint32_t slot_mask;
  uint32_t num_elements;
  uint32_t elements;
};

struct SM50_SHADER_PSO_PIXEL_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t sample_mask;
  bool dual_source_blending;
  bool disable_depth_output;
  uint32_t unorm_output_reg_mask;
  uint64_t demote_msaa_srv_mask_lo;
  uint64_t demote_msaa_srv_mask_hi;
};

_Static_assert(sizeof(struct SM50_SHADER_PSO_PIXEL_SHADER_DATA32) == 40, "SM50 pixel PSO args32 size mismatch");
_Static_assert(offsetof(struct SM50_SHADER_PSO_PIXEL_SHADER_DATA32, demote_msaa_srv_mask_lo) == 24,
               "SM50 pixel PSO args32 demote mask lo offset mismatch");
_Static_assert(offsetof(struct SM50_SHADER_PSO_PIXEL_SHADER_DATA32, demote_msaa_srv_mask_hi) == 32,
               "SM50 pixel PSO args32 demote mask hi offset mismatch");

struct SM50_SHADER_GS_PASS_THROUGH_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  union {
    struct MTL_GEOMETRY_SHADER_PASS_THROUGH Data;
    uint32_t DataEncoded;
  };
  bool RasterizationDisabled;
};

struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  bool strip_topology;
};

struct SM50_SHADER_PSO_TESSELLATOR_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t max_potential_tess_factor;
};

void
sm50_compilation_argument32_convert(
    struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *first_arg, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32
) {
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *last_arg = first_arg;

  first_arg->type = SM50_SHADER_ARGUMENT_TYPE_MAX;
  first_arg->next = NULL;

  while (args32) {
    switch (args32->type) {
    case SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT: {
      struct SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT_DATA32 *src = (void *)args32;
      struct SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT_DATA *data =
          malloc(sizeof(struct SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->num_output_slots = src->num_output_slots;
      data->num_elements = src->num_elements;
      data->strides[0] = src->strides[0];
      data->strides[1] = src->strides[1];
      data->strides[2] = src->strides[2];
      data->strides[3] = src->strides[3];
      data->elements = UInt32ToPtr(src->elements);
      break;
    }
    case SM50_SHADER_COMMON: {
      struct SM50_SHADER_COMMON_DATA32 *src = (void *)args32;
      struct SM50_SHADER_COMMON_DATA *data = malloc(sizeof(struct SM50_SHADER_COMMON_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->metal_version = src->metal_version;
      data->flags = src->flag;
      break;
    }
    case SM50_SHADER_PSO_PIXEL_SHADER: {
      struct SM50_SHADER_PSO_PIXEL_SHADER_DATA32 *src = (void *)args32;
      struct SM50_SHADER_PSO_PIXEL_SHADER_DATA *data = malloc(sizeof(struct SM50_SHADER_PSO_PIXEL_SHADER_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->unorm_output_reg_mask = src->unorm_output_reg_mask;
      data->disable_depth_output = src->disable_depth_output;
      data->sample_mask = src->sample_mask;
      data->dual_source_blending = src->dual_source_blending;
      data->demote_msaa_srv_mask_lo = src->demote_msaa_srv_mask_lo;
      data->demote_msaa_srv_mask_hi = src->demote_msaa_srv_mask_hi;
      break;
    }
    case SM50_SHADER_IA_INPUT_LAYOUT: {
      struct SM50_SHADER_IA_INPUT_LAYOUT_DATA32 *src = (void *)args32;
      struct SM50_SHADER_IA_INPUT_LAYOUT_DATA *data = malloc(sizeof(struct SM50_SHADER_IA_INPUT_LAYOUT_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->slot_mask = src->slot_mask;
      data->index_buffer_format = src->index_buffer_format;
      data->num_elements = src->num_elements;
      data->elements = UInt32ToPtr(src->elements);
      break;
    }
    case SM50_SHADER_GS_PASS_THROUGH: {
      struct SM50_SHADER_GS_PASS_THROUGH_DATA32 *src = (void *)args32;
      struct SM50_SHADER_GS_PASS_THROUGH_DATA *data = malloc(sizeof(struct SM50_SHADER_GS_PASS_THROUGH_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->Data = src->Data;
      data->RasterizationDisabled = src->RasterizationDisabled;
      break;
    }
    case SM50_SHADER_PSO_GEOMETRY_SHADER: {
      struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA32 *src = (void *)args32;
      struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *data = malloc(sizeof(struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->strip_topology = src->strip_topology;
      break;
    }
    case SM50_SHADER_PSO_TESSELLATOR: {
      struct SM50_SHADER_PSO_TESSELLATOR_DATA32 *src = (void *)args32;
      struct SM50_SHADER_PSO_TESSELLATOR_DATA *data = malloc(sizeof(struct SM50_SHADER_PSO_TESSELLATOR_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->max_potential_tess_factor = src->max_potential_tess_factor;
      break;
    }
    case SM50_SHADER_ARGUMENT_TYPE_MAX:
      break;
    }
    args32 = UInt32ToPtr(args32->next);
  }
}

void
sm50_compilation_argument32_free(struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *first_arg) {
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *arg = first_arg->next;

  while (arg) {
    struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *next = arg->next;
    free(arg);
    arg = next;
  }
}

struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
};

struct DXSO_SHADER_IA_INPUT_LAYOUT_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum DXSO_INDEX_BUFFER_FORMAT index_buffer_format;
  uint32_t slot_mask;
  uint32_t num_elements;
  uint32_t elements;
};

struct DXSO_SHADER_PSO_PIXEL_SHADER_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t alpha_test_func;
  uint32_t alpha_test_ref;
  uint32_t dual_source_blending;
};

struct DXSO_SHADER_PS_SAMPLER_LAYOUT_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint8_t kinds[16];
};

struct DXSO_SHADER_PS_POINT_SPRITE_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
};

struct DXSO_SHADER_PS_FOG_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t mode;
};

struct DXSO_SHADER_VS_POINT_SIZE_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  float value;
};

struct DXSO_SHADER_PS_BUMP_ENV_DATA32 {
  uint32_t next;
  enum DXSO_SHADER_COMPILATION_ARGUMENT_TYPE type;
  float mat[8][4];
  float lscale[8];
  float loffset[8];
};


void
dxso_compilation_argument32_convert(
    struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA *first_arg, struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA32 *args32
) {
  struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA *last_arg = first_arg;

  first_arg->type = DXSO_SHADER_ARGUMENT_TYPE_MAX;
  first_arg->next = NULL;

  while (args32) {
    switch (args32->type) {
    case DXSO_SHADER_IA_INPUT_LAYOUT: {
      struct DXSO_SHADER_IA_INPUT_LAYOUT_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_IA_INPUT_LAYOUT_DATA *data = malloc(sizeof(struct DXSO_SHADER_IA_INPUT_LAYOUT_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->index_buffer_format = src->index_buffer_format;
      data->slot_mask = src->slot_mask;
      data->num_elements = src->num_elements;
      data->elements = UInt32ToPtr(src->elements);
      break;
    }
    case DXSO_SHADER_PSO_PIXEL_SHADER: {
      struct DXSO_SHADER_PSO_PIXEL_SHADER_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_PSO_PIXEL_SHADER_DATA *data = malloc(sizeof(struct DXSO_SHADER_PSO_PIXEL_SHADER_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      data->alpha_test_func = src->alpha_test_func;
      data->alpha_test_ref = src->alpha_test_ref;
      data->dual_source_blending = src->dual_source_blending;
      break;
    }
    case DXSO_SHADER_PS_SAMPLER_LAYOUT: {
      struct DXSO_SHADER_PS_SAMPLER_LAYOUT_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_PS_SAMPLER_LAYOUT_DATA *data = malloc(sizeof(struct DXSO_SHADER_PS_SAMPLER_LAYOUT_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = src->type;
      memcpy(data->kinds, src->kinds, sizeof(data->kinds));
      break;
    }
    case DXSO_SHADER_PS_POINT_SPRITE: {
      struct DXSO_SHADER_PS_POINT_SPRITE_DATA *data = malloc(sizeof(struct DXSO_SHADER_PS_POINT_SPRITE_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = DXSO_SHADER_PS_POINT_SPRITE;
      break;
    }
    case DXSO_SHADER_VS_POINT_SIZE: {
      struct DXSO_SHADER_VS_POINT_SIZE_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_VS_POINT_SIZE_DATA *data = malloc(sizeof(struct DXSO_SHADER_VS_POINT_SIZE_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = DXSO_SHADER_VS_POINT_SIZE;
      data->value = src->value;
      break;
    }
    case DXSO_SHADER_PS_BUMP_ENV: {
      struct DXSO_SHADER_PS_BUMP_ENV_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_PS_BUMP_ENV_DATA *data = malloc(sizeof(struct DXSO_SHADER_PS_BUMP_ENV_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = DXSO_SHADER_PS_BUMP_ENV;
      memcpy(data->mat, src->mat, sizeof(data->mat));
      memcpy(data->lscale, src->lscale, sizeof(data->lscale));
      memcpy(data->loffset, src->loffset, sizeof(data->loffset));
      break;
    }
    case DXSO_SHADER_PS_FOG: {
      struct DXSO_SHADER_PS_FOG_DATA32 *src = (void *)args32;
      struct DXSO_SHADER_PS_FOG_DATA *data = malloc(sizeof(struct DXSO_SHADER_PS_FOG_DATA));
      last_arg->next = data;
      last_arg = (void *)data;
      last_arg->next = NULL;
      data->type = DXSO_SHADER_PS_FOG;
      data->mode = src->mode;
      break;
    }
    case DXSO_SHADER_ARGUMENT_TYPE_MAX:
      break;
    }
    args32 = UInt32ToPtr(args32->next);
  }
}

void
dxso_compilation_argument32_free(struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA *first_arg) {
  struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA *arg = first_arg->next;

  while (arg) {
    struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA *next = arg->next;
    free(arg);
    arg = next;
  }
}

static NTSTATUS
thunk32_DXSOCompile(void *args) {
  struct dxso_compile_params32 *params = args;
  struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct DXSO_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->args);
  dxso_compilation_argument32_convert(&first_arg, args32);

  params->ret = DXSOCompile(
      params->shader, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode)
  );

  dxso_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50Compile(void *args) {
  struct sm50_compile_params32 *params = args;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->args);
  sm50_compilation_argument32_convert(&first_arg, args32);

  params->ret = SM50Compile(
      params->shader, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  sm50_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50GetCompiledBitcode(void *args) {
  struct sm50_get_compiled_bitcode_params32 *params = args;

  SM50GetCompiledBitcode(params->bitcode, UInt32ToPtr(params->data_out));

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50GetErrorMessage(void *args) {
  struct sm50_get_error_message_params32 *params = args;

  params->ret_size = SM50GetErrorMessage(params->error, UInt32ToPtr(params->buffer), params->buffer_size);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileTessellationPipelineHull(void *args) {
  struct sm50_compile_tessellation_pipeline_hull_params32 *params = args;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->hull_args);
  sm50_compilation_argument32_convert(&first_arg, args32);

  params->ret = SM50CompileTessellationPipelineHull(
      params->vertex, params->hull, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  sm50_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileTessellationPipelineDomain(void *args) {
  struct sm50_compile_tessellation_pipeline_domain_params32 *params = args;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->domain_args);
  sm50_compilation_argument32_convert(&first_arg, args32);

  params->ret = SM50CompileTessellationPipelineDomain(
      params->hull, params->domain, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  sm50_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileGeometryPipelineVertex(void *args) {
  struct sm50_compile_geometry_pipeline_vertex_params32 *params = args;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->vertex_args);
  sm50_compilation_argument32_convert(&first_arg, args32);

  params->ret = SM50CompileGeometryPipelineVertex(
      params->vertex, params->geometry, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  sm50_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileGeometryPipelineGeometry(void *args) {
  struct sm50_compile_geometry_pipeline_geometry_params32 *params = args;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA first_arg;
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(params->geometry_args);
  sm50_compilation_argument32_convert(&first_arg, args32);

  params->ret = SM50CompileGeometryPipelineGeometry(
      params->vertex, params->geometry, &first_arg, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  sm50_compilation_argument32_free(&first_arg);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50GetArgumentsInfo(void *args) {
  struct sm50_get_arguments_info_params32 *params = args;

  SM50GetArgumentsInfo(params->shader, UInt32ToPtr(params->constant_buffers), UInt32ToPtr(params->arguments));

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_AirconvUnsupportedInitialize(void *args) {
  struct sm50_initialize_params32 *params = args;
  params->ret = -1;

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_AirconvUnsupportedCompile(void *args) {
  struct sm50_compile_params32 *params = args;
  params->ret = -1;

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_AirconvUnsupportedGetArgumentsInfo(void *args) {
  return STATUS_SUCCESS;
}
#endif

static NTSTATUS
_MTLCommandBuffer_error(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[[(id<MTLCommandBuffer>)params->handle error] retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_logs(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[[(id<MTLCommandBuffer>)params->handle logs] retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLLogContainer_enumerate(void *obj) {
  struct unixcall_enumerate *params = obj;
  uint64_t count = 0;
  uint64_t read = 0;
  id *buffer = params->buffer.ptr;
  for (id _ in (id<MTLLogContainer>)params->enumerable) {
    if (count >= params->start) {
      if (count < params->start + params->buffer_size) {
        buffer[count - params->start] = _;
        read++;
      } else {
        break;
      }
    }
    count++;
  }
  params->ret_read = read;
  return STATUS_SUCCESS;
}

CFStringRef
GetColorSpaceName(enum WMTColorSpace colorspace) {
  switch (colorspace) {
  case WMTColorSpaceSRGB:
    return kCGColorSpaceSRGB;
  case WMTColorSpaceSRGBLinear:
  case WMTColorSpaceHDR_scRGB:
    return kCGColorSpaceExtendedLinearSRGB;
  case WMTColorSpaceBT2020:
    return kCGColorSpaceITUR_2020_sRGBGamma;
  case WMTColorSpaceHDR_PQ:
    return kCGColorSpaceITUR_2100_PQ;
  default:
    return nil;
  }
}

static NTSTATUS
_CGColorSpace_checkColorSpaceSupported(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = false;
  CFStringRef name = GetColorSpaceName((enum WMTColorSpace)params->handle);
  if (!name)
    return STATUS_SUCCESS;
  CGColorSpaceRef ref = CGColorSpaceCreateWithName(name);
  if (!ref)
    return STATUS_SUCCESS;
  CGColorSpaceRelease(ref);
  params->ret = true;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalLayer_setColorSpace(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  enum WMTColorSpace colorspace = params->arg;
  CFStringRef name = GetColorSpaceName(colorspace);
  params->ret = false;
  if (!name)
    return STATUS_SUCCESS;
  CGColorSpaceRef ref = CGColorSpaceCreateWithName(name);
  if (!ref)
    return STATUS_SUCCESS;
  execute_on_main(^{
    layer.colorspace = ref;
    layer.wantsExtendedDynamicRangeContent = WMT_COLORSPACE_IS_HDR(colorspace);
    CGColorSpaceRelease(ref);
  });
  params->ret = true;
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTGetPrimaryDisplayId(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret = CGMainDisplayID();
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTGetSecondaryDisplayId(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret = kCGNullDirectDisplay;

  uint32_t count = 0;
  CGGetOnlineDisplayList(0, NULL, &count);

  if (count == 0)
    return STATUS_SUCCESS;

  CGDirectDisplayID main_display = CGMainDisplayID();
  CGDirectDisplayID displays[count];
  CGGetOnlineDisplayList(count, displays, &count);

  for (uint32_t i = 0; i < count; i++) {
    CGDirectDisplayID id = displays[i];
    if (id == main_display)
      continue;
    if (CGDisplayMirrorsDisplay(id) != kCGNullDirectDisplay)
      continue;
    params->ret = id;
    break;
  }

  return STATUS_SUCCESS;
}

typedef struct icc_XYZ_t {
  uint32_t sig;
  uint32_t reserved;
  int32_t x;
  int32_t y;
  int32_t z;
} icc_XYZ_t;

bool
GetChromaticity_xy(ColorSyncProfileRef profile, CFStringRef tag, float *out_x, float *out_y) {
  CFDataRef tag_data = ColorSyncProfileCopyTag(profile, tag);
  if (!tag_data)
    return false;
  if (CFDataGetLength(tag_data) != sizeof(icc_XYZ_t))
    return false;
  icc_XYZ_t *data = (icc_XYZ_t *)CFDataGetBytePtr(tag_data);
  if (data->sig != 0x205a5958)
    return false;
  double X = (int32_t)__builtin_bswap32(data->x) / 65536.0;
  double Y = (int32_t)__builtin_bswap32(data->y) / 65536.0;
  double Z = (int32_t)__builtin_bswap32(data->z) / 65536.0;
  *out_x = X / (X + Y + Z);
  *out_y = Y / (X + Y + Z);
  return true;
}

bool
GetDisplayColorGamut(ColorSyncProfileRef profile, struct WMTDisplayDescription *desc_out) {
  return GetChromaticity_xy(
             profile, kColorSyncSigMediaWhitePointTag, &desc_out->white_points[0], &desc_out->white_points[1]
         ) &&
         GetChromaticity_xy(
             profile, kColorSyncSigRedColorantTag, &desc_out->red_primaries[0], &desc_out->red_primaries[1]
         ) &&
         GetChromaticity_xy(
             profile, kColorSyncSigGreenColorantTag, &desc_out->green_primaries[0], &desc_out->green_primaries[1]
         ) &&
         GetChromaticity_xy(
             profile, kColorSyncSigBlueColorantTag, &desc_out->blue_primaries[0], &desc_out->blue_primaries[1]
         );
}

NSScreen *
GetNSScreenForDisplayID(CGDirectDisplayID display_id) {
  for (NSScreen *screen in [NSScreen screens]) {
    CGDirectDisplayID id = [[[screen deviceDescription] objectForKey:@"NSScreenNumber"] unsignedIntValue];
    if (id == display_id) {
      return screen;
    }
  }
  return nil;
}

static NTSTATUS
_WMTGetDisplayDescription(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  CGDirectDisplayID display_id = params->handle;
  struct WMTDisplayDescription *desc_out = params->arg.ptr;
  ColorSyncProfileRef profile = ColorSyncProfileCreateWithDisplayID(display_id);
  if (!profile || !GetDisplayColorGamut(profile, desc_out))
    GetDisplayColorGamut(ColorSyncProfileCreateWithName(kColorSyncGenericRGBProfile), desc_out);
  NSScreen *screen = GetNSScreenForDisplayID(display_id);
  if (screen) {
    desc_out->maximum_edr_color_component_value = [screen maximumExtendedDynamicRangeColorComponentValue];
    desc_out->maximum_reference_edr_color_component_value =
        [screen maximumReferenceExtendedDynamicRangeColorComponentValue];
    desc_out->maximum_potential_edr_color_component_value =
        [screen maximumPotentialExtendedDynamicRangeColorComponentValue];
  } else {
    desc_out->maximum_edr_color_component_value = 1.0;
    desc_out->maximum_reference_edr_color_component_value = 0.0;
    desc_out->maximum_potential_edr_color_component_value = 1.0;
  }
  return STATUS_SUCCESS;
}

struct DisplaySetting {
  uint64_t version;
  enum WMTColorSpace colorspace;
  struct WMTHDRMetadata hdr_metadata;
};

struct DisplaySetting g_display_settings[2] = {{0, 0, {}}, {0, 0, {}}};

static NTSTATUS
_MetalLayer_getEDRValue(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  struct WMTEDRValue *value = params->arg.ptr;
  value->maximum_edr_color_component_value = 1.0;
  value->maximum_potential_edr_color_component_value = 1.0;

  if (!layer)
    return STATUS_SUCCESS;

  execute_on_main(^{
    if (![layer isKindOfClass:CAMetalLayer.class] ||
        ![layer.delegate isKindOfClass:NSView.class])
      return;

    NSView *view = (NSView *)layer.delegate;
    if (!view.window || !view.window.screen)
      return;

    NSScreen *screen = view.window.screen;
    value->maximum_edr_color_component_value =
        layer.wantsExtendedDynamicRangeContent ? screen.maximumExtendedDynamicRangeColorComponentValue : 1.0;
    value->maximum_potential_edr_color_component_value =
        screen.maximumPotentialExtendedDynamicRangeColorComponentValue;
  });

  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLLibrary_newFunctionWithConstants(void *obj) {
  struct unixcall_mtllibrary_newfunction_with_constants *params = obj;
  id<MTLLibrary> library = (id<MTLLibrary>)params->library;
  NSString *name = [[NSString alloc] initWithCString:(char *)params->name.ptr encoding:NSUTF8StringEncoding];
  NSError *err = NULL;
  MTLFunctionConstantValues *values = [[MTLFunctionConstantValues alloc] init];
  for (uint64_t i = 0; i < params->num_constants; i++) {
    const struct WMTFunctionConstant *constant = &params->constants[i];
    if (constant->type == WMTDataTypeBool) {
      bool value = (params->bool_values & (UINT64_C(1) << i)) != 0;
      [values setConstantValue:&value type:(MTLDataType)constant->type atIndex:constant->index];
    } else {
      [values setConstantValue:constant->data.ptr type:(MTLDataType)constant->type atIndex:constant->index];
    }
  }

  params->ret = (obj_handle_t)[library newFunctionWithName:name constantValues:values error:&err];
  params->ret_error = (obj_handle_t)[err retain];
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && params->ret && !err) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    dxmt_apitrace_track_function_with_constants_locked(
        params->ret, params->library, name, params->constants, params->num_constants, params->bool_values);
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  [name release];
  [values release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTQueryDisplaySetting(void *obj) {
  struct unixcall_query_display_setting *params = obj;
  CGDirectDisplayID display_id = params->display_id;
  struct WMTHDRMetadata *value = params->hdr_metadata.ptr;
  params->ret = false;
  struct DisplaySetting *setting = &g_display_settings[display_id == CGMainDisplayID()];
  if (setting->version) {
    *value = setting->hdr_metadata;
    params->colorspace = setting->colorspace;
    params->ret = true;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTUpdateDisplaySetting(void *obj) {
  struct unixcall_update_display_setting *params = obj;
  CGDirectDisplayID display_id = params->display_id;
  const struct WMTHDRMetadata *value = params->hdr_metadata.ptr;
  struct DisplaySetting *setting = &g_display_settings[display_id == CGMainDisplayID()];
  if (value) {
    setting->hdr_metadata = *value;
    setting->colorspace = params->colorspace;
    setting->version++;
  } else {
    setting->version = 0;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTQueryDisplaySettingForLayer(void *obj) {
  struct unixcall_query_display_setting_for_layer *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->layer;
  struct WMTHDRMetadata *hdr_metadata_out = params->hdr_metadata.ptr;

  params->version = 0;
  params->edr_value.maximum_edr_color_component_value = 1.0;
  params->edr_value.maximum_potential_edr_color_component_value = 1.0;
  if (!layer)
    return STATUS_SUCCESS;

  execute_on_main(^{
    if (![layer isKindOfClass:CAMetalLayer.class] ||
        ![layer.delegate isKindOfClass:NSView.class])
      return;

    NSView *view = (NSView *)layer.delegate;
    if (!view.window || !view.window.screen)
      return;

    NSScreen *screen = view.window.screen;
    CGDirectDisplayID id = [[[screen deviceDescription] objectForKey:@"NSScreenNumber"] unsignedIntValue];

    struct DisplaySetting *setting = &g_display_settings[id == CGMainDisplayID()];
    *hdr_metadata_out = setting->hdr_metadata;
    params->version = setting->version;
    params->colorspace = setting->colorspace;
    params->edr_value.maximum_edr_color_component_value =
        layer.wantsExtendedDynamicRangeContent ? screen.maximumExtendedDynamicRangeColorComponentValue : 1.0;
    params->edr_value.maximum_potential_edr_color_component_value =
        screen.maximumPotentialExtendedDynamicRangeColorComponentValue;
  });
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_encodeWaitForEvent(void *obj) {
  struct unixcall_generic_obj_obj_uint64_noret *params = obj;
  [(id<MTLCommandBuffer>)params->handle encodeWaitForEvent:(id<MTLSharedEvent>)params->arg0 value:params->arg1];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLSharedEvent_signalValue(void *obj) {
  struct unixcall_generic_obj_uint64_noret *params = obj;
  [(id<MTLSharedEvent>)params->handle setSignaledValue:params->arg];
  return STATUS_SUCCESS;
}

#ifndef DXMT_NATIVE

typedef struct {
  _Atomic(CFRunLoopRef) runloop_ref;
  MTLSharedEventListener *shared_listener;
} *shared_event_listener_t;

extern NTSTATUS NtSetEvent(void *handle, void *prev_state);

static NTSTATUS
_MTLSharedEvent_setWin32EventAtValue(void *obj) {
  struct unixcall_mtlsharedevent_setevent *params = obj;
  void *nt_event_handle = (shared_event_listener_t)params->event_handle;
  shared_event_listener_t q = (shared_event_listener_t)params->shared_event_listener;
  [(id<MTLSharedEvent>)params->shared_event
      notifyListener:q->shared_listener
             atValue:params->value
               block:^(id<MTLSharedEvent> _e, uint64_t _v) {
                 while (!atomic_load_explicit(&q->runloop_ref, memory_order_acquire)) {
#if defined(__x86_64__)
                   _mm_pause();
#elif defined(__aarch64__)
          __asm__ __volatile__("yield");
#endif
                 }
                 CFRunLoopPerformBlock(q->runloop_ref, kCFRunLoopCommonModes, ^{
                   NtSetEvent(nt_event_handle, NULL);
                 });
                 CFRunLoopWakeUp(q->runloop_ref);
               }];
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_start(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  shared_event_listener_t q = (shared_event_listener_t)params->handle;
  CFRunLoopRef uninited = NULL;
  if (q && atomic_compare_exchange_strong(&q->runloop_ref, &uninited, CFRunLoopGetCurrent())) {
    CFRunLoopSourceContext source_context = {0};
    CFRunLoopSourceRef source = CFRunLoopSourceCreate(NULL, 0, &source_context);
    CFRunLoopAddSource(q->runloop_ref, source, kCFRunLoopCommonModes);
    CFRunLoopRun();
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_create(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  shared_event_listener_t q = malloc(sizeof(*q));
  if (q) {
    q->runloop_ref = NULL;
    q->shared_listener = [[MTLSharedEventListener alloc] init];
  }
  params->ret = (obj_handle_t)q;
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_destroy(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  shared_event_listener_t q = (shared_event_listener_t)params->handle;
  if (q && q->runloop_ref) {
    CFRunLoopStop(q->runloop_ref);
    q->runloop_ref = NULL;
    [q->shared_listener release];
    q->shared_listener = nil;
    free(q);
  }
  return STATUS_SUCCESS;
}

#else
static NTSTATUS
_MTLSharedEvent_setWin32EventAtValue(void *obj) {
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_start(void *obj) {
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_create(void *obj) {
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_destroy(void *obj) {
  return STATUS_SUCCESS;
}

#endif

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
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && [(id<MTLBuffer>)params->buffer storageMode] != MTLStorageModePrivate) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      apitrace_metal_update_buffer_contents(
          dxmt_apitrace_session,
          params->buffer,
          params->offset,
          params->length,
          (uint32_t)[(id<MTLBuffer>)params->buffer storageMode],
          (const uint8_t *)[(id<MTLBuffer>)params->buffer contents] + params->offset,
          params->length);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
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
_MTLDevice_newBinaryArchive(void *obj) {
  struct unixcall_mtldevice_newbinaryarchive *params = obj;
  NSString *path_str = NULL;
  NSURL *url = NULL;
  MTLBinaryArchiveDescriptor *desc = [[MTLBinaryArchiveDescriptor alloc] init];
  if (params->url.ptr != NULL) {
    path_str = [[NSString alloc] initWithCString:params->url.ptr encoding:NSUTF8StringEncoding];
    url = [[NSURL alloc] initFileURLWithPath:path_str];
    desc.url = url;
  }
  NSError *err = NULL;
  params->ret_archive = (obj_handle_t)[(id<MTLDevice>)params->device newBinaryArchiveWithDescriptor:desc error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  [desc release];
  if (url)
    [url release];
  if (path_str)
    [path_str release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBinaryArchive_serialize(void *obj) {
  struct unixcall_mtlbinaryarchive_serialize *params = obj;
  NSString *path_str = [[NSString alloc] initWithCString:params->url.ptr encoding:NSUTF8StringEncoding];
  NSURL *url = [[NSURL alloc] initFileURLWithPath:path_str];
  NSError *err = NULL;
  [(id<MTLBinaryArchive>)params->archive serializeToURL:url error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  [url release];
  [path_str release];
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

@interface MTLSharedTextureHandle ()

- (MTLSharedTextureHandle *)initWithMachPort:(mach_port_t)port;
- (mach_port_t)createMachPort;

@end

static NTSTATUS
_MTLDevice_newSharedTexture(void *obj) {
  struct unixcall_mtldevice_newtexture *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTTextureInfo *info = params->info.ptr;

  if (info->mach_port) {
    MTLSharedTextureHandle *handle = [[MTLSharedTextureHandle alloc] initWithMachPort:info->mach_port];
    id<MTLTexture> ret = [device newSharedTextureWithHandle:handle];
    extract_texture_descriptor(ret, info);
    params->ret = (obj_handle_t)ret;
    info->gpu_resource_id = [ret gpuResourceID]._impl;
    [handle release];
  } else {
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    fill_texture_descriptor(desc, info);
    id<MTLTexture> ret = [device newSharedTextureWithDescriptor:desc];
    MTLSharedTextureHandle *handle = [ret newSharedTextureHandle];
    params->ret = (obj_handle_t)ret;
    info->gpu_resource_id = [ret gpuResourceID]._impl;
    info->mach_port = [handle createMachPort];
    [handle release];
    [desc release];
  }

  return STATUS_SUCCESS;
}

extern kern_return_t bootstrap_register2(mach_port_t bp, name_t service_name, mach_port_t sp, int flags);

static NTSTATUS
_WMTBootstrapRegister(void *obj) {
  struct unixcall_bootstrap *params = obj;
  mach_port_t rp = params->mach_port;
  mach_port_t bp;

  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return STATUS_UNSUCCESSFUL;
  NTSTATUS ret = bootstrap_register2(bp, params->name, rp, 0) != KERN_SUCCESS ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
  mach_port_deallocate(mach_task_self(), bp);
  return ret;
}

static NTSTATUS
_WMTBootstrapLookUp(void *obj) {
  struct unixcall_bootstrap *params = obj;
  mach_port_t rp = 0;
  mach_port_t bp;

  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return STATUS_UNSUCCESSFUL;
  NTSTATUS ret = bootstrap_look_up(bp, params->name, &rp) != KERN_SUCCESS ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
  mach_port_deallocate(mach_task_self(), bp);
  params->mach_port = rp;
  return ret;
}

@protocol MTLDeviceSPI <MTLDevice>

- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)machPort;

@end

@interface MTLSharedEventHandle ()

- (mach_port_t)eventPort;

@end

static NTSTATUS
_MTLSharedEvent_createMachPort(void *obj) {
  struct unixcall_mtlsharedevent_createmachport *params = obj;
  id<MTLSharedEvent> event = (id<MTLSharedEvent>)params->event;
  MTLSharedEventHandle *handle = [event newSharedEventHandle];
  mach_port_t port = [handle eventPort];

  /* eventPort's send right is owned by the handle; add our own so the port stays valid once the handle is released below. */
  mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1);

  params->ret_mach_port = port;
  [handle release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newSharedEventWithMachPort(void *obj) {
  struct unixcall_mtldevice_newsharedeventwithmachport *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  id<MTLDeviceSPI> deviceSPI = (id<MTLDeviceSPI>)device;
  params->ret_event = (obj_handle_t)[deviceSPI newSharedEventWithMachPort:params->mach_port];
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
  if (getenv("D9MT_WSILOG"))
    fprintf(stderr, "D9MT-WSI[unix] waitUntilSignaledValue value=%llu tmo=%llu ENTER (cur=%llu)\n",
            (unsigned long long)params->value, (unsigned long long)params->timeout_ms,
            (unsigned long long)[(id<MTLSharedEvent>)params->event signaledValue]);
  bool timeout = [(id<MTLSharedEvent>)params->event waitUntilSignaledValue:params->value timeoutMS:params->timeout_ms];
  params->ret_timeout = timeout;
  if (getenv("D9MT_WSILOG"))
    fprintf(stderr, "D9MT-WSI[unix] waitUntilSignaledValue value=%llu EXIT signaled=%d\n",
            (unsigned long long)params->value, (int)timeout);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCounterSampleBuffer_newTimestampBuffer(void *obj) {
  struct unixcall_mtlcountersamplebuffer_newtimestampbuffer *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;

  MTLCounterSampleBufferDescriptor *desc = [[MTLCounterSampleBufferDescriptor alloc] init];
  NSArray<id<MTLCounterSet>> *counter_sets = [device counterSets];
  id<MTLCounterSet> timestamp_counter_set = nil;
  for (id<MTLCounterSet> counterSet in counter_sets) {
    if ([counterSet.name isEqualToString:MTLCommonCounterSetTimestamp]) {
      timestamp_counter_set = counterSet;
      break;
    }
  }
  desc.counterSet = timestamp_counter_set;
  desc.sampleCount = params->sample_count;
  desc.storageMode = params->shared ? MTLStorageModeShared : MTLStorageModePrivate;

  NSError *error = nil;
  params->ret = (obj_handle_t)[device newCounterSampleBufferWithDescriptor:desc error:&error];

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCounterSampleBuffer_resolveCounterRange(void *obj) {
  struct unixcall_mtlcountersamplebuffer_resolvecounterrange *params = obj;
  id<MTLCounterSampleBuffer> sample_buffer = (id<MTLCounterSampleBuffer>)params->sample_buffer;

  NSData *data = [sample_buffer resolveCounterRange:NSMakeRange(params->start, params->len)];
  if (data && params->data_out.ptr) {
    [data getBytes:params->data_out.ptr length:params->data_length];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_blitCommandEncoderWithSampleBuffers(void *obj) {
  struct unixcall_mtlcommandbuffer_blitcommandencoderwithsamplebuffers *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->cmdbuf;
  struct WMTSampleBufferAttachmentInfo *attachments = params->attachments.ptr;

  MTLBlitPassDescriptor *blit_desc = [[MTLBlitPassDescriptor alloc] init];
  for (uint64_t i = 0; i < params->num_attachments; i++) {
    MTLBlitPassSampleBufferAttachmentDescriptor *desc = blit_desc.sampleBufferAttachments[i];
    desc.sampleBuffer = (id<MTLCounterSampleBuffer>)attachments[i].sample_buffer;
    desc.startOfEncoderSampleIndex = attachments[i].start_of_encoder_sample_index;
    desc.endOfEncoderSampleIndex = attachments[i].end_of_encoder_sample_index;
  }

  params->ret = (obj_handle_t)[[cmdbuf blitCommandEncoderWithDescriptor:blit_desc] retain];

  [blit_desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_property(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->handle;
  double ns = 1000000000;
  switch (params->arg) {
  case WMTCommandBufferPropertyKernelStartTime:
    params->ret = (uint64_t)([cmdbuf kernelStartTime] * ns);
    break;
  case WMTCommandBufferPropertyKernelEndTime:
    params->ret = (uint64_t)([cmdbuf kernelEndTime] * ns);
    break;
  case WMTCommandBufferPropertyGPUStartTime:
    params->ret = (uint64_t)([cmdbuf GPUStartTime] * ns);
    break;
  case WMTCommandBufferPropertyGPUEndTime:
    params->ret = (uint64_t)([cmdbuf GPUEndTime] * ns);
    break;
  default:
    params->ret = 0;
    break;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newTileRenderPipelineState(void *obj) {
  struct unixcall_mtldevice_newrenderpso *params = obj;
  const struct WMTTileRenderPipelineInfo *info = params->info.ptr;
  MTLTileRenderPipelineDescriptor *descriptor = [[MTLTileRenderPipelineDescriptor alloc] init];

  for (unsigned i = 0; i < 8; i++) {
    descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->color_formats[i]);
  }

  for (unsigned i = 0; i < 31; i++) {
    if (info->immutable_tile_buffers & (1 << i))
      descriptor.tileBuffers[i].mutability = MTLMutabilityImmutable;
  }

  descriptor.rasterSampleCount = info->raster_sample_count;
  descriptor.threadgroupSizeMatchesTileSize = info->tgsize_matches_tile_size;


  descriptor.tileFunction = (id<MTLFunction>)info->tile_function;

  MTLPipelineOption options = MTLPipelineOptionNone;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
      descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                      count:info->num_binary_archives_for_lookup];
    options = info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  }
#endif
  NSError *err = NULL;
  params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithTileDescriptor:descriptor
                                                                                                  options:options
                                                                                               reflection:nil
                                                                                                    error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  const BOOL pso_created = params->ret_pso != 0;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    if (pso_created && info->binary_archive_for_serialization) {
      [(id<MTLBinaryArchive>)info->binary_archive_for_serialization
          addTileRenderPipelineFunctionsWithDescriptor:descriptor
                                                 error:&err];
    }
  }
#endif
#if DXMT_APITRACE_METAL
  if (dxmt_apitrace_runtime_enabled() && pso_created) {
    pthread_mutex_lock(&dxmt_apitrace_lock);
    if (dxmt_apitrace_ensure_session_locked()) {
      NSString *descriptor_json = dxmt_apitrace_tile_render_pipeline_json(info);
      apitrace_metal_register_tile_render_pipeline(
          dxmt_apitrace_session,
          params->ret_pso,
          descriptor_json.UTF8String,
          info->tile_function);
    }
    pthread_mutex_unlock(&dxmt_apitrace_lock);
  }
#endif
  [descriptor release];
  return STATUS_SUCCESS;
}

#if DXMT_APITRACE_METAL
static NTSTATUS
_WMTApitraceSessionEnsureOpen(void *obj) {
  (void)obj;
  if (!dxmt_apitrace_runtime_enabled())
    return STATUS_SUCCESS;
  pthread_mutex_lock(&dxmt_apitrace_lock);
  (void)dxmt_apitrace_ensure_session_locked();
  pthread_mutex_unlock(&dxmt_apitrace_lock);
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTApitraceSessionClose(void *obj) {
  (void)obj;
  if (!dxmt_apitrace_runtime_enabled())
    return STATUS_SUCCESS;
  pthread_mutex_lock(&dxmt_apitrace_lock);
  dxmt_apitrace_close_session_locked();
  pthread_mutex_unlock(&dxmt_apitrace_lock);
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTApitraceSessionFlush(void *obj) {
  (void)obj;
  if (!dxmt_apitrace_runtime_enabled())
    return STATUS_SUCCESS;
  pthread_mutex_lock(&dxmt_apitrace_lock);
  if (dxmt_apitrace_session)
    apitrace_metal_session_flush(dxmt_apitrace_session);
  pthread_mutex_unlock(&dxmt_apitrace_lock);
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTApitraceSessionSealCheckpoint(void *obj) {
  (void)obj;
  if (!dxmt_apitrace_runtime_enabled())
    return STATUS_SUCCESS;
  pthread_mutex_lock(&dxmt_apitrace_lock);
  if (dxmt_apitrace_session)
    apitrace_metal_session_seal_checkpoint(dxmt_apitrace_session);
  pthread_mutex_unlock(&dxmt_apitrace_lock);
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTApitraceSetCurrentD3DSequence(void *obj) {
  struct unixcall_generic_obj_uint64_noret *params = obj;
  if (!dxmt_apitrace_runtime_enabled())
    return STATUS_SUCCESS;
  pthread_mutex_lock(&dxmt_apitrace_lock);
  dxmt_apitrace_current_d3d_sequence = params->arg;
  if (dxmt_apitrace_ensure_session_locked()) {
    apitrace_metal_set_current_d3d_sequence(dxmt_apitrace_session, params->arg);
  }
  pthread_mutex_unlock(&dxmt_apitrace_lock);
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTApitraceCommandBufferBegin(void *obj) {
  struct unixcall_apitrace_command_buffer_begin *params = obj;
  if (!dxmt_apitrace_runtime_enabled())
    return STATUS_SUCCESS;
  pthread_mutex_lock(&dxmt_apitrace_lock);
  if (dxmt_apitrace_ensure_session_locked()) {
    uint64_t begin_sequence =
        apitrace_metal_command_buffer_begin(dxmt_apitrace_session, params->command_buffer, params->frame_id, "");
    DXMTApitraceCommandBufferState *state = [[DXMTApitraceCommandBufferState alloc] init];
    state.beginSequence = begin_sequence;
    [dxmt_apitrace_command_buffers setObject:state forKey:dxmt_apitrace_key(params->command_buffer)];
    [state release];
  }
  pthread_mutex_unlock(&dxmt_apitrace_lock);
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTApitraceCommandBufferCommit(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  if (!dxmt_apitrace_runtime_enabled())
    return STATUS_SUCCESS;
  pthread_mutex_lock(&dxmt_apitrace_lock);
  DXMTApitraceCommandBufferState *state = [dxmt_apitrace_command_buffers objectForKey:dxmt_apitrace_key(params->handle)];
  if (dxmt_apitrace_session && state) {
    dxmt_apitrace_flush_command_buffer_blit_batch(dxmt_apitrace_session, params->handle);
    apitrace_metal_command_buffer_commit(dxmt_apitrace_session, params->handle);
    [dxmt_apitrace_command_buffers removeObjectForKey:dxmt_apitrace_key(params->handle)];
    apitrace_metal_set_current_d3d_sequence(dxmt_apitrace_session, 0);
    dxmt_apitrace_current_d3d_sequence = 0;
  }
  pthread_mutex_unlock(&dxmt_apitrace_lock);
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTApitracePresentDrawable(void *obj) {
  struct unixcall_apitrace_present *params = obj;
  if (!dxmt_apitrace_runtime_enabled())
    return STATUS_SUCCESS;
  pthread_mutex_lock(&dxmt_apitrace_lock);
  if (dxmt_apitrace_ensure_session_locked()) {
    id<MTLDrawable> drawable = (id<MTLDrawable>)params->drawable;
    id<MTLTexture> texture = [drawable respondsToSelector:@selector(texture)] ? [(id<MTLDrawable>)drawable texture] : nil;
    uint32_t width = texture ? (uint32_t)texture.width : 0;
    uint32_t height = texture ? (uint32_t)texture.height : 0;
    apitrace_metal_present_drawable(
        dxmt_apitrace_session,
        params->command_buffer,
        params->drawable,
        (uint64_t)texture,
        params->frame_index,
        width,
        height,
        params->sync_interval,
        params->flags);
  }
  pthread_mutex_unlock(&dxmt_apitrace_lock);
  return STATUS_SUCCESS;
}
#else
static NTSTATUS _WMTApitraceSessionEnsureOpen(void *obj) { (void)obj; return STATUS_SUCCESS; }
static NTSTATUS _WMTApitraceSessionClose(void *obj) { (void)obj; return STATUS_SUCCESS; }
static NTSTATUS _WMTApitraceSessionFlush(void *obj) { (void)obj; return STATUS_SUCCESS; }
static NTSTATUS _WMTApitraceSessionSealCheckpoint(void *obj) { (void)obj; return STATUS_SUCCESS; }
static NTSTATUS _WMTApitraceSetCurrentD3DSequence(void *obj) { (void)obj; return STATUS_SUCCESS; }
static NTSTATUS _WMTApitraceCommandBufferBegin(void *obj) { (void)obj; return STATUS_SUCCESS; }
static NTSTATUS _WMTApitraceCommandBufferCommit(void *obj) { (void)obj; return STATUS_SUCCESS; }
static NTSTATUS _WMTApitracePresentDrawable(void *obj) { (void)obj; return STATUS_SUCCESS; }
#endif


NTSTATUS _CacheReader_alloc_init(void *obj);
NTSTATUS _CacheReader_get(void *obj);
NTSTATUS _CacheWriter_alloc_init(void *obj);
NTSTATUS _CacheWriter_set(void *obj);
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
 *    crashes, so compiles hold g_pso_lock shared and flushes hold it
 *    exclusively. By default flushes run on the compiling (render) thread
 *    every D9MT_PSO_FLUSH_EVERY new PSOs and once at exit, at DLL detach
 *    (only if uncontended: see _D9MT_processDetach). A flush of 256 PSOs
 *    takes 0.5-0.7 s, which stalls the render thread waiting for that PSO
 *    (#11). With D9MT_PSO_ASYNC_FLUSH=1 flushes run on their own thread
 *    instead, at a quiet moment:
 *    D9MT_PSO_FLUSH_EVERY PSOs are pending and no build ran for 2 s, or
 *    anything is pending and no build ran for 10 s (the end of a session:
 *    there is no flush at exit, which crashed or hung there when exiting
 *    threads held Metal's or libc's locks). A flush due for 60 s without a
 *    quiet moment goes in between two builds: new builds hold off until it
 *    has the lock, the ones in flight finish first. A build that arrives
 *    during a flush still waits for it, and PSOs built in a session's last
 *    10 s are not saved;
 *  - newArchiveWithURL segfaults on a non-archive file and accepts a
 *    truncated one, so every archive carries a .sum (size + SHA-256) written
 *    after it and is only loaded when that matches; anything else is deleted.
 *  - a process killed inside serializeAsArchiveAndFlushToURL leaves a
 *    <UUID>.metallib next to the URL (macOS 27, #191; Metal's own temporary
 *    by its name, not traced), so a start removes .metallib files older than
 *    600 s with d9mt's own .tmp files.
 * Archives live under <user cache dir>/d9mt/pso/os-<build>-<gpu>-c<identity>-t<T>/:
 * the OS build, the GPU, the effective AIR identity's first 8 bytes
 * (d9mt_air_effective_identity: the codegen id or its lineage's identity) and
 * the AIR target term T (d9mtair_air_target), so a new AIR codegen or another
 * AIR target starts a new partition. Other os-* directories (an OS, GPU, AIR
 * codegen or target change, and 0.1.7's os-<build>-<gpu>) are removed: a
 * retention and partition rule, not a correctness one (Metal's archive lookup
 * matches functions by content, so a stale archive can't return a wrong
 * shader, but it would be searched on every miss for up to 8 sessions).
 * Runtime switches that don't change the target (D9MT_AIR_INVARIANT,
 * D9MT_AIR_FASTMATH) aren't in the partition, and the AIR cache's state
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
 *   D9MT_PSO_FLUSH_EVERY=<n>        PSOs per flush (default 256)
 *   D9MT_PSO_ASYNC_FLUSH=1          flush on the flush thread (default 0)
 *   D9MT_PSO_FLUSH_FORCE_MS=<n>     the flush thread's overdue deadline (default
 *                                   60000; tests only) */
#define D9MT_PSO_KEEP_SESSIONS 8u
#define D9MT_PSO_MAX_ARCHIVES  256u
#define D9MT_PSO_FLUSH_DEFAULT 256u

static id<MTL4PipelineDataSetSerializer> g_pso_serializer;
static MTL4CompilerTaskOptions          *g_pso_task_options;
static NSString                         *g_pso_dir;      /* the partition's real path (F_GETPATH) */
static int                               g_pso_dir_fd = -1; /* the partition, opened no-follow */
static int                               g_pso_lease_fd = -1; /* the partition's lease, held shared */
static NSString                         *g_pso_session;
static unsigned                          g_pso_seq;
static bool                              g_pso_health;
static _Atomic unsigned                  g_pso_backed, g_pso_miss;
static unsigned                          g_pso_flushed, g_pso_failed, g_pso_serialized;
static unsigned long long                g_pso_stall_ns, g_pso_wait_ns;
static unsigned                          g_pso_flush_every = D9MT_PSO_FLUSH_DEFAULT;
static bool                              g_pso_async_flush;  /* the flush thread runs */
static _Atomic unsigned                  g_pso_pending;
static _Atomic uint64_t                  g_pso_last_build;   /* CLOCK_UPTIME_RAW ns */
static pthread_mutex_t                   g_pso_flush_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t                    g_pso_flush_cond = PTHREAD_COND_INITIALIZER;
static _Atomic bool                      g_pso_flush_gate;   /* an overdue flush waits for g_pso_lock */
static pthread_cond_t                    g_pso_gate_cond = PTHREAD_COND_INITIALIZER;

#define D9MT_PSO_QUIET_NS (2000000000ull)
#define D9MT_PSO_IDLE_NS  (10000000000ull)
#define D9MT_PSO_FORCE_NS (60000000000ull)
#define D9MT_PSO_RETRY_NS (50000000ull)
static uint64_t                          g_pso_force_ns = D9MT_PSO_FORCE_NS;

/* d9mt's own file operations in the partition are relative to its directory fd, never follow
 * a symlink (O_NOFOLLOW, unlinkat/renameat of the entry itself) and never block on a FIFO or
 * device (O_NONBLOCK, then a regular file required): nothing outside the PSO directory is read
 * through, or deleted by, a link planted in it, and a planted FIFO can't hang setup or a flush
 * (both run under a lock). Metal's pathname calls are outside this: see the threat model above
 * pso_archive_init's constants. */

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
  if (g_pso_health)
    return pso_sum_outcome(verified, buf, have.UTF8String);
  return verified ? PSO_LOADED : PSO_BAD_SUM;
}

static void
pso_remove_archive(int dirfd, NSString *name) {
  unlinkat(dirfd, name.fileSystemRepresentation, 0);
  unlinkat(dirfd, [name stringByAppendingString:@".sum"].fileSystemRepresentation, 0);
}

/* Removes the entry `name` of directory parentfd: a symlink or a file is unlinked itself (a
 * link's target is never touched), a directory is emptied through its own no-follow fd first. */
static void
pso_remove_tree_at(int parentfd, const char *name, unsigned depth) {
  struct stat st;
  if (fstatat(parentfd, name, &st, AT_SYMLINK_NOFOLLOW))
    return;
  if (!S_ISDIR(st.st_mode)) {
    unlinkat(parentfd, name, 0);
    return;
  }
  if (depth > 8u)
    return;
  const int fd = openat(parentfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return;
  const int lfd = dup(fd);
  DIR *d = lfd >= 0 ? fdopendir(lfd) : NULL;
  if (!d) {
    if (lfd >= 0)
      close(lfd);
    close(fd);
    return;
  }
  NSMutableArray<NSString *> *names = [NSMutableArray array];
  struct dirent *e;
  while ((e = readdir(d))) {
    NSString *n = [NSString stringWithUTF8String:e->d_name];
    if (n && strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
      [names addObject:n];
  }
  closedir(d);
  for (NSString *n in names)
    pso_remove_tree_at(fd, n.fileSystemRepresentation, depth + 1u);
  close(fd);
  unlinkat(parentfd, name, AT_REMOVEDIR);
}

/* Caller holds g_pso_lock exclusively. */
static enum exit_flush
pso_write_archive(void) {
  atomic_store(&g_pso_pending, 0u);
  const int dfd = g_pso_dir_fd;
  NSString *name = [NSString stringWithFormat:@"%@-%04u.mtl4archive", g_pso_session, g_pso_seq++];
  NSString *tmp = [name stringByAppendingString:@".tmp"];
  NSString *sumName = [name stringByAppendingString:@".sum"];
  NSString *sumTmp = [name stringByAppendingString:@".sum.tmp"];
  /* Metal writes by path: the partition's real path, resolved from its no-follow fd at setup,
   * and resolved again by Metal now (a same-user rename race is out of scope: see the threat
   * model above pso_archive_init's constants). Everything after that goes through the fd. A
   * leftover entry under this session's temporary names (not ours: names carry pid and seq) is
   * removed first, so neither Metal nor the sum writer opens it. */
  unlinkat(dfd, tmp.fileSystemRepresentation, 0);
  unlinkat(dfd, sumTmp.fileSystemRepresentation, 0);
  NSError *err = nil;
  if (![g_pso_serializer serializeAsArchiveAndFlushToURL:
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
pso_writer_lock(void) {
  uint64_t start = g_pso_health ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  pthread_rwlock_wrlock(&g_pso_lock);
  if (g_pso_health)
    g_pso_wait_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
}

static void
pso_report_writer(const char *event) {
  fprintf(stderr, "d9mt: PSO_HEALTH event=%s flushes=%u failed=%u serialized=%u pending=%u "
                  "writer_wait_ns=%llu writer_stall_ns=%llu archive_backed=%u miss=%u\n",
          event, g_pso_flushed, g_pso_failed, g_pso_serialized, atomic_load(&g_pso_pending),
          g_pso_wait_ns, g_pso_stall_ns, atomic_load(&g_pso_backed), atomic_load(&g_pso_miss));
}

static enum exit_flush
pso_flush_locked(void) {
  if (!g_pso_serializer || !atomic_load(&g_pso_pending))
    return EXIT_SKIPPED;
  if (!g_pso_health)
    return pso_write_archive();
  static unsigned previous;
  unsigned builds = atomic_load(&g_pso_backed) + atomic_load(&g_pso_miss);
  uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  enum exit_flush result = pso_write_archive();
  g_pso_stall_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
  if (result == EXIT_COMPLETED) {
    g_pso_flushed++;
    g_pso_serialized += builds - previous;
  } else {
    g_pso_failed++;
  }
  previous = builds;
  pso_report_writer("flush");
  return result;
}

static enum exit_flush
pso_flush_uncontended(void) {
  /* Another thread may still be compiling (or died holding the lock while
   * the process tears down): never block exit on it. */
  if (pthread_rwlock_trywrlock(&g_pso_lock))
    return EXIT_BUSY;
  if (g_pso_health)
    pso_report_writer("exit_tail");
  enum exit_flush result;
  @autoreleasepool {
    result = g_pso_async_flush ? EXIT_ASYNC : pso_flush_locked();
  }
  pthread_rwlock_unlock(&g_pso_lock);
  return result;
}

static _Atomic bool g_pso_exit_tried;  /* _D9MT_processDetach ran: no flush from atexit */

static void
pso_flush_atexit(void) {
  if (!atomic_load(&g_pso_exit_tried))
    pso_flush_uncontended();
}

static void *
pso_flush_thread(void *arg) {
  (void)arg;
  pthread_setname_np("d9mt-pso-flush");
  uint64_t due_since = 0u;
  pthread_mutex_lock(&g_pso_flush_mutex);
  for (;;) {
    const unsigned pending = atomic_load(&g_pso_pending);
    if (!pending) {
      due_since = 0u;
      pthread_cond_wait(&g_pso_flush_cond, &g_pso_flush_mutex);
      continue;
    }
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t last = atomic_load(&g_pso_last_build);
    const uint64_t quiet = now > last ? now - last : 0u;
    const bool due = pending >= g_pso_flush_every;
    if (due && !due_since)
      due_since = now;
    const bool forced = due && now - due_since >= g_pso_force_ns;
    uint64_t wait;
    if (forced || (due && quiet >= D9MT_PSO_QUIET_NS) || quiet >= D9MT_PSO_IDLE_NS) {
      bool locked;
      if (forced) {
        /* Overdue: builds that keep the lock shared without a gap (one
         * after another, or overlapping) would keep trywrlock out forever,
         * and pthread rwlocks don't promise a waiting writer precedence.
         * New builds wait at the gate (pso_build_gate) while the builds in
         * flight drain, then wait for the flush on the lock itself. */
        atomic_store(&g_pso_flush_gate, true);
        pthread_mutex_unlock(&g_pso_flush_mutex);
        pso_writer_lock();
        pthread_mutex_lock(&g_pso_flush_mutex);
        atomic_store(&g_pso_flush_gate, false);
        pthread_cond_broadcast(&g_pso_gate_cond);
        pthread_mutex_unlock(&g_pso_flush_mutex);
        locked = true;
      } else {
        pthread_mutex_unlock(&g_pso_flush_mutex);
        locked = !pthread_rwlock_trywrlock(&g_pso_lock);
      }
      if (locked) {
        @autoreleasepool {
          pso_flush_locked();
        }
        pthread_rwlock_unlock(&g_pso_lock);
      }
      pthread_mutex_lock(&g_pso_flush_mutex);
      if (locked) {
        due_since = 0u;
        continue;
      }
      /* a build holds the lock shared: try again shortly */
      wait = D9MT_PSO_RETRY_NS;
    } else if (due) {
      wait = D9MT_PSO_QUIET_NS - quiet;
      if (g_pso_force_ns - (now - due_since) < wait)
        wait = g_pso_force_ns - (now - due_since);
    } else {
      wait = D9MT_PSO_IDLE_NS - quiet;
    }
    const struct timespec ts = { (time_t)(wait / 1000000000ull), (long)(wait % 1000000000ull) };
    pthread_cond_timedwait_relative_np(&g_pso_flush_cond, &g_pso_flush_mutex, &ts);
  }
  return NULL;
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
  if (every && atoi(every) > 0)
    g_pso_flush_every = (unsigned)atoi(every);
  const char *async = getenv("D9MT_PSO_ASYNC_FLUSH");
  const bool want_async = async && !strcmp(async, "1");
  const char *force = getenv("D9MT_PSO_FLUSH_FORCE_MS");
  if (force && atoi(force) > 0)
    g_pso_force_ns = (uint64_t)atoi(force) * 1000000ull;

  NSString *base;
  if (env) {
    base = [NSString stringWithUTF8String:env];
  } else {
    char buf[PATH_MAX];
    if (!confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf)))
      return;
    base = [[NSString stringWithUTF8String:buf] stringByAppendingPathComponent:@"d9mt/pso"];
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
  /* Leases: <base>/.locks/<partition>.lock, outside the partitions and never deleted (a lock
   * file deleted and created again would split one partition's lease in two). A live process
   * holds its partition's lease shared for its lifetime; a partition is removed only by a
   * process that gets its lease exclusively, so two live instances on one OS and GPU with
   * different AIR targets or codegens keep each other's partitions. A bridge from before the
   * leases (0.1.7) takes none, so its partition can't be protected. */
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
        pso_remove_tree_at(basefd, name.fileSystemRepresentation, 0u);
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
    /* Metal reopens it by path (validated just above through the fd; a same-user swap in
     * between is out of scope: the threat model above pso_archive_init's constants) */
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

  MTL4PipelineDataSetSerializerDescriptor *sd = [[MTL4PipelineDataSetSerializerDescriptor alloc] init];
  sd.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
  g_pso_serializer = [device newPipelineDataSetSerializerWithDescriptor:sd];
  [sd release];
  /* the partition's lease stays held for the life of the process (lookup and capture) */
  g_pso_lease_fd = lease;
  if (g_pso_serializer) {
    g_pso_dir = [dir retain];
    g_pso_dir_fd = dirfd;
    g_pso_session = [[NSString stringWithFormat:@"%010llu-%d", (unsigned long long)now, (int)getpid()] retain];
    pthread_t thread;
    if (want_async && !pthread_create(&thread, NULL, pso_flush_thread, NULL)) {
      pthread_detach(thread);
      g_pso_async_flush = true;
      fprintf(stderr, "d9mt: PSO archives flushed by the flush thread (D9MT_PSO_ASYNC_FLUSH=1)\n");
    } else if (want_async) {
      fprintf(stderr, "d9mt: PSO archive flush thread not started: flushing on the build thread\n");
    }
  } else {
    close(dirfd);
  }
  if ((g_pso_serializer && !g_pso_async_flush) || g_pso_health)
    atexit(pso_flush_atexit);
  fprintf(stderr, "d9mt: PSO archives: %lu loaded from %s, capture %s (flush every %u)%s\n",
          (unsigned long)archives.count, inventory ? leaf.UTF8String : dir.UTF8String, g_pso_serializer ? "on" : "off",
          g_pso_flush_every, haveIdentity ? "" : " (no AIR identity: other partitions kept)");
}

static void
pso_archive_setup(id<MTLDevice> device, MTL4CompilerDescriptor *desc) {
  static pthread_mutex_t init_mutex = PTHREAD_MUTEX_INITIALIZER;
  static bool initialized;
  pthread_mutex_lock(&init_mutex);
  if (!initialized) {
    initialized = true;
    @autoreleasepool {
      pso_archive_init(device);
    }
  }
  pthread_mutex_unlock(&init_mutex);
  if (g_pso_serializer)
    desc.pipelineDataSetSerializer = g_pso_serializer;
}

/* With the flush thread, before a build takes g_pso_lock shared: while an
 * overdue flush waits for the lock, wait until it has it (pso_flush_thread). */
static void
pso_build_gate(void) {
  if (!atomic_load(&g_pso_flush_gate))
    return;
  pthread_mutex_lock(&g_pso_flush_mutex);
  while (atomic_load(&g_pso_flush_gate))
    pthread_cond_wait(&g_pso_gate_cond, &g_pso_flush_mutex);
  pthread_mutex_unlock(&g_pso_flush_mutex);
}

/* After each build: counts it and flushes when a flush is due, or with the
 * flush thread wakes it when the first PSO becomes pending (it then waits for
 * an idle period) and when a flush is due. */
static void
pso_note_compiled(void) {
  if (!g_pso_serializer)
    return;
  if (!g_pso_async_flush) {
    if (atomic_fetch_add(&g_pso_pending, 1u) + 1u < g_pso_flush_every)
      return;
    pso_writer_lock();
    pso_flush_locked();
    pthread_rwlock_unlock(&g_pso_lock);
    return;
  }
  atomic_store(&g_pso_last_build, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  const unsigned n = atomic_fetch_add(&g_pso_pending, 1u) + 1u;
  if (n == 1u || n == g_pso_flush_every) {
    pthread_mutex_lock(&g_pso_flush_mutex);
    pthread_cond_signal(&g_pso_flush_cond);
    pthread_mutex_unlock(&g_pso_flush_mutex);
  }
}

/* The exit flush (#191, #164): bridge/main.c calls it at DLL_PROCESS_DETACH of the process's
 * exit. In Wine's ExitProcess that comes after the process's other Windows threads were
 * terminated and before its last one ends; about 0.5 s after that, wineserver kills the process
 * (SIGKILL) while its atexit handlers run, so an archive flushed only from atexit was lost and
 * left Metal's temporary file behind. The flush runs on a thread of its own, and the detach waits
 * for it at most D9MT_PSO_EXIT_WAIT_NS: a thread terminated inside Metal may hold a lock the
 * flush needs, and the process must still exit. A flush still running then ends with the
 * process, and the next start removes what it left. Not with the flush thread (it has no exit
 * flush). The atexit flush stays for a process that ends without DLL detach (TerminateProcess of
 * itself, or no Wine); once this one was tried it does nothing, so the exit stays bounded even
 * when this flush didn't start or didn't finish. Nothing is printed on a timeout: a terminated
 * thread may hold stderr's lock. */
#define D9MT_PSO_EXIT_WAIT_NS (5000000000ull)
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
  if (g_exit_trace.lines)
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
  if ((!g_pso_serializer || g_pso_async_flush) && !g_pso_health) {
    exit_archive(g_pso_async_flush ? EXIT_ASYNC : EXIT_DISABLED);
    return;
  }
  atomic_store(&g_pso_exit_tried, true);
  if (!atomic_load(&g_pso_pending) && !g_pso_health) {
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
  pso_archive_setup((id<MTLDevice>)params->handle, desc);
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

static NTSTATUS
_MTL4CommandBuffer_useResidencySet(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  [(id<MTL4CommandBuffer>)params->handle useResidencySet:(id<MTLResidencySet>)params->arg];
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
 *   D9MT_COMMIT_FEEDBACK=0       no handler: commit:count: as before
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
    const char *on = getenv("D9MT_COMMIT_FEEDBACK");
    if (on && !strcmp(on, "0"))
      return;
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
  if (!sample->storage)
    sample->storage = (obj_handle_t)[[NSMutableData alloc] initWithLength:sizeof(struct OverlayTiming)];
  NSMutableData *owner = (NSMutableData *)sample->storage;
  struct OverlayTiming *timing = owner.mutableBytes;
  if (!timing)
    return;
  sample->ms = overlay_span(timing, sample->frame);
  struct OverlayFrame *frame = &timing->frames[sample->frame % 8];
  struct OverlayCommit *commit = overlay_reserve(frame, sample->frame);
  if (commit) {
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
      (void)owner;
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
  if (getenv("D9MT_WSILOG")) {
    static _Atomic unsigned n_commit;
    unsigned k = n_commit++;
    if (k < 24 || (k % 100) == 0)
      fprintf(stderr, "D9MT-WSI[unix] queue_commit #%u count=%lu\n", k, (unsigned long)count);
  }
  MTL4CommitFeedbackHandler handler = commit_feedback_handler();
  if (handler) {
    /* One options object per commit, on purpose: a reused MTL4CommitOptions runs its handlers
     * for its first commit only (measured, not in the SDK), so a shared one would report the
     * session's first commit and stay silent on every later fault. Don't hoist this. */
    MTL4CommitOptions *options = [[MTL4CommitOptions alloc] init];
    [options addFeedbackHandler:handler];
    if (params->timing.ptr)
      overlay_feedback(options, params->timing.ptr);
    [(id<MTL4CommandQueue>)params->queue commit:(const id<MTL4CommandBuffer> _Nonnull *)handles count:count
                                        options:options];
    [options release];
  } else {
    [(id<MTL4CommandQueue>)params->queue commit:(const id<MTL4CommandBuffer> _Nonnull *)handles count:count];
  }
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
_MTL4CommandQueue_waitForEvent(void *obj) {
  struct unixcall_generic_obj_obj_uint64_noret *params = obj;
  [(id<MTL4CommandQueue>)params->handle waitForEvent:(id<MTLEvent>)params->arg0 value:params->arg1];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ArgumentTable_setAddress(void *obj) {
  struct unixcall_mtl4_argtable_setaddress *params = obj;
  [(id<MTL4ArgumentTable>)params->table setAddress:(MTLGPUAddress)params->gpu_address atIndex:(NSUInteger)params->index];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ArgumentTable_setAddressWithStride(void *obj) {
  struct unixcall_mtl4_argtable_setaddress *params = obj;
  [(id<MTL4ArgumentTable>)params->table setAddress:(MTLGPUAddress)params->gpu_address
                                   attributeStride:(NSUInteger)params->stride
                                           atIndex:(NSUInteger)params->index];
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

static NTSTATUS
_MTL4ArgumentTable_initNullBindings(void *obj) {
  const struct unixcall_mtl4_init_null_bindings *p = obj;
  if (!wmt_valid_null_bindings(p))
    return STATUS_UNSUCCESSFUL;

  struct unixcall_mtl4_argtable_setaddress address = { p->table, p->address, 0, 0 };
  if (p->address)
    for (address.index = 0; address.index < p->address_count; address.index++)
      _MTL4ArgumentTable_setAddress(&address);

  const uint64_t *textures = p->textures.ptr;
  struct unixcall_mtl4_argtable_setresource resource = { p->table, 0, 0 };
  for (resource.index = 0; resource.index < p->texture_count; resource.index++) {
    resource.gpu_resource_id = textures[resource.index];
    if (resource.gpu_resource_id)
      _MTL4ArgumentTable_setTexture(&resource);
  }
  resource.gpu_resource_id = p->sampler;
  if (p->sampler)
    for (resource.index = 0; resource.index < p->sampler_count; resource.index++)
      _MTL4ArgumentTable_setSamplerState(&resource);
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSObject_releaseArray(void *obj) {
  const struct unixcall_nsobject_release_array *p = obj;
  const obj_handle_t *objects = p->objects.ptr;
  if (p->count > WMT_RELEASE_CHUNK || !wmt_valid_array(objects, p->count))
    return STATUS_UNSUCCESSFUL;
  for (uint64_t i = 0; i < p->count; i++) {
    NSObject *object = (NSObject *)objects[i];
    if (object)
      _NSObject_release(&object);
  }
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
  if (getenv("D9MT_WSILOG"))
    fprintf(stderr, "D9MT-WSI[unix] renderPass c0tex=%p load=%u clear=(%.2f,%.2f,%.2f,%.2f)\n",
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
_MTL4RenderCommandEncoder_setCullMode(void *obj) {
  struct unixcall_generic_obj_uint64_noret *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->handle setCullMode:(MTLCullMode)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_setFrontFacingWinding(void *obj) {
  struct unixcall_generic_obj_uint64_noret *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->handle setFrontFacingWinding:(MTLWinding)params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_setDepthBias(void *obj) {
  struct unixcall_mtl4_setdepthbias *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->encoder setDepthBias:params->bias
                                                  slopeScale:params->slope_scale
                                                       clamp:params->clamp];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_setBlendColor(void *obj) {
  struct unixcall_mtl4_setblendcolor *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->encoder setBlendColorRed:params->red
                                                          green:params->green
                                                           blue:params->blue
                                                          alpha:params->alpha];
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
_MTL4RenderCommandEncoder_drawIndexedPrimitives(void *obj) {
  struct unixcall_mtl4_draw_indexed *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->encoder drawIndexedPrimitives:(MTLPrimitiveType)params->primitive
                                                           indexCount:(NSUInteger)params->index_count
                                                            indexType:(MTLIndexType)params->index_type
                                                          indexBuffer:(MTLGPUAddress)params->index_buffer
                                                    indexBufferLength:(NSUInteger)params->index_buffer_length
                                                        instanceCount:(NSUInteger)params->instance_count
                                                           baseVertex:(NSInteger)params->base_vertex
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
  if (getenv("D9MT_WSILOG"))
    fprintf(stderr, "D9MT-WSI[unix] copyTexTex enc=%p src=%p dst=%p %lux%lu ENTER\n",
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
  if (getenv("D9MT_WSILOG"))
    fprintf(stderr, "D9MT-WSI[unix] copyTexTex EXIT\n");
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4ComputeCommandEncoder_copyFromTextureToBuffer(void *obj) {
  struct unixcall_mtl4_copy_tex_buf *params = obj;
  MTLOrigin src_origin = { (NSUInteger)params->src_origin.x, (NSUInteger)params->src_origin.y, (NSUInteger)params->src_origin.z };
  MTLSize src_size = { (NSUInteger)params->src_size.width, (NSUInteger)params->src_size.height, (NSUInteger)params->src_size.depth };
  if (getenv("D9MT_WSILOG"))
    fprintf(stderr, "D9MT-WSI[unix] copyTexBuf tex=%p %lux%lu -> buf=%p off=%llu bpr=%llu ENTER\n",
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
  if (getenv("D9MT_WSILOG"))
    fprintf(stderr, "D9MT-WSI[unix] copyTexBuf EXIT\n");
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
      vd.layouts[i].stride = layout->stride;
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
  if (g_pso_async_flush)
    pso_build_gate();
  pthread_rwlock_rdlock(&g_pso_lock);
  params->ret_pso = (obj_handle_t)[(id<MTL4Compiler>)params->compiler newRenderPipelineStateWithDescriptor:descriptor
                                                                                     compilerTaskOptions:g_pso_task_options
                                                                                                   error:&err];
  if (g_pso_health && params->ret_pso)
    pso_probe_archive(descriptor);
  pthread_rwlock_unlock(&g_pso_lock);
  params->ret_error = (obj_handle_t)[err retain];
  if (params->ret_pso)
    pso_note_compiled();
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

static NTSTATUS
_MTLResidencySet_removeAllAllocations(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(id<MTLResidencySet>)params->handle removeAllAllocations];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalDrawable_present(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  static _Atomic unsigned n_pres;
  unsigned k = n_pres++;
  if (k < 16 || (k % 100) == 0)
    D9MT_WSILOG("present #%u drawable=%p", k, (void *)params->handle);
  [(id<MTLDrawable>)params->handle present];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalDrawable_presentAfterMinimumDuration(void *obj) {
  struct unixcall_generic_obj_obj_double_noret *params = obj;
  [(id<MTLDrawable>)params->handle presentAfterMinimumDuration:params->arg1];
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
  if (params->flags & WMT_PRESENT_AT_TIME) {
    if (d9mt_deadline_pending(params->time_s, CACurrentMediaTime()))
      [drawable presentAtTime:params->time_s];
    else
      [drawable present];
  } else if (params->time_s > 0.0)
    [drawable presentAfterMinimumDuration:params->time_s];
  else
    [drawable present];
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
  params->now_s = now_s;
  return STATUS_SUCCESS;
}

/* The window's present-relevant state, read on the main thread (AppKit) and published here;
 * each call returns the last published values and asks the main thread for fresh ones
 * (never a synchronous hop: see MetalLayer_setProps). */
static _Atomic uint32_t g_pinfo_valid, g_pinfo_fullscreen, g_pinfo_pending;
static _Atomic double g_pinfo_max_fps, g_pinfo_min_iv, g_pinfo_max_iv;

@interface D9mtViewPacing : NSObject {
@public
  _Atomic bool pending;
}
@property(atomic) struct WMTViewPresentInfo snapshot;
@end

@implementation D9mtViewPacing
@end

static struct WMTViewPresentInfo
d9mt_read_present_info(NSView *view, bool promotion) {
  NSWindow *win = view.window;
  NSScreen *screen = win.screen;
  return (struct WMTViewPresentInfo){
    .valid = win != nil,
    .fullscreen = (win.styleMask & NSWindowStyleMaskFullScreen) != 0,
    .screen_max_fps = screen ? (double)screen.maximumFramesPerSecond : 0.0,
    .screen_min_interval_s = screen ? (double)screen.minimumRefreshInterval : 0.0,
    .screen_max_interval_s = screen ? (double)screen.maximumRefreshInterval : 0.0,
    .foreground = promotion && win.isKeyWindow && win.isOnActiveSpace && !win.isMiniaturized
               && (win.occlusionState & NSWindowOcclusionStateVisible),
  };
}

static NTSTATUS
_MetalView_presentInfo(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  NSView *view = (NSView *)params->handle;
  struct WMTViewPresentInfo *info = params->arg.ptr;
  const double interval = info->target_interval_s;
  if ((info->promotion || interval > 0.0) && view) {
    static char pacing_key;
    D9mtViewPacing *pacing = objc_getAssociatedObject(view, &pacing_key);
    if (!pacing) {
      pacing = [[[D9mtViewPacing alloc] init] autorelease];
      objc_setAssociatedObject(view, &pacing_key, pacing, OBJC_ASSOCIATION_RETAIN);
    }
    *info = pacing.snapshot;
    if (interval > 0.0)
      info->deadline_s = d9mt_present_deadline(CACurrentMediaTime(), interval, info->valid, info->foreground);
    if (!atomic_exchange(&pacing->pending, true)) {
      dispatch_async(dispatch_get_main_queue(), ^{
        pacing.snapshot = d9mt_read_present_info(view, true);
        atomic_store(&pacing->pending, false);
      });
    }
    return STATUS_SUCCESS;
  }
  info->valid = atomic_load(&g_pinfo_valid);
  info->fullscreen = atomic_load(&g_pinfo_fullscreen);
  info->screen_max_fps = atomic_load(&g_pinfo_max_fps);
  info->screen_min_interval_s = atomic_load(&g_pinfo_min_iv);
  info->screen_max_interval_s = atomic_load(&g_pinfo_max_iv);
  if (view && atomic_exchange(&g_pinfo_pending, 1) == 0) {
    dispatch_async(dispatch_get_main_queue(), ^{
      struct WMTViewPresentInfo next = d9mt_read_present_info(view, false);
      atomic_store(&g_pinfo_fullscreen, next.fullscreen);
      atomic_store(&g_pinfo_max_fps, next.screen_max_fps);
      atomic_store(&g_pinfo_min_iv, next.screen_min_interval_s);
      atomic_store(&g_pinfo_max_iv, next.screen_max_interval_s);
      atomic_store(&g_pinfo_valid, next.valid);
      atomic_store(&g_pinfo_pending, 0);
    });
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4RenderCommandEncoder_setVisibilityResultMode(void *obj) {
  struct unixcall_mtl4_setvisibilitymode *params = obj;
  [(id<MTL4RenderCommandEncoder>)params->encoder setVisibilityResultMode:(MTLVisibilityResultMode)params->mode
                                                                 offset:(NSUInteger)params->offset];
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
    case WMTMtl4RenderCommandBarrier: {
      struct wmtcmd_mtl4_barrier *body = (struct wmtcmd_mtl4_barrier *)next;
      [encoder barrierAfterStages:(MTLStages)body->after_stages
                beforeQueueStages:(MTLStages)body->before_stages
                visibilityOptions:(MTL4VisibilityOptions)body->visibility];
      break;
    }
    }

    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

/* wine threads have no NSAutoreleasePool, so each unix call wraps its own; returned handles must survive the drain (creation calls return +1, getters return objects owned by a longer-lived parent). */
#define D9MT_POOLED(fn) \
  static NTSTATUS fn##_pooled(void *obj) { \
    NTSTATUS status; \
    @autoreleasepool { status = fn(obj); } \
    return status; \
  }
D9MT_POOLED(_CGColorSpace_checkColorSpaceSupported)
D9MT_POOLED(_CacheReader_alloc_init)
D9MT_POOLED(_CacheReader_get)
D9MT_POOLED(_CacheWriter_alloc_init)
D9MT_POOLED(_CacheWriter_set)
D9MT_POOLED(_CreateMetalViewFromHWND)
D9MT_POOLED(_DeveloperHUDProperties_addLabel)
D9MT_POOLED(_DeveloperHUDProperties_instance)
D9MT_POOLED(_DeveloperHUDProperties_remove)
D9MT_POOLED(_DeveloperHUDProperties_updateLabel)
D9MT_POOLED(_DispatchData_alloc_init)
D9MT_POOLED(_MTL4ArgumentTable_initNullBindings)
D9MT_POOLED(_MTL4ArgumentTable_setAddress)
D9MT_POOLED(_MTL4ArgumentTable_setAddressWithStride)
D9MT_POOLED(_MTL4ArgumentTable_setSamplerState)
D9MT_POOLED(_MTL4ArgumentTable_setTexture)
D9MT_POOLED(_MTL4CommandAllocator_reset)
D9MT_POOLED(_MTL4CommandBuffer_beginCommandBuffer)
D9MT_POOLED(_MTL4CommandBuffer_computeCommandEncoder)
D9MT_POOLED(_MTL4CommandBuffer_endCommandBuffer)
D9MT_POOLED(_MTL4CommandBuffer_renderCommandEncoder)
D9MT_POOLED(_MTL4CommandBuffer_useResidencySet)
D9MT_POOLED(_MTL4CommandEncoder_barrier)
D9MT_POOLED(_MTL4CommandQueue_addResidencySet)
D9MT_POOLED(_MTL4CommandQueue_commit)
D9MT_POOLED(_MTL4CommandQueue_removeResidencySet)
D9MT_POOLED(_MTL4CommandQueue_signalDrawable)
D9MT_POOLED(_MTL4CommandQueue_signalEvent)
D9MT_POOLED(_MTL4CommandQueue_waitForDrawable)
D9MT_POOLED(_MTL4CommandQueue_waitForEvent)
D9MT_POOLED(_MTL4Compiler_newRenderPipelineState)
D9MT_POOLED(_MTL4ComputeCommandEncoder_copyFromBufferToBuffer)
D9MT_POOLED(_MTL4ComputeCommandEncoder_copyFromBufferToTexture)
D9MT_POOLED(_MTL4ComputeCommandEncoder_copyFromTextureToBuffer)
D9MT_POOLED(_MTL4ComputeCommandEncoder_copyFromTextureToTexture)
D9MT_POOLED(_MTL4ComputeCommandEncoder_fillBuffer)
D9MT_POOLED(_MTL4ComputeCommandEncoder_generateMipmaps)
D9MT_POOLED(_MTL4RenderCommandEncoder_drawIndexedPrimitives)
D9MT_POOLED(_MTL4RenderCommandEncoder_drawPrimitives)
D9MT_POOLED(_MTL4RenderCommandEncoder_encodeCommands)
D9MT_POOLED(_MTL4RenderCommandEncoder_setArgumentTable)
D9MT_POOLED(_MTL4RenderCommandEncoder_setBlendColor)
D9MT_POOLED(_MTL4RenderCommandEncoder_setCullMode)
D9MT_POOLED(_MTL4RenderCommandEncoder_setDepthBias)
D9MT_POOLED(_MTL4RenderCommandEncoder_setDepthStencilState)
D9MT_POOLED(_MTL4RenderCommandEncoder_setFrontFacingWinding)
D9MT_POOLED(_MTL4RenderCommandEncoder_setRenderPipelineState)
D9MT_POOLED(_MTL4RenderCommandEncoder_setScissorRect)
D9MT_POOLED(_MTL4RenderCommandEncoder_setStencilReferenceValue)
D9MT_POOLED(_MTL4RenderCommandEncoder_setViewport)
D9MT_POOLED(_MTL4RenderCommandEncoder_setVisibilityResultMode)
D9MT_POOLED(_MTLBinaryArchive_serialize)
D9MT_POOLED(_MTLBlitCommandEncoder_encodeCommands)
D9MT_POOLED(_MTLBuffer_didModifyRange)
D9MT_POOLED(_MTLBuffer_newTexture)
D9MT_POOLED(_MTLBuffer_updateContents)
D9MT_POOLED(_MTLCaptureManager_sharedCaptureManager)
D9MT_POOLED(_MTLCaptureManager_startCapture)
D9MT_POOLED(_MTLCaptureManager_stopCapture)
D9MT_POOLED(_MTLCommandBuffer_blitCommandEncoder)
D9MT_POOLED(_MTLCommandBuffer_blitCommandEncoderWithSampleBuffers)
D9MT_POOLED(_MTLCommandBuffer_commit)
D9MT_POOLED(_MTLCommandBuffer_computeCommandEncoder)
D9MT_POOLED(_MTLCommandBuffer_encodeSignalEvent)
D9MT_POOLED(_MTLCommandBuffer_encodeSpatialScale)
D9MT_POOLED(_MTLCommandBuffer_encodeTemporalScale)
D9MT_POOLED(_MTLCommandBuffer_encodeWaitForEvent)
D9MT_POOLED(_MTLCommandBuffer_error)
D9MT_POOLED(_MTLCommandBuffer_logs)
D9MT_POOLED(_MTLCommandBuffer_presentDrawable)
D9MT_POOLED(_MTLCommandBuffer_presentDrawableAfterMinimumDuration)
D9MT_POOLED(_MTLCommandBuffer_property)
D9MT_POOLED(_MTLCommandBuffer_renderCommandEncoder)
D9MT_POOLED(_MTLCommandBuffer_status)
D9MT_POOLED(_MTLCommandBuffer_waitUntilCompleted)
D9MT_POOLED(_MTLCommandEncoder_endEncoding)
D9MT_POOLED(_MTLCommandEncoder_setLabel)
D9MT_POOLED(_MTLCommandQueue_commandBuffer)
D9MT_POOLED(_MTLComputeCommandEncoder_encodeCommands)
D9MT_POOLED(_MTLCopyAllDevices)
D9MT_POOLED(_MTLCounterSampleBuffer_newTimestampBuffer)
D9MT_POOLED(_MTLCounterSampleBuffer_resolveCounterRange)
D9MT_POOLED(_MTLDevice_currentAllocatedSize)
D9MT_POOLED(_MTLDevice_hasUnifiedMemory)
D9MT_POOLED(_MTLDevice_minimumLinearTextureAlignmentForPixelFormat)
D9MT_POOLED(_MTLDevice_name)
D9MT_POOLED(_MTLDevice_newArgumentTable)
D9MT_POOLED(_MTLDevice_newBinaryArchive)
D9MT_POOLED(_MTLDevice_newBuffer)
D9MT_POOLED(_MTLDevice_newCommandAllocator)
D9MT_POOLED(_MTLDevice_newCommandQueue)
D9MT_POOLED(_MTLDevice_newComputePipelineState)
D9MT_POOLED(_MTLDevice_newDepthStencilState)
D9MT_POOLED(_MTLDevice_newEvent)
D9MT_POOLED(_MTLDevice_newFence)
D9MT_POOLED(_MTLDevice_newLibrary)
D9MT_POOLED(_MTLDevice_newMTL4CommandBuffer)
D9MT_POOLED(_MTLDevice_newMTL4CommandQueue)
D9MT_POOLED(_MTLDevice_newMTL4Compiler)
D9MT_POOLED(_MTLDevice_newMeshRenderPipelineState)
D9MT_POOLED(_MTLDevice_newPlacementHeap)
D9MT_POOLED(_MTLDevice_newRenderPipelineState)
D9MT_POOLED(_MTLDevice_newRenderPipelineStateWithVertexDescriptor)
D9MT_POOLED(_MTLDevice_newResidencySet)
D9MT_POOLED(_MTLDevice_newSamplerState)
D9MT_POOLED(_MTLDevice_newSharedEvent)
D9MT_POOLED(_MTLDevice_newSharedEventWithMachPort)
D9MT_POOLED(_MTLDevice_newSharedTexture)
D9MT_POOLED(_MTLDevice_newSpatialScaler)
D9MT_POOLED(_MTLDevice_newTemporalScaler)
D9MT_POOLED(_MTLDevice_newTexture)
D9MT_POOLED(_MTLDevice_newTileRenderPipelineState)
D9MT_POOLED(_MTLDevice_recommendedMaxWorkingSetSize)
D9MT_POOLED(_MTLDevice_registryID)
D9MT_POOLED(_MTLDevice_setShouldMaximizeConcurrentCompilation)
D9MT_POOLED(_MTLDevice_sparseTileSize)
D9MT_POOLED(_MTLDevice_supportsBCTextureCompression)
D9MT_POOLED(_MTLDevice_supportsFXSpatialScaler)
D9MT_POOLED(_MTLDevice_supportsFXTemporalScaler)
D9MT_POOLED(_MTLDevice_newOverlayPipeline)
D9MT_POOLED(_MetalDrawable_overlayScale)
D9MT_POOLED(_MTLDevice_newMTL4SpatialScaler)
D9MT_POOLED(_MTL4CommandBuffer_encodeSpatialScale)
D9MT_POOLED(_MTLDevice_supportsFamily)
D9MT_POOLED(_MTLDevice_supportsPlacementSparse)
D9MT_POOLED(_MTLDevice_supportsTextureSampleCount)
D9MT_POOLED(_MTLDevice_updateSparseTextureMappings)
D9MT_POOLED(_MTLLibrary_newFunction)
D9MT_POOLED(_MTLLibrary_newFunctionWithConstants)
D9MT_POOLED(_MTLLogContainer_enumerate)
D9MT_POOLED(_MTLRenderCommandEncoder_encodeCommands)
D9MT_POOLED(_MTLResidencySet_addAllocation)
D9MT_POOLED(_MTLResidencySet_commit)
D9MT_POOLED(_MTLResidencySet_removeAllAllocations)
D9MT_POOLED(_MTLResidencySet_removeAllocation)
D9MT_POOLED(_MTLResidencySet_requestResidency)
D9MT_POOLED(_MTLSharedEvent_createMachPort)
D9MT_POOLED(_MTLSharedEvent_setWin32EventAtValue)
D9MT_POOLED(_MTLSharedEvent_signalValue)
D9MT_POOLED(_MTLSharedEvent_signaledValue)
D9MT_POOLED(_MTLSharedEvent_waitUntilSignaledValue)
D9MT_POOLED(_MTLTexture_arrayLength)
D9MT_POOLED(_MTLTexture_depth)
D9MT_POOLED(_MTLTexture_height)
D9MT_POOLED(_MTLTexture_mipmapLevelCount)
D9MT_POOLED(_MTLTexture_newTextureView)
D9MT_POOLED(_MTLTexture_pixelFormat)
D9MT_POOLED(_MTLTexture_replaceRegion)
D9MT_POOLED(_MTLTexture_usage)
D9MT_POOLED(_MTLTexture_width)
D9MT_POOLED(_MetalDrawable_present)
D9MT_POOLED(_MetalDrawable_presentAfterMinimumDuration)
D9MT_POOLED(_MetalDrawable_presentTracked)
D9MT_POOLED(_MetalPresentStream_drain)
D9MT_POOLED(_MetalPresentStream_create)
D9MT_POOLED(_MetalPresentStream_release)
D9MT_POOLED(_MetalView_presentInfo)
D9MT_POOLED(_MetalView_visibility)
D9MT_POOLED(_MetalDrawable_texture)
D9MT_POOLED(_MetalLayer_getEDRValue)
D9MT_POOLED(_MetalLayer_getProps)
D9MT_POOLED(_MetalLayer_nextDrawable)
D9MT_POOLED(_MetalLayer_residencySet)
D9MT_POOLED(_MetalLayer_setColorSpace)
D9MT_POOLED(_MetalLayer_setProps)
D9MT_POOLED(_NSArray_count)
D9MT_POOLED(_NSArray_object)
D9MT_POOLED(_NSObject_description)
D9MT_POOLED(_NSString_alloc_init)
D9MT_POOLED(_NSString_getCString)
D9MT_POOLED(_NSString_lengthOfBytesUsingEncoding)
D9MT_POOLED(_NSString_string)
D9MT_POOLED(_ReleaseMetalView)
D9MT_POOLED(_SharedEventListener_create)
D9MT_POOLED(_SharedEventListener_destroy)
D9MT_POOLED(_SharedEventListener_start)
D9MT_POOLED(_WMTApitraceCommandBufferBegin)
D9MT_POOLED(_WMTApitraceCommandBufferCommit)
D9MT_POOLED(_WMTApitracePresentDrawable)
D9MT_POOLED(_WMTApitraceSessionClose)
D9MT_POOLED(_WMTApitraceSessionEnsureOpen)
D9MT_POOLED(_WMTApitraceSessionFlush)
D9MT_POOLED(_WMTApitraceSessionSealCheckpoint)
D9MT_POOLED(_WMTApitraceSetCurrentD3DSequence)
D9MT_POOLED(_WMTBootstrapLookUp)
D9MT_POOLED(_WMTBootstrapRegister)
D9MT_POOLED(_WMTGetDisplayDescription)
D9MT_POOLED(_WMTGetOSVersion)
D9MT_POOLED(_WMTGetPrimaryDisplayId)
D9MT_POOLED(_WMTGetSecondaryDisplayId)
D9MT_POOLED(_WMTQueryDisplaySetting)
D9MT_POOLED(_WMTQueryDisplaySettingForLayer)
D9MT_POOLED(_WMTUpdateDisplaySetting)
D9MT_POOLED(thunk32_AirconvUnsupportedCompile)
D9MT_POOLED(thunk32_AirconvUnsupportedGetArgumentsInfo)
D9MT_POOLED(thunk32_AirconvUnsupportedInitialize)
D9MT_POOLED(thunk32_DXSOCompile)
D9MT_POOLED(thunk32_DXSOGetCompiledBitcode)
D9MT_POOLED(thunk32_DXSOInitialize)
D9MT_POOLED(thunk32_SM50Compile)
D9MT_POOLED(thunk32_SM50CompileGeometryPipelineGeometry)
D9MT_POOLED(thunk32_SM50CompileGeometryPipelineVertex)
D9MT_POOLED(thunk32_SM50CompileTessellationPipelineDomain)
D9MT_POOLED(thunk32_SM50CompileTessellationPipelineHull)
D9MT_POOLED(thunk32_SM50GetArgumentsInfo)
D9MT_POOLED(thunk32_SM50GetCompiledBitcode)
D9MT_POOLED(thunk32_SM50GetErrorMessage)
D9MT_POOLED(thunk32_SM50Initialize)
D9MT_POOLED(thunk_AirconvUnsupportedCompile)
D9MT_POOLED(thunk_AirconvUnsupportedDestroy)
D9MT_POOLED(thunk_AirconvUnsupportedGetArgumentsInfo)
D9MT_POOLED(thunk_AirconvUnsupportedInitialize)
D9MT_POOLED(thunk_D9MTAirCompile)
D9MT_POOLED(thunk_D9MTAirFree)
D9MT_POOLED(thunk_D9MTAirVersion)
D9MT_POOLED(thunk_DXSOCompile)
D9MT_POOLED(thunk_DXSODestroy)
D9MT_POOLED(thunk_DXSODestroyBitcode)
D9MT_POOLED(thunk_DXSOGetCompiledBitcode)
D9MT_POOLED(thunk_DXSOInitialize)
D9MT_POOLED(thunk_SM50Compile)
D9MT_POOLED(thunk_SM50CompileGeometryPipelineGeometry)
D9MT_POOLED(thunk_SM50CompileGeometryPipelineVertex)
D9MT_POOLED(thunk_SM50CompileTessellationPipelineDomain)
D9MT_POOLED(thunk_SM50CompileTessellationPipelineHull)
D9MT_POOLED(thunk_SM50Destroy)
D9MT_POOLED(thunk_SM50DestroyBitcode)
D9MT_POOLED(thunk_SM50FreeError)
D9MT_POOLED(thunk_SM50GetArgumentsInfo)
D9MT_POOLED(thunk_SM50GetCompiledBitcode)
D9MT_POOLED(thunk_SM50GetErrorMessage)
D9MT_POOLED(thunk_SM50Initialize)
#undef D9MT_POOLED

#ifndef DXMT_NO_PRIVATE_API
extern NSString *MTLGetShaderCachePath();
#endif

static NTSTATUS
_WMTSetMetalShaderCachePath_pooled(void *obj) {
  struct unixcall_setmetalcachepath *params = obj;
  params->ret_success = 0;
#ifndef DXMT_NO_PRIVATE_API
  @autoreleasepool {
    if (metal_cache_is_foreign(MTLGetShaderCachePath().UTF8String) || ![NSString stringWithUTF8String:params->path.ptr])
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
#endif
  return STATUS_SUCCESS;
}

const void *__wine_unix_call_funcs[] = {
    &_NSObject_retain,
    &_NSObject_release,
    &_NSArray_object_pooled,
    &_NSArray_count_pooled,
    &_MTLCopyAllDevices_pooled,
    &_MTLDevice_recommendedMaxWorkingSetSize_pooled,
    &_MTLDevice_currentAllocatedSize_pooled,
    &_MTLDevice_name_pooled,
    &_NSString_getCString_pooled,
    &_MTLDevice_newCommandQueue_pooled,
    &_NSAutoreleasePool_alloc_init,
    &_MTLCommandQueue_commandBuffer_pooled,
    &_MTLCommandBuffer_commit_pooled,
    &_MTLCommandBuffer_waitUntilCompleted_pooled,
    &_MTLCommandBuffer_status_pooled,
    &_MTLDevice_newSharedEvent_pooled,
    &_MTLSharedEvent_signaledValue_pooled,
    &_MTLCommandBuffer_encodeSignalEvent_pooled,
    &_MTLDevice_newBuffer_pooled,
    &_MTLDevice_newSamplerState_pooled,
    &_MTLDevice_newDepthStencilState_pooled,
    &_MTLDevice_newTexture_pooled,
    &_MTLBuffer_newTexture_pooled,
    &_MTLTexture_newTextureView_pooled,
    &_MTLDevice_minimumLinearTextureAlignmentForPixelFormat_pooled,
    &_MTLDevice_newLibrary_pooled,
    &_MTLLibrary_newFunction_pooled,
    &_NSString_lengthOfBytesUsingEncoding_pooled,
    &_NSObject_description_pooled,
    &_MTLDevice_newComputePipelineState_pooled,
    &_MTLCommandBuffer_blitCommandEncoder_pooled,
    &_MTLCommandBuffer_computeCommandEncoder_pooled,
    &_MTLCommandBuffer_renderCommandEncoder_pooled,
    &_MTLCommandEncoder_endEncoding_pooled,
    &_MTLDevice_newRenderPipelineState_pooled,
    &_MTLDevice_newMeshRenderPipelineState_pooled,
    &_MTLBlitCommandEncoder_encodeCommands_pooled,
    &_MTLComputeCommandEncoder_encodeCommands_pooled,
    &_MTLRenderCommandEncoder_encodeCommands_pooled,
    &_MTLTexture_pixelFormat_pooled,
    &_MTLTexture_width_pooled,
    &_MTLTexture_height_pooled,
    &_MTLTexture_depth_pooled,
    &_MTLTexture_arrayLength_pooled,
    &_MTLTexture_mipmapLevelCount_pooled,
    &_MTLTexture_replaceRegion_pooled,
    &_MTLBuffer_didModifyRange_pooled,
    &_MTLCommandBuffer_presentDrawable_pooled,
    &_MTLCommandBuffer_presentDrawableAfterMinimumDuration_pooled,
    &_MTLDevice_supportsFamily_pooled,
    &_MTLDevice_supportsBCTextureCompression_pooled,
    &_MTLDevice_supportsTextureSampleCount_pooled,
    &_MTLDevice_hasUnifiedMemory_pooled,
    &_MTLCaptureManager_sharedCaptureManager_pooled,
    &_MTLCaptureManager_startCapture_pooled,
    &_MTLCaptureManager_stopCapture_pooled,
    &_MTLDevice_newTemporalScaler_pooled,
    &_MTLDevice_newSpatialScaler_pooled,
    &_MTLCommandBuffer_encodeTemporalScale_pooled,
    &_MTLCommandBuffer_encodeSpatialScale_pooled,
    &_NSString_string_pooled,
    &_NSString_alloc_init_pooled,
    &_DeveloperHUDProperties_instance_pooled,
    &_DeveloperHUDProperties_addLabel_pooled,
    &_DeveloperHUDProperties_updateLabel_pooled,
    &_DeveloperHUDProperties_remove_pooled,
    &_MetalDrawable_texture_pooled,
    &_MetalLayer_nextDrawable_pooled,
    &_MTLDevice_supportsFXSpatialScaler_pooled,
    &_MTLDevice_supportsFXTemporalScaler_pooled,
    &_MetalLayer_setProps_pooled,
    &_MetalLayer_getProps_pooled,
    &_CreateMetalViewFromHWND_pooled,
    &_ReleaseMetalView_pooled,
    &thunk_SM50Initialize_pooled,
    &thunk_SM50Destroy_pooled,
    &thunk_SM50Compile_pooled,
    &thunk_SM50GetCompiledBitcode_pooled,
    &thunk_SM50DestroyBitcode_pooled,
    &thunk_SM50GetErrorMessage_pooled,
    &thunk_SM50FreeError_pooled,
    &thunk_SM50CompileGeometryPipelineVertex_pooled,
    &thunk_SM50CompileGeometryPipelineGeometry_pooled,
    &_MTLTexture_usage_pooled,
    &thunk_SM50CompileTessellationPipelineHull_pooled,
    &thunk_SM50CompileTessellationPipelineDomain_pooled,
    &_MTLCommandEncoder_setLabel_pooled,
    &_MTLDevice_setShouldMaximizeConcurrentCompilation_pooled,
    &thunk_SM50GetArgumentsInfo_pooled,
    &thunk_AirconvUnsupportedInitialize_pooled,
    &thunk_AirconvUnsupportedDestroy_pooled,
    &thunk_AirconvUnsupportedCompile_pooled,
    &thunk_AirconvUnsupportedGetArgumentsInfo_pooled,
    &_MTLCommandBuffer_error_pooled,
    &_MTLCommandBuffer_logs_pooled,
    &_MTLLogContainer_enumerate_pooled,
    &_CGColorSpace_checkColorSpaceSupported_pooled,
    &_MetalLayer_setColorSpace_pooled,
    &_WMTGetPrimaryDisplayId_pooled,
    &_WMTGetSecondaryDisplayId_pooled,
    &_WMTGetDisplayDescription_pooled,
    &_MetalLayer_getEDRValue_pooled,
    &_MTLLibrary_newFunctionWithConstants_pooled,
    &_WMTQueryDisplaySetting_pooled,
    &_WMTUpdateDisplaySetting_pooled,
    &_WMTQueryDisplaySettingForLayer_pooled,
    &_MTLCommandBuffer_encodeWaitForEvent_pooled,
    &_MTLSharedEvent_signalValue_pooled,
    &_MTLSharedEvent_setWin32EventAtValue_pooled,
    &_MTLDevice_newFence_pooled,
    &_MTLDevice_newEvent_pooled,
    &_MTLBuffer_updateContents_pooled,
    &_SharedEventListener_create_pooled,
    &_SharedEventListener_start_pooled,
    &_SharedEventListener_destroy_pooled,
    &_WMTGetOSVersion_pooled,
    &_MTLDevice_newBinaryArchive_pooled,
    &_MTLBinaryArchive_serialize_pooled,
    &_DispatchData_alloc_init_pooled,
    &_CacheReader_alloc_init_pooled,
    &_CacheReader_get_pooled,
    &_CacheWriter_alloc_init_pooled,
    &_CacheWriter_set_pooled,
    &_WMTSetMetalShaderCachePath_pooled,
    &_MTLDevice_newSharedTexture_pooled,
    &_WMTBootstrapRegister_pooled,
    &_WMTBootstrapLookUp_pooled,
    &_MTLSharedEvent_createMachPort_pooled,
    &_MTLDevice_newSharedEventWithMachPort_pooled,
    &_MTLDevice_registryID_pooled,
    &_MTLSharedEvent_waitUntilSignaledValue_pooled,
    &_MTLCounterSampleBuffer_newTimestampBuffer_pooled,
    &_MTLCounterSampleBuffer_resolveCounterRange_pooled,
    &_MTLCommandBuffer_blitCommandEncoderWithSampleBuffers_pooled,
    &_MTLCommandBuffer_property_pooled,
    &_MTLDevice_newTileRenderPipelineState_pooled,
    /* indices in this and the apitrace/DXSO blocks below are hard-coded by UNIX_CALL in winemetal_thunks.c and unix_dxso_* in airconv_thunks.h; insertions above must move those in lock-step. */
    &_WMTApitraceSessionEnsureOpen_pooled,
    &_WMTApitraceSessionClose_pooled,
    &_WMTApitraceSetCurrentD3DSequence_pooled,
    &_WMTApitraceCommandBufferBegin_pooled,
    &_WMTApitraceCommandBufferCommit_pooled,
    &_WMTApitracePresentDrawable_pooled,
    &_WMTApitraceSessionSealCheckpoint_pooled,
    &_MTLDevice_supportsPlacementSparse_pooled,
    &_MTLDevice_sparseTileSize_pooled,
    &_MTLDevice_newPlacementHeap_pooled,
    &_MTLDevice_updateSparseTextureMappings_pooled,
    &_WMTApitraceSessionFlush_pooled,
    &thunk_DXSOInitialize_pooled,
    &thunk_DXSODestroy_pooled,
    &thunk_DXSOCompile_pooled,
    &thunk_DXSOGetCompiledBitcode_pooled,
    &thunk_DXSODestroyBitcode_pooled,
    &_MTLDevice_newRenderPipelineStateWithVertexDescriptor_pooled,
    &thunk_D9MTAirVersion_pooled,
    &thunk_D9MTAirCompile_pooled,
    &thunk_D9MTAirFree_pooled,
    &_MTLDevice_newMTL4CommandQueue_pooled,
    &_MTLDevice_newCommandAllocator_pooled,
    &_MTLDevice_newMTL4CommandBuffer_pooled,
    &_MTLDevice_newArgumentTable_pooled,
    &_MTLDevice_newMTL4Compiler_pooled,
    &_MTLDevice_newResidencySet_pooled,
    &_MTL4CommandAllocator_reset_pooled,
    &_MTL4CommandBuffer_beginCommandBuffer_pooled,
    &_MTL4CommandBuffer_endCommandBuffer_pooled,
    &_MTL4CommandBuffer_useResidencySet_pooled,
    &_MTL4CommandQueue_commit_pooled,
    &_MTL4CommandQueue_waitForDrawable_pooled,
    &_MTL4CommandQueue_signalDrawable_pooled,
    &_MTL4CommandQueue_signalEvent_pooled,
    &_MTL4CommandQueue_waitForEvent_pooled,
    &_MTL4ArgumentTable_setAddress_pooled,
    &_MTL4ArgumentTable_setAddressWithStride_pooled,
    &_MTL4ArgumentTable_setTexture_pooled,
    &_MTL4ArgumentTable_setSamplerState_pooled,
    &_MTL4CommandBuffer_renderCommandEncoder_pooled,
    &_MTL4RenderCommandEncoder_setArgumentTable_pooled,
    &_MTL4RenderCommandEncoder_setRenderPipelineState_pooled,
    &_MTL4RenderCommandEncoder_setViewport_pooled,
    &_MTL4RenderCommandEncoder_setScissorRect_pooled,
    &_MTL4RenderCommandEncoder_setDepthStencilState_pooled,
    &_MTL4RenderCommandEncoder_setCullMode_pooled,
    &_MTL4RenderCommandEncoder_setFrontFacingWinding_pooled,
    &_MTL4RenderCommandEncoder_setDepthBias_pooled,
    &_MTL4RenderCommandEncoder_setBlendColor_pooled,
    &_MTL4RenderCommandEncoder_setStencilReferenceValue_pooled,
    &_MTL4RenderCommandEncoder_drawPrimitives_pooled,
    &_MTL4RenderCommandEncoder_drawIndexedPrimitives_pooled,
    &_MTL4CommandBuffer_computeCommandEncoder_pooled,
    &_MTL4ComputeCommandEncoder_copyFromBufferToBuffer_pooled,
    &_MTL4ComputeCommandEncoder_copyFromBufferToTexture_pooled,
    &_MTL4ComputeCommandEncoder_copyFromTextureToTexture_pooled,
    &_MTL4ComputeCommandEncoder_copyFromTextureToBuffer_pooled,
    &_MTL4ComputeCommandEncoder_fillBuffer_pooled,
    &_MTL4ComputeCommandEncoder_generateMipmaps_pooled,
    &_MTL4Compiler_newRenderPipelineState_pooled,
    &_MTLResidencySet_addAllocation_pooled,
    &_MTLResidencySet_commit_pooled,
    &_MTLResidencySet_requestResidency_pooled,
    &_MTLResidencySet_removeAllAllocations_pooled,
    &_MetalDrawable_present_pooled,
    &_MTL4RenderCommandEncoder_setVisibilityResultMode_pooled,
    &_MTL4CommandEncoder_barrier_pooled,
    &_MTLResidencySet_removeAllocation_pooled,
    &_MetalLayer_residencySet_pooled,
    &_MTL4CommandQueue_addResidencySet_pooled,
    &_MTL4CommandQueue_removeResidencySet_pooled,
    &_MTL4RenderCommandEncoder_encodeCommands_pooled,
    &_MTLDevice_newMTL4SpatialScaler_pooled,
    &_MTL4CommandBuffer_encodeSpatialScale_pooled,
    &_MetalDrawable_presentAfterMinimumDuration_pooled,
    &_MetalView_visibility_pooled,
    &_MetalDrawable_presentTracked_pooled,
    &_MetalPresentStream_drain_pooled,
    &_MetalView_presentInfo_pooled,
    &_MetalPresentStream_create_pooled,
    &_MetalPresentStream_release_pooled,
    &_D9MT_processDetach,
    &_D9MT_exitTrace,
    &_MTLDevice_newOverlayPipeline_pooled,
    &_MetalDrawable_overlayScale_pooled,
    [unix_mtl4_init_null_bindings] = &_MTL4ArgumentTable_initNullBindings_pooled,
    [unix_nsobject_release_array] = &_NSObject_releaseArray,

};

#ifndef DXMT_NATIVE
const void *__wine_unix_call_wow64_funcs[] = {
    &_NSObject_retain,
    &_NSObject_release,
    &_NSArray_object_pooled,
    &_NSArray_count_pooled,
    &_MTLCopyAllDevices_pooled,
    &_MTLDevice_recommendedMaxWorkingSetSize_pooled,
    &_MTLDevice_currentAllocatedSize_pooled,
    &_MTLDevice_name_pooled,
    &_NSString_getCString_pooled,
    &_MTLDevice_newCommandQueue_pooled,
    &_NSAutoreleasePool_alloc_init,
    &_MTLCommandQueue_commandBuffer_pooled,
    &_MTLCommandBuffer_commit_pooled,
    &_MTLCommandBuffer_waitUntilCompleted_pooled,
    &_MTLCommandBuffer_status_pooled,
    &_MTLDevice_newSharedEvent_pooled,
    &_MTLSharedEvent_signaledValue_pooled,
    &_MTLCommandBuffer_encodeSignalEvent_pooled,
    &_MTLDevice_newBuffer_pooled,
    &_MTLDevice_newSamplerState_pooled,
    &_MTLDevice_newDepthStencilState_pooled,
    &_MTLDevice_newTexture_pooled,
    &_MTLBuffer_newTexture_pooled,
    &_MTLTexture_newTextureView_pooled,
    &_MTLDevice_minimumLinearTextureAlignmentForPixelFormat_pooled,
    &_MTLDevice_newLibrary_pooled,
    &_MTLLibrary_newFunction_pooled,
    &_NSString_lengthOfBytesUsingEncoding_pooled,
    &_NSObject_description_pooled,
    &_MTLDevice_newComputePipelineState_pooled,
    &_MTLCommandBuffer_blitCommandEncoder_pooled,
    &_MTLCommandBuffer_computeCommandEncoder_pooled,
    &_MTLCommandBuffer_renderCommandEncoder_pooled,
    &_MTLCommandEncoder_endEncoding_pooled,
    &_MTLDevice_newRenderPipelineState_pooled,
    &_MTLDevice_newMeshRenderPipelineState_pooled,
    &_MTLBlitCommandEncoder_encodeCommands_pooled,
    &_MTLComputeCommandEncoder_encodeCommands_pooled,
    &_MTLRenderCommandEncoder_encodeCommands_pooled,
    &_MTLTexture_pixelFormat_pooled,
    &_MTLTexture_width_pooled,
    &_MTLTexture_height_pooled,
    &_MTLTexture_depth_pooled,
    &_MTLTexture_arrayLength_pooled,
    &_MTLTexture_mipmapLevelCount_pooled,
    &_MTLTexture_replaceRegion_pooled,
    &_MTLBuffer_didModifyRange_pooled,
    &_MTLCommandBuffer_presentDrawable_pooled,
    &_MTLCommandBuffer_presentDrawableAfterMinimumDuration_pooled,
    &_MTLDevice_supportsFamily_pooled,
    &_MTLDevice_supportsBCTextureCompression_pooled,
    &_MTLDevice_supportsTextureSampleCount_pooled,
    &_MTLDevice_hasUnifiedMemory_pooled,
    &_MTLCaptureManager_sharedCaptureManager_pooled,
    &_MTLCaptureManager_startCapture_pooled,
    &_MTLCaptureManager_stopCapture_pooled,
    &_MTLDevice_newTemporalScaler_pooled,
    &_MTLDevice_newSpatialScaler_pooled,
    &_MTLCommandBuffer_encodeTemporalScale_pooled,
    &_MTLCommandBuffer_encodeSpatialScale_pooled,
    &_NSString_string_pooled,
    &_NSString_alloc_init_pooled,
    &_DeveloperHUDProperties_instance_pooled,
    &_DeveloperHUDProperties_addLabel_pooled,
    &_DeveloperHUDProperties_updateLabel_pooled,
    &_DeveloperHUDProperties_remove_pooled,
    &_MetalDrawable_texture_pooled,
    &_MetalLayer_nextDrawable_pooled,
    &_MTLDevice_supportsFXSpatialScaler_pooled,
    &_MTLDevice_supportsFXTemporalScaler_pooled,
    &_MetalLayer_setProps_pooled,
    &_MetalLayer_getProps_pooled,
    &_CreateMetalViewFromHWND_pooled,
    &_ReleaseMetalView_pooled,
    &thunk32_SM50Initialize_pooled,
    &thunk_SM50Destroy_pooled,
    &thunk32_SM50Compile_pooled,
    &thunk32_SM50GetCompiledBitcode_pooled,
    &thunk_SM50DestroyBitcode_pooled,
    &thunk32_SM50GetErrorMessage_pooled,
    &thunk_SM50FreeError_pooled,
    &thunk32_SM50CompileGeometryPipelineVertex_pooled,
    &thunk32_SM50CompileGeometryPipelineGeometry_pooled,
    &_MTLTexture_usage_pooled,
    &thunk32_SM50CompileTessellationPipelineHull_pooled,
    &thunk32_SM50CompileTessellationPipelineDomain_pooled,
    &_MTLCommandEncoder_setLabel_pooled,
    &_MTLDevice_setShouldMaximizeConcurrentCompilation_pooled,
    &thunk32_SM50GetArgumentsInfo_pooled,
    &thunk32_AirconvUnsupportedInitialize_pooled,
    &thunk_AirconvUnsupportedDestroy_pooled,
    &thunk32_AirconvUnsupportedCompile_pooled,
    &thunk32_AirconvUnsupportedGetArgumentsInfo_pooled,
    &_MTLCommandBuffer_error_pooled,
    &_MTLCommandBuffer_logs_pooled,
    &_MTLLogContainer_enumerate_pooled,
    &_CGColorSpace_checkColorSpaceSupported_pooled,
    &_MetalLayer_setColorSpace_pooled,
    &_WMTGetPrimaryDisplayId_pooled,
    &_WMTGetSecondaryDisplayId_pooled,
    &_WMTGetDisplayDescription_pooled,
    &_MetalLayer_getEDRValue_pooled,
    &_MTLLibrary_newFunctionWithConstants_pooled,
    &_WMTQueryDisplaySetting_pooled,
    &_WMTUpdateDisplaySetting_pooled,
    &_WMTQueryDisplaySettingForLayer_pooled,
    &_MTLCommandBuffer_encodeWaitForEvent_pooled,
    &_MTLSharedEvent_signalValue_pooled,
    &_MTLSharedEvent_setWin32EventAtValue_pooled,
    &_MTLDevice_newFence_pooled,
    &_MTLDevice_newEvent_pooled,
    &_MTLBuffer_updateContents_pooled,
    &_SharedEventListener_create_pooled,
    &_SharedEventListener_start_pooled,
    &_SharedEventListener_destroy_pooled,
    &_WMTGetOSVersion_pooled,
    &_MTLDevice_newBinaryArchive_pooled,
    &_MTLBinaryArchive_serialize_pooled,
    &_DispatchData_alloc_init_pooled,
    &_CacheReader_alloc_init_pooled,
    &_CacheReader_get_pooled,
    &_CacheWriter_alloc_init_pooled,
    &_CacheWriter_set_pooled,
    &_WMTSetMetalShaderCachePath_pooled,
    &_MTLDevice_newSharedTexture_pooled,
    &_WMTBootstrapRegister_pooled,
    &_WMTBootstrapLookUp_pooled,
    &_MTLSharedEvent_createMachPort_pooled,
    &_MTLDevice_newSharedEventWithMachPort_pooled,
    &_MTLDevice_registryID_pooled,
    &_MTLSharedEvent_waitUntilSignaledValue_pooled,
    &_MTLCounterSampleBuffer_newTimestampBuffer_pooled,
    &_MTLCounterSampleBuffer_resolveCounterRange_pooled,
    &_MTLCommandBuffer_blitCommandEncoderWithSampleBuffers_pooled,
    &_MTLCommandBuffer_property_pooled,
    &_MTLDevice_newTileRenderPipelineState_pooled,
    /* this array must stay index-lock-step with __wine_unix_call_funcs above and unix_dxso_* in airconv_thunks.h. */
    &_WMTApitraceSessionEnsureOpen_pooled,
    &_WMTApitraceSessionClose_pooled,
    &_WMTApitraceSetCurrentD3DSequence_pooled,
    &_WMTApitraceCommandBufferBegin_pooled,
    &_WMTApitraceCommandBufferCommit_pooled,
    &_WMTApitracePresentDrawable_pooled,
    &_WMTApitraceSessionSealCheckpoint_pooled,
    &_MTLDevice_supportsPlacementSparse_pooled,
    &_MTLDevice_sparseTileSize_pooled,
    &_MTLDevice_newPlacementHeap_pooled,
    &_MTLDevice_updateSparseTextureMappings_pooled,
    &_WMTApitraceSessionFlush_pooled,
    &thunk32_DXSOInitialize_pooled,
    /* dxso_destroy_params and dxso_destroy_bitcode_params are sm50_ptr64_t-only, so the 64-bit thunk is byte-compatible here: no thunk32 needed. */
    &thunk_DXSODestroy_pooled,
    &thunk32_DXSOCompile_pooled,
    &thunk32_DXSOGetCompiledBitcode_pooled,
    &thunk_DXSODestroyBitcode_pooled,
    &_MTLDevice_newRenderPipelineStateWithVertexDescriptor_pooled,
    &thunk_D9MTAirVersion_pooled,
    &thunk_D9MTAirCompile_pooled,
    &thunk_D9MTAirFree_pooled,
    &_MTLDevice_newMTL4CommandQueue_pooled,
    &_MTLDevice_newCommandAllocator_pooled,
    &_MTLDevice_newMTL4CommandBuffer_pooled,
    &_MTLDevice_newArgumentTable_pooled,
    &_MTLDevice_newMTL4Compiler_pooled,
    &_MTLDevice_newResidencySet_pooled,
    &_MTL4CommandAllocator_reset_pooled,
    &_MTL4CommandBuffer_beginCommandBuffer_pooled,
    &_MTL4CommandBuffer_endCommandBuffer_pooled,
    &_MTL4CommandBuffer_useResidencySet_pooled,
    &_MTL4CommandQueue_commit_pooled,
    &_MTL4CommandQueue_waitForDrawable_pooled,
    &_MTL4CommandQueue_signalDrawable_pooled,
    &_MTL4CommandQueue_signalEvent_pooled,
    &_MTL4CommandQueue_waitForEvent_pooled,
    &_MTL4ArgumentTable_setAddress_pooled,
    &_MTL4ArgumentTable_setAddressWithStride_pooled,
    &_MTL4ArgumentTable_setTexture_pooled,
    &_MTL4ArgumentTable_setSamplerState_pooled,
    &_MTL4CommandBuffer_renderCommandEncoder_pooled,
    &_MTL4RenderCommandEncoder_setArgumentTable_pooled,
    &_MTL4RenderCommandEncoder_setRenderPipelineState_pooled,
    &_MTL4RenderCommandEncoder_setViewport_pooled,
    &_MTL4RenderCommandEncoder_setScissorRect_pooled,
    &_MTL4RenderCommandEncoder_setDepthStencilState_pooled,
    &_MTL4RenderCommandEncoder_setCullMode_pooled,
    &_MTL4RenderCommandEncoder_setFrontFacingWinding_pooled,
    &_MTL4RenderCommandEncoder_setDepthBias_pooled,
    &_MTL4RenderCommandEncoder_setBlendColor_pooled,
    &_MTL4RenderCommandEncoder_setStencilReferenceValue_pooled,
    &_MTL4RenderCommandEncoder_drawPrimitives_pooled,
    &_MTL4RenderCommandEncoder_drawIndexedPrimitives_pooled,
    &_MTL4CommandBuffer_computeCommandEncoder_pooled,
    &_MTL4ComputeCommandEncoder_copyFromBufferToBuffer_pooled,
    &_MTL4ComputeCommandEncoder_copyFromBufferToTexture_pooled,
    &_MTL4ComputeCommandEncoder_copyFromTextureToTexture_pooled,
    &_MTL4ComputeCommandEncoder_copyFromTextureToBuffer_pooled,
    &_MTL4ComputeCommandEncoder_fillBuffer_pooled,
    &_MTL4ComputeCommandEncoder_generateMipmaps_pooled,
    &_MTL4Compiler_newRenderPipelineState_pooled,
    &_MTLResidencySet_addAllocation_pooled,
    &_MTLResidencySet_commit_pooled,
    &_MTLResidencySet_requestResidency_pooled,
    &_MTLResidencySet_removeAllAllocations_pooled,
    &_MetalDrawable_present_pooled,
    &_MTL4RenderCommandEncoder_setVisibilityResultMode_pooled,
    &_MTL4CommandEncoder_barrier_pooled,
    &_MTLResidencySet_removeAllocation_pooled,
    &_MetalLayer_residencySet_pooled,
    &_MTL4CommandQueue_addResidencySet_pooled,
    &_MTL4CommandQueue_removeResidencySet_pooled,
    &_MTL4RenderCommandEncoder_encodeCommands_pooled,
    &_MTLDevice_newMTL4SpatialScaler_pooled,
    &_MTL4CommandBuffer_encodeSpatialScale_pooled,
    &_MetalDrawable_presentAfterMinimumDuration_pooled,
    &_MetalView_visibility_pooled,
    &_MetalDrawable_presentTracked_pooled,
    &_MetalPresentStream_drain_pooled,
    &_MetalView_presentInfo_pooled,
    &_MetalPresentStream_create_pooled,
    &_MetalPresentStream_release_pooled,
    &_D9MT_processDetach,
    &_D9MT_exitTrace,
    &_MTLDevice_newOverlayPipeline_pooled,
    &_MetalDrawable_overlayScale_pooled,
    [unix_mtl4_init_null_bindings] = &_MTL4ArgumentTable_initNullBindings_pooled,
    [unix_nsobject_release_array] = &_NSObject_releaseArray,

};
#endif
