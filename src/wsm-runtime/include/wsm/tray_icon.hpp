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
        action_ = std::move(action);
#ifdef WSM_HAVE_APPINDICATOR
        g_idle_add([](gpointer p) -> gboolean {
            static_cast<TrayIcon*>(p)->create();
            return G_SOURCE_REMOVE;
        }, this);
#endif
    }
    void stop() {
#ifdef WSM_HAVE_APPINDICATOR
        if (!created_.load()) return;
        // Removed on the GTK thread; wait briefly (the loop may already have stopped).
        auto done = std::make_shared<std::promise<void>>();
        auto finished = done->get_future();
        struct Job { TrayIcon* self; std::shared_ptr<std::promise<void>> done; };
        g_idle_add([](gpointer p) -> gboolean {
            std::unique_ptr<Job> job(static_cast<Job*>(p));
            job->self->destroy();
            job->done->set_value();
            return G_SOURCE_REMOVE;
        }, new Job{this, done});
        finished.wait_for(std::chrono::seconds(1));
        created_.store(false);
#endif
    }
private:
#ifdef WSM_HAVE_APPINDICATOR
    void create() {
        if (created_.load() || !gdk_display_get_default()) return;
        indicator_ = app_indicator_new("lsm", "lsm", APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
        app_indicator_set_title(indicator_, "LSM — Mac apps on Linux");
        menu_ = gtk_menu_new();
        auto item = [this](const char* label, TrayAction a) {
            GtkWidget* w = gtk_menu_item_new_with_label(label);
            g_object_set_data(G_OBJECT(w), "lsm-action", GINT_TO_POINTER(static_cast<int>(a) + 1));
            g_signal_connect(w, "activate", G_CALLBACK(+[](GtkMenuItem* mi, gpointer self) {
                const int a = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(mi), "lsm-action")) - 1;
                auto* tray = static_cast<TrayIcon*>(self);
                if (tray->action_) tray->action_(static_cast<TrayAction>(a));
            }), this);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu_), w);
        };
        item("Open LSM", TrayAction::Open);
        item("Stop macOS", TrayAction::StopRuntime);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu_), gtk_separator_menu_item_new());
        item("Quit LSM completely", TrayAction::Quit);
        gtk_widget_show_all(menu_);
        app_indicator_set_menu(indicator_, GTK_MENU(menu_));
        app_indicator_set_status(indicator_, APP_INDICATOR_STATUS_ACTIVE);
        created_.store(true);
    }
    void destroy() {
        if (indicator_) {
            app_indicator_set_status(indicator_, APP_INDICATOR_STATUS_PASSIVE);
            g_object_unref(indicator_);
            indicator_ = nullptr;
        }
        if (menu_) { gtk_widget_destroy(menu_); menu_ = nullptr; }
    }
    AppIndicator* indicator_ = nullptr;
    GtkWidget* menu_ = nullptr;
#endif
    std::atomic<bool> created_{false};
    std::function<void(TrayAction)> action_;
};
}
#endif
