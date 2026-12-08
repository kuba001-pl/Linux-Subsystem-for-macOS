#include "wsm/runtime_storage.hpp"
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#endif
#include <fstream>
#include <vector>
#include <cstring>
#include <algorithm>
#include <cwctype>

namespace wsm::runtime {
namespace fs = std::filesystem;
namespace {
#ifdef _WIN32
bool junction(const fs::path& link, const fs::path& target) {
    const std::wstring substitute = L"\\??\\" + fs::absolute(target).wstring();
    const std::wstring print = fs::absolute(target).wstring();
    const size_t substitute_bytes = substitute.size() * sizeof(wchar_t);
    const size_t print_bytes = print.size() * sizeof(wchar_t);
    const size_t path_bytes = substitute_bytes + print_bytes + 4;
    if (path_bytes + 16 > MAXIMUM_REPARSE_DATA_BUFFER_SIZE) return false;
    std::vector<unsigned char> buffer(16 + path_bytes, 0);
    const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    const WORD fields[] = {static_cast<WORD>(8 + path_bytes), 0, 0,
        static_cast<WORD>(substitute_bytes), static_cast<WORD>(substitute_bytes + 2),
        static_cast<WORD>(print_bytes)};
    std::memcpy(buffer.data(), &tag, 4);
    std::memcpy(buffer.data() + 4, fields, sizeof(fields));
    std::memcpy(buffer.data() + 16, substitute.c_str(), substitute_bytes + 2);
    std::memcpy(buffer.data() + 18 + substitute_bytes, print.c_str(), print_bytes + 2);
    HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD returned = 0;
    const bool ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, buffer.data(),
        static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr) != FALSE;
    CloseHandle(h);
    return ok;
}
bool empty_plain_directory(const fs::path& path) {
    const auto attrs = GetFileAttributesW(path.c_str());
    return attrs == INVALID_FILE_ATTRIBUTES ||
        (!(attrs & FILE_ATTRIBUTE_REPARSE_POINT) && fs::is_directory(path) && fs::is_empty(path));
}
std::wstring folded(const fs::path& path) {
    auto value = fs::absolute(path).lexically_normal().make_preferred().wstring();
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return value;
}
#else
// A junction's counterpart: the empty folder is replaced by a symbolic link to the target.
bool junction(const fs::path& link, const fs::path& target) {
    std::error_code ec;
    if (!fs::remove(link, ec) || ec) return false;
    fs::create_directory_symlink(fs::absolute(target), link, ec);
    return !ec;
}
bool empty_plain_directory(const fs::path& path) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    return !fs::exists(status) ||
        (!fs::is_symlink(status) && fs::is_directory(status) && fs::is_empty(path));
}
// Linux file names are case-sensitive: only normalised, never folded.
std::string folded(const fs::path& path) {
    return fs::absolute(path).lexically_normal().string();
}
#endif
}

fs::path runtime_storage_path(const fs::path& root) {
    std::ifstream f(root / "runtime/config/storage-path.txt", std::ios::binary);
    std::string value; std::getline(f, value);
#ifdef _WIN32
    return value.empty() ? root / "runtime/reims-ctl" : fs::u8path(value);
#else
    return value.empty() ? root / "runtime/reims-ctl" : fs::path(value);   // narrow paths are UTF-8 here
#endif
}

bool select_runtime_storage(const fs::path& root, const fs::path& destination, std::string& error) {
    std::vector<fs::path> created_links;
    try {
        auto target = fs::absolute(destination).lexically_normal();
#ifdef _WIN32
        if (!target.has_root_name() || target.native().rfind(L"\\\\", 0) == 0 || target == target.root_path()) {
            error = "Choose a folder on a local drive, rather than a drive root or network share."; return false;
        }
#else
        if (target == target.root_path()) {
            error = "Choose a folder rather than the root of the file system."; return false;
        }
#endif
        const fs::path sources[] = {root / "runtime/reims-ctl/vms", root / "runtime/reims-ctl/installers", root / "cache/tmp"};
        for (const auto& source : sources) {
            const auto source_name = folded(source), target_name = folded(target);
#ifdef _WIN32
            if (target_name == source_name || target_name.rfind(source_name + L"\\", 0) == 0) {
                error = "Choose a folder outside WSM's current runtime and temporary folders."; return false;
            }
#else
            if (target_name == source_name || target_name.rfind(source_name + "/", 0) == 0) {
                error = "Choose a folder outside LSM's current runtime and temporary folders."; return false;
            }
#endif
            if (!empty_plain_directory(source)) {
                error = "Choose the storage location before downloading or creating a runtime. Existing runtime files have been kept."; return false;
            }
        }
        fs::create_directories(target);
        if (!fs::is_empty(target)) { error = "Choose an empty folder for the new runtime."; return false; }
        const auto space = fs::space(target);
        if (space.available < 59700000000ull) { error = "The selected drive needs about 59.7 GB of free space."; return false; }
        const char* names[] = {"vms", "installers", "tmp"};
        for (size_t i = 0; i < 3; ++i) {
            fs::create_directories(target / names[i]);
            fs::create_directories(sources[i]);
            if (!junction(sources[i], target / names[i])) throw std::runtime_error("junction");
            created_links.push_back(sources[i]);
        }
        fs::create_directories(root / "runtime/config");
        std::ofstream out(root / "runtime/config/storage-path.txt", std::ios::binary);
        const auto utf8 = target.u8string();
        out.write(reinterpret_cast<const char*>(utf8.data()), static_cast<std::streamsize>(utf8.size()));
        out << '\n'; out.close();
        if (!out) throw std::runtime_error("config");
        return true;
    } catch (...) {
        // Remove only the junction itself; never traverse or remove its destination.
#ifdef _WIN32
        for (const auto& link : created_links) RemoveDirectoryW(link.c_str());
        error = "WSM could not use this folder. Choose a writable local folder on another drive. Existing runtime files have been kept.";
#else
        std::error_code ec;   // fs::remove deletes a symbolic link itself, never what it points at
        for (const auto& link : created_links) fs::remove(link, ec);
        error = "LSM could not use this folder. Choose a writable local folder on another drive. Existing runtime files have been kept.";
#endif
        return false;
    }
}
}
