#include "wsm/posix_process.hpp"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <thread>

extern char** environ;

namespace wsm::core {

namespace {

using Clock = std::chrono::steady_clock;

int ms_left(Clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return left > 0 ? static_cast<int>(left) : 0;
}

// argv for execvp, built before fork(): after fork only async-signal-safe calls are allowed.
std::vector<char*> make_argv(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    return argv;
}

// Moves `fd` onto `target` in a forked child (dup2 clears close-on-exec on the copy).
void child_redirect(int fd, int target) {
    if (fd < 0) return;
    if (fd == target) {
        fcntl(fd, F_SETFD, 0);
        return;
    }
    dup2(fd, target);
}

// Waits for `pid` until the deadline, then kills it. True for a clean exit (status 0).
bool reap(pid_t pid, Clock::time_point deadline) {
    int st = 0;
    for (;;) {
        const pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (r < 0 && errno != EINTR) return false;
        if (ms_left(deadline) == 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return false;
}

} // namespace

bool run_capture(const std::vector<std::string>& args, std::string& out, int timeout_ms, bool merge_stderr) {
    out.clear();
    if (args.empty()) return false;
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) return false;
    const int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    auto argv = make_argv(args);

    const pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]); close(pipefd[1]);
        if (devnull >= 0) close(devnull);
        return false;
    }
    if (pid == 0) {
        child_redirect(devnull, STDIN_FILENO);
        child_redirect(pipefd[1], STDOUT_FILENO);
        child_redirect(merge_stderr ? pipefd[1] : devnull, STDERR_FILENO);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(pipefd[1]);
    if (devnull >= 0) close(devnull);

    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[4096];
    bool truncated = false;
    for (;;) {
        pollfd pfd{pipefd[0], POLLIN, 0};
        const int pr = poll(&pfd, 1, ms_left(deadline));
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) break;   // timed out
        const ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<size_t>(n));
            if (out.size() > (4u << 20)) { truncated = true; break; }
        } else if (n == 0 || errno != EINTR) {
            break;   // EOF: the program closed stdout, normally because it is exiting
        }
    }
    close(pipefd[0]);
    // Stdout closes before the process has finished exiting: give it the rest of the time.
    return reap(pid, deadline) && !truncated;
}

bool run_with_input(const std::vector<std::string>& args, const std::string& input, int timeout_ms) {
    if (args.empty()) return false;
    // A socket, not a pipe: send(MSG_NOSIGNAL) reports a reader that went away as EPIPE instead
    // of killing the caller with SIGPIPE.
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return false;
    const int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
    auto argv = make_argv(args);

    const pid_t pid = fork();
    if (pid < 0) {
        close(sv[0]); close(sv[1]);
        if (devnull >= 0) close(devnull);
        return false;
    }
    if (pid == 0) {
        child_redirect(sv[1], STDIN_FILENO);
        child_redirect(devnull, STDOUT_FILENO);
        child_redirect(devnull, STDERR_FILENO);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(sv[1]);
    if (devnull >= 0) close(devnull);
    fcntl(sv[0], F_SETFL, O_NONBLOCK);

    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    size_t written = 0;
    while (written < input.size()) {
        pollfd pfd{sv[0], POLLOUT, 0};
        const int pr = poll(&pfd, 1, ms_left(deadline));
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) break;   // timed out: a helper that stopped reading
        const ssize_t n = send(sv[0], input.data() + written, input.size() - written, MSG_NOSIGNAL);
        if (n > 0) written += static_cast<size_t>(n);
        else if (n < 0 && errno != EINTR && errno != EAGAIN) break;
    }
    close(sv[0]);
    // wl-copy forks a background process to hold the selection and exits promptly.
    return reap(pid, deadline) && written == input.size();
}

int spawn_logged(const std::vector<std::string>& args, int log_fd,
                 const std::vector<std::pair<std::string, std::string>>& env_overrides) {
    if (args.empty()) { errno = EINVAL; return -1; }
    auto argv = make_argv(args);
    // The environment, with the overrides, also built before fork().
    std::vector<std::string> env_storage;
    for (char** e = environ; e && *e; ++e) {
        const char* eq = std::strchr(*e, '=');
        const std::string key(*e, eq ? static_cast<size_t>(eq - *e) : std::strlen(*e));
        bool overridden = false;
        for (const auto& [k, v] : env_overrides) if (k == key) { overridden = true; break; }
        if (!overridden) env_storage.emplace_back(*e);
    }
    for (const auto& [k, v] : env_overrides) env_storage.push_back(k + "=" + v);
    std::vector<char*> envp;
    envp.reserve(env_storage.size() + 1);
    for (auto& s : env_storage) envp.push_back(s.data());
    envp.push_back(nullptr);
    // A log opened while stdin was closed is fd 0, which the child's stdin would overwrite.
    int moved_log = -1;
    if (log_fd == STDIN_FILENO) log_fd = moved_log = fcntl(log_fd, F_DUPFD_CLOEXEC, 3);
    const int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    const int out_fd = log_fd >= 0 ? log_fd : devnull;

    const pid_t pid = fork();
    if (pid < 0) {
        const int e = errno;
        if (devnull >= 0) close(devnull);
        if (moved_log >= 0) close(moved_log);
        errno = e;
        return -1;
    }
    if (pid == 0) {
        child_redirect(devnull, STDIN_FILENO);
        child_redirect(out_fd, STDOUT_FILENO);
        child_redirect(out_fd, STDERR_FILENO);
        execvpe(argv[0], argv.data(), envp.data());
        _exit(127);
    }
    if (devnull >= 0) close(devnull);
    if (moved_log >= 0) close(moved_log);
    return pid;
}

} // namespace wsm::core
