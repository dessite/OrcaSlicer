#include "ElegooCC2Session.hpp"

#include "ElegooCC2PrinterAgent.hpp"
#include "ElegooCC2Status.hpp"
#include "Http.hpp"
#include "MqttWebSocketClient.hpp"

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Slic3r {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using nlohmann::json;
using Agent  = ElegooCC2PrinterAgent;
using Client = MqttWebSocketClient;

template<class T> std::optional<T> integer(const json& object, const char* key)
{
    auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer())
        return std::nullopt;
    if (it->is_number_unsigned()) {
        const auto value = it->get<std::uint64_t>();
        if (value <= static_cast<std::uint64_t>(std::numeric_limits<T>::max()))
            return static_cast<T>(value);
    } else {
        const auto value = it->get<std::int64_t>();
        if (value >= std::numeric_limits<T>::min() && value <= std::numeric_limits<T>::max())
            return static_cast<T>(value);
    }
    return std::nullopt;
}

std::exception_ptr failure(const char* reason) { return std::make_exception_ptr(std::runtime_error(reason)); }
std::exception_ptr timed_out() { return std::make_exception_ptr(ElegooCC2Session::Timeout()); }

struct Events
{
    bool connected = false;
    std::optional<json> canvas;
    std::optional<json> status;
};

// All protocol state belongs to one connection. The session mutex serializes it with RPC callers
// and shutdown. Only the worker drives the transport and delivers callbacks, always outside that mutex.
struct Connection
{
    enum class Purpose { Caller, FullStatus, InitialCanvas, InitialStorage, Canvas, Layers };
    struct Call
    {
        int method;
        Clock::time_point deadline;
        Purpose purpose;
        std::optional<std::promise<json>> promise;
        std::string uuid;
    };

    Connection(Agent::SystemInfo system_info, const std::string& client_id, ElegooCC2Timings t)
        : info(std::move(system_info))
        , root("elegoo/" + info.sn + "/")
        , client_topic(root + client_id + "/")
        , timings(t)
        , transport(Clock::now() + 3s)
    {}

    const Agent::SystemInfo info;
    const std::string root, client_topic;
    const ElegooCC2Timings timings;
    Client transport;
    ElegooCC2Status status;
    std::map<std::uint64_t, Call> calls;
    std::uint64_t next_id  = 0;
    bool closed            = false;
    bool registered        = false;
    bool full_received     = false;
    bool awaiting_full     = false;
    bool announced         = false;
    bool received_pong     = false;
    int initial_reads      = 0;
    bool changing_filament = false;
    std::optional<json> initial_canvas;
    std::string layer_uuid;
    std::string terminal_reason;
    Clock::time_point registration_deadline, last_pong, next_ping, next_heartbeat;

    bool ready() const { return !closed && announced && Clock::now() - last_pong < timings.pong_timeout; }

    void close()
    {
        closed = true;
        transport.stop();
        for (auto& entry : calls)
            if (entry.second.promise)
                entry.second.promise->set_exception(failure("Printer disconnected"));
        calls.clear();
        status.clear();
    }

    Clock::time_point due() const { return Clock::now() + timings.rpc_default; }

    void request(int method,
                 const json& params,
                 Clock::time_point deadline,
                 Purpose purpose,
                 std::optional<std::promise<json>> promise = {},
                 std::string uuid                          = {})
    {
        if (closed) {
            if (promise)
                promise->set_exception(std::make_exception_ptr(ElegooCC2Session::NotSent()));
            return;
        }
        const auto id = ++next_id;
        auto it             = calls.emplace(id, Call{method, deadline, purpose, std::move(promise), std::move(uuid)}).first;
        json message        = {{"id", id}, {"method", method}};
        if (!params.empty())
            message["params"] = params;
        bool queued = false;
        try {
            queued = Clock::now() < deadline && transport.post(client_topic + "api_request", message.dump());
        } catch (const std::exception&) {
            // Serialization errors can contain user-provided strings.
        }
        if (!queued) {
            if (it->second.promise)
                it->second.promise->set_exception(Clock::now() < deadline ? std::make_exception_ptr(ElegooCC2Session::NotSent()) :
                                                                            std::make_exception_ptr(ElegooCC2Session::Expired()));
            calls.erase(it);
            if (purpose != Purpose::Caller)
                close();
        }
    }

    void request_full()
    {
        if (!awaiting_full) {
            awaiting_full = true;
            request(1002, {}, due(), Purpose::FullStatus);
        }
    }

    void status_frame(const json& frame, std::optional<int> delta_id, Events& events)
    {
        if (delta_id) {
            // A delta may overtake the full reply on the other MQTT topic. Leave the counter
            // at the gap so the next delta can detect a change missing from that full status.
            if (!full_received || awaiting_full)
                return;
            if (status.apply_delta(*delta_id, frame) != ElegooCC2Status::Delta::Applied) {
                request_full();
                return;
            }
        } else {
            status.apply_full(frame);
            full_received = true;
        }
        const auto machine = frame.find("machine_status");
        if (machine != frame.end()) {
            if (const auto sub = integer<int>(*machine, "sub_status")) {
                const bool changing = *sub >= 1150 && *sub <= 1166;
                if (changing_filament && !changing)
                    request(2005, {}, due(), Purpose::Canvas);
                changing_filament = changing;
            }
        }

        events.status   = status.push_status();
        const auto uuid = status.job_uuid();
        // A uuid can arrive before its filename. The model only exposes subtask_name once the
        // filename has been reported for this job, even if the merged raw status has an older name.
        const auto filename = events.status->at("print").value("subtask_name", std::string{});
        if (!uuid.empty() && uuid != layer_uuid && !filename.empty()) {
            layer_uuid = uuid;
            request(1046, {{"storage_media", "local"}, {"filename", filename}}, due(), Purpose::Layers, {}, uuid);
        }
    }

    // Apply the response before waking the caller so its snapshot already includes the answer.
    void complete(Call call, const json* result, std::exception_ptr error, Events& events)
    {
        if (call.method == 1002) {
            if (call.purpose == Purpose::FullStatus)
                awaiting_full = false;
            if (!error && result->contains("machine_status") && integer<int>(result->at("machine_status"), "status")) {
                const bool first = !full_received;
                status_frame(*result, {}, events);
                if (first) {
                    initial_reads = 2;
                    request(2005, {}, due(), Purpose::InitialCanvas);
                    request(1048, {{"storage_media", "local"}}, due(), Purpose::InitialStorage);
                }
            } else if (call.purpose == Purpose::FullStatus) {
                close();
            } else if (!error) {
                // The cached status was not refreshed, so the caller's read failed.
                error = std::make_exception_ptr(ElegooCC2Session::BadReply());
            }
        } else if (call.method == 2005) {
            std::optional<int> tray;
            json canvas; // null reports a read that failed: no answer, a refusal or a malformed one
            if (!error) {
                std::vector<Agent::CanvasUnit> units;
                const auto parsed = Agent::parse_canvas_info(*result, units);
                if (parsed == Agent::Error::None || parsed == Agent::Error::NoCanvas) {
                    tray = integer<int>(result->at("canvas_info"), "active_tray_id");
                    if (tray && (*tray < -1 || *tray > 3))
                        tray.reset();
                    canvas = *result;
                }
            }
            // Only the reads the session makes on its own; a caller's read answers through its future.
            if (call.purpose == Purpose::InitialCanvas)
                initial_canvas = canvas;
            else if (call.purpose == Purpose::Canvas)
                events.canvas = std::move(canvas);
            status.set_tray_now(tray);
            if (ready())
                events.status = status.push_status();
        } else if (call.method == 1048) {
            std::optional<std::int64_t> total, used;
            if (!error) {
                const auto internal = result->find("internal");
                if (internal != result->end()) {
                    total = integer<std::int64_t>(*internal, "total_bytes");
                    used  = integer<std::int64_t>(*internal, "used_bytes");
                }
            }
            status.set_storage(total, used);
        } else if (call.purpose == Purpose::Layers && !error) {
            if (auto layers = integer<int>(*result, "layer")) {
                status.set_total_layers(call.uuid, *layers);
                events.status = status.push_status();
            }
        }
        if ((call.purpose == Purpose::InitialCanvas || call.purpose == Purpose::InitialStorage) && --initial_reads == 0) {
            announced        = true;
            events.connected = true;
            events.canvas    = std::move(initial_canvas);
            events.status    = status.push_status();
            next_heartbeat   = Clock::now() + timings.heartbeat;
        }
        if (call.promise) {
            if (error)
                call.promise->set_exception(error);
            else
                call.promise->set_value(*result);
        }
    }

    void response(const json& message, Events& events)
    {
        auto id = integer<std::int64_t>(message, "id");
        if (!id || *id < 0)
            return;
        auto node = calls.extract(static_cast<std::uint64_t>(*id));
        if (node.empty())
            return;
        auto& call        = node.mapped();
        const auto result = message.find("result");
        std::exception_ptr error;
        if (Clock::now() >= call.deadline)
            error = timed_out();
        else if (integer<int>(message, "method") != call.method || result == message.end())
            error = std::make_exception_ptr(ElegooCC2Session::BadReply());
        else if (const auto code = integer<int>(*result, "error_code"); !code)
            error = std::make_exception_ptr(ElegooCC2Session::BadReply());
        else if (*code != 0)
            error = std::make_exception_ptr(ElegooCC2Session::PrinterError(*code));
        complete(std::move(call), result == message.end() ? nullptr : &*result, error, events);
    }

    void message(const std::string& topic, const json& data, Events& events)
    {
        const auto now = Clock::now();
        if (now - last_pong >= timings.pong_timeout)
            return close();
        if (!registered) {
            if (topic != client_topic + "register_response")
                return;
            auto answer = data.find("error");
            if (answer != data.end() && (*answer == "ok" || *answer == "already registered")) {
                registered = true;
                request_full();
            } else {
                if (answer != data.end() && *answer == "too many clients")
                    terminal_reason = "too_many_clients";
                close();
            }
        } else if (topic == client_topic + "api_response") {
            auto type = data.find("type");
            if (type != data.end() && *type == "PONG") {
                last_pong     = now;
                received_pong = true;
            } else {
                response(data, events);
            }
        } else if (topic == root + "api_status") {
            const auto method = integer<int>(data, "method");
            if (method == 6008) {
                BOOST_LOG_TRIVIAL(debug) << "CC2 session received device attributes (6008)";
            } else if (method == 6000) {
                const auto id     = integer<int>(data, "id");
                const auto result = data.find("result");
                if (id && result != data.end() && result->is_object())
                    status_frame(*result, id, events);
            }
        }
    }

    void tick(Events& events)
    {
        const auto now = Clock::now();
        if (now - last_pong >= timings.pong_timeout || (!registered && now >= registration_deadline))
            return close();
        if (registered && now >= next_ping) {
            if (!transport.post(client_topic + "api_request", R"({"type":"PING"})"))
                return close();
            next_ping = now + timings.app_ping;
        }
        for (auto it = calls.begin(); it != calls.end();) {
            if (now < it->second.deadline) {
                ++it;
                continue;
            }
            auto node = calls.extract(it++);
            complete(std::move(node.mapped()), nullptr, timed_out(), events);
            if (closed)
                return;
        }
        if (ready() && now >= next_heartbeat) {
            events.status  = status.push_status();
            next_heartbeat = now + timings.heartbeat;
        }
    }
};
} // namespace

struct ElegooCC2Session::State
{
    const Agent::Target target;
    const std::string mqtt_port, client_id;
    const Callbacks callbacks;
    const ElegooCC2Timings timings;
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic<bool> stopping{false};
    std::shared_ptr<Connection> connection;
    std::uint64_t generation = 0;

    State(Agent::Target t, std::string port, std::string id, Callbacks cb, ElegooCC2Timings times)
        : target(std::move(t)), mqtt_port(std::move(port)), client_id(std::move(id)), callbacks(std::move(cb)), timings(times)
    {}

    void emit(std::uint64_t gen, Events events) const
    {
        if (events.connected && !stopping && callbacks.on_connect)
            callbacks.on_connect(gen, true, "");
        if (events.canvas && !stopping && callbacks.on_canvas)
            callbacks.on_canvas(gen, std::move(*events.canvas));
        if (events.status && !stopping && callbacks.on_status)
            callbacks.on_status(gen, std::move(*events.status));
    }

    Agent::Error identify(Agent::SystemInfo& info)
    {
        const auto authority = target.http_port.empty() ? target.host : target.host + ":" + target.http_port;
        unsigned http_status = 0;
        std::string body;
        Http::get("http://" + authority + "/system/info?X-Token=" + Http::url_encode(target.token))
            .timeout_connect(1)
            .timeout_max(1)
            .size_limit(64 * 1024)
            .on_progress([this](Http::Progress, bool& cancel) { cancel = stopping.load(); })
            .on_complete([&](std::string response, unsigned code) {
                body        = std::move(response);
                http_status = code;
            })
            .on_error([&](std::string response, std::string, unsigned code) {
                body        = std::move(response);
                http_status = code;
            })
            .perform_sync();
        return Agent::parse_system_info(http_status, body, info);
    }

    std::string attempt(std::uint64_t gen, bool& healthy)
    {
        Agent::SystemInfo info;
        const auto result = identify(info);
        if (result == Agent::Error::Unauthorized)
            return "unauthorized";
        if (result == Agent::Error::NotCC2) {
            BOOST_LOG_TRIVIAL(warning) << "CC2 session rejected machine_model";
            return "not_cc2";
        }
        if (result != Agent::Error::None || stopping)
            return {};
        if (info.ota_version.empty()) {
            BOOST_LOG_TRIVIAL(warning) << "CC2 session missing ota_version";
            return "not_cc2";
        }

        auto link = std::make_shared<Connection>(std::move(info), client_id, timings);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping)
                return {};
            connection = link;
            generation = gen;
        }
        std::uint8_t connack = 0;
        auto& transport      = link->transport;
        if (transport.connect(target.host, mqtt_port, client_id, "elegoo", target.token, connack) != Client::Status::Ok || stopping)
            return {};
        if (transport.subscribe({link->root + "api_status", link->client_topic + "register_response",
                                 link->client_topic + "api_response"}) != Client::Status::Ok ||
            stopping)
            return {};
        if (transport.publish(link->root + "api_register", json{{"client_id", client_id}, {"request_id", client_id}}.dump()) !=
            Client::Status::Ok)
            return {};
        // Give the printer its first PONG interval from registration. Later only PONG extends it.
        {
            std::lock_guard<std::mutex> lock(mutex);
            link->last_pong             = Clock::now();
            link->registration_deadline = link->last_pong + timings.rpc_default;
            link->next_ping             = link->last_pong + timings.app_ping;
            link->next_heartbeat        = link->last_pong + timings.heartbeat;
        }
        // run() executes both callbacks inline and drains every handler before it returns.
        auto dispatch = [&](auto apply) {
            Events events;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (stopping || link->closed)
                    return;
                apply(events);
                // Processing a message or expiring several requests in one tick can close the link.
                // Only a live generation whose initial reads have settled may publish its events.
                if (stopping || !link->ready())
                    return;
            }
            emit(gen, std::move(events));
        };
        transport.run(
            [&](const std::string& topic, const std::string& payload) {
                const auto data = json::parse(payload, nullptr, false);
                if (data.is_object())
                    dispatch([&](Events& events) { link->message(topic, data, events); });
            },
            [&] { dispatch([&](Events& events) { link->tick(events); }); }, timings.tick, std::min(timings.keepalive, 30s));
        healthy = link->announced && link->received_pong;
        return link->terminal_reason;
    }

    void run()
    {
        // A new session object and a reconnect both invalidate generation-tagged GUI work.
        static std::atomic<std::uint64_t> next_generation{0};
        auto backoff = timings.reconnect_min;
        while (!stopping) {
            const auto gen = ++next_generation;
            std::string terminal_reason;
            bool healthy = false;
            try {
                terminal_reason = attempt(gen, healthy);
            } catch (const std::exception&) {
                BOOST_LOG_TRIVIAL(warning) << "CC2 session interrupted";
            }
            std::shared_ptr<Connection> old;
            {
                std::lock_guard<std::mutex> lock(mutex);
                generation = 0;
                old        = std::move(connection);
                if (old)
                    old->close();
            }
            old.reset(); // Close the transport outside the mutex before another attempt.
            if (!terminal_reason.empty()) {
                if (!stopping && callbacks.on_connect)
                    callbacks.on_connect(gen, false, terminal_reason);
                return;
            }
            if (healthy)
                backoff = timings.reconnect_min;
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_for(lock, backoff, [&] { return stopping.load(); });
            backoff += std::min(backoff, timings.reconnect_max - backoff);
        }
    }
};

std::shared_ptr<ElegooCC2Session> ElegooCC2Session::start(
    Agent::Target target, std::string mqtt_port, std::string client_id, Callbacks cb, ElegooCC2Timings t)
{
    if (t.tick <= 0ms || t.app_ping <= 0ms || t.pong_timeout <= 0ms || t.heartbeat <= 0ms || t.rpc_default <= 0ms || t.rpc_start <= 0ms ||
        t.reconnect_min <= 0ms || t.reconnect_max < t.reconnect_min || t.keepalive <= 0s)
        throw std::invalid_argument("Invalid CC2 session timings");
    auto session      = std::shared_ptr<ElegooCC2Session>(new ElegooCC2Session);
    session->m_state  = std::make_shared<State>(std::move(target), std::move(mqtt_port), std::move(client_id), std::move(cb), t);
    session->m_thread = std::thread([state = session->m_state] { state->run(); });
    return session;
}

ElegooCC2Session::~ElegooCC2Session() { shutdown(); }

void ElegooCC2Session::shutdown()
{
    if (!m_state)
        return;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->stopping   = true;
        m_state->generation = 0;
        if (m_state->connection)
            m_state->connection->close();
    }
    m_state->wake.notify_all();
    std::call_once(m_join, [&] {
        if (m_thread.joinable()) {
            // A callback can release the last owner. The thread owns State until run() returns.
            if (m_thread.get_id() == std::this_thread::get_id())
                m_thread.detach();
            else
                m_thread.join();
        }
    });
}

std::uint64_t ElegooCC2Session::generation() const
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->connection && m_state->connection->ready() ? m_state->generation : 0;
}

bool ElegooCC2Session::ready() const { return generation() != 0; }

std::optional<Agent::SystemInfo> ElegooCC2Session::system_info() const
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (!m_state->connection || !m_state->connection->ready())
        return std::nullopt;
    return m_state->connection->info;
}

std::string ElegooCC2Session::sn() const
{
    const auto info = system_info();
    return info ? info->sn : std::string{};
}

std::future<json> ElegooCC2Session::rpc(int method, json params, std::chrono::milliseconds timeout, std::optional<Guard> guard)
{
    std::promise<json> promise;
    auto future = promise.get_future();
    std::lock_guard<std::mutex> lock(m_state->mutex);
    const auto& link = m_state->connection;
    if (!link || !link->ready())
        promise.set_exception(std::make_exception_ptr(NotSent()));
    // The status model changes only under this mutex, so the guard holds while the request is encoded and queued.
    // Bytes already queued are written by the transport right after; that window is accepted.
    else if (guard && Clock::now() >= guard->deadline)
        promise.set_exception(std::make_exception_ptr(Expired()));
    // While a gap in the deltas is repaired the model may miss a change of job, so nothing guarded is sent.
    else if (guard && (link->awaiting_full || guard->generation != m_state->generation || link->status.job_uuid() != guard->job_uuid ||
                       (guard->start ? !link->status.start_allowed() : guard->job_uuid.empty())))
        promise.set_exception(std::make_exception_ptr(Stale()));
    else
        link->request(method, params, guard ? guard->deadline : Clock::now() + timeout, Connection::Purpose::Caller, std::move(promise));
    return future;
}

ElegooCC2Status ElegooCC2Session::status_snapshot() const
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->connection && m_state->connection->ready() ? m_state->connection->status : ElegooCC2Status{};
}

std::optional<ElegooCC2Status> ElegooCC2Session::synced_status() const
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    const auto& link = m_state->connection;
    if (!link || !link->ready() || link->awaiting_full)
        return std::nullopt;
    return link->status;
}
} // namespace Slic3r
