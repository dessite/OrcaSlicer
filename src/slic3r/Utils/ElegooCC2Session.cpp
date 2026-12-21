#include "ElegooCC2Session.hpp"

#include "ElegooCC2PrinterAgent.hpp"
#include "ElegooCC2Status.hpp"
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
#include <initializer_list>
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

std::exception_ptr failure(const char* reason) { return std::make_exception_ptr(std::runtime_error(reason)); }
std::exception_ptr timed_out() { return std::make_exception_ptr(ElegooCC2Session::Timeout()); }

struct Events
{
    bool connected = false;
    std::optional<json> canvas;
    std::optional<json> spool;
    std::optional<json> status;
};

// Whether a delta changes what a full status (1002) says of the job.
bool changes_job(const json& delta)
{
    const auto has = [&](const char* object, std::initializer_list<const char*> keys) {
        const auto it = delta.find(object);
        return it != delta.end() && std::any_of(keys.begin(), keys.end(), [&](const char* key) { return it->contains(key); });
    };
    return has("machine_status", {"status", "sub_status"}) || has("print_status", {"uuid", "state", "filename"});
}

// A pause (1021), stop (1022) or resume (1023) that waits for the full status that decides it.
struct JobCommand
{
    int method;
    json params;
    std::string job; // the uuid of the job it is for
};

// Whether a status lets the command go to its job: the job's own run goes on, and for a resume it has paused.
bool allows(const ElegooCC2Status& status, int method, const std::string& job)
{ return status.job_uuid() == job && (method == 1023 ? status.resumable() : status.job_confirmed()); }

// The same of a full status by itself, whatever the deltas said before it: the printer prints the job (status 2).
bool shows(const json& full, const JobCommand& command)
{
    ElegooCC2Status shown;
    shown.apply_full(full);
    return shown.raw_status() == 2 && shown.consistent() && allows(shown, command.method, command.job);
}

// All protocol state belongs to one connection. The session mutex serializes it with RPC callers
// and shutdown. Only the worker drives the transport and delivers callbacks, always outside that mutex.
struct Connection
{
    enum class Purpose { Caller, FullStatus, InitialCanvas, InitialStorage, InitialSpool, Canvas, JobCanvas, Layers, Spool };
    struct Call
    {
        int method;
        Clock::time_point deadline;
        Purpose purpose;
        std::optional<std::promise<json>> promise;
        std::string uuid;
        std::uint64_t run = 0; // the status's run when the call was sent
        // For a read of the full status (1002) or the CANVAS (2005): whether its answer may be older than something the
        // session has learned since it was sent.
        bool overtaken = false;
        bool transition_seen = false;
        json canvas    = json::object(); // 2005: the CANVAS info of the deltas received since it was sent
        std::optional<JobCommand> command; // 1002: the job command its answer decides; the promise is the command's
        std::optional<Clock::time_point> job_limit; // fixed at dispatch for 1021, 1022 and 1023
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
    bool closed            = false;
    bool registered        = false;
    bool full_received     = false;
    bool awaiting_full     = false;
    bool announced         = false;
    bool received_pong     = false;
    int initial_reads      = 0;
    std::optional<std::uint64_t> changing_filament; // the status's run a manual load or unload (1150-1166) was reported in
    std::uint64_t last_canvas = 0;                  // the latest CANVAS read whose slots the model took
    std::optional<std::uint64_t> canvas_run;        // the status's run when the latest CANVAS read was sent
    std::optional<int> last_delta_id;               // of the latest delta received, taken by the model or not
    std::string layer_uuid;
    // What the external spool read (1061) depends on, as last reported: whether a CANVAS unit is plugged in, and the
    // external device type.
    std::optional<bool> canvas_plugged;
    json device_type;
    json spool; // the answer to the latest external spool read, null for none or one that failed
    std::uint64_t last_spool = 0; // that read
    std::string failure_code = "transport_closed";
    Clock::time_point registration_deadline, last_pong, next_ping, next_heartbeat;

    bool ready() const { return !closed && announced && Clock::now() - last_pong < timings.pong_timeout; }

    void close()
    {
        closed = true;
        transport.stop();
        for (auto& entry : calls)
            if (entry.second.promise)
                entry.second.promise->set_exception(entry.second.command ? std::make_exception_ptr(ElegooCC2Session::NotSent()) :
                                                                           failure("Printer disconnected"));
        calls.clear();
        status.clear();
    }

    void fail(const char* code)
    {
        failure_code = code;
        close();
    }

    Clock::time_point due() const { return Clock::now() + timings.rpc_default; }

    // The request's id, 0 for one that was not sent.
    std::uint64_t request(int method,
                          const json& params,
                          Clock::time_point deadline,
                          Purpose purpose,
                          std::optional<std::promise<json>> promise = {},
                          std::string uuid                          = {},
                          std::optional<JobCommand> command         = {})
    {
        if (closed) {
            if (promise)
                promise->set_exception(std::make_exception_ptr(ElegooCC2Session::NotSent()));
            return 0;
        }
        // Counted across connections: the reply topic stays the same, so an answer the printer still sends for an
        // earlier connection must match no request of this one. 1 is the id of a short session's CANVAS read
        // (ElegooCC2PrinterAgent::query_canvas).
        static std::atomic<std::uint64_t> last_id{1};
        const auto id = ++last_id;
        auto it = calls.emplace(id, Call{method, deadline, purpose, std::move(promise), std::move(uuid), status.run_serial()}).first;
        it->second.command = std::move(command);
        json message  = {{"id", id}, {"method", method}};
        if (!params.empty())
            message["params"] = params;
        bool queued = false;
        try {
            queued = Clock::now() < deadline && transport.post(client_topic + "api_request", message.dump(), deadline);
        } catch (const std::exception&) {
            // Serialization errors can contain user-provided strings.
        }
        if (!queued) {
            if (it->second.promise)
                it->second.promise->set_exception(Clock::now() < deadline ? std::make_exception_ptr(ElegooCC2Session::NotSent()) :
                                                                            std::make_exception_ptr(ElegooCC2Session::Expired()));
            calls.erase(it);
            if (purpose != Purpose::Caller)
                fail("request_not_sent");
            return 0;
        }
        if (method == 2005)
            canvas_run = status.run_serial(); // only a read that went out is the run's read
        return id;
    }

    // The answers to the reads of this method sent before the request `before` no longer count.
    void overtake(int method, std::uint64_t before = std::numeric_limits<std::uint64_t>::max())
    {
        for (auto& [id, call] : calls)
            if (id < before && call.method == method)
                call.overtaken = true;
    }

    // Every delta counts, one the model does not take included: whatever the printer answers to a request sent after
    // the delta arrived is newer than the delta.
    void overtake_calls(const json& delta)
    {
        if (changes_job(delta))
            overtake(1002);
        if (const auto canvas = delta.find("canvas_info"); canvas != delta.end() && canvas->is_object())
            for (auto& entry : calls)
                entry.second.canvas.update(*canvas);
    }

    void request_full()
    {
        if (!awaiting_full) {
            awaiting_full = true;
            request(1002, {}, due(), Purpose::FullStatus);
        }
    }

    // The job commands that waited for the repair of a gap, whose answer overtakes theirs, read the full status again.
    void reread_for_commands()
    {
        for (auto it = calls.begin(); it != calls.end();) {
            if (!it->second.command || !it->second.overtaken) {
                ++it;
                continue;
            }
            auto node  = calls.extract(it++);
            Call& call = node.mapped();
            request(1002, {}, call.deadline, call.purpose, std::move(call.promise), {}, std::move(call.command));
        }
    }

    bool reading_canvas() const
    {
        return std::any_of(calls.begin(), calls.end(), [](const auto& entry) { return entry.second.purpose == Purpose::Canvas; });
    }

    // The external spool is read only on request (1061, in no status). Plugging a CANVAS in or out, or another external
    // device, may change it.
    void watch_spool(const json& frame)
    {
        bool changed = false;
        if (const auto device = frame.find("external_device"); device != frame.end() && device->is_object() && device->contains("type")) {
            changed     = !device_type.is_null() && device_type != device->at("type");
            device_type = device->at("type");
        }
        if (const auto canvas = frame.find("canvas_info"); canvas != frame.end() && canvas->is_object()) {
            if (const auto list = canvas->find("canvas_list"); list != canvas->end() && list->is_array()) {
                const bool plugged = std::any_of(list->begin(), list->end(), [](const json& unit) {
                    return unit.is_object() && Agent::integer<int>(unit, "connected") == 1;
                });
                changed        = changed || (canvas_plugged && *canvas_plugged != plugged);
                canvas_plugged = plugged;
            }
        }
        // Before the first full status the read at connect is still to be sent. An answer to a read sent before the
        // change may describe the spool of the state before it: only the read sent now, or a later one, counts, and until
        // one is answered the session knows no spool.
        if (changed && full_received)
            if (const auto read = request(1061, {}, due(), Purpose::Spool)) {
                last_spool = std::max(last_spool, read - 1);
                spool      = json();
            }
    }

    // A run that prints without a known tray reads the CANVAS once, unless a read was sent during the run: without it
    // the run's first colour change, from a tray left from the run before, would go unseen.
    void read_job_canvas()
    {
        if (!closed && status.needs_job_tray() && canvas_run != status.run_serial())
            request(2005, {}, due(), Purpose::JobCanvas);
    }

    // Only an applied frame can extend or finish a command. Heartbeats replay the cached status, and a
    // sub status left from before dispatch says nothing about the command. Deltas omit unchanged fields.
    void follow_commands(const json& frame, bool delta, std::optional<int> sub)
    {
        if (awaiting_full || (delta && !changes_job(frame)))
            return;
        const auto now = Clock::now();
        for (auto it = calls.begin(); it != calls.end();) {
            Call& call = it->second;
            if (!call.job_limit) {
                ++it;
                continue;
            }

            // The model ends the run at 2503 (stopping), but its serial still identifies it until the next
            // run begins. Stop can clear the uuid before 2504 or Idle. Only a continuous delta can prove that
            // change: a full status repairing a gap must still name the job.
            const int code      = status.raw_status();
            const auto state    = status.gcode_state();
            const bool stop     = call.method == 1022 && (code == 1 || code == 2);
            const auto print    = frame.find("print_status");
            const bool cleared  = delta && stop && print != frame.end() && print->contains("uuid") && print->at("uuid") == "";
            const bool stopping = stop && (sub == 2503 || (!sub && state == ElegooCC2Status::GcodeState::Failed));
            const bool stopped  = stop && (cleared || sub == 2504 || state == ElegooCC2Status::GcodeState::Finish ||
                                           (code == 1 && state == ElegooCC2Status::GcodeState::Idle));
            // The printer's state string during Stop is unknown. A delta can report it before the stopping phase.
            const bool active   = code == 2 && status.job_confirmed() && ((stop && delta) || status.consistent());
            const bool same_job = call.run == status.run_serial() && (call.uuid == status.job_uuid() || cleared);
            const bool target   = stopped || (call.method == 1021 && sub == 2502) || (call.method == 1023 && sub == 2075);
            // Only a return after the transition is a refusal. Before it the printer can repeat the initial state.
            const bool returned = call.transition_seen &&
                                  ((call.method == 1023 && (sub == 2502 || sub == 2505)) || (call.method == 1021 && sub == 2075));
            if (now >= call.deadline) {
                call.promise->set_exception(timed_out());
            } else if (!same_job || !(active || stopping || stopped) || returned) {
                call.promise->set_exception(std::make_exception_ptr(ElegooCC2Session::Stale()));
            } else if (target) {
                call.promise->set_value(json{{"error_code", 0}});
            } else {
                // Once the transition begins, intermediate steps such as reheating cannot shorten or restart its limit.
                if ((stop && sub == 2503) || (call.method == 1021 && sub == 2501) ||
                    (call.method == 1023 && (sub == 2401 || sub == 2402))) {
                    call.transition_seen = true;
                    call.deadline        = *call.job_limit;
                }
                ++it;
                continue;
            }
            it = calls.erase(it); // any later reply has no matching id
        }
    }

    void status_frame(const json& frame, std::optional<int> delta_id, Events& events)
    {
        watch_spool(frame);
        if (delta_id) {
            overtake_calls(frame);
            if (!last_delta_id) {
                // Nothing shows whether deltas were lost before the first one, so a job command reads the full status again.
                for (auto& entry : calls)
                    if (entry.second.command)
                        entry.second.overtaken = true;
            } else if (std::int64_t{*last_delta_id} + 1 != *delta_id) {
                // The lost deltas may have changed anything. The model does not tell while a gap is repaired: its counter
                // stays at that gap.
                overtake(1002);
                overtake(2005);
            }
            last_delta_id = delta_id;
            // A delta may overtake the full reply on the other MQTT topic. Leave the counter
            // at the gap so the next delta can detect a change missing from that full status.
            if (!full_received || awaiting_full) {
                status.miss_delta(frame);
                return;
            }
            if (status.apply_delta(*delta_id, frame) != ElegooCC2Status::Delta::Applied) {
                request_full();
                return;
            }
            // The printer sends the whole CANVAS list with a change of its trays, so the slots follow the merged
            // CANVAS info without another read. A delta with the active tray alone changes only tray_now.
            if (const auto canvas = frame.find("canvas_info"); canvas != frame.end() && canvas->is_object() && canvas->contains("canvas_list"))
                events.canvas = status.canvas_result();
        } else {
            status.apply_full(frame);
            // A model that has applied no delta yet counts on from the last one that came before this full status, so it finds
            // a gap right after that one too. An empty delta changes nothing but the count.
            if (last_delta_id && !status.counts_deltas())
                status.apply_delta(*last_delta_id, json());
            full_received = true;
        }
        const auto machine = frame.find("machine_status");
        const auto sub     = machine == frame.end() ? std::nullopt : Agent::integer<int>(*machine, "sub_status");
        follow_commands(frame, delta_id.has_value(), sub);
        // The nozzle heating (1045, 1066) within a manual load or unload is one of its steps, not its end.
        if (sub && *sub != 1045 && *sub != 1066) {
            const bool changing = *sub >= 1150 && *sub <= 1166;
            // Its end refreshes the slots within its own run: a later job's frame ends nothing of it.
            if (!changing && changing_filament == status.run_serial())
                request(2005, {}, due(), Purpose::Canvas);
            changing_filament = changing ? std::optional<std::uint64_t>(status.run_serial()) : std::nullopt;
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
    void complete(std::uint64_t id, Call call, const json* result, std::exception_ptr error, Events& events)
    {
        // An overtaken answer neither replaces the model nor reaches the caller nor ends the repair of a gap: the session
        // reads again, within the time the first read had. Not a job's CANVAS read: the read that overtook it, or the one
        // that follows a gap, brings the tray, and a later job has a read of its own.
        if (!error && call.overtaken) {
            if (call.purpose != Purpose::JobCanvas)
                request(call.method, {}, call.deadline, call.purpose, std::move(call.promise), {}, std::move(call.command));
            return;
        }
        json merged;
        if (call.method == 1002) {
            if (call.purpose == Purpose::FullStatus)
                awaiting_full = false;
            if (!error && result->contains("machine_status") && Agent::integer<int>(result->at("machine_status"), "status")) {
                overtake(1002, id);
                const bool first  = !full_received;
                const bool resync = !first && call.purpose == Purpose::FullStatus;
                // The CANVAS read of a resync also covers a filament change the full status shows over; one it does
                // not say anything of may still go on.
                if (resync && Agent::integer<int>(result->at("machine_status"), "sub_status"))
                    changing_filament.reset();
                status_frame(*result, {}, events);
                if (first) {
                    initial_reads = 3;
                    request(2005, {}, due(), Purpose::InitialCanvas);
                    request(1048, {{"storage_media", "local"}}, due(), Purpose::InitialStorage);
                    request(1061, {}, due(), Purpose::InitialSpool);
                } else if (resync) {
                    // A resync after a gap: a CANVAS change may have been in the deltas it lost, and a full status has
                    // no CANVAS info, nor the external spool.
                    request(2005, {}, due(), Purpose::Canvas);
                    request(1061, {}, due(), Purpose::Spool);
                    reread_for_commands();
                }
            } else if (call.purpose == Purpose::FullStatus) {
                fail("full_status_failed");
            } else if (!error) {
                // The cached status was not refreshed, so the caller's read failed.
                error = std::make_exception_ptr(ElegooCC2Session::BadReply());
            }
        } else if (call.method == 2005) {
            json canvas; // null reports a read that failed: no answer, a refusal or a malformed one
            if (!error) {
                std::vector<Agent::CanvasUnit> units;
                const auto parsed = Agent::parse_canvas_info(*result, units);
                if (parsed == Agent::Error::None || parsed == Agent::Error::NoCanvas) {
                    merged = *result;
                    merged["canvas_info"].update(call.canvas); // the deltas since the read are newer
                    result = &merged;
                    canvas = merged;
                    watch_spool(merged);
                }
            }
            // A job's read counts only while the run it was sent for still needs its tray; otherwise it changes nothing.
            const bool job_read = call.purpose == Purpose::JobCanvas;
            const bool applied  = !canvas.is_null() && (!job_read || status.apply_job_canvas(canvas.at("canvas_info"), call.run));
            if (applied) {
                overtake(2005, id);
                last_canvas = id;
            }
            if (job_read) {
                if (applied)
                    events.canvas = std::move(canvas);
            } else if (applied || id > last_canvas) { // a failed read withdraws no slots that a later one brought
                // A failed initial read leaves what the deltas brought since the connection began, which is newer.
                if (!canvas.is_null() || call.purpose != Purpose::InitialCanvas)
                    status.apply_canvas(canvas.is_null() ? canvas : canvas.at("canvas_info"), call.run);
                if (canvas.is_null() && (call.purpose == Purpose::Caller || call.purpose == Purpose::Canvas) &&
                    call.run == status.run_serial())
                    canvas_run.reset();
                // Only the reads the session makes on its own; a caller's read answers through its future, except one
                // that failed: the session no longer knows the CANVAS, and the GUI shows nothing of it any more. The
                // initial read shows once the connection is announced.
                if (call.purpose == Purpose::Canvas || (call.purpose == Purpose::Caller && canvas.is_null()))
                    events.canvas = std::move(canvas);
            }
            if (ready())
                events.status = status.push_status();
        } else if (call.method == 1061) {
            // The answer to the latest read counts, a caller's too, whichever arrives first. One that fails leaves no
            // data. The GUI gets every answer that counts; the caller gets the latest one, null when it failed.
            if (id > last_spool) {
                last_spool = id;
                spool      = error ? json() : *result;
                if (announced)
                    events.spool = spool;
            }
            if (call.purpose == Purpose::Caller) {
                error  = nullptr;
                result = &spool;
            }
        } else if (call.purpose == Purpose::Layers && !error) {
            if (auto layers = Agent::integer<int>(*result, "layer")) {
                status.set_total_layers(call.uuid, *layers);
                events.status = status.push_status();
            }
        }
        if ((call.purpose == Purpose::InitialCanvas || call.purpose == Purpose::InitialStorage ||
             call.purpose == Purpose::InitialSpool) &&
            --initial_reads == 0) {
            announced        = true;
            events.connected = true;
            // The merged CANVAS info: a delta's list that came after the initial read is newer than that read.
            events.canvas    = status.canvas_result();
            events.spool     = spool;
            events.status    = status.push_status();
            next_heartbeat   = Clock::now() + timings.heartbeat;
        }
        if (call.command) {
            if (!error && awaiting_full) {
                // No command goes out while a gap is repaired: it waits, and reads again after the repair.
                calls.emplace(id, std::move(call));
                return;
            }
            // Nothing the session received since it asked for this full status changes the job, or it would be overtaken. What
            // the model knows still counts: the printer may name a job that is over until the next one has its own uuid.
            const JobCommand& command = *call.command;
            if (!error && shows(*result, command) && allows(status, command.method, command.job)) {
                const auto sent = request(command.method, command.params, call.deadline, Purpose::Caller, std::move(call.promise), command.job);
                if (sent && (command.method == 1021 || command.method == 1022 || command.method == 1023))
                    calls.at(sent).job_limit = Clock::now() + timings.job_command_limit;
                return;
            }
            error = Clock::now() < call.deadline ? std::make_exception_ptr(ElegooCC2Session::Stale()) :
                                                   std::make_exception_ptr(ElegooCC2Session::Expired());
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
        auto id = Agent::integer<std::int64_t>(message, "id");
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
        else if (Agent::integer<int>(message, "method") != call.method || result == message.end())
            error = std::make_exception_ptr(ElegooCC2Session::BadReply());
        else if (const auto code = Agent::integer<int>(*result, "error_code"); !code)
            error = std::make_exception_ptr(ElegooCC2Session::BadReply());
        else if (*code != 0)
            error = std::make_exception_ptr(ElegooCC2Session::PrinterError(*code));
        complete(node.key(), std::move(call), result == message.end() ? nullptr : &*result, error, events);
    }

    void message(const std::string& topic, const json& data, Events& events)
    {
        const auto now = Clock::now();
        if (now - last_pong >= timings.pong_timeout)
            return fail("pong_timeout");
        if (!registered) {
            if (topic != client_topic + "register_response")
                return;
            auto answer = data.find("error");
            if (answer != data.end() && (*answer == "ok" || *answer == "already registered")) {
                registered = true;
                request_full();
            } else {
                fail(answer != data.end() && *answer == "too many clients" ? "too_many_clients" : "registration_refused");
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
            const auto method = Agent::integer<int>(data, "method");
            if (method == 6008) {
                BOOST_LOG_TRIVIAL(debug) << "CC2 session received device attributes (6008)";
            } else if (method == 6000) {
                const auto id     = Agent::integer<int>(data, "id");
                const auto result = data.find("result");
                if (result != data.end() && result->is_object()) {
                    if (!id)
                        watch_spool(*result);
                    if (id) {
                        status_frame(*result, id, events);
                    } else if (changes_job(*result) || result->contains("canvas_info")) {
                        // Without an id nothing shows what was lost before it, so one that changes what a job command or a start
                        // rests on counts as the first delta after a gap.
                        overtake(1002);
                        overtake(2005);
                        status.miss_delta(*result);
                        request_full();
                    }
                }
            }
        }
        // After the whole frame or answer: a CANVAS read it sent itself (connect, resync, end of a manual change) is
        // the run's read.
        read_job_canvas();
    }

    void tick(Events& events)
    {
        const auto now = Clock::now();
        if (now - last_pong >= timings.pong_timeout)
            return fail("pong_timeout");
        if (!registered && now >= registration_deadline)
            return fail("registration_timeout");
        if (registered && now >= next_ping) {
            if (!transport.post(client_topic + "api_request", R"({"type":"PING"})"))
                return fail("ping_not_sent");
            next_ping = now + timings.app_ping;
        }
        for (auto it = calls.begin(); it != calls.end();) {
            if (now < it->second.deadline) {
                ++it;
                continue;
            }
            auto node = calls.extract(it++);
            complete(node.key(), std::move(node.mapped()), nullptr, timed_out(), events);
            if (closed)
                return;
        }
        read_job_canvas(); // A caller's CANVAS read may have expired in this tick.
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
    std::string confirmed_sn;

    State(Agent::Target t, std::string port, std::string id, Callbacks cb, ElegooCC2Timings times)
        : target(std::move(t)), mqtt_port(std::move(port)), client_id(std::move(id)), callbacks(std::move(cb)), timings(times)
    {}

    void emit(std::uint64_t gen, Events events) const
    {
        if (events.connected && !stopping && callbacks.on_connect)
            callbacks.on_connect(gen, true, "");
        if (events.canvas && !stopping && callbacks.on_canvas)
            callbacks.on_canvas(gen, std::move(*events.canvas));
        if (events.spool && !stopping && callbacks.on_spool)
            callbacks.on_spool(gen, std::move(*events.spool));
        if (events.status && !stopping && callbacks.on_status)
            callbacks.on_status(gen, std::move(*events.status));
    }

    std::string attempt(std::uint64_t gen, bool& healthy)
    {
        Agent::SystemInfo info;
        const auto result = Agent::read_system_info(target, info, [this] { return stopping.load(); });
        if (result == Agent::Error::Unauthorized)
            return "unauthorized";
        if (result == Agent::Error::NotCC2)
            return "not_cc2";
        if (result != Agent::Error::None || stopping)
            return "system_info_failed";
        if (info.ota_version.empty())
            return "missing_ota_version";

        auto link = std::make_shared<Connection>(std::move(info), client_id, timings);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping)
                return {};
            if (confirmed_sn != link->info.sn)
                confirmed_sn.clear();
            connection = link;
            generation = gen;
        }
        std::uint8_t connack = 0;
        auto& transport      = link->transport;
        if (transport.connect(target.host, mqtt_port, client_id, "elegoo", target.token, connack) != Client::Status::Ok || stopping)
            return "mqtt_connect_failed";
        if (transport.subscribe({link->root + "api_status", link->client_topic + "register_response",
                                 link->client_topic + "api_response"}) != Client::Status::Ok ||
            stopping)
            return "mqtt_subscribe_failed";
        if (transport.publish(link->root + "api_register", json{{"client_id", client_id}, {"request_id", client_id}}.dump()) !=
            Client::Status::Ok)
            return "registration_publish_failed";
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
                if (events.connected)
                    confirmed_sn = link->info.sn;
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
        return link->failure_code;
    }

    void run()
    {
        // A new session object and a reconnect both invalidate generation-tagged GUI work.
        static std::atomic<std::uint64_t> next_generation{0};
        auto backoff = timings.reconnect_min;
        while (!stopping) {
            const auto gen = ++next_generation;
            std::string code;
            bool healthy = false;
            try {
                code = attempt(gen, healthy);
            } catch (...) {
                code = "exception";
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
            if (stopping)
                return;
            if (healthy)
                backoff = timings.reconnect_min;
            const bool full = code == "too_many_clients";
            const bool terminal = code == "unauthorized" || code == "not_cc2" || code == "missing_ota_version";
            const auto delay = full ? timings.too_many_clients_retry : backoff;
            if (terminal)
                BOOST_LOG_TRIVIAL(warning) << "CC2 session: " << code << ", no retry";
            else
                BOOST_LOG_TRIVIAL(warning) << "CC2 session: " << code << ", retry in " << delay.count() << " ms";
            if ((full || terminal) && callbacks.on_connect)
                callbacks.on_connect(gen, false, code == "missing_ota_version" ? "not_cc2" : code);
            if (terminal)
                return;
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_for(lock, delay, [&] { return stopping.load(); });
            if (!full)
                backoff += std::min(backoff, timings.reconnect_max - backoff);
        }
    }
};

std::shared_ptr<ElegooCC2Session> ElegooCC2Session::start(
    Agent::Target target, std::string mqtt_port, std::string client_id, Callbacks cb, ElegooCC2Timings t, std::string confirmed_sn)
{
    if (t.tick <= 0ms || t.app_ping <= 0ms || t.pong_timeout <= 0ms || t.heartbeat <= 0ms || t.rpc_default <= 0ms || t.rpc_start <= 0ms ||
        t.job_command_limit < t.rpc_default || t.reconnect_min <= 0ms || t.reconnect_max < t.reconnect_min || t.keepalive <= 0s ||
        t.too_many_clients_retry <= 0ms)
        throw std::invalid_argument("Invalid CC2 session timings");
    auto session      = std::shared_ptr<ElegooCC2Session>(new ElegooCC2Session);
    session->m_state  = std::make_shared<State>(std::move(target), std::move(mqtt_port), std::move(client_id), std::move(cb), t);
    session->m_state->confirmed_sn = std::move(confirmed_sn);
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

std::string ElegooCC2Session::confirmed_sn() const
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->confirmed_sn;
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
    else if (guard && (link->awaiting_full || guard->generation != m_state->generation ||
                       !(guard->start ? link->status.job_uuid() == guard->job_uuid && link->status.start_allowed() :
                                        allows(link->status, method, guard->job_uuid))))
        promise.set_exception(std::make_exception_ptr(Stale()));
    // Until the session's own CANVAS read answers, the slots may miss a change: one in the deltas a gap lost.
    else if (guard && guard->start && (link->reading_canvas() || (guard->slots_unchanged && !guard->slots_unchanged(link->status))))
        promise.set_exception(std::make_exception_ptr(SlotsChanged()));
    // A start follows a full status its caller has read. For a job command the session reads one now, as the deltas since
    // the last one may be lost.
    else if (guard && !guard->start)
        link->request(1002, {}, guard->deadline, Connection::Purpose::Caller, std::move(promise), {},
                      JobCommand{method, std::move(params), guard->job_uuid});
    else
        link->request(method, params, guard ? guard->deadline : Clock::now() + timeout, Connection::Purpose::Caller, std::move(promise));
    return future;
}

ElegooCC2Status ElegooCC2Session::status_snapshot() const
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->connection && m_state->connection->ready() ? m_state->connection->status : ElegooCC2Status{};
}

json ElegooCC2Session::external_spool() const
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->connection && m_state->connection->ready() ? m_state->connection->spool : json();
}

ElegooCC2Session::SpoolRead ElegooCC2Session::read_external_spool(std::chrono::milliseconds timeout)
{
    std::promise<json> promise;
    SpoolRead read{0, promise.get_future()};
    std::lock_guard<std::mutex> lock(m_state->mutex);
    const auto& link = m_state->connection;
    if (!link || !link->ready())
        promise.set_exception(std::make_exception_ptr(NotSent()));
    else
        read.read = link->request(1061, {}, Clock::now() + timeout, Connection::Purpose::Caller, std::move(promise));
    return read;
}

json ElegooCC2Session::settle_external_spool(std::uint64_t read, json* canvas_result)
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    const auto& link = m_state->connection;
    const bool live  = link && link->ready();
    if (canvas_result)
        *canvas_result = live ? link->status.canvas_result() : json();
    if (read == 0 || !live)
        return {};
    // The caller no longer waits: the read ends as a failure, so an answer it may still get counts no more than one
    // to an earlier read, and an earlier answer queued for the GUI no longer matches.
    if (read > link->last_spool) {
        link->last_spool = read;
        link->spool      = json();
    }
    return link->spool;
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
