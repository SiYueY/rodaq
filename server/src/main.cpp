#include "config.hpp"
#include "server_app.hpp"

#include <atomic>
#include <chrono>
#include <charconv>
#include <sys/stat.h>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include <rodaq/daq/runtime.hpp>
#include <rodaq/logging.hpp>

namespace {

std::atomic<bool> g_stop_requested{false};

void handle_signal(int) noexcept { g_stop_requested.store(true, std::memory_order_release); }

void print_usage() {
    std::cerr << "Usage: rodaq [--data-root /absolute/path] [--port 8080]\n"
                 "       rodaq --config /absolute/path/to/deployment.json [--assets "
                 "/absolute/path/to/web]\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::filesystem::path config_path;
    std::filesystem::path assets_override;
    std::filesystem::path data_root;
    std::uint16_t port = 8080;
    bool port_set = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (arg == "--assets" && i + 1 < argc) {
            assets_override = argv[++i];
        } else if (arg == "--data-root" && i + 1 < argc) {
            data_root = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            const std::string raw = argv[++i];
            unsigned value = 0;
            const auto parsed = std::from_chars(raw.data(), raw.data() + raw.size(), value);
            if (parsed.ec != std::errc{} || parsed.ptr != raw.data() + raw.size() || value == 0 ||
                value > 65535) {
                std::cerr << "Invalid HTTP port\n";
                return 2;
            }
            port = static_cast<std::uint16_t>(value);
            port_set = true;
        } else if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            print_usage();
            return 2;
        }
    }
    if ((!config_path.empty() && (!data_root.empty() || port_set)) ||
        (config_path.empty() && !assets_override.empty())) {
        print_usage();
        return 2;
    }

    rodaq::logging::Config log_cfg;
    log_cfg.name = "rodaq";
    log_cfg.level = rodaq::logging::Level::Info;
    log_cfg.console = true;
    log_cfg.console_stderr = true;
    if (auto res = rodaq::logging::initialize(log_cfg); !res.ok()) {
        std::cerr << "Failed to initialize logging: " << res.status().message() << "\n";
        return 1;
    }

    auto dep = [&]() -> rodaq::Result<rodaq::server::DeploymentConfig> {
        if (!config_path.empty()) {
            return rodaq::server::load_deployment_config(config_path);
        }
        if (data_root.empty()) {
            const char* home = std::getenv("HOME");
            if (!home || !*home) {
                return rodaq::Status(
                    rodaq::StatusCode::InvalidArgument, "HOME is not set; specify --data-root");
            }
            data_root = std::filesystem::path(home) / ".local/share/rodaq";
        }
        std::error_code ec;
        const auto executable = std::filesystem::read_symlink("/proc/self/exe", ec);
        if (ec) {
            return rodaq::Status(
                rodaq::StatusCode::Unavailable, "cannot locate installed executable");
        }
        ::umask(0077);
        return rodaq::server::make_local_deployment(
            executable.parent_path().parent_path(), data_root, port);
    }();
    if (!dep.ok()) {
        RODAQ_LOG_ERROR("deployment config error: {}", dep.status().message());
        (void)rodaq::logging::shutdown();
        return 1;
    }
    if (!assets_override.empty()) {
        if (!assets_override.is_absolute()) {
            RODAQ_LOG_ERROR("--assets must be an absolute path");
            (void)rodaq::logging::shutdown();
            return 2;
        }
        dep.value().server.static_assets_root = assets_override;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    // Synchronous fail-fast startup: open Core + complete Data Catalog scan before HTTP Ready.
    auto runtime_res = rodaq::DaqRuntime::open(std::move(dep.value().daq));
    if (!runtime_res.ok()) {
        RODAQ_LOG_ERROR(
            "DaqRuntime::open failed (status={}): {}",
            static_cast<int>(runtime_res.status().code()),
            runtime_res.status().message().empty() ? "No additional diagnostic"
                                                   : runtime_res.status().message());
        (void)rodaq::logging::shutdown();
        return 1;
    }
    std::shared_ptr<rodaq::DaqRuntime> runtime(std::move(runtime_res.value()));
    (void)runtime->observe();

    rodaq::server::ServerApp server;
    rodaq::server::ServerServices services;
    services.tasks = &runtime->tasks();
    services.system = &runtime->system();
    services.data = &runtime->data();
    services.lifetime_pin = runtime;

    const auto shutdown_budget = dep.value().server.timeouts.shutdown;
    const auto http = dep.value().server.http;
    auto ensure_server_quiescent_or_exit = [&](const char* phase_label,
                                               std::chrono::steady_clock::time_point deadline) {
        auto srv_sd = server.shutdown(deadline);
        if (!srv_sd.ok() || !server.quiescent()) {
            RODAQ_LOG_CRITICAL(
                "ServerApp not quiescent during {} ({}); skipping normal Core teardown to "
                "protect unresolved workers/event loop; process restart required",
                phase_label, srv_sd.ok() ? "server still active" : srv_sd.status().message());
            (void)rodaq::logging::flush();
            std::_Exit(1);
        }
    };

    if (auto started = server.start(std::move(dep.value().server), services); !started.ok()) {
        RODAQ_LOG_ERROR("ServerApp::start failed: {}", started.status().message());
        const auto deadline = std::chrono::steady_clock::now() + shutdown_budget;
        ensure_server_quiescent_or_exit("startup failure", deadline);
        if (!runtime->shutdown(deadline).ok()) {
            std::_Exit(1);
        }
        (void)rodaq::logging::shutdown();
        return 1;
    }

    const auto address = http.listen_address.find(':') != std::string::npos
                             ? "[" + http.listen_address + "]"
                             : http.listen_address;
    std::cout << "RoDAQ: http://" << address << ":" << http.port << std::endl;
    std::atomic<bool> stop_observe{false};
    std::atomic<bool> observe_done{false};
    std::thread observe_thread([&] {
        while (!stop_observe.load(std::memory_order_acquire)) {
            (void)runtime->observe();
            for (int i = 0; i < 10 && !stop_observe.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds{50});
            }
        }
        observe_done.store(true, std::memory_order_release);
    });

    while (!g_stop_requested.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }

    const auto deadline = std::chrono::steady_clock::now() + shutdown_budget;
    RODAQ_LOG_INFO("signal received; initiating ordered shutdown");
    stop_observe.store(true, std::memory_order_release);
    while (!observe_done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    if (!observe_done.load(std::memory_order_acquire)) {
        RODAQ_LOG_CRITICAL(
            "Observation exceeded process shutdown deadline; retaining active owners");
        (void)rodaq::logging::flush();
        std::_Exit(1);
    }
    if (observe_thread.joinable()) {
        observe_thread.join();
    }

    ensure_server_quiescent_or_exit("shutdown", deadline);
    auto core_sd = runtime->shutdown(deadline);
    if (!core_sd.ok()) {
        RODAQ_LOG_ERROR("DaqRuntime::shutdown error: {}", core_sd.status().message());
        (void)rodaq::logging::flush();
        std::_Exit(1);
    }
    (void)rodaq::logging::shutdown();
    return core_sd.ok() ? 0 : 1;
}
