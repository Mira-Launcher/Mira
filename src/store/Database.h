#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "core/Result.h"

struct sqlite3;
struct sqlite3_stmt;

namespace mira::store {

// A statement kept by Database::Cached between uses. `busy` while a Statement holds it; a cache
// clear while busy sets `orphaned`, and the holder finalizes it on release.
struct CachedStatement {
  sqlite3_stmt* stmt = nullptr;
  bool busy = false;
  bool orphaned = false;
};

// One prepared statement. Bind with 1-based indexes, Step until it returns false.
// A cached one is reset and unbound on destruction and goes back to its cache.
class Statement {
 public:
  explicit Statement(sqlite3_stmt* stmt) : stmt_(stmt) {}
  Statement(sqlite3_stmt* stmt, std::shared_ptr<CachedStatement> cached)
      : stmt_(stmt), cached_(std::move(cached)) {}
  Statement(Statement&& other) noexcept
      : stmt_(std::exchange(other.stmt_, nullptr)),
        cached_(std::move(other.cached_)),
        bind_rc_(other.bind_rc_) {}
  Statement& operator=(Statement&&) = delete;
  Statement(const Statement&) = delete;
  ~Statement();

  Statement& Bind(int index, std::string_view text);
  Statement& Bind(int index, std::int64_t value);
  Statement& Bind(int index, double value);
  Statement& BindNull(int index);

  // True while there is a row to read.
  Result<bool> Step();
  Result<void> Run();  // Step for a statement that returns no rows; it can then be run again

  std::string Text(int column) const;
  std::int64_t Int(int column) const;
  double Real(int column) const;
  bool IsNull(int column) const;

 private:
  // Keeps the first failed bind; Step reports it instead of running with a missing value.
  void NoteBind(int rc) {
    if (bind_rc_ == 0) bind_rc_ = rc;
  }

  sqlite3_stmt* stmt_;
  std::shared_ptr<CachedStatement> cached_;
  int bind_rc_ = 0;  // SQLITE_OK
};

class Database {
 public:
  Database() = default;
  Database(const Database&) = delete;
  ~Database();

  Result<void> Open(const std::filesystem::path& file);
  void Close();
  bool IsOpen() const { return db_ != nullptr; }

  Result<void> Exec(std::string_view sql);
  Result<Statement> Prepare(std::string_view sql);
  // Like Prepare, for fixed SQL only (never text with values baked in): the compiled statement is
  // kept for the next call. A copy already in use gets a one-off prepare instead. Not thread-safe
  // on its own; callers hold the lock that guards the Database.
  Result<Statement> Cached(std::string_view sql);
  // Prepares `sql`, binds `args` to ?1, ?2... in order and runs it: a statement with no rows.
  template <typename... Args>
  Result<void> Run(std::string_view sql, const Args&... args) {
    auto statement = Prepare(sql);
    if (!statement) return std::unexpected(statement.error());
    int index = 1;
    (statement->Bind(index++, args), ...);
    return statement->Run();
  }
  template <typename... Args>
  Result<void> RunCached(std::string_view sql, const Args&... args) {
    auto statement = Cached(sql);
    if (!statement) return std::unexpected(statement.error());
    int index = 1;
    (statement->Bind(index++, args), ...);
    return statement->Run();
  }
  // Applies the steps past PRAGMA user_version, each in a transaction of its own.
  Result<void> Migrate(std::span<const std::string_view> steps);
  // PRAGMA quick_check. "database_damaged" when it finds damage; any other error means the check
  // couldn't run (a busy or failing disk), which says nothing about the file.
  Result<void> CheckSound();
  // A consistent copy of the whole database, written beside `file` and renamed over it.
  Result<void> BackUp(const std::filesystem::path& file);

 private:
  struct SqlHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view text) const {
      return std::hash<std::string_view>{}(text);
    }
  };

  Error LastError(std::string_view what) const;
  void ClearCache();

  sqlite3* db_ = nullptr;
  std::unordered_map<std::string, std::shared_ptr<CachedStatement>, SqlHash, std::equal_to<>>
      cache_;
};

// Rolls back unless committed. Not nestable: a caller already inside one doesn't open another.
class Transaction {
 public:
  explicit Transaction(Database& db);
  ~Transaction();
  Transaction(const Transaction&) = delete;

  Result<void> Begin();
  Result<void> Commit();

 private:
  Database& db_;
  bool open_ = false;
};

}  // namespace mira::store
