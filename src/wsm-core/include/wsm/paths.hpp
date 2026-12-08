#pragma once

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#else
#include <limits.h>
#include <unistd.h>
#endif

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace wsm::core {

inline std::string join_path(const std::string& a, const std::string& b) {
    return (std::filesystem::path(a) / b).string();
}

#ifdef _WIN32

// Portable, machine-agnostic WSM path resolver.
// Priority:
//   1. %WSM_ROOT% environment variable (if set)
//   2. %LOCALAPPDATA%\WSM\root.txt (user-selected storage folder in WSM Manager)
//   3. Directory containing the executable if it contains a `runtime` or `ui` sibling
//   4. %LOCALAPPDATA%\WSM (universal default on any Windows 10/11 PC)
inline std::string resolve_wsm_root() {
    namespace fs = std::filesystem;

    char env_buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableA("WSM_ROOT", env_buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::string(env_buf, n);
    }

    char local_app[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local_app))) {
        fs::path cfg = fs::path(local_app) / "WSM" / "root.txt";
        if (fs::exists(cfg)) {
            std::ifstream f(cfg);
            std::string line;
            if (std::getline(f, line) && !line.empty()) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
                if (!line.empty()) return line;
            }
        }
    }

    char exe_buf[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, exe_buf, MAX_PATH) > 0) {
        fs::path p = fs::path(exe_buf).parent_path();
        for (int up = 0; up < 4; ++up) {
            if (fs::exists(p / "src" / "wsm-manager") || fs::exists(p / "ui")) {
                return p.string();
            }
            if (!p.has_parent_path() || p == p.parent_path()) break;
            p = p.parent_path();
        }
    }

    if (local_app[0] != '\0') {
        return (fs::path(local_app) / "WSM").string();
    }
    return "C:\\WSM";
}

inline bool save_wsm_root(const std::string& new_root) {
    namespace fs = std::filesystem;
    char local_app[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local_app))) return false;
    fs::path dir = fs::path(local_app) / "WSM";
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::ofstream f(dir / "root.txt", std::ios::trunc);
    if (!f) return false;
    f << new_root << "\n";
    return true;
}

inline void compute_recommended_guest_resources(uint32_t& out_vcpus, uint32_t& out_ram_mb) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    uint32_t threads = si.dwNumberOfProcessors;
    out_vcpus = (threads >= 12) ? 6 : (threads >= 8 ? 4 : (threads >= 4 ? 2 : 2));

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    uint64_t total_mb = 8192;
    if (GlobalMemoryStatusEx(&ms)) {
        total_mb = ms.ullTotalPhys / (1024ULL * 1024ULL);
    }
    uint64_t target = (total_mb / 3ULL / 1024ULL) * 1024ULL;
    if (target < 4096) target = 4096;
    if (target > 12288) target = 12288;
    out_ram_mb = static_cast<uint32_t>(target);
}

#else

inline std::filesystem::path xdg_config_home() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return std::filesystem::path(xdg);
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".config";
    }
    return std::filesystem::path("/tmp");
}

inline std::filesystem::path xdg_data_home() {
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) {
        return std::filesystem::path(xdg);
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".local" / "share";
    }
    return std::filesystem::path("/tmp");
}

inline std::string current_exe_path() {
    char buf[PATH_MAX] = {};
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return std::string(buf);
    }
    return {};
}

// Linux XDG path resolver for LSM (Linux Subsystem for macOS).
// Priority:
//   1. $LSM_ROOT or $WSM_ROOT environment variable
//   2. $XDG_CONFIG_HOME/lsm/root.txt (or legacy wsm/root.txt)
//   3. A source checkout or portable folder holding the executable: the directory with
//      src/wsm-manager above it (a build tree), or with ui/ next to the executable
//   4. $XDG_DATA_HOME/lsm (default ~/.local/share/lsm), which is where installs keep their data:
//      an install's prefix (/usr, ~/.local) is never the root, the runtime writes under the root
//      and the prefix is read-only or shared.
inline std::string resolve_wsm_root() {
    namespace fs = std::filesystem;

    if (const char* env = std::getenv("LSM_ROOT"); env && *env) {
        return std::string(env);
    }
    if (const char* env = std::getenv("WSM_ROOT"); env && *env) {
        return std::string(env);
    }

    auto read_root_file = [](const fs::path& cfg) -> std::string {
        std::error_code ec;
        if (!fs::exists(cfg, ec)) return {};
        std::ifstream f(cfg);
        std::string line;
        if (std::getline(f, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
                line.pop_back();
            }
            if (!line.empty()) return line;
        }
        return {};
    };

    const fs::path cfg_home = xdg_config_home();
    if (std::string saved = read_root_file(cfg_home / "lsm" / "root.txt"); !saved.empty()) {
        return saved;
    }
    if (std::string saved = read_root_file(cfg_home / "wsm" / "root.txt"); !saved.empty()) {
        return saved;
    }

    std::string exe = current_exe_path();
    if (!exe.empty()) {
        fs::path p = fs::path(exe).parent_path();
        std::error_code ec;
        for (int up = 0; up < 4; ++up) {
            if (fs::exists(p / "src" / "wsm-manager", ec) || (up == 0 && fs::is_directory(p / "ui", ec))) {
                return p.string();
            }
            if (!p.has_parent_path() || p == p.parent_path()) break;
            p = p.parent_path();
        }
    }

    return (xdg_data_home() / "lsm").string();
}

inline bool save_wsm_root(const std::string& new_root) {
    namespace fs = std::filesystem;
    fs::path dir = xdg_config_home() / "lsm";
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return false;
    std::ofstream f(dir / "root.txt", std::ios::trunc);
    if (!f) return false;
    f << new_root << "\n";
    return static_cast<bool>(f);
}

inline std::string find_executable_in_path(const std::string& name) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (name.find('/') != std::string::npos) {
        return fs::exists(name, ec) && access(name.c_str(), X_OK) == 0 ? name : "";
    }
    const char* path_env = std::getenv("PATH");
    std::string path_str = path_env ? path_env : "/usr/local/bin:/usr/bin:/bin";
    std::istringstream iss(path_str);
    std::string dir;
    while (std::getline(iss, dir, ':')) {
        if (dir.empty()) continue;
        fs::path candidate = fs::path(dir) / name;
        if (fs::exists(candidate, ec) && !fs::is_directory(candidate, ec) &&
            access(candidate.c_str(), X_OK) == 0) {
            return candidate.string();
        }
    }
    return {};
}

inline std::string find_system_qemu(const std::string& wsm_root = {}) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!wsm_root.empty()) {
        fs::path bundled = fs::path(wsm_root) / "runtime" / "reims-ctl" / "qemu" / "current" / "bin" / "qemu-system-x86_64";
        if (fs::exists(bundled, ec) && access(bundled.c_str(), X_OK) == 0) {
            return bundled.string();
        }
    }
    if (std::string sys = find_executable_in_path("qemu-system-x86_64"); !sys.empty()) {
        return sys;
    }
    return "/usr/bin/qemu-system-x86_64";
}

inline std::string find_system_qemu_img(const std::string& wsm_root = {}) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!wsm_root.empty()) {
        fs::path bundled = fs::path(wsm_root) / "runtime" / "reims-ctl" / "qemu" / "current" / "bin" / "qemu-img";
        if (fs::exists(bundled, ec) && access(bundled.c_str(), X_OK) == 0) {
            return bundled.string();
        }
    }
    if (std::string sys = find_executable_in_path("qemu-img"); !sys.empty()) {
        return sys;
    }
    return "/usr/bin/qemu-img";
}

inline std::string find_system_ovmf_code(const std::string& vm_dir = {}) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<std::string> candidates;
    if (!vm_dir.empty()) {
        candidates.push_back((fs::path(vm_dir) / "OVMF_CODE.fd").string());
    }
    candidates.insert(candidates.end(), {
        "/usr/share/edk2/x64/OVMF_CODE.4m.fd",
        "/usr/share/edk2-ovmf/x64/OVMF_CODE.4m.fd",
        "/usr/share/OVMF/OVMF_CODE_4M.fd",
        "/usr/share/OVMF/OVMF_CODE.fd",
        "/usr/share/edk2/ovmf/OVMF_CODE.fd",
        "/usr/share/qemu/OVMF_CODE.fd",
    });
    for (const auto& c : candidates) {
        if (fs::exists(c, ec)) return c;
    }
    return candidates.empty() ? "/usr/share/edk2/x64/OVMF_CODE.4m.fd" : candidates.front();
}

inline std::string find_system_ovmf_vars(const std::string& vm_dir = {}) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!vm_dir.empty()) {
        fs::path local = fs::path(vm_dir) / "OVMF_VARS.fd";
        if (fs::exists(local, ec)) return local.string();
    }
    for (const char* c : {
        "/usr/share/edk2/x64/OVMF_VARS.4m.fd",
        "/usr/share/edk2-ovmf/x64/OVMF_VARS.4m.fd",
        "/usr/share/OVMF/OVMF_VARS_4M.fd",
        "/usr/share/OVMF/OVMF_VARS.fd",
        "/usr/share/edk2/ovmf/OVMF_VARS.fd",
        "/usr/share/qemu/OVMF_VARS.fd",
    }) {
        if (fs::exists(c, ec)) return c;
    }
    return vm_dir.empty() ? "/usr/share/edk2/x64/OVMF_VARS.4m.fd"
                          : (fs::path(vm_dir) / "OVMF_VARS.fd").string();
}

inline void compute_recommended_guest_resources(uint32_t& out_vcpus, uint32_t& out_ram_mb) {
    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    uint32_t threads = (nproc > 0) ? static_cast<uint32_t>(nproc) : 4u;
    out_vcpus = (threads >= 12) ? 6 : (threads >= 8 ? 4 : 2);

    uint64_t total_mb = 8192;
    std::ifstream meminfo("/proc/meminfo");
    std::string key;
    uint64_t kb = 0;
    std::string unit;
    while (meminfo >> key >> kb >> unit) {
        if (key == "MemTotal:") {
            total_mb = kb / 1024ULL;
            break;
        }
    }
    uint64_t target = (total_mb / 3ULL / 1024ULL) * 1024ULL;
    if (target < 4096) target = 4096;
    if (target > 12288) target = 12288;
    out_ram_mb = static_cast<uint32_t>(target);
}

#endif

} // namespace wsm::core
