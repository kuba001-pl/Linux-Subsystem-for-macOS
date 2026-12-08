// Linux rootless compositor, driven the way a desktop drives it: real GTK windows, events
// dispatched through GTK on its own thread (as the Windows test sends window messages).
// Needs a display; without one it reports SKIP (exit 77).
#include "wsm/compositor.hpp"
#include "wsm/host_codes.hpp"
#include "wsm/window_viewport.hpp"

#include <gtk/gtk.h>
#include <linux/input-event-codes.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::cerr << "Compositor test failed at line " << __LINE__ << ": " #x "\n"; return 1; } } while (0)

namespace {

using namespace std::chrono_literals;

// Runs fn on the compositor's GTK thread and waits for its result.
template <typename T> T on_gtk(std::function<T()> fn) {
    struct Job { std::function<T()> fn; std::promise<T> done; };
    Job job{std::move(fn), {}};
    auto result = job.done.get_future();
    g_idle_add([](gpointer p) -> gboolean {
        auto* j = static_cast<Job*>(p);
        j->done.set_value(j->fn());
        return G_SOURCE_REMOVE;
    }, &job);
    return result.get();
}

GtkWidget* find_window(const std::string& title) {
    GtkWidget* found = nullptr;
    GList* all = gtk_window_list_toplevels();
    for (GList* l = all; l; l = l->next) {
        const char* t = gtk_window_get_title(GTK_WINDOW(l->data));
        if (t && title == t) found = GTK_WIDGET(l->data);
    }
    g_list_free(all);
    return found;
}

GtkWidget* wait_window(const std::string& title) {
    for (int i = 0; i < 200; ++i) {
        if (GtkWidget* w = on_gtk<GtkWidget*>([&] { return find_window(title); })) {
            if (on_gtk<bool>([w] { return gtk_widget_get_mapped(w) != 0; })) return w;
        }
        std::this_thread::sleep_for(10ms);
    }
    return nullptr;
}

GdkDevice* pointer() { return gdk_seat_get_pointer(gdk_display_get_default_seat(gdk_display_get_default())); }
GdkDevice* keyboard() { return gdk_seat_get_keyboard(gdk_display_get_default_seat(gdk_display_get_default())); }

guint32 event_time() {
    static guint32 t = 1000;
    return t += 1000;   // far apart: no accidental double clicks
}

void send_button(GtkWidget* w, GdkEventType type, guint button, double x, double y, guint32 time = 0) {
    on_gtk<int>([=] {
        GdkEvent* ev = gdk_event_new(type);
        ev->button.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(w)));
        ev->button.x = x; ev->button.y = y;
        int ox = 0, oy = 0; gdk_window_get_origin(gtk_widget_get_window(w), &ox, &oy);
        ev->button.x_root = ox + x; ev->button.y_root = oy + y;
        ev->button.button = button;
        ev->button.time = time ? time : event_time();
        gdk_event_set_device(ev, pointer());
        gtk_main_do_event(ev);
        gdk_event_free(ev);
        return 0;
    });
}

void send_motion(GtkWidget* w, double x, double y) {
    on_gtk<int>([=] {
        GdkEvent* ev = gdk_event_new(GDK_MOTION_NOTIFY);
        ev->motion.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(w)));
        ev->motion.x = x; ev->motion.y = y;
        ev->motion.time = event_time();
        gdk_event_set_device(ev, pointer());
        gtk_main_do_event(ev);
        gdk_event_free(ev);
        return 0;
    });
}

void send_scroll(GtkWidget* w, double x, double y, double dy) {
    on_gtk<int>([=] {
        GdkEvent* ev = gdk_event_new(GDK_SCROLL);
        ev->scroll.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(w)));
        ev->scroll.x = x; ev->scroll.y = y;
        ev->scroll.direction = GDK_SCROLL_SMOOTH;
        ev->scroll.delta_y = dy;
        ev->scroll.time = event_time();
        gdk_event_set_device(ev, pointer());
        gtk_main_do_event(ev);
        gdk_event_free(ev);
        return 0;
    });
}

void send_key(GtkWidget* w, bool press, uint16_t evdev_code, guint state = 0) {
    on_gtk<int>([=] {
        GdkEvent* ev = gdk_event_new(press ? GDK_KEY_PRESS : GDK_KEY_RELEASE);
        ev->key.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(w)));
        ev->key.hardware_keycode = static_cast<guint16>(evdev_code + 8);
        ev->key.state = state;
        ev->key.time = event_time();
        gdk_event_set_device(ev, keyboard());
        gtk_main_do_event(ev);
        gdk_event_free(ev);
        return 0;
    });
}

// The window's size on screen, once the window manager has settled it.
bool wait_size(GtkWidget* w, std::function<bool(int, int)> ok, int& width, int& height, int ms = 3000) {
    for (int i = 0; i < ms / 20; ++i) {
        std::tie(width, height) = on_gtk<std::pair<int, int>>([w] {
            GdkWindow* g = gtk_widget_get_window(w);
            return std::make_pair(gdk_window_get_width(g), gdk_window_get_height(g));
        });
        if (ok(width, height)) return true;
        std::this_thread::sleep_for(20ms);
    }
    return false;
}

} // namespace

int main() {
    using namespace wsm::compositor;

    // Viewport math shared with Windows.
    const auto view = window_viewport(1920, 1080, 800, 600, true);
    CHECK(view.x == 240 && view.y == 0 && view.width == 1440 && view.height == 1080);
    int px = 960, py = 540;
    CHECK(viewport_point(view, 800, 600, px, py) && px == 400 && py == 300);
    px = 10; py = 540; CHECK(!viewport_point(view, 800, 600, px, py));
    CHECK(vk_to_mac_keycode('A') == 0x00 && vk_to_mac_keycode(VK_ESCAPE) == 0x35);

    if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) {
        std::cout << "SKIP: no display for the live compositor checks\n";
        return 77;
    }

    RootlessCompositor compositor;
    std::mutex mu;
    std::atomic<int> pointer_x{-1}, pointer_y{-1}, presses{0}, releases{0};
    std::atomic<int> last_button{-1}, last_clicks{0}, hit_tests{0};
    std::atomic<int> caption_result{0};
    std::atomic<float> last_scroll{0};
    std::vector<wsm::proto::InputKeyEvent> keys;
    std::vector<uint32_t> actions;
    std::vector<int> resize_phases;
    InputCallbacks cbs;
    cbs.on_mouse_move = [&](const wsm::proto::InputMouseMoveEvent& e) { pointer_x = e.x; pointer_y = e.y; };
    cbs.on_mouse_button = [&](const wsm::proto::InputMouseButtonEvent& e) {
        last_button = e.button; last_clicks = e.clicks;
        if (e.pressed) ++presses; else ++releases;
    };
    cbs.on_scroll = [&](const wsm::proto::InputScrollEvent& e) { last_scroll = e.delta_y; };
    cbs.on_key = [&](const wsm::proto::InputKeyEvent& e) { std::lock_guard<std::mutex> l(mu); keys.push_back(e); };
    cbs.on_window_action = [&](const wsm::proto::WindowActionEvent& e) { std::lock_guard<std::mutex> l(mu); actions.push_back(e.action); };
    cbs.hit_caption = [&](uint64_t, int, int y) { ++hit_tests; return y < 30 ? caption_result.load() : 0; };
    cbs.on_resize = [&](uint64_t, int phase, int, int, int, int, int) { std::lock_guard<std::mutex> l(mu); resize_phases.push_back(phase); };

    // Focus changes add Focus actions at any time: look for the action among those since `from`.
    auto acted_since = [&](size_t from, wsm::proto::WindowActionKind kind) {
        std::lock_guard<std::mutex> l(mu);
        for (size_t i = from; i < actions.size(); ++i) if (actions[i] == static_cast<uint32_t>(kind)) return true;
        return false;
    };
    auto action_count = [&] { std::lock_guard<std::mutex> l(mu); return actions.size(); };

    std::string error;
    if (!compositor.start(cbs, error)) {
        std::cout << "SKIP: " << error << "\n";
        return 77;
    }
    std::cout << "backend: " << compositor.gpu_adapter_name() << "\n";
    const bool x11 = compositor.gpu_adapter_name().find("X11") != std::string::npos;

    const std::string title = "LSM compositor test " + std::to_string(getpid());
    wsm::proto::WindowDescriptor desc{};
    desc.window_id = 77; desc.pid = static_cast<uint32_t>(getpid()); desc.visible = 1;
    desc.style_flags = 1u << 3;   // guest-drawn chrome
    desc.bounds = {80, 70, 800, 600};
    CHECK(compositor.create_or_update_window(desc, title));
    GtkWidget* win = wait_window(title);
    CHECK(win != nullptr);
    int w = 0, h = 0;
    CHECK(wait_size(win, [](int a, int b) { return a == 800 && b == 600; }, w, h));

    // Frames: full, then a dirty rectangle; both reach the window's pixels.
    std::vector<uint32_t> pixels(800 * 600, 0xff1e5ab4);
    CHECK(compositor.present_bgra_frame(77, 800, 600, 800 * 4, reinterpret_cast<uint8_t*>(pixels.data())));
    std::fill(pixels.begin(), pixels.end(), 0xffb45a1e);
    CHECK(compositor.present_bgra_frame(77, 800, 600, 800 * 4, reinterpret_cast<uint8_t*>(pixels.data()), 100, 100, 50, 40));
    CHECK(!compositor.present_bgra_frame(77, 800, 600, 100, reinterpret_cast<uint8_t*>(pixels.data())));   // bad stride
    uint32_t inside = 0, outside = 0;
    for (int i = 0; i < 100 && (inside != 0xffb45a1e || outside != 0xff1e5ab4); ++i) {
        std::this_thread::sleep_for(20ms);
        std::tie(inside, outside) = on_gtk<std::pair<uint32_t, uint32_t>>([win] {
            // Draw the window into an image exactly as the desktop gets it.
            cairo_surface_t* img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 800, 600);
            cairo_t* cr = cairo_create(img);
            gtk_widget_draw(win, cr);
            cairo_destroy(cr);
            cairo_surface_flush(img);
            auto* data = reinterpret_cast<uint32_t*>(cairo_image_surface_get_data(img));
            const int stride = cairo_image_surface_get_stride(img) / 4;
            const auto r = std::make_pair(data[120 * stride + 120], data[300 * stride + 400]);
            cairo_surface_destroy(img);
            return r;
        });
    }
    CHECK(inside == 0xffb45a1e);
    CHECK(outside == 0xff1e5ab4);
    CHECK(compositor.list_windows().size() == 1 && compositor.list_windows()[0].frames_presented == 2);

    // Pointer, buttons, double clicks, scrolling.
    send_motion(win, 400, 300);
    CHECK(pointer_x == 400 && pointer_y == 300);
    send_button(win, GDK_BUTTON_PRESS, 3, 200, 100);
    send_button(win, GDK_BUTTON_RELEASE, 3, 200, 100);
    CHECK(last_button == 1 && presses == 1 && releases == 1);
    const guint32 t = event_time();
    send_button(win, GDK_BUTTON_PRESS, 1, 200, 100, t);
    send_button(win, GDK_BUTTON_RELEASE, 1, 200, 100, t + 50);
    send_button(win, GDK_BUTTON_PRESS, 1, 200, 100, t + 120);
    send_button(win, GDK_2BUTTON_PRESS, 1, 200, 100, t + 120);   // GTK's extra event: ignored
    CHECK(last_button == 0 && last_clicks == 2 && presses == 3);
    send_button(win, GDK_BUTTON_RELEASE, 1, 200, 100, t + 170);
    send_scroll(win, 300, 200, 1.0);
    CHECK(last_scroll == -1.0f);

    // Title bar: a press goes to the app at once, a release in place is a click.
    caption_result = HTCAPTION;
    const int presses_before = presses, releases_before = releases;
    send_button(win, GDK_BUTTON_PRESS, 1, 300, 15);
    CHECK(hit_tests > 0 && presses == presses_before + 1);
    send_button(win, GDK_BUTTON_RELEASE, 1, 300, 15);
    CHECK(releases == releases_before + 1);
    // The yellow button minimizes on the host, without reaching the app.
    caption_result = HTMINBUTTON;
    send_button(win, GDK_BUTTON_PRESS, 1, 30, 15);
    send_button(win, GDK_BUTTON_RELEASE, 1, 30, 15);   // its release stays on the host too
    CHECK(presses == presses_before + 1 && releases == releases_before + 1);
    on_gtk<int>([win] { gtk_window_deiconify(GTK_WINDOW(win)); gtk_window_present(GTK_WINDOW(win)); return 0; });
    caption_result = 0;

    // Keys: physical keys become Windows VK codes; held keys repeat as repeats.
    send_key(win, true, KEY_A);
    send_key(win, true, KEY_A);
    send_key(win, false, KEY_A);
    send_key(win, true, KEY_LEFTCTRL);
    send_key(win, false, KEY_LEFTCTRL);
    send_key(win, true, KEY_RIGHTALT);   // AltGr: Option, never a fake Control
    send_key(win, false, KEY_RIGHTALT);
    {
        std::lock_guard<std::mutex> l(mu);
        CHECK(keys.size() == 7);
        CHECK(keys[0].vk_code == 'A' && keys[0].pressed && !keys[0].repeat && keys[0].mac_keycode == 0x00);
        CHECK(keys[1].repeat && !keys[2].pressed);
        CHECK(keys[3].vk_code == VK_CONTROL && keys[5].vk_code == VK_RMENU);
        keys.clear();
    }

    // Resize band on a guest-drawn window: the left edge below the title bar starts a resize.
    send_button(win, GDK_BUTTON_PRESS, 1, 1, 300);
    {
        std::lock_guard<std::mutex> l(mu);
        CHECK(!resize_phases.empty() && resize_phases[0] == 0);
    }
    send_button(win, GDK_BUTTON_RELEASE, 1, 1, 300);
    for (int i = 0; i < 100; ++i) {   // the desktop's resize ends with the button
        { std::lock_guard<std::mutex> l(mu); if (resize_phases.back() == 2) break; }
        std::this_thread::sleep_for(20ms);
    }
    { std::lock_guard<std::mutex> l(mu); CHECK(resize_phases.back() == 2); }

    // Fullscreen: F11 fills the monitor and tells the runtime; frames are fitted, not stretched.
    const auto monitor = on_gtk<GdkRectangle>([win] {
        GdkRectangle r{};
        gdk_monitor_get_geometry(gdk_display_get_monitor_at_window(gdk_display_get_default(), gtk_widget_get_window(win)), &r);
        return r;
    });
    const size_t before_f11 = action_count();
    send_key(win, true, KEY_F11);
    send_key(win, false, KEY_F11);
    const bool filled = wait_size(win, [&](int a, int b) { return a == monitor.width && b == monitor.height; }, w, h);
    {
        std::lock_guard<std::mutex> l(mu);
        CHECK(keys.empty());   // F11 never reaches the app
    }
    CHECK(acted_since(before_f11, wsm::proto::WindowActionKind::Maximize));
    if (filled) {
        // Runtime geometry updates must not shrink a fullscreen window.
        desc.bounds.x = 250; desc.bounds.y = 200;
        CHECK(compositor.create_or_update_window(desc, title));
        std::this_thread::sleep_for(200ms);
        CHECK(wait_size(win, [&](int a, int b) { return a == monitor.width && b == monitor.height; }, w, h, 200));
        // The centre of the monitor is the centre of the frame, in runtime points.
        CHECK(compositor.present_bgra_frame(77, 800, 600, 800 * 4, reinterpret_cast<uint8_t*>(pixels.data())));
        send_motion(win, w / 2.0, h / 2.0);
        CHECK(std::abs(pointer_x - 400) <= 1 && std::abs(pointer_y - 300) <= 1);
        // Clicks on the black bars beside the frame never reach the app.
        const auto fitted = window_viewport(w, h, 800, 600, true);
        if (fitted.x > 20) {
            const int before = presses;
            send_button(win, GDK_BUTTON_PRESS, 1, 5, h / 2.0);
            send_button(win, GDK_BUTTON_RELEASE, 1, 5, h / 2.0);
            CHECK(presses == before);
        }
    } else {
        std::cout << "note: the desktop did not make the window fullscreen (no window manager?)\n";
    }
    // Escape leaves fullscreen and is not passed on.
    const size_t before_esc = action_count();
    send_key(win, true, KEY_ESC);
    send_key(win, false, KEY_ESC);
    CHECK(wait_size(win, [](int a, int b) { return a == 800 && b == 600; }, w, h));
    CHECK(acted_since(before_esc, wsm::proto::WindowActionKind::Restore));
    { std::lock_guard<std::mutex> l(mu); CHECK(keys.empty()); }

    // Closing asks the app; the window stays until the runtime destroys it.
    const size_t before_close = action_count();
    on_gtk<int>([win] {
        GdkEvent* ev = gdk_event_new(GDK_DELETE);
        ev->any.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(win)));
        gtk_main_do_event(ev);
        gdk_event_free(ev);
        return 0;
    });
    CHECK(acted_since(before_close, wsm::proto::WindowActionKind::Close));
    CHECK(compositor.list_windows().size() == 1);
    int left = 0, top = 0, right = 0, bottom = 0;
    CHECK(compositor.window_screen_rect(77, left, top, right, bottom) == x11);

    // Present cost (the frame copy, then the GTK thread draws): well under a 60 fps frame.
    const auto full = compositor.benchmark_present(1280, 800, 240, false);
    const auto dirty = compositor.benchmark_present(1280, 800, 240, true);
    std::cout << "present 1280x800 full: avg " << full.avg_us << " us, p99 " << full.p99_us << " us\n"
              << "present 1280x800 dirty 128x64: avg " << dirty.avg_us << " us, p99 " << dirty.p99_us << " us\n";
    CHECK(full.frames == 240 && full.p99_us < 16000);
    CHECK(dirty.frames == 240 && dirty.p99_us < 2000);

    CHECK(compositor.destroy_window(77));
    for (int i = 0; i < 100 && !compositor.list_windows().empty(); ++i) std::this_thread::sleep_for(10ms);
    CHECK(compositor.list_windows().empty());
    compositor.stop();
    CHECK(!compositor.is_running());
    std::cout << "PASS: frames, input mapping, title bar, keys, resize band, fullscreen, close, present latency\n";
    return 0;
}
