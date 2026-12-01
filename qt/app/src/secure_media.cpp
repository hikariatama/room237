#include "secure_media.h"

#include "vault.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <stdexcept>
#include <QStandardPaths>
#include <QUuid>
#include <mutex>
#ifndef Q_OS_WIN
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace SecureMedia {

namespace {
std::mutex exportMutex;
QString exportDir;

bool createPrivateDir(const QString &dir) {
#ifndef Q_OS_WIN
  if (::mkdir(QFile::encodeName(dir).constData(), 0700) == 0) return true;
#endif
  if (!QDir().mkpath(dir)) return false;
  QFile::setPermissions(dir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
  return true;
}
}  // namespace

bool isSealed(const QString &path) { return core::vault::isEncryptedFile(path); }

QByteArray read(const QString &path, qint64 limit) {
  try {
    return core::vault::readPlain(path, limit);
  } catch (const std::exception &) {
    return {};
  }
}

std::unique_ptr<QIODevice> open(const QString &path) {
  try {
    return core::vault::openPlain(path);
  } catch (const std::exception &) {
    return nullptr;
  }
}

QString exportCopy(const QString &path, const QString &originalName, QString *error) {
  const auto keys = core::vault::keysFor(path);
  if (!keys) {
    if (error) *error = QStringLiteral("locked");
    return {};
  }
  QString dir;
  {
    std::lock_guard lock(exportMutex);
    if (exportDir.isEmpty()) {
      const QString candidate = QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation)).filePath(QStringLiteral("room237-export-") + QUuid::createUuid().toString(QUuid::Id128));
      if (!createPrivateDir(candidate)) {
        if (error) *error = QStringLiteral("Cannot create private export directory");
        return {};
      }
      exportDir = candidate;
    }
    dir = exportDir;
  }
  // One private folder per copy keeps the original name even when two files share it.
  const QString folder = QDir(dir).filePath(QUuid::createUuid().toString(QUuid::Id128).left(12));
  if (!createPrivateDir(folder)) {
    if (error) *error = QStringLiteral("Cannot create private export folder");
    return {};
  }
  QString safeName = QFileInfo(originalName).fileName();
  if (!core::validFileName(safeName)) safeName = QStringLiteral("file");
  const QString target = QDir(folder).filePath(safeName);
  try {
    // A file the pass has not sealed yet is copied as it is: handing out its own path would let a drag move it out
    // of the room, and the path dies once the pass renames the file.
    if (isSealed(path)) core::vault::decryptToFile(*keys, path, target);
    else if (!QFile::copy(path, target) || !QFile::setPermissions(target, QFile::ReadOwner | QFile::WriteOwner)) throw std::runtime_error("Cannot copy " + QFileInfo(path).fileName().toStdString());
  } catch (const std::exception &failure) {
    QDir(folder).removeRecursively();
    if (error) *error = QString::fromUtf8(failure.what());
    return {};
  }
  return target;
}

void clearExports() {
  std::lock_guard lock(exportMutex);
  if (exportDir.isEmpty()) return;
  QDir(exportDir).removeRecursively();
  exportDir.clear();
}

void removeStaleExports() {
  // A copy is handed to another app for a drag or a paste; none is still in use half a day later, even if another
  // instance of the app made it.
  const QDir temp(QStandardPaths::writableLocation(QStandardPaths::TempLocation));
  const QDateTime cutoff = QDateTime::currentDateTimeUtc().addSecs(-12 * 3600);
  for (const QFileInfo &entry : temp.entryInfoList({QStringLiteral("room237-export-*"), QStringLiteral("room237-paste-*")}, QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::NoSymLinks)) {
    if (entry.isSymLink() || entry.lastModified().toUTC() > cutoff) continue;
#ifndef Q_OS_WIN
    if (entry.ownerId() != uint(::getuid())) continue;
#endif
    QDir(entry.absoluteFilePath()).removeRecursively();
  }
}

}  // namespace SecureMedia
