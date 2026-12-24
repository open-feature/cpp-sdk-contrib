load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library", "cc_test")

# cwt-cucumber requires C++20. The provider itself targets C++17, so this must
# stay scoped to these targets rather than moving into .bazelrc. copts are not
# propagated across targets in either direction, which is why @cwt_cucumber
# carries its own copy for its own sources.
GHERKIN_COPTS = ["-std=c++20"]

# Feature files the provider can currently satisfy.
#
# Deliberately excluded:
#   connection.feature, events.feature  - need event-handler steps, and the
#                                         provider exposes no event API yet.
#   contextEnrichment.feature           - needs sync-metadata enrichment.
#   sync-payload.feature                - needs sync-metadata enrichment.
#   rpc-caching.feature                 - @rpc only; there is no RPC resolver.
#
# Listing them would add roughly 170 permanently-undefined steps, which buries
# real regressions in noise. Add a file here as soon as its steps exist.
SUPPORTED_FEATURES = [
    "@flagd_testbed//:gherkin/config.feature",
    "@flagd_testbed//:gherkin/disabled.feature",
    "@flagd_testbed//:gherkin/evaluation.feature",
    "@flagd_testbed//:gherkin/metadata.feature",
    "@flagd_testbed//:gherkin/selector.feature",
    "@flagd_testbed//:gherkin/targeting.feature",
]

# The suite runs the flagd-testbed compose stack, so it needs docker and can't
# run in the sandbox.
# Provider gaps; remove a tag once its scenarios pass.
GHERKIN_EXCLUDED_TAGS = [
    # no event-payload steps yet
    "@change-event-excludes-unchanged",
    "@deprecated",
    "@env-var",
    "@forbidden",
    "@fractional-v1",
    "@fractional-v2",
    # no event-payload steps yet
    "@metadata-change",
    "@no-default-variant",
    "@semver-edge-cases",
    "@stream",
]

GHERKIN_DATA = ["@flagd_testbed//:docker-compose.yaml"]

GHERKIN_ENV_INHERIT = [
    "DOCKER_HOST",
    "HOME",
    "PATH",
]

# `e2e` keeps the suite out of a plain `bazel test`; run it with --config=e2e
GHERKIN_TAGS = [
    "e2e",
    "no-sandbox",
    "requires-docker",
    "requires-network",
]

# Deliberately NOT built with GHERKIN_COPTS. absl::SourceLocation aliases to
# std::source_location only under C++20, which changes the mangled name of
# every absl error factory. Abseil itself is built at the repo's default
# standard, so a C++20 translation unit calling absl::NotFoundError fails to
# link. This layer pulls in no cucumber headers, so it stays on the default
# standard and can use absl::Status; the C++20 step definitions only ever
# consume the returned Status, never construct one.
cc_library(
    name = "test_env",
    testonly = True,
    srcs = ["test_env.cpp"],
    hdrs = ["test_env.h"],
    data = GHERKIN_DATA,
    deps = [
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@bazel_tools//tools/cpp/runfiles",
    ],
)

# Step definitions register from static initializers that nothing in main()
# references, so without alwayslink the linker drops every object file here and
# every step reports as UNDEFINED.
cc_library(
    name = "gherkin_steps",
    testonly = True,
    srcs = [
        "steps/config_steps.cpp",
        "steps/context_steps.cpp",
        "steps/evaluation_steps.cpp",
        "steps/flag_steps.cpp",
        "steps/lifecycle_steps.cpp",
        "steps/provider_steps.cpp",
        "steps/step_utils.cpp",
        "test_context.cpp",
    ],
    hdrs = [
        "steps/step_utils.h",
        "test_context.h",
    ],
    copts = GHERKIN_COPTS,
    data = GHERKIN_DATA,
    deps = [
        ":test_env",
        "//providers/flagd/src:flagd_provider",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/strings",
        "@bazel_tools//tools/cpp/runfiles",
        "@com_github_grpc_grpc//:grpc++",
        "@cwt_cucumber//:cwt-cucumber",
        "@nlohmann_json//:json",
        "@openfeature_cpp_sdk//openfeature",
        "@openfeature_cpp_sdk//openfeature:openfeature_api",
    ],
    alwayslink = True,
)

cc_test(
    name = "gherkin_test",
    size = "large",
    srcs = ["test_runner.cpp"],
    args = ["$(rootpath %s)" % feature for feature in SUPPORTED_FEATURES],
    copts = GHERKIN_COPTS,
    data = SUPPORTED_FEATURES + GHERKIN_DATA,
    env = {
        # The provider is in-process only; @rpc-tagged scenarios would
        # otherwise run against the sync port and fail for the wrong reason.
        "GHERKIN_TAGS": " and ".join(["@in-process"] + [
            "not " + tag
            for tag in GHERKIN_EXCLUDED_TAGS
        ]),
    },
    env_inherit = GHERKIN_ENV_INHERIT,
    tags = GHERKIN_TAGS,
    deps = [
        ":gherkin_steps",
        ":test_env",
        "@cwt_cucumber//:cwt-cucumber",
    ],
)

# Same binary without the Bazel test harness, for running a subset by hand:
#   bazel run //providers/flagd/tests/gherkin:gherkin_bin -- \
#       --tags "@in-process and @targeting" <path/to/feature>
cc_binary(
    name = "gherkin_bin",
    testonly = True,
    srcs = ["test_runner.cpp"],
    copts = GHERKIN_COPTS,
    data = SUPPORTED_FEATURES + GHERKIN_DATA,
    deps = [
        ":gherkin_steps",
        ":test_env",
        "@cwt_cucumber//:cwt-cucumber",
    ],
)
