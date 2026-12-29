#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

/**
 * Pipeline state cache: the parts without threads, IO or Metal
 * (docs/state-cache.md). File format, parse/serialize, merge, cap, the
 * shader -> entry index with its ready queue, and the render thread's
 * record ring. Plain C++17 so test/native/state_cache_test.cpp can run it
 * natively and under ThreadSanitizer.
 */
namespace dxvk::statecache {

  constexpr uint32_t FormatVersion = 1u;
  constexpr uint32_t HeaderSize    = 64u;
  constexpr uint32_t EntrySize     = 384u;  // 8-byte check + Entry
  constexpr uint32_t KeyBytes      = 304u;  // RenderPsoKey without its two library cookies
  /// Entries kept per game (least recently used dropped first). 1024
  /// bounds the PSO archives too: every session's archive captures every
  /// prewarmed pipeline (docs/state-cache.md §12) until the bridge keeps
  /// fewer archive sessions. D9MT_STATE_CACHE_MAX overrides it within
  /// [MinMaxEntries, MaxMaxEntries].
  constexpr uint32_t DefaultMaxEntries = 1024u;
  constexpr uint32_t MinMaxEntries     = 64u;
  constexpr uint32_t MaxMaxEntries     = 16384u;
  /// Entries not used in this many sessions are kept (until the cap) but not prewarmed.
  constexpr uint32_t PrewarmSessions = 1024u;

  enum class Origin : uint8_t {
    None          = 0u,
    D3D9          = 1u,   // a D3D9 shader: SHA-1 of bytecode + D3D9ShaderOptions
    FixedFunction = 2u,   // the fixed-function ubershader (sha all zero)
  };

  /// One recorded pipeline. On disk it follows an 8-byte check; in memory
  /// the counters are the merged values.
  struct Entry {
    uint8_t  vsOrigin     = 0u;
    uint8_t  psOrigin     = 0u;
    uint8_t  psLinked     = 0u;   // PS linked against the (D3D9) VS
    uint8_t  flags        = 0u;   // reserved, 0
    uint32_t lastSession  = 0u;
    uint32_t sessionsUsed = 0u;
    uint32_t firstUseMs   = 0u;   // earliest first use, ms after device creation
    uint8_t  vsSha[20]    = { };
    uint8_t  psSha[20]    = { };
    uint8_t  key[KeyBytes] = { };
    uint8_t  reserved[16] = { };
  };

  static_assert(sizeof(Entry) + 8u == EntrySize, "state cache entry layout");
  static_assert(offsetof(Entry, vsSha) == 16u && offsetof(Entry, key) == 56u, "state cache entry layout");

  /// Bytes that identify an entry (origins, link flag, shaders, key); the
  /// counters and reserved bytes are not part of it.
  uint64_t identityHash(const Entry& e);
  bool     sameIdentity(const Entry& a, const Entry& b);

  enum MissClass : uint32_t {
    Exact      = 0u,
    Attributes = 1u << 0,
    Counts     = 1u << 1,
    Strides    = 1u << 2,
    Steps      = 1u << 3,
    Formats    = 1u << 4,
    Blend      = 1u << 5,
    Other      = 1u << 6,
    NewPair    = 1u << 7,
  };

  struct MissMatch {
    uint32_t     fields = NewPair;
    const Entry* nearest = nullptr;
  };

  MissMatch classifyMiss(const Entry& miss, const std::vector<Entry>& recorded);

  std::string missClassName(uint32_t fields);

  /// The chronology of one pipeline a draw had to wait for or build itself. Times are
  /// steady-clock ns; 0 = it didn't happen or isn't known.
  struct MissTiming {
    uint64_t    id     = 0u;    // identityHash()
    bool        late   = false; // a prewarm build the draw caught up with
    uint32_t    fields = NewPair;
    uint64_t    shaderReadyNs = 0u;   // the later of the two functions
    uint64_t    registeredNs  = 0u;
    uint64_t    queuedNs      = 0u;
    uint64_t    demandNs      = 0u;
    uint64_t    doneNs        = 0u;
    uint64_t    buildNs       = 0u;
    uint64_t    waitNs        = 0u;   // the render thread's
    const char* state = "building";
  };

  /// "STATECACHE timing ...", its times in ms after originNs.
  std::string missTimingLine(const MissTiming& t, uint64_t originNs);

  /// 64-bit FNV-1a; the per-entry and header checks.
  uint64_t fnv1a(const void* data, size_t size, uint64_t h = 0xcbf29ce484222325ull);

  /// Structural validity: known origins, a VS, link only against a D3D9 VS.
  bool entryValid(const Entry& e);

  enum class ParseStatus : uint32_t {
    Ok,             // entries usable (possibly empty)
    Empty,          // no data (no file)
    BadHeader,      // magic/check/sizes wrong: the file is dropped and rewritten
    OlderVersion,   // dropped (no converter for older formats yet)
    NewerVersion,   // written by a newer d9mt: neither used nor overwritten
    KeyMismatch,    // RenderPsoKey layout or mapping changed: entries dropped
    Migrated,       // recorded with every stride in the key, converted: usable like Ok
  };

  /// Files and journals from before dynamicVertexStride, or from a session without it
  /// (docs/state-cache.md §2): their entries are converted to the keys the field gives.
  struct StrideMigration {
    uint64_t from = 0u;   // the key signature of such a file; 0 = drop it as KeyMismatch
    /// identityHash() of every entry read, before -> after. One that can't be converted is
    /// left out of the result and maps to itself.
    std::unordered_map<uint64_t, uint64_t> ids;
  };

  struct ParseResult {
    ParseStatus status   = ParseStatus::Empty;
    uint32_t    session  = 0u;   // header session
    uint32_t    corrupt  = 0u;   // entries with a bad check or invalid content
    uint32_t    truncated = 0u;  // 1 if the file ended inside an entry or before entryCount
    uint32_t    skipped = 0u;    // Migrated: good entries that can't be converted
  };

  ParseResult parse(const uint8_t* data, size_t size, uint64_t keySignature,
                    std::vector<Entry>& out, StrideMigration* pMigration = nullptr);

  std::vector<uint8_t> serialize(const std::vector<Entry>& entries,
                                 uint64_t keySignature, uint32_t session);

  /// The journal, <file>.journal (docs/state-cache-journal.md): records made since the last
  /// write of the main file, so a session that ends without that write (a crash, a kill, or
  /// SWTOR's ExitProcess) keeps them. A 32-byte header tied to the key signature, then the
  /// main file's entry records (an 8-byte check + Entry), appended, never rewritten or cut:
  /// another process may be appending (two clients), so a torn tail stays and the parser
  /// resyncs past it.
  constexpr uint32_t JournalVersion    = 1u;
  constexpr uint32_t JournalHeaderSize = 32u;

  std::vector<uint8_t> journalHeader(uint64_t keySignature);

  /// Appends `entries` as records (the main file's encoding) to `out`.
  void appendRecords(std::vector<uint8_t>& out, const std::vector<Entry>& entries);

  struct JournalParseResult {
    ParseStatus status     = ParseStatus::Empty;   // Ok, Empty, BadHeader, Older/NewerVersion, KeyMismatch, Migrated
    uint32_t    records    = 0u;   // good records (check and content), kept
    uint32_t    corrupt    = 0u;   // stretches between good records that were skipped: a damaged
                                   // record, a torn append that later appends follow, an overlap
    uint32_t    tornBytes  = 0u;   // bytes after the last good record (an append cut short)
    uint32_t    maxSession = 0u;   // highest lastSession of the good records
    uint32_t    skipped    = 0u;   // Migrated: good records that can't be converted
  };

  /// Every record with a good check and content is kept, wherever it starts: after a stretch
  /// that isn't one, the parser scans byte by byte for the next offset whose check matches
  /// (a cheap content test first, so a scan costs little). A wrong record would need a 64-bit
  /// check collision.
  JournalParseResult parseJournal(const uint8_t* data, size_t size, uint64_t keySignature,
                                  std::vector<Entry>& out, StrideMigration* pMigration = nullptr);

  /// Result of opening the journal for appends (MtlStateCache::openJournal).
  enum class JournalOpen {
    Ready,    // our header: append
    Newer,    // a newer d9mt's journal: left alone, this session doesn't journal
    Busy,     // another process is creating it, or won the race to: try at the next intake
    Failed,   // an IO error
  };

  /// Result of one append (MtlStateCache::appendJournalRecords).
  enum class JournalAppend {
    Ok,
    Busy,     // another client holds the journal lock: try at the next intake
    Gone,     // the file is gone (another process's write removed it): open it again
    Failed,   // an IO error
  };

  /// The appends' lock: one byte far past any record, so it never covers data, held exclusively
  /// around each append, never waited for longer than JournalLockWaitMs.
  constexpr uint64_t JournalLockOffset = 1ull << 62;
  constexpr uint32_t JournalLockWaitMs = 20u;

  /// Marks one use in `session` (once per session) and keeps the earliest first use. A seed
  /// entry's firstUseMs (sessionsUsed 0) is the seed's, not a use here: replaced.
  void noteUse(Entry& e, uint32_t session, uint32_t firstUseMs);

  /// Entry set keyed by identity.
  class Database {

  public:

    const std::vector<Entry>& entries() const { return m_entries; }
    size_t size() const { return m_entries.size(); }

    /// Inserts or, if the identity exists, merges the counters (max
    /// lastSession/sessionsUsed, min firstUseMs; a used entry's replace those of a seed entry
    /// no draw has used). True if inserted.
    bool merge(const Entry& e);

    /// Like merge() for an entry used in `session`: a new entry gets
    /// sessionsUsed 1, an existing one noteUse(). True if inserted.
    bool use(const Entry& e, uint32_t session);

    /// The stored entry with e's identity (merged counters), or null.
    const Entry* get(const Entry& e) const;

    /// Erases e unless it was used in `session` (a draw built it then,
    /// which proves it fine). True if erased.
    bool eraseUnlessUsedIn(const Entry& e, uint32_t session);

    /// Drops entries above `max`: seed entries no draw has used first
    /// (sessionsUsed 0), then the least recently used (lastSession, then
    /// sessionsUsed). Returns how many were dropped.
    uint32_t applyCap(uint32_t max);

    /// Adds seed entries (docs/state-cache.md §3) whose identity is missing, up to `max`
    /// entries in all: the seed's most recently used first. Existing entries keep their place
    /// and their counters. An added one gets sessionsUsed 0 (no draw here used it) and the
    /// session before `session`, so the prewarm takes it and nothing mistakes it for a use in
    /// this session. Returns how many were added.
    uint32_t seed(std::vector<Entry> candidates, uint32_t session, uint32_t max);

    void clear() { m_entries.clear(); m_index.clear(); }

  private:

    std::vector<Entry> m_entries;
    std::unordered_multimap<uint64_t, uint32_t> m_index;

    int32_t find(const Entry& e, uint64_t h) const;
    void    rebuildIndex();

  };

  /// Ready pipelines that wake every prewarm worker but the first, which takes any; the second
  /// value with D9MT_STATE_CACHE_EAGER_PREWARM=1.
  constexpr uint32_t ExtraWorkerMinReady      = 33u;
  constexpr uint32_t EagerExtraWorkerMinReady = 2u;

  /// Eager prewarm pauses completely for a render-thread compile wait up to this many cores.
  constexpr uint32_t FullPauseMaxCpus = 8u;

  /// Eager prewarm: how many of `threads` workers (the first ones) carry on during such a wait.
  /// cpus 0 = unknown.
  constexpr uint32_t renderWaitWorkers(uint32_t cpus, uint32_t threads) {
    if (cpus <= FullPauseMaxCpus || !threads)
      return 0u;
    return threads < 4u ? 1u : threads / 2u;
  }

  /// Offline prewarm (docs/prewarm-host.md): no game runs, so it takes the whole Mac. cpus 0 = unknown.
  constexpr uint32_t MaxOfflineThreads = 16u;
  constexpr uint32_t offlinePrewarmThreads(uint32_t cpus) {
    return !cpus ? 4u : cpus < MaxOfflineThreads ? cpus : MaxOfflineThreads;
  }

  /// Metal compilers for that many threads: one stops scaling near 8 builds at once.
  constexpr uint32_t offlineCompilers(uint32_t threads) {
    return (threads + 3u) / 4u;
  }

  /// A shader a pipeline needs: stage (0 = VS, 1 = PS), origin, SHA-1.
  struct ShaderRef {
    uint8_t stage  = 0u;
    uint8_t origin = 0u;
    uint8_t sha[20] = { };

    bool operator == (const ShaderRef& o) const {
      return stage == o.stage && origin == o.origin && !std::memcmp(sha, o.sha, sizeof(sha));
    }
  };

  struct ShaderRefHash {
    size_t operator () (const ShaderRef& r) const {
      return size_t(fnv1a(&r, sizeof(r)));
    }
  };

  ShaderRef vsRef(const Entry& e);
  ShaderRef psRef(const Entry& e);

  /// Valid and used within PrewarmSessions of `session`.
  bool prewarmable(const Entry& e, uint32_t session);

  /// For the shader store: the D3D9 shaders the entries name, each once, those
  /// of the most recently used entries first (the cap's order).
  std::vector<ShaderRef> shadersByUse(const std::vector<Entry>& entries);

  /// For the shader store: the D3D9 shaders of the prewarmable entries whose
  /// every shader is available, each once, in the prewarm's order.
  std::vector<ShaderRef> shadersToPrewarm(const std::vector<Entry>& entries, uint32_t session,
                                          const std::function<bool(const ShaderRef&)>& available);

  /// Which recorded pipelines have all their shaders. Shaders are announced
  /// as the game creates them; an entry becomes ready once every shader it
  /// needs was announced. Ready entries come out ordered by the last session
  /// that used them, newest first, then by first use (then sessionsUsed); a
  /// seed's entries no draw has used come last. Not thread-safe.
  class PrewarmIndex {

  public:

    /// Indexes the entries used within PrewarmSessions of `session`; the
    /// rest are skipped. Shaders announced before are kept.
    void build(const std::vector<Entry>& entries, uint32_t session);

    /// Records the shader; appends newly ready entries to the queue.
    /// Returns how many became ready.
    uint32_t announce(const ShaderRef& ref);

    /// Next ready entry by priority; false if none.
    bool pop(Entry& out);

    size_t readyCount() const { return m_ready.size(); }
    size_t indexedCount() const { return m_pending.size(); }

    /// Entries that still need a shader nobody announced.
    size_t waitingCount() const { return m_waiting; }

  private:

    struct Pending {
      Entry    entry;
      uint32_t missing = 0u;
    };

    std::vector<Pending> m_pending;
    std::unordered_multimap<ShaderRef, uint32_t, ShaderRefHash> m_byShader;
    std::unordered_map<ShaderRef, bool, ShaderRefHash> m_announced;
    std::vector<uint32_t> m_ready;   // heap of indices into m_pending
    size_t m_waiting = 0u;

    void pushReady(uint32_t idx);

  };

  enum class PrewarmPhase : uint32_t {
    Open,        // shaders may still be announced; nothing is built yet
    Running,
    Done,        // every pipeline is accounted for
    Cancelled,   // no build is running and none will start
  };

  /// An offline prewarm (docs/prewarm-host.md). In Done the four counts add up to `total`.
  struct PrewarmProgress {
    PrewarmPhase phase       = PrewarmPhase::Open;
    uint32_t     total       = 0u;   // every pipeline eligible for the prewarm, ready or not
    uint32_t     completed   = 0u;   // built, or the same as one that was
    uint32_t     failed      = 0u;
    uint32_t     skipped     = 0u;   // a shader of it doesn't compile
    uint32_t     unavailable = 0u;   // a shader of it was never submitted; known once sealed
  };

  /**
   * \brief Single-producer, single-consumer ring of fixed capacity
   *
   * Preallocated: push() and pop() never allocate. T is copy-assigned in,
   * moved out, and reset to T() on pop so no reference outlives the slot.
   */
  template<typename T, size_t N>
  class SpscRing {
    static_assert((N & (N - 1u)) == 0u, "power of two");

  public:

    /// Producer only. False (nothing stored) if full.
    bool push(const T& v) {
      const size_t head = m_head.load(std::memory_order_relaxed);
      const size_t tail = m_tail.load(std::memory_order_acquire);

      if (head - tail >= N)
        return false;

      m_slots[head & (N - 1u)] = v;
      m_head.store(head + 1u, std::memory_order_release);
      return true;
    }

    /// Consumer only.
    bool pop(T& out) {
      const size_t tail = m_tail.load(std::memory_order_relaxed);
      const size_t head = m_head.load(std::memory_order_acquire);

      if (tail == head)
        return false;

      T& slot = m_slots[tail & (N - 1u)];
      out = std::move(slot);
      slot = T();
      m_tail.store(tail + 1u, std::memory_order_release);
      return true;
    }

  private:

    alignas(64) std::atomic<size_t> m_head = { 0u };
    alignas(64) std::atomic<size_t> m_tail = { 0u };
    std::array<T, N> m_slots = { };

  };

}
