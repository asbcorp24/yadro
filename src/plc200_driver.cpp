#include "plc200_driver.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <ctime>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace yadro {
namespace {
#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
NativeSocket native(std::intptr_t value) { return static_cast<NativeSocket>(value); }
std::intptr_t stored(NativeSocket value) { return static_cast<std::intptr_t>(value); }
void close_native(NativeSocket value) { closesocket(value); }
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
NativeSocket native(std::intptr_t value) { return static_cast<int>(value); }
std::intptr_t stored(NativeSocket value) { return value; }
void close_native(NativeSocket value) { ::close(value); }
#endif

void put_u16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value & 0xff));
}
std::uint16_t get_u16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((static_cast<unsigned>(p[0]) << 8) | p[1]);
}
int signed_word(std::uint16_t value) {
    return value & 0x8000 ? static_cast<int>(value) - 0x10000 : static_cast<int>(value);
}
void log_event(const std::string& message) {
    try {
        std::ofstream out("events.log", std::ios::app);
        const auto now = std::chrono::system_clock::now();
        const auto t = std::chrono::system_clock::to_time_t(now);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        out << std::put_time(&tm, "%Y-%m-%d %H:%M:%S") << " PLC200 " << message << '\n';
    } catch (...) {}
}
CommandResult ok(std::string message = {}) { return {true, std::move(message)}; }
CommandResult fail(std::string message) { return {false, std::move(message)}; }
} // namespace

Plc200Driver::Plc200Driver(std::string host, int port, double rpm_per_kmh)
    : host_(std::move(host)), port_(port), rpm_per_kmh_(rpm_per_kmh) {
    if (host_.empty() || port_ < 1 || port_ > 65535)
        throw std::invalid_argument("Некорректный адрес PLC200");
    if (!std::isfinite(rpm_per_kmh_) || rpm_per_kmh_ <= 0.0)
        throw std::invalid_argument("Для PLC200 требуется калибровка --plc-rpm-per-kmh > 0");
}

Plc200Driver::~Plc200Driver() { close_socket(); }

void Plc200Driver::configure(const Limits& limits) { limits_ = limits; }

bool Plc200Driver::connect_socket() {
    if (socket_ != -1) return true;
#ifdef _WIN32
    static const bool winsock_ready = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    if (!winsock_ready) throw std::runtime_error("Не удалось инициализировать Winsock");
#endif
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    const auto service = std::to_string(port_);
    const int lookup = getaddrinfo(host_.c_str(), service.c_str(), &hints, &addresses);
    if (lookup != 0) throw std::runtime_error("Не удалось разрешить адрес PLC200: " + host_);
    NativeSocket connected = kInvalidSocket;
    for (auto* address = addresses; address; address = address->ai_next) {
        NativeSocket candidate = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (candidate == kInvalidSocket) continue;
#ifdef _WIN32
        DWORD timeout = 1200;
        setsockopt(candidate, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        setsockopt(candidate, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
        timeval timeout{1, 200000};
        setsockopt(candidate, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(candidate, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#endif
        if (::connect(candidate, address->ai_addr, static_cast<int>(address->ai_addrlen)) == 0) {
            connected = candidate;
            break;
        }
        close_native(candidate);
    }
    freeaddrinfo(addresses);
    if (connected == kInvalidSocket) throw std::runtime_error("Нет соединения с PLC200 " + host_ + ":" + service);
    socket_ = stored(connected);
    log_event("Connected host=" + host_ + " port=" + service);
    return true;
}

void Plc200Driver::close_socket() noexcept {
    if (socket_ != -1) {
        close_native(native(socket_));
        socket_ = -1;
    }
}

std::vector<std::uint8_t> Plc200Driver::exchange(
    std::uint8_t function, const std::vector<std::uint8_t>& data) {
    connect_socket();
    const auto tx = ++transaction_;
    std::vector<std::uint8_t> request;
    request.reserve(8 + data.size());
    put_u16(request, tx);
    put_u16(request, 0);
    put_u16(request, static_cast<std::uint16_t>(data.size() + 2));
    request.push_back(0xff); // Unit ID used by the existing PLC200 panel.
    request.push_back(function);
    request.insert(request.end(), data.begin(), data.end());

    auto send_all = [&](const std::uint8_t* bytes, std::size_t size) {
        std::size_t sent = 0;
        while (sent < size) {
#ifdef _WIN32
            const int n = ::send(native(socket_), reinterpret_cast<const char*>(bytes + sent),
                                 static_cast<int>(size - sent), 0);
#else
            const auto n = ::send(native(socket_), bytes + sent, size - sent, 0);
#endif
            if (n <= 0) throw std::runtime_error("Ошибка отправки Modbus TCP");
            sent += static_cast<std::size_t>(n);
        }
    };
    auto receive_exact = [&](std::uint8_t* bytes, std::size_t size) {
        std::size_t received = 0;
        while (received < size) {
#ifdef _WIN32
            const int n = ::recv(native(socket_), reinterpret_cast<char*>(bytes + received),
                                 static_cast<int>(size - received), 0);
#else
            const auto n = ::recv(native(socket_), bytes + received, size - received, 0);
#endif
            if (n <= 0) throw std::runtime_error("ПЛК200 закрыл Modbus TCP соединение или истёк тайм-аут");
            received += static_cast<std::size_t>(n);
        }
    };

    try {
        send_all(request.data(), request.size());
        std::array<std::uint8_t, 7> header{};
        receive_exact(header.data(), header.size());
        const auto response_tx = get_u16(header.data());
        const auto protocol = get_u16(header.data() + 2);
        const auto length = get_u16(header.data() + 4);
        if (response_tx != tx || protocol != 0 || header[6] != 0xff || length < 2 || length > 254)
            throw std::runtime_error("Некорректный заголовок ответа Modbus TCP");
        std::vector<std::uint8_t> pdu(length - 1);
        receive_exact(pdu.data(), pdu.size());
        if (pdu.empty()) throw std::runtime_error("Пустой ответ Modbus TCP");
        if (pdu[0] == static_cast<std::uint8_t>(function | 0x80) && pdu.size() == 2)
            throw std::runtime_error("Исключение Modbus PLC200: " + std::to_string(pdu[1]));
        if (pdu[0] != function) throw std::runtime_error("Неожиданный код функции Modbus TCP");
        return {pdu.begin() + 1, pdu.end()};
    } catch (...) {
        close_socket();
        throw;
    }
}

std::vector<std::uint16_t> Plc200Driver::read_input_registers(
    std::uint16_t address, std::uint16_t count) {
    std::vector<std::uint8_t> data;
    put_u16(data, address);
    put_u16(data, count);
    const auto response = exchange(4, data);
    if (response.size() != 1 + 2 * count || response[0] != 2 * count)
        throw std::runtime_error("PLC200 вернул неверную длину телеметрии");
    std::vector<std::uint16_t> values;
    values.reserve(count);
    for (std::size_t i = 0; i < count; ++i) values.push_back(get_u16(response.data() + 1 + 2 * i));
    return values;
}

Plc200Driver::Status Plc200Driver::read_status() {
    auto words = read_input_registers(0, 11);
    if (words[0] != 0xd052 || (words[1] != 1 && words[1] != 2))
        throw std::runtime_error("На PLC200 установлена несовместимая программа Modbus");
    const int flags = words[10];
    int expected = 11;
    if (flags & 0x80) expected = 20;
    else if (flags & 0x40) expected = 16;
    else if (flags & 0x20) expected = 12;
    if (expected != 11) words = read_input_registers(0, static_cast<std::uint16_t>(expected));
    Status s;
    s.protocol = words[1]; s.phase = words[2]; s.sequence = words[3]; s.result = words[4];
    s.frequency_raw = signed_word(words[5]); s.rpm = words[6]; s.current_a = words[7] / 10.0;
    s.fault = words[8]; s.setpoint_raw = words[9]; s.flags = words[10];
    if (words.size() > 11 && words[11] != 0x7fff) {
        s.temperature_valid = true;
        s.temperature_c = signed_word(words[11]) / 10.0;
    }
    if (words.size() >= 16) {
        s.fan_on_tenths = signed_word(words[14]);
        s.fan_off_tenths = signed_word(words[15]);
    }
    if (words.size() >= 20) {
        s.stop_tenths = signed_word(words[18]);
        s.temperature_reason = words[19];
    }
    if (s.phase > 12) throw std::runtime_error("Неизвестная фаза автомата PLC200: " + std::to_string(s.phase));
    const auto now = std::chrono::steady_clock::now();
    if (!have_status_ || s.flags != last_status_.flags || s.phase != last_status_.phase ||
        s.sequence != last_status_.sequence || s.result != last_status_.result ||
        now - last_log_ >= std::chrono::seconds(1)) {
        std::ostringstream line;
        line << "Telemetry protocol=" << s.protocol << " phase=" << s.phase
             << " sequence=" << s.sequence << " result=" << s.result
             << " frequency_hz=" << s.frequency_raw / 100.0 << " speed_rpm=" << s.rpm
             << " current_a=" << s.current_a << " fault=" << s.fault
             << " setpoint_hz=" << s.setpoint_raw / 100.0
             << " rtu_fresh=" << bool(s.flags & 2) << " heartbeat_ok=" << bool(s.flags & 4)
             << " flags=0x" << std::hex << s.flags;
        log_event(line.str());
        last_log_ = now;
    }
    return s;
}

void Plc200Driver::write_single_register(std::uint16_t address, std::uint16_t value) {
    std::vector<std::uint8_t> data;
    put_u16(data, address); put_u16(data, value);
    const auto response = exchange(6, data);
    if (response != data) throw std::runtime_error("PLC200 не подтвердил heartbeat");
}

void Plc200Driver::write_command(std::uint16_t operation, std::uint16_t frequency_raw,
                                 std::uint16_t sequence, bool reverse) {
    cached_sample_valid_ = false;
    log_event("Command operation=" + std::to_string(operation) +
              " sequence=" + std::to_string(sequence) + " frequency_raw=" +
              std::to_string(frequency_raw) + " reverse=" + std::to_string(reverse));
    const std::array<std::uint16_t, 5> words{
        operation, frequency_raw, static_cast<std::uint16_t>((operation == 1 || operation == 4) && reverse), sequence, static_cast<std::uint16_t>(sequence ^ 0xffff)};
    std::vector<std::uint8_t> data;
    put_u16(data, 0); put_u16(data, 5); data.push_back(10);
    for (const auto word : words) put_u16(data, word);
    const auto response = exchange(16, data);
    if (response.size() != 4 || get_u16(response.data()) != 0 || get_u16(response.data() + 2) != 5)
        throw std::runtime_error("PLC200 не подтвердил запись команды");
}

void Plc200Driver::write_heartbeat() {
    heartbeat_ = static_cast<std::uint16_t>(heartbeat_ % 65535 + 1);
    write_single_register(5, heartbeat_);
    last_heartbeat_ = std::chrono::steady_clock::now();
}

int Plc200Driver::next_sequence(int sequence) { return sequence % 65535 + 1; }

int Plc200Driver::frequency_word_from_rpm(double rpm) {
    // Preserve the exact conversion used by drive_panel.py.
    return static_cast<int>((rpm * 10.0 + 1.0) / 3.0);
}

std::string Plc200Driver::result_message(int result) {
    switch (result) {
        case 2: return "ПЛК отклонил пуск: проверьте разрешение, связь и нулевую скорость";
        case 3: return "ПЛК отклонил команду или параметры";
        case 4: return "Потеряна связь с пультом или снята блокировка; ПЛК запросил останов";
        case 5: return "Истекло время подготовки привода; ПЛК запросил останов";
        case 6: return "Частотник не подтвердил команду или останов";
        case 7: return "Частотник не подтвердил новую уставку";
        case 8: return "Останов по температуре Pt100";
        case 9: return "Останов из-за потери достоверных показаний Pt100";
        case 10: return "Реверс отменён: направление не подтверждено";
        default: return {};
    }
}

CommandResult Plc200Driver::set_speed(double kmh) {
    if (!std::isfinite(kmh) || kmh < 0.0 || kmh > limits_.max_speed_kmh)
        return fail("Скорость вне заданных ограничений");
    const double rpm = kmh * rpm_per_kmh_;
    if (rpm > 1500.0) return fail("Расчётная скорость двигателя превышает 1500 об/мин");
    target_frequency_raw_ = kmh <= 0.0 ? 0 : frequency_word_from_rpm(rpm);
    target_changed_at_ = std::chrono::steady_clock::now();
    return ok();
}

CommandResult Plc200Driver::set_incline(double percent) {
    if (std::abs(percent) < 0.001) return ok();
    return fail("PLC200 protocol v2 from the supplied panel has no incline command; incline remains disabled");
}

CommandResult Plc200Driver::set_direction(Direction direction) {
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    cached_sample_valid_ = false;
    try {
        const auto status = read_status();
        if (status.phase == 7) {
            if (!own_run_ || stop_requested_ || reversal_pending_ || status.sequence != last_command_sequence_ ||
                status.protocol != 2 || status.fault != 0 || (status.flags & 0x0b) != 0x0b ||
                (status.flags & 0xb00) != 0xb00 || (status.flags & 0x400))
                return fail("Реверс недоступен: дождитесь подтверждения привода");
            if (bool(status.flags & 0x1000) == (direction != Direction::Forward)) return ok();
            last_command_sequence_ = next_sequence(status.sequence);
            reversal_pending_ = true;
            reversal_acknowledged_ = false;
            reversal_direction_ = direction;
            reversal_started_ = std::chrono::steady_clock::now();
            write_command(4, 0, static_cast<std::uint16_t>(last_command_sequence_), direction != Direction::Forward);
            return ok("Запрошен реверс под управлением PLC200");
        }
        if (status.phase != 0 || (status.flags & 2) == 0 || status.rpm != 0 || status.frequency_raw != 0)
            return fail("Для смены направления остановите полотно и дождитесь достоверных нулевых оборотов");
        if (direction != Direction::Forward && (status.protocol != 2 || !(status.flags & 0x100)))
            return fail("PLC200 не подтвердил поддержку обратного движения");
        selected_direction_ = direction;
        return ok();
    } catch (const std::exception& e) {
        if (reversal_pending_) { own_run_ = false; reversal_pending_ = false; }
        return fail(e.what());
    }
}

CommandResult Plc200Driver::start() {
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    try {
        auto status = read_status();
        // Refresh the PC heartbeat before waiting for drive feedback.
        // Never issue START while feedback is stale or the PLC is not idle.
        if (status.protocol == 2 && status.phase == 0 && status.fault == 0 &&
            (status.flags & 0x09) == 0x09 && status.rpm == 0 && status.frequency_raw == 0) {
            write_heartbeat();
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            status = read_status();
        }
        // Allow transient stale feedback to recover, without bypassing PLC interlocks.
        const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (status.protocol == 2 && status.phase == 0 && status.fault == 0 &&
               status.frequency_raw == 0 && status.rpm == 0 &&
               (status.flags & 0x09) == 0x09 && !(status.flags & 2) &&
               std::chrono::steady_clock::now() < ready_deadline) {
            if (std::chrono::steady_clock::now() - last_heartbeat_ >= std::chrono::milliseconds(300))
                write_heartbeat();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            status = read_status();
        }
        if (status.phase != 0 || status.protocol != 2 || (status.flags & 0x0b) != 0x0b ||
            status.fault != 0 || status.frequency_raw != 0 || status.rpm != 0) {
            return fail("PLC200 не готов: протокол=" + std::to_string(status.protocol) +
                        ", фаза=" + std::to_string(status.phase) +
                        ", флаги=" + std::to_string(status.flags) +
                        ", свежесть=" + std::to_string(bool(status.flags & 2)) +
                        ", авария=" + std::to_string(status.fault) +
                        ", обороты=" + std::to_string(status.rpm) +
                        ", частота (0.01 Гц)=" + std::to_string(status.frequency_raw));
        }
        if (target_frequency_raw_ < 1 || target_frequency_raw_ > 5000)
            return fail("Уставка пуска вне диапазона 1..5000 (0.01 Гц)");
        const bool reverse = selected_direction_ != Direction::Forward;
        if (reverse && !(status.flags & 0x100))
            return fail("PLC200 не поддерживает обратное движение");
        write_heartbeat();
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        last_command_sequence_ = next_sequence(status.sequence);
        write_command(1, static_cast<std::uint16_t>(target_frequency_raw_),
                      static_cast<std::uint16_t>(last_command_sequence_), reverse);
        own_run_ = true;
        reversal_pending_ = false;
        stop_requested_ = false;

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto current = read_status();
            last_status_ = current; have_status_ = true;
            if (current.phase == 7 && current.sequence == last_command_sequence_ &&
                (current.flags & 2) && (!(status.flags & 0x100) ||
                 ((current.flags & 0x800) && bool(current.flags & 0x1000) == reverse))) {
                last_heartbeat_ = std::chrono::steady_clock::now();
                return ok("ПЛК подтвердил пуск, привод в состоянии RUN");
            }
            if (current.phase == 10 || current.result == 2 || current.result == 3) {
                own_run_ = false;
                return fail(result_message(current.result).empty()
                    ? "PLC200 отклонил пуск" : result_message(current.result));
            }
            if (std::chrono::steady_clock::now() - last_heartbeat_ > std::chrono::milliseconds(300))
                write_heartbeat();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        try {
            const auto latest = read_status();
            last_command_sequence_ = next_sequence(latest.sequence);
            write_command(2, 0, static_cast<std::uint16_t>(last_command_sequence_));
        } catch (...) {
            // PLC heartbeat timeout and the hardwired stop circuit remain the
            // independent fallback if the command channel is no longer usable.
        }
        own_run_ = false;
        return fail("PLC200 не подтвердил запуск за 8 секунд; отправлен STOP, проверьте аппаратный останов");
    } catch (const std::exception& e) {
        own_run_ = false;
        last_error_ = e.what();
        return fail(last_error_);
    }
}

CommandResult Plc200Driver::stop() {
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    reversal_pending_ = false;
    try {
        const auto status = read_status();
        if (status.phase == 0 && status.frequency_raw == 0 && status.rpm == 0) {
            own_run_ = false; stop_requested_ = false;
            return ok("Полотно уже остановлено");
        }
        last_command_sequence_ = next_sequence(status.sequence);
        write_command(2, 0, static_cast<std::uint16_t>(last_command_sequence_));
        stop_requested_ = true;
        return ok("Команда STOP подтверждена Modbus; ожидается останов частотника");
    } catch (const std::exception& e) {
        own_run_ = false; // Stop refreshing PLC heartbeat; its watchdog is the fallback.
        last_error_ = e.what();
        return fail("Не удалось передать STOP в PLC200: " + last_error_ +
                    ". При движении используйте аппаратный останов.");
    }
}

CommandResult Plc200Driver::emergency_stop() {
    const auto stop_result = stop();
    if (!stop_result.ok) return stop_result;
    return ok("Передан штатный STOP. Это не E-STOP: при опасности нажмите физическую кнопку E-STOP.");
}

CommandResult Plc200Driver::reset_emergency() {
    return fail("Сброс аппаратного аварийного останова выполняется на оборудовании после проверки причины");
}

CommandResult Plc200Driver::write_temperature_settings(
    std::uint16_t address, const std::vector<int>& values, std::uint16_t ack_index,
    const std::vector<int>& expected, const std::string& label) {
    try {
        auto initial = read_input_registers(0, 11);
        if (initial[0] != 0xd052 || initial[1] != 2)
            return fail("Для настройки температуры требуется PLC200 protocol v2");
        const int flags = initial[10];
        if ((address == 6 && !(flags & 0x40)) || (address == 10 && !(flags & 0x80)))
            return fail("Эта настройка не поддерживается текущей программой ПЛК. Обновите проект PLC200.");
        initial = read_input_registers(0, static_cast<std::uint16_t>((flags & 0x80) ? 20 : 16));
        if (initial[2] != 0 || initial[5] != 0 || initial[6] != 0)
            return fail("Температурные уставки разрешено менять только при полностью остановленном полотне");

        const auto sequence = static_cast<std::uint16_t>(next_sequence(initial[ack_index]));
        std::vector<std::uint8_t> data;
        put_u16(data, address);
        put_u16(data, static_cast<std::uint16_t>(values.size() + 2));
        data.push_back(static_cast<std::uint8_t>((values.size() + 2) * 2));
        for (const int value : values) put_u16(data, static_cast<std::uint16_t>(value));
        put_u16(data, sequence);
        put_u16(data, static_cast<std::uint16_t>(sequence ^ 0xffff));
        const auto response = exchange(16, data);
        if (response.size() != 4 || get_u16(response.data()) != address ||
            get_u16(response.data() + 2) != values.size() + 2)
            return fail("ПЛК не подтвердил запись " + label);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto current = read_input_registers(0, static_cast<std::uint16_t>((flags & 0x80) ? 20 : 16));
            if (current[ack_index] == sequence) {
                const bool accepted = current[ack_index + 1] == 1 &&
                    std::equal(expected.begin(), expected.end(),
                        current.begin() + (address == 6 ? 14 : 18),
                        [](int a, std::uint16_t b) { return a == signed_word(b); });
                return accepted ? ok(label + ": сохранено и подтверждено ПЛК")
                                : fail(label + ": ПЛК отклонил уставку");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return fail(label + ": ПЛК не подтвердил сохранение за 2 секунды");
    } catch (const std::exception& e) {
        close_socket();
        last_error_ = e.what();
        return fail(label + ": " + last_error_);
    }
}

CommandResult Plc200Driver::set_fan_thresholds(double on_c, double off_c) {
    if (!std::isfinite(on_c) || !std::isfinite(off_c) ||
        off_c >= on_c || off_c < -200.0 || on_c > 850.0)
        return fail("Порог выключения должен быть ниже порога включения; допустимо от −200 до 850 °C");
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    const int on = static_cast<int>(std::lround(on_c * 10.0));
    const int off = static_cast<int>(std::lround(off_c * 10.0));
    return write_temperature_settings(6, {on, off}, 12, {on, off}, "Уставки вентилятора");
}

CommandResult Plc200Driver::set_temperature_stop(double limit_c) {
    if (!std::isfinite(limit_c) || limit_c < -200.0 || limit_c > 850.0)
        return fail("Порог останова должен быть от −200 до 850 °C");
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    const int limit = static_cast<int>(std::lround(limit_c * 10.0));
    return write_temperature_settings(10, {limit}, 16, {limit}, "Температурный останов");
}

DriverSample Plc200Driver::sample(double) {
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    const auto poll_now = std::chrono::steady_clock::now();
    if (cached_sample_valid_ && poll_now - last_poll_ < std::chrono::milliseconds(180))
        return cached_sample_;
    last_poll_ = poll_now;
    DriverSample sample;
    sample.direction = selected_direction_;
    sample.incline_percent = 0.0;
    sample.driver_name = "plc200";
    try {
        const auto status = read_status();
        last_status_ = status; have_status_ = true; last_error_.clear();
        sample.connected = true;
        if (status.phase != 0 && (status.flags & 0x802) == 0x802)
            sample.direction = (status.flags & 0x1000) ? Direction::Reverse : Direction::Forward;
        sample.ready = status.phase == 0 && status.protocol == 2 && (status.flags & 0x0b) == 0x0b &&
                       status.fault == 0 && status.frequency_raw == 0 && status.rpm == 0;
        sample.output_frequency_hz = status.frequency_raw / 100.0;
        sample.actual_motor_rpm = status.rpm;
        sample.current_a = status.current_a;
        sample.temperature_valid = status.temperature_valid;
        sample.temperature_c = status.temperature_c;
        sample.drive_fault_raw = status.fault;
        sample.plc_phase = status.phase;
        sample.plc_result = status.result;
        sample.drive_setpoint_rpm = status.setpoint_raw * 0.3;
        sample.status_flags = status.flags;
        sample.fan_settings_available = (status.flags & 0x40) != 0;
        if (sample.fan_settings_available) {
            sample.fan_thresholds_valid = status.fan_on_tenths >= -2000 && status.fan_on_tenths <= 8500 &&
                                          status.fan_off_tenths >= -2000 && status.fan_off_tenths <= 8500;
            if (sample.fan_thresholds_valid) {
                sample.fan_on_c = status.fan_on_tenths / 10.0;
                sample.fan_off_c = status.fan_off_tenths / 10.0;
            }
        }
        sample.temperature_stop_available = (status.flags & 0x80) != 0;
        if (sample.temperature_stop_available) {
            sample.temperature_stop_valid = status.stop_tenths >= -2000 && status.stop_tenths <= 8500;
            if (sample.temperature_stop_valid) sample.temperature_stop_c = status.stop_tenths / 10.0;
        }

        const double rpm = static_cast<double>(status.rpm);
        sample.speed_kmh = rpm / rpm_per_kmh_;
        if (status.fault != 0 || status.phase == 10) {
            sample.state = MachineState::Fault;
            sample.fault = status.fault != 0
                ? "Авария частотника, код " + std::to_string(status.fault)
                : (result_message(status.result).empty()
                    ? "PLC200 находится в аварийном состоянии"
                    : result_message(status.result));
        } else if (status.phase == 7) {
            sample.state = MachineState::Running;
        } else if (status.phase == 8 || status.phase == 9) {
            sample.state = MachineState::Stopping;
        } else if (status.phase == 0) {
            sample.state = MachineState::Stopped;
            if (status.result >= 2 && status.result <= 10)
                sample.fault = result_message(status.result);
            stop_requested_ = false;
            own_run_ = false;
        } else {
            sample.state = MachineState::Stopping;
        }

        if (reversal_pending_) {
            const auto elapsed = std::chrono::steady_clock::now() - reversal_started_;
            if (status.sequence == last_command_sequence_) reversal_acknowledged_ = true;
            if (reversal_acknowledged_ && status.phase == 7 && !(status.flags & 0x400) &&
                (status.flags & 0x802) == 0x802 &&
                bool(status.flags & 0x1000) == (reversal_direction_ != Direction::Forward)) {
                selected_direction_ = reversal_direction_;
                reversal_pending_ = false;
            } else if (status.phase == 0 || status.phase == 10 || status.fault != 0 ||
                       (status.flags & 0x0b) != 0x0b ||
                       (reversal_acknowledged_ && status.result >= 2) ||
                       (!reversal_acknowledged_ && elapsed >= std::chrono::seconds(2)) ||
                       elapsed >= std::chrono::seconds(30)) {
                last_command_sequence_ = next_sequence(last_command_sequence_);
                write_command(2, 0, static_cast<std::uint16_t>(last_command_sequence_));
                reversal_pending_ = false;
                stop_requested_ = true;
                own_run_ = false;
                sample.state = MachineState::Fault;
                sample.fault = "Реверс не подтверждён; запрошен STOP";
            }
        }
        if (own_run_ && status.phase != 0 && status.phase != 10 &&
            std::chrono::steady_clock::now() - last_heartbeat_ >= std::chrono::milliseconds(300)) {
            write_heartbeat();
        }

        if (own_run_ && !stop_requested_ && !reversal_pending_ && !(status.flags & 0x400) && status.phase == 7 &&
            status.sequence == last_command_sequence_ &&
            std::chrono::steady_clock::now() - target_changed_at_ >= std::chrono::milliseconds(250)) {
            if (target_frequency_raw_ == 0) {
                last_command_sequence_ = next_sequence(status.sequence);
                write_command(2, 0, static_cast<std::uint16_t>(last_command_sequence_));
                stop_requested_ = true;
            } else if (target_frequency_raw_ != status.setpoint_raw) {
                last_command_sequence_ = next_sequence(status.sequence);
                write_command(3, static_cast<std::uint16_t>(target_frequency_raw_),
                              static_cast<std::uint16_t>(last_command_sequence_));
            }
        }
    } catch (const std::exception& e) {
        close_socket();
        own_run_ = false;
        reversal_pending_ = false;
        last_error_ = e.what();
        sample.state = MachineState::Fault;
        sample.connected = false;
        sample.ready = false;
        sample.fault = last_error_ + ". При движении используйте аппаратный останов.";
        if (have_status_) {
            sample.speed_kmh = static_cast<double>(last_status_.rpm) / rpm_per_kmh_;
            sample.actual_motor_rpm = last_status_.rpm;
            sample.output_frequency_hz = last_status_.frequency_raw / 100.0;
            sample.current_a = last_status_.current_a;
            sample.drive_fault_raw = last_status_.fault;
        }
    }
    cached_sample_ = sample;
    cached_sample_valid_ = true;
    if (!sample.connected) log_event("Error: " + sample.fault);
    return sample;
}

} // namespace yadro
