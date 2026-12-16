#include "flagd/sync/sync.h"

#include <gtest/gtest.h>

#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

namespace flagd {

class TestableSync : public FlagSync {
 public:
  using FlagSync::FlagSync;

  absl::Status Init(const openfeature::EvaluationContext& ctx) override {
    return absl::OkStatus();
  }
  absl::Status Shutdown() override { return absl::OkStatus(); }

  absl::Status TriggerUpdate(const nlohmann::json& new_json) {
    return this->UpdateFlags(new_json);
  }
};

class SyncTest : public ::testing::Test {
 protected:
  TestableSync sync_;
};

TEST_F(SyncTest, ValidatorAcceptsValidJson) {
  nlohmann::json valid_json = R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {
          "on": true,
          "off": false
        },
        "defaultVariant": "on"
      }
    }
  })"_json;

  EXPECT_TRUE(sync_.TriggerUpdate(valid_json).ok());

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->contains("my-flag"));
}

TEST_F(SyncTest, ValidatorRejectsInvalidJson) {
  // Missing 'flags' field
  nlohmann::json invalid_json = R"({
    "something": "else"
  })"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->empty());
}

TEST_F(SyncTest, ValidatorRejectsInvalidType) {
  // 'state' should be a string, not an integer
  nlohmann::json invalid_json = R"({
    "flags": {
      "my-flag": {
        "state": 123,
        "variants": {
          "on": true,
          "off": false
        },
        "defaultVariant": "on"
      }
    }
  })"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->empty());
}

TEST_F(SyncTest, ValidatorRejectsMissingVariants) {
  // Missing 'variants' field
  nlohmann::json invalid_json = R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "defaultVariant": "on"
      }
    }
  })"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->empty());
}

TEST_F(SyncTest, ValidatorRejectsMalformedFlag) {
  // 'state' has invalid value
  nlohmann::json invalid_json = R"({
    "flags": {
      "my-flag": {
        "state": "INVALID_STATE",
        "variants": {
          "on": true
        },
        "defaultVariant": "on"
      }
    }
  })"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->empty());
}

TEST_F(SyncTest, ValidatorRejectsNonStringDefaultVariant) {
  nlohmann::json invalid_json = R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {
          "on": true
        },
        "defaultVariant": 1
      }
    }
  })"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->empty());
}

TEST_F(SyncTest, ValidatorAcceptsNullDefaultVariant) {
  nlohmann::json json = R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {
          "on": true
        },
        "defaultVariant": null
      }
    }
  })"_json;

  EXPECT_TRUE(sync_.TriggerUpdate(json).ok());
  EXPECT_TRUE(sync_.GetFlags()->contains("my-flag"));
}

TEST_F(SyncTest, ValidatorKeepsFlagWithInvalidTargeting) {
  // schema-invalid but structurally sound flags are kept, with a warning
  nlohmann::json json = R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {
          "on": true,
          "off": false
        },
        "defaultVariant": "on",
        "targeting": {
          "sem_ver": ["1.0.0"]
        }
      }
    }
  })"_json;

  EXPECT_TRUE(sync_.TriggerUpdate(json).ok());

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->contains("my-flag"));
}

TEST_F(SyncTest, MetadataIsExtracted) {
  nlohmann::json json_with_metadata = R"({
    "flags": {},
    "metadata": {
      "foo": "bar"
    }
  })"_json;

  EXPECT_TRUE(sync_.TriggerUpdate(json_with_metadata).ok());

  std::shared_ptr<const nlohmann::json> metadata = sync_.GetMetadata();
  EXPECT_EQ((*metadata)["foo"], "bar");
}

TEST_F(SyncTest, FlagsArrayIsNormalizedToObject) {
  nlohmann::json array_json = R"({
    "flags": [
      {
        "key": "my-flag",
        "state": "ENABLED",
        "variants": {"on": true, "off": false},
        "defaultVariant": "on"
      },
      {
        "key": "other-flag",
        "state": "DISABLED",
        "variants": {"a": "x"},
        "defaultVariant": "a"
      }
    ]
  })"_json;

  ASSERT_TRUE(sync_.TriggerUpdate(array_json).ok());

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  ASSERT_TRUE(flags->is_object());
  ASSERT_EQ(flags->size(), 2);
  ASSERT_TRUE(flags->contains("my-flag"));
  ASSERT_TRUE(flags->contains("other-flag"));
  EXPECT_EQ((*flags)["my-flag"]["defaultVariant"], "on");
  EXPECT_FALSE((*flags)["my-flag"].contains("key"));
  EXPECT_EQ((*flags)["other-flag"]["state"], "DISABLED");
}

TEST_F(SyncTest, FlagsArrayDuplicateKeyLastOccurrenceWins) {
  nlohmann::json array_json = R"({
    "flags": [
      {
        "key": "my-flag",
        "state": "ENABLED",
        "variants": {"on": true, "off": false},
        "defaultVariant": "on"
      },
      {
        "key": "my-flag",
        "state": "ENABLED",
        "variants": {"on": true, "off": false},
        "defaultVariant": "off"
      }
    ]
  })"_json;

  ASSERT_TRUE(sync_.TriggerUpdate(array_json).ok());

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  ASSERT_EQ(flags->size(), 1);
  EXPECT_EQ((*flags)["my-flag"]["defaultVariant"], "off");
}

TEST_F(SyncTest, EmptyFlagsArrayIsNormalizedToEmptyObject) {
  nlohmann::json array_json = R"({"flags": []})"_json;

  ASSERT_TRUE(sync_.TriggerUpdate(array_json).ok());

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->is_object());
  EXPECT_TRUE(flags->empty());
}

TEST_F(SyncTest, RejectsUnknownDefaultVariant) {
  nlohmann::json invalid_json = R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {"on": true, "off": false},
        "defaultVariant": "nope"
      }
    }
  })"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_NE(status.message().find("nope"), std::string::npos);
  EXPECT_NE(status.message().find("my-flag"), std::string::npos);

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->empty());
}

TEST_F(SyncTest, RejectsUnknownDefaultVariantInFlagsArray) {
  nlohmann::json invalid_json = R"({
    "flags": [
      {
        "key": "my-flag",
        "state": "ENABLED",
        "variants": {"on": true},
        "defaultVariant": "nope"
      }
    ]
  })"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->empty());
}

TEST_F(SyncTest, AcceptsMissingDefaultVariant) {
  nlohmann::json valid_json = R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {"on": true, "off": false}
      }
    }
  })"_json;

  EXPECT_TRUE(sync_.TriggerUpdate(valid_json).ok());
  EXPECT_TRUE(sync_.GetFlags()->contains("my-flag"));
}

TEST_F(SyncTest, AcceptsEmptyDefaultVariant) {
  // flagd serializes a missing defaultVariant as "" over SyncFlags.
  nlohmann::json valid_json = R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {"on": true, "off": false},
        "defaultVariant": ""
      }
    }
  })"_json;

  EXPECT_TRUE(sync_.TriggerUpdate(valid_json).ok());
  EXPECT_TRUE(sync_.GetFlags()->contains("my-flag"));
}

TEST_F(SyncTest, FlagsArrayStructuralErrorReportsFlagKey) {
  // Structural validation runs after normalization, so errors name the flag
  // key rather than its index in the array.
  nlohmann::json invalid_json = R"({
    "flags": [
      {"key": "my-flag", "state": "FOO", "variants": {"on": true}}
    ]
  })"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_NE(status.message().find("my-flag"), std::string::npos);
  EXPECT_TRUE(sync_.GetFlags()->empty());
}

TEST_F(SyncTest, FlagsArrayRejectsInvalidDefaultVariantHiddenByDuplicate) {
  // Every array element is validated before deduplication, so a later entry
  // with the same key does not hide an invalid earlier one.
  nlohmann::json invalid_json = R"({
    "flags": [
      {
        "key": "my-flag",
        "state": "ENABLED",
        "variants": {"on": true},
        "defaultVariant": "nope"
      },
      {
        "key": "my-flag",
        "state": "ENABLED",
        "variants": {"on": true},
        "defaultVariant": "on"
      }
    ]
  })"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_NE(status.message().find("nope"), std::string::npos);
  EXPECT_TRUE(sync_.GetFlags()->empty());
}

TEST_F(SyncTest, FlagsArrayRejectsInvalidStructureHiddenByDuplicate) {
  nlohmann::json invalid_json = R"({
    "flags": [
      {
        "key": "my-flag",
        "state": "FOO",
        "variants": {"on": true}
      },
      {
        "key": "my-flag",
        "state": "ENABLED",
        "variants": {"on": true},
        "defaultVariant": "on"
      }
    ]
  })"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_NE(status.message().find("my-flag"), std::string::npos);
  EXPECT_TRUE(sync_.GetFlags()->empty());
}

TEST_F(SyncTest, FlagsArrayWithInvalidKeyKeepsPreviousFlags) {
  nlohmann::json valid_json = R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {"on": true, "off": false},
        "defaultVariant": "on"
      }
    }
  })"_json;
  ASSERT_TRUE(sync_.TriggerUpdate(valid_json).ok());

  const std::vector<std::pair<std::string, nlohmann::json>> invalid_keys = {
      {"missing key", R"({
        "flags": [
          {
            "state": "ENABLED", 
            "variants": {"on": true}, 
            "defaultVariant": "on"
          }
        ]
      })"_json},
      {"empty key", R"({
        "flags": [
          {
            "key": "", 
            "state": "ENABLED", 
            "variants": {"on": true},
            "defaultVariant": "on"}
        ]
      })"_json},
      {"non-string key", R"({
        "flags": [
          {
            "key": 1, 
            "state": "ENABLED", 
            "variants": {"on": true},
            "defaultVariant": "on"}
        ]
      })"_json},
  };

  for (const auto& [name, invalid_json] : invalid_keys) {
    SCOPED_TRACE(name);
    absl::Status status = sync_.TriggerUpdate(invalid_json);
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);

    std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
    EXPECT_EQ(flags->size(), 1);
    EXPECT_TRUE(flags->contains("my-flag"));
  }
}

TEST_F(SyncTest, RejectsFlagsThatAreNeitherObjectNorArray) {
  nlohmann::json invalid_json = R"({"flags": "not-flags"})"_json;

  absl::Status status = sync_.TriggerUpdate(invalid_json);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_TRUE(sync_.GetFlags()->empty());
}

TEST_F(SyncTest, InvalidUpdateKeepsLastGoodFlags) {
  nlohmann::json valid_json = R"({
    "flags": {
      "my-flag": {
        "state": "ENABLED",
        "variants": {"on": true, "off": false},
        "defaultVariant": "on"
      }
    },
    "metadata": {"version": "1"}
  })"_json;
  ASSERT_TRUE(sync_.TriggerUpdate(valid_json).ok());

  nlohmann::json invalid_json = R"({
    "flags": {
      "other-flag": {
        "state": "ENABLED",
        "variants": {"on": true},
        "defaultVariant": "nope"
      }
    },
    "metadata": {"version": "2"}
  })"_json;
  EXPECT_FALSE(sync_.TriggerUpdate(invalid_json).ok());

  std::shared_ptr<const nlohmann::json> flags = sync_.GetFlags();
  EXPECT_TRUE(flags->contains("my-flag"));
  EXPECT_FALSE(flags->contains("other-flag"));
  EXPECT_EQ((*sync_.GetMetadata())["version"], "1");
}

}  // namespace flagd
