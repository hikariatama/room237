#include "vault.h"
#include "file_access.h"

#include "json.h"
#include "util.h"
#include "xattr.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <monocypher.h>
#include <mutex>
#include <shared_mutex>

#ifndef Q_OS_WIN
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <io.h>
#include <windows.h>
#endif

namespace core::vault {

namespace {
constexpr quint32 kChunkSize = 64 * 1024;
constexpr qint64 kSaltOffset = 16, kSaltSize = 32;
constexpr qint64 kMetaOffset = 48, kMetaSlot = 4096, kMetaCipher = kMetaSlot - 4 - 24 - 16;
constexpr qint64 kDataOffset = kMetaOffset + 2 * kMetaSlot;
const char kBase32[] = "abcdefghijklmnopqrstuvwxyz234567";

const uint8_t *u8(const QByteArray &bytes) { return reinterpret_cast<const uint8_t *>(bytes.constData()); }
uint8_t *u8(QByteArray &bytes) { return reinterpret_cast<uint8_t *>(bytes.data()); }

QString base32(const QByteArray &bytes, bool upper) {
  QString out;
  quint32 buffer = 0;
  int bits = 0;
  for (char c : bytes) {
    buffer = (buffer << 8) | uchar(c);
    bits += 8;
    while (bits >= 5) {
      out += QLatin1Char(kBase32[(buffer >> (bits - 5)) & 31]);
      bits -= 5;
    }
  }
  if (bits > 0) out += QLatin1Char(kBase32[(buffer << (5 - bits)) & 31]);
  return upper ? out.toUpper() : out;
}
std::optional<QByteArray> unbase32(const QString &text) {
  QByteArray out;
  quint32 buffer = 0;
  int bits = 0;
  for (QChar c : text.toLower()) {
    const char *at = strchr(kBase32, c.toLatin1());
    if (!c.toLatin1() || !at) return std::nullopt;
    buffer = (buffer << 5) | quint32(at - kBase32);
    bits += 5;
    if (bits >= 8) {
      out += char((buffer >> (bits - 8)) & 0xff);
      bits -= 8;
    }
  }
  return out;
}

void le32(QByteArray &out, qint64 at, quint32 value) {
  for (int i = 0; i < 4; ++i) out[at + i] = char((value >> (8 * i)) & 0xff);
}
quint32 readLe32(const QByteArray &in, qint64 at) {
  quint32 value = 0;
  for (int i = 0; i < 4; ++i) value |= quint32(uchar(in[at + i])) << (8 * i);
  return value;
}

void fillChunkNonce(uint8_t out[24], quint64 index, bool last) {
  memset(out, 0, 24);
  for (int i = 0; i < 8; ++i) out[i] = uint8_t((index >> (8 * i)) & 0xff);
  out[8] = last ? 1 : 0;
}

Secret fileKey(const Keys &keys, const QByteArray &salt) { return derive(keys.master, QByteArrayLiteral("room237 file v1") + salt); }

QByteArray metaPlain(const FileMeta &meta) {
  QJsonObject o{{QStringLiteral("name"), meta.name}, {QStringLiteral("mtimeNs"), QString::number(meta.mtimeNs)}, {QStringLiteral("size"), QString::number(meta.size)}, {QStringLiteral("sha256"), QString::fromLatin1(meta.sha256.toHex())}};
  if (meta.birthSec) o.insert(QStringLiteral("birth"), QString::number(*meta.birthSec));
  if (!meta.xattrs.isEmpty()) o.insert(QStringLiteral("xattrs"), meta.xattrs);
  QByteArray text = QJsonDocument(o).toJson(QJsonDocument::Compact);
  if (text.size() > kMetaCipher) fail(QStringLiteral("File attributes are too large to encrypt without loss; original retained"));
  return text + QByteArray(kMetaCipher - text.size(), ' ');
}
FileMeta parseMeta(const QByteArray &plain) {
  const QJsonObject o = QJsonDocument::fromJson(plain.trimmed()).object();
  FileMeta meta;
  meta.name = o.value(QLatin1String("name")).toString();
  meta.mtimeNs = o.value(QLatin1String("mtimeNs")).toString().toLongLong();
  meta.size = o.value(QLatin1String("size")).toString().toULongLong();
  meta.sha256 = QByteArray::fromHex(o.value(QLatin1String("sha256")).toString().toLatin1());
  if (o.contains(QLatin1String("birth"))) meta.birthSec = o.value(QLatin1String("birth")).toString().toLongLong();
  meta.xattrs = o.value(QLatin1String("xattrs")).toObject();
  return meta;
}

QByteArray sealMetaSlot(const Secret &key, const QByteArray &salt, quint32 generation, const FileMeta &meta) {
  QByteArray slot(kMetaSlot, '\0');
  le32(slot, 0, generation);
  const QByteArray nonce = randomBytes(24);
  memcpy(slot.data() + 4, nonce.constData(), 24);
  QByteArray ad = salt;
  ad.append(slot.left(4));
  const QByteArray plain = metaPlain(meta);
  QByteArray cipher(plain.size(), '\0');
  uint8_t mac[16];
  crypto_aead_lock(u8(cipher), mac, u8(key.bytes()), u8(nonce), u8(ad), size_t(ad.size()), u8(plain), size_t(plain.size()));
  memcpy(slot.data() + 28, mac, 16);
  memcpy(slot.data() + 44, cipher.constData(), size_t(cipher.size()));
  return slot;
}
std::optional<std::pair<quint32, FileMeta>> openMetaSlot(const Secret &key, const QByteArray &salt, const QByteArray &slot) {
  if (slot.size() != kMetaSlot) return std::nullopt;
  const quint32 generation = readLe32(slot, 0);
  if (generation == 0) return std::nullopt;
  QByteArray ad = salt;
  ad.append(slot.left(4));
  QByteArray plain(kMetaCipher, '\0');
  if (crypto_aead_unlock(u8(plain), reinterpret_cast<const uint8_t *>(slot.constData() + 28), u8(key.bytes()), reinterpret_cast<const uint8_t *>(slot.constData() + 4), u8(ad), size_t(ad.size()),
                         reinterpret_cast<const uint8_t *>(slot.constData() + 44), size_t(kMetaCipher)) != 0)
    return std::nullopt;
  return std::make_pair(generation, parseMeta(plain));
}

struct Header {
  QByteArray salt;
  quint32 chunkSize = kChunkSize;
  quint32 generation = 0;
  FileMeta meta;
  int activeSlot = 0;
};
Header readHeader(const Keys &keys, QFile &file) {
  file.seek(0);
  const QByteArray head = file.read(kDataOffset);
  if (head.size() != kDataOffset || memcmp(head.constData(), kMagic, 8) != 0) fail(QStringLiteral("Not an encrypted Room237 file"));
  if (uchar(head[8]) != 1) fail(QStringLiteral("Unsupported encrypted file version"));
  Header header;
  header.chunkSize = readLe32(head, 12);
  if (header.chunkSize == 0 || header.chunkSize > (16u << 20)) fail(QStringLiteral("Invalid encrypted file"));
  header.salt = head.mid(kSaltOffset, kSaltSize);
  const Secret key = derive(fileKey(keys, header.salt), QByteArrayLiteral("meta"));
  const auto a = openMetaSlot(key, header.salt, head.mid(kMetaOffset, kMetaSlot));
  const auto b = openMetaSlot(key, header.salt, head.mid(kMetaOffset + kMetaSlot, kMetaSlot));
  if (!a && !b) fail(QStringLiteral("Encrypted file belongs to another key or is damaged"));
  const bool useB = b && (!a || b->first > a->first);
  header.generation = useB ? b->first : a->first;
  header.meta = useB ? b->second : a->second;
  header.activeSlot = useB ? 1 : 0;
  return header;
}

#ifndef Q_OS_WIN
timespec nsToTimespec(qint64 ns) {
  qint64 sec = ns / 1000000000LL;
  qint64 rem = ns % 1000000000LL;
  if (rem < 0) {
    --sec;
    rem += 1000000000LL;
  }
  return {time_t(sec), long(rem)};
}
#endif

void setOpenedMtime(QFile &file, qint64 mtimeNs) {
#ifndef Q_OS_WIN
  timespec times[2]{{0, UTIME_OMIT}, nsToTimespec(mtimeNs)};
  if (futimens(file.handle(), times) != 0) fail(QStringLiteral("Cannot restore admitted file modification time"));
#else
  // Preserve full 100-ns NTFS precision via SetFileTime (QFile::setFileTime truncates to milliseconds).
  const int64_t ticks = (mtimeNs / 100) + 116444736000000000LL;
  FILETIME ft{};
  ft.dwLowDateTime = DWORD(uint64_t(ticks) & 0xffffffffULL);
  ft.dwHighDateTime = DWORD(uint64_t(ticks) >> 32);
  const HANDLE handle = HANDLE(_get_osfhandle(file.handle()));
  if (handle == INVALID_HANDLE_VALUE || !SetFileTime(handle, nullptr, nullptr, &ft))
    fail(QStringLiteral("Cannot restore admitted file modification time"));
#endif
}
std::unique_ptr<FileAccess> mutationAccess(const Keys &keys, const QString &target) {
  if (!keys.filesystem || FileAccess::current(target) || !path::startsWith(target, keys.root)) return {};
  return std::make_unique<FileAccess>(FileAccess::snapshot(keys.filesystem));
}
void setMtime(const QString &p, qint64 mtimeNs) {
  if (auto *view = FileAccess::current(p)) {
#ifdef Q_OS_WIN
    auto file = view->open(p, QIODevice::ReadWrite | QIODevice::ExistingOnly);
#else
    auto file = view->open(p, QIODevice::ReadOnly);
#endif
    setOpenedMtime(*file, mtimeNs);
    return;
  }
#ifndef Q_OS_WIN
  struct timespec times[2]{{0, UTIME_OMIT}, nsToTimespec(mtimeNs)};
  if (utimensat(AT_FDCWD, QFile::encodeName(p).constData(), times, 0) != 0) fail(QStringLiteral("Cannot restore file modification time"));
#else
  QFile file(p);
  if (!openFile(file, p, QIODevice::ReadWrite | QIODevice::ExistingOnly)) fail(file.errorString());
  setOpenedMtime(file, mtimeNs);
#endif
}

FileMeta writeStream(const Keys &keys, QIODevice &input, quint64 size, const QString &target, FileMeta meta, bool hashInput, bool replace = false, bool durable = true) {
  TempFile temporary(path::parent(target), QStringLiteral(".room237-vault-tmp-encrypt-") + sha256Hex(path::fileName(target).toUtf8()) + QLatin1Char('-'));
  QFile out(temporary.path());
  if (!openFile(out, temporary.path(), QIODevice::WriteOnly | QIODevice::Truncate)) fail(out.errorString());
  const QByteArray salt = randomBytes(int(kSaltSize));
  const Secret key = fileKey(keys, salt);
  const Secret dataKey = derive(key, QByteArrayLiteral("data"));
  QByteArray head(kDataOffset, '\0');
  memcpy(head.data(), kMagic, 8);
  head[8] = 1;
  le32(head, 12, kChunkSize);
  memcpy(head.data() + kSaltOffset, salt.constData(), kSaltSize);
  if (out.write(head) != head.size()) fail(out.errorString());
  QCryptographicHash hasher(QCryptographicHash::Sha256);
  // Reuse chunk buffers and combine ciphertext + MAC into a single write per chunk.
  QByteArray plain(int(kChunkSize), Qt::Uninitialized);
  QByteArray outChunk(int(kChunkSize) + 16, Qt::Uninitialized);
  uint8_t nonce[24];
  quint64 written = 0, index = 0;
  for (;;) {
    const qint64 n = input.read(plain.data(), kChunkSize);
    if (n < 0) {
      crypto_wipe(plain.data(), size_t(plain.size()));
      fail(input.errorString());
    }
    if (n == 0) break;
    if (hashInput) hasher.addData(QByteArrayView(plain.constData(), n));
    written += quint64(n);
    const bool last = written >= size;
    fillChunkNonce(nonce, index++, last);
    crypto_aead_lock(u8(outChunk), u8(outChunk) + n, u8(dataKey.bytes()), nonce, u8(salt), size_t(salt.size()), u8(plain), size_t(n));
    if (out.write(outChunk.constData(), n + 16) != n + 16) {
      crypto_wipe(plain.data(), size_t(plain.size()));
      fail(out.errorString());
    }
    if (last) break;
  }
  crypto_wipe(plain.data(), size_t(plain.size()));
  // Catch both shrinkage and growth (including growth past a chunk-aligned size).
  char trailingByte = 0;
  const qint64 trailingRead = input.read(&trailingByte, 1);
  crypto_wipe(&trailingByte, 1);
  if (written != size || trailingRead > 0) fail(QStringLiteral("File changed while it was encrypted"));
  meta.size = size;
  if (hashInput) meta.sha256 = hasher.result();
  out.seek(kMetaOffset);
  const Secret metaKey = derive(key, QByteArrayLiteral("meta"));
  if (out.write(sealMetaSlot(metaKey, salt, 1, meta)) != kMetaSlot) fail(out.errorString());
  if (!out.flush()) fail(out.errorString());
  out.close();
  // The copy carries the original's time before it appears: recovery pairs an original with its ciphertext by it, and
  // a crash between publication and a later touch-up would leave a pair it does not recognize and encrypts again.
  if (meta.mtimeNs) setMtime(temporary.path(), meta.mtimeNs);
  if (durable) temporary.syncOrdered();
  if (replace) temporary.persist(target);
  else temporary.persistNoClobber(target);
  return meta;
}
}  // namespace

void setModificationTime(const QString &p, qint64 mtimeNs) { setMtime(p, mtimeNs); }

Secret::Secret(QByteArray bytes) : bytes_(std::move(bytes)) {
  if (!bytes_.isEmpty() && !bytes_.isDetached()) bytes_ = QByteArray(bytes_.constData(), bytes_.size());
}
Secret::Secret(const Secret &other) : bytes_(other.bytes_.isEmpty() ? QByteArray() : QByteArray(other.bytes_.constData(), other.bytes_.size())) {}
Secret &Secret::operator=(const Secret &other) {
  if (this == &other) return *this;
  wipe();
  if (!other.bytes_.isEmpty()) bytes_ = QByteArray(other.bytes_.constData(), other.bytes_.size());
  return *this;
}
Secret &Secret::operator=(Secret &&other) noexcept {
  if (this != &other) {
    wipe();
    bytes_ = std::move(other.bytes_);
  }
  return *this;
}
Secret::~Secret() { wipe(); }
void Secret::wipe() {
  if (!bytes_.isEmpty() && !bytes_.isDetached()) {
    bytes_ = QByteArray();
    return;
  }
  if (!bytes_.isEmpty()) crypto_wipe(bytes_.data(), size_t(bytes_.size()));
  bytes_.clear();
}

bool constantTimeEqual(const QByteArray &a, const QByteArray &b) {
  if (a.size() != b.size()) return false;
  if (a.isEmpty()) return true;
  if (a.size() == 32) return crypto_verify32(u8(a), u8(b)) == 0;
  uint8_t diff = 0;
  for (qsizetype i = 0; i < a.size(); ++i) diff |= uint8_t(a[i]) ^ uint8_t(b[i]);
  return diff == 0;
}

QByteArray randomBytes(int size) {
  QByteArray out(size, Qt::Uninitialized);
  QRandomGenerator::system()->generate(reinterpret_cast<quint32 *>(out.data()), reinterpret_cast<quint32 *>(out.data()) + size / 4);
  for (int i = size / 4 * 4; i < size; ++i) out[i] = char(QRandomGenerator::system()->generate() & 0xff);
  return out;
}

Secret argon2id(const QByteArray &password, const QByteArray &salt, quint32 memoryKiB, quint32 passes) {
  // Monocypher fills the work area itself; value-initializing it would add a pass over the whole area.
  const size_t workSize = size_t(memoryKiB) * 1024;
  std::unique_ptr<uint8_t[]> work(new uint8_t[workSize]);
  QByteArray hash(32, '\0');
  crypto_argon2_config config{CRYPTO_ARGON2_ID, memoryKiB, passes, 1};
  crypto_argon2_inputs inputs{u8(password), u8(salt), uint32_t(password.size()), uint32_t(salt.size())};
  crypto_argon2(u8(hash), 32, work.get(), config, inputs, crypto_argon2_no_extras);
  crypto_wipe(work.get(), workSize);
  return Secret(std::move(hash));
}

Secret derive(const Secret &key, const QByteArray &context, int size) {
  QByteArray out(size, '\0');
  crypto_blake2b_keyed(u8(out), size_t(size), u8(key.bytes()), size_t(key.bytes().size()), u8(context), size_t(context.size()));
  return Secret(std::move(out));
}

QByteArray seal(const Secret &key, const QByteArray &plain, const QByteArray &ad) {
  const QByteArray nonce = randomBytes(24);
  QByteArray out(24 + 16 + plain.size(), '\0');
  memcpy(out.data(), nonce.constData(), 24);
  crypto_aead_lock(u8(out) + 40, u8(out) + 24, u8(key.bytes()), u8(nonce), u8(ad), size_t(ad.size()), u8(plain), size_t(plain.size()));
  return out;
}

std::optional<QByteArray> open(const Secret &key, const QByteArray &sealed, const QByteArray &ad) {
  if (sealed.size() < 40 || key.bytes().size() != 32) return std::nullopt;
  QByteArray plain(sealed.size() - 40, '\0');
  if (crypto_aead_unlock(u8(plain), u8(sealed) + 24, u8(key.bytes()), u8(sealed), u8(ad), size_t(ad.size()), u8(sealed) + 40, size_t(plain.size())) != 0) return std::nullopt;
  return plain;
}

// --- Vault file ----------------------------------------------------------------------------------------------------

QJsonObject VaultFile::toJson() const {
  QJsonArray slotArray;
  for (const Slot &slot : keySlots) slotArray.append(QJsonObject{{QStringLiteral("kind"), slot.kind}, {QStringLiteral("params"), slot.params}, {QStringLiteral("wrap"), QString::fromLatin1(slot.wrap.toBase64())}});
  return {{QStringLiteral("version"), version},
          {QStringLiteral("id"), id},
          {QStringLiteral("kdf"), QJsonObject{{QStringLiteral("alg"), QStringLiteral("argon2id")}, {QStringLiteral("salt"), QString::fromLatin1(salt.toBase64())}, {QStringLiteral("memoryKiB"), qint64(memoryKiB)}, {QStringLiteral("passes"), qint64(passes)}}},
          {QStringLiteral("slots"), slotArray},
          {QStringLiteral("decoy"), QString::fromLatin1(decoyTag.toBase64())},
          {QStringLiteral("state"), state}};
}

VaultFile VaultFile::fromJson(const QJsonObject &o) {
  VaultFile v;
  v.version = int(json::unsignedField(o.value(QLatin1String("version")), "version", 255));
  if (v.version != 1) fail(QStringLiteral("Unsupported vault version"));
  v.id = json::stringField(o.value(QLatin1String("id")), "id");
  const QJsonObject kdf = o.value(QLatin1String("kdf")).toObject();
  if (kdf.value(QLatin1String("alg")).toString() != QLatin1String("argon2id")) fail(QStringLiteral("Unsupported key derivation"));
  v.salt = QByteArray::fromBase64(kdf.value(QLatin1String("salt")).toString().toLatin1());
  v.memoryKiB = quint32(json::unsignedField(kdf.value(QLatin1String("memoryKiB")), "memoryKiB", 4u << 20));
  v.passes = quint32(json::unsignedField(kdf.value(QLatin1String("passes")), "passes", 64));
  if (v.salt.size() < 16 || v.memoryKiB < 8192 || v.passes < 1) fail(QStringLiteral("Invalid key derivation parameters"));
  for (const QJsonValue &value : o.value(QLatin1String("slots")).toArray()) {
    const QJsonObject s = value.toObject();
    v.keySlots.push_back({json::stringField(s.value(QLatin1String("kind")), "kind"), s.value(QLatin1String("params")).toObject(), QByteArray::fromBase64(s.value(QLatin1String("wrap")).toString().toLatin1())});
  }
  v.decoyTag = QByteArray::fromBase64(o.value(QLatin1String("decoy")).toString().toLatin1());
  v.state = o.value(QLatin1String("state")).toString();
  return v;
}

std::optional<VaultFile> VaultFile::load(const QString &root) {
  const QString file = path::join(root, kVaultFile);
  if (!lstat(file).isFile) return std::nullopt;
  QJsonParseError error;
  const QJsonDocument document = QJsonDocument::fromJson(readAll(file, 1 << 20), &error);
  if (error.error != QJsonParseError::NoError || !document.isObject()) fail(QStringLiteral("The vault file of this root is damaged"));
  return fromJson(document.object());
}

void VaultFile::save(const QString &root) const {
  atomicWriteExisting(path::join(root, kVaultFile), QJsonDocument(toJson()).toJson(QJsonDocument::Indented));
  forgetRoots();
}

Secret slotKey(const Secret &p, const QString &kind, const Secret &s) {
  QByteArray ctx = QByteArrayLiteral("room237 slot v1|") + kind.toUtf8() + '|' + s.bytes();
  Secret out = derive(p, ctx);
  crypto_wipe(ctx.data(), size_t(ctx.size()));
  return out;
}
QByteArray decoyTag(const Secret &p) { return derive(p, QByteArrayLiteral("room237 decoy v1")).bytes(); }

QString newRecoveryKey() {
  QByteArray key = randomBytes(20);
  QByteArray check(2, '\0');
  crypto_blake2b(u8(check), 2, u8(key), size_t(key.size()));
  QByteArray combined = key + check;
  const QString text = base32(combined, true);
  crypto_wipe(key.data(), size_t(key.size()));
  crypto_wipe(combined.data(), size_t(combined.size()));
  QStringList groups;
  for (int i = 0; i < text.size(); i += 4) groups << text.mid(i, 4);
  return groups.join(QLatin1Char('-'));
}

std::optional<Secret> parseRecoveryKey(const QString &text) {
  QString compact;
  for (QChar c : text)
    if (c.isLetterOrNumber()) compact += c;
  auto bytes = unbase32(compact);
  if (!bytes || bytes->size() < 22) {
    if (bytes && !bytes->isEmpty()) crypto_wipe(bytes->data(), size_t(bytes->size()));
    return std::nullopt;
  }
  QByteArray key = bytes->left(20);
  const QByteArray check = bytes->mid(20, 2);
  crypto_wipe(bytes->data(), size_t(bytes->size()));
  QByteArray expected(2, '\0');
  crypto_blake2b(u8(expected), 2, u8(key), size_t(key.size()));
  if (expected != check) {
    crypto_wipe(key.data(), size_t(key.size()));
    return std::nullopt;
  }
  return Secret(std::move(key));
}

// --- Active root key ----------------------------------------------------------------------------------------------

namespace {
std::shared_mutex activeKeyMutex;
std::shared_ptr<Keys> activeKeys;
QString activeCanonicalRoot;
std::mutex rootCacheMutex;
QHash<QString, std::optional<QString>> rootCache;
}  // namespace

void unlock(const QString &root, Keys keys) {
  const QString clean = path::trimmed(root);
  FileAccess access({clean}, true);
  keys.filesystem = FileAccess::capture();
  keys.root = clean;
  const QString real = path::trimmed(tryCanonical(clean).value_or(clean));
  auto shared = std::make_shared<Keys>(std::move(keys));
  std::unique_lock lock(activeKeyMutex);
  activeKeys = std::move(shared);
  activeCanonicalRoot = real;
  std::lock_guard cache(rootCacheMutex);
  rootCache.clear();
}

void lock(const QString &root) {
  const QString clean = path::trimmed(root);
  const QString real = path::trimmed(tryCanonical(clean).value_or(clean));
  std::unique_lock lock(activeKeyMutex);
  if (activeKeys && (activeKeys->root == clean || activeCanonicalRoot == clean || activeKeys->root == real || activeCanonicalRoot == real)) {
    activeKeys.reset();
    activeCanonicalRoot.clear();
  }
}

void lockAll() {
  std::unique_lock lock(activeKeyMutex);
  activeKeys.reset();
  activeCanonicalRoot.clear();
}

void forgetRoots() {
  std::lock_guard cache(rootCacheMutex);
  rootCache.clear();
}

std::optional<QString> vaultRoot(const QString &p) {
  const QString clean = path::trimmed(p);
  const QString dir = isDir(clean) ? clean : path::parent(clean);
  {
    std::lock_guard cache(rootCacheMutex);
    if (auto it = rootCache.constFind(dir); it != rootCache.cend()) return *it;
  }
  std::optional<QString> found;
  for (const QString &ancestor : path::ancestors(dir))
    if (lstat(path::join(ancestor, kVaultFile)).isFile) {
      found = path::trimmed(ancestor);
      break;
    }
  std::lock_guard cache(rootCacheMutex);
  if (rootCache.size() > 4096) rootCache.clear();
  rootCache.insert(dir, found);
  return found;
}

bool isVaultPath(const QString &p) { return vaultRoot(p).has_value(); }

std::shared_ptr<const Keys> keysFor(const QString &p, bool *inVault) {
  const auto owner = vaultRoot(p);
  if (inVault) *inVault = owner.has_value();
  std::shared_lock lock(activeKeyMutex);
  if (!activeKeys || !owner) return nullptr;
  const QString ownerReal = path::trimmed(tryCanonical(*owner).value_or(*owner));
  if (*owner != activeKeys->root && *owner != activeCanonicalRoot && ownerReal != activeCanonicalRoot) return nullptr;
  if (!path::startsWith(p, activeKeys->root) && !path::startsWith(p, activeCanonicalRoot) &&
      !path::startsWith(ownerReal, activeCanonicalRoot))
    return nullptr;
  if (!FileAccess::rootCurrent(activeKeys->filesystem, p)) return nullptr;
  return activeKeys;
}

void requireUnlocked(const QString &p) {
  bool inVault = false;
  if (!keysFor(p, &inVault) && inVault) fail(QStringLiteral("This library is locked"));
}

// --- Encrypted files ---------------------------------------------------------------------------------------------

bool isEncryptedFile(const QString &p) {
  QFile file(p);
  if (!openFile(file, p, QIODevice::ReadOnly)) return false;
  char magic[8];
  return file.read(magic, 8) == 8 && memcmp(magic, kMagic, 8) == 0;
}

quint64 sealedSize(quint64 plainSize) {
  const quint64 chunks = (plainSize + kChunkSize - 1) / kChunkSize;
  return quint64(kDataOffset) + plainSize + chunks * 16;
}

QString newPhysicalName() { return base32(randomBytes(16), false) + QLatin1Char('.') + kExtension; }

FileMeta encryptFile(const Keys &keys, const QString &plain, const QString &target, const FileMeta &meta) {
  auto access = mutationAccess(keys, target);
  QFile input(plain);
  if (!openFile(input, plain, QIODevice::ReadOnly)) fail(input.errorString());
  return writeStream(keys, input, quint64(input.size()), target, meta, true);
}

void encryptBytes(const Keys &keys, const QByteArray &plain, const QString &target, const FileMeta &meta, bool replace, bool durable) {
  auto access = mutationAccess(keys, target);
  QBuffer buffer;
  buffer.setData(plain);
  buffer.open(QIODevice::ReadOnly);
  (void)writeStream(keys, buffer, quint64(plain.size()), target, meta, true, replace, durable);
}

FileMeta readMeta(const Keys &keys, const QString &p) {
  QFile file(p);
  if (!openFile(file, p, QIODevice::ReadOnly)) fail(file.errorString());
  return readHeader(keys, file).meta;
}

void writeMeta(const Keys &keys, const QString &p, const FileMeta &meta) {
  auto access = mutationAccess(keys, p);
  QFile file(p);
  if (!openFile(file, p, QIODevice::ReadWrite)) fail(file.errorString());
  const FileInfo before = openedFileInfo(file);
  const Header header = readHeader(keys, file);
  const Secret key = derive(fileKey(keys, header.salt), QByteArrayLiteral("meta"));
  FileMeta next = meta;
  next.size = header.meta.size;
  next.sha256 = header.meta.sha256;
  // The inactive slot takes the new generation; a crash midway leaves the previous one readable.
  file.seek(kMetaOffset + (header.activeSlot == 0 ? kMetaSlot : 0));
  if (file.write(sealMetaSlot(key, header.salt, header.generation + 1, next)) != kMetaSlot) fail(file.errorString());
  syncOpenedFile(file);
  setOpenedMtime(file, before.mtimeNs);
}

QByteArray decryptAll(const Keys &keys, const QString &p, qint64 limit) {
  DecryptingDevice device(std::make_shared<Keys>(keys), p);
  if (!device.open(QIODevice::ReadOnly)) fail(device.errorString());
  if (limit >= 0 && device.size() > limit) fail(QStringLiteral("Encrypted file is larger than expected"));
  QByteArray plain = device.readAll();
  if (plain.size() != device.size()) fail(device.errorString().isEmpty() ? QStringLiteral("Encrypted file is damaged") : device.errorString());
  return plain;
}

DecryptedFile decryptToFileVerified(const Keys &keys, const QString &p, const QString &target) {
  auto access = mutationAccess(keys, target);
  QFile in(p);
  if (!openFile(in, p, QIODevice::ReadOnly)) fail(in.errorString());
  const Header header = readHeader(keys, in);
  const Secret dataKey = derive(fileKey(keys, header.salt), QByteArrayLiteral("data"));
  // Decrypt into an isolated private staging folder, verify full AEAD + SHA-256 integrity, flush, then publish.
  // The public staging name depends only on the already-public ciphertext id, never on the original filename.
  TempFile temporary(path::parent(target), QStringLiteral(".room237-vault-tmp-decrypt-") + sha256Hex(path::fileName(p).toUtf8()) + QLatin1Char('-'));
  QFile out(temporary.path());
  if (!openFile(out, temporary.path(), QIODevice::WriteOnly | QIODevice::Truncate)) fail(out.errorString());
  QCryptographicHash hasher(QCryptographicHash::Sha256);
  const quint64 chunkSize = header.chunkSize;
  const quint64 totalPlain = header.meta.size;
  const quint64 chunks = totalPlain == 0 ? 0 : (totalPlain + chunkSize - 1) / chunkSize;
  QByteArray cipherBuf(int(chunkSize) + 16, Qt::Uninitialized);
  QByteArray plainBuf(int(chunkSize), Qt::Uninitialized);
  uint8_t nonce[24];
  quint64 written = 0;
  for (quint64 index = 0; index < chunks; ++index) {
    const quint64 plainSize = index + 1 == chunks ? totalPlain - index * chunkSize : chunkSize;
    const qint64 want = qint64(plainSize + 16);
    if (in.read(cipherBuf.data(), want) != want) {
      crypto_wipe(plainBuf.data(), size_t(plainBuf.size()));
      fail(QStringLiteral("Encrypted file is truncated: %1").arg(p));
    }
    fillChunkNonce(nonce, index, index + 1 == chunks);
    if (crypto_aead_unlock(u8(plainBuf), u8(cipherBuf) + plainSize, u8(dataKey.bytes()), nonce, u8(header.salt), size_t(header.salt.size()), u8(cipherBuf), size_t(plainSize)) != 0) {
      crypto_wipe(plainBuf.data(), size_t(plainBuf.size()));
      fail(QStringLiteral("Encrypted file is damaged: %1").arg(p));
    }
    hasher.addData(QByteArrayView(plainBuf.constData(), qsizetype(plainSize)));
    if (out.write(plainBuf.constData(), qint64(plainSize)) != qint64(plainSize)) {
      crypto_wipe(plainBuf.data(), size_t(plainBuf.size()));
      fail(out.errorString());
    }
    written += plainSize;
  }
  crypto_wipe(plainBuf.data(), size_t(plainBuf.size()));
  if (written != totalPlain) fail(QStringLiteral("Encrypted file is damaged: %1").arg(p));
  if (!out.flush()) fail(out.errorString());
  out.close();
  if (!header.meta.sha256.isEmpty() && !constantTimeEqual(hasher.result(), header.meta.sha256))
    fail(QStringLiteral("Decrypted content does not match its digest: %1").arg(p));
  // As for encryption: the restored copy appears with the original's time, so recovery recognizes it after a crash.
  if (header.meta.mtimeNs) setMtime(temporary.path(), header.meta.mtimeNs);
  temporary.syncOrdered();
  // Read-back size check of the flushed staging file before atomic publication.
  if (quint64(temporary.size()) != header.meta.size) fail(QStringLiteral("Decrypted staging file size mismatch: %1").arg(p));
  temporary.persistNoClobber(target);
  return {header.meta, lstat(target)};
}

void decryptToFile(const Keys &keys, const QString &p, const QString &target) {
  (void)decryptToFileVerified(keys, p, target);
}

DecryptingDevice::DecryptingDevice(std::shared_ptr<const Keys> keys, const QString &p) : keys_(std::move(keys)), path_(p) {}
DecryptingDevice::~DecryptingDevice() {
  if (!chunk_.isEmpty()) crypto_wipe(chunk_.data(), size_t(chunk_.size()));
}
bool DecryptingDevice::open(OpenMode mode) {
  if (mode & WriteOnly) return false;
  file_ = std::make_unique<QFile>(path_);
  if (!openFile(*file_, path_, QIODevice::ReadOnly)) {
    setErrorString(file_->errorString());
    return false;
  }
  try {
    const Header header = readHeader(*keys_, *file_);
    salt_ = header.salt;
    meta_ = header.meta;
    chunkSize_ = header.chunkSize;
    dataOffset_ = quint64(kDataOffset);
    nextFileOffset_ = qint64(kDataOffset);
    fileKey_ = derive(fileKey(*keys_, salt_), QByteArrayLiteral("data"));
  } catch (const Error &error) {
    setErrorString(error.message());
    return false;
  }
  return QIODevice::open(mode | Unbuffered);
}
qint64 DecryptingDevice::size() const { return qint64(meta_.size); }
bool DecryptingDevice::seek(qint64 pos) {
  if (pos < 0 || pos > size()) return false;
  return QIODevice::seek(pos);
}
bool DecryptingDevice::loadChunk(quint64 index) {
  if (cachedChunk_ == qint64(index)) return true;
  const quint64 chunks = meta_.size == 0 ? 0 : (meta_.size + chunkSize_ - 1) / chunkSize_;
  if (index >= chunks) return false;
  const quint64 plainSize = index + 1 == chunks ? meta_.size - index * chunkSize_ : chunkSize_;
  const qint64 targetOffset = qint64(dataOffset_ + index * (chunkSize_ + 16));
  if (nextFileOffset_ != targetOffset) {
    if (!file_->seek(targetOffset)) return false;
  }
  const qint64 want = qint64(plainSize + 16);
  if (cipherBuf_.size() < want) cipherBuf_.resize(qsizetype(want));
  if (file_->read(cipherBuf_.data(), want) != want) {
    nextFileOffset_ = -1;
    setErrorString(QStringLiteral("Encrypted file is truncated"));
    return false;
  }
  nextFileOffset_ = targetOffset + want;
  chunk_.resize(qsizetype(plainSize));
  uint8_t nonce[24];
  fillChunkNonce(nonce, index, index + 1 == chunks);
  if (crypto_aead_unlock(u8(chunk_), u8(cipherBuf_) + plainSize, u8(fileKey_.bytes()), nonce, u8(salt_), size_t(salt_.size()), u8(cipherBuf_), size_t(plainSize)) != 0) {
    setErrorString(QStringLiteral("Encrypted file is damaged"));
    cachedChunk_ = -1;
    return false;
  }
  cachedChunk_ = qint64(index);
  return true;
}
qint64 DecryptingDevice::readData(char *data, qint64 maxSize) {
  qint64 done = 0;
  while (done < maxSize) {
    const quint64 position = quint64(pos() + done);
    if (position >= meta_.size) break;
    const quint64 index = position / chunkSize_;
    if (!loadChunk(index)) return done > 0 ? done : -1;
    const quint64 offset = position % chunkSize_;
    const qint64 n = std::min<qint64>(maxSize - done, qint64(chunk_.size()) - qint64(offset));
    memcpy(data + done, chunk_.constData() + offset, size_t(n));
    done += n;
  }
  return done;
}

std::unique_ptr<QIODevice> openPlain(const QString &p) {
  if (!isEncryptedFile(p)) return nullptr;
  auto keys = keysFor(p);
  if (!keys) fail(QStringLiteral("This library is locked"));
  auto device = std::make_unique<DecryptingDevice>(keys, p);
  if (!device->open(QIODevice::ReadOnly)) fail(device->errorString());
  return device;
}

QByteArray readPlain(const QString &p, qint64 limit) {
  if (auto device = openPlain(p)) {
    const qint64 want = limit >= 0 ? std::min(limit, device->size()) : device->size();
    QByteArray plain = device->read(want);
    if (plain.size() != want) fail(device->errorString().isEmpty() ? QStringLiteral("Encrypted file is damaged") : device->errorString());
    return plain;
  }
  return readAll(p, limit);
}

QByteArray sealAttribute(const Keys &keys, const QString &p, const QByteArray &value) {
  return "r237:" + seal(derive(keys.names, QByteArrayLiteral("attribute|") + path::fileName(p).toUtf8()), value).toBase64();
}
std::optional<QByteArray> openAttribute(const Keys &keys, const QString &p, const QByteArray &sealed) {
  if (!sealed.startsWith("r237:")) return std::nullopt;
  return open(derive(keys.names, QByteArrayLiteral("attribute|") + path::fileName(p).toUtf8()), QByteArray::fromBase64(sealed.mid(5)));
}

}  // namespace core::vault
