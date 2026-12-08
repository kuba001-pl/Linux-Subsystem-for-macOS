#include "wsm/host_os.hpp"
#include "wsm/updater.hpp"
#include "wsm/version.hpp"

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#else
#include "wsm/paths.hpp"
#include "wsm/posix_process.hpp"
#include <curl/curl.h>
#include <thread>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace wsm::runtime {
namespace {

#ifdef _WIN32
constexpr const wchar_t* kHost = L"api.github.com";
constexpr const wchar_t* kLatestPath = L"/repos/mxhm11cr/WSM/releases/latest";
#else
constexpr const char* kHost = "api.github.com";
// LSM's own releases: WSM's are Windows installers.
constexpr const char* kLatestPath = "/repos/kuba001-pl/Linux-Subsystem-for-macOS/releases/latest";
// Where a person gets the newest release; LSM itself never downloads or runs it.
constexpr const char* kReleasePage = "https://github.com/kuba001-pl/Linux-Subsystem-for-macOS/releases/latest";
constexpr const char* kTarballPrefix = "https://api.github.com/repos/kuba001-pl/Linux-Subsystem-for-macOS/tarball/";
#endif
constexpr const char* kWingetId = "mxhm11cr.WSM";

int64_t unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

#ifdef _WIN32
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
#endif

std::string jesc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (static_cast<unsigned char>(c) >= 0x20) o += c;
    }
    return o;
}

#ifdef _WIN32
// HTTPS GET with redirects (release assets redirect to GitHub's object storage). Writes the
// body to `file` when given, else returns it in `body`. Only https URLs are followed.
bool https_get(const std::wstring& url, std::string* body, const std::wstring& file, uint64_t max_bytes, std::string& error) {
    URL_COMPONENTS uc{}; uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {}, path[4096] = {};
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 4095;
    wchar_t extra[2048] = {};
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2047;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) { error = "Bad update address."; return false; }
    HINTERNET session = WinHttpOpen(L"WSM-Updater", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) { error = "Windows' HTTP client isn't available."; return false; }
    WinHttpSetTimeouts(session, 10000, 15000, 30000, 60000);
    HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
    std::wstring object = std::wstring(path) + extra;
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    bool ok = false;
    if (request) {
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
        const wchar_t* headers = L"Accept: application/vnd.github+json, application/octet-stream\r\n";
        if (WinHttpSendRequest(request, headers, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(request, nullptr)) {
            DWORD status = 0, len = sizeof(status);
            WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                &status, &len, WINHTTP_NO_HEADER_INDEX);
            if (status == 200) {
                std::ofstream out;
                if (!file.empty()) out.open(fs::path(file), std::ios::binary | std::ios::trunc);
                uint64_t total = 0;
                ok = file.empty() || static_cast<bool>(out);
                for (DWORD avail = 0; ok && WinHttpQueryDataAvailable(request, &avail) && avail;) {
                    std::vector<char> buf(avail);
                    DWORD got = 0;
                    if (!WinHttpReadData(request, buf.data(), avail, &got)) { ok = false; break; }
                    total += got;
                    if (total > max_bytes) { ok = false; error = "The update is larger than expected."; break; }
                    if (file.empty()) body->append(buf.data(), got);
                    else out.write(buf.data(), got);
                }
                if (!file.empty()) { out.close(); ok = ok && static_cast<bool>(out); }
                if (!ok && error.empty()) error = "The download was interrupted.";
            } else {
                error = status == 404 ? "No WSM release was found." : "GitHub answered with HTTP " + std::to_string(status) + ".";
            }
        } else {
            error = "WSM couldn't reach GitHub. Check the internet connection.";
        }
    } else {
        error = "WSM couldn't reach GitHub.";
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}
#else
// HTTPS GET with redirects through libcurl, into `body` (Linux downloads nothing else). Only
// https URLs are followed.
bool https_get(const std::string& url, std::string& body, uint64_t max_bytes, std::string& error) {
    if (url.rfind("https://", 0) != 0) { error = "Bad update address."; return false; }
    static std::once_flag init;
    std::call_once(init, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    CURL* curl = curl_easy_init();
    if (!curl) { error = "LSM's HTTP client isn't available."; return false; }
    struct Sink { CURL* curl; std::string* body; uint64_t max; bool too_big; } sink{curl, &body, max_bytes, false};
    auto write = +[](char* p, size_t size, size_t n, void* user) -> size_t {
        auto* k = static_cast<Sink*>(user);
        long status = 0;
        curl_easy_getinfo(k->curl, CURLINFO_RESPONSE_CODE, &status);
        if (status != 200) return size * n;   // a redirect's or an error's body
        if (k->body->size() + size * n > k->max) { k->too_big = true; return 0; }
        k->body->append(p, size * n);
        return size * n;
    };
    curl_slist* headers = curl_slist_append(nullptr, "Accept: application/vnd.github+json, application/octet-stream");
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "LSM-Updater");   // GitHub's API refuses requests without one
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
#endif
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);               // called from a worker thread
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);  // the WinHTTP timeouts, roughly
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    const CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (sink.too_big) { error = "The update is larger than expected."; return false; }
    if (rc == CURLE_COULDNT_RESOLVE_HOST || rc == CURLE_COULDNT_CONNECT || rc == CURLE_OPERATION_TIMEDOUT ||
        rc == CURLE_COULDNT_RESOLVE_PROXY || rc == CURLE_SSL_CONNECT_ERROR || rc == CURLE_PEER_FAILED_VERIFICATION) {
        error = "LSM couldn't reach GitHub. Check the internet connection.";
        return false;
    }
    if (rc != CURLE_OK) { error = "The download was interrupted."; return false; }
    if (status != 200) {
        error = status == 404 ? "No LSM release was found." : "GitHub answered with HTTP " + std::to_string(status) + ".";
        return false;
    }
    return true;
}
#endif

std::string json_string_after(const std::string& json, const std::string& key, size_t from = 0, size_t* at = nullptr) {
    const std::string k = "\"" + key + "\"";
    size_t p = json.find(k, from);
    if (p == std::string::npos) return {};
    p = json.find(':', p + k.size());
    if (p == std::string::npos) return {};
    p = json.find('"', p);
    if (p == std::string::npos) return {};
    const size_t e = json.find('"', p + 1);
    if (e == std::string::npos) return {};
    if (at) *at = p;
    return json.substr(p + 1, e - p - 1);
}

#ifdef _WIN32
bool sha256_file(const fs::path& file, std::string& hex) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;
    bool ok = BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0;
    std::ifstream in(file, std::ios::binary);
    std::vector<char> buf(1 << 20);
    while (ok && in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = in.gcount();
        if (n > 0) ok = BCryptHashData(hash, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(n), 0) == 0;
    }
    unsigned char digest[32] = {};
    ok = ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return false;
    char h[65] = {};
    for (int i = 0; i < 32; ++i) snprintf(h + i * 2, 3, "%02x", digest[i]);
    hex = h;
    return true;
}

int run_capture(const std::wstring& cmdline, std::string& out, DWORD timeout_ms) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::wstring cl = cmdline;
    if (!CreateProcessW(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr); return -1;
    }
    CloseHandle(wr);
    const auto deadline = GetTickCount64() + timeout_ms;
    char buf[4096]; DWORD n = 0, avail = 0;
    for (;;) {
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail && ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n)
            if (out.size() < (1 << 20)) out.append(buf, n);
        if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) break;
        if (GetTickCount64() > deadline) { TerminateProcess(pi.hProcess, 1); break; }
    }
    while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail && ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n) out.append(buf, n);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(rd); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

// A process that outlives wsmd: no handle inheritance, outside wsmd's job, no console window.
bool launch_detached(const std::wstring& cmdline) {
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring cl = cmdline;
    BOOL ok = CreateProcessW(nullptr, cl.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi);
    if (!ok) ok = CreateProcessW(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
                                 nullptr, nullptr, &si, &pi);
    if (!ok) return false;
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return true;
}

std::wstring system_cmd() {
    wchar_t dir[MAX_PATH] = {};
    GetSystemDirectoryW(dir, MAX_PATH);
    return std::wstring(dir) + L"\\cmd.exe";
}
#endif

} // namespace

int compare_versions(const std::string& a, const std::string& b) {
    auto parts = [](const std::string& v) {
        std::vector<long> out;
        long cur = -1;
        for (char c : v) {
            if (c >= '0' && c <= '9') cur = (cur < 0 ? 0 : cur) * 10 + (c - '0');
            else if (c == '.' || c == '-' || c == '+') { if (cur >= 0) out.push_back(cur); cur = -1; if (c != '.') break; }
        }
        if (cur >= 0) out.push_back(cur);
        return out;
    };
    auto x = parts(a), y = parts(b);
    for (size_t i = 0; i < std::max(x.size(), y.size()); ++i) {
        const long p = i < x.size() ? x[i] : 0, q = i < y.size() ? y[i] : 0;
        if (p != q) return p < q ? -1 : 1;
    }
    return 0;
}

Updater::Updater(std::string wsm_root) : root_(std::move(wsm_root)) {
    st_.current = kWsmVersion;
    std::error_code ec;
    st_.automatic = fs::exists(root_ + wsm::host_path("\\runtime\\config\\auto-update"), ec);
    std::ifstream last(root_ + wsm::host_path("\\runtime\\config\\update-checked"));
    last >> st_.checked_at;
}

Updater::~Updater() {
    if (worker_.joinable()) worker_.join();
}

UpdateState Updater::state() const {
    std::lock_guard<std::mutex> l(mu_);
    return st_;
}

std::string Updater::state_json() const {
    const UpdateState s = state();
    std::ostringstream o;
    o << "{\"current\":\"" << jesc(s.current) << "\",\"latest\":\"" << jesc(s.latest) << "\",\"available\":"
      << (s.available ? "true" : "false") << ",\"checking\":" << (s.checking ? "true" : "false")
      << ",\"installing\":" << (s.installing ? "true" : "false") << ",\"automatic\":" << (s.automatic ? "true" : "false")
      << ",\"winget\":" << (s.winget ? "true" : "false") << ",\"checked_at\":" << s.checked_at
      << ",\"error\":\"" << jesc(s.error) << "\"}";
    return o.str();
}

void Updater::set_automatic(bool on) {
    std::error_code ec;
    const std::string marker = root_ + wsm::host_path("\\runtime\\config\\auto-update");
    if (on) { fs::create_directories(root_ + wsm::host_path("\\runtime\\config"), ec); std::ofstream(marker) << "on\n"; }
    else fs::remove(marker, ec);
    std::lock_guard<std::mutex> l(mu_);
    st_.automatic = on;
}

bool Updater::detect_winget() const {
#ifdef _WIN32
    std::string out;
    const int rc = run_capture(L"winget list --id " + widen(kWingetId) + L" -e --accept-source-agreements --disable-interactivity", out, 60000);
    return rc == 0 && out.find(kWingetId) != std::string::npos;
#else
    return false;   // winget is Windows' package manager
#endif
}

void Updater::check_async() {
    if (busy_.exchange(true)) return;
    if (worker_.joinable()) worker_.join();
    { std::lock_guard<std::mutex> l(mu_); st_.checking = true; st_.error.clear(); }
    worker_ = std::thread([this] { check_now(); busy_ = false; });
}

void Updater::check_now() {
    std::string body, error;
#ifdef _WIN32
    const bool got = https_get(std::wstring(L"https://") + kHost + kLatestPath, &body, L"", 4u << 20, error);
#else
    const bool got = https_get(std::string("https://") + kHost + kLatestPath, body, 4u << 20, error);
#endif
    UpdateState next;
    {
        std::lock_guard<std::mutex> l(mu_);
        next = st_;
    }
    next.checking = false;
    next.checked_at = unix_now();
    std::ofstream(root_ + wsm::host_path("\\runtime\\config\\update-checked")) << next.checked_at << "\n";
    if (!got) {
        next.error = error;
    } else {
        std::string tag = json_string_after(body, "tag_name");
        while (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
        next.latest = tag;
        next.error.clear();
#ifdef _WIN32
        // The Windows installer asset: WSM-Setup-<version>.exe.
        next.installer_url.clear(); next.installer_size = 0; next.installer_sha256.clear();
        for (size_t from = 0;;) {
            size_t at = 0;
            const std::string url = json_string_after(body, "browser_download_url", from, &at);
            if (url.empty()) break;
            from = at + 1;
            const std::string name = url.substr(url.find_last_of('/') + 1);
            if (name.rfind("WSM-Setup-", 0) != 0 || name.size() < 5 || name.substr(name.size() - 4) != ".exe") continue;
            if (url.rfind("https://github.com/", 0) != 0) continue;
            next.installer_url = url;
            // Fields of the same asset come before browser_download_url.
            const size_t asset_start = body.rfind("\"url\"", at);
            const size_t size_at = body.rfind("\"size\":", at);
            if (size_at != std::string::npos && (asset_start == std::string::npos || size_at > asset_start))
                next.installer_size = std::strtoull(body.c_str() + size_at + 7, nullptr, 10);
            size_t digest_at = 0;
            const std::string digest = json_string_after(body, "digest", asset_start == std::string::npos ? 0 : asset_start, &digest_at);
            if (digest_at < at && digest.rfind("sha256:", 0) == 0) next.installer_sha256 = digest.substr(7);
            break;
        }
#else
        // No Linux installer is published: the release's source archive stands for it. It is
        // only reported, never downloaded (see install()); GitHub publishes no digest for it.
        next.installer_url.clear(); next.installer_size = 0; next.installer_sha256.clear();
        const std::string tarball = json_string_after(body, "tarball_url");
        if (tarball.rfind(kTarballPrefix, 0) == 0) next.installer_url = tarball;
#endif
        next.available = !tag.empty() && compare_versions(tag, next.current) > 0 && !next.installer_url.empty();
        if (next.available) next.winget = detect_winget();
    }
    std::lock_guard<std::mutex> l(mu_);
    st_ = next;
}

void Updater::tick(bool runtime_stopped) {
    UpdateState s = state();
    if (s.checking || s.installing) return;
    if (unix_now() - s.checked_at > 24 * 3600) { check_async(); return; }
#ifdef _WIN32
    if (s.available && s.automatic && runtime_stopped) {
        std::string error;
        install(error);
    }
#else
    (void)runtime_stopped;   // Linux never installs an update by itself (see install())
#endif
}

bool Updater::install(std::string& error) {
    UpdateState s = state();
#ifdef _WIN32
    if (!s.available) { error = "WSM is up to date."; return false; }
#else
    if (!s.available) { error = "LSM is up to date."; return false; }
#endif
    if (s.installing) { error = "The update is already being installed."; return false; }
#ifdef _WIN32
    { std::lock_guard<std::mutex> l(mu_); st_.installing = true; st_.error.clear(); }
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const fs::path bin = fs::path(exe).parent_path();
    const std::wstring manager = (bin / L"WsmManager.exe").wstring();
    std::wstring cmd;
    if (s.winget) {
        cmd = L"\"" + system_cmd() + L"\" /c winget upgrade --id " + widen(kWingetId) +
              L" -e --silent --accept-package-agreements --accept-source-agreements --disable-interactivity"
              L" --override \"/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /UPGRADE=1\" & start \"\" \"" + manager + L"\"";
    } else {
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / L"WSM-Update";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const fs::path setup = dir / (L"WSM-Setup-" + widen(s.latest) + L".exe");
        std::string dl_error;
        bool ok = https_get(widen(s.installer_url), nullptr, setup.wstring(), 1ull << 31, dl_error);
        if (ok && s.installer_size && fs::file_size(setup, ec) != s.installer_size) { ok = false; dl_error = "The downloaded update is incomplete."; }
        if (ok && !s.installer_sha256.empty()) {
            std::string hex;
            if (!sha256_file(setup, hex) || hex != s.installer_sha256) { ok = false; dl_error = "The downloaded update didn't match its published checksum."; }
        }
        if (!ok) {
            fs::remove(setup, ec);
            std::lock_guard<std::mutex> l(mu_);
            st_.installing = false; st_.error = dl_error; error = dl_error;
            return false;
        }
        const fs::path app = bin.parent_path();
        cmd = L"\"" + system_cmd() + L"\" /c \"\"" + setup.wstring() + L"\" /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /UPGRADE=1 /DIR=\"" +
              app.wstring() + L"\" & start \"\" \"" + manager + L"\"\"";
    }
    if (!launch_detached(cmd)) {
        std::lock_guard<std::mutex> l(mu_);
        st_.installing = false; st_.error = "The update couldn't be started."; error = st_.error;
        return false;
    }
    return true;
#else
    // Linux: LSM never downloads or runs an installer. Updating means installing the new release
    // the way LSM was installed, which is the person's own step: the release page opens in the
    // browser and the answer says what to do. Nothing was installed, so this returns false.
    error = "LSM " + s.latest + " is available. LSM doesn't install updates by itself on Linux: quit LSM, get the "
            "new release from " + kReleasePage + " and run scripts/install.sh in it. The macOS runtime, apps and "
            "settings stay.";
    if (const std::string opener = wsm::core::find_executable_in_path("xdg-open"); !opener.empty()) {
        wsm::core::SpawnOptions options;
        options.owned = false;   // the browser outlives lsmd
        wsm::core::ChildProcess browser;
        if (browser.spawn({opener, kReleasePage}, options)) {
            error = "The release page opens in your browser. " + error;
            // Reaped off lsmd's request thread: xdg-open can take seconds (or stay, as the browser).
            std::thread([b = std::move(browser)]() mutable { b.wait(); }).detach();
        }
    }
    std::lock_guard<std::mutex> l(mu_);
    st_.error = error;
    return false;
#endif
}

} // namespace wsm::runtime
