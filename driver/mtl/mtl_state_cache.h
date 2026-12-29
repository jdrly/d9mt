#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mtl_shader_store.h"
#include "mtl_state_cache_core.h"
#include "mtl_compile.h"
#include "mtl_types.h"

#include "../util/thread.h"
#include "../util/rc/util_rc.h"
#include "../util/rc/util_rc_ptr.h"

namespace dxvk {

  class MtlShaderFunction;

  /**
   * \brief A shader the prewarm can get functions from
   *
   * Implemented by D3D9ShaderProgram and the fixed-function module set.
   */
  class MtlStateCacheShader {

  public:

    /// The function linked against pPrev (nullptr = standalone), created
    /// if needed but never submitted to the compile workers: the prewarm
    /// runs it itself, or a draw does if it gets there first.
    virtual Rc<MtlShaderFunction> prewarmFunction(MtlStateCacheShader* pPrev) = 0;

  protected:

    ~MtlStateCacheShader() = default;

  };

  /// Two results, so a caller can name the cache that isn't usable.
  struct MtlCacheFlush {
    bool psoArchive = false;   // everything built is in a verified archive
    bool airCache   = false;   // every compiled shader is in the database file
  };

  /**
   * \brief What the state cache needs from the backend
   */
  class MtlStateCacheBackend {

  public:

    /// Registers a PSO build for the recorded key bytes with the two
    /// functions' libraries. nullptr if that PSO is already registered
    /// (built, building or queued by a draw).
    virtual Rc<MtlCompileTask> createPrewarmPso(
      const uint8_t*            pState,
      const MtlShaderFunction*  pVs,
      const MtlShaderFunction*  pFs) = 0;

    /// The recorded key bytes are something the draw path can produce (see
    /// backend::psoStateValid). Invalid entries are dropped at load, never
    /// built: Metal terminates the process on invalid descriptors.
    virtual bool psoStateValid(const uint8_t* pState, const char** pWhy) = 0;

    /// Done and produced a pipeline.
    virtual bool psoSucceeded(MtlCompileTask* pPso) = 0;

    /// Time the build took (0 if unknown).
    virtual uint64_t psoBuildNs(MtlCompileTask* pPso) = 0;

    /// Urgent compile tasks queued on the worker pool.
    virtual uint32_t urgentCompilesQueued() = 0;

    /// Writes what this process compiled where the next one finds it: the
    /// rest of the PSO archive and the AIR cache's log. Blocks. Compiles
    /// queued on the worker pool are finished first, or dropped. Nothing may
    /// be submitted meanwhile.
    virtual MtlCacheFlush flushCaches(bool dropQueued) = 0;

  protected:

    ~MtlStateCacheBackend() = default;

  };

  /// How a PSO miss of the render thread's cache was served.
  enum class MtlPsoUse : uint8_t {
    Miss,   // not prewarmed: built on demand
    Hit,    // prewarmed and done
    Late,   // prewarmed, still building
  };

  struct MtlStateCacheConfig {
    std::string file;              // platform path of the cache file
    std::string displayPath;       // for log lines (the Unix path when known)
    std::string seedFile;          // platform path of a read-only seed (D9MT_STATE_CACHE_SEED); empty = none
    std::string seedDisplayPath;
    uint64_t    keySignature = 0u;
    uint64_t    staticKeySignature = 0u; // files with this one are converted (statecache::StrideMigration); 0 = none
    uint32_t    threads      = 2u; // prewarm threads; 0 = record and load only
    uint32_t    maxEntries   = statecache::DefaultMaxEntries;
    uint32_t    cpus         = 0u; // logical cores (statecache::renderWaitWorkers); 0 = unknown
    bool        eagerPrewarm = false; // D9MT_STATE_CACHE_EAGER_PREWARM=1 (docs/state-cache.md §5)
    bool        shaderStore  = false; // D9MT_STATE_CACHE_SHADER_STORE=1 (docs/state-cache.md §3)
    std::vector<uint8_t> shaderOptions; // hashed after the bytecode into this session's shader SHA-1s
    uint32_t    shaderStoreBytes = statecache::DefaultShaderStoreBytes;
    uint32_t    writeDebounceMs = 20'000u; // quiet time before a write; shorter in tests
    bool        offline      = false; // D9MT_STATE_CACHE_OFFLINE=1 (docs/prewarm-host.md)
    bool        noValidate   = false; // tests of the crash guard only (test builds: D9MT_STATE_CACHE_TEST_NO_VALIDATE=1)
  };

  /**
   * \brief Pipeline state cache (docs/state-cache.md)
   *
   * Records the PSOs the render thread misses on, keyed by D3D9-side shader
   * identity plus the derived key bytes, persists them per executable, and
   * in later sessions rebuilds them in the background once the game has
   * created the shaders they need. Thread roles:
   *  - announce(): the thread creating shaders (D3D9 app thread)
   *  - record():   the render (CS) thread only; no allocation, no lock, no IO
   *  - one writer thread: load, record intake, merge and atomic writes
   *  - prewarm threads (lowest priority, normal offline): function and PSO builds; they
   *    yield while urgent compiles are queued or the render thread waits
   *    (with eagerPrewarm on more than 8 cores, only part of them for the latter)
   */
  class MtlStateCache : public RcObject {

  public:

    /// Resolves the file from D9MT_STATE_CACHE / TMPDIR (docs/state-cache.md
    /// §4). False if the cache is off or there is no usable location.
    static bool resolveConfig(MtlStateCacheConfig& config, std::string& reason);

    MtlStateCache(MtlStateCacheBackend* pBackend, const MtlStateCacheConfig& config);

    ~MtlStateCache();

    /// A new shader exists. pShader must stay valid until shutdown():
    /// the cache keeps only this pointer (D3D9 shader modules live as long
    /// as the device, the fixed-function set is a device member).
    void announce(
            MtlShaderStage        stage,
      const MtlShaderStateId&     id,
            MtlStateCacheShader*  pShader);

    /// Creates a stored shader as the game's own create call would, so that
    /// call finds it later, and announces it. False if it can't.
    using ShaderFactory = std::function<bool(MtlShaderStage stage, const void* pCode, size_t size)>;

    /// D9MT_STATE_CACHE_SHADER_STORE=1, and the store is usable.
    bool storesShaders() const { return m_storeOn.load(std::memory_order_relaxed); }

    /// Keeps a copy of a shader the game created, for the store. Any thread.
    void storeShader(
            MtlShaderStage        stage,
      const MtlShaderStateId&     id,
      const void*                 pCode,
            size_t                size);

    /// From now on the writer thread may create stored shaders that recorded
    /// pipelines need. The factory runs on that thread until shutdown(), so
    /// call this once everything it uses exists. No-op without the store.
    void setShaderFactory(ShaderFactory factory);

    /// Render thread, once per miss of its PSO cache. pState: the PSO
    /// key bytes after the two library cookies (statecache::KeyBytes).
    /// demandNs: when the draw asked, for the timing line (0 = not profiled).
    void record(
      const uint8_t*            pState,
      const MtlShaderFunction*  pVs,
      const MtlShaderFunction*  pFs,
            MtlCompileTask*     pPso,
            MtlPsoUse           use,
            uint64_t            demandNs = 0u);

    /// Render thread: a draw is about to wait for pPso, which a prewarm
    /// thread may be building at the lowest priority; that thread is raised
    /// to normal priority until the build is done.
    void boostPrewarm(MtlCompileTask* pPso);

    /// Stops the threads, writes the file and drops every reference to
    /// shaders and pipelines. Idempotent; call before the device goes away.
    void shutdown();

    /// Offline prewarm (docs/prewarm-host.md): no game runs, the files are only read, and
    /// nothing is built before seal(). The calls below are for this mode only; any thread.
    bool offline() const { return m_config.offline; }

    uint64_t keySignature() const { return m_config.keySignature; }

    /// The D3D9 shaders the eligible pipelines need, each once. Waits for the load.
    std::vector<statecache::ShaderRef> neededShaders();

    /// Every shader there is was announced: later ones are ignored and the builds start.
    void seal();

    /// No further build starts; those running finish.
    void cancel();

    statecache::PrewarmProgress progress();

    /// After Done or Cancelled: also finishes the vertex shader functions queued at creation.
    MtlCacheFlush flush();

    /// For tests: true once the file was loaded and the index built.
    bool loaded() const { return m_loaded.load(std::memory_order_acquire); }

    /// For tests: blocks until the ready queue is empty and no prewarm
    /// job is running, or the timeout passes.
    bool waitPrewarmIdle(uint32_t timeoutMs);

    struct Stats {
      uint64_t hits = 0u, late = 0u, misses = 0u, unrecorded = 0u, ringDrops = 0u;
      uint64_t recorded = 0u, built = 0u, dup = 0u, failed = 0u, skipped = 0u;
      uint64_t writes = 0u, entries = 0u;
      uint64_t invalid = 0u, boosts = 0u;
      bool     guardTripped = false;   // the last session ended during prewarm builds
      uint64_t suspects = 0u;          // entries dropped for it (in flight then)
      uint64_t unknownSuspects = 0u;   // in flight then, not found in a converted file: no prewarm this session
      uint32_t trips = 0u;             // consecutive sessions that ended that way (at load)
      bool     prewarmOff = false;     // GuardSkipTrips reached or unknownSuspects: no prewarm this session
      bool     fileDropped = false;    // GuardDropTrips reached: the file was dropped
      uint64_t journaled = 0u;         // records appended to the journal this session
      uint64_t seeded = 0u;            // entries added from the seed at load
      bool     storeLoaded = false;    // the shader store was read (or there is none)
      uint64_t storedShaders = 0u;     // good records in it at load
      uint64_t shadersPrewarmed = 0u;  // stored shaders created ahead of the game
      uint64_t shadersWritten = 0u;    // records in the store's last write
      uint64_t journalReplayed = 0u;   // journal records merged at load (a session that ended without writing)
    };

    /// The journal's file IO (the writer thread's; public for the tests and the Wine append
    /// test, out of tree). openJournal never truncates a file with our
    /// header; appendJournalRecords appends to an existing file only (Gone if it's gone), under
    /// the journal lock, waiting at most JournalLockWaitMs (Busy).
    static statecache::JournalOpen openJournal(const std::string& path, uint64_t keySignature);
    static statecache::JournalAppend appendJournalRecords(const std::string& path, const std::vector<uint8_t>& bytes);

    Stats stats();

  private:

    struct Record {
      statecache::Entry   entry;
      Rc<MtlCompileTask>  pso;
      uint8_t             use = 0u;
      uint64_t            demandNs = 0u;
      uint64_t            shaderReadyNs = 0u;
    };

    using Clock = std::chrono::steady_clock;

    MtlStateCacheBackend*   m_backend;
    MtlStateCacheConfig     m_config;
    const Clock::time_point m_t0 = Clock::now();

    // Render thread -> writer.
    statecache::SpscRing<Record, 1024u> m_ring;

    // Index, shaders, failures: m_mutex.
    dxvk::mutex                   m_mutex;
    dxvk::condition_variable      m_prewarmCond;
    statecache::PrewarmIndex      m_index;
    std::unordered_map<statecache::ShaderRef, MtlStateCacheShader*, statecache::ShaderRefHash> m_shaders;
    std::vector<statecache::Entry> m_failed;
    uint32_t                      m_activeJobs = 0u;
    bool                          m_indexBuilt = false;

    // Offline prewarm: m_mutex.
    std::vector<statecache::ShaderRef> m_needed;
    statecache::PrewarmProgress   m_progress;   // completed, failed and skipped only
    bool                          m_sealed    = false;
    bool                          m_cancelled = false;

    // Writer thread only.
    statecache::Database          m_db;
    std::vector<Record>           m_pendingRecords;
    uint32_t                      m_session  = 1u;
    bool                          m_readOnly = false;
    bool                          m_dirty    = false;
    bool                          m_migrated = false;   // the file or the journal at load had staticKeySignature
    Clock::time_point             m_lastChange = Clock::now();
    Clock::time_point             m_lastWrite = Clock::now();
    Clock::time_point             m_lastLog   = Clock::now();
    uint64_t                      m_loggedSum = 0u;
    uint32_t                      m_writeFailures = 0u;
    std::unordered_set<uint64_t>  m_dropped;   // identities of failed entries
    std::unordered_set<uint64_t>  m_seedSkip;  // identities never taken from a seed again (seedSkipPath())

    // Journal (docs/state-cache-journal.md): every entry used this session, once, appended
    // after the intake that recorded it; folded into the main file and removed by write().
    // Off for a read-only cache, a journal a newer d9mt wrote, or after an IO error.
    bool                           m_journalOn    = true;
    bool                           m_journalReady = false;   // prepared (header, alignment) since the last removal
    std::vector<statecache::Entry> m_journalPending;
    std::unordered_set<uint64_t>   m_journaled;              // identities journaled this session

    // Shader store (docs/state-cache.md §3), <file>.shaders; nothing here is used without it.
    std::atomic<bool>             m_storeOn = { false };
    dxvk::mutex                   m_storeMutex;
    // m_storeMutex. Only the writer thread removes elements, so it may read one it found
    // without the lock.
    std::unordered_map<statecache::ShaderRef, std::vector<uint8_t>, statecache::ShaderRefHash> m_newShaders;
    size_t                        m_newShaderBytes = 0u;
    std::unordered_set<statecache::ShaderRef, statecache::ShaderRefHash> m_knownShaders;   // on disk
    // Writer thread only: the file at load, until its shaders are created.
    std::vector<uint8_t>          m_storeData;
    std::vector<statecache::StoredShader> m_storedShaders;
    ShaderFactory                 m_shaderFactory;        // m_writerMutex

    dxvk::mutex                   m_writerMutex;
    dxvk::condition_variable      m_writerCond;
    bool                          m_stopWriter = false;   // m_writerMutex

    std::atomic<bool>             m_stop    = { false };
    std::atomic<bool>             m_stopped = { false };
    std::atomic<bool>             m_loaded  = { false };

    std::atomic<uint64_t> m_hits = { 0u }, m_late = { 0u }, m_misses = { 0u };
    std::atomic<uint64_t> m_unrecorded = { 0u }, m_ringDrops = { 0u };
    std::atomic<uint64_t> m_recorded = { 0u }, m_built = { 0u }, m_dup = { 0u };
    std::atomic<uint64_t> m_failedCount = { 0u }, m_skipped = { 0u };
    std::atomic<uint64_t> m_pausedNs = { 0u }, m_buildNs = { 0u }, m_hitBuildNs = { 0u };
    std::atomic<uint64_t> m_writes = { 0u }, m_entries = { 0u };
    std::atomic<uint64_t> m_prewarmLogged = { 0u };
    std::atomic<uint64_t> m_invalid = { 0u }, m_boosts = { 0u };
    std::atomic<bool>     m_guardTripped = { false };
    std::atomic<uint64_t> m_suspects = { 0u }, m_unknownSuspects = { 0u };
    std::atomic<bool>     m_prewarmOff = { false };
    std::atomic<bool>     m_fileDropped = { false };
    std::atomic<uint32_t> m_loadTrips = { 0u };
    std::atomic<uint64_t> m_journalRecords = { 0u }, m_journalReplayed = { 0u };
    std::atomic<uint64_t> m_seeded = { 0u };
    std::atomic<bool>     m_storeLoaded = { false };
    std::atomic<uint64_t> m_storeRecords = { 0u }, m_shadersPrewarmed = { 0u }, m_shadersWritten = { 0u };
    std::atomic<uint64_t> m_shadersNotKept = { 0u };   // too large, or no room in memory

    // Crash-loop guard: <file>.prewarm lists the entries whose prewarm jobs
    // are in flight (rewritten atomically at every job start, removed when
    // the queue drains and at a clean shutdown). Found at load: the last
    // session ended (crash, kill, or exit without releasing the device)
    // during the prewarm; only the listed entries are dropped, and the trip
    // count in <file>.trips goes up. Only a prewarm queue that drains resets
    // that count (sessions without prewarm leave it alone), so a crash the
    // list doesn't catch can't repeat forever: at GuardSkipTrips one session
    // runs without prewarm, at GuardDropTrips the file is dropped.
    static constexpr uint32_t     GuardSkipTrips = 3u;
    static constexpr uint32_t     GuardDropTrips = 6u;
    dxvk::mutex                   m_markerMutex;
    bool                          m_markerOnDisk = false;
    uint32_t                      m_trips = 0u;   // m_markerMutex; set by load() before any prewarm job

    // Per prewarm thread: the job in flight (for the marker) and the PSO it
    // is building (for boostPrewarm()).
    struct PrewarmSlot {
      std::atomic<uint64_t>        inflight = { 0u };      // identity hash, 0 = none
      std::atomic<MtlCompileTask*> running = { nullptr };
      std::atomic<bool>            boosted = { false };
      void*                        handle  = nullptr;   // Win32 thread handle
    };
    static constexpr uint32_t MaxPrewarmThreads = 4u;   // beside a game
    PrewarmSlot                   m_slots[statecache::MaxOfflineThreads];
    uint32_t                      m_lastIntake = 0u;    // writer: records drained last time

    dxvk::thread              m_writer;
    std::vector<dxvk::thread> m_prewarmThreads;

    struct MissProfile;

    void writerMain();
    void load();
    void mergeSeed(const std::unordered_set<uint64_t>& suspects);
    void translateSuspects(std::unordered_set<uint64_t>& suspects, const statecache::StrideMigration& migration,
                           const std::vector<statecache::Entry>& entries, const std::vector<statecache::Entry>& journal);
    void writeSeedSkip();
    void loadShaderStore();
    void prewarmStoredShaders(const ShaderFactory& factory);
    void writeShaderStore();
    void stopShaderStore();
    void intake(bool final, MissProfile* profile);
    bool ingest(Record& r);
    void write();
    void appendJournal();
    std::string journalPath() const { return m_config.file + ".journal"; }
    void logUse(bool final, const MissProfile* profile);

    void prewarmMain(uint32_t index);
    enum class JobResult { Completed, Failed, Skipped, Stopped };
    JobResult prewarmOne(uint32_t index, const statecache::Entry& e, MtlStateCacheShader* vs, MtlStateCacheShader* ps);
    bool mayBuildLocked() const { return !m_config.offline || (m_sealed && !m_cancelled); }
    statecache::PrewarmPhase phaseLocked() const;
    bool finishFunction(MtlShaderFunction* pFn);
    bool yieldToRenderThread(uint32_t index);
    void writeMarker();
    void writeMarkerLocked();   // m_markerMutex held
    void clearMarkerIfDrained();
    std::string markerPath() const { return m_config.file + ".prewarm"; }
    std::string tripsPath() const { return m_config.file + ".trips"; }
    std::string seedSkipPath() const { return m_config.file + ".seedskip"; }
    std::string shaderStorePath() const { return m_config.file + ".shaders"; }

    double seconds() const {
      return std::chrono::duration<double>(Clock::now() - m_t0).count();
    }

  };

}
