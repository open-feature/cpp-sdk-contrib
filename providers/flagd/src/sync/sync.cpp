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

// Returns the flags as an object keyed by flag key. The flagd schema allows
// "flags" to be either an object (flag key -> flag) or an array of flags that
// each carry a "key" property. The evaluator looks flags up by key, so an
// array is converted to the equivalent object. If the same key appears more
// than once, the last occurrence wins.
absl::StatusOr<Json> NormalizeFlags(const Json& flags) {
  if (!flags.is_array()) {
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
    auto key = key_it->get_ref<const std::string&>();
    if (normalized.contains(key)) {
      LOG(WARNING) << "Duplicate flag key '" << key
                   << "' in \"flags\" array; the last occurrence wins";
    }
    Json flag_without_key = flag;
    flag_without_key.erase("key");
    normalized[key] = std::move(flag_without_key);
  }
  return normalized;
}

// Checks that every flag's "defaultVariant", when set, names one of the
// flag's variants. A missing, null or empty "defaultVariant" is allowed (the
// evaluator then falls back to the caller's default value).
absl::Status ValidateDefaultVariants(const Json& flags) {
  for (const auto& [key, flag] : flags.items()) {
    auto default_variant_it = flag.find("defaultVariant");
    if (default_variant_it == flag.end() || !default_variant_it->is_string()) {
      continue;
    }
    auto default_variant = default_variant_it->get_ref<const std::string&>();
    if (default_variant.empty()) {
      continue;
    }
    auto variants_it = flag.find("variants");
    if (variants_it == flag.end() || !variants_it->is_object() ||
        !variants_it->contains(default_variant)) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Flag configuration validation failed: default variant '",
          default_variant, "' isn't a valid variant of flag '", key, "'"));
    }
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
  if (validator_) {
    absl::Status status = validator_->Validate(new_json);
    if (!status.ok()) {
      return status;
    }
  }

  absl::StatusOr<Json> normalized_flags = NormalizeFlags(new_json["flags"]);
  if (!normalized_flags.ok()) {
    return normalized_flags.status();
  }
  if (absl::Status status = ValidateDefaultVariants(*normalized_flags);
      !status.ok()) {
    return status;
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
