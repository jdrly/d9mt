// d9mt-prewarm.exe: builds a game's recorded pipelines before the game runs, with shaders read
// from the player's own files. docs/prewarm-host.md has the command line, the environment, the
// output and the exit codes.

#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <string>
#include <vector>

#include "../../driver/d3d9/d3d9_prewarm_control.h"
#include "host_paths.h"
#include "sm3_scan.h"

using namespace d9mt::prewarm;

namespace {

  enum ExitCode : int {
    Prewarmed        = 0,
    Failed           = 1,
    Usage            = 2,
    TooFewShaders    = 3,   // nothing was created or built
    NothingToPrewarm = 4,
    Cancelled        = 5,
    NotFlushed       = 6,   // built, but the next process may not find all of it
  };

  struct ComRelease { void operator () (IUnknown* p) const { p->Release(); } };
  template<typename T> using ComPtr = std::unique_ptr<T, ComRelease>;

  struct HandleClose { void operator () (void* h) const { ::CloseHandle(h); } };
  using File = std::unique_ptr<void, HandleClose>;

  struct WindowDestroy { void operator () (HWND w) const { ::DestroyWindow(w); } };
  using Window = std::unique_ptr<std::remove_pointer_t<HWND>, WindowDestroy>;

  struct Options {
    std::vector<std::wstring> inputs;
    bool                      progress = false;
    uint32_t                  minResolvePct = 95u;
  };

  std::atomic<bool> g_cancel = { false };
  HANDLE            g_finished = nullptr;

  BOOL WINAPI onConsoleEvent(DWORD event) {
    g_cancel.store(true);
    // After a return from any other event Windows ends the process.
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT)
      ::WaitForSingleObject(g_finished, INFINITE);
    return TRUE;
  }

  std::string utf8(const std::wstring& s) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(std::max(n, 0)), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr);
    return out;
  }

  std::wstring environment(const wchar_t* name) {
    std::vector<wchar_t> buf(32768u);
    const DWORD n = ::GetEnvironmentVariableW(name, buf.data(), DWORD(buf.size()));
    return n < buf.size() ? std::wstring(buf.data(), n) : std::wstring();
  }

  bool parseArgs(int argc, wchar_t** argv, Options& options) {
    for (int i = 1; i < argc; i++) {
      const std::wstring arg = argv[i];
      if (arg == L"--progress") {
        options.progress = true;
      } else if (arg == L"--input" && i + 1 < argc) {
        options.inputs.push_back(argv[++i]);
      } else if (arg == L"--min-resolve-pct" && i + 1 < argc) {
        const std::wstring value = argv[++i];
        if (value.empty() || value.size() > 3u || value.find_first_not_of(L"0123456789") != std::wstring::npos)
          return false;
        options.minResolvePct = uint32_t(std::wcstoul(value.c_str(), nullptr, 10));
        if (options.minResolvePct > 100u)
          return false;
      } else {
        return false;
      }
    }
    return !options.inputs.empty();
  }

  // Data only: never mapped, never executed, and a reparse point isn't followed.
  File openInput(const std::wstring& path) {
    const HANDLE h = ::CreateFileW(platformPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE)
      return nullptr;

    File file(h);
    BY_HANDLE_FILE_INFORMATION info;
    if (::GetFileType(h) != FILE_TYPE_DISK
     || !::GetFileInformationByHandle(h, &info)
     || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
      return nullptr;
    return file;
  }

  bool seedMatches(const D9MTPrewarmInfo& info) {
    const std::wstring path = environment(L"D9MT_STATE_CACHE_SEED");
    if (path.empty())
      return true;

    uint8_t header[SeedHeaderBytes];
    DWORD   got = 0u;
    const File file = openInput(path);
    if (!file || !::ReadFile(file.get(), header, sizeof(header), &got, nullptr) || got != sizeof(header)) {
      std::fprintf(stderr, "d9mt-prewarm: can't read the seed %s\n", utf8(path).c_str());
      return false;
    }
    if (!seedIsFor(header, info.KeySignature)) {
      std::fprintf(stderr, "d9mt-prewarm: the seed isn't for this device's pipeline keys (%016llx)\n",
        static_cast<unsigned long long>(info.KeySignature));
      return false;
    }
    return true;
  }

  bool profileMatches(const D9MTPrewarmInfo& info) {
    const std::wstring wanted = environment(L"D9MT_APP_PROFILE");
    const std::wstring actual(info.AppProfile, info.AppProfile + strnlen(info.AppProfile, sizeof(info.AppProfile)));
    if (!wanted.empty() && !_wcsicmp(wanted.c_str(), actual.c_str()))
      return true;

    std::fprintf(stderr, "d9mt-prewarm: D9MT_APP_PROFILE is '%s', the device runs '%s'\n",
      utf8(wanted).c_str(), utf8(actual).c_str());
    return false;
  }

  void reportProgress(const Options& options, const D9MTPrewarmProgress& p, UINT& last) {
    const UINT done = p.Completed + p.Failed + p.Skipped + p.Unavailable;
    if (!options.progress || done == last)
      return;
    last = done;
    std::printf("PROGRESS %u %u\n", done, p.Total);
    std::fflush(stdout);
  }

  int prewarm(const Options& options) {
    // The driver reads it when the device is created: the game's files are only read then, and
    // the device has the control interface.
    ::SetEnvironmentVariableW(L"D9MT_STATE_CACHE_OFFLINE", L"1");

    // This program's directory comes first in the search. Never unloaded, as in a game.
    const HMODULE d3d9 = ::LoadLibraryW(L"d3d9.dll");
    using PFN_Create = IDirect3D9* (WINAPI*)(UINT);
    const auto create = d3d9
      ? reinterpret_cast<PFN_Create>(reinterpret_cast<void*>(::GetProcAddress(d3d9, "Direct3DCreate9")))
      : nullptr;
    if (!create) {
      std::fprintf(stderr, "d9mt-prewarm: can't load d3d9.dll (error %lu)\n", ::GetLastError());
      return Failed;
    }

    const Window window(::CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 64, 64, HWND_MESSAGE, nullptr, nullptr, nullptr));
    const ComPtr<IDirect3D9> d3d(create(D3D_SDK_VERSION));
    if (!window || !d3d) {
      std::fprintf(stderr, "d9mt-prewarm: no window or no Direct3D 9\n");
      return Failed;
    }

    D3DPRESENT_PARAMETERS params = { };
    params.BackBufferWidth  = 64;
    params.BackBufferHeight = 64;
    params.BackBufferFormat = D3DFMT_X8R8G8B8;
    params.SwapEffect       = D3DSWAPEFFECT_DISCARD;
    params.hDeviceWindow    = window.get();
    params.Windowed         = TRUE;

    IDirect3DDevice9* rawDevice = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window.get(),
      D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &params, &rawDevice);
    if (FAILED(hr)) {
      std::fprintf(stderr, "d9mt-prewarm: CreateDevice failed (%08lx)\n", static_cast<unsigned long>(hr));
      return Failed;
    }
    const ComPtr<IDirect3DDevice9> device(rawDevice);

    ID9MTPrewarmControl* rawControl = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(ID9MTPrewarmControl), reinterpret_cast<void**>(&rawControl)))) {
      std::fprintf(stderr, "d9mt-prewarm: d3d9.dll isn't the d9mt this program came with, or its state cache is off\n");
      return Failed;
    }
    const ComPtr<ID9MTPrewarmControl> control(rawControl);

    D9MTPrewarmInfo info = { };
    if (FAILED(control->GetInfo(&info)) || !profileMatches(info) || !seedMatches(info))
      return Failed;

    // A hardware vertex processing device never has isSWVP. Wrong values in the other two show as
    // shaders that aren't found.
    if (info.ShaderOptions[0]) {
      std::fprintf(stderr, "d9mt-prewarm: the device uses software vertex processing\n");
      return Failed;
    }

    UINT count = 0u;
    hr = control->GetRequiredShaders(&count, nullptr);
    std::vector<D9MTPrewarmShader> required(count);
    if (FAILED(hr) || (count && FAILED(control->GetRequiredShaders(&count, required.data())))) {
      std::fprintf(stderr, "d9mt-prewarm: can't read the state cache\n");
      return Failed;
    }

    D9MTPrewarmProgress progress = { };
    control->GetProgress(&progress);
    if (!progress.Total) {
      std::fprintf(stderr, "d9mt-prewarm: no recorded pipelines\n");
      return NothingToPrewarm;
    }

    std::set<ShaderKey> wanted;
    for (const auto& s : required) {
      ShaderKey key;
      key.stage = s.Stage;
      std::copy(std::begin(s.Sha1), std::end(s.Sha1), key.sha1.begin());
      wanted.insert(key);
    }
    const size_t wantedCount = wanted.size();

    ShaderScanner scanner(std::move(wanted), { info.ShaderOptions[0], info.ShaderOptions[1], info.ShaderOptions[2] }, MaxExtra);

    for (const std::wstring& input : options.inputs) {
      const File file = openInput(input);
      if (!file) {
        std::fprintf(stderr, "d9mt-prewarm: can't open %s as a plain file\n", utf8(input).c_str());
        continue;   // the threshold below decides
      }

      const ScanStatus status = scanner.scan(
        [&] (void* dst, size_t size, size_t& got) {
          DWORD n = 0u;
          const bool ok = ::ReadFile(file.get(), dst, DWORD(size), &n, nullptr);
          got = n;
          return ok;
        },
        [] { return g_cancel.load(); });

      if (status == ScanStatus::Stopped)
        return Cancelled;
      if (status == ScanStatus::ReadError)
        std::fprintf(stderr, "d9mt-prewarm: can't read all of %s\n", utf8(input).c_str());
    }

    std::fprintf(stderr, "d9mt-prewarm: found %zu of %zu shaders\n", scanner.found().size(), wantedCount);
    std::fprintf(stderr, "d9mt-prewarm: found %zu other vertex shaders\n", scanner.extra().size());
    if (!enoughResolved(scanner.found().size(), wantedCount, options.minResolvePct))
      return TooFewShaders;

    for (const FoundShader& shader : scanner.found()) {
      if (g_cancel.load())
        break;

      const DWORD* code = reinterpret_cast<const DWORD*>(shader.code.data());
      IUnknown* created = nullptr;
      if (shader.key.stage == 0u) {
        IDirect3DVertexShader9* vs = nullptr;
        hr = device->CreateVertexShader(code, &vs);
        created = vs;
      } else {
        IDirect3DPixelShader9* ps = nullptr;
        hr = device->CreatePixelShader(code, &ps);
        created = ps;
      }

      // The device keeps the module. A failed one leaves its pipelines unavailable.
      if (SUCCEEDED(hr))
        created->Release();
      else
        std::fprintf(stderr, "d9mt-prewarm: a shader wasn't created (%08lx)\n", static_cast<unsigned long>(hr));
    }

    // The device compiles a vertex shader when it is created, on its workers and behind the ones
    // above, and Flush waits for that. No pipeline depends on these, so a refused one is no error.
    for (const FoundShader& shader : scanner.extra()) {
      if (g_cancel.load())
        break;

      IDirect3DVertexShader9* vs = nullptr;
      if (SUCCEEDED(device->CreateVertexShader(reinterpret_cast<const DWORD*>(shader.code.data()), &vs)))
        vs->Release();
    }

    if (g_cancel.load())
      control->Cancel();
    else
      control->Seal();

    UINT reported = ~0u;
    bool cancelled = false;
    while (true) {
      if (g_cancel.load() && !cancelled) {
        control->Cancel();
        cancelled = true;
      }

      control->GetProgress(&progress);
      reportProgress(options, progress, reported);
      if (progress.Phase == D9MTPrewarmPhase_Done || progress.Phase == D9MTPrewarmPhase_Cancelled)
        break;
      ::Sleep(50);
    }

    DWORD flushed = 0u;
    hr = control->Flush(&flushed);

    std::printf("RESULT total=%u completed=%u failed=%u skipped=%u unavailable=%u archive=%u air=%u\n",
      progress.Total, progress.Completed, progress.Failed, progress.Skipped, progress.Unavailable,
      flushed & D9MTPrewarmFlush_PsoArchive ? 1u : 0u, flushed & D9MTPrewarmFlush_AirCache ? 1u : 0u);
    std::fflush(stdout);

    if (progress.Phase == D9MTPrewarmPhase_Cancelled)
      return Cancelled;
    return hr == S_OK ? Prewarmed : NotFlushed;
  }

}


int wmain(int argc, wchar_t** argv) {
  Options options;
  if (!parseArgs(argc, argv, options)) {
    std::fprintf(stderr, "usage: d9mt-prewarm --input <file> [--input <file>...] [--progress] [--min-resolve-pct <0-100>]\n");
    return Usage;
  }

  g_finished = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ::SetConsoleCtrlHandler(onConsoleEvent, TRUE);

  const int code = prewarm(options);
  ::SetEvent(g_finished);
  return code;
}
