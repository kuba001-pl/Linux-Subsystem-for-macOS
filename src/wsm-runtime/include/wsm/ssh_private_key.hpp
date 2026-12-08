#pragma once
#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace wsm::runtime {
// Restrict a file or directory to the current account, including inherited permissions.
inline bool restrict_to_current_account(const std::filesystem::path& path, bool directory = false) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> bytes(size);
    bool ok = size && GetTokenInformation(token, TokenUser, bytes.data(), size, &size);
    CloseHandle(token);
    if (!ok) return false;
    auto* sid = reinterpret_cast<TOKEN_USER*>(bytes.data())->User.Sid;
    EXPLICIT_ACCESSW entry{};
    entry.grfAccessPermissions = FILE_ALL_ACCESS;
    entry.grfAccessMode = SET_ACCESS;
    entry.grfInheritance = directory ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
    entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entry.Trustee.TrusteeType = TRUSTEE_IS_USER;
    entry.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
    PACL acl = nullptr;
    if (SetEntriesInAclW(1, &entry, nullptr, &acl) != ERROR_SUCCESS) return false;
    std::wstring name = path.wstring();
    DWORD rc = SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
    LocalFree(acl);
    if (rc != ERROR_SUCCESS) return false;
    PACL actual = nullptr; PSECURITY_DESCRIPTOR descriptor = nullptr;
    rc = GetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                               nullptr, nullptr, &actual, nullptr, &descriptor);
    if (rc != ERROR_SUCCESS) return false;
    ACL_SIZE_INFORMATION info{}; void* item = nullptr;
    SECURITY_DESCRIPTOR_CONTROL control{}; DWORD revision = 0;
    ok = actual && GetSecurityDescriptorControl(descriptor, &control, &revision) &&
         (control & SE_DACL_PROTECTED) && GetAclInformation(actual, &info, sizeof(info), AclSizeInformation) &&
         info.AceCount == 1 && GetAce(actual, 0, &item);
    if (ok) {
        auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(item);
        ok = ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && EqualSid(sid, &ace->SidStart) &&
             (ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS;
    }
    LocalFree(descriptor);
    return ok;
}

inline bool same_key_contents(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::ifstream x(a, std::ios::binary), y(b, std::ios::binary);
    if (!x || !y) return false;
    return std::string(std::istreambuf_iterator<char>(x), {}) == std::string(std::istreambuf_iterator<char>(y), {});
}

// The guest key remains in its install. If that drive cannot enforce ACLs, use a
// protected per-install copy on the Windows profile drive, never one shared by installs.
inline std::string ssh_private_key_path_impl(const std::string& root, bool force_profile_copy) {
    namespace fs = std::filesystem;
    const fs::path key = fs::path(root) / "runtime" / "config" / "guest" / "id_ed25519";
    std::error_code ec;
    if (!fs::is_regular_file(key, ec)) return {};
    if (!force_profile_copy && restrict_to_current_account(key)) return key.string();
    char local[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    // Stable FNV-1a identity, rather than the same filename for unrelated WSM roots.
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : fs::path(root).lexically_normal().string()) { h ^= c; h *= 1099511628211ull; }
    std::ostringstream id; id << std::hex << std::setw(16) << std::setfill('0') << h;
    const fs::path dir = fs::path(local) / "WSM" / "ssh" / id.str();
    fs::create_directories(dir, ec);
    if (ec || !restrict_to_current_account(dir, true)) return {};
    const fs::path copy = dir / "id_ed25519";
    if (same_key_contents(key, copy) && restrict_to_current_account(copy)) return copy.string();
    const fs::path temp = dir / ("key-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetCurrentThreadId()) + ".tmp");
    if (!CopyFileW(key.c_str(), temp.c_str(), TRUE)) return {};
    const bool safe = restrict_to_current_account(temp) &&
        MoveFileExW(temp.c_str(), copy.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!safe) { DeleteFileW(temp.c_str()); return {}; }
    return restrict_to_current_account(copy) ? copy.string() : std::string{};
}
inline std::string ssh_private_key_path(const std::string& root) {
    return ssh_private_key_path_impl(root, false);
}
}
#else
#include "wsm/paths.hpp"
#include <sys/stat.h>
#include <unistd.h>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>

namespace wsm::runtime {
// Restrict a file (0600) or directory (0700) to the current user, and check it took: some
// filesystems (FAT, NTFS through FUSE) ignore permissions and OpenSSH then refuses the key.
inline bool restrict_to_current_account(const std::filesystem::path& path, bool directory = false) {
    const mode_t mode = directory ? 0700 : 0600;
    if (::chmod(path.c_str(), mode) != 0) return false;
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && st.st_uid == ::getuid() && (st.st_mode & 0777) == mode;
}

inline bool same_key_contents(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::ifstream x(a, std::ios::binary), y(b, std::ios::binary);
    if (!x || !y) return false;
    return std::string(std::istreambuf_iterator<char>(x), {}) == std::string(std::istreambuf_iterator<char>(y), {});
}

// The guest key remains in its install. If that filesystem cannot enforce permissions, use a
// protected per-install copy under the user's data directory, never one shared by installs.
inline std::string ssh_private_key_path_impl(const std::string& root, bool force_profile_copy) {
    namespace fs = std::filesystem;
    const fs::path key = fs::path(root) / "runtime" / "config" / "guest" / "id_ed25519";
    std::error_code ec;
    if (!fs::is_regular_file(key, ec)) return {};
    if (!force_profile_copy && restrict_to_current_account(key)) return key.string();
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : fs::path(root).lexically_normal().string()) { h ^= c; h *= 1099511628211ull; }
    std::ostringstream id; id << std::hex << std::setw(16) << std::setfill('0') << h;
    const fs::path dir = wsm::core::xdg_data_home() / "lsm-keys" / id.str();
    fs::create_directories(dir, ec);
    if (ec || !restrict_to_current_account(dir, true)) return {};
    const fs::path copy = dir / "id_ed25519";
    if (same_key_contents(key, copy) && restrict_to_current_account(copy)) return copy.string();
    // Per process and thread, as on Windows: two daemon threads never write the same file.
    const fs::path temp = dir / ("key-" + std::to_string(::getpid()) + "-" +
                                 std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + ".tmp");
    fs::remove(temp, ec);
    if (!fs::copy_file(key, temp, ec) || !restrict_to_current_account(temp)) { fs::remove(temp, ec); return {}; }
    fs::rename(temp, copy, ec);
    if (ec) { fs::remove(temp, ec); return {}; }
    return restrict_to_current_account(copy) ? copy.string() : std::string{};
}
inline std::string ssh_private_key_path(const std::string& root) {
    return ssh_private_key_path_impl(root, false);
}
}
#endif
