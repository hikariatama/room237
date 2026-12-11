#pragma once
#include "fs.h"

#include <QIODevice>
#include <QStringList>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace core {

// QA runs of qt/tests. Only builds with the QA driver honour ROOM237_QA_PORT.
bool qaRun();
bool qaPathAllowed(const QString &path);

extern std::mutex mediaMoveLock;
extern std::mutex storeWriteLock;

// Shared budget across imports, background workers and foreground requests.
class DecodePermit {
public:
  DecodePermit();
  ~DecodePermit();
  DecodePermit(const DecodePermit &) = delete;
  DecodePermit &operator=(const DecodePermit &) = delete;
};

// Bounded counting semaphore; held for the lifetime of a Permit.
class Budget {
public:
  explicit Budget(int limit) : limit_(limit) {}
  void acquire();
  void release();
  class Permit {
  public:
    explicit Permit(Budget &budget) : budget_(&budget) { budget.acquire(); }
    ~Permit() { if (budget_) budget_->release(); }
    Permit(Permit &&other) noexcept : budget_(other.budget_) { other.budget_ = nullptr; }
    Permit(const Permit &) = delete;
    Permit &operator=(const Permit &) = delete;
  private:
    Budget *budget_;
  };
private:
  std::mutex mutex_;
  std::condition_variable available_;
  int used_ = 0, limit_;
};

struct ProcessResult {
  int exitCode = -1;
  bool success = false;
  QByteArray stdoutBytes, stderrBytes;
};
QString ffmpegPath();
// Runs to completion or kills the process at the timeout ("process timed out").
ProcessResult runProcess(const QString &program, const QStringList &arguments, int timeoutMs);
// As above, and fails with the process's standard error when it does not exit successfully.
ProcessResult runChecked(const QString &program, const QStringList &arguments, int timeoutMs);
// Streams `input` to the process's standard input (FFmpeg reads "pipe:0"), so plaintext never touches the disk.
ProcessResult runWithInput(const QString &program, const QStringList &arguments, QIODevice &input, int timeoutMs, qint64 stdoutLimit = 64 << 20);
// Complete binary stdout or an error, never a diagnostic-prefix truncation. The caller supplies its existing
// consumer budget (64 MiB for cached WebP previews, 1 GiB for the display PNG fallback).
ProcessResult runBinaryProcess(const QString &program, const QStringList &arguments, int timeoutMs, qint64 stdoutLimit, QIODevice *input = nullptr, int startTimeoutMs = 30000);
struct FfmpegSettings;
QStringList ffmpegTuning(bool isVideo);  // -hwaccel and -threads from the current settings.
QStringList ffmpegTuning(bool isVideo, const FfmpegSettings &settings);
// ffmpeg-sidecar's FfmpegCommand defaults, which every earlier preview command carried.
inline QStringList ffmpegCommandPrefix() { return {QStringLiteral("-loglevel"), QStringLiteral("level+info")}; }
int ffmpegTimeoutMs();

void setLowPriorityCurrentThread();
QString fileManagerName();
QString canonicalizeDirectory(const QString &directory);

inline size_t defaultParallelism(size_t minWorkers = 4, size_t maxWorkers = 16) {
  const unsigned hw = std::thread::hardware_concurrency();
  return std::clamp<size_t>(hw ? size_t(hw) : minWorkers, minWorkers, maxWorkers);
}

// Lightweight parallel-for without QtConcurrent; runs inline for <= 1 item or 1 worker.
template <typename Fn>
void parallelFor(size_t count, size_t maxWorkers, Fn &&fn) {
  if (count == 0) return;
  const size_t workers = std::min(count, std::max<size_t>(1, maxWorkers));
  if (workers <= 1) {
    for (size_t i = 0; i < count; ++i) fn(i);
    return;
  }
  std::atomic<size_t> next{0};
  std::vector<std::thread> pool;
  pool.reserve(workers - 1);
  auto run = [&] {
    for (;;) {
      const size_t idx = next.fetch_add(1, std::memory_order_relaxed);
      if (idx >= count) break;
      fn(idx);
    }
  };
  for (size_t t = 1; t < workers; ++t) pool.emplace_back(run);
  run();
  for (std::thread &t : pool) t.join();
}

}  // namespace core
