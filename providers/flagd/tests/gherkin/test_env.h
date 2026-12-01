#ifndef PROVIDERS_FLAGD_TESTS_GHERKIN_TEST_ENV_H_
#define PROVIDERS_FLAGD_TESTS_GHERKIN_TEST_ENV_H_

#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace openfeature::contrib::flagd::test {

// Container ports of the flagd-testbed compose service.
inline constexpr int kFlagdSyncPort = 8015;

absl::StatusOr<std::string> GetRunfilePath(std::string_view relative_path);

// Resolves a feature file CLI argument: returns `feature_arg` unchanged if it
// already exists on disk, or resolves it against @flagd_testbed runfiles when a
// bare filename (e.g. "targeting.feature") or runfiles-relative path is given.
// A trailing ":<line>[:<line>...]" filter is preserved.
std::string ResolveFeaturePath(std::string_view feature_arg);

// Starts the flagd-testbed docker compose stack, as the other SDKs do. Safe to
// call more than once; only the first call does anything.
absl::Status StartTestbed();

// Safe to call when the testbed was never started.
void StopTestbed();

// Host port mapped to `container_port` of the flagd service.
absl::StatusOr<int> TestbedPort(int container_port);

// Calls a launchpad endpoint, e.g. "start?config=default", "change", "stop".
absl::Status Launchpad(std::string_view path);

std::string TestbedLogTail();

}  // namespace openfeature::contrib::flagd::test

#endif  // PROVIDERS_FLAGD_TESTS_GHERKIN_TEST_ENV_H_
