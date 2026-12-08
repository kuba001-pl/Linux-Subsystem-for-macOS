#include "wsm/services.hpp"
#include "wsm/paths.hpp"
#include "wsm/posix_process.hpp"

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

using wsm::core::run_capture;

bool cmd_exists(const char* name) { return !wsm::core::find_executable_in_path(name).empty(); }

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
    uint64_t generation = 0;   // odd while set_host_text() runs: a poll that overlapped it is stale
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
        // A change on the host clipboard: hand the new text to the guest.
        auto check = [this] {
            uint64_t generation = 0;
            { std::lock_guard<std::mutex> lk(impl_->mu); generation = impl_->generation; }
            std::string current = get_host_text();
            bool changed = false;
            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                // Text read while the guest's text was being put on the clipboard may be the
                // old text: sending it back would overwrite what the user just copied.
                if (generation % 2 == 0 && generation == impl_->generation && !current.empty() &&
                    current != impl_->last_seen) {
                    impl_->last_seen = current;
                    changed = true;
                }
            }
            if (changed && impl_->on_change) impl_->on_change(current);
        };
        // Wayland: wl-paste tells us about each change (it runs `wc -c` on the new contents,
        // one line per change; wc reads them all, so wl-paste never writes into a closed pipe).
        // Without the desktop's data-control support it exits at once, and we poll instead,
        // as on X11.
        wsm::core::ChildProcess watch;
        bool watching = false;
        if (is_wayland_session() && cmd_exists("wl-paste") && cmd_exists("wc")) {
            wsm::core::SpawnOptions options;
            options.capture_output = true;
            options.merge_stderr = false;
            watching = watch.spawn({"wl-paste", "--watch", "wc", "-c"}, options);
        }
        while (!impl_->stop_requested.load()) {
            if (watching) {
                std::string lines;
                const long n = watch.read(lines, 200);
                if (n < 0) { watch.wait(1000); watching = false; continue; }   // watcher gone: poll
                if (n > 0) check();
                continue;
            }
            for (int i = 0; i < 4 && !impl_->stop_requested.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (impl_->stop_requested.load()) break;
            check();
        }
        if (watching) { watch.kill(15); watch.wait(2000); }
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
    { std::lock_guard<std::mutex> lk(impl_->mu); impl_->generation++; }
    using wsm::core::run_with_input;
    // Wayland first, then X11 (XWayland apps share the clipboard through the desktop).
    const bool ok =
        (is_wayland_session() && cmd_exists("wl-copy") &&
         run_with_input({"wl-copy", "--type", "text/plain;charset=utf-8"}, utf8_text)) ||
        (is_x11_session() && cmd_exists("xclip") &&
         run_with_input({"xclip", "-selection", "clipboard", "-in"}, utf8_text)) ||
        (is_x11_session() && cmd_exists("xsel") &&
         run_with_input({"xsel", "--clipboard", "--input"}, utf8_text));
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->generation++;
    if (ok) impl_->last_seen = utf8_text;
    return ok;
}

std::string ClipboardBridge::get_host_text() const {
    std::string out;
    if (is_wayland_session() && cmd_exists("wl-paste")) {
        if (run_capture({"wl-paste", "--no-newline", "--type", "text/plain;charset=utf-8"}, out)) {
            return out;
        }
        if (run_capture({"wl-paste", "--no-newline"}, out)) {
            return out;
        }
    }
    if (is_x11_session() && cmd_exists("xclip")) {
        if (run_capture({"xclip", "-selection", "clipboard", "-out"}, out)) {
            return out;
        }
    }
    if (is_x11_session() && cmd_exists("xsel")) {
        if (run_capture({"xsel", "--clipboard", "--output"}, out)) {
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
