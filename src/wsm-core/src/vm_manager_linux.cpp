#include "wsm/vm_manager.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/posix_process.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <mutex>
#include <sstream>
#include <thread>

namespace wsm::core {

namespace {

uint64_t monotonic_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::string shell_quote_for_display(const std::string& arg) {
    if (arg.find_first_of(" \t\"'\\$") == std::string::npos) return arg;
    std::string out = "\"";
    for (char c : arg) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

bool send_all_tcp(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

QemuCapabilities probe_qemu_capabilities(const std::string& qemu_binary) {
    // Asked once per binary build: each answer costs starting QEMU. Keyed on the file's time and
    // size, so a QEMU installed or updated while the daemon runs is asked again; a QEMU that did
    // not answer is never remembered (setup checks again after the user installs it).
    static std::mutex mu;
    static std::map<std::string, QemuCapabilities> cache;
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(qemu_binary, ec).time_since_epoch().count();
    const auto size = std::filesystem::file_size(qemu_binary, ec);
    const std::string key = qemu_binary + '\n' + std::to_string(stamp) + '\n' + std::to_string(size);
    std::lock_guard<std::mutex> lock(mu);
    if (auto it = cache.find(key); it != cache.end()) return it->second;
    QemuCapabilities caps;
    std::string out;
    if (run_capture({qemu_binary, "-device", "help"}, out, 5000, true)) {
        caps.runs = true;
        // Only reims' patched QEMU has the Metal-to-Vulkan GPU; distro QEMU does not.
        caps.reims_gpu = out.find("\"reims-graphics-pci\"") != std::string::npos;
    }
    // macOS's xHCI driver needs it; older QEMU (Ubuntu 24.04's 8.2) doesn't have it and refuses it.
    if (caps.runs && run_capture({qemu_binary, "-device", "qemu-xhci,help"}, out, 5000, true))
        caps.xhci_intr_mapping = out.find("conditional-intr-mapping") != std::string::npos;
    // Distros package audio backends separately (Arch: qemu-audio-pipewire, qemu-audio-pa).
    // Asking for one that is not installed stops QEMU before it starts.
    if (caps.runs && run_capture({qemu_binary, "-audiodev", "help"}, out, 5000, true)) {
        std::istringstream lines(out);
        std::set<std::string> drivers;
        for (std::string line; std::getline(lines, line);) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            drivers.insert(line);
        }
        for (const char* preferred : {"pipewire", "pa", "alsa"}) {
            if (drivers.count(preferred)) { caps.audio_driver = preferred; break; }
        }
    }
    if (caps.runs) cache[key] = caps;
    return caps;
}

namespace {

bool has_reims_vgpu_support(const VmConfig& cfg) {
    return cfg.enable_reims_vgpu && probe_qemu_capabilities(cfg.qemu_binary).reims_gpu;
}

} // namespace

VmManager::~VmManager() {
    // Do not kill a detached/running VM unexpectedly if caller wants it managed explicitly;
    // only reap if already exited.
    if (pid_ > 0) {
        int st = 0;
        waitpid(static_cast<pid_t>(pid_), &st, WNOHANG);
    }
}

std::vector<std::string> VmManager::build_qemu_args(const VmConfig& cfg) const {
    std::vector<std::string> args;
    args.push_back(cfg.qemu_binary);
    args.push_back("-name");
    args.push_back(cfg.name);
    args.push_back("-machine");
    args.push_back("q35,memory-backend=ram,max-ram-below-4g=1G");
    args.push_back("-object");
    args.push_back("memory-backend-ram,id=ram,size=" + std::to_string(cfg.ram_mb) + "M,share=on");

    const bool use_kvm = cfg.enable_whpx && !runtime_emulated() && access("/dev/kvm", R_OK | W_OK) == 0;
    args.push_back("-accel");
    args.push_back(use_kvm ? "kvm" : "tcg");

    args.push_back("-m");
    args.push_back(std::to_string(cfg.ram_mb) + "M");
    args.push_back("-cpu");
    if (use_kvm) {
        args.push_back("Skylake-Client-noTSX-IBRS,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,"
                       "+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,check");
    } else {
        args.push_back("Haswell-v4,vendor=GenuineIntel,+ssse3,+sse4.2,+popcnt,+avx,+aes");
    }

    args.push_back("-smp");
    args.push_back(std::to_string(cfg.vcpus) + ",sockets=1,cores=" + std::to_string(cfg.vcpus) + ",threads=1");
    args.push_back("-global");
    args.push_back("ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off");
    args.push_back("-global");
    args.push_back("ICH9-LPC.disable_s3=1");
    args.push_back("-device");
    args.push_back("pcie-root-port,bus=pcie.0,addr=0x1,slot=1");   // a PCIe 4.0 x32 link by default

    if (!cfg.smc_osk.empty()) {
        args.push_back("-device");
        args.push_back("isa-applesmc,osk=" + cfg.smc_osk);
    }

    args.push_back("-smbios");
    args.push_back("type=2");
    args.push_back("-smbios");
    args.push_back("type=17,speed=2666");

    args.push_back("-drive");
    args.push_back("if=pflash,format=raw,readonly=on,file=" + cfg.ovmf_code_path);
    args.push_back("-drive");
    args.push_back("if=pflash,format=raw,file=" + cfg.ovmf_vars_path);

    // Storage on explicit PCI slot 0x2
    args.push_back("-device");
    args.push_back("ich9-ahci,id=sata,addr=0x2");
    std::error_code ec;
    if (std::filesystem::exists(cfg.opencore_disk, ec)) {
        args.push_back("-drive");
        args.push_back("id=OpenCore,if=none,format=qcow2,file=" + cfg.opencore_disk);
        args.push_back("-device");
        args.push_back("ide-hd,bus=sata.2,drive=OpenCore,bootindex=1");
    }
    if (std::filesystem::exists(cfg.system_disk, ec)) {
        args.push_back("-drive");
        args.push_back("id=MacHDD,if=none,format=qcow2,cache.no-flush=on,file=" + cfg.system_disk);
        args.push_back("-device");
        args.push_back("ide-hd,bus=sata.3,drive=MacHDD,rotation_rate=1");
    }

    // Paravirtualized Metal-to-Vulkan GPU (reims-graphics-pci) when available, else standard VGA fallback
    if (has_reims_vgpu_support(cfg)) {
        args.push_back("-vga");
        args.push_back("none");
        std::string gfx = "reims-graphics-pci,id=gfx,bus=pcie.0,addr=0x4,resolution=" +
                          std::to_string(cfg.display_width) + "x" + std::to_string(cfg.display_height);
        if (std::filesystem::exists(cfg.reims_rom_path, ec)) {
            gfx += ",romfile=" + cfg.reims_rom_path;
        }
        args.push_back("-device");
        args.push_back(gfx);
    } else {
        // Standard VGA in the GPU's slot: q35 would put it at 0x1, the root port's slot.
        args.push_back("-vga");
        args.push_back("none");
        args.push_back("-device");
        args.push_back("VGA,id=gfx,bus=pcie.0,addr=0x4");
    }

    if (cfg.headless) {
        args.push_back("-display");
        args.push_back("none");
    }

    // USB HID on explicit PCI slot 0x5
    args.push_back("-device");
    args.push_back(probe_qemu_capabilities(cfg.qemu_binary).xhci_intr_mapping
                       ? "qemu-xhci,id=xhci,addr=0x5,conditional-intr-mapping=on,p2=7,p3=7"
                       : "qemu-xhci,id=xhci,addr=0x5,p2=7,p3=7");
    args.push_back("-device");
    args.push_back("usb-kbd,bus=xhci.0");
    args.push_back("-device");
    args.push_back("usb-tablet,bus=xhci.0");

    // Networking on explicit PCI slot 0x3 with localhost port forwards
    args.push_back("-netdev");
    args.push_back("user,id=net0,ipv6=off,hostfwd=tcp:127.0.0.1:" +
                   std::to_string(cfg.agent_port) + "-:" + std::to_string(cfg.agent_port) +
                   ",hostfwd=tcp:127.0.0.1:" + std::to_string(cfg.ssh_forward_port) + "-:22");
    args.push_back("-device");
    args.push_back("virtio-net-pci,netdev=net0,addr=0x3");

    // PipeWire, PulseAudio or ALSA, whichever this QEMU has; silent ("none") without any.
    args.push_back("-audiodev");
    args.push_back(probe_qemu_capabilities(cfg.qemu_binary).audio_driver + ",id=snd0");
    args.push_back("-device");
    args.push_back("virtio-sound-pci,id=audio,audiodev=snd0,addr=0x7,streams=1");

    // QMP control socket on localhost TCP + guest serial log
    args.push_back("-qmp");
    args.push_back("tcp:127.0.0.1:" + std::to_string(cfg.qmp_port) + ",server=on,wait=off");
    args.push_back("-serial");
    args.push_back("file:" + join_path(cfg.log_dir, cfg.name + "-serial.log"));

    return args;
}

std::string VmManager::build_qemu_command(const VmConfig& cfg) const {
    auto args = build_qemu_args(cfg);
    std::ostringstream oss;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) oss << ' ';
        oss << shell_quote_for_display(args[i]);
    }
    return oss.str();
}

std::string VmManager::read_qemu_log_tail(size_t max_lines) const {
    std::error_code ec;
    if (qemu_log_path_.empty() || !std::filesystem::exists(qemu_log_path_, ec)) return {};
    std::ifstream f(qemu_log_path_);
    if (!f) return {};
    std::deque<std::string> lines;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        if (lines.size() > max_lines) lines.pop_front();
    }
    std::ostringstream oss;
    for (size_t i = 0; i < lines.size(); ++i) {
        oss << lines[i];
        if (i + 1 < lines.size()) oss << "\n";
    }
    return oss.str();
}

bool VmManager::start(const VmConfig& cfg, std::string& err) {
    if (pid_ > 0) {
        int st = 0;
        pid_t r = waitpid(static_cast<pid_t>(pid_), &st, WNOHANG);
        if (r == 0) {
            err = "VM is already running (PID " + std::to_string(pid_) + ").";
            return false;
        }
        pid_ = 0;
    }

    std::error_code ec;
    if (!std::filesystem::exists(cfg.qemu_binary, ec) || access(cfg.qemu_binary.c_str(), X_OK) != 0) {
        err = "QEMU binary not found or not executable: " + cfg.qemu_binary;
        last_error_ = err;
        return false;
    }
    if (!std::filesystem::exists(cfg.opencore_disk, ec) || !std::filesystem::exists(cfg.system_disk, ec)) {
        err = "macOS virtual disk or OpenCore image not found. Provision macOS in LSM Setup first.";
        last_error_ = err;
        state_ = VmState::NotInstalled;
        return false;
    }

    {
        std::string probe;
        config_ = cfg;
        if (send_qmp_command("{\"execute\":\"query-status\"}", probe)) {
            err = "Another QEMU instance is already listening on QMP port " + std::to_string(cfg.qmp_port) + ".";
            last_error_ = err;
            return false;
        }
    }

    std::filesystem::create_directories(cfg.log_dir, ec);
    qemu_log_path_ = join_path(cfg.log_dir, cfg.name + "-qemu.log");
    auto args = build_qemu_args(cfg);
    last_cmdline_ = build_qemu_command(cfg);

    int log_fd = open(qemu_log_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);

    const pid_t child = spawn_logged(args, log_fd, {
        {"REIMS_VGPU_WINDOW", cfg.headless ? "0" : "1"},
        {"REIMS_VGPU_LOG", "info"},
    });
    if (child < 0) {
        const int e = errno;
        if (log_fd >= 0) close(log_fd);
        err = std::string("Could not start QEMU: ") + std::strerror(e);
        last_error_ = err;
        state_ = VmState::Crashed;
        return false;
    }

    if (log_fd >= 0) close(log_fd);
    pid_ = static_cast<uint32_t>(child);
    last_exit_code_ = 0;
    start_tick_ms_ = monotonic_ms();
    state_ = VmState::Starting;
    last_error_.clear();

    // Poll up to 600 ms to detect immediate startup failures (bad args, locked disk, KVM error)
    for (int i = 0; i < 30; ++i) {
        int st = 0;
        pid_t r = waitpid(child, &st, WNOHANG);
        if (r == child) {
            uint32_t code = WIFEXITED(st) ? static_cast<uint32_t>(WEXITSTATUS(st))
                                          : (WIFSIGNALED(st) ? static_cast<uint32_t>(128 + WTERMSIG(st)) : 1u);
            last_exit_code_ = code;
            pid_ = 0;
            state_ = VmState::Crashed;
            std::string tail = read_qemu_log_tail(12);
            err = "QEMU exited immediately (code " + std::to_string(code) + "): " +
                  (tail.empty() ? "no stderr output" : tail);
            last_error_ = err;
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    state_ = VmState::Booting;
    return true;
}

bool VmManager::send_qmp_command(const std::string& json_cmd, std::string& response) const {
    int sock = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (sock < 0) return false;

    struct timeval tv{};
    tv.tv_sec = 1;
    tv.tv_usec = 500000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config_.qmp_port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(sock);
        return false;
    }

    char buf[4096];
    if (recv(sock, buf, sizeof(buf) - 1, 0) <= 0) {
        close(sock);
        return false;
    }

    const char* caps = "{\"execute\":\"qmp_capabilities\"}\n";
    if (!send_all_tcp(sock, caps, std::strlen(caps)) || recv(sock, buf, sizeof(buf) - 1, 0) <= 0) {
        close(sock);
        return false;
    }

    std::string payload = json_cmd + "\n";
    if (!send_all_tcp(sock, payload.c_str(), payload.size())) {
        close(sock);
        return false;
    }

    ssize_t n = recv(sock, buf, sizeof(buf) - 1, 0);
    if (n > 0) {
        buf[n] = '\0';
        response = buf;
    }
    close(sock);
    return n > 0;
}

bool VmManager::stop_graceful(uint32_t timeout_ms) {
    if (pid_ == 0) return true;
    state_ = VmState::Stopping;
    std::string resp;
    send_qmp_command("{\"execute\":\"system_powerdown\"}", resp);

    const uint64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        int st = 0;
        pid_t r = waitpid(static_cast<pid_t>(pid_), &st, WNOHANG);
        if (r == static_cast<pid_t>(pid_) || (r < 0 && errno == ECHILD)) {
            pid_ = 0;
            state_ = VmState::Stopped;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return force_terminate();
}

bool VmManager::force_terminate() {
    if (pid_ == 0) {
        state_ = VmState::Stopped;
        return true;
    }
    const pid_t target = static_cast<pid_t>(pid_);
    kill(target, SIGTERM);
    for (int i = 0; i < 40; ++i) {
        int st = 0;
        pid_t r = waitpid(target, &st, WNOHANG);
        if (r == target || (r < 0 && errno == ECHILD)) {
            pid_ = 0;
            state_ = VmState::Stopped;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    kill(target, SIGKILL);
    int st = 0;
    waitpid(target, &st, 0);
    pid_ = 0;
    state_ = VmState::Stopped;
    return true;
}

namespace {
// A snapshot name goes into QMP's JSON and the monitor's command line: plain characters only.
bool safe_snapshot_tag(const std::string& tag) {
    if (tag.empty() || tag.size() > 64) return false;
    for (unsigned char c : tag)
        if (!std::isalnum(c) && c != '.' && c != '_' && c != '-') return false;
    return true;
}
} // namespace

bool VmManager::save_snapshot(const std::string& tag, std::string& err) {
    if (!safe_snapshot_tag(tag)) { err = "Snapshot names may use letters, digits, '.', '_' and '-'."; return false; }
    std::string resp;
    std::string cmd = "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"savevm " + tag + "\"}}";
    if (!send_qmp_command(cmd, resp)) {
        err = "QMP savevm failed";
        return false;
    }
    return true;
}

bool VmManager::load_snapshot(const std::string& tag, std::string& err) {
    if (!safe_snapshot_tag(tag)) { err = "Snapshot names may use letters, digits, '.', '_' and '-'."; return false; }
    std::string resp;
    std::string cmd = "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"loadvm " + tag + "\"}}";
    if (!send_qmp_command(cmd, resp)) {
        err = "QMP loadvm failed";
        return false;
    }
    return true;
}

VmStatus VmManager::status(bool guest_agent_connected) const {
    VmStatus st{};
    st.state = state_;
    st.pid = pid_;
    st.last_exit_code = last_exit_code_;
    st.last_error = last_error_;
    st.qemu_log_path = qemu_log_path_;
    st.qemu_cmdline = last_cmdline_;

    if (pid_ == 0) {
        std::error_code ec;
        if (!config_.system_disk.empty() && !std::filesystem::exists(config_.system_disk, ec)) {
            st.state = VmState::NotInstalled;
        }
        return st;
    }

    int wstatus = 0;
    pid_t r = waitpid(static_cast<pid_t>(pid_), &wstatus, WNOHANG);
    if (r == static_cast<pid_t>(pid_) || (r < 0 && errno == ECHILD)) {
        // ECHILD: reaped elsewhere, its exit code is gone.
        uint32_t code = r < 0 ? 1u : WIFEXITED(wstatus) ? static_cast<uint32_t>(WEXITSTATUS(wstatus))
                                   : (WIFSIGNALED(wstatus) ? static_cast<uint32_t>(128 + WTERMSIG(wstatus)) : 1u);
        last_exit_code_ = code;
        pid_ = 0;
        st.pid = 0;
        st.last_exit_code = code;
        st.state = (code == 0) ? VmState::Stopped : VmState::Crashed;
        state_ = st.state;
        if (code != 0 && st.last_error.empty()) {
            std::string tail = read_qemu_log_tail(10);
            st.last_error = "QEMU exited with code " + std::to_string(code) +
                            (tail.empty() ? "" : ": " + tail);
            last_error_ = st.last_error;   // the process is reaped: later calls can't ask again
        }
        return st;
    }

    st.uptime_ms = monotonic_ms() - start_tick_ms_;
    std::string resp;
    st.qmp_reachable = send_qmp_command("{\"execute\":\"query-status\"}", resp);
    if (guest_agent_connected) {
        st.state = VmState::Ready;
    } else if (st.qmp_reachable) {
        st.state = VmState::WaitingForGuest;
    } else {
        st.state = VmState::Booting;
    }
    return st;
}

} // namespace wsm::core
