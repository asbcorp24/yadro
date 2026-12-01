#include "treadmill.hpp"
#include "plc200_driver.hpp"
#include "web_server.hpp"

#include <filesystem>
#include <iostream>
#include <fstream>
#include <nlohmann/json.hpp>
#include <memory>
#include <stdexcept>
#include <string>

namespace {

struct Options {
    std::string bind{"0.0.0.0"};
    int port{8080};
    std::filesystem::path data_dir{"data"};
    std::filesystem::path static_dir{"data/static"};
    double watchdog{5.0};
    std::string driver{"simulation"};
    bool driver_explicit{false};
    std::string plc_host;
    int plc_port{502};
    double plc_rpm_per_kmh{71.53};
};

Options parse_args(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("missing value after " + arg);
            return argv[++i];
        };
        if (arg == "--bind") options.bind = next();
        else if (arg == "--port") options.port = std::stoi(next());
        else if (arg == "--data") options.data_dir = next();
        else if (arg == "--static") options.static_dir = next();
        else if (arg == "--watchdog") options.watchdog = std::stod(next());
        else if (arg == "--no-watchdog") options.watchdog = 0.0;
        else if (arg == "--driver") { options.driver = next(); options.driver_explicit = true; }
        else if (arg == "--plc-host") options.plc_host = next();
        else if (arg == "--plc-port") options.plc_port = std::stoi(next());
        else if (arg == "--plc-rpm-per-kmh") options.plc_rpm_per_kmh = std::stod(next());
        else if (arg == "--help" || arg == "-h") {
            std::cout << "Yadro treadmill core\n\n"
                      << "  --bind <ip>          bind address (default 0.0.0.0)\n"
                      << "  --port <n>           HTTP port (default 8080)\n"
                      << "  --data <dir>         writable data directory (default data)\n"
                      << "  --static <dir>       static web directory (default data/static)\n"
                      << "  --watchdog <sec>     stop belt when UI heartbeat disappears\n"
                      << "  --no-watchdog        disable control heartbeat watchdog\n"
                      << "  --driver <simulation|plc200> select motor driver (default simulation)\n"
                      << "  --plc-host <ip>       PLC200 Modbus TCP address\n"
                      << "  --plc-port <n>        PLC200 Modbus TCP port (default 502)\n"
                      << "  --plc-rpm-per-kmh <n> calibrated motor RPM per belt km/h (required for plc200)\n";
            std::exit(0);
        } else {
            throw std::runtime_error("unknown option: " + arg);
        }
    }
    if (options.port <= 0 || options.port > 65535) throw std::runtime_error("invalid port");
    // Hardware settings saved from the touchscreen UI are loaded on process start.
    // Explicit command-line arguments keep precedence.
    const auto settings_path = options.data_dir / "settings.json";
    if (std::filesystem::exists(settings_path)) {
        std::ifstream input(settings_path);
        if (input) {
            nlohmann::json saved; input >> saved;
            const auto hardware = saved.value("hardware", nlohmann::json::object());
            const auto plc = hardware.value("plc200", nlohmann::json::object());
            if (plc.value("enabled", false)) {
                if (!options.driver_explicit) options.driver = "plc200";
                if (options.plc_host.empty()) options.plc_host = plc.value("host", "192.168.0.10");
                if (options.plc_port == 502) options.plc_port = plc.value("port", 502);
                if (options.plc_rpm_per_kmh == 71.53) options.plc_rpm_per_kmh = plc.value("rpm_per_kmh", 71.53);
            }
        }
    }
    if (options.plc_port <= 0 || options.plc_port > 65535) throw std::runtime_error("invalid PLC port");
    if (options.driver != "simulation" && options.driver != "plc200")
        throw std::runtime_error("unknown driver: " + options.driver);
    if (options.driver == "plc200" && options.plc_host.empty())
        throw std::runtime_error("--plc-host is required with --driver plc200");
    return options;
}

} // namespace

int main(int argc, char** argv) {
    try {
        const auto options = parse_args(argc, argv);
        yadro::Limits limits;
        limits.watchdog_seconds = options.watchdog;

        std::unique_ptr<yadro::ITreadmillDriver> driver;
        if (options.driver == "plc200") {
            driver = std::make_unique<yadro::Plc200Driver>(options.plc_host, options.plc_port, options.plc_rpm_per_kmh);
        } else {
            driver = std::make_unique<yadro::SimulationDriver>();
        }
        yadro::TreadmillController controller(std::move(driver), limits);
        yadro::WebServer server(controller, options.data_dir, options.static_dir);

        std::cout << "Yadro 0.1.0\n"
                  << "Driver: " << (options.driver == "plc200" ? "PLC200 Modbus TCP" : "SimulationDriver") << "\n"
                  << "Web UI: http://" << (options.bind == "0.0.0.0" ? "127.0.0.1" : options.bind)
                  << ':' << options.port << "/\n"
                  << "Listening on " << options.bind << ':' << options.port << "\n";

        if (!server.listen(options.bind, options.port)) {
            std::cerr << "HTTP server stopped or failed to listen\n";
            return 2;
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Fatal: " << e.what() << '\n';
        return 1;
    }
}
