#include "mtl_state_cache.h"
#include "mtl_context.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <unordered_set>

#include "../util/log/log.h"
#include "../util/util_exit_trace.h"
#include "../util/util_likely.h"
#include "../util/util_profile.h"
#include "../util/util_string.h"

#ifdef _WIN32
#include "../util/util_env.h"
#else
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ctime>
#include <thread>
#endif

namespace dxvk {

  using namespace statecache;

  namespace {

    constexpr auto     WriteMaxInterval  = std::chrono::seconds(300);
    constexpr auto     LogInterval       = std::chrono::seconds(60);
    constexpr size_t   MaxFileBytes      = 64u << 20;    // anything bigger is not ours

    // Temp file names: unique per write even with two devices in one process.
    std::atomic<uint32_t> g_tmpSeq = { 0u };

    std::string getEnv(const char* name) {
#ifdef _WIN32
      return env::getEnvVar(name);
#else
      const char* v = std::getenv(name);
      return v ? std::string(v) : std::string();
#endif
    }

    void sleepMs(uint32_t ms) {
#ifdef _WIN32
      ::Sleep(ms);
#else
      std::this_thread::sleep_for(std::chrono::milliseconds(ms));
#endif
    }

    /// A decimal number, all of it; false for empty or anything else.
    bool parseNumber(const std::string& s, unsigned long& out) {
      if (s.empty() || s.size() > 9u)
        return false;
      for (char c : s) {
        if (c < '0' || c > '9')
          return false;
      }
      out = std::strtoul(s.c_str(), nullptr, 10);
      return true;
    }

    std::string sanitizeName(const std::string& s) {
      std::string out = s;
      for (char& c : out) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')
                     || (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_';
        if (!ok)
          c = '_';
      }
      return out.empty() ? std::string("game") : out;
    }

    /// Collapses repeated slashes and drops a trailing one.
    std::string normalizeUnixPath(std::string p) {
      std::string out;
      for (char c : p) {
        if (c == '/' && !out.empty() && out.back() == '/')
          continue;
        out.push_back(c);
      }
      while (out.size() > 1u && out.back() == '/')
        out.pop_back();
      return out;
    }

    bool endsWith(const std::string& s, const char* suffix) {
      const size_t n = std::strlen(suffix);
      return s.size() >= n && !s.compare(s.size() - n, n, suffix);
    }

    bool isUnixAbsolute(const std::string& path) {
      return !path.empty() && path[0] == '/';
    }

    bool isWindowsAbsolute(const std::string& path) {
      return (path.size() >= 3u && std::isalpha(uint8_t(path[0]))
              && path[1] == ':' && (path[2] == '\\' || path[2] == '/'))
          || !path.compare(0u, 2u, "\\\\");
    }

    std::string parentOf(const std::string& path) {
      const size_t n = path.find_last_of("/\\");
      return n == std::string::npos ? std::string() : path.substr(0u, n);
    }

    std::string leafOf(const std::string& path) {
      const size_t n = path.find_last_of("/\\");
      return n == std::string::npos ? path : path.substr(n + 1u);
    }

#ifdef _WIN32

    std::wstring widen(const std::string& s) {
      if (s.empty())
        return std::wstring();
      const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
      std::wstring w(size_t(n), L'\0');
      MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
      return w;
    }

    std::string narrow(const wchar_t* w) {
      const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
      if (n <= 1)
        return std::string();
      std::string s(size_t(n - 1), '\0');
      WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
      return s;
    }

    /// A Unix path as a Windows path: Wine's own conversion if available
    /// (a drive path such as Z:\..., or \\?\unix\...), else \\?\unix\....
    std::string unixToPlatform(const std::string& unixPath) {
      using PFN = WCHAR* (CDECL*)(LPCSTR);
      static PFN s_toDos = reinterpret_cast<PFN>(reinterpret_cast<void*>(
        ::GetProcAddress(::GetModuleHandleA("kernel32.dll"), "wine_get_dos_file_name")));

      if (s_toDos) {
        if (WCHAR* w = s_toDos(unixPath.c_str())) {
          std::string s = narrow(w);
          ::HeapFree(::GetProcessHeap(), 0, w);
          if (!s.empty())
            return s;
        }
      }

      std::string s = "\\\\?\\unix" + unixPath;
      std::replace(s.begin(), s.end(), '/', '\\');
      return s;
    }

    /// The Unix home directory: Wine sets WINEHOMEDIR to its NT path,
    /// "\??\Z:\Users\<name>" (a drive) or "\??\unix\Users\<name>".
    std::string unixHome() {
      std::string h = getEnv("WINEHOMEDIR");

      if (!h.compare(0u, 4u, "\\??\\"))
        h = h.substr(4u);

      if (h.empty())
        return std::string();

      if (!h.compare(0u, 5u, "unix\\")) {
        std::string u = h.substr(4u);
        std::replace(u.begin(), u.end(), '\\', '/');
        return u;
      }

      using PFN = char* (CDECL*)(LPCWSTR);
      static PFN s_toUnix = reinterpret_cast<PFN>(reinterpret_cast<void*>(
        ::GetProcAddress(::GetModuleHandleA("kernel32.dll"), "wine_get_unix_file_name")));

      if (!s_toUnix)
        return std::string();

      std::string u;
      if (char* p = s_toUnix(widen(h).c_str())) {
        u = p;
        ::HeapFree(::GetProcessHeap(), 0, p);
      }
      return u;
    }

    bool dirExists(const std::string& path) {
      const DWORD a = ::GetFileAttributesW(widen(path).c_str());
      return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
    }

    bool makeDirs(const std::string& path) {
      if (dirExists(path))
        return true;

      // Skip the root: "\\?\unix\", "X:\" or "\\server\share\".
      size_t start = 0u;
      if (!path.compare(0u, 9u, "\\\\?\\unix\\"))
        start = 9u;
      else if (path.size() >= 3u && path[1] == ':')
        start = 3u;

      for (size_t i = start; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '\\' || path[i] == '/') {
          const std::string part = path.substr(0u, i);
          if (part.size() > start && !dirExists(part))
            ::CreateDirectoryW(widen(part).c_str(), nullptr);
        }
      }

      return dirExists(path);
    }

    bool readAll(const std::string& path, std::vector<uint8_t>& out) {
      out.clear();
      HANDLE h = ::CreateFileW(widen(path).c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE)
        return false;

      LARGE_INTEGER size = { };
      bool ok = ::GetFileSizeEx(h, &size) && uint64_t(size.QuadPart) <= MaxFileBytes;

      if (ok) {
        out.resize(size_t(size.QuadPart));
        size_t done = 0u;
        while (ok && done < out.size()) {
          DWORD n = 0u;
          ok = ::ReadFile(h, out.data() + done, DWORD(out.size() - done), &n, nullptr) && n;
          done += n;
        }
      }

      ::CloseHandle(h);
      if (!ok)
        out.clear();
      return ok;
    }

    bool writeAtomic(const std::string& path, const void* data, size_t size, bool durable) {
      const std::string tmp = path + ".tmp-" + std::to_string(::GetCurrentProcessId()) + "-" + std::to_string(++g_tmpSeq);
      const std::wstring wtmp = widen(tmp);

      HANDLE h = ::CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE)
        return false;

      bool ok = true;
      size_t done = 0u;
      while (ok && done < size) {
        DWORD n = 0u;
        ok = ::WriteFile(h, static_cast<const uint8_t*>(data) + done, DWORD(size - done), &n, nullptr) && n;
        done += n;
      }

      ok = ok && (!durable || ::FlushFileBuffers(h));
      ::CloseHandle(h);

      ok = ok && ::MoveFileExW(wtmp.c_str(), widen(path).c_str(),
        MOVEFILE_REPLACE_EXISTING | (durable ? MOVEFILE_WRITE_THROUGH : 0u));

      if (!ok)
        ::DeleteFileW(wtmp.c_str());
      return ok;
    }

    /// Deletes <file>.tmp-* left by interrupted writes, if older than 10 minutes.
    void removeStaleTemps(const std::string& file) {
      const std::string dir = parentOf(file);
      WIN32_FIND_DATAW fd;
      HANDLE f = ::FindFirstFileW(widen(file + ".tmp-*").c_str(), &fd);
      if (f == INVALID_HANDLE_VALUE)
        return;

      FILETIME nowFt;
      ::GetSystemTimeAsFileTime(&nowFt);
      const uint64_t now = (uint64_t(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;

      do {
        const uint64_t t = (uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        if (now > t && now - t > 600ull * 10000000ull)
          ::DeleteFileW(widen(dir + "\\" + narrow(fd.cFileName)).c_str());
      } while (::FindNextFileW(f, &fd));

      ::FindClose(f);
    }

    std::string exeName() {
      return env::getExeName();
    }

    bool fileExists(const std::string& path) {
      const DWORD a = ::GetFileAttributesW(widen(path).c_str());
      return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }

    void removeFile(const std::string& path) {
      ::DeleteFileW(widen(path).c_str());
    }

    /// Opens the journal for appends (docs/state-cache-journal.md §3). Our header: Ready.
    /// Never truncates a file with our header, because another process (a second client) may
    /// be appending; a torn tail stays and the parser resyncs past it. Missing: created
    /// exclusively with the header. Shorter than the header: another process is creating it,
    /// so wait once; still short (its creator died) or foreign (bad header, older format,
    /// another key signature): removed and created anew. A newer d9mt's: Newer, untouched.
    statecache::JournalOpen openJournalFile(const std::string& path, const std::vector<uint8_t>& header) {
      using statecache::JournalOpen;
      for (int attempt = 0; attempt < 2; attempt++) {
        HANDLE h = ::CreateFileW(widen(path).c_str(), GENERIC_READ,
          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
          std::vector<uint8_t> head(header.size(), uint8_t(0u));
          DWORD n = 0u;
          const bool read = ::ReadFile(h, head.data(), DWORD(head.size()), &n, nullptr);
          ::CloseHandle(h);
          if (!read)
            return JournalOpen::Failed;
          if (n == head.size() && head == header)
            return JournalOpen::Ready;
          if (n >= 12u && !std::memcmp(head.data(), header.data(), 8u)
           && *reinterpret_cast<const uint32_t*>(head.data() + 8u) > statecache::JournalVersion)
            return JournalOpen::Newer;
          if (n < head.size() && !attempt) {
            ::Sleep(5);
            continue;
          }
          ::DeleteFileW(widen(path).c_str());
        } else if (::GetLastError() != ERROR_FILE_NOT_FOUND) {
          return JournalOpen::Failed;
        }

        h = ::CreateFileW(widen(path).c_str(), GENERIC_WRITE,
          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
          if (::GetLastError() == ERROR_FILE_EXISTS)
            continue;   // another process created it first: read its header
          return JournalOpen::Failed;
        }
        DWORD n = 0u;
        const bool ok = ::WriteFile(h, header.data(), DWORD(header.size()), &n, nullptr) && n == header.size();
        ::CloseHandle(h);
        return ok ? JournalOpen::Ready : JournalOpen::Failed;
      }
      return JournalOpen::Busy;
    }

    /// The journal lock: an exclusive lock on one byte far past the end (JournalLockOffset),
    /// held around each append and around write()'s re-read and removal. Without it two
    /// clients' appends can land at the same end: Wine writes a FILE_APPEND_DATA handle at an
    /// end it read before, so one batch overwrote the other (n013-perf journal-wine: 0.8% of
    /// the records lost across two wineservers, 12% in one, 0 with the lock in both). Never
    /// waits long: up to JournalLockWaitMs of 1 ms retries, then Busy (the caller keeps the
    /// records for the next intake). Gone if the file is gone or was removed while we waited
    /// (another process's write): the caller opens it again, so records never land in a
    /// journal that is about to disappear or has no header.
    using JournalFd = HANDLE;
    const JournalFd NoJournalFd = INVALID_HANDLE_VALUE;

    OVERLAPPED journalLockRange() {
      OVERLAPPED ov = { };
      ov.Offset     = DWORD(statecache::JournalLockOffset);
      ov.OffsetHigh = DWORD(statecache::JournalLockOffset >> 32);
      return ov;
    }

    void unlockJournal(JournalFd h) {
      OVERLAPPED ov = journalLockRange();
      ::UnlockFileEx(h, 0u, 1u, 0u, &ov);
      ::CloseHandle(h);
    }

    statecache::JournalAppend lockJournal(const std::string& path, JournalFd& out) {
      using statecache::JournalAppend;
      out = NoJournalFd;
      HANDLE h = ::CreateFileW(widen(path).c_str(), GENERIC_READ | FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE)
        return ::GetLastError() == ERROR_FILE_NOT_FOUND ? JournalAppend::Gone : JournalAppend::Failed;

      OVERLAPPED ov = journalLockRange();
      const ULONGLONG deadline = ::GetTickCount64() + statecache::JournalLockWaitMs;
      bool locked = false;
      while (!(locked = ::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0u, 1u, 0u, &ov))) {
        const DWORD err = ::GetLastError();
        if ((err != ERROR_LOCK_VIOLATION && err != ERROR_IO_PENDING) || ::GetTickCount64() >= deadline)
          break;
        ::Sleep(1);
      }
      if (!locked) {
        ::CloseHandle(h);
        return JournalAppend::Busy;
      }

      // Removed while we waited for the lock (write()'s removal holds it): append to the new one.
      FILE_STANDARD_INFO si = { };
      if (::GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof(si)) && (si.DeletePending || !si.NumberOfLinks)) {
        unlockJournal(h);
        return JournalAppend::Gone;
      }
      out = h;
      return JournalAppend::Ok;
    }

    bool writeLocked(JournalFd h, const std::vector<uint8_t>& data) {
      DWORD n = 0u;
      return ::WriteFile(h, data.data(), DWORD(data.size()), &n, nullptr) && n == data.size();
    }

    void* openCurrentThread() {
      return ::OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, ::GetCurrentThreadId());
    }

    void setThreadPriorityNormal(void* handle) {
      if (handle)
        ::SetThreadPriority(HANDLE(handle), THREAD_PRIORITY_NORMAL);
    }

    void setCurrentThreadPriorityLowest() {
      ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    }

    void closeThreadHandle(void* handle) {
      if (handle)
        ::CloseHandle(HANDLE(handle));
    }

    void nameThread(const char* name) {
      env::setThreadName(name);
    }

#else

    std::string unixToPlatform(const std::string& unixPath) {
      return unixPath;
    }

    std::string unixHome() {
      return getEnv("HOME");
    }

    bool dirExists(const std::string& path) {
      struct stat st;
      return !::stat(path.c_str(), &st) && S_ISDIR(st.st_mode);
    }

    bool makeDirs(const std::string& path) {
      for (size_t i = 1u; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '/')
          ::mkdir(path.substr(0u, i).c_str(), 0755);
      }
      return dirExists(path);
    }

    bool readAll(const std::string& path, std::vector<uint8_t>& out) {
      out.clear();
      FILE* f = std::fopen(path.c_str(), "rb");
      if (!f)
        return false;

      bool ok = !std::fseek(f, 0, SEEK_END);
      const long size = ok ? std::ftell(f) : -1;
      ok = ok && size >= 0 && size_t(size) <= MaxFileBytes && !std::fseek(f, 0, SEEK_SET);

      if (ok) {
        out.resize(size_t(size));
        ok = std::fread(out.data(), 1u, out.size(), f) == out.size();
      }

      std::fclose(f);
      if (!ok)
        out.clear();
      return ok;
    }

    bool writeAtomic(const std::string& path, const void* data, size_t size, bool durable) {
      const std::string tmp = path + ".tmp-" + std::to_string(::getpid()) + "-" + std::to_string(++g_tmpSeq);
      const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (fd < 0)
        return false;

      bool ok = true;
      size_t done = 0u;
      while (ok && done < size) {
        const ssize_t n = ::write(fd, static_cast<const uint8_t*>(data) + done, size - done);
        ok = n > 0;
        done += ok ? size_t(n) : 0u;
      }

      ok = ok && (!durable || !::fsync(fd));
      ok = !::close(fd) && ok;
      ok = ok && !::rename(tmp.c_str(), path.c_str());

      if (!ok)
        ::unlink(tmp.c_str());
      return ok;
    }

    void removeStaleTemps(const std::string& file) {
      const std::string dir = parentOf(file);
      const std::string prefix = leafOf(file) + ".tmp-";
      DIR* d = ::opendir(dir.c_str());
      if (!d)
        return;

      const time_t now = std::time(nullptr);
      while (dirent* e = ::readdir(d)) {
        if (std::strncmp(e->d_name, prefix.c_str(), prefix.size()))
          continue;
        const std::string p = dir + "/" + e->d_name;
        struct stat st;
        if (!::stat(p.c_str(), &st) && now - st.st_mtime > 600)
          ::unlink(p.c_str());
      }

      ::closedir(d);
    }

    std::string exeName() {
      const std::string v = getEnv("D9MT_STATE_CACHE_EXE");
      return v.empty() ? std::string("native-test") : v;
    }

    bool fileExists(const std::string& path) {
      struct stat st;
      return !::stat(path.c_str(), &st) && S_ISREG(st.st_mode);
    }

    void removeFile(const std::string& path) {
      ::unlink(path.c_str());
    }

    // As the Win32 openJournalFile.
    statecache::JournalOpen openJournalFile(const std::string& path, const std::vector<uint8_t>& header) {
      using statecache::JournalOpen;
      for (int attempt = 0; attempt < 2; attempt++) {
        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd >= 0) {
          std::vector<uint8_t> head(header.size(), uint8_t(0u));
          const ssize_t n = ::pread(fd, head.data(), head.size(), 0);
          ::close(fd);
          if (n < 0)
            return JournalOpen::Failed;
          if (size_t(n) == head.size() && head == header)
            return JournalOpen::Ready;
          if (n >= 12 && !std::memcmp(head.data(), header.data(), 8u)
           && *reinterpret_cast<const uint32_t*>(head.data() + 8u) > statecache::JournalVersion)
            return JournalOpen::Newer;
          if (size_t(n) < head.size() && !attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
          }
          ::unlink(path.c_str());
        } else if (errno != ENOENT) {
          return JournalOpen::Failed;
        }

        fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) {
          if (errno == EEXIST)
            continue;   // another process created it first: read its header
          return JournalOpen::Failed;
        }
        bool ok = ::write(fd, header.data(), header.size()) == ssize_t(header.size());
        ok = !::close(fd) && ok;
        return ok ? JournalOpen::Ready : JournalOpen::Failed;
      }
      return JournalOpen::Busy;
    }

    // As the Win32 journal lock, with flock (a native O_APPEND write is atomic anyway; the lock
    // keeps the two paths' rules the same, Busy included). flock locks don't meet Wine's
    // LockFileEx locks (fcntl ranges): only a native test next to a Wine process would see two
    // unrelated locks, never the driver (one build is either Win32 or native).
    using JournalFd = int;
    const JournalFd NoJournalFd = -1;

    void unlockJournal(JournalFd fd) {
      ::flock(fd, LOCK_UN);
      ::close(fd);
    }

    statecache::JournalAppend lockJournal(const std::string& path, JournalFd& out) {
      using statecache::JournalAppend;
      out = NoJournalFd;
      const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND);
      if (fd < 0)
        return errno == ENOENT ? JournalAppend::Gone : JournalAppend::Failed;

      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(statecache::JournalLockWaitMs);
      bool locked = false;
      while (!(locked = !::flock(fd, LOCK_EX | LOCK_NB))) {
        if (errno != EWOULDBLOCK || std::chrono::steady_clock::now() >= deadline)
          break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (!locked) {
        ::close(fd);
        return JournalAppend::Busy;
      }

      struct stat st;
      if (!::fstat(fd, &st) && !st.st_nlink) {
        unlockJournal(fd);
        return JournalAppend::Gone;
      }
      out = fd;
      return JournalAppend::Ok;
    }

    bool writeLocked(JournalFd fd, const std::vector<uint8_t>& data) {
      return ::write(fd, data.data(), data.size()) == ssize_t(data.size());
    }

    // Thread priorities are Win32 (Wine) only; natively the boost is counted.
    void* openCurrentThread() { return nullptr; }
    void setThreadPriorityNormal(void*) { }
    void setCurrentThreadPriorityLowest() { }
    void closeThreadHandle(void*) { }

    void nameThread(const char*) { }

#endif

    /// The guard's small files (marker, trip count), replaced atomically:
    /// written to a temp file, then renamed over the old one, so a crash
    /// mid-write leaves the old file, never a torn one. No flush: they only
    /// have to survive the process, not the OS (the page cache keeps them).
    bool writeSmallFileAtomic(const std::string& path, const std::string& text) {
      return writeAtomic(path, text.data(), text.size(), false);
    }

    ShaderRef shaderRef(MtlShaderStage stage, const MtlShaderStateId& id) {
      ShaderRef ref;
      ref.stage  = stage == MtlShaderStage::Vertex ? 0u : 1u;
      ref.origin = id.origin;
      std::memcpy(ref.sha, id.sha, sizeof(ref.sha));
      return ref;
    }

    const char* statusName(ParseStatus s) {
      switch (s) {
        case ParseStatus::Ok:           return "ok";
        case ParseStatus::Empty:        return "new";
        case ParseStatus::BadHeader:    return "bad-header";
        case ParseStatus::OlderVersion: return "older-version";
        case ParseStatus::NewerVersion: return "newer-version";
        case ParseStatus::KeyMismatch:  return "key-changed";
        case ParseStatus::Migrated:     return "migrated";
      }
      return "?";
    }

    /// The guard marker: "d9mt-prewarm 1", "trips <n>", then one identity
    /// hash (16 hex digits) per job that was in flight. Anything unreadable
    /// counts as a marker with no suspects.
    void parseMarker(const std::vector<uint8_t>& data, uint32_t& trips, std::unordered_set<uint64_t>& suspects) {
      const std::string text(data.begin(), data.end());
      size_t pos = 0u;
      while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos)
          end = text.size();
        const std::string line = text.substr(pos, end - pos);
        pos = end + 1u;

        if (!line.compare(0u, 6u, "trips ")) {
          trips = uint32_t(std::min<unsigned long>(std::strtoul(line.c_str() + 6, nullptr, 10), 1000u));
        } else if (line.size() == 16u && line.find_first_not_of("0123456789abcdef") == std::string::npos) {
          const uint64_t h = std::strtoull(line.c_str(), nullptr, 16);
          if (h)
            suspects.insert(h);
        }
      }
    }

  }


  bool MtlStateCache::resolveConfig(MtlStateCacheConfig& config, std::string& reason) {
    const std::string override = getEnv("D9MT_STATE_CACHE");

    if (override == "0") {
      reason = "off (D9MT_STATE_CACHE=0)";
      return false;
    }

    // Numbers: anything that isn't one leaves the default.
    unsigned long n = 0u;

    if (parseNumber(getEnv("D9MT_STATE_CACHE_THREADS"), n))
      config.threads = uint32_t(std::min<unsigned long>(n, MaxPrewarmThreads));

    if (parseNumber(getEnv("D9MT_STATE_CACHE_MAX"), n) && n)
      config.maxEntries = uint32_t(std::clamp<unsigned long>(n, MinMaxEntries, MaxMaxEntries));

#ifdef D9MT_STATE_CACHE_TESTING
    // Test builds only (STATE_CACHE_TESTING=1 scripts/build-driver.sh).
    config.noValidate = getEnv("D9MT_STATE_CACHE_TEST_NO_VALIDATE") == "1";
#endif

    config.cpus = dxvk::thread::hardware_concurrency();
    config.eagerPrewarm = getEnv("D9MT_STATE_CACHE_EAGER_PREWARM") == "1";
    config.shaderStore  = getEnv("D9MT_STATE_CACHE_SHADER_STORE") == "1";

    if ((config.offline = getEnv("D9MT_STATE_CACHE_OFFLINE") == "1")) {
      // Nothing to yield to, and a session that never builds would never end.
      config.threads      = offlinePrewarmThreads(config.cpus);
      config.eagerPrewarm = true;
      config.shaderStore  = false;
    }

    const std::string seed = getEnv("D9MT_STATE_CACHE_SEED");

    if (isWindowsAbsolute(seed)) {
      config.seedFile = config.seedDisplayPath = seed;
    } else if (isUnixAbsolute(seed)) {
      config.seedDisplayPath = normalizeUnixPath(seed);
      config.seedFile = unixToPlatform(config.seedDisplayPath);
    } else if (!seed.empty()) {
      Logger::warn(str::format("STATECACHE ignoring D9MT_STATE_CACHE_SEED=", seed, ": not an absolute path"));
    }

    const std::string fileName = sanitizeName(exeName()) + ".d9mtstate";
    std::string unixPath;

    if (!override.empty()) {
      if (isWindowsAbsolute(override)) {
        // A Windows path, used as is.
        config.file = endsWith(override, ".d9mtstate")
          ? override : override + "\\" + fileName;
        config.displayPath = config.file;
        return true;
      }

      if (isUnixAbsolute(override))
        unixPath = normalizeUnixPath(override);
      else
        Logger::warn(str::format("STATECACHE ignoring D9MT_STATE_CACHE=", override,
          ": not an absolute path; using the default location"));
    }

    if (unixPath.empty()) {
      // 1. Next to the AIR cache and PSO archives, the macOS user cache dir
      //    (confstr _CS_DARWIN_USER_CACHE_DIR): launchd's TMPDIR is
      //    /var/folders/<a>/<b>/T/ and that dir is its sibling C/. Only if
      //    the Windows side sees TMPDIR (CrossOver's Wine doesn't pass it).
      // 2. ~/Library/Caches/d9mt/state, from Wine's WINEHOMEDIR.
      const std::string tmp = normalizeUnixPath(getEnv("TMPDIR"));

      if (tmp.find("/var/folders/") != std::string::npos && endsWith(tmp, "/T")) {
        const std::string cacheDir = tmp.substr(0u, tmp.size() - 1u) + "C";
        if (dirExists(unixToPlatform(cacheDir + "/d9mt")))
          unixPath = cacheDir + "/d9mt/state";
      }

      if (unixPath.empty()) {
        const std::string home = normalizeUnixPath(unixHome());
        if (home.size() > 1u && home[0] == '/' && dirExists(unixToPlatform(home + "/Library/Caches")))
          unixPath = home + "/Library/Caches/d9mt/state";
      }

      if (unixPath.empty()) {
        reason = "off (no cache dir: no usable TMPDIR or ~/Library/Caches; set D9MT_STATE_CACHE)";
        return false;
      }
    }

    if (!endsWith(unixPath, ".d9mtstate"))
      unixPath += "/" + fileName;

    config.displayPath = unixPath;
    config.file = unixToPlatform(unixPath);
    return true;
  }


  MtlStateCache::MtlStateCache(MtlStateCacheBackend* pBackend, const MtlStateCacheConfig& config)
  : m_backend(pBackend), m_config(config) {
    m_config.threads = std::min(m_config.threads, m_config.offline ? MaxOfflineThreads : MaxPrewarmThreads);
    m_storeOn.store(m_config.shaderStore && m_config.shaderOptions.size() <= MaxShaderOptionBytes);

    m_writer = dxvk::thread([this] { writerMain(); });
    m_writer.set_priority(ThreadPriority::Lowest);

    for (uint32_t i = 0u; i < m_config.threads; i++) {
      m_prewarmThreads.emplace_back([this, i] { prewarmMain(i); });
      if (!m_config.offline)
        m_prewarmThreads.back().set_priority(ThreadPriority::Lowest);
    }
  }


  MtlStateCache::~MtlStateCache() {
    shutdown();

    if (!this_thread::isInModuleDetachment()) {
      for (PrewarmSlot& slot : m_slots)
        closeThreadHandle(std::exchange(slot.handle, nullptr));
    }
  }


  void MtlStateCache::boostPrewarm(MtlCompileTask* pPso) {
    if (m_stopped.load(std::memory_order_relaxed))
      return;

    for (uint32_t i = 0u; i < m_config.threads; i++) {
      PrewarmSlot& slot = m_slots[i];

      if (slot.running.load(std::memory_order_acquire) == pPso && !slot.boosted.exchange(true)) {
        // The thread resets itself to the lowest priority after the build.
        // If it finished just now, it runs (at most) its next build at
        // normal priority before it resets.
        setThreadPriorityNormal(slot.handle);
        m_boosts.fetch_add(1u, std::memory_order_relaxed);
      }
    }
  }


  void MtlStateCache::announce(
          MtlShaderStage        stage,
    const MtlShaderStateId&     id,
          MtlStateCacheShader*  pShader) {
    if (!id.origin || !pShader || m_stopped.load(std::memory_order_relaxed))
      return;

    const ShaderRef ref = shaderRef(stage, id);
    uint32_t ready = 0u;

    { std::lock_guard lock(m_mutex);
      if (m_stopped.load(std::memory_order_relaxed) || m_sealed)
        return;

      MtlStateCacheShader*& shader = m_shaders[ref];
      if (shader)
        return;

      shader = pShader;

      if (m_indexBuilt)
        ready = m_index.announce(ref);
    }

    if (ready)
      m_prewarmCond.notify_all();
  }


  void MtlStateCache::storeShader(
          MtlShaderStage        stage,
    const MtlShaderStateId&     id,
    const void*                 pCode,
          size_t                size) {
    if (!storesShaders() || id.origin != uint8_t(Origin::D3D9) || m_stopped.load(std::memory_order_relaxed))
      return;

    const ShaderRef ref = shaderRef(stage, id);
    const uint8_t* code = static_cast<const uint8_t*>(pCode);

    std::lock_guard lock(m_storeMutex);

    // Checked again: stopShaderStore() clears m_newShaders under this lock.
    if (!storesShaders() || m_knownShaders.count(ref) || m_newShaders.count(ref))
      return;

    if (!storableSize(size) || m_newShaderBytes + size > m_config.shaderStoreBytes) {
      m_shadersNotKept.fetch_add(1u, std::memory_order_relaxed);
      return;
    }

    m_newShaders.emplace(ref, std::vector<uint8_t>(code, code + size));
    m_newShaderBytes += size;
  }


  void MtlStateCache::setShaderFactory(ShaderFactory factory) {
    if (!storesShaders())
      return;

    { std::lock_guard lock(m_writerMutex);
      m_shaderFactory = std::move(factory);
    }
    m_writerCond.notify_all();
  }


  void MtlStateCache::record(
    const uint8_t*            pState,
    const MtlShaderFunction*  pVs,
    const MtlShaderFunction*  pFs,
          MtlCompileTask*     pPso,
          MtlPsoUse           use,
          uint64_t            demandNs) {
    if (unlikely(m_stopped.load(std::memory_order_relaxed)))
      return;

    // A flat pixel shader (D3DSHADE_FLAT) is never recorded: replay and
    // prewarm know only Gouraud functions.
    if (!pVs || !pVs->stateId.origin || (pFs && (!pFs->stateId.origin || pFs->flat)) || !pPso) {
      m_unrecorded.fetch_add(1u, std::memory_order_relaxed);
      return;
    }

    switch (use) {
      case MtlPsoUse::Miss: m_misses.fetch_add(1u, std::memory_order_relaxed); break;
      case MtlPsoUse::Hit:  m_hits.fetch_add(1u, std::memory_order_relaxed);   break;
      case MtlPsoUse::Late: m_late.fetch_add(1u, std::memory_order_relaxed);   break;
    }

    Record r;
    r.entry.vsOrigin = pVs->stateId.origin;
    std::memcpy(r.entry.vsSha, pVs->stateId.sha, sizeof(r.entry.vsSha));

    if (pFs) {
      r.entry.psOrigin = pFs->stateId.origin;
      r.entry.psLinked = pFs->stateId.linked;
      std::memcpy(r.entry.psSha, pFs->stateId.sha, sizeof(r.entry.psSha));
    }

    std::memcpy(r.entry.key, pState, KeyBytes);

    const uint64_t ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
      Clock::now() - m_t0).count());
    r.entry.firstUseMs = uint32_t(std::min<uint64_t>(ms, ~0u));

    r.pso = pPso;
    r.use = uint8_t(use);

    if (unlikely(demandNs)) {
      r.demandNs = demandNs;
      for (const MtlShaderFunction* fn : { pVs, pFs }) {
        if (fn && fn->task != nullptr && fn->task->isDone())
          r.shaderReadyNs = std::max(r.shaderReadyNs, fn->task->times.doneNs);
      }
    }

    if (!m_ring.push(r))
      m_ringDrops.fetch_add(1u, std::memory_order_relaxed);
  }


  void MtlStateCache::shutdown() {
    if (m_stopped.exchange(true))
      return;
    ExitScope trace("state-cache enter", "state-cache leave");

    // Process exit (ExitProcess has already killed every other thread, which
    // may have died holding m_mutex or the writer's lock): no join, no lock,
    // no IO. The threads are detached so their objects can go; the marker
    // stays, which costs at most the in-flight entries next session.
    if (unlikely(this_thread::isInModuleDetachment())) {
      m_stop.store(true);
      for (auto& t : m_prewarmThreads)
        t.detach();
      m_writer.detach();
      return;
    }

    // Prewarm first, so the writer sees every failure; then the writer,
    // which drains the ring and writes the file once more.
    { std::lock_guard lock(m_mutex);
      m_stop.store(true);
    }
    m_prewarmCond.notify_all();

    for (auto& t : m_prewarmThreads)
      t.join();
    m_prewarmThreads.clear();

    // A clean shutdown: whatever the prewarm did, it didn't crash us.
    { std::lock_guard lock(m_markerMutex);
      if (m_markerOnDisk) {
        removeFile(markerPath());
        m_markerOnDisk = false;
      }
    }

    { std::lock_guard lock(m_writerMutex);
      m_stopWriter = true;
    }
    m_writerCond.notify_all();

    m_writer.join();

    // Drop every shader pointer and pipeline reference while the device
    // and its compiler are still alive.
    Record r;
    while (m_ring.pop(r))
      r.pso = nullptr;

    m_pendingRecords.clear();

    if (m_config.shaderStore) {
      stopShaderStore();
      m_shaderFactory = nullptr;
    }

    std::lock_guard lock(m_mutex);
    m_shaders.clear();
    m_index = PrewarmIndex();
  }


  bool MtlStateCache::waitPrewarmIdle(uint32_t timeoutMs) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    std::unique_lock lock(m_mutex);

    while (!m_stop.load() && !(m_indexBuilt && !m_index.readyCount() && !m_activeJobs)) {
      const auto now = Clock::now();
      if (now >= deadline)
        return false;
      m_prewarmCond.wait_for(lock, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
        + std::chrono::milliseconds(1));
    }

    return true;
  }


  std::vector<ShaderRef> MtlStateCache::neededShaders() {
    std::unique_lock lock(m_mutex);
    m_prewarmCond.wait(lock, [this] { return m_indexBuilt || m_stop.load(); });
    return m_needed;
  }


  void MtlStateCache::seal() {
    { std::lock_guard lock(m_mutex);
      m_sealed = true;
    }
    m_prewarmCond.notify_all();
  }


  void MtlStateCache::cancel() {
    std::lock_guard lock(m_mutex);
    m_cancelled = true;
  }


  PrewarmPhase MtlStateCache::phaseLocked() const {
    if (m_cancelled)
      return m_activeJobs ? PrewarmPhase::Running : PrewarmPhase::Cancelled;
    if (!m_sealed || !m_indexBuilt)
      return PrewarmPhase::Open;
    return m_activeJobs || m_index.readyCount() ? PrewarmPhase::Running : PrewarmPhase::Done;
  }


  PrewarmProgress MtlStateCache::progress() {
    std::lock_guard lock(m_mutex);
    PrewarmProgress p = m_progress;
    p.phase       = phaseLocked();
    p.total       = uint32_t(m_index.indexedCount());
    p.unavailable = m_sealed ? uint32_t(m_index.waitingCount()) : 0u;
    return p;
  }


  MtlCacheFlush MtlStateCache::flush() {
    std::vector<MtlStateCacheShader*> vertexShaders;
    bool cancelled;
    { std::lock_guard lock(m_mutex);
      const PrewarmPhase phase = phaseLocked();
      if (phase != PrewarmPhase::Done && phase != PrewarmPhase::Cancelled)
        return MtlCacheFlush();
      cancelled = phase == PrewarmPhase::Cancelled;

      // The game's create call compiles a vertex shader too, with or without a pipeline.
      if (!cancelled) {
        for (const auto& s : m_shaders) {
          if (!s.first.stage && s.first.origin == uint8_t(Origin::D3D9))
            vertexShaders.push_back(s.second);
        }
      }
    }

    for (MtlStateCacheShader* shader : vertexShaders)
      finishFunction(shader->prewarmFunction(nullptr).ptr());

    return m_backend->flushCaches(cancelled);
  }


  MtlStateCache::Stats MtlStateCache::stats() {
    Stats s;
    s.hits       = m_hits.load();
    s.late       = m_late.load();
    s.misses     = m_misses.load();
    s.unrecorded = m_unrecorded.load();
    s.ringDrops  = m_ringDrops.load();
    s.recorded   = m_recorded.load();
    s.built      = m_built.load();
    s.dup        = m_dup.load();
    s.failed     = m_failedCount.load();
    s.skipped    = m_skipped.load();
    s.writes     = m_writes.load();
    s.entries    = m_entries.load();
    s.invalid    = m_invalid.load();
    s.boosts     = m_boosts.load();
    s.guardTripped = m_guardTripped.load();
    s.suspects     = m_suspects.load();
    s.unknownSuspects = m_unknownSuspects.load();
    s.trips        = m_loadTrips.load();
    s.fileDropped  = m_fileDropped.load();
    s.prewarmOff   = m_prewarmOff.load();
    s.journaled       = m_journalRecords.load();
    s.journalReplayed = m_journalReplayed.load();
    s.seeded          = m_seeded.load();
    s.storeLoaded      = m_storeLoaded.load();
    s.storedShaders    = m_storeRecords.load();
    s.shadersPrewarmed = m_shadersPrewarmed.load();
    s.shadersWritten   = m_shadersWritten.load();
    return s;
  }


  struct MtlStateCache::MissProfile {
    Database loaded;
    std::array<uint64_t, NewPair + 1> counts = {};
    uint64_t classified = 0u;
    uint64_t fromLoad = 0u;
    uint64_t fromSession = 0u;

    // A miss or late use whose build or wait isn't over.
    struct Pending {
      Rc<MtlCompileTask> pso;
      MissTiming         timing;
    };
    std::vector<Pending> pending;

    void addTiming(const Record& r, uint32_t fields) {
      if (!r.demandNs)
        return;
      MissTiming t;
      t.id            = identityHash(r.entry);
      t.late          = r.use == uint8_t(MtlPsoUse::Late);
      t.fields        = fields;
      t.shaderReadyNs = r.shaderReadyNs;
      t.registeredNs  = r.pso->times.registeredNs;
      t.queuedNs      = r.pso->times.queuedNs;
      t.demandNs      = r.demandNs;
      pending.push_back({ r.pso, t });
    }

    // Logs the finished ones; at the end, the others as they are.
    void logTimings(MtlStateCacheBackend* backend, uint64_t originNs, bool final) {
      size_t kept = 0u;
      for (Pending& p : pending) {
        if (p.pso->isSettled()) {
          p.timing.doneNs  = p.pso->times.doneNs;
          p.timing.buildNs = backend->psoBuildNs(p.pso.ptr());
          p.timing.waitNs  = p.pso->waitedNs();
          p.timing.state   = backend->psoSucceeded(p.pso.ptr()) ? "ok" : "failed";
        } else if (!final) {
          std::swap(pending[kept++], p);
          continue;
        }
        Logger::info(missTimingLine(p.timing, originNs));
      }
      pending.resize(kept);
    }

    uint32_t classify(const Entry& miss, const Database& db) {
      const auto match = classifyMiss(miss, db.entries());
      const char* source = "none";
      if (match.nearest) {
        if (loaded.get(*match.nearest)) {
          source = "loaded";
          fromLoad++;
        } else {
          source = "session";
          fromSession++;
        }
      }
      counts[match.fields]++;
      classified++;
      Logger::info(str::format("STATECACHE miss ms=", miss.firstUseMs,
        " class=", missClassName(match.fields), " source=", source));
      return match.fields;
    }

    void log(const Stats& s, bool final) const {
      const uint64_t gap = s.misses - classified;
      if (final) {
        for (uint64_t i = 0; i < gap; i++)
          Logger::info("STATECACHE miss class=ring-drop source=unknown");
      }
      for (uint32_t i = 0; i < counts.size(); i++) {
        if (counts[i])
          Logger::info(str::format("STATECACHE class ", missClassName(i), "=", counts[i]));
      }
      Logger::info(str::format("STATECACHE summary misses=", s.misses, " classified=", classified,
        " loaded=", fromLoad, " session=", fromSession, " ringDrops=", s.ringDrops,
        final ? " ring-drop=" : " outstanding=", gap, " incomplete=", int(s.ringDrops || gap),
        final ? " (final)" : ""));
    }
  };


  void MtlStateCache::writerMain() {
    nameThread("d9mt-statecache");
    load();

    if (m_config.shaderStore)
      loadShaderStore();

    // Before the first append: openJournal() replaces a journal with another key signature.
    if (m_migrated && !m_readOnly)
      write();

    std::unique_ptr<MissProfile> profile;
    if (dxvk::profileEnabled()) {
      profile = std::make_unique<MissProfile>();
      profile->loaded = m_db;
    }

    while (true) {
      ShaderFactory factory;

      { std::unique_lock lock(m_writerMutex);
        // 250 ms normally; 20 ms right after a big intake, so a burst of
        // misses doesn't overflow the record ring.
        const auto poll = std::chrono::milliseconds(m_lastIntake >= 256u ? 20 : 250);
        m_writerCond.wait_for(lock, poll, [this] {
          return m_stopWriter || (!m_storedShaders.empty() && m_shaderFactory);
        });

        if (m_stopWriter)
          break;

        if (!m_storedShaders.empty())
          factory = m_shaderFactory;
      }

      if (factory)
        prewarmStoredShaders(factory);

      intake(false, profile.get());

      const auto now = Clock::now();

      if (m_dirty && !m_readOnly
       && (now - m_lastChange >= std::chrono::milliseconds(m_config.writeDebounceMs) || now - m_lastWrite >= WriteMaxInterval))
        write();

      if (now - m_lastLog >= LogInterval)
        logUse(false, profile.get());
    }

    intake(true, profile.get());

    if (m_dirty && !m_readOnly)
      write();

    logUse(true, profile.get());
  }


  void MtlStateCache::load() {
    const auto t0 = Clock::now();
    const std::string& file = m_config.file;

    if (!m_config.offline) {
      makeDirs(parentOf(file));
      removeStaleTemps(file);
      removeStaleTemps(markerPath());
      removeStaleTemps(tripsPath());
    }

    // Crash-loop guard: the marker outlived the last session, which ended
    // while prewarm jobs were running: a crash, a kill, or simply an exit
    // without releasing the device (SWTOR quits that way). Only the entries
    // that were in flight are suspects: they are dropped (a draw records
    // them again if they are fine), everything else is kept.
    std::unordered_set<uint64_t> suspects;

    // The trip count survives sessions without prewarm (they can't trip):
    // only a drained prewarm queue resets it.
    { std::vector<uint8_t> trips;
      std::unordered_set<uint64_t> none;
      if (readAll(tripsPath(), trips))
        parseMarker(trips, m_trips, none);
    }

    if (fileExists(markerPath())) {
      std::vector<uint8_t> marker;
      uint32_t markerTrips = 0u;
      readAll(markerPath(), marker);
      parseMarker(marker, markerTrips, suspects);
      m_trips = std::max(m_trips, markerTrips) + 1u;
      m_guardTripped.store(true);

      // Offline, the trip is the next game session's to count.
      if (!m_config.offline) {
        writeSmallFileAtomic(tripsPath(), str::format("trips ", m_trips, "\n"));
        removeFile(markerPath());
      }

      // Persistent trips the suspects don't explain (a crash on another
      // thread, a torn marker): give up on this file. Nothing left to
      // prewarm means nothing left to trip on; this session records afresh.
      if (m_trips >= GuardDropTrips) {
        m_fileDropped.store(true);
        suspects.clear();
        if (!m_config.offline) {
          removeFile(file);
          removeFile(tripsPath());
        }
      }
    }

    m_loadTrips.store(m_trips);

    std::vector<uint8_t> data;
    if (!m_config.offline || !m_fileDropped.load())
      readAll(file, data);

    std::vector<Entry> entries;
    StrideMigration migration;
    migration.from = m_config.staticKeySignature;
    const ParseResult r = parse(data.data(), data.size(), m_config.keySignature, entries, &migration);
    uint32_t invalid = 0u, unused = 0u;
    const char* invalidWhy = "";

    // The journal: what a session that ended without writing recorded (docs/state-cache-journal.md
    // §4). Parsed before the file's entries are filtered: a suspect only it can translate may be
    // the same pipeline as one of them.
    JournalParseResult jr;
    std::vector<Entry> jentries;
    std::vector<uint8_t> jdata;
    const bool journalFound = r.status != ParseStatus::NewerVersion && readAll(journalPath(), jdata);
    if (journalFound)
      jr = parseJournal(jdata.data(), jdata.size(), m_config.keySignature, jentries, &migration);

    m_migrated = r.status == ParseStatus::Migrated || jr.status == ParseStatus::Migrated;
    if (m_migrated)
      translateSuspects(suspects, migration, entries, jentries);

    switch (r.status) {
      case ParseStatus::Ok:
      case ParseStatus::Migrated:
        // Only what the draw path could have built is ever replayed.
        for (const Entry& e : entries) {
          if (!suspects.empty() && suspects.count(identityHash(e))) {
            if (m_dropped.insert(identityHash(e)).second)
              m_suspects.fetch_add(1u, std::memory_order_relaxed);
            continue;
          }

          // From a seed, saved by an older d9mt: only the seed in use brings such entries.
          if (!e.sessionsUsed) {
            unused++;
            continue;
          }

          const char* why = nullptr;
          if (!m_config.noValidate && !m_backend->psoStateValid(e.key, &why)) {
            if (!invalid++)
              invalidWhy = why ? why : "?";
            m_dropped.insert(identityHash(e));   // and not merged back from disk
            continue;
          }
          m_db.merge(e);
        }
        m_invalid.store(invalid);
        m_dirty = r.corrupt || r.truncated || invalid || unused || m_suspects.load() || m_migrated;
        break;

      case ParseStatus::Empty:
        break;

      case ParseStatus::NewerVersion:
        m_readOnly = true;   // never overwrite a newer d9mt's cache
        break;

      case ParseStatus::BadHeader:
      case ParseStatus::OlderVersion:
      case ParseStatus::KeyMismatch:
        m_dirty = true;      // rewritten from this session's records
        break;
    }

    if (m_guardTripped.load()) {
      // A session without prewarm can't trip the guard: at GuardSkipTrips
      // in a row (a crash the suspects didn't explain, or a player who keeps
      // quitting during the prewarm), skip it once; the count carries on,
      // and at GuardDropTrips the file was dropped above.
      // One that ended while a pipeline was building that this session can't name runs without
      // prewarm too.
      m_prewarmOff.store(m_trips == GuardSkipTrips || m_unknownSuspects.load());
      if (m_fileDropped.load()) {
        Logger::warn(str::format("STATECACHE ", m_trips, " sessions in a row ended while prewarm"
          " builds were running: dropped ", m_config.displayPath, "; recording afresh"));
      } else {
        Logger::warn(str::format("STATECACHE the last session ended while prewarm builds were running"
          " (crash, kill, or exit without releasing the device; ", m_trips, " in a row): dropped ",
          m_suspects.load(), " in-flight entries, kept the rest",
          m_unknownSuspects.load() ? str::format("; ", m_unknownSuspects.load(), " more not in the converted file") : std::string(),
          m_prewarmOff.load() ? "; no prewarm this session" : ""));
      }
    }

    if (m_fileDropped.load())
      m_trips = 0u;

    // The journal's entries go through the same filters as the file's.
    uint32_t journalInvalid = 0u;
    if (m_readOnly) {
      m_journalOn = false;
    } else if (journalFound) {
      if (jr.status == ParseStatus::Ok || jr.status == ParseStatus::Migrated) {
        for (const Entry& e : jentries) {
          const uint64_t id = identityHash(e);
          if (m_fileDropped.load() || (!suspects.empty() && suspects.count(id)) || m_dropped.count(id)) {
            m_dropped.insert(id);
            continue;
          }
          if (!e.sessionsUsed)
            continue;
          if (!m_config.noValidate && !m_backend->psoStateValid(e.key, nullptr)) {
            journalInvalid++;
            m_dropped.insert(id);
            continue;
          }
          m_db.merge(e);
          m_journalReplayed.fetch_add(1u, std::memory_order_relaxed);
        }
        m_dirty |= !jentries.empty();
        m_invalid.fetch_add(journalInvalid);
      } else if (jr.status == ParseStatus::NewerVersion) {
        m_journalOn = false;          // a newer d9mt's: neither read nor touched
      } else if (!m_config.offline) {
        removeFile(journalPath());    // bad header, older format, another key layout: useless
      }
    }

    // A session that never wrote the file has the same number as this one would: count
    // past its journal records, so they don't count as used in this session.
    m_session = std::max(r.session, jr.maxSession) + 1u;
    const uint32_t capped = m_db.applyCap(m_config.maxEntries);
    m_dirty |= capped != 0u;

    if (!m_readOnly && !m_config.seedFile.empty())
      mergeSeed(suspects);

    // From here on nothing writes the files.
    if (m_config.offline) {
      m_readOnly  = true;
      m_journalOn = false;
    }

    m_entries.store(m_db.size());

    size_t indexed = 0u, ready = 0u;

    { std::lock_guard lock(m_mutex);
      m_index.build(m_prewarmOff.load() ? std::vector<Entry>() : m_db.entries(), m_session);

      for (const auto& s : m_shaders)
        m_index.announce(s.first);

      if (m_config.offline && !m_prewarmOff.load())
        m_needed = shadersToPrewarm(m_db.entries(), m_session, [] (const ShaderRef&) { return true; });

      m_indexBuilt = true;
      indexed = m_index.indexedCount();
      ready   = m_index.readyCount();
    }

    m_loaded.store(true, std::memory_order_release);
    m_prewarmCond.notify_all();

    Logger::info(str::format("STATECACHE load path=", m_config.displayPath,
      " status=", statusName(r.status), " entries=", m_db.size(),
      " session=", m_session, " prewarmable=", indexed, " readyAtLoad=", ready,
      " corrupt=", r.corrupt, " truncated=", r.truncated, " invalid=", invalid,
      invalid ? str::format(" (first: ", invalidWhy, ")") : std::string(),
      m_migrated ? str::format(" converted=", entries.size() + jentries.size(), " skipped=", r.skipped + jr.skipped)
        : std::string(),
      unused ? str::format(" unusedSeed=", unused) : std::string(),
      " capped=", capped, " max=", m_config.maxEntries,
      m_guardTripped.load() ? " guard=tripped" : "",
      journalFound ? str::format(" journal=", statusName(jr.status), "/", jr.records, "/",
        m_journalReplayed.load(), " corrupt=", jr.corrupt, " torn=", jr.tornBytes,
        journalInvalid ? str::format(" invalid=", journalInvalid) : std::string()) : std::string(),
      " threads=", m_config.threads,
      " ms=", std::chrono::duration<double, std::milli>(Clock::now() - t0).count()));
  }


  void MtlStateCache::translateSuspects(
          std::unordered_set<uint64_t>& suspects,
    const StrideMigration&              migration,
    const std::vector<Entry>&           entries,
    const std::vector<Entry>&           journal) {
    if (suspects.empty())
      return;

    std::unordered_set<uint64_t> known;
    for (const std::vector<Entry>* list : { &entries, &journal }) {
      for (const Entry& e : *list)
        known.insert(identityHash(e));
    }

    std::unordered_set<uint64_t> translated;
    for (uint64_t id : suspects) {
      if (auto e = migration.ids.find(id); e != migration.ids.end())
        translated.insert(e->second);
      else if (!known.count(id))
        m_unknownSuspects.fetch_add(1u, std::memory_order_relaxed);
    }
    suspects.insert(translated.begin(), translated.end());
  }


  void MtlStateCache::mergeSeed(const std::unordered_set<uint64_t>& suspects) {
    const auto t0 = Clock::now();
    if (!m_config.offline)
      removeStaleTemps(seedSkipPath());

    { std::vector<uint8_t> skip;
      uint32_t unused = 0u;
      if (readAll(seedSkipPath(), skip))
        parseMarker(skip, unused, m_seedSkip);
    }

    std::vector<uint8_t> data;
    const bool read = readAll(m_config.seedFile, data);

    std::vector<Entry> entries, candidates;
    const ParseResult r = parse(data.data(), data.size(), m_config.keySignature, entries);
    uint32_t present = 0u, invalid = 0u, skipped = 0u;
    const size_t skipBefore = m_seedSkip.size();

    for (const Entry& e : entries) {
      // The crash-loop guard for a file that can't be rewritten without the entry.
      const uint64_t id = identityHash(e);
      if (m_fileDropped.load() || suspects.count(id))
        m_seedSkip.insert(id);

      if (m_db.get(e)) {
        present++;
      } else if (m_seedSkip.count(id)) {
        skipped++;
      } else if (!m_config.noValidate && !m_backend->psoStateValid(e.key, nullptr)) {
        invalid++;
      } else {
        candidates.push_back(e);
      }
    }

    if (m_seedSkip.size() != skipBefore)
      writeSeedSkip();

    const size_t   usable = candidates.size();
    const uint32_t added  = m_db.seed(std::move(candidates), m_session, m_config.maxEntries);
    m_seeded.store(added);

    const char* status = read ? (data.empty() ? "empty" : statusName(r.status))
      : dirExists(m_config.seedFile) ? "directory"
      : fileExists(m_config.seedFile) ? "unreadable" : "missing";
    const std::string line = str::format("STATECACHE seed path=", m_config.seedDisplayPath,
      " status=", status, " entries=", entries.size(), " added=", added, " present=", present,
      " over=", usable - added, " skipped=", skipped, " invalid=", invalid,
      " corrupt=", r.corrupt, " truncated=", r.truncated,
      " ms=", std::chrono::duration<double, std::milli>(Clock::now() - t0).count());

    if (r.status != ParseStatus::Ok || r.corrupt || r.truncated || invalid)
      Logger::warn(line);
    else
      Logger::info(line);
  }


  void MtlStateCache::writeSeedSkip() {
    if (m_config.offline)
      return;

    std::string text = "d9mt-seedskip 1\n";

    for (uint64_t h : m_seedSkip) {
      char hex[20];
      std::snprintf(hex, sizeof(hex), "%016llx\n", (unsigned long long)h);
      text += hex;
    }

    writeSmallFileAtomic(seedSkipPath(), text);
  }


  void MtlStateCache::stopShaderStore() {
    m_storeOn.store(false);

    std::lock_guard lock(m_storeMutex);
    m_newShaders.clear();
    m_newShaderBytes = 0u;
    m_knownShaders.clear();
  }


  void MtlStateCache::loadShaderStore() {
    const auto t0 = Clock::now();

    // A newer d9mt's cache: its files are left alone, the store included.
    if (m_readOnly || !storesShaders()) {
      stopShaderStore();
      m_storeLoaded.store(true);
      return;
    }

    const std::string path = shaderStorePath();
    removeStaleTemps(path);

    std::vector<uint8_t> data;
    readAll(path, data);

    std::vector<StoredShader> shaders;
    ShaderParseResult r = parseShaders(data, shaders);

    // The guard gave up on the cache file. Creating these shaders may be what ended the
    // sessions, so they go with it. Not a newer d9mt's: this one never created those.
    if (m_fileDropped.load() && r.status != ParseStatus::NewerVersion) {
      removeFile(path);
      shaders.clear();
      data.clear();
      r = ShaderParseResult();
    }

    const size_t records = shaders.size();

    if (r.status == ParseStatus::NewerVersion) {
      stopShaderStore();
    } else {
      // The game may have created some of them already.
      std::lock_guard lock(m_storeMutex);
      for (const StoredShader& s : shaders) {
        m_knownShaders.insert(s.ref);
        if (auto e = m_newShaders.find(s.ref); e != m_newShaders.end()) {
          m_newShaderBytes -= e->second.size();
          m_newShaders.erase(e);
        }
      }
    }

    // Shaders with other options have identities this session can't produce: kept, not created.
    shaders.erase(std::remove_if(shaders.begin(), shaders.end(),
      [this] (const StoredShader& s) { return !s.hasOptions(m_config.shaderOptions); }), shaders.end());
    const size_t usable = shaders.size();

    if (m_config.threads && !m_prewarmOff.load()) {
      m_storeData     = std::move(data);   // the shaders point into its buffer, which moves along
      m_storedShaders = std::move(shaders);
    }

    m_storeRecords.store(records);
    m_storeLoaded.store(true);

    const std::string line = str::format("STATECACHE shaders load path=", m_config.displayPath, ".shaders",
      " status=", statusName(r.status), " shaders=", records, " usable=", usable,
      " corrupt=", r.corrupt, " mismatched=", r.mismatched, " truncated=", r.truncated,
      " ms=", std::chrono::duration<double, std::milli>(Clock::now() - t0).count());

    if (r.corrupt || r.mismatched || r.truncated || r.status == ParseStatus::BadHeader)
      Logger::warn(line);
    else
      Logger::info(line);
  }


  void MtlStateCache::prewarmStoredShaders(const ShaderFactory& factory) {
    const auto t0 = Clock::now();
    std::unordered_map<ShaderRef, const StoredShader*, ShaderRefHash> stored;
    for (const StoredShader& s : m_storedShaders)
      stored.emplace(s.ref, &s);

    std::vector<ShaderRef> refs;
    { std::lock_guard lock(m_mutex);
      refs = shadersToPrewarm(m_db.entries(), m_session, [&] (const ShaderRef& ref) {
        return stored.count(ref) || m_shaders.count(ref);
      });

      // Those the game has created already need nothing more.
      refs.erase(std::remove_if(refs.begin(), refs.end(),
        [this] (const ShaderRef& ref) { return m_shaders.count(ref) != 0u; }), refs.end());

      // Counts as a prewarm job until every shader exists, so the queue isn't drained before.
      m_activeJobs++;
    }

    // The crash-loop guard: these compiles start before any prewarm job names a pipeline, so a
    // session that ends in them counts as a trip without a suspect. Not after shutdown()
    // removed the marker.
    { std::lock_guard lock(m_markerMutex);
      if (!refs.empty() && !m_stop.load())
        writeMarkerLocked();
    }

    uint32_t created = 0u, failed = 0u;

    for (const ShaderRef& ref : refs) {
      if (m_stop.load())
        break;

      const StoredShader* s = stored.at(ref);
      bool ok = false;
      try {
        ok = factory(ref.stage ? MtlShaderStage::Fragment : MtlShaderStage::Vertex,
          s->code, s->codeBytes);
      } catch (const std::exception& e) {
        Logger::warn(str::format("STATECACHE stored shader: ", e.what()));
      }

      (ok ? created : failed)++;
    }

    const size_t usable = stored.size();
    m_storedShaders = std::vector<StoredShader>();
    m_storeData     = std::vector<uint8_t>();
    m_shadersPrewarmed.store(created);

    { std::lock_guard lock(m_mutex);
      m_activeJobs--;
    }
    m_prewarmCond.notify_all();
    clearMarkerIfDrained();

    Logger::info(str::format("STATECACHE shaders prewarm t=", seconds(), "s created=", created,
      " failed=", failed, " skipped=", usable - created - failed,
      " ms=", std::chrono::duration<double, std::milli>(Clock::now() - t0).count()));
  }


  void MtlStateCache::writeShaderStore() {
    const auto t0 = Clock::now();
    const std::string path = shaderStorePath();

    // Only shaders a recorded pipeline names are written; the others wait in memory.
    const std::vector<ShaderRef> order = shadersByUse(m_db.entries());
    std::unordered_map<ShaderRef, StoredShader, ShaderRefHash> shaders;

    { std::lock_guard lock(m_storeMutex);
      for (const ShaderRef& ref : order) {
        auto e = m_newShaders.find(ref);
        if (e == m_newShaders.end())
          continue;

        StoredShader s;
        s.ref         = ref;
        s.optionBytes = uint8_t(m_config.shaderOptions.size());
        std::copy(m_config.shaderOptions.begin(), m_config.shaderOptions.end(), s.options);
        s.code        = e->second.data();
        s.codeBytes   = uint32_t(e->second.size());
        shaders.emplace(ref, s);
      }
    }

    if (shaders.empty())
      return;

    std::vector<ShaderRef> added;
    for (const auto& s : shaders)
      added.push_back(s.first);

    // Merged with what is on disk now: other processes write it too.
    std::vector<uint8_t> disk;
    std::vector<StoredShader> onDisk;
    readAll(path, disk);

    if (parseShaders(disk, onDisk).status == ParseStatus::NewerVersion) {
      stopShaderStore();
      Logger::info("STATECACHE shaders write skipped: the store was written by a newer d9mt");
      return;
    }

    for (const StoredShader& s : onDisk)
      shaders.emplace(s.ref, s);

    // The shaders of the most recently used pipelines first, then those no pipeline names, so
    // the size cap drops the least useful ones.
    std::vector<StoredShader> list;
    list.reserve(shaders.size());
    for (const ShaderRef& ref : order) {
      if (auto s = shaders.find(ref); s != shaders.end()) {
        list.push_back(s->second);
        shaders.erase(s);
      }
    }
    for (const StoredShader& s : onDisk) {
      if (shaders.erase(s.ref))
        list.push_back(s);
    }

    uint32_t written = 0u, capped = 0u;
    const std::vector<uint8_t> bytes = serializeShaders(list, m_config.shaderStoreBytes, written, capped);

    if (!writeAtomic(path, bytes.data(), bytes.size(), true)) {
      stopShaderStore();
      Logger::warn(str::format("STATECACHE shaders write failed: ", m_config.displayPath, ".shaders"));
      return;
    }

    // Written, or less useful than everything that was: either way done with.
    { std::lock_guard lock(m_storeMutex);
      for (const ShaderRef& ref : added) {
        auto e = m_newShaders.find(ref);
        m_newShaderBytes -= e->second.size();
        m_newShaders.erase(e);
        m_knownShaders.insert(ref);
      }
    }

    m_shadersWritten.store(written);
    Logger::info(str::format("STATECACHE shaders write shaders=", written, " new=", added.size(),
      " capped=", capped, " notKept=", m_shadersNotKept.load(), " bytes=", bytes.size(),
      " ms=", std::chrono::duration<double, std::milli>(Clock::now() - t0).count()));
  }


  bool MtlStateCache::ingest(Record& r) {
    if (!r.pso->isDone())
      return false;

    if (m_backend->psoSucceeded(r.pso.ptr())) {
      if (r.use == uint8_t(MtlPsoUse::Hit))
        m_hitBuildNs.fetch_add(m_backend->psoBuildNs(r.pso.ptr()), std::memory_order_relaxed);

      if (m_db.use(r.entry, m_session))
        m_recorded.fetch_add(1u, std::memory_order_relaxed);

      if (m_journalOn && m_journaled.insert(identityHash(r.entry)).second) {
        if (const Entry* stored = m_db.get(r.entry))
          m_journalPending.push_back(*stored);
      }

      m_dropped.erase(identityHash(r.entry));
      m_dirty = true;
      m_lastChange = Clock::now();
    }

    r.pso = nullptr;
    return true;
  }


  void MtlStateCache::intake(bool final, MissProfile* profile) {
    for (size_t i = 0u; i < m_pendingRecords.size(); ) {
      if (ingest(m_pendingRecords[i])) {
        m_pendingRecords[i] = std::move(m_pendingRecords.back());
        m_pendingRecords.pop_back();
      } else {
        i++;
      }
    }

    Record r;
    m_lastIntake = 0u;

    while (m_ring.pop(r)) {
      m_lastIntake++;
      if (profile && r.use == uint8_t(MtlPsoUse::Miss))
        profile->addTiming(r, profile->classify(r.entry, m_db));
      else if (profile && r.use == uint8_t(MtlPsoUse::Late))
        profile->addTiming(r, classifyMiss(r.entry, m_db.entries()).fields);
      if (!ingest(r))
        m_pendingRecords.push_back(std::move(r));
    }

    if (profile)
      profile->logTimings(m_backend, uint64_t(std::chrono::nanoseconds(m_t0.time_since_epoch()).count()), final);

    // A PSO still building at exit isn't known to work: not recorded.
    if (final)
      m_pendingRecords.clear();

    std::vector<Entry> failed;
    { std::lock_guard lock(m_mutex);
      failed.swap(m_failed);
    }

    // A prewarm build that failed doesn't remove an entry a draw built (and
    // recorded) this session, whichever of the two arrived here first.
    bool seedFailed = false;
    for (const Entry& e : failed) {
      if (m_db.eraseUnlessUsedIn(e, m_session)) {
        m_dropped.insert(identityHash(e));
        // sessionsUsed 0: from the seed, which would bring it back at the next load. The file
        // doesn't have it.
        if (!e.sessionsUsed) {
          seedFailed |= m_seedSkip.insert(identityHash(e)).second;
        } else {
          m_dirty = true;
          m_lastChange = Clock::now();
        }
      }
    }

    if (seedFailed)
      writeSeedSkip();

    if (!m_journalPending.empty())
      appendJournal();

    m_entries.store(m_db.size());
  }


  statecache::JournalOpen MtlStateCache::openJournal(const std::string& path, uint64_t keySignature) {
    return openJournalFile(path, statecache::journalHeader(keySignature));
  }


  statecache::JournalAppend MtlStateCache::appendJournalRecords(const std::string& path, const std::vector<uint8_t>& bytes) {
    JournalFd fd = NoJournalFd;
    const statecache::JournalAppend a = lockJournal(path, fd);
    if (a != statecache::JournalAppend::Ok)
      return a;
    const bool ok = writeLocked(fd, bytes);
    unlockJournal(fd);
    return ok ? statecache::JournalAppend::Ok : statecache::JournalAppend::Failed;
  }


  void MtlStateCache::appendJournal() {
    // Writer thread, once per intake that used new entries: one append, never on the render thread.
    if (!m_journalOn) {
      m_journalPending.clear();
      return;
    }

    // Opening it would replace the converted journal, which no written file has yet.
    if (m_migrated)
      return;

    std::vector<uint8_t> bytes;
    statecache::appendRecords(bytes, m_journalPending);

    bool ok = false;
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
      if (!m_journalReady) {
        const statecache::JournalOpen open = openJournal(journalPath(), m_config.keySignature);
        if (open == statecache::JournalOpen::Busy)
          return;   // another process is creating it: the records stay pending for the next intake
        if (open != statecache::JournalOpen::Ready) {
          const bool newer = open == statecache::JournalOpen::Newer;
          m_journalOn = false;
          Logger::warn(newer
            ? std::string("STATECACHE journal written by a newer d9mt: not appending")
            : str::format("STATECACHE journal unusable: ", m_config.displayPath, ".journal"));
          m_journalPending.clear();
          return;
        }
        m_journalReady = true;
      }
      const statecache::JournalAppend a = appendJournalRecords(journalPath(), bytes);
      if (a == statecache::JournalAppend::Busy)
        return;   // another client holds the lock (or is frozen holding it): next intake
      ok = a == statecache::JournalAppend::Ok;
      // Gone (another process's write removed it): open it again, then retry once.
      m_journalReady = ok;
      if (a == statecache::JournalAppend::Failed)
        break;
    }

    if (ok)
      m_journalRecords.fetch_add(m_journalPending.size(), std::memory_order_relaxed);
    else {
      m_journalOn = false;
      Logger::warn(str::format("STATECACHE journal append failed: ", m_config.displayPath, ".journal"));
    }
    m_journalPending.clear();
  }


  void MtlStateCache::write() {
    const auto t0 = Clock::now();
    uint32_t session = m_session;
    StrideMigration migration;
    migration.from = m_config.staticKeySignature;

    // Another process's entries are checked like ours at load.
    const auto merge = [this] (const std::vector<Entry>& entries) {
      for (const Entry& e : entries) {
        if (e.sessionsUsed && !m_dropped.count(identityHash(e))
         && (m_config.noValidate || m_backend->psoStateValid(e.key, nullptr)))
          m_db.merge(e);
      }
    };

    // Merge what other processes wrote meanwhile.
    std::vector<uint8_t> disk;
    if (readAll(m_config.file, disk)) {
      std::vector<Entry> entries;
      const ParseResult r = parse(disk.data(), disk.size(), m_config.keySignature, entries, &migration);

      if (r.status == ParseStatus::NewerVersion) {
        m_readOnly = true;
        m_journalOn = false;
        if (m_config.shaderStore)
          stopShaderStore();   // never written again: keep no more bytecode
        Logger::info("STATECACHE write skipped: the file was written by a newer d9mt");
        return;
      }

      if (r.status == ParseStatus::Ok || r.status == ParseStatus::Migrated) {
        merge(entries);
        session = std::max(session, r.session);
      }
    }

    // ... and what they journaled since their last write (it is removed below). The journal
    // lock is held from this re-read to the removal, so no other client's append can land in
    // between, in a journal about to be removed. Busy: merged but kept (a later write removes
    // it; replaying it is idempotent).
    JournalFd journalFd = NoJournalFd;
    const bool journalLocked = m_journalOn
      && lockJournal(journalPath(), journalFd) == statecache::JournalAppend::Ok;
    if (m_journalOn) {
      std::vector<uint8_t> jdata;
      if (readAll(journalPath(), jdata)) {
        std::vector<Entry> jentries;
        const JournalParseResult jr = parseJournal(jdata.data(), jdata.size(), m_config.keySignature, jentries, &migration);
        merge(jentries);
        session = std::max(session, jr.maxSession);
      }
    }

    m_db.applyCap(m_config.maxEntries);

    // A seed entry no draw has used stays in memory: the seed brings it back while it is in use.
    std::vector<Entry> used;
    std::copy_if(m_db.entries().begin(), m_db.entries().end(), std::back_inserter(used),
      [] (const Entry& e) { return e.sessionsUsed != 0u; });

    const std::vector<uint8_t> bytes = serialize(used, m_config.keySignature, session);
    const auto now = Clock::now();
    m_lastWrite = now;

    if (!writeAtomic(m_config.file, bytes.data(), bytes.size(), true)) {
      if (journalLocked)
        unlockJournal(journalFd);
      if (++m_writeFailures <= 3u)
        Logger::warn(str::format("STATECACHE write failed: ", m_config.displayPath));
      m_lastChange = now;   // the next try waits another debounce
      return;
    }

    m_dirty = false;
    m_migrated = false;
    m_journalPending.clear();
    m_writes.fetch_add(1u, std::memory_order_relaxed);

    // Everything journaled is in the file now. A crash between the rename and this only
    // replays records the file already has (merge is a union).
    if (journalLocked) {
      removeFile(journalPath());
      unlockJournal(journalFd);
      m_journalReady = false;
    }
    m_entries.store(m_db.size());

    Logger::info(str::format("STATECACHE write entries=", used.size(), " bytes=", bytes.size(),
      " ms=", std::chrono::duration<double, std::milli>(Clock::now() - t0).count()));

    if (storesShaders())
      writeShaderStore();
  }


  void MtlStateCache::logUse(bool final, const MissProfile* profile) {
    m_lastLog = Clock::now();

    const Stats s = stats();
    const uint64_t sum = s.hits + s.late + s.misses + s.unrecorded + s.recorded
                       + s.built + s.dup + s.failed + s.skipped + s.ringDrops
                       + (profile ? profile->classified : 0u);

    if (!final && sum == m_loggedSum)
      return;

    m_loggedSum = sum;

    size_t ready = 0u;
    { std::lock_guard lock(m_mutex);
      ready = m_index.readyCount();
    }

    Logger::info(str::format("STATECACHE use t=", uint64_t(seconds()), "s",
      " hits=", s.hits, " late=", s.late, " misses=", s.misses,
      " recorded=", s.recorded, " unrecorded=", s.unrecorded, " ringDrops=", s.ringDrops,
      " hitBuildMs=", uint64_t(m_hitBuildNs.load() / 1000000u),
      " | prewarm built=", s.built, " dup=", s.dup, " failed=", s.failed, " skipped=", s.skipped,
      " buildMs=", uint64_t(m_buildNs.load() / 1000000u),
      " pausedMs=", uint64_t(m_pausedNs.load() / 1000000u), " boosts=", s.boosts, " ready=", ready,
      " | entries=", s.entries, " invalid=", s.invalid, final ? " (final)" : ""));
    if (profile)
      profile->log(s, final);
  }


  void MtlStateCache::prewarmMain(uint32_t index) {
    const uint32_t minReady = !index ? 1u
      : m_config.eagerPrewarm ? EagerExtraWorkerMinReady : ExtraWorkerMinReady;

    nameThread("d9mt-prewarm");
    m_slots[index].handle = openCurrentThread();

    while (true) {
      Entry e;
      MtlStateCacheShader* vs = nullptr;
      MtlStateCacheShader* ps = nullptr;

      { std::unique_lock lock(m_mutex);
        m_prewarmCond.wait(lock, [this, minReady] {
          return m_stop.load() || (m_indexBuilt && mayBuildLocked() && m_index.readyCount() >= minReady);
        });

        if (m_stop.load())
          return;

        m_index.pop(e);

        auto v = m_shaders.find(vsRef(e));
        if (v != m_shaders.end())
          vs = v->second;

        if (e.psOrigin) {
          auto p = m_shaders.find(psRef(e));
          if (p != m_shaders.end())
            ps = p->second;
        }

        m_activeJobs++;
      }

      // The marker names this job before anything of it runs.
      m_slots[index].inflight.store(identityHash(e), std::memory_order_relaxed);
      writeMarker();

      JobResult result = JobResult::Skipped;
      if (vs && (!e.psOrigin || ps))
        result = prewarmOne(index, e, vs, ps);
      if (result == JobResult::Skipped)
        m_skipped.fetch_add(1u, std::memory_order_relaxed);

      m_slots[index].inflight.store(0u, std::memory_order_relaxed);

      bool drained = false;

      { std::lock_guard lock(m_mutex);
        switch (result) {
          case JobResult::Completed: m_progress.completed++; break;
          case JobResult::Skipped:   m_progress.skipped++;   break;
          case JobResult::Stopped:   break;
          case JobResult::Failed:
            m_progress.failed++;
            m_failed.push_back(e);
            break;
        }
        m_activeJobs--;
        drained = !m_activeJobs && !m_index.readyCount();
      }

      m_prewarmCond.notify_all();

      if (drained)
        clearMarkerIfDrained();

      // One line each time the queue drains (start-up, then rarely).
      const uint64_t done = m_built.load() + m_dup.load() + m_failedCount.load() + m_skipped.load();
      if (drained && m_prewarmLogged.exchange(done) != done) {
        Logger::info(str::format("STATECACHE prewarm t=", seconds(), "s built=", m_built.load(),
          " dup=", m_dup.load(), " failed=", m_failedCount.load(), " skipped=", m_skipped.load(),
          " buildMs=", uint64_t(m_buildNs.load() / 1000000u),
          " pausedMs=", uint64_t(m_pausedNs.load() / 1000000u)));
      }
    }
  }


  MtlStateCache::JobResult MtlStateCache::prewarmOne(
    uint32_t index, const Entry& e, MtlStateCacheShader* vs, MtlStateCacheShader* ps) {
    if (!yieldToRenderThread(index))
      return JobResult::Stopped;

    Rc<MtlShaderFunction> vsFn = vs->prewarmFunction(nullptr);
    Rc<MtlShaderFunction> psFn = e.psOrigin
      ? ps->prewarmFunction(e.psLinked ? vs : nullptr)
      : nullptr;

    if (vsFn == nullptr || (e.psOrigin && psFn == nullptr))
      return JobResult::Skipped;

    if (!finishFunction(vsFn.ptr()) || (psFn != nullptr && !finishFunction(psFn.ptr())))
      return JobResult::Stopped;

    // A shader that doesn't compile in this d9mt: nothing to build.
    if (!vsFn->library || (psFn != nullptr && !psFn->library))
      return JobResult::Skipped;

    if (!yieldToRenderThread(index))
      return JobResult::Stopped;

    Rc<MtlCompileTask> pso = m_backend->createPrewarmPso(e.key, vsFn.ptr(), psFn.ptr());

    if (pso == nullptr) {
      m_dup.fetch_add(1u, std::memory_order_relaxed);
      return JobResult::Completed;
    }

    PrewarmSlot& slot = m_slots[index];
    const uint64_t t0 = compile_stats::nowNs();

    // False if a draw claimed it first; it then builds (or waits) there.
    slot.running.store(pso.ptr(), std::memory_order_release);
    const bool ran = pso->tryRun();
    slot.running.store(nullptr, std::memory_order_release);

    if (slot.boosted.exchange(false))
      setCurrentThreadPriorityLowest();

    if (!ran)
      return JobResult::Completed;

    m_buildNs.fetch_add(compile_stats::nowNs() - t0, std::memory_order_relaxed);

    if (m_backend->psoSucceeded(pso.ptr())) {
      m_built.fetch_add(1u, std::memory_order_relaxed);
      return JobResult::Completed;
    }

    m_failedCount.fetch_add(1u, std::memory_order_relaxed);
    return JobResult::Failed;
  }


  void MtlStateCache::writeMarker() {
    // Rewritten at every job start (a few hundred tiny writes at startup,
    // on prewarm threads): it always names the jobs in flight, and comes
    // back if another process on the same file removed it.
    std::lock_guard lock(m_markerMutex);
    writeMarkerLocked();
  }


  void MtlStateCache::writeMarkerLocked() {
    if (m_config.offline)
      return;

    std::string text = str::format("d9mt-prewarm 1\ntrips ", m_trips, "\n");

    for (uint32_t i = 0u; i < m_config.threads; i++) {
      if (const uint64_t h = m_slots[i].inflight.load(std::memory_order_relaxed)) {
        char hex[20];
        std::snprintf(hex, sizeof(hex), "%016llx\n", (unsigned long long)h);
        text += hex;
      }
    }

    m_markerOnDisk = writeSmallFileAtomic(markerPath(), text) || m_markerOnDisk;
  }


  void MtlStateCache::clearMarkerIfDrained() {
    std::lock_guard lock(m_markerMutex);
    if (!m_markerOnDisk)
      return;

    // Re-checked under the marker lock: a job that started after the drain
    // was seen either holds m_activeJobs here, or writes the marker again.
    { std::lock_guard indexLock(m_mutex);
      if (m_activeJobs || m_index.readyCount())
        return;
    }

    removeFile(markerPath());
    m_markerOnDisk = false;

    // A prewarm queue drained without the process dying: the trips are over.
    if (m_trips) {
      removeFile(tripsPath());
      m_trips = 0u;
    }
  }


  bool MtlStateCache::finishFunction(MtlShaderFunction* pFn) {
    MtlCompileTask* task = pFn->task.ptr();

    if (!task || task->isDone() || task->tryRun())
      return true;

    // Running elsewhere (a worker or a draw): wait without taking it over.
    while (!task->waitFor(5'000'000u)) {
      if (m_stop.load())
        return false;
    }

    return true;
  }


  bool MtlStateCache::yieldToRenderThread(uint32_t index) {
    uint64_t t0 = 0u;

    const bool duringWait = m_config.eagerPrewarm
      && index < renderWaitWorkers(m_config.cpus, m_config.threads);

    while (!m_stop.load()) {
      // Only while an on-demand compile is pending. No grace period after
      // a wait: measured, that starves the prewarm exactly when the draws
      // catch up with it, and on-demand builds don't get faster from it.
      if (!m_backend->urgentCompilesQueued() && (duringWait || !compile_stats::renderWaiting()))
        break;

      if (!t0)
        t0 = compile_stats::nowNs();
      sleepMs(2u);
    }

    if (t0)
      m_pausedNs.fetch_add(compile_stats::nowNs() - t0, std::memory_order_relaxed);

    return !m_stop.load();
  }

}
