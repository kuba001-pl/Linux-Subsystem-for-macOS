#pragma once
#include <string>

namespace wsm::runtime {

// Extracts the highest-resolution PNG chunk (ic10/ic09/ic08/ic07) from an Apple .icns file
// and writes a valid Windows .ico file (PNG-in-ICO format supported since Windows Vista).
bool convert_icns_to_ico(const std::string& icns_path, const std::string& ico_out_path);

// Adds an installed Mac app to the Start menu (top level) and the Desktop with its own icon and
// taskbar identity. The shortcuts run wsmlaunch.exe <bundle_id>, which wakes the runtime if needed.
// Linux: $XDG_DATA_HOME/applications/lsm-<bundle_id>.desktop running lsmlaunch <bundle_id>, its
// icon (the PNG inside the .ico) in the user's hicolor theme; out_lnk_path is the entry.
bool create_app_start_menu_shortcut(const std::string& app_name,
                                    const std::string& bundle_id,
                                    const std::string& ico_path,
                                    std::string& out_lnk_path);

// Registers HKCU\Software\Classes file associations for .dmg, .pkg, and .app
// so double-clicking them in Windows Explorer invokes `wsm.exe open "%1"` (no admin required).
// Removes the Start menu and Desktop shortcuts of an app.
void remove_app_shortcuts(const std::string& app_name, const std::string& bundle_id);

// Linux: a hidden lsm-installer.desktop for .dmg and .pkg (MimeType=), their default unless the
// person chose another app; .app bundles are folders there and are not claimed.
bool register_windows_shell_associations(const std::string& wsm_exe_path, std::string& err);

} // namespace wsm::runtime
