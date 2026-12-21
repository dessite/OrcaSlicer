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
    // A resume can reheat a cold nozzle for minutes. Allow ten minutes from dispatch, even if the printer
    // stays in the same transition indefinitely and continues to answer pings.
    std::chrono::milliseconds job_command_limit{600000};
    // After "too many clients": the printer frees a registration about a minute after its client's last request.
    std::chrono::milliseconds too_many_clients_retry{30000};
    // A print start polls the full status while the printer still files the upload (status 11), and again when the
    // answer to the start is lost. Both limits are estimates until they are measured on the printer.
    std::chrono::milliseconds file_sending_poll{500}, file_sending_limit{120000}, outcome_poll{500}, outcome_limit{30000};
};

class ElegooCC2Session
{
public:
    struct Callbacks
    {
        // Invoked on the session thread. Use the generation again when delivering a queued GUI callback.
        std::function<void(std::uint64_t, nlohmann::json)> on_status;
        // A failure with a reason ends the session, except "too_many_clients", which retries after too_many_clients_retry.
        std::function<void(std::uint64_t, bool, std::string)> on_connect;
        std::function<void(std::uint64_t, nlohmann::json)> on_canvas;
        // The answer to the latest read of the external spool (1061), the session's own or a caller's, null for one that
        // failed. An answer that comes after a later read's is not handed over.
        std::function<void(std::uint64_t, nlohmann::json)> on_spool;
    };

    struct PrinterError : std::runtime_error
    {
        explicit PrinterError(int code) : std::runtime_error("The printer refused the request"), error_code(code) {}
        int error_code;
    };
    // The answer is not a reply to the request: no integer error code or another method.
    struct BadReply : std::runtime_error
    {
        BadReply() : std::runtime_error("Invalid printer response") {}
    };
    struct Timeout : std::runtime_error
    {
        Timeout() : std::runtime_error("Printer request timed out") {}
    };
    // Nothing was sent: there was no live connection to queue the request on.
    struct NotSent : std::runtime_error
    {
        NotSent() : std::runtime_error("Printer disconnected") {}
    };
    // Nothing was sent: the deadline passed before the request was queued.
    struct Expired : Timeout
    {};
    // The guard failed before dispatch, the job changed while awaiting the answer, or a pause or resume
    // began and then returned to its starting state.
    struct Stale : std::runtime_error
    {
        Stale() : std::runtime_error("The printer or its job changed") {}
    };
    struct SlotsChanged : Stale {};

    // What must still hold when a request is queued: the generation, the printer's current job, confirmed and running
    // (preparing, printing or paused; for a resume paused only), and the deadline for sending the request.
    // Except for a start, the session first reads a full status (1002) within that deadline, and queues the request
    // only if the answer by itself shows the printer printing that job too.
    struct Guard
    {
        std::uint64_t generation = 0;
        std::string job_uuid;
        std::chrono::steady_clock::time_point deadline{};
        // A print start: an idle printer reports no job, so the job must equal job_uuid even when both are empty, and the
        // printer must also allow a start.
        bool start = false;
        // Evaluated synchronously under the session mutex before queuing a start: whether the slots are still those
        // the start was planned for.
        std::function<bool(const ElegooCC2Status&)> slots_unchanged{};
    };

    static std::shared_ptr<ElegooCC2Session> start(
        ElegooCC2PrinterAgent::Target target, std::string mqtt_port, std::string client_id, Callbacks cb, ElegooCC2Timings t = {},
        std::string confirmed_sn = {});
    ~ElegooCC2Session();
    // Invalidate the generation and fail pending calls before joining the worker. Call from outside its callbacks.
    void shutdown();
    // Zero until full status arrives and the initial CANVAS and storage reads settle, and after the connection expires.
    std::uint64_t generation() const;
    std::string sn() const;
    // The last registered printer, retained during reconnect until /system/info identifies a different printer.
    std::string confirmed_sn() const;
    bool ready() const;
    std::optional<ElegooCC2PrinterAgent::SystemInfo> system_info() const;
    // Returns the matching reply's result. A device refusal fails the future with PrinterError, a malformed reply with
    // BadReply, no answer before the deadline with Timeout, a guard whose job or generation no longer holds with Stale,
    // and shutdown or disconnect with a plain std::runtime_error. A guarded call is also Stale while the session repairs a
    // gap in the deltas, and a start fails with SlotsChanged while it reads the CANVAS after one. With a guard its
    // deadline replaces the timeout. A sent pause, resume or stop may wait longer during its transition and
    // succeed on its target status before the answer. A CANVAS answer (2005) has the CANVAS info of later deltas merged in.
    // A full status (1002) or CANVAS answer that may be older than what the session knows is read again before the
    // deadline, so an answer returned is one status_snapshot() has taken. A
    // request that was never handed to the connection fails with Stale, Expired (a Timeout) or NotSent (a
    // std::runtime_error). Only a pause, resume or stop can also be Stale after dispatch. The connection writes no
    // request whose deadline has passed, so one that timed out behind a stalled write is not sent later. A read of the
    // external spool (1061) returns the answer to the latest read answered by then, null for one that failed.
    std::future<nlohmann::json> rpc(int method,
                                    nlohmann::json params,
                                    std::chrono::milliseconds timeout,
                                    std::optional<Guard> guard = std::nullopt);
    ElegooCC2Status status_snapshot() const;
    // The answer to the latest read of the external spool (1061) answered on this connection; null for none or a failure.
    nlohmann::json external_spool() const;
    // A caller's read of the external spool: its number (0 when it was not sent) and its answer, as rpc gives it.
    struct SpoolRead
    {
        std::uint64_t read = 0;
        std::future<nlohmann::json> answer;
    };
    SpoolRead read_external_spool(std::chrono::milliseconds timeout);
    // external_spool() once the caller's read is over: a read still unanswered ends now as one that failed, unless a
    // later read was answered, and its answer then changes nothing. A read that was not sent gives no data. A read sent
    // before the CANVAS or the external device last changed gives no answer of its own. canvas_result, when given,
    // receives the merged CANVAS state (status_snapshot().canvas_result()) at the same moment.
    nlohmann::json settle_external_spool(std::uint64_t read, nlohmann::json* canvas_result = nullptr);
    // The status for a decision: nullopt while the session is not ready or repairs a gap in the deltas with a full
    // status, since the model may then miss a change the printer made.
    std::optional<ElegooCC2Status> synced_status() const;

private:
    struct State;
    ElegooCC2Session() = default;
    std::shared_ptr<State> m_state;
    std::thread m_thread;
    std::once_flag m_join;
};
} // namespace Slic3r
