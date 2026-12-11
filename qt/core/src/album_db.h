#pragma once
// One portable database per album. Connections are short-lived so moving or clearing an album never leaves an open
// handle to an obsolete database.
#include "db.h"
#include "entry.h"

#include <functional>
#include <memory>

namespace core::album_db {

struct CodecCache;

class FileReader {
public:
  explicit FileReader(const QString &path);
  ~FileReader();
  FileReader(FileReader &&) noexcept;
  FileReader &operator=(FileReader &&) = delete;
  std::optional<FileMetaEntry> get(const QString &name);
private:
  db::Connection conn_;
  QString path_;
  std::optional<db::Statement> select_;
  std::unique_ptr<CodecCache> codec_;
};

void initialize(const QString &path, const AlbumMeta &album);  // Tests.
void initializeLegacy(const QString &path);
AlbumMeta subset(const QString &path, const QStringList &names, bool related);
void patch(const QString &path, const QStringList &names, const AlbumMeta &album);
void remove(const QString &path, const QStringList &names);
// The names of all rows and ignored pairs, without decoding a row.
QStringList recordedNames(const QString &path);
void ignorePairs(const QString &path, const QStringList &names);
bool clearIgnores(const QString &path);
std::optional<FileMetaEntry> readFile(const QString &path, const QString &name);
AlbumMeta read(const QString &path);
void replace(const QString &path, const AlbumMeta &album);  // Tests.

using Rows = QHash<QString, FileMetaEntry>;
// The hot path touches only the requested primary keys, even in a huge album.
template <typename T> T updateRows(const QString &path, const std::function<T(db::Connection &, Rows &)> &update);
void updateRowsVoid(const QString &path, const std::function<void(db::Connection &, Rows &)> &update);
FileMetaEntry entry(db::Connection &conn, const QString &name);
// Rewrites every row sealed (`seal`) or in the clear, renaming rows and ignored pairs per `renames` (old -> new).
void reseal(const QString &path, bool seal, const QHash<QString, QString> &renames = {});
// Moves one row to a new name in a single transaction, with its ignored pairs.
void renameRow(const QString &path, const QString &from, const QString &to, const FileMetaEntry &entry);
// Reads existing `to` (falling back to `from`), mutates it via `modify`, and moves the row in one connection/transaction.
FileMetaEntry renameRowInPlace(const QString &path, const QString &from, const QString &to, const std::function<void(FileMetaEntry &)> &modify);
// Moves multiple rows in a single transaction, with their ignored pairs.
struct RowRename {
  QString from, to;
  FileMetaEntry entry;
};
void renameRowsBatch(const QString &path, const std::vector<RowRename> &renames);
// Reads every file row in one pass, avoiding per-row SQLite opens.
Rows readAllFiles(const QString &path);

db::Connection connect(const QString &path, bool writable);
void putRows(db::Connection &conn, const Rows &rows);
void publishRows(const QString &path, const Rows &rows);

template <typename T> T updateRows(const QString &path, const std::function<T(db::Connection &, Rows &)> &update) {
  std::optional<T> result;
  updateRowsVoid(path, [&](db::Connection &conn, Rows &rows) { result.emplace(update(conn, rows)); });
  return std::move(*result);
}

}  // namespace core::album_db
