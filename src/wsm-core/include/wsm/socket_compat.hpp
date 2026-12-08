#pragma once
// BSD sockets under the Winsock names shared code already uses (SOCKET, INVALID_SOCKET,
// SOCKET_ERROR, closesocket). Winsock-only calls (WSAStartup, WSACleanup, ioctlsocket ...) stay
// in `#ifdef _WIN32` blocks at their call sites.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

using SOCKET = int;
inline constexpr SOCKET INVALID_SOCKET = -1;
inline constexpr int SOCKET_ERROR = -1;
inline int closesocket(SOCKET s) { return ::close(s); }
#endif
