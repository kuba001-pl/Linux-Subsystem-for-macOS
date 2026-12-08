#pragma once
#include "wsm/paths.hpp"
#include <cstdint>
#include <string>

namespace wsm::core {

struct WhpxCapabilities {
    bool dll_present = false;
    bool hypervisor_present = false;
    bool partition_create_verified = false;
    uint64_t features_mask = 0;
    uint64_t extended_vm_exits_mask = 0;
    uint32_t processor_vendor = 0;
    std::string error_detail;
    // Which check failed: "dll", "hypervisor", "partition" or "" (ready).
    std::string failed_step;
};

struct GpuAdapterInfo {
    std::string name;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint64_t dedicated_vram_bytes = 0;
    bool vulkan_supported = false;
    uint32_t vulkan_api_major = 0;
    uint32_t vulkan_api_minor = 0;
    uint32_t vulkan_api_patch = 0;
    bool ext_external_memory_win32 = false;
    bool ext_external_semaphore_win32 = false;
    bool is_discrete = false;
};

struct HostSystemReport {
    std::string os_version;
    std::string cpu_name;
    uint32_t logical_cpus = 0;
    uint64_t total_ram_bytes = 0;
    uint64_t avail_ram_bytes = 0;
    WhpxCapabilities whpx;
    GpuAdapterInfo primary_gpu;
    std::string wsm_root;
    uint64_t storage_free_bytes = 0;
#ifndef _WIN32
    // Linux runs the distro's QEMU and OVMF (or reims' QEMU when installed under the root).
    std::string qemu_binary;
    bool qemu_runs = false;
    bool qemu_reims_gpu = false;
    std::string qemu_audio_driver;
    std::string ovmf_code_path;
    bool ovmf_present = false;
#endif
};

WhpxCapabilities probe_whpx(bool verify_partition_lifecycle = true);
// Windows on an arm64 CPU (WSM's x64 programs run there under Windows' x64 emulation).
bool host_is_arm64();
// Whether the macOS runtime runs emulated by QEMU's TCG rather than on WHPX: on arm64 PCs, whose
// hypervisor runs no x86-64 guest, or where REIMS_ACCEL=tcg asks for it. Several times slower.
bool runtime_emulated();
// What to tell the user when probe_whpx says WHPX can't run a VM ("" when it can).
std::string whpx_unavailable_message(const WhpxCapabilities& caps);
GpuAdapterInfo probe_primary_gpu();
HostSystemReport probe_host_system(const std::string& wsm_root = wsm::core::resolve_wsm_root() + "");
std::string host_report_to_json(const HostSystemReport& r);

} // namespace wsm::core
