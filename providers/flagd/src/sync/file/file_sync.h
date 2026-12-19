#ifndef CPP_SDK_FLAGD_SYNC_FILE_SYNC_H_
#define CPP_SDK_FLAGD_SYNC_FILE_SYNC_H_

#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>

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
// stored.
//
// Shutdown() returns the sync to its uninitialized state (like GrpcSync), so
// Init() can be called again afterwards and reads the file again.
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

  // Reads, parses and validates the file and, on success, replaces the stored
  // flags. On failure the previously stored flags are left untouched.
  absl::StatusOr<LoadResult> LoadFile();

  const std::string path_;

  std::mutex lifecycle_mutex_;
  bool initialized_ = false;
};

}  // namespace flagd

#endif  // CPP_SDK_FLAGD_SYNC_FILE_SYNC_H_
