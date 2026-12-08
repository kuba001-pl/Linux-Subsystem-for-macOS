#include "wsm/runtime_storage.hpp"
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <filesystem>
#include <fstream>
#include <iostream>

int main() {
    namespace fs = std::filesystem;
    const auto parent = fs::current_path();
#ifdef _WIN32
    const auto base = parent / ("wsm-storage-test-" + std::to_string(GetCurrentProcessId()));
#else
    const auto base = parent / ("wsm-storage-test-" + std::to_string(getpid()));
#endif
    const auto root = base / "app", target = base / "data with spaces";
    fs::create_directories(root);
    std::string error;
    if (!wsm::runtime::select_runtime_storage(root, target, error)) {
        std::cerr << error << '\n'; return 1;
    }
    const auto vms = root / "runtime/reims-ctl/vms";
    std::ofstream(vms / "disk-test.txt") << "preserve";
    std::ofstream(root / "runtime/reims-ctl/installers/download-test.txt") << "download";
    std::ofstream(root / "cache/tmp/temporary-test.txt") << "temporary";
    if (!fs::exists(target / "vms/disk-test.txt") || !fs::exists(target / "installers/download-test.txt") ||
        !fs::exists(target / "tmp/temporary-test.txt") || wsm::runtime::runtime_storage_path(root) != target) return 2;
    if (wsm::runtime::select_runtime_storage(root, base / "other", error)) return 3;
    if (!fs::exists(target / "vms/disk-test.txt")) return 4;
    const auto other_root = base / "existing-app";
    fs::create_directories(other_root / "runtime/reims-ctl/vms");
    std::ofstream(other_root / "runtime/reims-ctl/vms/existing.qcow2") << "untouched";
    if (wsm::runtime::select_runtime_storage(other_root, base / "refused", error)) return 5;
    if (!fs::exists(other_root / "runtime/reims-ctl/vms/existing.qcow2")) return 6;
    if (wsm::runtime::select_runtime_storage(base / "unsafe", base / "unsafe/cache/tmp/child", error)) return 7;
    // Exercise a genuinely different volume, rather than only two folders on the same drive.
#ifdef _WIN32
    for (auto drive : {"D:\\", "E:\\"}) {
        std::error_code ec;
        if (!fs::exists(drive, ec) || fs::space(drive, ec).available < 59700000000ull || ec || fs::path(drive).root_name() == parent.root_name()) continue;
        const auto external = fs::path(drive) / ("WSM-Storage-Test-" + std::to_string(GetCurrentProcessId()));
        if (fs::exists(external)) return 10;
        const auto cross_root = base / "cross-volume";
        if (!wsm::runtime::select_runtime_storage(cross_root, external, error)) { std::cerr << error; return 11; }
        std::ofstream(cross_root / "runtime/reims-ctl/vms/cross-volume.txt") << "cross-volume";
        if (!fs::exists(external / "vms/cross-volume.txt")) return 12;
        for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"})
            if (!RemoveDirectoryW((cross_root / suffix).c_str())) return 13;
        if (external.parent_path() != fs::path(drive) || external.filename().string().rfind("WSM-Storage-Test-", 0) != 0) return 14;
        fs::remove_all(external);
        break;
    }
    // Delete the test junctions themselves before recursively cleaning this verified unique test directory.
    for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"})
        if (!RemoveDirectoryW((root / suffix).c_str())) return 8;
#else
    // Another file system (a /tmp or /var/tmp mount) when there is one with room for a runtime.
    auto device = [](const fs::path& p) { struct stat st{}; return ::stat(p.c_str(), &st) == 0 ? st.st_dev : dev_t{}; };
    auto remove_links = [](const fs::path& r) {
        for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"}) {
            std::error_code ec;
            if (!fs::is_symlink(r / suffix, ec) || !fs::remove(r / suffix, ec)) return false;
        }
        return true;
    };
    for (auto volume : {"/var/tmp", "/tmp"}) {
        std::error_code ec;
        if (!fs::is_directory(volume, ec) || device(volume) == device(parent) || ::access(volume, W_OK) != 0 ||
            fs::space(volume, ec).available < 59700000000ull || ec) continue;
        const auto external = fs::path(volume) / ("WSM-Storage-Test-" + std::to_string(getpid()));
        if (fs::exists(external)) return 10;
        const auto cross_root = base / "cross-volume";
        if (!wsm::runtime::select_runtime_storage(cross_root, external, error)) { std::cerr << error; return 11; }
        std::ofstream(cross_root / "runtime/reims-ctl/vms/cross-volume.txt") << "cross-volume";
        if (!fs::exists(external / "vms/cross-volume.txt")) return 12;
        if (!remove_links(cross_root)) return 13;
        if (external.parent_path() != fs::path(volume) || external.filename().string().rfind("WSM-Storage-Test-", 0) != 0) return 14;
        fs::remove_all(external);
        break;
    }
    // Delete the test links themselves (never their targets) before cleaning this unique test directory.
    if (!remove_links(root)) return 8;
#endif
    if (base.parent_path() != parent || base.filename().string().rfind("wsm-storage-test-", 0) != 0) return 9;
    fs::remove_all(base);
    std::cout << "PASS: VM, installer and temporary files redirected; existing runtime and unsafe targets protected\n";
}
