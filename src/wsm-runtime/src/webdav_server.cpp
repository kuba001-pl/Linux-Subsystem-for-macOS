#include "wsm/webdav_server.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include "wsm/socket_compat.hpp"
#include <pwd.h>
#endif
#include "wsm/host_os.hpp"   // after winsock2.h: it includes windows.h

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>

namespace wsm::runtime {
namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------- text helpers

#ifdef _WIN32
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
#endif

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string url_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            o.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        } else {
            o.push_back(s[i]);
        }
    }
    return o;
}

std::string url_encode_segment(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o.push_back(static_cast<char>(c));
        else { o.push_back('%'); o.push_back(hex[c >> 4]); o.push_back(hex[c & 15]); }
    }
    return o;
}

std::string xml_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            default: o.push_back(c);
        }
    }
    return o;
}

std::string http_date(std::time_t t) {
    std::tm g{};
#ifdef _WIN32
    gmtime_s(&g, &t);
#else
    gmtime_r(&t, &g);
#endif
    char b[64];
    std::strftime(b, sizeof(b), "%a, %d %b %Y %H:%M:%S GMT", &g);
    return b;
}

std::string iso_date(std::time_t t) {
    std::tm g{};
#ifdef _WIN32
    gmtime_s(&g, &t);
#else
    gmtime_r(&t, &g);
#endif
    char b[64];
    std::strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &g);
    return b;
}

std::time_t to_time_t(fs::file_time_type ft) {
    using namespace std::chrono;
    auto sys = time_point_cast<system_clock::duration>(ft - fs::file_time_type::clock::now() + system_clock::now());
    return system_clock::to_time_t(sys);
}

// macOS writes these next to every file on a network volume; they never reach Windows.
bool is_mac_litter(const std::string& name) {
    return name.rfind("._", 0) == 0 || name == ".DS_Store" || name == ".localized" || name == ".metadata_never_index" ||
           name == ".Spotlight-V100" || name == ".Trashes" || name == ".fseventsd" || name == ".hidden";
}

#ifdef _WIN32
// Windows files nobody can open, or that only confuse a Mac app.
bool is_windows_system(const std::wstring& name) {
    static const wchar_t* skip[] = {L"$recycle.bin", L"system volume information", L"pagefile.sys", L"hiberfil.sys",
                                    L"swapfile.sys", L"dumpstack.log.tmp", L"dumpstack.log", L"$winreagent", L"config.msi",
                                    L"recovery", L"$windows.~ws", L"$windows.~bt", L"$sysreset"};
    std::wstring l = name;
    for (auto& c : l) c = static_cast<wchar_t>(std::towlower(c));
    for (auto* s : skip) if (l == s) return true;
    return false;
}
#endif

// ---------------------------------------------------------------- socket helpers

bool send_all(SOCKET s, const char* p, size_t n) {
    while (n) {
#ifdef _WIN32
        int k = send(s, p, static_cast<int>(std::min<size_t>(n, 1 << 20)), 0);
#else
        // MSG_NOSIGNAL: a Mac that hangs up mid-file must not SIGPIPE the daemon.
        ssize_t k = send(s, p, std::min<size_t>(n, 1 << 20), MSG_NOSIGNAL);
#endif
        if (k <= 0) return false;
        p += k; n -= static_cast<size_t>(k);
    }
    return true;
}
bool send_all(SOCKET s, const std::string& d) { return send_all(s, d.data(), d.size()); }

struct Conn {
    SOCKET s;
    std::string buf;   // bytes received but not consumed yet
    bool fill() {
        char tmp[65536];
        int k = recv(s, tmp, sizeof(tmp), 0);
        if (k <= 0) return false;
        buf.append(tmp, static_cast<size_t>(k));
        return true;
    }
    bool read_line(std::string& line) {
        for (;;) {
            size_t nl = buf.find("\r\n");
            if (nl != std::string::npos) { line = buf.substr(0, nl); buf.erase(0, nl + 2); return true; }
            if (buf.size() > 65536 || !fill()) return false;
        }
    }
    // Calls sink(data, n) for exactly n bytes of body.
    template <class F> bool read_body(uint64_t n, F&& sink) {
        while (n) {
            if (buf.empty() && !fill()) return false;
            size_t k = static_cast<size_t>(std::min<uint64_t>(n, buf.size()));
            if (!sink(buf.data(), k)) return false;
            buf.erase(0, k);
            n -= k;
        }
        return true;
    }
    template <class F> bool read_chunked(F&& sink) {
        for (;;) {
            std::string line;
            if (!read_line(line)) return false;
            uint64_t n = std::strtoull(line.c_str(), nullptr, 16);
            if (n == 0) { std::string t; while (read_line(t) && !t.empty()) {} return true; }
            if (!read_body(n, sink)) return false;
            std::string crlf;
            if (!read_line(crlf)) return false;
        }
    }
};

struct Request {
    std::string method, path, version;
    std::map<std::string, std::string> h;   // lower-case names
    std::string header(const std::string& k) const { auto it = h.find(k); return it == h.end() ? std::string() : it->second; }
};

std::string response(int code, const char* reason, const std::string& body = {}, const std::string& type = {},
                     const std::string& extra = {}) {
    std::ostringstream o;
    o << "HTTP/1.1 " << code << " " << reason << "\r\n"
      << "Server: WSM\r\nDAV: 1,2\r\nMS-Author-Via: DAV\r\n"
      << "Content-Length: " << body.size() << "\r\n";
    if (!type.empty()) o << "Content-Type: " << type << "\r\n";
    o << extra << "\r\n" << body;
    return o.str();
}

// ---------------------------------------------------------------- path mapping

// "/C/Users/x" (decoded, after the token) -> C:\Users\x. Empty path = the drive list.
// Linux: "/Home/x" -> <shared folder>/x; the shared folders take the drives' place.
struct Target {
    bool root = false;            // the list of drives
    bool litter = false;          // a macOS AppleDouble/.DS_Store name: accepted, never stored
    fs::path path;                // otherwise the Windows path
    std::vector<std::string> segs;
};

#ifndef _WIN32
// The shared folders (one server per process): name -> canonical folder, set by start().
std::vector<std::pair<std::string, fs::path>>& shares() { static std::vector<std::pair<std::string, fs::path>> v; return v; }
std::mutex& shares_mu() { static std::mutex m; return m; }

bool share_folder(const std::string& name, fs::path& folder) {
    std::lock_guard<std::mutex> lk(shares_mu());
    for (auto& [n, f] : shares()) if (n == name) { folder = f; return true; }
    return false;
}

bool under(const fs::path& p, const fs::path& root) {
    const fs::path rel = p.lexically_relative(root);
    return !rel.empty() && *rel.begin() != "..";
}

// A share must not lead out of its folder through a symlink. (Windows shares whole drives, so a
// junction there only reaches another shared drive.) Every existing link on the way is resolved;
// a dangling one is refused, since a PUT through it would create its target wherever it points.
// FIFOs, sockets and devices are refused too: opening a FIFO would hang the request. Only host
// programs can make links here (WebDAV has no way to).
bool inside_share(const fs::path& p, const fs::path& root) {
    if (!under(p, root)) return false;
    std::error_code ec;
    fs::path q = root;
    for (const auto& part : p.lexically_relative(root)) {
        if (part == ".") continue;
        q /= part;
        const auto st = fs::symlink_status(q, ec);
        if (!fs::exists(st)) break;   // a new name: nothing below it exists either
        if (fs::is_symlink(st) && !fs::exists(q, ec)) return false;
    }
    const fs::path real = fs::weakly_canonical(p, ec);
    if (ec || !under(real, root)) return false;
    const auto st = fs::status(real, ec);
    return !fs::exists(st) || fs::is_regular_file(st) || fs::is_directory(st);
}

// A listing's entry: plain files and folders pass at once, links and the rest are checked.
bool entry_inside_share(const fs::directory_entry& e, const fs::path& root) {
    std::error_code ec;
    if (!e.is_symlink(ec) && !ec && (e.is_regular_file(ec) || e.is_directory(ec))) return true;
    return inside_share(e.path(), root);
}

fs::path home_folder() {
    std::string home = wsm::get_env("HOME");
    if (home.empty())
        if (const passwd* pw = getpwuid(getuid()); pw && pw->pw_dir) home = pw->pw_dir;
    return home;
}
#endif

bool map_path(const std::string& rel, Target& t) {
    std::vector<std::string> segs;
    std::string cur;
    for (char c : rel + "/") {
        if (c == '/') { if (!cur.empty()) segs.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    for (auto& s : segs) {
        if (s == "." || s == "..") return false;
        for (unsigned char c : s) if (c < 0x20 || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return false;
    }
    t.segs = segs;
    if (segs.empty()) { t.root = true; return true; }
#ifdef _WIN32
    if (segs[0].size() != 1 || !std::isalpha(static_cast<unsigned char>(segs[0][0]))) return false;
    std::wstring p = widen(std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(segs[0][0])))) + ":\\");
    for (size_t i = 1; i < segs.size(); ++i) {
        p += widen(segs[i]);
        if (i + 1 < segs.size()) p += L"\\";
    }
    t.path = fs::path(p);
#else
    fs::path root;
    if (!share_folder(segs[0], root)) return false;
    fs::path p = root;
    for (size_t i = 1; i < segs.size(); ++i) p /= segs[i];
    if (!inside_share(p, root)) return false;
    t.path = p;
#endif
    t.litter = segs.size() > 1 && is_mac_litter(segs.back());
    return true;
}

std::vector<std::string> drives() {
    std::vector<std::string> d;
#ifdef _WIN32
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', 0};
        UINT type = GetDriveTypeW(root);
        if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE) d.push_back(std::string(1, static_cast<char>('A' + i)));
    }
#else
    std::lock_guard<std::mutex> lk(shares_mu());
    for (auto& share : shares()) d.push_back(share.first);
#endif
    return d;
}

std::string mime_of(const fs::path& p) {
#ifdef _WIN32
    std::string e = lower(narrow(p.extension().wstring()));
#else
    std::string e = lower(p.extension().string());
#endif
    static const std::map<std::string, std::string> m = {
        {".txt", "text/plain"}, {".html", "text/html"}, {".htm", "text/html"}, {".css", "text/css"},
        {".js", "text/javascript"}, {".json", "application/json"}, {".png", "image/png"}, {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"}, {".gif", "image/gif"}, {".pdf", "application/pdf"}, {".mp4", "video/mp4"},
        {".mov", "video/quicktime"}, {".mp3", "audio/mpeg"}, {".zip", "application/zip"}, {".svg", "image/svg+xml"}};
    auto it = m.find(e);
    return it == m.end() ? "application/octet-stream" : it->second;
}

// One <D:response> of a PROPFIND.
std::string prop_entry(const std::string& href, const std::string& name, bool dir, uint64_t size, std::time_t mtime,
                       uint64_t quota_free = 0, uint64_t quota_used = 0, bool quota = false, const std::string& type = {}) {
    std::ostringstream o;
    o << "<D:response><D:href>" << xml_escape(href) << "</D:href><D:propstat><D:prop>"
      << "<D:displayname>" << xml_escape(name) << "</D:displayname>"
      << (dir ? "<D:resourcetype><D:collection/></D:resourcetype>" : "<D:resourcetype/>")
      << "<D:getlastmodified>" << http_date(mtime) << "</D:getlastmodified>"
      << "<D:creationdate>" << iso_date(mtime) << "</D:creationdate>";
    if (!dir) {
        o << "<D:getcontentlength>" << size << "</D:getcontentlength>"
          << "<D:getcontenttype>" << type << "</D:getcontenttype>"
          << "<D:getetag>\"" << std::hex << (static_cast<uint64_t>(mtime) ^ (size << 20)) << std::dec << "\"</D:getetag>";
    }
    if (quota) o << "<D:quota-available-bytes>" << quota_free << "</D:quota-available-bytes><D:quota-used-bytes>" << quota_used << "</D:quota-used-bytes>";
    o << "<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope><D:locktype><D:write/></D:locktype></D:lockentry></D:supportedlock>"
      << "<D:lockdiscovery/></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
    return o.str();
}

// AppleDouble / Finder files, by lower-case Windows path (one server per process).
std::map<std::string, std::string>& litter_store() { static std::map<std::string, std::string> m; return m; }
std::mutex& litter_mu() { static std::mutex m; return m; }

bool dest_target(const Request& r, const std::string& token, Target& t) {
    std::string d = r.header("destination");
    size_t scheme = d.find("://");
    if (scheme != std::string::npos) {
        size_t slash = d.find('/', scheme + 3);
        d = slash == std::string::npos ? "/" : d.substr(slash);
    }
    d = url_decode(d);
    const std::string pre = "/" + token;
    if (d.rfind(pre, 0) != 0) return false;
    return map_path(d.substr(pre.size()), t);
}

} // namespace

WebDavServer::WebDavServer(uint16_t port, std::string token) : port_(port), token_(std::move(token)) {}
WebDavServer::~WebDavServer() { stop(); }

bool WebDavServer::start(std::string& err) {
    if (running_.load()) return true;
#ifdef _WIN32
    WSADATA w{};
    WSAStartup(MAKEWORD(2, 2), &w);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { err = "socket"; return false; }
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
#else
    {
        std::error_code ec;
        const fs::path folder = fs::canonical(share_folder_.empty() ? home_folder() : fs::path(share_folder_), ec);
        if (ec || !fs::is_directory(folder, ec) || share_name_.empty() || share_name_.find('/') != std::string::npos) {
            err = "the shared folder isn't available";
            return false;
        }
        std::lock_guard<std::mutex> lk(shares_mu());
        shares() = {{share_name_, folder}};
    }
    // CLOEXEC: helper programs started later must not inherit the share's sockets.
    SOCKET s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { err = "socket"; return false; }
    // Linux never lets two listeners share a port; this only lets a restarted daemon bind while
    // the last one's connections are in TIME_WAIT.
    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port_);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   // only this PC (and the runtime through QEMU)
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(s, 16) != 0) {
        err = "port " + std::to_string(port_) + " is in use";
        closesocket(s);
        return false;
    }
    listen_ = static_cast<uintptr_t>(s);
    running_.store(true);
    acceptor_ = std::thread(&WebDavServer::accept_loop, this);
    return true;
}

void WebDavServer::stop() {
    if (!running_.exchange(false)) return;
#ifndef _WIN32
    shutdown(static_cast<SOCKET>(listen_), SHUT_RDWR);   // closing alone doesn't wake accept() on Linux
#endif
    closesocket(static_cast<SOCKET>(listen_));
    if (acceptor_.joinable()) acceptor_.join();
}

void WebDavServer::accept_loop() {
    while (running_.load()) {
#ifdef _WIN32
        SOCKET c = accept(static_cast<SOCKET>(listen_), nullptr, nullptr);
#else
        SOCKET c = accept4(static_cast<SOCKET>(listen_), nullptr, nullptr, SOCK_CLOEXEC);
#endif
        if (c == INVALID_SOCKET) { if (!running_.load()) break; wsm::sleep_ms(50); continue; }
        if (clients_.load() >= 32) { closesocket(c); continue; }
        clients_.fetch_add(1);
        std::thread([this, c] { serve(static_cast<uintptr_t>(c)); clients_.fetch_sub(1); }).detach();
    }
}

void WebDavServer::serve(uintptr_t sock) {
    SOCKET s = static_cast<SOCKET>(sock);
#ifdef _WIN32
    DWORD to = 120000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
#else
    timeval to{120, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof(to));
#endif
    Conn c{s, {}};
    const std::string pre = "/" + token_;

    for (;;) {
        // ---- request line and headers
        Request r;
        std::string line;
        if (!c.read_line(line)) break;
        if (line.empty()) continue;
        {
            std::istringstream rl(line);
            rl >> r.method >> r.path >> r.version;
        }
        bool bad = false;
        while (c.read_line(line) && !line.empty()) {
            size_t colon = line.find(':');
            if (colon == std::string::npos) { bad = true; continue; }
            std::string v = line.substr(colon + 1);
            while (!v.empty() && v.front() == ' ') v.erase(0, 1);
            r.h[lower(line.substr(0, colon))] = v;
        }
        if (bad || r.method.empty()) break;
        const bool close_after = lower(r.header("connection")) == "close";
        const bool chunked = lower(r.header("transfer-encoding")).find("chunked") != std::string::npos;
        const uint64_t clen = std::strtoull(r.header("content-length").c_str(), nullptr, 10);

        // Reads (or skips) the body before answering, so the connection stays in step.
        std::string small_body;
        auto collect = [&](const char* p, size_t n) { if (small_body.size() < (1 << 20)) small_body.append(p, n); return true; };
        auto drain = [&] { return chunked ? c.read_chunked(collect) : c.read_body(clen, collect); };

        std::string path = r.path;
        size_t q = path.find('?');
        if (q != std::string::npos) path.erase(q);
        path = url_decode(path);
        Target t;
        bool ok_path = path.rfind(pre, 0) == 0 && (path.size() == pre.size() || path[pre.size()] == '/') &&
                       map_path(path.substr(pre.size()), t);
        std::string out;

        if (!enabled_.load() || !ok_path) {
            drain();
            out = response(!enabled_.load() ? 403 : 404, !enabled_.load() ? "Forbidden" : "Not Found");
            send_all(s, out);
            break;
        }
        // href of the target, as the client should see it.
        std::string href = pre + "/";
        for (size_t i = 0; i < t.segs.size(); ++i) href += url_encode_segment(t.segs[i]) + (i + 1 < t.segs.size() ? "/" : "");
        std::error_code ec;

        // macOS's AppleDouble ("._name") and Finder files: kept in memory, never on the Windows
        // drive. macOS writes one next to a file before opening it and reads it back; when that
        // read failed it reported the file itself as "no permission".
        if (t.litter) {
#ifdef _WIN32
            const std::string key = lower(narrow(t.path.wstring()));
#else
            const std::string key = lower(t.path.string());
#endif
            auto& store = litter_store();
            std::unique_lock<std::mutex> lk(litter_mu());
            auto it = store.find(key);
            if (r.method == "PUT") {
                std::string data;
                lk.unlock();
                auto keep = [&](const char* p, size_t n) { if (data.size() < (1u << 20)) data.append(p, n); return true; };
                if (!(chunked ? c.read_chunked(keep) : c.read_body(clen, keep))) break;
                lk.lock();
                bool existed = store.count(key) != 0;
                if (store.size() < 20000) store[key] = std::move(data);
                out = existed ? response(204, "No Content") : response(201, "Created");
            } else {
                drain();
                if (r.method == "DELETE") { if (it != store.end()) store.erase(it); out = response(204, "No Content"); }
                else if (r.method == "LOCK" || r.method == "UNLOCK" || r.method == "PROPPATCH" || r.method == "OPTIONS")
                    out = r.method == "UNLOCK" ? response(204, "No Content") : response(200, "OK", {}, {},
                          r.method == "LOCK" ? "Lock-Token: <opaquelocktoken:wsm-litter>\r\n" : "");
                else if (it == store.end()) out = response(404, "Not Found");
                else if (r.method == "PROPFIND")
                    out = response(207, "Multi-Status", "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">" +
                                   prop_entry(href, t.segs.back(), false, it->second.size(), std::time(nullptr), 0, 0, false,
                                              "application/octet-stream") + "</D:multistatus>", "application/xml; charset=utf-8");
                else if (r.method == "GET" || r.method == "HEAD")
                    out = response(200, "OK", r.method == "GET" ? it->second : std::string(), "application/octet-stream");
                else if (r.method == "MOVE" || r.method == "COPY") {
                    Target d;
                    if (dest_target(r, token_, d) && d.litter) {
                        std::string v = it->second;
                        if (r.method == "MOVE") store.erase(it);
#ifdef _WIN32
                        store[lower(narrow(d.path.wstring()))] = std::move(v);
#else
                        store[lower(d.path.string())] = std::move(v);
#endif
                    }
                    out = response(201, "Created");
                } else out = response(405, "Method Not Allowed");
            }
            if (!send_all(s, out) || close_after) break;
            continue;
        }

        const bool exists = t.root || fs::exists(t.path, ec);
        const bool is_dir = t.root || (exists && fs::is_directory(t.path, ec));

        if (r.method == "OPTIONS") {
            drain();
            out = response(200, "OK", {}, {}, "Allow: OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, COPY, MOVE, PROPFIND, PROPPATCH, LOCK, UNLOCK\r\n");
        } else if (r.method == "PROPFIND") {
            drain();
            if (!exists) {
                out = response(404, "Not Found");
            } else {
                std::string depth = r.header("depth");
                bool children = is_dir && depth != "0";
                std::string body = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">";
                if (t.root) {
#ifdef _WIN32
                    body += prop_entry(pre + "/", "Windows", true, 0, std::time(nullptr));
                    if (children)
                        for (auto& d : drives()) {
                            ULARGE_INTEGER fr{}, tot{};
                            GetDiskFreeSpaceExW(widen(d + ":\\").c_str(), &fr, &tot, nullptr);
                            body += prop_entry(pre + "/" + d + "/", d, true, 0, std::time(nullptr), fr.QuadPart,
                                               tot.QuadPart - fr.QuadPart, true);
                        }
#else
                    body += prop_entry(pre + "/", "Linux", true, 0, std::time(nullptr));
                    if (children)
                        for (auto& d : drives()) {
                            fs::path folder;
                            share_folder(d, folder);
                            const fs::space_info sp = fs::space(folder, ec);
                            body += prop_entry(pre + "/" + url_encode_segment(d) + "/", d, true, 0, std::time(nullptr),
                                               ec ? 0 : sp.available, ec ? 0 : sp.capacity - sp.available, true);
                        }
#endif
                } else {
                    std::string self_href = href + (is_dir ? "/" : "");
                    std::string name = t.segs.size() == 1 ? t.segs[0] : t.segs.back();
                    uint64_t sz = is_dir ? 0 : fs::file_size(t.path, ec);
                    std::time_t mt = to_time_t(fs::last_write_time(t.path, ec));
                    if (t.segs.size() == 1) {
#ifdef _WIN32
                        ULARGE_INTEGER fr{}, tot{};
                        GetDiskFreeSpaceExW(t.path.wstring().c_str(), &fr, &tot, nullptr);
                        body += prop_entry(self_href, name, true, 0, mt, fr.QuadPart, tot.QuadPart - fr.QuadPart, true);
#else
                        std::error_code e2;
                        const fs::space_info sp = fs::space(t.path, e2);
                        body += prop_entry(self_href, name, true, 0, mt, e2 ? 0 : sp.available,
                                           e2 ? 0 : sp.capacity - sp.available, true);
#endif
                    } else {
                        body += prop_entry(self_href, name, is_dir, sz, mt, 0, 0, false, mime_of(t.path));
                    }
                    if (children) {
                        for (auto it = fs::directory_iterator(t.path, fs::directory_options::skip_permission_denied, ec);
                             !ec && it != fs::directory_iterator(); it.increment(ec)) {
#ifdef _WIN32
                            std::wstring wn = it->path().filename().wstring();
                            if (is_windows_system(wn)) continue;
                            std::string n = narrow(wn);
#else
                            std::string n = it->path().filename().string();
                            fs::path share_root;
                            if (!share_folder(t.segs[0], share_root) || !entry_inside_share(*it, share_root)) continue;
#endif
                            if (is_mac_litter(n)) continue;
                            std::error_code e2;
                            bool d = it->is_directory(e2);
                            if (e2) continue;
                            uint64_t fsz = d ? 0 : it->file_size(e2);
                            if (e2) continue;
                            std::time_t m = to_time_t(it->last_write_time(e2));
                            body += prop_entry(href + "/" + url_encode_segment(n) + (d ? "/" : ""), n, d, fsz, m, 0, 0, false,
                                               d ? std::string() : mime_of(it->path()));
                        }
                    }
                }
                body += "</D:multistatus>";
                out = response(207, "Multi-Status", body, "application/xml; charset=utf-8");
            }
        } else if (r.method == "GET" || r.method == "HEAD") {
            drain();
            if (!exists) {
                out = response(404, "Not Found");
            } else if (is_dir) {
#ifdef _WIN32
                out = response(200, "OK", "<html><body>WSM: Windows drives for macOS.</body></html>", "text/html");
#else
                out = response(200, "OK", "<html><body>LSM: Linux folders for macOS.</body></html>", "text/html");
#endif
            } else {
                uint64_t size = fs::file_size(t.path, ec);
                uint64_t from = 0, to_ = size ? size - 1 : 0;
                bool ranged = false;
                std::string range = r.header("range");
                if (range.rfind("bytes=", 0) == 0 && size) {
                    std::string spec = range.substr(6);
                    size_t dash = spec.find('-');
                    if (dash != std::string::npos) {
                        std::string a = spec.substr(0, dash), b = spec.substr(dash + 1);
                        if (a.empty()) { uint64_t n = std::strtoull(b.c_str(), nullptr, 10); from = n >= size ? 0 : size - n; }
                        else { from = std::strtoull(a.c_str(), nullptr, 10); if (!b.empty()) to_ = std::min<uint64_t>(std::strtoull(b.c_str(), nullptr, 10), size - 1); }
                        ranged = from <= to_ && from < size;
                    }
                }
                uint64_t len = size ? (to_ - from + 1) : 0;
                std::ostringstream hd;
                hd << "HTTP/1.1 " << (ranged ? "206 Partial Content" : "200 OK") << "\r\nServer: WSM\r\nAccept-Ranges: bytes\r\n"
                   << "Content-Type: " << mime_of(t.path) << "\r\nContent-Length: " << len << "\r\n"
                   << "Last-Modified: " << http_date(to_time_t(fs::last_write_time(t.path, ec))) << "\r\n";
                if (ranged) hd << "Content-Range: bytes " << from << "-" << to_ << "/" << size << "\r\n";
                hd << "\r\n";
                if (!send_all(s, hd.str())) break;
                if (r.method == "GET" && len) {
                    std::ifstream f(t.path, std::ios::binary);
                    f.seekg(static_cast<std::streamoff>(from));
                    std::vector<char> b(1 << 20);
                    uint64_t left = len;
                    bool okw = true;
                    while (left && f && okw) {
                        f.read(b.data(), static_cast<std::streamsize>(std::min<uint64_t>(left, b.size())));
                        std::streamsize got = f.gcount();
                        if (got <= 0) break;
                        okw = send_all(s, b.data(), static_cast<size_t>(got));
                        left -= static_cast<uint64_t>(got);
                    }
                    if (!okw || left) break;   // the client can't trust this connection any more
                }
                if (close_after) break;
                continue;
            }
        } else if (r.method == "PUT") {
            if (t.root || t.segs.size() < 2) {
                drain(); out = response(403, "Forbidden");
            } else if (t.litter) {
                if (!(chunked ? c.read_chunked([](const char*, size_t) { return true; })
                              : c.read_body(clen, [](const char*, size_t) { return true; }))) break;
                out = response(201, "Created");
            } else if (!fs::is_directory(t.path.parent_path(), ec)) {
                drain(); out = response(409, "Conflict");
            } else {
                const bool existed = exists;
                std::ofstream f(t.path, std::ios::binary | std::ios::trunc);
                auto write = [&](const char* p, size_t n) { f.write(p, static_cast<std::streamsize>(n)); return true; };
                bool got = chunked ? c.read_chunked(write) : c.read_body(clen, write);
                bool wrote = static_cast<bool>(f);
                f.close();
                if (!got) break;
                out = !wrote ? response(403, "Forbidden") : existed ? response(204, "No Content") : response(201, "Created");
            }
        } else if (r.method == "DELETE") {
            drain();
            if (t.root || t.segs.size() < 2) out = response(403, "Forbidden");
            else if (t.litter) out = response(204, "No Content");
            else if (!exists) out = response(404, "Not Found");
            else { fs::remove_all(t.path, ec); out = ec ? response(403, "Forbidden") : response(204, "No Content"); }
        } else if (r.method == "MKCOL") {
            drain();
            if (t.root || t.segs.size() < 2 || t.litter) out = response(403, "Forbidden");
            else if (exists) out = response(405, "Method Not Allowed");
            else if (!fs::is_directory(t.path.parent_path(), ec)) out = response(409, "Conflict");
            else out = fs::create_directory(t.path, ec) ? response(201, "Created") : response(403, "Forbidden");
        } else if (r.method == "MOVE" || r.method == "COPY") {
            drain();
            Target d;
            bool overwrite = lower(r.header("overwrite")) != "f";
            if (t.root || t.segs.size() < 2 || !dest_target(r, token_, d) || d.root || d.segs.size() < 2) {
                out = response(403, "Forbidden");
            } else if (t.litter || d.litter) {
                out = response(201, "Created");
            } else if (!exists) {
                out = response(404, "Not Found");
            } else {
                bool dest_existed = fs::exists(d.path, ec);
                if (dest_existed && !overwrite) {
                    out = response(412, "Precondition Failed");
                } else {
                    if (dest_existed) fs::remove_all(d.path, ec);
                    ec.clear();
                    if (r.method == "MOVE") fs::rename(t.path, d.path, ec);
#ifdef _WIN32
                    else fs::copy(t.path, d.path, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
#else
                    // Links are copied as links: following one would copy what it points to
                    // from outside the share into it.
                    else fs::copy(t.path, d.path, fs::copy_options::recursive | fs::copy_options::overwrite_existing |
                                  fs::copy_options::copy_symlinks, ec);
#endif
                    out = ec ? response(409, "Conflict") : dest_existed ? response(204, "No Content") : response(201, "Created");
                }
            }
        } else if (r.method == "PROPPATCH") {
            drain();
            std::string body = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>" +
                               xml_escape(href) + "</D:href><D:propstat><D:prop/><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>";
            out = response(207, "Multi-Status", body, "application/xml; charset=utf-8");
        } else if (r.method == "LOCK") {
            drain();
            // Locks are advisory only (one user, one Mac); macOS needs class 2 to mount read-write.
            char tok[64];
#ifdef _WIN32
            snprintf(tok, sizeof(tok), "opaquelocktoken:wsm-%08lx-%08lx", static_cast<unsigned long>(GetTickCount()),
                     static_cast<unsigned long>(reinterpret_cast<uintptr_t>(&c) & 0xffffffff));
#else
            snprintf(tok, sizeof(tok), "opaquelocktoken:wsm-%08lx-%08lx", static_cast<unsigned long>(wsm::tick_ms() & 0xffffffff),
                     static_cast<unsigned long>(reinterpret_cast<uintptr_t>(&c) & 0xffffffff));
#endif
            std::string body = std::string("<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>") +
                               "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope><D:depth>0</D:depth>" +
                               "<D:timeout>Second-3600</D:timeout><D:locktoken><D:href>" + tok + "</D:href></D:locktoken>" +
                               "</D:activelock></D:lockdiscovery></D:prop>";
            if (!exists && !t.root && !t.litter && t.segs.size() >= 2 && fs::is_directory(t.path.parent_path(), ec))
                std::ofstream(t.path, std::ios::binary | std::ios::app);   // LOCK on a new name creates it
            out = response(200, "OK", body, "application/xml; charset=utf-8", std::string("Lock-Token: <") + tok + ">\r\n");
        } else if (r.method == "UNLOCK") {
            drain();
            out = response(204, "No Content");
        } else {
            drain();
            out = response(405, "Method Not Allowed");
        }
        if (const char* lg = std::getenv("WSM_SHARE_LOG")) {   // diagnostics: one line per request
            std::ofstream(lg, std::ios::app) << r.method << " " << path.substr(pre.size()) << " -> " << out.substr(9, 3)
                                             << " depth=" << r.header("depth") << "\n";
        }
        if (!send_all(s, out) || close_after) break;
    }
    closesocket(s);
}

} // namespace wsm::runtime
