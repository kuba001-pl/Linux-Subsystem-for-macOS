#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/posix_process.hpp"
#include "wsm/protocol.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/services.hpp"
#include "wsm/vm_manager.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <fcntl.h>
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
        CHECK(json.find("\"qemu\": {") != std::string::npos && json.find("\"ovmf\": {") != std::string::npos);
        std::cout << "[host_probe] os=" << report.os_version
                  << " cpus=" << report.logical_cpus
                  << " kvm_ready=" << (report.whpx.partition_create_verified ? "yes" : "no")
                  << " gpu=" << report.primary_gpu.name
                  << " vulkan=" << (report.primary_gpu.vulkan_supported ? "yes" : "no")
                  << " qemu=" << report.qemu_binary << (report.qemu_runs ? "" : " (missing)")
                  << " audio=" << report.qemu_audio_driver
                  << " ovmf=" << report.ovmf_code_path << (report.ovmf_present ? "" : " (missing)") << "\n";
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
        CHECK(cmd.find("-vga none -device VGA,id=gfx,bus=pcie.0,addr=0x4") != std::string::npos);
        const auto caps = wsm::core::probe_qemu_capabilities(cfg.qemu_binary);
        CHECK(cmd.find("-audiodev " + caps.audio_driver + ",id=snd0") != std::string::npos);
        CHECK(cmd.find("reims-graphics-pci") == std::string::npos);
        CHECK(cmd.find("-accel kvm") != std::string::npos || cmd.find("-accel tcg") != std::string::npos);
        CHECK(cmd.find("dsound") == std::string::npos);

        // Missing disks must fail start cleanly with NotInstalled
        cfg.opencore_disk = "/nonexistent/opencore.qcow2";
        cfg.system_disk = "/nonexistent/disk.qcow2";
        std::string err;
        CHECK(!vm.start(cfg, err));
        CHECK(!err.empty());
        std::cout << "[vm_manager] cmd_ok len=" << cmd.size() << "\n";

        // The command line must start this host's QEMU: boot it paused (-S) and check it is
        // still running a moment later (bad options make QEMU exit at once).
        const std::string ovmf_vars = wsm::core::find_system_ovmf_vars();
        if (caps.runs && fs::exists(cfg.ovmf_code_path) && fs::exists(ovmf_vars)) {
            const fs::path dir = fs::temp_directory_path() / ("lsm-qemu-test-" + std::to_string(getpid()));
            fs::create_directories(dir);
            fs::copy_file(ovmf_vars, dir / "OVMF_VARS.fd", fs::copy_options::overwrite_existing);
            cfg.ovmf_vars_path = (dir / "OVMF_VARS.fd").string();
            cfg.log_dir = dir.string();
            cfg.ram_mb = 1024;
            cfg.vcpus = 2;
            const uint16_t base = static_cast<uint16_t>(30000 + getpid() % 20000);
            cfg.qmp_port = base; cfg.agent_port = base + 1; cfg.ssh_forward_port = base + 2;
            auto args = vm.build_qemu_args(cfg);
            args.push_back("-S");
            const int log_fd = open((dir / "qemu.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            const int pid = wsm::core::spawn_logged(args, log_fd);
            close(log_fd);
            CHECK(pid > 0);
            int st = 0;
            bool exited = false;
            for (int i = 0; i < 30 && !exited; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                exited = waitpid(pid, &st, WNOHANG) == pid;
            }
            if (exited) {
                std::ifstream log(dir / "qemu.log");
                std::cerr << "QEMU rejected the command line:\n" << log.rdbuf() << "\n" << vm.build_qemu_command(cfg) << "\n";
            }
            CHECK(!exited);
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            fs::remove_all(dir);
            std::cout << "[vm_manager] " << cfg.qemu_binary << " accepted the command line (audio="
                      << caps.audio_driver << ")\n";
        } else {
            std::cout << "[vm_manager] SKIP live QEMU check: QEMU or OVMF not installed\n";
        }
    }

    // 4b. Helper programs run without a shell, time out, and never SIGPIPE the caller
    {
        std::string out;
        CHECK(wsm::core::run_capture({"printf", "%s", "a b;$(x)"}, out) && out == "a b;$(x)");
        CHECK(!wsm::core::run_capture({"false"}, out));
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(!wsm::core::run_capture({"sleep", "5"}, out, 200));
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        CHECK(wsm::core::run_with_input({"cat"}, std::string(256 * 1024, 'x'), 2000));
        // The reader exits without reading: an error, not a SIGPIPE that kills this process.
        CHECK(!wsm::core::run_with_input({"true"}, std::string(32u << 20, 'x'), 2000));   // beyond any socket buffer
        std::cout << "[process] capture, timeout, stdin feed and early-exit reader ok\n";
    }

    // 4c. Windows command lines split as CommandLineToArgvW does; ChildProcess pipes and waits
    {
        using wsm::core::split_command_line;
        using V = std::vector<std::string>;
        CHECK(split_command_line("\"/opt/my tools/reims-ctl\" set wsm-default --env REIMS_VGPU_WINDOW=0") ==
              (V{"/opt/my tools/reims-ctl", "set", "wsm-default", "--env", "REIMS_VGPU_WINDOW=0"}));
        CHECK(split_command_line("a \"b \\\"c\\\" d\" e\\f \"\"") == (V{"a", "b \"c\" d", "e\\f", ""}));
        CHECK(split_command_line("  x\t y  ") == (V{"x", "y"}));
        CHECK(split_command_line("a\\\\\"b c\"") == (V{"a\\b c"}));   // 2n backslashes + quote: n, quote groups

        wsm::core::ChildProcess child;
        wsm::core::SpawnOptions o;
        o.capture_output = true; o.stdin_pipe = true;
        o.env = {{"LSM_TEST_VALUE", "from-env"}};
        o.cwd = "/";
        CHECK(child.spawn({"sh", "-c", "pwd; echo \"$LSM_TEST_VALUE\"; cat; exit 3"}, o));
        CHECK(child.write("fed\n"));
        child.close_stdin();
        std::string out;
        child.read_all(out, 3000);
        CHECK(child.wait(3000) && child.exit_code() == 3);
        CHECK(out == "/\nfrom-env\nfed\n");

        std::string slow;
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(wsm::core::run_process({"sleep", "5"}, &slow, 200) == -1);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        CHECK(wsm::core::run_process({"/nonexistent/program"}) == 127);
        std::cout << "[process] command-line split, ChildProcess pipes/env/cwd/exit code, timeouts ok\n";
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
