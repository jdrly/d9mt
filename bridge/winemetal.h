/*
 * Derived from DXMT src/winemetal/winemetal.h (https://github.com/3Shain/dxmt)
 * Copyright (c) 2023-2026 Feifan He for CodeWeavers
 * SPDX-License-Identifier: LGPL-2.1-or-later (see bridge/LICENSE, bridge/COPYING.LIB)
 *
 * Changed for d9mt by:
 *   neo773 (d9mt-v2), 2026-07 to 2026-08
 *   Jan Drlý and contributors (d9mt), 2026-10
 * The changes are listed in bridge/UPSTREAM; the git history has each one with its date.
 */

#ifndef _WINEMETAL_H
#define _WINEMETAL_H

#ifdef __cplusplus
#include <cstdint>
#include <cassert>
#define STATIC_ASSERT(x) static_assert(x)
#else
#include <stdint.h>
#include <stdbool.h>
#define STATIC_ASSERT(x)
#endif

#ifdef _WIN32
#define WINEMETAL_IMPORT __declspec(dllimport)
#else
#define WINEMETAL_IMPORT
#endif

#ifndef WINEMETAL_API
#ifdef __cplusplus
#define WINEMETAL_API extern "C" WINEMETAL_IMPORT
#else
#define WINEMETAL_API WINEMETAL_IMPORT
#endif
#endif

typedef uint64_t obj_handle_t;

#define NULL_OBJECT_HANDLE 0

#ifndef _MACH_PORT_T
typedef uint32_t mach_port_t;
#endif

typedef void (*D9MTExitSink)(const char*);
WINEMETAL_API D9MTExitSink D9MT_getExitTrace(void);

WINEMETAL_API void NSObject_retain(obj_handle_t obj);

WINEMETAL_API void NSObject_release(obj_handle_t obj);

WINEMETAL_API obj_handle_t NSArray_object(obj_handle_t array, uint64_t index);

WINEMETAL_API uint64_t NSArray_count(obj_handle_t array);

WINEMETAL_API obj_handle_t WMTCopyAllDevices();

enum WMTStringEncoding : uint64_t {
  WMTASCIIStringEncoding = 1,
  WMTNEXTSTEPStringEncoding = 2,
  WMTJapaneseEUCStringEncoding = 3,
  WMTUTF8StringEncoding = 4,
  WMTWMTISOLatin1StringEncoding = 5,
  SymbolStringEncoding = 6,
  WMTNonLossyASCIIStringEncoding = 7,
  WMTShiftJISStringEncoding = 8,
  WMTISOLatin2StringEncoding = 9,
  WMTUnicodeStringEncoding = 10,
  WMTWindowsCP1251StringEncoding = 11,
  WMTWindowsCP1252StringEncoding = 12,
  WMTWindowsCP1253StringEncoding = 13,
  WMTWindowsCP1254StringEncoding = 14,
  WMTWindowsCP1250StringEncoding = 15,
  WMTISO2022JPStringEncoding = 21,
  WMTMacOSRomanStringEncoding = 30,

  WMTUTF16StringEncoding = WMTUnicodeStringEncoding,

  WMTUTF16BigEndianStringEncoding = 0x90000100,
  WMTUTF16LittleEndianStringEncoding = 0x94000100,

  WMTUTF32StringEncoding = 0x8c000100,
  WMTUTF32BigEndianStringEncoding = 0x98000100,
  WMTUTF32LittleEndianStringEncoding = 0x9c000100
};

WINEMETAL_API uint64_t MTLDevice_recommendedMaxWorkingSetSize(obj_handle_t device);

WINEMETAL_API uint64_t MTLDevice_currentAllocatedSize(obj_handle_t device);

WINEMETAL_API obj_handle_t MTLDevice_name(obj_handle_t device);

WINEMETAL_API uint32_t NSString_getCString(obj_handle_t str, char *buffer, uint64_t maxLength, enum WMTStringEncoding encoding);

WINEMETAL_API obj_handle_t MTLDevice_newSharedEvent(obj_handle_t device);

WINEMETAL_API uint64_t MTLSharedEvent_signaledValue(obj_handle_t event);

enum WMTResourceOptions : uint64_t {
  WMTResourceCPUCacheModeDefaultCache = 0,
  WMTResourceCPUCacheModeWriteCombined = 1,
  WMTResourceStorageModeShared = 0,
  WMTResourceStorageModeManaged = 16,
  WMTResourceStorageModePrivate = 32,
  WMTResourceStorageModeMemoryless = 48,
  WMTResourceHazardTrackingModeDefault = 0,
  WMTResourceHazardTrackingModeUntracked = 256,
  WMTResourceHazardTrackingModeTracked = 512,
  WMTResourceOptionCPUCacheModeDefault = 0,
  WMTResourceOptionCPUCacheModeWriteCombined = 1,
};

struct WMTMemoryPointer {
  void *ptr;
#if defined(__i386__)
  uint32_t high_part;
#endif

#ifdef __cplusplus
  void
  set(void *p) {
#if defined(__i386__)
    high_part = 0;
#endif
    ptr = p;
  }

  void *
  get() {
#if defined(__i386__)
    assert(!high_part && "inaccessible 64-bit pointer");
#endif
    return ptr;
  }

  void *
  get_accessible_or_null() {
#if defined(__i386__)
    if (high_part)
      return nullptr;
#endif
    return ptr;
  }
#endif
};

struct WMTConstMemoryPointer {
  const void *ptr;
#if defined(__i386__)
  uint32_t high_part;
#endif

#ifdef __cplusplus
  void
  set(const void *p) {
#if defined(__i386__)
    high_part = 0;
#endif
    ptr = p;
  }

  const void *
  get() {
#if defined(__i386__)
    assert(!high_part && "inaccessible 64-bit pointer");
#endif
    return ptr;
  }
#endif
};

#if defined(__i386__)
#define WMT_MEMPTR_SET(obj, value)                                                                                     \
  obj.high_part = 0;                                                                                                   \
  obj.ptr = value
#else
#define WMT_MEMPTR_SET(obj, value) obj.ptr = value
#endif

STATIC_ASSERT(sizeof(WMTMemoryPointer) == 8);
STATIC_ASSERT(sizeof(WMTConstMemoryPointer) == 8);

struct WMTBufferInfo {
  uint64_t length;
  enum WMTResourceOptions options;
  struct WMTMemoryPointer memory;
  uint64_t gpu_address;
};

STATIC_ASSERT(sizeof(WMTBufferInfo) == 32);

WINEMETAL_API obj_handle_t MTLDevice_newBuffer(obj_handle_t device, struct WMTBufferInfo *info);

enum WMTSamplerBorderColor : uint8_t {
  WMTSamplerBorderColorTransparentBlack = 0,
  WMTSamplerBorderColorOpaqueBlack = 1,
  WMTSamplerBorderColorOpaqueWhite = 2,
};

enum WMTSamplerAddressMode : uint8_t {
  WMTSamplerAddressModeClampToEdge = 0,
  WMTSamplerAddressModeMirrorClampToEdge = 1,
  WMTSamplerAddressModeRepeat = 2,
  WMTSamplerAddressModeMirrorRepeat = 3,
  WMTSamplerAddressModeClampToZero = 4,
  WMTSamplerAddressModeClampToBorderColor = 5,
};

enum WMTSamplerMipFilter : uint8_t {
  WMTSamplerMipFilterNotMipmapped = 0,
  WMTSamplerMipFilterNearest = 1,
  WMTSamplerMipFilterLinear = 2,
};

enum WMTSamplerMinMagFilter : uint8_t {
  WMTSamplerMinMagFilterNearest = 0,
  WMTSamplerMinMagFilterLinear = 1,
};

enum WMTCompareFunction : uint8_t {
  WMTCompareFunctionNever = 0,
  WMTCompareFunctionLess = 1,
  WMTCompareFunctionEqual = 2,
  WMTCompareFunctionLessEqual = 3,
  WMTCompareFunctionGreater = 4,
  WMTCompareFunctionNotEqual = 5,
  WMTCompareFunctionGreaterEqual = 6,
  WMTCompareFunctionAlways = 7,
};

struct WMTSamplerInfo {
  enum WMTSamplerMinMagFilter min_filter;
  enum WMTSamplerMinMagFilter mag_filter;
  enum WMTSamplerMipFilter mip_filter;
  enum WMTSamplerAddressMode r_address_mode;
  enum WMTSamplerAddressMode s_address_mode;
  enum WMTSamplerAddressMode t_address_mode;
  enum WMTSamplerBorderColor border_color;
  enum WMTCompareFunction compare_function;
  float lod_min_clamp;
  float lod_max_clamp;
  uint32_t max_anisotroy;
  bool normalized_coords;
  bool lod_average;
  bool support_argument_buffers;
  uint64_t gpu_resource_id;
  /* MTLSamplerDescriptor.lodBias, set only when non-zero. The driver sends 0 on GPUs before
     Apple10, which have no sampler LOD bias (driver/backend/mtl_sampler_bias.h). */
  float lod_bias;
  uint32_t padding;
};

STATIC_ASSERT(sizeof(WMTSamplerInfo) == 40);

WINEMETAL_API obj_handle_t MTLDevice_newSamplerState(obj_handle_t device, struct WMTSamplerInfo *info);

enum WMTStencilOperation : uint8_t {
  WMTStencilOperationKeep = 0,
  WMTStencilOperationZero = 1,
  WMTStencilOperationReplace = 2,
  WMTStencilOperationIncrementClamp = 3,
  WMTStencilOperationDecrementClamp = 4,
  WMTStencilOperationInvert = 5,
  WMTStencilOperationIncrementWrap = 6,
  WMTStencilOperationDecrementWrap = 7,
};

struct WMTStencilInfo {
  bool enabled;
  enum WMTStencilOperation depth_stencil_pass_op;
  enum WMTStencilOperation stencil_fail_op;
  enum WMTStencilOperation depth_fail_op;
  enum WMTCompareFunction stencil_compare_function;
  uint8_t write_mask;
  uint8_t read_mask;
};

struct WMTDepthStencilInfo {
  enum WMTCompareFunction depth_compare_function;
  bool depth_write_enabled;
  struct WMTStencilInfo front_stencil;
  struct WMTStencilInfo back_stencil;
};

WINEMETAL_API obj_handle_t MTLDevice_newDepthStencilState(obj_handle_t device, const struct WMTDepthStencilInfo *info);

enum WMTPixelFormat : uint32_t {
  WMTPixelFormatInvalid = 0,
  WMTPixelFormatA8Unorm = 1,
  WMTPixelFormatR8Unorm = 10,
  WMTPixelFormatR8Unorm_sRGB = 11,
  WMTPixelFormatR8Snorm = 12,
  WMTPixelFormatR8Uint = 13,
  WMTPixelFormatR8Sint = 14,
  WMTPixelFormatR16Unorm = 20,
  WMTPixelFormatR16Snorm = 22,
  WMTPixelFormatR16Uint = 23,
  WMTPixelFormatR16Sint = 24,
  WMTPixelFormatR16Float = 25,
  WMTPixelFormatRG8Unorm = 30,
  WMTPixelFormatRG8Unorm_sRGB = 31,
  WMTPixelFormatRG8Snorm = 32,
  WMTPixelFormatRG8Uint = 33,
  WMTPixelFormatRG8Sint = 34,
  WMTPixelFormatB5G6R5Unorm = 40,
  WMTPixelFormatA1BGR5Unorm = 41,
  WMTPixelFormatABGR4Unorm = 42,
  WMTPixelFormatBGR5A1Unorm = 43,
  WMTPixelFormatR32Uint = 53,
  WMTPixelFormatR32Sint = 54,
  WMTPixelFormatR32Float = 55,
  WMTPixelFormatRG16Unorm = 60,
  WMTPixelFormatRG16Snorm = 62,
  WMTPixelFormatRG16Uint = 63,
  WMTPixelFormatRG16Sint = 64,
  WMTPixelFormatRG16Float = 65,
  WMTPixelFormatRGBA8Unorm = 70,
  WMTPixelFormatRGBA8Unorm_sRGB = 71,
  WMTPixelFormatRGBA8Snorm = 72,
  WMTPixelFormatRGBA8Uint = 73,
  WMTPixelFormatRGBA8Sint = 74,
  WMTPixelFormatBGRA8Unorm = 80,
  WMTPixelFormatBGRA8Unorm_sRGB = 81,
  WMTPixelFormatRGB10A2Unorm = 90,
  WMTPixelFormatRGB10A2Uint = 91,
  WMTPixelFormatRG11B10Float = 92,
  WMTPixelFormatRGB9E5Float = 93,
  WMTPixelFormatBGR10A2Unorm = 94,
  WMTPixelFormatBGR10_XR = 554,
  WMTPixelFormatBGR10_XR_sRGB = 555,
  WMTPixelFormatRG32Uint = 103,
  WMTPixelFormatRG32Sint = 104,
  WMTPixelFormatRG32Float = 105,
  WMTPixelFormatRGBA16Unorm = 110,
  WMTPixelFormatRGBA16Snorm = 112,
  WMTPixelFormatRGBA16Uint = 113,
  WMTPixelFormatRGBA16Sint = 114,
  WMTPixelFormatRGBA16Float = 115,
  WMTPixelFormatBGRA10_XR = 552,
  WMTPixelFormatBGRA10_XR_sRGB = 553,
  WMTPixelFormatRGBA32Uint = 123,
  WMTPixelFormatRGBA32Sint = 124,
  WMTPixelFormatRGBA32Float = 125,
  WMTPixelFormatBC1_RGBA = 130,
  WMTPixelFormatBC1_RGBA_sRGB = 131,
  WMTPixelFormatBC2_RGBA = 132,
  WMTPixelFormatBC2_RGBA_sRGB = 133,
  WMTPixelFormatBC3_RGBA = 134,
  WMTPixelFormatBC3_RGBA_sRGB = 135,
  WMTPixelFormatBC4_RUnorm = 140,
  WMTPixelFormatBC4_RSnorm = 141,
  WMTPixelFormatBC5_RGUnorm = 142,
  WMTPixelFormatBC5_RGSnorm = 143,
  WMTPixelFormatBC6H_RGBFloat = 150,
  WMTPixelFormatBC6H_RGBUfloat = 151,
  WMTPixelFormatBC7_RGBAUnorm = 152,
  WMTPixelFormatBC7_RGBAUnorm_sRGB = 153,
  WMTPixelFormatPVRTC_RGB_2BPP = 160,
  WMTPixelFormatPVRTC_RGB_2BPP_sRGB = 161,
  WMTPixelFormatPVRTC_RGB_4BPP = 162,
  WMTPixelFormatPVRTC_RGB_4BPP_sRGB = 163,
  WMTPixelFormatPVRTC_RGBA_2BPP = 164,
  WMTPixelFormatPVRTC_RGBA_2BPP_sRGB = 165,
  WMTPixelFormatPVRTC_RGBA_4BPP = 166,
  WMTPixelFormatPVRTC_RGBA_4BPP_sRGB = 167,
  WMTPixelFormatEAC_R11Unorm = 170,
  WMTPixelFormatEAC_R11Snorm = 172,
  WMTPixelFormatEAC_RG11Unorm = 174,
  WMTPixelFormatEAC_RG11Snorm = 176,
  WMTPixelFormatEAC_RGBA8 = 178,
  WMTPixelFormatEAC_RGBA8_sRGB = 179,
  WMTPixelFormatETC2_RGB8 = 180,
  WMTPixelFormatETC2_RGB8_sRGB = 181,
  WMTPixelFormatETC2_RGB8A1 = 182,
  WMTPixelFormatETC2_RGB8A1_sRGB = 183,
  WMTPixelFormatASTC_4x4_sRGB = 186,
  WMTPixelFormatASTC_5x4_sRGB = 187,
  WMTPixelFormatASTC_5x5_sRGB = 188,
  WMTPixelFormatASTC_6x5_sRGB = 189,
  WMTPixelFormatASTC_6x6_sRGB = 190,
  WMTPixelFormatASTC_8x5_sRGB = 192,
  WMTPixelFormatASTC_8x6_sRGB = 193,
  WMTPixelFormatASTC_8x8_sRGB = 194,
  WMTPixelFormatASTC_10x5_sRGB = 195,
  WMTPixelFormatASTC_10x6_sRGB = 196,
  WMTPixelFormatASTC_10x8_sRGB = 197,
  WMTPixelFormatASTC_10x10_sRGB = 198,
  WMTPixelFormatASTC_12x10_sRGB = 199,
  WMTPixelFormatASTC_12x12_sRGB = 200,
  WMTPixelFormatASTC_4x4_LDR = 204,
  WMTPixelFormatASTC_5x4_LDR = 205,
  WMTPixelFormatASTC_5x5_LDR = 206,
  WMTPixelFormatASTC_6x5_LDR = 207,
  WMTPixelFormatASTC_6x6_LDR = 208,
  WMTPixelFormatASTC_8x5_LDR = 210,
  WMTPixelFormatASTC_8x6_LDR = 211,
  WMTPixelFormatASTC_8x8_LDR = 212,
  WMTPixelFormatASTC_10x5_LDR = 213,
  WMTPixelFormatASTC_10x6_LDR = 214,
  WMTPixelFormatASTC_10x8_LDR = 215,
  WMTPixelFormatASTC_10x10_LDR = 216,
  WMTPixelFormatASTC_12x10_LDR = 217,
  WMTPixelFormatASTC_12x12_LDR = 218,
  WMTPixelFormatASTC_4x4_HDR = 222,
  WMTPixelFormatASTC_5x4_HDR = 223,
  WMTPixelFormatASTC_5x5_HDR = 224,
  WMTPixelFormatASTC_6x5_HDR = 225,
  WMTPixelFormatASTC_6x6_HDR = 226,
  WMTPixelFormatASTC_8x5_HDR = 228,
  WMTPixelFormatASTC_8x6_HDR = 229,
  WMTPixelFormatASTC_8x8_HDR = 230,
  WMTPixelFormatASTC_10x5_HDR = 231,
  WMTPixelFormatASTC_10x6_HDR = 232,
  WMTPixelFormatASTC_10x8_HDR = 233,
  WMTPixelFormatASTC_10x10_HDR = 234,
  WMTPixelFormatASTC_12x10_HDR = 235,
  WMTPixelFormatASTC_12x12_HDR = 236,
  WMTPixelFormatGBGR422 = 240,
  WMTPixelFormatBGRG422 = 241,
  WMTPixelFormatDepth16Unorm = 250,
  WMTPixelFormatDepth32Float = 252,
  WMTPixelFormatStencil8 = 253,
  WMTPixelFormatDepth24Unorm_Stencil8 = 255,
  WMTPixelFormatDepth32Float_Stencil8 = 260,
  WMTPixelFormatX32_Stencil8 = 261,
  WMTPixelFormatX24_Stencil8 = 262,

  WMTPixelFormatAlphaIsOne = 0x00800000,
  WMTPixelFormatBGRX8Unorm = WMTPixelFormatAlphaIsOne | WMTPixelFormatBGRA8Unorm,
  WMTPixelFormatBGRX8Unorm_sRGB = WMTPixelFormatAlphaIsOne | WMTPixelFormatBGRA8Unorm_sRGB,

  WMTPixelFormatRGB1Swizzle = WMTPixelFormatAlphaIsOne,
  WMTPixelFormatR001Swizzle = 0x00400000,
  WMTPixelFormat0R01Swizzle = 0x00200000,

  WMTPixelFormatR32X8X32 = WMTPixelFormatR001Swizzle | WMTPixelFormatDepth32Float_Stencil8,
  WMTPixelFormatX32G8X32 = WMTPixelFormat0R01Swizzle | WMTPixelFormatX32_Stencil8,

  WMTPixelFormatGBARSwizzle = 0x00100000,

  WMTPixelFormatBGRA4Unorm = WMTPixelFormatGBARSwizzle | WMTPixelFormatABGR4Unorm,

  WMTPixelFormatCustomSwizzle =
      WMTPixelFormatRGB1Swizzle | WMTPixelFormatR001Swizzle | WMTPixelFormat0R01Swizzle | WMTPixelFormatGBARSwizzle,
};

#define ORIGINAL_FORMAT(format) (format & ~WMTPixelFormatCustomSwizzle)

enum WMTTextureType : uint32_t {
  WMTTextureType1D = 0,
  WMTTextureType1DArray = 1,
  WMTTextureType2D = 2,
  WMTTextureType2DArray = 3,
  WMTTextureType2DMultisample = 4,
  WMTTextureTypeCube = 5,
  WMTTextureTypeCubeArray = 6,
  WMTTextureType3D = 7,
  WMTTextureType2DMultisampleArray = 8,
  WMTTextureTypeTextureBuffer = 9,
};

enum WMTTextureUsage : uint32_t {
  WMTTextureUsageUnknown = 0,
  WMTTextureUsageShaderRead = 1,
  WMTTextureUsageShaderWrite = 2,
  WMTTextureUsageRenderTarget = 4,
  WMTTextureUsagePixelFormatView = 16,
  WMTTextureUsageShaderAtomic = 32,
};

enum WMTTextureSwizzle : uint8_t {
  WMTTextureSwizzleZero = 0,
  WMTTextureSwizzleOne = 1,
  WMTTextureSwizzleRed = 2,
  WMTTextureSwizzleGreen = 3,
  WMTTextureSwizzleBlue = 4,
  WMTTextureSwizzleAlpha = 5,
};

struct WMTTextureSwizzleChannels {
  enum WMTTextureSwizzle r;
  enum WMTTextureSwizzle g;
  enum WMTTextureSwizzle b;
  enum WMTTextureSwizzle a;
};

struct WMTTextureInfo {
  enum WMTPixelFormat pixel_format;
  uint32_t width;
  uint32_t height;
  uint32_t depth;
  uint32_t array_length;
  enum WMTTextureType type    : 8;
  uint32_t mipmap_level_count : 8;
  uint32_t sample_count       : 8;
  enum WMTTextureUsage usage  : 8;
  enum WMTResourceOptions options;
  uint32_t reserved;
  mach_port_t mach_port;
  uint64_t gpu_resource_id;
};

enum WMTTextureInfoFlag : uint32_t {
  WMTTextureInfoFlagPlacementSparse = 1u << 0,
};

WINEMETAL_API obj_handle_t MTLDevice_newTexture(obj_handle_t device, struct WMTTextureInfo *info);

WINEMETAL_API obj_handle_t
MTLBuffer_newTexture(obj_handle_t buffer, struct WMTTextureInfo *info, uint64_t offset, uint64_t bytes_per_row);

WINEMETAL_API obj_handle_t MTLTexture_newTextureView(
    obj_handle_t texture, enum WMTPixelFormat format, enum WMTTextureType texture_type, uint16_t level_start,
    uint16_t level_count, uint16_t slice_start, uint16_t slice_count, struct WMTTextureSwizzleChannels swizzle,
    uint64_t *out_gpu_resource_id
);

WINEMETAL_API uint64_t
MTLDevice_minimumLinearTextureAlignmentForPixelFormat(obj_handle_t device, enum WMTPixelFormat format);

enum WMTAttributeFormat : uint32_t {
  WMTAttributeFormatInvalid = 0,
  WMTAttributeFormatUChar2 = 1,
  WMTAttributeFormatUChar3 = 2,
  WMTAttributeFormatUChar4 = 3,
  WMTAttributeFormatChar2 = 4,
  WMTAttributeFormatChar3 = 5,
  WMTAttributeFormatChar4 = 6,
  WMTAttributeFormatUChar2Normalized = 7,
  WMTAttributeFormatUChar3Normalized = 8,
  WMTAttributeFormatUChar4Normalized = 9,
  WMTAttributeFormatChar2Normalized = 10,
  WMTAttributeFormatChar3Normalized = 11,
  WMTAttributeFormatChar4Normalized = 12,
  WMTAttributeFormatUShort2 = 13,
  WMTAttributeFormatUShort3 = 14,
  WMTAttributeFormatUShort4 = 15,
  WMTAttributeFormatShort2 = 16,
  WMTAttributeFormatShort3 = 17,
  WMTAttributeFormatShort4 = 18,
  WMTAttributeFormatUShort2Normalized = 19,
  WMTAttributeFormatUShort3Normalized = 20,
  WMTAttributeFormatUShort4Normalized = 21,
  WMTAttributeFormatShort2Normalized = 22,
  WMTAttributeFormatShort3Normalized = 23,
  WMTAttributeFormatShort4Normalized = 24,
  WMTAttributeFormatHalf2 = 25,
  WMTAttributeFormatHalf3 = 26,
  WMTAttributeFormatHalf4 = 27,
  WMTAttributeFormatFloat = 28,
  WMTAttributeFormatFloat2 = 29,
  WMTAttributeFormatFloat3 = 30,
  WMTAttributeFormatFloat4 = 31,
  WMTAttributeFormatInt = 32,
  WMTAttributeFormatInt2 = 33,
  WMTAttributeFormatInt3 = 34,
  WMTAttributeFormatInt4 = 35,
  WMTAttributeFormatUInt = 36,
  WMTAttributeFormatUInt2 = 37,
  WMTAttributeFormatUInt3 = 38,
  WMTAttributeFormatUInt4 = 39,
  WMTAttributeFormatInt1010102Normalized = 40,
  WMTAttributeFormatUInt1010102Normalized = 41,
  WMTAttributeFormatUChar4Normalized_BGRA = 42,
  WMTAttributeFormatUChar = 45,
  WMTAttributeFormatChar = 46,
  WMTAttributeFormatUCharNormalized = 47,
  WMTAttributeFormatCharNormalized = 48,
  WMTAttributeFormatUShort = 49,
  WMTAttributeFormatShort = 50,
  WMTAttributeFormatUShortNormalized = 51,
  WMTAttributeFormatShortNormalized = 52,
  WMTAttributeFormatHalf = 53,
  WMTAttributeFormatFloatRG11B10 = 54,
  WMTAttributeFormatFloatRGB9E5 = 55,
};

WINEMETAL_API obj_handle_t MTLDevice_newLibrary(obj_handle_t device, obj_handle_t data, obj_handle_t *err_out);

WINEMETAL_API uint64_t NSString_lengthOfBytesUsingEncoding(obj_handle_t str, enum WMTStringEncoding encoding);

WINEMETAL_API obj_handle_t NSObject_description(obj_handle_t nserror);

enum WMTLoadAction {
  WMTLoadActionDontCare = 0,
  WMTLoadActionLoad = 1,
  WMTLoadActionClear = 2,
};

enum WMTStoreAction {
  WMTStoreActionDontCare = 0,
  WMTStoreActionStore = 1,
  WMTStoreActionMultisampleResolve = 2,
  WMTStoreActionStoreAndMultisampleResolve = 3,
  WMTStoreActionUnknown = 4,
  WMTStoreActionCustomSampleDepthStore = 5,
};

struct WMTClearColor {
  double r;
  double g;
  double b;
  double a;
};

struct WMTColorAttachmentInfo {
  obj_handle_t texture;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  struct WMTClearColor clear_color;
  obj_handle_t resolve_texture;
  uint16_t resolve_level;
  uint16_t resolve_slice;
  uint32_t resolve_depth_plane;
};

struct WMTDepthAttachmentInfo {
  obj_handle_t texture;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  float clear_depth;
};

struct WMTStencilAttachmentInfo {
  obj_handle_t texture;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  uint8_t clear_stencil;
};

enum WMTMultisampleDepthResolveFilter {
  WMTMultisampleDepthResolveFilterSample0 = 0,
  WMTMultisampleDepthResolveFilterMin = 1,
  WMTMultisampleDepthResolveFilterMax = 2,
};

enum WMTMultisampleStencilResolveFilter {
  WMTMultisampleStencilResolveFilterSample0 = 0,
  WMTMultisampleStencilResolveFilterDepthResolvedSample = 1,
};

struct WMTDepthStencilResolveInfo {
  obj_handle_t depth_texture;
  obj_handle_t stencil_texture;
  uint16_t level;
  uint16_t slice;
  uint8_t depth_filter;
  uint8_t stencil_filter;
};

struct WMTRenderPassInfo {
  struct WMTColorAttachmentInfo colors[8];
  struct WMTDepthAttachmentInfo depth;
  struct WMTStencilAttachmentInfo stencil;
  uint8_t default_raster_sample_count;
  uint8_t render_target_array_length;
  uint8_t tile_width;
  uint8_t tile_height;
  uint32_t render_target_height;
  uint32_t render_target_width;
  obj_handle_t visibility_buffer;
  struct WMTDepthStencilResolveInfo ds_resolve;
};

WINEMETAL_API void MTLCommandEncoder_endEncoding(obj_handle_t encoder);

enum WMTWinding : uint8_t {
  WMTWindingClockwise = 0,
  WMTWindingCounterClockwise = 1,
};

enum WMTBlendOperation : uint8_t {
  WMTBlendOperationAdd = 0,
  WMTBlendOperationSubtract = 1,
  WMTBlendOperationReverseSubtract = 2,
  WMTBlendOperationMin = 3,
  WMTBlendOperationMax = 4,
};

enum WMTBlendFactor : uint8_t {
  WMTBlendFactorZero = 0,
  WMTBlendFactorOne = 1,
  WMTBlendFactorSourceColor = 2,
  WMTBlendFactorOneMinusSourceColor = 3,
  WMTBlendFactorSourceAlpha = 4,
  WMTBlendFactorOneMinusSourceAlpha = 5,
  WMTBlendFactorDestinationColor = 6,
  WMTBlendFactorOneMinusDestinationColor = 7,
  WMTBlendFactorDestinationAlpha = 8,
  WMTBlendFactorOneMinusDestinationAlpha = 9,
  WMTBlendFactorSourceAlphaSaturated = 10,
  WMTBlendFactorBlendColor = 11,
  WMTBlendFactorOneMinusBlendColor = 12,
  WMTBlendFactorBlendAlpha = 13,
  WMTBlendFactorOneMinusBlendAlpha = 14,
  WMTBlendFactorSource1Color = 15,
  WMTBlendFactorOneMinusSource1Color = 16,
  WMTBlendFactorSource1Alpha = 17,
  WMTBlendFactorOneMinusSource1Alpha = 18,
};

enum WMTColorWriteMask : uint8_t {
  WMTColorWriteMaskNone = 0,
  WMTColorWriteMaskRed = 8,
  WMTColorWriteMaskGreen = 4,
  WMTColorWriteMaskBlue = 2,
  WMTColorWriteMaskAlpha = 1,
  WMTColorWriteMaskAll = 15,
};

struct WMTColorAttachmentBlendInfo {
  enum WMTPixelFormat pixel_format;
  enum WMTBlendOperation rgb_blend_operation;
  enum WMTBlendOperation alpha_blend_operation;
  enum WMTBlendFactor src_rgb_blend_factor;
  enum WMTBlendFactor dst_rgb_blend_factor;
  enum WMTBlendFactor src_alpha_blend_factor;
  enum WMTBlendFactor dst_alpha_blend_factor;
  uint8_t write_mask;
  bool blending_enabled;
};

enum WMTPrimitiveTopologyClass {
  WMTPrimitiveTopologyClassUnspecified = 0,
  WMTPrimitiveTopologyClassPoint = 1,
  WMTPrimitiveTopologyClassLine = 2,
  WMTPrimitiveTopologyClassTriangle = 3,
};

enum WMTVertexStepFunction : uint32_t {
  WMTVertexStepFunctionConstant = 0,
  WMTVertexStepFunctionPerVertex = 1,
  WMTVertexStepFunctionPerInstance = 2,
  WMTVertexStepFunctionPerPatch = 3,
  WMTVertexStepFunctionPerPatchControlPoint = 4,
};

struct WMTVertexAttributeInfo {
  enum WMTAttributeFormat format;
  uint32_t offset;
  uint32_t buffer_index;
};

/* WMTVertexBufferLayoutInfo::stride of a layout whose stride comes with the buffer's bind
 * (MTLBufferLayoutStrideDynamic) */
#define WMTBufferLayoutStrideDynamic 0xffffffffu

struct WMTVertexBufferLayoutInfo {
  uint32_t stride;
  enum WMTVertexStepFunction step_function;
  uint32_t step_rate;
};

struct WMTRenderPipelineVertexInfo {
  struct WMTVertexAttributeInfo attributes[31];
  struct WMTVertexBufferLayoutInfo layouts[31];
  uint32_t num_attributes;
  uint32_t num_layouts;
};

struct WMTSize {
  uint64_t width;
  uint64_t height;
  uint64_t depth;
};

struct WMTOrigin {
  uint64_t x;
  uint64_t y;
  uint64_t z;
};

struct wmtcmd_base {
  uint16_t type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
};

enum WMTRenderStages : uint8_t {
  WMTRenderStageVertex = 1,
  WMTRenderStageFragment = 2,
  WMTRenderStageTile = 4,
  WMTRenderStageObject = 8,
  WMTRenderStageMesh = 16,
  WMTRenderStagePreRaster = WMTRenderStageVertex | WMTRenderStageObject | WMTRenderStageMesh,
};

enum WMTTriangleFillMode : uint8_t {
  WMTTriangleFillModeFill = 0,
  WMTTriangleFillModeLines = 1,
};

enum WMTCullMode : uint8_t {
  WMTCullModeNone = 0,
  WMTCullModeFront = 1,
  WMTCullModeBack = 2,
};

enum WMTDepthClipMode : uint8_t {
  WMTDepthClipModeClip = 0,
  WMTDepthClipModeClamp = 1,
};

enum WMTVisibilityResultMode : uint8_t {
  WMTVisibilityResultModeDisabled = 0,
  WMTVisibilityResultModeBoolean = 1,
  WMTVisibilityResultModeCounting = 2,
};

enum WMTIndexType : uint8_t {
  WMTIndexTypeUInt16 = 0,
  WMTIndexTypeUInt32 = 1,
};

enum WMTPrimitiveType : uint8_t {
  WMTPrimitiveTypePoint = 0,
  WMTPrimitiveTypeLine = 1,
  WMTPrimitiveTypeLineStrip = 2,
  WMTPrimitiveTypeTriangle = 3,
  WMTPrimitiveTypeTriangleStrip = 4,
};

struct WMTViewport {
  double originX;
  double originY;
  double width;
  double height;
  double znear;
  double zfar;
};

struct WMTScissorRect {
  uint64_t x;
  uint64_t y;
  uint64_t width;
  uint64_t height;
};

WINEMETAL_API enum WMTPixelFormat MTLTexture_pixelFormat(obj_handle_t texture);
WINEMETAL_API enum WMTTextureUsage MTLTexture_usage(obj_handle_t texture);
WINEMETAL_API uint64_t MTLTexture_width(obj_handle_t texture);
WINEMETAL_API uint64_t MTLTexture_height(obj_handle_t texture);
WINEMETAL_API uint64_t MTLTexture_depth(obj_handle_t texture);
WINEMETAL_API uint64_t MTLTexture_arrayLength(obj_handle_t texture);
WINEMETAL_API uint64_t MTLTexture_mipmapLevelCount(obj_handle_t texture);
WINEMETAL_API void MTLTexture_replaceRegion(
    obj_handle_t texture, struct WMTOrigin origin, struct WMTSize size, uint64_t level, uint64_t slice,
    struct WMTMemoryPointer data, uint64_t bytes_per_row, uint64_t bytes_per_image
);

WINEMETAL_API void MTLBuffer_didModifyRange(obj_handle_t buffer, uint64_t start, uint64_t length);

enum WMTGPUFamily {
  WMTGPUFamilyApple1 = 1001,
  WMTGPUFamilyApple2 = 1002,
  WMTGPUFamilyApple3 = 1003,
  WMTGPUFamilyApple4 = 1004,
  WMTGPUFamilyApple5 = 1005,
  WMTGPUFamilyApple6 = 1006,
  WMTGPUFamilyApple7 = 1007,
  WMTGPUFamilyApple8 = 1008,
  WMTGPUFamilyApple9 = 1009,
  WMTGPUFamilyMac1 = 2001,
  WMTGPUFamilyMac2 = 2002,
  WMTGPUFamilyCommon1 = 3001,
  WMTGPUFamilyCommon2 = 3002,
  WMTGPUFamilyCommon3 = 3003,
  WMTGPUFamilyMacCatalyst1 = 4001,
  WMTGPUFamilyMacCatalyst2 = 4002,
  WMTGPUFamilyMetal3 = 5001,
  WMTGPUFamilyMetal4 = 5002,
};

WINEMETAL_API bool MTLDevice_supportsFamily(obj_handle_t device, enum WMTGPUFamily gpu_family);

WINEMETAL_API bool MTLDevice_supportsBCTextureCompression(obj_handle_t device);

WINEMETAL_API bool MTLDevice_supportsTextureSampleCount(obj_handle_t device, uint8_t sample_count);

WINEMETAL_API bool MTLDevice_hasUnifiedMemory(obj_handle_t device);

enum WMTCaptureDestination : uint8_t {
  WMTCaptureDestinationDeveloperTools = 1,
  WMTCaptureDestinationGPUTraceDocument = 2,
};

struct WMTCaptureInfo {
  obj_handle_t capture_object;
  struct WMTConstMemoryPointer output_url;
  enum WMTCaptureDestination destination;
};

WINEMETAL_API obj_handle_t MTLCaptureManager_sharedCaptureManager();

WINEMETAL_API bool MTLCaptureManager_startCapture(obj_handle_t mgr, struct WMTCaptureInfo *info);

WINEMETAL_API void MTLCaptureManager_stopCapture(obj_handle_t mgr);

struct WMTFXSpatialScalerInfo {
  enum WMTPixelFormat color_format;
  enum WMTPixelFormat output_format;
  uint32_t input_width;
  uint32_t input_height;
  uint32_t output_width;
  uint32_t output_height;
};

WINEMETAL_API obj_handle_t NSString_string(const char *data, enum WMTStringEncoding encoding);

WINEMETAL_API obj_handle_t NSString_alloc_init(const char *data, enum WMTStringEncoding encoding);

WINEMETAL_API obj_handle_t MetalDrawable_textureInfo(obj_handle_t drawable, bool *framebuffer_only, uint32_t *format);
WINEMETAL_API obj_handle_t MetalLayer_nextDrawable(obj_handle_t layer);

enum WMTFXStatus : uint32_t {
  WMTFXSuccess, WMTFXUnsupported, WMTFXInvalid, WMTFXCreationFailed, WMTFXPressure, WMTFXEncodeFailed
};

#define WMT_FX_HEAP_BYTES (128ull << 20)

static inline bool WMTFXFits(uint64_t used, uint64_t required) {
  return required && used <= WMT_FX_HEAP_BYTES && required <= WMT_FX_HEAP_BYTES - used;
}

struct WMTFXSlot {
  struct WMTFXSpatialScalerInfo info;
  obj_handle_t heap;
  obj_handle_t scaler;
  obj_handle_t output;
  uint64_t resource_id;
  uint64_t bytes;
  uint32_t usage;
};

WINEMETAL_API enum WMTFXStatus MTLDevice_newMTL4SpatialScaler(obj_handle_t device, obj_handle_t compiler, struct WMTFXSlot *slot);
WINEMETAL_API bool MTL4CommandBuffer_encodeSpatialScale(obj_handle_t cmdbuf, obj_handle_t allocator, obj_handle_t scaler, obj_handle_t color, obj_handle_t output);

#define WMT_FX_HOST_MAGIC 0x4858464Du
#define WMT_FX_HOST_VERSION 1u

struct WMTMetalFXHostSnapshot {
  uint32_t magic, version, active, generation;
  uint32_t client_w, client_h, host_w, host_h;
  uint32_t fit_x, fit_y, fit_w, fit_h;
  double backing_scale;
};
STATIC_ASSERT(sizeof(WMTMetalFXHostSnapshot) == 56);

static inline bool WMTFXValidHost(const struct WMTMetalFXHostSnapshot *h, uint32_t generation) {
  return h && h->magic == WMT_FX_HOST_MAGIC && h->version == WMT_FX_HOST_VERSION
      && h->active == 1 && h->generation && h->generation >= generation
      && h->client_w && h->client_h && h->fit_w && h->fit_h
      && h->fit_w <= h->host_w && h->fit_x <= h->host_w - h->fit_w
      && h->fit_h <= h->host_h && h->fit_y <= h->host_h - h->fit_h
      && h->backing_scale > 0 && __builtin_isfinite(h->backing_scale);
}

struct WMTLayerBacking {
  double backing_scale;
  double bounds_width;
  double bounds_height;
  struct WMTMetalFXHostSnapshot host;
};

struct WMTLayerProps {
  obj_handle_t device;
  double contents_scale;
  double drawable_width;
  double drawable_height;
  bool opaque;
  bool display_sync_enabled;
  bool framebuffer_only;
  enum WMTPixelFormat pixel_format;
  uint32_t maximum_drawable_count;
  uint32_t query_backing;
  struct WMTLayerBacking backing;
};
STATIC_ASSERT(sizeof(WMTLayerProps) == 128);

WINEMETAL_API void MetalLayer_setProps(obj_handle_t layer, const struct WMTLayerProps *props);

WINEMETAL_API void MetalLayer_getProps(obj_handle_t layer, struct WMTLayerProps *props);

WINEMETAL_API obj_handle_t CreateMetalViewFromHWND(intptr_t hwnd, obj_handle_t device, obj_handle_t *layer);

WINEMETAL_API void ReleaseMetalView(obj_handle_t view);

WINEMETAL_API void MTLCommandEncoder_setLabel(obj_handle_t encoder, obj_handle_t label);

WINEMETAL_API void MTLDevice_setShouldMaximizeConcurrentCompilation(obj_handle_t device, bool value);

#if !defined(WMT_COLORSPACE_IS_HDR)
#define WMT_COLORSPACE_IS_HDR(x) x & 0b100
#endif

WINEMETAL_API obj_handle_t MTLDevice_newFence(obj_handle_t device);

WINEMETAL_API obj_handle_t MTLDevice_newEvent(obj_handle_t device);

WINEMETAL_API void
MTLBuffer_updateContents(obj_handle_t buffer, uint64_t offset, struct WMTConstMemoryPointer data, uint64_t length);

WINEMETAL_API void WMTGetOSVersion(uint64_t *major, uint64_t *minor, uint64_t *patch);

enum WMTMetalVersion : uint32_t {
  WMTMetal310 = 310,
  WMTMetal320 = 320,
  WMTMetalVersionMax = WMTMetal320,
};

WINEMETAL_API obj_handle_t DispatchData_alloc_init(uint64_t native_ptr, uint64_t length);

WINEMETAL_API bool WMTSetMetalShaderCachePath(const char *path);

WINEMETAL_API uint64_t MTLDevice_registryID(obj_handle_t device);

WINEMETAL_API bool MTLSharedEvent_waitUntilSignaledValue(obj_handle_t event, uint64_t value, uint64_t timeout);

struct WMTArgTableInfo {
  uint32_t max_buffers;
  uint32_t max_textures;
  uint32_t max_samplers;
  uint8_t initialize_bindings;
  uint8_t support_attribute_strides;
  uint8_t padding[2];
};

struct WMTResidencySetInfo {
  uint64_t initial_capacity;
};

WINEMETAL_API obj_handle_t MTLDevice_newMTL4CommandQueue(obj_handle_t device);
WINEMETAL_API obj_handle_t MTLDevice_newCommandAllocator(obj_handle_t device);
WINEMETAL_API obj_handle_t MTLDevice_newMTL4CommandBuffer(obj_handle_t device);
WINEMETAL_API obj_handle_t MTLDevice_newArgumentTable(obj_handle_t device, const struct WMTArgTableInfo *info);
WINEMETAL_API obj_handle_t MTLDevice_newMTL4Compiler(obj_handle_t device);
WINEMETAL_API obj_handle_t MTLDevice_newResidencySet(obj_handle_t device, const struct WMTResidencySetInfo *info);

WINEMETAL_API void MTL4CommandAllocator_reset(obj_handle_t allocator);

WINEMETAL_API void MTL4CommandBuffer_beginCommandBuffer(obj_handle_t cmdbuf, obj_handle_t allocator);
WINEMETAL_API void MTL4CommandBuffer_endCommandBuffer(obj_handle_t cmdbuf);
#pragma pack(push, 8)
struct WMTOverlayPipeline {
  obj_handle_t pipeline, atlas;
  uint64_t texture_id;
  uint32_t build, format;
};

enum WMTFrameTimeStatus : uint32_t {
  WMTFrameTimeOk,
  WMTFrameTimeMissing,  /* no feedback within eight frames, or without valid timestamps */
  WMTFrameTimeOverflow, /* more commits than a frame's history holds */
  WMTFrameTimeError,    /* a commit failed */
};

struct WMTFrameTime {
  uint64_t number;
  double ms;
  uint32_t status, reserved;
};

struct WMTOverlayTiming {
  obj_handle_t storage;
  uint64_t frame;
  double ms;
  uint64_t number;             /* the caller's name for frame */
  uint32_t done_count, reserved;
  struct WMTFrameTime done[8]; /* out: the earlier frames that finished since the last commit, each once */
};
#pragma pack(pop)

WINEMETAL_API void MTLDevice_newOverlayPipeline(obj_handle_t device, obj_handle_t compiler, struct WMTOverlayPipeline *out);
WINEMETAL_API float MetalDrawable_overlayScale(obj_handle_t drawable);
enum D9MTFlushed : uint32_t {
  D9MTFlushedPsoArchive = 1, /* every pipeline this process built is in an archive whose .sum matches */
  D9MTFlushedAirCache = 2,   /* every shader it compiled is in the AIR cache's database file */
};
/* Blocks. Returns D9MTFlushed bits; one is missing when its cache is off or couldn't be written. */
WINEMETAL_API uint32_t D9MT_flushCaches(void);
enum D9MTPower : uint32_t {
  D9MTPowerThermalMask = 0xff,   /* NSProcessInfoThermalState: 0 nominal, 1 fair, 2 serious, 3 critical */
  D9MTPowerLowPowerMode = 0x100, /* macOS's Low Power Mode is on */
};
WINEMETAL_API uint32_t D9MT_powerState(void);
/* Pipeline builds share `count` Metal compilers (1 to 4, 1 without this call) while they are captured
 * for the PSO archives. Only before the process's first MTLDevice_newMTL4Compiler. */
WINEMETAL_API void D9MT_setPsoCompilers(uint32_t count);
WINEMETAL_API void MTL4CommandQueue_commitTimed(obj_handle_t queue, const obj_handle_t *cmdbufs, uint64_t count,
                                                struct WMTOverlayTiming *timing);
WINEMETAL_API void MTL4CommandQueue_commit(obj_handle_t queue, const obj_handle_t *cmdbufs, uint64_t count);
WINEMETAL_API void MTL4CommandQueue_waitForDrawable(obj_handle_t queue, obj_handle_t drawable);
WINEMETAL_API void MTL4CommandQueue_signalDrawable(obj_handle_t queue, obj_handle_t drawable);
WINEMETAL_API void MTL4CommandQueue_signalEvent(obj_handle_t queue, obj_handle_t event, uint64_t value);
WINEMETAL_API void MTL4ArgumentTable_setAddress(obj_handle_t table, uint64_t gpu_address, uint64_t index);
WINEMETAL_API void MTL4ArgumentTable_setTexture(obj_handle_t table, uint64_t gpu_resource_id, uint64_t index);
WINEMETAL_API void MTL4ArgumentTable_setSamplerState(obj_handle_t table, uint64_t gpu_resource_id, uint64_t index);

WINEMETAL_API obj_handle_t MTL4CommandBuffer_renderCommandEncoder(obj_handle_t cmdbuf, struct WMTRenderPassInfo *info);
WINEMETAL_API void MTL4RenderCommandEncoder_setArgumentTable(obj_handle_t encoder, obj_handle_t table, uint64_t stages);
WINEMETAL_API void MTL4RenderCommandEncoder_setRenderPipelineState(obj_handle_t encoder, obj_handle_t pso);
WINEMETAL_API void MTL4RenderCommandEncoder_setViewport(obj_handle_t encoder, struct WMTViewport viewport);
WINEMETAL_API void MTL4RenderCommandEncoder_setScissorRect(obj_handle_t encoder, struct WMTScissorRect rect);
WINEMETAL_API void MTL4RenderCommandEncoder_setDepthStencilState(obj_handle_t encoder, obj_handle_t dss);
WINEMETAL_API void MTL4RenderCommandEncoder_setStencilReferenceValue(obj_handle_t encoder, uint32_t reference);
WINEMETAL_API void MTL4RenderCommandEncoder_drawPrimitives(
    obj_handle_t encoder, enum WMTPrimitiveType primitive, uint64_t vertex_start, uint64_t vertex_count,
    uint64_t instance_count, uint64_t base_instance
);
WINEMETAL_API obj_handle_t MTL4CommandBuffer_computeCommandEncoder(obj_handle_t cmdbuf);
WINEMETAL_API void MTL4ComputeCommandEncoder_copyFromBufferToBuffer(
    obj_handle_t encoder, obj_handle_t src, uint64_t src_offset, obj_handle_t dst, uint64_t dst_offset, uint64_t size
);
WINEMETAL_API void MTL4ComputeCommandEncoder_copyFromBufferToTexture(
    obj_handle_t encoder, obj_handle_t src_buffer, uint64_t src_offset, uint64_t src_bytes_per_row,
    uint64_t src_bytes_per_image, struct WMTSize src_size, obj_handle_t dst_texture, uint64_t dst_slice,
    uint64_t dst_level, struct WMTOrigin dst_origin
);
WINEMETAL_API void MTL4ComputeCommandEncoder_copyFromTextureToTexture(
    obj_handle_t encoder, obj_handle_t src, uint64_t src_slice, uint64_t src_level, struct WMTOrigin src_origin,
    struct WMTSize src_size, obj_handle_t dst, uint64_t dst_slice, uint64_t dst_level, struct WMTOrigin dst_origin
);
WINEMETAL_API void MTL4ComputeCommandEncoder_copyFromTextureToBuffer(
    obj_handle_t encoder, obj_handle_t src_texture, uint64_t src_slice, uint64_t src_level, struct WMTOrigin src_origin,
    struct WMTSize src_size, obj_handle_t dst_buffer, uint64_t dst_offset, uint64_t dst_bytes_per_row,
    uint64_t dst_bytes_per_image
);
WINEMETAL_API void MTL4ComputeCommandEncoder_fillBuffer(
    obj_handle_t encoder, obj_handle_t buffer, uint64_t offset, uint64_t length, uint32_t value
);
WINEMETAL_API void MTL4ComputeCommandEncoder_generateMipmaps(obj_handle_t encoder, obj_handle_t texture);

struct WMTMtl4RenderPipelineInfo {
  struct WMTColorAttachmentBlendInfo colors[8];
  struct WMTRenderPipelineVertexInfo vertex;
  obj_handle_t vertex_library;
  obj_handle_t fragment_library;
  struct WMTConstMemoryPointer vertex_entry_name;
  struct WMTConstMemoryPointer fragment_entry_name;
  uint32_t raster_sample_count;
  uint32_t input_primitive_topology;
  uint8_t alpha_to_coverage_enabled;
  uint8_t rasterization_enabled;
  uint8_t padding[6];
};

WINEMETAL_API obj_handle_t MTL4Compiler_newRenderPipelineState(
    obj_handle_t compiler, const struct WMTMtl4RenderPipelineInfo *info, obj_handle_t *err_out
);

WINEMETAL_API void MTLResidencySet_addAllocation(obj_handle_t residency_set, obj_handle_t resource);
WINEMETAL_API void MTLResidencySet_commit(obj_handle_t residency_set);
WINEMETAL_API void MTLResidencySet_requestResidency(obj_handle_t residency_set);
WINEMETAL_API void MTLResidencySet_removeAllocation(obj_handle_t residency_set, obj_handle_t resource);

WINEMETAL_API void MetalDrawable_present(obj_handle_t drawable);

WINEMETAL_API void MetalDrawable_presentAfterMinimumDuration(obj_handle_t drawable, double after);

/* D9MT_PROFILE only (d9mt #153): when tracked drawables reached the screen. */
struct WMTPresentRecord {
  uint64_t seq;       /* the tracked present's number, from 1 */
  double submit_s;    /* host time (s, CACurrentMediaTime) when present was called */
  double presented_s; /* MTLDrawable.presentedTime; 0 = never shown (dropped) */
};

struct WMTViewPresentInfo {
  uint32_t valid;               /* 0 until the main thread has answered once */
  uint32_t fullscreen;          /* the window has NSWindowStyleMaskFullScreen */
  double screen_max_fps;        /* NSScreen.maximumFramesPerSecond */
  double screen_min_interval_s; /* NSScreen.minimumRefreshInterval */
  double screen_max_interval_s; /* NSScreen.maximumRefreshInterval (> min: adaptive sync) */
};

/* a presented-time stream (one per presenter; 0 if out of memory) and its owner's release; a
 * stream lives on until the last pending presented handler has run */
WINEMETAL_API obj_handle_t MetalPresentStream_create(void);
WINEMETAL_API void MetalPresentStream_release(obj_handle_t stream);

/* present (after > 0: presentAfterMinimumDuration) with a presented handler that records the
 * drawable's presentedTime into the stream (stream 0: a plain present). flags
 * WMT_PRESENT_TRACKED_BREAK: first a break marker (a record with both times -1: no on-screen
 * interval spans it) */
#define WMT_PRESENT_TRACKED_BREAK 0x1u
WINEMETAL_API void MetalDrawable_presentTracked(obj_handle_t drawable, obj_handle_t stream, double after,
                                                uint32_t flags);

/* the stream's owner only: copies up to max records out, strictly in present order (a gap in
 * seq = a lost present); *pending = this stream's presents not yet retired, *lost_new = presents
 * this call retired as lost */
WINEMETAL_API uint32_t MetalPresentStream_drain(
    obj_handle_t stream, struct WMTPresentRecord *out, uint32_t max, uint64_t *pending, uint64_t *lost_new);

/* the last values the main thread published (asks it for fresh ones; never blocks) */
WINEMETAL_API void MetalView_presentInfo(obj_handle_t view, struct WMTViewPresentInfo *info);

#define WMT_VISIBILITY_VISIBLE         0x1u
#define WMT_VISIBILITY_ON_ACTIVE_SPACE 0x2u
#define WMT_VISIBILITY_MINIATURIZED    0x4u

WINEMETAL_API uint64_t MetalView_visibility(obj_handle_t view);

/* Metal 4 has no driver hazard tracking: a cross-encoder write must be ordered explicitly via a barrier on the outgoing encoder before endEncoding. */
enum WMTStages : uint64_t {
  WMTStageVertex                = 1ull << 0,
  WMTStageFragment              = 1ull << 1,
  WMTStageTile                  = 1ull << 2,
  WMTStageObject                = 1ull << 3,
  WMTStageMesh                  = 1ull << 4,
  WMTStageResourceState         = 1ull << 26,
  WMTStageDispatch              = 1ull << 27,
  WMTStageBlit                  = 1ull << 28,
  WMTStageAccelerationStructure = 1ull << 29,
  WMTStageMachineLearning       = 1ull << 30,
  WMTStageAll                   = 0x7fffffffffffffffull,
};

enum WMTVisibilityOptions : uint64_t {
  WMTVisibilityOptionNone          = 0ull,
  WMTVisibilityOptionDevice        = 1ull << 0,
  WMTVisibilityOptionResourceAlias = 1ull << 1,
};

WINEMETAL_API void MTL4CommandEncoder_barrier(
    obj_handle_t encoder, uint64_t after_stages,
    uint64_t before_queue_stages, uint64_t visibility_options);

/* attach CAMetalLayer's own residency set to the MTL4 queue; adding drawable textures to a driver-owned set instead pins them forever and starves the drawable pool. */
WINEMETAL_API obj_handle_t MetalLayer_residencySet(obj_handle_t layer);
WINEMETAL_API void MTL4CommandQueue_addResidencySet(obj_handle_t queue, obj_handle_t residency_set);
WINEMETAL_API void MTL4CommandQueue_removeResidencySet(obj_handle_t queue, obj_handle_t residency_set);

enum WMTMtl4RenderCommandType : uint16_t {
  WMTMtl4RenderCommandNop,
  WMTMtl4RenderCommandSetPSO,
  WMTMtl4RenderCommandSetArgumentTable,
  WMTMtl4RenderCommandTableSetAddress,
  WMTMtl4RenderCommandTableSetTexture,
  WMTMtl4RenderCommandTableSetSamplerState,
  WMTMtl4RenderCommandSetViewport,
  WMTMtl4RenderCommandSetScissorRect,
  WMTMtl4RenderCommandSetDepthStencilState,
  WMTMtl4RenderCommandSetCullMode,
  WMTMtl4RenderCommandSetFrontFacingWinding,
  WMTMtl4RenderCommandSetDepthBias,
  WMTMtl4RenderCommandSetBlendColor,
  WMTMtl4RenderCommandSetStencilReferenceValue,
  WMTMtl4RenderCommandSetVisibilityResultMode,
  WMTMtl4RenderCommandDraw,
  WMTMtl4RenderCommandDrawIndexed,
  WMTMtl4RenderCommandBarrier,
  WMTMtl4RenderCommandSetDepthClipMode,
  WMTMtl4RenderCommandSetTriangleFillMode,
};

struct wmtcmd_mtl4_setpso {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t pso;
};

struct wmtcmd_mtl4_setargtable {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t table;
  uint64_t stages;
};

struct wmtcmd_mtl4_table_setaddress {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t table;
  uint64_t gpu_address;
  uint32_t index;
  uint32_t attribute_stride; /* for a WMTBufferLayoutStrideDynamic layout; 0: none */
};
STATIC_ASSERT(sizeof(struct wmtcmd_mtl4_table_setaddress) == 40);

struct wmtcmd_mtl4_table_setresource {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t table;
  uint64_t gpu_resource_id;
  uint64_t index;
};

struct wmtcmd_mtl4_setviewport {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTViewport viewport;
};

struct wmtcmd_mtl4_setscissorrect {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTScissorRect rect;
};

struct wmtcmd_mtl4_setdsso {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t dsso;
};

struct wmtcmd_mtl4_setcullmode {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t mode;
};

struct wmtcmd_mtl4_setdepthclipmode {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t mode;
};

struct wmtcmd_mtl4_settrianglefillmode {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t mode;
};

struct wmtcmd_mtl4_setwinding {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t winding;
};

struct wmtcmd_mtl4_setdepthbias {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  float bias;
  float slope_scale;
  float clamp;
  uint32_t padding;
};

struct wmtcmd_mtl4_setblendcolor {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  float red;
  float green;
  float blue;
  float alpha;
};

struct wmtcmd_mtl4_setstencilref {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t reference;
};

struct wmtcmd_mtl4_setvisibilitymode {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t mode;
  uint64_t offset;
};

struct wmtcmd_mtl4_draw {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t primitive;
  uint64_t vertex_start;
  uint64_t vertex_count;
  uint64_t instance_count;
  uint64_t base_instance;
};

struct wmtcmd_mtl4_draw_indexed {
  enum WMTMtl4RenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t primitive;
  uint64_t index_count;
  uint64_t index_type;
  uint64_t index_buffer;
  uint64_t index_buffer_length;
  uint64_t instance_count;
  int64_t base_vertex;
  uint64_t base_instance;
};

WINEMETAL_API void MTL4RenderCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *cmd_head);

#endif
