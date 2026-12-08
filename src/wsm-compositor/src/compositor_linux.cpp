// Linux rootless compositor: one GTK3 window per macOS window, frames drawn with Cairo.
//
// GTK runs on its own thread (as the Windows message pump does); calls from other threads are
// posted to it, except present_bgra_frame(), which copies pixels under the lock and only posts
// the redraw. X11 (XWayland on a Wayland session) is preferred: the runtime places windows,
// menus and the menu bar at absolute screen positions, which Wayland does not let a client do.
// GDK_BACKEND=wayland still works; windows then go where the desktop puts them.
#include "wsm/compositor.hpp"
#include "wsm/host_codes.hpp"
#include "wsm/window_viewport.hpp"

#include <gtk/gtk.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#include <X11/Xutil.h>
#endif
#include <linux/input-event-codes.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <future>
#include <set>
#include <thread>

namespace wsm::compositor {

namespace {

// Physical key (evdev code) -> the Windows virtual key on a US layout. The runtime turns VK
// codes into QEMU qcodes, which are physical keys too, so the user's layout applies in macOS.
uint32_t evdev_to_vk(uint16_t code) {
    switch (code) {
        case KEY_ESC: return VK_ESCAPE;
        case KEY_1: return '1'; case KEY_2: return '2'; case KEY_3: return '3'; case KEY_4: return '4';
        case KEY_5: return '5'; case KEY_6: return '6'; case KEY_7: return '7'; case KEY_8: return '8';
        case KEY_9: return '9'; case KEY_0: return '0';
        case KEY_MINUS: return VK_OEM_MINUS; case KEY_EQUAL: return VK_OEM_PLUS;
        case KEY_BACKSPACE: return VK_BACK; case KEY_TAB: return VK_TAB;
        case KEY_Q: return 'Q'; case KEY_W: return 'W'; case KEY_E: return 'E'; case KEY_R: return 'R';
        case KEY_T: return 'T'; case KEY_Y: return 'Y'; case KEY_U: return 'U'; case KEY_I: return 'I';
        case KEY_O: return 'O'; case KEY_P: return 'P';
        case KEY_LEFTBRACE: return VK_OEM_4; case KEY_RIGHTBRACE: return VK_OEM_6;
        case KEY_ENTER: case KEY_KPENTER: return VK_RETURN;
        case KEY_LEFTCTRL: return VK_CONTROL; case KEY_RIGHTCTRL: return VK_RCONTROL;
        case KEY_A: return 'A'; case KEY_S: return 'S'; case KEY_D: return 'D'; case KEY_F: return 'F';
        case KEY_G: return 'G'; case KEY_H: return 'H'; case KEY_J: return 'J'; case KEY_K: return 'K';
        case KEY_L: return 'L';
        case KEY_SEMICOLON: return VK_OEM_1; case KEY_APOSTROPHE: return VK_OEM_7;
        case KEY_GRAVE: return VK_OEM_3; case KEY_BACKSLASH: return VK_OEM_5;
        case KEY_LEFTSHIFT: return VK_SHIFT; case KEY_RIGHTSHIFT: return VK_RSHIFT;
        case KEY_Z: return 'Z'; case KEY_X: return 'X'; case KEY_C: return 'C'; case KEY_V: return 'V';
        case KEY_B: return 'B'; case KEY_N: return 'N'; case KEY_M: return 'M';
        case KEY_COMMA: return VK_OEM_COMMA; case KEY_DOT: return VK_OEM_PERIOD; case KEY_SLASH: return VK_OEM_2;
        case KEY_LEFTALT: return VK_MENU; case KEY_RIGHTALT: return VK_RMENU;   // AltGr: macOS Option
        case KEY_SPACE: return VK_SPACE; case KEY_CAPSLOCK: return VK_CAPITAL;
        case KEY_F1: return VK_F1;      case KEY_F2: return VK_F1 + 1;  case KEY_F3: return VK_F1 + 2;
        case KEY_F4: return VK_F1 + 3;  case KEY_F5: return VK_F1 + 4;  case KEY_F6: return VK_F1 + 5;
        case KEY_F7: return VK_F1 + 6;  case KEY_F8: return VK_F1 + 7;  case KEY_F9: return VK_F1 + 8;
        case KEY_F10: return VK_F1 + 9; case KEY_F11: return VK_F11;    case KEY_F12: return VK_F12;
        case KEY_KP0: return VK_NUMPAD0;     case KEY_KP1: return VK_NUMPAD0 + 1; case KEY_KP2: return VK_NUMPAD0 + 2;
        case KEY_KP3: return VK_NUMPAD0 + 3; case KEY_KP4: return VK_NUMPAD0 + 4; case KEY_KP5: return VK_NUMPAD0 + 5;
        case KEY_KP6: return VK_NUMPAD0 + 6; case KEY_KP7: return VK_NUMPAD0 + 7; case KEY_KP8: return VK_NUMPAD0 + 8;
        case KEY_KP9: return VK_NUMPAD9;
        case KEY_KPASTERISK: return VK_MULTIPLY; case KEY_KPPLUS: return VK_ADD;
        case KEY_KPMINUS: return VK_SUBTRACT;    case KEY_KPDOT: return VK_DECIMAL;
        case KEY_KPSLASH: return VK_DIVIDE;      case KEY_102ND: return VK_OEM_102;
        case KEY_HOME: return VK_HOME; case KEY_END: return VK_END;
        case KEY_PAGEUP: return VK_PRIOR; case KEY_PAGEDOWN: return VK_NEXT;
        case KEY_INSERT: return VK_INSERT; case KEY_DELETE: return VK_DELETE;
        case KEY_UP: return VK_UP; case KEY_DOWN: return VK_DOWN;
        case KEY_LEFT: return VK_LEFT; case KEY_RIGHT: return VK_RIGHT;
        case KEY_LEFTMETA: return VK_LWIN; case KEY_RIGHTMETA: return VK_RWIN;
        default: return 0;
    }
}

uint32_t modifiers_of(guint state) {
    uint32_t m = 0;
    if (state & GDK_SHIFT_MASK)   m |= 1u << 0;
    if (state & GDK_CONTROL_MASK) m |= 1u << 1;
    if (state & GDK_MOD1_MASK)    m |= 1u << 2;
    if (state & (GDK_SUPER_MASK | GDK_MOD4_MASK)) m |= 1u << 3;
    return m;
}

int gdk_button_index(guint button) {
    switch (button) {
        case 1: return 0; case 3: return 1; case 2: return 2; case 8: return 3; case 9: return 4;
        default: return -1;
    }
}

struct HostRect { int x = 0, y = 0, w = 0, h = 0; };
bool operator==(const HostRect& a, const HostRect& b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }

struct WindowEntry {
    uint64_t window_id = 0;
    uint32_t pid = 0;
    std::string title;
    proto::WindowRect bounds{};
    bool visible = true;
    bool focused = false;
    bool popup = false;          // the guest draws the window's chrome (title bar, traffic lights)
    bool menu = false;           // transient, never takes focus
    bool iconified = false;
    bool fullscreen = false;     // as requested; the window manager confirms asynchronously
    int fullscreen_requests = 0; // our requests the window manager has not confirmed yet
    int64_t fullscreen_settle_until_ms = 0;   // ...given up on after this (ignored or coalesced)
    bool in_move = false;        // the user is moving or sizing it: runtime geometry waits
    int sizing_edge = 0;         // WMSZ_* while the user drags an edge, else 0
    bool anchor_right = false;   // left-edge drag: content stays aligned to the right edge
    bool suppress_escape_release = false;
    uint64_t frames_presented = 0;

    GtkWidget* window = nullptr;
    cairo_surface_t* surface = nullptr;
    uint32_t surface_w = 0, surface_h = 0;
    bool redraw_posted = false;
    int damage_x0 = 0, damage_y0 = 0, damage_x1 = 0, damage_y1 = 0;   // surface pixels, empty if x1 <= x0

    HostRect host{};             // last configure: frame rectangle in desktop pixels
    bool have_host = false;
    HostRect applied{-1, -1, -1, -1};   // what we last asked the window manager for
    int reported_w = -1, reported_h = -1;   // last size the desktop imposed and we reported
    HostRect restored{};         // before fullscreen

    bool caption_pressed = false;   // left press on the guest's title bar, not yet a drag
    bool swallow_left_release = false;   // its press was the host's (minimize, fullscreen ...)
    bool full_redraw = false;       // the frame changed size: margins it no longer covers too
    double caption_root_x = 0, caption_root_y = 0;
    proto::InputMouseButtonEvent caption_event{};
    const char* cursor_name = nullptr;

    std::set<uint16_t> held_keys;
    guint32 last_click_time = 0;
    int last_click_button = -1, click_count = 0;
    double last_click_x = 0, last_click_y = 0;

    ~WindowEntry() { if (surface) cairo_surface_destroy(surface); }
};

struct CreateUpdatePayload {
    proto::WindowDescriptor desc;
    std::string title;
};

std::wstring utf8_to_wide(const char* s) {
    std::wstring out;
    glong n = 0;
    if (gunichar* u = g_utf8_to_ucs4_fast(s, -1, &n)) {
        out.assign(u, u + n);   // wchar_t is UTF-32 on Linux
        g_free(u);
    }
    return out;
}

} // namespace

struct RootlessCompositor::Impl {
    InputCallbacks callbacks;
    std::atomic<bool> running{false};
    std::atomic<bool> quitting{false};
    std::thread gtk_thread;
    std::string backend_name;
    bool x11 = false;

    mutable std::recursive_mutex mutex;
    std::atomic<float> ui_scale{1.0f};      // runtime points -> desktop pixels (requested)
    std::atomic<float> drawn_scale{1.0f};   // the scale the open windows are laid out with
    std::atomic<float> frame_density{1.0f}; // frame pixels per runtime point
    std::unordered_map<uint64_t, std::unique_ptr<WindowEntry>> windows;
    std::unordered_map<GtkWidget*, uint64_t> widget_to_id;
    std::unordered_map<std::string, GdkCursor*> cursors;
    std::mutex post_mutex;
    bool accepting = false;          // post() queues work (under post_mutex): between start and shutdown
    std::set<guint> timers;          // GTK thread only: removed at shutdown, so none outlives Impl

    // Desktop state for pointer_state() / work_area(): written on the GTK thread, read from any.
    mutable std::mutex desk_mutex;
    std::thread::id gtk_thread_id;   // (desk_mutex)
    bool have_pointer = false, have_workarea = false;
    int pointer_x = 0, pointer_y = 0;
    uint32_t pointer_buttons = 0;
    GdkRectangle workarea{};
    unsigned desk_ticks = 0;         // GTK thread only

    // GTK thread. Root-window coordinates are the desktop's on X11; Wayland only has the buttons.
    void refresh_pointer() {
        GdkDisplay* display = gdk_display_get_default();
        GdkSeat* seat = display ? gdk_display_get_default_seat(display) : nullptr;
        GdkDevice* pointer = seat ? gdk_seat_get_pointer(seat) : nullptr;
        GdkWindow* root = gdk_get_default_root_window();
        if (!pointer || !root) return;
        int x = 0, y = 0;
        GdkModifierType mask{};
        gdk_window_get_device_position(root, pointer, &x, &y, &mask);
        uint32_t buttons = 0;
        if (mask & GDK_BUTTON1_MASK) buttons |= 1u;
        if (mask & GDK_BUTTON3_MASK) buttons |= 2u;
        if (mask & GDK_BUTTON2_MASK) buttons |= 4u;
        std::lock_guard<std::mutex> lock(desk_mutex);
        have_pointer = x11;
        pointer_x = x; pointer_y = y; pointer_buttons = buttons;
    }

    // GTK thread. SPI_GETWORKAREA's monitor: the primary one, or the first.
    void refresh_workarea() {
        GdkDisplay* display = gdk_display_get_default();
        if (!display) return;
        GdkMonitor* monitor = gdk_display_get_primary_monitor(display);
        if (!monitor && gdk_display_get_n_monitors(display) > 0) monitor = gdk_display_get_monitor(display, 0);
        if (!monitor) return;
        GdkRectangle r{};
        gdk_monitor_get_workarea(monitor, &r);
        std::lock_guard<std::mutex> lock(desk_mutex);
        workarea = r;
        have_workarea = r.width > 0 && r.height > 0;
    }

    // Runs fn on the GTK thread later (PostMessage semantics, also from the GTK thread itself).
    // Nothing is queued once shutdown has begun, so no job can outlive the GTK thread's drain.
    bool post(std::function<void()> fn) {
        std::lock_guard<std::mutex> gate(post_mutex);
        if (!accepting) return false;
        struct Job { Impl* self; std::function<void()> fn; };
        g_idle_add_full(G_PRIORITY_DEFAULT, [](gpointer p) -> gboolean {
            auto* job = static_cast<Job*>(p);
            if (!job->self->quitting.load()) job->fn();
            return G_SOURCE_REMOVE;
        }, new Job{this, std::move(fn)}, [](gpointer p) { delete static_cast<Job*>(p); });
        return true;
    }

    // A GTK-thread timer; fn returns true to run again. Removed at shutdown if still pending.
    void add_timer(guint interval_ms, std::function<bool()> fn) {
        struct Timer { Impl* self; std::function<bool()> fn; guint id = 0; };
        auto* t = new Timer{this, std::move(fn)};
        t->id = g_timeout_add_full(G_PRIORITY_DEFAULT, interval_ms, [](gpointer p) -> gboolean {
            auto* t = static_cast<Timer*>(p);
            const bool again = !t->self->quitting.load() && t->fn();
            if (!again) t->self->timers.erase(t->id);
            return again ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
        }, t, [](gpointer p) { delete static_cast<Timer*>(p); });
        timers.insert(t->id);
    }

    WindowEntry* entry_of(GtkWidget* w) {
        auto it = widget_to_id.find(w);
        if (it == widget_to_id.end()) return nullptr;
        auto e = windows.find(it->second);
        return e == windows.end() ? nullptr : e->second.get();
    }

    // The window's size on the desktop. Not GTK's allocation: on Wayland that only follows at
    // the next frame the desktop asks for, and input mapped with it went to the wrong place.
    static void client_size(const WindowEntry& entry, int& w, int& h) {
        if (GdkWindow* gw = gtk_widget_get_window(entry.window)) {
            w = gdk_window_get_width(gw);
            h = gdk_window_get_height(gw);
            return;
        }
        w = gtk_widget_get_allocated_width(entry.window);
        h = gtk_widget_get_allocated_height(entry.window);
    }

    // Where the frame is drawn in the window. Fullscreen: fitted and centred. Otherwise at its
    // runtime size x UI scale, never stretched: while an edge is dragged the host window runs
    // ahead of the runtime's, and stretching showed squashed content. Left-edge drags align it
    // to the right.
    WindowViewport frame_view(const WindowEntry& entry, int client_w, int client_h) const {
        const int sw = entry.surface_w ? static_cast<int>(entry.surface_w) : entry.bounds.width;
        const int sh = entry.surface_h ? static_cast<int>(entry.surface_h) : entry.bounds.height;
        if (entry.fullscreen || entry.bounds.width <= 0 || entry.bounds.height <= 0)
            return window_viewport(client_w, client_h, sw, sh, entry.fullscreen);
        const float k = drawn_scale.load();
        const float d = std::max(0.25f, frame_density.load());
        WindowViewport v{0, 0, entry.bounds.width * k, entry.bounds.height * k};
        if (entry.surface_w && entry.surface_h) {
            v.width = std::min(v.width, entry.surface_w / d * k);
            v.height = std::min(v.height, entry.surface_h / d * k);
        }
        if (entry.anchor_right) v.x = client_w - v.width;
        return v;
    }

    // Window-local desktop pixels -> window-local runtime points; false outside the frame.
    template<typename T> bool map_point(const WindowEntry& entry, T& x, T& y) const {
        int cw = 0, ch = 0; client_size(entry, cw, ch);
        const auto view = frame_view(entry, cw, ch);
        int mx = static_cast<int>(std::floor(x)), my = static_cast<int>(std::floor(y));
        int src_w = entry.bounds.width, src_h = entry.bounds.height;
        if (!entry.fullscreen) {
            const float k = drawn_scale.load();
            src_w = std::max(1, static_cast<int>(std::lround(view.width / k)));
            src_h = std::max(1, static_cast<int>(std::lround(view.height / k)));
        }
        const bool inside = viewport_point(view, src_w, src_h, mx, my);
        x = static_cast<T>(mx); y = static_cast<T>(my);
        return inside;
    }

    HostRect display_rect(const WindowEntry& entry) const {
        const float k = drawn_scale.load();
        HostRect r{static_cast<int>(std::lround(entry.bounds.x * k)), static_cast<int>(std::lround(entry.bounds.y * k)),
                   static_cast<int>(std::lround(entry.bounds.width * k)), static_cast<int>(std::lround(entry.bounds.height * k))};
        if (!entry.menu) return r;
        // A menu of a fullscreen window follows that window's fitted, centred picture.
        for (const auto& [id, parent] : windows) {
            if (!parent->fullscreen || parent->pid != entry.pid || !parent->window || parent->bounds.width <= 0) continue;
            int cw = 0, ch = 0; client_size(*parent, cw, ch);
            const auto view = window_viewport(cw, ch, parent->bounds.width, parent->bounds.height, true);
            const float scale = view.width / parent->bounds.width;
            r.x = parent->host.x + static_cast<int>(view.x + (entry.bounds.x - parent->bounds.x) * scale);
            r.y = parent->host.y + static_cast<int>(view.y + (entry.bounds.y - parent->bounds.y) * scale);
            r.w = static_cast<int>(entry.bounds.width * scale);
            r.h = static_cast<int>(entry.bounds.height * scale);
            break;
        }
        return r;
    }

    void apply_rect(WindowEntry& entry, const HostRect& r) {
        entry.applied = r;
        if (r.w > 0 && r.h > 0) gtk_window_resize(GTK_WINDOW(entry.window), r.w, r.h);
        if (x11 || entry.menu) gtk_window_move(GTK_WINDOW(entry.window), r.x, r.y);
    }

    void place_menus_of(uint32_t pid) {
        for (auto& [id, child] : windows) {
            if (!child->menu || child->pid != pid || !child->window) continue;
            apply_rect(*child, display_rect(*child));
            gtk_widget_queue_draw(child->window);
        }
    }

    void notify_action(uint64_t wid, proto::WindowActionKind kind, int32_t a1 = 0, int32_t a2 = 0) {
        if (!callbacks.on_window_action) return;
        proto::WindowActionEvent ev{};
        ev.window_id = wid;
        ev.action = static_cast<uint32_t>(kind);
        ev.arg1 = a1;
        ev.arg2 = a2;
        callbacks.on_window_action(ev);
    }

    // The runtime makes the Mac window fill its screen while the host window is fullscreen and
    // puts it back afterwards. Told outside the lock: the runtime answers by moving windows.
    static int64_t now_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // Whether the desktop is still carrying out our fullscreen requests. A request it ignores (no
    // window manager) or merges with the next one never gets its own answer: after a short while
    // stop waiting, or moves and sizes would never be reported again.
    static bool fullscreen_settling(WindowEntry& e) {
        if (e.fullscreen_requests > 0 && now_ms() >= e.fullscreen_settle_until_ms) e.fullscreen_requests = 0;
        return e.fullscreen_requests > 0;
    }

    // `request`: ask the desktop for it (false when following a change the desktop made).
    void toggle_fullscreen(uint64_t wid, bool request = true) {
        bool now = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mutex);
            auto it = windows.find(wid);
            if (it == windows.end() || it->second->menu || !it->second->window) return;
            auto& entry = *it->second;
            GtkWindow* win = GTK_WINDOW(entry.window);
            if (request) {
                fullscreen_settling(entry);
                entry.fullscreen_requests++;
                entry.fullscreen_settle_until_ms = now_ms() + 1500;
            }
            if (!entry.fullscreen) {
                entry.restored = entry.have_host ? entry.host : display_rect(entry);
                entry.fullscreen = true;
                gtk_window_fullscreen(win);
            } else {
                entry.fullscreen = false;
                gtk_window_unfullscreen(win);
                const auto display = display_rect(entry);
                apply_rect(entry, {entry.restored.x, entry.restored.y, display.w, display.h});
            }
            gtk_widget_queue_draw(entry.window);
            gtk_window_present(win);
            place_menus_of(entry.pid);
            now = entry.fullscreen;
        }
        notify_action(wid, now ? proto::WindowActionKind::Maximize : proto::WindowActionKind::Restore);
    }

    GdkCursor* cursor(const char* name) {
        if (!name) return nullptr;
        auto it = cursors.find(name);
        if (it != cursors.end()) return it->second;
        GdkCursor* c = gdk_cursor_new_from_name(gdk_display_get_default(), name);
        cursors[name] = c;
        return c;
    }

    // Resize band along the left, right and bottom edges of a guest-drawn window (the top is the
    // title bar: a press there in macOS moves the window). 0 = none.
    int edge_at(const WindowEntry& entry, double x, double y) const {
        if (!callbacks.on_resize || !entry.popup || entry.menu || entry.fullscreen) return 0;
        int cw = 0, ch = 0; client_size(entry, cw, ch);
        const int band = std::max(5, static_cast<int>(std::lround(4 * drawn_scale.load())));
        const bool l = x < band, r = x >= cw - band;
        const bool b = y >= ch - band && y > 52;
        if (b && l) return WMSZ_BOTTOMLEFT;
        if (b && r) return WMSZ_BOTTOMRIGHT;
        if (b) return WMSZ_BOTTOM;
        if (y > 52 && l) return WMSZ_LEFT;
        if (y > 52 && r) return WMSZ_RIGHT;
        return 0;
    }

    static GdkWindowEdge gdk_edge(int edge) {
        switch (edge) {
            case WMSZ_LEFT: return GDK_WINDOW_EDGE_WEST;
            case WMSZ_RIGHT: return GDK_WINDOW_EDGE_EAST;
            case WMSZ_BOTTOMLEFT: return GDK_WINDOW_EDGE_SOUTH_WEST;
            case WMSZ_BOTTOMRIGHT: return GDK_WINDOW_EDGE_SOUTH_EAST;
            default: return GDK_WINDOW_EDGE_SOUTH;
        }
    }

    static const char* edge_cursor(int edge) {
        switch (edge) {
            case WMSZ_LEFT: case WMSZ_RIGHT: return "ew-resize";
            case WMSZ_BOTTOM: return "ns-resize";
            case WMSZ_BOTTOMLEFT: return "nesw-resize";
            case WMSZ_BOTTOMRIGHT: return "nwse-resize";
            default: return nullptr;
        }
    }

    void report_resize(uint64_t wid, int phase, int edge, const HostRect& r) {
        if (!callbacks.on_resize) return;
        const float k = drawn_scale.load();
        callbacks.on_resize(wid, phase, edge, std::lround(r.x / k), std::lround(r.y / k),
                            std::lround(r.w / k), std::lround(r.h / k));
    }

    // The window manager owns a move or resize once it starts; GTK gets no release for it.
    // Poll the pointer until the button is up, then end it as Windows' WM_EXITSIZEMOVE does.
    void watch_move_end(uint64_t wid) {
        add_timer(40, [this, wid]() -> bool {
            int ended_edge = 0; HostRect last{};
            {
                std::lock_guard<std::recursive_mutex> lock(mutex);
                auto it = windows.find(wid);
                if (it == windows.end() || !it->second->window) return false;
                auto& e = *it->second;
                GdkWindow* gw = gtk_widget_get_window(e.window);
                GdkSeat* seat = gdk_display_get_default_seat(gdk_display_get_default());
                GdkModifierType mask{};
                if (gw && seat) gdk_window_get_device_position(gw, gdk_seat_get_pointer(seat), nullptr, nullptr, &mask);
                if (mask & (GDK_BUTTON1_MASK | GDK_BUTTON2_MASK | GDK_BUTTON3_MASK)) return true;
                e.in_move = false;
                e.applied = {-1, -1, -1, -1};   // the runtime's next geometry is applied as is
                if (e.sizing_edge) { ended_edge = e.sizing_edge; e.sizing_edge = 0; last = e.host; }
            }
            if (ended_edge) report_resize(wid, 2, ended_edge, last);
            return false;
        });
    }

    void send_button(uint64_t wid, double x, double y, int button, bool pressed, int clicks, guint state) {
        if (!callbacks.on_mouse_button) return;
        proto::InputMouseButtonEvent ev{};
        ev.window_id = wid;
        ev.button = static_cast<uint8_t>(button);
        ev.pressed = pressed ? 1 : 0;
        ev.clicks = static_cast<uint16_t>(clicks);
        ev.modifiers = modifiers_of(state);
        {
            std::lock_guard<std::recursive_mutex> lock(mutex);
            auto it = windows.find(wid);
            if (it == windows.end()) return;
            int mx = static_cast<int>(x), my = static_cast<int>(y);
            if (!map_point(*it->second, mx, my) && pressed) return;
            ev.x = mx; ev.y = my;
        }
        callbacks.on_mouse_button(ev);
    }

    // ---- GTK signal handlers (GTK thread) ----

    static gboolean on_draw(GtkWidget* w, cairo_t* cr, gpointer data) {
        auto* self = static_cast<Impl*>(data);
        std::lock_guard<std::recursive_mutex> lock(self->mutex);
        WindowEntry* e = self->entry_of(w);
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        cairo_set_source_rgba(cr, 0, 0, 0, e && e->fullscreen ? 1.0 : 0.0);
        cairo_paint(cr);
        if (!e || !e->surface) return TRUE;
        int cw = 0, ch = 0; client_size(*e, cw, ch);
        const auto view = self->frame_view(*e, cw, ch);
        if (view.width <= 0 || view.height <= 0) return TRUE;
        cairo_translate(cr, view.x, view.y);
        cairo_scale(cr, view.width / e->surface_w, view.height / e->surface_h);
        cairo_set_source_surface(cr, e->surface, 0, 0);
        // Scaled windows (Mac app size, fullscreen, HiDPI frames): bilinear, not blocky pixels.
        cairo_pattern_set_filter(cairo_get_source(cr),
            view.width == static_cast<float>(e->surface_w) ? CAIRO_FILTER_FAST : CAIRO_FILTER_GOOD);
        cairo_rectangle(cr, 0, 0, e->surface_w, e->surface_h);
        cairo_fill(cr);
        return TRUE;
    }

    static gboolean on_delete(GtkWidget* w, GdkEvent*, gpointer data) {
        auto* self = static_cast<Impl*>(data);
        uint64_t wid = 0;
        { std::lock_guard<std::recursive_mutex> lock(self->mutex);
          if (auto* e = self->entry_of(w)) wid = e->window_id; }
        if (wid) self->notify_action(wid, proto::WindowActionKind::Close);
        return TRUE;   // the app decides; its window goes when the runtime destroys it
    }

    static gboolean on_focus(GtkWidget* w, GdkEventFocus* ev, gpointer data) {
        auto* self = static_cast<Impl*>(data);
        uint64_t wid = 0;
        { std::lock_guard<std::recursive_mutex> lock(self->mutex);
          if (auto* e = self->entry_of(w)) {
              wid = e->window_id; e->focused = ev->in != 0;
              if (!ev->in) { e->held_keys.clear(); e->caption_pressed = false; e->swallow_left_release = false; }
          } }
        if (!wid) return FALSE;
        if (ev->in) {
            self->notify_action(wid, proto::WindowActionKind::Focus);
        } else if (self->callbacks.on_focus_lost) {
            // Focus moving to another app window keeps keys held; anything else releases them.
            // Which window gets it is only known once the desktop has moved it, so look shortly.
            self->add_timer(80, [self, wid]() -> bool {
                bool to_own = false;
                { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                  for (const auto& [id, e] : self->windows)
                      if (e->window && gtk_window_is_active(GTK_WINDOW(e->window))) { to_own = true; break; } }
                if (!to_own) self->callbacks.on_focus_lost(wid);
                return false;
            });
        }
        return FALSE;
    }

    static gboolean on_window_state(GtkWidget* w, GdkEventWindowState* ev, gpointer data) {
        auto* self = static_cast<Impl*>(data);
        uint64_t wid = 0;
        bool desktop_toggled = false;
        { std::lock_guard<std::recursive_mutex> lock(self->mutex);
          auto* e = self->entry_of(w);
          if (!e) return FALSE;
          wid = e->window_id;
          e->iconified = (ev->new_window_state & GDK_WINDOW_STATE_ICONIFIED) != 0;
          // The desktop took the window out of (or into) fullscreen itself: follow it.
          if (ev->changed_mask & GDK_WINDOW_STATE_FULLSCREEN) {
              const bool fs = (ev->new_window_state & GDK_WINDOW_STATE_FULLSCREEN) != 0;
              if (fullscreen_settling(*e)) e->fullscreen_requests--;   // one of ours landed
              else desktop_toggled = fs != e->fullscreen && !e->menu;
          } }
        if (desktop_toggled) self->toggle_fullscreen(wid, false);
        return FALSE;
    }

    static gboolean on_configure(GtkWidget* w, GdkEventConfigure* ev, gpointer data) {
        auto* self = static_cast<Impl*>(data);
        uint64_t wid = 0;
        int edge = 0; bool report_size = false, report_move = false;
        HostRect r{};
        {
            std::lock_guard<std::recursive_mutex> lock(self->mutex);
            auto* e = self->entry_of(w);
            if (!e) return FALSE;
            wid = e->window_id;
            r = {ev->x, ev->y, ev->width, ev->height};
            if (GdkWindow* gw = gtk_widget_get_window(w)) {
                GdkRectangle frame{};
                gdk_window_get_frame_extents(gw, &frame);   // what gtk_window_move places
                r.x = frame.x; r.y = frame.y;
            }
            const HostRect before = e->host;
            const bool first = !e->have_host;
            e->host = r; e->have_host = true;
            if (e->fullscreen) self->place_menus_of(e->pid);
            edge = e->sizing_edge;
            // Sizes the desktop chose itself (tiling, maximize, snapping) go to the runtime,
            // which resizes the Mac window to match. Not our own requests, not an edge drag
            // (its own path), not fullscreen. Each imposed size is reported once.
            // Never while the desktop is still carrying out a fullscreen change (its in-between
            // sizes are not the user's), nor a Move during an edge drag (the runtime's resize
            // follows the edge from the position the drag started at).
            const bool settling = fullscreen_settling(*e);
            const bool own = r.w == e->applied.w && r.h == e->applied.h;
            if (!first && !own && !settling && !e->in_move && !e->fullscreen && !e->menu && !e->iconified &&
                (r.w != e->reported_w || r.h != e->reported_h)) {
                report_size = true;
                e->reported_w = r.w; e->reported_h = r.h;
            }
            report_move = self->x11 && !first && !settling && !e->sizing_edge && !e->fullscreen && !e->menu &&
                          (r.x != before.x || r.y != before.y);
            if (report_size || report_move || edge) gtk_widget_queue_draw(w);
        }
        const float k = self->drawn_scale.load();
        if (edge) self->report_resize(wid, 1, edge, r);
        if (report_move) self->notify_action(wid, proto::WindowActionKind::Move, std::lround(r.x / k), std::lround(r.y / k));
        if (report_size) self->notify_action(wid, proto::WindowActionKind::Resize, std::lround(r.w / k), std::lround(r.h / k));
        return FALSE;
    }

    static gboolean on_motion(GtkWidget* w, GdkEventMotion* ev, gpointer data) {
        auto* self = static_cast<Impl*>(data);
        uint64_t wid = 0;
        bool start_drag = false;
        proto::InputMouseButtonEvent release{};
        proto::InputMouseMoveEvent move{};
        {
            std::lock_guard<std::recursive_mutex> lock(self->mutex);
            auto* e = self->entry_of(w);
            if (!e) return FALSE;
            wid = e->window_id;
            if (!(ev->state & GDK_BUTTON1_MASK)) e->caption_pressed = e->swallow_left_release = false;   // release lost
            if (e->caption_pressed) {
                // Past the drag threshold: the press becomes a native window move.
                int threshold = 8;
                g_object_get(gtk_widget_get_settings(w), "gtk-dnd-drag-threshold", &threshold, nullptr);
                if (std::hypot(ev->x_root - e->caption_root_x, ev->y_root - e->caption_root_y) >= threshold) {
                    e->caption_pressed = false;
                    e->in_move = true;
                    release = e->caption_event;
                    release.pressed = 0;
                    start_drag = true;
                }
            }
            if (!start_drag) {
                const char* want = (ev->state & GDK_BUTTON1_MASK) ? e->cursor_name : edge_cursor(self->edge_at(*e, ev->x, ev->y));
                if (want != e->cursor_name) {
                    e->cursor_name = want;
                    if (GdkWindow* gw = gtk_widget_get_window(w)) gdk_window_set_cursor(gw, self->cursor(want));
                }
                move.window_id = wid;
                int mx = static_cast<int>(ev->x), my = static_cast<int>(ev->y);
                self->map_point(*e, mx, my);
                move.x = mx; move.y = my;
                move.modifiers = modifiers_of(ev->state);
            }
        }
        if (start_drag) {
            if (self->callbacks.on_mouse_button) self->callbacks.on_mouse_button(release);
            gtk_window_begin_move_drag(GTK_WINDOW(w), 1, static_cast<int>(ev->x_root), static_cast<int>(ev->y_root), ev->time);
            self->watch_move_end(wid);
            return TRUE;
        }
        if (self->callbacks.on_mouse_move) self->callbacks.on_mouse_move(move);
        return TRUE;
    }

    static gboolean on_button(GtkWidget* w, GdkEventButton* ev, gpointer data) {
        auto* self = static_cast<Impl*>(data);
        // GTK repeats a double click as its own event after the second press: the click count
        // is worked out on the presses themselves (Windows' DBLCLK), so these are dropped.
        if (ev->type == GDK_2BUTTON_PRESS || ev->type == GDK_3BUTTON_PRESS) return TRUE;
        const bool pressed = ev->type == GDK_BUTTON_PRESS;
        const int button = gdk_button_index(ev->button);
        if (button < 0) return FALSE;
        uint64_t wid = 0;
        int clicks = 1;
        bool popup = false, caption_release = false;
        int edge = 0;
        HostRect host{};
        {
            std::lock_guard<std::recursive_mutex> lock(self->mutex);
            auto* e = self->entry_of(w);
            if (!e) return FALSE;
            wid = e->window_id;
            popup = e->popup && !e->menu;
            if (!pressed && button == 0 && e->swallow_left_release) {
                e->swallow_left_release = false;   // its press never reached the app
                return TRUE;
            }
            if (!pressed && e->caption_pressed && button == 0) {
                e->caption_pressed = false;   // released in place: a click on the title bar
                caption_release = true;
            }
            if (pressed) {
                int dbl_time = 400, dbl_dist = 5;
                g_object_get(gtk_widget_get_settings(w), "gtk-double-click-time", &dbl_time,
                             "gtk-double-click-distance", &dbl_dist, nullptr);
                const bool again = e->last_click_button == button && e->click_count == 1 &&
                    ev->time - e->last_click_time <= static_cast<guint32>(dbl_time) &&
                    std::abs(ev->x - e->last_click_x) <= dbl_dist && std::abs(ev->y - e->last_click_y) <= dbl_dist;
                clicks = e->click_count = again ? 2 : 1;
                e->last_click_button = button; e->last_click_time = ev->time;
                e->last_click_x = ev->x; e->last_click_y = ev->y;
                if (button == 0) e->swallow_left_release = false;   // a new press: any old one is over
                if (popup && button == 0) edge = self->edge_at(*e, ev->x, ev->y);
                if (edge) {
                    e->in_move = true;
                    e->sizing_edge = edge;
                    e->anchor_right = edge == WMSZ_LEFT || edge == WMSZ_BOTTOMLEFT;
                    host = e->host;
                }
            }
        }
        if (caption_release) {
            send_button_raw(self, wid, ev, false, 1);
            return TRUE;
        }
        if (edge) {
            // A borderless window has no frame to grab: the desktop's own resize for that edge.
            self->report_resize(wid, 0, edge, host);
            gtk_window_begin_resize_drag(GTK_WINDOW(w), gdk_edge(edge), ev->button,
                                         static_cast<int>(ev->x_root), static_cast<int>(ev->y_root), ev->time);
            self->watch_move_end(wid);
            return TRUE;
        }
        if (pressed && popup && button == 0 && self->callbacks.hit_caption) {
            int mx = static_cast<int>(ev->x), my = static_cast<int>(ev->y);
            bool inside = false, fullscreen = false;
            { std::lock_guard<std::recursive_mutex> lock(self->mutex);
              auto it = self->windows.find(wid);
              if (it == self->windows.end()) return TRUE;
              inside = self->map_point(*it->second, mx, my);
              fullscreen = it->second->fullscreen; }
            int ht = inside ? self->callbacks.hit_caption(wid, mx, my) : 0;
            if (fullscreen && ht == HTCAPTION) ht = 0;
            if (ht == HTTRANSPARENT || ht == HTCLOSE || ht == HTMINBUTTON || ht == HTMAXBUTTON) {
                // The host's own press: its release must not reach the app either.
                { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                  if (auto it = self->windows.find(wid); it != self->windows.end()) it->second->swallow_left_release = true; }
                if (ht == HTMINBUTTON) gtk_window_iconify(GTK_WINDOW(w));
                if (ht == HTMAXBUTTON) self->toggle_fullscreen(wid);
                return TRUE;
            }
            if (ht == HTCAPTION) {
                // The press goes to the app at once (a toolbar button reacts on press). Moving
                // past the drag threshold releases it in the app and moves the window; a
                // release in place goes to the app (a click).
                proto::InputMouseButtonEvent press{};
                press.window_id = wid; press.x = mx; press.y = my; press.button = 0;
                press.pressed = 1; press.clicks = 1; press.modifiers = modifiers_of(ev->state);
                { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                  auto it = self->windows.find(wid);
                  if (it == self->windows.end()) return TRUE;
                  auto& e = *it->second;
                  e.caption_pressed = true; e.caption_root_x = ev->x_root; e.caption_root_y = ev->y_root;
                  e.caption_event = press; }
                if (self->callbacks.on_mouse_button) self->callbacks.on_mouse_button(press);
                return TRUE;
            }
        }
        send_button_raw(self, wid, ev, pressed, pressed ? clicks : 1);
        return TRUE;
    }

    static void send_button_raw(Impl* self, uint64_t wid, GdkEventButton* ev, bool pressed, int clicks) {
        self->send_button(wid, ev->x, ev->y, gdk_button_index(ev->button), pressed, clicks, ev->state);
    }

    static gboolean on_scroll(GtkWidget* w, GdkEventScroll* ev, gpointer data) {
        auto* self = static_cast<Impl*>(data);
        if (!self->callbacks.on_scroll) return TRUE;
        double dy = 0;
        switch (ev->direction) {
            case GDK_SCROLL_UP: dy = 1; break;
            case GDK_SCROLL_DOWN: dy = -1; break;
            case GDK_SCROLL_SMOOTH: dy = -ev->delta_y; break;   // GDK: positive is down
            default: return TRUE;
        }
        if (dy == 0) return TRUE;
        proto::InputScrollEvent out{};
        {
            std::lock_guard<std::recursive_mutex> lock(self->mutex);
            auto* e = self->entry_of(w);
            if (!e) return FALSE;
            out.window_id = e->window_id;
            int mx = static_cast<int>(ev->x), my = static_cast<int>(ev->y);
            if (!self->map_point(*e, mx, my)) return TRUE;
            out.x = mx; out.y = my;
        }
        out.delta_y = static_cast<float>(dy);
        out.modifiers = modifiers_of(ev->state);
        self->callbacks.on_scroll(out);
        return TRUE;
    }

    static gboolean on_key(GtkWidget* w, GdkEventKey* ev, gpointer data) {
        auto* self = static_cast<Impl*>(data);
        const bool pressed = ev->type == GDK_KEY_PRESS;
        const uint16_t code = static_cast<uint16_t>(ev->hardware_keycode >= 8 ? ev->hardware_keycode - 8 : 0);
        const uint32_t vk = evdev_to_vk(code);
        if (!vk) return TRUE;
        uint64_t wid = 0;
        bool repeat = false, toggle = false, consume = false;
        {
            std::lock_guard<std::recursive_mutex> lock(self->mutex);
            auto* e = self->entry_of(w);
            if (!e) return FALSE;
            wid = e->window_id;
            repeat = pressed && e->held_keys.count(code);
            if (pressed) e->held_keys.insert(code); else e->held_keys.erase(code);
            const bool alt_return = vk == VK_RETURN && (ev->state & GDK_MOD1_MASK);
            if (vk == VK_F11 || alt_return) {
                toggle = pressed && !repeat && !e->menu;
                consume = true;
            } else if (vk == VK_ESCAPE) {
                consume = e->fullscreen || e->suppress_escape_release;
                toggle = e->fullscreen && pressed;
                if (toggle) e->suppress_escape_release = true;
                if (!pressed) e->suppress_escape_release = false;
            }
        }
        if (toggle) self->toggle_fullscreen(wid);
        if (consume) return TRUE;
        if (self->callbacks.on_key) {
            proto::InputKeyEvent out{};
            out.window_id = wid;
            out.vk_code = vk;
            out.mac_keycode = vk_to_mac_keycode(vk);
            out.modifiers = modifiers_of(ev->state);
            out.pressed = pressed ? 1 : 0;
            out.repeat = repeat ? 1 : 0;
            self->callbacks.on_key(out);
        }
        return TRUE;
    }

    static void on_drop(GtkWidget* w, GdkDragContext* ctx, gint, gint, GtkSelectionData* data,
                        guint, guint time, gpointer user) {
        auto* self = static_cast<Impl*>(user);
        uint64_t wid = 0;
        { std::lock_guard<std::recursive_mutex> lock(self->mutex);
          if (auto* e = self->entry_of(w)) wid = e->window_id; }
        std::vector<std::wstring> paths;
        if (gchar** uris = gtk_selection_data_get_uris(data)) {
            for (int i = 0; uris[i] && paths.size() < 64; ++i) {
                gchar* file = g_filename_from_uri(uris[i], nullptr, nullptr);
                if (!file) continue;
                gchar* utf8 = g_filename_to_utf8(file, -1, nullptr, nullptr, nullptr);
                if (utf8) paths.push_back(utf8_to_wide(utf8));
                g_free(utf8);
                g_free(file);
            }
            g_strfreev(uris);
        }
        gtk_drag_finish(ctx, !paths.empty(), FALSE, time);
        if (wid && !paths.empty() && self->callbacks.on_files_dropped) self->callbacks.on_files_dropped(wid, paths);
    }

    // ---- window lifecycle (GTK thread) ----

    GtkWidget* parent_window_for(const WindowEntry& entry) const {
        GtkWidget* best = nullptr;
        for (const auto& [id, e] : windows) {
            if (e->menu || e->pid != entry.pid || !e->window) continue;
            if (!best || e->focused) best = e->window;
        }
        return best;
    }

    void handle_create_or_update(const proto::WindowDescriptor& desc, const std::string& title) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(desc.window_id);
        if (it == windows.end()) {
            auto entry = std::make_unique<WindowEntry>();
            entry->window_id = desc.window_id;
            entry->pid = desc.pid;
            entry->title = title;
            entry->bounds = desc.bounds;
            entry->visible = desc.visible != 0;
            entry->popup = (desc.style_flags & (1u << 3)) != 0;
            entry->menu = (desc.style_flags & (1u << 6)) != 0;

            GtkWidget* w = gtk_window_new(entry->menu ? GTK_WINDOW_POPUP : GTK_WINDOW_TOPLEVEL);
            GtkWindow* win = GTK_WINDOW(w);
            gtk_window_set_title(win, title.empty() ? "macOS Application (LSM)" : title.c_str());
            if (entry->popup || entry->menu) gtk_window_set_decorated(win, FALSE);
            if (entry->menu) {
                gtk_window_set_type_hint(win, GDK_WINDOW_TYPE_HINT_POPUP_MENU);
                gtk_window_set_accept_focus(win, FALSE);
                gtk_window_set_focus_on_map(win, FALSE);
                if (GtkWidget* parent = parent_window_for(*entry)) gtk_window_set_transient_for(win, GTK_WINDOW(parent));
            }
            // The window's shape comes from its own pixels (transparent corners cut by the
            // streamer to macOS's radius): an alpha visual where the desktop composites.
            if (GdkVisual* rgba = gdk_screen_get_rgba_visual(gtk_widget_get_screen(w)))
                gtk_widget_set_visual(w, rgba);
            gtk_widget_set_app_paintable(w, TRUE);
            gtk_widget_add_events(w, GDK_POINTER_MOTION_MASK | GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                                     GDK_SMOOTH_SCROLL_MASK | GDK_SCROLL_MASK | GDK_KEY_PRESS_MASK |
                                     GDK_KEY_RELEASE_MASK | GDK_FOCUS_CHANGE_MASK | GDK_STRUCTURE_MASK);
            g_signal_connect(w, "draw", G_CALLBACK(on_draw), this);
            g_signal_connect(w, "delete-event", G_CALLBACK(on_delete), this);
            g_signal_connect(w, "focus-in-event", G_CALLBACK(on_focus), this);
            g_signal_connect(w, "focus-out-event", G_CALLBACK(on_focus), this);
            g_signal_connect(w, "window-state-event", G_CALLBACK(on_window_state), this);
            g_signal_connect(w, "configure-event", G_CALLBACK(on_configure), this);
            g_signal_connect(w, "motion-notify-event", G_CALLBACK(on_motion), this);
            g_signal_connect(w, "button-press-event", G_CALLBACK(on_button), this);
            g_signal_connect(w, "button-release-event", G_CALLBACK(on_button), this);
            g_signal_connect(w, "scroll-event", G_CALLBACK(on_scroll), this);
            g_signal_connect(w, "key-press-event", G_CALLBACK(on_key), this);
            g_signal_connect(w, "key-release-event", G_CALLBACK(on_key), this);
            if (!entry->menu) {
                static GtkTargetEntry uri_target{const_cast<gchar*>("text/uri-list"), 0, 0};
                gtk_drag_dest_set(w, GTK_DEST_DEFAULT_ALL, &uri_target, 1, GDK_ACTION_COPY);
                g_signal_connect(w, "drag-data-received", G_CALLBACK(on_drop), this);
            }
            entry->window = w;
            widget_to_id[w] = desc.window_id;
            auto& e = *entry;
            windows[desc.window_id] = std::move(entry);

            HostRect display = display_rect(e);
            if (display.w <= 0 || display.h <= 0) { display.w = 800; display.h = 600; }
            gtk_window_set_default_size(win, display.w, display.h);
            apply_rect(e, display);
            if (e.visible) {
                gtk_widget_show(w);
                if (!e.menu) gtk_window_present(win);
            }
        } else {
            auto& entry = *it->second;
            // The window list arrives ~10x a second, mostly unchanged: touch the window only for
            // real changes, and never reposition it while the user is moving or sizing it.
            if (entry.title != title) {
                entry.title = title;
                gtk_window_set_title(GTK_WINDOW(entry.window), title.c_str());
            }
            entry.visible = desc.visible != 0;
            const bool moved = entry.bounds.x != desc.bounds.x || entry.bounds.y != desc.bounds.y ||
                               entry.bounds.width != desc.bounds.width || entry.bounds.height != desc.bounds.height;
            entry.bounds = desc.bounds;
            const auto display = display_rect(entry);
            if (!entry.in_move && !entry.fullscreen && !(display == entry.applied)) apply_rect(entry, display);
            const bool settled = !entry.in_move && entry.anchor_right;
            if (!entry.in_move) entry.anchor_right = false;   // an edge drag has settled
            if (moved || settled) gtk_widget_queue_draw(entry.window);
            if (!entry.visible) gtk_widget_hide(entry.window);
            else if (!gtk_widget_get_visible(entry.window)) gtk_widget_show(entry.window);
        }
    }

    void handle_destroy(uint64_t wid) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(wid);
        if (it == windows.end()) return;
        GtkWidget* w = it->second->window;
        widget_to_id.erase(w);
        windows.erase(it);
        if (w) gtk_widget_destroy(w);
    }

    void flush_damage(uint64_t wid) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(wid);
        if (it == windows.end() || !it->second->window) return;
        auto& e = *it->second;
        e.redraw_posted = false;
        if (e.full_redraw) {
            e.full_redraw = false;
            e.damage_x0 = e.damage_y0 = e.damage_x1 = e.damage_y1 = 0;
            gtk_widget_queue_draw(e.window);
            return;
        }
        if (e.damage_x1 <= e.damage_x0 || e.damage_y1 <= e.damage_y0 || !e.surface_w || !e.surface_h) return;
        int cw = 0, ch = 0; client_size(e, cw, ch);
        const auto view = frame_view(e, cw, ch);
        const double sx = view.width / e.surface_w, sy = view.height / e.surface_h;
        const int x0 = static_cast<int>(std::floor(view.x + e.damage_x0 * sx)) - 1;
        const int y0 = static_cast<int>(std::floor(view.y + e.damage_y0 * sy)) - 1;
        const int x1 = static_cast<int>(std::ceil(view.x + e.damage_x1 * sx)) + 1;
        const int y1 = static_cast<int>(std::ceil(view.y + e.damage_y1 * sy)) + 1;
        e.damage_x0 = e.damage_y0 = e.damage_x1 = e.damage_y1 = 0;
        gtk_widget_queue_draw_area(e.window, x0, y0, x1 - x0, y1 - y0);
    }
};

RootlessCompositor::RootlessCompositor() : impl_(std::make_unique<Impl>()) {}
RootlessCompositor::~RootlessCompositor() { stop(); }

void RootlessCompositor::set_ui_scale(float scale) {
    const float k = std::clamp(scale, 1.0f, 3.0f);
    if (impl_->ui_scale.exchange(k) == k) return;
    Impl* impl = impl_.get();
    // Geometry only arrives when a window changes in the runtime: apply the new scale to the
    // open windows now (size, drawing and input mapping together).
    if (!impl->post([impl] {
            std::lock_guard<std::recursive_mutex> lock(impl->mutex);
            impl->drawn_scale.store(impl->ui_scale.load());
            for (auto& [id, entry] : impl->windows) {
                if (!entry->window) continue;
                if (!entry->in_move && !entry->fullscreen) impl->apply_rect(*entry, impl->display_rect(*entry));
                gtk_widget_queue_draw(entry->window);
            }
        }))
        impl->drawn_scale.store(k);   // before start(): no windows yet
}
float RootlessCompositor::ui_scale() const { return impl_->drawn_scale.load(); }

void RootlessCompositor::set_frame_density(float pixels_per_point) {
    if (pixels_per_point > 0.1f && pixels_per_point < 8.0f) impl_->frame_density.store(pixels_per_point);
}

void RootlessCompositor::set_fullscreen(uint64_t window_id, bool on) {
    Impl* impl = impl_.get();
    impl->post([impl, window_id, on] {
        bool differs = false;
        { std::lock_guard<std::recursive_mutex> lock(impl->mutex);
          auto it = impl->windows.find(window_id);
          differs = it != impl->windows.end() && !it->second->menu && it->second->window && it->second->fullscreen != on; }
        if (differs) impl->toggle_fullscreen(window_id);
    });
}

bool RootlessCompositor::window_screen_rect(uint64_t window_id, int& left, int& top, int& right, int& bottom) const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    // Wayland never tells a client where its windows are.
    if (!impl_->x11) return false;
    auto it = impl_->windows.find(window_id);
    if (it == impl_->windows.end()) return false;
    const auto& e = *it->second;
    if (!e.window || !e.visible || e.iconified || !e.have_host) return false;
    left = e.host.x; top = e.host.y; right = e.host.x + e.host.w; bottom = e.host.y + e.host.h;
    return true;
}

bool RootlessCompositor::pointer_state(int& x, int& y, uint32_t& buttons) const {
    bool on_gtk_thread = false;
    {
        std::lock_guard<std::mutex> lock(impl_->desk_mutex);
        on_gtk_thread = impl_->running.load() && impl_->gtk_thread_id == std::this_thread::get_id();
    }
    // Input callbacks run on the GTK thread: they see the pointer as it is now.
    if (on_gtk_thread) impl_->refresh_pointer();
    std::lock_guard<std::mutex> lock(impl_->desk_mutex);
    buttons = impl_->pointer_buttons;
    if (!impl_->have_pointer) return false;
    x = impl_->pointer_x; y = impl_->pointer_y;
    return true;
}

bool RootlessCompositor::work_area(int& left, int& top, int& right, int& bottom) const {
    std::lock_guard<std::mutex> lock(impl_->desk_mutex);
    if (!impl_->have_workarea) return false;
    const GdkRectangle& r = impl_->workarea;
    left = r.x; top = r.y; right = r.x + r.width; bottom = r.y + r.height;
    return true;
}

bool RootlessCompositor::start(InputCallbacks callbacks, std::string& err) {
    if (impl_->running.load()) return true;
    if (impl_->gtk_thread.joinable()) impl_->gtk_thread.join();
    impl_->callbacks = std::move(callbacks);
    impl_->quitting.store(false);

    std::promise<std::string> ready;
    auto ready_future = ready.get_future();
    Impl* impl = impl_.get();
    impl_->gtk_thread = std::thread([impl, &ready]() {
        // Absolute window placement needs X11; Wayland-only desktops still work (see the top).
        gdk_set_allowed_backends("x11,*");
        if (!gtk_init_check(nullptr, nullptr)) {
            ready.set_value("GTK could not open a display (is DISPLAY or WAYLAND_DISPLAY set?)");
            return;
        }
        GdkDisplay* display = gdk_display_get_default();
#ifdef GDK_WINDOWING_X11
        impl->x11 = GDK_IS_X11_DISPLAY(display);
#endif
        impl->backend_name = std::string("GTK3/Cairo on ") + (impl->x11 ? "X11" : "Wayland");
        { std::lock_guard<std::mutex> desk(impl->desk_mutex); impl->gtk_thread_id = std::this_thread::get_id(); }
        impl->refresh_pointer();
        impl->refresh_workarea();
        // The runtime's menu bar strip follows the pointer (40 ms, as its own loop); the work
        // area changes rarely (a panel moved), so once a second.
        impl->add_timer(40, [impl]() -> bool {
            impl->refresh_pointer();
            if (++impl->desk_ticks % 25 == 0) impl->refresh_workarea();
            return true;
        });
        { std::lock_guard<std::mutex> gate(impl->post_mutex); impl->accepting = true; }
        impl->running.store(true);
        ready.set_value({});

        gtk_main();

        // Shutdown: accept no more work, drop pending timers, forget the windows before
        // destroying them (their last events then find nothing), and run what is still queued
        // (posted jobs see `quitting` and only free themselves).
        impl->quitting.store(true);
        { std::lock_guard<std::mutex> gate(impl->post_mutex); impl->accepting = false; }
        for (guint id : impl->timers) g_source_remove(id);
        impl->timers.clear();
        { std::lock_guard<std::mutex> desk(impl->desk_mutex); impl->have_pointer = impl->have_workarea = false; }
        std::unordered_map<uint64_t, std::unique_ptr<WindowEntry>> closing;
        {
            std::lock_guard<std::recursive_mutex> lock(impl->mutex);
            closing.swap(impl->windows);
            impl->widget_to_id.clear();
        }
        for (auto& [id, entry] : closing) if (entry->window) gtk_widget_destroy(entry->window);
        closing.clear();
        for (auto& [name, c] : impl->cursors) if (c) g_object_unref(c);
        impl->cursors.clear();
        while (g_main_context_iteration(nullptr, FALSE)) {}
        impl->running.store(false);
    });

    err = ready_future.get();
    if (!err.empty()) {
        impl_->gtk_thread.join();
        return false;
    }
    return true;
}

void RootlessCompositor::stop() {
    if (impl_->running.load()) {
        Impl* impl = impl_.get();
        impl->post([impl] { impl->quitting.store(true); gtk_main_quit(); });
    }
    if (impl_->gtk_thread.joinable()) impl_->gtk_thread.join();
}

bool RootlessCompositor::is_running() const noexcept { return impl_->running.load(); }

std::string RootlessCompositor::gpu_adapter_name() const { return impl_->backend_name; }

bool RootlessCompositor::create_or_update_window(const proto::WindowDescriptor& desc, const std::string& title) {
    Impl* impl = impl_.get();
    return impl->post([impl, payload = CreateUpdatePayload{desc, title}] {
        impl->handle_create_or_update(payload.desc, payload.title);
    });
}

bool RootlessCompositor::destroy_window(uint64_t window_id) {
    Impl* impl = impl_.get();
    return impl->post([impl, window_id] { impl->handle_destroy(window_id); });
}

bool RootlessCompositor::present_bgra_frame(uint64_t window_id, uint32_t width, uint32_t height,
                                            uint32_t stride, const uint8_t* bgra_pixels,
                                            uint32_t dirty_x, uint32_t dirty_y,
                                            uint32_t dirty_w, uint32_t dirty_h) {
    if (!bgra_pixels || width == 0 || height == 0 || stride < width * 4u) return false;
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    auto it = impl_->windows.find(window_id);
    if (it == impl_->windows.end()) return false;
    auto& e = *it->second;

    bool partial = dirty_w > 0 && dirty_h > 0 && dirty_x + dirty_w <= width && dirty_y + dirty_h <= height &&
                   e.frames_presented > 0;
    if (!e.surface || e.surface_w != width || e.surface_h != height) {
        if (e.surface) cairo_surface_destroy(e.surface);
        // ARGB32 is premultiplied BGRA in memory on little-endian hosts: the frame's own layout.
        e.surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, static_cast<int>(width), static_cast<int>(height));
        if (cairo_surface_status(e.surface) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(e.surface);
            e.surface = nullptr; e.surface_w = e.surface_h = 0;
            return false;
        }
        e.surface_w = width; e.surface_h = height;
        e.full_redraw = true;
        partial = false;
    }
    if (!partial) { dirty_x = 0; dirty_y = 0; dirty_w = width; dirty_h = height; }

    cairo_surface_flush(e.surface);
    uint8_t* dst = cairo_image_surface_get_data(e.surface);
    const size_t dst_stride = static_cast<size_t>(cairo_image_surface_get_stride(e.surface));
    const size_t row_bytes = static_cast<size_t>(dirty_w) * 4u;
    for (uint32_t row = 0; row < dirty_h; ++row) {
        const size_t y = dirty_y + row;
        std::memcpy(dst + y * dst_stride + dirty_x * 4u, bgra_pixels + y * stride + dirty_x * 4u, row_bytes);
    }
    cairo_surface_mark_dirty_rectangle(e.surface, static_cast<int>(dirty_x), static_cast<int>(dirty_y),
                                       static_cast<int>(dirty_w), static_cast<int>(dirty_h));
    e.frames_presented++;

    // Damage collects until the GTK thread draws: one redraw for however many frames arrived.
    const int x1 = static_cast<int>(dirty_x + dirty_w), y1 = static_cast<int>(dirty_y + dirty_h);
    if (e.damage_x1 <= e.damage_x0 || e.damage_y1 <= e.damage_y0) {
        e.damage_x0 = static_cast<int>(dirty_x); e.damage_y0 = static_cast<int>(dirty_y);
        e.damage_x1 = x1; e.damage_y1 = y1;
    } else {
        e.damage_x0 = std::min(e.damage_x0, static_cast<int>(dirty_x));
        e.damage_y0 = std::min(e.damage_y0, static_cast<int>(dirty_y));
        e.damage_x1 = std::max(e.damage_x1, x1);
        e.damage_y1 = std::max(e.damage_y1, y1);
    }
    if (!e.redraw_posted) {
        Impl* impl = impl_.get();
        e.redraw_posted = impl->post([impl, window_id] { impl->flush_damage(window_id); });
    }
    return true;
}

RootlessCompositor::PerfMetrics RootlessCompositor::benchmark_present(uint32_t width, uint32_t height,
                                                                      uint32_t frame_count,
                                                                      bool dirty_rect_only) {
    PerfMetrics m{};
    if (!impl_->running.load() || frame_count == 0) return m;

    const uint64_t bench_wid = 88888;
    proto::WindowDescriptor desc{};
    desc.window_id = bench_wid;
    desc.pid = static_cast<uint32_t>(getpid());
    desc.bounds = {40, 40, static_cast<int32_t>(width), static_cast<int32_t>(height)};
    desc.visible = 1;
    create_or_update_window(desc, "LSM Compositor Benchmark");
    for (int i = 0; i < 100; ++i) {   // until the GTK thread has made it
        { std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
          if (impl_->windows.count(bench_wid)) break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4u, 0xCC);
    std::vector<double> samples_us;
    samples_us.reserve(frame_count);

    present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data());   // warmup

    auto t_start = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < frame_count; ++i) {
        auto t0 = std::chrono::steady_clock::now();
        if (dirty_rect_only) present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data(), 64, 64, 128, 64);
        else present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data());
        auto t1 = std::chrono::steady_clock::now();
        samples_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    auto t_end = std::chrono::steady_clock::now();

    destroy_window(bench_wid);

    std::sort(samples_us.begin(), samples_us.end());
    double sum = 0.0;
    for (double v : samples_us) sum += v;
    const double total_sec = std::chrono::duration<double>(t_end - t_start).count();
    m.frames = samples_us.size();
    m.avg_us = sum / static_cast<double>(samples_us.size());
    m.p50_us = samples_us[samples_us.size() / 2];
    m.p99_us = samples_us[(samples_us.size() * 99) / 100];
    m.fps = total_sec > 0.0 ? static_cast<double>(m.frames) / total_sec : 0.0;
    return m;
}

// Groups the window with its app (WM_CLASS, which a .desktop file's StartupWMClass matches) and
// sets its icon. Windows' relaunch properties have no counterpart: the .desktop file pins it.
bool RootlessCompositor::set_window_identity(uint64_t window_id, const std::string& app_user_model_id,
                                             const std::string& icon_path, const std::string&,
                                             const std::string&) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
        auto it = impl_->windows.find(window_id);
        if (it == impl_->windows.end() || !it->second->window) return false;
    }
    Impl* impl = impl_.get();
    return impl->post([impl, window_id, app_user_model_id, icon_path] {
        std::lock_guard<std::recursive_mutex> lock(impl->mutex);
        auto it = impl->windows.find(window_id);
        if (it == impl->windows.end() || !it->second->window) return;
        GtkWidget* w = it->second->window;
        if (!icon_path.empty()) gtk_window_set_icon_from_file(GTK_WINDOW(w), icon_path.c_str(), nullptr);
#ifdef GDK_WINDOWING_X11
        GdkWindow* gw = gtk_widget_get_window(w);
        if (!app_user_model_id.empty() && impl->x11 && gw) {
            XClassHint hint{const_cast<char*>(app_user_model_id.c_str()), const_cast<char*>(app_user_model_id.c_str())};
            XSetClassHint(GDK_WINDOW_XDISPLAY(gw), GDK_WINDOW_XID(gw), &hint);
        }
#endif
    });
}

std::vector<WindowSummary> RootlessCompositor::list_windows() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    std::vector<WindowSummary> out;
    out.reserve(impl_->windows.size());
    for (const auto& [id, e] : impl_->windows) {
        WindowSummary s{};
        s.window_id = e->window_id;
        s.pid = e->pid;
        s.title = e->title;
        s.x = e->bounds.x;
        s.y = e->bounds.y;
        s.width = e->bounds.width;
        s.height = e->bounds.height;
        s.visible = e->visible;
        s.focused = e->focused;
        s.frames_presented = e->frames_presented;
        out.push_back(std::move(s));
    }
    return out;
}

} // namespace wsm::compositor
