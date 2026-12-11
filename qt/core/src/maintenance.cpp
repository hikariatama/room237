// Maintenance commands of the debug panel, and the one-way import of the 6.x profile.
#include "maintenance.h"

#include "album.h"
#include "album_db.h"
#include "catalog.h"
#include "constants.h"
#include "metadata.h"
#include "thumb.h"
#include "util.h"
#include "vault.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <atomic>

namespace core::maintenance {

namespace {
void clearThumbnailFiles(const Directory &album) {
  auto directory = album.optionalChild(thumb::kThumbDir);
  if (!directory) return;
  auto lease = FileLock::acquireIn(*directory, path::fileName(thumb::maintenanceLockPath(thumb::kThumbDir)), std::chrono::seconds(readSettings().ffmpeg.timeoutSecs * 2 + 5), std::chrono::milliseconds(5));
  // Generators hold the lease shared, so none is running here.
  for (const DirEntry &entry : directory->entries()) {
    // The directory's own leases stay. Unleased temps from older binaries may still have an active owner.
    if ((entry.name.startsWith(QLatin1String(".room237-")) && entry.name.endsWith(QLatin1String(".lock"))) || (entry.name.startsWith(QLatin1String(".room237-thumbnail-")) && !entry.name.startsWith(thumb::kTempPrefix))) continue;
    directory->removeEntry(entry.name);
  }
}
QStringList mediaIn(const QString &album) {
  const QSet<QString> hidden = metadata::hiddenHeicNames(album);
  QStringList files;
  for (const DirEntry &entry : readDir(album))
    if (!hidden.contains(entry.name) && constants::isMedia(entry.name)) files << path::join(album, entry.name);
  return files;
}
}  // namespace

quint64 rebuildThumbnails(const QString &root) {
  if (!isDir(root)) fail(QStringLiteral("%1 is not a directory").arg(root));
  vault::requireUnlocked(root);
  Directory library(canonical(root));
  quint64 written = 0;
  for (const QString &album : album::walkAlbumPaths(root)) {
    const QString thumbDir = path::join(album, thumb::kThumbDir);
    clearThumbnailFiles(library.descend(path::relative(album, root)));
    createDerivedDir(thumbDir);
    std::atomic<quint64> done {0};
    const QStringList files = mediaIn(album);
    parallelFor(size_t(files.size()), defaultParallelism(4, 16), [&](size_t i) {
      metadata::BackgroundMetadataWrites batched;
      try {
        thumb::ensureThumb(files[qsizetype(i)], thumbDir);
        ++done;
      } catch (const std::exception &) {
      }
    });
    written += done;
  }
  return written;
}

quint64 rebuildMetadata(const QString &root) {
  if (!isDir(root)) fail(QStringLiteral("%1 is not a directory").arg(root));
  vault::requireUnlocked(root);
  const AdvancedSettings settings = readSettings();
  quint64 written = 0;
  for (const QString &album : album::walkAlbumPaths(root)) {
    QStringList files;
    QSet<QString> visited;
    for (const QString &file : mediaIn(album)) {
      if (visited.contains(file)) continue;
      visited.insert(file);
      files << file;
    }
    std::atomic<quint64> done{0};
    parallelFor(size_t(files.size()), defaultParallelism(4, 16), [&](size_t i) {
      metadata::BackgroundMetadataWrites batched;
      metadata::getFileMetadataWithSettings(files[qsizetype(i)], settings);
      ++done;
    });
    written += done;
  }
  return written;
}

quint64 resetDuplicates(const QString &root) {
  if (!isDir(root)) fail(QStringLiteral("%1 is not a directory").arg(root));
  vault::requireUnlocked(root);
  quint64 removed = 0;
  for (const QString &album : album::walkAlbumPaths(root)) {
    metadata::prepareDatabase(album);
    auto guard = metadata::lockMetadataForWrite({album});
    if (album_db::clearIgnores(path::join(album, QStringLiteral(".room237-metadata/album.sqlite")))) ++removed;
  }
  return removed;
}

quint64 clearRoom237Artifacts(const QString &root) {
  if (!isDir(root)) fail(QStringLiteral("%1 is not a directory").arg(root));
  vault::requireUnlocked(root);
  Directory library(canonical(root));
  quint64 cleared = 0;
  QStringList dirs = album::walkAlbumPaths(root);
  dirs << root;
  for (const QString &dir : dirs) {
    {
      auto guard = metadata::lockMetadataForWrite({dir});
      const QString metaDir = path::join(dir, metadata::kMetaDir);
      if (isDir(metaDir)) {
        try {
          auto dirCap = library.descend(path::relative(dir, root)).optionalChild(metadata::kMetaDir);
          if (dirCap) {
            bool removedAny = false;
            for (const DirEntry &entry : dirCap->entries()) {
              if (entry.name == QLatin1String(".lock")) continue;
              dirCap->removeEntry(entry.name);
              removedAny = true;
            }
            if (removedAny) ++cleared;
          }
        } catch (const Error &e) {
          qWarning("failed to clear %s: %s", qUtf8Printable(metaDir), qUtf8Printable(e.message()));
        }
      }
      for (const char *legacyName : {".room237-meta.json", ".room237-metadata.lock", ".room237-inventory.lock", ".room237-duplicates.lock"}) {
        const QString legacy = path::join(dir, QLatin1String(legacyName));
        if (entryExists(legacy)) {
          try {
            removeFile(legacy);
            ++cleared;
          } catch (const Error &e) {
            qWarning("failed to remove %s: %s", qUtf8Printable(legacy), qUtf8Printable(e.message()));
          }
        }
      }
      // A thumbnail worker persists metadata while holding its preview lock. Release metadata locks before waiting on
      // any preview lock.
    }
    const QString thumbDir = path::join(dir, thumb::kThumbDir);
    if (exists(thumbDir)) {
      try {
        clearThumbnailFiles(library.descend(path::relative(dir, root)));
        ++cleared;
      } catch (const Error &e) {
        qWarning("failed to remove %s: %s", qUtf8Printable(thumbDir), qUtf8Printable(e.message()));
      }
    }
  }
  catalog::clear(root);
  return cleared;
}

// One-way import of the Tauri profile. The old profile is only read, so the old app keeps working. Every step can
// repeat after a crash: files appear through atomic renames and the marker comes last.
namespace {
bool writeAtomic(const Directory &profile, const QString &name, const QByteArray &bytes) {
  try {
    profile.writeAtomic(name, bytes);
    return true;
  } catch (const Error &) {
    return false;
  }
}
std::optional<QByteArray> readLegacy(const Directory &legacy, const QString &name) {
  for (const DirEntry &entry : legacy.entries()) {
    if (entry.name != name) continue;
    if (!entry.isFile) fail(QStringLiteral("Legacy profile source is not a regular non-link file"));
    try { return legacy.readOptionalRegular(name); }
    catch (const Error &) { return std::nullopt; }  // Preserve best-effort import of an unreadable regular source.
  }
  return std::nullopt;
}
std::optional<QJsonObject> legacyUiState(const Directory &legacy) {
  const auto bytes = readLegacy(legacy, QStringLiteral("state.json"));
  if (!bytes) return std::nullopt;
  const QJsonDocument store = QJsonDocument::fromJson(*bytes);
  if (!store.isObject()) return std::nullopt;
  const QJsonValue inner = store.object().value(QLatin1String("room237-storage"));
  if (inner.isUndefined()) return std::nullopt;
  if (inner.isString()) {
    const QJsonDocument state = QJsonDocument::fromJson(inner.toString().toUtf8());
    if (!state.isObject()) return std::nullopt;
    return state.object();
  }
  if (!inner.isObject()) return std::nullopt;
  return inner.toObject();
}
}  // namespace

MigrationOutcome migrateProfile(const QString &profile, const QString &legacy) {
  const QString marker = path::join(profile, QStringLiteral("migration-tauri.json"));
  if (isFile(marker)) return {MigrationOutcome::AlreadyDone};
  if (!isDir(legacy) || legacy == profile) return {MigrationOutcome::NoLegacyProfile};
  try {
    createDirs(profile);
  } catch (const Error &) {
  }
  const QString realProfile = canonical(profile), realLegacy = canonical(legacy);
  if (!qaPathAllowed(realProfile) || !qaPathAllowed(realLegacy)) fail(QStringLiteral("QA fence refused profile migration"));
  Directory target(realProfile), source(realLegacy);
  MigrationOutcome outcome{MigrationOutcome::Imported};
  const QString settingsTarget = path::join(profile, QStringLiteral("settings.json"));
  if (!exists(settingsTarget)) {
    // Corrupt settings stay behind: the core reports them instead of silently losing privacy flags.
    if (const auto bytes = readLegacy(source, QStringLiteral("settings.json"))) {
      if (QJsonDocument::fromJson(*bytes).isObject() && writeAtomic(target, QStringLiteral("settings.json"), *bytes)) outcome.settings = true;
    }
  }
  const QString stateTarget = path::join(profile, QStringLiteral("ui-state.json"));
  if (!exists(stateTarget))
    if (const auto state = legacyUiState(source)) outcome.state = writeAtomic(target, QStringLiteral("ui-state.json"), QJsonDocument(*state).toJson(QJsonDocument::Indented));
  const QJsonObject record{{QStringLiteral("source"), legacy}, {QStringLiteral("settings"), outcome.settings}, {QStringLiteral("state"), outcome.state}};
  writeAtomic(target, QStringLiteral("migration-tauri.json"), QJsonDocument(record).toJson(QJsonDocument::Compact));
  return outcome;
}

}  // namespace core::maintenance
