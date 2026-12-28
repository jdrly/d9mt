#include "mtl_state_cache_core.h"

#include "../backend/mtl_pso_key.h"

#include <algorithm>
#include <cstdio>
#include <unordered_set>

namespace dxvk::statecache {

  namespace {

    constexpr char     Magic[8]      = { 'D', '9', 'M', 'T', 'S', 'T', 'C', '\0' };
    constexpr char     JournalMagic[8] = { 'D', '9', 'M', 'T', 'S', 'T', 'J', '\0' };
    constexpr uint32_t JournalCheckedHeader = 24u;   // magic, version, entry size, key signature
    constexpr uint32_t CheckedHeader = 56u;   // bytes covered by the header check

    // Identity = origins + link flag, then both SHA-1s and the key.
    constexpr size_t IdHeadBytes = 3u;
    constexpr size_t IdTailOffset = offsetof(Entry, vsSha);
    constexpr size_t IdTailBytes  = offsetof(Entry, reserved) - IdTailOffset;

    template<typename T>
    void put(std::vector<uint8_t>& out, size_t offset, const T& v) {
      std::memcpy(out.data() + offset, &v, sizeof(v));
    }

    template<typename T>
    T get(const uint8_t* p) {
      T v;
      std::memcpy(&v, p, sizeof(v));
      return v;
    }

    /// True if a should come out of the ready queue after b. The session comes before the first
    /// use: a pipeline first drawn late in one session can be on the next one's first screen,
    /// and most of what only older sessions drew isn't drawn again.
    bool lowerPriority(const Entry& a, const Entry& b) {
      if (!a.sessionsUsed != !b.sessionsUsed)   // from a seed, no draw has used it
        return !a.sessionsUsed;
      if (a.lastSession != b.lastSession)
        return a.lastSession < b.lastSession;
      if (a.firstUseMs != b.firstUseMs)
        return a.firstUseMs > b.firstUseMs;
      return a.sessionsUsed < b.sessionsUsed;
    }

    /// The cap's order: a used entry before an unused one (from a seed), then the most recent.
    bool moreRecentlyUsed(const Entry& a, const Entry& b) {
      if (!a.sessionsUsed != !b.sessionsUsed)
        return a.sessionsUsed != 0u;
      if (a.lastSession != b.lastSession)
        return a.lastSession > b.lastSession;
      return a.sessionsUsed > b.sessionsUsed;
    }

    bool migrate(Entry& e, StrideMigration& migration) {
      const uint64_t before = identityHash(e);
      const bool ok = !e.flags
        && std::all_of(std::begin(e.reserved), std::end(e.reserved), [] (uint8_t b) { return !b; })
        && backend::psoMakeStridesDynamic(e.key);
      if (ok)
        migration.ids[before] = identityHash(e);
      else
        migration.ids.emplace(before, before);   // keeps what another record with this identity gave
      return ok;
    }

    /// Ok, KeyMismatch or Migrated.
    ParseStatus signatureStatus(uint64_t found, uint64_t expected, const StrideMigration* pMigration) {
      if (found == expected)
        return ParseStatus::Ok;
      return pMigration && pMigration->from && found == pMigration->from
        ? ParseStatus::Migrated : ParseStatus::KeyMismatch;
    }

  }


  uint64_t fnv1a(const void* data, size_t size, uint64_t h) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0u; i < size; i++)
      h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
  }


  uint64_t identityHash(const Entry& e) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&e);
    return fnv1a(p + IdTailOffset, IdTailBytes, fnv1a(p, IdHeadBytes));
  }


  bool sameIdentity(const Entry& a, const Entry& b) {
    const uint8_t* pa = reinterpret_cast<const uint8_t*>(&a);
    const uint8_t* pb = reinterpret_cast<const uint8_t*>(&b);
    return !std::memcmp(pa, pb, IdHeadBytes)
        && !std::memcmp(pa + IdTailOffset, pb + IdTailOffset, IdTailBytes);
  }


  MissMatch classifyMiss(const Entry& miss, const std::vector<Entry>& recorded) {
    using Key = backend::RenderPsoKey;
    using Layout = backend::PsoVertexLayout;
    using Color = backend::PsoColorAttachment;
    static_assert(sizeof(Key) - Key::StateOffset == KeyBytes);

    static constexpr auto groups = [] {
      std::array<uint32_t, KeyBytes> result = {};
      for (size_t i = 0; i < KeyBytes; i++) {
        const size_t offset = i + Key::StateOffset;
        if (offset < offsetof(Key, layouts)) {
          result[i] = Attributes;
        } else if (offset < offsetof(Key, attrCount)) {
          const size_t field = (offset - offsetof(Key, layouts)) % sizeof(Layout);
          result[i] = field < offsetof(Layout, stepFunction) ? Strides : Steps;
        } else if (offset == offsetof(Key, attrCount) || offset == offsetof(Key, layoutCount)) {
          result[i] = Counts;
        } else if (offset < offsetof(Key, colors)) {
          result[i] = Strides;   // dynamicStrides
        } else if (offset >= offsetof(Key, colors) && offset < offsetof(Key, colorCount)) {
          const size_t field = (offset - offsetof(Key, colors)) % sizeof(Color);
          result[i] = field < offsetof(Color, blendEnabled) ? Formats : Blend;
        } else {
          result[i] = Other;
        }
      }
      return result;
    }();

    MissMatch best;
    std::pair<uint32_t, uint32_t> distance;
    for (const Entry& e : recorded) {
      if (e.vsOrigin != miss.vsOrigin || e.psOrigin != miss.psOrigin || e.psLinked != miss.psLinked
       || std::memcmp(e.vsSha, miss.vsSha, sizeof(e.vsSha))
       || std::memcmp(e.psSha, miss.psSha, sizeof(e.psSha)))
        continue;

      uint32_t fields = 0u, bytes = 0u;
      for (size_t i = 0; i < KeyBytes; i++) {
        if (e.key[i] != miss.key[i]) {
          fields |= groups[i];
          bytes++;
        }
      }

      if (!bytes)
        return { Exact, &e };

      const auto score = std::make_pair(uint32_t(__builtin_popcount(fields)), bytes);
      if (!best.nearest || score < distance
       || (score == distance && std::memcmp(e.key, best.nearest->key, KeyBytes) < 0)) {
        best = { fields, &e };
        distance = score;
      }
    }
    return best;
  }


  std::string missClassName(uint32_t fields) {
    if (fields == Exact)
      return "exact-existing";
    if (fields == NewPair)
      return "new-pair";

    std::string result;
    for (auto [bit, label] : {
        std::pair{ Attributes, "attributes" }, { Counts, "counts" },
        { Strides, "strides" }, { Steps, "steps" }, { Formats, "formats" },
        { Blend, "blend" }, { Other, "other" } }) {
      if (fields & bit) {
        if (!result.empty())
          result += '+';
        result += label;
      }
    }
    return result;
  }


  std::string missTimingLine(const MissTiming& t, uint64_t originNs) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "STATECACHE timing id=%016llx use=%s class=",
      (unsigned long long)t.id, t.late ? "late" : "miss");
    std::string line = buf + missClassName(t.fields);

    const auto field = [&] (const char* name, bool known, int64_t ns) {
      if (known)
        std::snprintf(buf, sizeof(buf), " %s=%.3f", name, double(ns) * 1e-6);
      else
        std::snprintf(buf, sizeof(buf), " %s=n/a", name);
      line += buf;
    };
    const auto at = [&] (const char* name, uint64_t ns) {
      field(name, ns != 0u, int64_t(ns - originNs));
    };
    at("shaderReady", t.shaderReadyNs);
    at("registered",  t.registeredNs);
    at("queued",      t.queuedNs);
    at("demand",      t.demandNs);
    at("done",        t.doneNs);
    field("leadMs",  t.shaderReadyNs && t.demandNs, int64_t(t.demandNs - t.shaderReadyNs));
    field("buildMs", t.doneNs != 0u, int64_t(t.buildNs));
    field("waitMs",  t.doneNs != 0u, int64_t(t.waitNs));
    return line + " state=" + t.state;
  }


  bool entryValid(const Entry& e) {
    if (e.vsOrigin != uint8_t(Origin::D3D9) && e.vsOrigin != uint8_t(Origin::FixedFunction))
      return false;
    if (e.psOrigin > uint8_t(Origin::FixedFunction) || e.psLinked > 1u)
      return false;
    if (e.psLinked && (e.psOrigin != uint8_t(Origin::D3D9) || e.vsOrigin != uint8_t(Origin::D3D9)))
      return false;
    return true;
  }


  ParseResult parse(const uint8_t* data, size_t size, uint64_t keySignature,
                    std::vector<Entry>& out, StrideMigration* pMigration) {
    ParseResult r;
    out.clear();

    if (!data || !size)
      return r;   // Empty

    if (size < 12u || std::memcmp(data, Magic, sizeof(Magic))) {
      r.status = ParseStatus::BadHeader;
      return r;
    }

    // The version decides how to read the rest, so it comes first: a newer
    // file may have a different header.
    const uint32_t version = get<uint32_t>(data + 8u);
    if (version > FormatVersion) {
      r.status = ParseStatus::NewerVersion;
      return r;
    }

    if (version < FormatVersion) {
      r.status = ParseStatus::OlderVersion;
      return r;
    }

    if (size < HeaderSize
     || get<uint32_t>(data + 12u) != HeaderSize
     || get<uint32_t>(data + 16u) != EntrySize
     || get<uint64_t>(data + CheckedHeader) != fnv1a(data, CheckedHeader)) {
      r.status = ParseStatus::BadHeader;
      return r;
    }

    r.session = get<uint32_t>(data + 32u);

    r.status = signatureStatus(get<uint64_t>(data + 24u), keySignature, pMigration);
    if (r.status == ParseStatus::KeyMismatch)
      return r;

    const uint32_t count = get<uint32_t>(data + 20u);
    const size_t   avail = (size - HeaderSize) / EntrySize;
    const size_t   n     = std::min<size_t>(count, avail);

    if (n < count || (size - HeaderSize) % EntrySize)
      r.truncated = 1u;

    out.reserve(n);

    for (size_t i = 0u; i < n; i++) {
      const uint8_t* p = data + HeaderSize + i * EntrySize;
      Entry e;
      std::memcpy(&e, p + 8u, sizeof(e));

      if (get<uint64_t>(p) != fnv1a(&e, sizeof(e)) || !entryValid(e)) {
        r.corrupt++;
        continue;
      }

      if (r.status == ParseStatus::Migrated && !migrate(e, *pMigration)) {
        r.skipped++;
        continue;
      }

      out.push_back(e);
    }

    return r;
  }


  std::vector<uint8_t> serialize(const std::vector<Entry>& entries,
                                 uint64_t keySignature, uint32_t session) {
    std::vector<uint8_t> out(HeaderSize, uint8_t(0u));

    std::memcpy(out.data(), Magic, sizeof(Magic));
    put<uint32_t>(out, 8u,  FormatVersion);
    put<uint32_t>(out, 12u, HeaderSize);
    put<uint32_t>(out, 16u, EntrySize);
    put<uint32_t>(out, 20u, uint32_t(entries.size()));
    put<uint64_t>(out, 24u, keySignature);
    put<uint32_t>(out, 32u, session);
    put<uint64_t>(out, CheckedHeader, fnv1a(out.data(), CheckedHeader));

    appendRecords(out, entries);

    return out;
  }


  std::vector<uint8_t> journalHeader(uint64_t keySignature) {
    std::vector<uint8_t> out(JournalHeaderSize, uint8_t(0u));
    std::memcpy(out.data(), JournalMagic, sizeof(JournalMagic));
    put<uint32_t>(out, 8u,  JournalVersion);
    put<uint32_t>(out, 12u, EntrySize);
    put<uint64_t>(out, 16u, keySignature);
    put<uint64_t>(out, JournalCheckedHeader, fnv1a(out.data(), JournalCheckedHeader));
    return out;
  }


  void appendRecords(std::vector<uint8_t>& out, const std::vector<Entry>& entries) {
    size_t offset = out.size();
    out.resize(offset + entries.size() * EntrySize);
    for (const Entry& e : entries) {
      put<uint64_t>(out, offset, fnv1a(&e, sizeof(Entry)));
      std::memcpy(out.data() + offset + 8u, &e, sizeof(Entry));
      offset += EntrySize;
    }
  }


  JournalParseResult parseJournal(const uint8_t* data, size_t size, uint64_t keySignature,
                                  std::vector<Entry>& out, StrideMigration* pMigration) {
    JournalParseResult r;
    out.clear();

    if (!data || !size)
      return r;   // Empty

    if (size < 12u || std::memcmp(data, JournalMagic, sizeof(JournalMagic))) {
      r.status = ParseStatus::BadHeader;
      return r;
    }

    const uint32_t version = get<uint32_t>(data + 8u);
    if (version != JournalVersion) {
      r.status = version > JournalVersion ? ParseStatus::NewerVersion : ParseStatus::OlderVersion;
      return r;
    }

    if (size < JournalHeaderSize
     || get<uint32_t>(data + 12u) != EntrySize
     || get<uint64_t>(data + JournalCheckedHeader) != fnv1a(data, JournalCheckedHeader)) {
      r.status = ParseStatus::BadHeader;
      return r;
    }

    r.status = signatureStatus(get<uint64_t>(data + 16u), keySignature, pMigration);
    if (r.status == ParseStatus::KeyMismatch)
      return r;

    out.reserve((size - JournalHeaderSize) / EntrySize);

    // A record is good where its check matches its content; between good records anything
    // else is skipped by moving one byte at a time. The origin bytes (entryValid) rule out
    // almost every wrong offset before the check is computed.
    size_t pos = JournalHeaderSize;
    size_t skipFrom = SIZE_MAX;   // start of the stretch being skipped
    while (pos + EntrySize <= size) {
      const uint8_t* p = data + pos;
      Entry e;
      std::memcpy(&e, p + 8u, offsetof(Entry, lastSession));

      if (entryValid(e)) {
        std::memcpy(&e, p + 8u, sizeof(e));
        if (get<uint64_t>(p) == fnv1a(&e, sizeof(e))) {
          if (skipFrom != SIZE_MAX) {
            r.corrupt++;
            skipFrom = SIZE_MAX;
          }
          r.records++;
          r.maxSession = std::max(r.maxSession, e.lastSession);
          if (r.status == ParseStatus::Migrated && !migrate(e, *pMigration))
            r.skipped++;
          else
            out.push_back(e);
          pos += EntrySize;
          continue;
        }
      }

      if (skipFrom == SIZE_MAX)
        skipFrom = pos;
      pos++;
    }

    r.tornBytes = uint32_t(size - std::min(skipFrom, pos));
    return r;
  }


  void noteUse(Entry& e, uint32_t session, uint32_t firstUseMs) {
    if (!e.sessionsUsed)
      e.firstUseMs = firstUseMs;

    if (e.lastSession != session) {
      e.lastSession = std::max(e.lastSession, session);
      if (e.sessionsUsed != ~0u)
        e.sessionsUsed++;
    }

    e.firstUseMs = std::min(e.firstUseMs, firstUseMs);
  }


  int32_t Database::find(const Entry& e, uint64_t h) const {
    auto range = m_index.equal_range(h);
    for (auto it = range.first; it != range.second; ++it) {
      if (sameIdentity(m_entries[it->second], e))
        return int32_t(it->second);
    }
    return -1;
  }


  bool Database::merge(const Entry& e) {
    const uint64_t h = identityHash(e);
    const int32_t  i = find(e, h);

    if (i < 0) {
      m_index.emplace(h, uint32_t(m_entries.size()));
      m_entries.push_back(e);
      return true;
    }

    Entry& d = m_entries[uint32_t(i)];
    if (!d.sessionsUsed != !e.sessionsUsed) {
      if (e.sessionsUsed)
        d = e;
      return false;
    }
    d.lastSession  = std::max(d.lastSession,  e.lastSession);
    d.sessionsUsed = std::max(d.sessionsUsed, e.sessionsUsed);
    d.firstUseMs   = std::min(d.firstUseMs,   e.firstUseMs);
    return false;
  }


  bool Database::use(const Entry& e, uint32_t session) {
    const uint64_t h = identityHash(e);
    const int32_t  i = find(e, h);

    if (i < 0) {
      Entry n = e;
      n.lastSession  = session;
      n.sessionsUsed = 1u;
      m_index.emplace(h, uint32_t(m_entries.size()));
      m_entries.push_back(n);
      return true;
    }

    noteUse(m_entries[uint32_t(i)], session, e.firstUseMs);
    return false;
  }


  const Entry* Database::get(const Entry& e) const {
    const int32_t i = find(e, identityHash(e));
    return i < 0 ? nullptr : &m_entries[size_t(i)];
  }


  bool Database::eraseUnlessUsedIn(const Entry& e, uint32_t session) {
    const int32_t i = find(e, identityHash(e));
    if (i < 0 || m_entries[uint32_t(i)].lastSession == session)
      return false;

    m_entries.erase(m_entries.begin() + i);
    rebuildIndex();
    return true;
  }


  uint32_t Database::applyCap(uint32_t max) {
    if (m_entries.size() <= max)
      return 0u;

    const uint32_t dropped = uint32_t(m_entries.size() - max);

    // Stable, so equal entries keep file order.
    std::stable_sort(m_entries.begin(), m_entries.end(), moreRecentlyUsed);

    m_entries.resize(max);
    rebuildIndex();
    return dropped;
  }


  uint32_t Database::seed(std::vector<Entry> candidates, uint32_t session, uint32_t max) {
    std::stable_sort(candidates.begin(), candidates.end(), moreRecentlyUsed);
    uint32_t added = 0u;

    for (Entry& e : candidates) {
      if (m_entries.size() >= max)
        break;
      if (get(e))
        continue;

      e.lastSession  = session ? session - 1u : 0u;
      e.sessionsUsed = 0u;
      merge(e);
      added++;
    }

    return added;
  }


  void Database::rebuildIndex() {
    m_index.clear();
    for (uint32_t i = 0u; i < m_entries.size(); i++)
      m_index.emplace(identityHash(m_entries[i]), i);
  }


  ShaderRef vsRef(const Entry& e) {
    ShaderRef r;
    r.stage  = 0u;
    r.origin = e.vsOrigin;
    std::memcpy(r.sha, e.vsSha, sizeof(r.sha));
    return r;
  }


  ShaderRef psRef(const Entry& e) {
    ShaderRef r;
    r.stage  = 1u;
    r.origin = e.psOrigin;
    std::memcpy(r.sha, e.psSha, sizeof(r.sha));
    return r;
  }


  bool prewarmable(const Entry& e, uint32_t session) {
    return entryValid(e) && e.lastSession <= session && session - e.lastSession <= PrewarmSessions;
  }


  /// The entries' D3D9 shaders, each once, in order, VS before PS.
  static std::vector<ShaderRef> uniqueD3D9Shaders(const std::vector<const Entry*>& order) {
    std::vector<ShaderRef> out;
    std::unordered_set<ShaderRef, ShaderRefHash> seen;
    for (const Entry* e : order) {
      for (const ShaderRef& ref : { vsRef(*e), psRef(*e) }) {
        if (ref.origin == uint8_t(Origin::D3D9) && seen.insert(ref).second)
          out.push_back(ref);
      }
    }
    return out;
  }


  std::vector<ShaderRef> shadersByUse(const std::vector<Entry>& entries) {
    std::vector<const Entry*> order;
    order.reserve(entries.size());
    for (const Entry& e : entries)
      order.push_back(&e);
    std::stable_sort(order.begin(), order.end(),
      [] (const Entry* a, const Entry* b) { return moreRecentlyUsed(*a, *b); });

    return uniqueD3D9Shaders(order);
  }


  std::vector<ShaderRef> shadersToPrewarm(const std::vector<Entry>& entries, uint32_t session,
                                          const std::function<bool(const ShaderRef&)>& available) {
    std::vector<const Entry*> order;
    for (const Entry& e : entries) {
      if (prewarmable(e, session) && available(vsRef(e)) && (!e.psOrigin || available(psRef(e))))
        order.push_back(&e);
    }
    std::stable_sort(order.begin(), order.end(),
      [] (const Entry* a, const Entry* b) { return lowerPriority(*b, *a); });

    return uniqueD3D9Shaders(order);
  }


  void PrewarmIndex::build(const std::vector<Entry>& entries, uint32_t session) {
    m_pending.clear();
    m_byShader.clear();
    m_ready.clear();
    m_waiting = 0u;

    for (const Entry& e : entries) {
      if (!prewarmable(e, session))
        continue;

      const uint32_t idx = uint32_t(m_pending.size());
      Pending p;
      p.entry = e;

      const ShaderRef refs[2] = { vsRef(e), psRef(e) };
      for (uint32_t s = 0u; s < 2u; s++) {
        if (refs[s].origin == uint8_t(Origin::None))
          continue;
        m_byShader.emplace(refs[s], idx);
        if (!m_announced.count(refs[s]))
          p.missing++;
      }

      m_pending.push_back(p);

      if (!p.missing)
        pushReady(idx);
      else
        m_waiting++;
    }
  }


  uint32_t PrewarmIndex::announce(const ShaderRef& ref) {
    if (!m_announced.emplace(ref, true).second)
      return 0u;

    uint32_t ready = 0u;
    auto range = m_byShader.equal_range(ref);

    for (auto it = range.first; it != range.second; ++it) {
      Pending& p = m_pending[it->second];
      if (p.missing && !--p.missing) {
        pushReady(it->second);
        m_waiting--;
        ready++;
      }
    }

    return ready;
  }


  void PrewarmIndex::pushReady(uint32_t idx) {
    m_ready.push_back(idx);
    std::push_heap(m_ready.begin(), m_ready.end(), [this] (uint32_t a, uint32_t b) {
      return lowerPriority(m_pending[a].entry, m_pending[b].entry);
    });
  }


  bool PrewarmIndex::pop(Entry& out) {
    if (m_ready.empty())
      return false;

    std::pop_heap(m_ready.begin(), m_ready.end(), [this] (uint32_t a, uint32_t b) {
      return lowerPriority(m_pending[a].entry, m_pending[b].entry);
    });

    out = m_pending[m_ready.back()].entry;
    m_ready.pop_back();
    return true;
  }

}
