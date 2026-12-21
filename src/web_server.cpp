#include "web_server.hpp"

#include "protocols.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <regex>
#include <sstream>
#include <stdexcept>

namespace yadro {
using json = nlohmann::json;
namespace {

void json_response(httplib::Response& res, int status, const json& body) {
    res.status = status;
    res.set_content(body.dump(), "application/json; charset=utf-8");
    res.set_header("Cache-Control", "no-store");
}

json command_json(const CommandResult& result) {
    return {{"ok", result.ok}, {"message", result.message}};
}

bool valid_id(const std::string& id) {
    static const std::regex pattern("^[A-Za-z0-9_-]{1,64}$");
    return std::regex_match(id, pattern);
}

std::string now_iso8601() {
    const auto now = std::chrono::system_clock::now();
    const auto tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    std::ostringstream out;
    out << std::put_time(&tm, "%Y-%m-%dT%H:%M:%S");
    return out.str();
}

std::string generated_id(const char* prefix) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return std::string(prefix) + std::to_string(ms);
}

double array_number(const json& value, int index, double fallback) {
    if (!value.is_array() || index < 0 || index >= static_cast<int>(value.size())) return fallback;
    return value.at(index).is_number() ? value.at(index).get<double>() : fallback;
}

} // namespace

WebServer::WebServer(TreadmillController& controller,
                     std::filesystem::path data_dir,
                     std::filesystem::path static_dir)
    : controller_(controller),
      data_dir_(std::move(data_dir)),
      static_dir_(std::move(static_dir)),
      profiles_file_(data_dir_ / "profiles.json"),
      user_protocols_file_(data_dir_ / "user_protocols.json"),
      patients_file_(data_dir_ / "patients.json"),
      history_file_(data_dir_ / "history.json"),
      settings_file_(data_dir_ / "settings.json"),
      standard_protocols_(yadro::standard_protocols()) {
    std::filesystem::create_directories(data_dir_);
    const auto settings = load_settings();
    active_patient_id_ = settings.value("active_patient_id", "");
    apply_runtime_settings(settings);
    const auto lidar_config = lidar_config_from_settings(settings);
    lidar_.configure(lidar_config);
    if (lidar_config.enabled) lidar_.start();
    register_routes();
}

WebServer::~WebServer() {
    lidar_.stop();
}

bool WebServer::listen(const std::string& bind_address, int port) {
    if (!std::filesystem::exists(static_dir_)) {
        throw std::runtime_error("static directory does not exist: " + static_dir_.string());
    }
    if (!server_.set_mount_point("/", static_dir_.string())) {
        throw std::runtime_error("cannot mount static directory: " + static_dir_.string());
    }
    return server_.listen(bind_address, port);
}

void WebServer::stop() {
    server_.stop();
    lidar_.stop();
}

void WebServer::register_routes() {
    server_.Get("/api/v1/health", [&](const httplib::Request&, httplib::Response& res) {
        json_response(res, 200, {{"ok", true}, {"service", "yadro"}, {"version", "0.2.0"}, {"driver", controller_.telemetry().driver_name}});
    });

    server_.Get("/api/v1/state", [&](const httplib::Request&, httplib::Response& res) {
        const auto t = controller_.telemetry();
        update_session_tracking(t);
        json_response(res, 200, {{"ok", true}, {"telemetry", telemetry_json()}, {"active_patient_id", active_patient()}});
    });

    server_.Post("/api/v1/heartbeat", [&](const httplib::Request&, httplib::Response& res) {
        controller_.heartbeat();
        json_response(res, 200, {{"ok", true}});
    });

    server_.Post("/api/v1/control/targets", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            const auto body = json::parse(req.body);
            const auto current = controller_.telemetry();
            const auto result = controller_.set_targets(
                body.value("speed_kmh", current.target_speed_kmh),
                body.value("incline_percent", current.target_incline_percent));
            json_response(res, result.ok ? 200 : 400, command_json(result));
        } catch (const std::exception& e) { json_response(res, 400, {{"ok", false}, {"message", e.what()}}); }
    });

    server_.Post("/api/v1/control/direction", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            const auto body = json::parse(req.body);
            const auto result = controller_.set_direction(body.value("direction", "forward") == "reverse" ? Direction::Reverse : Direction::Forward);
            json_response(res, result.ok ? 200 : 400, command_json(result));
        } catch (const std::exception& e) { json_response(res, 400, {{"ok", false}, {"message", e.what()}}); }
    });

    server_.Post("/api/v1/control/start", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            const auto body = req.body.empty() ? json::object() : json::parse(req.body);
            const std::string mode = body.value("mode", "free");
            CommandResult result;
            if (mode == "free") {
                result = controller_.start_free();
            } else if (mode == "heart_rate") {
                HeartRateProgram p;
                p.min_bpm = body.value("min_bpm", 100);
                p.max_bpm = body.value("max_bpm", 130);
                p.min_speed_kmh = body.value("min_speed_kmh", 1.0);
                p.max_speed_kmh = body.value("max_speed_kmh", 6.0);
                p.incline_percent = body.value("incline_percent", 0.0);
                p.speed_step_kmh = body.value("speed_step_kmh", 0.2);
                p.adjust_period_seconds = body.value("adjust_period_seconds", 5.0);
                result = controller_.start_heart_rate(p);
            } else {
                const std::string id = body.value("program_id", "");
                std::optional<Protocol> program;
                SessionKind kind = SessionKind::Protocol;
                if (mode == "protocol") program = find_protocol(standard_protocols_, id);
                else if (mode == "user_protocol") program = find_protocol(load_user_protocols(), id);
                else if (mode == "profile") { program = find_protocol(load_profiles(), id); kind = SessionKind::Profile; }
                else { json_response(res, 400, command_json({false, "unknown start mode"})); return; }
                result = program ? controller_.start_program(*program, kind) : CommandResult{false, "program not found"};
            }
            if (result.ok) update_session_tracking(controller_.telemetry());
            json_response(res, result.ok ? 200 : 400, command_json(result));
        } catch (const std::exception& e) { json_response(res, 400, {{"ok", false}, {"message", e.what()}}); }
    });

    server_.Post("/api/v1/control/stop", [&](const httplib::Request&, httplib::Response& res) {
        update_session_tracking(controller_.telemetry());
        const auto result = controller_.stop();
        update_session_tracking(controller_.telemetry());
        json_response(res, 200, command_json(result));
    });

    server_.Post("/api/v1/control/emergency-stop", [&](const httplib::Request&, httplib::Response& res) {
        update_session_tracking(controller_.telemetry());
        const auto result = controller_.emergency_stop();
        update_session_tracking(controller_.telemetry());
        json_response(res, 200, command_json(result));
    });

    server_.Post("/api/v1/control/reset-emergency", [&](const httplib::Request&, httplib::Response& res) {
        const auto result = controller_.reset_emergency();
        json_response(res, result.ok ? 200 : 400, command_json(result));
    });

    server_.Post("/api/v1/simulation/heart-rate", [&](const httplib::Request& req, httplib::Response& res) {
        try { controller_.set_heart_rate(json::parse(req.body).value("bpm", 0)); json_response(res, 200, {{"ok", true}}); }
        catch (const std::exception& e) { json_response(res, 400, {{"ok", false}, {"message", e.what()}}); }
    });

    server_.Get("/api/v1/protocols", [&](const httplib::Request&, httplib::Response& res) {
        json items = json::array();
        for (const auto& p : standard_protocols_) items.push_back(protocol_json(p));
        json_response(res, 200, {{"ok", true}, {"items", items}});
    });

    auto register_program_crud = [&](const std::string& base, const std::filesystem::path& file, bool profiles) {
        server_.Get(base, [&, file, profiles](const httplib::Request&, httplib::Response& res) {
            json items = json::array();
            for (const auto& p : profiles ? load_profiles() : load_user_protocols()) items.push_back(protocol_json(p));
            json_response(res, 200, {{"ok", true}, {"items", items}});
        });
        server_.Post(base, [&, file](const httplib::Request& req, httplib::Response& res) {
            try {
                auto item = parse_profile(json::parse(req.body));
                auto items = load_protocol_file(file);
                auto it = std::find_if(items.begin(), items.end(), [&](const Protocol& p) { return p.id == item.id; });
                if (it == items.end()) items.push_back(item); else *it = item;
                save_protocol_file(file, items);
                json_response(res, 200, {{"ok", true}, {"item", protocol_json(item)}});
            } catch (const std::exception& e) { json_response(res, 400, {{"ok", false}, {"message", e.what()}}); }
        });
    };
    register_program_crud("/api/v1/profiles", profiles_file_, true);
    register_program_crud("/api/v1/user-protocols", user_protocols_file_, false);

    server_.Delete(R"(/api/v1/profiles/([A-Za-z0-9_-]+))", [&](const httplib::Request& req, httplib::Response& res) {
        auto items = load_profiles(); const std::string id = req.matches[1]; const auto before = items.size();
        items.erase(std::remove_if(items.begin(), items.end(), [&](const Protocol& p){ return p.id == id; }), items.end());
        if (items.size() == before) { json_response(res, 404, {{"ok", false}, {"message", "profile not found"}}); return; }
        save_protocol_file(profiles_file_, items); json_response(res, 200, {{"ok", true}});
    });
    server_.Delete(R"(/api/v1/user-protocols/([A-Za-z0-9_-]+))", [&](const httplib::Request& req, httplib::Response& res) {
        auto items = load_user_protocols(); const std::string id = req.matches[1]; const auto before = items.size();
        items.erase(std::remove_if(items.begin(), items.end(), [&](const Protocol& p){ return p.id == id; }), items.end());
        if (items.size() == before) { json_response(res, 404, {{"ok", false}, {"message", "protocol not found"}}); return; }
        save_protocol_file(user_protocols_file_, items); json_response(res, 200, {{"ok", true}});
    });

    server_.Get("/api/v1/patients", [&](const httplib::Request&, httplib::Response& res) {
        std::lock_guard lock(storage_mutex_); json_response(res, 200, {{"ok", true}, {"items", read_array_file(patients_file_)}});
    });
    server_.Post("/api/v1/patients", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            auto patient = json::parse(req.body); const std::string id = patient.value("id", "");
            if (!valid_id(id)) throw std::runtime_error("patient id must match [A-Za-z0-9_-], max 64 chars");
            std::lock_guard lock(storage_mutex_); auto items = read_array_file(patients_file_); bool replaced = false;
            for (auto& row : items) if (row.value("id", "") == id) { row = patient; replaced = true; break; }
            if (!replaced) items.push_back(patient); write_json_file(patients_file_, items);
            json_response(res, 200, {{"ok", true}, {"patient", patient}});
        } catch (const std::exception& e) { json_response(res, 400, {{"ok", false}, {"message", e.what()}}); }
    });
    server_.Delete(R"(/api/v1/patients/([A-Za-z0-9_-]+))", [&](const httplib::Request& req, httplib::Response& res) {
        const std::string id = req.matches[1]; std::lock_guard lock(storage_mutex_); auto items = read_array_file(patients_file_); const auto before = items.size();
        items.erase(std::remove_if(items.begin(), items.end(), [&](const json& p){ return p.value("id", "") == id; }), items.end());
        if (items.size() == before) { json_response(res, 404, {{"ok", false}, {"message", "patient not found"}}); return; }
        write_json_file(patients_file_, items); json_response(res, 200, {{"ok", true}});
    });

    server_.Get("/api/v1/session/patient", [&](const httplib::Request&, httplib::Response& res) {
        json_response(res, 200, {{"ok", true}, {"patient_id", active_patient()}});
    });
    server_.Post("/api/v1/session/patient", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            const std::string id = json::parse(req.body).value("patient_id", "");
            if (!id.empty() && !valid_id(id)) throw std::runtime_error("invalid patient id");
            set_active_patient(id); auto settings = load_settings(); settings["active_patient_id"] = id; save_settings(settings);
            json_response(res, 200, {{"ok", true}, {"patient_id", id}});
        } catch (const std::exception& e) { json_response(res, 400, {{"ok", false}, {"message", e.what()}}); }
    });

    server_.Get("/api/v1/history", [&](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard lock(storage_mutex_); const auto all = read_array_file(history_file_); json items = json::array();
        const auto patient = req.has_param("patient_id") ? req.get_param_value("patient_id") : "";
        for (const auto& row : all) if (patient.empty() || row.value("patient_id", "") == patient) items.push_back(row);
        json_response(res, 200, {{"ok", true}, {"items", items}});
    });
    server_.Delete(R"(/api/v1/history/([A-Za-z0-9_-]+))", [&](const httplib::Request& req, httplib::Response& res) {
        const std::string id = req.matches[1]; std::lock_guard lock(storage_mutex_); auto items = read_array_file(history_file_); const auto before = items.size();
        items.erase(std::remove_if(items.begin(), items.end(), [&](const json& r){ return r.value("id", "") == id; }), items.end());
        if (items.size() == before) { json_response(res, 404, {{"ok", false}, {"message", "history row not found"}}); return; }
        write_json_file(history_file_, items); json_response(res, 200, {{"ok", true}});
    });

    server_.Get("/api/v1/settings", [&](const httplib::Request&, httplib::Response& res) {
        json_response(res, 200, {{"ok", true}, {"settings", load_settings()}});
    });

    server_.Post("/api/v1/drive/fan-settings", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            const auto body = json::parse(req.body);
            const double on_c = body.at("on_c").get<double>();
            const double off_c = body.at("off_c").get<double>();
            const auto result = controller_.set_fan_thresholds(on_c, off_c);
            json_response(res, result.ok ? 200 : 400, command_json(result));
        } catch (const std::exception& e) {
            json_response(res, 400, {{"ok", false}, {"message", e.what()}});
        }
    });

    server_.Post("/api/v1/drive/temperature-stop", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            const auto body = json::parse(req.body);
            const double limit_c = body.at("limit_c").get<double>();
            const auto result = controller_.set_temperature_stop(limit_c);
            json_response(res, result.ok ? 200 : 400, command_json(result));
        } catch (const std::exception& e) {
            json_response(res, 400, {{"ok", false}, {"message", e.what()}});
        }
    });

    server_.Get("/api/v1/lidar/status", [&](const httplib::Request&, httplib::Response& res) {
        update_lidar_motor_control();
        json_response(res, 200, {
            {"ok", true},
            {"config", lidar_config_json(lidar_.config())},
            {"telemetry", lidar_telemetry_json()}
        });
    });
    server_.Get("/api/v1/lidar/points", [&](const httplib::Request&, httplib::Response& res) {
        const auto points = lidar_.point_snapshot();
        const auto t = lidar_.snapshot();
        json items = json::array();
        for (const auto& p : points) {
            items.push_back({
                {"angle_deg", p.angle_deg},
                {"distance_m", p.distance_m},
                {"quality", p.quality}
            });
        }
        json_response(res, 200, {
            {"ok", true},
            {"scan_sequence", t.scan_sequence},
            {"scan_age_ms", t.scan_age_ms},
            {"points", std::move(items)}
        });
    });
    server_.Post("/api/v1/lidar/start", [&](const httplib::Request&, httplib::Response& res) {
        const bool started = lidar_.start();
        json_response(res, started ? 200 : 409, {
            {"ok", started},
            {"message", started ? "RPLIDAR S2E запущен" : lidar_.snapshot().error},
            {"telemetry", lidar_telemetry_json()}
        });
    });
    server_.Post("/api/v1/lidar/stop", [&](const httplib::Request&, httplib::Response& res) {
        lidar_.stop();
        json_response(res, 200, {{"ok", true}, {"telemetry", lidar_telemetry_json()}});
    });
    server_.Post("/api/v1/settings", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            const auto patch = json::parse(req.body); auto settings = load_settings(); settings.merge_patch(patch);
            if (patch.contains("limits") || patch.contains("motion")) {
                const auto result = apply_runtime_settings(settings); if (!result.ok) { json_response(res, 400, command_json(result)); return; }
            }
            if (patch.contains("lidar")) {
                { std::lock_guard<std::mutex> guard(lidar_control_mutex_); lidar_control_base_valid_ = false; lidar_control_scan_sequence_ = 0; }
                const auto cfg = lidar_config_from_settings(settings);
                lidar_.configure(cfg);
                if (cfg.enabled) lidar_.start(); else lidar_.stop();
            }
            save_settings(settings); set_active_patient(settings.value("active_patient_id", active_patient()));
            json_response(res, 200, {{"ok", true}, {"settings", settings}, {"lidar", lidar_telemetry_json()}});
        } catch (const std::exception& e) { json_response(res, 400, {{"ok", false}, {"message", e.what()}}); }
    });

    server_.Post("/api/v1/calibration/zero", [&](const httplib::Request&, httplib::Response& res) {
        const auto t = controller_.telemetry(); auto settings = load_settings(); settings["calibration"]["incline_zero_offset_percent"] = -t.incline_percent; save_settings(settings);
        json_response(res, 200, {{"ok", true}, {"offset_percent", -t.incline_percent}});
    });

    server_.Post("/api/v1/hr/scan", [&](const httplib::Request&, httplib::Response& res) {
        json devices = json::array(); devices.push_back({{"id", "sim_hr_01"}, {"name", "Simulation HR sensor"}, {"signal", 100}, {"simulated", true}});
        json_response(res, 200, {{"ok", true}, {"items", devices}});
    });
    server_.Get("/api/v1/hr/status", [&](const httplib::Request&, httplib::Response& res) {
        const auto s = load_settings(); json_response(res, 200, {{"ok", true}, {"sensor", s.value("heart_rate_sensor", json::object())}, {"bpm", controller_.telemetry().heart_rate_bpm}});
    });
    server_.Post("/api/v1/hr/connect", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            const auto body = json::parse(req.body); auto s = load_settings();
            s["heart_rate_sensor"] = {{"connected", true}, {"id", body.value("id", "sim_hr_01")}, {"name", body.value("name", "Simulation HR sensor")}, {"simulated", true}};
            save_settings(s); json_response(res, 200, {{"ok", true}, {"sensor", s["heart_rate_sensor"]}});
        } catch (const std::exception& e) { json_response(res, 400, {{"ok", false}, {"message", e.what()}}); }
    });
    server_.Post("/api/v1/hr/disconnect", [&](const httplib::Request&, httplib::Response& res) {
        auto s = load_settings(); s["heart_rate_sensor"] = {{"connected", false}, {"id", ""}, {"name", ""}, {"simulated", true}}; save_settings(s);
        controller_.set_heart_rate(0); json_response(res, 200, {{"ok", true}});
    });

    server_.Get("/api/v1/export", [&](const httplib::Request&, httplib::Response& res) {
        json payload; {
            std::lock_guard lock(storage_mutex_);
            payload = {{"format", "yadro-export-v1"}, {"exported_at", now_iso8601()}, {"patients", read_array_file(patients_file_)},
                       {"profiles", read_array_file(profiles_file_)}, {"user_protocols", read_array_file(user_protocols_file_)},
                       {"history", read_array_file(history_file_)}, {"settings", read_json_file(settings_file_, default_settings())}};
        }
        res.set_content(payload.dump(2), "application/json; charset=utf-8");
        res.set_header("Content-Disposition", "attachment; filename=yadro-export.json");
    });
    server_.Post("/api/v1/import", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            const auto payload = json::parse(req.body); if (payload.value("format", "") != "yadro-export-v1") throw std::runtime_error("unsupported import format");
            {
                std::lock_guard lock(storage_mutex_);
                if (payload.contains("patients")) write_json_file(patients_file_, payload.at("patients"));
                if (payload.contains("profiles")) write_json_file(profiles_file_, payload.at("profiles"));
                if (payload.contains("user_protocols")) write_json_file(user_protocols_file_, payload.at("user_protocols"));
                if (payload.contains("history")) write_json_file(history_file_, payload.at("history"));
                if (payload.contains("settings")) write_json_file(settings_file_, payload.at("settings"));
            }
            const auto settings = load_settings(); set_active_patient(settings.value("active_patient_id", ""));
            const auto runtime = apply_runtime_settings(settings); if (!runtime.ok) { json_response(res, 400, command_json(runtime)); return; }
            json_response(res, 200, {{"ok", true}});
        } catch (const std::exception& e) { json_response(res, 400, {{"ok", false}, {"message", e.what()}}); }
    });

    server_.Get("/api/v1/config", [&](const httplib::Request&, httplib::Response& res) {
        const auto l = controller_.limits();
        json_response(res, 200, {{"ok", true}, {"limits", {{"max_speed_kmh", l.max_speed_kmh}, {"max_incline_percent", l.max_incline_percent},
            {"max_accel_kmh_per_s", l.max_accel_kmh_per_s}, {"max_decel_kmh_per_s", l.max_decel_kmh_per_s}, {"watchdog_seconds", l.watchdog_seconds}}}});
    });

    server_.set_error_handler([](const httplib::Request&, httplib::Response& res) {
        if (res.status == 404) json_response(res, 404, {{"ok", false}, {"message", "not found"}});
    });
}

json WebServer::telemetry_json() const {
    const auto t = controller_.telemetry();
    const auto settings = load_settings();
    const double offset = settings.value("calibration", json::object()).value("incline_zero_offset_percent", 0.0);
    return {{"state", to_string(t.state)}, {"session", to_string(t.session)}, {"direction", to_string(t.direction)},
        {"speed_kmh", t.speed_kmh}, {"target_speed_kmh", t.target_speed_kmh}, {"incline_percent", t.incline_percent + offset},
        {"raw_incline_percent", t.incline_percent}, {"target_incline_percent", t.target_incline_percent}, {"distance_km", t.distance_km},
        {"elapsed_seconds", t.elapsed_seconds}, {"energy_kcal_estimate", t.energy_kcal_estimate}, {"mechanical_power_w_estimate", t.mechanical_power_w_estimate},
        {"heart_rate_bpm", t.heart_rate_bpm}, {"max_heart_rate_bpm", t.max_heart_rate_bpm}, {"interval_index", t.interval_index},
        {"interval_remaining_seconds", t.interval_remaining_seconds}, {"active_program_id", t.active_program_id}, {"fault", t.fault}, {"notice", t.notice},
        {"driver_name", t.driver_name}, {"driver_connected", t.driver_connected}, {"driver_ready", t.driver_ready},
        {"drive_output_frequency_hz", t.drive_output_frequency_hz}, {"drive_actual_motor_rpm", t.drive_actual_motor_rpm},
        {"drive_current_a", t.drive_current_a}, {"drive_temperature_valid", t.drive_temperature_valid},
        {"drive_temperature_c", t.drive_temperature_c}, {"drive_fault_raw", t.drive_fault_raw},
        {"plc_phase", t.plc_phase}, {"plc_result", t.plc_result},
        {"drive_setpoint_rpm", t.drive_setpoint_rpm}, {"drive_status_flags", t.drive_status_flags},
        {"fan_settings_available", t.fan_settings_available}, {"fan_thresholds_valid", t.fan_thresholds_valid},
        {"fan_on_c", t.fan_on_c}, {"fan_off_c", t.fan_off_c},
        {"temperature_stop_available", t.temperature_stop_available}, {"temperature_stop_valid", t.temperature_stop_valid},
        {"temperature_stop_c", t.temperature_stop_c}};
}

json WebServer::protocol_json(const Protocol& protocol) const {
    json intervals = json::array();
    for (const auto& i : protocol.intervals) intervals.push_back({{"duration_seconds", i.duration_seconds}, {"speed_kmh", i.speed_kmh}, {"incline_percent", i.incline_percent}, {"acceleration_level", i.acceleration_level}});
    return {{"id", protocol.id}, {"name", protocol.name}, {"description", protocol.description}, {"implemented", protocol.implemented}, {"standard", protocol.standard}, {"intervals", intervals}};
}

Protocol WebServer::parse_profile(const json& value) const {
    Protocol p; p.id = value.value("id", ""); p.name = value.value("name", ""); p.description = value.value("description", ""); p.implemented = true; p.standard = false;
    if (!valid_id(p.id)) throw std::runtime_error("id must match [A-Za-z0-9_-], max 64 chars");
    if (p.name.empty()) throw std::runtime_error("name is required");
    if (!value.contains("intervals") || !value.at("intervals").is_array()) throw std::runtime_error("intervals array is required");
    const auto limits = controller_.limits();
    for (const auto& item : value.at("intervals")) {
        Interval i; i.duration_seconds = item.value("duration_seconds", 0); i.speed_kmh = item.value("speed_kmh", 0.0); i.incline_percent = item.value("incline_percent", 0.0); i.acceleration_level = std::clamp(item.value("acceleration_level", 3), 1, 7);
        if (i.duration_seconds <= 0 || i.duration_seconds > 24 * 3600) throw std::runtime_error("invalid interval duration");
        if (i.speed_kmh < 0 || i.speed_kmh > limits.max_speed_kmh) throw std::runtime_error("interval speed exceeds limits");
        if (i.incline_percent < 0 || i.incline_percent > limits.max_incline_percent) throw std::runtime_error("interval incline exceeds limits");
        p.intervals.push_back(i);
    }
    if (p.intervals.empty()) throw std::runtime_error("at least one interval is required");
    return p;
}

json WebServer::read_json_file(const std::filesystem::path& path, const json& fallback) const {
    if (!std::filesystem::exists(path)) return fallback;
    std::ifstream in(path, std::ios::binary); if (!in) throw std::runtime_error("cannot read " + path.string()); json value; in >> value; return value;
}
json WebServer::read_array_file(const std::filesystem::path& path) const {
    const auto value = read_json_file(path, json::array()); if (!value.is_array()) throw std::runtime_error(path.string() + " must contain a JSON array"); return value;
}
void WebServer::write_json_file(const std::filesystem::path& path, const json& value) const {
    const auto tmp = path.string() + ".tmp"; { std::ofstream out(tmp, std::ios::binary | std::ios::trunc); if (!out) throw std::runtime_error("cannot write " + tmp); out << value.dump(2) << '\n'; }
    std::error_code ec; std::filesystem::remove(path, ec); std::filesystem::rename(tmp, path);
}

std::vector<Protocol> WebServer::load_protocol_file(const std::filesystem::path& path) const {
    std::lock_guard lock(storage_mutex_); std::vector<Protocol> result; for (const auto& item : read_array_file(path)) result.push_back(parse_profile(item)); return result;
}
void WebServer::save_protocol_file(const std::filesystem::path& path, const std::vector<Protocol>& protocols) const {
    std::lock_guard lock(storage_mutex_); json value = json::array(); for (const auto& p : protocols) value.push_back(protocol_json(p)); write_json_file(path, value);
}
std::vector<Protocol> WebServer::load_profiles() const { return load_protocol_file(profiles_file_); }
std::vector<Protocol> WebServer::load_user_protocols() const { return load_protocol_file(user_protocols_file_); }

json WebServer::default_settings() const {
    return {{"active_patient_id", ""}, {"hardware", {{"plc200", {{"enabled", false}, {"host", "192.168.0.10"}, {"port", 502}, {"rpm_per_kmh", 71.53}}}}}, {"limits", {{"max_speed_kmh", 20.0}, {"max_incline_percent", 25.0}, {"watchdog_seconds", 5.0}}},
        {"motion", {{"acceleration_times_seconds", json::array({64.0,48.0,32.0,16.0,12.0,8.0,4.0})}, {"braking_times_seconds", json::array({64.0,48.0,32.0,16.0,12.0,8.0,4.0})}, {"acceleration_level", 4}, {"braking_level", 4}}},
        {"calibration", {{"incline_zero_offset_percent", 0.0}}}, {"units", {{"distance", "km"}, {"speed", "kmh"}, {"angle", "percent"}, {"energy", "kcal"}, {"power", "kw"}, {"aerobic", "ml_min_kg"}}},
        {"ui", {{"font_scale", 1.0}, {"high_contrast", false}, {"compact", false}}}, {"security", {{"pin_required", false}, {"operator_pin_sha256", ""}}},
        {"heart_rate_sensor", {{"connected", false}, {"id", ""}, {"name", ""}, {"simulated", true}}},
        {"lidar", {
            {"enabled", false}, {"ip", ""}, {"udp_port", 0},
            {"belt_length_m", 0.0}, {"belt_width_m", 0.0},
            {"sensor_x_m", 0.0}, {"sensor_y_m", 0.0}, {"sensor_yaw_deg", 0.0},
            {"front_margin_m", 0.30}, {"rear_margin_m", 0.30}, {"side_margin_m", 0.10},
            {"prediction_steps", 5}, {"cluster_link_m", 0.12}, {"min_cluster_points", 3},
            {"scan_timeout_ms", 500}, {"target_step_length_m", 0.0},
            {"speed_correction_step_kmh", 0.2}, {"actuation_enabled", false}
        }}};
}
json WebServer::load_settings() const {
    std::lock_guard lock(storage_mutex_); auto settings = read_json_file(settings_file_, default_settings()); if (!settings.is_object()) settings = default_settings(); auto defaults = default_settings(); defaults.merge_patch(settings); return defaults;
}
void WebServer::save_settings(const json& settings) const { std::lock_guard lock(storage_mutex_); write_json_file(settings_file_, settings); }

CommandResult WebServer::apply_runtime_settings(const json& settings) {
    auto limits = controller_.limits(); const auto ls = settings.value("limits", json::object()); limits.max_speed_kmh = ls.value("max_speed_kmh", limits.max_speed_kmh); limits.max_incline_percent = ls.value("max_incline_percent", limits.max_incline_percent); limits.watchdog_seconds = ls.value("watchdog_seconds", limits.watchdog_seconds);
    const auto motion = settings.value("motion", json::object()); const int a = std::clamp(motion.value("acceleration_level", 4), 1, 7) - 1; const int b = std::clamp(motion.value("braking_level", 4), 1, 7) - 1;
    const double at = std::max(1.0, array_number(motion.value("acceleration_times_seconds", json::array()), a, 16.0)); const double bt = std::max(1.0, array_number(motion.value("braking_times_seconds", json::array()), b, 16.0));
    limits.max_accel_kmh_per_s = 10.0 / at; limits.max_decel_kmh_per_s = 10.0 / bt; return controller_.update_limits(limits);
}

RplidarS2EConfig WebServer::lidar_config_from_settings(const json& settings) const {
    const auto value = settings.value("lidar", json::object());
    RplidarS2EConfig cfg;
    cfg.enabled = value.value("enabled", false);
    cfg.ip = value.value("ip", "");
    cfg.udp_port = value.value("udp_port", 0);
    cfg.belt_length_m = value.value("belt_length_m", 0.0);
    cfg.belt_width_m = value.value("belt_width_m", 0.0);
    cfg.sensor_x_m = value.value("sensor_x_m", 0.0);
    cfg.sensor_y_m = value.value("sensor_y_m", 0.0);
    cfg.sensor_yaw_deg = value.value("sensor_yaw_deg", 0.0);
    cfg.front_margin_m = value.value("front_margin_m", 0.30);
    cfg.rear_margin_m = value.value("rear_margin_m", 0.30);
    cfg.side_margin_m = value.value("side_margin_m", 0.10);
    cfg.prediction_steps = std::clamp(value.value("prediction_steps", 5), 1, 20);
    cfg.cluster_link_m = std::clamp(value.value("cluster_link_m", 0.12), 0.03, 0.50);
    cfg.min_cluster_points = std::clamp(value.value("min_cluster_points", 3), 1, 100);
    cfg.scan_timeout_ms = std::clamp(value.value("scan_timeout_ms", 500), 50, 5000);
    cfg.target_step_length_m = std::max(0.0, value.value("target_step_length_m", 0.0));
    cfg.speed_correction_step_kmh = std::clamp(value.value("speed_correction_step_kmh", 0.2), 0.05, 2.0);
    cfg.actuation_enabled = value.value("actuation_enabled", false);
    return cfg;
}

json WebServer::lidar_config_json(const RplidarS2EConfig& c) const {
    return {
        {"enabled", c.enabled}, {"ip", c.ip}, {"udp_port", c.udp_port},
        {"belt_length_m", c.belt_length_m}, {"belt_width_m", c.belt_width_m},
        {"sensor_x_m", c.sensor_x_m}, {"sensor_y_m", c.sensor_y_m}, {"sensor_yaw_deg", c.sensor_yaw_deg},
        {"front_margin_m", c.front_margin_m}, {"rear_margin_m", c.rear_margin_m}, {"side_margin_m", c.side_margin_m},
        {"prediction_steps", c.prediction_steps}, {"cluster_link_m", c.cluster_link_m},
        {"min_cluster_points", c.min_cluster_points}, {"scan_timeout_ms", c.scan_timeout_ms},
        {"target_step_length_m", c.target_step_length_m},
        {"speed_correction_step_kmh", c.speed_correction_step_kmh},
        {"actuation_enabled", c.actuation_enabled}
    };
}

void WebServer::update_lidar_motor_control() {
    std::lock_guard<std::mutex> guard(lidar_control_mutex_);
    const auto cfg = lidar_.config();
    const auto lidar = lidar_.snapshot();
    const auto drive = controller_.telemetry();
    auto disable = [&](const std::string& reason) {
        lidar_control_applied_ = false;
        lidar_control_reason_ = reason;
        if (!cfg.actuation_enabled) lidar_control_base_valid_ = false;
    };
    if (!cfg.actuation_enabled) { disable("Автоуправление выключено"); return; }
    if (!cfg.enabled || !lidar.running || !lidar.connected || !lidar.scanning ||
        lidar.scan_age_ms < 0.0 || lidar.scan_age_ms > cfg.scan_timeout_ms) {
        disable("Нет свежего скана лидара"); return;
    }
    if (cfg.target_step_length_m <= 0.0) { disable("Не задана целевая длина шага"); return; }
    if (!cfg.geometry_configured || !lidar.geometry_configured || !lidar.metrics_valid ||
        !lidar.left.valid || !lidar.right.valid || lidar.safety_state != "safe") {
        disable("Нет достоверных измерений или зона безопасности не подтверждена"); return;
    }
    if (drive.driver_name != "plc200" || drive.state != MachineState::Running ||
        drive.session != SessionKind::FreeRun || drive.direction != Direction::Forward) {
        lidar_control_base_valid_ = false;
        disable("Требуется работающий PLC200 в режиме свободного движения вперёд"); return;
    }
    if (lidar.scan_sequence == lidar_control_scan_sequence_) return;
    lidar_control_scan_sequence_ = lidar.scan_sequence;
    const auto now = std::chrono::steady_clock::now();
    if (lidar_control_last_apply_ != std::chrono::steady_clock::time_point{} &&
        now - lidar_control_last_apply_ < std::chrono::seconds(2)) return;
    if (!lidar_control_base_valid_) {
        lidar_control_base_speed_kmh_ = drive.target_speed_kmh;
        lidar_control_base_valid_ = true;
    }
    // Bounded correction relative to the operator's baseline; never accumulates per scan.
    const double correction = std::clamp(lidar.recommended_speed_delta_kmh, -0.5, 0.5);
    const double target = std::clamp(lidar_control_base_speed_kmh_ + correction,
                                     0.5, std::min(6.0, controller_.limits().max_speed_kmh));
    if (std::abs(target - drive.target_speed_kmh) < 0.04) {
        lidar_control_applied_ = true;
        lidar_control_target_speed_kmh_ = drive.target_speed_kmh;
        lidar_control_reason_ = "Скорость в целевом диапазоне";
        lidar_control_last_apply_ = now;
        return;
    }
    const auto result = controller_.set_targets(target, drive.target_incline_percent);
    lidar_control_applied_ = result.ok;
    lidar_control_target_speed_kmh_ = result.ok ? target : drive.target_speed_kmh;
    lidar_control_reason_ = result.ok ? "Коррекция скорости применена" : result.message;
    lidar_control_last_apply_ = now;
}

json WebServer::lidar_telemetry_json() const {
    const auto t = lidar_.snapshot();
    auto foot = [](const FootObservation& f) {
        return json{{"valid", f.valid}, {"x_m", f.x_m}, {"y_m", f.y_m}, {"point_count", f.point_count}};
    };
    return {
        {"sdk_available", t.sdk_available}, {"running", t.running}, {"connected", t.connected},
        {"scanning", t.scanning}, {"device_model", t.device_model},
        {"serial_number", t.serial_number}, {"firmware", t.firmware},
        {"health", t.health}, {"error", t.error},
        {"scan_sequence", t.scan_sequence}, {"raw_point_count", t.raw_point_count},
        {"filtered_point_count", t.filtered_point_count}, {"scan_age_ms", t.scan_age_ms},
        {"left", foot(t.left)}, {"right", foot(t.right)},
        {"current_step_left_cm", t.current_step_left_cm},
        {"current_step_right_cm", t.current_step_right_cm},
        {"previous_step_left_cm", t.previous_step_left_cm},
        {"previous_step_right_cm", t.previous_step_right_cm},
        {"cycle_left_s", t.cycle_left_s}, {"cycle_right_s", t.cycle_right_s},
        {"symmetry_time_percent", t.symmetry_time_percent},
        {"symmetry_x_percent", t.symmetry_x_percent},
        {"symmetry_y_percent", t.symmetry_y_percent},
        {"longitudinal_symmetry_percent", t.longitudinal_symmetry_percent},
        {"transverse_symmetry_percent", t.transverse_symmetry_percent},
        {"safety_state", t.safety_state}, {"safety_reason", t.safety_reason},
        {"geometry_configured", t.geometry_configured}, {"metrics_valid", t.metrics_valid},
        {"recommended_speed_delta_kmh", t.recommended_speed_delta_kmh},
        {"actuation_applied", lidar_control_applied_},
        {"actuation_target_speed_kmh", lidar_control_target_speed_kmh_},
        {"actuation_reason", lidar_control_reason_}
    };
}

std::string WebServer::active_patient() const { std::lock_guard lock(session_mutex_); return active_patient_id_; }
void WebServer::set_active_patient(std::string patient_id) { std::lock_guard lock(session_mutex_); active_patient_id_ = std::move(patient_id); }

void WebServer::begin_session_tracking(const Telemetry& t) {
    session_tracker_ = {}; session_tracker_.active = true; session_tracker_.id = generated_id("session_"); session_tracker_.patient_id = active_patient_id_; session_tracker_.session = to_string(t.session); session_tracker_.program_id = t.active_program_id; session_tracker_.started_at = now_iso8601(); session_tracker_.max_speed_kmh = t.speed_kmh; session_tracker_.max_incline_percent = t.incline_percent; session_tracker_.max_power_w = t.mechanical_power_w_estimate; session_tracker_.max_heart_rate_bpm = t.heart_rate_bpm; session_tracker_.previous_speed_kmh = t.speed_kmh; session_tracker_.previous_sample = std::chrono::steady_clock::now();
}
void WebServer::finalize_session_tracking(const Telemetry& t) {
    json row = {{"id", session_tracker_.id}, {"patient_id", session_tracker_.patient_id}, {"session", session_tracker_.session}, {"program_id", session_tracker_.program_id}, {"started_at", session_tracker_.started_at}, {"finished_at", now_iso8601()}, {"duration_seconds", t.elapsed_seconds}, {"distance_km", t.distance_km}, {"average_speed_kmh", t.elapsed_seconds > 0.0 ? t.distance_km / (t.elapsed_seconds / 3600.0) : 0.0}, {"max_speed_kmh", session_tracker_.max_speed_kmh}, {"max_acceleration_m_s2", session_tracker_.max_acceleration_m_s2}, {"max_incline_percent", session_tracker_.max_incline_percent}, {"max_heart_rate_bpm", session_tracker_.max_heart_rate_bpm}, {"energy_kcal_estimate", t.energy_kcal_estimate}, {"max_power_w_estimate", session_tracker_.max_power_w}, {"notice", t.notice}};
    { std::lock_guard lock(storage_mutex_); auto history = read_array_file(history_file_); history.push_back(row); write_json_file(history_file_, history); } session_tracker_ = {};
}
void WebServer::update_session_tracking(const Telemetry& t) {
    std::lock_guard lock(session_mutex_); const bool active_now = t.session != SessionKind::None; if (!session_tracker_.active && active_now) begin_session_tracking(t); if (!session_tracker_.active) return;
    const auto now = std::chrono::steady_clock::now(); const std::chrono::duration<double> dt = now - session_tracker_.previous_sample; if (dt.count() > 0.02) { const double dv_ms = (t.speed_kmh - session_tracker_.previous_speed_kmh) / 3.6; session_tracker_.max_acceleration_m_s2 = std::max(session_tracker_.max_acceleration_m_s2, std::abs(dv_ms / dt.count())); session_tracker_.previous_speed_kmh = t.speed_kmh; session_tracker_.previous_sample = now; }
    session_tracker_.max_speed_kmh = std::max(session_tracker_.max_speed_kmh, t.speed_kmh); session_tracker_.max_incline_percent = std::max(session_tracker_.max_incline_percent, t.incline_percent); session_tracker_.max_power_w = std::max(session_tracker_.max_power_w, t.mechanical_power_w_estimate); session_tracker_.max_heart_rate_bpm = std::max(session_tracker_.max_heart_rate_bpm, t.heart_rate_bpm); if (!active_now) finalize_session_tracking(t);
}

} // namespace yadro
