#include "wsm/host_probe.hpp"
#include "wsm/vm_manager.hpp"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace wsm::core {

namespace {

using VkResult = int32_t;
using VkFlags = uint32_t;
using VkDeviceSize = uint64_t;
using VkInstance = void*;
using VkPhysicalDevice = void*;

struct VkApplicationInfo {
    uint32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};

struct VkInstanceCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    const VkApplicationInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct VkPhysicalDeviceProperties {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t limits_and_sparse[1024];
};

struct VkMemoryType {
    uint32_t propertyFlags;
    uint32_t heapIndex;
};

struct VkMemoryHeap {
    VkDeviceSize size;
    uint32_t flags;
};

struct VkPhysicalDeviceMemoryProperties {
    uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[32];
    uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[16];
};

struct VkExtensionProperties {
    char extensionName[256];
    uint32_t specVersion;
};

using PFN_vkCreateInstance = VkResult(*)(const VkInstanceCreateInfo*, const void*, VkInstance*);
using PFN_vkDestroyInstance = void(*)(VkInstance, const void*);
using PFN_vkEnumeratePhysicalDevices = VkResult(*)(VkInstance, uint32_t*, VkPhysicalDevice*);
using PFN_vkGetPhysicalDeviceProperties = void(*)(VkPhysicalDevice, VkPhysicalDeviceProperties*);
using PFN_vkGetPhysicalDeviceMemoryProperties = void(*)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*);
using PFN_vkEnumerateDeviceExtensionProperties = VkResult(*)(VkPhysicalDevice, const char*, uint32_t*, VkExtensionProperties*);

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
                break;
        }
    }
    return out;
}

std::string trim_quotes(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = s.substr(1, s.size() - 2);
    }
    return s;
}

std::string read_os_version() {
    std::string distro = "Linux";
    std::ifstream f("/etc/os-release");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("PRETTY_NAME=", 0) == 0) {
            distro = trim_quotes(line.substr(12));
            break;
        }
    }
    struct utsname u{};
    if (uname(&u) == 0) {
        return distro + " (Linux " + u.release + " " + u.machine + ")";
    }
    return distro;
}

std::string read_cpu_brand_string(uint32_t* out_vendor = nullptr) {
    std::ifstream f("/proc/cpuinfo");
    std::string line;
    std::string model;
    std::string vendor;
    while (std::getline(f, line)) {
        if (model.empty() && line.rfind("model name", 0) == 0) {
            auto colon = line.find(':');
            if (colon != std::string::npos) {
                model = line.substr(colon + 1);
                while (!model.empty() && (model.front() == ' ' || model.front() == '\t')) model.erase(model.begin());
            }
        } else if (vendor.empty() && line.rfind("vendor_id", 0) == 0) {
            auto colon = line.find(':');
            if (colon != std::string::npos) {
                vendor = line.substr(colon + 1);
                while (!vendor.empty() && (vendor.front() == ' ' || vendor.front() == '\t')) vendor.erase(vendor.begin());
            }
        }
        if (!model.empty() && !vendor.empty()) break;
    }
    if (out_vendor) {
        if (vendor == "GenuineIntel") *out_vendor = 1;
        else if (vendor == "AuthenticAMD") *out_vendor = 0;
        else *out_vendor = 2;
    }
    return model.empty() ? "Unknown Linux CPU" : model;
}

void read_meminfo(uint64_t& total_bytes, uint64_t& avail_bytes) {
    total_bytes = 0;
    avail_bytes = 0;
    std::ifstream f("/proc/meminfo");
    std::string key;
    uint64_t kb = 0;
    std::string unit;
    while (f >> key >> kb >> unit) {
        if (key == "MemTotal:") total_bytes = kb * 1024ULL;
        else if (key == "MemAvailable:") avail_bytes = kb * 1024ULL;
    }
}

uint64_t read_free_disk_bytes(const std::string& path_str) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p(path_str);
    while (!p.empty() && !fs::exists(p, ec)) {
        fs::path parent = p.parent_path();
        if (parent == p) break;
        p = parent;
    }
    if (p.empty()) p = "/";
    struct statvfs st{};
    if (statvfs(p.c_str(), &st) == 0) {
        return static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_frsize);
    }
    return 0;
}

uint32_t read_hex_file(const std::filesystem::path& p) {
    std::ifstream f(p);
    uint32_t v = 0;
    f >> std::hex >> v;
    return v;
}

} // namespace

WhpxCapabilities probe_whpx(bool verify_partition_lifecycle) {
    WhpxCapabilities caps{};
    read_cpu_brand_string(&caps.processor_vendor);

    struct stat st{};
    if (stat("/dev/kvm", &st) != 0) {
        caps.error_detail = "/dev/kvm not found. Enable VT-x/AMD-V in BIOS/UEFI and load the kvm kernel module.";
        caps.failed_step = "dll";
        return caps;
    }
    caps.dll_present = true;

    int kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvm_fd < 0) {
        int e = errno;
        std::ostringstream oss;
        oss << "Cannot open /dev/kvm: " << std::strerror(e) << " (errno=" << e << ")";
        caps.error_detail = oss.str();
        caps.failed_step = "hypervisor";
        return caps;
    }

    int api_ver = ioctl(kvm_fd, KVM_GET_API_VERSION, 0);
    if (api_ver != KVM_API_VERSION) {
        std::ostringstream oss;
        oss << "Unexpected KVM API version " << api_ver << " (expected " << KVM_API_VERSION << ")";
        caps.error_detail = oss.str();
        caps.failed_step = "hypervisor";
        close(kvm_fd);
        return caps;
    }
    caps.hypervisor_present = true;
    caps.features_mask = static_cast<uint64_t>(api_ver);

    if (verify_partition_lifecycle) {
        int vm_fd = ioctl(kvm_fd, KVM_CREATE_VM, 0);
        if (vm_fd < 0) {
            int e = errno;
            std::ostringstream oss;
            oss << "KVM_CREATE_VM failed: " << std::strerror(e) << " (errno=" << e << ")";
            caps.error_detail = oss.str();
            caps.failed_step = "partition";
            close(kvm_fd);
            return caps;
        }
        int vcpu_fd = ioctl(vm_fd, KVM_CREATE_VCPU, 0);
        if (vcpu_fd < 0) {
            int e = errno;
            std::ostringstream oss;
            oss << "KVM_CREATE_VCPU failed: " << std::strerror(e) << " (errno=" << e << ")";
            caps.error_detail = oss.str();
            caps.failed_step = "partition";
            close(vm_fd);
            close(kvm_fd);
            return caps;
        }
        caps.partition_create_verified = true;
        close(vcpu_fd);
        close(vm_fd);
    }

    close(kvm_fd);
    return caps;
}

bool host_is_arm64() {
#if defined(__aarch64__)
    return true;
#else
    return false;
#endif
}

bool runtime_emulated() {
    if (host_is_arm64()) return true;
    if (const char* v = std::getenv("REIMS_ACCEL"); v && *v) {
        return strcasecmp(v, "tcg") == 0;
    }
    return false;
}

std::string whpx_unavailable_message(const WhpxCapabilities& caps) {
    if (caps.hypervisor_present && caps.partition_create_verified) return "";
    if (caps.failed_step == "dll") {
        return "KVM (/dev/kvm) is not available. Enable CPU virtualization in BIOS/UEFI "
               "(Intel VT-x or AMD SVM) and load the KVM kernel module (sudo modprobe kvm_intel or kvm_amd).";
    }
    if (caps.failed_step == "hypervisor") {
        return "KVM is present, but this user cannot access /dev/kvm (" + caps.error_detail +
               "). Add your user to the kvm group with \"sudo usermod -aG kvm $USER\", then log out and back in.";
    }
    return "KVM is accessible, but the kernel refused to create a VM (" + caps.error_detail +
           "). Close conflicting hypervisors (such as VirtualBox) and check dmesg for KVM errors.";
}

GpuAdapterInfo probe_primary_gpu() {
    GpuAdapterInfo info{};

    // 1. Dynamic Vulkan probe via libvulkan.so.1 (no compile-time Vulkan SDK link required)
    void* hVk = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!hVk) hVk = dlopen("libvulkan.so", RTLD_LAZY | RTLD_LOCAL);
    if (hVk) {
        auto fnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(dlsym(hVk, "vkCreateInstance"));
        auto fnDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(dlsym(hVk, "vkDestroyInstance"));
        auto fnEnumPhys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(dlsym(hVk, "vkEnumeratePhysicalDevices"));
        auto fnGetProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(dlsym(hVk, "vkGetPhysicalDeviceProperties"));
        auto fnGetMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(dlsym(hVk, "vkGetPhysicalDeviceMemoryProperties"));
        auto fnEnumExt = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(dlsym(hVk, "vkEnumerateDeviceExtensionProperties"));

        if (fnCreateInstance && fnDestroyInstance && fnEnumPhys && fnGetProps && fnEnumExt) {
            VkApplicationInfo appInfo{};
            appInfo.sType = 0; // VK_STRUCTURE_TYPE_APPLICATION_INFO
            appInfo.pApplicationName = "LSM";
            appInfo.applicationVersion = 1;
            appInfo.pEngineName = "LSM";
            appInfo.engineVersion = 1;
            appInfo.apiVersion = (1u << 22) | (3u << 12); // Vulkan 1.3

            VkInstanceCreateInfo ci{};
            ci.sType = 1; // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
            ci.pApplicationInfo = &appInfo;

            VkInstance inst = nullptr;
            if (fnCreateInstance(&ci, nullptr, &inst) == 0 && inst != nullptr) {
                uint32_t devCount = 0;
                if (fnEnumPhys(inst, &devCount, nullptr) == 0 && devCount > 0) {
                    std::vector<VkPhysicalDevice> devs(devCount);
                    if (fnEnumPhys(inst, &devCount, devs.data()) == 0) {
                        VkPhysicalDevice chosen = devs[0];
                        VkPhysicalDeviceProperties chosenProps{};
                        int best_rank = -1;
                        for (auto d : devs) {
                            VkPhysicalDeviceProperties p{};
                            fnGetProps(d, &p);
                            // Prefer discrete (2) > integrated (1) > virtual (3) > cpu/llvmpipe (4)
                            int rank = (p.deviceType == 2) ? 3 : (p.deviceType == 1) ? 2 : (p.deviceType == 3) ? 1 : 0;
                            if (rank > best_rank) {
                                best_rank = rank;
                                chosen = d;
                                chosenProps = p;
                            }
                        }
                        info.vulkan_supported = true;
                        info.vulkan_api_major = (chosenProps.apiVersion >> 22) & 0x7Fu;
                        info.vulkan_api_minor = (chosenProps.apiVersion >> 12) & 0x3FFu;
                        info.vulkan_api_patch = chosenProps.apiVersion & 0xFFFu;
                        info.name = chosenProps.deviceName;
                        info.vendor_id = chosenProps.vendorID;
                        info.device_id = chosenProps.deviceID;
                        info.is_discrete = (chosenProps.deviceType == 2);

                        if (fnGetMemProps) {
                            VkPhysicalDeviceMemoryProperties mp{};
                            fnGetMemProps(chosen, &mp);
                            uint64_t vram = 0;
                            uint32_t count = std::min<uint32_t>(mp.memoryHeapCount, 16u);
                            for (uint32_t i = 0; i < count; ++i) {
                                if (mp.memoryHeaps[i].flags & 1u) { // VK_MEMORY_HEAP_DEVICE_LOCAL_BIT
                                    vram += mp.memoryHeaps[i].size;
                                }
                            }
                            info.dedicated_vram_bytes = vram;
                        }

                        uint32_t extCount = 0;
                        if (fnEnumExt(chosen, nullptr, &extCount, nullptr) == 0 && extCount > 0) {
                            std::vector<VkExtensionProperties> exts(extCount);
                            if (fnEnumExt(chosen, nullptr, &extCount, exts.data()) == 0) {
                                for (const auto& e : exts) {
                                    if (std::strcmp(e.extensionName, "VK_KHR_external_memory_fd") == 0) {
                                        info.ext_external_memory_win32 = true;
                                    } else if (std::strcmp(e.extensionName, "VK_KHR_external_semaphore_fd") == 0) {
                                        info.ext_external_semaphore_win32 = true;
                                    }
                                }
                            }
                        }
                    }
                }
                fnDestroyInstance(inst, nullptr);
            }
        }
        dlclose(hVk);
    }

    // 2. Fallback to sysfs DRM card enumeration when Vulkan ICD is unavailable
    if (info.name.empty()) {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (fs::exists("/sys/class/drm", ec)) {
            for (const auto& entry : fs::directory_iterator("/sys/class/drm", ec)) {
                auto name = entry.path().filename().string();
                if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) continue;
                fs::path dev = entry.path() / "device";
                if (!fs::exists(dev / "vendor", ec)) continue;
                info.vendor_id = read_hex_file(dev / "vendor");
                info.device_id = read_hex_file(dev / "device");
                std::ostringstream oss;
                oss << "DRM GPU (" << name << ", 0x" << std::hex << info.vendor_id << ":0x" << info.device_id << ")";
                info.name = oss.str();
                break;
            }
        }
    }

    return info;
}

HostSystemReport probe_host_system(const std::string& wsm_root) {
    HostSystemReport r{};
    r.os_version = read_os_version();
    r.cpu_name = read_cpu_brand_string();
    r.wsm_root = wsm_root;

    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    r.logical_cpus = (nproc > 0) ? static_cast<uint32_t>(nproc) : 1u;

    read_meminfo(r.total_ram_bytes, r.avail_ram_bytes);
    r.storage_free_bytes = read_free_disk_bytes(wsm_root);
    r.whpx = probe_whpx(true);
    r.primary_gpu = probe_primary_gpu();

    r.qemu_binary = find_system_qemu(wsm_root);
    const QemuCapabilities qemu = probe_qemu_capabilities(r.qemu_binary);
    r.qemu_runs = qemu.runs;
    r.qemu_reims_gpu = qemu.reims_gpu;
    r.qemu_audio_driver = qemu.audio_driver;
    r.ovmf_code_path = find_system_ovmf_code(wsm_root + "/runtime/reims-ctl/vms/wsm-default");
    std::error_code ec;
    r.ovmf_present = std::filesystem::exists(r.ovmf_code_path, ec);
    return r;
}

std::string host_report_to_json(const HostSystemReport& r) {
    std::ostringstream oss;
    oss << "{\n"
        << "  \"platform\": \"linux\",\n"
        << "  \"hypervisor\": \"kvm\",\n"
        << "  \"os_version\": \"" << json_escape(r.os_version) << "\",\n"
        << "  \"cpu_name\": \"" << json_escape(r.cpu_name) << "\",\n"
        << "  \"logical_cpus\": " << r.logical_cpus << ",\n"
        << "  \"total_ram_mb\": " << (r.total_ram_bytes / (1024ULL * 1024ULL)) << ",\n"
        << "  \"avail_ram_mb\": " << (r.avail_ram_bytes / (1024ULL * 1024ULL)) << ",\n"
        << "  \"wsm_root\": \"" << json_escape(r.wsm_root) << "\",\n"
        << "  \"storage_free_gb\": " << (r.storage_free_bytes / (1024ULL * 1024ULL * 1024ULL)) << ",\n"
        << "  \"qemu\": {\n"
        << "    \"binary\": \"" << json_escape(r.qemu_binary) << "\",\n"
        << "    \"runs\": " << (r.qemu_runs ? "true" : "false") << ",\n"
        << "    \"reims_gpu\": " << (r.qemu_reims_gpu ? "true" : "false") << ",\n"
        << "    \"audio_driver\": \"" << json_escape(r.qemu_audio_driver) << "\"\n"
        << "  },\n"
        << "  \"ovmf\": {\n"
        << "    \"code\": \"" << json_escape(r.ovmf_code_path) << "\",\n"
        << "    \"present\": " << (r.ovmf_present ? "true" : "false") << "\n"
        << "  },\n"
        << "  \"whpx\": {\n"
        << "    \"dll_present\": " << (r.whpx.dll_present ? "true" : "false") << ",\n"
        << "    \"hypervisor_present\": " << (r.whpx.hypervisor_present ? "true" : "false") << ",\n"
        << "    \"partition_create_verified\": " << (r.whpx.partition_create_verified ? "true" : "false") << ",\n"
        << "    \"features_mask\": " << r.whpx.features_mask << ",\n"
        << "    \"extended_vm_exits_mask\": " << r.whpx.extended_vm_exits_mask << ",\n"
        << "    \"error_detail\": \"" << json_escape(r.whpx.error_detail) << "\"\n"
        << "  },\n"
        << "  \"gpu\": {\n"
        << "    \"name\": \"" << json_escape(r.primary_gpu.name) << "\",\n"
        << "    \"vendor_id\": " << r.primary_gpu.vendor_id << ",\n"
        << "    \"device_id\": " << r.primary_gpu.device_id << ",\n"
        << "    \"dedicated_vram_mb\": " << (r.primary_gpu.dedicated_vram_bytes / (1024ULL * 1024ULL)) << ",\n"
        << "    \"is_discrete\": " << (r.primary_gpu.is_discrete ? "true" : "false") << ",\n"
        << "    \"vulkan_supported\": " << (r.primary_gpu.vulkan_supported ? "true" : "false") << ",\n"
        << "    \"vulkan_api\": \"" << r.primary_gpu.vulkan_api_major << "."
                                    << r.primary_gpu.vulkan_api_minor << "."
                                    << r.primary_gpu.vulkan_api_patch << "\",\n"
        << "    \"ext_external_memory_fd\": " << (r.primary_gpu.ext_external_memory_win32 ? "true" : "false") << ",\n"
        << "    \"ext_external_semaphore_fd\": " << (r.primary_gpu.ext_external_semaphore_win32 ? "true" : "false") << ",\n"
        << "    \"ext_external_memory_win32\": " << (r.primary_gpu.ext_external_memory_win32 ? "true" : "false") << ",\n"
        << "    \"ext_external_semaphore_win32\": " << (r.primary_gpu.ext_external_semaphore_win32 ? "true" : "false") << "\n"
        << "  }\n"
        << "}";
    return oss.str();
}

} // namespace wsm::core
