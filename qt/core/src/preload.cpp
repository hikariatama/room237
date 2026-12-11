#include "preload.h"

#include "album_db.h"
#include "constants.h"
#include "duplicates.h"
#include "host.h"
#include "media_delete.h"
#include "metadata.h"
#include "settings.h"
#include "thumb.h"
#include "util.h"
#include "vault_ops.h"

#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <map>
#include <set>
#include <thread>
#include <vector>

namespace core::preload {

namespace {
// Pending tasks indexed by path and scheduling order. Promotion does not scan the backlog or leave stale queue
// entries behind. High priority keeps front-insertion order; background tasks keep FIFO order.
template <typename T> class PendingTasks {
public:
  bool enqueue(const QString &path, T data, TaskPriority priority) {
    auto it = tasks_.find(path);
    if (it != tasks_.end()) {
      if (!(!it->second.first.high && priority == TaskPriority::High)) return false;
      const Key key = nextKey(priority);
      order_.erase(tasks_[path].first);
      tasks_[path].first = key;
      order_.emplace(key, path);
    } else {
      const Key key = nextKey(priority);
      order_.emplace(key, path);
      tasks_.emplace(path, std::make_pair(key, std::move(data)));
    }
    return true;
  }
  std::optional<std::pair<QString, T>> popFront() {
    if (order_.empty()) return std::nullopt;
    const auto first = order_.begin();
    const QString path = first->second;
    order_.erase(first);
    auto it = tasks_.find(path);
    std::pair<QString, T> out{path, std::move(it->second.second)};
    tasks_.erase(it);
    return out;
  }
  bool contains(const QString &path) const { return tasks_.count(path) > 0; }
  size_t size() const { return tasks_.size(); }
  bool empty() const { return tasks_.empty(); }
  size_t trimPrefix(const QString &prefix) {
    const size_t before = size();
    for (auto it = tasks_.begin(); it != tasks_.end();) {
      if (path::startsWith(it->first, prefix)) {
        order_.erase(it->second.first);
        it = tasks_.erase(it);
      } else {
        ++it;
      }
    }
    return before - size();
  }
  void clear() {
    tasks_.clear();
    order_.clear();
    sequence_ = 0;
  }

private:
  struct Key {
    bool high = false;
    quint64 sequence = 0;
    bool operator<(const Key &other) const {
      if (high != other.high) return high;           // High precedes Low.
      if (high) return sequence > other.sequence;    // Newest high first.
      return sequence < other.sequence;              // Oldest low first.
    }
  };
  Key nextKey(TaskPriority priority) {
    if (sequence_ == std::numeric_limits<quint64>::max()) {
      const quint64 count = tasks_.size();
      std::map<Key, QString> previous;
      previous.swap(order_);
      quint64 index = 0;
      for (const auto &[key, path] : previous) {
        const Key renumbered = key.high ? Key{true, count - index} : Key{false, index};
        tasks_[path].first = renumbered;
        order_.emplace(renumbered, path);
        ++index;
      }
      sequence_ = count + 1;
    }
    return Key{priority == TaskPriority::High, sequence_++};
  }
  std::map<QString, std::pair<Key, T>> tasks_;
  std::map<Key, QString> order_;
  quint64 sequence_ = 0;
};

std::atomic<bool> shuttingDown{false};
std::mutex lifecycleMutex;
std::condition_variable lifecycleCv;
size_t activeWorkers = 0;

struct WorkerLease {
  WorkerLease() {
    std::lock_guard lock(lifecycleMutex);
    ++activeWorkers;
  }
  ~WorkerLease() {
    std::lock_guard lock(lifecycleMutex);
    if (activeWorkers > 0) --activeWorkers;
    lifecycleCv.notify_all();
  }
};

void tryEmitEnd();

template <typename T> class WorkQueue {
public:
  bool enqueue(const QString &path, T data, TaskPriority priority) {
    std::lock_guard lock(mutex);
    if (shuttingDown.load() || inProgress.contains(path)) return false;
    if (!queue.enqueue(path, std::move(data), priority)) return false;
    cv.notify_all();
    return true;
  }
  size_t enqueueBatch(std::vector<std::pair<QString, T>> items, TaskPriority priority) {
    std::lock_guard lock(mutex);
    if (shuttingDown.load()) return 0;
    size_t added = 0;
    for (auto &[path, data] : items) {
      if (inProgress.contains(path)) continue;
      if (queue.enqueue(path, std::move(data), priority)) ++added;
    }
    if (added) cv.notify_all();
    return added;
  }
  std::optional<std::pair<QString, T>> nextTaskBlocking(const std::function<size_t()> &limit) {
    std::unique_lock lock(mutex);
    for (;;) {
      if (shuttingDown.load()) return std::nullopt;
      if (!queue.empty() && size_t(inProgress.size()) < std::max<size_t>(limit(), 1)) {
        auto task = *queue.popFront();
        inProgress.insert(task.first);
        cv.notify_all();
        return task;
      }
      cv.wait(lock);
    }
  }
  void markDone(const QString &path, std::optional<T> retry = std::nullopt) {
    bool idle;
    {
      std::lock_guard lock(mutex);
      inProgress.remove(path);
      if (retry && !shuttingDown.load()) queue.enqueue(path, std::move(*retry), TaskPriority::Low);
      idle = queue.empty() && inProgress.isEmpty();
    }
    cv.notify_all();
    if (idle && !shuttingDown.load()) tryEmitEnd();
  }
  bool hasWork() {
    std::lock_guard lock(mutex);
    return !queue.empty() || !inProgress.isEmpty();
  }
  size_t outstanding() {
    std::lock_guard lock(mutex);
    return queue.size() + size_t(inProgress.size());
  }
  size_t trimPrefix(const QString &prefix) {
    std::lock_guard lock(mutex);
    const size_t removed = queue.trimPrefix(prefix);
    if (removed) cv.notify_all();
    return removed;
  }
  void clear() {
    std::lock_guard lock(mutex);
    queue.clear();
    cv.notify_all();
  }
  std::mutex mutex;
  std::condition_variable cv;
  PendingTasks<T> queue;
  QSet<QString> inProgress;
  size_t startedWorkers = 0;
};

struct ThumbTask {
  QString thumbDir;
};
struct Unit {};

// Never destroyed: worker threads may wait on these during normal process lifetime; shutdown() wakes and drains them.
WorkQueue<ThumbTask> &thumbWork = *new WorkQueue<ThumbTask>;
WorkQueue<Unit> &metaWork = *new WorkQueue<Unit>;

using Clock = std::chrono::steady_clock;
struct HashQueue {
  std::mutex mutex;
  std::condition_variable cv;
  PendingTasks<Unit> queue;
  QSet<QString> inProgress;
  QHash<QString, Clock::time_point> inProgressStarted;
  // Timed-out work may still be decoding on a worker. Keep its physical slot until that exact task returns.
  std::set<std::pair<QString, Clock::time_point>> runningTasks;
  size_t done = 0, startedWorkers = 0;
  size_t total() const { return done + queue.size() + size_t(inProgress.size()); }
};
HashQueue &hashQueue = *new HashQueue;

enum class Stage : quint8 { Conversion, Thumbnails, Metadata, Idle };
const char *stageName(Stage stage) {
  switch (stage) {
  case Stage::Conversion: return "conversion";
  case Stage::Thumbnails: return "thumbnails";
  case Stage::Metadata: return "metadata";
  default: return "idle";
  }
}

std::mutex queueMutex;
std::deque<QString> preloadQueue;
std::mutex preloadedMutex;
QHash<QString, QString> preloaded;
std::atomic<bool> preloaderRunning{false};
std::mutex cancelMutex;
std::optional<std::pair<QString, std::shared_ptr<std::atomic<bool>>>> currentCancel;
std::atomic<size_t> doneThumbs{0}, doneMeta{0}, conversionsTotal{0}, conversionsDone{0};
std::atomic<quint8> currentStageValue{quint8(Stage::Idle)};
std::mutex hashAlbumsMutex;
QSet<QString> thumbHashAlbums;
QSet<QString> pendingHashCandidates;
std::atomic<bool> eventsOn{false};
std::mutex emitMutex;
std::optional<Clock::time_point> lastEmit;
std::atomic<bool> allowOpen{false};
std::mutex rootMutex;
std::optional<QString> activeRoot;

std::optional<QString> root() {
  std::lock_guard lock(rootMutex);
  return activeRoot;
}
bool outsideRoot(const QString &path) {
  const auto r = root();
  return r && !path::startsWith(path, *r);
}
bool rootConverting() {
  const auto r = root();
  return r && vault_ops::backgroundPassActive(*r);
}

std::pair<size_t, size_t> combinedTotals() {
  const size_t convTotal = conversionsTotal, convDone = conversionsDone;
  const size_t thumbs = doneThumbs, meta = doneMeta;
  const size_t completed = convDone + thumbs + meta;
  const size_t total = convTotal + thumbs + thumbWork.outstanding() + meta + metaWork.outstanding();
  return {completed, total};
}
size_t activeActions() {
  const size_t convTotal = conversionsTotal, convDone = conversionsDone;
  return (convTotal > convDone ? convTotal - convDone : 0) + thumbWork.outstanding() + metaWork.outstanding();
}
QJsonObject progressObject(size_t completed, size_t total) { return {{QStringLiteral("completed"), qint64(completed)}, {QStringLiteral("total"), qint64(total)}}; }
std::pair<size_t, size_t> stageCounts(Stage stage) {
  switch (stage) {
  case Stage::Conversion: return {conversionsDone.load(), conversionsTotal.load()};
  case Stage::Thumbnails: {
    const size_t done = doneThumbs.load();
    return {done, done + thumbWork.outstanding()};
  }
  case Stage::Metadata: {
    const size_t done = doneMeta.load();
    return {done, done + metaWork.outstanding()};
  }
  default: return combinedTotals();
  }
}
Stage currentStage() {
  const size_t convTotal = conversionsTotal, convDone = conversionsDone;
  if (convTotal > convDone) return Stage::Conversion;
  if (thumbWork.outstanding() > 0 || preloaderRunning.load()) return Stage::Thumbnails;
  if (metaWork.outstanding() > 0) return Stage::Metadata;
  return Stage::Idle;
}

void emitProgress(std::optional<Stage> requested, bool force = false) {
  if (shuttingDown.load()) return;
  const Stage previous = Stage(currentStageValue.load());
  const Stage stage = requested ? *requested : currentStage();
  currentStageValue = quint8(stage);
  const bool changed = stage != previous;
  const auto interval = std::chrono::milliseconds(readSettings().preload.progressEmitMs);
  const auto now = Clock::now();
  {
    std::lock_guard lock(emitMutex);
    if (!force && !changed && lastEmit && now - *lastEmit < interval) return;
    lastEmit = now;
  }
  if (!eventsOn) return;
  const auto [completed, total] = combinedTotals();
  const auto [stageDone, stageTotal] = stageCounts(stage);
  const auto [convDone, convTotal] = stageCounts(Stage::Conversion);
  const auto [thumbDone, thumbTotal] = stageCounts(Stage::Thumbnails);
  const auto [metaDone, metaTotal] = stageCounts(Stage::Metadata);
  host::emitEvent(QStringLiteral("preload-progress"), QJsonObject{{QStringLiteral("stage"), QString::fromLatin1(stageName(stage))},
                                                                  {QStringLiteral("stage_progress"), progressObject(stageDone, stageTotal)},
                                                                  {QStringLiteral("overall_completed"), qint64(completed)},
                                                                  {QStringLiteral("overall_total"), qint64(total)},
                                                                  {QStringLiteral("progress"), qint64(total == 0 ? 0 : std::min<size_t>(completed * 100 / total, 100))},
                                                                  {QStringLiteral("conversions"), progressObject(convDone, convTotal)},
                                                                  {QStringLiteral("thumbnails"), progressObject(thumbDone, thumbTotal)},
                                                                  {QStringLiteral("metadata"), progressObject(metaDone, metaTotal)},
                                                                  {QStringLiteral("active_actions"), qint64(activeActions())}});
}

void emitHashEvent(size_t completed, size_t total) {
  if (eventsOn && !shuttingDown.load()) host::emitEvent(QStringLiteral("hash-progress"), progressObject(completed, total));
}
void emitProcessed(const QString &file, const char *kind) {
  if (eventsOn && !shuttingDown.load()) host::emitEvent(QStringLiteral("media-processed"), QJsonObject{{QStringLiteral("path"), file}, {QStringLiteral("kind"), QString::fromLatin1(kind)}});
}

std::chrono::seconds hashTaskTimeout(const AdvancedSettings &settings) {
  // Allow for a thumbnail lock holder, this task's FFmpeg attempt, and image decoding.
  return std::chrono::seconds(std::max<quint64>(settings.ffmpeg.timeoutSecs * 3 + 35, 30));
}

void resetPreloadState() {
  {
    std::lock_guard lock(cancelMutex);
    if (currentCancel) *currentCancel->second = true;
  }
  {
    std::lock_guard lock(queueMutex);
    preloadQueue.clear();
  }
  {
    std::lock_guard lock(preloadedMutex);
    preloaded.clear();
  }
  thumbWork.clear();
  metaWork.clear();
  {
    std::lock_guard lock(hashQueue.mutex);
    hashQueue.queue.clear();
    hashQueue.done = 0;
  }
  doneThumbs = doneMeta = conversionsTotal = conversionsDone = 0;
  {
    std::lock_guard lock(emitMutex);
    lastEmit.reset();
  }
  {
    std::lock_guard lock(hashAlbumsMutex);
    thumbHashAlbums.clear();
    pendingHashCandidates.clear();
  }
  currentStageValue = quint8(Stage::Idle);
  emitProgress(Stage::Idle, true);
}

void startThumbWorker();
void startMetaWorker();
void startThumbHashWorker();

bool hashEntryReady(const QString &file, const std::optional<FileMetaEntry> &entry, const HashConfig &config) {
  return entry && entry->hashVersion == config.hashVersion && entry->hashBits.value_or(config.bits) == config.bits && metadata::hashCacheCurrent(file, *entry) && (entry->hashFailed || entry->hash);
}

bool enqueueHashBatch(const QStringList &paths, TaskPriority priority, bool emitEvent) {
  if (paths.isEmpty() || shuttingDown.load()) return false;
  bool added = false;
  size_t done = 0, total = 0;
  {
    std::lock_guard lock(hashQueue.mutex);
    if (hashQueue.queue.empty() && hashQueue.inProgress.isEmpty() && hashQueue.done > 0) hashQueue.done = 0;
    for (const QString &file : paths) {
      if (hashQueue.inProgress.contains(file)) continue;
      added |= hashQueue.queue.enqueue(file, Unit{}, priority);
    }
    total = hashQueue.total();
    done = std::min(hashQueue.done, total);
    if (added) hashQueue.cv.notify_all();
  }
  if (added) {
    if (emitEvent) emitHashEvent(done, total);
    startThumbHashWorker();
  }
  return added;
}

void scheduleThumbHashScan() {
  static std::atomic<bool> scanning{false};
  if (shuttingDown.load() || rootConverting() || scanning.exchange(true)) return;
  std::thread([] {
    WorkerLease lease;
    setLowPriorityCurrentThread();
    // Phase 1: gather all pre-collected hash candidates plus any changed-file albums into one finite list.
    QStringList allCandidates;
    QSet<QString> seen;
    for (;;) {
      if (shuttingDown.load() || rootConverting()) break;
      QSet<QString> precollected;
      QStringList albums;
      {
        std::lock_guard lock(hashAlbumsMutex);
        precollected.swap(pendingHashCandidates);
        for (const QString &album : thumbHashAlbums) albums << album;
        thumbHashAlbums.clear();
      }
      if (precollected.isEmpty() && albums.isEmpty()) break;
      const HashConfig config = readSettings().hashConfig();
      for (const QString &file : precollected) {
        if (shuttingDown.load() || outsideRoot(file) || seen.contains(file)) continue;
        std::optional<FileMetaEntry> entry;
        try {
          entry = metadata::readFileEntry(file);
        } catch (const Error &) {
        }
        if (hashEntryReady(file, entry, config)) continue;
        seen.insert(file);
        allCandidates << file;
      }
      for (const QString &album : albums) {
        if (shuttingDown.load() || outsideRoot(album) || !isDir(album)) continue;
        QSet<QString> hidden;
        try {
          hidden = metadata::hiddenHeicNames(album);
        } catch (const Error &) {
        }
        try {
          const album_db::Rows rows = album_db::readAllFiles(metadata::albumMetaPath(album));
          for (const DirEntry &file : readDir(album)) {
            if (shuttingDown.load() || outsideRoot(album)) break;
            if (!file.isFile || hidden.contains(file.name)) continue;
            const auto it = rows.constFind(file.name);
            const std::optional<FileMetaEntry> entry = it != rows.cend() ? std::optional<FileMetaEntry>(*it) : std::nullopt;
            if (!metadata::isImageMediaFromEntry(file.name, entry)) continue;
            const QString filePath = path::join(album, file.name);
            if (seen.contains(filePath)) continue;
            if (hashEntryReady(filePath, entry, config)) continue;
            seen.insert(filePath);
            allCandidates << filePath;
          }
        } catch (const Error &) {
        }
      }
    }
    // Phase 2: enqueue the entire finite candidate list atomically so hash-progress shows exact totals from 0 / N.
    if (!allCandidates.isEmpty() && !shuttingDown.load() && !rootConverting()) {
      enqueueHashBatch(allCandidates, TaskPriority::Low, true);
    }
    scanning = false;
  }).detach();
}

void tryEmitEnd() {
  if (shuttingDown.load()) return;
  const bool hashRunning = [] {
    std::lock_guard lock(hashQueue.mutex);
    return !hashQueue.queue.empty() || !hashQueue.inProgress.isEmpty();
  }();
  if (!preloaderRunning && !thumbWork.hasWork() && !metaWork.hasWork() && thumbWork.outstanding() == 0 && metaWork.outstanding() == 0) {
    doneThumbs = doneMeta = 0;
    currentStageValue = quint8(Stage::Idle);
    emitProgress(Stage::Idle, true);
    if (!hashRunning) scheduleThumbHashScan();
  }
}

void queueAlbumForHashing(const QString &dir) {
  if (outsideRoot(dir)) return;
  std::lock_guard lock(hashAlbumsMutex);
  thumbHashAlbums.insert(dir);
}

struct DiscoveredWork {
  std::vector<std::pair<QString, ThumbTask>> thumbs;
  std::vector<std::pair<QString, Unit>> meta;
  QStringList hashes;
};

void discoverDir(const QString &dir, const std::shared_ptr<std::atomic<bool>> &cancel, const AdvancedSettings &settings, DiscoveredWork &out) {
  if (!isDir(dir)) {
    qInfo("skip preload for missing album %s", qUtf8Printable(dir));
    return;
  }
  media_delete::recoverAlbum(dir);
  if (shuttingDown.load() || outsideRoot(dir) || rootConverting()) return;
  const QString thumbDir = path::join(dir, thumb::kThumbDir);
  // One level only: an album deleted from outside must stay deleted.
  createDerivedDir(thumbDir);
  thumb::removeLegacyPreviewLocks(thumbDir);
  metadata::prepareDatabase(dir);
  const album_db::Rows rows = album_db::readAllFiles(metadata::albumMetaPath(dir));
  const QString version = settings.thumbVersion();
  const HashConfig hashConfig = settings.hashConfig();
  const QSet<QString> hidden = metadata::hiddenHeicNames(dir);
  for (const DirEntry &file : readDir(dir)) {
    if (*cancel || shuttingDown.load() || rootConverting()) return;
    if (!file.isFile) continue;
    const QString filePath = path::join(dir, file.name);
    if (path::hasExtension(filePath, {"heic"}) && hidden.contains(file.name)) continue;
    if (!constants::isMedia(filePath)) continue;
    const auto rowIt = rows.constFind(file.name);
    const std::optional<FileMetaEntry> cached = rowIt != rows.cend() ? std::optional<FileMetaEntry>(*rowIt) : std::nullopt;
    const bool thumbStale = !(cached && thumb::cachedPreviewsCurrent(filePath, thumbDir, *cached, version));
    if (thumbStale) out.thumbs.emplace_back(filePath, ThumbTask{thumbDir});
    // A file whose preview was made from bytes of the same time and size (a copied or restored library) is checked by
    // its preview task, which keeps the stored metadata when the bytes match and asks for extraction when not.
    const bool sameContentCandidate = thumbStale && cached && cached->thumbVersion == version && cached->thumbSourceHash && cached->thumbSourceRevision &&
                                      cached->thumbSourceRevision->section(QLatin1Char('-'), 0, 1) == metadata::sourceRevision(filePath).value_or(QString()).section(QLatin1Char('-'), 0, 1);
    if (!sameContentCandidate && !(cached && metadata::metadataCacheCurrentWithSettings(filePath, *cached, settings))) {
      out.meta.emplace_back(filePath, Unit{});
    }
    if (metadata::isImageMediaFromEntry(file.name, cached) && !hashEntryReady(filePath, cached, hashConfig)) {
      out.hashes << filePath;
    }
  }
}

// A file moved, deleted or rewritten while it was processed did not fail: its new state is processed on its own.
bool sourceUnchanged(const QString &file, const std::optional<QString> &source) {
  if (!source) return false;
  try {
    return metadata::sourceRevision(file) == source;
  } catch (const std::exception &) {
    return false;
  }
}

void startThumbWorker() {
  if (shuttingDown.load()) return;
  const size_t desired = std::clamp<size_t>(readSettings().preload.thumbWorkers, 1, 32);
  for (;;) {
    {
      std::lock_guard lock(thumbWork.mutex);
      if (thumbWork.startedWorkers >= desired) return;
      ++thumbWork.startedWorkers;
    }
    std::thread([] {
      WorkerLease lease;
      setLowPriorityCurrentThread();
      metadata::BackgroundMetadataWrites background;
      for (;;) {
        auto next = thumbWork.nextTaskBlocking([] { return std::clamp<size_t>(readSettings().preload.thumbWorkers, 1, 32); });
        if (!next) return;
        auto [file, task] = std::move(*next);
        const AdvancedSettings settings = readSettings();
        if (outsideRoot(file) || rootConverting() || !isFile(file) || metadata::isThumbFailed(file)) {
          ++doneThumbs;
          thumbWork.markDone(file);
          emitProgress(std::nullopt);
          continue;
        }
        const auto source = metadata::sourceRevision(file);
        try {
          thumb::ensureThumbWithSettings(file, task.thumbDir, settings);
          emitProcessed(file, "thumbnail");
        } catch (const std::exception &e) {
          if (!sourceUnchanged(file, source)) {
            qInfo("Thumbnail skipped, %s was moved or changed meanwhile", qUtf8Printable(file));
          } else {
            qWarning("Failed to generate thumbnail %s: %s", qUtf8Printable(file), e.what());
            try {
              metadata::markThumbFailed(file, *source, settings.processingVersion());
              emitProcessed(file, "thumbnail-failed");
            } catch (const std::exception &) {
            }
          }
        }
        // Metadata left to this task (see discoverDir) is extracted when the stored one did not carry over.
        try {
          if (!shuttingDown.load() && !rootConverting()) {
            if (const auto entry = metadata::readFileEntry(file); isFile(file) && !(entry && metadata::metadataCacheCurrentWithSettings(file, *entry, settings))) {
              enqueueMetaTask(file, false, TaskPriority::Low);
            }
          }
        } catch (const std::exception &) {
        }
        const bool retry = !shuttingDown.load() && settings.processingVersion() != readSettings().processingVersion();
        if (!retry) ++doneThumbs;
        thumbWork.markDone(file, retry ? std::optional(task) : std::nullopt);
        emitProgress(std::nullopt);
      }
    }).detach();
  }
}

void startMetaWorker() {
  if (shuttingDown.load()) return;
  const size_t desired = std::clamp<size_t>(readSettings().preload.metaWorkers, 1, 32);
  for (;;) {
    {
      std::lock_guard lock(metaWork.mutex);
      if (metaWork.startedWorkers >= desired) return;
      ++metaWork.startedWorkers;
    }
    std::thread([] {
      WorkerLease lease;
      setLowPriorityCurrentThread();
      metadata::BackgroundMetadataWrites background;
      for (;;) {
        auto next = metaWork.nextTaskBlocking([] { return std::clamp<size_t>(readSettings().preload.metaWorkers, 1, 32); });
        if (!next) return;
        auto [file, unit] = std::move(*next);
        Q_UNUSED(unit);
        if (outsideRoot(file) || rootConverting() || !isFile(file) || metadata::isMetaFailed(file)) {
          ++doneMeta;
          metaWork.markDone(file);
          emitProgress(std::nullopt);
          continue;
        }
        const auto source = metadata::sourceRevision(file);
        const AdvancedSettings settings = readSettings();
        const QString version = settings.processingVersion();
        try {
          metadata::getFileMetadataCachedWithSettings(file, settings);
          emitProcessed(file, "metadata");
        } catch (const std::exception &e) {
          if (!sourceUnchanged(file, source)) {
            qInfo("Metadata skipped, %s was moved or changed meanwhile", qUtf8Printable(file));
          } else {
            qWarning("Failed to extract metadata %s: %s", qUtf8Printable(file), e.what());
            try {
              metadata::markMetaFailed(file, *source, version);
            } catch (const std::exception &) {
            }
          }
        }
        const bool retry = !shuttingDown.load() && version != readSettings().processingVersion();
        if (!retry) ++doneMeta;
        metaWork.markDone(file, retry ? std::optional(Unit{}) : std::nullopt);
        emitProgress(std::nullopt);
      }
    }).detach();
  }
}

std::optional<std::tuple<QString, Clock::time_point, AdvancedSettings>> nextHashTask() {
  std::unique_lock lock(hashQueue.mutex);
  for (;;) {
    if (shuttingDown.load()) return std::nullopt;
    const AdvancedSettings settings = readSettings();
    if (!hashQueue.queue.empty() && hashQueue.runningTasks.size() < std::clamp<size_t>(settings.preload.hashWorkers, 1, 32)) {
      const QString file = hashQueue.queue.popFront()->first;
      hashQueue.inProgress.insert(file);
      hashQueue.cv.notify_all();
      const auto started = Clock::now();
      hashQueue.runningTasks.emplace(file, started);
      hashQueue.inProgressStarted.insert(file, started);
      Q_UNUSED(hashTaskTimeout(settings));
      return std::make_tuple(file, started, settings);
    }
    hashQueue.cv.wait(lock);
  }
}

std::pair<size_t, size_t> markHashDone(const QString &file, Clock::time_point started) {
  bool empty = false;
  size_t done, total;
  {
    std::lock_guard lock(hashQueue.mutex);
    hashQueue.runningTasks.erase({file, started});
    hashQueue.cv.notify_all();
    if (hashQueue.inProgressStarted.value(file) != started) {
      total = hashQueue.total();
      return {std::min(hashQueue.done, total), total};
    }
    hashQueue.inProgress.remove(file);
    hashQueue.inProgressStarted.remove(file);
    ++hashQueue.done;
    empty = hashQueue.queue.empty() && hashQueue.inProgress.isEmpty();
    total = hashQueue.total();
    done = std::min(hashQueue.done, total);
  }
  hashQueue.cv.notify_all();
  if (empty && !shuttingDown.load()) tryEmitEnd();
  return {done, total};
}

void startThumbHashWorker() {
  if (shuttingDown.load()) return;
  const size_t desired = std::clamp<size_t>(readSettings().preload.hashWorkers, 1, 32);
  for (;;) {
    {
      std::lock_guard lock(hashQueue.mutex);
      if (hashQueue.startedWorkers >= desired) return;
      ++hashQueue.startedWorkers;
    }
    std::thread([] {
      WorkerLease lease;
      setLowPriorityCurrentThread();
      metadata::BackgroundMetadataWrites background;
      for (;;) {
        auto next = nextHashTask();
        if (!next) return;
        auto [original, started, settings] = std::move(*next);
        if (outsideRoot(original) || rootConverting() || !isFile(original)) {
          const auto [done, total] = markHashDone(original, started);
          emitHashEvent(done, total);
          continue;
        }
        const HashConfig config = settings.hashConfig();
        if (const auto cached = metadata::loadAlbumFileHash(original); cached && cached->version == config.hashVersion && cached->bits.value_or(config.bits) == config.bits) {
          const auto [done, total] = markHashDone(original, started);
          emitHashEvent(done, total);
          continue;
        }
        try {
          duplicates::computeHashForFile(original, config, settings);
        } catch (const std::exception &) {
        }
        const auto [done, total] = markHashDone(original, started);
        emitHashEvent(done, total);
        if (!shuttingDown.load() && settings.preload.thumbHashQueueDelayMs > 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds(settings.preload.thumbHashQueueDelayMs));
        }
      }
    }).detach();
  }
}
}  // namespace

bool artifactsMissing(const QString &dir) {
  return !exists(path::join(dir, thumb::kThumbDir)) || !exists(metadata::albumMetaPath(dir));
}

bool setActiveRoot(const QString &newRoot) {
  {
    std::lock_guard lock(rootMutex);
    if (activeRoot && *activeRoot == newRoot) return false;
    activeRoot = newRoot;
  }
  resetPreloadState();
  return true;
}

bool enqueueThumbTask(const QString &file, const QString &thumbDir, bool, TaskPriority priority) {
  if (!thumbWork.enqueue(file, ThumbTask{thumbDir}, priority)) return false;
  emitProgress(std::nullopt);
  startThumbWorker();
  return true;
}

bool enqueueMetaTask(const QString &file, bool, TaskPriority priority) {
  if (!metaWork.enqueue(file, Unit{}, priority)) return false;
  emitProgress(std::nullopt);
  startMetaWorker();
  return true;
}

void enqueuePreload(const QString &dir) {
  if (shuttingDown.load() || !qaPathAllowed(dir) || outsideRoot(dir)) return;
  const bool missing = artifactsMissing(dir);
  const QString version = readSettings().processingVersion();
  {
    std::lock_guard lock(preloadedMutex);
    if (preloaded.value(dir) == version && !missing && preloaded.contains(dir)) return;
    preloaded.remove(dir);
  }
  {
    std::lock_guard lock(queueMutex);
    if (std::find(preloadQueue.begin(), preloadQueue.end(), dir) != preloadQueue.end()) return;
    preloadQueue.push_back(dir);
  }
  if (preloaderRunning) emitProgress(std::nullopt);
}

void enqueueChangedFiles(const QString &dir, const QStringList &paths) {
  if (shuttingDown.load() || !qaPathAllowed(dir) || outsideRoot(dir) || rootConverting()) return;
  const QString thumbDir = path::join(dir, thumb::kThumbDir);
  for (const QString &file : paths) {
    enqueueThumbTask(file, thumbDir, false, TaskPriority::High);
    enqueueMetaTask(file, false, TaskPriority::High);
  }
  queueAlbumForHashing(dir);
}

void enableEvents() { eventsOn = true; }

void startPreloaderWorker() {
  eventsOn = true;
  if (shuttingDown.load() || rootConverting()) return;
  if (preloaderRunning.exchange(true)) return;
  {
    std::lock_guard lock(emitMutex);
    lastEmit.reset();
  }
  if (!thumbWork.hasWork() && !metaWork.hasWork()) doneThumbs = doneMeta = 0;
  std::thread([] {
    WorkerLease lease;
    setLowPriorityCurrentThread();
    for (;;) {
      if (shuttingDown.load() || rootConverting()) {
        preloaderRunning = false;
        return;
      }
      // Phase 1: Drain ALL queued albums and collect the complete candidate list before releasing workers,
      // so the UI immediately sees finite final counts (0 / N) instead of endlessly climbing totals.
      std::vector<QString> batch;
      {
        std::lock_guard lock(queueMutex);
        while (!preloadQueue.empty()) {
          batch.push_back(std::move(preloadQueue.front()));
          preloadQueue.pop_front();
        }
        if (batch.empty()) preloaderRunning = false;
      }
      if (batch.empty()) {
        tryEmitEnd();
        return;
      }

      const AdvancedSettings settings = readSettings();
      const QString version = settings.processingVersion();
      std::vector<std::vector<std::pair<QString, ThumbTask>>> thumbBuckets;
      std::vector<std::vector<std::pair<QString, Unit>>> metaBuckets;
      QStringList discoveredHashes;
      for (const QString &dir : batch) {
        if (shuttingDown.load() || rootConverting()) break;
        std::shared_ptr<std::atomic<bool>> cancel;
        {
          std::lock_guard rootLock(rootMutex);
          bool done;
          {
            std::lock_guard lock(preloadedMutex);
            done = preloaded.contains(dir) && preloaded.value(dir) == version;
          }
          if ((activeRoot && !path::startsWith(dir, *activeRoot)) || done) continue;
          cancel = std::make_shared<std::atomic<bool>>(false);
          std::lock_guard lock(cancelMutex);
          currentCancel.emplace(dir, cancel);
        }
        DiscoveredWork albumWork;
        QString error;
        try {
          discoverDir(dir, cancel, settings, albumWork);
        } catch (const std::exception &e) {
          error = QString::fromUtf8(e.what());
        }
        {
          std::lock_guard lock(cancelMutex);
          currentCancel.reset();
        }
        std::lock_guard lock(preloadedMutex);
        if (*cancel || shuttingDown.load() || rootConverting()) continue;
        if (error.isEmpty()) {
          preloaded.insert(dir, version);
          if (!albumWork.thumbs.empty()) thumbBuckets.push_back(std::move(albumWork.thumbs));
          if (!albumWork.meta.empty()) metaBuckets.push_back(std::move(albumWork.meta));
          discoveredHashes += albumWork.hashes;
        } else {
          qWarning("Failed to preload %s: %s", qUtf8Printable(dir), qUtf8Printable(error));
        }
      }

      if (shuttingDown.load() || rootConverting()) {
        preloaderRunning = false;
        return;
      }

      // Interleave candidates in 16-item chunks per album so DerivedWriter batches multiple rows into one
      // album.sqlite transaction while still spreading large albums fairly across the library.
      auto interleave = [](auto &buckets) {
        using Item = typename std::decay_t<decltype(buckets)>::value_type::value_type;
        constexpr size_t kChunk = 16;
        size_t total = 0, maxLen = 0;
        for (const auto &b : buckets) {
          total += b.size();
          maxLen = std::max(maxLen, b.size());
        }
        std::vector<Item> out;
        out.reserve(total);
        for (size_t base = 0; base < maxLen; base += kChunk)
          for (auto &b : buckets)
            for (size_t i = base; i < std::min(base + kChunk, b.size()); ++i) out.push_back(std::move(b[i]));
        return out;
      };

      // Phase 2: Push all discovered candidates into the shared atomic work queues in one shot, emit exact
      // finite progress totals, and launch/wake bounded worker pools.
      const size_t addedThumbs = thumbWork.enqueueBatch(interleave(thumbBuckets), TaskPriority::Low);
      const size_t addedMeta = metaWork.enqueueBatch(interleave(metaBuckets), TaskPriority::Low);
      if (!discoveredHashes.isEmpty()) {
        std::lock_guard lock(hashAlbumsMutex);
        for (const QString &file : discoveredHashes) pendingHashCandidates.insert(file);
      }
      if (addedThumbs > 0 || addedMeta > 0) {
        emitProgress(std::nullopt, true);
        if (addedThumbs > 0) startThumbWorker();
        if (addedMeta > 0) startMetaWorker();
      }
    }
  }).detach();
}

void dropPreloadForPath(const QString &prefix) {
  // An in-flight pass must not mark the album done: its queued work is trimmed below.
  {
    std::lock_guard lock(cancelMutex);
    if (currentCancel && path::startsWith(currentCancel->first, prefix)) *currentCancel->second = true;
  }
  {
    std::lock_guard lock(queueMutex);
    preloadQueue.erase(std::remove_if(preloadQueue.begin(), preloadQueue.end(), [&](const QString &p) { return path::startsWith(p, prefix); }), preloadQueue.end());
  }
  {
    std::lock_guard lock(preloadedMutex);
    for (auto it = preloaded.begin(); it != preloaded.end();) it = path::startsWith(it.key(), prefix) ? preloaded.erase(it) : std::next(it);
  }
  if (thumbWork.trimPrefix(prefix)) emitProgress(std::nullopt);
  if (metaWork.trimPrefix(prefix)) emitProgress(std::nullopt);
  std::optional<std::pair<size_t, size_t>> hashTotals;
  {
    std::lock_guard lock(hashQueue.mutex);
    if (hashQueue.queue.trimPrefix(prefix) > 0) {
      if (hashQueue.queue.empty() && hashQueue.inProgress.isEmpty()) hashQueue.done = 0;
      const size_t total = hashQueue.total();
      hashTotals.emplace(std::min(hashQueue.done, total), total);
      hashQueue.cv.notify_all();
    }
  }
  if (hashTotals) emitHashEvent(hashTotals->first, hashTotals->second);
  std::lock_guard lock(hashAlbumsMutex);
  for (auto it = thumbHashAlbums.begin(); it != thumbHashAlbums.end();) it = path::startsWith(*it, prefix) ? thumbHashAlbums.erase(it) : std::next(it);
  for (auto it = pendingHashCandidates.begin(); it != pendingHashCandidates.end();) it = path::startsWith(*it, prefix) ? pendingHashCandidates.erase(it) : std::next(it);
}

bool isPreloading() { return preloaderRunning || thumbWork.outstanding() > 0 || metaWork.outstanding() > 0; }

void applyWorkerLimits() {
  if (shuttingDown.load()) return;
  // Wake parked workers on a limit increase even if no new path is enqueued.
  {
    std::lock_guard lock(thumbWork.mutex);
    thumbWork.cv.notify_all();
  }
  {
    std::lock_guard lock(metaWork.mutex);
    metaWork.cv.notify_all();
  }
  {
    std::lock_guard lock(hashQueue.mutex);
    hashQueue.cv.notify_all();
  }
  if (thumbWork.hasWork()) startThumbWorker();
  if (metaWork.hasWork()) startMetaWorker();
  bool hashWork;
  {
    std::lock_guard lock(hashQueue.mutex);
    hashWork = !hashQueue.queue.empty() || !hashQueue.inProgress.isEmpty();
  }
  if (hashWork) startThumbHashWorker();
}

bool lockUntilPreloaded() {
  if (isPreloading()) {
    eventsOn = true;
    while (isPreloading() && !shuttingDown.load()) {
      emitProgress(std::nullopt);
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  return true;
}

void setAllowOpen(bool allow) {
  eventsOn = true;
  allowOpen = allow;
  if (allow) {
    size_t done, total;
    {
      std::lock_guard lock(hashQueue.mutex);
      total = hashQueue.total();
      done = std::min(hashQueue.done, total);
    }
    if (total > 0) emitHashEvent(done, total);
  }
}

void shutdown() {
  shuttingDown = true;
  {
    std::lock_guard lock(cancelMutex);
    if (currentCancel) *currentCancel->second = true;
  }
  {
    std::lock_guard lock(queueMutex);
    preloadQueue.clear();
  }
  {
    std::lock_guard lock(hashAlbumsMutex);
    thumbHashAlbums.clear();
    pendingHashCandidates.clear();
  }
  thumbWork.clear();
  metaWork.clear();
  {
    std::lock_guard lock(hashQueue.mutex);
    hashQueue.queue.clear();
    hashQueue.cv.notify_all();
  }
  bool drained = false;
  {
    std::unique_lock lock(lifecycleMutex);
    drained = lifecycleCv.wait_for(lock, std::chrono::seconds(3), [] { return activeWorkers == 0; });
  }
  if (drained) {
    {
      std::lock_guard lock(thumbWork.mutex);
      thumbWork.startedWorkers = 0;
    }
    {
      std::lock_guard lock(metaWork.mutex);
      metaWork.startedWorkers = 0;
    }
    {
      std::lock_guard lock(hashQueue.mutex);
      hashQueue.startedWorkers = 0;
      hashQueue.done = 0;
    }
    doneThumbs = doneMeta = conversionsTotal = conversionsDone = 0;
    preloaderRunning = false;
    currentStageValue = quint8(Stage::Idle);
    shuttingDown = false;
  }
}

}  // namespace core::preload
