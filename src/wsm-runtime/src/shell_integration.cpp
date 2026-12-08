#include "wsm/shell_integration.hpp"

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#include <objbase.h>
#include <wrl/client.h>
#include <propkey.h>
#include <propvarutil.h>
#else
#include "wsm/paths.hpp"
#include "wsm/posix_process.hpp"
#include <cctype>
#include <sstream>
#endif

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>
#include <vector>

#ifdef _WIN32
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "propsys.lib")
#endif

namespace wsm::runtime {

namespace {

uint32_t read_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

#ifdef _WIN32
std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string wide_to_utf8(const std::wstring& s) {
    if (s.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr);
    return out;
}

bool set_hkcu_string(const std::string& subkey, const std::string& val_name, const std::string& data) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExA(HKEY_CURRENT_USER, subkey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    LONG rc = RegSetValueExA(hKey, val_name.empty() ? nullptr : val_name.c_str(), 0, REG_SZ,
                             reinterpret_cast<const BYTE*>(data.c_str()),
                             static_cast<DWORD>(data.size() + 1));
    RegCloseKey(hKey);
    return rc == ERROR_SUCCESS;
}
#endif

} // namespace

bool convert_icns_to_ico(const std::string& icns_path, const std::string& ico_out_path) {
    std::ifstream f(icns_path, std::ios::binary);
    if (!f) return false;
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (data.size() < 8 || std::memcmp(data.data(), "icns", 4) != 0) return false;

    // Look for PNG-bearing icon chunks in descending resolution preference
    // ic08 (256x256), ic09 (512x512), ic10 (1024x1024), ic07 (128x128)
    const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> best_png;
    int best_rank = -1;

    size_t pos = 8;
    while (pos + 8 <= data.size()) {
        const char* tag = reinterpret_cast<const char*>(data.data() + pos);
        uint32_t len = read_be32(data.data() + pos + 4);
        if (len < 8 || pos + len > data.size()) break;

        size_t payload_len = len - 8;
        const uint8_t* payload = data.data() + pos + 8;
        if (payload_len > 8 && std::memcmp(payload, png_sig, 8) == 0) {
            int rank = 0;
            if (std::memcmp(tag, "ic08", 4) == 0) rank = 4;      // 256x256 ideal for Windows ICO
            else if (std::memcmp(tag, "ic09", 4) == 0) rank = 3; // 512x512
            else if (std::memcmp(tag, "ic07", 4) == 0) rank = 2; // 128x128
            else if (std::memcmp(tag, "ic10", 4) == 0) rank = 1; // 1024x1024
            if (rank > best_rank) {
                best_rank = rank;
                best_png.assign(payload, payload + payload_len);
            }
        }
        pos += len;
    }

    if (best_png.empty()) return false;

    std::filesystem::create_directories(std::filesystem::path(ico_out_path).parent_path());
    std::ofstream out(ico_out_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;

    // ICONDIR (6 bytes) + ICONDIRENTRY (16 bytes) + PNG payload
    uint8_t hdr[22] = {};
    hdr[2] = 1; // type = 1 (ICO)
    hdr[4] = 1; // count = 1 image
    hdr[6] = 0; // width = 256 (0 encodes 256 in ICO)
    hdr[7] = 0; // height = 256
    hdr[10] = 1; // planes
    hdr[12] = 32; // bpp
    uint32_t png_sz = static_cast<uint32_t>(best_png.size());
    uint32_t offset = 22;
    std::memcpy(hdr + 14, &png_sz, 4);
    std::memcpy(hdr + 18, &offset, 4);

    out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    out.write(reinterpret_cast<const char*>(best_png.data()), best_png.size());
    return out.good();
}

#ifdef _WIN32
namespace {

std::wstring launcher_exe_path() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return (std::filesystem::path(buf).parent_path() / L"wsmlaunch.exe").wstring();
}

// Windows forbids these in file names; a Mac app name can contain them (e.g. "Foo: Bar").
std::wstring safe_file_name(const std::string& name) {
    std::wstring w = utf8_to_wide(name);
    for (auto& c : w) if (wcschr(L"<>:\"/\\|?*", c) || c < 32) c = L' ';
    while (!w.empty() && (w.back() == L' ' || w.back() == L'.')) w.pop_back();
    return w.empty() ? L"Mac app" : w;
}

std::filesystem::path known_folder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::filesystem::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}

bool write_link(const std::filesystem::path& lnk, const std::string& app_name, const std::string& bundle_id,
                const std::string& ico_path) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    std::wstring exe = launcher_exe_path();
    link->SetPath(exe.c_str());
    link->SetWorkingDirectory(std::filesystem::path(exe).parent_path().wstring().c_str());
    link->SetArguments(utf8_to_wide("\"" + bundle_id + "\"").c_str());
    link->SetDescription(utf8_to_wide(app_name).c_str());
    if (!ico_path.empty() && std::filesystem::exists(ico_path)) link->SetIconLocation(utf8_to_wide(ico_path).c_str(), 0);
    // Each Mac app gets its own taskbar identity, so it groups and pins as itself, not as WSM.
    Microsoft::WRL::ComPtr<IPropertyStore> props;
    if (SUCCEEDED(link.As(&props))) {
        PROPVARIANT pv;
        std::wstring aumid = utf8_to_wide("WSM.App." + bundle_id);
        if (SUCCEEDED(InitPropVariantFromString(aumid.c_str(), &pv))) {
            props->SetValue(PKEY_AppUserModel_ID, pv);
            PropVariantClear(&pv);
            props->Commit();
        }
    }
    Microsoft::WRL::ComPtr<IPersistFile> persist;
    return SUCCEEDED(link.As(&persist)) && SUCCEEDED(persist->Save(lnk.wstring().c_str(), TRUE));
}

// Never overwrite or remove a Windows shortcut belonging to another application.
bool is_our_link(const std::filesystem::path& lnk, const std::string& bundle_id) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    Microsoft::WRL::ComPtr<IPersistFile> persist;
    if (FAILED(link.As(&persist)) || FAILED(persist->Load(lnk.c_str(), STGM_READ))) return false;
    wchar_t target[32768]{}, args[4096]{};
    if (FAILED(link->GetPath(target, static_cast<int>(std::size(target)), nullptr, SLGP_RAWPATH)) ||
        FAILED(link->GetArguments(args, static_cast<int>(std::size(args))))) return false;
    const std::wstring expected_args = L"\"" + utf8_to_wide(bundle_id) + L"\"";
    return _wcsicmp(target, launcher_exe_path().c_str()) == 0 && args == expected_args;
}

bool link_available(const std::filesystem::path& lnk, const std::string& bundle_id) {
    std::error_code ec;
    const bool exists = std::filesystem::exists(lnk, ec);
    return !ec && (!exists || is_our_link(lnk, bundle_id));
}

std::wstring shortcut_name(const std::string& app_name, unsigned int variant) {
    std::wstring name = safe_file_name(app_name);
    if (variant == 1) name += L" (macOS)";
    else if (variant > 1) name += L" (macOS " + std::to_wstring(variant) + L")";
    return name + L".lnk";
}

template <typename F> void on_sta(F&& f) {
    // COM shell objects need an STA; wsmd's request thread may be MTA.
    std::thread t([&] {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        f();
        if (SUCCEEDED(hr)) CoUninitialize();
    });
    t.join();
}

} // namespace

// Explicit directories also let automated tests check collision handling without touching a
// person's actual Desktop or Start menu.
bool create_app_shortcuts_in(const std::string& app_name, const std::string& bundle_id,
                             const std::string& ico_path, const std::filesystem::path& programs,
                             const std::filesystem::path& desktop, std::string& out_lnk_path) {
    bool ok = false;
    on_sta([&] {
        if (programs.empty() || desktop.empty()) return;
        for (unsigned int variant = 0; variant < 100; ++variant) {
            const auto file = shortcut_name(app_name, variant);
            const auto start = programs / file, desk = desktop / file;
            if (!link_available(start, bundle_id) || !link_available(desk, bundle_id)) continue;
            const bool start_ok = write_link(start, app_name, bundle_id, ico_path);
            const bool desk_ok = write_link(desk, app_name, bundle_id, ico_path);
            ok = start_ok && desk_ok;
            if (start_ok) out_lnk_path = wide_to_utf8(start.wstring());
            break;
        }
    });
    return ok;
}

bool create_app_start_menu_shortcut(const std::string& app_name,
                                    const std::string& bundle_id,
                                    const std::string& ico_path,
                                    std::string& out_lnk_path) {
    // Installed Mac apps appear exactly like Windows apps: their own entry at the top level of the
    // Start menu and an icon on the Desktop, both with the app's real icon.
    const auto programs = known_folder(FOLDERID_Programs), desktop = known_folder(FOLDERID_Desktop);
    bool ok = create_app_shortcuts_in(app_name, bundle_id, ico_path, programs, desktop, out_lnk_path);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok;
}

void remove_app_shortcuts(const std::string& app_name, const std::string& bundle_id) {
    on_sta([&] {
        const auto programs = known_folder(FOLDERID_Programs), desktop = known_folder(FOLDERID_Desktop);
        if (programs.empty() || desktop.empty()) return;
        for (unsigned int variant = 0; variant < 100; ++variant) {
            const auto file = shortcut_name(app_name, variant);
            for (const auto& p : {programs / file, desktop / file, programs / L"WSM Apps" / file}) {
                std::error_code ec;
                if (std::filesystem::exists(p, ec) && !ec && is_our_link(p, bundle_id)) std::filesystem::remove(p, ec);
            }
        }
    });
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

bool register_windows_shell_associations(const std::string& wsm_exe_path, std::string& err) {
    struct Assoc { const char* ext; const char* prog_id; const char* desc; };
    const Assoc list[] = {
        {".dmg", "WSM.MacDiskImage", "macOS Disk Image (WSM)"},
        {".pkg", "WSM.MacPackage",   "macOS Installer Package (WSM)"},
        {".app", "WSM.MacAppBundle", "macOS Application Bundle (WSM)"},
    };

    for (const auto& a : list) {
        if (!set_hkcu_string(std::string("Software\\Classes\\") + a.ext, "", a.prog_id) ||
            !set_hkcu_string(std::string("Software\\Classes\\") + a.prog_id, "", a.desc) ||
            !set_hkcu_string(std::string("Software\\Classes\\") + a.prog_id + "\\shell\\open\\command",
                             "", "\"" + wsm_exe_path + "\" --install \"%1\"") ||
            !set_hkcu_string(std::string("Software\\Classes\\") + a.prog_id + "\\DefaultIcon", "", "\"" + wsm_exe_path + "\",0")) {
            err = std::string("Failed to write HKCU shell association for ") + a.ext;
            return false;
        }
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return true;
}

#else

// Linux: each Mac app gets a desktop entry (the Start menu's counterpart, which also gives the
// app launcher, dock and taskbar its name and icon) in $XDG_DATA_HOME/applications, and its icon
// in the user's hicolor theme. Every file is named lsm-<bundle id>, so it never collides with
// another app's.

namespace {

namespace fs = std::filesystem;

const int kIconSizes[] = {16, 22, 24, 32, 48, 64, 96, 128, 256, 512};   // hicolor's usual folders
constexpr const char* kInstallerEntry = "lsm-installer.desktop";

// Bundle identifiers are reverse-DNS names; anything else can't become a file name safely.
bool safe_bundle_id(const std::string& id) {
    // Starting with a letter or digit: never "." (hidden files) or "-" (an option to lsmlaunch).
    if (id.empty() || id.size() > 200 || !std::isalnum(static_cast<unsigned char>(id[0]))) return false;
    for (unsigned char c : id)
        if (!std::isalnum(c) && c != '.' && c != '-' && c != '_') return false;
    return true;
}

bool has_control_chars(const std::string& s) {
    for (unsigned char c : s) if (c < 0x20 || c == 0x7f) return true;
    return false;
}

// A Desktop Entry string value: one line of UTF-8 with backslashes escaped. Control characters
// become spaces, so an app's name can never start another key or group; invalid UTF-8 becomes '?'.
std::string entry_string(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        bool ok = len && i + len <= s.size() && !(len == 2 && c < 0xC2);
        for (size_t k = 1; ok && k < len; ++k) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (!ok) { o += '?'; ++i; continue; }
        if (c == '\\') o += "\\\\";
        else if (c < 0x20 || c == 0x7f) o += ' ';
        else o.append(s, i, len);
        i += len;
    }
    return o;
}

// One Exec= argument: double-quoted, with ", `, $ and \ backslash-escaped and % doubled, as the
// spec's "The Exec key" says. The line is a string value too, so entry_string() runs over it after.
std::string exec_arg(const std::string& a) {
    std::string o = "\"";
    for (char c : a) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') o += '\\';
        if (c == '%') o += '%';
        o += c;
    }
    return o + "\"";
}

std::string launcher_path() {
    return (fs::path(wsm::core::current_exe_path()).parent_path() / "lsmlaunch").string();
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// Written next to the target and renamed over it, so menus watching the folder never read half.
bool write_file(const fs::path& p, const std::string& data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << data;
        if (!f.flush()) { fs::remove(tmp, ec); return false; }
    }
    fs::rename(tmp, p, ec);
    if (ec) fs::remove(tmp, ec);
    return !ec;
}

// Never overwrite or remove an entry belonging to another application.
bool is_our_entry(const fs::path& entry, const std::string& marker) {
    std::istringstream in(read_file(entry));
    for (std::string line; std::getline(in, line);) if (line == marker) return true;
    return false;
}

bool entry_available(const fs::path& entry, const std::string& marker) {
    std::error_code ec;
    const bool exists = fs::exists(entry, ec);
    return !ec && (!exists || is_our_entry(entry, marker));
}

uint32_t png_side(const std::string& png) {   // the IHDR width; 0 when it isn't a PNG
    static const char sig[8] = {'\x89', 'P', 'N', 'G', '\r', '\n', '\x1a', '\n'};
    if (png.size() < 24 || png.compare(0, 8, sig, 8) != 0) return 0;
    return read_be32(reinterpret_cast<const uint8_t*>(png.data()) + 16);
}

// The app icon as PNG: the largest PNG inside the PNG-in-ICO that convert_icns_to_ico and the app
// installer write, or the .png kept next to it. An .ico of bitmaps only would need a decoder, so
// that app keeps a generic icon.
std::string icon_png(const std::string& ico_path) {
    if (ico_path.empty()) return {};
    const std::string ico = read_file(ico_path);
    std::string best;
    if (png_side(ico)) best = ico;   // already a PNG
    const auto* d = reinterpret_cast<const uint8_t*>(ico.data());
    if (best.empty() && ico.size() >= 6 && d[0] == 0 && d[1] == 0 && d[2] == 1 && d[3] == 0) {
        const size_t count = d[4] | (d[5] << 8);
        for (size_t i = 0; i < count && 6 + (i + 1) * 16 <= ico.size(); ++i) {
            const uint8_t* e = d + 6 + i * 16;
            const size_t size = e[8] | (e[9] << 8) | (e[10] << 16) | (static_cast<size_t>(e[11]) << 24);
            const size_t offset = e[12] | (e[13] << 8) | (e[14] << 16) | (static_cast<size_t>(e[15]) << 24);
            if (offset > ico.size() || size > ico.size() - offset) continue;
            std::string png = ico.substr(offset, size);
            if (png_side(png) > png_side(best)) best = std::move(png);
        }
    }
    if (best.empty()) {
        fs::path sibling = ico_path;
        sibling.replace_extension(".png");
        std::error_code ec;
        if (sibling != fs::path(ico_path) && fs::is_regular_file(sibling, ec)) {
            std::string png = read_file(sibling);
            if (png_side(png)) best = std::move(png);
        }
    }
    return best;
}

void remove_icons(const fs::path& data_home, const std::string& name) {
    std::error_code ec;
    for (int size : kIconSizes)
        fs::remove(data_home / "icons" / "hicolor" / (std::to_string(size) + "x" + std::to_string(size)) / "apps" / (name + ".png"), ec);
}

// Installs the icon as <name>.png in the hicolor folder of its size (the nearest smaller one
// for odd sizes; desktops scale it). False keeps a generic icon.
bool install_icon(const fs::path& data_home, const std::string& name, const std::string& ico_path) {
    const std::string png = icon_png(ico_path);
    const uint32_t side = png_side(png);
    if (!side) return false;
    int size = kIconSizes[0];
    for (int s : kIconSizes) if (static_cast<uint32_t>(s) <= side) size = s;
    remove_icons(data_home, name);   // an earlier icon of another size
    const std::string dir = std::to_string(size) + "x" + std::to_string(size);
    return write_file(data_home / "icons" / "hicolor" / dir / "apps" / (name + ".png"), png);
}

void run_if_present(const std::vector<std::string>& args) {
    if (wsm::core::find_executable_in_path(args[0]).empty()) return;
    wsm::core::run_process(args, nullptr, 20000);   // a stale cache is all a failure costs
}

// What SHChangeNotify does for Explorer: menus and docks see new entries and icons at once.
void refresh_desktop_caches(const fs::path& data_home) {
    std::error_code ec;
    if (fs::is_directory(data_home / "applications", ec))
        run_if_present({"update-desktop-database", (data_home / "applications").string()});
    if (fs::is_directory(data_home / "icons" / "hicolor", ec))
        run_if_present({"gtk-update-icon-cache", "-f", "-t", (data_home / "icons" / "hicolor").string()});
}

// The person's own default for a MIME type, from mimeapps.list's [Default Applications].
std::string user_default_app(const std::string& mime) {
    std::istringstream in(read_file(wsm::core::xdg_config_home() / "mimeapps.list"));
    bool defaults = false;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line[0] == '[') defaults = line == "[Default Applications]";
        else if (defaults && line.rfind(mime + "=", 0) == 0) return line.substr(mime.size() + 1);
    }
    return {};
}

} // namespace

bool create_app_start_menu_shortcut(const std::string& app_name,
                                    const std::string& bundle_id,
                                    const std::string& ico_path,
                                    std::string& out_lnk_path) {
    if (!safe_bundle_id(bundle_id)) return false;
    const std::string launcher = launcher_path();
    if (has_control_chars(launcher)) return false;
    const fs::path data_home = wsm::core::xdg_data_home();
    const std::string name = "lsm-" + bundle_id;
    const fs::path entry = data_home / "applications" / (name + ".desktop");
    const std::string marker = "X-LSM-Bundle=" + bundle_id;
    if (!entry_available(entry, marker)) return false;

    const bool icon = install_icon(data_home, name, ico_path);
    std::ostringstream o;
    o << "[Desktop Entry]\n"
      << "Type=Application\n"
      << "Version=1.5\n"
      << "Name=" << entry_string(app_name.empty() ? "Mac app" : app_name) << "\n"
      << "Comment=Mac app (LSM)\n"
      << "Exec=" << entry_string(exec_arg(launcher) + " " + exec_arg(bundle_id)) << "\n"
      << "Icon=" << (icon ? name : "application-x-executable") << "\n"
      << "Terminal=false\n"
      << "Categories=Utility;\n"
      // The compositor gives the app's windows this WM_CLASS, so they group under this entry.
      << "StartupWMClass=WSM.App." << bundle_id << "\n"
      << marker << "\n";
    const bool ok = write_file(entry, o.str());
    if (ok) out_lnk_path = entry.string();
    refresh_desktop_caches(data_home);
    return ok;
}

void remove_app_shortcuts(const std::string& app_name, const std::string& bundle_id) {
    if (!safe_bundle_id(bundle_id)) return;
    const fs::path data_home = wsm::core::xdg_data_home();
    const std::string name = "lsm-" + bundle_id;
    const fs::path entry = data_home / "applications" / (name + ".desktop");
    std::error_code ec;
    if (fs::exists(entry, ec) && is_our_entry(entry, "X-LSM-Bundle=" + bundle_id)) {
        fs::remove(entry, ec);
        remove_icons(data_home, name);
    }
    refresh_desktop_caches(data_home);
}

// Linux counterpart of the HKCU classes: one hidden entry that opens .dmg and .pkg files with
// `<launcher> --install <file>`, made their default unless the person already chose another app
// for them (as Explorer's own choice outranks HKCU\Software\Classes). .app bundles are folders on
// Linux; claiming inode/directory would take over every folder, so they are left out.
bool register_windows_shell_associations(const std::string& wsm_exe_path, std::string& err) {
    if (wsm_exe_path.empty() || has_control_chars(wsm_exe_path)) { err = "Bad launcher path for file associations"; return false; }
    const char* mimes[] = {"application/x-apple-diskimage", "application/x-xar"};   // .dmg, .pkg
    const fs::path data_home = wsm::core::xdg_data_home();
    const fs::path entry = data_home / "applications" / kInstallerEntry;
    std::ostringstream o;
    o << "[Desktop Entry]\n"
      << "Type=Application\n"
      << "Version=1.5\n"
      << "Name=LSM Mac App Installer\n"
      << "Comment=Install macOS disk images and packages in LSM\n"
      << "Exec=" << entry_string(exec_arg(wsm_exe_path) + " --install %f") << "\n"
      << "Icon=system-software-install\n"
      << "Terminal=false\n"
      << "NoDisplay=true\n"
      << "MimeType=" << mimes[0] << ";" << mimes[1] << ";\n"
      << "X-LSM-Installer=true\n";
    if (!entry_available(entry, "X-LSM-Installer=true") || !write_file(entry, o.str())) {
        err = "Failed to write " + entry.string();
        return false;
    }
    refresh_desktop_caches(data_home);
    std::error_code ec;
    fs::create_directories(wsm::core::xdg_config_home(), ec);   // xdg-mime won't create it
    for (const char* mime : mimes) {
        const std::string current = user_default_app(mime);
        if (current.empty()) run_if_present({"xdg-mime", "default", kInstallerEntry, mime});
    }
    return true;
}

#endif

} // namespace wsm::runtime
