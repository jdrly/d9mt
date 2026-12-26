#pragma once

#include <d3d9.h>
#include <dxgi.h>
#include <d3d11_4.h>
#include <d3d12.h>

#ifndef _WIN32
#define EXTERN_C
#define WINBASEAPI
#endif

namespace dxvk {
  using NTSTATUS = LONG;
  using D3DDDIFORMAT = D3DFORMAT;
  using D3DKMT_HANDLE = UINT;
  using D3DGPU_VIRTUAL_ADDRESS = ULONGLONG;

  typedef struct _D3DKMT_CREATEDCFROMMEMORY
  {
      void *pMemory;
      D3DDDIFORMAT Format;
      UINT Width;
      UINT Height;
      UINT Pitch;
      HDC hDeviceDc;
      PALETTEENTRY *pColorTable;
      HDC hDc;
      HANDLE hBitmap;
  } D3DKMT_CREATEDCFROMMEMORY;

  typedef struct _D3DKMT_DESTROYALLOCATION
  {
      D3DKMT_HANDLE hDevice;
      D3DKMT_HANDLE hResource;
      const D3DKMT_HANDLE *phAllocationList;
      UINT AllocationCount;
  } D3DKMT_DESTROYALLOCATION;

  typedef struct _D3DKMT_DESTROYDCFROMMEMORY
  {
      HDC hDc;
      HANDLE hBitmap;
  } D3DKMT_DESTROYDCFROMMEMORY;

  typedef enum _D3DKMT_ESCAPETYPE
  {
      D3DKMT_ESCAPE_UPDATE_RESOURCE_WINE = 0x80000000,
      D3DKMT_ESCAPE_SET_PRESENT_RECT_WINE = 0x80000001,
  } D3DKMT_ESCAPETYPE;

  typedef struct _D3DDDI_ESCAPEFLAGS
  {
      union
      {
          struct
          {
              UINT HardwareAccess :1;
              UINT Reserved       :31;
          };
          UINT Value;
      };
  } D3DDDI_ESCAPEFLAGS;

  typedef struct _D3DKMT_ESCAPE
  {
      D3DKMT_HANDLE      hAdapter;
      D3DKMT_HANDLE      hDevice;
      D3DKMT_ESCAPETYPE  Type;
      D3DDDI_ESCAPEFLAGS Flags;
      void              *pPrivateDriverData;
      UINT               PrivateDriverDataSize;
      D3DKMT_HANDLE      hContext;
  } D3DKMT_ESCAPE;

  typedef struct _D3DDDI_OPENALLOCATIONINFO
  {
      D3DKMT_HANDLE hAllocation;
      const void *pPrivateDriverData;
      UINT PrivateDriverDataSize;
  } D3DDDI_OPENALLOCATIONINFO;

  typedef struct _D3DDDI_OPENALLOCATIONINFO2
  {
      D3DKMT_HANDLE hAllocation;
      const void *pPrivateDriverData;
      UINT PrivateDriverDataSize;
      D3DGPU_VIRTUAL_ADDRESS GpuVirtualAddress;
      ULONG_PTR Reserved[6];
  } D3DDDI_OPENALLOCATIONINFO2;

  typedef struct _D3DKMT_OPENRESOURCE
  {
      D3DKMT_HANDLE hDevice;
      D3DKMT_HANDLE hGlobalShare;
      UINT NumAllocations;
      union
      {
          D3DDDI_OPENALLOCATIONINFO *pOpenAllocationInfo;
          D3DDDI_OPENALLOCATIONINFO2 *pOpenAllocationInfo2;
      };
      void *pPrivateRuntimeData;
      UINT PrivateRuntimeDataSize;
      void *pResourcePrivateDriverData;
      UINT ResourcePrivateDriverDataSize;
      void *pTotalPrivateDriverDataBuffer;
      UINT TotalPrivateDriverDataBufferSize;
      D3DKMT_HANDLE hResource;
  } D3DKMT_OPENRESOURCE;

  typedef struct _D3DKMT_QUERYRESOURCEINFO
  {
      D3DKMT_HANDLE hDevice;
      D3DKMT_HANDLE hGlobalShare;
      void *pPrivateRuntimeData;
      UINT PrivateRuntimeDataSize;
      UINT TotalPrivateDriverDataSize;
      UINT ResourcePrivateDriverDataSize;
      UINT NumAllocations;
  } D3DKMT_QUERYRESOURCEINFO;

  struct d3dkmt_dxgi_desc
  {
      UINT                        size;
      UINT                        version;
      UINT                        width;
      UINT                        height;
      DXGI_FORMAT                 format;
      UINT                        unknown_0;
      UINT                        unknown_1;
      UINT                        keyed_mutex;
      D3DKMT_HANDLE               mutex_handle;
      D3DKMT_HANDLE               sync_handle;
      UINT                        nt_shared;
      UINT                        unknown_2;
      UINT                        unknown_3;
      UINT                        unknown_4;
  };

  struct d3dkmt_d3d9_desc
  {
      struct d3dkmt_dxgi_desc     dxgi;
      D3DFORMAT                   format;
      D3DRESOURCETYPE             type;
      UINT                        usage;
      union
      {
          struct
          {
              UINT                unknown_0;
              UINT                width;
              UINT                height;
              UINT                levels;
              UINT                depth;
          } texture;
          struct
          {
              UINT                unknown_0;
              UINT                unknown_1;
              UINT                unknown_2;
              UINT                width;
              UINT                height;
          } surface;
          struct
          {
              UINT                unknown_0;
              UINT                width;
              UINT                format;
              UINT                unknown_1;
              UINT                unknown_2;
          } buffer;
      };
  };

  static_assert( sizeof(struct d3dkmt_d3d9_desc) == 0x58 );

  struct d3dkmt_d3d11_desc
  {
      struct d3dkmt_dxgi_desc     dxgi;
      D3D11_RESOURCE_DIMENSION    dimension;
      union
      {
          D3D11_BUFFER_DESC       d3d11_buf;
          D3D11_TEXTURE1D_DESC    d3d11_1d;
          D3D11_TEXTURE2D_DESC    d3d11_2d;
          D3D11_TEXTURE3D_DESC    d3d11_3d;
      };
  };

  static_assert( sizeof(struct d3dkmt_d3d11_desc) == 0x68 );

  typedef struct D3D12_MIP_REGION
  {
      UINT Width;
      UINT Height;
      UINT Depth;
  } D3D12_MIP_REGION;

  typedef struct D3D12_RESOURCE_DESC1
  {
      D3D12_RESOURCE_DIMENSION Dimension;
      UINT64 Alignment;
      UINT64 Width;
      UINT Height;
      UINT16 DepthOrArraySize;
      UINT16 MipLevels;
      DXGI_FORMAT Format;
      DXGI_SAMPLE_DESC SampleDesc;
      D3D12_TEXTURE_LAYOUT Layout;
      D3D12_RESOURCE_FLAGS Flags;
      D3D12_MIP_REGION SamplerFeedbackMipRegion;
  } D3D12_RESOURCE_DESC1;

  struct d3dkmt_d3d12_desc
  {
      struct d3dkmt_d3d11_desc    d3d11;
      UINT                        unknown_5[4];
      UINT                        resource_size;
      UINT                        unknown_6[7];
      UINT                        resource_align;
      UINT                        unknown_7[9];
      union
      {
          D3D12_RESOURCE_DESC     desc;
          D3D12_RESOURCE_DESC1    desc1;
          UINT                    __pad[16];
      };
      UINT64                      unknown_8[1];
  };

  static_assert( sizeof(struct d3dkmt_d3d12_desc) == 0x108 );

  union d3dkmt_desc
  {
      struct d3dkmt_dxgi_desc     dxgi;
      struct d3dkmt_d3d9_desc     d3d9;
      struct d3dkmt_d3d11_desc    d3d11;
      struct d3dkmt_d3d12_desc    d3d12;
  };

  EXTERN_C WINBASEAPI NTSTATUS WINAPI D3DKMTCreateDCFromMemory(D3DKMT_CREATEDCFROMMEMORY *desc);
  EXTERN_C WINBASEAPI NTSTATUS WINAPI D3DKMTDestroyAllocation(const D3DKMT_DESTROYALLOCATION *desc);
  EXTERN_C WINBASEAPI NTSTATUS WINAPI D3DKMTDestroyDCFromMemory(const D3DKMT_DESTROYDCFROMMEMORY *desc);
  EXTERN_C WINBASEAPI NTSTATUS WINAPI D3DKMTEscape(const D3DKMT_ESCAPE *desc);
  EXTERN_C WINBASEAPI NTSTATUS WINAPI D3DKMTOpenResource2(D3DKMT_OPENRESOURCE *desc);
  EXTERN_C WINBASEAPI NTSTATUS WINAPI D3DKMTQueryResourceInfo(D3DKMT_QUERYRESOURCEINFO *desc);
}
