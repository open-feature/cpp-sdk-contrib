#ifndef PROVIDERS_FLAGD_TESTS_GHERKIN_TEST_CONTEXT_H_
#define PROVIDERS_FLAGD_TESTS_GHERKIN_TEST_CONTEXT_H_

#include <any>
#include <map>
#include <optional>
#include <string>

#include "flagd/configuration.h"
#include "openfeature/error_code.h"
#include "openfeature/flag_metadata.h"
#include "openfeature/reason.h"
#include "openfeature/value.h"
#include "providers/flagd/tests/gherkin/steps/step_utils.h"

namespace openfeature::contrib::flagd::test {

// Saves environment variables before a scenario overwrites them and puts the
// originals back afterwards, so the BEFORE hook need not duplicate cleanup.
class ScopedEnv {
 public:
  ScopedEnv() = default;
  ~ScopedEnv();

  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;
  ScopedEnv(ScopedEnv&&) = delete;
  ScopedEnv& operator=(ScopedEnv&&) = delete;

  // Sets `name` to `value`, remembering the prior value on first touch.
  void Set(const std::string& name, const std::string& value);

  // Restores every variable touched since the last call. Idempotent.
  void RestoreAll();

 private:
  std::map<std::string, std::optional<std::string>> saved_;
};

struct PendingEvaluation {
  bool declared = false;
  std::string flag_key;
  FlagType flag_type = FlagType::kBoolean;
  std::string default_value_str;
};

// Separate from PendingEvaluation so a THEN step cannot silently assert
// against a previous scenario's leftovers.
struct EvaluationResult {
  bool recorded = false;
  ::openfeature::Value value;
  std::optional<::openfeature::Reason> reason;
  std::optional<std::string> variant;
  std::optional<::openfeature::ErrorCode> error_code;
  ::openfeature::FlagMetadata flag_metadata;
};

struct ScenarioState {
  std::string selector;
  std::string targeting_key;
  std::map<std::string, std::any> context_attributes;
  std::map<std::string, std::map<std::string, ::openfeature::Value>>
      nested_context_attributes;

  PendingEvaluation pending_eval;
  EvaluationResult last_eval;

  // Applied when "a config was initialized" or a provider step runs.
  std::map<std::string, std::string> pending_options;

  std::optional<::flagd::FlagdProviderConfig> config;

  ScopedEnv env;
};

struct TestContext {
  ScenarioState scenario;
};

TestContext& Ctx();

// Restores the environment and clears per-scenario state.
void ResetScenarioState();

}  // namespace openfeature::contrib::flagd::test

#endif  // PROVIDERS_FLAGD_TESTS_GHERKIN_TEST_CONTEXT_H_
