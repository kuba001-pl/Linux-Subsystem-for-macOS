#include "wsm/services.hpp"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace wsm::services {

namespace {

bool cmd_exists(const char* name) {
    const char* path_env = std::getenv("PATH");
    if (!path_env) path_env = "/usr/local/bin:/usr/bin:/bin";
    std::string path_str(path_env);
    size_t pos = 0;
    while (pos <= path_str.size()) {
        size_t colon = path_str.find(':', pos);
        std::string dir = (colon == std::string::npos) ? path_str.substr(pos) : path_str.substr(pos, colon - pos);
        if (!dir.empty()) {
            std::string full = dir + "/" + name;
            if (access(full.c_str(), X_OK) == 0) return true;
        }
        if (colon == std::string::npos) break;
        pos = colon + 1;
    }
    return false;
}

bool run_capture_stdout(const std::vector<std::string>& args, std::string& out, int timeout_ms = 500) {
    if (args.empty()) return false;
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }

    close(pipefd[1]);
    fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
    out.clear();

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[4096];
    bool eof = false;
    while (!eof && std::chrono::steady_clock::now() < deadline) {
        struct pollfd pfd{pipefd[0], POLLIN, 0};
        int rem = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count());
        if (rem < 1) rem = 1;
        int pr = poll(&pfd, 1, rem);
        if (pr > 0) {
            ssize_t n = read(pipefd[0], buf, sizeof(buf));
            if (n > 0) {
                out.append(buf, static_cast<size_t>(n));
                if (out.size() > (4u << 20)) break;
            } else if (n == 0) {
                eof = true;
            } else if (errno != EAGAIN && errno != EINTR) {
                break;
            }
        } else if (pr == 0) {
            break;
        }
    }
    close(pipefd[0]);

    int st = 0;
    if (waitpid(pid, &st, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        return false;
    }
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

bool run_feed_stdin(const std::vector<std::string>& args, const std::string& input, int timeout_ms = 500) {
    if (args.empty()) return false;
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        close(pipefd[1]);
        dup2(pipefd[0], STDIN_FILENO);
        close(pipefd[0]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }

    close(pipefd[0]);
    size_t written = 0;
    while (written < input.size()) {
        ssize_t n = write(pipefd[1], input.data() + written, input.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        written += static_cast<size_t>(n);
    }
    close(pipefd[1]);

    // Note: wl-copy forks a background daemon to hold the Wayland selection and exits promptly.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int st = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return WIFEXITED(st) && WEXITSTATUS(st) == 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return false;
}

bool is_wayland_session() {
    const char* wd = std::getenv("WAYLAND_DISPLAY");
    return wd && *wd;
}

bool is_x11_session() {
    const char* d = std::getenv("DISPLAY");
    return d && *d;
}

} // namespace

// ============================================================================
// ClipboardBridge (Linux: Wayland wl-copy/wl-paste, X11 xclip/xsel)
// ============================================================================
struct ClipboardBridge::Impl {
    TextCallback on_change;
    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::mutex mu;
    std::string last_seen;
    std::thread thread;
};

ClipboardBridge::ClipboardBridge() : impl_(std::make_unique<Impl>()) {}
ClipboardBridge::~ClipboardBridge() { stop(); }

bool ClipboardBridge::start(TextCallback on_host_clipboard_change) {
    if (impl_->running.load()) return true;
    impl_->on_change = std::move(on_host_clipboard_change);
    impl_->stop_requested.store(false);
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->last_seen = get_host_text();
    }
    impl_->running.store(true);
    impl_->thread = std::thread([this]() {
        while (!impl_->stop_requested.load()) {
            for (int i = 0; i < 4 && !impl_->stop_requested.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (impl_->stop_requested.load()) break;
            std::string current = get_host_text();
            bool changed = false;
            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                if (!current.empty() && current != impl_->last_seen) {
                    impl_->last_seen = current;
                    changed = true;
                }
            }
            if (changed && impl_->on_change) {
                impl_->on_change(current);
            }
        }
        impl_->running.store(false);
    });
    return true;
}

void ClipboardBridge::stop() {
    if (!impl_->running.load() && !impl_->thread.joinable()) return;
    impl_->stop_requested.store(true);
    if (impl_->thread.joinable()) impl_->thread.join();
    impl_->running.store(false);
}

bool ClipboardBridge::set_host_text(const std::string& utf8_text) {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->last_seen = utf8_text;
    }
    if (is_wayland_session() && cmd_exists("wl-copy")) {
        return run_feed_stdin({"wl-copy", "--type", "text/plain;charset=utf-8"}, utf8_text);
    }
    if (is_x11_session() && cmd_exists("xclip")) {
        return run_feed_stdin({"xclip", "-selection", "clipboard", "-in"}, utf8_text);
    }
    if (is_x11_session() && cmd_exists("xsel")) {
        return run_feed_stdin({"xsel", "--clipboard", "--input"}, utf8_text);
    }
    return false;
}

std::string ClipboardBridge::get_host_text() const {
    std::string out;
    if (is_wayland_session() && cmd_exists("wl-paste")) {
        if (run_capture_stdout({"wl-paste", "--no-newline", "--type", "text/plain;charset=utf-8"}, out)) {
            return out;
        }
        if (run_capture_stdout({"wl-paste", "--no-newline"}, out)) {
            return out;
        }
    }
    if (is_x11_session() && cmd_exists("xclip")) {
        if (run_capture_stdout({"xclip", "-selection", "clipboard", "-out"}, out)) {
            return out;
        }
    }
    if (is_x11_session() && cmd_exists("xsel")) {
        if (run_capture_stdout({"xsel", "--clipboard", "--output"}, out)) {
            return out;
        }
    }
    return {};
}

// ============================================================================
// WasapiAudioBridge (Linux audio stub: QEMU handles PipeWire/PulseAudio directly via -audiodev pa)
// ============================================================================
struct WasapiAudioBridge::Impl {
    bool initialized = false;
    uint32_t sample_rate = 48000;
    uint16_t channels = 2;
    std::string device_name = "PipeWire / PulseAudio (QEMU)";
    std::mutex mutex;
};

WasapiAudioBridge::WasapiAudioBridge() : impl_(std::make_unique<Impl>()) {}
WasapiAudioBridge::~WasapiAudioBridge() { shutdown(); }

bool WasapiAudioBridge::initialize(uint32_t sample_rate, uint16_t channels) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->sample_rate = sample_rate;
    impl_->channels = channels;
    impl_->initialized = true;
    return true;
}

void WasapiAudioBridge::shutdown() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->initialized = false;
}

bool WasapiAudioBridge::write_float_pcm(const float* interleaved_samples, uint32_t frame_count) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->initialized && interleaved_samples != nullptr && frame_count > 0;
}

std::string WasapiAudioBridge::device_name() const { return impl_->device_name; }
bool WasapiAudioBridge::is_initialized() const noexcept { return impl_->initialized; }

// ============================================================================
// SharedFolderManager
// ============================================================================
bool SharedFolderManager::add_mapping(const SharedFolderMapping& mapping, std::string& err) {
    if (mapping.id.empty() || mapping.host_path.empty()) {
        err = "Mapping id and host_path are required.";
        return false;
    }
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(mapping.host_path, ec);
    if (ec) {
        err = "Invalid host_path: " + ec.message();
        return false;
    }
    std::string s = canon.string();
    if (s == "/" || s == "C:\\" || s == "c:\\") {
        err = "Mapping the entire filesystem root is disallowed by LSM security policy.";
        return false;
    }
    for (const auto& m : mappings_) {
        if (m.id == mapping.id) {
            err = "Duplicate mapping id: " + mapping.id;
            return false;
        }
    }
    SharedFolderMapping clean = mapping;
    clean.host_path = s;
    mappings_.push_back(std::move(clean));
    return true;
}

bool SharedFolderManager::remove_mapping(const std::string& id) {
    for (auto it = mappings_.begin(); it != mappings_.end(); ++it) {
        if (it->id == id) {
            mappings_.erase(it);
            return true;
        }
    }
    return false;
}

std::vector<SharedFolderMapping> SharedFolderManager::list() const { return mappings_; }

bool SharedFolderManager::resolve_safe_host_path(const std::string& mapping_id,
                                                 const std::string& rel_path,
                                                 std::string& out_path) const {
    for (const auto& m : mappings_) {
        if (m.id != mapping_id) continue;
        std::error_code ec;
        auto base = std::filesystem::weakly_canonical(m.host_path, ec);
        if (ec) return false;
        auto combined = std::filesystem::weakly_canonical(base / rel_path, ec);
        if (ec) return false;
        std::string b = base.string();
        std::string c = combined.string();
        const bool same = (c == b);
        const bool child = c.size() > b.size() && c.compare(0, b.size(), b) == 0 &&
                           (b.back() == '/' || c[b.size()] == '/');
        if (same || child) {
            out_path = c;
            return true;
        }
        return false; // Path traversal blocked
    }
    return false;
}

} // namespace wsm::services
