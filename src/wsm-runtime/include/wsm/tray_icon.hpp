#pragma once
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <functional>
#include <string>
#include <thread>

namespace wsm::runtime {
enum class TrayAction { Open, StopRuntime, Quit };
class TrayIcon {
public:
    ~TrayIcon() { stop(); }
    void start(std::function<void(TrayAction)> action) {
        action_ = std::move(action);
        thread_ = std::thread([this] {
            WNDCLASSW wc{}; wc.lpfnWndProc = window_proc; wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"WSM.Runtime.Tray"; RegisterClassW(&wc);
            HWND window = CreateWindowW(wc.lpszClassName, L"WSM", 0, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, this);
            window_.store(window);
            if (!window) return;
            add_icon(window);
            MSG message{};
            while (GetMessageW(&message, nullptr, 0, 0) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
            window_.store(nullptr);
        });
    }
    void stop() {
        // Startup and shutdown can race when HTTP binding fails immediately.
        if (!thread_.joinable()) return;
        stopping_ = true;
        if (auto window = window_.load()) PostMessageW(window, WM_CLOSE, 0, 0);
        thread_.join();
    }
private:
    void add_icon(HWND window) {
        NOTIFYICONDATAW data{}; data.cbSize = sizeof(data); data.hWnd = window; data.uID = 1;
        data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP; data.uCallbackMessage = WM_APP + 1;
        data.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
        if (!data.hIcon) data.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wcscpy_s(data.szTip, L"WSM — Mac apps on Windows");
        Shell_NotifyIconW(NIM_ADD, &data);
        if (stopping_) PostMessageW(window, WM_CLOSE, 0, 0);
    }
    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto self = reinterpret_cast<TrayIcon*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<TrayIcon*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(window, message, wparam, lparam);
        static const UINT taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
        if (message == taskbar_created) { self->add_icon(window); return 0; }
        if (message == WM_APP + 1) {
            if (lparam == WM_LBUTTONDBLCLK) self->action_(TrayAction::Open);
            if (lparam == WM_RBUTTONUP || lparam == WM_CONTEXTMENU) {
                HMENU menu = CreatePopupMenu();
                AppendMenuW(menu, MF_STRING, 1, L"Open WSM");
                AppendMenuW(menu, MF_STRING, 2, L"Stop macOS");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 3, L"Quit WSM completely");
                POINT point{}; GetCursorPos(&point); SetForegroundWindow(window);
                const auto command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, 0, window, nullptr);
                DestroyMenu(menu); PostMessageW(window, WM_NULL, 0, 0);
                if (command >= 1 && command <= 3) self->action_(static_cast<TrayAction>(command - 1));
            }
            return 0;
        }
        if (message == WM_CLOSE) { DestroyWindow(window); return 0; }
        if (message == WM_DESTROY) {
            NOTIFYICONDATAW data{}; data.cbSize = sizeof(data); data.hWnd = window; data.uID = 1;
            Shell_NotifyIconW(NIM_DELETE, &data); PostQuitMessage(0); return 0;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }
    std::atomic<HWND> window_{nullptr};
    std::atomic<bool> stopping_{false};
    std::function<void(TrayAction)> action_;
    std::thread thread_;
};
}
#else
// Linux: a StatusNotifier item (Ayatana AppIndicator: KDE, GNOME with the AppIndicator
// extension, wlroots bars). GTK belongs to the compositor's thread, so the indicator is made and
// removed there through the GLib main context; with no display (or no AppIndicator library at
// build time, WSM_HAVE_APPINDICATOR unset) there is simply no tray icon.
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>

#include <gtk/gtk.h>
#ifdef WSM_HAVE_APPINDICATOR
#include <libayatana-appindicator/app-indicator.h>
#endif

namespace wsm::runtime {
enum class TrayAction { Open, StopRuntime, Quit };
class TrayIcon {
public:
    ~TrayIcon() { stop(); }
    void start(std::function<void(TrayAction)> action) {
#ifdef WSM_HAVE_APPINDICATOR
        state_ = std::make_shared<State>();
        state_->action = std::move(action);
        post(state_, [](const StateRef& st) { create(st); });
#else
        (void)action;
#endif
    }
    void stop() {
#ifdef WSM_HAVE_APPINDICATOR
        if (!state_) return;
        { std::lock_guard<std::mutex> l(state_->mu); state_->stopped = true; }
        // Removed on the GTK thread; wait briefly (the loop may already have stopped). What is
        // still queued holds the state, never this object.
        auto done = std::make_shared<std::promise<void>>();
        auto finished = done->get_future();
        post(state_, [done](const StateRef& st) { destroy(*st); done->set_value(); });
        finished.wait_for(std::chrono::seconds(1));
        state_.reset();
#endif
    }
private:
#ifdef WSM_HAVE_APPINDICATOR
    // Everything the GTK thread touches, shared by queued jobs and menu items so none of them
    // outlives what it uses, whenever the TrayIcon goes away.
    struct State {
        std::mutex mu;
        bool stopped = false;
        std::function<void(TrayAction)> action;
        AppIndicator* indicator = nullptr;   // GTK thread only
        GtkWidget* menu = nullptr;           // GTK thread only
    };
    using StateRef = std::shared_ptr<State>;

    static void post(const StateRef& st, std::function<void(const StateRef&)> fn) {
        struct Job { StateRef st; std::function<void(const StateRef&)> fn; };
        g_idle_add_full(G_PRIORITY_DEFAULT, [](gpointer p) -> gboolean {
            auto* job = static_cast<Job*>(p);
            job->fn(job->st);
            return G_SOURCE_REMOVE;
        }, new Job{st, std::move(fn)}, [](gpointer p) { delete static_cast<Job*>(p); });
    }

    static void create(const StateRef& st) {
        { std::lock_guard<std::mutex> l(st->mu); if (st->stopped) return; }
        if (st->indicator || !gdk_display_get_default()) return;
        st->indicator = app_indicator_new("lsm", "lsm", APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
        app_indicator_set_title(st->indicator, "LSM — Mac apps on Linux");
        st->menu = gtk_menu_new();
        auto item = [&st](const char* label, TrayAction a) {
            GtkWidget* w = gtk_menu_item_new_with_label(label);
            g_object_set_data(G_OBJECT(w), "lsm-action", GINT_TO_POINTER(static_cast<int>(a) + 1));
            g_signal_connect_data(w, "activate", G_CALLBACK(+[](GtkMenuItem* mi, gpointer ref) {
                const int a = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(mi), "lsm-action")) - 1;
                State& s = **static_cast<StateRef*>(ref);
                std::function<void(TrayAction)> action;
                { std::lock_guard<std::mutex> l(s.mu); if (!s.stopped) action = s.action; }
                if (action) action(static_cast<TrayAction>(a));
            }), new StateRef(st), [](gpointer ref, GClosure*) { delete static_cast<StateRef*>(ref); }, GConnectFlags(0));
            gtk_menu_shell_append(GTK_MENU_SHELL(st->menu), w);
        };
        item("Open LSM", TrayAction::Open);
        item("Stop macOS", TrayAction::StopRuntime);
        gtk_menu_shell_append(GTK_MENU_SHELL(st->menu), gtk_separator_menu_item_new());
        item("Quit LSM completely", TrayAction::Quit);
        gtk_widget_show_all(st->menu);
        app_indicator_set_menu(st->indicator, GTK_MENU(st->menu));
        app_indicator_set_status(st->indicator, APP_INDICATOR_STATUS_ACTIVE);
    }

    static void destroy(State& st) {
        if (st.indicator) {
            app_indicator_set_status(st.indicator, APP_INDICATOR_STATUS_PASSIVE);
            g_object_unref(st.indicator);
            st.indicator = nullptr;
        }
        if (st.menu) { gtk_widget_destroy(st.menu); st.menu = nullptr; }
    }

    StateRef state_;
#endif
};
}
#endif
