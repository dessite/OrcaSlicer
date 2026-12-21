#include "fake_http_server.hpp"
#include "fake_mqtt_broker.hpp"
#include "log_capture.hpp"
#include "slic3r/Utils/ElegooCC2PrinterAgent.hpp"
#include "slic3r/Utils/ElegooCC2Session.hpp"
#include "slic3r/Utils/ElegooCC2Status.hpp"
#include "slic3r/Utils/MqttWebSocketClient.hpp"

#include <boost/beast/http/status.hpp>
#include <boost/beast/http/verb.hpp>
#include <boost/system/system_error.hpp>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using nlohmann::json;
using Session               = Slic3r::ElegooCC2Session;
using Broker                = mqtt_test::FakeMqttBroker;
using HttpServer            = http_test::FakeHttpServer;
constexpr char token[]      = "SecretX0098";
constexpr char serial[]     = "PrinterSN09";
constexpr char new_serial[] = "PrinterSN15";
constexpr char client_id[]  = "orca10abcd";

template<class Predicate> bool until(Predicate condition, std::chrono::milliseconds timeout = 1500ms)
{
    const auto end = Clock::now() + timeout;
    while (!condition() && Clock::now() < end)
        std::this_thread::sleep_for(2ms);
    return condition();
}

struct Options
{
    std::string registration  = "ok";
    unsigned full_for         = 0; // the first n registrations answer "too many clients"
    unsigned http_status      = 200;
    std::string model         = "Centauri Carbon 2";
    std::string version       = "02.01.01.13";
    bool replace_serial       = false;
    bool pong                 = true;
    bool answer_full          = true;
    bool answer_optional      = true;
    bool hold_resync          = false;
    bool malformed_later_full = false; // every full status after the first answers without machine_status.status

    bool hold_job_answer = false; // method 9032 releases it
    bool gap_during_initial_reads = false;
    bool delta_after_resync       = false;
    bool wait_for_storage_release = false;
    bool refuse_later_canvas      = false; // every CANVAS read after the first answers with an error code
    bool drop_later_canvas                = false; // every CANVAS read after the first goes unanswered
    bool canvas_delta_during_storage_read = false; // a delta with tray 0 and its list just before the storage reply
    int resync_sub_status                 = -1;    // when set, every full status after the first prints with it
    bool resync_without_sub_status        = false; // every full status after the first prints without a sub status
    bool canvas_delta_before_first_canvas = false; // a delta with tray 0 and its list just before the first CANVAS reply
    bool refuse_first_canvas              = false; // the first CANVAS read answers with an error code
    bool print_at_connect                 = false; // the first full status shows job "jobA" printing (2/2075)
    std::string resync_uuid;                       // when set, every full status after the first names this job
    bool tray_before_second_canvas = false;        // a delta with tray 1 and its list just before the second CANVAS reply
    // n > 0: jobC begins printing from the external spool just before the nth CANVAS reply, so the reads after that
    // one report tray -1.
    unsigned new_job_before_canvas = 0;
    // A delta starts jobB just before each of this many full status replies after the first. A reply after the second
    // one knows jobB.
    unsigned job_before_later_full = 0;
    // The reply to the nth read of the full status or of the CANVAS comes only after the reply to the next one. It shows
    // what the printer reported at connect: jobA printing, and canvas_tray.
    unsigned late_full = 0, late_canvas = 0;
    bool gap_before_late = false; // that reply comes in its turn instead, right after a delta that reveals a gap
    bool new_job_before_late = false; // jobC prepares (2/1045) just before that reply
    bool late_fails          = false; // that reply is an error code
    bool short_session_reply     = false; // the first full status reply follows one to the CANVAS request of a short session
    bool old_reply_on_reconnect  = false; // the second connection first gets the first one's full status reply, showing jobOld
    json first_job, later_job;            // when set, what the first full status and every later one say of the job (job_report)
    unsigned first_job_replies = 1;       // how many full statuses say first_job
    json delta_before_second_full;        // when set, a delta just before the second full status reply
    bool delta_without_id = false;        // that delta has no id
    json late_without_id;                 // when set, gap_before_late sends no gap but a delta without an id that says this
    // Just before the replies to these full status reads: deltas of the temperature alone, each id this much above the last one's.
    std::multimap<unsigned, int> delta_before_full;
    // The tray in the toolhead each CANVAS read reports: the first read's, then every later one's.
    int canvas_tray       = -1;
    int later_canvas_tray = -1;
    // The answers to the external spool reads (1061): the result, an error code or none.
    json spool_answer = {{"error_code", 0}};
    bool refuse_spool = false, drop_spool = false;
    unsigned late_spool = 0; // as late_full, for the nth external spool read
    // When set, the answer to the external spool reads from the nth one on.
    json later_spool_answer;
    unsigned later_spool_from = 0;
    // When set, a delta that says this just before the reply to the nth external spool read.
    json delta_before_spool;
    unsigned delta_before_spool_read = 0;
};

struct Observations
{
    std::atomic<unsigned> registrations{0}, connects{0}, pings{0}, full_reads{0}, canvas_reads{0}, layer_reads{0}, unanswered{0};
    std::mutex mutex;
    std::vector<json> statuses;
    std::map<std::uint64_t, std::vector<std::string>> callbacks;
    std::vector<std::string> failures;
    std::vector<std::string> mqtt_clients;
    std::vector<Clock::time_point> requests; // when each api_request arrived, PINGs included
    std::vector<Clock::time_point> registered; // when each api_register arrived
    std::vector<std::string> passwords;
    std::vector<std::string> filters;
    std::vector<json> layer_params;
    std::vector<json> job_commands; // the method and the params of every pause, stop and resume
    std::atomic<unsigned> canvases{0}, null_canvases{0};
    std::vector<json> canvas_results;
    std::atomic<unsigned> spool_reads{0};
    std::vector<json> spools; // what on_spool handed over
    std::atomic<unsigned> storage_reads{0}, release_storage{0};
    std::atomic<unsigned> large_requests{0}; // method 9022
    std::atomic<bool> release_reads{false};  // ends the pause in reading that method 9021 begins
    std::atomic<std::int64_t> first_full_id{-1};
    std::atomic<bool> job_b_began{false}; // full statuses after the second one show jobB printing

    std::string failure()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return failures.empty() ? "" : failures.back();
    }

    std::vector<json> pushes()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return statuses;
    }

    std::vector<json> commands()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return job_commands;
    }

    std::vector<std::string> events_for(std::uint64_t generation)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return callbacks.at(generation);
    }
};

std::string mqtt_string(const std::vector<std::uint8_t>& data, std::size_t& pos)
{
    const std::size_t size = (std::size_t{data.at(pos)} << 8) + data.at(pos + 1);
    pos += 2;
    if (size > data.size() - pos)
        throw std::runtime_error("Invalid MQTT string length");
    std::string value(data.begin() + pos, data.begin() + pos + size);
    pos += size;
    return value;
}

// A connected CANVAS with four loaded trays, the one in the toolhead marked (tray_list status 2).
json connected_canvas(int active_tray)
{
    json trays = json::array();
    for (int tray = 0; tray < 4; ++tray)
        trays.push_back({{"tray_id", tray}, {"status", tray == active_tray ? 2 : 1}, {"filament_type", "PLA"}, {"filament_color", "#FFFFFF"}});
    return json::array({{{"canvas_id", 0}, {"connected", 1}, {"tray_list", trays}}});
}

std::string tray_now(const json& status)
{
    const json& print = status.at("print");
    return print.contains("ams") ? print.at("ams").value("tray_now", std::string()) : std::string();
}

// The fields of a full status that tell the job. A null sub status is none.
json job_report(int status, const json& sub_status, const std::string& uuid, const std::string& state)
{ return {{"machine_status", {{"status", status}, {"sub_status", sub_status}}}, {"print_status", {{"uuid", uuid}, {"state", state}}}}; }

void publish(Broker::Session& peer, const std::string& topic, const json& value)
{ peer.send(Slic3r::Mqtt::encode_publish(topic, value.dump())); }

auto broker_script(Options options, std::shared_ptr<Observations> seen)
{
    return [options, seen](Broker::Session& peer) {
        const auto connect  = peer.read_packet();
        std::size_t pos     = 10;
        const auto id       = mqtt_string(connect.body, pos);
        const auto user     = mqtt_string(connect.body, pos);
        const auto password = mqtt_string(connect.body, pos);
        if (user != "elegoo")
            throw std::runtime_error("Wrong MQTT user");
        {
            std::lock_guard<std::mutex> lock(seen->mutex);
            seen->mqtt_clients.push_back(id);
            seen->passwords.push_back(password);
        }
        peer.send({0x20, 2, 0, 0});
        const auto sub = peer.read_packet();
        std::vector<std::uint8_t> ack{0x90, 2, sub.body.at(0), sub.body.at(1)};
        for (pos = 2; pos < sub.body.size(); ++pos) {
            std::lock_guard<std::mutex> lock(seen->mutex);
            seen->filters.push_back(mqtt_string(sub.body, pos));
            ack.push_back(1);
            ++ack[1];
        }
        peer.send(ack);
        const std::string sn     = seen->registrations && options.replace_serial ? new_serial : serial;
        const std::string root   = "elegoo/" + sn + "/";
        const std::string client = root + client_id + "/";
        const auto reg           = Slic3r::Mqtt::parse_publish(peer.read_packet());
        if (!reg || reg->topic != root + "api_register" || json::parse(reg->payload) != json{{"request_id", id}, {"client_id", id}})
            throw std::runtime_error("Wrong registration");
        {
            std::lock_guard<std::mutex> lock(seen->mutex);
            seen->registered.push_back(Clock::now());
        }
        const unsigned registration = ++seen->registrations;
        publish(peer, client + "register_response", {{"error", registration <= options.full_for ? "too many clients" : options.registration}});
        json held_command;
        int delta_id = 100;
        std::map<int, json> late_replies; // by method
        auto delta   = [&](int id, const json& result) {
            publish(peer, root + "api_status", {{"method", 6000}, {"id", id}, {"result", result}});
        };
        auto delta_without_id = [&](const json& result) { publish(peer, root + "api_status", {{"method", 6000}, {"result", result}}); };
        try {
            for (;;) {
                const auto packet = peer.read_packet();
                if (packet.type == 14)
                    return;
                if (packet.type == 12) {
                    peer.send({0xd0, 0});
                    continue;
                }
                auto message = Slic3r::Mqtt::parse_publish(packet);
                if (!message || message->topic != client + "api_request")
                    throw std::runtime_error("Wrong request topic");
                const auto req = json::parse(message->payload);
                {
                    std::lock_guard<std::mutex> lock(seen->mutex);
                    seen->requests.push_back(Clock::now());
                }
                if (req == json{{"type", "PING"}}) {
                    ++seen->pings;
                    if (options.pong)
                        publish(peer, client + "api_response", {{"type", "PONG"}});
                    continue;
                }
                const int method = req.at("method");
                json result      = {{"error_code", 0}};
                switch (method) {
                case 1002: {
                    ++seen->full_reads;
                    if (seen->full_reads == 1)
                        seen->first_full_id = req.at("id").get<std::int64_t>();
                    if (options.old_reply_on_reconnect && registration == 2)
                        publish(peer, client + "api_response",
                                {{"id", seen->first_full_id.load()},
                                 {"method", 1002},
                                 {"result",
                                  {{"error_code", 0},
                                   {"machine_status", {{"status", 2}, {"sub_status", 2075}}},
                                   {"print_status", {{"uuid", "jobOld"}}}}}});
                    if (options.short_session_reply && seen->full_reads == 1)
                        publish(peer, client + "api_response",
                                {{"id", 1},
                                 {"method", 2005},
                                 {"result", {{"error_code", 0}, {"canvas_info", {{"canvas_list", json::array()}}}}}});
                    if (seen->full_reads > 1 && seen->full_reads - 1 <= options.job_before_later_full) {
                        seen->job_b_began = true;
                        delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 2075}}}, {"print_status", {{"uuid", "jobB"}}}});
                    }
                    if (seen->full_reads == 2 && !options.delta_before_second_full.is_null()) {
                        if (options.delta_without_id)
                            delta_without_id(options.delta_before_second_full);
                        else
                            delta(++delta_id, options.delta_before_second_full);
                    }
                    for (auto [step, end] = options.delta_before_full.equal_range(seen->full_reads); step != end; ++step) {
                        delta_id += step->second;
                        delta(delta_id, {{"heater_bed", {{"temperature", 35}}}});
                    }
                    if (!options.answer_full || (options.hold_resync && seen->full_reads > 1))
                        continue;
                    result["heater_bed"] = {{"temperature", 34}};
                    if (options.malformed_later_full && seen->full_reads > 1)
                        break;
                    result["machine_status"] = {{"status", 1}, {"sub_status", 0}};
                    result["print_status"]   = {{"uuid", ""}}; // always there, empty without a job
                    const bool late = seen->full_reads == options.late_full;
                    if ((options.print_at_connect && seen->full_reads == 1) || late) {
                        result["machine_status"] = {{"status", 2}, {"sub_status", 2075}};
                        result["print_status"]   = {{"uuid", "jobA"}};
                    }
                    if (late)
                        break;
                    if (!options.resync_uuid.empty() && seen->full_reads > 1)
                        result["print_status"] = {{"uuid", options.resync_uuid}};
                    if (options.resync_sub_status >= 0 && seen->full_reads > 1)
                        result["machine_status"] = {{"status", 2}, {"sub_status", options.resync_sub_status}};
                    if (options.resync_without_sub_status && seen->full_reads > 1)
                        result["machine_status"] = {{"status", 2}};
                    if (seen->job_b_began && seen->full_reads > 2) { // the read after the one jobB's delta overtook
                        result["machine_status"] = {{"status", 2}, {"sub_status", 2075}};
                        result["print_status"]   = {{"uuid", "jobB"}};
                    }
                    if (options.delta_after_resync && seen->full_reads > 1)
                        result["heater_bed"]["temperature"] = seen->full_reads == 2 ? 35 : 42;
                    if (const json& job = seen->full_reads <= options.first_job_replies ? options.first_job : options.later_job;
                        !job.is_null())
                        result.update(job);
                    break;
                }
                case 1048:
                    ++seen->storage_reads;
                    if (options.gap_during_initial_reads) {
                        delta(101, {{"heater_bed", {{"temperature", 34}}}});
                        delta(103, {{"heater_bed", {{"temperature", 35}}}});
                    }
                    if (options.canvas_delta_during_storage_read)
                        delta(++delta_id, {{"canvas_info", {{"active_tray_id", 0}, {"canvas_list", connected_canvas(0)}}}});
                    if (!options.answer_optional)
                        continue;
                    if (options.wait_for_storage_release && !until([&] { return seen->release_storage == seen->storage_reads; }))
                        throw std::runtime_error("Test did not release the storage reply");
                    result["internal"] = {{"total_bytes", 1024000}, {"used_bytes", 1024}};
                    break;
                case 2005:
                    ++seen->canvas_reads;
                    if (options.canvas_delta_before_first_canvas && seen->canvas_reads == 1)
                        delta(++delta_id, {{"canvas_info", {{"active_tray_id", 0}, {"canvas_list", connected_canvas(0)}}}});
                    if (options.tray_before_second_canvas && seen->canvas_reads == 2)
                        delta(++delta_id, {{"canvas_info", {{"active_tray_id", 1}, {"canvas_list", connected_canvas(1)}}}});
                    if (options.new_job_before_canvas && seen->canvas_reads == options.new_job_before_canvas)
                        delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 2075}}}, {"print_status", {{"uuid", "jobC"}}}});
                    if (!options.answer_optional || (options.drop_later_canvas && seen->canvas_reads > 1))
                        continue;
                    if (options.refuse_first_canvas && seen->canvas_reads == 1) {
                        result["error_code"] = 1;
                        break;
                    }
                    if (options.refuse_later_canvas && seen->canvas_reads > 1) {
                        result["error_code"] = 1;
                        break;
                    }
                    {
                        const bool later = seen->canvas_reads > 1 && seen->canvas_reads != options.late_canvas;
                        int tray         = later ? options.later_canvas_tray : options.canvas_tray;
                        if (options.new_job_before_canvas && seen->canvas_reads > options.new_job_before_canvas)
                            tray = -1;
                        // A tray in the toolhead is one of a plugged CANVAS; the printer keeps the tray of an unplugged one,
                        // which counts for none.
                        result["canvas_info"] = {{"active_tray_id", tray},
                                                 {"canvas_list", tray >= 0 ? connected_canvas(tray) : json::array({{{"connected", 0}}})}};
                    }
                    break;
                case 1046: {
                    std::lock_guard<std::mutex> lock(seen->mutex);
                    seen->layer_params.push_back(req.at("params"));
                    ++seen->layer_reads;
                    result["layer"] = 37;
                    break;
                }
                case 1021: // pause, stop and resume
                case 1022:
                case 1023: {
                    std::lock_guard<std::mutex> lock(seen->mutex);
                    seen->job_commands.push_back({{"method", method}, {"params", req.value("params", json::object())}});
                    if (options.hold_job_answer) {
                        held_command = req;
                        continue;
                    }
                    break;
                }
                case 9033: // The command answers successfully while the session is repairing a gap.
                    delta_id += 2;
                    delta(delta_id, {{"heater_bed", {{"temperature", 36}}}});
                    [[fallthrough]];
                case 9032:
                    held_command["result"] = req.at("params");
                    publish(peer, client + "api_response", held_command);
                    break;
                case 9000: ++seen->unanswered; continue;
                case 9001: result.erase("error_code"); break;
                case 9002: result["error_code"] = 1026; break;
                case 9003: return; // Drop the connection without an answer.
                case 9004:         // A delta followed by a gap. An attribute change has its own sequence.
                    delta(++delta_id, {{"heater_bed", {{"temperature", 35}}}});
                    publish(peer, root + "api_status", {{"method", 6008}, {"id", 1}, {"result", json::object()}});
                    delta_id += 2;
                    delta(delta_id, {{"heater_bed", {{"temperature", 36}}}});
                    delta(++delta_id, {{"heater_bed", {{"temperature", 42}}}});
                    break;
                case 9005:
                    for (const int sub_status : {1150, 1166, 2075}) {
                        json frame = {{"machine_status", {{"status", 2}, {"sub_status", sub_status}}},
                                      {"print_status", {{"uuid", "job1"}, {"filename", "sample.gcode"}}}};
                        publish(peer, root + "api_status", {{"method", 6000}, {"id", ++delta_id}, {"result", frame}});
                    }
                    break;
                case 9006: result["error_code"] = 0.0; break;
                case 9009: // A colour change loads tray 0: the delta carries the tray and the whole list.
                    delta(++delta_id, {{"canvas_info", {{"active_tray_id", 0}, {"canvas_list", connected_canvas(0)}}}});
                    break;
                case 9011: // A delta that carries the tray alone.
                    delta(++delta_id, {{"canvas_info", {{"active_tray_id", 1}}}});
                    break;
                case 9012: // A manual filament load starts, then a gap.
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 1150}}}});
                    delta_id += 2;
                    delta(delta_id, {{"heater_bed", {{"temperature", 36}}}});
                    break;
                case 9013: // The print goes on.
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 2075}}}});
                    break;
                case 9014: // A new job prepares, then prints, without reporting a tray.
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 1045}}}, {"print_status", {{"uuid", "jobB"}}}});
                    delta(++delta_id, {{"machine_status", {{"sub_status", 2075}}}});
                    break;
                case 9015: // A new job loads tray 2 in its preparation, then prints.
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 1045}}}, {"print_status", {{"uuid", "jobB"}}}});
                    delta(++delta_id, {{"canvas_info", {{"active_tray_id", 2}, {"canvas_list", connected_canvas(2)}}}});
                    delta(++delta_id, {{"machine_status", {{"sub_status", 2075}}}});
                    break;
                case 9016: // The tray leaves the toolhead.
                    delta(++delta_id, {{"canvas_info", {{"active_tray_id", -1}}}});
                    break;
                case 9017: // A delta, then a gap.
                    delta(++delta_id, {{"heater_bed", {{"temperature", 35}}}});
                    delta_id += 2;
                    delta(delta_id, {{"heater_bed", {{"temperature", 36}}}});
                    break;
                case 9018: // A new job prepares without reporting a tray.
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 1045}}}, {"print_status", {{"uuid", "jobB"}}}});
                    break;
                case 9019: // A filament load, then an unload, from the printer's panel (sniff of 2026-11-30): their
                           // sub statuses, the nozzle heating (1045/1066) included, then Idle.
                    for (const auto& [status, subs] : std::vector<std::pair<int, std::vector<int>>>{
                             {3, {1150, 1151, 1045, 1066, 1045, 1066, 1152, 1153, 1154, 1155, 1156, 1157}},
                             {4, {1160, 1161, 1045, 1066, 1162, 1163, 1164, 1165}}}) {
                        delta(++delta_id, {{"machine_status", {{"status", status}}}});
                        for (const int sub_status : subs)
                            delta(++delta_id, {{"machine_status", {{"sub_status", sub_status}}}});
                        delta(++delta_id, {{"machine_status", {{"status", 1}, {"sub_status", 0}}}});
                    }
                    break;
                case 9020: // A delta, a gap, then jobB begins before the full status that repairs the gap is answered.
                    delta(++delta_id, {{"heater_bed", {{"temperature", 35}}}});
                    delta_id += 2;
                    delta(delta_id, {{"heater_bed", {{"temperature", 36}}}});
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 2075}}}, {"print_status", {{"uuid", "jobB"}}}});
                    seen->job_b_began = true;
                    break;
                case 9023: // A delta, a gap, then a CANVAS change before the full status that repairs the gap is answered.
                    delta(++delta_id, {{"heater_bed", {{"temperature", 35}}}});
                    delta_id += 2;
                    delta(delta_id, {{"heater_bed", {{"temperature", 36}}}});
                    delta(++delta_id, {{"canvas_info", {{"active_tray_id", 1}}}});
                    break;
                case 9024: // A delta, a gap, then the print ends before the full status that repairs the gap is answered.
                    delta(++delta_id, {{"heater_bed", {{"temperature", 35}}}});
                    delta_id += 2;
                    delta(delta_id, {{"heater_bed", {{"temperature", 36}}}});
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 2077}}}});
                    break;
                case 9025: // jobB is named, for the full statuses too.
                    seen->job_b_began = true;
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 2075}}}, {"print_status", {{"uuid", "jobB"}}}});
                    break;
                case 9026: // A delta, a gap, then jobB prints before the full status that repairs the gap is answered.
                    delta(++delta_id, {{"heater_bed", {{"temperature", 35}}}});
                    delta_id += 2;
                    delta(delta_id, {{"heater_bed", {{"temperature", 36}}}});
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 2075}}}, {"print_status", {{"uuid", "jobB"}}}});
                    break;
                case 9027: // A print prepares, without a uuid of its own.
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 1045}}}});
                    break;
                case 9028: // A delta, a gap, then the print ends and another, whose uuid is lost, prints before the full status
                           // that repairs the gap is answered.
                    delta(++delta_id, {{"heater_bed", {{"temperature", 35}}}});
                    delta_id += 2;
                    delta(delta_id, {{"machine_status", {{"status", 1}, {"sub_status", 0}}}, {"print_status", {{"uuid", ""}}}});
                    delta(++delta_id, {{"machine_status", {{"status", 2}, {"sub_status", 2075}}}});
                    break;
                case 9029: // A gap, then a delta that says the params.
                    delta_id += 2;
                    delta(delta_id, req.at("params"));
                    break;
                case 9030: // A delta without an id that says the params.
                    delta_without_id(req.at("params"));
                    break;
                case 9031: // A delta that says the params.
                    delta(++delta_id, req.at("params"));
                    break;
                case 1061:
                    ++seen->spool_reads;
                    if (options.drop_spool)
                        continue;
                    result = options.refuse_spool ? json{{"error_code", 1}} : options.spool_answer;
                    if (!options.later_spool_answer.is_null() && seen->spool_reads >= options.later_spool_from)
                        result = options.later_spool_answer;
                    if (!options.delta_before_spool.is_null() && seen->spool_reads == options.delta_before_spool_read)
                        delta(++delta_id, options.delta_before_spool);
                    break;
                case 9021: // The printer stops reading, as on a stalled link.
                    until([&] { return seen->release_reads.load(); }, 20s);
                    continue;
                case 9022: ++seen->large_requests; continue;
                case 9008: // The printer files an upload, without a job.
                    delta(++delta_id, {{"machine_status", {{"status", 11}, {"sub_status", 3000}}}});
                    break;
                }
                const json reply{{"id", req.at("id")}, {"method", method == 9007 ? 9999 : method}, {"result", result}};
                if ((method == 1002 && seen->full_reads == options.late_full) ||
                    (method == 2005 && seen->canvas_reads == options.late_canvas) ||
                    (method == 1061 && seen->spool_reads == options.late_spool)) {
                    if (!options.gap_before_late) {
                        late_replies[method] = reply;
                        if (options.late_fails)
                            late_replies[method]["result"] = {{"error_code", 1}};
                        continue;
                    }
                    if (!options.late_without_id.is_null()) {
                        delta_without_id(options.late_without_id);
                    } else {
                        delta(++delta_id, {{"heater_bed", {{"temperature", 35}}}});
                        delta_id += 2;
                        delta(delta_id, {{"heater_bed", {{"temperature", 36}}}});
                    }
                }
                publish(peer, client + "api_response", reply);
                if (const auto late = late_replies.extract(method); !late.empty()) {
                    if (options.new_job_before_late)
                        delta(++delta_id,
                              {{"machine_status", {{"status", 2}, {"sub_status", 1045}}}, {"print_status", {{"uuid", "jobC"}}}});
                    publish(peer, client + "api_response", late.mapped());
                }
                if (options.delta_after_resync && method == 1002 && seen->full_reads == 2)
                    delta(++delta_id, {{"extruder", {{"temperature", 61}}}});
            }
        } catch (const boost::system::system_error&) {
            // shutdown() ends the WebSocket without waiting for the fake printer.
        }
    };
}

Slic3r::ElegooCC2Timings timings()
{
    Slic3r::ElegooCC2Timings t;
    t.tick          = 5ms;
    t.app_ping      = 25ms;
    t.pong_timeout  = 320ms;
    t.heartbeat     = 40ms;
    t.rpc_default   = 250ms;
    t.reconnect_min = 25ms;
    t.reconnect_max = 50ms;
    return t;
}

// Allow the broker time to exchange the preflight, command and first transition even on a busy runner.
Slic3r::ElegooCC2Timings command_timings()
{
    auto t = timings();
    t.rpc_default  = 750ms;
    t.pong_timeout = 2s;
    return t;
}

struct Printer
{
    std::shared_ptr<Observations> seen = std::make_shared<Observations>();
    HttpServer http;
    Broker broker;
    std::shared_ptr<Session> session;

    explicit Printer(Options o = {}, unsigned connections = 1, Slic3r::ElegooCC2Timings t = timings())
        : http([o](const auto&, std::size_t n) {
            json info = {{"sn", n && o.replace_serial ? new_serial : serial}, {"machine_model", o.model}};
            if (o.version != "omit")
                info["software_version"]["ota_version"] = o.version;
            HttpServer::Response response{static_cast<boost::beast::http::status>(o.http_status), 11};
            response.body() = json{{"error_code", 0}, {"system_info", info}}.dump();
            return response;
        })
        , broker(broker_script(o, seen), Broker::Handshake::Accept, connections)
    {
        Session::Callbacks cb;
        cb.on_status = [s = seen](std::uint64_t gen, json status) {
            std::lock_guard<std::mutex> lock(s->mutex);
            s->callbacks[gen].push_back("status");
            s->statuses.push_back(std::move(status));
        };
        cb.on_connect = [s = seen](std::uint64_t gen, bool ok, std::string reason) {
            std::lock_guard<std::mutex> lock(s->mutex);
            if (ok) {
                s->callbacks[gen].push_back("connect");
                ++s->connects;
            } else {
                s->failures.push_back(std::move(reason));
            }
        };
        cb.on_spool = [s = seen](std::uint64_t gen, json spool) {
            std::lock_guard<std::mutex> lock(s->mutex);
            s->callbacks[gen].push_back("spool");
            s->spools.push_back(std::move(spool));
        };
        cb.on_canvas = [s = seen](std::uint64_t gen, json canvas) {
            std::lock_guard<std::mutex> lock(s->mutex);
            s->callbacks[gen].push_back("canvas");
            ++s->canvases;
            if (canvas.is_null())
                ++s->null_canvases;
            s->canvas_results.push_back(std::move(canvas));
        };
        session = Session::start({"device", "127.0.0.1", http.port(), token}, broker.port(), client_id, std::move(cb), t);
    }

    ~Printer() { session->shutdown(); }
    void finish()
    {
        session->shutdown();
        CHECK_NOTHROW(broker.join());
    }
    bool connected() const
    {
        return until([&] { return seen->connects > 0 && session->ready(); });
    }
    std::future<json> call(int method, std::chrono::milliseconds timeout = 1s) { return session->rpc(method, json::object(), timeout); }
    std::future<json> send_job_command(int method, Clock::time_point deadline)
    {
        auto command = session->rpc(method, {}, 1s, Session::Guard{session->generation(), "jobA", deadline});
        REQUIRE(until([&] { return seen->commands().size() == 1; }));
        return command;
    }
    std::vector<json> spools()
    {
        std::lock_guard<std::mutex> lock(seen->mutex);
        return seen->spools;
    }
};

// The external spool as the CC2 answers a read of it (method 1061; no-CANVAS check run 2, 2026-12-16, sniff line 132).
const json SPOOL_1061 = json::parse(R"({"error_code":0,"mono_filament_info":{"brand":"ELEGOO","filament_code":"0x0001",
"filament_color":"#FFFFFF","filament_name":"PLA","filament_type":"PLA","max_nozzle_temp":2300,"min_nozzle_temp":1900,"status":0,
"tray_id":0}})");
// The CANVAS unplugged on a running printer (same check, sniff line 545).
const json UNPLUG_6000 = json::parse(
    R"({"canvas_info":{"canvas_list":[{"canvas_id":0,"connected":0,"tray_list":[]}]},"external_device":{"type":"0"}})");
} // namespace

TEST_CASE("A session connects, registers and exposes the validated printer identity", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    REQUIRE(p.session->system_info());
    CHECK(p.session->system_info()->sn == serial);
    CHECK(p.session->system_info()->machine_model == "Centauri Carbon 2");
    CHECK(p.session->system_info()->ota_version == "02.01.01.13");
    CHECK(p.session->generation() != 0);
    CHECK(p.session->sn() == serial);
    CHECK(p.session->status_snapshot().raw_status() == 1);
    auto requests = p.http.requests();
    REQUIRE(requests.size() == 1);
    CHECK(requests.front().method() == boost::beast::http::verb::get);
    CHECK(requests.front().target() == "/system/info?X-Token=SecretX0098");
    CHECK(requests.front().find("X-Token") == requests.front().end());
    const std::vector<std::string> expected{"elegoo/PrinterSN09/api_status", "elegoo/PrinterSN09/orca10abcd/api_response",
                                            "elegoo/PrinterSN09/orca10abcd/register_response"};
    {
        std::lock_guard<std::mutex> lock(p.seen->mutex);
        auto filters = p.seen->filters;
        std::sort(filters.begin(), filters.end());
        CHECK(filters == expected);
        CHECK(p.seen->passwords == std::vector<std::string>{token});
    }
    p.session->shutdown();
    CHECK_FALSE(p.session->system_info());
    CHECK(p.session->generation() == 0);
    CHECK(p.session->status_snapshot().raw_status() == -1);
    p.finish();
}

TEST_CASE("Each generation announces connection before its initial CANVAS, external spool and status callbacks", "[ElegooCC2Session]")
{
    Options o;
    o.answer_optional          = GENERATE(true, false);
    o.wait_for_storage_release = true;
    auto t                     = timings();
    t.rpc_default              = 650ms;
    Printer p(o, 2, t);
    // An unanswered initial CANVAS read is reported too, as null. The external spool read answers either way.
    const std::vector<std::string> expected{"connect", "canvas", "spool", "status"};
    for (unsigned attempt = 1; attempt <= 2; ++attempt) {
        REQUIRE(until([&] { return p.seen->storage_reads == attempt; }));
        CHECK_FALSE(p.session->ready());
        CHECK(p.session->generation() == 0);
        CHECK(p.session->status_snapshot().raw_status() == -1);
        auto premature = p.call(9010);
        CHECK(premature.wait_for(0ms) == std::future_status::ready);
        p.seen->release_storage = attempt;
        CHECK_THROWS_AS(premature.get(), std::runtime_error);
        REQUIRE(until([&] { return p.seen->connects == attempt; }));
        const auto gen = p.session->generation();
        REQUIRE(gen != 0);
        REQUIRE(until([&] { return p.seen->events_for(gen).size() >= expected.size(); }));
        auto events = p.seen->events_for(gen);
        events.resize(expected.size());
        CHECK(events == expected);
        if (attempt == 1)
            CHECK_THROWS_AS(p.call(9003).get(), std::runtime_error);
    }
    p.finish();
}

TEST_CASE("A full status timeout in the tick that settles the initial reads suppresses connection and status callbacks",
          "[ElegooCC2Session]")
{
    Options o;
    o.answer_optional          = false;
    o.gap_during_initial_reads = true;
    o.hold_resync              = true;
    // All three pending reads expire before the first tick. The required resync has the last request ID.
    auto t         = timings();
    t.tick         = 750ms;
    t.pong_timeout = 3s;
    Printer p(o, 1, t);
    REQUIRE(until([&] { return p.seen->full_reads == 2; }));
    REQUIRE(until([&] { return p.http.requests().size() >= 2; }));
    CHECK(p.seen->connects == 0);
    CHECK(p.seen->pushes().empty());
    p.finish();
}

TEST_CASE("A session requires full status and tolerates unanswered optional reads", "[ElegooCC2Session]")
{
    Options options;
    SECTION("A missing full status prevents readiness")
    {
        options.answer_full = false;
        Printer p(options);
        REQUIRE(until([&] { return p.http.requests().size() >= 2; }));
        CHECK_FALSE(p.session->ready());
        CHECK(p.seen->pushes().empty());
        p.finish();
    }
    SECTION("Unanswered storage and CANVAS reads allow connection")
    {
        options.answer_optional = false;
        Printer p(options);
        REQUIRE(p.connected());
        REQUIRE(until([&] { return p.seen->null_canvases == 1; }));
        CHECK(p.seen->canvases == 1);
        p.finish();
    }
}

TEST_CASE("A registration answered with already registered counts as registered", "[ElegooCC2Session]")
{
    Options options;
    options.registration = "already registered";
    Printer p(options);
    CHECK(p.connected());
    CHECK(p.seen->registrations == 1);
    p.finish();
}

TEST_CASE("Too many clients retries after at least 30 seconds instead of giving up", "[ElegooCC2Session]")
{
    // The printer frees a registration about a minute after its client's last request.
    CHECK(Slic3r::ElegooCC2Timings{}.too_many_clients_retry >= 30s);

    log_test::LogCapture log;
    Options options;
    options.full_for         = 1;
    auto t                   = timings();
    t.too_many_clients_retry = 400ms;
    // The fake printer serves one connection at a time: the retry connects only after the refused one is closed.
    Printer p(options, 2, t);
    // The refusal stays in the record however late the test thread looks, and the retry may have connected already.
    REQUIRE(until([&] { return p.seen->failure() == "too_many_clients"; }));
    REQUIRE(until([&] { return p.seen->connects == 1; }, 2s));
    CHECK(p.session->ready());
    CHECK(p.seen->registrations == 2);
    CHECK(log.count("too_many_clients, retry in 400 ms") == 1);
    {
        std::lock_guard<std::mutex> lock(p.seen->mutex);
        CHECK(p.seen->mqtt_clients == std::vector<std::string>{client_id, client_id});
        // The whole retry interval passes between the refused registration and the next, although the reconnect
        // backoff is far shorter. A slow test machine can only make the gap longer.
        REQUIRE(p.seen->registered.size() == 2);
        CHECK(p.seen->registered[1] - p.seen->registered[0] >= t.too_many_clients_retry);
    }
    p.finish();
}

TEST_CASE("Shutting down while waiting to retry after too many clients ends at once", "[ElegooCC2Session]")
{
    Options options;
    options.full_for = 1;
    Printer p(options); // the default 30-second retry
    REQUIRE(until([&] { return p.seen->failure() == "too_many_clients"; }));
    const auto start = Clock::now();
    p.session->shutdown();
    CHECK(Clock::now() - start < 1s);
    CHECK(p.http.requests().size() == 1);
    CHECK(p.seen->registrations == 1);
    p.finish();
}

TEST_CASE("The session keeps its registration alive with a request at least every 30 seconds", "[ElegooCC2Session]")
{
    // The printer drops a registration about a minute after its client's last request. The application PING counts
    // as one: on the printer a read after 100 s of PINGs alone was still answered.
    CHECK(Slic3r::ElegooCC2Timings{}.app_ping <= 30s);

    auto t     = timings();
    t.app_ping = 100ms;
    Printer p({}, 1, t);
    REQUIRE(p.connected());
    // Ten requests after the session went idle, as the fake printer timed them: the test thread only waits for them.
    const auto idle      = Clock::now();
    const auto requested = [&] {
        std::vector<Clock::time_point> marks{idle};
        std::lock_guard<std::mutex> lock(p.seen->mutex);
        for (const auto at : p.seen->requests)
            if (at >= idle)
                marks.push_back(at);
        return marks;
    };
    REQUIRE(until([&] { return requested().size() > 10; }, 5s));
    const std::vector<Clock::time_point> marks = requested();
    // As every 30 s for the printer's 10-second period: no gap reaches three periods.
    Clock::duration longest{};
    for (std::size_t i = 1; i < marks.size(); ++i)
        longest = std::max(longest, marks[i] - marks[i - 1]);
    CHECK(longest < 3 * t.app_ping);
    CHECK(p.seen->registrations == 1);
    p.finish();
}

TEST_CASE("A 401 is terminal and reported as unauthorized", "[ElegooCC2Session]")
{
    Options o;
    o.http_status = 401;
    Printer p(o);
    REQUIRE(until([&] { return p.seen->failure() == "unauthorized"; }));
    CHECK_FALSE(until([&] { return p.http.requests().size() > 1; }, 3 * timings().reconnect_max));
    CHECK(p.seen->registrations == 0);
    p.finish();
}

TEST_CASE("An incompatible model or missing firmware ends the session before registration", "[ElegooCC2Session]")
{
    Options o;
    o.version = GENERATE("omit", "", "02.01.01.13");
    if (!o.version.empty() && o.version != "omit")
        o.model = "Centauri Carbon";
    Printer p(o);
    REQUIRE(until([&] { return p.seen->failure() == "not_cc2"; }));
    CHECK(p.seen->registrations == 0);
    p.finish();
}

TEST_CASE("Application PING uses the client topic and PONG keeps the session alive", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    const auto gen = p.session->generation();
    CHECK_FALSE(until([&] { return !p.session->ready(); }, 2 * timings().pong_timeout));
    CHECK(p.session->generation() == gen);
    CHECK(p.seen->pings >= 3);
    p.finish();
}

TEST_CASE("A missing PONG reconnects with the same client id", "[ElegooCC2Session]")
{
    Options o;
    o.pong = false;
    Printer p(o, 2);
    REQUIRE(p.connected());
    const auto gen = p.session->generation();
    REQUIRE(until([&] { return p.seen->connects == 2; }));
    CHECK(p.session->generation() > gen);
    {
        std::lock_guard<std::mutex> lock(p.seen->mutex);
        const std::vector<std::string> expected{client_id, client_id};
        CHECK(p.seen->mqtt_clients == expected);
    }
    p.finish();
}

TEST_CASE("A reconnect to another serial number starts a new generation and fails pending calls", "[ElegooCC2Session]")
{
    Options o;
    o.replace_serial = true;
    Printer p(o, 2);
    REQUIRE(p.connected());
    const auto gen = p.session->generation();
    auto pending   = p.call(9000);
    auto dropped   = p.call(9003);
    REQUIRE(until([&] { return p.seen->connects == 2; }));
    CHECK_THROWS_AS(pending.get(), std::runtime_error);
    CHECK_THROWS_AS(dropped.get(), std::runtime_error);
    CHECK(p.session->generation() > gen);
    CHECK(p.session->sn() == new_serial);
    CHECK(p.seen->canvas_reads == 2);
    CHECK(p.seen->unanswered == 1);
    p.finish();
}

TEST_CASE("A call times out and an invalid error code or mismatched method fails the call", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    auto pending = p.call(9000, 90ms);
    REQUIRE(pending.wait_for(500ms) == std::future_status::ready);
    CHECK_THROWS_AS(pending.get(), Session::Timeout);
    for (const int method : {9001, 9006, 9007}) {
        CAPTURE(method);
        auto invalid = p.call(method);
        REQUIRE(invalid.wait_for(300ms) == std::future_status::ready);
        CHECK_THROWS_AS(invalid.get(), Session::BadReply);
    }
    CHECK(p.call(9010).get() == json{{"error_code", 0}});
    p.finish();
}

TEST_CASE("A full status answer without a valid status fails the caller's read and keeps the session", "[ElegooCC2Session]")
{
    Options o;
    o.malformed_later_full = true;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(p.session->status_snapshot().raw_status() == 1); // the cached Idle

    auto read = p.call(1002);
    REQUIRE(read.wait_for(1s) == std::future_status::ready);
    CHECK_THROWS_AS(read.get(), Session::BadReply);
    CHECK(p.session->ready());
    p.finish();
}

TEST_CASE("A guarded call is sent only while its generation, job and deadline hold", "[ElegooCC2Session]")
{
    Options o;
    o.later_job = job_report(2, 2075, "job1", "printing");
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9005).get(); // the printer reports job1
    REQUIRE(until([&] { return p.session->status_snapshot().job_uuid() == "job1"; }));
    const auto gen   = p.session->generation();
    const auto later = Clock::now() + 5s;
    // The relative timeout stays positive throughout: only the guard's deadline may end these calls.
    auto guarded = [&](Session::Guard guard) { return p.session->rpc(9000, json::object(), 5s, std::move(guard)); };

    auto sent = guarded({gen, "job1", later});
    REQUIRE(until([&] { return p.seen->unanswered == 1; }));

    const Session::Guard other_job{gen, "job0", later}, no_job{gen, "", later}, other_generation{gen + 1, "job1", later};
    for (const auto& guard : {other_job, no_job, other_generation}) {
        CAPTURE(guard.generation, guard.job_uuid);
        auto stale = guarded(guard);
        REQUIRE(stale.wait_for(0ms) == std::future_status::ready);
        CHECK_THROWS_AS(stale.get(), Session::Stale);
    }
    // A passed deadline is a timeout, whether or not the job still matches.
    for (const std::string job : {"job1", "job0"}) {
        CAPTURE(job);
        auto expired = guarded({gen, job, Clock::now() - 1ms});
        REQUIRE(expired.wait_for(0ms) == std::future_status::ready);
        CHECK_THROWS_AS(expired.get(), Session::Timeout);
    }
    CHECK_FALSE(until([&] { return p.seen->unanswered > 1; }, 200ms));

    // A deadline that is still ahead ends the call itself.
    auto bounded = guarded({gen, "job1", Clock::now() + 100ms});
    REQUIRE(bounded.wait_for(600ms) == std::future_status::ready);
    CHECK_THROWS_AS(bounded.get(), Session::Timeout);
    p.finish();
}

TEST_CASE("A job command is sent only when a full status read for it shows its job running", "[ElegooCC2Session]")
{
    // What the printer reports by then. The session has seen no delta of it, so its own status allows each command.
    const auto [method, status, sub_status, uuid, state, sent] = GENERATE(table<int, int, json, std::string, std::string, bool>({
        {1021, 2, 2075, "jobA", "printing", true},
        {1022, 2, 0, "jobA", "", true},            // just begun
        {1022, 2, 1045, "jobA", "printing", true}, // heating
        {1022, 2, 2502, "jobA", "paused", true},
        {1023, 2, 2502, "jobA", "paused", true},
        {1023, 2, 2505, "jobA", "paused", true},
        {1021, 2, 2075, "jobB", "printing", false}, // another job
        {1022, 2, 2075, "jobB", "printing", false},
        {1023, 2, 2502, "jobB", "paused", false},
        {1021, 1, 0, "", "complete", false}, // idle
        {1022, 1, 0, "", "complete", false},
        {1023, 1, 0, "", "complete", false},
        {1022, 1, 0, "jobA", "", false},
        {1022, 1, 2075, "jobA", "", false}, // idle over the print's last phase
        {1022, 2, 2077, "jobA", "printing", false},
        {1022, 2, 2504, "jobA", "", false}, // stopped
        {1022, 14, 0, "jobA", "", false},
        {1022, 3, 1150, "jobA", "", false},          // a filament load from the panel
        {1022, 15, 0, "jobA", "paused", false},      // recovering from a power loss
        {1022, 2, 2075, "jobA", "complete", false},  // over, or just begun and still with the state of the print before
        {1022, 2, 2075, "jobA", "cancelled", false}, // a state no printer was seen to report
        {1023, 2, 2075, "jobA", "printing", false},  // nothing to resume
        {1023, 2, 2501, "jobA", "paused", false},    // still pausing
        {1023, 2, json(), "jobA", "paused", false},  // the session's own status keeps 2502
    }));
    CAPTURE(method, status, sub_status.dump(), uuid, state);
    Options o;
    o.first_job = job_report(2, 2502, "jobA", "paused");
    o.later_job = job_report(status, sub_status, uuid, state);
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(p.session->status_snapshot().resumable());
    auto command = p.session->rpc(method, json::object(), 1s, Session::Guard{p.session->generation(), "jobA", Clock::now() + 1s});
    if (sent)
        CHECK_NOTHROW(command.get());
    else
        CHECK_THROWS_AS(command.get(), Session::Stale);
    CHECK(p.seen->full_reads == 2);
    std::vector<json> arrived;
    if (sent)
        arrived.push_back({{"method", method}, {"params", json::object()}});
    CHECK(p.seen->commands() == arrived);
    CHECK(p.session->status_snapshot().job_uuid() == uuid); // the answer counts for the status as well
    p.finish();
}

TEST_CASE("A CC2 session rejects a job command limit shorter than the default deadline", "[ElegooCC2Session]")
{
    auto t = timings();
    t.job_command_limit = GENERATE(0ms, 1ms);
    CHECK_THROWS_AS(Session::start({"device", "127.0.0.1", "0", token}, "0", client_id, {}, t), std::invalid_argument);
}

TEST_CASE("A sent job command follows its own transition until the answer or the target", "[ElegooCC2Session]")
{
    // CC2, 2026-12-21. Scale the 10 s deadline to 750 ms. Only changes of phase carry sub_status.
    const auto [method, transition, target] = GENERATE(table<int, int, int>({{1021, 2501, 2502}, {1023, 2401, 2075}, {1022, 2503, 2504}}));
    CAPTURE(method);
    Options o;
    o.first_job = o.later_job = method == 1023 ? job_report(2, 2502, "jobA", "paused") : job_report(2, 2075, "jobA", "printing");
    o.hold_job_answer = true;
    const auto t = command_timings();
    Printer p(o, 1, t);
    REQUIRE(p.connected());
    const auto deadline = Clock::now() + t.rpc_default;
    auto command = p.send_job_command(method, deadline);
    const auto phase = [&](int sub) { (void) p.session->rpc(9031, {{"machine_status", {{"sub_status", sub}}}}, 1s).get(); };
    const auto answer = [&](int error) { (void) p.session->rpc(9032, {{"error_code", error}}, 1s).get(); };
    phase(transition);
    if (method == 1021)
        (void) p.session->rpc(9031, {{"print_status", {{"state", "paused"}}}}, 1s).get();
    SECTION("The printer answers only when it has finished")
    {
        // Resume stayed at 2401 with state paused until 2402 and the answer at 18.2 s, before 2075.
        REQUIRE(command.wait_until(deadline + 615ms) == std::future_status::timeout);
        if (method == 1023)
            phase(2402);
        answer(0);
        CHECK(command.get().at("error_code") == 0);
    }
    if (method == 1023) {
        SECTION("Reheating after the initial deadline keeps the command alive through printing")
        {
            REQUIRE(command.wait_until(deadline + 100ms) == std::future_status::timeout);
            phase(1045);
            phase(1066);
            phase(2402);
            REQUIRE(command.wait_for(0ms) == std::future_status::timeout);
            phase(2075);
            REQUIRE(command.wait_for(0ms) == std::future_status::ready);
            answer(0);
            CHECK(command.get().at("error_code") == 0);
        }
        SECTION("Disconnect ends the extended wait")
        {
            REQUIRE(command.wait_until(deadline + 100ms) == std::future_status::timeout);
            CHECK_THROWS_AS(p.call(9003).get(), std::runtime_error);
            REQUIRE(command.wait_for(1s) == std::future_status::ready);
            CHECK_THROWS_AS(command.get(), std::runtime_error);
        }
    }
    SECTION("The target wins over a later answer")
    {
        phase(target);
        REQUIRE(command.wait_for(0ms) == std::future_status::ready);
        CHECK(command.get().at("error_code") == 0);
        answer(1);
        CHECK(p.session->ready());
    }
    SECTION("An error during the transition is still a refusal")
    {
        answer(1);
        CHECK_THROWS_AS(command.get(), Session::PrinterError);
    }
    SECTION("A new job reaching the target cannot complete the command")
    {
        (void) p.session->rpc(9031, job_report(2, target, "jobB", "printing"), 1s).get();
        answer(0);
        CHECK_THROWS_AS(command.get(), Session::Stale);
    }
    p.finish();
}

TEST_CASE("A sent job command that returns to its starting state after a transition is refused", "[ElegooCC2Session]")
{
    const auto [method, transition, returned] = GENERATE(table<int, int, int>({{1023, 2401, 2502}, {1023, 2402, 2505}, {1021, 2501, 2075}}));
    CAPTURE(method, transition, returned);
    Options o;
    o.first_job = o.later_job = method == 1023 ? job_report(2, 2502, "jobA", "paused") : job_report(2, 2075, "jobA", "printing");
    o.hold_job_answer = true;
    Printer p(o, 1, command_timings());
    REQUIRE(p.connected());
    auto command = p.send_job_command(method, Clock::now() + 1s);
    const auto phase = [&](int sub) { (void) p.session->rpc(9031, {{"machine_status", {{"sub_status", sub}}}}, 1s).get(); };
    phase(method == 1023 ? 2502 : 2075); // a repeated initial state alone is not a refusal
    REQUIRE(command.wait_for(0ms) == std::future_status::timeout);
    phase(transition);
    if (returned == 2502)
        phase(2501); // pausing again, still in progress
    REQUIRE(command.wait_for(0ms) == std::future_status::timeout);
    phase(returned);
    REQUIRE(command.wait_for(0ms) == std::future_status::ready);
    (void) p.session->rpc(9032, {{"error_code", 0}}, 1s).get(); // a late success cannot change the result
    CHECK_THROWS_AS(command.get(), Session::Stale);
    p.finish();
}

TEST_CASE("A sent job command without its transition keeps the original deadline", "[ElegooCC2Session]")
{
    Options o;
    o.first_job = o.later_job = job_report(2, 2075, "jobA", "printing");
    o.hold_job_answer = true;
    Printer p(o, 1, command_timings());
    REQUIRE(p.connected());
    const auto deadline = Clock::now() + command_timings().rpc_default;
    auto command = p.send_job_command(1021, deadline);
    if (GENERATE(true, false))
        (void) p.session->rpc(9031, {{"machine_status", {{"sub_status", 2401}}}}, 1s).get(); // not pausing
    REQUIRE(command.wait_until(deadline + 150ms) == std::future_status::ready);
    CHECK(Clock::now() >= deadline);
    CHECK_THROWS_AS(command.get(), Session::Timeout);
    p.finish();
}

TEST_CASE("A sent job command has a fixed limit even if the transition repeats", "[ElegooCC2Session]")
{
    Options o;
    o.first_job = o.later_job = job_report(2, 2502, "jobA", "paused");
    o.hold_job_answer = true;
    auto t = command_timings();
    t.job_command_limit = 1500ms;
    Printer p(o, 1, t);
    REQUIRE(p.connected());
    const auto start = Clock::now();
    auto command = p.send_job_command(1023, start + t.rpc_default);
    const auto sent = Clock::now();
    (void) p.session->rpc(9031, {{"machine_status", {{"sub_status", 2401}}}}, 1s).get();
    REQUIRE(command.wait_until(start + t.rpc_default + 100ms) == std::future_status::timeout);
    if (GENERATE(true, false))
        (void) p.session->rpc(9031, {{"machine_status", {{"sub_status", 2402}}}}, 1s).get();
    REQUIRE(command.wait_until(sent + t.job_command_limit + 150ms) == std::future_status::ready);
    CHECK(Clock::now() >= start + t.job_command_limit);
    CHECK_THROWS_AS(command.get(), Session::Timeout);
    p.finish();
}

TEST_CASE("A sent job command to stop also accepts finish and idle for its run", "[ElegooCC2Session]")
{
    const auto ended = GENERATE(job_report(2, 2077, "jobA", "printing"), job_report(1, 0, "", ""), job_report(1, 0, "jobA", "complete"),
                                json{{"machine_status", {{"status", 1}}}, {"print_status", {{"uuid", ""}}}});
    Options o;
    o.first_job = o.later_job = job_report(2, 2075, "jobA", "printing");
    o.hold_job_answer = true;
    Printer p(o, 1, command_timings());
    REQUIRE(p.connected());
    auto command = p.send_job_command(1022, Clock::now() + 1s);
    (void) p.session->rpc(9031, ended, 1s).get();
    REQUIRE(command.wait_for(0ms) == std::future_status::ready);
    CHECK(command.get().at("error_code") == 0);
    p.finish();
}

TEST_CASE("A sent job command to stop succeeds when the printer clears the uuid before reporting the end", "[ElegooCC2Session]")
{
    Options o;
    o.first_job = o.later_job = job_report(2, 2075, "jobA", "printing");
    o.hold_job_answer = true;
    Printer p(o, 1, command_timings());
    REQUIRE(p.connected());
    auto command = p.send_job_command(1022, Clock::now() + 1s);
    const auto delta = [&](const json& frame) { (void) p.session->rpc(9031, frame, 1s).get(); };
    const auto frames = GENERATE(as<std::vector<json>>{},
                                 std::vector<json>{{{"machine_status", {{"sub_status", 2503}}}}, {{"print_status", {{"uuid", ""}}}}},
                                 std::vector<json>{job_report(1, 2503, "", "")},
                                 std::vector<json>{{{"print_status", {{"uuid", ""}}}}},
                                 std::vector<json>{{{"print_status", {{"state", "cancelled"}}}},
                                                   {{"machine_status", {{"sub_status", 2503}}}},
                                                   {{"print_status", {{"uuid", ""}}}}});
    for (const auto& frame : frames) {
        CAPTURE(frame.dump());
        REQUIRE(command.wait_for(0ms) == std::future_status::timeout);
        delta(frame);
    }
    REQUIRE(command.wait_for(0ms) == std::future_status::ready);
    CHECK(command.get().at("error_code") == 0);
    delta({{"machine_status", {{"status", 1}, {"sub_status", 2504}}}});
    (void) p.session->rpc(9032, {{"error_code", 0}}, 1s).get();
    p.finish();
}

TEST_CASE("A sent job command to stop cannot infer success from a uuid cleared across a gap", "[ElegooCC2Session]")
{
    Options o;
    o.first_job = job_report(2, 2075, "jobA", "printing");
    o.first_job_replies = 2;
    o.later_job = job_report(1, 2504, "", "");
    o.hold_job_answer = true;
    Printer p(o, 1, command_timings());
    REQUIRE(p.connected());
    auto command = p.send_job_command(1022, Clock::now() + 1s);
    (void) p.session->rpc(9031, {{"machine_status", {{"sub_status", 2503}}}}, 1s).get();
    (void) p.session->rpc(9029, {{"print_status", {{"uuid", ""}}}}, 1s).get();
    REQUIRE(command.wait_for(1s) == std::future_status::ready);
    CHECK_THROWS_AS(command.get(), Session::Stale);
    p.finish();
}

TEST_CASE("A sent job command needs the same run after a gap", "[ElegooCC2Session]")
{
    Options o;
    o.first_job = job_report(2, 2502, "jobA", "paused");
    o.first_job_replies = 2;
    o.later_job = job_report(2, 2075, "jobA", "printing");
    o.hold_job_answer = true;
    Printer p(o, 1, command_timings());
    REQUIRE(p.connected());
    auto command = p.send_job_command(1023, Clock::now() + 1s);
    (void) p.session->rpc(9031, {{"machine_status", {{"sub_status", 2401}}}}, 1s).get();
    (void) p.call(9028).get(); // End, then a different run still named jobA by the full status.
    REQUIRE(until([&] { return p.seen->full_reads >= 3 && p.session->synced_status(); }));
    (void) p.session->rpc(9032, {{"error_code", 0}}, 1s).get();
    CHECK_THROWS_AS(command.get(), Session::Stale);
    p.finish();
}

TEST_CASE("A sent job command answered during a gap succeeds before the repair", "[ElegooCC2Session]")
{
    const bool hold_repair = GENERATE(true, false);
    Options o;
    o.first_job = job_report(2, 2502, "jobA", "paused");
    o.first_job_replies = 2;
    o.later_job = job_report(2, 2401, "jobB", "paused");
    if (hold_repair)
        o.late_full = 3;
    o.hold_job_answer = true;
    Printer p(o, 1, command_timings());
    REQUIRE(p.connected());
    auto command = p.send_job_command(1023, Clock::now() + 1s);
    (void) p.session->rpc(9031, {{"machine_status", {{"sub_status", 2401}}}}, 1s).get();
    (void) p.session->rpc(9033, {{"error_code", 0}}, 1s).get();
    REQUIRE(command.wait_for(0ms) == std::future_status::ready);
    CHECK(command.get().at("error_code") == 0);
    REQUIRE(until([&] { return p.seen->full_reads == 3; }));
    if (hold_repair)
        CHECK_FALSE(p.session->synced_status());
    else
        CHECK(until([&] { return p.session->status_snapshot().job_uuid() == "jobB"; }));
    p.finish();
}

TEST_CASE("A delta that overtakes a job command's full status has it read again", "[ElegooCC2Session]")
{
    // The delta, and what the printer reports after it.
    const auto [delta, now, sent] = GENERATE(table<json, json, bool>({
        {{{"machine_status", {{"sub_status", 1045}}}}, job_report(2, 1045, "jobA", "printing"), true}, // jobA goes on
        {{{"print_status", {{"uuid", "jobB"}}}}, job_report(2, 2075, "jobB", "printing"), false},
        {{{"machine_status", {{"status", 2}, {"sub_status", 2075}}}, {"print_status", {{"uuid", "jobB"}}}},
         job_report(2, 2075, "jobB", "printing"),
         false},
        // jobA ends, and the next run still comes under its uuid.
        {{{"machine_status", {{"sub_status", 2077}}}}, job_report(2, 1045, "jobA", ""), false},
    }));
    // Without an id it counts as the first delta after a gap.
    const bool has_id = GENERATE(true, false);
    CAPTURE(delta.dump(), has_id);
    Options o;
    o.first_job                = job_report(2, 2075, "jobA", "printing");
    o.first_job_replies        = 2; // the overtaken answer is from before the delta
    o.delta_before_second_full = delta;
    o.delta_without_id         = !has_id;
    o.later_job                = now;
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9013).get();
    const json params = {{"key", "value"}};
    auto command      = p.session->rpc(1022, params, 1s, Session::Guard{p.session->generation(), "jobA", Clock::now() + 1s});
    if (sent)
        CHECK_NOTHROW(command.get());
    else
        CHECK_THROWS_AS(command.get(), Session::Stale);
    CHECK(p.seen->full_reads == (has_id ? 3 : 4)); // the gap is repaired as well
    std::vector<json> arrived;
    if (sent)
        arrived.push_back({{"method", 1022}, {"params", params}});
    CHECK(p.seen->commands() == arrived);
    p.finish();
}

TEST_CASE("A delta that says nothing of the job does not overtake a job command's full status", "[ElegooCC2Session]")
{
    Options o;
    o.first_job = o.later_job  = job_report(2, 2075, "jobA", "printing");
    o.delta_before_second_full = {{"heater_bed", {{"temperature", 35}}}};
    o.delta_without_id         = GENERATE(false, true);
    CAPTURE(o.delta_without_id);
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9013).get();
    CHECK_NOTHROW(p.session->rpc(1022, json::object(), 1s, Session::Guard{p.session->generation(), "jobA", Clock::now() + 1s}).get());
    CHECK(p.seen->full_reads == 2);
    CHECK(p.seen->commands().size() == 1);
    p.finish();
}

TEST_CASE("A job command's full status is read again when deltas may have been lost since it was requested", "[ElegooCC2Session]")
{
    const bool runs = GENERATE(false, true); // whether jobA still runs after the lost deltas
    // Whether a delta comes before the command, the deltas that overtake full statuses, how many full statuses are from before
    // the lost deltas, and how many the session reads in all.
    const auto [delta_first, deltas, old_answers, reads] = GENERATE(table<bool, std::multimap<unsigned, int>, unsigned, unsigned>({
        // A gap, then a second one while it is repaired: the repair and the command, which has read again, both read again.
        {true, {{2, 2}, {3, 3}}, 4, 6},
        // Both gaps before the first answer: the command, answered before the repair is done, reads once more after it.
        {true, {{2, 2}, {2, 3}}, 2, 6},
        {false, {{1, 1}, {2, 2}}, 2, 4}, // a gap after a delta that came before the first full status, with its repair
        {false, {{2, 2}}, 2, 3},         // the first delta of the connection, whose id shows no loss
    }));
    CAPTURE(reads, deltas.size(), runs);
    Options o;
    o.first_job         = job_report(2, 2075, "jobA", "printing");
    o.later_job         = job_report(2, 2075, runs ? "jobA" : "jobB", "printing");
    o.first_job_replies = old_answers;
    o.delta_before_full = deltas;
    Printer p(o);
    REQUIRE(p.connected());
    if (delta_first)
        (void) p.call(9013).get();
    auto command = p.session->rpc(1022, json::object(), 1s, Session::Guard{p.session->generation(), "jobA", Clock::now() + 1s});
    if (runs)
        CHECK_NOTHROW(command.get());
    else
        CHECK_THROWS_AS(command.get(), Session::Stale);
    CHECK(p.seen->full_reads == reads);
    std::vector<json> arrived;
    if (runs)
        arrived.push_back({{"method", 1022}, {"params", json::object()}});
    CHECK(p.seen->commands() == arrived);
    p.finish();
}

TEST_CASE("A job command is not sent while a gap is repaired", "[ElegooCC2Session]")
{
    const bool expires = GENERATE(true, false); // whether the command's time passes before the repair's, which ends the connection
    CAPTURE(expires);
    Options o;
    o.first_job = o.later_job = job_report(2, 2075, "jobA", "printing");
    o.delta_before_full       = {{2, 2}, {2, 3}}; // two gaps before the command's first answer: it and the repair read again
    o.late_full               = 5;                // the repair's second read gets no answer, as no other follows
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9013).get();
    const Session::Guard guard{p.session->generation(), "jobA", Clock::now() + (expires ? 150ms : 1000ms)};
    auto command = p.session->rpc(1022, json::object(), 1s, guard);
    if (expires)
        CHECK_THROWS_AS(command.get(), Session::Expired);
    else
        CHECK_THROWS_AS(command.get(), Session::NotSent);
    CHECK(p.seen->full_reads == 5);
    CHECK(p.seen->commands().empty());
    p.finish();
}

TEST_CASE("A job command whose full status has no usable answer is not sent", "[ElegooCC2Session]")
{
    enum { NoAnswer, Malformed, Disconnect };
    const int reply = GENERATE(NoAnswer, Malformed, Disconnect);
    CAPTURE(reply);
    Options o;
    o.first_job            = job_report(2, 2075, "jobA", "printing");
    o.hold_resync          = reply != Malformed;
    o.malformed_later_full = reply == Malformed;
    Printer p(o);
    REQUIRE(p.connected());
    auto command = p.session->rpc(1022, json::object(), 5s, Session::Guard{p.session->generation(), "jobA", Clock::now() + 150ms});
    REQUIRE(until([&] { return p.seen->full_reads == 2; }));
    if (reply == Disconnect)
        p.session->shutdown();
    REQUIRE(command.wait_for(1s) == std::future_status::ready);
    if (reply == NoAnswer)
        CHECK_THROWS_AS(command.get(), Session::Expired);
    if (reply == Malformed)
        CHECK_THROWS_AS(command.get(), Session::Stale);
    if (reply == Disconnect)
        CHECK_THROWS_AS(command.get(), Session::NotSent);
    CHECK(p.seen->commands().empty());
    p.finish();
}

TEST_CASE("A start guard is sent only while the printer's job equals it, empty included", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    REQUIRE(p.session->status_snapshot().job_uuid().empty());
    const auto gen   = p.session->generation();
    const auto later = Clock::now() + 5s;
    auto guarded     = [&](std::string job) {
        Session::Guard guard{gen, std::move(job), later};
        guard.start = true;
        return p.session->rpc(9000, json::object(), 5s, guard);
    };

    auto idle_start = guarded("");
    REQUIRE(until([&] { return p.seen->unanswered == 1; }));

    auto other = guarded("job1");
    REQUIRE(other.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(other.get(), Session::Stale);

    (void) p.call(9005).get(); // the printer starts job1
    REQUIRE(until([&] { return p.session->status_snapshot().job_uuid() == "job1"; }));
    auto late = guarded("");
    REQUIRE(late.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(late.get(), Session::Stale);
    CHECK_FALSE(until([&] { return p.seen->unanswered > 1; }, 200ms));
    p.finish();
}

TEST_CASE("A start guard is not sent while the printer may not start, even with the same job", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    const auto gen = p.session->generation();
    (void) p.call(9008).get(); // the printer files an upload: status 11, still without a job
    REQUIRE(until([&] { return p.session->status_snapshot().raw_status() == 11; }));
    REQUIRE(p.session->status_snapshot().job_uuid().empty());

    Session::Guard guard{gen, "", Clock::now() + 5s};
    guard.start = true;
    auto start  = p.session->rpc(9000, json::object(), 5s, guard);
    REQUIRE(start.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(start.get(), Session::Stale);
    // Nothing was sent.
    CHECK_FALSE(until([&] { return p.seen->unanswered > 0; }, 200ms));
    p.finish();
}

TEST_CASE("A start is refused after a gap that follows only deltas from before the first full status", "[ElegooCC2Session]")
{
    Options o;
    o.first_job         = job_report(1, 0, "", "");
    o.later_job         = job_report(2, 2075, "jobB", "printing"); // it began in the lost delta
    o.first_job_replies = 2;
    o.delta_before_full = {{1, 1}};
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(1002).get(); // the full status the start relies on
    (void) p.session->rpc(9029, {{"heater_bed", {{"temperature", 36}}}}, 1s).get();
    const Session::Guard guard{p.session->generation(), "", Clock::now() + 1s, true};
    CHECK_THROWS_AS(p.session->rpc(1020, json::object(), 1s, guard).get(), Session::Stale);
    CHECK(until([&] { return p.session->status_snapshot().job_uuid() == "jobB"; }));
    p.finish();
}

TEST_CASE("A gap right after a repair is found though the first delta with an id came during it", "[ElegooCC2Session]")
{
    Options o;
    o.first_job         = job_report(2, 2075, "jobA", "printing");
    o.first_job_replies = 2;
    o.later_job         = job_report(2, 2075, "jobB", "printing"); // it began in the lost delta
    o.delta_before_full = {{2, 1}};
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.session->rpc(9030, {{"machine_status", {{"sub_status", 2075}}}}, 1s).get();
    REQUIRE(until([&] { return p.session->synced_status().has_value(); }));
    (void) p.session->rpc(9029, {{"heater_bed", {{"temperature", 36}}}}, 1s).get();
    CHECK(until([&] { return p.session->status_snapshot().job_uuid() == "jobB"; }));
    p.finish();
}

TEST_CASE("A job named right after a gap that follows only deltas from before the first full status is confirmed once it prints",
          "[ElegooCC2Session]")
{
    Options o;
    o.first_job         = job_report(2, 2075, "jobA", "printing");
    o.later_job         = job_report(1, 0, "jobB", ""); // named, but not begun
    o.delta_before_full = {{1, 1}};
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.session->rpc(9029, {{"print_status", {{"uuid", "jobB"}}}}, 1s).get();
    REQUIRE(until([&] {
        const auto status = p.session->synced_status();
        return status && status->raw_status() == 1;
    }));
    (void) p.call(9027).get(); // it prepares
    CHECK(p.session->status_snapshot().job_confirmed());
    p.finish();
}

TEST_CASE("A call tells a request that never reached the printer from one that may have", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    const auto gen = p.session->generation();

    // Passed deadline: nothing was sent, and it still counts as a timeout.
    auto expired = p.session->rpc(9000, json::object(), 5s, Session::Guard{gen, "", Clock::now() - 1ms, true});
    REQUIRE(expired.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(expired.get(), Session::Expired);

    // Queued, then the connection drops: the printer may have received it.
    auto dropped = p.call(9003);
    REQUIRE(dropped.wait_for(2s) == std::future_status::ready);
    bool maybe_sent = false;
    try {
        (void) dropped.get();
    } catch (const Session::NotSent&) {
    } catch (const std::runtime_error&) {
        maybe_sent = true;
    }
    CHECK(maybe_sent);

    // No live connection: nothing was sent.
    p.session->shutdown();
    auto unsent = p.call(9000);
    REQUIRE(unsent.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(unsent.get(), Session::NotSent);
    CHECK_NOTHROW(p.broker.join());
}

TEST_CASE("A refused CANVAS read after a filament change is reported as null", "[ElegooCC2Session]")
{
    Options o;
    o.refuse_later_canvas = true;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvases == 1; }));
    CHECK(p.seen->null_canvases == 0);
    (void) p.call(9005).get(); // leaves sub status 1150-1166
    REQUIRE(until([&] { return p.seen->null_canvases == 1; }));
    CHECK(p.seen->canvases == 2);
    p.finish();
}

TEST_CASE("A caller's refused CANVAS read reports the CANVAS state as unknown", "[ElegooCC2Session]")
{
    // The check before a start reads the CANVAS as a caller; the printer refuses. The session no longer knows the CANVAS,
    // so the GUI hears of it without another external spool read.
    Options o;
    o.spool_answer        = SPOOL_1061;
    o.refuse_later_canvas = true;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvases == 1; }));
    REQUIRE(until([&] { return p.spools().size() == 1; }));
    CHECK_THROWS_AS(p.call(2005).get(), Session::PrinterError);
    CHECK(p.session->status_snapshot().canvas_result().is_null());
    CHECK(until([&] { return p.seen->null_canvases == 1; }));
    CHECK(p.seen->spool_reads == 1);
    p.finish();
}

TEST_CASE("A printer rejection preserves its numeric error code", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    try {
        (void) p.call(9002).get();
        FAIL("Expected a printer error");
    } catch (const Session::PrinterError& error) {
        CHECK(error.error_code == 1026);
    }
    p.finish();
}

TEST_CASE("A delta gap requests a full status", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    (void) p.call(9004).get();
    REQUIRE(until([&] { return p.seen->full_reads >= 2; }));
    CHECK(p.seen->full_reads == 2);
    p.finish();
}

TEST_CASE("A full status keeps the last CANVAS info and a resync re-reads it", "[ElegooCC2Session]")
{
    Options o;
    o.canvas_tray       = 2;
    o.later_canvas_tray = 3;
    Printer p(o);
    REQUIRE(p.connected());
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "2");
    // A caller's full status read is no resync: the tray stays and no CANVAS read follows.
    (void) p.call(1002).get();
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "2");
    CHECK(p.seen->canvas_reads == 1);

    (void) p.call(9004).get(); // a gap: the session reads the full status, then the CANVAS once
    REQUIRE(until([&] { return p.seen->canvases == 2; }));
    CHECK(p.seen->full_reads == 3);
    CHECK(p.seen->canvas_reads == 2);
    CHECK(until([&] { return tray_now(p.session->status_snapshot().push_status()) == "3"; }));
    CHECK(until([&] { return tray_now(p.seen->pushes().back()) == "3"; }));
    p.finish();
}

TEST_CASE("A CANVAS list in a delta refreshes the slots without a CANVAS request", "[ElegooCC2Session]")
{
    Options o;
    o.canvas_tray = 2;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvases == 1; }));

    (void) p.call(9009).get();
    REQUIRE(until([&] { return p.seen->canvases == 2; }));
    {
        std::lock_guard<std::mutex> lock(p.seen->mutex);
        const json& result = p.seen->canvas_results.back();
        // The 2005 shape the slots are read from, merged from the CANVAS read and the delta.
        CHECK(result.at("error_code") == 0);
        CHECK(result.at("canvas_info").at("active_tray_id") == 0);
        CHECK(result.at("canvas_info").at("canvas_list") == connected_canvas(0));
    }
    CHECK(until([&] { return tray_now(p.seen->pushes().back()) == "0"; }));

    // A delta with the tray alone moves the active slot and leaves the slots as they are.
    (void) p.call(9011).get();
    CHECK(until([&] { return tray_now(p.seen->pushes().back()) == "1"; }));
    CHECK(p.seen->canvases == 2);
    CHECK(p.seen->canvas_reads == 1);
    p.finish();
}

TEST_CASE("A CANVAS list in a delta during the initial reads is the one the slots first show", "[ElegooCC2Session]")
{
    Options o;
    o.canvas_tray                      = 2;
    o.canvas_delta_during_storage_read = true;
    o.wait_for_storage_release         = true;
    Printer p(o);
    REQUIRE(until([&] { return p.seen->storage_reads == 1; }));
    p.seen->release_storage = 1;
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvases >= 1; }));
    {
        std::lock_guard<std::mutex> lock(p.seen->mutex);
        const json& first = p.seen->canvas_results.front();
        CHECK(first.at("canvas_info").at("active_tray_id") == 0);
        CHECK(first.at("canvas_info").at("canvas_list") == connected_canvas(0));
    }
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "0");
    p.finish();
}

TEST_CASE("A failed initial CANVAS read keeps the list a delta brought before it", "[ElegooCC2Session]")
{
    Options o;
    o.canvas_delta_before_first_canvas = true;
    const bool refused                 = GENERATE(true, false);
    CAPTURE(refused);
    if (refused)
        o.refuse_first_canvas = true;
    else
        o.answer_optional = false; // no answer: the initial reads expire
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvases >= 1; }));
    {
        std::lock_guard<std::mutex> lock(p.seen->mutex);
        const json& first = p.seen->canvas_results.front();
        REQUIRE(first.is_object());
        CHECK(first.at("canvas_info").at("active_tray_id") == 0);
        CHECK(first.at("canvas_info").at("canvas_list") == connected_canvas(0));
    }
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "0");
    p.finish();
}

TEST_CASE("A resync without a sub status during a manual filament change reads the CANVAS again at its end", "[ElegooCC2Session]")
{
    Options o;
    o.resync_without_sub_status = true;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvas_reads == 1; }));
    (void) p.call(9012).get(); // 1150, then a gap; the resync's full status has no sub status
    REQUIRE(until([&] { return p.seen->canvas_reads == 2; }));
    (void) p.call(9013).get(); // 2075: the manual change is over
    CHECK(until([&] { return p.seen->canvas_reads == 3; }));
    p.finish();
}

int stage_now(Printer& p) { return p.session->status_snapshot().push_status().at("print").value("stg_cur", -1); }

// Table row A2.
TEST_CASE("A connection during a print reads the CANVAS once", "[ElegooCC2Session]")
{
    Options o;
    o.print_at_connect = true;
    o.canvas_tray      = 2;
    Printer p(o);
    REQUIRE(p.connected());
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "2");
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 1; }, 5 * timings().heartbeat));
    p.finish();
}

// Table row C3.
TEST_CASE("A resync that shows a new job reads the CANVAS once", "[ElegooCC2Session]")
{
    Options o;
    o.print_at_connect  = true;
    o.canvas_tray       = 2;
    o.resync_uuid       = "jobB";
    o.resync_sub_status = 2075;
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9004).get(); // a gap; the full status names jobB printing
    REQUIRE(until([&] { return p.seen->canvas_reads >= 2; }));
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 2; }, 5 * timings().heartbeat));
    p.finish();
}

// Table rows B11, E1.
TEST_CASE("A job that prints without a known tray reads the CANVAS once", "[ElegooCC2Session]")
{
    const int job = GENERATE(9014, 9013); // a job named before it prints; a job that prints before it is named
    CAPTURE(job);
    Printer p;
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvas_reads == 1; }));
    (void) p.call(job).get();
    REQUIRE(until([&] { return p.seen->canvas_reads == 2; }));
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 2; }, 5 * timings().heartbeat));
    p.finish();
}

// Table row F8.
TEST_CASE("A CANVAS read that was never sent does not stand in for the job's read", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvas_reads == 1; }));
    (void) p.call(9018).get(); // jobB prepares
    // A caller's read whose time is up before it is sent never reaches the printer.
    auto unsent = p.session->rpc(2005, json::object(), 0ms);
    REQUIRE(unsent.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(unsent.get(), Session::Expired);
    (void) p.call(9013).get(); // jobB prints without a known tray: it reads the CANVAS once
    CHECK(until([&] { return p.seen->canvas_reads == 2; }));
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 2; }, 5 * timings().heartbeat));
    p.finish();
}

// Table rows E2, E3.
TEST_CASE("The job's CANVAS read tells a tray from the external spool", "[ElegooCC2Session]")
{
    Options o;
    o.later_canvas_tray = GENERATE(2, -1);
    CAPTURE(o.later_canvas_tray);
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvases == 1; }));
    (void) p.call(9014).get();
    REQUIRE(until([&] { return p.seen->canvases == 2; })); // the read shows its list
    REQUIRE(until([&] { return tray_now(p.session->status_snapshot().push_status()) == (o.later_canvas_tray == 2 ? "2" : "255"); }));
    (void) p.call(9016).get(); // the tray leaves the toolhead
    CHECK(stage_now(p) == (o.later_canvas_tray == 2 ? 4 : 0));
    p.finish();
}

// Table row E4.
TEST_CASE("A job's CANVAS read answered after a delta reported the tray changes nothing", "[ElegooCC2Session]")
{
    Options o;
    o.later_canvas_tray         = 2;
    o.tray_before_second_canvas = true;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvases == 1; }));
    (void) p.call(9014).get();
    REQUIRE(until([&] { return p.seen->canvas_reads == 2; }));
    (void) p.call(9010).get(); // the answer to the read has been handled
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "1");
    CHECK(p.seen->null_canvases == 0);
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 2; }, 5 * timings().heartbeat));
    p.finish();
}

// Table rows F4, F5, F6 (E5).
TEST_CASE("A CANVAS read answered after the next job began leaves that job's tray to its own read", "[ElegooCC2Session]")
{
    // The read jobC overtakes: 1 the read at connect and 2 a resync's read while jobA prints on tray 2, 3 the read of
    // jobB, which prints without a known tray. Its answer reports tray 2; jobC's own read, the last one, tray -1.
    const unsigned read = GENERATE(1u, 2u, 3u);
    CAPTURE(read);
    Options o;
    o.print_at_connect      = read < 3;
    o.canvas_tray           = 2;
    o.later_canvas_tray     = 2;
    o.resync_uuid           = "jobA"; // the resync finds jobA printing
    o.resync_sub_status     = 2075;
    o.new_job_before_canvas = read == 1 ? 1 : 2;
    const unsigned reads    = read == 1 ? 2 : 3; // one for each run, and one at connect when no job ran
    // The slots show every answer but a job's read answered in another run, which is ignored whole.
    const unsigned slot_views = read == 2 ? 3 : 2;
    Printer p(o);
    REQUIRE(p.connected());
    if (read == 2)
        (void) p.call(9017).get(); // a gap: the resync of jobA reads the CANVAS
    if (read == 3)
        (void) p.call(9014).get();
    REQUIRE(until([&] { return p.seen->canvas_reads == reads; }));
    (void) p.call(9010).get(); // the answers have been handled
    CHECK(p.seen->canvases == slot_views);
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "255");
    (void) p.call(9016).get(); // the toolhead stays empty: no colour change
    CHECK(stage_now(p) == 0);
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > reads; }, 5 * timings().heartbeat));
    p.finish();
}

// Table row E6.
TEST_CASE("A job's CANVAS read that fails keeps the slots and is not repeated", "[ElegooCC2Session]")
{
    const bool refused = GENERATE(true, false); // refused, or never answered
    CAPTURE(refused);
    Options o;
    o.canvas_tray         = 3;
    o.refuse_later_canvas = refused;
    o.drop_later_canvas   = !refused;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvases == 1; }));
    const json slots = p.session->status_snapshot().canvas_result(); // from the read at connect
    REQUIRE(slots.is_object());
    (void) p.call(9014).get(); // jobB prints without a known tray
    REQUIRE(until([&] { return p.seen->canvas_reads == 2; }));
    // Past the read's time, and after another frame of jobB, nothing is read again.
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 2; }, 2 * timings().rpc_default));
    (void) p.call(9013).get();
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 2; }, 5 * timings().heartbeat));
    CHECK(p.session->status_snapshot().canvas_result() == slots);
    CHECK(p.seen->null_canvases == 0);
    p.finish();
}

// Table rows E5, W25.
TEST_CASE("A job's CANVAS read answered after a later read leaves the next job its own read", "[ElegooCC2Session]")
{
    Options o;
    o.late_canvas         = 2; // jobB's read: 1 is the read at connect
    o.new_job_before_late = true;
    o.later_canvas_tray   = 2;
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9014).get(); // jobB prints without a known tray
    REQUIRE(until([&] { return p.seen->canvas_reads == 2; }));
    (void) p.call(2005).get(); // then jobC prepares, and the answer to jobB's read comes
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 3; }, 5 * timings().heartbeat));
    (void) p.call(9013).get(); // jobC prints
    REQUIRE(until([&] { return p.seen->canvas_reads == 4; }));
    CHECK(until([&] { return !p.session->status_snapshot().needs_job_tray(); }));
    p.finish();
}

// Table rows E9, W25.
TEST_CASE("A job's CANVAS read answered after a delta gap is not repeated next to the repair's", "[ElegooCC2Session]")
{
    Options o;
    o.late_canvas       = 2; // jobB's read: 1 is the read at connect
    o.gap_before_late   = true;
    o.resync_uuid       = "jobB";
    o.resync_sub_status = 2075;
    o.later_canvas_tray = 2;
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9014).get(); // jobB prints without a known tray
    REQUIRE(until([&] { return p.seen->canvas_reads >= 3; })); // the repair's
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 3; }, 5 * timings().heartbeat));
    CHECK_FALSE(p.session->status_snapshot().needs_job_tray());
    p.finish();
}

// Table row W25.
TEST_CASE("A job's CANVAS read that is ignored has no earlier read repeated", "[ElegooCC2Session]")
{
    Options o;
    o.late_canvas           = 2; // a caller's read: its answer follows the one to jobB's read
    o.new_job_before_canvas = 3; // jobC prints before jobB's read is answered
    Printer p(o);
    REQUIRE(p.connected());
    auto read = p.call(2005);
    (void) p.call(9014).get(); // jobB prints without a known tray
    CHECK_NOTHROW(read.get());
    REQUIRE(until([&] { return p.seen->canvas_reads >= 4; })); // jobC's own read
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 4; }, 5 * timings().heartbeat));
    p.finish();
}

// Table row W26.
TEST_CASE("A CANVAS read that fails after a later one succeeded keeps the later one's slots", "[ElegooCC2Session]")
{
    Options o;
    o.late_canvas       = 2;
    o.late_fails        = true;
    o.canvas_tray       = 2;
    o.later_canvas_tray = 1;
    const bool own      = GENERATE(true, false); // the read that fails is the one after a gap, or a caller's
    CAPTURE(own);
    Printer p(o);
    REQUIRE(p.connected());
    std::future<json> failing;
    if (own)
        (void) p.call(9017).get();
    else
        failing = p.call(2005);
    REQUIRE(until([&] { return p.seen->canvas_reads == 2; }));
    (void) p.call(2005).get();
    if (!own)
        CHECK_THROWS_AS(failing.get(), Session::PrinterError);
    (void) p.call(9010).get(); // the late answer has been handled
    CHECK(p.session->status_snapshot().canvas_result().is_object());
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "1");
    CHECK(p.seen->null_canvases == 0);
    p.finish();
}

// Table row F7.
TEST_CASE("A manual filament change of the job before a resync reads no CANVAS for the next job", "[ElegooCC2Session]")
{
    Options o;
    o.print_at_connect          = true; // jobA
    o.resync_uuid               = "jobB";
    o.resync_without_sub_status = true;
    Printer p(o);
    REQUIRE(p.connected());
    // jobA loads filament by hand, then a gap; the resync names jobB, without a sub status, and reads the CANVAS.
    (void) p.call(9012).get();
    REQUIRE(until([&] { return p.seen->canvas_reads == 2; }));
    (void) p.call(9013).get(); // jobB prints: the manual change it ends is jobA's
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 2; }, 5 * timings().heartbeat));
    p.finish();
}

// Table row E8.
TEST_CASE("A job whose preparation reported its tray needs no CANVAS read", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvas_reads == 1; }));
    (void) p.call(9015).get();
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 1; }, 5 * timings().heartbeat));
    p.finish();
}

TEST_CASE("A filament load or unload from the printer's panel reads the CANVAS once at its end", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvas_reads == 1; }));
    // The answer comes after the deltas, so the session has sent its reads for them before the next request, which
    // the printer answers after it received them.
    (void) p.call(9019).get();
    (void) p.call(9099).get();
    // The nozzle heating within each is part of it: one read after the load and one after the unload.
    CHECK(p.seen->canvas_reads == 3);
    p.finish();
}

TEST_CASE("A resync that ends a manual filament change reads the CANVAS once", "[ElegooCC2Session]")
{
    Options o;
    o.resync_sub_status = 2075;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.seen->canvas_reads == 1; }));
    (void) p.call(9012).get(); // 1150, then a gap; the resync's full status prints again
    REQUIRE(until([&] { return p.seen->full_reads == 2; }));
    REQUIRE(until([&] { return p.seen->canvas_reads >= 2; }));
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 2; }, 5 * timings().heartbeat));
    CHECK(p.seen->canvas_reads == 2);
    p.finish();
}

TEST_CASE("A delta that overtakes the full status reply triggers another read on the next gap", "[ElegooCC2Session]")
{
    Options o;
    o.delta_after_resync = true;
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9004).get();
    // 103 reveals the gap; 104 arrives before the stale 1002. Delta 105 changes only the extruder.
    CHECK(until([&] { return p.session->status_snapshot().push_status().at("print").value("bed_temper", 0) == 42; }));
    CHECK(p.seen->full_reads == 3);
    CHECK(p.session->status_snapshot().push_status().at("print").at("bed_temper") == 42);
    p.finish();
}

TEST_CASE("Heartbeats keep the last confirmed status while a delta gap is being repaired", "[ElegooCC2Session]")
{
    Options o;
    o.hold_resync = true;
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9004).get();
    REQUIRE(until([&] { return p.seen->full_reads == 2; }));
    const auto n = p.seen->pushes().size();
    REQUIRE(until([&] { return p.seen->pushes().size() > n; }));
    CHECK(p.seen->pushes().back().at("print").at("bed_temper") == 35);
    p.finish();
}

TEST_CASE("A new job reads its layers once and leaving a filament change refreshes CANVAS", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    (void) p.call(9005).get();
    REQUIRE(until([&] { return p.session->status_snapshot().push_status().at("print").value("total_layer_num", 0) == 37; }));
    REQUIRE(until([&] { return p.seen->canvases == 2; }));
    // Table row E7: the CANVAS read that ends the filament change is the job's read; no other follows.
    CHECK_FALSE(until([&] { return p.seen->canvas_reads > 2; }, 5 * timings().heartbeat));
    CHECK(p.seen->layer_reads == 1);
    {
        std::lock_guard<std::mutex> lock(p.seen->mutex);
        CHECK(p.seen->layer_params == std::vector<json>{json{{"filename", "sample.gcode"}, {"storage_media", "local"}}});
    }
    p.finish();
}

TEST_CASE("Heartbeat repeats the last status only while the session is alive", "[ElegooCC2Session]")
{
    Options o;
    o.pong = false;
    Printer p(o);
    REQUIRE(p.connected());
    const auto gen = p.session->generation();
    REQUIRE(until([&] { return p.seen->pushes().size() >= 3; }));
    const auto pushes = p.seen->pushes();
    CHECK(pushes.back() == pushes[pushes.size() - 2]);
    CHECK(pushes.back()["print"]["bed_temper"] == 34);
    REQUIRE(until([&] { return p.http.requests().size() >= 2; }));
    const auto count = p.seen->events_for(gen).size();
    CHECK_FALSE(until([&] { return p.seen->events_for(gen).size() != count; }, 3 * timings().heartbeat));
    p.finish();
}

TEST_CASE("Shutdown with a pending call fails it and joins in under a second", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    auto pending = p.call(9000, 60s);
    REQUIRE(until([&] { return p.seen->unanswered == 1; }));
    const auto start = Clock::now();
    p.session->shutdown();
    CHECK(Clock::now() - start < 1s);
    REQUIRE(pending.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(pending.get(), std::runtime_error);
    CHECK_FALSE(p.session->ready());
    p.finish();
}

TEST_CASE("The token and full serial number stay out of log lines", "[ElegooCC2Session]")
{
    log_test::LogCapture capture;
    {
        Printer p;
        REQUIRE(p.connected());
        (void) p.call(9004).get();
        p.finish();
    }
    Options o;
    o.version.clear();
    {
        Printer p(o);
        REQUIRE(until([&] { return p.seen->failure() == "not_cc2"; }));
        p.finish();
    }
    const auto log = capture.text();
    CHECK(log.find("ota_version") != std::string::npos);
    CHECK(log.find(token) == std::string::npos);
    CHECK(log.find(serial) == std::string::npos);
}

TEST_CASE("A failed caller or resync CANVAS read leaves the current run its own read", "[ElegooCC2Session]")
{
    const bool resync = GENERATE(false, true);
    CAPTURE(resync);
    Options o;
    o.print_at_connect    = true;
    o.resync_sub_status   = 2075;
    o.resync_uuid         = "jobA";
    o.canvas_tray         = 2;
    o.refuse_later_canvas = true;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(tray_now(p.session->status_snapshot().push_status()) == "2");
    if (resync)
        (void) p.call(9017).get(); // a gap triggers a full status and a CANVAS read
    else
        CHECK_THROWS_AS(p.call(2005).get(), Session::PrinterError);
    REQUIRE(until([&] { return p.seen->canvas_reads == 3; }));
    (void) p.call(9013).get(); // another frame after the run's own read failed
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "2");
    CHECK(p.seen->canvas_reads == 3);
    p.finish();
}

TEST_CASE("A change of job received while a delta gap is repaired stops commands for the job before",
          "[ElegooCC2Session]")
{
    const bool start = GENERATE(false, true);
    CAPTURE(start);
    Options o;
    if (!start) {
        o.print_at_connect  = true;
        o.resync_uuid       = "jobA";
        o.resync_sub_status = 2075;
    }
    Printer p(o);
    REQUIRE(p.connected());
    const auto gen = p.session->generation();
    // 103 reveals the gap, 104 starts jobB, then comes the full status from before jobB. It does not end the repair:
    // the session reads the status again, and that answer names jobB. No later delta follows.
    (void) p.call(9020).get();
    REQUIRE(until([&] { return p.session->synced_status().has_value(); }));
    CHECK(p.seen->full_reads == 3);
    CHECK(p.session->status_snapshot().job_uuid() == "jobB");

    Session::Guard guard{gen, start ? "" : "jobA", Clock::now() + 5s};
    guard.start  = start;
    auto command = p.session->rpc(9000, json::object(), 5s, guard);
    CHECK(command.wait_for(0ms) == std::future_status::ready);
    CHECK_FALSE(until([&] { return p.seen->unanswered > 0; }, 300ms));
    p.finish();
}

TEST_CASE("A CANVAS change received while a delta gap is repaired shows after the repair", "[ElegooCC2Session]")
{
    // The full status says nothing of the CANVAS, so its answer counts; the CANVAS read after it brings the change.
    Options o;
    o.canvas_tray       = 2;
    o.later_canvas_tray = 1;
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9023).get();
    REQUIRE(until([&] { return p.seen->canvases == 2; }));
    CHECK(p.seen->full_reads == 2);
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "1");
    p.finish();
}

TEST_CASE("A print that ended while a delta gap is repaired does not confirm the run that follows", "[ElegooCC2Session]")
{
    Options o;
    o.print_at_connect  = true;
    o.resync_uuid       = "jobA"; // kept by the printer while the next run prepares
    o.resync_sub_status = 1045;
    Printer p(o);
    REQUIRE(p.connected());
    const auto run = p.session->status_snapshot().run_serial();
    (void) p.call(9024).get();
    REQUIRE(until([&] { return p.session->synced_status().has_value(); }));
    REQUIRE(p.session->status_snapshot().job_running());
    CHECK(p.session->status_snapshot().run_serial() == run + 1);

    const auto stop = [&](const std::string& job) {
        return p.session->rpc(9010, json::object(), 1s, Session::Guard{p.session->generation(), job, Clock::now() + 1s});
    };
    CHECK_THROWS_AS(stop("jobA").get(), Session::Stale);
    (void) p.call(9025).get();
    REQUIRE(until([&] { return p.session->synced_status().has_value() && p.session->status_snapshot().job_uuid() == "jobB"; }));
    CHECK_NOTHROW(stop("jobB").get());
    p.finish();
}

TEST_CASE("Commands for a job that began in a delta gap are sent until it ends", "[ElegooCC2Session]")
{
    Options o;
    o.print_at_connect  = true;
    o.resync_uuid       = "jobB"; // kept by the printer after jobB has ended
    o.resync_sub_status = 2075;
    Printer p(o);
    REQUIRE(p.connected());
    const auto send = [&](int method, const std::string& job) {
        return p.session->rpc(method, json::object(), 1s, Session::Guard{p.session->generation(), job, Clock::now() + 1s});
    };
    (void) p.call(9028).get();
    REQUIRE(until([&] { return p.session->synced_status().has_value(); }));
    REQUIRE(p.session->status_snapshot().job_uuid() == "jobB");
    for (const int method : {1021, 1022}) {
        CAPTURE(method);
        CHECK_NOTHROW(send(method, "jobB").get());
        CHECK_THROWS_AS(send(method, "jobA").get(), Session::Stale);
    }
    (void) p.call(9024).get(); // jobB ends in another gap
    REQUIRE(until([&] { return p.session->synced_status().has_value(); }));
    REQUIRE(p.session->status_snapshot().job_running());
    for (const int method : {1021, 1022, 1023}) {
        CAPTURE(method);
        CHECK_THROWS_AS(send(method, "jobB").get(), Session::Stale);
    }
    p.finish();
}

TEST_CASE("No job command is sent to a run under the uuid of a print that came and went in a delta gap", "[ElegooCC2Session]")
{
    Options o;
    o.print_at_connect = true;
    o.resync_uuid      = "jobB"; // idle by then
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9026).get();
    REQUIRE(until([&] { return p.session->synced_status().has_value(); }));
    (void) p.call(9011).get(); // the next delta shows another gap, as the one of jobB was not merged
    REQUIRE(until([&] { return p.session->synced_status().has_value(); }));
    (void) p.call(9027).get();
    REQUIRE(until([&] { return p.session->status_snapshot().job_running(); }));
    REQUIRE(p.session->status_snapshot().job_uuid() == "jobB");
    for (const int method : {1021, 1022, 1023}) {
        CAPTURE(method);
        auto sent = p.session->rpc(method, json::object(), 1s, Session::Guard{p.session->generation(), "jobB", Clock::now() + 1s});
        CHECK_THROWS_AS(sent.get(), Session::Stale);
    }
    p.finish();
}

TEST_CASE("A repair goes on past overtaken answers on the same connection", "[ElegooCC2Session]")
{
    Options o;
    o.job_before_later_full = 2;
    Printer p(o);
    REQUIRE(p.connected());
    const auto gen = p.session->generation();
    (void) p.call(9017).get(); // a gap
    REQUIRE(until([&] { return p.session->synced_status().has_value(); }));
    CHECK(p.seen->full_reads == 4); // at connect, two overtaken and the one that counts
    CHECK(p.session->status_snapshot().job_uuid() == "jobB");
    CHECK(p.session->generation() == gen);
    p.finish();
}

TEST_CASE("An answer older than a delta gap or than the answer to a later read changes nothing", "[ElegooCC2Session]")
{
    enum { GapFound, JobWithoutId, CanvasWithoutId, LaterAnswer, Both }; // what the session knows by then
    const int known = GENERATE(GapFound, JobWithoutId, CanvasWithoutId, LaterAnswer, Both);
    CAPTURE(known);
    Options o;
    o.print_at_connect  = true;
    o.resync_uuid       = "jobB"; // it began in a lost delta
    o.resync_sub_status = 2075;
    o.canvas_tray       = 2;
    o.later_canvas_tray = 1;
    o.gap_before_late   = known != LaterAnswer && known != Both;
    if (known == JobWithoutId)
        o.late_without_id = {{"machine_status", {{"status", 2}, {"sub_status", 2075}}}, {"print_status", {{"uuid", "jobB"}}}};
    if (known == CanvasWithoutId)
        o.late_without_id = {{"canvas_info", {{"active_tray_id", 1}}}};
    const int method    = GENERATE(1002, 2005);
    CAPTURE(method);
    (method == 1002 ? o.late_full : o.late_canvas) = 2;
    Printer p(o);
    REQUIRE(p.connected());
    auto read = p.call(method);
    if (known == LaterAnswer)
        (void) p.call(method).get();
    if (known == Both)
        (void) p.call(9017).get(); // a gap: the session reads both itself
    const json answer = read.get();
    if (method == 1002)
        CHECK(answer.at("print_status").at("uuid") == "jobB");
    else
        CHECK(answer.at("canvas_info").at("active_tray_id") == 1);
    if (method == 1002)
        CHECK(p.session->status_snapshot().job_uuid() == "jobB");
    else
        CHECK(tray_now(p.session->status_snapshot().push_status()) == "1");
    p.finish();
}

TEST_CASE("A CANVAS answer older than a gap found while another is repaired is read again", "[ElegooCC2Session]")
{
    Options o;
    o.hold_resync       = true; // the repair of the first gap goes on
    o.late_canvas       = 2;
    o.gap_before_late   = true;
    o.canvas_tray       = 2;
    o.later_canvas_tray = 1;
    Printer p(o);
    REQUIRE(p.connected());
    (void) p.call(9017).get(); // the first gap
    CHECK(p.call(2005).get().at("canvas_info").at("active_tray_id") == 1);
    p.finish();
}

TEST_CASE("A late answer to a short session does not end the first read of a lasting one", "[ElegooCC2Session]")
{
    Options o;
    o.short_session_reply = true;
    Printer p(o);
    REQUIRE(p.connected());
    CHECK(p.seen->registrations == 1);
    p.finish();
}

TEST_CASE("A repair whose answers are all older than the printer's changes ends with the connection", "[ElegooCC2Session]")
{
    Options o;
    o.job_before_later_full = std::numeric_limits<unsigned>::max(); // a change before every later full status
    Printer p(o, 2);
    REQUIRE(p.connected());
    const auto start = Clock::now();
    (void) p.call(9017).get(); // a gap
    bool confirmed = false;
    CHECK(until([&] {
        confirmed = confirmed || (p.seen->full_reads > 1 && p.session->synced_status().has_value());
        return p.seen->registrations == 2; // the session connected again
    }));
    CHECK(Clock::now() - start >= timings().rpc_default); // not at the first answer, only when the first read's time was up
    const unsigned reads = p.seen->full_reads;
    REQUIRE(until([&] { return p.seen->full_reads > reads; })); // the fake printer is past the handshake
    CHECK_FALSE(confirmed);
    p.finish();
}

TEST_CASE("A start waits for the CANVAS read that follows a delta gap", "[ElegooCC2Session]")
{
    Options o;
    o.drop_later_canvas = true;
    auto t              = timings();
    t.rpc_default       = 5s;
    Printer p(o, 1, t);
    REQUIRE(p.connected());
    (void) p.call(9017).get(); // the lost delta may have changed the slots
    REQUIRE(until([&] { return p.seen->canvas_reads == 2; }));
    REQUIRE(p.session->synced_status().has_value());
    REQUIRE(p.session->synced_status()->start_allowed());
    Session::Guard guard{p.session->generation(), "", Clock::now() + 5s};
    guard.start  = true;
    auto command = p.session->rpc(9000, json::object(), 5s, guard);
    REQUIRE(command.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(command.get(), Session::SlotsChanged);
    p.finish();
}

// Table row A7.
TEST_CASE("A CANVAS answer older than a delta shows the list of the delta", "[ElegooCC2Session]")
{
    Options o;
    o.canvas_tray               = 2;
    o.later_canvas_tray         = 2;
    o.tray_before_second_canvas = true; // the delta reports tray 1, then the answer still says tray 2
    Printer p(o);
    REQUIRE(p.connected());
    const json answer = p.call(2005).get();
    CHECK(answer.at("canvas_info").at("active_tray_id") == 1);
    CHECK(answer.at("canvas_info").at("canvas_list") == connected_canvas(1));
    CHECK(tray_now(p.session->status_snapshot().push_status()) == "1");
    CHECK(p.session->status_snapshot().canvas_result().at("canvas_info") == answer.at("canvas_info"));
    p.finish();
}

TEST_CASE("A full status reply older than a delta is read again for its caller", "[ElegooCC2Session]")
{
    Options o;
    o.print_at_connect      = true;
    o.resync_uuid           = "jobA";
    o.resync_sub_status     = 2075;
    o.job_before_later_full = 1;
    Printer p(o);
    REQUIRE(p.connected());
    // jobB's delta arrives first, then the answer that still names jobA. It reaches neither the status nor the caller.
    const json answer = p.call(1002).get();
    CHECK(answer.at("print_status").at("uuid") == "jobB");
    CHECK(p.seen->full_reads == 3);
    CHECK(p.session->status_snapshot().job_uuid() == "jobB");
    const auto shows = [](const std::string& job) {
        return [job](const json& push) { return push.at("print").value("job_id", "") == job; };
    };
    REQUIRE(until([&] {
        const auto pushes = p.seen->pushes();
        return std::any_of(pushes.begin(), pushes.end(), shows("jobB"));
    }));
    const auto pushes = p.seen->pushes();
    CHECK(std::none_of(std::find_if(pushes.begin(), pushes.end(), shows("jobB")), pushes.end(), shows("jobA")));
    p.finish();
}

TEST_CASE("A reply of the connection before a reconnect answers no request of the new one",
          "[ElegooCC2Session]")
{
    Options o;
    o.old_reply_on_reconnect = true;
    Printer p(o, 2);
    REQUIRE(p.connected());
    CHECK_THROWS_AS(p.call(9003).get(), std::runtime_error);
    REQUIRE(until([&] { return p.seen->connects == 2 && p.session->ready(); }));
    CHECK(p.session->status_snapshot().job_uuid() != "jobOld");
    CHECK(p.session->status_snapshot().raw_status() == 1);
    p.finish();
}

TEST_CASE("A command that timed out behind a stalled write never reaches the printer", "[ElegooCC2Session]")
{
    auto t         = timings();
    t.pong_timeout = 30s;
    Printer p({}, 1, t);
    REQUIRE(p.connected());
    const auto gen = p.session->generation();

    auto stall = p.session->rpc(9021, json::object(), 30s); // the printer stops reading
    constexpr unsigned large_count = 16;
    const json large               = {{"padding", std::string(900 * 1024, 'x')}};
    std::vector<std::future<json>> pending;
    for (unsigned i = 0; i < large_count; ++i)
        pending.push_back(p.session->rpc(9022, large, 30s));

    Session::Guard guard{gen, "", Clock::now() + 200ms};
    guard.start  = true;
    auto command = p.session->rpc(9000, json::object(), 5s, guard);
    bool expired_before_queue = false, timed_out = false;
    try {
        (void) command.get();
    } catch (const Session::Expired&) {
        expired_before_queue = true;
    } catch (const Session::Timeout&) {
        timed_out = true;
    }
    const unsigned read_before_release = p.seen->large_requests;
    p.seen->release_reads              = true;
    const bool drained                 = until([&] { return p.seen->large_requests == large_count; }, 10s);
    const bool command_arrived         = until([&] { return p.seen->unanswered > 0; }, 1s);

    REQUIRE_FALSE(expired_before_queue);
    REQUIRE(timed_out); // the caller was told the command failed
    REQUIRE(read_before_release == 0);
    REQUIRE(drained);
    CHECK_FALSE(command_arrived);
    p.finish();
}

TEST_CASE("A session reads the external spool when it connects and hands the answer over after the connection", "[ElegooCC2Session]")
{
    Options o;
    o.spool_answer = SPOOL_1061;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return !p.spools().empty(); }));
    CHECK(p.seen->spool_reads == 1);
    CHECK(p.spools() == std::vector<json>{SPOOL_1061});
    const auto events = p.seen->events_for(p.session->generation());
    CHECK(std::find(events.begin(), events.end(), "connect") < std::find(events.begin(), events.end(), "spool"));
}

TEST_CASE("Unplugging the CANVAS or another external device reads the external spool again", "[ElegooCC2Session]")
{
    Options o;
    o.spool_answer = SPOOL_1061;
    // At connect the CANVAS is plugged in (type 0303 as recorded with it).
    o.canvas_tray = 1;
    o.first_job   = {{"external_device", {{"camera", true}, {"type", "0303"}, {"u_disk", false}}}};
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.spools().size() == 1; }));

    // A delta that changes neither, then the recorded unplug, which changes both.
    p.session->rpc(9031, {{"heater_bed", {{"temperature", 40}}}}, 1s).wait();
    p.session->rpc(9031, UNPLUG_6000, 1s).wait();
    CHECK(until([&] { return p.spools().size() == 2; }));
    CHECK(p.seen->spool_reads == 2);
    // The same again changes nothing; another device type alone, or the CANVAS alone, does.
    p.session->rpc(9031, UNPLUG_6000, 1s).wait();
    p.session->rpc(9031, {{"external_device", {{"type", "0303"}}}}, 1s).wait();
    CHECK(until([&] { return p.seen->spool_reads == 3; }));
    p.session->rpc(9031, {{"canvas_info", {{"canvas_list", connected_canvas(0)}}}}, 1s).wait();
    CHECK(until([&] { return p.seen->spool_reads == 4; }));
    std::this_thread::sleep_for(100ms);
    CHECK(p.seen->spool_reads == 4);
}

TEST_CASE("A delta without an id that changes only the external device reads the external spool again", "[ElegooCC2Session]")
{
    Options o;
    o.canvas_tray = 1;
    o.first_job   = {{"external_device", {{"camera", true}, {"type", "0303"}, {"u_disk", false}}}};
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.spools().size() == 1; }));
    p.session->rpc(9030, {{"external_device", {{"type", "0"}}}}, 1s).wait();
    CHECK(until([&] { return p.seen->spool_reads == 2; }));
    // The same type again changes nothing.
    p.session->rpc(9030, {{"external_device", {{"type", "0"}}}}, 1s).wait();
    std::this_thread::sleep_for(100ms);
    CHECK(p.seen->spool_reads == 2);
}

TEST_CASE("An external spool answer that comes after the answer to a later read changes nothing", "[ElegooCC2Session]")
{
    // The session's own read (after an unplug) and a caller's, either one sent first and answered last, with a failure.
    const bool caller_first = GENERATE(false, true);
    CAPTURE(caller_first);
    Options o;
    o.spool_answer = SPOOL_1061;
    o.canvas_tray  = 1;
    o.first_job    = {{"external_device", {{"camera", true}, {"type", "0303"}, {"u_disk", false}}}};
    o.late_spool   = 2;
    o.late_fails   = true;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.spools().size() == 1; }));

    std::future<json> caller;
    if (caller_first) {
        caller = p.call(1061);
        REQUIRE(until([&] { return p.seen->spool_reads == 2; }));
        p.session->rpc(9031, UNPLUG_6000, 1s).wait();
    } else {
        p.session->rpc(9031, UNPLUG_6000, 1s).wait();
        REQUIRE(until([&] { return p.seen->spool_reads == 2; }));
        caller = p.call(1061);
    }
    // The caller gets the answer to the latest read, and so does the GUI.
    REQUIRE(caller.wait_for(2s) == std::future_status::ready);
    CHECK(caller.get() == SPOOL_1061);
    std::this_thread::sleep_for(100ms);
    CHECK(p.seen->spool_reads == 3);
    CHECK(p.session->external_spool() == SPOOL_1061);
    const auto spools = p.spools();
    REQUIRE_FALSE(spools.empty());
    CHECK(spools.back() == SPOOL_1061);
    CHECK(std::find(spools.begin(), spools.end(), json()) == spools.end());
}

TEST_CASE("A caller's external spool read counts the answer to a later read once both are answered", "[ElegooCC2Session]")
{
    // The caller's read answers PLA; the session's own read after an unplug, sent later, answers PETG or a refusal.
    const bool refused = GENERATE(false, true);
    CAPTURE(refused);
    const json petg = {{"error_code", 0},
                       {"mono_filament_info", {{"filament_color", "#202020"}, {"filament_type", "PETG"}}}};
    Options o;
    o.spool_answer       = SPOOL_1061;
    o.later_spool_answer = refused ? json{{"error_code", 1}} : petg;
    o.later_spool_from   = 3;
    o.canvas_tray        = 1;
    o.first_job          = {{"external_device", {{"camera", true}, {"type", "0303"}, {"u_disk", false}}}};
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.spools().size() == 1; }));

    auto read = p.session->read_external_spool(1s);
    REQUIRE(read.read != 0);
    REQUIRE(read.answer.wait_for(2s) == std::future_status::ready);
    CHECK(read.answer.get() == SPOOL_1061);
    p.session->rpc(9031, UNPLUG_6000, 1s).wait();
    REQUIRE(until([&] { return p.spools().size() == 3; }));
    CHECK(p.session->settle_external_spool(read.read) == (refused ? json() : petg));
}

TEST_CASE("An external spool answer to a read sent before the CANVAS changed does not count", "[ElegooCC2Session]")
{
    // The caller's read answers PLA, but the CANVAS is unplugged (or another external device reported) just before that
    // answer, so it may describe the state before; the read the change makes answers PETG.
    const bool device_only = GENERATE(false, true);
    CAPTURE(device_only);
    const json petg = {{"error_code", 0},
                       {"mono_filament_info", {{"filament_color", "#202020"}, {"filament_type", "PETG"}}}};
    Options o;
    o.spool_answer            = SPOOL_1061;
    o.later_spool_answer      = petg;
    o.later_spool_from        = 3;
    o.canvas_tray             = 1;
    o.first_job               = {{"external_device", {{"camera", true}, {"type", "0303"}, {"u_disk", false}}}};
    o.delta_before_spool      = device_only ? json{{"external_device", {{"type", "0"}}}} : UNPLUG_6000;
    o.delta_before_spool_read = 2;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.spools().size() == 1; }));

    auto read = p.session->read_external_spool(1s);
    REQUIRE(read.read != 0);
    REQUIRE(until([&] { return p.seen->spool_reads == 3; }));
    REQUIRE(until([&] { return p.session->external_spool() == petg; }));
    // The GUI never got the answer of the read sent before the change, and neither does the caller.
    CHECK(p.spools() == std::vector<json>{SPOOL_1061, petg});
    REQUIRE(read.answer.wait_for(2s) == std::future_status::ready);
    CHECK(read.answer.get() != SPOOL_1061);
    CHECK(p.session->settle_external_spool(read.read) == petg);
}

TEST_CASE("A caller's external spool read that is not answered in time ends without data", "[ElegooCC2Session]")
{
    Options o;
    o.spool_answer = SPOOL_1061;
    o.late_spool   = 2; // the caller's read: its answer would come only after a later read's
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.spools().size() == 1; }));

    auto read = p.session->read_external_spool(1s);
    REQUIRE(until([&] { return p.seen->spool_reads == 2; }));
    // The caller gives up before the session times the read out: an earlier answer no longer counts.
    CHECK(p.session->settle_external_spool(read.read) == json());
    CHECK(p.session->external_spool() == json());
}

TEST_CASE("A resync reads the external spool again", "[ElegooCC2Session]")
{
    Printer p;
    REQUIRE(p.connected());
    REQUIRE(until([&] { return p.spools().size() == 1; }));
    p.call(9017).wait(); // a delta, then a gap
    CHECK(until([&] { return p.seen->full_reads == 2; }));
    CHECK(until([&] { return p.seen->spool_reads == 2; }));
}

TEST_CASE("An external spool read that is refused or not answered hands over no data", "[ElegooCC2Session]")
{
    Options o;
    const bool refuse = GENERATE(false, true);
    CAPTURE(refuse);
    (refuse ? o.refuse_spool : o.drop_spool) = true;
    Printer p(o);
    REQUIRE(p.connected());
    REQUIRE(until([&] { return !p.spools().empty(); }));
    CHECK(p.spools() == std::vector<json>{json()});
}
