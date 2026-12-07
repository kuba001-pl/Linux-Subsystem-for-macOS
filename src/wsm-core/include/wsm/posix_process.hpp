#pragma once
// Running helper programs on POSIX hosts without a shell: argv goes straight to execvp, so no
// argument is ever interpreted by /bin/sh. Safe to call from multi-threaded processes (all
// allocation happens before fork) and never raises SIGPIPE in the caller.
#ifndef _WIN32
#include <string>
#include <utility>
#include <vector>

namespace wsm::core {

// Runs args[0] (searched in PATH) and collects its stdout (stderr too with merge_stderr).
// True when it exited with status 0 within timeout_ms; a program still running then is killed.
bool run_capture(const std::vector<std::string>& args, std::string& out, int timeout_ms = 500,
                 bool merge_stderr = false);

// Runs args[0] with `input` on its stdin. True when it exited with status 0 within timeout_ms.
bool run_with_input(const std::vector<std::string>& args, const std::string& input, int timeout_ms = 500);

// Spawns args[0] detached from the caller's stdio: stdin from /dev/null, stdout and stderr to
// log_fd (or /dev/null when log_fd < 0), with `env_overrides` set in its environment.
// Returns the child's pid, or -1 with errno set.
int spawn_logged(const std::vector<std::string>& args, int log_fd,
                 const std::vector<std::pair<std::string, std::string>>& env_overrides = {});

} // namespace wsm::core
#endif
