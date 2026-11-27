#pragma once

#include "ElegooCC2PrinterAgent.hpp"
#include "ElegooCC2Status.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

namespace Slic3r {
struct ElegooCC2Timings
{
    std::chrono::milliseconds tick{250}, app_ping{10000}, pong_timeout{65000}, heartbeat{10000}, rpc_default{10000}, rpc_start{60000},
        reconnect_min{2000}, reconnect_max{60000};
    std::chrono::seconds keepalive{30};
};

class ElegooCC2Session : public std::enable_shared_from_this<ElegooCC2Session>
{
public:
    struct Callbacks
    {
        // Invoked on the session thread. Use the generation again when delivering a queued GUI callback.
        std::function<void(std::uint64_t, nlohmann::json)> on_status;
        std::function<void(std::uint64_t, bool, std::string)> on_connect;
        std::function<void(std::uint64_t, nlohmann::json)> on_canvas;
    };

    struct PrinterError : std::runtime_error
    {
        explicit PrinterError(int code) : std::runtime_error("The printer refused the request"), error_code(code) {}
        int error_code;
    };

    static std::shared_ptr<ElegooCC2Session> start(
        ElegooCC2PrinterAgent::Target target, std::string mqtt_port, std::string client_id, Callbacks cb, ElegooCC2Timings t = {});
    ~ElegooCC2Session();
    // Invalidate the generation and fail pending calls before joining the worker. Call from outside its callbacks.
    void shutdown();
    // Zero until full status arrives and the initial CANVAS and storage reads settle, and after the connection expires.
    std::uint64_t generation() const;
    std::string sn() const;
    bool ready() const;
    std::optional<ElegooCC2PrinterAgent::SystemInfo> system_info() const;
    // Returns the matching reply's result. A device refusal carries its code in PrinterError.
    // Malformed replies, timeout and disconnect fail the future with std::runtime_error.
    std::future<nlohmann::json> rpc(int method, nlohmann::json params, std::chrono::milliseconds timeout);
    ElegooCC2Status status_snapshot() const;

private:
    struct State;
    ElegooCC2Session() = default;
    std::shared_ptr<State> m_state;
    std::thread m_thread;
    std::once_flag m_join;
};
} // namespace Slic3r
