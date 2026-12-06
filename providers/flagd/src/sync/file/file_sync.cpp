#include "file_sync.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "flagd/configuration.h"
#include "openfeature/evaluation_context.h"

namespace flagd {

namespace {

constexpr std::string_view kSupportedExtension = ".json";

// Poll interval used when the configured one is not positive.
constexpr int kDefaultPollIntervalMs = 1000;

// When the file disappears, StatFile() is retried up to kReAddMaxAttempts
// times, kReAddBackoff apart (about one second in total), to survive a
// non-atomic replacement of the file (delete then recreate).
constexpr int kReAddMaxAttempts = 6;
constexpr std::chrono::milliseconds kReAddBackoff{200};

std::string ToLower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char chr) { return std::tolower(chr); });
  return value;
}

// Checks that `path` exists and is a regular file (symlinks are followed).
absl::Status CheckRegularFile(const std::string& path) {
  std::error_code error;
  std::filesystem::file_status status = std::filesystem::status(path, error);
  if (error) {
    return absl::ErrnoToStatus(
        error.value(),
        absl::StrCat("Cannot access flag source file '", path, "'"));
  }
  if (status.type() == std::filesystem::file_type::not_found) {
    return absl::NotFoundError(
        absl::StrCat("Flag source file '", path, "' does not exist"));
  }
  if (status.type() != std::filesystem::file_type::regular) {
    return absl::FailedPreconditionError(
        absl::StrCat("Flag source '", path, "' is not a regular file"));
  }
  return absl::OkStatus();
}

// The file format is selected by extension, as in other flagd providers. Only
// JSON is supported.
absl::Status CheckExtension(const std::string& path) {
  std::string extension =
      ToLower(std::filesystem::path(path).extension().string());
  if (extension != kSupportedExtension) {
    return absl::InvalidArgumentError(
        absl::StrCat("Unsupported file format for flag source file '", path,
                     "': extension '", extension, "', only '",
                     kSupportedExtension, "' is supported"));
  }
  return absl::OkStatus();
}

// Returns a status for the current errno, falling back to EIO when errno was
// not set by the failed operation.
absl::Status CurrentErrnoToStatus(std::string_view message) {
  return absl::ErrnoToStatus(errno != 0 ? errno : EIO, message);
}

absl::StatusOr<std::string> ReadFile(const std::string& path) {
  errno = 0;
  std::ifstream file(path, std::ios::in | std::ios::binary);
  if (!file.is_open()) {
    return CurrentErrnoToStatus(
        absl::StrCat("Cannot open flag source file '", path, "'"));
  }

  std::ostringstream content;
  content << file.rdbuf();
  if (file.bad()) {
    return CurrentErrnoToStatus(
        absl::StrCat("Cannot read flag source file '", path, "'"));
  }
  return content.str();
}

}  // namespace

FileSync::FileSync(const FlagdProviderConfig& config)
    : path_(config.GetOfflineFlagSourcePath().value_or("")),
      poll_interval_(config.GetOfflinePollIntervalMs() > 0
                         ? config.GetOfflinePollIntervalMs()
                         : kDefaultPollIntervalMs) {}

FileSync::~FileSync() {
  absl::Status status = Shutdown();
  if (!status.ok()) {
    LOG(ERROR) << "Error during FileSync shutdown: " << status;
  }
}

absl::Status FileSync::Init(const openfeature::EvaluationContext& /*ctx*/) {
  std::scoped_lock lock(lifecycle_mutex_);
  if (shutdown_) {
    return absl::FailedPreconditionError("FileSync has been shut down");
  }
  if (initialized_) {
    return absl::OkStatus();
  }
  if (path_.empty()) {
    return absl::InvalidArgumentError("Offline flag source path is empty");
  }

  // The attributes are captured before the file is read, so a change made
  // while it is being read is picked up by the first poll.
  absl::StatusOr<FileInfo> file_info = StatFile();
  if (!file_info.ok()) {
    LOG(ERROR) << "FileSync initialization failed: " << file_info.status();
    return file_info.status();
  }

  absl::StatusOr<LoadResult> result = LoadFile();
  if (!result.ok()) {
    LOG(ERROR) << "FileSync initialization failed: " << result.status();
    return result.status();
  }

  last_file_info_ = *file_info;
  watcher_ = std::thread(&FileSync::Watch, this);
  initialized_ = true;
  LOG(INFO) << "FileSync initialized from '" << path_ << "' with "
            << result->current_flags->size() << " flag(s); polling every "
            << poll_interval_.count() << "ms";
  return absl::OkStatus();
}

absl::Status FileSync::Shutdown() {
  std::thread watcher;
  {
    std::scoped_lock lock(lifecycle_mutex_);
    shutdown_ = true;
    watcher = std::move(watcher_);
  }
  lifecycle_cv_.notify_all();
  if (watcher.joinable()) {
    if (watcher.get_id() == std::this_thread::get_id()) {
      watcher.detach();
    } else {
      watcher.join();
    }
  }
  return absl::OkStatus();
}

bool FileSync::WaitForShutdown(std::chrono::milliseconds duration) {
  std::unique_lock lock(lifecycle_mutex_);
  return lifecycle_cv_.wait_for(lock, duration, [this] { return shutdown_; });
}

absl::StatusOr<FileSync::FileInfo> FileSync::StatFile() const {
  std::error_code error;
  std::filesystem::file_status status = std::filesystem::status(path_, error);
  if (status.type() == std::filesystem::file_type::not_found) {
    return absl::NotFoundError(
        absl::StrCat("Flag source file '", path_, "' does not exist"));
  }
  if (error) {
    return absl::ErrnoToStatus(
        error.value(),
        absl::StrCat("Cannot access flag source file '", path_, "'"));
  }

  FileInfo info;
  info.permissions = status.permissions();
  info.modification_time = std::filesystem::last_write_time(path_, error);
  if (error) {
    return absl::ErrnoToStatus(
        error.value(),
        absl::StrCat("Cannot access flag source file '", path_, "'"));
  }
  return info;
}

void FileSync::Reload() {
  absl::StatusOr<LoadResult> result = LoadFile();
  if (!result.ok()) {
    LOG(ERROR) << "Failed to reload flags, keeping the last loaded flags: "
               << result.status();
    // TODO(#89): emit PROVIDER_ERROR
    return;
  }
  LOG(INFO) << "Reloaded " << result->current_flags->size() << " flag(s) from '"
            << path_ << "'";
  // TODO(#89): emit PROVIDER_CONFIGURATION_CHANGED with the keys that differ
  // between result->previous_flags and result->current_flags.
}

absl::StatusOr<FileSync::FileInfo> FileSync::WaitForFileToReappear() {
  absl::StatusOr<FileInfo> info = StatFile();
  for (int attempt = 1; attempt < kReAddMaxAttempts && !info.ok(); ++attempt) {
    if (WaitForShutdown(kReAddBackoff)) {
      return absl::CancelledError("FileSync is shutting down");
    }
    info = StatFile();
  }
  return info;
}

void FileSync::Watch() {
  while (!WaitForShutdown(poll_interval_)) {
    absl::StatusOr<FileInfo> info = StatFile();

    if (absl::IsNotFound(info.status())) {
      // The file may be in the middle of a non-atomic replacement (deleted
      // then recreated), so retry for a short window before giving up.
      info = WaitForFileToReappear();
      if (absl::IsCancelled(info.status())) {
        return;
      }
      if (!info.ok()) {
        LOG(ERROR) << "Flag source file '" << path_
                   << "' may have been deleted, keeping the last loaded flags "
                      "and stopping the file watcher: "
                   << info.status();
        // TODO(#89): emit PROVIDER_ERROR
        return;
      }
      last_file_info_ = *info;
      Reload();
      continue;
    }

    if (!info.ok()) {
      LOG(ERROR) << "Stopping the file watcher, keeping the last loaded flags: "
                 << info.status();
      return;
    }

    // Only a newer modification time triggers a reload. Any change of the
    // attributes (including a modification time moving backwards or a
    // permission change) is remembered so later polls compare against it.
    bool modified = info->modification_time > last_file_info_.modification_time;
    if (info->modification_time != last_file_info_.modification_time ||
        info->permissions != last_file_info_.permissions) {
      last_file_info_ = *info;
    }
    if (modified) {
      Reload();
    }
  }
}

absl::StatusOr<FileSync::LoadResult> FileSync::LoadFile() {
  if (absl::Status status = CheckRegularFile(path_); !status.ok()) {
    return status;
  }
  if (absl::Status status = CheckExtension(path_); !status.ok()) {
    return status;
  }

  absl::StatusOr<std::string> content = ReadFile(path_);
  if (!content.ok()) {
    return content.status();
  }
  if (content->empty()) {
    return absl::InvalidArgumentError(
        absl::StrCat("Flag source file '", path_, "' is empty"));
  }

  nlohmann::json json = nlohmann::json::parse(*content, nullptr,
                                              /*allow_exceptions=*/false);
  if (json.is_discarded()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Flag source file '", path_, "' does not contain valid JSON"));
  }

  LoadResult result;
  result.previous_flags = GetFlags();
  if (absl::Status status = UpdateFlags(json); !status.ok()) {
    return absl::Status(status.code(),
                        absl::StrCat("Flag source file '", path_,
                                     "' is invalid: ", status.message()));
  }
  result.current_flags = GetFlags();
  return result;
}

}  // namespace flagd
