#include "Container/robotics/TwinHistory.h"

#include <stdexcept>

#ifdef CONTAINER_ENABLE_TWIN_HISTORY

#include "Container/utility/Platform.h"
#include "TwinRecordingJson.h"
#include "TwinTelemetryLimits.h"
#include "TwinTelemetryValidation.h"

#include <nlohmann/json.hpp>

#ifdef CONTAINER_USE_WINSQLITE
#include <winsqlite/winsqlite3.h>
#else
#include <sqlite3.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <fstream>
#include <limits>
#include <memory>
#include <utility>

namespace container::robotics {
namespace {

namespace limits = twin_telemetry_limits;
namespace validation = twin_telemetry_validation;
constexpr int64_t applicationId = 0x42544853; // BTHS
constexpr int64_t databaseVersion = 1;
constexpr int64_t maxRecordingVersion = 5;
constexpr size_t maxEventBytes = 512 * 1024;
constexpr size_t maxWindowBytes = 32 * 1024 * 1024;

[[noreturn]] void invalidHistory(std::string_view detail) {
  throw std::runtime_error("BIM twin history " + std::string(detail));
}

[[noreturn]] void windowLimit() {
  throw TwinHistoryWindowLimit(
      "BIM twin history window exceeds the portable recording limits. Select a narrower time range, asset, or channel.");
}

// Bias by the sign bit so SQLite's signed INTEGER index is ordered across
// the full unsigned nanosecond domain, including timestamps above INT64_MAX.
constexpr int64_t encodeTime(uint64_t timestamp) noexcept {
  return std::bit_cast<int64_t>(timestamp ^ (uint64_t{1} << 63));
}

constexpr uint64_t decodeTime(int64_t timestamp) noexcept {
  return std::bit_cast<uint64_t>(timestamp) ^ (uint64_t{1} << 63);
}

struct CloseDatabase {
  void operator()(sqlite3* db) const noexcept { sqlite3_close(db); }
};

struct FinalizeStatement {
  void operator()(sqlite3_stmt* statement) const noexcept { sqlite3_finalize(statement); }
};

class DatabaseError : public std::runtime_error {
public:
  DatabaseError(int code, std::string detail) : std::runtime_error(std::move(detail)), code_(code) {}
  int code() const noexcept { return code_; }

private:
  int code_;
};

class Database {
public:
  Database(const std::filesystem::path& path, int flags) {
    if (path.empty()) invalidHistory("requires a database file path");
    sqlite3* db = nullptr;
    const auto rc = sqlite3_open_v2(util::pathToUtf8(std::filesystem::absolute(path)).c_str(), &db, flags, nullptr);
    db_.reset(db);
    check(rc, "could not open database");
    check(sqlite3_busy_timeout(get(), 5000), "could not set database busy timeout");
    sqlite3_limit(get(), SQLITE_LIMIT_LENGTH, static_cast<int>(2 * maxEventBytes));
    execute("PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON;");
  }

  sqlite3* get() const noexcept { return db_.get(); }

  void check(int rc, std::string_view operation) const {
    if (rc != SQLITE_OK) {
      const auto code = get() ? sqlite3_extended_errcode(get()) : rc;
      throw DatabaseError(code, "BIM twin history " + std::string(operation) + ": " +
                                (get() ? sqlite3_errmsg(get()) : sqlite3_errstr(rc)));
    }
  }

  void execute(const char* sql) const {
    check(sqlite3_exec(get(), sql, nullptr, nullptr, nullptr), "database operation failed");
  }

private:
  std::unique_ptr<sqlite3, CloseDatabase> db_;
};

class Statement {
public:
  Statement(const Database& db, const char* sql) : db_(db) {
    sqlite3_stmt* statement = nullptr;
    const auto rc = sqlite3_prepare_v2(db_.get(), sql, -1, &statement, nullptr);
    statement_.reset(statement);
    db_.check(rc, "could not prepare database query");
  }

  void bind(int index, int64_t value) {
    db_.check(sqlite3_bind_int64(get(), index, value), "could not bind database integer");
  }

  void bind(int index, std::string_view value) {
    db_.check(sqlite3_bind_text(get(), index, value.empty() ? "" : value.data(),
                               static_cast<int>(value.size()), SQLITE_TRANSIENT), "could not bind database text");
  }

  bool next() {
    const auto rc = sqlite3_step(get());
    if (rc == SQLITE_ROW) return true;
    if (rc == SQLITE_DONE) return false;
    db_.check(rc, "database query failed");
    invalidHistory("database query did not yield a row or finish");
  }

  void execute() {
    if (next()) invalidHistory("database write unexpectedly returned a row");
    reset();
  }

  void reset() {
    db_.check(sqlite3_reset(get()), "could not reset database query");
    db_.check(sqlite3_clear_bindings(get()), "could not clear database query parameters");
  }

  int64_t integer(int column) const {
    if (sqlite3_column_type(get(), column) != SQLITE_INTEGER) invalidHistory("has an invalid integer field");
    return sqlite3_column_int64(get(), column);
  }

  std::string_view text(int column) const {
    if (sqlite3_column_type(get(), column) != SQLITE_TEXT) invalidHistory("has an invalid text field");
    const auto* bytes = sqlite3_column_text(get(), column);
    if (!bytes) invalidHistory("could not read a text field");
    return {reinterpret_cast<const char*>(bytes), static_cast<size_t>(sqlite3_column_bytes(get(), column))};
  }

private:
  sqlite3_stmt* get() const noexcept { return statement_.get(); }

  const Database& db_;
  std::unique_ptr<sqlite3_stmt, FinalizeStatement> statement_;
};

class Transaction {
public:
  Transaction(const Database& db, const char* begin) : db_(db) { db_.execute(begin); }
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;
  ~Transaction() {
    if (!committed_) sqlite3_exec(db_.get(), "ROLLBACK", nullptr, nullptr, nullptr);
  }
  void commit() {
    db_.execute("COMMIT");
    committed_ = true;
  }

private:
  const Database& db_;
  bool committed_{};
};

int64_t scalar(const Database& db, const char* sql) {
  Statement query(db, sql);
  if (!query.next()) invalidHistory("database query returned no result");
  return query.integer(0);
}

// Only an empty, unclaimed database is eligible for initialization. An
// interrupted first transaction may leave an empty file for the next append.
bool checkSchema(const Database& db, bool canInitialize = false) {
  const auto id = scalar(db, "PRAGMA application_id");
  const auto version = scalar(db, "PRAGMA user_version");
  if (id == applicationId) {
    if (version != databaseVersion) invalidHistory("database has an unsupported schema version");
    return false;
  }
  if (canInitialize && id == 0 && version == 0 && !scalar(db, "SELECT EXISTS(SELECT 1 FROM sqlite_master)"))
    return true;
  invalidHistory("database does not have the BIM twin history application ID");
}

bool hasHistoryFileHeader(const std::filesystem::path& path) {
  // A read-only SQLite connection cannot read application_id while a hot
  // rollback journal needs recovery. Check the on-disk database header before
  // allowing SQLite to write so a foreign database is never recovered here.
  std::array<char, 100> header{};
  std::ifstream file(path, std::ios::binary);
  if (!file.read(header.data(), header.size()) ||
      std::string_view(header.data(), 16) != std::string_view("SQLite format 3\0", 16))
    return false;
  const auto uint32At = [&](size_t offset) {
    uint32_t value{};
    for (size_t index = offset; index < offset + 4; ++index)
      value = (value << 8) | static_cast<unsigned char>(header[index]);
    return value;
  };
  // The format stores user_version and application_id in big-endian order.
  return uint32At(60) == databaseVersion && uint32At(68) == applicationId;
}

bool journalStartedEmpty(const std::filesystem::path& path) {
  auto journal = path;
  journal += "-journal";
  std::ifstream file(journal, std::ios::binary);
  std::array<unsigned char, 20> header{};
  constexpr std::array<unsigned char, 8> magic{0xd9, 0xd5, 0x05, 0xf9, 0x20, 0xa1, 0x63, 0xd7};
  // The journal header records the original database size in pages. A
  // visible hot journal with zero pages may belong to a first interrupted append.
  return file.read(reinterpret_cast<char*>(header.data()), header.size()) &&
         std::equal(magic.begin(), magic.end(), header.begin()) &&
         std::all_of(header.begin() + 16, header.end(), [](auto byte) { return byte == 0; });
}

void checkBeforeWrite(const std::filesystem::path& path) {
  if (!std::filesystem::exists(path)) return;
  try {
    const Database db(path, SQLITE_OPEN_READONLY);
    const Transaction transaction(db, "BEGIN");
    checkSchema(db, true);
  } catch (const DatabaseError& error) {
    // BEGIN IMMEDIATE can recover a hot journal before application_id is
    // readable. Avoid recovering unrelated databases during appends as well.
    if (error.code() != SQLITE_READONLY_ROLLBACK ||
        (!hasHistoryFileHeader(path) && !journalStartedEmpty(path)))
      throw;
  }
}

template <typename Read>
auto readSnapshot(const std::filesystem::path& path, Read read) {
  const auto snapshot = [&](int flags) {
    const Database db(path, flags);
    if (flags == SQLITE_OPEN_READWRITE) db.execute("PRAGMA query_only=ON");
    const Transaction transaction(db, "BEGIN");
    checkSchema(db);
    return read(db);
  };
  try {
    return snapshot(SQLITE_OPEN_READONLY);
  } catch (const DatabaseError& error) {
    if (error.code() != SQLITE_READONLY_ROLLBACK || !hasHistoryFileHeader(path)) throw;
  }
  try {
    // Let SQLite recover its own journal before running any history queries.
    // query_only prevents ordinary writes without disabling journal recovery.
    return snapshot(SQLITE_OPEN_READWRITE);
  } catch (const DatabaseError& error) {
    const auto primary = error.code() & 0xff;
    if (primary != SQLITE_READONLY && primary != SQLITE_CANTOPEN && primary != SQLITE_PERM) throw;
    invalidHistory("database needs SQLite crash recovery. Open it from a writable location with its journal.");
  }
}

void initializeSchema(const Database& db, std::string_view metadata) {
  db.execute(R"sql(
    CREATE TABLE history_manifest(
      id INTEGER PRIMARY KEY CHECK(id=1),
      metadata TEXT NOT NULL,
      event_count INTEGER NOT NULL CHECK(event_count>=0),
      recording_version INTEGER NOT NULL
    );
    CREATE TABLE history_tracks(
      id INTEGER PRIMARY KEY,
      asset TEXT NOT NULL,
      kind TEXT NOT NULL,
      sub_id TEXT NOT NULL,
      producer TEXT NOT NULL,
      UNIQUE(asset, kind, sub_id, producer)
    );
    CREATE INDEX history_channel ON history_tracks(kind,sub_id,asset);
    CREATE TABLE history_events(
      track_id INTEGER NOT NULL REFERENCES history_tracks(id),
      observed INTEGER NOT NULL,
      event_json TEXT NOT NULL,
      PRIMARY KEY(track_id, observed)
    ) WITHOUT ROWID;
    CREATE INDEX history_time ON history_events(observed, track_id);
  )sql");
  db.execute(("PRAGMA application_id=" + std::to_string(applicationId)).c_str());
  db.execute(("PRAGMA user_version=" + std::to_string(databaseVersion)).c_str());
  Statement insert(db, "INSERT INTO history_manifest VALUES(1,?,0,1)");
  insert.bind(1, metadata);
  insert.execute();
}

struct Manifest {
  TwinRecording metadata;
  int64_t count{};
  uint32_t version{1};
};

Manifest readManifest(const Database& db) {
  Statement query(db, "SELECT metadata,event_count,recording_version FROM history_manifest WHERE id=1");
  if (!query.next()) invalidHistory("database is missing its metadata");
  const auto count = query.integer(1);
  const auto version = query.integer(2);
  const auto bytes = query.text(0);
  if (count < 1 || version < 1 || version > maxRecordingVersion || bytes.size() > maxEventBytes)
    invalidHistory("database contains invalid metadata");
  return {twin_json::parseMetadata(bytes), count, static_cast<uint32_t>(version)};
}

void validateSelector(std::string_view selector, std::string_view name) {
  if (!selector.empty() && (selector.size() > limits::maxIdentityBytes ||
      selector.find_first_not_of(' ') == std::string_view::npos ||
      std::ranges::any_of(selector, [](unsigned char ch) { return ch < 32 || ch == 127; })))
    invalidHistory(std::string(name) + " selector must be bounded text without control characters");
}

std::string selectorConditions(const TwinHistoryRange& range) {
  std::string result;
  if (!range.asset.empty()) result += " AND t.asset=?";
  if (!range.channel.empty()) result += " AND t.kind='equipment-measurement' AND t.sub_id=?";
  return result;
}

void bindSelectors(Statement& query, int first, const TwinHistoryRange& range) {
  if (!range.asset.empty()) query.bind(first++, range.asset);
  if (!range.channel.empty()) query.bind(first, range.channel);
}

constexpr std::string_view eventColumns =
    "SELECT e.observed,e.event_json,t.asset,t.kind,t.sub_id,t.producer "
    "FROM history_events e JOIN history_tracks t ON e.track_id=t.id ";

class Window {
public:
  explicit Window(TwinRecording metadata) : recording_(std::move(metadata)) {
    // Reserve room for the portable envelope and one comma per selected row.
    bytes_ = twin_json::serializeMetadata(recording_).size() + 128;
  }

  void append(Statement& rows) {
    while (rows.next()) {
      const auto bytes = rows.text(1);
      if (recording_.events.size() == limits::maxEvents || bytes.size() + 1 > maxWindowBytes - bytes_)
        windowLimit();
      if (bytes.size() > maxEventBytes) invalidHistory("contains an oversized event");
      auto event = twin_json::parseEvent(bytes, rows.text(3));
      const auto [asset, kind, subId, producer] = validation::trackKey(event);
      if (event.timestampNanoseconds != decodeTime(rows.integer(0)) || asset != rows.text(2) ||
          subId != rows.text(4) || producer != rows.text(5))
        invalidHistory("event payload does not match its indexed track and timestamp");
      const auto geometry = validation::validateEvent(event);
      if (geometry.planPoints > limits::maxTotalPlanPoints - geometry_.planPoints ||
          geometry.occupancyCells > limits::maxTotalOccupancyCells - geometry_.occupancyCells)
        windowLimit();
      geometry_.planPoints += geometry.planPoints;
      geometry_.occupancyCells += geometry.occupancyCells;
      bytes_ += bytes.size() + 1;
      recording_.events.push_back(std::move(event));
    }
    rows.reset();
  }

  TwinRecording finish() {
    std::ranges::sort(recording_.events, {}, validation::eventOrder);
    return std::move(recording_);
  }

private:
  TwinRecording recording_;
  size_t bytes_{};
  validation::EventGeometrySize geometry_;
};

void appendContext(const Database& db, const TwinHistoryRange& range, Window& window) {
  const auto trackSql = "SELECT t.id,t.kind FROM history_tracks t "
      "WHERE EXISTS(SELECT 1 FROM history_events e WHERE e.track_id=t.id AND e.observed<=?)" +
      selectorConditions(range);
  Statement tracks(db, trackSql.c_str());
  tracks.bind(1, encodeTime(range.lastTimestampNanoseconds));
  bindSelectors(tracks, 2, range);
  const auto priorSql = std::string(eventColumns) +
      "WHERE e.track_id=? AND e.observed<? ORDER BY e.observed DESC LIMIT ?";
  const auto laterSql = std::string(eventColumns) +
      "WHERE e.track_id=? AND e.observed>? ORDER BY e.observed LIMIT 1";
  Statement prior(db, priorSql.c_str());
  Statement later(db, laterSql.c_str());
  while (tracks.next()) {
    const auto track = tracks.integer(0);
    const bool pose = tracks.text(1) == "robot-pose";
    prior.bind(1, track);
    prior.bind(2, encodeTime(range.firstTimestampNanoseconds));
    prior.bind(3, pose ? static_cast<int64_t>(limits::maxObservedPoints) : 1);
    window.append(prior);
    if (pose) {
      later.bind(1, track);
      later.bind(2, encodeTime(range.lastTimestampNanoseconds));
      window.append(later);
    }
  }
}

class AppendBatch {
public:
  explicit AppendBatch(const Database& db) : db_(db),
      findTrack_(db, "SELECT id FROM history_tracks WHERE asset=? AND kind=? AND sub_id=? AND producer=?"),
      insertTrack_(db, "INSERT INTO history_tracks(asset,kind,sub_id,producer) VALUES(?,?,?,?)"),
      findEvent_(db, "SELECT event_json FROM history_events WHERE track_id=? AND observed=?"),
      insertEvent_(db, "INSERT INTO history_events(track_id,observed,event_json) VALUES(?,?,?)") {}

  bool append(const TwinEvent& event) {
    const auto encoded = twin_json::event(event);
    const auto& kind = encoded.at("kind").get_ref<const std::string&>();
    const auto track = trackId(event, kind);
    const auto timestamp = encodeTime(event.timestampNanoseconds);
    findEvent_.bind(1, track);
    findEvent_.bind(2, timestamp);
    if (findEvent_.next()) {
      const auto existing = twin_json::parseEvent(findEvent_.text(0), kind);
      findEvent_.reset();
      // Match the ingest session's retransmission semantics, keeping the
      // original receipt timestamp for a repeated source and payload.
      if (existing.entityId == event.entityId && existing.source == event.source && existing.payload == event.payload)
        return false;
      invalidHistory("conflict for asset " + event.entityId + " at timestamp " +
                     std::to_string(event.timestampNanoseconds) + ". The batch was rolled back.");
    }
    findEvent_.reset();
    const auto bytes = encoded.dump();
    if (bytes.size() > maxEventBytes) invalidHistory("event exceeds the SQLite history row limit");
    insertEvent_.bind(1, track);
    insertEvent_.bind(2, timestamp);
    insertEvent_.bind(3, bytes);
    insertEvent_.execute();
    return true;
  }

private:
  int64_t trackId(const TwinEvent& event, std::string_view kind) {
    const auto [asset, index, subId, producer] = validation::trackKey(event);
    const auto bindKey = [&](Statement& query) {
      query.bind(1, asset);
      query.bind(2, kind);
      query.bind(3, subId);
      query.bind(4, producer);
    };
    bindKey(findTrack_);
    if (findTrack_.next()) {
      const auto id = findTrack_.integer(0);
      findTrack_.reset();
      return id;
    }
    findTrack_.reset();
    bindKey(insertTrack_);
    insertTrack_.execute();
    return sqlite3_last_insert_rowid(db_.get());
  }

  const Database& db_;
  Statement findTrack_, insertTrack_, findEvent_, insertEvent_;
};

} // namespace

bool twinHistoryAvailable() noexcept { return true; }

TwinHistoryInfo readTwinHistoryInfo(const std::filesystem::path& path) {
  return readSnapshot(path, [](const Database& db) {
    auto manifest = readManifest(db);
    return TwinHistoryInfo{
        .metadata = std::move(manifest.metadata),
        .firstTimestampNanoseconds = decodeTime(scalar(db, "SELECT observed FROM history_events ORDER BY observed LIMIT 1")),
        .lastTimestampNanoseconds = decodeTime(scalar(db, "SELECT observed FROM history_events ORDER BY observed DESC LIMIT 1")),
        .eventCount = static_cast<uint64_t>(manifest.count),
        .recordingVersion = manifest.version};
  });
}

TwinRecording readTwinHistoryWindow(const std::filesystem::path& path, const TwinHistoryRange& range) {
  if (range.firstTimestampNanoseconds > range.lastTimestampNanoseconds)
    throw std::invalid_argument("BIM twin history requires first timestamp <= last timestamp");
  validateSelector(range.asset, "asset");
  validateSelector(range.channel, "channel");
  return readSnapshot(path, [&](const Database& db) {
    Window window(readManifest(db).metadata);
    const auto sql = std::string(eventColumns) + "WHERE e.observed BETWEEN ? AND ?" + selectorConditions(range);
    Statement rows(db, sql.c_str());
    rows.bind(1, encodeTime(range.firstTimestampNanoseconds));
    rows.bind(2, encodeTime(range.lastTimestampNanoseconds));
    bindSelectors(rows, 3, range);
    window.append(rows);
    if (range.includeContext) appendContext(db, range, window);
    return window.finish();
  });
}

uint64_t appendTwinHistory(const std::filesystem::path& path, TwinRecording recording) {
  const auto metadata = twin_json::serializeMetadata(recording);
  if (recording.events.empty() || recording.events.size() > limits::maxEvents)
    invalidHistory("append requires 1..65,536 observations");
  validation::EventGeometrySize geometry;
  for (const auto& event : recording.events) {
    const auto size = validation::validateEvent(event);
    if (size.planPoints > limits::maxTotalPlanPoints - geometry.planPoints ||
        size.occupancyCells > limits::maxTotalOccupancyCells - geometry.occupancyCells)
      invalidHistory("append exceeds the portable recording geometry limits");
    geometry.planPoints += size.planPoints;
    geometry.occupancyCells += size.occupancyCells;
  }

  checkBeforeWrite(path);
  const Database db(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
  Transaction transaction(db, "BEGIN IMMEDIATE");
  auto manifest = Manifest{};
  if (checkSchema(db, true)) initializeSchema(db, metadata);
  else {
    manifest = readManifest(db);
    if (twin_json::serializeMetadata(manifest.metadata) != metadata)
      invalidHistory("metadata does not match the database scene, source namespace, clock, and staleness settings");
  }
  AppendBatch batch(db);
  int64_t inserted = 0;
  for (const auto& event : recording.events)
    if (batch.append(event)) ++inserted;
  if (inserted) {
    if (inserted > (std::numeric_limits<int64_t>::max)() - manifest.count)
      invalidHistory("observation count exceeds the SQLite integer limit");
    Statement update(db, "UPDATE history_manifest SET event_count=?,recording_version=? WHERE id=1");
    update.bind(1, manifest.count + inserted);
    update.bind(2, static_cast<int64_t>((std::max)(manifest.version, twin_json::recordingVersion(recording))));
    update.execute();
  }
  transaction.commit();
  return static_cast<uint64_t>(inserted);
}

} // namespace container::robotics

#else

namespace container::robotics {
namespace {

[[noreturn]] void historyDisabled() {
  throw std::runtime_error("SQLite BIM twin history is disabled. Configure with -DENABLE_TWIN_HISTORY=ON.");
}

} // namespace

bool twinHistoryAvailable() noexcept { return false; }
TwinHistoryInfo readTwinHistoryInfo(const std::filesystem::path&) { historyDisabled(); }
TwinRecording readTwinHistoryWindow(const std::filesystem::path&, const TwinHistoryRange&) { historyDisabled(); }
uint64_t appendTwinHistory(const std::filesystem::path&, TwinRecording) { historyDisabled(); }

} // namespace container::robotics

#endif
