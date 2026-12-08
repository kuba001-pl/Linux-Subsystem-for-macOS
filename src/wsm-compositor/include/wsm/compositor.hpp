#pragma once
#include "wsm/protocol.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace wsm::compositor {

struct WindowSummary {
    uint64_t window_id = 0;
    uint32_t pid = 0;
    std::string title;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool visible = false;
    bool focused = false;
    uint64_t frames_presented = 0;
};

struct InputCallbacks {
    std::function<void(const proto::InputKeyEvent&)> on_key;
    std::function<void(const proto::InputMouseMoveEvent&)> on_mouse_move;
    std::function<void(const proto::InputMouseButtonEvent&)> on_mouse_button;
    std::function<void(const proto::InputScrollEvent&)> on_scroll;
    std::function<void(const proto::WindowActionEvent&)> on_window_action;
    // For popup (guest-drawn) windows: a Win32 hit-test code for client point (x, y), e.g.
    // HTCAPTION for empty title bar (native drag) or HTMINBUTTON for the guest's minimize
    // button; 0 sends the point to the guest as normal input.
    std::function<int(uint64_t window_id, int x, int y)> hit_caption;
    // Files dropped from File Explorer onto an app window (full Windows paths, UTF-16).
    std::function<void(uint64_t window_id, const std::vector<std::wstring>& paths)> on_files_dropped;
    // The user drags an edge of an app window (Windows' size loop). phase 0 = start, 1 = moved,
    // 2 = released; edge = WMSZ_* (left, right, bottom and the bottom corners); x/y/w/h = the
    // window's new rectangle in runtime points (Windows pixels / UI scale). The runtime resizes
    // its window to match; the Windows window follows its geometry once the drag ends.
    std::function<void(uint64_t window_id, int phase, int edge, int x, int y, int w, int h)> on_resize;
    // Keyboard focus left the app windows for a Windows window (Start menu, Alt+Tab, Win+Shift+S
    // ...). Keys and buttons still held go up there, so the runtime never sees them released.
    std::function<void(uint64_t window_id)> on_focus_lost;
};

// Translates a Windows VK code to a macOS Carbon/CGKeyCode virtual keycode
uint32_t vk_to_mac_keycode(uint32_t vk_code) noexcept;

class RootlessCompositor {
public:
    RootlessCompositor();
    ~RootlessCompositor();

    RootlessCompositor(const RootlessCompositor&) = delete;
    RootlessCompositor& operator=(const RootlessCompositor&) = delete;

    // Initializes D3D11 + DXGI + DirectComposition on the host GPU and starts the HWND message pump thread
    bool start(InputCallbacks callbacks, std::string& err);
    void stop();

    bool is_running() const noexcept;
    std::string gpu_adapter_name() const;

    // Guest -> Host window lifecycle & frame submission
    bool create_or_update_window(const proto::WindowDescriptor& desc, const std::string& title);
    bool destroy_window(uint64_t window_id);
    // Supports full-frame or partial dirty-rect upload + DXGI Present1 damage tracking
    bool present_bgra_frame(uint64_t window_id, uint32_t width, uint32_t height,
                            uint32_t stride, const uint8_t* bgra_pixels,
                            uint32_t dirty_x = 0, uint32_t dirty_y = 0,
                            uint32_t dirty_w = 0, uint32_t dirty_h = 0);

    // Benchmarks real DirectComposition hardware frame submission latency (microseconds)
    struct PerfMetrics {
        uint64_t frames = 0;
        double avg_us = 0.0;
        double p50_us = 0.0;
        double p99_us = 0.0;
        double fps = 0.0;
    };
    PerfMetrics benchmark_present(uint32_t width, uint32_t height, uint32_t frame_count, bool dirty_rect_only);

    std::vector<WindowSummary> list_windows() const;

    // Groups the window on the taskbar with its app's shortcut (AppUserModelID) and sets its icon.
    // With `relaunch_command` and `display_name`, the window also carries the relaunch properties:
    // the taskbar then takes the button's icon from `icon_path` (Windows 11 showed a blank page
    // for an AppUserModelID no shortcut registers, a built-in app's), and pins it as that command.
    bool set_window_identity(uint64_t window_id, const std::string& app_user_model_id,
                             const std::string& icon_path, const std::string& relaunch_command = {},
                             const std::string& display_name = {});

    // Size of macOS windows on Windows: runtime points x scale = Windows pixels (1.0 to 3.0).
    // Without it a 150 % / 200 % Windows display showed Mac apps at their 100 % size, with text
    // far smaller than every Windows app. Windows follow on their next geometry update.
    void set_ui_scale(float scale);
    float ui_scale() const;
    // Frame pixels per runtime point (2 on a HiDPI runtime screen). Frames are drawn at their
    // own size, never stretched to the window: a window partly outside the runtime's screen
    // only has that part's pixels, and stretching them over the whole window squashed it.
    void set_frame_density(float pixels_per_point);
    // The window's rectangle on the Windows desktop (pixels) as it is now, wherever the user
    // dragged it; false if there is no such window.
    bool window_screen_rect(uint64_t window_id, int& left, int& top, int& right, int& bottom) const;
    // Puts an app window into Windows fullscreen or takes it out (as its green button does).
    void set_fullscreen(uint64_t window_id, bool on);
#ifndef _WIN32
    // Linux: what the runtime reads on Windows with GetCursorPos, GetAsyncKeyState (mouse
    // buttons) and SPI_GETWORKAREA, in window_screen_rect()'s pixels. Only the GTK thread may
    // ask GDK: other threads get its last look (every 40 ms), and neither takes the window lock.
    // pointer_state: buttons held (bit 0 left, 1 right, 2 middle); false when the position is
    // unknown (Wayland never tells where the pointer is outside our windows), `buttons` then
    // still the best known.
    bool pointer_state(int& x, int& y, uint32_t& buttons) const;
    // The primary monitor's work area (Wayland: the whole monitor); false before start().
    bool work_area(int& left, int& top, int& right, int& bottom) const;
#endif

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::compositor
