#pragma once
// Small host differences shared runtime code needs, the same on Windows as the code it replaces.
//
//   host_path("\\runtime\\config")  a path literal written the Windows way: unchanged on Windows;
//                                   elsewhere '\\' -> '/' and a program's ".exe" is dropped
//                                   ("\\bin\\reims-ctl.exe" -> "/bin/reims-ctl"), so both hosts
//                                   keep one line of code
//   kExeSuffix                      ".exe" on Windows, "" elsewhere
//   tick_ms() / sleep_ms()          GetTickCount64() / Sleep() equivalents (steady clock)
//   get_env() / set_env()           the process environment
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace wsm {

#ifdef _WIN32
inline constexpr const char* kExeSuffix = ".exe";
inline std::string host_path(std::string p) { return p; }
#else
inline constexpr const char* kExeSuffix = "";
inline std::string host_path(std::string p) {
    for (char& c : p) if (c == '\\') c = '/';
    if (p.size() > 4 && p.compare(p.size() - 4, 4, ".exe") == 0) p.resize(p.size() - 4);
    return p;
}
#endif

inline uint64_t tick_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline void sleep_ms(uint64_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

inline std::string get_env(const char* name) {
#ifdef _WIN32
    char buf[32768];
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return n && n < sizeof(buf) ? std::string(buf, n) : std::string();
#else
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
#endif
}

inline bool set_env(const char* name, const std::string& value) {
#ifdef _WIN32
    return SetEnvironmentVariableA(name, value.c_str()) != FALSE;
#else
    return ::setenv(name, value.c_str(), 1) == 0;
#endif
}

} // namespace wsm
