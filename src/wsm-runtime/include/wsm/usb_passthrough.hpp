#pragma once
#ifdef _WIN32
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::runtime {
// Apple devices (iPhone, iPad) and USB Bluetooth adapters (device class 0xE0). An adapter given
// to macOS is unavailable to Windows meanwhile; macOS drives only Apple-compatible (Broadcom)
// Bluetooth chips by itself.
struct UsbAppleDevice { unsigned bus, address, product, vendor = 0x05ac; bool bluetooth = false; };

// Enumerate Apple's devices using the same libusb shipped with QEMU. Listing does not open or
// rebind a device. Attaching still requires a suitable Windows driver and an explicit user action.
inline bool enumerate_apple_usb(const std::string& root, std::vector<UsbAppleDevice>& result) {
    const std::string dll = root + "\\runtime\\reims-ctl\\qemu\\current\\bin\\libusb-1.0.dll";
    HMODULE lib = LoadLibraryA(dll.c_str());
    if (!lib) return false;
    struct Descriptor { uint8_t len, type; uint16_t usb; uint8_t cls, sub, protocol, packet;
        uint16_t vendor, product, release; uint8_t manufacturer, name, serial, configs; };
    static_assert(sizeof(Descriptor) == 18, "libusb descriptor layout");
    using Init = int (*)(void**); using Exit = void (*)(void*);
    using List = intptr_t (*)(void*, void***); using Free = void (*)(void**, int);
    using Desc = int (*)(void*, Descriptor*); using Number = uint8_t (*)(void*);
    auto init = reinterpret_cast<Init>(GetProcAddress(lib, "libusb_init"));
    auto exit = reinterpret_cast<Exit>(GetProcAddress(lib, "libusb_exit"));
    auto list = reinterpret_cast<List>(GetProcAddress(lib, "libusb_get_device_list"));
    auto free_list = reinterpret_cast<Free>(GetProcAddress(lib, "libusb_free_device_list"));
    auto desc = reinterpret_cast<Desc>(GetProcAddress(lib, "libusb_get_device_descriptor"));
    auto bus = reinterpret_cast<Number>(GetProcAddress(lib, "libusb_get_bus_number"));
    auto address = reinterpret_cast<Number>(GetProcAddress(lib, "libusb_get_device_address"));
    // QEMU's usb-host turns on libusb's UsbDk backend on Windows (LIBUSB_OPTION_USE_USBDK = 1)
    // when UsbDk is installed. UsbDk numbers buses and addresses differently from the default
    // WinUSB backend (a Bluetooth adapter: bus 1 addr 7 here, bus 2 addr 15 for QEMU), so the
    // list must use the same backend or device_add looks for the wrong device: iPhones never
    // connected. UsbDk also opens devices that Apple's own Windows driver holds.
    using SetOption = int (*)(void*, int, ...);
    auto set_option = reinterpret_cast<SetOption>(GetProcAddress(lib, "libusb_set_option"));
    bool ok = init && exit && list && free_list && desc && bus && address;
    void* context = nullptr; void** devices = nullptr;
    if (ok) ok = init(&context) == 0;
    if (ok && set_option) set_option(context, 1 /*LIBUSB_OPTION_USE_USBDK*/);   // fails harmlessly without UsbDk
    if (ok) {
        intptr_t count = list(context, &devices); ok = count >= 0;
        for (intptr_t i = 0; i < count; ++i) {
            Descriptor d{};
            if (desc(devices[i], &d) != 0 || d.cls == 9) continue;          // never hubs
            const bool apple = d.vendor == 0x05ac;
            const bool bluetooth = d.cls == 0xE0 && d.sub == 0x01 && d.protocol == 0x01;
            if (apple || bluetooth)
                result.push_back({bus(devices[i]), address(devices[i]), d.product, d.vendor, bluetooth && !apple});
        }
        if (devices) free_list(devices, 1);
        exit(context);
    }
    FreeLibrary(lib);
    return ok;
}
}
#else
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace wsm::runtime {
// Apple devices (iPhone, iPad) and USB Bluetooth adapters (device class 0xE0). An adapter given
// to macOS is unavailable to Linux meanwhile; macOS drives only Apple-compatible (Broadcom)
// Bluetooth chips by itself.
struct UsbAppleDevice { unsigned bus, address, product, vendor = 0x05ac; bool bluetooth = false; };

// Enumerate from sysfs (the bus and device numbers QEMU's usb-host uses). Listing opens nothing;
// attaching needs access to the device node (udev rule or plugdev group) and a user action.
inline bool enumerate_apple_usb(const std::string&, std::vector<UsbAppleDevice>& result) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::directory_iterator it("/sys/bus/usb/devices", ec);
    if (ec) return false;
    auto read_hex = [](const fs::path& p) {
        std::ifstream f(p); unsigned v = 0; f >> std::hex >> v; return f ? v : 0u;
    };
    auto read_dec = [](const fs::path& p) {
        std::ifstream f(p); unsigned v = 0; f >> v; return f ? v : 0u;
    };
    for (const auto& entry : it) {
        const fs::path d = entry.path();
        if (!fs::exists(d / "idVendor", ec)) continue;   // interfaces and hubs' ports have none
        const unsigned cls = read_hex(d / "bDeviceClass");
        if (cls == 9) continue;                           // never hubs
        const unsigned vendor = read_hex(d / "idVendor");
        const bool apple = vendor == 0x05ac;
        const bool bluetooth = cls == 0xE0 && read_hex(d / "bDeviceSubClass") == 0x01 &&
                               read_hex(d / "bDeviceProtocol") == 0x01;
        if (apple || bluetooth)
            result.push_back({read_dec(d / "busnum"), read_dec(d / "devnum"), read_hex(d / "idProduct"), vendor,
                              bluetooth && !apple});
    }
    return true;
}
}
#endif
