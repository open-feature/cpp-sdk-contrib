#ifndef CPP_SDK_FLAGD_SYNC_FILE_SYNC_H_
#define CPP_SDK_FLAGD_SYNC_FILE_SYNC_H_

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "flagd/configuration.h"
#include "flagd/sync/sync.h"
#include "openfeature/evaluation_context.h"

namespace flagd {

// FileSync implements the flagd File Resolver (offline mode): flag definitions
// are read from a local JSON file given by
// FlagdProviderConfig::GetOfflineFlagSourcePath() instead of being streamed
// from a flagd instance.
//
// Init() reads and validates the file and fails with a descriptive status if
// the path is empty, the file does not exist, is not a regular file, cannot
// be read, does not have a ".json" extension, is empty, is not valid JSON or
// does not pass flag configuration validation. On failure no flags are
// stored and the file is not watched.
//
// After a successful Init() a background thread polls the file every
// FlagdProviderConfig::GetOfflinePollIntervalMs() milliseconds and reloads it
// when its modification time is newer than the last one seen, or unchanged
// but with a different size (so a partially written file read in the same
// timestamp tick is retried). A reload that
// fails keeps the last successfully loaded flags. If the file disappears, the
// watcher retries for a short window (to tolerate non-atomic replacements)
// and then stops watching; any other error accessing the file also stops the
// watcher. Both match the behaviour of the Go flagd provider.
//
// Shutdown() stops the watcher and returns the sync to its uninitialized
// state (like GrpcSync), so Init() can be called again afterwards; it reads
// the file again and starts a new watcher.
class FileSync final : public FlagSync {
 public:
  explicit FileSync(const FlagdProviderConfig& config);
  ~FileSync() override;

  FileSync(const FileSync&) = delete;
  FileSync& operator=(const FileSync&) = delete;

  absl::Status Init(const openfeature::EvaluationContext& ctx) override;
  absl::Status Shutdown() override;

 private:
  // Flag snapshots before and after a successful load. Both are kept so that
  // the changed flag keys can be computed once provider events are supported.
  struct LoadResult {
    std::shared_ptr<const nlohmann::json> previous_flags;
    std::shared_ptr<const nlohmann::json> current_flags;
  };

  // File attributes used to detect changes.
  struct FileInfo {
    std::filesystem::file_time_type modification_time;
    std::uintmax_t size = 0;
  };

  // Reads, parses and validates the file and, on success, replaces the stored
  // flags. On failure the previously stored flags are left untouched.
  absl::StatusOr<LoadResult> LoadFile();

  // Returns the attributes of the file, or an error if it cannot be accessed
  // (kNotFound if it does not exist).
  absl::StatusOr<FileInfo> StatFile() const;

  // Loads the file from the watcher thread and logs the outcome.
  void Reload();

  // Main loop of the watcher thread.
  void Watch();

  // Waits for `duration` or until shutdown is requested. Returns true if
  // shutdown was requested.
  bool WaitForShutdown(std::chrono::milliseconds duration);

  // Called when the watched file has disappeared. Retries StatFile() a few
  // times to tolerate a non-atomic replacement (delete then recreate). Only
  // kNotFound is retried; any other error is returned immediately.
  // Returns the attributes of the file if it reappeared, or the last error.
  // Returns a kCancelled status if shutdown was requested while waiting.
  absl::StatusOr<FileInfo> WaitForFileToReappear();

  const std::string path_;
  const std::chrono::milliseconds poll_interval_;

  // Only accessed by Init() before the watcher thread starts, and by the
  // watcher thread afterwards.
  FileInfo last_file_info_{};

  std::mutex lifecycle_mutex_;
  std::condition_variable lifecycle_cv_;
  bool initialized_ = false;
  // Set by Shutdown() to stop the watcher thread; cleared by Init() before a
  // new watcher is started.
  bool stop_watching_ = false;
  // True while a Shutdown() call is joining the watcher thread. Concurrent
  // Shutdown() and Init() calls wait on lifecycle_cv_ until it is cleared.
  bool shutting_down_ = false;
  std::thread watcher_;
};

}  // namespace flagd

#endif  // CPP_SDK_FLAGD_SYNC_FILE_SYNC_H_
