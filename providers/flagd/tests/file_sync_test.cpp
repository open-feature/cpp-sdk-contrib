#include "flagd/sync/file/file_sync.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <thread>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "flagd/configuration.h"
#include "flagd/provider.h"
#include "openfeature/error_code.h"
#include "openfeature/evaluation_context.h"
#include "openfeature/reason.h"

namespace flagd {
namespace {

constexpr std::string_view kValidConfig = R"({
  "flags": {
    "my-flag": {
      "state": "ENABLED",
      "variants": {"on": true, "off": false},
      "defaultVariant": "on"
    }
  },
  "metadata": {"version": "1"}
})";

constexpr std::string_view kUpdatedConfig = R"({
  "flags": {
    "my-flag": {
      "state": "ENABLED",
      "variants": {"on": true, "off": false},
      "defaultVariant": "off"
    }
  },
  "metadata": {"version": "2"}
})";

constexpr std::string_view kSameSizeConfig = R"({
  "flags": {
    "my-flag": {
      "state": "ENABLED",
      "variants": {"on": true, "off": false},
      "defaultVariant": "on"
    }
  },
  "metadata": {"version": "9"}
})";

class FileSyncTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static std::atomic<int> counter{0};
    const ::testing::TestInfo* info =
        ::testing::UnitTest::GetInstance()->current_test_info();
    dir_ = std::filesystem::temp_directory_path() /
           absl::StrCat("flagd_file_sync_test_", info->name(), "_",
                        counter.fetch_add(1));
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }

  void TearDown() override {
    std::error_code error;
    // Restore permissions so the directory can be removed.
    std::filesystem::permissions(dir_, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::add, error);
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(dir_, error)) {
      std::filesystem::permissions(entry.path(),
                                   std::filesystem::perms::owner_all,
                                   std::filesystem::perm_options::add, error);
    }
    std::filesystem::remove_all(dir_, error);
  }

  std::string WriteFile(std::string_view name, std::string_view content) {
    std::filesystem::path path = dir_ / std::string(name);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
    out.close();
    return path.string();
  }

  static FlagdProviderConfig ConfigFor(const std::string& path) {
    FlagdProviderConfig config;
    config.SetOfflineFlagSourcePath(path);
    return config;
  }

  static absl::Status InitSync(FileSync& sync) {
    return sync.Init(openfeature::EvaluationContext::Builder().Build());
  }

  // A configuration that polls the file frequently, for watcher tests.
  static FlagdProviderConfig WatchConfigFor(const std::string& path) {
    FlagdProviderConfig config = ConfigFor(path);
    config.SetOfflinePollIntervalMs(kPollIntervalMs);
    return config;
  }

  // Writes `content` to `name` and gives it a modification time newer than
  // any set before, independent of the file system timestamp resolution.
  std::string WriteNewerFile(std::string_view name, std::string_view content) {
    std::string path = WriteFile(name, content);
    SetModificationTime(path, ++mtime_offset_seconds_);
    return path;
  }

  static void SetModificationTime(const std::string& path, int offset_seconds) {
    std::filesystem::last_write_time(
        path, std::filesystem::file_time_type::clock::now() +
                  std::chrono::seconds(offset_seconds));
  }

  // Atomically replaces `path` with `content`, giving the new file the
  // modification time `mtime`, so the watcher never observes an intermediate
  // modification time.
  void ReplaceFile(const std::string& path, std::string_view content,
                   std::filesystem::file_time_type mtime) {
    std::string tmp = WriteFile("replacement.tmp", content);
    std::filesystem::last_write_time(tmp, mtime);
    std::filesystem::rename(tmp, path);
  }

  static std::string DefaultVariantOf(const FileSync& sync,
                                      const std::string& flag) {
    std::shared_ptr<const nlohmann::json> flags = sync.GetFlags();
    auto flag_it = flags->find(flag);
    if (flag_it == flags->end()) return "";
    return flag_it->value("defaultVariant", "");
  }

  // Polls `predicate` until it returns true or `timeout` elapses.
  template <typename Predicate>
  static bool WaitUntil(
      Predicate predicate,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      if (predicate()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
  }

  static constexpr int kPollIntervalMs = 50;

  std::filesystem::path dir_;
  int mtime_offset_seconds_ = 0;
};

TEST_F(FileSyncTest, InitLoadsValidFile) {
  FileSync sync(ConfigFor(WriteFile("flags.json", kValidConfig)));

  ASSERT_TRUE(InitSync(sync).ok());

  std::shared_ptr<const nlohmann::json> flags = sync.GetFlags();
  ASSERT_TRUE(flags->contains("my-flag"));
  EXPECT_EQ((*flags)["my-flag"]["defaultVariant"], "on");
  EXPECT_EQ((*sync.GetMetadata())["version"], "1");
}

TEST_F(FileSyncTest, InitIsIdempotent) {
  FileSync sync(ConfigFor(WriteFile("flags.json", kValidConfig)));

  ASSERT_TRUE(InitSync(sync).ok());
  EXPECT_TRUE(InitSync(sync).ok());
}

TEST_F(FileSyncTest, InitAcceptsUppercaseJsonExtension) {
  FileSync sync(ConfigFor(WriteFile("FLAGS.JSON", kValidConfig)));

  EXPECT_TRUE(InitSync(sync).ok());
  EXPECT_TRUE(sync.GetFlags()->contains("my-flag"));
}

TEST_F(FileSyncTest, InitAcceptsEmptyFlagsObject) {
  FileSync sync(ConfigFor(WriteFile("flags.json", R"({"flags": {}})")));

  EXPECT_TRUE(InitSync(sync).ok());
  EXPECT_TRUE(sync.GetFlags()->empty());
}

TEST_F(FileSyncTest, InitAcceptsFlagsArray) {
  FileSync sync(ConfigFor(WriteFile("flags.json", R"({
    "flags": [
      {
        "key": "my-flag",
        "state": "ENABLED",
        "variants": {"on": true, "off": false},
        "defaultVariant": "on"
      }
    ]
  })")));

  ASSERT_TRUE(InitSync(sync).ok());
  EXPECT_TRUE(sync.GetFlags()->contains("my-flag"));
}

TEST_F(FileSyncTest, InitFailsWhenPathIsEmpty) {
  FileSync sync(ConfigFor(""));

  EXPECT_EQ(InitSync(sync).code(), absl::StatusCode::kInvalidArgument);
}

TEST_F(FileSyncTest, InitFailsWhenFileIsMissing) {
  std::string path = (dir_ / "missing.json").string();
  FileSync sync(ConfigFor(path));

  absl::Status status = InitSync(sync);

  EXPECT_EQ(status.code(), absl::StatusCode::kNotFound);
  EXPECT_NE(status.message().find(path), std::string::npos);
  EXPECT_TRUE(sync.GetFlags()->empty());
}

TEST_F(FileSyncTest, InitFailsWithNotFoundWhenParentIsNotADirectory) {
  // A path component that is a regular file makes stat() fail with ENOTDIR;
  // the file still does not exist, so this is reported as kNotFound.
  std::string parent = WriteFile("parent.json", kValidConfig);
  std::string path = parent + "/flags.json";
  FileSync sync(ConfigFor(path));

  absl::Status status = InitSync(sync);

  EXPECT_EQ(status.code(), absl::StatusCode::kNotFound);
  EXPECT_NE(status.message().find(path), std::string::npos);
}

TEST_F(FileSyncTest, InitFailsWhenPathIsDirectory) {
  std::filesystem::path path = dir_ / "flags.json";
  std::filesystem::create_directories(path);
  FileSync sync(ConfigFor(path.string()));

  EXPECT_EQ(InitSync(sync).code(), absl::StatusCode::kFailedPrecondition);
}

TEST_F(FileSyncTest, InitFailsWhenFileIsUnreadable) {
  std::string path = WriteFile("flags.json", kValidConfig);
  std::filesystem::permissions(path, std::filesystem::perms::none);
  if (std::ifstream(path).is_open()) {
    GTEST_SKIP() << "File permissions are not enforced (running as root?)";
  }
  FileSync sync(ConfigFor(path));

  EXPECT_EQ(InitSync(sync).code(), absl::StatusCode::kPermissionDenied);
  EXPECT_TRUE(sync.GetFlags()->empty());
}

TEST_F(FileSyncTest, InitFailsOnUnsupportedExtension) {
  FileSync sync(ConfigFor(WriteFile("flags.txt", kValidConfig)));

  absl::Status status = InitSync(sync);

  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_NE(status.message().find("Unsupported file format"),
            std::string::npos);
  EXPECT_TRUE(sync.GetFlags()->empty());
}

TEST_F(FileSyncTest, InitFailsOnYamlFile) {
  FileSync sync(ConfigFor(WriteFile("flags.yaml", "flags: {}\n")));

  EXPECT_EQ(InitSync(sync).code(), absl::StatusCode::kInvalidArgument);
}

TEST_F(FileSyncTest, InitFailsOnFileWithoutExtension) {
  FileSync sync(ConfigFor(WriteFile("flags", kValidConfig)));

  EXPECT_EQ(InitSync(sync).code(), absl::StatusCode::kInvalidArgument);
}

TEST_F(FileSyncTest, InitFailsOnEmptyFile) {
  FileSync sync(ConfigFor(WriteFile("flags.json", "")));

  absl::Status status = InitSync(sync);

  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_NE(status.message().find("is empty"), std::string::npos);
}

TEST_F(FileSyncTest, InitFailsOnMalformedJson) {
  FileSync sync(ConfigFor(WriteFile("flags.json", "{not json")));

  absl::Status status = InitSync(sync);

  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_NE(status.message().find("valid JSON"), std::string::npos);
  EXPECT_TRUE(sync.GetFlags()->empty());
}

TEST_F(FileSyncTest, InitFailsOnEmptyObject) {
  FileSync sync(ConfigFor(WriteFile("flags.json", "{}")));

  EXPECT_EQ(InitSync(sync).code(), absl::StatusCode::kInvalidArgument);
}

TEST_F(FileSyncTest, InitFailsOnInvalidFlagState) {
  FileSync sync(ConfigFor(WriteFile("flags.json", R"({
    "flags": {
      "my-flag": {
        "state": "FOO",
        "variants": {"on": true},
        "defaultVariant": "on"
      }
    }
  })")));

  EXPECT_EQ(InitSync(sync).code(), absl::StatusCode::kInvalidArgument);
  EXPECT_TRUE(sync.GetFlags()->empty());
}

TEST_F(FileSyncTest, InitFailsOnUnknownDefaultVariant) {
  FileSync sync(ConfigFor(WriteFile("flags.json", R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {"on": true},
        "defaultVariant": "nope"
      }
    }
  })")));

  absl::Status status = InitSync(sync);

  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_NE(status.message().find("nope"), std::string::npos);
  EXPECT_TRUE(sync.GetFlags()->empty());
}

TEST_F(FileSyncTest, InitCanBeRetriedAfterFailure) {
  std::string path = (dir_ / "flags.json").string();
  FileSync sync(ConfigFor(path));
  ASSERT_EQ(InitSync(sync).code(), absl::StatusCode::kNotFound);

  WriteFile("flags.json", kValidConfig);

  EXPECT_TRUE(InitSync(sync).ok());
  EXPECT_TRUE(sync.GetFlags()->contains("my-flag"));
}

TEST_F(FileSyncTest, InitCanBeCalledAgainAfterShutdown) {
  // Like GrpcSync, Shutdown() returns FileSync to its uninitialized state,
  // so a later Init() reads the file again.
  std::string path = WriteFile("flags.json", kValidConfig);
  FileSync sync(ConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());
  ASSERT_TRUE(sync.Shutdown().ok());

  WriteFile("flags.json", R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {"on": true, "off": false},
        "defaultVariant": "off"
      }
    }
  })");

  ASSERT_TRUE(InitSync(sync).ok());
  EXPECT_EQ((*sync.GetFlags())["my-flag"]["defaultVariant"], "off");
}

TEST_F(FileSyncTest, InitSucceedsWhenShutdownIsCalledFirst) {
  FileSync sync(ConfigFor(WriteFile("flags.json", kValidConfig)));
  ASSERT_TRUE(sync.Shutdown().ok());

  EXPECT_TRUE(InitSync(sync).ok());
  EXPECT_TRUE(sync.GetFlags()->contains("my-flag"));
}

TEST_F(FileSyncTest, ShutdownIsIdempotent) {
  FileSync sync(ConfigFor(WriteFile("flags.json", kValidConfig)));
  ASSERT_TRUE(InitSync(sync).ok());

  EXPECT_TRUE(sync.Shutdown().ok());
  EXPECT_TRUE(sync.Shutdown().ok());
}

TEST_F(FileSyncTest, FailedInitDoesNotWatchFile) {
  std::string path = WriteFile("flags.json", "{not json");
  FileSync sync(WatchConfigFor(path));
  ASSERT_FALSE(InitSync(sync).ok());

  WriteNewerFile("flags.json", kValidConfig);
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));

  EXPECT_TRUE(sync.GetFlags()->empty());
}

TEST_F(FileSyncTest, ReloadsWhenModificationTimeIsNewer) {
  FileSync sync(WatchConfigFor(WriteNewerFile("flags.json", kValidConfig)));
  ASSERT_TRUE(InitSync(sync).ok());
  ASSERT_EQ(DefaultVariantOf(sync, "my-flag"), "on");

  WriteNewerFile("flags.json", kUpdatedConfig);

  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
  EXPECT_EQ((*sync.GetMetadata())["version"], "2");
}

TEST_F(FileSyncTest, DoesNotReloadWhenModificationTimeAndSizeAreUnchanged) {
  std::string path = WriteNewerFile("flags.json", kValidConfig);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());
  ASSERT_EQ(kSameSizeConfig.size(), kValidConfig.size());

  ReplaceFile(path, kSameSizeConfig, std::filesystem::last_write_time(path));
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));

  EXPECT_EQ((*sync.GetMetadata())["version"], "1");

  WriteNewerFile("flags.json", kUpdatedConfig);
  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, ReloadsWhenSizeChangesWithSameModificationTime) {
  std::string path = WriteNewerFile("flags.json", kValidConfig);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());

  ReplaceFile(path, kUpdatedConfig, std::filesystem::last_write_time(path));

  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, RetriesTornWriteFinishingInSameTimestampTick) {
  // A reload that reads a partially written file fails. If the writer then
  // finishes within the same timestamp tick, the size change still triggers
  // a reload of the final content.
  std::string path = WriteNewerFile("flags.json", kValidConfig);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());
  std::filesystem::file_time_type tick =
      std::filesystem::last_write_time(path) + std::chrono::seconds(1);

  ReplaceFile(path, kUpdatedConfig.substr(0, kUpdatedConfig.size() / 2), tick);
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));
  ASSERT_EQ(DefaultVariantOf(sync, "my-flag"), "on");

  ReplaceFile(path, kUpdatedConfig, tick);

  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, DoesNotReloadWhenModificationTimeMovesBackwards) {
  std::string path = WriteNewerFile("flags.json", kValidConfig);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());

  ReplaceFile(path, kUpdatedConfig,
              std::filesystem::last_write_time(path) - std::chrono::hours(1));
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));

  EXPECT_EQ(DefaultVariantOf(sync, "my-flag"), "on");

  WriteNewerFile("flags.json", kUpdatedConfig);
  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, ReloadsWhenModificationTimeMovesForwardAfterBackwards) {
  // A modification time that moves backwards is remembered, so a later
  // modification time that is newer than it (but still older than the
  // original one) triggers a reload.
  std::string path = WriteNewerFile("flags.json", kValidConfig);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());
  std::filesystem::file_time_type original =
      std::filesystem::last_write_time(path);

  ReplaceFile(path, kSameSizeConfig, original - std::chrono::hours(1));
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));
  ASSERT_EQ((*sync.GetMetadata())["version"], "1");

  ReplaceFile(path, kUpdatedConfig, original - std::chrono::minutes(30));

  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, DoesNotReloadOnPermissionOnlyChange) {
  std::string path = WriteNewerFile("flags.json", kValidConfig);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());

  ReplaceFile(path, kSameSizeConfig, std::filesystem::last_write_time(path));
  std::filesystem::permissions(path, std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write);
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));

  EXPECT_EQ((*sync.GetMetadata())["version"], "1");

  WriteNewerFile("flags.json", kUpdatedConfig);
  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, KeepsLastFlagsWhenUpdateIsMalformedAndRecovers) {
  FileSync sync(WatchConfigFor(WriteNewerFile("flags.json", kValidConfig)));
  ASSERT_TRUE(InitSync(sync).ok());

  WriteNewerFile("flags.json", "{bad");
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));
  EXPECT_EQ(DefaultVariantOf(sync, "my-flag"), "on");

  WriteNewerFile("flags.json", kUpdatedConfig);
  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, KeepsLastFlagsWhenUpdateIsInvalid) {
  FileSync sync(WatchConfigFor(WriteNewerFile("flags.json", kValidConfig)));
  ASSERT_TRUE(InitSync(sync).ok());

  WriteNewerFile("flags.json", R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {"on": true},
        "defaultVariant": "nope"
      }
    }
  })");
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));

  EXPECT_EQ(DefaultVariantOf(sync, "my-flag"), "on");
  EXPECT_EQ((*sync.GetMetadata())["version"], "1");

  WriteNewerFile("flags.json", kUpdatedConfig);
  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, KeepsLastFlagsWhenFileIsEmptied) {
  FileSync sync(WatchConfigFor(WriteNewerFile("flags.json", kValidConfig)));
  ASSERT_TRUE(InitSync(sync).ok());

  WriteNewerFile("flags.json", "");
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));

  EXPECT_EQ(DefaultVariantOf(sync, "my-flag"), "on");

  WriteNewerFile("flags.json", kUpdatedConfig);
  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, ReloadsAfterFlagIsRemoved) {
  FileSync sync(WatchConfigFor(WriteNewerFile("flags.json", kValidConfig)));
  ASSERT_TRUE(InitSync(sync).ok());

  WriteNewerFile("flags.json", R"({"flags": {}})");

  EXPECT_TRUE(WaitUntil([&] { return sync.GetFlags()->empty(); }));
}

TEST_F(FileSyncTest, SurvivesQuickDeleteAndRecreate) {
  std::string path = WriteNewerFile("flags.json", kValidConfig);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());

  std::filesystem::remove(path);
  std::this_thread::sleep_for(std::chrono::milliseconds(4 * kPollIntervalMs));
  WriteNewerFile("flags.json", kUpdatedConfig);

  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, StopsWatchingWhenFileStaysDeleted) {
  std::string path = WriteNewerFile("flags.json", kValidConfig);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());

  std::filesystem::remove(path);
  // Longer than one poll plus the re-add window (6 attempts, 200ms apart).
  std::this_thread::sleep_for(std::chrono::milliseconds(2000));
  EXPECT_EQ(DefaultVariantOf(sync, "my-flag"), "on");

  WriteNewerFile("flags.json", kUpdatedConfig);
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));

  EXPECT_EQ(DefaultVariantOf(sync, "my-flag"), "on");
}

TEST_F(FileSyncTest, ReAddStopsRetryingOnAccessError) {
  // After the file disappears, only kNotFound is retried. An access error
  // during the re-add window stops the watcher right away, so restoring
  // access and recreating the file later in the window is not picked up.
  std::filesystem::path subdir = dir_ / "sub";
  std::filesystem::create_directories(subdir);
  std::string path = (subdir / "flags.json").string();
  {
    std::ofstream out(path);
    out << kValidConfig;
  }
  SetModificationTime(path, ++mtime_offset_seconds_);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());

  std::filesystem::remove(path);

  std::this_thread::sleep_for(std::chrono::milliseconds(2 * kPollIntervalMs));

  std::filesystem::permissions(subdir, std::filesystem::perms::owner_read);
  std::error_code error;
  std::filesystem::file_status status = std::filesystem::status(path, error);
  if (!error || status.type() == std::filesystem::file_type::not_found) {
    std::filesystem::permissions(subdir, std::filesystem::perms::owner_all);
    GTEST_SKIP() << "Directory permissions are not enforced (running as root?)";
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  std::filesystem::permissions(subdir, std::filesystem::perms::owner_all);
  {
    std::ofstream out(path, std::ios::trunc);
    out << kUpdatedConfig;
  }
  SetModificationTime(path, ++mtime_offset_seconds_);
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));

  EXPECT_EQ(DefaultVariantOf(sync, "my-flag"), "on");
}

TEST_F(FileSyncTest, ShutdownDuringReAddBackoffStopsWatcher) {
  // While the watcher waits between re-add attempts for a deleted file,
  // Shutdown() wakes it up (the kCancelled path) instead of waiting for the
  // re-add window (about one second) to run out.
  std::string path = WriteNewerFile("flags.json", kValidConfig);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());

  std::filesystem::remove(path);
  std::this_thread::sleep_for(std::chrono::milliseconds(4 * kPollIntervalMs));

  auto start = std::chrono::steady_clock::now();
  ASSERT_TRUE(sync.Shutdown().ok());
  EXPECT_LT(std::chrono::steady_clock::now() - start,
            std::chrono::milliseconds(500));

  WriteNewerFile("flags.json", kUpdatedConfig);
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));
  EXPECT_EQ(DefaultVariantOf(sync, "my-flag"), "on");
}

TEST_F(FileSyncTest, StopsWatchingWhenFileCannotBeAccessed) {
  std::filesystem::path subdir = dir_ / "sub";
  std::filesystem::create_directories(subdir);
  std::string path = (subdir / "flags.json").string();
  {
    std::ofstream out(path);
    out << kValidConfig;
  }
  SetModificationTime(path, ++mtime_offset_seconds_);
  FileSync sync(WatchConfigFor(path));
  ASSERT_TRUE(InitSync(sync).ok());

  // Removing search permission on the parent directory makes stat() fail
  // with EACCES.
  std::filesystem::permissions(subdir, std::filesystem::perms::owner_read);
  std::error_code error;
  std::filesystem::file_status status = std::filesystem::status(path, error);
  if (!error && status.type() == std::filesystem::file_type::regular) {
    std::filesystem::permissions(subdir, std::filesystem::perms::owner_all);
    GTEST_SKIP() << "Directory permissions are not enforced (running as root?)";
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));
  std::filesystem::permissions(subdir, std::filesystem::perms::owner_all);

  {
    std::ofstream out(path, std::ios::trunc);
    out << kUpdatedConfig;
  }
  SetModificationTime(path, ++mtime_offset_seconds_);
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));

  EXPECT_EQ(DefaultVariantOf(sync, "my-flag"), "on");
}

TEST_F(FileSyncTest, ShutdownStopsWatcherPromptly) {
  FlagdProviderConfig config =
      ConfigFor(WriteNewerFile("flags.json", kValidConfig));
  config.SetOfflinePollIntervalMs(60000);
  FileSync sync(config);
  ASSERT_TRUE(InitSync(sync).ok());

  auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(sync.Shutdown().ok());

  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
}

TEST_F(FileSyncTest, InitAfterShutdownStartsANewWatcher) {
  FileSync sync(WatchConfigFor(WriteNewerFile("flags.json", kValidConfig)));
  ASSERT_TRUE(InitSync(sync).ok());
  ASSERT_TRUE(sync.Shutdown().ok());
  ASSERT_TRUE(InitSync(sync).ok());

  WriteNewerFile("flags.json", kUpdatedConfig);

  EXPECT_TRUE(
      WaitUntil([&] { return DefaultVariantOf(sync, "my-flag") == "off"; }));
}

TEST_F(FileSyncTest, ConcurrentShutdownCallsReturnAfterWatcherStopped) {
  auto sync = std::make_unique<FileSync>(
      WatchConfigFor(WriteNewerFile("flags.json", kValidConfig)));
  ASSERT_TRUE(InitSync(*sync).ok());

  // Both calls must only return once the watcher has been joined, so the
  // object can be destroyed safely afterwards.
  std::thread first([&] { EXPECT_TRUE(sync->Shutdown().ok()); });
  std::thread second([&] { EXPECT_TRUE(sync->Shutdown().ok()); });
  first.join();
  second.join();

  WriteNewerFile("flags.json", kUpdatedConfig);
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));
  EXPECT_EQ(DefaultVariantOf(*sync, "my-flag"), "on");

  sync.reset();
}

TEST_F(FileSyncTest, StopsReloadingAfterShutdown) {
  FileSync sync(WatchConfigFor(WriteNewerFile("flags.json", kValidConfig)));
  ASSERT_TRUE(InitSync(sync).ok());
  ASSERT_TRUE(sync.Shutdown().ok());

  WriteNewerFile("flags.json", kUpdatedConfig);
  std::this_thread::sleep_for(std::chrono::milliseconds(10 * kPollIntervalMs));

  EXPECT_EQ(DefaultVariantOf(sync, "my-flag"), "on");
}

TEST_F(FileSyncTest, DestructorStopsWatcher) {
  auto sync = std::make_unique<FileSync>(
      WatchConfigFor(WriteNewerFile("flags.json", kValidConfig)));
  ASSERT_TRUE(InitSync(*sync).ok());

  sync.reset();
}

TEST_F(FileSyncTest, ProviderUsesFileSyncWhenOfflinePathIsSet) {
  FlagdProvider provider(ConfigFor(WriteFile("flags.json", kValidConfig)));
  openfeature::EvaluationContext ctx =
      openfeature::EvaluationContext::Builder().Build();

  ASSERT_TRUE(provider.Init(ctx).ok());

  auto result = provider.GetBooleanEvaluation("my-flag", false, ctx);
  ASSERT_TRUE(result.ok());
  EXPECT_TRUE((*result)->GetValue());
  EXPECT_EQ((*result)->GetReason(), openfeature::Reason::kStatic);
  EXPECT_TRUE(provider.Shutdown().ok());
}

TEST_F(FileSyncTest, ProviderIsNotReadyWhenFileIsMissing) {
  FlagdProvider provider(ConfigFor((dir_ / "missing.json").string()));
  openfeature::EvaluationContext ctx =
      openfeature::EvaluationContext::Builder().Build();

  EXPECT_EQ(provider.Init(ctx).code(), absl::StatusCode::kNotFound);

  auto result = provider.GetBooleanEvaluation("my-flag", false, ctx);
  ASSERT_TRUE(result.ok());
  EXPECT_FALSE((*result)->GetValue());
  EXPECT_EQ((*result)->GetErrorCode(),
            openfeature::ErrorCode::kProviderNotReady);
}

}  // namespace
}  // namespace flagd
