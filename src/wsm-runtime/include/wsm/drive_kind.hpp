#pragma once
// What kind of drive a Windows volume sits on, for the setup wizard's speed advice. macOS's
// install (and later every app launch) is thousands of small reads and writes: on a USB stick or
// a hard disk the 92 % step took 80 minutes instead of about 25 on NVMe (D: test, 2026-12-05).
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>

#include <cstdint>
#include <string>

namespace wsm::runtime {

// "nvme", "ssd", "hdd", "usb" or "" (unknown). drive: "C:" (or a path starting with it).
inline std::string drive_kind(const std::string& drive) {
    if (drive.size() < 2 || drive[1] != ':') return {};
    const std::string device = std::string("\\\\.\\") + drive.substr(0, 2);
    // No access rights needed for storage property queries (works without admin).
    HANDLE h = CreateFileA(device.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string kind;
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageDeviceProperty;
    q.QueryType = PropertyStandardQuery;
    alignas(8) unsigned char buf[1024] = {};
    DWORD got = 0;
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf, sizeof(buf), &got, nullptr) &&
        got >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        const auto* d = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(buf);
        if (d->BusType == BusTypeUsb || d->BusType == BusTypeSd || d->BusType == BusTypeMmc) kind = "usb";
        else if (d->BusType == BusTypeNvme) kind = "nvme";
    }
    if (kind.empty()) {
        q.PropertyId = StorageDeviceSeekPenaltyProperty;
        DEVICE_SEEK_PENALTY_DESCRIPTOR seek{};
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &seek, sizeof(seek), &got, nullptr) &&
            got >= sizeof(seek))
            kind = seek.IncursSeekPenalty ? "hdd" : "ssd";
    }
    CloseHandle(h);
    return kind;
}

inline bool drive_kind_is_fast(const std::string& kind) { return kind == "nvme" || kind == "ssd"; }

// The fastest other fixed drive with at least `needed` bytes free ("" if none): NVMe before
// SATA SSD, then the most free space.
inline std::string faster_drive_with_space(const std::string& current, uint64_t needed, std::string* kind_out = nullptr,
                                           uint64_t* free_out = nullptr) {
    std::string best, best_kind;
    uint64_t best_free = 0;
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        const std::string drive = std::string(1, static_cast<char>('A' + i)) + ":";
        if (current.size() >= 2 && (current[0] & ~0x20) == drive[0]) continue;
        if (GetDriveTypeA((drive + "\\").c_str()) != DRIVE_FIXED) continue;
        ULARGE_INTEGER free_bytes{};
        if (!GetDiskFreeSpaceExA((drive + "\\").c_str(), &free_bytes, nullptr, nullptr) || free_bytes.QuadPart < needed) continue;
        const std::string kind = drive_kind(drive);
        if (!drive_kind_is_fast(kind)) continue;
        const bool better = best.empty() || (kind == "nvme" && best_kind != "nvme") ||
                            (kind == best_kind && free_bytes.QuadPart > best_free);
        if (better) { best = drive; best_kind = kind; best_free = free_bytes.QuadPart; }
    }
    if (kind_out) *kind_out = best_kind;
    if (free_out) *free_out = best_free;
    return best;
}

}  // namespace wsm::runtime
#else
// Linux: a "drive" is the filesystem holding a path; its kind comes from the block device in sysfs.
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

namespace wsm::runtime {

// "nvme", "ssd", "hdd", "usb" or "" (unknown: network, tmpfs, device mapper we can't see through).
inline std::string drive_kind(const std::string& path) {
    namespace fs = std::filesystem;
    struct stat st{};
    fs::path p = path.empty() ? fs::path("/") : fs::path(path);
    std::error_code ec;
    while (!p.empty() && !fs::exists(p, ec) && p.has_parent_path() && p != p.parent_path()) p = p.parent_path();
    if (::stat(p.c_str(), &st) != 0) return {};
    const std::string id = std::to_string(major(st.st_dev)) + ":" + std::to_string(minor(st.st_dev));
    fs::path dev = fs::canonical("/sys/dev/block/" + id, ec);
    if (ec) {
        // btrfs (and other volume managers) give files a virtual device: take the block device
        // the mount comes from instead (the longest mount point holding the path).
        std::ifstream mounts("/proc/self/mounts");
        std::string best_target, best_source;
        const std::string target_of = fs::absolute(p, ec).string();
        for (std::string line; std::getline(mounts, line);) {
            std::istringstream fields(line);
            std::string source, target;
            if (!(fields >> source >> target) || source.rfind("/dev/", 0) != 0) continue;
            const bool holds = target == "/" || target_of == target || target_of.rfind(target + "/", 0) == 0;
            if (holds && target.size() >= best_target.size()) { best_target = target; best_source = source; }
        }
        if (best_source.empty()) return {};
        dev = fs::canonical("/sys/class/block" / fs::canonical(best_source, ec).filename(), ec);
        if (ec) return {};
    }
    if (fs::exists(dev / "partition", ec)) dev = dev.parent_path();   // the disk, not the partition
    const std::string where = dev.string();
    if (where.find("/usb") != std::string::npos || where.find("/mmc") != std::string::npos) return "usb";
    if (dev.filename().string().rfind("nvme", 0) == 0) return "nvme";
    std::ifstream rot(dev / "queue" / "rotational");
    int rotational = -1;
    if (!(rot >> rotational)) return {};
    return rotational ? "hdd" : "ssd";
}

inline bool drive_kind_is_fast(const std::string& kind) { return kind == "nvme" || kind == "ssd"; }

// The fastest other local filesystem (its mount point) with at least `needed` bytes free that
// the user can write to ("" if none): NVMe before SATA SSD, then the most free space.
inline std::string faster_drive_with_space(const std::string& current, uint64_t needed, std::string* kind_out = nullptr,
                                           uint64_t* free_out = nullptr) {
    std::string best, best_kind;
    uint64_t best_free = 0;
    struct stat cur{};
    const bool have_cur = ::stat(current.c_str(), &cur) == 0;
    std::set<dev_t> seen;
    std::ifstream mounts("/proc/self/mounts");
    for (std::string line; std::getline(mounts, line);) {
        std::istringstream fields(line);
        std::string source, target;
        if (!(fields >> source >> target) || source.rfind("/dev/", 0) != 0) continue;
        for (size_t at; (at = target.find("\\040")) != std::string::npos;) target.replace(at, 4, " ");
        struct stat st{};
        if (::stat(target.c_str(), &st) != 0 || (have_cur && st.st_dev == cur.st_dev) || !seen.insert(st.st_dev).second) continue;
        if (::access(target.c_str(), W_OK) != 0) continue;
        struct statvfs vfs{};
        if (::statvfs(target.c_str(), &vfs) != 0) continue;
        const uint64_t free_bytes = static_cast<uint64_t>(vfs.f_bavail) * vfs.f_frsize;
        if (free_bytes < needed) continue;
        const std::string kind = drive_kind(target);
        if (!drive_kind_is_fast(kind)) continue;
        const bool better = best.empty() || (kind == "nvme" && best_kind != "nvme") ||
                            (kind == best_kind && free_bytes > best_free);
        if (better) { best = target; best_kind = kind; best_free = free_bytes; }
    }
    if (kind_out) *kind_out = best_kind;
    if (free_out) *free_out = best_free;
    return best;
}

}  // namespace wsm::runtime
#endif
