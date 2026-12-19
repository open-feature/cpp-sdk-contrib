#include "file_sync.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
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

// Size of the chunks in which the file is read.
constexpr size_t kReadBufferSize = 4096;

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
  if (status.type() == std::filesystem::file_type::not_found ||
      error == std::errc::no_such_file_or_directory ||
      error == std::errc::not_a_directory) {
    return absl::NotFoundError(
        absl::StrCat("Flag source file '", path, "' does not exist"));
  }
  if (error) {
    return absl::ErrnoToStatus(
        error.value(),
        absl::StrCat("Cannot access flag source file '", path, "'"));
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

// Returns a status for `error_number`, which must be captured right after the
// failing call. Falls back to EIO when the call did not set errno.
absl::Status ErrnoToStatusOrEio(int error_number, std::string_view message) {
  return absl::ErrnoToStatus(error_number != 0 ? error_number : EIO, message);
}

absl::StatusOr<std::string> ReadFile(const std::string& path) {
  errno = 0;
  std::ifstream file(path, std::ios::in | std::ios::binary);
  if (!file.is_open()) {
    const int open_errno = errno;
    return ErrnoToStatusOrEio(
        open_errno, absl::StrCat("Cannot open flag source file '", path, "'"));
  }
  std::string content;
  std::array<char, kReadBufferSize> buffer{};
  while (true) {
    errno = 0;
    file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const int read_errno = errno;
    if (file.bad()) {
      return ErrnoToStatusOrEio(
          read_errno,
          absl::StrCat("Cannot read flag source file '", path, "'"));
    }
    content.append(buffer.data(), static_cast<size_t>(file.gcount()));
    if (!file) {
      break;
    }
  }
  return content;
}

}  // namespace

FileSync::FileSync(const FlagdProviderConfig& config)
    : path_(config.GetOfflineFlagSourcePath().value_or("")),
      // FlagdProviderConfig guarantees a positive interval (default
      // Defaults::kOfflinePollMs; non-positive values are ignored).
      poll_interval_(config.GetOfflinePollIntervalMs()) {}

FileSync::~FileSync() {
  absl::Status status = Shutdown();
  if (!status.ok()) {
    LOG(ERROR) << "Error during FileSync shutdown: " << status;
  }
}

absl::Status FileSync::Init(const openfeature::EvaluationContext& /*ctx*/) {
  std::unique_lock lock(lifecycle_mutex_);
  lifecycle_cv_.wait(lock, [this] { return !shutting_down_; });
  if (initialized_) {
    return absl::OkStatus();
  }
  if (path_.empty()) {
    return absl::InvalidArgumentError("Offline flag source path is empty");
  }

  // The attributes are captured before the file is read, so a write that
  // completes after this point normally gets a newer modification time and is
  // picked up by the first poll. A write that finishes within the same
  // timestamp tick is only detected if it also changes the file size.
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
  stop_watching_ = false;
  try {
    watcher_ = std::thread(&FileSync::Watch, this);
  } catch (const std::exception& e) {
    ClearFlags();
    absl::Status status = absl::InternalError(
        absl::StrCat("Failed to start the file watcher thread: ", e.what()));
    LOG(ERROR) << "FileSync initialization failed: " << status;
    return status;
  }
  initialized_ = true;
  LOG(INFO) << "FileSync initialized from '" << path_ << "' with "
            << result->current_flags->size() << " flag(s); polling every "
            << poll_interval_.count() << "ms";
  return absl::OkStatus();
}

// Returns the sync to its uninitialized state, like GrpcSync::Shutdown, so
// that a later Init() reads the file again.
absl::Status FileSync::Shutdown() {
  std::unique_lock lock(lifecycle_mutex_);
  if (watcher_.joinable() && watcher_.get_id() == std::this_thread::get_id()) {
    return absl::FailedPreconditionError(
        "FileSync::Shutdown() must not be called from the file watcher "
        "thread");
  }
  if (shutting_down_) {
    // Another Shutdown() is joining the watcher: wait until it has finished,
    // so that no caller returns (and possibly destroys this object) while the
    // watcher may still be running.
    lifecycle_cv_.wait(lock, [this] { return !shutting_down_; });
    return absl::OkStatus();
  }

  stop_watching_ = true;
  initialized_ = false;
  std::thread watcher = std::move(watcher_);
  if (!watcher.joinable()) {
    return absl::OkStatus();
  }
  shutting_down_ = true;
  lifecycle_cv_.notify_all();

  lock.unlock();
  watcher.join();
  lock.lock();

  shutting_down_ = false;
  lifecycle_cv_.notify_all();
  return absl::OkStatus();
}

bool FileSync::WaitForShutdown(std::chrono::milliseconds duration) {
  std::unique_lock lock(lifecycle_mutex_);
  return lifecycle_cv_.wait_for(lock, duration,
                                [this] { return stop_watching_; });
}

absl::StatusOr<FileSync::FileInfo> FileSync::StatFile() const {
  std::error_code error;
  FileInfo info;
  info.modification_time = std::filesystem::last_write_time(path_, error);
  if (error == std::errc::no_such_file_or_directory ||
      error == std::errc::not_a_directory) {
    return absl::NotFoundError(
        absl::StrCat("Flag source file '", path_, "' does not exist"));
  }
  if (error) {
    return absl::ErrnoToStatus(
        error.value(),
        absl::StrCat("Cannot access flag source file '", path_, "'"));
  }
  std::uintmax_t size = std::filesystem::file_size(path_, error);
  // A size that cannot be read (e.g. the path is now a directory, or the file
  // was replaced in between) is left as 0; the next poll compares against it
  // again, and a reload reports the actual problem.
  info.size = error ? 0 : size;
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
  // Only a missing file is retried; any other error is returned right away.
  for (int attempt = 1;
       attempt < kReAddMaxAttempts && absl::IsNotFound(info.status());
       ++attempt) {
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
      if (absl::IsNotFound(info.status())) {
        LOG(ERROR) << "Flag source file '" << path_
                   << "' may have been deleted, keeping the last loaded flags "
                      "and stopping the file watcher: "
                   << info.status();
        // TODO(#89): emit PROVIDER_ERROR
        return;
      }
      if (!info.ok()) {
        LOG(ERROR) << "Flag source file '" << path_
                   << "' cannot be accessed, keeping the last loaded flags "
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
      // Reached when the file exists but cannot be accessed (e.g. permission
      // denied or an I/O error).
      LOG(ERROR) << "Stopping the file watcher, keeping the last loaded flags: "
                 << info.status();
      // TODO(#89): emit PROVIDER_ERROR
      return;
    }

    // A newer modification time triggers a reload.
    // The same modification time with a different size also does: a reload
    // that read a partially written file must be retried when the write
    // finishes within the same timestamp tick. Any change of the attributes
    // (including a modification time moving backwards) is remembered so later
    // polls compare against it.
    bool modified =
        info->modification_time > last_file_info_.modification_time ||
        (info->modification_time == last_file_info_.modification_time &&
         info->size != last_file_info_.size);
    if (info->modification_time != last_file_info_.modification_time ||
        info->size != last_file_info_.size) {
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
