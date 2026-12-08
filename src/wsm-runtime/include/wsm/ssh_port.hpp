#pragma once
// The runtime's SSH forward (127.0.0.1:<port> -> macOS :22) lives in vm.toml ([network] ssh_port).
// It used to be 2222 everywhere; another program already listening on 2222 (a dev container,
// another VM, Docker, WSL port proxy, ...) made QEMU fail to start or WSM talk to the wrong server.
// Everything now reads the port from vm.toml, and RuntimeHost/Provisioner move it to a free port
// before starting the runtime when the configured one is taken.
#include "wsm/host_os.hpp"
#include "wsm/socket_compat.hpp"
#ifdef _WIN32
#include <windows.h>
#endif

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

namespace wsm::runtime {

inline constexpr int kDefaultSshPort = 2222;

inline std::string runtime_vm_toml_path(const std::string& root, const std::string& vm = "wsm-default") {
    return root + wsm::host_path("\\runtime\\reims-ctl\\vms\\" + vm + wsm::host_path("\\vm.toml"));
}

// Reads `ssh_port = N` from vm.toml; 2222 when the file or key is missing.
inline int runtime_ssh_port(const std::string& root, const std::string& vm = "wsm-default") {
    std::ifstream in(runtime_vm_toml_path(root, vm), std::ios::binary);
    if (!in) return kDefaultSshPort;
    std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t at = 0;
    while ((at = all.find("ssh_port", at)) != std::string::npos) {
        const bool line_start = at == 0 || all[at - 1] == '\n' || all[at - 1] == ' ' || all[at - 1] == '\t';
        size_t p = at + 8;
        at = p;
        if (!line_start) continue;
        while (p < all.size() && (all[p] == ' ' || all[p] == '\t')) ++p;
        if (p >= all.size() || all[p] != '=') continue;
        ++p;
        while (p < all.size() && (all[p] == ' ' || all[p] == '\t')) ++p;
        const int v = std::atoi(all.c_str() + p);
        if (v > 0 && v < 65536) return v;
    }
    return kDefaultSshPort;
}

#ifdef _WIN32
// True when nothing listens on 127.0.0.1:<port> (and nothing holds it exclusively).
inline bool tcp_port_free(int port) {
    WSADATA wsa{};
    const bool started = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool free_port = false;
    if (s != INVALID_SOCKET) {
        BOOL excl = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<u_short>(port));
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        free_port = bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
        closesocket(s);
    }
    if (started) WSACleanup();
    return free_port;
}

// A free loopback port for the SSH forward: the preferred one, 2222, then a WSM range, then one
// the system hands out. 0 only if the system has no ports at all.
inline int pick_free_ssh_port(int preferred) {
    if (preferred > 0 && tcp_port_free(preferred)) return preferred;
    if (tcp_port_free(kDefaultSshPort)) return kDefaultSshPort;
    for (int p = 52222; p < 52322; ++p) if (tcp_port_free(p)) return p;
    WSADATA wsa{};
    const bool started = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    int got = 0;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s != INVALID_SOCKET) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        int len = sizeof(a);
        if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 &&
            getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0)
            got = ntohs(a.sin_port);
        closesocket(s);
    }
    if (started) WSACleanup();
    return got;
}
#else
// True when nothing listens on 127.0.0.1:<port>.
inline bool tcp_port_free(int port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    const bool free_port = bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    closesocket(s);
    return free_port;
}

// A free loopback port for the SSH forward: the preferred one, 2222, then an LSM range, then one
// the system hands out. 0 only if the system has no ports at all.
inline int pick_free_ssh_port(int preferred) {
    if (preferred > 0 && tcp_port_free(preferred)) return preferred;
    if (tcp_port_free(kDefaultSshPort)) return kDefaultSshPort;
    for (int p = 52222; p < 52322; ++p) if (tcp_port_free(p)) return p;
    int got = 0;
    SOCKET s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (s != INVALID_SOCKET) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        socklen_t len = sizeof(a);
        if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 &&
            getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0)
            got = ntohs(a.sin_port);
        closesocket(s);
    }
    return got;
}
#endif

} // namespace wsm::runtime
