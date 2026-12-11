#include "vault_ops.h"
#include "file_access.h"
#include "directory_move.h"

#include "album.h"
#include "album_db.h"
#include "album_tree.h"
#include "catalog.h"
#include "constants.h"
#include "duplicates.h"
#include "factors.h"
#include "host.h"
#include "media_delete.h"
#include "media_move.h"
#include "metadata.h"
#include "preload.h"
#include "thumb.h"
#include "util.h"
#include "vault.h"
#include "xattr.h"

#include <QDateTime>
#include <QDirIterator>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QSysInfo>
#include <QCryptographicHash>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#ifndef Q_OS_WIN
#include <sys/resource.h>
#endif

namespace core::vault_ops {

namespace {
constexpr quint32 kMemoryKiB = 262144, kPasses = 3;
constexpr const char *kTimestampAttribute = "user.room237.shoot_ts";

// Canonical key for per-root maps so symlink aliases and trailing slashes map to the same vault entry.
QString rootKey(const QString &root) {
  const QString trimmed = path::trimmed(root);
  return path::trimmed(tryCanonical(trimmed).value_or(trimmed));
}

// The password-derived key stays in memory until the app quits, so unlocking after a lock needs only the factor.
std::mutex passwordsMutex;
std::map<QString, vault::Secret> passwords;
enum class PassKind { Encrypt, Decrypt };
std::mutex passMutex;
std::condition_variable passDoneCv;
std::map<QString, PassKind> running;
std::map<QString, PassKind> again;
// Per root, the number of passes that have reported their end. A report gets its number under passMutex when the pass
// decides to report; an arrival reads the number under the same mutex, so any later number covers its files.
std::map<QString, int> reports;
QSet<QString> lockAfterPass;
// Roots whose pass ended with a deferred lock and whose keys are being dropped outside passMutex. An unlock waits for
// the drop, or it would install keys the drop then removes.
QSet<QString> dropping;
// Per root, imports copying files in right now: a lock waits for them as it waits for a pass, so their files are sealed
// before the keys go.
std::map<QString, int> arriving;
std::atomic<bool> shuttingDown{false};
// Files an import of this app published whole (they are renamed into place): they need no settling time.
std::mutex publishedMutex;
QSet<QString> published;
bool takePublished(const QString &path) {
  std::lock_guard lock(publishedMutex);
  return published.remove(path);
}
bool lockPending(const QString &root) {
  std::lock_guard lock(passMutex);
  return lockAfterPass.contains(rootKey(root));
}

vault::VaultFile loadVault(const QString &root) {
  auto file = vault::VaultFile::load(root);
  if (!file) fail(QStringLiteral("This root is not encrypted"));
  return *file;
}

// Every change of the vault file reads it again under this lock: a pass saving its copy from minutes ago would drop a
// key slot added meanwhile.
std::mutex vaultFileMutex;
void updateVault(const QString &root, const QString &id, const std::function<void(vault::VaultFile &)> &change) {
  std::lock_guard lock(vaultFileMutex);
  vault::VaultFile file = loadVault(root);
  if (file.id != id) fail(QStringLiteral("Vault identity changed; preserving files"));
  change(file);
  file.save(root);
}

// Sealed files anywhere under the root, the key must outlive all of them: besides the albums' own, those in hidden
// staging and quarantine, claims, which hold their ciphertext under a fixed name, and any file a failed step left
// under another one. Previews, metadata and the catalog are rebuilt from the media and not counted.
QStringList sealedFilesUnder(const QString &root) {
  constexpr qint64 kMinSealedSize = 48 + 2 * 4096;  // Header + two metadata slots.
  QStringList out;
  const QDir base(root);
  QDirIterator files(root, QDir::Files | QDir::Hidden | QDir::System | QDir::NoSymLinks, QDirIterator::Subdirectories);
  while (files.hasNext()) {
    const QString file = files.next();
    QStringList parts = base.relativeFilePath(file).split(QLatin1Char('/'));
    parts.removeLast();
    bool derived = false;
    for (const QString &part : parts) derived |= part == thumb::kThumbDir || part == metadata::kMetaDir || part == catalog::kDirectory;
    if (derived) continue;
    // By content too: a failed step may leave ciphertext under another name. Files smaller than the header cannot be sealed.
    if (constants::isEncryptedName(file)) {
      out << file;
    } else {
      const QFileInfo fi = files.fileInfo();
      if (fi.isFile() && !fi.isSymLink() && fi.size() >= kMinSealedSize && vault::isEncryptedFile(file)) out << file;
    }
  }
  return out;
}

vault::Keys keysFrom(const vault::Secret &master, const QString &id) {
  vault::Keys keys;
  keys.master = master;
  keys.rows = vault::derive(master, QByteArrayLiteral("room237 rows v1"));
  keys.names = vault::derive(master, QByteArrayLiteral("room237 names v1"));
  keys.id = id;
  return keys;
}

void emitProgress(const QString &root, const QString &phase, int done, int total, const QString &error = {}, int report = 0) {
  QJsonObject payload{{QStringLiteral("root"), root}, {QStringLiteral("phase"), phase}, {QStringLiteral("done"), done}, {QStringLiteral("total"), total}};
  if (!error.isEmpty()) payload.insert(QStringLiteral("error"), error);
  if (report > 0) payload.insert(QStringLiteral("report"), report);
  host::emitEvent(QStringLiteral("vault-progress"), payload);
}

// How a pass ended: "encrypted", "decrypted" or "incomplete". inBackground reports it only when no other pass follows,
// so a client never sees the root settled while files added meanwhile still wait for their pass.
struct PassEnd {
  QString phase;
  int done = 0, total = 0;
  QString error;
};

std::optional<vault::Secret> tryOpen(const vault::VaultFile &file, const vault::Secret &p, const QString &kind, const vault::Secret &s) {
  for (const vault::Slot &slot : file.keySlots) {
    if (slot.kind != kind) continue;
    if (auto master = vault::open(vault::slotKey(p, kind, s), slot.wrap, file.id.toUtf8())) return vault::Secret(std::move(*master));
  }
  return std::nullopt;
}

// --- Slots per computer ----------------------------------------------------------------------------------------------
// A Secure Enclave, Windows Hello or TPM key exists in one computer, and a root on a shared drive keeps a slot for each
// computer it is opened on. Such a slot carries a tag of its computer, derived with the vault id so that two roots do
// not share it: an unlock asks this computer's key, and enrolling again replaces only this computer's slot.
const QString kDeviceParam = QStringLiteral("device");
bool deviceBound(const QString &kind) {
  return kind == QLatin1String("macos-se") || kind == QLatin1String("windows-hello") || kind == QLatin1String("tpm2") || kind == QLatin1String("test");
}
QString deviceTag(const QString &vaultId) {
  QByteArray machine = QSysInfo::machineUniqueId();
#if defined(ROOM237_QA) || defined(ROOM237_TEST_FACTOR)
  if (qEnvironmentVariableIsSet("ROOM237_TEST_DEVICE")) machine = qgetenv("ROOM237_TEST_DEVICE");
#endif
  if (machine.isEmpty()) return {};
  return sha256Hex(QByteArrayLiteral("room237 device v1|") + machine + '|' + vaultId.toUtf8()).left(32);
}
QString tagOf(const vault::Slot &slot) { return slot.params.value(kDeviceParam).toString(); }
// The slots of `kind` an unlock tries, in order: this computer's, then untagged ones of earlier releases. Other
// computers' slots only when neither exists: this computer's tag changes when its system is reinstalled.
std::vector<const vault::Slot *> slotsFor(const vault::VaultFile &file, const QString &kind) {
  const QString mine = deviceBound(kind) ? deviceTag(file.id) : QString();
  std::vector<const vault::Slot *> own, untagged, other;
  for (const vault::Slot &slot : file.keySlots) {
    if (slot.kind != kind) continue;
    if (tagOf(slot).isEmpty()) untagged.push_back(&slot);
    else if (!mine.isEmpty() && tagOf(slot) == mine) own.push_back(&slot);
    else other.push_back(&slot);
  }
  own.insert(own.end(), untagged.begin(), untagged.end());
  return own.empty() ? other : own;
}
// The person answered the prompt, or it refused them: asking the next slot would prompt again for nothing.
bool promptAnswered(const QString &message) {
  for (const char *answer : {"cancelled", "Wrong PIN", "locked", "needs its PIN", "Enter the TPM PIN", "refused the operation"})
    if (message.contains(QLatin1String(answer))) return true;
  return false;
}

// Media of one album that still need encrypting or decrypting.
QStringList albumsOf(const QString &root) {
  QStringList albums = album::walkAlbumPaths(root);
  albums.prepend(root);
  if (auto *view = FileAccess::current(root)) for (const QString &album : albums) view->observeDirectory(album);
  return albums;
}

QJsonObject attributesOf(const QString &file) {
  QJsonObject out;
  for (const QString &name : xattr::list(file)) {
    if (name == QLatin1String(kTimestampAttribute)) continue;
#ifdef Q_OS_LINUX
    // Non-user namespaces (security.selinux, system.posix_acl_*, etc.) cannot be restored by an unprivileged user.
    if (!name.startsWith(QLatin1String("user."))) continue;
#elif defined(Q_OS_MACOS)
    // Kernel/SIP-managed macOS attributes cannot be written back verbatim on restore.
    if (name == QLatin1String("com.apple.provenance") || name == QLatin1String("com.apple.macl") ||
        name == QLatin1String("com.apple.decmpfs") || name == QLatin1String("com.apple.rootless") ||
        name == QLatin1String("com.apple.system.Security"))
      continue;
#endif
    const xattr::Result value = xattr::get(file, name.toUtf8().constData());
    if (!value.value) fail(QStringLiteral("Cannot read file attribute; original retained"));
    if (value.value) out.insert(name, QString::fromLatin1(value.value->toBase64()));
  }
  return out;
}

// --- Conversion state on disk -------------------------------------------------------------------------------------
// A conversion leaves only self-describing entries: a sealed file's header holds the original name, size, digest,
// mtime and attributes; a claim is named after the public ciphertext id; a decryption's staging name derives from it.
// Recovery reads these and nothing else. Earlier releases also kept a sealed per-album journal that duplicated them;
// it is removed unread.
const QString kLegacyJournal = QStringLiteral(".room237-vault-journal");
const QString kClaimPrefix = QStringLiteral(".room237-vault-claim-");
const QString kEncryptStaging = QStringLiteral(".room237-vault-tmp-encrypt-");
const QString kDecryptStaging = QStringLiteral(".room237-vault-tmp-decrypt-");

QString uniqueName(const QString &dir, const QString &name, const QSet<QString> &reserved) {
  if (!entryExists(path::join(dir, name)) && !reserved.contains(name)) return name;
  const int dot = name.lastIndexOf(QLatin1Char('.'));
  const QString stem = dot > 0 ? name.left(dot) : name, ext = dot > 0 ? name.mid(dot) : QString();
  for (int counter = 1;; ++counter) {
    const QString suffix = QStringLiteral("_%1%2").arg(counter).arg(ext);
    QString trimmedStem = stem;
    const qsizetype maxStemBytes = std::max<qsizetype>(1, 255 - suffix.toUtf8().size());
    while (trimmedStem.toUtf8().size() > maxStemBytes && !trimmedStem.isEmpty()) trimmedStem.chop(1);
    const QString candidate = trimmedStem + suffix;
    if (!entryExists(path::join(dir, candidate)) && !reserved.contains(candidate)) return candidate;
  }
}

QString databaseOf(const QString &album) { return metadata::albumMetaPath(album); }

// Brings a moved row's freshness markers to the file now at `file`, so its cached previews and metadata stay current.
void refreshRevisions(FileMetaEntry &entry, const QString &file, const QString &thumbDir, const QString &knownSourceHash = {}) {
  const auto source = metadata::sourceRevision(file);
  if (entry.metaSourceRevision) entry.metaSourceRevision = source;
  if (entry.metaFailedSourceRevision) entry.metaFailedSourceRevision = source;
  if (entry.thumbFailedSourceRevision) entry.thumbFailedSourceRevision = source;
  entry.metaEmbeddedRevision.reset();
  if (entry.thumbVersion) {
    entry.thumbSourceRevision = source;
    entry.thumbHashRevision = thumb::contentRevision(file);
    entry.thumbSourceHash = knownSourceHash.isEmpty() ? thumb::sourceHash(file) : knownSourceHash;
  }
  if (!isFile(thumb::thumbPath(file, thumbDir))) {
    entry.thumbVersion.reset();
    entry.blurPreview.reset();
  }
  if (entry.hash || entry.hashFailed) {
    entry.hashSourceRevision = metadata::mediaRevision(file);
    if (entry.hashFailedSourceRevision) entry.hashFailedSourceRevision = source;
  }
}

// --- Encryption ----------------------------------------------------------------------------------------------------

// Another program may still be writing a file that appeared in an album: a copy that pauses would be sealed half
// written and its original unlinked. A pass leaves files changed within kSettleTime for a sweep that waits up to
// kSettleWait for them. Imports publish whole files, so this only delays their sealing by about kSettleTime: the pass
// their import starts waits for them and seals them then. A copy paused for longer than kSettleTime is not detected.
constexpr auto kSettleTime = std::chrono::seconds(3), kSettleWait = std::chrono::seconds(30);
constexpr int kFollowUps = 3;
// ctime catches a copy that restores the original's mtime (Windows reports mtime there). A time further ahead than
// kSettleTime, such as a camera's wrong clock kept by the copy, does not hold the file back.
bool isSettling(const FileInfo &info, qint64 nowNs) {
  const qint64 window = std::chrono::nanoseconds(kSettleTime).count();
  const auto recent = [&](qint64 ns) { return ns > nowNs - window && ns < nowNs + window; };
  return recent(info.mtimeNs) || recent(info.ctimeSec * 1000000000 + info.ctimeNsec);
}

bool sameObject(const FileInfo &a, const FileInfo &b) {
  return a.exists && b.exists && a.dev == b.dev && a.ino == b.ino && a.isFile == b.isFile &&
      a.isSymlink == b.isSymlink && a.size == b.size && a.mtimeNs == b.mtimeNs;
}

// The sealed conversion record locates a retained original, verified against the complete ciphertext before deletion.
class ConversionSource {
public:
  ConversionSource(const vault::Keys &keys, const QString &album, const QString &plainName, const QString &id, bool encrypt)
      : view_(FileAccess::current(album)), album_(view_->directory(album)),
        original_(encrypt ? plainName : id), claimName_(QStringLiteral(".room237-vault-claim-") + id),
        entry_(encrypt ? QStringLiteral("plain") : QStringLiteral("sealed")), logical_(path::join(album, original_)) {
    const QString claimPath = path::join(album, claimName_);
    if (auto bound = view_->boundDirectory(claimPath)) staging_.emplace(bound->share());
    else staging_ = album_->optionalChild(claimName_, true);
    if (staging_) { staging_->requirePrivate(); view_->bindDirectory(claimPath, std::make_shared<Directory>(staging_->share())); }
    if (staging_ && staging_->info(entry_).exists) {
      if (album_->info(original_).exists) fail(QStringLiteral("Conversion original and retained claim both exist; preserving them"));
      file_ = view_->pinned(logical_);
      if (!file_ || !file_->isOpen()) file_ = staging_->openRegular(entry_, QIODevice::ReadOnly, true);
      claimed_ = true;
    } else if (album_->info(original_).exists) {
      file_ = view_->open(logical_, QIODevice::ReadOnly);
    }
    if (file_) view_->bind(logical_, file_);
  }
  bool exists() const { return bool(file_); }
  bool claimed() const { return claimed_; }
  void remove(const std::function<void()> &verifyDestination, bool syncDir = true) {
    if (!file_) {
      if (staging_) {
        if (!staging_->entries().empty()) fail(QStringLiteral("Unknown conversion claim entries; preserving them"));
        album_->removeEmpty(claimName_, &*staging_);
      }
      return;
    }
    const auto expected = openedFileInfo(*file_);
    if (!staging_) staging_.emplace(album_->privateChild(claimName_));
    if (!claimed_) {
      view_->checkpoint(QStringLiteral("before_source_claim"), logical_);
#ifdef Q_OS_WIN
      view_->releaseReaders(expected);
      // FFmpeg's pathname reader is protected by a no-delete-sharing READ handle. Once all decoders have returned,
      // claim with a fresh no-follow DELETE handle and verify the original id; never reopen for decoding afterward.
      album_->claim(original_, *staging_, entry_, expected);
      file_ = staging_->openRegular(entry_, QIODevice::ReadOnly, true);
      view_->bind(logical_, file_);
#else
      album_->claim(original_, *staging_, entry_, expected, file_.get());
#endif
      claimed_ = true;
    }
    view_->checkpoint(QStringLiteral("before_claimed_unlink"), logical_);
    verifyDestination();
    if (!sameObject(staging_->info(entry_), openedFileInfo(*file_))) fail(QStringLiteral("Conversion claim changed; preserving it"));
    staging_->removeFileIfPresent(entry_, &expected, file_.get());
    view_->unpin(logical_);
    // Unknown or exchanged entries stay in the claim.
    if (!staging_->entries().empty()) fail(QStringLiteral("Unknown entries in conversion claim; preserving them"));
    album_->removeEmpty(claimName_, &*staging_);
    if (syncDir) album_->sync();
  }
private:
  FileAccess *view_;
  std::shared_ptr<Directory> album_;
  std::optional<Directory> staging_;
  QString original_, claimName_, entry_, logical_;
  std::shared_ptr<QFile> file_;
  bool claimed_ = false;
};

void validateConversionContent(const vault::Keys &keys, const QString &plain, const QString &sealed) {
  QFile source;
  if (!openFile(source, plain, QIODevice::ReadOnly)) fail(source.errorString());
  vault::DecryptingDevice encrypted(std::make_shared<vault::Keys>(keys), sealed);
  if (!encrypted.open(QIODevice::ReadOnly)) fail(encrypted.errorString());
  if (source.size() != encrypted.size()) fail(QStringLiteral("Conversion original changed; preserving both copies"));
  while (!source.atEnd()) {
    QByteArray bytes = source.read(1 << 20), decoded = encrypted.read(bytes.size());
    const bool equal = !bytes.isEmpty() && decoded == bytes;
    bytes.fill('\0'); decoded.fill('\0');
    if (!equal) fail(QStringLiteral("Conversion content changed; preserving both copies"));
  }
  if (source.error() != QFileDevice::NoError || encrypted.pos() != encrypted.size()) fail(QStringLiteral("Cannot verify conversion content"));
}

struct VerifiedEncryption {
  FileInfo source;
  FileInfo destination;
  vault::FileMeta meta;
  bool thumbSealed = false;
};

void finishEncrypted(const vault::Keys &keys, const QString &album, const QString &plainName, const QString &id,
                     const std::optional<VerifiedEncryption> &verified = std::nullopt, bool batchSync = false) {
  const QString plain = path::join(album, plainName), target = path::join(album, id);
  ConversionSource source(keys, album, plainName, id, true);
  auto *view = FileAccess::current(album);
  auto sealed = view->open(target, QIODevice::ReadOnly);
  view->bind(target, sealed);
  const bool fastVerified = verified && sameObject(openedFileInfo(*sealed), verified->destination) &&
                            sameObject(view->directory(album)->info(plainName), verified->source) &&
                            view->directory(album)->info(plainName).ctimeSec == verified->source.ctimeSec &&
                            view->directory(album)->info(plainName).ctimeNsec == verified->source.ctimeNsec;
  const vault::FileMeta targetMeta = fastVerified ? verified->meta : vault::readMeta(keys, target);
  if (targetMeta.name != plainName) fail(QStringLiteral("Conversion target belongs to another original"));
  if (source.exists() && !fastVerified) {
    validateConversionContent(keys, plain, target);
    if (attributesOf(plain) != targetMeta.xattrs) fail(QStringLiteral("Original attributes changed; preserving the original"));
  }
  const QString thumbDir = path::join(album, thumb::kThumbDir);
  const QString plainThumb = thumb::thumbPath(plain, thumbDir);
  const QString sealedThumb = thumb::thumbPath(target, thumbDir);
  if (!(fastVerified && verified->thumbSealed) && isFile(plainThumb) && !vault::isEncryptedFile(plainThumb)) {
    vault::encryptBytes(keys, readAll(plainThumb), sealedThumb, vault::FileMeta{path::fileName(sealedThumb)}, true, false);
  }
  for (const QString &stale : thumb::deletedThumbnailPaths(plainName, thumbDir)) removeFileIfExists(stale);
  std::optional<qint64> timestamp;
  if (source.exists()) {
    timestamp = metadata::readEmbeddedTimestamp(plain);
    if (timestamp) {
      metadata::writeEmbeddedTimestamp(target, *timestamp);
#ifdef Q_OS_WIN
      if (targetMeta.mtimeNs) vault::setModificationTime(target, targetMeta.mtimeNs);
#endif
    }
  }
  metadata::ensureDatabase(album);
  if (!timestamp) timestamp = metadata::readEmbeddedTimestamp(target);
  const QString knownHash = targetMeta.sha256.isEmpty() ? QString() : QStringLiteral("vault:") + toHex(targetMeta.sha256);
  // After a crash the row may already carry the new name; a row of the ciphertext wins over one of a later copy.
  const FileMetaEntry entry = album_db::renameRowInPlace(databaseOf(album), plainName, id, [&](FileMetaEntry &row) {
    row.vaultName = plainName;
    refreshRevisions(row, target, thumbDir, knownHash);
    if (timestamp) row.metaEmbeddedTimestamp = timestamp;
  });
  view->checkpoint(QStringLiteral("after_encrypt_metadata"), plain);
  try {
    catalog::forget(album, {plainName});
    catalog::publish(album, id, entry);
  } catch (const Error &) {
  }
  source.remove([&] {
    if (!sameObject(view->directory(album)->info(id), openedFileInfo(*sealed))) fail(QStringLiteral("Ciphertext destination changed; preserving the original"));
  }, !batchSync);
  view->checkpoint(QStringLiteral("after_encrypt_source_removal"), plain);
}

struct VerifiedDecryption {
  vault::FileMeta meta;
  FileInfo source;
  FileInfo destination;
  bool xattrsRestored = false;
  bool thumbRestored = false;
};
void finishDecrypted(const vault::Keys &keys, const QString &album, const QString &id, const QString &name,
                     const std::optional<VerifiedDecryption> &verified = std::nullopt, bool batchSync = false);

// Whether uniqueName() could have chosen `name` for a file originally called `original`.
bool restoredNameFor(const QString &name, const QString &original) {
  if (name == original) return true;
  const int dot = original.lastIndexOf(QLatin1Char('.'));
  const QString stem = dot > 0 ? original.left(dot) : original, ext = dot > 0 ? original.mid(dot) : QString();
  if (name.size() <= stem.size() + 1 + ext.size() || !name.startsWith(stem + QLatin1Char('_')) || !name.endsWith(ext)) return false;
  for (const QChar c : QStringView(name).mid(stem.size() + 1, name.size() - stem.size() - 1 - ext.size()))
    if (c < QLatin1Char('0') || c > QLatin1Char('9')) return false;
  return true;
}

bool matchesDigest(const QString &file, const vault::FileMeta &meta) {
  if (meta.sha256.isEmpty()) return false;
  QFile opened;
  if (!openFile(opened, file, QIODevice::ReadOnly) || quint64(opened.size()) != meta.size) return false;
  QCryptographicHash hash(QCryptographicHash::Sha256);
  return hash.addData(&opened) && hash.result() == meta.sha256;
}

// A claimed entry with one under its own name in the album again, put back by hand or by a copy tool. The same bytes
// are one file and the claimed copy goes; different ones are both kept.
bool dropClaimedTwin(const Directory &claim, const QString &entry, const Directory &album, const QString &name) {
  if (!album.info(name).isFile) return false;
  auto claimed = claim.openRegular(entry, QIODevice::ReadOnly, true), named = album.openRegular(name);
  bool same = claimed->size() == named->size();
  while (same && !claimed->atEnd()) {
    const QByteArray a = claimed->read(1 << 20), b = named->read(a.size());
    same = !a.isEmpty() && a == b;
  }
  if (!same) fail(QStringLiteral("Conversion original and retained claim both exist; preserving them"));
  const FileInfo expected = openedFileInfo(*claimed);
  claim.removeFileIfPresent(entry, &expected, claimed.get());
  claim.sync();
  return true;
}

void finishEncryptedLocked(const vault::Keys &keys, const QString &album, const QString &plainName, const QString &id) {
  auto tree = album_tree::read({album});
  auto maintenance = media_delete::lockMaintenance(album);
  auto [moving, guard] = metadata::lockMetadataForMoveWithTree({album}, *tree);
  finishEncrypted(keys, album, plainName, id);
}

void removeAbandonedImports(const Directory &parent) {
  const auto staged = [&] {
    QStringList names;
    for (const DirEntry &entry : parent.entries())
      if (entry.name.startsWith(album::kImportPrefix)) names << entry.name;
    return names;
  };
  if (staged().isEmpty()) return;
  // An import creates the preview directory before it takes the lease in it and stages anything.
  const auto thumbs = parent.optionalChild(thumb::kThumbDir);
  if (!thumbs) return;
  const auto lease = FileLock::tryAcquireIn(*thumbs, path::fileName(thumb::maintenanceLockPath(thumb::kThumbDir)));
  if (!lease) return;  // An import or a preview maintenance is running; a later pass removes them.
  for (const QString &name : staged()) parent.removeEntry(name);
  parent.sync();
}

// Finishes the conversions a crash interrupted in `album`, from what the album holds. `encrypting` only decides which
// copy goes when an original and its identical counterpart are both in place; the content survives either way. A
// problem with one item leaves its entries as they are, is returned, and does not hold back the others.
QStringList recoverAlbum(const vault::Keys &keys, const QString &album, bool encrypting) {
  QStringList problems;
  const auto attempt = [&](const QString &item, const std::function<void()> &work) {
    try {
      FileAccess itemAccess(FileAccess::capture());
      work();
    } catch (const std::exception &error) {
      problems << QString::fromUtf8(error.what());
      qWarning("Cannot recover %s: %s", qUtf8Printable(path::join(album, item)), error.what());
    }
  };
  const auto entries = [&] { return FileAccess::current(album)->directory(album)->entries(); };
  attempt(kLegacyJournal, [&] { removeFileIfExists(path::join(album, kLegacyJournal)); });
  // Previews sealed or restored by a pass cut short leave their staging behind; no worker of a pass runs here.
  attempt(thumb::kThumbDir, [&] { thumb::removeAbandonedTemporaries(*FileAccess::current(album)->directory(album)); });
  // A copy an import staged and a crash left behind is plaintext the passes never see. Imports stage under the album's
  // maintenance lease, so with it held here none is running in this album and every staged copy is abandoned.
  if (encrypting) attempt(album::kImportPrefix, [&] { removeAbandonedImports(*FileAccess::current(album)->directory(album)); });

  // A complete staged copy whose rename into the album did not happen. Its source is still in place.
  QSet<QString> published;
  for (const DirEntry &entry : entries()) {
    const bool encryptStage = entry.name.startsWith(kEncryptStaging);
    if (!encryptStage && !entry.name.startsWith(kDecryptStaging)) continue;
    attempt(entry.name, [&] {
      auto *view = FileAccess::current(album);
      auto parent = view->directory(album);
      if (!entry.isDir) fail(QStringLiteral("Conversion staging changed; preserving it"));
      auto staging = parent->childForRemoval(entry.name);
      staging.requirePrivate();
      if (!staging.info(QStringLiteral("published")).exists) {
        // Never completed: a partial copy whose source never left its place. It goes, or a decryption cut short would
        // keep part of a photo in the clear inside the encrypted root. Only this pass converts the album (it holds the
        // root's conversion lease), so no live worker owns it.
        for (const DirEntry &partial : staging.entries())
          if (partial.name != QLatin1String("data") || !partial.isFile) fail(QStringLiteral("Unknown conversion staging entries; preserving them"));
        if (const FileInfo data = staging.info(QStringLiteral("data")); data.exists) {
          staging.removeFileIfPresent(QStringLiteral("data"), &data);
          staging.sync();
        }
        parent->removeEmpty(entry.name, &staging);
        parent->sync();
        return;
      }
      const QString staged = path::join(path::join(album, entry.name), QStringLiteral("published"));
      auto opened = staging.openRegular(QStringLiteral("published"), QIODevice::ReadOnly, true);
      view->bind(staged, opened);
      QString target, sealed;
      vault::FileMeta meta;
      if (encryptStage) {
        // The ciphertext id is not recoverable from the staging name; any fresh id serves.
        meta = vault::readMeta(keys, staged);
        target = sealed = vault::newPhysicalName();
      } else {
        for (const DirEntry &candidate : parent->entries())
          if (candidate.isFile && constants::isEncryptedName(candidate.name) &&
              entry.name.startsWith(kDecryptStaging + sha256Hex(candidate.name.toUtf8()) + QLatin1Char('-'))) sealed = candidate.name;
        if (sealed.isEmpty()) fail(QStringLiteral("Restored copy without its ciphertext; preserving it"));
        validateConversionContent(keys, staged, path::join(album, sealed));
        meta = vault::readMeta(keys, path::join(album, sealed));
        if (!validFileName(meta.name)) fail(QStringLiteral("Invalid original name in %1").arg(path::join(album, sealed)));
        target = uniqueName(album, meta.name, {});
      }
      // The original's time goes on before the copy appears in the album, where recovery pairs the two by it.
      if (meta.mtimeNs) vault::setModificationTime(staged, meta.mtimeNs);
      const auto expected = openedFileInfo(*opened);
      if (!sameObject(expected, staging.info(QStringLiteral("published")))) fail(QStringLiteral("Retained publication changed; preserving it"));
      view->checkpoint(QStringLiteral("before_recovery_publication"), staged, path::join(album, target));
      QString error;
      if (!staging.renameTo(QStringLiteral("published"), *parent, target, false, &error, opened.get())) fail(error);
      const auto now = parent->info(target);
      if (!sameObject(expected, now)) {
        if (now.exists) parent->claim(target, staging, QStringLiteral("published"), now);
        fail(QStringLiteral("Recovered publication changed; preserving it"));
      }
      parent->sync();
      staging.sync();
      view->bindPublished(path::join(album, target), opened, parent);
      published.insert(sealed);
      if (!staging.entries().empty()) fail(QStringLiteral("Unknown conversion staging entries; preserving them"));
      parent->removeEmpty(entry.name, &staging);
    });
  }

  // A claimed source: its counterpart was complete when it was claimed, so only its removal is left.
  QStringList unclaim;
  for (const DirEntry &entry : entries()) {
    if (!entry.name.startsWith(kClaimPrefix)) continue;
    const QString id = entry.name.mid(kClaimPrefix.size());
    attempt(entry.name, [&] {
      auto *view = FileAccess::current(album);
      auto parent = view->directory(album);
      if (!entry.isDir || !validFileName(id) || !constants::isEncryptedName(id)) fail(QStringLiteral("Conversion claim changed; preserving it"));
      auto claim = parent->childForRemoval(entry.name);
      claim.requirePrivate();
      if (claim.info(QStringLiteral("plain")).exists) {
        if (!parent->info(id).isFile) fail(QStringLiteral("Claimed original without its ciphertext; preserving it"));
        const QString plainName = vault::readMeta(keys, path::join(album, id)).name;
        if (dropClaimedTwin(claim, QStringLiteral("plain"), *parent, plainName)) {
          if (claim.entries().empty()) parent->removeEmpty(entry.name, &claim);
          return;  // The original in the album goes with the ciphertext like any other, below.
        }
        finishEncryptedLocked(keys, album, plainName, id);
      } else if (claim.info(QStringLiteral("sealed")).exists) {
        if (dropClaimedTwin(claim, QStringLiteral("sealed"), *parent, id)) {
          if (claim.entries().empty()) parent->removeEmpty(entry.name, &claim);
          return;
        }
        QString restored;
        {
          ConversionSource retained(keys, album, {}, id, false);  // Serves the claimed ciphertext at its own name.
          const vault::FileMeta meta = vault::readMeta(keys, path::join(album, id));
          for (const DirEntry &candidate : parent->entries()) {
            if (!candidate.isFile || !restoredNameFor(candidate.name, meta.name)) continue;
            const FileInfo info = parent->info(candidate.name);
            if (info.size == meta.size && matchesDigest(path::join(album, candidate.name), meta)) { restored = candidate.name; break; }
          }
        }
        if (restored.isEmpty()) unclaim << entry.name;
        else finishDecrypted(keys, album, id, restored);
      } else if (claim.entries().empty()) {
        parent->removeEmpty(entry.name, &claim);
      } else {
        fail(QStringLiteral("Unknown entries in conversion claim; preserving them"));
      }
    });
  }
  // A claimed ciphertext without its restored copy goes back under its own name and is decrypted again.
  for (const QString &name : unclaim) {
    attempt(name, [&] {
      auto parent = FileAccess::current(album)->directory(album);
      const QString id = name.mid(kClaimPrefix.size());
      auto claim = parent->childForRemoval(name);
      claim.requirePrivate();
      const FileInfo expected = claim.info(QStringLiteral("sealed"));
      if (!expected.isFile || parent->info(id).exists) fail(QStringLiteral("Conversion original and retained claim both exist; preserving them"));
      QString error;
      if (!claim.renameTo(QStringLiteral("sealed"), *parent, id, false, &error)) fail(error);
      if (!sameObject(expected, parent->info(id))) fail(QStringLiteral("Restored ciphertext changed; preserving it"));
      parent->sync();
      claim.sync();
      if (!claim.entries().empty()) fail(QStringLiteral("Unknown entries in conversion claim; preserving them"));
      parent->removeEmpty(name, &claim);
    });
  }

  // An original next to its complete counterpart, before the claim. A conversion keeps the original's mtime on both,
  // which picks the few sealed files worth opening. Releases up to 8.4.0 set that time only after the copy appeared, so
  // a crash in between left a counterpart with the time of its writing: the exact size of the ciphertext picks those.
  std::map<QString, FileInfo> plain;
  QSet<qint64> plainTimes;
  QSet<quint64> plainSealedSizes;
  QStringList sealed;
  {
    auto parent = FileAccess::current(album)->directory(album);
    for (const DirEntry &entry : parent->entries()) {
      if (!entry.isFile) continue;
      if (constants::isEncryptedName(entry.name)) sealed << entry.name;
      else if (constants::isMedia(entry.name)) {
        const FileInfo info = parent->info(entry.name);
        plain.emplace(entry.name, info);
        plainTimes.insert(info.mtimeNs);
        plainSealedSizes.insert(vault::sealedSize(info.size));
      }
    }
  }
  if (plain.empty()) return problems;
  for (const QString &id : sealed) {
    attempt(id, [&] {
      const FileInfo info = FileAccess::current(album)->directory(album)->info(id);
      if (!info.isFile || (!plainTimes.contains(info.mtimeNs) && !plainSealedSizes.contains(info.size) && !published.contains(id))) return;
      vault::FileMeta meta;
      try {
        meta = vault::readMeta(keys, path::join(album, id));
      } catch (const Error &) {
        return;  // Not a conversion of this library; the passes leave it alone too.
      }
      if (encrypting) {
        const auto it = plain.find(meta.name);
        if (it == plain.end() || it->second.size != meta.size || it->second.mtimeNs != meta.mtimeNs) return;
        const QString original = path::join(album, meta.name);
        if (!matchesDigest(original, meta) || attributesOf(original) != meta.xattrs) return;
        if (info.mtimeNs != meta.mtimeNs && meta.mtimeNs) vault::setModificationTime(path::join(album, id), meta.mtimeNs);
        finishEncryptedLocked(keys, album, meta.name, id);
        plain.erase(it);
      } else {
        for (const auto &[name, candidate] : plain) {
          // The digest decides; the time may be the restoring's, from a release that set it after publication.
          if (candidate.size != meta.size || !restoredNameFor(name, meta.name)) continue;
          if (!matchesDigest(path::join(album, name), meta)) continue;
          const QString restored = name;
          if (candidate.mtimeNs != meta.mtimeNs && meta.mtimeNs) vault::setModificationTime(path::join(album, restored), meta.mtimeNs);
          finishDecrypted(keys, album, id, restored);
          plain.erase(restored);
          return;
        }
      }
    });
  }
  return problems;
}

// Sealed files outside the albums' own entries, decrypted with the vault key before it goes: one in a deletion's or a
// move's quarantine is decrypted in place, where that quarantine keeps it. An unfinished encryption's partial
// ciphertext is dropped: its original never left its place. Claims are their recovery's: one it could not settle
// keeps the vault. Returns {problems, remainingSealed} in a single tree walk.
std::pair<QStringList, QStringList> decryptLeftovers(const vault::Keys &keys, const QString &root, const QStringList &albums) {
  QStringList problems, remaining;
  const QSet<QString> albumSet(albums.begin(), albums.end());
  for (const QString &file : sealedFilesUnder(root)) {
    const QString dir = path::parent(file), dirName = path::fileName(dir);
    if (albumSet.contains(dir)) {
      remaining << file;
      continue;  // The pass has decrypted it or said why not.
    }
    // Only places whose contents are known; anything else is left as it is and keeps the vault.
    bool quarantined = false;
    for (const QString &part : QDir(root).relativeFilePath(dir).split(QLatin1Char('/')))
      quarantined |= part.startsWith(QLatin1String(".room237-orphan-delete-")) || part.startsWith(QLatin1String(".room237-unfinished-"));
    const bool partial = dirName.startsWith(kEncryptStaging) && path::fileName(file) == QLatin1String("data");
    if ((!quarantined && !partial) || !lstat(file).isFile) {
      remaining << file;
      continue;
    }
    try {
      FileAccess leftover(FileAccess::capture());
      if (partial) {
        removeFile(file);
        QDir().rmdir(dir);
        continue;
      }
      const vault::FileMeta meta = vault::readMeta(keys, file);
      if (!validFileName(meta.name)) fail(QStringLiteral("Invalid original name in %1").arg(file));
      vault::decryptToFile(keys, file, path::join(dir, uniqueName(dir, meta.name, {})));
      removeFile(file);
    } catch (const std::exception &error) {
      remaining << file;
      problems << QStringLiteral("%1: %2").arg(QDir(root).relativeFilePath(file), QString::fromUtf8(error.what()));
      qWarning("Cannot restore %s: %s", qUtf8Printable(file), error.what());
    }
  }
  return {problems, remaining};
}

bool encryptOne(const vault::Keys &keys, const QString &album, const QString &name, const FileInfo &admitted, const AdvancedSettings &settings) {
  const QString plain = path::join(album, name);
  auto *view = FileAccess::current(album);
  view->checkpoint(QStringLiteral("before_source_open"), plain);
  // Externally removed between discovery and processing: nothing left to encrypt.
  if (!view->directory(album)->info(name).exists) return false;
  auto input = view->pin(plain);
  const FileInfo before = openedFileInfo(*input);
  // Still being written or replaced: it stays as it is and a later sweep takes it again once it has settled.
  if (!sameObject(before, admitted) || !before.isFile) return false;
  // Derived data comes from the plaintext while it is still readable by FFmpeg and ImageIO.
  const QString thumbDir = path::join(album, thumb::kThumbDir);
  {
    std::optional<FileMetaEntry> cached;
    try {
      cached = metadata::readFileEntry(plain);
    } catch (const std::exception &) {
    }
    const auto srcRev = metadata::sourceRevisionFromInfo(before);
    const bool thumbReady = cached && thumb::cachedPreviewsCurrent(plain, thumbDir, *cached, settings.thumbVersion());
    const bool metaReady = cached && srcRev && cached->metaSettingsVersion == settings.metadataVersion() && cached->metaSourceRevision == srcRev && cached->meta;
    const bool hashReady = !constants::isImage(plain) || (cached && cached->hash);
    if (!thumbReady || !metaReady || !hashReady) {
      metadata::BackgroundMetadataWrites batched;
      if (!thumbReady) {
        try {
          thumb::ensureThumbWithSettings(plain, thumbDir, settings);
        } catch (const std::exception &) {
        }
      }
      if (!metaReady) {
        try {
          metadata::getFileMetadataCachedWithSettings(plain, settings);
        } catch (const std::exception &) {
        }
      }
      if (!hashReady) {
        try {
          duplicates::computeHashForFile(plain, settings.hashConfig(), settings);
        } catch (const std::exception &) {
        }
      }
    }
  }
  // The sealed copy is written beside the original under its random name and appears whole; the original stays until
  // the copy is complete. Only the switch from one to the other holds the album's locks, so files encrypt in parallel.
  const QString id = vault::newPhysicalName();
  vault::FileMeta meta;
  meta.name = name;
  meta.mtimeNs = before.mtimeNs;
  meta.birthSec = before.birthSec;
  meta.xattrs = attributesOf(plain);
  view->checkpoint(QStringLiteral("before_encrypt_write"), plain);
  const QString target = path::join(album, id);
  const vault::FileMeta writtenMeta = vault::encryptFile(keys, plain, target, meta);
  const FileInfo targetInfo = lstat(target);
  view->checkpoint(QStringLiteral("after_encrypt_write"), plain);
  // Seal the preview before acquiring the global move lock so thumbnail encryption runs in parallel across workers.
  bool thumbSealed = false;
  const QString plainThumb = thumb::thumbPath(plain, thumbDir);
  const QString sealedThumb = thumb::thumbPath(target, thumbDir);
  if (isFile(plainThumb) && !vault::isEncryptedFile(plainThumb)) {
    try {
      vault::encryptBytes(keys, readAll(plainThumb), sealedThumb, vault::FileMeta{path::fileName(sealedThumb)}, true, false);
      thumbSealed = true;
    } catch (const std::exception &) {
    }
  }
  auto tree = album_tree::read({album});
  auto maintenance = media_delete::lockMaintenance(album);
  auto [moving, guard] = metadata::lockMetadataForMoveWithTree({album}, *tree);
  // Changed, moved or deleted while it was being encrypted: the copy is dropped and the next pass takes it again.
  const FileInfo now = view->directory(album)->info(name);
  if (!now.isFile || now.mtimeNs != before.mtimeNs || now.size != before.size || now.ino != before.ino || now.dev != before.dev) {
    removeFileIfExists(target);
    if (thumbSealed) removeFileIfExists(sealedThumb);
    return false;
  }
  finishEncrypted(keys, album, name, id, VerifiedEncryption{before, targetInfo, writtenMeta, thumbSealed}, true);
  return true;
}

template <typename T> std::vector<T> interleaveBuckets(std::vector<std::vector<T>> &buckets) {
  size_t total = 0, maxLen = 0;
  for (const auto &bucket : buckets) {
    total += bucket.size();
    maxLen = std::max(maxLen, bucket.size());
  }
  std::vector<T> out;
  out.reserve(total);
  for (size_t i = 0; i < maxLen; ++i)
    for (auto &bucket : buckets)
      if (i < bucket.size()) out.push_back(std::move(bucket[i]));
  return out;
}

// The catalog and duplicate indexes of the plain library: names, dates and blur previews. An encrypted root keeps both
// in memory once its vault file exists, so these files are leftovers, removed when a pass starts (a pass that ends
// incomplete leaves none behind) and again when it ends, after any connection opened before the vault file existed.
void removePlainCatalog(const QString &root, const QStringList &albums) {
  const QString catalogDir = path::join(root, catalog::kDirectory);
  for (const char *name : {"index.sqlite", "index.sqlite-journal", "index.sqlite-wal", "index.sqlite-shm"})
    removeFileIfExists(path::join(catalogDir, QLatin1String(name)));
  QDir(path::join(catalogDir, QStringLiteral("pending"))).removeRecursively();
  QDir().rmdir(catalogDir);
  for (const QString &album : albums) {
    const QString meta = metadata::metaDir(album);
    if (!isDir(meta)) continue;
    for (const DirEntry &entry : readDir(meta))
      if (entry.name.startsWith(QLatin1String("duplicates.sqlite"))) removeFileIfExists(path::join(meta, entry.name));
  }
}

// Records that name the plaintext outside the sealed rows: indexes rebuilt from the sealed data when needed. The legacy
// album.json and *.meta hold favorites until metadata::ensureDatabase has moved them into the album's database.
void removePlainIndexes(const QString &root, const QStringList &albums) {
  removePlainCatalog(root, albums);
  for (const QString &album : albums) {
    for (const char *legacyLock : {".room237-metadata.lock", ".room237-inventory.lock", ".room237-duplicates.lock"})
      removeFileIfExists(path::join(album, QLatin1String(legacyLock)));
    const QString meta = metadata::metaDir(album);
    if (!isDir(meta)) continue;
    for (const DirEntry &entry : readDir(meta))
      if (entry.name == QLatin1String("album.json") || entry.name.endsWith(QLatin1String(".meta"))) removeFileIfExists(path::join(meta, entry.name));
  }
}

// Once every original of the album is sealed, what is left in the clear belongs to files deleted or renamed outside the
// app: previews (and the empty "<preview>.lock" of old releases, which carry the name), and rows and ignored pairs
// under a plain name. The directory's own leases and staging (".room237-*") stay; recovery removes abandoned staging.
// Runs under the root's tree write lease and the album's metadata lease, so no preview or row is being written.
void removePlainLeftovers(const QString &album) {
  const QString thumbDir = path::join(album, thumb::kThumbDir);
  if (isDir(thumbDir))
    for (const DirEntry &entry : readDir(thumbDir)) {
      const QString file = path::join(thumbDir, entry.name);
      if (entry.isFile && !entry.name.startsWith(QLatin1String(".room237-")) && !vault::isEncryptedFile(file)) removeFileIfExists(file);
    }
  QStringList orphans;
  for (const QString &name : album_db::recordedNames(databaseOf(album)))
    if (!constants::isEncryptedName(name) && !entryExists(path::join(album, name))) orphans << name;
  if (!orphans.isEmpty()) album_db::remove(databaseOf(album), orphans);
}

size_t effectiveEncryptWorkerLimit() {
  size_t limit = std::clamp<size_t>(readSettings().preload.encryptWorkers, 1, 32);
#ifndef Q_OS_WIN
  struct rlimit r {};
  if (getrlimit(RLIMIT_NOFILE, &r) == 0 && r.rlim_cur != RLIM_INFINITY) {
    // Each worker can hold ~8-10 fds (source, dest, dir caps, locks, SQLite); keep headroom for UI/Qt/preload.
    const size_t budget = r.rlim_cur > 160 ? size_t((r.rlim_cur - 160) / 10) : 1;
    limit = std::min(limit, std::max<size_t>(1, budget));
  }
#endif
  return limit;
}

// Runs `work` for items 0..count-1 using a bounded pool of joinable workers claiming tasks atomically from a shared
// index. Worker count adapts dynamically to preload.encryptWorkers during the pass and stops claiming once `keepGoing`
// turns false (leaving any in-flight file to finish its atomic commit cleanly).
void forEachParallel(size_t count, const std::function<void(size_t)> &work, const std::function<bool()> &keepGoing) {
  if (count == 0) return;
  std::atomic<size_t> next{0};
  std::atomic<size_t> cachedLimit{effectiveEncryptWorkerLimit()};
  std::mutex mutex;
  std::condition_variable cv;
  size_t active = 0;
  std::vector<std::thread> workers;
  const auto spawnWorker = [&] {
    ++active;
    workers.emplace_back([&] {
      setLowPriorityCurrentThread();
      for (;;) {
        if (!keepGoing()) break;
        const size_t limit = cachedLimit.load(std::memory_order_relaxed);
        {
          std::lock_guard lock(mutex);
          if (active > limit) {
            --active;
            cv.notify_all();
            return;
          }
        }
        const size_t item = next.fetch_add(1, std::memory_order_relaxed);
        if (item >= count) break;
        work(item);
      }
      std::lock_guard done(mutex);
      --active;
      cv.notify_all();
    });
  };
  {
    std::unique_lock lock(mutex);
    for (;;) {
      const size_t limit = effectiveEncryptWorkerLimit();
      cachedLimit.store(limit, std::memory_order_relaxed);
      const size_t cursor = next.load(std::memory_order_relaxed);
      const size_t remaining = cursor < count ? count - cursor : 0;
      const size_t desired = std::min(limit, active + remaining);
      while (active < desired && keepGoing()) spawnWorker();
      if (active == 0 && (next.load(std::memory_order_relaxed) >= count || !keepGoing())) break;
      cv.wait_for(lock, std::chrono::milliseconds(200));
    }
  }
  for (std::thread &worker : workers)
    if (worker.joinable()) worker.join();
}

std::optional<PassEnd> runEncryption(const QString &root) {
  const auto keys = vault::keysFor(root);
  if (!keys) fail(QStringLiteral("This library is locked"));
  FileAccess access(FileAccess::snapshot(keys->filesystem));
  auto passLease = FileLock::tryAcquireIn(*access.directory(root), QStringLiteral(".room237-vault-setup.lock"));
  // Two processes converting one root would take each other's files for leftovers.
  if (!passLease) fail(QStringLiteral("Another Room237 is converting this root"));
  preload::dropPreloadForPath(root);
  directory_move::recover(root);
  vault::VaultFile file = loadVault(root);
  if (file.id != keys->id) fail(QStringLiteral("Vault identity changed; preserving files"));
  const QStringList albums = albumsOf(root);
  try {
    removePlainCatalog(root, albums);
  } catch (const Error &error) {
    qWarning("Cannot remove the plain catalog yet: %s", qUtf8Printable(error.message()));  // The end of the pass retries.
  }
  QStringList recovery;
  for (const QString &album : albums) {
    try {
      media_delete::recoverAlbum(album);
      media_move::recoverAlbum(album);
    } catch (const std::exception &error) {
      recovery << QString::fromUtf8(error.what());
    }
    recovery += recoverAlbum(*keys, album, true);
  }
  using WorkItem = std::tuple<QString, QString, FileInfo, QString>;
  // Files changed within kSettleTime are left for a later sweep (isSettling); `settling` tells whether any was.
  const auto collectPlain = [&](FileAccess &view, const QStringList &dirs, bool &settling) {
    std::vector<std::vector<WorkItem>> buckets;
    buckets.reserve(size_t(dirs.size()));
    const qint64 now = QDateTime::currentMSecsSinceEpoch() * 1000000;
    for (const QString &album : dirs) {
      auto admitted = view.directory(album);
      album_db::Rows indexed;
      try {
        const QString dbPath = databaseOf(album);
        if (isFile(dbPath)) indexed = album_db::readAllFiles(dbPath);
      } catch (const std::exception &) {
      }
      std::vector<WorkItem> bucket;
      for (const DirEntry &entry : admitted->entries()) {
        if (!entry.isFile || !constants::isMedia(entry.name) || constants::isEncryptedName(entry.name)) continue;
        const FileInfo info = admitted->info(entry.name);
        const auto indexedIt = indexed.constFind(entry.name);
        const bool alreadyIndexed = indexedIt != indexed.cend() && indexedIt->meta &&
                                    indexedIt->metaSourceRevision && indexedIt->metaSourceRevision == metadata::sourceRevisionFromInfo(info);
        if (!alreadyIndexed && !takePublished(path::join(album, entry.name)) && isSettling(info, now)) settling = true;
        else bucket.emplace_back(album, entry.name, info, admitted->identity());
      }
      if (!bucket.empty()) buckets.push_back(std::move(bucket));
    }
    return interleaveBuckets(buckets);
  };
  bool settling = false;
  std::vector<WorkItem> work = collectPlain(access, albums, settling);
  // After an unlock there is usually nothing left to do.
  if (work.empty() && !settling && recovery.isEmpty() && file.state == QLatin1String("encrypted")) return PassEnd{QStringLiteral("encrypted")};
  if (file.state != QLatin1String("encrypting")) updateVault(root, keys->id, [](vault::VaultFile &current) { current.state = QStringLiteral("encrypting"); });
  std::atomic<int> done = 0;
  int totalCount = int(work.size());
  emitProgress(root, QStringLiteral("encrypting"), 0, totalCount);
  std::mutex errorMutex, progressMutex;
  auto lastEmit = std::chrono::steady_clock::now();
  QString lastError = recovery.isEmpty() ? QString() : recovery.last();
  const auto runBatch = [&](const std::vector<WorkItem> &batch) {
    const AdvancedSettings settings = readSettings();
    const auto filesystem = FileAccess::capture();
    forEachParallel(batch.size(), [&](size_t i) {
      FileAccess worker(filesystem);
      const auto &[album, name, admitted, albumId] = batch[i];
      try {
        auto rootTree = album_tree::read({root});
        if (const auto current = worker.locateDirectory(album, albumId)) {
          auto tree = album_tree::read({*current});
          encryptOne(*keys, *current, name, admitted, settings);
        }
      } catch (const std::exception &error) {
        std::lock_guard lock(errorMutex);
        lastError = QString::fromUtf8(error.what());
        qWarning("Cannot encrypt %s: %s", qUtf8Printable(path::join(album, name)), error.what());
      }
      const int currentDone = ++done;
      bool shouldEmit = currentDone == totalCount;
      if (!shouldEmit) {
        std::lock_guard plock(progressMutex);
        const auto now = std::chrono::steady_clock::now();
        if (now - lastEmit >= std::chrono::milliseconds(50)) {
          lastEmit = now;
          shouldEmit = true;
        }
      }
      if (shouldEmit) emitProgress(root, QStringLiteral("encrypting"), currentDone, totalCount);
    }, [&] { return !shuttingDown.load() && vault::keysFor(root) != nullptr; });
    QSet<QString> synced;
    for (const auto &[album, name, admitted, albumId] : batch) {
      if (synced.contains(album)) continue;
      synced.insert(album);
      try {
        access.directory(album)->sync();
      } catch (const std::exception &) {
      }
    }
  };
  runBatch(work);
  if (shuttingDown.load()) return std::nullopt;
  if (!vault::keysFor(root)) fail(QStringLiteral("This library is locked"));
  // Sweep files that arrived, settled or changed during the main pass. The number of sweeps that encrypt something and
  // the wait for files still being written are bounded, so files rewritten all the time do not keep the pass going;
  // the final check below reports them.
  const auto settleDeadline = std::chrono::steady_clock::now() + kSettleWait;
  for (int followUp = 0; followUp < kFollowUps && lastError.isEmpty() && !shuttingDown.load() && vault::keysFor(root);) {
    FileAccess extra(FileAccess::snapshot(keys->filesystem));
    const auto extraAlbums = albumsOf(root);
    settling = false;
    const auto arrived = collectPlain(extra, extraAlbums, settling);
    if (arrived.empty()) {
      // A pending lock does not wait for copies of other programs: they are sealed after the next unlock.
      if (!settling || std::chrono::steady_clock::now() >= settleDeadline || lockPending(root)) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      continue;
    }
    ++followUp;
    totalCount += int(arrived.size());
    emitProgress(root, QStringLiteral("encrypting"), done.load(), totalCount);
    runBatch(arrived);
  }
  if (shuttingDown.load()) return std::nullopt;
  if (!vault::keysFor(root)) fail(QStringLiteral("This library is locked"));
  FileAccess finishing(FileAccess::snapshot(keys->filesystem));
  for (const QString &album : albumsOf(root))
    if (const QStringList problems = recoverAlbum(*keys, album, true); !problems.isEmpty()) lastError = problems.last();
  auto finishingTree = album_tree::write(root);
  const auto currentAlbums = albumsOf(root);
  for (const QString &album : currentAlbums)
    for (const auto &entry : readDir(album))
      if (entry.isFile && constants::isMedia(entry.name) && !constants::isEncryptedName(entry.name))
        lastError = QStringLiteral("Unencrypted media remain; originals and metadata retained. Retry encryption.");
  if (!lastError.isEmpty()) return PassEnd{QStringLiteral("incomplete"), done.load(), totalCount, lastError};
  for (const QString &album : currentAlbums) {
    auto [moving, guard] = metadata::lockMetadataForMoveWithTree({album}, *finishingTree);
    metadata::ensureDatabase(album);
    removePlainLeftovers(album);
    album_db::reseal(databaseOf(album), true);
  }
  removePlainIndexes(root, currentAlbums);
  updateVault(root, keys->id, [&](vault::VaultFile &current) { current.state = QStringLiteral("encrypted"); });
  return PassEnd{QStringLiteral("encrypted"), done.load(), totalCount};
}

// --- Decryption ----------------------------------------------------------------------------------------------------

// Names chosen for restored files that are not on disk yet, per album; workers of one pass share them.
std::mutex &reservedMutex = *new std::mutex;

// The restored file is in place: its attributes, preview, row and catalog entry follow, then the sealed copy goes.
void finishDecrypted(const vault::Keys &keys, const QString &album, const QString &id, const QString &name,
                     const std::optional<VerifiedDecryption> &verified, bool batchSync) {
  const QString sealed = path::join(album, id), plain = path::join(album, name);
  auto tree = album_tree::read({album});
  auto maintenance = media_delete::lockMaintenance(album);
  auto [moving, guard] = metadata::lockMetadataForMoveWithTree({album}, *tree);
  ConversionSource source(keys, album, name, id, false);
  auto *view = FileAccess::current(album);
  auto restored = view->open(plain, QIODevice::ReadOnly);
  view->bind(plain, restored);
  const bool fastVerified = verified && sameObject(openedFileInfo(*restored), verified->destination) &&
                            sameObject(view->directory(album)->info(id), verified->source);
  if (source.exists() && !fastVerified) validateConversionContent(keys, plain, sealed);
  const vault::FileMeta meta = fastVerified ? verified->meta : vault::readMeta(keys, sealed);
  if (!(fastVerified && verified->xattrsRestored)) {
    for (auto it = meta.xattrs.constBegin(); it != meta.xattrs.constEnd(); ++it) {
      const QByteArray value = QByteArray::fromBase64(it.value().toString().toLatin1());
      xattr::set(plain, it.key().toUtf8().constData(), value);
      if (xattr::get(plain, it.key().toUtf8().constData()).value != std::optional<QByteArray>(value)) fail(QStringLiteral("Cannot verify restored attribute; ciphertext retained"));
    }
  }
  const auto timestamp = metadata::readEmbeddedTimestamp(sealed);
  const QString thumbDir = path::join(album, thumb::kThumbDir);
  const QString sealedThumb = thumb::thumbPath(sealed, thumbDir), plainThumb = thumb::thumbPath(plain, thumbDir);
  if (!(fastVerified && verified->thumbRestored) && isFile(sealedThumb) && vault::isEncryptedFile(sealedThumb)) {
    TempFile temporary(thumbDir, thumb::kTempPrefix, QStringLiteral(".webp"));
    temporary.write(vault::decryptAll(keys, sealedThumb, 64 << 20));
    temporary.persist(plainThumb);
  }
  if (timestamp) {
    metadata::writeEmbeddedTimestamp(plain, *timestamp);
#ifdef Q_OS_WIN
    if (meta.mtimeNs) vault::setModificationTime(plain, meta.mtimeNs);
#endif
  }
  metadata::ensureDatabase(album);
  const QString knownHash = meta.sha256.isEmpty() ? QString() : toHex(meta.sha256);
  const FileMetaEntry entry = album_db::renameRowInPlace(databaseOf(album), id, name, [&](FileMetaEntry &row) {
    row.vaultName.reset();
    refreshRevisions(row, plain, thumbDir, knownHash);
  });
  try {
    catalog::forget(album, {id});
    catalog::publish(album, name, entry);
  } catch (const Error &) {
  }
  source.remove([&] {
    if (!sameObject(view->directory(album)->info(name), openedFileInfo(*restored))) fail(QStringLiteral("Restored destination changed; preserving the ciphertext"));
  }, !batchSync);
  view->checkpoint(QStringLiteral("after_decrypt_source_removal"), plain);
  for (const QString &stale : thumb::deletedThumbnailPaths(id, thumbDir)) removeFileIfExists(stale);
}

bool decryptOne(const vault::Keys &keys, const QString &album, const QString &albumId, const QString &id,
                const FileInfo &admitted, std::map<QString, QSet<QString>> &reservedByAlbum) {
  const QString sealed = path::join(album, id);
  auto *view = FileAccess::current(album);
  view->checkpoint(QStringLiteral("before_source_open"), sealed);
  // Externally deleted between discovery and claim: nothing left to decrypt.
  if (!view->directory(album)->info(id).exists) return false;
  auto input = view->pin(sealed);
  const FileInfo sourceInfo = openedFileInfo(*input);
  if (!sameObject(sourceInfo, admitted)) fail(QStringLiteral("Encrypted original changed after discovery"));
  const vault::FileMeta meta = vault::readMeta(keys, sealed);
  if (!validFileName(meta.name)) fail(QStringLiteral("Invalid original name in %1").arg(sealed));
  QString name;
  {
    std::lock_guard lock(reservedMutex);
    QSet<QString> &reserved = reservedByAlbum[albumId];
    name = uniqueName(album, meta.name, reserved);
    reserved.insert(name);
  }
  // Decrypted into an isolated private staging folder, verified by AEAD + SHA-256 + flushed size, then published
  // atomically before finishDecrypted restores attributes/metadata and deletes the .r237 source.
  const QString plain = path::join(album, name);
  const vault::DecryptedFile decrypted = vault::decryptToFileVerified(keys, sealed, plain);
  // Restore xattrs and preview before acquiring the global move lock so parallel workers don't serialize on I/O/crypto.
  bool xattrsRestored = true;
  for (auto it = decrypted.meta.xattrs.constBegin(); it != decrypted.meta.xattrs.constEnd(); ++it) {
    const QByteArray value = QByteArray::fromBase64(it.value().toString().toLatin1());
    xattr::set(plain, it.key().toUtf8().constData(), value);
    if (xattr::get(plain, it.key().toUtf8().constData()).value != std::optional<QByteArray>(value))
      fail(QStringLiteral("Cannot verify restored attribute; ciphertext retained"));
  }
  const FileInfo destInfo = decrypted.meta.xattrs.isEmpty() ? decrypted.info : lstat(plain);
  bool thumbRestored = false;
  const QString thumbDir = path::join(album, thumb::kThumbDir);
  const QString sealedThumb = thumb::thumbPath(sealed, thumbDir), plainThumb = thumb::thumbPath(plain, thumbDir);
  if (isFile(sealedThumb) && vault::isEncryptedFile(sealedThumb)) {
    try {
      TempFile temporary(thumbDir, thumb::kTempPrefix, QStringLiteral(".webp"));
      temporary.write(vault::decryptAll(keys, sealedThumb, 64 << 20));
      temporary.persist(plainThumb);
      thumbRestored = true;
    } catch (const std::exception &) {
    }
  }
  finishDecrypted(keys, album, id, name, VerifiedDecryption{decrypted.meta, sourceInfo, destInfo, xattrsRestored, thumbRestored}, true);
  return true;
}

std::optional<PassEnd> runDecryption(const QString &root) {
  const auto keys = vault::keysFor(root);
  if (!keys) fail(QStringLiteral("This library is locked"));
  FileAccess access(FileAccess::snapshot(keys->filesystem));
  auto passLease = FileLock::tryAcquireIn(*access.directory(root), QStringLiteral(".room237-vault-setup.lock"));
  if (!passLease) fail(QStringLiteral("Another Room237 is converting this root"));
  preload::dropPreloadForPath(root);
  directory_move::recover(root);
  updateVault(root, keys->id, [](vault::VaultFile &current) { current.state = QStringLiteral("decrypting"); });
  const QStringList albums = albumsOf(root);
  QStringList recovery;
  // Interrupted deletions and moves put their files back first, so none stays sealed in their staging.
  for (const QString &album : albums) {
    try {
      media_delete::recoverAlbum(album);
      media_move::recoverAlbum(album);
    } catch (const std::exception &error) {
      recovery << QString::fromUtf8(error.what());
    }
    recovery += recoverAlbum(*keys, album, false);
  }
  using DecryptItem = std::tuple<QString, QString, FileInfo, QString>;
  std::vector<std::vector<DecryptItem>> buckets;
  buckets.reserve(size_t(albums.size()));
  for (const QString &album : albums) {
    auto admitted = access.directory(album);
    std::vector<DecryptItem> bucket;
    for (const DirEntry &entry : admitted->entries())
      if (entry.isFile && constants::isEncryptedName(entry.name)) bucket.emplace_back(album, entry.name, admitted->info(entry.name), admitted->identity());
    if (!bucket.empty()) buckets.push_back(std::move(bucket));
  }
  const std::vector<DecryptItem> work = interleaveBuckets(buckets);
  std::atomic<int> done = 0;
  const int totalWork = int(work.size());
  emitProgress(root, QStringLiteral("decrypting"), 0, totalWork);
  std::mutex errorMutex, progressMutex;
  auto lastEmit = std::chrono::steady_clock::now();
  QString lastError = recovery.isEmpty() ? QString() : recovery.last();
  std::map<QString, QSet<QString>> reservedByAlbum;
  const auto filesystem = FileAccess::capture();
  forEachParallel(work.size(), [&](size_t i) {
    FileAccess worker(filesystem);
    const auto &[album, id, admitted, albumId] = work[i];
    try {
      auto rootTree = album_tree::read({root});
      if (const auto current = worker.locateDirectory(album, albumId)) {
        auto tree = album_tree::read({*current});
        decryptOne(*keys, *current, albumId, id, admitted, reservedByAlbum);
      }
    } catch (const std::exception &error) {
      std::lock_guard lock(errorMutex);
      lastError = QString::fromUtf8(error.what());
      qWarning("Cannot decrypt %s: %s", qUtf8Printable(path::join(album, id)), error.what());
    }
    const int currentDone = ++done;
    bool shouldEmit = currentDone == totalWork;
    if (!shouldEmit) {
      std::lock_guard plock(progressMutex);
      const auto now = std::chrono::steady_clock::now();
      if (now - lastEmit >= std::chrono::milliseconds(50)) {
        lastEmit = now;
        shouldEmit = true;
      }
    }
    if (shouldEmit) emitProgress(root, QStringLiteral("decrypting"), currentDone, totalWork);
  }, [&] { return !shuttingDown.load() && vault::keysFor(root) != nullptr; });
  for (const QString &album : albums) {
    try {
      access.directory(album)->sync();
    } catch (const std::exception &) {
    }
  }
  if (shuttingDown.load()) return std::nullopt;
  if (!vault::keysFor(root)) fail(QStringLiteral("This library is locked"));
  FileAccess finishing(FileAccess::snapshot(filesystem));
  const auto currentAlbums = albumsOf(root);
  for (const QString &album : currentAlbums)
    if (const QStringList problems = recoverAlbum(*keys, album, false); !problems.isEmpty()) lastError = problems.last();
  auto finishingTree = album_tree::write(root);
  FileAccess stable(FileAccess::snapshot(filesystem));
  const auto stableAlbums = albumsOf(root);
  // Only sealed files keep the vault: with none left anywhere every photo is plain again and nothing needs the keys,
  // whatever went wrong on the way. While one is left, the vault stays with its keys and the next attempt continues.
  const auto [leftovers, sealed] = decryptLeftovers(*keys, root, stableAlbums);
  if (!sealed.isEmpty()) {
    const QString reason = !leftovers.isEmpty() ? leftovers.last() : !lastError.isEmpty() ? lastError : QStringLiteral("%1 changed during decryption").arg(QDir(root).relativeFilePath(sealed.first()));
    return PassEnd{QStringLiteral("incomplete"), done.load(), int(work.size()),
                   QStringLiteral("%1 encrypted files remain (%2); encrypted originals and keys are retained. Retry removal of encryption.").arg(sealed.size()).arg(reason)};
  }
  if (!lastError.isEmpty()) qWarning("Encryption removed; on the way: %s", qUtf8Printable(lastError));
  for (const QString &album : stableAlbums)
    if (exists(databaseOf(album))) {
      auto [moving, guard] = metadata::lockMetadataForMoveWithTree({album}, *finishingTree);
      album_db::reseal(databaseOf(album), false);
    }
  {
    std::lock_guard lock(vaultFileMutex);
    const vault::VaultFile last = loadVault(root);
    if (last.id != keys->id) fail(QStringLiteral("Vault identity changed during removal; preserving its file"));
    // The vault file goes first: kept with its factors forgotten, it would ask for credentials that no longer exist.
    removeFile(path::join(root, vault::kVaultFile));
    for (const vault::Slot &slot : last.keySlots) {
      try {
        factors::forget(slot.kind, slot.params);
      } catch (const std::exception &error) {
        qWarning("Cannot forget the %s factor: %s", qUtf8Printable(slot.kind), error.what());
      }
    }
  }
  vault::forgetRoots();
  duplicates::releaseMemory(root);
  catalog::releaseMemory(root);
  vault::lock(root);
  {
    std::lock_guard lock(passwordsMutex);
    passwords.erase(rootKey(root));
  }
  return PassEnd{QStringLiteral("decrypted"), done.load(), int(work.size())};
}

void dropKeys(const QString &root) {
  preload::dropPreloadForPath(root);
  duplicates::releaseMemory(root);
  catalog::releaseMemory(root);
  vault::lock(root);
}
// Starts a pass, or queues one behind the running pass. Returns the number of the last report: the end of this pass is
// reported under a greater one. Empty when nothing was scheduled.
std::optional<int> inBackground(const QString &rootRaw, PassKind kind, bool rejectWhenLocking = false) {
  const QString root = path::trimmed(rootRaw);
  const QString key = rootKey(root);
  int report;
  {
    std::lock_guard lock(passMutex);
    // A root whose keys are being dropped runs nothing more; the unlock that follows starts its pass.
    if (rejectWhenLocking && (lockAfterPass.contains(key) || dropping.contains(key))) fail(QStringLiteral("This library is locked"));
    if (shuttingDown.load() || dropping.contains(key)) return std::nullopt;
    report = reports[key];
    if (auto it = running.find(key); it != running.end()) {
      // Never let a follow-up encryption (e.g. file arrival) overwrite or queue behind an active/queued decryption.
      if (kind == PassKind::Encrypt &&
          (it->second == PassKind::Decrypt || (again.count(key) > 0 && again[key] == PassKind::Decrypt))) {
        return std::nullopt;
      }
      again[key] = kind;
      return report;
    }
    running.emplace(key, kind);
  }
  std::thread([root, key, kind]() mutable {
    setLowPriorityCurrentThread();
    for (;;) {
      std::optional<PassEnd> end;
      try {
        end = kind == PassKind::Decrypt ? runDecryption(root) : runEncryption(root);
      } catch (const std::exception &error) {
        if (!shuttingDown.load()) {
          qWarning("Vault pass incomplete: %s", error.what());
          end = PassEnd{QStringLiteral("incomplete"), 0, 0, QString::fromUtf8(error.what())};
        }
      }
      const auto followUp = [&] {
        auto nextIt = again.find(key);
        if (shuttingDown.load() || nextIt == again.end() || !vault::keysFor(root)) return false;
        kind = nextIt->second;
        again.erase(nextIt);
        running[key] = kind;
        return true;
      };
      int report = 0;
      {
        std::lock_guard lock(passMutex);
        if (followUp()) continue;
        if (end && !shuttingDown.load()) report = ++reports[key];
      }
      if (report > 0) emitProgress(root, end->phase, end->done, end->total, end->error, report);
      bool shouldDrop = false;
      {
        std::lock_guard lock(passMutex);
        if (followUp()) continue;
        again.erase(key);
        const auto copying = arriving.find(key);
        shouldDrop = lockAfterPass.contains(key) && (copying == arriving.end() || copying->second <= 0);
        if (shouldDrop) lockAfterPass.remove(key);
        if (!shouldDrop) {
          running.erase(key);
          passDoneCv.notify_all();
          return;
        }
        dropping.insert(key);
      }
      dropKeys(root);
      {
        std::lock_guard lock(passMutex);
        lockAfterPass.remove(key);
        again.erase(key);
        dropping.remove(key);
        running.erase(key);
        passDoneCv.notify_all();
      }
      return;
    }
  }).detach();
  return report;
}

vault::Secret factorSecret(const vault::VaultFile &file, const QString &kind, const QString &reason, const QString &pin, const QString &recoveryKey) {
  if (kind == QLatin1String("recovery")) {
    auto key = vault::parseRecoveryKey(recoveryKey);
    if (!key) fail(QStringLiteral("This recovery key is mistyped"));
    return *key;
  }
  const auto slots = slotsFor(file, kind);
  if (slots.empty()) fail(QStringLiteral("This second factor is not set up for this library"));
  QString first;
  for (const vault::Slot *slot : slots) {
    try {
      return factors::secret(kind, slot->params, reason, pin);
    } catch (const Error &error) {
      if (promptAnswered(error.message())) throw;
      if (first.isEmpty()) first = error.message();
    }
  }
  fail(first);
}

QJsonObject finishUnlock(const QString &rootRaw, const vault::VaultFile &file, const vault::Secret &p, const QString &kind, const vault::Secret &s) {
  const QString root = path::trimmed(rootRaw);
  const QString key = rootKey(root);
  auto master = tryOpen(file, p, kind, s);
  if (!master) fail(QStringLiteral("Wrong password"));
  {
    // A pass ending now with a deferred lock either has dropped the keys already or, its lock cancelled here, keeps them.
    std::unique_lock lock(passMutex);
    passDoneCv.wait(lock, [&] { return !dropping.contains(key); });
    lockAfterPass.remove(key);
  }
  vault::unlock(root, keysFrom(*master, file.id));
  {
    std::lock_guard lock(passwordsMutex);
    passwords[key] = p;
  }
  // Leftovers of a crash, and files copied in while the root was locked, are encrypted or resumed now.
  inBackground(root, file.state == QLatin1String("decrypting") ? PassKind::Decrypt : PassKind::Encrypt);
  return {{QStringLiteral("decoy"), false}};
}
}  // namespace

QJsonObject status(const QString &rootRaw) {
  const QString root = path::trimmed(rootRaw);
  const QString key = rootKey(root);
  std::optional<vault::VaultFile> file;
  try {
    file = vault::VaultFile::load(root);
  } catch (const Error &error) {
    return {{QStringLiteral("vault"), true}, {QStringLiteral("locked"), true}, {QStringLiteral("error"), error.message()}};
  }
  // A folder inside an encrypted root opened as a root of its own shows nothing.
  if (!file) return {{QStringLiteral("vault"), false}, {QStringLiteral("nested"), vault::isVaultPath(root)}};
  QJsonArray kinds, pinKinds;
  for (const vault::Slot &slot : file->keySlots) {
    // Several computers may hold a slot of the same kind; the unlock screen offers the kind once.
    if (slot.kind == QLatin1String("recovery") || kinds.contains(slot.kind)) continue;
    kinds.append(slot.kind);
    if (slot.kind == QLatin1String("tpm2") || slot.params.value(QLatin1String("pin")).toBool()) pinKinds.append(slot.kind);
  }
  bool resumable;
  {
    std::lock_guard lock(passwordsMutex);
    resumable = passwords.count(key) > 0;
  }
  bool locked, passActive;
  {
    std::lock_guard lock(passMutex);
    locked = !vault::keysFor(root) || lockAfterPass.contains(key) || dropping.contains(key);
    passActive = running.count(key) > 0;
  }
  return {{QStringLiteral("vault"), true}, {QStringLiteral("locked"), locked}, {QStringLiteral("state"), file->state}, {QStringLiteral("factors"), kinds}, {QStringLiteral("pinFactors"), pinKinds}, {QStringLiteral("resumable"), resumable}, {QStringLiteral("passActive"), passActive}};
}

bool backgroundPassActive(const QString &root) {
  std::lock_guard lock(passMutex);
  return running.count(rootKey(root)) > 0;
}

bool anyBackgroundPassActive() {
  std::lock_guard lock(passMutex);
  return !running.empty();
}

QJsonObject factors() {
  QJsonArray out;
  for (const auto &item : factors::available()) out.append(QJsonObject{{QStringLiteral("kind"), item.kind}, {QStringLiteral("available"), item.available}, {QStringLiteral("system"), item.system}, {QStringLiteral("detail"), item.detail}});
  return {{QStringLiteral("factors"), out}};
}

QJsonObject setup(const QString &root, const QString &password, const QStringList &factorKinds, const QString &decoyPassword, const QString &reason, const QString &pin) {
  if (!isDir(root)) fail(QStringLiteral("%1 is not a directory").arg(root));
  FileAccess setupAccess({root}, true);
  auto setupLease = FileLock::tryAcquireIn(*setupAccess.directory(root), QStringLiteral(".room237-vault-setup.lock"));
  if (!setupLease) fail(QStringLiteral("This root is being initialized"));
  vault::forgetRoots();
  if (vault::isVaultPath(root)) fail(QStringLiteral("This root is already inside an encrypted library"));
  for (const QString &album : album::walkAlbumPaths(root))
    if (entryExists(path::join(album, vault::kVaultFile))) fail(QStringLiteral("Initialize each root separately; nested vault found"));
  if (vault::VaultFile::load(root)) fail(QStringLiteral("This root is already encrypted"));
  preload::dropPreloadForPath(root);
  for (const QString &album : albumsOf(root)) {
    media_delete::recoverAlbum(album);
    media_move::recoverAlbum(album);
  }
  if (password.size() < 8) fail(QStringLiteral("The password is too short"));
  if (factorKinds.isEmpty()) fail(QStringLiteral("Choose a second factor"));
  if (!decoyPassword.isEmpty() && decoyPassword == password) fail(QStringLiteral("The decoy password must differ from the password"));
  vault::VaultFile file;
  file.id = toHex(vault::randomBytes(16));
  file.salt = vault::randomBytes(32);
  file.memoryKiB = kMemoryKiB;
  file.passes = kPasses;
  const vault::Secret master(vault::randomBytes(32));
  const vault::Secret pw(password.toUtf8());
  const vault::Secret p = vault::argon2id(pw.bytes(), file.salt, file.memoryKiB, file.passes);
  for (const QString &kind : factorKinds) {
    factors::Enrollment enrolled = factors::enroll(kind, reason, pin);
    if (const QString tag = deviceBound(kind) ? deviceTag(file.id) : QString(); !tag.isEmpty()) enrolled.params.insert(kDeviceParam, tag);
    file.keySlots.push_back({kind, enrolled.params, vault::seal(vault::slotKey(p, kind, enrolled.secret), master.bytes(), file.id.toUtf8())});
  }
  const QString recovery = vault::newRecoveryKey();
  file.keySlots.push_back({QStringLiteral("recovery"), {}, vault::seal(vault::slotKey(p, QStringLiteral("recovery"), *vault::parseRecoveryKey(recovery)), master.bytes(), file.id.toUtf8())});
  // The decoy slot always holds 32 bytes, so the file does not tell whether a decoy password exists.
  if (decoyPassword.isEmpty()) {
    file.decoyTag = vault::randomBytes(32);
  } else {
    const vault::Secret decoyPw(decoyPassword.toUtf8());
    file.decoyTag = vault::decoyTag(vault::argon2id(decoyPw.bytes(), file.salt, file.memoryKiB, file.passes));
  }
  file.state = QStringLiteral("encrypting");
  duplicates::releaseMemory(root);
  catalog::releaseMemory(root);
  TempFile publication(root, QStringLiteral(".room237-vault-init-"));
  publication.write(QJsonDocument(file.toJson()).toJson(QJsonDocument::Indented));
  publication.sync();
  publication.persistNoClobber(path::join(root, vault::kVaultFile));
  vault::forgetRoots();
  vault::unlock(root, keysFrom(master, file.id));
  {
    std::lock_guard lock(passwordsMutex);
    passwords[rootKey(root)] = p;
  }
  preload::dropPreloadForPath(root);
  setupLease.reset();
  const auto report = inBackground(root, PassKind::Encrypt);
  return {{QStringLiteral("recoveryKey"), recovery}, {QStringLiteral("report"), report.value_or(0)}};
}

QJsonObject unlock(const QString &root, const QString &password, const QString &kind, const QString &reason, const QString &pin, const QString &recoveryKey) {
  const vault::VaultFile file = loadVault(root);
  const vault::Secret pw(password.toUtf8());
  const vault::Secret p = vault::argon2id(pw.bytes(), file.salt, file.memoryKiB, file.passes);
  const bool decoy = !file.decoyTag.isEmpty() && vault::constantTimeEqual(vault::decoyTag(p), file.decoyTag);
  // The second factor is asked for either way, so the decoy password is indistinguishable at the screen.
  const vault::Secret s = factorSecret(file, kind, reason, pin, recoveryKey);
  if (decoy) return {{QStringLiteral("decoy"), true}};
  return finishUnlock(root, file, p, kind, s);
}

QJsonObject resume(const QString &root, const QString &kind, const QString &reason, const QString &pin) {
  const vault::VaultFile file = loadVault(root);
  vault::Secret p;
  {
    std::lock_guard lock(passwordsMutex);
    auto it = passwords.find(rootKey(root));
    if (it == passwords.end()) fail(QStringLiteral("Enter the password"));
    p = it->second;
  }
  const vault::Secret s = factorSecret(file, kind, reason, pin, {});
  return finishUnlock(root, file, p, kind, s);
}

void lock(const QString &rootRaw) {
  const QString root = path::trimmed(rootRaw);
  const QString key = rootKey(root);
  bool active = false;
  {
    std::lock_guard guard(passMutex);
    if (dropping.contains(key)) return;
    if (running.count(key) > 0 || arriving[key] > 0) {
      lockAfterPass.insert(key);
      active = true;
    } else {
      dropping.insert(key);
    }
  }
  if (active) {
    preload::dropPreloadForPath(root);
    duplicates::releaseMemory(root);
    catalog::releaseMemory(root);
    return;
  }
  dropKeys(root);
  std::lock_guard guard(passMutex);
  dropping.remove(key);
  passDoneCv.notify_all();
}

void lockAll() {
  QStringList roots;
  {
    std::lock_guard lock(passwordsMutex);
    for (const auto &[root, p] : passwords) roots << root;
  }
  bool anyActive = false;
  {
    std::lock_guard guard(passMutex);
    for (const auto &[root, kind] : running) {
      if (!roots.contains(root)) roots << root;
      anyActive = true;
    }
    for (const auto &[root, count] : arriving) anyActive |= count > 0;
  }
  for (const QString &root : roots) lock(root);
  if (!anyActive) vault::lockAll();
}

void shutdown() {
  shuttingDown = true;
  bool drained = false;
  {
    std::unique_lock lock(passMutex);
    again.clear();
    lockAfterPass.clear();
    drained = passDoneCv.wait_for(lock, std::chrono::seconds(10), [] { return running.empty(); });
  }
  duplicates::releaseMemory({});
  catalog::releaseMemory({});
  vault::lockAll();
  {
    std::lock_guard lock(passwordsMutex);
    passwords.clear();
  }
  if (drained) shuttingDown = false;
}

std::optional<int> encrypt(const QString &root) {
  if (!vault::keysFor(root)) fail(QStringLiteral("This library is locked"));
  return inBackground(root, PassKind::Encrypt);
}

std::optional<int> decrypt(const QString &root) {
  if (!vault::keysFor(root)) fail(QStringLiteral("This library is locked"));
  return inBackground(root, PassKind::Decrypt, true);
}

bool beginArrivals(const QString &rootRaw) {
  const QString root = path::trimmed(rootRaw);
  const QString key = rootKey(root);
  std::lock_guard lock(passMutex);
  if (!vault::keysFor(root) || lockAfterPass.contains(key) || dropping.contains(key)) return false;
  arriving[key]++;
  return true;
}

void markPublished(const QStringList &files) {
  std::lock_guard lock(publishedMutex);
  // Names a pass sealed without asking stay behind; the set only saves waiting, so it may forget them.
  if (published.size() > 100000) published.clear();
  for (const QString &file : files) published.insert(file);
}

void endArrivals(const QString &rootRaw) {
  const QString root = path::trimmed(rootRaw);
  const QString key = rootKey(root);
  bool drop = false;
  {
    std::lock_guard lock(passMutex);
    if (--arriving[key] > 0) return;
    arriving.erase(key);
    // A lock that waited only for this import: no pass took the keys over (encryptArrivals ran before this).
    drop = lockAfterPass.contains(key) && running.count(key) == 0;
    if (drop) {
      lockAfterPass.remove(key);
      dropping.insert(key);
    }
  }
  if (!drop) return;
  dropKeys(root);
  std::lock_guard lock(passMutex);
  dropping.remove(key);
  passDoneCv.notify_all();
}

void expectArrivals(const QString &rootRaw) {
  const QString key = rootKey(rootRaw);
  std::lock_guard lock(passMutex);
  const auto it = running.find(key);
  if (shuttingDown.load() || it == running.end() || it->second == PassKind::Decrypt || dropping.contains(key)) return;
  if (const auto queued = again.find(key); queued != again.end() && queued->second == PassKind::Decrypt) return;
  again[key] = PassKind::Encrypt;
}

void addFactor(const QString &root, const QString &kind, const QString &reason, const QString &pin) {
  const auto keys = vault::keysFor(root);
  if (!keys) fail(QStringLiteral("This library is locked"));
  loadVault(root);
  vault::Secret p;
  {
    std::lock_guard lock(passwordsMutex);
    auto it = passwords.find(rootKey(root));
    if (it == passwords.end()) fail(QStringLiteral("Enter the password"));
    p = it->second;
  }
  factors::Enrollment enrolled = factors::enroll(kind, reason, pin);
  const QString tag = deviceBound(kind) ? deviceTag(keys->id) : QString();
  if (!tag.isEmpty()) enrolled.params.insert(kDeviceParam, tag);
  std::vector<vault::Slot> replaced;
  updateVault(root, keys->id, [&](vault::VaultFile &file) {
    // The slot being replaced belonged to a key that no longer works here (new fingerprints, a reset TPM). A key in
    // this computer replaces only this computer's slot: other computers' and untagged ones of earlier releases may
    // still work where they were made. A security key moves between computers; its new slot replaces the old one.
    std::vector<vault::Slot> kept;
    for (const vault::Slot &slot : file.keySlots) {
      if (slot.kind == kind && (!deviceBound(kind) || tagOf(slot) == tag)) replaced.push_back(slot);
      else kept.push_back(slot);
    }
    kept.push_back({kind, enrolled.params, vault::seal(vault::slotKey(p, kind, enrolled.secret), keys->master.bytes(), file.id.toUtf8())});
    file.keySlots = kept;
  });
  for (const vault::Slot &slot : replaced) {
    try {
      factors::forget(slot.kind, slot.params);
    } catch (const std::exception &error) {
      qWarning("Cannot forget the replaced %s factor: %s", qUtf8Printable(slot.kind), error.what());
    }
  }
}

bool verifyPassword(const QString &root, const QString &password) {
  const vault::VaultFile file = loadVault(root);
  const vault::Secret pw(password.toUtf8());
  const vault::Secret p = vault::argon2id(pw.bytes(), file.salt, file.memoryKiB, file.passes);
  std::lock_guard lock(passwordsMutex);
  auto it = passwords.find(rootKey(root));
  return it != passwords.end() && vault::constantTimeEqual(it->second.bytes(), p.bytes());
}

}  // namespace core::vault_ops
