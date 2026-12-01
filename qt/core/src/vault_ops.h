#pragma once
// Commands of security hardening: set up, unlock, lock, encrypt and decrypt a root.
#include <QJsonObject>
#include <optional>
#include <QString>

namespace core::vault_ops {

// {vault, locked, state, factors:[kinds], pinFactors:[kinds unlocked with a PIN], resumable}; {vault: false, nested} outside a vault or inside one below its root
QJsonObject status(const QString &root);
// Kinds this device can use, for the setup screen: [{kind, available, system, detail}]
QJsonObject factors();
// Creates the vault of `root`: the password, the chosen second factors, a recovery key and an optional decoy password.
// Unlocks the root and starts the encryption pass. Returns {recoveryKey}.
QJsonObject setup(const QString &root, const QString &password, const QStringList &factorKinds, const QString &decoyPassword, const QString &reason, const QString &pin);
// Password and a second factor (or the recovery key). Returns {decoy: true} when the password is the decoy password.
QJsonObject unlock(const QString &root, const QString &password, const QString &kind, const QString &reason, const QString &pin, const QString &recoveryKey);
// Second factor only, with the password kept in memory since the first unlock of this run.
QJsonObject resume(const QString &root, const QString &kind, const QString &reason, const QString &pin);
void lock(const QString &root);
void lockAll();
// Stops starting new items in active encryption/decryption passes, waits for in-flight atomic file operations
// to settle, and wipes all keys and password-derived secrets in memory. Safe to call on app exit (Cmd+Q).
void shutdown();
// Encrypts every plain media file of the root; resumes after a crash. Runs in the background and reports
// "vault-progress" events. Files that appear later are encrypted by the next pass; a file changed in the last few
// seconds, possibly still being written, is taken once it has settled. The closing event of a chain of
// passes ("encrypted", "decrypted", "incomplete") carries "report", a number that grows per root; it is sent only once
// no further pass is queued. Returns the number of the last report when the pass was scheduled: the end of this one is
// reported under a greater number. Empty when nothing was scheduled (a removal of the encryption is running).
std::optional<int> encrypt(const QString &root);
// Restores every file of the root to its original name and content and removes the vault.
std::optional<int> decrypt(const QString &root);
// Files are about to be added: an encryption pass running now is followed by another one instead of reporting, so its
// final check does not find them plain and call the pass incomplete. Starts nothing.
void expectArrivals(const QString &root);
// An import copies files into the unlocked root: a lock meanwhile waits for it. False when the root is locked or its
// lock is pending; nothing may be copied in then.
bool beginArrivals(const QString &root);
// Paths an import published whole: a pass seals them without waiting for them to settle. Call before scheduling it.
void markPublished(const QStringList &files);
// The import ended. Call after the pass for its files was scheduled, so a lock that waited for the import hands the
// keys to that pass.
void endArrivals(const QString &root);
// Tests synchronize destruction/restart with release of the pass's handles, after its final progress notification.
bool backgroundPassActive(const QString &root);
bool anyBackgroundPassActive();
// A new second factor for this device after a fingerprint change or on another computer, unlocked with the recovery key.
void addFactor(const QString &root, const QString &kind, const QString &reason, const QString &pin);
// Whether `password` opens the vault; for confirmations before removing encryption.
bool verifyPassword(const QString &root, const QString &password);

}  // namespace core::vault_ops
