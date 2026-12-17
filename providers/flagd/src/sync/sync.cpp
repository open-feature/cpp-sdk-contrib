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
#include "absl/status/statusor.h"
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

// Checks that the flag's "defaultVariant", when set, names one of the flag's
// variants. A missing or null "defaultVariant" is allowed (the evaluator then
// falls back to the caller's default value). An empty "defaultVariant" is
// allowed too, because flagd serializes a missing or null defaultVariant as ""
// over SyncFlags and rejecting it would reject the whole payload; the
// evaluator does not treat "" as unset yet (see the TODO(#182) in
// evaluator.cpp). Expects a flag that passed ValidateFlagStructure.
absl::Status ValidateDefaultVariant(const std::string& key, const Json& flag) {
  auto default_variant_it = flag.find("defaultVariant");
  if (default_variant_it == flag.end() || !default_variant_it->is_string()) {
    return absl::OkStatus();
  }
  const auto& default_variant =
      default_variant_it->get_ref<const std::string&>();
  if (default_variant.empty() || flag["variants"].contains(default_variant)) {
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError(absl::StrCat(
      "Flag configuration validation failed: default variant '",
      default_variant, "' isn't a valid variant of flag '", key, "'"));
}

// Validates a single flag. Structural errors reject the whole payload, as in
// other flagd providers.
absl::Status ValidateFlag(const std::string& key, const Json& flag) {
  if (absl::Status status = ValidateFlagStructure(key, flag); !status.ok()) {
    return status;
  }
  return ValidateDefaultVariant(key, flag);
}

// Validates every flag and returns the flags as an object keyed by flag key.
// The flagd schema allows "flags" to be either an object (flag key -> flag)
// or an array of flags that each carry a "key" property. The evaluator looks
// flags up by key, so an array is converted to the equivalent object. Every
// array element is validated before it is inserted, so an invalid entry is
// rejected even if a later entry has the same key. If the same key appears
// more than once, the last occurrence wins.
absl::StatusOr<Json> NormalizeAndValidateFlags(const Json& flags) {
  if (flags.is_object()) {
    for (const auto& [key, flag] : flags.items()) {
      if (absl::Status status = ValidateFlag(key, flag); !status.ok()) {
        return status;
      }
    }
    return flags;
  }

  Json normalized = Json::object();
  for (const Json& flag : flags) {
    auto key_it = flag.find("key");
    if (key_it == flag.end() || !key_it->is_string() ||
        key_it->get_ref<const std::string&>().empty()) {
      return absl::InvalidArgumentError(
          "Flag configuration validation failed: every flag in a \"flags\" "
          "array must have a non-empty string \"key\"");
    }
    const auto& key = key_it->get_ref<const std::string&>();
    Json flag_without_key = flag;
    flag_without_key.erase("key");
    if (absl::Status status = ValidateFlag(key, flag_without_key);
        !status.ok()) {
      return status;
    }
    if (normalized.contains(key)) {
      LOG(WARNING) << "Duplicate flag key '" << key
                   << "' in \"flags\" array; the last occurrence wins";
    }
    normalized[key] = std::move(flag_without_key);
  }
  return normalized;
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
      !(new_json["flags"].is_object() || new_json["flags"].is_array())) {
    return absl::InvalidArgumentError(
        "Flag configuration validation failed: missing 'flags' object or "
        "array");
  }
  // warn only, as other flagd providers do by default
  if (validator_) {
    if (absl::Status status = validator_->Validate(new_json); !status.ok()) {
      LOG(WARNING) << status;
    }
  }
  // Validates every flag and normalizes an array to an object.
  absl::StatusOr<Json> normalized_flags =
      NormalizeAndValidateFlags(new_json["flags"]);
  if (!normalized_flags.ok()) {
    return normalized_flags.status();
  }

  auto new_flags_snapshot =
      std::make_shared<const nlohmann::json>(*std::move(normalized_flags));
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
