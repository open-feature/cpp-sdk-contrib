#include "sync.h"

#include <exception>
#include <memory>
#include <mutex>
#include <nlohmann/json-schema.hpp>
#include <nlohmann/json_fwd.hpp>
#include <shared_mutex>
#include <string>
#include <utility>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "embedded_schemas.h"

using Json = nlohmann::json;
using nlohmann::json_schema::json_validator;

namespace flagd {

namespace {
void Loader(const nlohmann::json_uri& uri, Json& schema) {
  const std::string& path = uri.path();
  auto pos = path.find_last_of('/');
  std::string filename =
      (pos == std::string::npos) ? path : path.substr(pos + 1);
  auto schema_it = schema::schemas.find(filename);
  if (schema_it != schema::schemas.end()) {
    schema = Json::parse(schema_it->second);
  } else {
    LOG(ERROR) << "Schema not found for filename: " << filename;
  }
}

absl::Status ValidateFlagStructure(const std::string& key,
                                   const nlohmann::json& flag) {
  if (!flag.is_object()) {
    return absl::InvalidArgumentError(
        absl::StrCat("flag: ", key, " is not an object"));
  }
  const nlohmann::json state = flag.value("state", nlohmann::json());
  if (state != "ENABLED" && state != "DISABLED") {
    return absl::InvalidArgumentError(
        absl::StrCat("flag: ", key, " has invalid state: ", state.dump()));
  }
  if (!flag.contains("variants") || !flag["variants"].is_object()) {
    return absl::InvalidArgumentError(
        absl::StrCat("flag: ", key, " has no variants object"));
  }
  const nlohmann::json default_variant =
      flag.value("defaultVariant", nlohmann::json());
  if (!default_variant.is_null() && !default_variant.is_string()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "flag: ", key,
        " has non-string default variant: ", default_variant.dump()));
  }
  return absl::OkStatus();
}
}  // namespace

class FlagSync::Validator {
 public:
  json_validator validator;

  Validator() : validator(Loader) {
    // Initialize with the root schema. This implicitly triggers the Loader if
    // the root schema has $refs to other URIs
    validator.set_root_schema(Json::parse(schema::schemas.at("flagd.json")));
  }

  absl::Status Validate(const Json& json) const {
    try {
      validator.validate(json);
      return absl::OkStatus();
    } catch (const std::exception& e) {
      return absl::InvalidArgumentError(
          absl::StrCat("Flag configuration validation failed: ", e.what()));
    }
  }
};

FlagSync::FlagSync()
    : current_flags_(
          std::make_shared<nlohmann::json>(nlohmann::json::object())),
      global_metadata_(
          std::make_shared<nlohmann::json>(nlohmann::json::object())),
      validator_(std::make_unique<Validator>()) {}

FlagSync::~FlagSync() = default;

absl::Status FlagSync::UpdateFlags(const nlohmann::json& new_json) {
  if (!new_json.is_object() || !new_json.contains("flags") ||
      !new_json["flags"].is_object()) {
    return absl::InvalidArgumentError(
        "Flag configuration validation failed: missing 'flags' object");
  }
  // warn only, as other flagd providers do by default
  if (validator_) {
    if (absl::Status status = validator_->Validate(new_json); !status.ok()) {
      LOG(WARNING) << status;
    }
  }
  // structural errors still reject the payload, as in other flagd providers
  for (const auto& [key, flag] : new_json["flags"].items()) {
    if (absl::Status status = ValidateFlagStructure(key, flag); !status.ok()) {
      return status;
    }
  }

  auto new_flags_snapshot =
      std::make_shared<const nlohmann::json>(new_json["flags"]);
  std::shared_ptr<const nlohmann::json> new_metadata_snapshot;
  if (new_json.contains("metadata")) {
    new_metadata_snapshot =
        std::make_shared<const nlohmann::json>(new_json["metadata"]);
  } else {
    new_metadata_snapshot =
        std::make_shared<const nlohmann::json>(nlohmann::json::object());
  }

  {
    std::scoped_lock lock(flags_mutex_);
    current_flags_ = std::move(new_flags_snapshot);
    global_metadata_ = std::move(new_metadata_snapshot);
  }

  return absl::OkStatus();
}

void FlagSync::ClearFlags() {
  {
    std::scoped_lock lock(flags_mutex_);
    current_flags_ = std::make_shared<nlohmann::json>(nlohmann::json::object());
    global_metadata_ =
        std::make_shared<nlohmann::json>(nlohmann::json::object());
  }
}

std::shared_ptr<const nlohmann::json> FlagSync::GetFlags() const {
  std::shared_lock lock(flags_mutex_);
  return current_flags_;
}

std::shared_ptr<const nlohmann::json> FlagSync::GetMetadata() const {
  std::shared_lock lock(flags_mutex_);
  return global_metadata_;
}

}  // namespace flagd
