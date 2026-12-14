#include "providers/flagd/tests/gherkin/test_env.h"

#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/strip.h"
#include "tools/cpp/runfiles/runfiles.h"

using bazel::tools::cpp::runfiles::Runfiles;
namespace fs = std::filesystem;

namespace openfeature::contrib::flagd::test {

namespace {

constexpr int kLaunchpadPort = 8080;

bool g_started = false;
std::string g_compose_file;
std::string g_project;

// Runs a command without a shell; returns combined stdout and stderr.
absl::StatusOr<std::string> Run(const std::vector<std::string>& args) {
  std::array<int, 2> fds{};
  if (pipe(fds.data()) != 0) {
    return absl::InternalError("pipe failed");
  }
  const pid_t pid = fork();
  if (pid < 0) {
    return absl::InternalError("fork failed");
  }
  if (pid == 0) {
    dup2(fds[1], STDOUT_FILENO);
    dup2(fds[1], STDERR_FILENO);
    close(fds[0]);
    close(fds[1]);
    std::vector<char*> argv;
    for (const std::string& arg : args) {
      argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());
    _exit(127);
  }
  close(fds[1]);
  std::string output;
  std::array<char, 4096> buf{};
  ssize_t n = 0;
  while ((n = read(fds[0], buf.data(), buf.size())) > 0) {
    output.append(buf.data(), static_cast<size_t>(n));
  }
  close(fds[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return absl::InternalError(
        absl::StrCat("'", absl::StrJoin(args, " "), "' failed:\n", output));
  }
  return output;
}

std::vector<std::string> Compose(std::vector<std::string> args) {
  std::vector<std::string> cmd = {"docker",       "compose", "-f",
                                  g_compose_file, "-p",      g_project};
  cmd.insert(cmd.end(), args.begin(), args.end());
  return cmd;
}

}  // namespace

absl::StatusOr<std::string> GetRunfilePath(std::string_view relative_path) {
  static std::string* creation_error = new std::string();
  static Runfiles* runfiles = [] {
    std::string error;
    Runfiles* created = Runfiles::CreateForTest(&error);
    if (created == nullptr) {
      std::error_code err_code;
      const auto exe_path = fs::canonical("/proc/self/exe", err_code);
      if (!err_code) {
        created = Runfiles::Create(exe_path.string(), &error);
      }
    }
    if (created == nullptr) {
      *creation_error = error;
    }
    return created;
  }();

  if (runfiles == nullptr) {
    return absl::InternalError(
        absl::StrCat("failed to create Runfiles: ", *creation_error));
  }
  std::string resolved = runfiles->Rlocation(std::string(relative_path));
  if (resolved.empty()) {
    return absl::NotFoundError(
        absl::StrCat("no runfile named '", relative_path, "'"));
  }
  return resolved;
}

std::string ResolveFeaturePath(std::string_view feature_arg) {
  // cwt-cucumber accepts "file.feature:40[:55]"
  std::string_view path = feature_arg;
  std::string_view lines;
  if (const size_t pos = feature_arg.find(".feature:");
      pos != std::string_view::npos) {
    path = feature_arg.substr(0, pos + 8);
    lines = feature_arg.substr(pos + 8);
  }

  if (fs::exists(path)) {
    return std::string(feature_arg);
  }
  for (const std::string& candidate :
       {std::string(path), absl::StrCat("flagd_testbed/", path),
        absl::StrCat("flagd_testbed/gherkin/", path)}) {
    if (const auto resolved = GetRunfilePath(candidate);
        resolved.ok() && fs::exists(*resolved)) {
      return absl::StrCat(*resolved, lines);
    }
  }
  return std::string(feature_arg);
}

absl::Status StartTestbed() {
  if (g_started) {
    return absl::OkStatus();
  }
  absl::StatusOr<std::string> compose_file =
      GetRunfilePath("flagd_testbed/docker-compose.yaml");
  if (!compose_file.ok()) {
    return compose_file.status();
  }
  g_compose_file = *compose_file;
  // fixed name so the next run removes a stack a killed run left behind
  g_project = "flagd-cpp-gherkin";

  // mounted at /flags; the testbed writes its generated flag files there
  const char* tmp = getenv("TEST_TMPDIR");
  const fs::path flags_dir =
      fs::path(tmp != nullptr ? tmp : fs::temp_directory_path()) /
      absl::StrCat("flagd-flags-", getpid());
  fs::create_directories(flags_dir);
  setenv("FLAGS_DIR", flags_dir.c_str(), 1);

  (void)Run(Compose({"down", "-v", "--remove-orphans"}));
  g_started = true;
  if (auto up = Run(Compose({"up", "-d", "--wait"})); !up.ok()) {
    return up.status();
  }
  return absl::OkStatus();
}

void StopTestbed() {
  if (!g_started) {
    return;
  }
  g_started = false;
  if (auto down = Run(Compose({"down", "-v", "--remove-orphans"}));
      !down.ok()) {
    std::cerr << "WARNING: " << down.status() << '\n';
  }
}

absl::StatusOr<int> TestbedPort(int container_port) {
  absl::StatusOr<std::string> out =
      Run(Compose({"port", "flagd", std::to_string(container_port)}));
  if (!out.ok()) {
    return out.status();
  }
  // e.g. "0.0.0.0:32768"
  const std::string_view mapping = absl::StripAsciiWhitespace(*out);
  int port = 0;
  if (const size_t pos = mapping.rfind(':');
      pos == std::string_view::npos ||
      !absl::SimpleAtoi(mapping.substr(pos + 1), &port)) {
    return absl::InternalError(
        absl::StrCat("unexpected port mapping: ", mapping));
  }
  return port;
}

absl::Status Launchpad(std::string_view path) {
  // busybox wget in the testbed image avoids an HTTP client dependency here
  return Run(Compose({"exec", "-T", "flagd", "wget", "-qO-",
                      absl::StrCat("http://localhost:", kLaunchpadPort, "/",
                                   path)}))
      .status();
}

std::string TestbedLogTail() {
  absl::StatusOr<std::string> out =
      Run(Compose({"logs", "--no-color", "--tail", "40", "flagd"}));
  return out.ok() ? *out : out.status().ToString();
}

}  // namespace openfeature::contrib::flagd::test
