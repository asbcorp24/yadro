#pragma once

#include "treadmill.hpp"
#include "rplidar_s2e.hpp"

#include <chrono>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

namespace yadro {

class WebServer {
public:
    WebServer(TreadmillController& controller,
              std::filesystem::path data_dir,
              std::filesystem::path static_dir);
    ~WebServer();

    bool listen(const std::string& bind_address, int port);
    void stop();

private:
    struct SessionTracker {
        bool active{false};
        std::string id;
        std::string patient_id;
        std::string session;
        std::string program_id;
        std::string started_at;
        double max_speed_kmh{0.0};
        double max_incline_percent{0.0};
        double max_power_w{0.0};
        double max_acceleration_m_s2{0.0};
        int max_heart_rate_bpm{0};
        double previous_speed_kmh{0.0};
        std::chrono::steady_clock::time_point previous_sample{};
    };

    void register_routes();
    nlohmann::json telemetry_json() const;
    nlohmann::json protocol_json(const Protocol& protocol) const;
    Protocol parse_profile(const nlohmann::json& value) const;

    nlohmann::json read_json_file(const std::filesystem::path& path, const nlohmann::json& fallback) const;
    nlohmann::json read_array_file(const std::filesystem::path& path) const;
    void write_json_file(const std::filesystem::path& path, const nlohmann::json& value) const;

    std::vector<Protocol> load_protocol_file(const std::filesystem::path& path) const;
    void save_protocol_file(const std::filesystem::path& path, const std::vector<Protocol>& protocols) const;
    std::vector<Protocol> load_profiles() const;
    std::vector<Protocol> load_user_protocols() const;

    nlohmann::json default_settings() const;
    nlohmann::json load_settings() const;
    void save_settings(const nlohmann::json& settings) const;
    CommandResult apply_runtime_settings(const nlohmann::json& settings);
    RplidarS2EConfig lidar_config_from_settings(const nlohmann::json& settings) const;
    nlohmann::json lidar_config_json(const RplidarS2EConfig& config) const;
    nlohmann::json lidar_telemetry_json() const;
    void update_lidar_motor_control();

    void update_session_tracking(const Telemetry& telemetry);
    void begin_session_tracking(const Telemetry& telemetry);
    void finalize_session_tracking(const Telemetry& telemetry);
    std::string active_patient() const;
    void set_active_patient(std::string patient_id);

    TreadmillController& controller_;
    RplidarS2E lidar_;
    mutable std::mutex lidar_control_mutex_;
    std::uint64_t lidar_control_scan_sequence_{0};
    std::chrono::steady_clock::time_point lidar_control_last_apply_{};
    double lidar_control_base_speed_kmh_{0.0};
    bool lidar_control_base_valid_{false};
    bool lidar_control_applied_{false};
    double lidar_control_target_speed_kmh_{0.0};
    std::string lidar_control_reason_{"Автоуправление выключено"};
    std::filesystem::path data_dir_;
    std::filesystem::path static_dir_;
    std::filesystem::path profiles_file_;
    std::filesystem::path user_protocols_file_;
    std::filesystem::path patients_file_;
    std::filesystem::path history_file_;
    std::filesystem::path settings_file_;
    std::vector<Protocol> standard_protocols_;

    mutable std::mutex storage_mutex_;
    mutable std::mutex session_mutex_;
    SessionTracker session_tracker_;
    std::string active_patient_id_;
    httplib::Server server_;
};

} // namespace yadro
