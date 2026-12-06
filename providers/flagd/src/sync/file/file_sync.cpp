#include "file_sync.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <system_error>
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
    : path_(config.GetOfflineFlagSourcePath().value_or("")) {}

FileSync::~FileSync() {
  absl::Status status = Shutdown();
  if (!status.ok()) {
    LOG(ERROR) << "Error during FileSync shutdown: " << status;
  }
}

absl::Status FileSync::Init(const openfeature::EvaluationContext& /*ctx*/) {
  std::scoped_lock lock(lifecycle_mutex_);
  if (initialized_) {
    return absl::OkStatus();
  }
  if (path_.empty()) {
    return absl::InvalidArgumentError("Offline flag source path is empty");
  }

  absl::StatusOr<LoadResult> result = LoadFile();
  if (!result.ok()) {
    LOG(ERROR) << "FileSync initialization failed: " << result.status();
    return result.status();
  }

  initialized_ = true;
  LOG(INFO) << "FileSync initialized from '" << path_ << "' with "
            << result->current_flags->size() << " flag(s)";
  return absl::OkStatus();
}

// Returns the sync to its uninitialized state, like GrpcSync::Shutdown, so
// that a later Init() reads the file again.
absl::Status FileSync::Shutdown() {
  std::scoped_lock lock(lifecycle_mutex_);
  initialized_ = false;
  return absl::OkStatus();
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
