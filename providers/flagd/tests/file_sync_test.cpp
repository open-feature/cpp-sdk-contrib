#include "flagd/sync/file/file_sync.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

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

  std::filesystem::path dir_;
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
