#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/protocol.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/services.hpp"
#include "wsm/vm_manager.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "CHECK failed at line " << __LINE__ << ": " #cond << "\n"; \
        return 1; \
    } \
} while (0)

int main() {
    // 1. Protocol header validation
    {
        wsm::proto::FrameHeader hdr{};
        hdr.payload_size = 1024;
        CHECK(wsm::proto::validate_header(hdr));
        hdr.payload_size = wsm::proto::WSM_MAX_PAYLOAD_SIZE + 1;
        CHECK(!wsm::proto::validate_header(hdr));
    }

    // 2. XDG path resolution & guest resource calculation
    {
        uint32_t vcpus = 0, ram_mb = 0;
        wsm::core::compute_recommended_guest_resources(vcpus, ram_mb);
        CHECK(vcpus >= 2 && vcpus <= 6);
        CHECK(ram_mb >= 4096 && ram_mb <= 12288);

        const std::string root = wsm::core::resolve_wsm_root();
        CHECK(!root.empty());
        std::cout << "[paths] root=" << root << " rec_vcpus=" << vcpus << " rec_ram_mb=" << ram_mb << "\n";
    }

    // 3. Linux HostProbe (KVM, CPU, RAM, disk, GPU, JSON)
    {
        auto report = wsm::core::probe_host_system();
        CHECK(!report.os_version.empty());
        CHECK(!report.cpu_name.empty());
        CHECK(report.logical_cpus >= 1);
        CHECK(report.total_ram_bytes > 0);
        auto json = wsm::core::host_report_to_json(report);
        CHECK(json.find("\"platform\": \"linux\"") != std::string::npos);
        CHECK(json.find("\"hypervisor\": \"kvm\"") != std::string::npos);
        std::cout << "[host_probe] os=" << report.os_version
                  << " cpus=" << report.logical_cpus
                  << " kvm_ready=" << (report.whpx.partition_create_verified ? "yes" : "no")
                  << " gpu=" << report.primary_gpu.name
                  << " vulkan=" << (report.primary_gpu.vulkan_supported ? "yes" : "no") << "\n";
    }

    // 4. VmManager Linux QEMU command generation (KVM / TCG & fallback VGA vs reims-vgpu)
    {
        wsm::core::VmManager vm;
        wsm::core::VmConfig cfg;
        cfg.name = "test-vm";
        cfg.qemu_binary = "/usr/bin/qemu-system-x86_64";
        cfg.enable_reims_vgpu = false;
        auto cmd = vm.build_qemu_command(cfg);
        CHECK(cmd.find("-machine q35") != std::string::npos);
        CHECK(cmd.find("-vga std") != std::string::npos);
        CHECK(cmd.find("-audiodev pa,id=snd0") != std::string::npos);
        CHECK(cmd.find("-accel kvm") != std::string::npos || cmd.find("-accel tcg") != std::string::npos);
        CHECK(cmd.find("dsound") == std::string::npos);

        // Missing disks must fail start cleanly with NotInstalled
        cfg.opencore_disk = "/nonexistent/opencore.qcow2";
        cfg.system_disk = "/nonexistent/disk.qcow2";
        std::string err;
        CHECK(!vm.start(cfg, err));
        CHECK(!err.empty());
        std::cout << "[vm_manager] cmd_ok len=" << cmd.size() << "\n";
    }

    // 5. SharedFolderManager security rules (block '/', block prefix escape)
    {
        wsm::services::SharedFolderManager sfm;
        std::string err;
        CHECK(!sfm.add_mapping({"root", "/", "/Volumes/root", false}, err));

        fs::path tmp = fs::temp_directory_path() / "lsm-sfm-test";
        fs::path sibling = fs::temp_directory_path() / "lsm-sfm-test2";
        std::error_code ec;
        fs::create_directories(tmp / "sub", ec);
        fs::create_directories(sibling, ec);

        CHECK(sfm.add_mapping({"home", tmp.string(), "/Volumes/home", false}, err));
        std::string resolved;
        CHECK(sfm.resolve_safe_host_path("home", "sub/file.txt", resolved));
        CHECK(!sfm.resolve_safe_host_path("home", "../lsm-sfm-test2/secret.txt", resolved));
        CHECK(!sfm.resolve_safe_host_path("home", "../../etc/passwd", resolved));

        fs::remove_all(tmp, ec);
        fs::remove_all(sibling, ec);
        std::cout << "[services] shared_folder security checks passed\n";
    }

    // 6. PPM to BMP conversion
    {
        fs::path ppm = fs::temp_directory_path() / "lsm-test.ppm";
        {
            std::ofstream f(ppm, std::ios::binary);
            f << "P6\n2 2\n255\n";
            const uint8_t px[12] = {255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255};
            f.write(reinterpret_cast<const char*>(px), sizeof(px));
        }
        std::vector<uint8_t> bmp;
        CHECK(wsm::core::ppm_file_to_bmp_bytes(ppm.string(), bmp));
        CHECK(bmp.size() > 54 && bmp[0] == 'B' && bmp[1] == 'M');
        std::error_code ec;
        fs::remove(ppm, ec);
        std::cout << "[qmp] ppm_to_bmp ok (" << bmp.size() << " bytes)\n";
    }

    std::cout << "All Linux core and services tests passed.\n";
    return 0;
}
