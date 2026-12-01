#include <memory>
#include <string>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "defines.hpp"  // for GIVEN
#include "flagd/configuration.h"
#include "flagd/provider.h"
#include "get_args.hpp"  // for CUKE_ARG
#include "openfeature/openfeature_api.h"
#include "openfeature/provider_status.h"
#include "providers/flagd/tests/gherkin/steps/step_utils.h"
#include "providers/flagd/tests/gherkin/test_context.h"
#include "providers/flagd/tests/gherkin/test_env.h"

namespace {

using openfeature::contrib::flagd::test::Ctx;
using openfeature::contrib::flagd::test::FailStep;
using openfeature::contrib::flagd::test::kFlagdSyncPort;
using openfeature::contrib::flagd::test::Launchpad;
using openfeature::contrib::flagd::test::TestbedLogTail;
using openfeature::contrib::flagd::test::TestbedPort;

// Starts flagd with a launchpad config and registers a provider against it.
void StartProvider(const std::string& launchpad_config) {
  if (const absl::Status status =
          Launchpad("start?config=" + launchpad_config);
      !status.ok()) {
    FailStep(status.ToString());
    return;
  }
  const absl::StatusOr<int> port = TestbedPort(kFlagdSyncPort);
  if (!port.ok()) {
    FailStep(port.status().ToString());
    return;
  }

  ::flagd::FlagdProviderConfig config;
  config.SetHost("localhost");
  config.SetPort(*port);
  config.SetDeadlineMs(5000);
  if (!Ctx().scenario.selector.empty()) {
    config.SetSelector(Ctx().scenario.selector);
  }

  auto& api = ::openfeature::OpenFeatureAPI::GetInstance();
  api.SetProviderAndWait(std::make_shared<::flagd::FlagdProvider>(config));
  // SetProviderAndWait doesn't report init failures
  if (api.GetProviderStatus() != ::openfeature::ProviderStatus::kReady) {
    FailStep("provider did not become ready\nlast lines of the flagd log:\n" +
             TestbedLogTail());
  }
}

}  // namespace

GIVEN(AnOptionOfTypeWithValue,
      "an option {string} of type {string} with value {string}") {
  const std::string option = CUKE_ARG(1);
  const std::string value = CUKE_ARG(3);
  Ctx().scenario.pending_options[option] = value;
  if (option == "selector") {
    Ctx().scenario.selector = value;
  }
}

GIVEN(AStableFlagdProvider, "a stable flagd provider") {
  StartProvider("default");
}

GIVEN(AMetadataFlagdProvider, "a metadata flagd provider") {
  StartProvider("metadata");
}
