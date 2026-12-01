#include <cstdlib>
#include <iostream>

#include "absl/status/status.h"
#include "defines.hpp"  // for BEFORE_ALL, BEFORE, AFTER, AFTER_ALL
#include "openfeature/openfeature_api.h"
#include "providers/flagd/tests/gherkin/test_context.h"
#include "providers/flagd/tests/gherkin/test_env.h"

namespace {

using openfeature::contrib::flagd::test::Launchpad;
using openfeature::contrib::flagd::test::ResetScenarioState;
using openfeature::contrib::flagd::test::StartTestbed;
using openfeature::contrib::flagd::test::StopTestbed;

}  // namespace

BEFORE_ALL(StartTestbedHook) {
  if (const absl::Status status = StartTestbed(); !status.ok()) {
    // BEFORE_ALL can't fail a run, and continuing would report every scenario
    // as a provider bug
    std::cerr << "CRITICAL: could not start the flagd testbed: " << status
              << '\n';
    StopTestbed();
    std::exit(1);
  }
}

AFTER_ALL(StopTestbedHook) { StopTestbed(); }

BEFORE(ResetScenario) { ResetScenarioState(); }

AFTER(StopProvider) {
  ::openfeature::OpenFeatureAPI::GetInstance().Shutdown();
  if (const absl::Status status = Launchpad("stop"); !status.ok()) {
    std::cerr << "WARNING: " << status << '\n';
  }
}
