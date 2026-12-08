#include "wsm/posix_process.hpp"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <set>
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

std::vector<std::string> split_command_line(const std::string& line) {
    std::vector<std::string> args;
    std::string cur;
    bool in_arg = false, quoted = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\\') {
            // Backslashes are literal unless they precede a quote: 2n -> n and the quote toggles,
            // 2n+1 -> n and a literal quote.
            size_t n = 0;
            while (i < line.size() && line[i] == '\\') { ++n; ++i; }
            if (i < line.size() && line[i] == '"') {
                cur.append(n / 2, '\\');
                if (n % 2) cur.push_back('"');
                else quoted = !quoted;
            } else {
                cur.append(n, '\\');
                --i;
            }
            in_arg = true;
        } else if (c == '"') {
            quoted = !quoted;
            in_arg = true;
        } else if ((c == ' ' || c == '\t' || c == '\n' || c == '\r') && !quoted) {
            if (in_arg) { args.push_back(cur); cur.clear(); in_arg = false; }
        } else {
            cur.push_back(c);
            in_arg = true;
        }
    }
    if (in_arg) args.push_back(cur);
    return args;
}

namespace {

std::mutex owned_mutex;
std::set<int> owned_pids;
bool owned_closing = false;

void forget_owned(int pid) {
    std::lock_guard<std::mutex> lock(owned_mutex);
    owned_pids.erase(pid);
}

} // namespace

ChildProcess::~ChildProcess() { close_fds(); }

ChildProcess::ChildProcess(ChildProcess&& o) noexcept
    : pid_(o.pid_), out_fd_(o.out_fd_), in_fd_(o.in_fd_), exit_code_(o.exit_code_) {
    o.pid_ = -1; o.out_fd_ = -1; o.in_fd_ = -1;
}

ChildProcess& ChildProcess::operator=(ChildProcess&& o) noexcept {
    if (this != &o) {
        close_fds();
        pid_ = o.pid_; out_fd_ = o.out_fd_; in_fd_ = o.in_fd_; exit_code_ = o.exit_code_;
        o.pid_ = -1; o.out_fd_ = -1; o.in_fd_ = -1;
    }
    return *this;
}

void ChildProcess::close_fds() {
    if (out_fd_ >= 0) close(out_fd_);
    if (in_fd_ >= 0) close(in_fd_);
    out_fd_ = in_fd_ = -1;
}

bool ChildProcess::spawn(const std::vector<std::string>& args, const SpawnOptions& options, std::string* err) {
    auto fail = [&](const char* what) {
        if (err) *err = std::string(what) + ": " + std::strerror(errno);
        return false;
    };
    if (args.empty()) { errno = EINVAL; return fail("no program"); }
    close_fds();
    exit_code_ = -1;
    auto argv = make_argv(args);
    std::vector<std::string> env_storage;
    for (char** e = environ; e && *e; ++e) {
        const char* eq = std::strchr(*e, '=');
        const std::string key(*e, eq ? static_cast<size_t>(eq - *e) : std::strlen(*e));
        const bool overridden = std::any_of(options.env.begin(), options.env.end(),
                                            [&](const auto& kv) { return kv.first == key; });
        if (!overridden) env_storage.emplace_back(*e);
    }
    for (const auto& [k, v] : options.env) env_storage.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (auto& s : env_storage) envp.push_back(s.data());
    envp.push_back(nullptr);
    const char* cwd = options.cwd.empty() ? nullptr : options.cwd.c_str();

    int out_pipe[2] = {-1, -1}, in_pipe[2] = {-1, -1};
    if (options.capture_output && pipe2(out_pipe, O_CLOEXEC) != 0) return fail("pipe");
    // Stdin through a socket: a child that exits unread gives EPIPE, never SIGPIPE.
    if (options.stdin_pipe && socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, in_pipe) != 0) {
        if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
        return fail("socketpair");
    }
    const int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    const int child_out = options.capture_output ? out_pipe[1] : devnull;
    const int child_err = options.merge_stderr ? child_out : devnull;
    const int child_in = options.stdin_pipe ? in_pipe[1] : devnull;

    {
        std::lock_guard<std::mutex> lock(owned_mutex);
        if (options.owned && owned_closing) {
            errno = ESHUTDOWN;
            if (devnull >= 0) close(devnull);
            for (int fd : {out_pipe[0], out_pipe[1], in_pipe[0], in_pipe[1]}) if (fd >= 0) close(fd);
            return fail("shutting down");
        }
        pid_ = fork();
        if (pid_ == 0) {
            child_redirect(child_in, STDIN_FILENO);
            child_redirect(child_out, STDOUT_FILENO);
            child_redirect(child_err, STDERR_FILENO);
            if (cwd && chdir(cwd) != 0) _exit(127);
            execvpe(argv[0], argv.data(), envp.data());
            _exit(127);
        }
        if (pid_ > 0 && options.owned) owned_pids.insert(pid_);
    }
    const int fork_errno = errno;
    if (devnull >= 0) close(devnull);
    if (out_pipe[1] >= 0) close(out_pipe[1]);
    if (in_pipe[1] >= 0) close(in_pipe[1]);
    out_fd_ = out_pipe[0];
    in_fd_ = in_pipe[0];
    if (pid_ < 0) {
        close_fds();
        errno = fork_errno;
        return fail("fork");
    }
    return true;
}

bool ChildProcess::running() {
    if (pid_ <= 0 || exit_code_ >= 0) return false;
    return !wait(0);
}

long ChildProcess::read(std::string& out, int timeout_ms) {
    if (out_fd_ < 0) return -1;
    pollfd pfd{out_fd_, POLLIN, 0};
    int pr;
    do { pr = poll(&pfd, 1, timeout_ms); } while (pr < 0 && errno == EINTR);
    if (pr <= 0) return 0;
    char buf[8192];
    ssize_t n;
    do { n = ::read(out_fd_, buf, sizeof(buf)); } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        close(out_fd_);
        out_fd_ = -1;
        return -1;
    }
    out.append(buf, static_cast<size_t>(n));
    return static_cast<long>(n);
}

void ChildProcess::read_all(std::string& out, int timeout_ms) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms);
    while (out_fd_ >= 0) {
        const int left = timeout_ms < 0 ? -1 : ms_left(deadline);
        if (timeout_ms >= 0 && left == 0) break;
        read(out, left);
    }
}

bool ChildProcess::write(const std::string& data) {
    size_t sent = 0;
    while (in_fd_ >= 0 && sent < data.size()) {
        const ssize_t n = send(in_fd_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return sent == data.size();
}

void ChildProcess::close_stdin() {
    if (in_fd_ >= 0) close(in_fd_);
    in_fd_ = -1;
}

bool ChildProcess::wait(int timeout_ms) {
    if (pid_ <= 0) return true;
    if (exit_code_ >= 0) return true;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms);
    for (;;) {
        int st = 0;
        const pid_t r = waitpid(pid_, &st, timeout_ms < 0 ? 0 : WNOHANG);
        if (r == pid_) {
            exit_code_ = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1;
            forget_owned(pid_);
            return true;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { exit_code_ = 1; forget_owned(pid_); return true; }   // reaped elsewhere
        if (ms_left(deadline) == 0) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min(10, std::max(1, ms_left(deadline)))));
    }
}

void ChildProcess::kill(int signal_number) {
    if (pid_ > 0 && exit_code_ < 0) ::kill(pid_, signal_number);
}

int run_process(const std::vector<std::string>& args, std::string* output, int timeout_ms, const SpawnOptions& options) {
    SpawnOptions o = options;
    o.capture_output = output != nullptr;
    ChildProcess child;
    if (!child.spawn(args, o)) return -1;
    // One deadline for reading and exiting together.
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms);
    if (output) child.read_all(*output, timeout_ms);
    if (!child.wait(timeout_ms < 0 ? -1 : ms_left(deadline))) {
        child.kill(SIGKILL);
        child.wait();
        return -1;
    }
    return child.exit_code();
}

void stop_owned_children() {
    std::set<int> pids;
    {
        std::lock_guard<std::mutex> lock(owned_mutex);
        owned_closing = true;
        pids = owned_pids;
    }
    for (int pid : pids) ::kill(pid, SIGTERM);
    for (int i = 0; i < 50; ++i) {
        bool any = false;
        for (int pid : pids) if (::kill(pid, 0) == 0) { int st; if (waitpid(pid, &st, WNOHANG) == 0) any = true; }
        if (!any) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    for (int pid : pids) ::kill(pid, SIGKILL);
}

} // namespace wsm::core
