#include "thumb.h"
#include "file_access.h"

#include "album_tree.h"
#include "constants.h"
#include "metadata.h"
#include "native_image.h"
#include "util.h"
#include "vault.h"

#include <QCryptographicHash>
#include <QFile>
#include <QSet>
#include <algorithm>
#include <condition_variable>
#include <webp/decode.h>

namespace core::thumb {

namespace {
QString hashedThumbName(const QString &name) { return QStringLiteral("room237-preview-v1-%1.webp").arg(sha256Hex(name.toUtf8())); }

// Previews this process is generating. A worker and a foreground request for the same preview wait for each other
// instead of decoding twice.
std::mutex generatingMutex;
std::condition_variable &generatingReleased = *new std::condition_variable;  // Never destroyed; workers may wait.
QSet<QString> generating;

class GenerationGuard {
public:
  GenerationGuard(const QString &thumb, std::chrono::milliseconds timeout) : thumb_(thumb) {
    std::unique_lock lock(generatingMutex);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (generating.contains(thumb)) {
      if (generatingReleased.wait_until(lock, deadline) == std::cv_status::timeout && generating.contains(thumb)) fail(QStringLiteral("Thumbnail is still being generated: %1").arg(thumb));
    }
    generating.insert(thumb);
  }
  ~GenerationGuard() {
    {
      std::lock_guard lock(generatingMutex);
      generating.remove(thumb_);
    }
    generatingReleased.notify_all();
  }
private:
  QString thumb_;
};

QStringList scaleRgbaFilter(quint32 maxDim) {
  return {QStringLiteral("-vf"), QStringLiteral("scale=min(iw\\,%1):min(ih\\,%1):force_original_aspect_ratio=decrease,format=rgba").arg(maxDim)};
}

struct PamImage {
  int width = 0;
  int height = 0;
  QByteArray rgba;
};

std::optional<PamImage> parsePamRgba(const QByteArray &bytes) {
  if (!bytes.startsWith("P7\n")) return std::nullopt;
  int pos = 3;
  int width = 0, height = 0, depth = 0, maxval = 0;
  bool ended = false;
  while (pos < bytes.size()) {
    const int nl = bytes.indexOf('\n', pos);
    if (nl < 0) return std::nullopt;
    const QByteArray line = bytes.mid(pos, nl - pos).trimmed();
    pos = nl + 1;
    if (line == "ENDHDR") {
      ended = true;
      break;
    }
    if (line.isEmpty() || line.startsWith('#')) continue;
    const int sp = line.indexOf(' ');
    if (sp <= 0) continue;
    const QByteArray key = line.left(sp);
    const QByteArray val = line.mid(sp + 1).trimmed();
    if (key == "WIDTH") width = val.toInt();
    else if (key == "HEIGHT") height = val.toInt();
    else if (key == "DEPTH") depth = val.toInt();
    else if (key == "MAXVAL") maxval = val.toInt();
  }
  if (!ended || width <= 0 || height <= 0 || depth != 4 || maxval != 255) return std::nullopt;
  const qsizetype need = qsizetype(width) * qsizetype(height) * 4;
  if (need <= 0 || bytes.size() - pos < need) return std::nullopt;
  return PamImage{width, height, bytes.mid(pos, need)};
}

// Fast area-averaged 16x16 RGB downsample for the blur placeholder (no external subprocess or Qt GUI dependency).
QByteArray downsampleRgb16(const uint8_t *rgba, int width, int height) {
  QByteArray out(16 * 16 * 3, Qt::Uninitialized);
  auto *dst = reinterpret_cast<uint8_t *>(out.data());
  for (int dy = 0; dy < 16; ++dy) {
    const int y0 = (dy * height) / 16;
    const int y1 = std::max(y0 + 1, ((dy + 1) * height) / 16);
    for (int dx = 0; dx < 16; ++dx) {
      const int x0 = (dx * width) / 16;
      const int x1 = std::max(x0 + 1, ((dx + 1) * width) / 16);
      quint64 r = 0, g = 0, b = 0, count = 0;
      for (int y = y0; y < y1; ++y) {
        const uint8_t *row = rgba + (qsizetype(y) * width + x0) * 4;
        for (int x = x0; x < x1; ++x, row += 4) {
          r += row[0];
          g += row[1];
          b += row[2];
          ++count;
        }
      }
      const int idx = (dy * 16 + dx) * 3;
      dst[idx] = uint8_t(r / count);
      dst[idx + 1] = uint8_t(g / count);
      dst[idx + 2] = uint8_t(b / count);
    }
  }
  return out;
}

std::optional<native_image::Thumbnail> encodeThumbFromRgba(const QByteArray &rgba, int width, int height, const AdvancedSettings &settings) {
  const auto *src = reinterpret_cast<const uint8_t *>(rgba.constData());
  const qsizetype pixels = qsizetype(width) * qsizetype(height);
  bool hasAlpha = false;
  for (qsizetype i = 0; i < pixels; ++i) {
    if (src[i * 4 + 3] < 255) {
      hasAlpha = true;
      break;
    }
  }
  std::optional<QByteArray> main;
  if (hasAlpha) {
    main = native_image::encodeWebp(rgba, width, height, true, float(settings.thumbnails.imageWebpQuality), int(settings.thumbnails.imageWebpCompressionLevel));
  } else {
    QByteArray rgb(pixels * 3, Qt::Uninitialized);
    auto *dst = reinterpret_cast<uint8_t *>(rgb.data());
    for (qsizetype i = 0; i < pixels; ++i) {
      dst[i * 3] = src[i * 4];
      dst[i * 3 + 1] = src[i * 4 + 1];
      dst[i * 3 + 2] = src[i * 4 + 2];
    }
    main = native_image::encodeWebp(rgb, width, height, false, float(settings.thumbnails.imageWebpQuality), int(settings.thumbnails.imageWebpCompressionLevel));
  }
  auto blur = native_image::encodeWebp(downsampleRgb16(src, width, height), 16, 16, false, 20.0f, 0);
  if (!main || !blur) return std::nullopt;
  return native_image::Thumbnail{*main, *blur};
}

QStringList tuning(bool isVideo, const AdvancedSettings &settings) {
  QStringList args = ffmpegCommandPrefix();
  args << ffmpegTuning(isVideo, settings.ffmpeg);
  return args;
}

std::optional<native_image::Thumbnail> generateImageThumbnail(const QString &input, const AdvancedSettings &settings) {
  DecodePermit permit;
  QStringList args = tuning(false, settings);
  args << QStringLiteral("-i") << decoderPath(input) << QStringLiteral("-frames:v") << QStringLiteral("1") << scaleRgbaFilter(settings.thumbnails.maxDim)
       << QStringLiteral("-an") << QStringLiteral("-c:v") << QStringLiteral("pam") << QStringLiteral("-f") << QStringLiteral("image2pipe") << QStringLiteral("pipe:1");
  ProcessResult result;
  try {
    result = runProcess(ffmpegPath(), args, int(settings.ffmpeg.timeoutSecs * 1000));
  } catch (const Error &error) {
    qWarning("thumb image timeout %s: %s", qUtf8Printable(input), qUtf8Printable(error.message()));
    throw;
  }
  if (!result.success) {
    qWarning("thumb image failed %s", qUtf8Printable(input));
    return std::nullopt;
  }
  const auto pam = parsePamRgba(result.stdoutBytes);
  if (!pam) return std::nullopt;
  return encodeThumbFromRgba(pam->rgba, pam->width, pam->height, settings);
}

std::optional<native_image::Thumbnail> generateVideoThumbnailAt(const QString &input, const AdvancedSettings &settings, float seek) {
  DecodePermit permit;
  QStringList args = tuning(true, settings);
  args << QStringLiteral("-ss") << QString::asprintf("%.3f", double(seek)) << QStringLiteral("-i") << decoderPath(input) << QStringLiteral("-frames:v") << QStringLiteral("1")
       << scaleRgbaFilter(settings.thumbnails.maxDim) << QStringLiteral("-an") << QStringLiteral("-c:v") << QStringLiteral("pam") << QStringLiteral("-f") << QStringLiteral("image2pipe") << QStringLiteral("pipe:1");
  ProcessResult result;
  try {
    result = runProcess(ffmpegPath(), args, int(settings.ffmpeg.timeoutSecs * 1000));
  } catch (const Error &error) {
    qWarning("thumb video timeout %s: %s", qUtf8Printable(input), qUtf8Printable(error.message()));
    throw;
  }
  if (!result.success) {
    qWarning("thumb video failed %s", qUtf8Printable(input));
    return std::nullopt;
  }
  const auto pam = parsePamRgba(result.stdoutBytes);
  if (!pam) return std::nullopt;
  return encodeThumbFromRgba(pam->rgba, pam->width, pam->height, settings);
}

std::optional<native_image::Thumbnail> generateVideoThumbnail(const QString &input, const AdvancedSettings &settings) {
  const float seek = std::max(settings.thumbnails.videoSeekSeconds, 0.0f);
  if (auto preview = generateVideoThumbnailAt(input, settings, seek)) return preview;
  // A valid clip can end before the configured seek position. Retry only once, and never restart a timed-out
  // process (a timeout throws).
  if (seek > 0.0f) return generateVideoThumbnailAt(input, settings, 0.0f);
  return std::nullopt;
}

QString blurFromBytes(const QByteArray &bytes) {
  if (bytes.size() > 4096) fail(QStringLiteral("Blur preview exceeds 4 KiB"));
  int width = 0, height = 0;
  if (!WebPGetInfo(reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size()), &width, &height) || width != 16 || height != 16)
    fail(QStringLiteral("Blur preview must be 16 by 16 pixels"));
  return QString::fromLatin1(bytes.toBase64());
}

// Upgrade existing libraries from their small cached preview, without reading or decoding the original again.
QString backfillBlurPreview(const QString &thumb, const AdvancedSettings &settings) {
  const QByteArray raw = readAll(thumb, 64 << 20);
  if (const auto bytes = native_image::blurFromImage(raw)) {
    int width = 0, height = 0;
    if (bytes->size() <= 4096 && WebPGetInfo(reinterpret_cast<const uint8_t *>(bytes->constData()), size_t(bytes->size()), &width, &height) && width == 16 && height == 16)
      return QString::fromLatin1(bytes->toBase64());
  }
  QByteArray rgba;
  int w = 0, h = 0;
  if (native_image::decodeWebp(raw, rgba, w, h) && w > 0 && h > 0) {
    if (const auto bytes = native_image::encodeWebp(downsampleRgb16(reinterpret_cast<const uint8_t *>(rgba.constData()), w, h), 16, 16, false, 20.0f, 0))
      return blurFromBytes(*bytes);
  }
  DecodePermit permit;
  QStringList args = tuning(false, settings);
  args << QStringLiteral("-i") << decoderPath(thumb) << QStringLiteral("-frames:v") << QStringLiteral("1") << QStringLiteral("-vf") << QStringLiteral("scale=16:16,format=rgba")
       << QStringLiteral("-an") << QStringLiteral("-c:v") << QStringLiteral("pam") << QStringLiteral("-f") << QStringLiteral("image2pipe") << QStringLiteral("pipe:1");
  const ProcessResult result = runProcess(ffmpegPath(), args, int(settings.ffmpeg.timeoutSecs * 1000));
  const auto pam = result.success ? parsePamRgba(result.stdoutBytes) : std::nullopt;
  if (!pam) fail(QStringLiteral("Blur preview generation failed"));
  const auto bytes = native_image::encodeWebp(downsampleRgb16(reinterpret_cast<const uint8_t *>(pam->rgba.constData()), pam->width, pam->height), 16, 16, false, 20.0f, 0);
  if (!bytes) fail(QStringLiteral("Blur preview generation failed"));
  return blurFromBytes(*bytes);
}

}  // namespace

// ctime detects same-size edits with a restored mtime on Unix. The hash is streamed only after this identity
// changes, never because time has elapsed.
std::optional<QString> contentRevision(const QString &path) {
  const FileInfo info = stat(path);
  auto revision = metadata::sourceRevisionFromInfo(info);
  if (!revision) return std::nullopt;
#ifndef Q_OS_WIN
  return *revision + QStringLiteral("-%1-%2").arg(info.ctimeSec).arg(info.ctimeNsec);
#else
  return revision;
#endif
}

namespace {
// Keep sequential source reads bounded even when many workers are configured.
Budget &sourceReaders = *new Budget(int(defaultParallelism(4, 16)));  // Never destroyed; workers may wait.
}  // namespace
QString sourceHash(const QString &path) {
  // An encrypted file names its plaintext digest; reading the ciphertext again would only repeat that work.
  if (const auto keys = vault::keysFor(path); keys && vault::isEncryptedFile(path)) return QStringLiteral("vault:") + toHex(vault::readMeta(*keys, path).sha256);
  Budget::Permit permit(sourceReaders);
  QFile file(path);
  if (!openFile(file, path, QIODevice::ReadOnly)) fail(file.errorString());
  QCryptographicHash hasher(QCryptographicHash::Sha256);
  QByteArray buffer(256 * 1024, Qt::Uninitialized);
  for (;;) {
    const qint64 n = file.read(buffer.data(), buffer.size());
    if (n < 0) fail(file.errorString());
    if (n == 0) break;
    hasher.addData(QByteArrayView(buffer.constData(), n));
  }
  if (file.error() != QFileDevice::NoError) fail(file.errorString());
  return toHex(hasher.result());
}

QString maintenanceLockPath(const QString &thumbDir) { return path::join(thumbDir, QStringLiteral(".room237-maintenance.lock")); }

QString thumbPath(const QString &original, const QString &thumbDir) {
  const QString name = path::fileName(original);
  if (name.isEmpty()) fail(QStringLiteral("missing filename"));
  const QString legacy = path::join(thumbDir, name + QStringLiteral(".webp"));
  // Leave existing previews usable on filesystems with a larger name limit. The name must also fit a 255-byte
  // component on other filesystems.
  if (name.toUtf8().size() <= 250 || isFile(legacy)) return legacy;
  return path::join(thumbDir, hashedThumbName(name));
}

QStringList deletedThumbnailPaths(const QString &name, const QString &thumbDir) {
  QStringList paths{path::join(thumbDir, name + QStringLiteral(".webp"))};
  if (name.toUtf8().size() > 250) paths << path::join(thumbDir, hashedThumbName(name));
  return paths;
}

std::optional<QString> detachedThumbnailName(const QString &original) {
  const QString originalName = path::fileName(original);
  if (originalName.isEmpty() || originalName.toUtf8().size() <= 250) return std::nullopt;
  const QString parent = path::parent(original);
  if (parent.isEmpty()) return std::nullopt;
  QString preview;
  try {
    preview = thumbPath(original, path::join(parent, kThumbDir));
  } catch (const Error &) {
    return std::nullopt;
  }
  const QString name = path::fileName(preview);
  if (name == originalName + QStringLiteral(".webp")) return std::nullopt;
  return name;
}

bool isLegacyPreviewLock(const QString &name) { return name.endsWith(QLatin1String(".lock")) && !name.startsWith(QLatin1String(".room237-")); }

// Versions up to 7.0 left an empty "<preview>.lock" beside every preview. They are removed once per album and run,
// under the exclusive directory lease so that no generator of an older version is still using one.
void removeLegacyPreviewLocks(const QString &thumbDir) {
  static std::mutex mutex;
  static QSet<QString> cleaned;
  {
    std::lock_guard lock(mutex);
    if (cleaned.contains(thumbDir)) return;
  }
  std::unique_ptr<FileLock> lease;
  try {
    lease = FileLock::tryAcquire(maintenanceLockPath(thumbDir));
  } catch (const Error &) {
    return;
  }
  if (!lease) return;
  std::vector<DirEntry> entries;
  try {
    entries = readDir(thumbDir);
  } catch (const Error &) {
    return;
  }
  for (const DirEntry &entry : entries)
    if (isLegacyPreviewLock(entry.name)) {
      try {
        removeFile(path::join(thumbDir, entry.name));
      } catch (const Error &) {
      }
    }
  std::lock_guard lock(mutex);
  cleaned.insert(thumbDir);
}

void removeAbandonedTemporaries(const Directory &album) {
  const auto directory = album.optionalChild(kThumbDir);
  if (!directory) return;
  // Every generator holds the lease shared while its temporary exists, so with it held exclusively none is alive.
  const auto lease = FileLock::tryAcquireIn(*directory, path::fileName(maintenanceLockPath(kThumbDir)));
  if (!lease) return;
  for (const DirEntry &entry : directory->entries()) {
    if (!entry.isDir || (!entry.name.startsWith(kTempPrefix) && !entry.name.startsWith(QLatin1String(".room237-vault-tmp-encrypt-")))) continue;
    try {
      directory->removeEntry(entry.name);
    } catch (const Error &error) {
      qWarning("Cannot remove abandoned preview staging %s: %s", qUtf8Printable(entry.name), error.what());
    }
  }
}

bool cachedPreviewsCurrent(const QString &path, const QString &thumbDir, const FileMetaEntry &entry, const QString &version) { return entry.blurPreview && cachedThumbCurrent(path, thumbDir, entry, version); }

bool cachedThumbCurrent(const QString &path, const QString &thumbDir, const FileMetaEntry &entry, const QString &version) {
  if (entry.thumbVersion != version || !entry.thumbSourceHash || !entry.thumbHashRevision || entry.thumbHashRevision != contentRevision(path)) return false;
  try {
    return isFile(thumbPath(path, thumbDir));
  } catch (const Error &) {
    return false;
  }
}

QString ensureThumb(const QString &path, const QString &thumbDir) { return ensureThumbWithSettings(path, thumbDir, readSettings()); }

namespace {
// An encrypted original is decoded from memory and its preview is sealed before it reaches the disk.
std::pair<QByteArray, QByteArray> generateSealedSources(const vault::Keys &keys, const QString &path, const AdvancedSettings &settings) {
  const vault::FileMeta meta = vault::readMeta(keys, path);
  const QString ext = constants::lowerExtension(meta.name);
  DecodePermit permit;
  if (constants::isImageExtension(ext)) {
    const QByteArray plain = vault::decryptAll(keys, path, qint64(1) << 30);
    if (auto preview = native_image::thumbnailFromData(plain, settings.thumbnails.maxDim, float(settings.thumbnails.imageWebpQuality), int(settings.thumbnails.imageWebpCompressionLevel))) return {preview->main, preview->blur};
  }
  // Video, or an image format ImageIO and Qt cannot decode: FFmpeg reads the plaintext from a pipe and outputs raw PAM.
  const bool isVideo = constants::isVideoExtension(ext);
  auto runPipe = [&](float seek) -> ProcessResult {
    vault::DecryptingDevice input(std::make_shared<vault::Keys>(keys), path);
    if (!input.open(QIODevice::ReadOnly)) fail(input.errorString());
    QStringList args = tuning(isVideo, settings);
    if (isVideo && seek > 0.0f) args << QStringLiteral("-ss") << QString::asprintf("%.3f", double(seek));
    args << QStringLiteral("-i") << QStringLiteral("pipe:0") << QStringLiteral("-frames:v") << QStringLiteral("1") << scaleRgbaFilter(settings.thumbnails.maxDim)
         << QStringLiteral("-an") << QStringLiteral("-c:v") << QStringLiteral("pam") << QStringLiteral("-f") << QStringLiteral("image2pipe") << QStringLiteral("pipe:1");
    return runWithInput(ffmpegPath(), args, input, int(settings.ffmpeg.timeoutSecs * 1000) * 4);
  };
  const float seek = isVideo ? std::max(settings.thumbnails.videoSeekSeconds, 0.0f) : 0.0f;
  ProcessResult result = runPipe(seek);
  auto pam = result.success ? parsePamRgba(result.stdoutBytes) : std::nullopt;
  if (!pam && isVideo && seek > 0.0f) {
    result = runPipe(0.0f);
    pam = result.success ? parsePamRgba(result.stdoutBytes) : std::nullopt;
  }
  if (!pam) fail(QStringLiteral("Thumbnail generation failed: %1").arg(path));
  const auto encoded = encodeThumbFromRgba(pam->rgba, pam->width, pam->height, settings);
  if (!encoded) fail(QStringLiteral("Thumbnail generation failed: %1").arg(path));
  return {encoded->main, encoded->blur};
}
}  // namespace

QString ensureThumbWithSettings(const QString &path, const QString &thumbDir, const AdvancedSettings &settings) {
  QString album = path::parent(path);
  if (album.isEmpty()) album = QStringLiteral(".");
  auto tree = album_tree::read({album});
  const QString thumb = thumbPath(path, thumbDir);
  const QString version = settings.thumbVersion();
  if (auto entry = metadata::readFileEntry(path); entry && cachedPreviewsCurrent(path, thumbDir, *entry, version)) return thumb;
  bool inVault = false;
  const auto keys = vault::keysFor(path, &inVault);
  if (inVault && !keys) fail(QStringLiteral("This library is locked"));

  createDerivedDir(thumbDir);
  const auto lockTimeout = std::chrono::milliseconds((settings.ffmpeg.timeoutSecs * 2 + 5) * 1000);
  // Generators can run concurrently; maintenance needs exclusive ownership before removing abandoned temporary files.
  // Take this before the generation guard.
  auto directoryLease = FileLock::acquireShared(maintenanceLockPath(thumbDir), lockTimeout, std::chrono::milliseconds(settings.thumbnails.lockPollMs));
  tree->ensureCurrent({album});
  GenerationGuard generation(thumb, lockTimeout);
  const std::optional<FileMetaEntry> cached = metadata::readFileEntry(path);
  if (cached && cachedThumbCurrent(path, thumbDir, *cached, version)) {
    if (cached->blurPreview) return thumb;
    const auto source = metadata::sourceRevision(path);
    if (!source) fail(QStringLiteral("Source media is unavailable"));
    QString blur;
    if (keys && vault::isEncryptedFile(thumb)) {
      const auto small = native_image::blurFromImage(vault::decryptAll(*keys, thumb, 64 << 20));
      if (!small) fail(QStringLiteral("Blur preview generation failed"));
      blur = blurFromBytes(*small);
    } else {
      blur = backfillBlurPreview(thumb, settings);
    }
    metadata::writeThumbState(path, version, *source, cached->thumbSourceHash, cached->thumbHashRevision, blur);
    return thumb;
  }
  const auto source = metadata::sourceRevision(path);
  if (!source) fail(QStringLiteral("Source media is unavailable"));
  const auto hashRevision = contentRevision(path);
  if (!hashRevision) fail(QStringLiteral("Source media is unavailable"));
  const QString hash = sourceHash(path);
  if (contentRevision(path) != hashRevision) fail(QStringLiteral("Media changed while hashing thumbnail source"));
  // A timestamp, inode or external attribute change alone needs no decoding.
  if (isFile(thumb) && cached && cached->thumbVersion == version && cached->thumbSourceHash == hash && (cached->blurPreview || !keys)) {
    const QString blur = cached->blurPreview ? *cached->blurPreview : backfillBlurPreview(thumb, settings);
    metadata::writeThumbStateForSameContent(path, version, *source, hash, *hashRevision, blur, settings.metadataVersion());
    return thumb;
  }
  if (keys && vault::isEncryptedFile(path)) {
    const auto [main, small] = generateSealedSources(*keys, path, settings);
    if (contentRevision(path) != hashRevision) fail(QStringLiteral("Media changed during thumbnail generation"));
    const QString blur = blurFromBytes(small);
    vault::encryptBytes(*keys, main, thumb, vault::FileMeta{path::fileName(thumb)}, true, false);
    metadata::writeThumbState(path, version, *source, hash, hashRevision, blur);
    return thumb;
  }
  const QString ext = constants::lowerExtension(path);
  if (constants::isImageExtension(ext) && native_image::thumbnailsEnabled()) {
    std::optional<native_image::Thumbnail> preview;
    {
      DecodePermit permit;
      preview = native_image::thumbnail(path, settings.thumbnails.maxDim, float(settings.thumbnails.imageWebpQuality), int(settings.thumbnails.imageWebpCompressionLevel));
    }
    if (preview) {
      if (contentRevision(path) != hashRevision) fail(QStringLiteral("Media changed during thumbnail generation"));
      const QString blur = blurFromBytes(preview->blur);
      TempFile temporary(thumbDir, kTempPrefix, QStringLiteral(".webp"));
      temporary.write(preview->main);
      temporary.persist(thumb);
      metadata::writeThumbState(path, version, *source, hash, hashRevision, blur);
      return thumb;
    }
  }
  std::optional<native_image::Thumbnail> preview;
  if (constants::isImageExtension(ext)) preview = generateImageThumbnail(path, settings);
  else if (constants::isVideoExtension(ext)) preview = generateVideoThumbnail(path, settings);
  if (!preview || preview->main.isEmpty()) fail(QStringLiteral("Thumbnail generation failed: %1").arg(path));
  if (contentRevision(path) != hashRevision) fail(QStringLiteral("Media changed during thumbnail generation"));
  const QString blur = blurFromBytes(preview->blur);
  TempFile temporary(thumbDir, kTempPrefix, QStringLiteral(".webp"));
  temporary.write(preview->main);
  temporary.persist(thumb);
  metadata::writeThumbState(path, version, *source, hash, hashRevision, blur);
  return thumb;
}

}  // namespace core::thumb
