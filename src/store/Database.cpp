#include "store/Database.h"

#include <sqlite3.h>

#include <format>

#include "core/Strings.h"

namespace mira::store {
namespace {

constexpr std::size_t kCacheLimit = 64;

// "database_damaged" only for a file SQLite can't read as a database, so a busy or failing disk
// isn't mistaken for one.
std::string ErrorCode(sqlite3* db) {
  const int code = db ? sqlite3_errcode(db) : SQLITE_NOMEM;
  return code == SQLITE_CORRUPT || code == SQLITE_NOTADB ? "database_damaged" : "database_error";
}

}  // namespace

Statement::~Statement() {
  if (!cached_) {
    sqlite3_finalize(stmt_);
    return;
  }
  if (!stmt_) return;  // moved from
  sqlite3_reset(stmt_);
  sqlite3_clear_bindings(stmt_);
  cached_->busy = false;
  if (cached_->orphaned) sqlite3_finalize(stmt_);
}

Statement& Statement::Bind(int index, std::string_view text) {
  NoteBind(sqlite3_bind_text(stmt_, index, text.data(), static_cast<int>(text.size()),
                             SQLITE_TRANSIENT));
  return *this;
}

Statement& Statement::Bind(int index, std::int64_t value) {
  NoteBind(sqlite3_bind_int64(stmt_, index, value));
  return *this;
}

Statement& Statement::Bind(int index, double value) {
  NoteBind(sqlite3_bind_double(stmt_, index, value));
  return *this;
}

Statement& Statement::BindNull(int index) {
  NoteBind(sqlite3_bind_null(stmt_, index));
  return *this;
}

Result<bool> Statement::Step() {
  const int code = bind_rc_ != 0 ? bind_rc_ : sqlite3_step(stmt_);
  if (code == SQLITE_ROW) return true;
  if (code == SQLITE_DONE) return false;
  sqlite3* db = sqlite3_db_handle(stmt_);
  return Err(ErrorCode(db), std::format("database: {}", sqlite3_errmsg(db)), kDiskHint);
}

Result<void> Statement::Run() {
  auto stepped = Step();
  sqlite3_reset(stmt_);  // so it can be bound and run again
  bind_rc_ = 0;
  if (!stepped) return std::unexpected(stepped.error());
  return {};
}

std::string Statement::Text(int column) const {
  const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt_, column));
  return text ? std::string(text, sqlite3_column_bytes(stmt_, column)) : std::string();
}

std::int64_t Statement::Int(int column) const {
  return sqlite3_column_int64(stmt_, column);
}
double Statement::Real(int column) const {
  return sqlite3_column_double(stmt_, column);
}
bool Statement::IsNull(int column) const {
  return sqlite3_column_type(stmt_, column) == SQLITE_NULL;
}

Database::~Database() {
  Close();
}

Result<void> Database::Open(const std::filesystem::path& file) {
  Close();
  std::error_code ec;
  std::filesystem::create_directories(file.parent_path(), ec);
  if (sqlite3_open_v2(file.c_str(), &db_,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    const Error error = LastError(std::format("could not open {}", file.string()));
    Close();
    return std::unexpected(error);
  }
  sqlite3_busy_timeout(db_, 5000);
  // strings::TitleCase, for migrations that re-case tags.
  sqlite3_create_function_v2(
      db_, "title_case", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr,
      [](sqlite3_context* context, int, sqlite3_value** args) {
        const auto* text = reinterpret_cast<const char*>(sqlite3_value_text(args[0]));
        if (text == nullptr) return sqlite3_result_null(context);
        const std::string out = strings::TitleCase(text);
        sqlite3_result_text(context, out.c_str(), static_cast<int>(out.size()), SQLITE_TRANSIENT);
      },
      nullptr, nullptr, nullptr);
  return Exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA foreign_keys=ON;");
}

void Database::ClearCache() {
  for (auto& [sql, entry] : cache_) {
    if (entry->busy) {
      entry->orphaned = true;
    } else {
      sqlite3_finalize(entry->stmt);
    }
  }
  cache_.clear();
}

void Database::Close() {
  ClearCache();
  if (db_) sqlite3_close_v2(db_);
  db_ = nullptr;
}

Error Database::LastError(std::string_view what) const {
  return {ErrorCode(db_), std::format("{}: {}", what, db_ ? sqlite3_errmsg(db_) : "out of memory"),
          kDiskHint};
}

Result<void> Database::Exec(std::string_view sql) {
  const std::string text(sql);
  if (sqlite3_exec(db_, text.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
    return std::unexpected(LastError("database"));
  }
  return {};
}

Result<Statement> Database::Prepare(std::string_view sql) {
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &stmt, nullptr) !=
      SQLITE_OK) {
    return std::unexpected(LastError("database"));
  }
  return Statement(stmt);
}

Result<Statement> Database::Cached(std::string_view sql) {
  auto found = cache_.find(sql);
  if (found != cache_.end() && !found->second->busy) {
    found->second->busy = true;
    return Statement(found->second->stmt, found->second);
  }
  if (found != cache_.end() || cache_.size() >= kCacheLimit) return Prepare(sql);
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v3(db_, sql.data(), static_cast<int>(sql.size()), SQLITE_PREPARE_PERSISTENT,
                         &stmt, nullptr) != SQLITE_OK) {
    return std::unexpected(LastError("database"));
  }
  auto entry = std::make_shared<CachedStatement>();
  entry->stmt = stmt;
  entry->busy = true;
  cache_.emplace(std::string(sql), entry);
  return Statement(stmt, entry);
}

Result<void> Database::Migrate(std::span<const std::string_view> steps) {
  ClearCache();
  std::size_t applied = 0;
  {
    // Finished before the steps run: an open statement keeps a step from dropping a table.
    auto version = Prepare("PRAGMA user_version");
    if (!version) return std::unexpected(version.error());
    if (auto row = version->Step(); !row) return std::unexpected(row.error());
    applied = static_cast<std::size_t>(version->Int(0));
  }
  if (applied > steps.size()) {
    return Err(
        "database_too_new",
        std::format("the library database is from a newer Mira (version {}, this one knows {})",
                    applied, steps.size()),
        "Update Mira, or start it with a copy of the library from before.");
  }
  for (std::size_t i = applied; i < steps.size(); ++i) {
    Transaction transaction(*this);
    if (auto begun = transaction.Begin(); !begun) return begun;
    if (auto done = Exec(steps[i]); !done) return done;
    if (auto done = Exec(std::format("PRAGMA user_version = {}", i + 1)); !done) return done;
    if (auto done = transaction.Commit(); !done) return done;
  }
  return {};
}

Result<void> Database::CheckSound() {
  auto check = Prepare("PRAGMA quick_check");
  if (!check) return std::unexpected(check.error());
  auto row = check->Step();
  if (!row) return std::unexpected(row.error());
  if (!*row || check->Text(0) != "ok")
    return Err("database_damaged", "the database failed its check");
  return {};
}

Result<void> Database::BackUp(const std::filesystem::path& file) {
  ClearCache();
  std::filesystem::path temp = file;
  temp += ".tmp";
  std::error_code ec;
  std::filesystem::remove(temp, ec);
  auto vacuum = Prepare("VACUUM INTO ?");
  if (!vacuum) return std::unexpected(vacuum.error());
  if (auto done = vacuum->Bind(1, temp.string()).Run(); !done) {
    std::filesystem::remove(temp, ec);
    return done;
  }
  std::filesystem::rename(temp, file, ec);
  if (ec)
    return Err("database_error", std::format("could not write {}: {}", file.string(), ec.message()),
               kDiskHint);
  return {};
}

Transaction::Transaction(Database& db) : db_(db) {}

Transaction::~Transaction() {
  if (open_) (void)db_.Exec("ROLLBACK");
}

Result<void> Transaction::Begin() {
  auto begun = db_.Exec("BEGIN IMMEDIATE");
  open_ = begun.has_value();
  return begun;
}

Result<void> Transaction::Commit() {
  auto committed = db_.Exec("COMMIT");
  if (committed) open_ = false;
  return committed;
}

}  // namespace mira::store
