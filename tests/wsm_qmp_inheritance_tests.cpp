#include "wsm/qmp_unix.hpp"
#ifdef _WIN32
#include <winsock2.h>
#include <afunix.h>
#include <windows.h>
using SockType = SOCKET;
static void close_sock(SockType s) { closesocket(s); }
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
using SockType = int;
static void close_sock(SockType s) { ::close(s); }
#endif
#include <chrono>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

static bool line(SockType s) {
    char c;
    while (recv(s, &c, 1, 0) == 1) if (c == '\n') return true;
    return false;
}
static void reply(SockType s, const char* text) {
#ifdef _WIN32
    send(s, text, static_cast<int>(strlen(text)), 0);
#else
    send(s, text, strlen(text), MSG_NOSIGNAL);
#endif
}

int main(int argc, char** argv) {
    if (argc > 1) {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        return 0;
    }
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 1;
    const auto pid_str = std::to_string(GetCurrentProcessId());
#else
    const auto pid_str = std::to_string(getpid());
#endif
    for (bool persistent : {false, true}) {
        const auto path = (std::filesystem::temp_directory_path() /
            ("qmp-inherit-" + pid_str + (persistent ? "s" : "c") + ".sock")).string();
        std::error_code ec;
        std::filesystem::remove(path, ec);
        sockaddr_un address{};
        if (path.size() >= sizeof(address.sun_path)) return 1;
#ifdef _WIN32
        SockType listener = WSASocketW(AF_UNIX, SOCK_STREAM, 0, nullptr, 0,
                                       WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#else
        SockType listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#endif
        address.sun_family = AF_UNIX;
        memcpy(address.sun_path, path.c_str(), path.size() + 1);
        if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) || listen(listener, 1)) return 1;
        bool eof = false, child_started = false;
        std::thread server([&] {
#ifdef _WIN32
            SockType client = accept(listener, nullptr, nullptr);
            SetHandleInformation(reinterpret_cast<HANDLE>(client), HANDLE_FLAG_INHERIT, 0);
            DWORD timeout = 1500;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
            SockType client = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
            struct timeval tv{1, 500000};
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
            reply(client, "{\"QMP\":{}}\n");
            if (!line(client)) { close_sock(client); return; }
#ifdef _WIN32
            wchar_t exe[MAX_PATH]{}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
            std::wstring command = L"\"" + std::wstring(exe) + L"\" --hold";
            STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
            child_started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                                           CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child) != 0;
#else
            pid_t child_pid = fork();
            if (child_pid == 0) {
                char* args[] = {argv[0], const_cast<char*>("--hold"), nullptr};
                execv(argv[0], args);
                _exit(127);
            }
            child_started = (child_pid > 0);
#endif
            reply(client, "{\"return\":{}}\n");
            if (line(client)) reply(client, "{\"return\":{}}\n");
            char c;
            // The helper remains alive: EOF proves it did not inherit the production socket.
            eof = recv(client, &c, 1, 0) == 0;
#ifdef _WIN32
            if (child_started) {
                TerminateProcess(child.hProcess, 0); WaitForSingleObject(child.hProcess, 5000);
                CloseHandle(child.hThread); CloseHandle(child.hProcess);
            }
#else
            if (child_started) {
                kill(child_pid, SIGKILL);
                int st = 0;
                waitpid(child_pid, &st, 0);
            }
#endif
            close_sock(client);
        });
        std::string result; bool ok;
        if (persistent) {
            wsm::core::QmpSession q(path); ok = q.execute("{\"execute\":\"query-status\"}", result); q.close();
        } else ok = wsm::core::QmpUnixClient(path).execute("{\"execute\":\"query-status\"}", result);
        server.join(); close_sock(listener); std::filesystem::remove(path, ec);
        if (!ok || !child_started || !eof) { std::cerr << "A helper retained the QMP connection\n"; return 1; }
    }
#ifdef _WIN32
    WSACleanup();
#endif
    std::cout << "Short-lived and persistent QMP connections are not retained by child processes.\n";
}
