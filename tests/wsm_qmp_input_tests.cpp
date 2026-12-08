#include "wsm/qmp_unix.hpp"
#ifdef _WIN32
#include <winsock2.h>
#include <afunix.h>
#include <windows.h>
using SockType = SOCKET;
constexpr SockType kBadSock = INVALID_SOCKET;
static void close_sock(SockType s) { closesocket(s); }
static unsigned long current_pid() { return GetCurrentProcessId(); }
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
using SockType = int;
constexpr SockType kBadSock = -1;
static void close_sock(SockType s) { ::close(s); }
static unsigned long current_pid() { return static_cast<unsigned long>(getpid()); }
#endif
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

static bool read_line(SockType socket, std::string& out) {
    out.clear(); char c;
    while (recv(socket, &c, 1, 0) == 1) {
        if (c == '\n') return true;
        if (c != '\r') out += c;
    }
    return false;
}
static void respond(SockType socket, const char* text) {
#ifdef _WIN32
    send(socket, text, static_cast<int>(std::strlen(text)), 0);
#else
    send(socket, text, std::strlen(text), MSG_NOSIGNAL);
#endif
}

int main() {
#ifdef _WIN32
    WSADATA winsock{};
    if (WSAStartup(MAKEWORD(2, 2), &winsock)) return 1;
#endif
    const auto path = (std::filesystem::temp_directory_path() /
        ("wsm-qmp-input-test-" + std::to_string(current_pid()) + ".sock")).string();
    std::error_code ec;
    std::filesystem::remove(path, ec);
    sockaddr_un address{};
    if (path.size() >= sizeof(address.sun_path)) return 1;
    SockType listener = socket(AF_UNIX, SOCK_STREAM, 0);
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (listener == kBadSock || bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) || listen(listener, 1)) return 1;
    bool pressed = false, rejected_release = false, retried_release = false;
    std::thread server([&] {
        SockType client = accept(listener, nullptr, nullptr);
#ifdef _WIN32
        DWORD timeout = 3000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
        struct timeval tv{3, 0};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
        respond(client, "{\"QMP\":{}}\n");
        std::string request;
        if (read_line(client, request)) respond(client, "{\"return\":{}}\n");
        if (read_line(client, request)) {
            pressed = request.find("\"down\":true") != std::string::npos;
            respond(client, "{\"return\":{}}\n");
        }
        if (read_line(client, request)) {
            rejected_release = request.find("\"down\":false") != std::string::npos;
            respond(client, "{\"error\":{\"class\":\"GenericError\",\"desc\":\"simulated\"}}\n");
        }
        retried_release = read_line(client, request) && request.find("\"down\":false") != std::string::npos;
        if (retried_release) respond(client, "{\"return\":{}}\n");
        close_sock(client);
    });
    const bool result = wsm::core::QmpUnixClient(path).send_key_combo({"ctrl", "c"}, 0);
    server.join(); close_sock(listener);
    std::filesystem::remove(path, ec);
#ifdef _WIN32
    WSACleanup();
#endif
    if (!pressed || !rejected_release || !retried_release || result) return 1;
    std::cout << "QMP retries a rejected key release and reports the original error.\n";
}
