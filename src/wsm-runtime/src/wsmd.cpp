#include "wsm/host_os.hpp"
#include "wsm/child_processes.hpp"
#ifndef _WIN32
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"   // app_indicator_new (libayatana-appindicator 0.5.9+)
#endif
#include "wsm/tray_icon.hpp"
#ifndef _WIN32
#pragma GCC diagnostic pop
#endif
#include "wsm/process_identity.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/vm_manager.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/compositor.hpp"
#include "wsm/services.hpp"
#include "wsm/app_registry.hpp"
#include "wsm/guest_bridge.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/protocol.hpp"
#include "wsm/provisioner.hpp"
#include "wsm/webdav_server.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/window_streamer.hpp"
#include "wsm/app_installer.hpp"
#include "wsm/diagnostic_output.hpp"
#include "wsm/reims_registry.hpp"
#include "wsm/usb_passthrough.hpp"
#include "wsm/runtime_storage.hpp"
#include "wsm/runtime_idle.hpp"
#include "wsm/updater.hpp"
#include "wsm/version.hpp"
#include "wsm/vm_guest_detect.hpp"
#ifdef _WIN32
#include <shobjidl.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winioctl.h>
#include <intrin.h>
#include <cstring>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#else
#include "wsm/socket_compat.hpp"
#include "wsm/posix_process.hpp"
#include "wsm/drive_kind.hpp"

#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#endif

#include <atomic>
#include <chrono>
#include <cctype>
#include <random>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comdlg32.lib")
#endif

namespace {

#ifndef _WIN32
// Linux counterparts of the Windows calls the daemon makes.

// A /proc/meminfo value in bytes ("MemTotal", "MemAvailable" ...), 0 when missing.
uint64_t meminfo_bytes(const char* key) {
    std::ifstream f("/proc/meminfo");
    const std::string want = std::string(key) + ":";
    std::string name;
    uint64_t kib = 0;
    std::string unit;
    while (f >> name >> kib) {
        std::getline(f, unit);
        if (name == want) return kib * 1024;
    }
    return 0;
}

int host_cpu_count() {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<int>(n) : 1;
}

// lsmd's own programs (lsmlaunch, LsmManager) are installed next to it.
std::filesystem::path sibling_program(const char* name) {
    return std::filesystem::path(wsm::core::current_exe_path()).parent_path() / name;
}

// One Exec= argument of a .desktop file: quoted, with the quoting's escapes, then the string
// escapes of the file format (a backslash doubles again) and %% for a literal %.
std::string desktop_exec_arg(const std::string& arg) {
    std::string quoted = "\"";
    for (char c : arg) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') quoted.push_back('\\');
        quoted.push_back(c);
    }
    quoted.push_back('"');
    std::string out;
    for (char c : quoted) {
        if (c == '\\') out += "\\\\";
        else if (c == '%') out += "%%";
        else out.push_back(c);
    }
    return out;
}

// The mount point holding `path` (Linux's counterpart of a drive letter), "/" when unknown.
std::string mount_point_of(const std::string& path) {
    std::ifstream mounts("/proc/self/mounts");
    std::string best = "/";
    for (std::string line; std::getline(mounts, line);) {
        std::istringstream fields(line);
        std::string source, target;
        if (!(fields >> source >> target)) continue;
        for (size_t at; (at = target.find("\\040")) != std::string::npos;) target.replace(at, 4, " ");
        const bool holds = path == target || path.rfind(target == "/" ? target : target + "/", 0) == 0;
        if (holds && target.size() > best.size()) best = target;
    }
    return best;
}

// The desktop's own file chooser: kdialog (KDE, first on Plasma) or zenity (GTK), whichever is
// installed, started directly. Empty when cancelled; empty with `err` set when none could be
// shown, with what to do about it.
std::string run_file_chooser(bool folder, const std::string& title, std::string& err) {
    const std::string start = wsm::get_env("HOME").empty() ? std::string("/") : wsm::get_env("HOME") + "/";
    std::vector<std::string> kdialog = {"kdialog", "--title", title};
    std::vector<std::string> zenity = {"zenity", "--file-selection", "--title=" + title};
    if (folder) {
        kdialog.insert(kdialog.end(), {"--getexistingdirectory", start});
        zenity.push_back("--directory");
    } else {
        kdialog.insert(kdialog.end(), {"--getopenfilename", start,
                                       "*.dmg *.pkg *.zip *.gz *.tgz *.mpkg|macOS Apps & Installers\n*|All Files"});
        zenity.insert(zenity.end(), {"--file-filter=macOS Apps & Installers | *.dmg *.pkg *.zip *.gz *.tgz *.mpkg",
                                     "--file-filter=All Files | *"});
    }
    std::vector<std::vector<std::string>> tools = {zenity, kdialog};
    if (wsm::get_env("XDG_CURRENT_DESKTOP").find("KDE") != std::string::npos) std::swap(tools[0], tools[1]);
    bool found = false;
    for (const auto& args : tools) {
        if (wsm::core::find_executable_in_path(args.front()).empty()) continue;
        found = true;
        wsm::core::SpawnOptions options;
        options.merge_stderr = false;   // GTK/Qt warnings are not the path
        std::string out;
        const int rc = wsm::core::run_process(args, &out, -1, options);
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        if (rc == 0 && !out.empty()) { err.clear(); return out; }
        if (rc == 1) { err.clear(); return {}; }   // cancelled
        err = args.front() + " couldn't show a file chooser (exit code " + std::to_string(rc) + ").";
    }
    if (!found) err = "LSM needs zenity (or kdialog on KDE) to show a file chooser: install it with your package manager.";
    if (!folder) err += " You can also drop the file on the LSM window.";
    return {};
}
#endif

// The product's name in what the user reads (WSM on Windows, LSM on Linux).
#ifdef _WIN32
const std::string kBrand = "WSM";
#else
const std::string kBrand = "LSM";
#endif

std::string read_file_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string read_full_http_request(SOCKET client) {
#ifdef _WIN32
    DWORD timeout_ms = 2000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
#else
    timeval timeout{2, 0};
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif

    std::string req;
    char buf[4096];
    size_t header_end = std::string::npos;
    size_t content_length = 0;

    while (req.size() < 262144) {
        int n = recv(client, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));

        if (header_end == std::string::npos) {
            header_end = req.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                // Case-insensitive search for Content-Length
                std::string lower = req.substr(0, header_end);
                for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                auto cl_pos = lower.find("content-length:");
                if (cl_pos != std::string::npos) {
                    size_t val_start = cl_pos + 15;
                    while (val_start < lower.size() && (lower[val_start] == ' ' || lower[val_start] == '\t')) ++val_start;
                    content_length = static_cast<size_t>(std::strtoull(lower.c_str() + val_start, nullptr, 10));
                }
            }
        }
        if (header_end != std::string::npos) {
            size_t body_have = req.size() - (header_end + 4);
            if (body_have >= content_length) break;
        }
    }
    return req;
}

#ifdef _WIN32
std::string pick_macos_file_dialog() {
    std::string out;
    // Run GetOpenFileNameW on a dedicated STA thread so it never deadlocks wsmd's MTA thread
    std::thread sta_dlg([&]() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t file_buf[MAX_PATH * 4] = {};
        HWND owner = FindWindowW(L"WsmNativeManagerWindow", nullptr);
        if (owner) SetForegroundWindow(owner);
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = owner;
        ofn.lpstrFilter = L"macOS Apps & Installers (*.dmg;*.pkg;*.zip;*.gz;*.tgz;*.mpkg)\0*.dmg;*.pkg;*.zip;*.gz;*.tgz;*.mpkg\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = file_buf;
        ofn.nMaxFile = MAX_PATH * 4;
        ofn.lpstrTitle = L"Select a macOS Application (.dmg, .pkg, .zip)";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn)) {
            int len = WideCharToMultiByte(CP_UTF8, 0, file_buf, -1, nullptr, 0, nullptr, nullptr);
            if (len > 1) {
                out.resize(static_cast<size_t>(len - 1));
                WideCharToMultiByte(CP_UTF8, 0, file_buf, -1, out.data(), len, nullptr, nullptr);
            }
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    });
    sta_dlg.join();
    return out;
}
#else
std::string pick_macos_file_dialog(std::string& err) {
    return run_file_chooser(false, "Select a macOS Application (.dmg, .pkg, .zip)", err);
}
#endif

std::string extract_http_body(const std::string& req) {
    auto pos = req.find("\r\n\r\n");
    if (pos == std::string::npos) return {};
    return req.substr(pos + 4);
}

#ifdef _WIN32
std::string pick_storage_folder() {
    std::string result;
    std::thread dialog([&] {
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IFileOpenDialog* picker = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
            picker->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);
            picker->SetTitle(L"Choose a drive or folder for the macOS runtime");
            if (SUCCEEDED(picker->Show(FindWindowW(L"WsmNativeManagerWindow", nullptr)))) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(picker->GetResult(&item))) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                        const int count = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
                        std::vector<char> utf8(count);
                        WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8.data(), count, nullptr, nullptr);
                        result = utf8.data(); CoTaskMemFree(path);
                    }
                    item->Release();
                }
            }
            picker->Release();
        }
        if (SUCCEEDED(initialized)) CoUninitialize();
    });
    dialog.join(); return result;
}
#else
std::string pick_storage_folder(std::string& err) {
    return run_file_chooser(true, "Choose a drive or folder for the macOS runtime", err);
}
#endif

std::atomic<bool> g_running{true};

#ifdef _WIN32
BOOL WINAPI console_ctrl_handler(DWORD) {
    g_running.store(false);
    return TRUE;
}
#else
// SIGINT / SIGTERM (Ctrl+C, logout, systemctl stop): the same clean shutdown as Ctrl+C on Windows.
void console_ctrl_handler(int) {
    g_running.store(false);
}
#endif

std::string http_response(int code, const std::string& status, const std::string& body,
                          const std::string& content_type = "application/json") {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
#ifdef _WIN32
        << "Access-Control-Allow-Origin: *\r\n"
#else
        << "Access-Control-Allow-Origin: http://127.0.0.1:17421\r\n"   // the manager page only
#endif
        << "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
        << "Access-Control-Allow-Headers: Content-Type\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << body;
    return oss.str();
}

#ifndef _WIN32
// A request header's value ("" when absent), names matched without regard to case.
std::string header_of(const std::string& req, const std::string& name) {
    std::istringstream lines(req);
    std::string line;
    std::getline(lines, line);   // the request line
    while (std::getline(lines, line) && line != "\r" && !line.empty()) {
        const auto colon = line.find(':');
        if (colon == std::string::npos || colon != name.size()) continue;
        bool same = true;
        for (size_t i = 0; i < colon && same; ++i)
            same = std::tolower(static_cast<unsigned char>(line[i])) == std::tolower(static_cast<unsigned char>(name[i]));
        if (!same) continue;
        std::string v = line.substr(colon + 1);
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
        return v;
    }
    return {};
}

// Only this computer's own callers: the manager page, LsmManager, lsm and lsmlaunch. A web page
// the user visits can reach 127.0.0.1 too: its requests carry another Origin (refused for
// anything but reading), and a DNS-rebinding page carries its own Host (refused outright).
bool local_caller(const std::string& req, const std::string& method) {
    const std::string host = header_of(req, "Host");
    const bool host_ok = host.empty() || host == "127.0.0.1" || host == "127.0.0.1:17421" ||
                         host == "localhost" || host == "localhost:17421";
    if (!host_ok) return false;
    const std::string origin = header_of(req, "Origin");
    if (origin.empty() || method == "GET" || method == "HEAD") return true;
    return origin == "http://127.0.0.1:17421" || origin == "http://localhost:17421";
}
#endif

std::string url_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) { out.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16))); i += 2; }
        else if (s[i] == '+') out.push_back(' ');
        else out.push_back(s[i]);
    }
    return out;
}

// The app's icon as PNG: the PNG payload stored inside the .ico written at import time.
std::string icon_png_cached(const std::string& root, const wsm::runtime::AppBundleInfo& info) {
    std::string ico = root + wsm::host_path("\\runtime\\apps\\icons\\") + info.id + ".ico";
    if (!std::filesystem::exists(ico) && !info.icon_path.empty())
        wsm::runtime::convert_icns_to_ico(info.icon_path, ico);
    std::ifstream f(ico, std::ios::binary);
    if (!f) return {};
    std::string d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    auto p = d.find("\x89PNG");
    return p == std::string::npos ? std::string{} : d.substr(p);
}

// Collects logs to the actual Desktop (which can be redirected to OneDrive), with fallbacks.
bool export_diagnostics(const std::string& root, std::string& out_path) {
    namespace fs = std::filesystem;
#ifdef _WIN32
    char user[256] = {}; DWORD n = sizeof(user); GetUserNameA(user, &n);
    char prof[MAX_PATH] = {}; GetEnvironmentVariableA("USERPROFILE", prof, MAX_PATH);
#else
    const passwd* account = getpwuid(getuid());
    const std::string user = account && account->pw_name ? account->pw_name : wsm::get_env("USER");
    const std::string prof = wsm::get_env("HOME");
#endif
    auto redact = [&](std::string s) {
        for (const std::string& needle : {std::string(prof), std::string(user)}) {
            if (needle.size() < 2) continue;
            for (size_t p; (p = s.find(needle)) != std::string::npos;) s.replace(p, needle.size(), "<redacted>");
        }
        return s;
    };
    auto tail = [](const fs::path& p, size_t max) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return std::string("(missing)\n");
        std::string d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        return d.size() > max ? d.substr(d.size() - max) : d;
    };
    std::ostringstream r;
#ifdef _WIN32
    r << kBrand << " diagnostic report\n\n";
#else
    r << "LSM diagnostic report\n\n";
#endif
    r << "Daemon build: " << wsm::kWsmVersion << " / desktop-recovery / paced-input / system-apps (" << __DATE__ << " " << __TIME__ << ")\n";
#ifdef _WIN32
    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
    r << "Host RAM: " << (ms.ullTotalPhys >> 20) << " MiB total, " << (ms.ullAvailPhys >> 20) << " MiB free\n";
    r << "Host commit: " << (ms.ullAvailPageFile >> 20) << " MiB available, " << (ms.ullTotalPageFile >> 20) << " MiB limit\n";
#else
    r << "Host RAM: " << (meminfo_bytes("MemTotal") >> 20) << " MiB total, " << (meminfo_bytes("MemAvailable") >> 20) << " MiB free\n";
    const uint64_t commit_limit = meminfo_bytes("CommitLimit"), committed = meminfo_bytes("Committed_AS");
    r << "Host commit: " << (commit_limit > committed ? (commit_limit - committed) >> 20 : 0) << " MiB available, "
      << (commit_limit >> 20) << " MiB limit\n";
    utsname host{};
    if (uname(&host) == 0) r << "Host kernel: " << host.sysname << " " << host.release << " " << host.machine << "\n";
    r << "Desktop session: " << wsm::get_env("XDG_CURRENT_DESKTOP") << " / " << wsm::get_env("XDG_SESSION_TYPE") << "\n";
#endif
    {
        // CPU vendor/model: AMD hosts and older Intel CPUs boot macOS differently (issue #138
        // had no way to tell which one it was).
#ifdef _WIN32
        int regs[4]{}; char vendor[13]{}; char brand[49]{};
        __cpuid(regs, 0);
        std::memcpy(vendor, &regs[1], 4); std::memcpy(vendor + 4, &regs[3], 4); std::memcpy(vendor + 8, &regs[2], 4);
        __cpuid(regs, 0x80000000);
        if (static_cast<unsigned>(regs[0]) >= 0x80000004u)
            for (int i = 0; i < 3; ++i) { __cpuid(regs, 0x80000002 + i); std::memcpy(brand + i * 16, regs, 16); }
        SYSTEM_INFO si{}; GetNativeSystemInfo(&si);
        r << "Host CPU: " << vendor << " / " << brand << " / " << si.dwNumberOfProcessors << " logical processors\n";
        const std::string outer_vm = wsm::runtime::windows_vm_product();
        r << "Windows in a virtual machine: " << (outer_vm.empty() ? "no" : outer_vm) << "\n";
#else
        std::string vendor, brand;
        std::ifstream cpuinfo("/proc/cpuinfo");
        for (std::string line; std::getline(cpuinfo, line) && (vendor.empty() || brand.empty());) {
            const size_t colon = line.find(':');
            if (colon == std::string::npos || colon + 2 > line.size()) continue;
            if (line.rfind("vendor_id", 0) == 0 && vendor.empty()) vendor = line.substr(colon + 2);
            else if (line.rfind("model name", 0) == 0 && brand.empty()) brand = line.substr(colon + 2);
        }
        r << "Host CPU: " << vendor << " / " << brand << " / " << host_cpu_count() << " logical processors\n";
        const std::string outer_vm = wsm::runtime::windows_vm_product();
        r << "Linux in a virtual machine: " << (outer_vm.empty() ? "no" : outer_vm) << "\n";
#endif
        std::error_code qec;
#ifdef _WIN32
        const fs::path qexe = fs::path(root) / "runtime" / "reims-ctl" / "qemu" / "current" / "bin" / "qemu-system-x86_64.exe";
#else
        const fs::path qexe = wsm::core::find_system_qemu(root);   // reims' QEMU, else the distro's
        r << "QEMU path: " << qexe.string() << "\n";
#endif
        const auto qsize = fs::file_size(qexe, qec);
        r << "QEMU: " << (qec ? std::string("(missing)") : std::to_string(qsize) + " bytes") << "\n";
    }
    fs::path vmdir = fs::path(root) / "runtime" / "reims-ctl" / "vms" / "wsm-default";
    r << "\n== vm.toml ==\n" << tail(vmdir / "vm.toml", 8192);
    r << "\n== runtime log (tail) ==\n" << tail(vmdir / "logs" / "qemu.log", 64 * 1024);
    r << "\n== setup log (tail) ==\n" << tail(fs::path(root) / "logs" / "provision.log", 64 * 1024);
    r << "\n== daemon runtime log (tail) ==\n" << tail(fs::path(root) / "logs" / "wsm-default-qemu.log", 32 * 1024);
    r << "\n== serial (tail) ==\n" << tail(fs::path(root) / "logs" / "wsm-default-serial.log", 16 * 1024);
    r << "\n== apps.json ==\n" << tail(fs::path(root) / "runtime" / "config" / "apps.json", 32 * 1024);
#ifdef _WIN32
    char stamp[32]; SYSTEMTIME st; GetLocalTime(&st);
    snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d-%03d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
#else
    char stamp[64];
    timespec now{}; clock_gettime(CLOCK_REALTIME, &now);
    tm local{}; localtime_r(&now.tv_sec, &local);
    snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d-%03d", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
             local.tm_hour, local.tm_min, local.tm_sec, static_cast<int>(now.tv_nsec / 1000000));
#endif
    std::vector<fs::path> locations;
#ifdef _WIN32
    PWSTR desktop = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop)) && desktop) locations.emplace_back(desktop);
    CoTaskMemFree(desktop);
#else
    // The XDG desktop folder (localized names included), as xdg-user-dir reports it.
    std::string desktop;
    if (wsm::core::run_capture({"xdg-user-dir", "DESKTOP"}, desktop, 2000)) {
        while (!desktop.empty() && (desktop.back() == '\n' || desktop.back() == '\r')) desktop.pop_back();
        std::error_code dec;
        if (!desktop.empty() && fs::is_directory(desktop, dec)) locations.emplace_back(desktop);
    }
#endif
    std::error_code ec;
    const fs::path logs = fs::path(root) / "logs";
    fs::create_directories(logs, ec);
    locations.push_back(logs);
#ifdef _WIN32
    wchar_t temp[MAX_PATH]{};
    DWORD temp_len = GetTempPathW(MAX_PATH, temp);
    if (temp_len > 0 && temp_len < MAX_PATH) locations.emplace_back(temp);
    const bool saved = wsm::runtime::write_diagnostic_report(locations, std::string("WSM-diagnostics-") + stamp + ".txt", redact(r.str()), out_path);
#else
    locations.push_back(fs::temp_directory_path(ec));
    const bool saved = wsm::runtime::write_diagnostic_report(locations, std::string("LSM-diagnostics-") + stamp + ".txt", redact(r.str()), out_path);
#endif
    if (saved) {
        for (const char* screen : {"installer-error-screen", "last-installer-screen", "last-account-screen", "last-signin-screen"}) {
            std::vector<uint8_t> bmp;
            if (!wsm::core::ppm_file_to_bmp_bytes((logs / (std::string(screen) + ".ppm")).string(), bmp)) continue;
            fs::path image(out_path); image.replace_extension(std::string(".") + screen + ".bmp");
            std::ofstream output(image, std::ios::binary);
            output.write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
            if (output) std::ofstream(out_path, std::ios::app) << "\nSaved setup failure image: " << image.filename().string() << "\n";
        }
    }
    return saved;
}

#ifdef _WIN32
// The macOS runtime must stay invisible: any top-level window owned by a QEMU process is hidden.
void hide_runtime_windows_once() {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
    if (snap == INVALID_HANDLE_VALUE) return;
    if (Process32FirstW(snap, &pe)) do {
        if (_wcsicmp(pe.szExeFile, L"qemu-system-x86_64.exe") == 0) pids.push_back(pe.th32ProcessID);
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    if (pids.empty()) return;
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        auto* v = reinterpret_cast<std::vector<DWORD>*>(l);
        DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
        // SW_HIDE would stall reims-vgpu's swapchain and freeze the guest's display, so the window
        // stays rendered but off-screen, out of the taskbar and Alt+Tab, and click-through.
        for (DWORD p : *v) if (p == pid) {
            wchar_t cls[64]{}; GetClassNameW(h, cls, 64);
            if (wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0) continue;
            RECT r{}; GetWindowRect(h, &r);
            LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
            if ((ex & WS_EX_TOOLWINDOW) && r.left <= -30000) continue;  // already parked
            ex = (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) & ~WS_EX_APPWINDOW;
            SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
            SetWindowPos(h, HWND_BOTTOM, -32000, -32000, r.right - r.left, r.bottom - r.top,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&pids));
}
#endif
// (Linux: no hiding. Nothing may move another program's windows on Wayland, and the runtime
// starts QEMU with no window of its own there.)

std::string json_escape_str(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

struct ProvisionState {
    std::mutex mutex;
    bool running = false;
    std::string stage = "idle";
    int percent = 0;
    int exit_code = 0;
#ifdef _WIN32
    HANDLE proc = nullptr;
#else
    bool cancelled = false;   // cancel(): the worker stops its program and skips the other steps
#endif
    std::vector<std::string> logs;

    void append_log(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex);
        logs.push_back(line);
        if (logs.size() > 250) logs.erase(logs.begin());

        // Infer real progress stage from reims-ctl / deploy-agent output
        if (line.find("download") != std::string::npos || line.find("Download") != std::string::npos || line.find("Fetching") != std::string::npos) {
            stage = "Downloading macOS installer from Apple...";
            if (percent < 35) percent = 35;
        } else if (line.find("OpenCore") != std::string::npos || line.find("opencore") != std::string::npos) {
            stage = "Configuring OpenCore & reims-vgpu Metal drivers...";
            if (percent < 65) percent = 65;
        } else if (line.find("disk") != std::string::npos || line.find("qcow2") != std::string::npos || line.find("Creating") != std::string::npos) {
            stage = "Allocating APFS virtual disk on " + wsm::core::resolve_wsm_root() + "...";
            if (percent < 80) percent = 80;
        } else if (line.find("Starting") != std::string::npos || line.find("QEMU") != std::string::npos) {
            stage = "Booting WHPX macOS environment...";
            if (percent < 92) percent = 92;
        } else if (line.find("Guest agent deployed") != std::string::npos) {
            stage = "WSM Guest Agent installed and running";
            percent = 100;
        }
    }

#ifdef _WIN32
    bool start_command(const std::string& cmdline, const std::string& initial_stage) {
        std::lock_guard<std::mutex> lock(mutex);
        if (running) return false;
        logs.clear();
        running = true;
        stage = initial_stage;
        percent = 10;
        exit_code = 0;

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE hRead = nullptr, hWrite = nullptr;
        if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
            running = false;
            stage = "Failed to create output pipe";
            return false;
        }
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

        SetEnvironmentVariableA("XDG_DATA_HOME", (wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime")).c_str());
        SetEnvironmentVariableA("XDG_CACHE_HOME", (wsm::core::resolve_wsm_root() + wsm::host_path("\\cache")).c_str());

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hWrite;
        si.hStdError = hWrite;
        PROCESS_INFORMATION pi{};

        std::string mutable_cmd = cmdline;
        BOOL ok = wsm::runtime::create_owned_process_a(nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW, nullptr, (wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime")).c_str(), &si, &pi);
        CloseHandle(hWrite);
        if (!ok) {
            CloseHandle(hRead);
            running = false;
            stage = "Failed to launch provisioning process";
            return false;
        }
        CloseHandle(pi.hThread);
        proc = pi.hProcess;

        std::thread([this, hRead, hProc = pi.hProcess]() {
            char buf[512];
            DWORD read = 0;
            std::string partial;
            while (ReadFile(hRead, buf, sizeof(buf) - 1, &read, nullptr) && read > 0) {
                buf[read] = '\0';
                partial += buf;
                size_t pos = 0;
                while ((pos = partial.find('\n')) != std::string::npos) {
                    std::string line = partial.substr(0, pos);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (!line.empty()) append_log(line);
                    partial.erase(0, pos + 1);
                }
            }
            if (!partial.empty()) append_log(partial);
            CloseHandle(hRead);

            WaitForSingleObject(hProc, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(hProc, &code);
            CloseHandle(hProc);

            std::lock_guard<std::mutex> lk(mutex);
            proc = nullptr;
            exit_code = static_cast<int>(code);
            running = false;
            if (code == 0) {
                percent = 100;
                stage = "Completed successfully";
            } else {
                stage = "Exited with code " + std::to_string(code);
            }
        }).detach();
        return true;
    }
#else
    // Linux: the steps PowerShell ran on Windows are C++ on a worker; each program a step needs
    // starts directly through run(). `steps` returns the exit code.
    bool start_command(std::function<int(ProvisionState&)> steps, const std::string& initial_stage) {
        std::lock_guard<std::mutex> lock(mutex);
        if (running) return false;
        logs.clear();
        running = true;
        cancelled = false;
        stage = initial_stage;
        percent = 10;
        exit_code = 0;
        std::thread([this, steps = std::move(steps)]() {
            const int code = steps(*this);
            std::lock_guard<std::mutex> lk(mutex);
            exit_code = code;
            running = false;
            if (code == 0) {
                percent = 100;
                stage = "Completed successfully";
            } else {
                stage = "Exited with code " + std::to_string(code);
            }
        }).detach();
        return true;
    }

    bool cancel_requested() {
        std::lock_guard<std::mutex> lock(mutex);
        return cancelled;
    }

    // Runs one program of a step with its output in the log; its exit code, -1 if it didn't start.
    int run(const std::vector<std::string>& args, wsm::core::SpawnOptions options) {
        options.capture_output = true;
        wsm::core::ChildProcess child;
        std::string err;
        if (!child.spawn(args, options, &err)) {
            append_log("Couldn't start " + args.front() + ": " + err);
            return -1;
        }
        std::string partial;
        bool stopping = false;
        for (;;) {
            const long got = child.read(partial, 250);
            size_t pos = 0;
            while ((pos = partial.find('\n')) != std::string::npos) {
                std::string line = partial.substr(0, pos);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) append_log(line);
                partial.erase(0, pos + 1);
            }
            if (!stopping && cancel_requested()) { child.kill(SIGTERM); stopping = true; }
            if (got < 0) break;
        }
        if (!partial.empty()) append_log(partial);
        while (!child.wait(250)) {
            if (!stopping && cancel_requested()) { child.kill(SIGTERM); stopping = true; }
        }
        return child.exit_code();
    }
#endif

    void cancel() {
        std::lock_guard<std::mutex> lock(mutex);
#ifdef _WIN32
        if (proc) {
            TerminateProcess(proc, 1);
        }
#else
        if (running) cancelled = true;
#endif
    }

    std::string to_json() {
        std::lock_guard<std::mutex> lock(mutex);
        std::ostringstream oss;
        oss << "{\"running\":" << (running ? "true" : "false")
            << ",\"stage\":\"" << json_escape_str(stage) << "\""
            << ",\"percent\":" << percent
            << ",\"exit_code\":" << exit_code
            << ",\"reims_ctl_ready\":" << (std::filesystem::exists(wsm::core::resolve_wsm_root() + wsm::host_path("\\cache\\cargo\\bin\\reims-ctl.exe")) ? "true" : "false")
            << ",\"qemu_ready\":" << (std::filesystem::exists(wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-system-x86_64.exe")) ? "true" : "false")
            << ",\"vm_exists\":" << (std::filesystem::exists(wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default\\vm.toml")) ? "true" : "false")
            << ",\"logs\":[";
        for (size_t i = 0; i < logs.size(); ++i) {
            oss << "\"" << json_escape_str(logs[i]) << "\"" << (i + 1 < logs.size() ? "," : "");
        }
        oss << "]}";
        return oss.str();
    }
};

std::string vm_state_to_string(wsm::core::VmState s) {
    switch (s) {
        case wsm::core::VmState::NotInstalled:    return "not_installed";
        case wsm::core::VmState::Stopped:         return "stopped";
        case wsm::core::VmState::Starting:        return "starting";
        case wsm::core::VmState::Booting:         return "booting";
        case wsm::core::VmState::WaitingForGuest: return "waiting_for_guest";
        case wsm::core::VmState::Ready:           return "ready";
        case wsm::core::VmState::Paused:          return "paused";
        case wsm::core::VmState::Stopping:        return "stopping";
        case wsm::core::VmState::Crashed:         return "crashed";
    }
    return "unknown";
}

} // namespace

// What kind of drive holds the runtime. macOS reads its disk constantly; on a spinning or USB
// disk everything (boot, app launch, even drawing) waits on it, so WSM says so.
struct StorageInfo { std::string bus; bool spinning = false; bool removable = false; };
#ifndef _WIN32
// Linux: the block device behind the path's filesystem, from sysfs (drive_kind).
StorageInfo probe_storage(const std::string& path) {
    StorageInfo out;
    const std::string kind = wsm::runtime::drive_kind(path);
    if (kind == "nvme") out.bus = "nvme";
    else if (kind == "usb") { out.bus = "usb"; out.removable = true; }
    else if (kind == "ssd" || kind == "hdd") out.bus = "sata";
    else if (!kind.empty()) out.bus = "other";
    out.spinning = kind == "hdd";
    return out;
}
#else
StorageInfo probe_storage(const std::string& path) {
    StorageInfo out;
    if (path.size() < 2 || path[1] != ':') return out;
    std::string dev = std::string("\\\\.\\") + path.substr(0, 2);
    HANDLE h = CreateFileA(dev.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return out;
    DWORD got = 0;
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageDeviceProperty; q.QueryType = PropertyStandardQuery;
    std::vector<uint8_t> buf(1024);
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
        auto* d = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(buf.data());
        out.removable = d->RemovableMedia != 0;
        switch (d->BusType) {
            case BusTypeUsb: out.bus = "usb"; break;
            case BusTypeNvme: out.bus = "nvme"; break;
            case BusTypeSata: case BusTypeAta: out.bus = "sata"; break;
            default: out.bus = "other"; break;
        }
    }
    q.PropertyId = StorageDeviceSeekPenaltyProperty;
    DEVICE_SEEK_PENALTY_DESCRIPTOR sp{};
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &sp, sizeof(sp), &got, nullptr))
        out.spinning = sp.IncursSeekPenalty != 0;
    CloseHandle(h);
    return out;
}

struct WindowStreamerHook { wsm::runtime::WindowStreamer* streamer; wsm::runtime::RuntimeHost* runtime; };
WindowStreamerHook* g_end_hook = nullptr;

LRESULT CALLBACK end_session_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_QUERYENDSESSION) {
        ShutdownBlockReasonCreate(h, L"Closing your Mac apps safely");
        return TRUE;
    }
    if (msg == WM_ENDSESSION && wp && g_end_hook) {
        auto st = g_end_hook->runtime->status().state;
        if (st == wsm::runtime::RtState::Paused) { std::string e; g_end_hook->runtime->resume(e); wsm::sleep_ms(1500); }
        if (st == wsm::runtime::RtState::Running || st == wsm::runtime::RtState::Paused) {
            g_end_hook->streamer->quick("sync; sudo shutdown -h now", nullptr, 8000);
            for (int i = 0; i < 90 && g_end_hook->runtime->status().pid; ++i) wsm::sleep_ms(500);   // up to 45 s
        }
        ShutdownBlockReasonDestroy(h);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
#endif

// cpus and memory (MB) of the runtime, as reims-ctl will start it.
std::pair<int, int> runtime_size() {
    int cpus = 4, mem = 4096;
    std::ifstream f(wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default\\vm.toml"));
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("cpus = ", 0) == 0) cpus = std::atoi(line.c_str() + 7);
        else if (line.rfind("memory_mib = ", 0) == 0) mem = std::atoi(line.c_str() + 13);
    }
    return {cpus, mem};
}

int main() {
#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#else
    {
        struct sigaction stop{};
        stop.sa_handler = console_ctrl_handler;   // no SA_RESTART: select() wakes up at once
        sigemptyset(&stop.sa_mask);
        sigaction(SIGINT, &stop, nullptr);
        sigaction(SIGTERM, &stop, nullptr);
        signal(SIGPIPE, SIG_IGN);   // a client that hangs up mid-response must not end the daemon
    }
#endif
    if (!wsm::runtime::initialize_child_processes()) return 1;

#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "[wsmd] WSAStartup failed\n";
        return 1;
    }
#endif

    const std::string wsm_root = wsm::core::resolve_wsm_root();
    // Keep existing installations on their legacy registry; isolate new installations so
    // another copy's wsm-default cannot block creation or be accidentally controlled.
#ifdef _WIN32
    if (!GetEnvironmentVariableA("REIMS_CTL_CONFIG_DIR", nullptr, 0) &&
#else
    if (wsm::get_env("REIMS_CTL_CONFIG_DIR").empty() &&
#endif
        wsm::runtime::should_isolate_reims_registry(wsm_root)) {
        const auto registry_dir = std::filesystem::path(wsm_root) / "runtime" / "config" / "reims-ctl";
        std::error_code ec;
        std::filesystem::create_directories(registry_dir, ec);
#ifdef _WIN32
        if (ec || !SetEnvironmentVariableA("REIMS_CTL_CONFIG_DIR", registry_dir.string().c_str())) {
#else
        if (ec || !wsm::set_env("REIMS_CTL_CONFIG_DIR", registry_dir.string())) {
#endif
            std::cerr << "[wsmd] Failed to configure the isolated runtime registry\n";
            return 1;
        }
    }
#ifdef _WIN32
    const std::string ui_dir = std::filesystem::exists(wsm_root + wsm::host_path("\\src\\wsm-manager\\index.html"))
        ? (wsm_root + wsm::host_path("\\src\\wsm-manager"))
        : (wsm_root + wsm::host_path("\\ui"));
#else
    // The same order, then the UI installed with lsmd (<prefix>/share/lsm/ui): an install keeps
    // its data root elsewhere (~/.local/share/lsm).
    const std::string installed_ui = (sibling_program("..") / "share" / "lsm" / "ui").lexically_normal().string();
    const std::string ui_dir = std::filesystem::exists(wsm_root + wsm::host_path("\\src\\wsm-manager\\index.html"))
        ? (wsm_root + wsm::host_path("\\src\\wsm-manager"))
        : !std::filesystem::exists(wsm_root + wsm::host_path("\\ui\\index.html")) &&
          std::filesystem::exists(installed_ui + "/index.html") ? installed_ui
        : (wsm_root + wsm::host_path("\\ui"));
#endif

    wsm::core::VmManager vm;
    wsm::core::VmConfig vm_cfg;
    wsm::core::compute_recommended_guest_resources(vm_cfg.vcpus, vm_cfg.ram_mb);
    vm_cfg.shared_dir = wsm_root + wsm::host_path("\\fs");
    ProvisionState provision;
    wsm::runtime::Provisioner provisioner(wsm_root);
    wsm::runtime::RuntimeHost runtime(wsm_root);
    wsm::compositor::RootlessCompositor compositor;
    wsm::services::ClipboardBridge clipboard;
    wsm::services::WasapiAudioBridge audio;
    wsm::services::SharedFolderManager shared_folders;
    wsm::runtime::AppRegistry apps(wsm_root + wsm::host_path("\\runtime\\config\\apps.json"));
    apps.load();

    wsm::runtime::GuestBridge guest_bridge(compositor, clipboard, audio);
    // Mac app windows on the Windows desktop (window list over SSH, pixels and input over QMP).
    wsm::runtime::WindowStreamer streamer(compositor, wsm_root);
    std::mutex apps_mu;  // the registry is shared by HTTP requests and the installer thread
    wsm::runtime::AppInstaller installer(wsm_root, runtime, streamer, apps, apps_mu);
    wsm::runtime::Updater updater(wsm_root);
    // Update checks: first a few minutes after start (never competing with a cold boot), then
    // the updater's own once-a-day rule; automatic installs only while macOS is stopped.
    std::thread([&] {
        wsm::sleep_ms(3 * 60 * 1000);
        for (;;) {
            const bool stopped = runtime.status().pid == 0 && !provisioner.busy() && !installer.busy() &&
                                 !std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\setup-running"));
            updater.tick(stopped);
            wsm::sleep_ms(10 * 60 * 1000);
        }
    }).detach();

    wsm::compositor::InputCallbacks input_cbs{};
    input_cbs.on_key = [&](const wsm::proto::InputKeyEvent& ev) {
        if (streamer.on_key(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputKey, &ev, sizeof(ev));
    };
    input_cbs.on_mouse_move = [&](const wsm::proto::InputMouseMoveEvent& ev) {
        if (streamer.on_mouse_move(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputMouseMove, &ev, sizeof(ev));
    };
    input_cbs.on_mouse_button = [&](const wsm::proto::InputMouseButtonEvent& ev) {
        if (streamer.on_mouse_button(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputMouseButton, &ev, sizeof(ev));
    };
    input_cbs.on_scroll = [&](const wsm::proto::InputScrollEvent& ev) {
        if (streamer.on_scroll(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputScroll, &ev, sizeof(ev));
    };
    input_cbs.on_window_action = [&](const wsm::proto::WindowActionEvent& ev) {
        if (streamer.on_window_action(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::WindowAction, &ev, sizeof(ev));
    };

    input_cbs.hit_caption = [&](uint64_t id, int x, int y) { return streamer.hit_caption(id, x, y); };
    input_cbs.on_files_dropped = [&](uint64_t id, const std::vector<std::wstring>& paths) { streamer.open_dropped_files(id, paths); };
    input_cbs.on_focus_lost = [&](uint64_t) { streamer.on_focus_lost(); };
    input_cbs.on_resize = [&](uint64_t id, int phase, int edge, int x, int y, int w, int h) {
        streamer.on_resize_drag(id, phase, edge, x, y, w, h);
    };

    // Settings > "Mac app size": "auto" (default) follows Windows' display scaling of the
    // primary monitor (150 % -> 1.5x), else a fixed percentage. Mac apps used to show at 100 %
    // on 150 %/200 % displays, with text far too small to read.
    auto ui_scale_setting = [&]() {
        std::ifstream f(wsm_root + wsm::host_path("\\runtime\\config\\ui-scale"));
        std::string v; std::getline(f, v);
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
        return v.empty() ? std::string("auto") : v;
    };
    auto apply_ui_scale = [&]() {
        const std::string v = ui_scale_setting();
        float k = 0;
        if (v != "auto") k = static_cast<float>(std::atoi(v.c_str())) / 100.0f;
        if (k < 1.0f || k > 3.0f) {
#ifdef _WIN32
            const UINT dpi = GetDpiForSystem();
            k = dpi > 96 ? std::round(dpi / 96.0f * 4.0f) / 4.0f : 1.0f;   // nearest 25 %
#else
            k = 1.0f;   // GTK already scales windows by the desktop's (integer) scale factor
#endif
        }
        compositor.set_ui_scale(k);
    };

    std::string err;
    if (compositor.start(input_cbs, err)) {
#ifdef _WIN32
        std::cout << "[wsmd] DirectComposition compositor ready on " << compositor.gpu_adapter_name() << "\n";
#else
        std::cout << "[wsmd] Compositor ready: " << compositor.gpu_adapter_name() << "\n";
#endif
    } else {
        std::cerr << "[wsmd] Compositor warning: " << err << "\n";
    }
    // After start(): the compositor makes the process per-monitor DPI-aware, before which
    // GetDpiForSystem() always reports 96 (100 %).
    apply_ui_scale();

    // Shared clipboard: Windows <-> the Mac apps (text).
    clipboard.start([&](const std::string& text) { streamer.set_guest_clipboard(text); });
    streamer.set_on_guest_clipboard([&](const std::string& text) { clipboard.set_host_text(text); });

    // (The old in-guest agent bridge isn't started: windows, input and launching go through the
    // streamer, and nothing listens on the agent port, so it only spun reconnecting.)
    streamer.start();

    // The Windows drives in macOS (~/Windows/C, ~/Windows/D ...), like WSL's /mnt/c. A random
    // token, made once per PC, is the only way in; off when runtime\config\share-off exists.
    const std::string share_token_file = wsm_root + wsm::host_path("\\runtime\\config\\share-token");
    std::string share_token;
    {
        std::ifstream in(share_token_file);
        std::getline(in, share_token);
        bool good = share_token.size() == 32;
        for (char c : share_token) good = good && std::isxdigit(static_cast<unsigned char>(c));
        if (!good) {
            std::random_device rd;
            static const char* hex = "0123456789abcdef";
            share_token.clear();
            for (int i = 0; i < 32; ++i) share_token.push_back(hex[rd() % 16]);
            std::filesystem::create_directories(wsm_root + wsm::host_path("\\runtime\\config"));
#ifdef _WIN32
            std::ofstream(share_token_file, std::ios::trunc) << share_token << "\n";
#else
            // The share's only key: this user's alone (0600), whatever the folder allows.
            const int fd = ::open(share_token_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (fd >= 0) {
                const std::string line = share_token + "\n";
                ::fchmod(fd, 0600);
                if (::write(fd, line.data(), line.size()) != static_cast<ssize_t>(line.size()))
                    std::fprintf(stderr, "[wsmd] couldn't save the share token\n");
                ::close(fd);
            }
#endif
        }
#ifndef _WIN32
        ::chmod(share_token_file.c_str(), 0600);   // a token saved before this was 0644
#endif
    }
    wsm::runtime::WebDavServer share(17422, share_token);
    const std::string share_off_file = wsm_root + wsm::host_path("\\runtime\\config\\share-off");
    {
        std::string serr;
        bool on = !std::filesystem::exists(share_off_file);
        share.set_enabled(on);
        if (share.start(serr)) streamer.set_share(share.guest_url(), on);
        else std::fprintf(stderr, "[wsmd] Windows drives not shared: %s\n", serr.c_str());
    }

    const std::string auto_start_file = wsm_root + wsm::host_path("\\runtime\\config\\auto-start");
#ifndef _WIN32
    // Linux: an XDG autostart entry starts `lsmlaunch --background` at sign-in. Turned off, it is
    // removed only when it is this installation's own (the same Exec line), like the Run value.
    const auto configure_startup = [&](bool enabled) {
        namespace fs = std::filesystem;
        const fs::path entry = wsm::core::xdg_config_home() / "autostart" / "lsmd.desktop";
        const std::string exec = "Exec=" + desktop_exec_arg(sibling_program("lsmlaunch").string()) + " --background";
        std::error_code ec;
        if (!enabled) {
            bool ours = false;
            {
                std::ifstream in(entry);
                for (std::string line; std::getline(in, line);) ours = ours || line == exec;
            }
            if (ours) fs::remove(entry, ec);
            return !ec;
        }
        fs::create_directories(entry.parent_path(), ec);
        if (ec) return false;
        const fs::path temp = entry.string() + ".tmp";
        {
            std::ofstream out(temp, std::ios::trunc);
            out << "[Desktop Entry]\nType=Application\nName=LSM\n"
                   "Comment=Starts LSM's service at sign-in so Mac apps open quickly\n"
                << exec << "\nIcon=lsm\nTerminal=false\nNoDisplay=true\nX-GNOME-Autostart-enabled=true\n";
            out.flush();
            if (!out) { out.close(); fs::remove(temp, ec); return false; }
        }
        fs::rename(temp, entry, ec);
        return !ec;
    };
#else
    const auto configure_startup = [&](bool enabled) {
        wchar_t me[MAX_PATH]{}; GetModuleFileNameW(nullptr, me, MAX_PATH);
        const std::string launcher = std::filesystem::path(me).parent_path().string() + wsm::host_path("\\wsmlaunch.exe");
        const std::string expected = "\"" + launcher + "\" --background";
        HKEY run{};
        if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                            KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &run, nullptr) != ERROR_SUCCESS) return false;
        LONG result = ERROR_SUCCESS;
        if (enabled) {
            result = RegSetValueExA(run, "WSM", 0, REG_SZ, reinterpret_cast<const BYTE*>(expected.c_str()),
                                    static_cast<DWORD>(expected.size() + 1));
        } else {
            char value[4096]{}; DWORD type = 0, size = sizeof(value);
            if (RegQueryValueExA(run, "WSM", nullptr, &type, reinterpret_cast<BYTE*>(value), &size) == ERROR_SUCCESS &&
                type == REG_SZ && size > 0 && size < sizeof(value) && _stricmp(value, expected.c_str()) == 0)
                result = RegDeleteValueA(run, "WSM");
        }
        RegCloseKey(run);
        return result == ERROR_SUCCESS;
    };
#endif
    // Register file associations; automatic startup is an explicit user preference.
    {
#ifdef _WIN32
        wchar_t me[MAX_PATH]{};
        GetModuleFileNameW(nullptr, me, MAX_PATH);
        std::string bin = std::filesystem::path(me).parent_path().string();
        std::string launcher = bin + wsm::host_path("\\wsmlaunch.exe");
#else
        const std::string launcher = sibling_program("lsmlaunch").string();
#endif
        std::string assoc_err;
        wsm::runtime::register_windows_shell_associations(launcher, assoc_err);
        configure_startup(std::filesystem::exists(auto_start_file));
    }

    std::atomic<bool> app_scan_busy{false};
    std::atomic<uint64_t> foreground_requests{0};

    // Keeps the runtime warm, like a phone keeps apps in memory: boot it in the background once
    // (so the first app opens in seconds, not minutes), and pause it (vCPUs stopped, no CPU use)
    // after a few minutes with no app window open. Opening an app resumes it instantly.
    std::thread([&] {
        wsm::sleep_ms(3000);
        std::string e;
        // Only a runtime that finished setup; a half-set-up one belongs to setup.
        if (std::filesystem::exists(auto_start_file) && runtime.status().state != wsm::runtime::RtState::NotInstalled &&
            std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\runtime-ready.json")))
            runtime.ensure_running(e);
        int64_t idle_since = 0;
        int64_t idle_paused_at = 0;   // when the idle rule below paused the runtime
        for (;;) {
            wsm::sleep_ms(5000);
            auto st = runtime.status().state;
            // Settings > "Free memory when idle": a pause keeps macOS's memory reserved; on PCs
            // with little RAM the user can have WSM shut macOS down instead, 10 minutes after it
            // went idle (an app then opens with a cold start).
            if (st != wsm::runtime::RtState::Paused) idle_paused_at = 0;
            else if (idle_paused_at && std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\idle-shutdown"))) {
                const int64_t tnow = static_cast<int64_t>(wsm::tick_ms());
                if (tnow - idle_paused_at > 7 * 60 * 1000 && !installer.busy() && !provisioner.busy() &&
                    !std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\setup-running"))) {
                    idle_paused_at = 0;
                    runtime.resume(e);
                    if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                    runtime.shutdown(e);
                    continue;
                }
            }
            {
                // A runtime trying the virtio disk profile: keep it once macOS is up on it, or put
                // SATA back if it isn't up after 12 minutes (a hard disk boot can take 5).
                static int64_t trial_since = 0;
                int64_t tnow = static_cast<int64_t>(wsm::tick_ms());
                if (st == wsm::runtime::RtState::Running && runtime.profile_state() == "2-trial") {
                    if (trial_since == 0) trial_since = tnow;
                    if (streamer.watching()) { runtime.confirm_disk_profile(true); trial_since = 0; }
                    else if (tnow - trial_since > 12 * 60 * 1000) { runtime.confirm_disk_profile(false); trial_since = 0; }
                } else {
                    trial_since = 0;
                }
            }
            int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            // Idle = no app window, no install or setup, nothing sent to the runtime for a while
            // (a launch or install step in flight counts as activity). A file switches it off.
            bool idle = wsm::runtime::runtime_idle_ready(st == wsm::runtime::RtState::Running,
                        streamer.desktop_ready(), streamer.window_count(),
                        installer.busy() || provisioner.busy() || app_scan_busy.load() || streamer.launching(),
                        now - streamer.last_activity_ms()) &&
                        std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\runtime-ready.json")) &&
                        !std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\setup-running")) &&
                        !std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\no-autopause")) &&
                        ![&] { std::lock_guard<std::mutex> l(provision.mutex); return provision.running; }();
            if (!idle) { idle_since = 0; continue; }
            if (idle_since == 0) idle_since = now;
            if (now - idle_since > 3 * 60 * 1000) {
                idle_since = 0;
                const std::string pending = wsm_root + wsm::host_path("\\runtime\\config\\compact-pending");
                const bool requested = wsm::runtime::compact_requested(read_file_text(pending));
                static int compact_tries = 0;
                if (requested && ++compact_tries > 3) {
                    std::error_code rec;   // didn't work 3 times: stop trying, keep the runtime as is
                    std::filesystem::remove(pending, rec);
                }
                if (requested && std::filesystem::exists(pending)) {
                    const auto activity = foreground_requests.load();
                    // Explicit Settings request: give the disk's free space back. Zero the
                    // free space only when QEMU stores zero writes as nothing (else the image would
                    // grow to its full size), then shut down, rewrite the image, start again.
                    std::string qb;
                    bool zeroes = runtime.qmp("{\"execute\":\"query-block\"}", qb, 5000) &&
                                  (qb.find("\"detect_zeroes\": \"on\"") != std::string::npos ||
                                   qb.find("\"detect_zeroes\":\"on\"") != std::string::npos);
                    if (zeroes && streamer.copy_to_guest(wsm_root + wsm::host_path("\\src\\wsm-guest\\agent\\wsm-shrink.sh"),
                                                         "Library/Caches/WSM/wsm-shrink.sh"))
                        streamer.guest_exec("zsh ~/Library/Caches/WSM/wsm-shrink.sh", nullptr, 40 * 60 * 1000);
                    if (wsm::runtime::maintenance_can_shutdown(activity, foreground_requests.load(),
                            streamer.desktop_ready(), streamer.window_count(), installer.busy() || provisioner.busy() || streamer.launching())) {
                        if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                        runtime.shutdown(e);
                        uint64_t b0 = 0, b1 = 0;
                        if (zeroes && runtime.compact(e, &b0, &b1)) {
                            std::error_code rec;
                            std::filesystem::remove(pending, rec);
                            std::ofstream(wsm_root + wsm::host_path("\\runtime\\config\\compact-last"))
                                << (b0 >> 20) << " MB -> " << (b1 >> 20) << " MB\n";
                        }
                        runtime.ensure_running(e);   // also applies WSM's QEMU options first
                    }
                    continue;
                }
                if (runtime.pause(e)) idle_paused_at = static_cast<int64_t>(wsm::tick_ms());
            }
        }
    }).detach();

    // Apps that appear in macOS without WSM installing them (App Store downloads, an installer
    // run inside macOS) join the library, Start menu and Desktop by themselves. Apps the user
    // took off the library (hidden-apps.txt) stay off.
    std::thread([&] {
        const std::string hidden_file = wsm_root + wsm::host_path("\\runtime\\config\\hidden-apps.txt");
        for (;;) {
            wsm::sleep_ms(20000);
            if (!streamer.watching() || streamer.setup_active() || installer.busy() ||
                !std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\runtime-ready.json")))
                continue;
            struct ScanActivity {
                std::atomic<bool>& busy;
                explicit ScanActivity(std::atomic<bool>& b) : busy(b) { busy.store(true); }
                ~ScanActivity() { busy.store(false); }
            } scan_activity(app_scan_busy);
            std::string out;
            if (streamer.quick("(setopt null_glob; for a in /Applications/*.app /Applications/*/*.app; do [ -L \"$a\" ] && continue; "
                               "i=$(defaults read \"$a/Contents/Info\" CFBundleIdentifier 2>/dev/null) && echo \"APP|$i|$a\"; "
                               "done) 2>/dev/null; true", &out, 30000, false) != 0)
                continue;
            std::set<std::string> hidden;
            {
                std::ifstream in(hidden_file);
                for (std::string l; std::getline(in, l);) if (!l.empty()) hidden.insert(l);
            }
            {
                // Hidden entries of apps no longer in macOS (removal finished) are dropped, so a
                // later App Store download of the same app shows up again. Apple's stay hidden.
                std::set<std::string> present, keep;
                std::istringstream ls(out);
                for (std::string l; std::getline(ls, l);) {
                    size_t bar = l.rfind("APP|", 0) == 0 ? l.find('|', 4) : std::string::npos;
                    if (bar != std::string::npos) present.insert(l.substr(4, bar - 4));
                }
                for (auto& h : hidden) if (h.rfind("com.apple.", 0) == 0 || present.count(h)) keep.insert(h);
                if (keep.size() != hidden.size()) {
                    std::ofstream o(hidden_file, std::ios::trunc);
                    for (auto& h : keep) o << h << "\n";
                    hidden.swap(keep);
                }
            }
            // Seed built-in apps, including the manager's System Apps folder. Respect removals;
            // the regular installer imports their real icons and creates the normal shortcuts.
            out = "APP|com.apple.Safari|/Applications/Safari.app\n"
                  "APP|com.apple.AppStore|/System/Applications/App Store.app\n" + out;
            out += "APP|com.apple.finder|/System/Library/CoreServices/Finder.app\n"
                   "APP|com.apple.systempreferences|/System/Applications/System Settings.app\n"
                   "APP|com.apple.Console|/System/Applications/Utilities/Console.app\n"
                   "APP|com.apple.DiskUtility|/System/Applications/Utilities/Disk Utility.app\n";
            std::istringstream lines(out);
            for (std::string l; std::getline(lines, l);) {
                if (!l.empty() && l.back() == '\r') l.pop_back();
                if (l.rfind("APP|", 0) != 0) continue;
                size_t bar = l.find('|', 4);
                if (bar == std::string::npos) continue;
                std::string id = l.substr(4, bar - 4), path = l.substr(bar + 1);
                if (id.empty() || hidden.count(id)) continue;
                wsm::runtime::AppBundleInfo known;
                bool have;
                { std::lock_guard<std::mutex> lk(apps_mu); have = apps.find(id, known); }
                if (have) continue;
                if (installer.start_builtin(path, false)) break;   // one at a time; the rest next round
            }
        }
    }).detach();

#ifdef _WIN32
    // Keep the macOS runtime invisible: hide any window QEMU or the GPU library opens.
    // The moment a runtime window is created or shown (an event hook), so macOS's screen never
    // flashes up while it boots; the poll stays as a safety net.
    std::thread([] {
        auto proc = [](HWINEVENTHOOK, DWORD, HWND h, LONG obj, LONG, DWORD, DWORD) {
            if (obj != OBJID_WINDOW || !h || GetAncestor(h, GA_ROOT) != h) return;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!ph) return;
            wchar_t img[MAX_PATH] = {};
            DWORD n = MAX_PATH;
            bool qemu = QueryFullProcessImageNameW(ph, 0, img, &n) && n > 22 &&
                        _wcsicmp(img + n - 22, L"qemu-system-x86_64.exe") == 0;
            CloseHandle(ph);
            if (qemu) hide_runtime_windows_once();
        };
        SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW, nullptr, proc, 0, 0,
                        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    }).detach();
    std::thread([] { for (;;) { hide_runtime_windows_once(); wsm::sleep_ms(400); } }).detach();

    // Windows shutting down or restarting: shut macOS down properly first. Killing it mid-flight
    // marks its disk dirty, and the next start then spends many minutes checking the disk.
    std::thread([&] {
        static WindowStreamerHook hook{&streamer, &runtime};
        g_end_hook = &hook;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = end_session_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"WsmSessionWatcher";
        RegisterClassExW(&wc);
        // A hidden top-level window: only those receive WM_QUERYENDSESSION.
        HWND h = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"WSM", WS_POPUP, 0, 0, 0, 0,
                                 nullptr, nullptr, wc.hInstance, nullptr);
        (void)h;
        SetProcessShutdownParameters(0x3FF, 0);   // be asked early, while the network is still up
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    }).detach();
#endif
    // (Linux: logout and shutdown send SIGTERM to lsmd and QEMU alike; lsmd then shuts down as on
    // Ctrl+C. A delay inhibitor from logind would be the counterpart of the session watcher.)

    if (audio.initialize(48000, 2)) {
#ifdef _WIN32
        std::cout << "[wsmd] WASAPI audio bridge ready on " << audio.device_name() << "\n";
#else
        std::cout << "[wsmd] Audio bridge ready on " << audio.device_name() << "\n";
#endif
    }

    {
        std::string sf_err;
        shared_folders.add_mapping({"default", wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\shared"), "/Volumes/WSM-Shared", false}, sf_err);
    }

#ifdef _WIN32
    SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
    SOCKET listen_sock = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#endif
    if (listen_sock == INVALID_SOCKET) {
        std::cerr << "[wsmd] Failed to create listen socket\n";
        return 1;
    }

    // Prevent child processes (QEMU, reims-ctl, 7z) from inheriting the HTTP listen socket!
#ifdef _WIN32
    SetHandleInformation(reinterpret_cast<HANDLE>(listen_sock), HANDLE_FLAG_INHERIT, 0);
    int excl = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
#else
    // (A QEMU holding it would keep the port taken after lsmd exits, blocking the next lsmd.)
    fcntl(listen_sock, F_SETFD, FD_CLOEXEC);
    // Linux never lets a second socket listen on a bound port (one daemon, as with
    // SO_EXCLUSIVEADDRUSE); SO_REUSEADDR only lets a restarted lsmd bind past TIME_WAIT.
    int reuse = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(17421);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(listen_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listen_sock, 16) != 0) {
        std::cerr << "[wsmd] Failed to bind 127.0.0.1:17421\n";
        closesocket(listen_sock);
        return 1;
    }

#ifdef _WIN32
    std::cout << "[wsmd] WSM Runtime Daemon listening on http://127.0.0.1:17421\n";
#else
    std::cout << "[wsmd] LSM Runtime Daemon listening on http://127.0.0.1:17421" << std::endl;
#endif

    std::atomic<int> tray_request{-1};
    wsm::runtime::TrayIcon tray;
    tray.start([&](wsm::runtime::TrayAction action) { tray_request.store(static_cast<int>(action)); });

    std::mutex api_mutex;
    while (g_running.load()) {
        const auto tray_action = tray_request.exchange(-1);
        if (tray_action == static_cast<int>(wsm::runtime::TrayAction::Open)) {
#ifdef _WIN32
            wchar_t executable[32768]{}; GetModuleFileNameW(nullptr, executable, 32768);
            const auto manager = std::filesystem::path(executable).parent_path() / "WsmManager.exe";
            ShellExecuteW(nullptr, L"open", manager.c_str(), nullptr, manager.parent_path().c_str(), SW_SHOWNORMAL);
#else
            const auto manager = sibling_program("LsmManager");
            wsm::core::SpawnOptions options;
            options.cwd = manager.parent_path().string();
            options.owned = false;   // the manager is the user's window, not a runtime helper
            wsm::core::ChildProcess child;
            std::string spawn_err;
            if (!std::filesystem::exists(manager) || !child.spawn({manager.string()}, options, &spawn_err)) {
                std::cerr << "[wsmd] Couldn't open LSM Manager (" << manager.string() << ") " << spawn_err << "\n";
            } else {
                std::thread([child = std::move(child)]() mutable { child.wait(); }).detach();   // reap it
            }
#endif
        } else if (tray_action == static_cast<int>(wsm::runtime::TrayAction::StopRuntime)) {
            if (!provisioner.busy()) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                std::string stop_error; runtime.shutdown(stop_error);
            }
        } else if (tray_action == static_cast<int>(wsm::runtime::TrayAction::Quit)) {
            // Finish normal guest shutdown when possible. During setup stop only our
            // supervised children; the image, partial downloads and disk stay on disk.
            if (!provisioner.busy()) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                std::string stop_error; runtime.shutdown(stop_error);
            }
            wsm::runtime::stop_child_processes();
            // A VM can predate this daemon (hot-swap). Its verified QMP endpoint is
            // installation-local; never terminate QEMU processes by their name.
            if (runtime.status().pid) {
                std::string reply;
                wsm::core::QmpUnixClient(runtime.qmp_socket()).execute("{\"execute\":\"quit\"}", reply, 3000);
            }
#ifndef _WIN32
            // LSM Manager windows of this installation close as the desktop closes them (SIGTERM),
            // and are ended after 3 seconds if still there; identity is the running executable.
            {
                const auto manager = sibling_program("LsmManager");
                std::vector<pid_t> managers;
                std::error_code pec;
                for (const auto& proc : std::filesystem::directory_iterator("/proc", pec)) {
                    const std::string name = proc.path().filename().string();
                    if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) continue;
                    const auto pid = static_cast<pid_t>(std::strtol(name.c_str(), nullptr, 10));
                    if (pid == getpid() || !wsm::runtime::process_runs_executable(static_cast<uint32_t>(pid), manager)) continue;
                    if (::kill(pid, SIGTERM) == 0) managers.push_back(pid);
                }
                for (int i = 0; i < 30; ++i) {
                    bool alive = false;
                    for (pid_t pid : managers) alive = alive || wsm::runtime::process_runs_executable(static_cast<uint32_t>(pid), manager);
                    if (!alive) break;
                    wsm::sleep_ms(100);
                }
                for (pid_t pid : managers)
                    if (wsm::runtime::process_runs_executable(static_cast<uint32_t>(pid), manager)) ::kill(pid, SIGKILL);
            }
            tray.stop(); closesocket(listen_sock);
            // Setup workers may be unwinding after their child process exits. Exit as
            // one process rather than destroy objects still captured by those workers.
            std::cout.flush();
            std::fflush(nullptr);
            std::_Exit(0);
#else
            HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            PROCESSENTRY32W entry{}; entry.dwSize = sizeof(entry);
            wchar_t self[32768]{}; GetModuleFileNameW(nullptr, self, 32768);
            const auto manager = std::filesystem::path(self).parent_path() / "WsmManager.exe";
            if (snapshot != INVALID_HANDLE_VALUE && Process32FirstW(snapshot, &entry)) do {
                if (_wcsicmp(entry.szExeFile, L"WsmManager.exe") != 0 ||
                    !wsm::runtime::process_runs_executable(entry.th32ProcessID, manager)) continue;
                HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, entry.th32ProcessID);
                if (!process) continue;
                EnumWindows([](HWND window, LPARAM pid) -> BOOL {
                    DWORD owner = 0; GetWindowThreadProcessId(window, &owner);
                    if (owner == static_cast<DWORD>(pid)) PostMessageW(window, WM_CLOSE, 0, 0);
                    return TRUE;
                }, entry.th32ProcessID);
                if (WaitForSingleObject(process, 3000) == WAIT_TIMEOUT &&
                    wsm::runtime::process_runs_executable(entry.th32ProcessID, manager)) TerminateProcess(process, 0);
                CloseHandle(process);
            } while (Process32NextW(snapshot, &entry));
            if (snapshot != INVALID_HANDLE_VALUE) CloseHandle(snapshot);
            tray.stop(); closesocket(listen_sock);
            // Setup workers may be unwinding after their child process exits. Exit as
            // one process rather than destroy objects still captured by those workers.
            ExitProcess(0);
#endif
        }
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_sock, &fds);
        timeval tv{0, 250000};
#ifdef _WIN32
        if (select(0, &fds, nullptr, nullptr, &tv) <= 0) continue;

        SOCKET client = accept(listen_sock, nullptr, nullptr);
#else
        // EINTR from SIGINT/SIGTERM lands here too; the loop condition then ends the daemon.
        if (select(listen_sock + 1, &fds, nullptr, nullptr, &tv) <= 0) continue;

        SOCKET client = accept4(listen_sock, nullptr, nullptr, SOCK_CLOEXEC);
#endif
        if (client == INVALID_SOCKET) continue;

        std::string req = read_full_http_request(client);
        if (req.empty()) {
            closesocket(client);
            continue;
        }
        std::istringstream iss(req);
        std::string method, path, query;
        iss >> method >> path;
        std::unique_lock<std::mutex> apps_lock(apps_mu);
        if (auto q = path.find('?'); q != std::string::npos) { query = path.substr(q + 1); path = path.substr(0, q); }

        std::string resp;
        std::lock_guard<std::mutex> lock(api_mutex);

#ifndef _WIN32
        if (!local_caller(req, method)) {
            resp = http_response(403, "Forbidden", "{\"ok\":false,\"error\":\"Only LSM on this computer can use this.\"}");
        } else
#endif
        if (method == "OPTIONS") {
            resp = http_response(204, "No Content", "");
        } else if (method == "GET" && (path == "/" || path == "/index.html")) {
            std::string html = read_file_text(ui_dir + wsm::host_path("\\index.html"));
            resp = html.empty() ? http_response(404, "Not Found", "UI not found", "text/plain")
                                : http_response(200, "OK", html, "text/html; charset=utf-8");
        } else if (method == "GET" && (path == "/setup" || path == "/setup.html")) {
            std::string html = read_file_text(ui_dir + wsm::host_path("\\setup.html"));
            resp = html.empty() ? http_response(404, "Not Found", "Setup not found", "text/plain")
                                : http_response(200, "OK", html, "text/html; charset=utf-8");
        } else if ((method == "GET" && path == "/api/usb/devices") ||
                   (method == "POST" && (path == "/api/usb/attach" || path == "/api/usb/detach"))) {
            // These QMP devices last only for the current QEMU process.
            static std::string usb_vm_pid;
            static std::set<std::string> attached_usb;
            std::string pid = read_file_text(wsm_root + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default\\qemu.pid"));
            if (pid != usb_vm_pid) { attached_usb.clear(); usb_vm_pid = pid; }
            std::vector<wsm::runtime::UsbAppleDevice> devices;
            if (!wsm::runtime::enumerate_apple_usb(wsm_root, devices)) {
                resp = http_response(503, "Service Unavailable", "{\"ok\":false,\"error\":\"USB support is unavailable in this runtime.\"}");
            } else if (method == "GET") {
                std::ostringstream out; out << "{\"ok\":true,\"devices\":[";
                bool first = true;
                for (const auto& d : devices) {
                    const std::string id = std::to_string(d.bus) + "-" + std::to_string(d.address) + "-" + std::to_string(d.product);
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmisleading-indentation"   // two statements on one line, as meant
#endif
                    if (!first) out << ','; first = false;
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
                    out << "{\"bus\":" << d.bus << ",\"address\":" << d.address << ",\"product\":" << d.product
                        << ",\"vendor\":" << d.vendor << ",\"kind\":\"" << (d.bluetooth ? "bluetooth" : "apple") << "\""
                        << ",\"attached\":" << (attached_usb.count(id) ? "true" : "false") << '}';
                }
                out << "]}"; resp = http_response(200, "OK", out.str());
            } else {
                unsigned bus = 0, address = 0, product = 0, vendor = 0x05ac; std::string extra;
                std::istringstream body(extract_http_body(req));
                bool valid = bool(body >> bus >> address >> product) && bus <= 255 && address <= 255 && product <= 65535;
                if (valid && (body >> vendor)) valid = vendor <= 65535 && !(body >> extra);
                unsigned found = 0;
                for (const auto& d : devices) if (d.bus == bus && d.address == address && d.product == product && d.vendor == vendor) ++found;
                const std::string id = std::to_string(bus) + "-" + std::to_string(address) + "-" + std::to_string(product);
                const std::string qid = "wsmusb_" + std::to_string(bus) + "_" + std::to_string(address) + "_" + std::to_string(product);
                bool attach = path == "/api/usb/attach";
                if (!valid || (found != 1 && attach) || pid.empty() ||
                    std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\setup-running")) ||
                    (attach && attached_usb.count(id)) || (!attach && !attached_usb.count(id))) {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"Device unavailable. Refresh the list and start macOS.\"}");
                } else {
                    const std::string command = attach ?
                        "{\"execute\":\"device_add\",\"arguments\":{\"driver\":\"usb-host\",\"bus\":\"xhci.0\",\"id\":\"" + qid + "\",\"hostbus\":" + std::to_string(bus) + ",\"hostaddr\":" + std::to_string(address) + ",\"vendorid\":" + std::to_string(vendor) + ",\"productid\":" + std::to_string(product) + "}}" :
                        "{\"execute\":\"device_del\",\"arguments\":{\"id\":\"" + qid + "\"}}";
                    std::string result;
                    wsm::core::QmpUnixClient qmp(wsm_root + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default\\qmp.sock"));
                    bool ok = qmp.execute(command, result, 10000) && result.find("\"return\"") != std::string::npos;
                    if (!ok && attach) {
                        // Bus/address as QEMU's libusb backend sees them may still differ (a
                        // re-plugged phone): the one matching device by vendor and product id.
                        unsigned same = 0;
                        for (const auto& d : devices) if (d.vendor == vendor && d.product == product) ++same;
                        if (same == 1) {
                            const std::string by_id = "{\"execute\":\"device_add\",\"arguments\":{\"driver\":\"usb-host\",\"bus\":\"xhci.0\",\"id\":\"" + qid +
                                "\",\"vendorid\":" + std::to_string(vendor) + ",\"productid\":" + std::to_string(product) + "}}";
                            result.clear();
                            ok = qmp.execute(by_id, result, 10000) && result.find("\"return\"") != std::string::npos;
                        }
                    }
                    if (!ok) std::cerr << "[wsmd] USB " << (attach ? "attach" : "detach") << " failed: " << result << "\n";
                    if (ok) { if (attach) attached_usb.insert(id); else attached_usb.erase(id); }
#ifdef _WIN32
                    resp = http_response(ok ? 200 : 409, ok ? "OK" : "Conflict", ok ? "{\"ok\":true}" :
                        "{\"ok\":false,\"error\":\"Could not connect the device. It may need a compatible WinUSB driver or be in use by Windows.\"}");
#else
                    resp = http_response(ok ? 200 : 409, ok ? "OK" : "Conflict", ok ? "{\"ok\":true}" :
                        "{\"ok\":false,\"error\":\"Could not connect the device. Your user may need access to it (a udev rule for Apple devices), or another program is using it.\"}");
#endif
                }
            }
        } else if (method == "GET" && path == "/api/setup/plan") {
            auto p = provisioner.plan();
#ifndef _WIN32
            // The setup page shows whpx_problem; on Linux the hypervisor is KVM.
            if (!p.whpx_ready && p.whpx_problem.empty())
                p.whpx_problem = "KVM is not available: /dev/kvm is missing or this user can't open it. Turn on "
                                 "virtualization (Intel VT-x or AMD-V) in the firmware settings, and add your user to "
                                 "the kvm group (sudo usermod -aG kvm $USER, then sign out and back in).";
#endif
            const auto storage_utf8 = wsm::runtime::runtime_storage_path(wsm_root).u8string();
            std::ostringstream o;
            o << "{\"reuse_installer\":" << (p.reuse_installer ? "true" : "false")
              << ",\"whpx_ready\":" << (p.whpx_ready ? "true" : "false")
              << ",\"whpx_problem\":\"" << json_escape_str(p.whpx_problem) << "\""
              << ",\"emulated\":" << (p.emulated ? "true" : "false")
              << ",\"macos_name\":\"" << json_escape_str(p.macos_name) << "\""
              << ",\"download_bytes\":" << p.download_bytes
              << ",\"disk_needed_bytes\":" << p.disk_needed_bytes
              << ",\"free_bytes\":" << p.free_bytes
              << ",\"drive\":\"" << json_escape_str(p.drive) << "\""
              << ",\"drive_kind\":\"" << p.drive_kind << "\""
              << ",\"fast_drive\":\"" << json_escape_str(p.fast_drive) << "\""
              << ",\"fast_drive_kind\":\"" << p.fast_drive_kind << "\""
              << ",\"fast_drive_free\":" << p.fast_drive_free
              << ",\"storage_path\":\"" << json_escape_str(std::string(reinterpret_cast<const char*>(storage_utf8.data()), storage_utf8.size())) << "\""
              << ",\"minutes\":" << p.minutes << "}";
            resp = http_response(200, "OK", o.str());
        } else if (method == "POST" && path == "/api/setup/storage") {
            std::string error;
            if (provisioner.busy() || runtime.status().pid || std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\setup-running"))) {
                error = "Stop setup before changing its storage location.";
            } else {
#ifdef _WIN32
                const auto selected = pick_storage_folder();
#else
                const auto selected = pick_storage_folder(error);   // `error`: no chooser could be shown
#endif
                if (selected.empty()) {
                    resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
#ifdef _WIN32
                } else if (wsm::runtime::select_runtime_storage(wsm_root, std::filesystem::u8path(selected) / "WSM-Runtime", error)) {
#else
                } else if (wsm::runtime::select_runtime_storage(wsm_root, std::filesystem::path(selected) / "LSM-Runtime", error)) {
#endif
                    resp = http_response(200, "OK", "{\"ok\":true}");
                }
            }
            if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "GET" && path == "/api/setup/progress") {
            resp = http_response(200, "OK", provisioner.to_json());
        } else if (method == "POST" && path == "/api/setup/begin") {
            std::string body = extract_http_body(req);
            bool accepted = body.find("\"license_accepted\":true") != std::string::npos;
            std::string err;
            if (provisioner.begin(accepted, err)) resp = http_response(200, "OK", "{\"ok\":true}");
            else resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(err) + "\"}");
        } else if (method == "POST" && path == "/api/setup/repair") {
            // Re-runs macOS's first-boot setup for WSM (account, key, auto-login, sudo) on an
            // installed runtime. Body: "<vm> <ssh port>" (default "wsm-default 2222"); another
            // VM is for testing the step on a copy. Progress: GET /api/setup/progress.
            std::string body = extract_http_body(req), vm_name = "wsm-default";
            int port = 2222;
            {
                std::istringstream in(body);
                std::string v; int p = 0;
                if (in >> v) vm_name = v;
                if (in >> p && p > 0 && p < 65536) port = p;
            }
            bool safe = !vm_name.empty() && vm_name.size() < 40;
            for (char c : vm_name) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) safe = false;
            std::string err = safe ? "" : "Bad runtime name.";
            if (safe && provisioner.repair_first_boot(vm_name, port, err)) resp = http_response(200, "OK", "{\"ok\":true}");
            else resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(err) + "\"}");
        } else if (method == "GET" && path.rfind("/ui/", 0) == 0 &&
                   path.find("..") == std::string::npos && path.find('\\') == std::string::npos &&
                   std::filesystem::is_regular_file(ui_dir + wsm::host_path("\\") + path.substr(4))) {
            // Any file of the UI folder (styles, scripts, images), typed by extension.
            std::string name = path.substr(4);
            std::ifstream f(ui_dir + wsm::host_path("\\") + name, std::ios::binary);
            std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            auto ext = std::filesystem::path(name).extension().string();
            const char* ct = ext == ".css" ? "text/css; charset=utf-8"
                           : ext == ".js" ? "application/javascript; charset=utf-8"
                           : ext == ".png" ? "image/png"
                           : ext == ".svg" ? "image/svg+xml"
                           : ext == ".webp" ? "image/webp" : "application/octet-stream";
            resp = http_response(200, "OK", data, ct);
        } else if (method == "GET" && path == "/ui/setup.js") {
            resp = http_response(200, "OK", read_file_text(ui_dir + wsm::host_path("\\setup.js")), "application/javascript; charset=utf-8");
        } else if (method == "GET" && path == "/api/apps/icon") {
            std::string id = query.rfind("id=", 0) == 0 ? url_decode(query.substr(3)) : "";
            wsm::runtime::AppBundleInfo info;
            std::string png;
            if (!id.empty() && apps.find(id, info)) png = icon_png_cached(wsm_root, info);
            // Apps that ship with macOS have icons before they are added (#141).
            bool safe_id = !id.empty() && id.size() < 200;
            for (char c : id) safe_id &= std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_';
            if (png.empty() && safe_id) png = read_file_text(wsm_root + wsm::host_path("\\runtime\\apps\\icons\\system\\") + id + ".png");
#ifdef _WIN32
            resp = png.empty() ? http_response(404, "Not Found", "", "text/plain")
                               : http_response(200, "OK", png, "image/png");
#else
            // No icon yet (macOS renders them during setup): nothing to show, which the page
            // answers with the app's initials. Not a 404, which every console reports as an error.
            resp = png.empty() ? http_response(204, "No Content", "", "image/png")
                               : http_response(200, "OK", png, "image/png");
#endif
        } else if (method == "POST" && path == "/api/diagnostics/export") {
            std::string out;
            bool ok = export_diagnostics(wsm_root, out);
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") +
                                 ",\"path\":\"" + json_escape_str(out) + "\"}");
        } else if (method == "GET" && path == "/ui/styles.css") {
            resp = http_response(200, "OK", read_file_text(ui_dir + wsm::host_path("\\styles.css")), "text/css; charset=utf-8");
        } else if (method == "GET" && path == "/ui/app.js") {
            resp = http_response(200, "OK", read_file_text(ui_dir + wsm::host_path("\\app.js")), "application/javascript; charset=utf-8");
        } else if (method == "GET" && path == "/api/health") {
            resp = http_response(200, "OK", "{\"status\":\"ok\",\"version\":\"0.1.0\",\"service\":\"wsmd\"}");
        } else if (method == "GET" && path == "/api/share") {
            resp = http_response(200, "OK", std::string("{\"enabled\":") + (share.enabled() ? "true" : "false") +
#ifdef _WIN32
                                 ",\"mac_path\":\"~/Windows\"}");
#else
                                 ",\"mac_path\":\"~/Linux\"}");
#endif
        } else if (method == "POST" && path == "/api/share") {
            // Body "on" / "off": the Windows drives in Mac apps.
            bool on = extract_http_body(req).find("on") != std::string::npos;
            std::error_code rec;
            if (on) std::filesystem::remove(share_off_file, rec);
            else std::ofstream(share_off_file) << "off\n";
            share.set_enabled(on);
            streamer.set_share(share.guest_url(), on);
            resp = http_response(200, "OK", std::string("{\"ok\":true,\"enabled\":") + (on ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/system/storage") {
            // Follow links: the runtime's disk may live on another drive than WSM itself.
            std::string where = wsm_root;
#ifndef _WIN32
            std::error_code sec;
            const auto real = std::filesystem::canonical(wsm_root + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2"), sec);
            if (!sec) where = real.string();
            auto st = probe_storage(where);
            bool slow = st.spinning;   // a USB SSD is fine; a spinning disk is what hurts
            // "drive" is the mount point holding the disk ("/", "/home", "/run/media/me/SSD").
            resp = http_response(200, "OK", "{\"drive\":\"" + json_escape_str(mount_point_of(where)) + "\",\"bus\":\"" + st.bus +
                                 "\",\"spinning\":" + (st.spinning ? "true" : "false") + ",\"slow\":" + (slow ? "true" : "false") + "}");
#else
            HANDLE fh = CreateFileA((wsm_root + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2")).c_str(), 0,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (fh != INVALID_HANDLE_VALUE) {
                char fin[MAX_PATH * 2] = {};
                DWORD fl = GetFinalPathNameByHandleA(fh, fin, sizeof(fin), FILE_NAME_NORMALIZED);
                if (fl > 6 && fl < sizeof(fin)) where = std::string(fin).substr(std::string(fin).rfind("\\?\\", 0) == 0 ? 4 : 0);
                CloseHandle(fh);
            }
            auto st = probe_storage(where);
            bool slow = st.spinning;   // a USB SSD is fine; a spinning disk is what hurts
            resp = http_response(200, "OK", "{\"drive\":\"" + json_escape_str(where.substr(0, 2)) + "\",\"bus\":\"" + st.bus +
                                 "\",\"spinning\":" + (st.spinning ? "true" : "false") + ",\"slow\":" + (slow ? "true" : "false") + "}");
#endif
        } else if (method == "GET" && path == "/api/system") {
            auto rep = wsm::core::probe_host_system(wsm_root);
            resp = http_response(200, "OK", wsm::core::host_report_to_json(rep));
        } else if (method == "GET" && path == "/api/vm/status") {
            auto st = vm.status(guest_bridge.is_connected());
            auto rt = runtime.status();
            std::ostringstream body;
            // Runtime state comes from the single runtime owner (reims-ctl); "ready" additionally
            // requires the in-guest helper to be connected.
            std::string state = wsm::runtime::rt_state_name(rt.state);
            if (rt.state == wsm::runtime::RtState::Running && !streamer.desktop_ready()) state = "waiting_for_guest";
            if (rt.state == wsm::runtime::RtState::Running && streamer.setup_active() && streamer.setup_needs_attention()) state = "setup_attention";
            body << "{\"state\":\"" << state << "\",\"working_set_mb\":" << rt.working_set_mb
                 << ",\"legacy_state\":\"" << vm_state_to_string(st.state)
                 << "\",\"pid\":" << rt.pid
                 << ",\"exit_code\":" << st.last_exit_code
                 << ",\"uptime_ms\":" << st.uptime_ms
                 << ",\"qmp_reachable\":" << (rt.qmp_reachable ? "true" : "false")
                 << ",\"guest_connected\":" << (streamer.watching() ? "true" : "false")
                 << ",\"open_windows\":" << streamer.window_count()
                 << ",\"last_error\":\"" << json_escape_str(st.last_error) << "\""
                 << ",\"qemu_log_tail\":\"" << json_escape_str(vm.read_qemu_log_tail(25)) << "\""
                 << ",\"vcpus\":" << runtime_size().first
                 << ",\"ram_mb\":" << runtime_size().second
                 << ",\"headless\":" << (vm_cfg.headless ? "true" : "false")
                 << ",\"reims_vgpu\":" << (vm_cfg.enable_reims_vgpu ? "true" : "false")
                 << ",\"compositor_gpu\":\"" << json_escape_str(compositor.gpu_adapter_name())
                 << "\",\"audio_device\":\"" << json_escape_str(audio.device_name())
                 << "\"}";
            resp = http_response(200, "OK", body.str());
        } else if (method == "GET" && path == "/api/vm/log") {
            resp = http_response(200, "OK", "{\"log\":\"" + json_escape_str(vm.read_qemu_log_tail(100)) + "\"}");
        } else if (method == "POST" && path == "/api/vm/start") {
            ++foreground_requests;
            std::string start_err;
            uint64_t ms = 0;
            if (runtime.ensure_running(start_err, &ms)) {
                resp = http_response(200, "OK", "{\"ok\":true,\"state\":\"" + std::string(wsm::runtime::rt_state_name(runtime.status().state)) + "\",\"ms\":" + std::to_string(ms) + "}");
            } else {
                resp = http_response(500, "Internal Server Error",
                                     "{\"ok\":false,\"error\":\"" + json_escape_str(start_err) + "\"}");
            }
        } else if (method == "POST" && path == "/api/vm/sleep") {
            // Pause: no CPU use, apps open again in seconds.
            std::string e; bool ok = runtime.pause(e);
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/vm/stop") {
            // A real OS shutdown first: macOS's normal "quit apps" shutdown waits forever on an
            // unsaved-document dialog nobody can see, and then the runtime gets powered off.
            if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
            std::string e; bool ok = runtime.shutdown(e);
            resp = http_response(ok ? 200 : 500, ok ? "OK" : "Internal Server Error", ok ? "{\"ok\":true,\"state\":\"stopped\"}" : "{\"ok\":false,\"error\":\"" + json_escape_str(e) + "\"}");
        } else if (method == "GET" && path == "/api/settings/auto-start") {
            resp = http_response(200, "OK", std::string("{\"enabled\":") + (std::filesystem::exists(auto_start_file) ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/settings/auto-start") {
            const std::string value = extract_http_body(req);
            if (value != "on" && value != "off") resp = http_response(400, "Bad Request", "{\"ok\":false}");
            else {
                const bool enabled = value == "on";
                std::error_code ec;
                if (enabled) { std::filesystem::create_directories(std::filesystem::path(auto_start_file).parent_path(), ec); }
                bool ok = !ec && configure_startup(enabled);
                if (ok && enabled) { std::ofstream f(auto_start_file); ok = static_cast<bool>(f); }
                else if (ok) { std::filesystem::remove(auto_start_file, ec); ok = !ec; }
                if (!ok && enabled) configure_startup(false);
                resp = http_response(ok ? 200 : 500, ok ? "OK" : "Internal Server Error", ok ? "{\"ok\":true}" : "{\"ok\":false}");
            }
        } else if (method == "GET" && path == "/api/settings/ui-scale") {
            resp = http_response(200, "OK", "{\"setting\":\"" + ui_scale_setting() + "\",\"scale\":" +
                                 std::to_string(static_cast<int>(std::lround(compositor.ui_scale() * 100))) +
#ifdef _WIN32
                                 ",\"windows\":" + std::to_string(static_cast<int>(std::lround(GetDpiForSystem() * 100.0 / 96))) + "}");
#else
                                 ",\"windows\":100}");   // "auto" is 100 %: GTK applies the desktop's scale
#endif
        } else if (method == "POST" && path == "/api/settings/ui-scale") {
            std::string value = extract_http_body(req);
            const int pct = std::atoi(value.c_str());
            if (value == "auto" || (pct >= 100 && pct <= 300 && pct % 25 == 0)) {
                std::error_code uec;
                std::filesystem::create_directories(wsm_root + wsm::host_path("\\runtime\\config"), uec);
                std::ofstream(wsm_root + wsm::host_path("\\runtime\\config\\ui-scale")) << (value == "auto" ? "auto" : std::to_string(pct)) << "\n";
                apply_ui_scale();
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false}");
            }
        } else if (method == "GET" && path == "/api/settings/idle-shutdown") {
#ifdef _WIN32
            MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            resp = http_response(200, "OK", std::string("{\"enabled\":") +
                                 (std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\idle-shutdown")) ? "true" : "false") +
                                 ",\"host_mib\":" + std::to_string(ms.ullTotalPhys >> 20) + "}");
#else
            resp = http_response(200, "OK", std::string("{\"enabled\":") +
                                 (std::filesystem::exists(wsm_root + wsm::host_path("\\runtime\\config\\idle-shutdown")) ? "true" : "false") +
                                 ",\"host_mib\":" + std::to_string(meminfo_bytes("MemTotal") >> 20) + "}");
#endif
        } else if (method == "POST" && path == "/api/settings/idle-shutdown") {
            const std::string value = extract_http_body(req);
            std::error_code iec;
            const std::string marker = wsm_root + wsm::host_path("\\runtime\\config\\idle-shutdown");
            if (value == "on") { std::filesystem::create_directories(wsm_root + wsm::host_path("\\runtime\\config"), iec); std::ofstream(marker) << "on\n"; }
            else if (value == "off") std::filesystem::remove(marker, iec);
            resp = value == "on" || value == "off" ? http_response(200, "OK", "{\"ok\":true}") : http_response(400, "Bad Request", "{\"ok\":false}");
        } else if (method == "GET" && path == "/api/settings/resources") {
            int cpus = 4; uint64_t mib = 5120;
            runtime.resources(cpus, mib);
#ifdef _WIN32
            MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            const uint64_t host_mib = ms.ullTotalPhys >> 20;
            const int host_cpus = static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
#else
            const uint64_t host_mib = meminfo_bytes("MemTotal") >> 20;
            const int host_cpus = host_cpu_count();
#endif
            // Leave Windows at least 4 GB (or a third of a small PC's memory); macOS needs 4 GB.
            const uint64_t max_mib = std::max<uint64_t>(4096, std::min<uint64_t>(host_mib - std::max<uint64_t>(4096, host_mib / 3), 65536)) / 1024 * 1024;
            const int max_cpus = std::max(2, std::min(host_cpus, 16));
            resp = http_response(200, "OK", "{\"cpus\":" + std::to_string(cpus) + ",\"memory_mib\":" + std::to_string(mib) +
                                 ",\"host_cpus\":" + std::to_string(host_cpus) + ",\"host_mib\":" + std::to_string(host_mib) +
                                 ",\"max_cpus\":" + std::to_string(max_cpus) + ",\"max_mib\":" + std::to_string(max_mib) +
                                 ",\"running\":" + (runtime.status().pid ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/settings/resources") {
            // Body: "<cpus> <memory MiB>". Checked against this PC; applied at the next start.
            std::istringstream in(extract_http_body(req));
            long long cpus = 0, mib = 0;
            in >> cpus >> mib;
#ifdef _WIN32
            MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            const uint64_t host_mib = ms.ullTotalPhys >> 20;
            const long long host_cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
#else
            const uint64_t host_mib = meminfo_bytes("MemTotal") >> 20;
            const long long host_cpus = host_cpu_count();
#endif
            const long long max_mib = static_cast<long long>(std::max<uint64_t>(4096, std::min<uint64_t>(host_mib - std::max<uint64_t>(4096, host_mib / 3), 65536)));
            std::string res_err;
            if (cpus < 2 || cpus > std::min<long long>(16, std::max<long long>(2, host_cpus))) res_err = "Choose between 2 and " + std::to_string(std::min<long long>(16, std::max<long long>(2, host_cpus))) + " CPU cores.";
            else if (mib < 4096 || mib > max_mib) res_err = "Choose between 4 GB and " + std::to_string(max_mib / 1024) + " GB of memory.";
            if (res_err.empty() && runtime.set_resources(static_cast<int>(cpus), static_cast<uint64_t>(mib / 256 * 256), res_err)) {
                const bool running = runtime.status().pid != 0;
                resp = http_response(200, "OK", std::string("{\"ok\":true,\"restart_needed\":") + (running ? "true" : "false") + "}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(res_err) + "\"}");
            }
        } else if (method == "GET" && path == "/api/update/status") {
            resp = http_response(200, "OK", updater.state_json());
        } else if (method == "POST" && path == "/api/update/check") {
            updater.check_async();
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "POST" && path == "/api/update/auto") {
            const std::string value = extract_http_body(req);
            if (value != "on" && value != "off") resp = http_response(400, "Bad Request", "{\"ok\":false}");
            else { updater.set_automatic(value == "on"); resp = http_response(200, "OK", "{\"ok\":true}"); }
        } else if (method == "POST" && path == "/api/update/install") {
            // The installer replaces WSM's programs only while macOS is stopped: shut it down
            // the same way Settings > Shut down does, then hand over to the installer.
            std::string upd_err;
            if (provisioner.busy() || installer.busy()) upd_err = "Wait until setup or the app installation has finished.";
#ifdef _WIN32
            if (upd_err.empty() && runtime.status().pid) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                if (!runtime.shutdown(upd_err) && upd_err.empty()) upd_err = "macOS didn't shut down.";
            }
#endif
            // Linux: nothing is installed from here (the person runs the installer), so macOS stays up.
#ifdef _WIN32
            if (upd_err.empty() && updater.install(upd_err)) resp = http_response(200, "OK", "{\"ok\":true}");
#else
            // Linux: the release page opened; `upd_err` holds the next steps for the page.
            if (upd_err.empty() && updater.install(upd_err))
                resp = http_response(200, "OK", "{\"ok\":true,\"hint\":\"" + json_escape_str(upd_err) + "\"}");
#endif
            else resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(upd_err) + "\"}");
        } else if (method == "POST" && path == "/api/vm/compact") {
            // Settings > Free up space: done the next time no Mac app is open for a few minutes.
            std::ofstream(wsm_root + wsm::host_path("\\runtime\\config\\compact-pending")) << "asked\n";
            resp = http_response(200, "OK", "{\"ok\":true,\"scheduled\":true}");
        } else if (method == "GET" && path == "/api/vm/cmdline") {
            std::string cmd = vm.build_qemu_command(vm_cfg);
            std::string escaped;
            for (char c : cmd) {
                if (c == '\\') escaped += "\\\\";
                else if (c == '"') escaped += "\\\"";
                else escaped.push_back(c);
            }
            resp = http_response(200, "OK", "{\"cmdline\":\"" + escaped + "\"}");
        } else if (method == "POST" && path == "/api/compositor/test-window") {
            wsm::proto::WindowDescriptor desc{};
            desc.window_id = 9001;
#ifdef _WIN32
            desc.pid = GetCurrentProcessId();
#else
            desc.pid = static_cast<uint32_t>(getpid());
#endif
            desc.bounds = {160, 140, 560, 340};
            desc.visible = 1;
            compositor.create_or_update_window(desc, "WSM Hardware Surface (RTX 3060 Ti)");
            wsm::sleep_ms(120);
            std::vector<uint8_t> px(560u * 340u * 4u, 255);
            for (uint32_t y = 0; y < 340; ++y) {
                for (uint32_t x = 0; x < 560; ++x) {
                    size_t i = (y * 560u + x) * 4u;
                    px[i + 0] = static_cast<uint8_t>(40 + (x * 160) / 560);
                    px[i + 1] = static_cast<uint8_t>(32 + (y * 140) / 340);
                    px[i + 2] = 28;
                    px[i + 3] = 255;
                }
            }
            bool ok = compositor.present_bgra_frame(9001, 560, 340, 560 * 4, px.data());
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/compositor/close-test") {
            compositor.destroy_window(9001);
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/provision/status") {
            resp = http_response(200, "OK", provision.to_json());
        } else if (method == "POST" && path == "/api/provision/start") {
            // Retired: it made a runtime without WSM's setup (no account, no auto-login, no SSH).
            // Setup is POST /api/setup/begin (the wizard), repairs POST /api/setup/repair.
            resp = http_response(410, "Gone", "{\"ok\":false,\"error\":\"Use /api/setup/begin.\"}");
        } else if (method == "POST" && path == "/api/provision/delete") {
#ifndef _WIN32
            // The same steps without PowerShell. Only this installation's QEMU is stopped (its QMP
            // socket, then its pid if it is still a QEMU), never every QEMU on the PC by name.
            const std::string vm_dir = wsm_root + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default");
            bool ok = provision.start_command([&runtime, wsm_root, vm_dir](ProvisionState& ps) {
                if (const uint32_t pid = runtime.status().pid) {
                    std::string reply;
                    wsm::core::QmpUnixClient(runtime.qmp_socket()).execute("{\"execute\":\"quit\"}", reply, 3000);
                    for (int i = 0; i < 20 && runtime.status().pid; ++i) wsm::sleep_ms(250);
                    std::error_code xec;
                    const auto exe = std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", xec);
                    if (!xec && exe.filename().string().rfind("qemu-system", 0) == 0) ::kill(static_cast<pid_t>(pid), SIGKILL);
                }
                wsm::sleep_ms(400);
                if (ps.cancel_requested()) return 1;
                wsm::core::SpawnOptions options;
                options.cwd = wsm_root + wsm::host_path("\\runtime");
                options.env = {{"XDG_DATA_HOME", wsm_root + wsm::host_path("\\runtime")},
                               {"XDG_CACHE_HOME", wsm_root + wsm::host_path("\\cache")}};
                ps.run({wsm_root + wsm::host_path("\\cache\\cargo\\bin\\reims-ctl.exe"), "delete", "wsm-default", "--yes"}, options);
                if (ps.cancel_requested()) return 1;
                std::error_code rec;
                std::filesystem::remove_all(vm_dir, rec);
                if (rec) { ps.append_log("Couldn't remove " + vm_dir + ": " + rec.message()); return 1; }
                ps.append_log("Deleted wsm-default cleanly (cached installers preserved).");
                return 0;
            }, "Stopping QEMU and removing wsm-default via reims-ctl delete...");
#else
            std::string cmd =
                "powershell.exe -NoProfile -Command \""
                "$env:XDG_DATA_HOME='" + wsm_root + wsm::host_path("\\runtime'; $env:XDG_CACHE_HOME='") + wsm_root + wsm::host_path("\\cache'; ")
                "Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue; "
                "Start-Sleep -Milliseconds 400; "
                "& '" + wsm_root + wsm::host_path("\\cache\\cargo\\bin\\reims-ctl.exe' delete wsm-default --yes 2>&1; ")
                "$vmDir='" + wsm_root + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default'; ")
                "if (Test-Path $vmDir) { Remove-Item -Recurse -Force $vmDir }; "
                "Write-Host 'Deleted wsm-default cleanly (cached installers preserved).'\"";
            bool ok = provision.start_command(cmd, "Stopping QEMU and removing wsm-default via reims-ctl delete...");
#endif
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/setup/frame") {
            wsm::core::QmpUnixClient qmp;
            std::string ppm_path = wsm::core::resolve_wsm_root() + wsm::host_path("\\cache\\tmp\\wsm_setup_frame.ppm");
            std::string qerr;
            std::vector<uint8_t> bmp;
            if (qmp.capture_screendump_ppm(ppm_path, qerr) && wsm::core::ppm_file_to_bmp_bytes(ppm_path, bmp)) {
                std::string body(reinterpret_cast<const char*>(bmp.data()), bmp.size());
                resp = http_response(200, "OK", body, "image/bmp");
            } else {
                resp = http_response(503, "Service Unavailable", "{\"error\":\"" + json_escape_str(qerr) + "\"}");
            }
        } else if (method == "POST" && path == "/api/setup/click") {
            std::string body = extract_http_body(req);
            int x = 0, y = 0;
            auto comma = body.find(',');
            if (comma != std::string::npos) {
                x = std::atoi(body.substr(0, comma).c_str());
                y = std::atoi(body.substr(comma + 1).c_str());
            }
            wsm::core::QmpUnixClient qmp;
            bool ok = qmp.send_mouse_click(x, y, "left");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/setup/key") {
            std::string qcode = extract_http_body(req);
            wsm::core::QmpUnixClient qmp;
            bool ok = !qcode.empty() && qmp.send_key_qcode(qcode);
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/setup/telemetry") {
            uint64_t disk_bytes = 0;
            std::error_code ec;
            auto disk_p = std::filesystem::path(wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2"));
            if (std::filesystem::exists(disk_p, ec)) disk_bytes = std::filesystem::file_size(disk_p, ec);
            bool has_template = std::filesystem::exists(wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\templates\\macos-base.qcow2"), ec);
#ifdef _WIN32
            MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
#endif
            std::ostringstream oss;
            oss << "{\"disk_mb\":" << (disk_bytes / (1024ULL * 1024ULL))
#ifdef _WIN32
                << ",\"host_free_ram_mb\":" << (ms.ullAvailPhys / (1024ULL * 1024ULL))
#else
                << ",\"host_free_ram_mb\":" << (meminfo_bytes("MemAvailable") / (1024ULL * 1024ULL))
#endif
                << ",\"has_template\":" << (has_template ? "true" : "false") << "}";
            resp = http_response(200, "OK", oss.str());
        } else if (method == "POST" && path == "/api/template/save") {
            std::filesystem::create_directories(wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\templates"));
#ifndef _WIN32
            // Copy-Item's two copies, in C++.
            const std::string vm_dir = wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default");
            const std::string templates = wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\templates");
            bool ok = provision.start_command([vm_dir, templates](ProvisionState& ps) {
                const std::pair<const char*, const char*> copies[] = {{"disk.qcow2", "macos-base.qcow2"}, {"OVMF_VARS.fd", "OVMF_VARS.fd"}};
                for (const auto& [from, to] : copies) {
                    if (ps.cancel_requested()) return 1;
                    std::error_code cec;
                    std::filesystem::copy_file(std::filesystem::path(vm_dir) / from, std::filesystem::path(templates) / to,
                                               std::filesystem::copy_options::overwrite_existing, cec);
                    if (cec) { ps.append_log(std::string("Couldn't copy ") + from + ": " + cec.message()); return 1; }
                }
                ps.append_log("Reusable runtime template saved to " + templates);
                return 0;
            }, "Saving reusable macOS runtime template to " + wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\templates..."));
#else
            std::string cmd = "powershell.exe -NoProfile -Command \"Copy-Item '" + wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2' '") + wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\templates\\macos-base.qcow2' -Force; Copy-Item '") + wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\reims-ctl\\vms\\wsm-default\\OVMF_VARS.fd' '") + wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\templates\\OVMF_VARS.fd' -Force; Write-Host 'Reusable runtime template saved to ") + wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\templates'\"");
            bool ok = provision.start_command(cmd, "Saving reusable macOS runtime template to " + wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\templates..."));
#endif
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/provision/stop") {
            provision.cancel();
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "POST" && path == "/api/provision/deploy-agent") {
            std::string user = extract_http_body(req);
            if (user.empty()) user = "user";
#ifdef _WIN32
            std::string cmd = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + wsm::core::resolve_wsm_root() + wsm::host_path("\\scripts\\provision-guest.ps1\" -DeployAgent -GuestUser \"") + user + "\"";
            bool ok = provision.start_command(cmd, "Deploying WSM Guest Agent over SSH...");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
#else
            // provision-guest.ps1 is a Windows-only developer script (the old guest agent, which
            // nothing uses now: windows and input go through the streamer over SSH).
            resp = http_response(501, "Not Implemented",
                                 "{\"ok\":false,\"error\":\"Deploying the old guest agent is not available on Linux.\"}");
#endif
        } else if (method == "POST" && path == "/api/fs/open") {
            // Finder at the Windows drives inside macOS (~/Windows/C, ~/Windows/D ...).
            std::string start_err;
            if (!share.enabled()) {
#ifdef _WIN32
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Turn on Windows drives in macOS first.\"}");
#else
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Turn on Linux files in macOS first.\"}");
#endif
            } else if (!runtime.ensure_running(start_err)) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(start_err) + "\"}");
            } else {
                std::thread([&streamer] {
                    for (int i = 0; i < 60 && !streamer.watching(); ++i) wsm::sleep_ms(1000);
                    if (streamer.watching()) streamer.reveal_windows_drives();
                }).detach();
                resp = http_response(200, "OK", "{\"ok\":true}");
            }
        } else if (method == "POST" && path == "/api/dialog/pick-app") {
#ifdef _WIN32
            std::string picked = pick_macos_file_dialog();
#else
            std::string pick_err;
            std::string picked = pick_macos_file_dialog(pick_err);
#endif
            if (picked.empty()) {
                resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
            } else {
                resp = http_response(200, "OK", "{\"ok\":true,\"path\":\"" + json_escape_str(picked) + "\"}");
            }
#ifndef _WIN32
            if (!pick_err.empty()) resp = http_response(200, "OK", "{\"ok\":false,\"error\":\"" + json_escape_str(pick_err) + "\"}");
#endif
        } else if (method == "GET" && path == "/api/apps") {
            resp = http_response(200, "OK", apps.to_json());
        } else if (method == "POST" && path == "/api/apps/import") {
            std::string app_path = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            std::string imp_err;
            if (apps.register_app(app_path, info, imp_err)) {
                std::string ico_out = wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\apps\\icons\\") + info.id + ".ico";
                if (!info.icon_path.empty()) wsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
                std::string lnk;
                wsm::runtime::create_app_start_menu_shortcut(info.name, info.id, ico_out, lnk);
                resp = http_response(200, "OK", "{\"ok\":true,\"id\":\"" + json_escape_str(info.id) + "\",\"name\":\"" + json_escape_str(info.name) + "\"}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(imp_err) + "\"}");
            }
        } else if (method == "POST" && path == "/api/apps/launch") {
            ++foreground_requests;
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            if (!apps.find(app_id, info)) {
                resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"App not found\"}");
            } else {
                std::string start_err;
                // Opens the app inside the runtime; its windows then appear on the Windows desktop.
                // A paused runtime resumes instantly; a cold one boots, and the open is retried
                // in the background so this request returns at once.
                auto t0 = wsm::tick_ms();
                const bool was_running = runtime.status().state == wsm::runtime::RtState::Running;
                runtime.ensure_running(start_err);
                // Reconnect the window watcher only after a resume/boot. Doing it on every launch
                // dropped and re-created every open window (flicker) and slowed the launch.
                if (!was_running || !streamer.watching()) streamer.kick();
                std::string launch_err;
                bool sent = streamer.launch_app(info.id, launch_err);
                if (!sent) {
                    std::string id = info.id;
                    std::thread([&streamer, id] {
                        std::string e;
                        for (int i = 0; i < 60 && !streamer.launch_app(id, e); ++i) wsm::sleep_ms(3000);
                    }).detach();
                }
                // Xcode with the default 5 GB: macOS runs out of memory while it indexes or builds
                // and Xcode quits. Point at Settings > Resources.
                std::string hint;
                if (info.id == "com.apple.dt.Xcode") {
                    int cpus = 4; uint64_t mib = 5120;
                    runtime.resources(cpus, mib);
                    if (mib < 8192) hint = ",\"hint\":\"Xcode works best with at least 8 GB of memory for macOS. You can change this in Settings > Resources.\"";
                }
                resp = http_response(200, "OK",
                                     std::string("{\"ok\":true") + hint + ",\"dispatched\":" + (sent ? "true" : "false") +
                                     ",\"ms\":" + std::to_string(wsm::tick_ms() - t0) +
                                     ",\"runtime_state\":\"" + std::string(wsm::runtime::rt_state_name(runtime.status().state)) + "\"}");
            }
        } else if (method == "POST" && path == "/api/apps/check") {
            // The app was opened but no window came (#155): why, in words the user can act on.
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            if (!apps.find(app_id, info)) {
                resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"App not found\"}");
            } else {
                const std::string r = streamer.check_app(info.bundle_path);
                const std::string reason = r.substr(0, r.find(' '));
                const std::string detail = r.find(' ') == std::string::npos ? "" : r.substr(r.find(' ') + 1);
                std::string msg;
                if (reason == "running") msg = detail == "menu-bar" ? info.name + " is running in the macOS menu bar (it has no window)." : "";
                else if (reason == "arm64") msg = info.name + " is built only for Apple silicon Macs and can't run in " + kBrand + "'s macOS.";
                else if (reason == "needs-macos") msg = info.name + " needs a newer macOS (" + detail.substr(0, detail.find(' ')) + ") than " + kBrand + "'s runtime has.";
                else if (reason == "crashed") msg = info.name + " quit while starting (" + detail + "). It may need hardware or a macOS feature " + kBrand + "'s runtime doesn't have.";
                else if (reason == "damaged") msg = info.name + " looks damaged (" + detail + "). Try adding it again from a fresh download.";
                else if (reason == "missing") msg = info.name + " is no longer installed in macOS. Add it again.";
                else if (reason == "unknown") msg = info.name + " didn't open a window. It may still be starting; try opening it again.";
                resp = http_response(200, "OK", "{\"ok\":true,\"reason\":\"" + json_escape_str(reason) + "\",\"message\":\"" + json_escape_str(msg) + "\"}");
            }
        } else if (method == "POST" && path == "/api/apps/remove") {
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo gone;
            if (apps.find(app_id, gone)) {
                wsm::runtime::remove_app_shortcuts(gone.name, gone.id);
                // Remove the app from the runtime too (only bundles WSM installed in /Applications).
                // Apps that ship with macOS (Safari, …) are only taken off the library.
                if (gone.id.rfind("com.apple.", 0) != 0 &&
                    gone.bundle_path.rfind("/Applications/", 0) == 0 && gone.bundle_path.find("..") == std::string::npos &&
                    gone.bundle_path.size() > 18 && gone.bundle_path.find('\'') == std::string::npos) {
                    std::string b = gone.bundle_path;
                    std::thread([&streamer, b] {
                        streamer.quick("pkill -f '" + b + "/Contents/MacOS/'; sudo rm -rf '" + b + "'", nullptr, 60000);
                    }).detach();
                }
                std::error_code rec;
                std::filesystem::remove(wsm_root + wsm::host_path("\\runtime\\apps\\icons\\") + gone.id + ".ico", rec);
                std::filesystem::remove(wsm_root + wsm::host_path("\\runtime\\apps\\icons\\") + gone.id + ".png", rec);
            }
            bool removed = apps.remove_app(app_id);
            // Taken off on purpose: the app sync mustn't bring it back (Apple's apps stay in macOS;
            // others until their removal there has finished).
            if (removed) std::ofstream(wsm_root + wsm::host_path("\\runtime\\config\\hidden-apps.txt"), std::ios::app) << app_id << "\n";
            resp = http_response(200, "OK", std::string("{\"ok\":") + (removed ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/apps/install") {
            std::string file = extract_http_body(req);
            uint64_t job = installer.start(file, true);
            resp = http_response(job ? 200 : 409, job ? "OK" : "Conflict",
                                 job ? "{\"ok\":true,\"job\":" + std::to_string(job) + "}"
                                     : std::string("{\"ok\":false,\"error\":\"Another app is being installed. Try again when it finishes.\"}"));
        } else if (method == "POST" && path == "/api/apps/add-builtin") {
            // Body: path of an app that ships with macOS, e.g. /Applications/Safari.app.
            std::string app = extract_http_body(req);
            while (!app.empty() && (app.back() == '\r' || app.back() == '\n' || app.back() == ' ')) app.pop_back();
            uint64_t job = installer.start_builtin(app, true);
            resp = http_response(job ? 200 : 409, job ? "OK" : "Conflict",
                                 job ? "{\"ok\":true,\"job\":" + std::to_string(job) + "}"
                                     : std::string("{\"ok\":false,\"error\":\"" + kBrand + " is busy adding another app. Try again when it finishes.\"}"));
        } else if (method == "GET" && path == "/api/apps/install/status") {
            resp = http_response(200, "OK", installer.status_json());
        } else if (method == "GET" && path == "/api/stream/status") {
            resp = http_response(200, "OK", std::string("{\"watching\":") + (streamer.watching() ? "true" : "false") +
                                 ",\"launching\":" + (streamer.launching() ? "true" : "false") +
                                 ",\"setup_active\":" + (streamer.setup_active() ? "true" : "false") +
                                 ",\"setup_needs_attention\":" + (streamer.setup_needs_attention() ? "true" : "false") +
                                 ",\"windows\":" + std::to_string(streamer.window_count()) +
                                 ",\"frames\":" + std::to_string(streamer.frames_presented()) +
                                 ",\"transport\":\"" + (streamer.vnc_live() ? "vnc" : "screendump") + "\"}");
        } else if (method == "GET" && path == "/api/stream/latency") {
            resp = http_response(200, "OK", streamer.latency_json());
        } else if (method == "POST" && path == "/api/stream/key") {
            // Diagnostics: body = QEMU qcode ("a", "ret"); pressed through the same path as a real key.
            streamer.debug_key(extract_http_body(req));
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/stream/windows") {
            resp = http_response(200, "OK", streamer.debug_json());
        } else if (method == "POST" && path == "/api/stream/dump") {
            // Body: runtime window id. Saves the frame last presented for it (diagnostics).
            std::string body = extract_http_body(req);
            std::string out = wsm_root + wsm::host_path("\\cache\\tmp\\frame-") + std::to_string(std::strtoul(body.c_str(), nullptr, 10)) + ".bmp";
            bool ok = streamer.debug_dump_frame(static_cast<uint32_t>(std::strtoul(body.c_str(), nullptr, 10)), out);
            resp = http_response(ok ? 200 : 404, ok ? "OK" : "Not Found", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/windows") {
            auto wins = compositor.list_windows();
            std::ostringstream body;
            body << "[";
            for (size_t i = 0; i < wins.size(); ++i) {
                body << "{\"id\":" << wins[i].window_id
                     << ",\"pid\":" << wins[i].pid
                     << ",\"title\":\"" << wins[i].title << "\""
                     << ",\"width\":" << wins[i].width
                     << ",\"height\":" << wins[i].height
                     << ",\"frames\":" << wins[i].frames_presented << "}"
                     << (i + 1 < wins.size() ? "," : "");
            }
            body << "]";
            resp = http_response(200, "OK", body.str());
        } else {
            resp = http_response(404, "Not Found", "{\"error\":\"not_found\"}");
        }

        send(client, resp.c_str(), static_cast<int>(resp.size()), 0);
        closesocket(client);
    }

    closesocket(listen_sock);
    guest_bridge.stop();
    audio.shutdown();
    clipboard.stop();
#ifndef _WIN32
    tray.stop();   // the indicator lives on the compositor's GTK thread: remove it while that runs
#endif
    compositor.stop();
#ifdef _WIN32
    WSACleanup();
#else
    // Like Quit: background workers still hold references to main's objects (and the updater or
    // an install may be mid-download), so end as one process instead of running destructors.
    std::cout << "[wsmd] Stopped" << std::endl;
    std::fflush(nullptr);
    std::_Exit(0);
#endif
    return 0;
}
