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

// A Windows-style command line ("\"C:/x y/a.exe\" --opt \"two words\"") split into argv the way
// CommandLineToArgvW does: whitespace separates, double quotes group, \" is a quote, and other
// backslashes are literal. Lets code that builds CreateProcess command lines run its program
// directly on POSIX, never through a shell.
std::vector<std::string> split_command_line(const std::string& command_line);

struct SpawnOptions {
    std::string cwd;                                            // "" = the caller's
    std::vector<std::pair<std::string, std::string>> env;       // set in the child's environment
    bool capture_output = false;   // stdout (and stderr with merge_stderr) readable via read()
    bool merge_stderr = true;      // stderr goes with stdout (captured) or to /dev/null
    bool stdin_pipe = false;       // write() feeds the child's stdin; otherwise /dev/null
    bool owned = true;             // stop_owned_children() ends it (Windows: WSM's job object)
};

// One child process, never started through a shell. Movable, not copyable; the destructor
// closes the pipes but leaves a running child alone (wait() or kill() it first).
class ChildProcess {
public:
    ChildProcess() = default;
    ~ChildProcess();
    ChildProcess(ChildProcess&& other) noexcept;
    ChildProcess& operator=(ChildProcess&& other) noexcept;
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    bool spawn(const std::vector<std::string>& args, const SpawnOptions& options, std::string* err = nullptr);
    int pid() const { return pid_; }
    bool running();
    // Output that is there within timeout_ms (-1 = until some arrives or the pipe closes).
    // Returns bytes appended to out; 0 = nothing yet; -1 = the pipe is closed (EOF).
    long read(std::string& out, int timeout_ms);
    // All output until the child closes it (or timeout_ms passes, -1 = no limit).
    void read_all(std::string& out, int timeout_ms = -1);
    bool write(const std::string& data);
    void close_stdin();
    // Waits up to timeout_ms (-1 = no limit). True once it has exited; exit_code() is then valid
    // (128 + signal for a killed child).
    bool wait(int timeout_ms = -1);
    int exit_code() const { return exit_code_; }
    void kill(int signal_number = 9);

private:
    void close_fds();
    int pid_ = -1;
    int out_fd_ = -1;
    int in_fd_ = -1;
    int exit_code_ = -1;
};

// Runs args and waits for it. Returns its exit code, or -1 when it could not start or timed out
// (it is killed then). Output goes to `output` when given.
int run_process(const std::vector<std::string>& args, std::string* output = nullptr, int timeout_ms = -1,
                const SpawnOptions& options = {});

// Children started with SpawnOptions::owned: ended by stop_owned_children() (Quit), after which
// no owned child can be started. Children survive a daemon that exits without it, as on Windows.
void stop_owned_children();

} // namespace wsm::core
#endif
