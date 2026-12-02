#pragma once

#include "treadmill.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <mutex>
#include <vector>

namespace yadro {

// PLC200 Modbus TCP driver implementing the protocol used by drive_panel.py /
// modbus_drive.py (LIVE_PROTOCOL=2). The emergency stop remains hardwired.
class Plc200Driver final : public ITreadmillDriver {
public:
    Plc200Driver(std::string host, int port, double rpm_per_kmh);
    ~Plc200Driver() override;

    Plc200Driver(const Plc200Driver&) = delete;
    Plc200Driver& operator=(const Plc200Driver&) = delete;

    void configure(const Limits& limits) override;
    CommandResult set_speed(double kmh) override;
    CommandResult set_incline(double percent) override;
    CommandResult set_direction(Direction direction) override;
    CommandResult start() override;
    CommandResult stop() override;
    CommandResult emergency_stop() override;
    CommandResult reset_emergency() override;
    CommandResult set_fan_thresholds(double on_c, double off_c) override;
    CommandResult set_temperature_stop(double limit_c) override;
    DriverSample sample(double dt_seconds) override;

private:
    struct Status {
        int protocol{0};
        int phase{0};
        int sequence{0};
        int result{0};
        int frequency_raw{0};
        int rpm{0};
        double current_a{0.0};
        int fault{0};
        int setpoint_raw{0};
        int flags{0};
        bool temperature_valid{false};
        double temperature_c{0.0};
        int temperature_reason{0};
        int fan_on_tenths{0};
        int fan_off_tenths{0};
        int stop_tenths{0};
    };

    bool connect_socket();
    void close_socket() noexcept;
    std::vector<std::uint8_t> exchange(std::uint8_t function, const std::vector<std::uint8_t>& data);
    std::vector<std::uint16_t> read_input_registers(std::uint16_t address, std::uint16_t count);
    Status read_status();
    void write_single_register(std::uint16_t address, std::uint16_t value);
    void write_command(std::uint16_t operation, std::uint16_t frequency_raw, std::uint16_t sequence, bool reverse = false);
    void write_heartbeat();
    static std::string result_message(int result);
    static int next_sequence(int sequence);
    static int frequency_word_from_rpm(double rpm);

    CommandResult write_temperature_settings(std::uint16_t address,
                                              const std::vector<int>& values,
                                              std::uint16_t ack_index,
                                              const std::vector<int>& expected,
                                              const std::string& label);
    std::string host_;
    int port_;
    mutable std::mutex io_mutex_;
    double rpm_per_kmh_;
    Limits limits_{};
    std::intptr_t socket_{-1};
    std::uint16_t transaction_{0};
    std::uint16_t heartbeat_{0};
    int last_command_sequence_{0};
    int target_frequency_raw_{0};
    Direction selected_direction_{Direction::Forward};
    bool reversal_pending_{false};
    bool reversal_acknowledged_{false};
    Direction reversal_direction_{Direction::Forward};
    std::chrono::steady_clock::time_point reversal_started_{};
    bool own_run_{false};
    bool stop_requested_{false};
    bool have_status_{false};
    Status last_status_{};
    std::chrono::steady_clock::time_point last_poll_{};
    std::chrono::steady_clock::time_point last_log_{};
    DriverSample cached_sample_{};
    bool cached_sample_valid_{false};
    std::chrono::steady_clock::time_point last_heartbeat_{};
    std::chrono::steady_clock::time_point target_changed_at_{};
    std::string last_error_;
};

} // namespace yadro
