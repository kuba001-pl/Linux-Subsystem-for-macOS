// LsmManager — the LSM window on Linux: GTK3 + WebKitGTK hosting the manager UI that lsmd serves.
// The Windows counterpart (WsmManager, WebView2) is wsm_manager_launcher.cpp; the page is shared.
//
// The page talks to its host through WebView2's `window.chrome.webview` (postMessage, a "message"
// event, postMessageWithAdditionalObjects for dropped files). A script injected before the page
// provides that API on WebKit's script-message channel, so the page runs unchanged. As on Windows:
// only the page lsmd serves may use it, lsmd is started when it is not running, and dropped files
// reach the page as their real paths ({"installPath": ...}).
#include "wsm/host_os.hpp"
#include "wsm/paths.hpp"
#include "wsm/posix_process.hpp"
#include "wsm/runtime_password.hpp"
#include "wsm/socket_compat.hpp"

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>
#include <fcntl.h>
#include <sys/time.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

namespace {

constexpr int kPort = 17421;
const std::string kOrigin = "http://127.0.0.1:17421/";

WebKitWebView* g_view = nullptr;
const auto g_started = std::chrono::steady_clock::now();   // for the cold-start time in the log
std::atomic<bool> g_password_busy{false};

std::string json_string(const std::string& value) {
    std::string out = "\"";
    for (unsigned char c : value) {
        if (c == '\\' || c == '"') { out += '\\'; out += static_cast<char>(c); }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c >= 32) out += static_cast<char>(c);
    }
    return out + "\"";
}

// Hands a JSON message to the page's "message" listeners (GTK thread only).
void post_to_page(const std::string& json) {
    if (!g_view) return;
    const std::string script = "window.__lsmDeliver && window.__lsmDeliver(" + json + ");";
    webkit_web_view_evaluate_javascript(g_view, script.c_str(), -1, nullptr, nullptr, nullptr, nullptr, nullptr);
}

void send_password_result(const std::string& action, bool ok, const std::string& value) {
    post_to_page("{\"type\":\"runtimePassword\",\"action\":" + json_string(action) +
                 ",\"ok\":" + (ok ? "true" : "false") +
                 (ok && action == "get" ? ",\"password\":" : ",\"message\":") + json_string(value) + "}");
}

// A password result computed off the GTK thread, handed back to it.
void post_password_result(std::string action, bool ok, std::string value) {
    struct Result { std::string action; bool ok; std::string value; };
    g_idle_add([](gpointer p) -> gboolean {
        std::unique_ptr<Result> r(static_cast<Result*>(p));
        g_password_busy = false;
        send_password_result(r->action, r->ok, r->value);
        return G_SOURCE_REMOVE;
    }, new Result{std::move(action), ok, std::move(value)});
}

SOCKET connect_lsmd(int timeout_ms) {
    SOCKET s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

bool lsmd_listening() {
    const SOCKET s = connect_lsmd(500);
    if (s == INVALID_SOCKET) return false;
    closesocket(s);
    return true;
}

// Wakes (resumes or boots) macOS through lsmd, so a password change never fails only because the
// runtime was paused while idle. Waits for lsmd's answer, at most ~3 minutes.
void wake_runtime() {
    const SOCKET s = connect_lsmd(180000);
    if (s == INVALID_SOCKET) return;
    const char req[] = "POST /api/vm/start HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    send(s, req, sizeof(req) - 1, MSG_NOSIGNAL);
    char buf[512];
    while (recv(s, buf, sizeof(buf), 0) > 0) {}
    closesocket(s);
}

std::filesystem::path exe_dir() { return std::filesystem::path(wsm::core::current_exe_path()).parent_path(); }

void ensure_lsmd_running() {
    if (lsmd_listening()) return;
    const std::string root = wsm::core::resolve_wsm_root();
    std::error_code ec;
    std::filesystem::create_directories(root + "/logs", ec);
    const int log = open((root + "/logs/lsmd.log").c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    // Detached: lsmd outlives this window (it keeps the Mac apps running).
    const int pid = wsm::core::spawn_logged({(exe_dir() / "lsmd").string()}, log);
    if (log >= 0) close(log);
    if (pid <= 0) return;
    for (int i = 0; i < 40 && !lsmd_listening(); ++i) wsm::sleep_ms(80);
}

bool trusted_page(WebKitWebView* view) {
    const char* uri = webkit_web_view_get_uri(view);
    const std::string u = uri ? uri : "";
    return u.rfind(kOrigin, 0) == 0;
}

void handle_message(const std::string& message) {
    const std::string root = wsm::core::resolve_wsm_root();
    if (message == "runtime-password:capabilities") {
        send_password_result("capabilities", true, "");
        return;
    }
    if (message == "runtime-password:get" && wsm::runtime::runtime_password_pending(root)) {
        // An earlier change was interrupted: ask macOS which password it accepts before showing
        // one (off the GTK thread; needs SSH).
        if (g_password_busy.exchange(true)) { send_password_result("get", false, "A password change is in progress."); return; }
        std::thread([root] {
            wake_runtime();
            std::string error, password;
            if (wsm::runtime::reconcile_runtime_password(root, error) &&
                wsm::runtime::read_runtime_password(root, password, error))
                post_password_result("get", true, password);
            else
                post_password_result("get", false, error);
        }).detach();
        return;
    }
    if (message == "runtime-password:get") {
        std::string password, error;
        const bool ok = !g_password_busy && wsm::runtime::read_runtime_password(root, password, error);
        if (g_password_busy) error = "A password change is in progress.";
        send_password_result("get", ok, ok ? password : error);
        return;
    }
    const std::string prefix = "runtime-password:set:";
    if (message.rfind(prefix, 0) == 0) {
        const std::string password = message.substr(prefix.size());
        for (unsigned char c : password) {
            if (c < 32 || c > 126) { send_password_result("set", false, "Use standard printable characters without line breaks."); return; }
        }
        if (g_password_busy.exchange(true)) { send_password_result("set", false, "A password change is already in progress."); return; }
        std::thread([root, password] {
            std::string error;
            bool ok = false;
            try {
                wake_runtime();
                ok = wsm::runtime::change_runtime_password(root, password, error);
            } catch (...) {
                error = "The password change stopped unexpectedly. Check the runtime and any pending password file before retrying.";
            }
            post_password_result("set", ok, error);
        }).detach();
    }
}

void on_script_message(WebKitUserContentManager*, WebKitJavascriptResult* result, gpointer) {
    if (!g_view || !trusted_page(g_view)) return;
    JSCValue* value = webkit_javascript_result_get_js_value(result);
    if (!jsc_value_is_string(value)) return;
    gchar* text = jsc_value_to_string(value);
    const std::string message = text ? text : "";
    g_free(text);
    handle_message(message);
}

// Dropped files: the page sees no paths, so the window reads them and posts each one back (the
// page's own drop handler still runs, as WebKit's default handler comes after this one).
void on_drag_data_received(GtkWidget* widget, GdkDragContext*, gint, gint, GtkSelectionData* data, guint, guint, gpointer) {
    if (!trusted_page(WEBKIT_WEB_VIEW(widget))) return;
    gchar** uris = gtk_selection_data_get_uris(data);
    if (!uris) return;
    for (int i = 0; uris[i]; ++i) {
        gchar* path = g_filename_from_uri(uris[i], nullptr, nullptr);
        if (!path) continue;
        gchar* utf8 = g_filename_to_utf8(path, -1, nullptr, nullptr, nullptr);
        if (utf8) post_to_page("{\"installPath\":" + json_string(utf8) + "}");
        g_free(utf8);
        g_free(path);
    }
    g_strfreev(uris);
}

void open_externally(const char* uri) {
    // The user's browser for links out of LSM (argv, never a shell).
    wsm::core::SpawnOptions o;
    o.owned = false;
    wsm::core::ChildProcess p;
    if (p.spawn({"xdg-open", uri}, o)) std::thread([p = std::move(p)]() mutable { p.wait(); }).detach();
}

// Only lsmd's pages load in the window; any other address opens in the user's browser.
gboolean on_decide_policy(WebKitWebView*, WebKitPolicyDecision* decision, WebKitPolicyDecisionType type, gpointer) {
    if (type != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION && type != WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION)
        return FALSE;
    auto* nav = WEBKIT_NAVIGATION_POLICY_DECISION(decision);
    WebKitURIRequest* request = webkit_navigation_action_get_request(webkit_navigation_policy_decision_get_navigation_action(nav));
    const char* uri = webkit_uri_request_get_uri(request);
    const std::string u = uri ? uri : "";
    if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION && (u.rfind(kOrigin, 0) == 0 || u == "about:blank")) {
        webkit_policy_decision_use(decision);
        return TRUE;
    }
    webkit_policy_decision_ignore(decision);
    if (u.rfind("https://", 0) == 0 || u.rfind("http://", 0) == 0) open_externally(u.c_str());
    return TRUE;
}

// The page's API, installed before its scripts run.
constexpr const char* kBridgeScript = R"JS(
(() => {
  if (window.chrome && window.chrome.webview) return;
  const listeners = [];
  window.chrome = window.chrome || {};
  window.chrome.webview = {
    postMessage(message) {
      window.webkit.messageHandlers.lsm.postMessage(typeof message === "string" ? message : JSON.stringify(message));
    },
    // Dropped files arrive from the window itself, with their paths.
    postMessageWithAdditionalObjects() {},
    addEventListener(type, listener) { if (type === "message") listeners.push(listener); },
    removeEventListener(type, listener) { const i = listeners.indexOf(listener); if (i >= 0) listeners.splice(i, 1); },
  };
  Object.defineProperty(window, "__lsmDeliver", {
    value: (data) => listeners.slice().forEach((listener) => { try { listener({ data }); } catch (e) { console.error(e); } }),
  });
  window.lsmHost = "linux";
})();
)JS";

void activate(GtkApplication* app, gpointer user_data) {
    const bool settings = GPOINTER_TO_INT(user_data) != 0;
    GtkWidget* window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(window), "LSM");
    gtk_window_set_default_size(GTK_WINDOW(window), 1280, 820);
    gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_CENTER);
    GdkGeometry min{};
    min.min_width = 960;
    min.min_height = 640;
    gtk_window_set_geometry_hints(GTK_WINDOW(window), nullptr, &min, GDK_HINT_MIN_SIZE);
    // The installed icon theme's "lsm", else the image shipped with the UI.
    gtk_window_set_icon_name(GTK_WINDOW(window), "lsm");
    const std::filesystem::path root = wsm::core::resolve_wsm_root();
    for (const auto& icon : {root / "ui" / "wsm.png", root / "src" / "wsm-manager" / "wsm.png"}) {
        std::error_code ec;
        if (std::filesystem::exists(icon, ec)) { gtk_window_set_icon_from_file(GTK_WINDOW(window), icon.c_str(), nullptr); break; }
    }

    WebKitUserContentManager* content = webkit_user_content_manager_new();
    webkit_user_content_manager_add_script(content, webkit_user_script_new(
        kBridgeScript, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr));
    g_signal_connect(content, "script-message-received::lsm", G_CALLBACK(on_script_message), nullptr);
    webkit_user_content_manager_register_script_message_handler(content, "lsm");

    // Cookies and storage under the data root, like WebView2's user data folder on Windows.
    const std::string data_dir = wsm::core::resolve_wsm_root() + "/cache/webkit";
    WebKitWebsiteDataManager* data = webkit_website_data_manager_new(
        "base-data-directory", data_dir.c_str(), "base-cache-directory", (data_dir + "/cache").c_str(), nullptr);
    WebKitWebContext* context = webkit_web_context_new_with_website_data_manager(data);
    g_object_unref(data);

    g_view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", context, "user-content-manager", content, nullptr));
    g_object_unref(context);
    WebKitSettings* ws = webkit_web_view_get_settings(g_view);
    webkit_settings_set_enable_developer_extras(ws, !wsm::get_env("LSM_DEVTOOLS").empty());
    webkit_settings_set_enable_back_forward_navigation_gestures(ws, FALSE);
    webkit_settings_set_javascript_can_open_windows_automatically(ws, FALSE);
    // The page's own dark background shows until it has painted.
    const GdkRGBA background{16 / 255.0, 18 / 255.0, 26 / 255.0, 1.0};
    webkit_web_view_set_background_color(g_view, &background);
    if (wsm::get_env("LSM_DEVTOOLS").empty())
        g_signal_connect(g_view, "context-menu", G_CALLBACK(+[](WebKitWebView*, WebKitContextMenu*, GdkEvent*, WebKitHitTestResult*, gpointer) -> gboolean { return TRUE; }), nullptr);
    g_signal_connect(g_view, "decide-policy", G_CALLBACK(on_decide_policy), nullptr);
    // A password result can arrive after the window closed: it then finds no page to tell.
    g_signal_connect(g_view, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer) { g_view = nullptr; }), nullptr);
    g_signal_connect(g_view, "drag-data-received", G_CALLBACK(on_drag_data_received), nullptr);
    // Cold start, process start to the page loaded (LSM's budget: under 2 s), on stderr once.
    g_signal_connect(g_view, "load-changed", G_CALLBACK(+[](WebKitWebView*, WebKitLoadEvent event, gpointer) {
        static bool reported = false;
        if (event != WEBKIT_LOAD_FINISHED || reported) return;
        reported = true;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_started).count();
        std::fprintf(stderr, "[LsmManager] page ready %lld ms after start\n", static_cast<long long>(ms));
    }), nullptr);

    gtk_container_add(GTK_CONTAINER(window), GTK_WIDGET(g_view));
    gtk_widget_show_all(window);

    std::error_code ec;
    const bool ready = std::filesystem::exists(wsm::core::resolve_wsm_root() + "/runtime/config/runtime-ready.json", ec);
    std::string url = kOrigin + (ready ? "" : "setup");
    if (ready && settings) url += "#settings";
    webkit_web_view_load_uri(g_view, url.c_str());
}

} // namespace

int main(int argc, char** argv) {
    g_set_prgname("lsm");   // WM_CLASS on X11 (the menu entry's StartupWMClass); Wayland uses the app id below
    ensure_lsmd_running();
    // One LSM window: a second start (from the menu, or its "LSM Settings" action) reaches the
    // first through GApplication, which hands it this command line.
    GtkApplication* app = gtk_application_new("io.github.lsm.Manager", G_APPLICATION_HANDLES_COMMAND_LINE);
    g_signal_connect(app, "command-line", G_CALLBACK(+[](GApplication* a, GApplicationCommandLine* cl, gpointer) -> int {
        int n = 0;
        gchar** args = g_application_command_line_get_arguments(cl, &n);
        bool settings = false;
        for (int i = 1; i < n; ++i) if (std::string(args[i]) == "--settings") settings = true;
        g_strfreev(args);
        if (GList* windows = gtk_application_get_windows(GTK_APPLICATION(a))) {
            gtk_window_present(GTK_WINDOW(windows->data));
            if (settings && g_view && trusted_page(g_view))
                webkit_web_view_evaluate_javascript(g_view, "typeof setSettings === 'function' && setSettings(true);", -1,
                                                    nullptr, nullptr, nullptr, nullptr, nullptr);
            return 0;
        }
        g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", TRUE, nullptr);
        activate(GTK_APPLICATION(a), GINT_TO_POINTER(settings ? 1 : 0));
        return 0;
    }), nullptr);
    const int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
