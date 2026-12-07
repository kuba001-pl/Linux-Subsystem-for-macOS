#pragma once
#include "wsm/host_os.hpp"
#include "wsm/paths.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::runtime {

enum class BinaryArch {
    Unknown,
    X86_64,
    Arm64,
    Universal,
};

struct AppBundleInfo {
    std::string id;                // CFBundleIdentifier or derived slug
    std::string name;              // CFBundleDisplayName / CFBundleName
    std::string version;           // CFBundleShortVersionString
    std::string min_macos;         // LSMinimumSystemVersion
    std::string bundle_path;       // Path to .app or Mach-O binary
    std::string executable_path;   // Resolved Contents/MacOS/<exec>
    std::string icon_path;         // Resolved Contents/Resources/<icon>.icns
    BinaryArch arch = BinaryArch::Unknown;
    bool requires_arm64_translation = false;
};

// Parses Mach-O thin (MH_MAGIC_64) and fat (FAT_MAGIC / FAT_CIGAM) headers
BinaryArch inspect_macho_architecture(const std::string& file_path);
std::string arch_to_string(BinaryArch a);

// Inspects a macOS .app bundle (Info.plist + Mach-O binary) or standalone Mach-O executable
bool inspect_macos_app(const std::string& path, AppBundleInfo& out, std::string& err);

class AppRegistry {
public:
    explicit AppRegistry(std::string storage_file = wsm::core::resolve_wsm_root() + wsm::host_path("\\runtime\\config\\apps.json"));

    bool load();
    bool save() const;

    bool register_app(const std::string& path, AppBundleInfo& out, std::string& err);
    bool remove_app(const std::string& id);
    void upsert(const AppBundleInfo& info);   // add or replace by id (call save() after)
    std::vector<AppBundleInfo> list() const;
    bool find(const std::string& id, AppBundleInfo& out) const;
    std::string to_json() const;

private:
    std::string storage_file_;
    std::vector<AppBundleInfo> apps_;
};

} // namespace wsm::runtime
