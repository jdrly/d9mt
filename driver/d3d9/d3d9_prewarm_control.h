#pragma once

#include <d3d9.h>

// Private interface of a device in offline prewarm mode (docs/prewarm-host.md), for
// d9mt-prewarm.exe, which ships with this d3d9.dll. Any change of a method or a struct needs a
// new interface id: a host never talks to another version. Any thread may call it.

struct D9MTPrewarmInfo {
  char   AppProfile[16];           // "swtor", ...: null-terminated
  UINT64 KeySignature;             // of the pipeline keys this device records and builds
  UINT64 ConvertibleKeySignature;  // files with this one are converted at load; 0 = none
  BYTE   ShaderOptions[3];         // hashed after a shader's bytecode: isSWVP, float emulation,
  BYTE   Reserved[5];              // forceSamplerTypeSpecConstants
};

struct D9MTPrewarmShader {
  BYTE Stage;      // 0 = vertex, 1 = pixel
  BYTE Sha1[20];   // of the bytecode followed by ShaderOptions
};

enum D9MTPrewarmPhase {
  D9MTPrewarmPhase_Open      = 0,  // not sealed yet
  D9MTPrewarmPhase_Running   = 1,
  D9MTPrewarmPhase_Done      = 2,
  D9MTPrewarmPhase_Cancelled = 3,  // and no build is running any more
};

struct D9MTPrewarmProgress {
  UINT Phase;
  UINT Total;        // every eligible pipeline; the four below add up to it once Done
  UINT Completed;
  UINT Failed;       // Metal refused the pipeline
  UINT Skipped;      // one of its shaders doesn't compile
  UINT Unavailable;  // one of its shaders wasn't created before Seal
};

enum D9MTPrewarmFlush {
  D9MTPrewarmFlush_PsoArchive = 1,  // every pipeline built is in a verified archive
  D9MTPrewarmFlush_AirCache   = 2,  // every shader compiled is in the database file
};

MIDL_INTERFACE("b3e4e2c0-6a57-4c0e-9d53-1f0f7a4c9b21")
ID9MTPrewarmControl : public IUnknown {

public:

  virtual HRESULT STDMETHODCALLTYPE GetInfo(
          D9MTPrewarmInfo*        pInfo) = 0;

  /// The D3D9 shaders the eligible pipelines need, each once. Waits for the state cache's load.
  /// With pShaders null, *pCount gets the number; otherwise it is the array's size and gets the
  /// number written. D3DERR_MOREDATA if the array is too small.
  virtual HRESULT STDMETHODCALLTYPE GetRequiredShaders(
          UINT*                   pCount,
          D9MTPrewarmShader*      pShaders) = 0;

  /// Every shader was created. Nothing is built before this.
  virtual HRESULT STDMETHODCALLTYPE Seal() = 0;

  /// No further build starts; the phase is Cancelled once those running have ended.
  virtual HRESULT STDMETHODCALLTYPE Cancel() = 0;

  virtual HRESULT STDMETHODCALLTYPE GetProgress(
          D9MTPrewarmProgress*    pProgress) = 0;

  /// Blocks until what was compiled is where the next process finds it. *pFlushed gets
  /// D9MTPrewarmFlush bits; S_FALSE if one is missing. D3DERR_INVALIDCALL before Done or
  /// Cancelled.
  virtual HRESULT STDMETHODCALLTYPE Flush(
          DWORD*                  pFlushed) = 0;

};

#ifndef _MSC_VER
__CRT_UUID_DECL(ID9MTPrewarmControl, 0xb3e4e2c0,0x6a57,0x4c0e,0x9d,0x53,0x1f,0x0f,0x7a,0x4c,0x9b,0x21);
#endif
