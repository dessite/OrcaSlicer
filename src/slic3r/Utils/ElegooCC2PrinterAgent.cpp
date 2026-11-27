#include "ElegooCC2PrinterAgent.hpp"

#include "ElegooCC2Session.hpp"
#include "ElegooCC2Status.hpp"
#include "FilamentSync.hpp"
#include "Http.hpp"
#include "IPrinterAgent.hpp"
#include "MqttWebSocketClient.hpp"
#include "NetworkAgentFactory.hpp"
#include "bambu_networking.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>
#include <wx/app.h>
#include <wx/string.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace Slic3r {

namespace {

constexpr char cc2_model_id[]      = "Elegoo-CC2";
constexpr char cc2_mqtt_port[]     = "9001";
constexpr char cc2_default_token[] = "123456"; // What ElegooLink sends when the access code is empty
constexpr int canvas_request_id    = 1;
constexpr int canvas_method        = 2005;

std::optional<int> read_int_value(const nlohmann::json& value)
{
    if (!value.is_number_integer())
        return std::nullopt;
    if (value.is_number_unsigned()) {
        const auto v = value.get<std::uint64_t>();
        if (v > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
            return std::nullopt;
        return static_cast<int>(v);
    }
    const auto v = value.get<std::int64_t>();
    if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max())
        return std::nullopt;
    return static_cast<int>(v);
}

std::optional<int> read_int(const nlohmann::json& obj, const char* key)
{
    const auto it = obj.find(key);
    return it == obj.end() ? std::nullopt : read_int_value(*it);
}

std::optional<std::string> read_string(const nlohmann::json& obj, const char* key)
{
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_string())
        return std::nullopt;
    return it->get<std::string>();
}

bool is_valid_serial(const std::string& sn)
{
    if (sn.empty() || sn.size() > 64)
        return false;
    return std::all_of(sn.begin(), sn.end(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

// Explicit ASCII ranges: std::isalnum would also accept letters above 0x7F in a single-byte locale.
bool is_host_char(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-'; }

bool is_digits(const std::string& s)
{
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::string read_config_string(const DynamicPrintConfig& cfg, const char* key)
{
    const auto* option = cfg.opt<ConfigOptionString>(key);
    return option ? option->value : std::string();
}

// ASCII only: the <cctype> functions follow the C locale and would rewrite bytes of UTF-8 text in a single-byte one.
std::string normalize_type(const std::string& raw)
{
    constexpr char whitespace[] = " \t\n\v\f\r";
    const auto first            = raw.find_first_not_of(whitespace);
    if (first == std::string::npos)
        return {};
    std::string out = raw.substr(first, raw.find_last_not_of(whitespace) - first + 1);
    for (char& c : out)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    return out;
}

std::string make_client_id()
{
    std::random_device random;
    std::uniform_int_distribution<int> digit(0, 15);
    std::string id = "orca";
    for (int i = 0; i < 6; ++i)
        id += "0123456789abcdef"[digit(random)];
    return id;
}

std::string mask_serial(const std::string& sn) { return sn.size() > 2 ? "***" + sn.substr(sn.size() - 2) : "***"; }

const char* error_name(ElegooCC2PrinterAgent::Error error)
{
    using Error = ElegooCC2PrinterAgent::Error;
    switch (error) {
    case Error::None: return "None";
    case Error::Unauthorized: return "Unauthorized";
    case Error::HttpError: return "HttpError";
    case Error::BadSystemInfo: return "BadSystemInfo";
    case Error::NotCC2: return "NotCC2";
    case Error::ConnectFailed: return "ConnectFailed";
    case Error::Timeout: return "Timeout";
    case Error::MqttRejected: return "MqttRejected";
    case Error::SubscribeRejected: return "SubscribeRejected";
    case Error::RegisterRejected: return "RegisterRejected";
    case Error::TooManyClients: return "TooManyClients";
    case Error::BadResponse: return "BadResponse";
    case Error::NoCanvas: return "NoCanvas";
    case Error::NoTarget: return "NoTarget";
    case Error::Exception: return "Exception";
    }
    return "Unknown";
}

ElegooCC2PrinterAgent::Error to_error(MqttWebSocketClient::Status status)
{
    using Error  = ElegooCC2PrinterAgent::Error;
    using Status = MqttWebSocketClient::Status;
    switch (status) {
    case Status::Ok: return Error::None;
    case Status::Timeout: return Error::Timeout;
    case Status::ConnackRejected: return Error::MqttRejected;
    case Status::SubscribeRejected: return Error::SubscribeRejected;
    case Status::ProtocolError: return Error::BadResponse;
    case Status::ConnectFailed:
    case Status::HandshakeFailed:
    case Status::Closed: return Error::ConnectFailed;
    }
    return Error::ConnectFailed;
}

} // namespace

ElegooCC2PrinterAgent::Error ElegooCC2PrinterAgent::parse_system_info(unsigned http_status, const std::string& body, SystemInfo& out)
{
    out = {};
    // Http reports status 0 when curl got no HTTP answer: refused, unreachable or timed out.
    if (http_status == 0)
        return Error::ConnectFailed;
    if (http_status == 401)
        return Error::Unauthorized;
    if (http_status != 200)
        return Error::HttpError;

    const nlohmann::json doc = nlohmann::json::parse(body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
        return Error::BadSystemInfo;

    const auto error_code = read_int(doc, "error_code");
    if (!error_code.has_value() || *error_code != 0)
        return Error::BadSystemInfo;

    const auto info = doc.find("system_info");
    if (info == doc.end() || !info->is_object())
        return Error::BadSystemInfo;

    const auto model = read_string(*info, "machine_model");
    if (!model.has_value())
        return Error::BadSystemInfo;
    if (*model != "Centauri Carbon 2")
        return Error::NotCC2;

    const auto sn = read_string(*info, "sn");
    if (!sn.has_value() || !is_valid_serial(*sn))
        return Error::BadSystemInfo;

    out.sn            = *sn;
    out.machine_model = *model;
    if (const auto software = info->find("software_version"); software != info->end())
        out.ota_version = read_string(*software, "ota_version").value_or("");
    return Error::None;
}

ElegooCC2PrinterAgent::Error ElegooCC2PrinterAgent::parse_canvas_info(const nlohmann::json& result, std::vector<CanvasUnit>& out)
{
    out.clear();
    if (!result.is_object())
        return Error::BadResponse;

    const auto error_code = read_int(result, "error_code");
    if (!error_code.has_value() || *error_code != 0)
        return Error::BadResponse;

    const auto canvas_info = result.find("canvas_info");
    if (canvas_info == result.end() || !canvas_info->is_object())
        return Error::BadResponse;

    const auto canvas_list = canvas_info->find("canvas_list");
    if (canvas_list == canvas_info->end() || !canvas_list->is_array())
        return Error::BadResponse;

    std::vector<CanvasUnit> units;
    for (const auto& unit_json : *canvas_list) {
        if (!unit_json.is_object())
            return Error::BadResponse;

        // Only these two states are known; anything else would make the snapshot silently drop the unit.
        const auto connected = read_int(unit_json, "connected");
        if (connected != 0 && connected != 1)
            return Error::BadResponse;
        if (connected == 0)
            continue;

        const auto tray_list = unit_json.find("tray_list");
        if (tray_list == unit_json.end() || !tray_list->is_array() || tray_list->size() != 4)
            return Error::BadResponse;

        CanvasUnit unit{};
        std::array<bool, 4> seen{};
        for (const auto& tray_json : *tray_list) {
            if (!tray_json.is_object())
                return Error::BadResponse;

            const auto tray_id = read_int(tray_json, "tray_id");
            if (!tray_id.has_value() || *tray_id < 0 || *tray_id >= 4 || seen[static_cast<std::size_t>(*tray_id)])
                return Error::BadResponse;

            const auto status = read_int(tray_json, "status");
            if (!status.has_value() || *status < 0 || *status > 2)
                return Error::BadResponse;

            CanvasTray tray;
            tray.status          = *status;
            tray.brand           = read_string(tray_json, "brand").value_or("");
            tray.name            = read_string(tray_json, "filament_name").value_or("");
            tray.type            = read_string(tray_json, "filament_type").value_or("");
            tray.color           = read_string(tray_json, "filament_color").value_or("");
            tray.max_nozzle_temp = read_int(tray_json, "max_nozzle_temp").value_or(0);

            const auto idx = static_cast<std::size_t>(*tray_id);
            seen[idx]      = true;
            unit[idx]      = std::move(tray);
        }
        units.push_back(std::move(unit));
    }

    if (units.empty())
        return Error::NoCanvas;
    // The AMS document builder refuses more units than ParseV1_0 can read; reject them here as a bad answer.
    if (units.size() > FilamentSync::max_ams_units)
        return Error::BadResponse;

    out = std::move(units);
    return Error::None;
}

std::vector<std::array<FilamentSync::AmsSlot, 4>> ElegooCC2PrinterAgent::to_ams_slots(const std::vector<CanvasUnit>& units,
                                                                                      const PresetCollection& filaments)
{
    std::vector<std::array<FilamentSync::AmsSlot, 4>> out;
    out.reserve(units.size());
    for (const CanvasUnit& unit : units) {
        std::array<FilamentSync::AmsSlot, 4> slots{};
        for (std::size_t i = 0; i < unit.size(); ++i) {
            const CanvasTray& tray = unit[i];
            if (tray.status != 1 && tray.status != 2)
                continue;

            FilamentSync::AmsSlot& slot = slots[i];
            slot.present                = true;
            slot.type                   = normalize_type(tray.type);
            if (const auto color = FilamentSync::parse_hex_rgb(tray.color))
                slot.color_rgba = *color;
            if (!slot.type.empty() && !slot.color_rgba.empty())
                slot.filament_id = FilamentSync::match_filament_preset(filaments, {tray.brand, tray.name, slot.type});
            if (tray.max_nozzle_temp > 0)
                slot.nozzle_temp_max = tray.max_nozzle_temp;
        }
        out.push_back(std::move(slots));
    }
    return out;
}

std::optional<std::string> ElegooCC2PrinterAgent::printer_model_id(Preset& printer, PresetBundle* preset_bundle)
{
    // The preset getter reads printer_model unchecked, so a preset without it must not reach the getter.
    if (!printer.config.opt<ConfigOptionString>("printer_model"))
        return std::nullopt;
    return printer.get_current_printer_type(preset_bundle);
}

std::optional<ElegooCC2PrinterAgent::Target> ElegooCC2PrinterAgent::resolve_target(const DynamicPrintConfig& printer_cfg,
                                                                                   const std::string& model_id,
                                                                                   const std::string& dev_id)
{
    if (model_id != cc2_model_id)
        return std::nullopt;
    const std::string print_host = read_config_string(printer_cfg, "print_host");
    const std::string port       = read_config_string(printer_cfg, "printhost_port");
    // Checked before the path is stripped, which would hide a query, a fragment or userinfo after it. The agent speaks only
    // plain HTTP and WebSocket, so a secure address is refused rather than sent the token unencrypted.
    if (print_host.empty() || print_host.find_first_of("?#@") != std::string::npos || print_host.rfind("https://", 0) == 0 ||
        dev_id != MachineObject::dev_id_from_address(print_host, port))
        return std::nullopt;

    // Without printhost_port the address keeps a port written into print_host.
    Target target{dev_id, MachineObject::dev_id_from_address(print_host), port, read_config_string(printer_cfg, "printhost_apikey")};
    if (const auto colon = target.host.find(':'); colon != std::string::npos) {
        const std::string inline_port = target.host.substr(colon + 1);
        if (!is_digits(inline_port))
            return std::nullopt;
        if (target.http_port.empty())
            target.http_port = inline_port;
        target.host.erase(colon);
    }
    // Only an IPv4 address or a DNS name, so nothing else reaches the URL or the logs; IPv6 is not supported yet.
    if (target.host.empty() || !std::all_of(target.host.begin(), target.host.end(), is_host_char) ||
        (!target.http_port.empty() && !is_digits(target.http_port)))
        return std::nullopt;
    if (target.token.empty())
        target.token = cc2_default_token;
    return target;
}

ElegooCC2PrinterAgent::Error ElegooCC2PrinterAgent::query_canvas(const std::string& host,
                                                                 const std::string& mqtt_port,
                                                                 const std::string& sn,
                                                                 const std::string& token,
                                                                 const std::string& client_id,
                                                                 std::chrono::steady_clock::time_point deadline,
                                                                 nlohmann::json& canvas_result)
{
    using Status                    = MqttWebSocketClient::Status;
    canvas_result                   = nullptr;
    const std::string device_topic  = "elegoo/" + sn + "/";
    const std::string session_topic = device_topic + client_id + "/";

    MqttWebSocketClient client(deadline);
    const Error error = [&] {
        std::uint8_t connack_code = 0;
        Status status             = client.connect(host, mqtt_port, client_id, "elegoo", token, connack_code);
        if (status == Status::Ok)
            status = client.subscribe({session_topic + "register_response", session_topic + "api_response"});
        if (status == Status::Ok)
            status = client.publish(device_topic + "api_register",
                                    nlohmann::json{{"client_id", client_id}, {"request_id", client_id}}.dump());
        std::string payload;
        if (status == Status::Ok)
            status = client.wait_for([&](const std::string& topic,
                                         const std::string&) { return topic == session_topic + "register_response"; },
                                     payload);
        if (status != Status::Ok)
            return to_error(status);

        const std::string answer = read_string(nlohmann::json::parse(payload, nullptr, false), "error").value_or("");
        if (answer == "too many clients")
            return Error::TooManyClients;
        if (answer != "ok" && answer != "already registered")
            return Error::RegisterRejected;

        status = client.publish(session_topic + "api_request", nlohmann::json{{"id", canvas_request_id}, {"method", canvas_method}}.dump());
        if (status == Status::Ok)
            status = client.wait_for(
                [&](const std::string& topic, const std::string& body) {
                    if (topic != session_topic + "api_response")
                        return false;
                    const nlohmann::json doc = nlohmann::json::parse(body, nullptr, false);
                    return read_int(doc, "id") == canvas_request_id && read_int(doc, "method") == canvas_method;
                },
                payload);
        if (status != Status::Ok)
            return to_error(status);

        nlohmann::json doc = nlohmann::json::parse(payload, nullptr, false);
        const auto result  = doc.find("result");
        if (result == doc.end())
            return Error::BadResponse;
        canvas_result = std::move(*result);
        return Error::None;
    }();
    client.close();
    return error;
}

void ElegooCC2PrinterAgent::apply_snapshot(MachineObject& obj, const std::vector<std::array<FilamentSync::AmsSlot, 4>>& slots)
{
    DevFilaSystemParser::ParseV1_0(FilamentSync::build_ams_print_json(slots, "CANVAS"), &obj, obj.GetFilaSystem().get(), false);
    mark_snapshot_ready(obj);
}

void ElegooCC2PrinterAgent::mark_snapshot_ready(MachineObject& obj)
{
    obj.printer_type = cc2_model_id;
    obj.set_filament_snapshot_ready(true);
}

void ElegooCC2PrinterAgent::mark_snapshot_failed(MachineObject& obj) { obj.set_filament_snapshot_ready(false); }

namespace {

using Clock = std::chrono::steady_clock;

// Null in the unit tests, which run without the application.
GUI::GUI_App* running_app() { return wxTheApp ? &GUI::wxGetApp() : nullptr; }

bool read_use_printer_agents()
{
    GUI::GUI_App* app = running_app();
    return app && app->app_config && app->app_config->get_bool("use_printer_agents");
}

void notify_in_app(const MachineObject* obj, const std::string& msg)
{
    if (GUI::GUI_App* app = running_app())
        app->push_notification(obj, wxString::FromUTF8(msg));
}

std::optional<ElegooCC2PrinterAgent::Target> resolve_from_preset(const std::string& dev_id)
{
    GUI::GUI_App* app = running_app();
    if (!app || !app->preset_bundle)
        return std::nullopt;
    Preset& printer     = app->preset_bundle->printers.get_edited_preset();
    const auto model_id = ElegooCC2PrinterAgent::printer_model_id(printer, app->preset_bundle);
    return model_id ? ElegooCC2PrinterAgent::resolve_target(printer.config, *model_id, dev_id) : std::nullopt;
}

MachineObject* find_machine(GUI::GUI_App* app, const std::string& dev_id)
{
    DeviceManager* manager = app ? app->getDeviceManager() : nullptr;
    return manager ? manager->get_my_machine(dev_id) : nullptr;
}

// Rounded up, so the session's deadline is never earlier than the caller's.
std::chrono::milliseconds remaining(Clock::time_point deadline)
{ return std::max(std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()), std::chrono::milliseconds(0)); }

// The job a pause, resume or stop envelope names, if any (MachineObject::command_task_cancel sends one).
std::string envelope_job_id(const std::string& json_str)
{
    const nlohmann::json doc = nlohmann::json::parse(json_str, nullptr, false);
    const auto print         = doc.is_object() ? doc.find("print") : doc.end();
    return doc.is_object() && print != doc.end() && print->is_object() ? read_string(*print, "job_id").value_or("") : "";
}

} // namespace

struct ElegooCC2PrinterAgent::Shared : std::enable_shared_from_this<Shared>
{
    Shared(std::string id,
           std::function<bool()> flag,
           std::function<void(const MachineObject*, const std::string&)> notify_fn,
           TestConnection connection)
        : client_id(std::move(id))
        , read_flag(std::move(flag))
        , notify(std::move(notify_fn))
        , resolve(std::move(connection.resolve))
        , mqtt_port(std::move(connection.mqtt_port))
        , timings(connection.timings ? *connection.timings : ElegooCC2Timings{})
        , flag_check(std::max(connection.flag_check, std::chrono::milliseconds(1)))
    {}

    // A pause, resume or stop in flight: the command, the job it is meant for and the generation it was accepted in.
    using CommandKey = std::tuple<std::string, std::string, std::uint64_t>;

    const std::string client_id;
    // These three run on the GUI thread only: AppConfig, the preset and the notification are not thread-safe.
    const std::function<bool()> read_flag;
    const std::function<void(const MachineObject*, const std::string&)> notify;
    const std::function<std::optional<Target>(const std::string&)> resolve;
    const std::string mqtt_port;
    const ElegooCC2Timings timings;
    const std::chrono::milliseconds flag_check;

    std::mutex mutex; // guards everything below
    OnLocalConnectedFn on_local_connect;
    OnMessageFn on_local_message;
    QueueOnMainFn queue_on_main;
    // Chosen by the last use_printer_agents read on the GUI thread: with it on, commands answer for the session even
    // while it is reconnecting or has failed; with it off they answer as in PR-1.
    bool session_mode   = false;
    std::string dev_id; // the printer of the running session
    std::string token;  // of the running session, to tell whether the preset changed it
    bool token_refreshed = false;
    // Raised by every start and stop, so callbacks of an earlier session are dropped even while generations read zero.
    std::uint64_t attempt = 0;
    std::shared_ptr<ElegooCC2Session> session;
    bool pushing = true;
    std::string shown_job; // the job of the last status the GUI received: the job a pause, resume or stop is meant for
    std::set<CommandKey> commands_in_flight;
    std::vector<std::future<void>> commands;
    std::condition_variable timer_wake;
    bool timer_stop = false;
    std::thread timer;

    // Holds a command's key in the in-flight set for as long as anyone owns it, whatever ends the command.
    struct InFlight
    {
        std::weak_ptr<Shared> owner;
        CommandKey key;
        ~InFlight()
        {
            if (auto self = owner.lock()) {
                std::lock_guard<std::mutex> lock(self->mutex);
                self->commands_in_flight.erase(key);
            }
        }
    };

    // Runs fn on the GUI thread; without a GUI queue it is dropped rather than run on the caller's thread.
    void post(std::function<void()> fn)
    {
        QueueOnMainFn queue;
        {
            std::lock_guard<std::mutex> lock(mutex);
            queue = queue_on_main;
        }
        if (queue)
            queue(std::move(fn));
    }

    // GUI thread. The session of this attempt, while its generation gen is live; null otherwise.
    std::shared_ptr<ElegooCC2Session> current(std::uint64_t id, std::uint64_t gen)
    {
        std::shared_ptr<ElegooCC2Session> live;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (id == attempt)
                live = session;
        }
        return live && live->generation() == gen ? live : nullptr;
    }

    // Takes the session out of reach of every callback; the caller shuts it down outside the mutex.
    std::shared_ptr<ElegooCC2Session> release()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++attempt;
        return std::move(session);
    }

    // GUI thread, outside every mutex: back to the PR-1 behaviour, with no session, timer or command left running.
    void leave()
    {
        stop_timer();
        if (auto stopped = release())
            stopped->shutdown();
        // The session is down, so every command task ends at once.
        std::vector<std::future<void>> finished;
        {
            std::lock_guard<std::mutex> lock(mutex);
            finished = std::move(commands);
        }
    }

    // GUI thread, with no session running.
    void start(const Target& target)
    {
        std::uint64_t id;
        {
            std::lock_guard<std::mutex> lock(mutex);
            id    = ++attempt;
            token = target.token;
        }
        const std::weak_ptr<Shared> weak = weak_from_this();
        // Session thread: hand everything to the GUI thread, which checks the attempt and generation when it runs.
        auto to_gui = [weak](std::function<void(Shared&)> fn) {
            if (auto self = weak.lock())
                self->post([weak, fn = std::move(fn)] {
                    if (auto self = weak.lock())
                        fn(*self);
                });
        };
        ElegooCC2Session::Callbacks callbacks;
        callbacks.on_connect = [to_gui, id](std::uint64_t gen, bool ok, std::string reason) {
            to_gui([id, gen, ok, reason](Shared& self) { self.connected(id, gen, ok, reason); });
        };
        callbacks.on_status = [to_gui, id](std::uint64_t gen, nlohmann::json status) {
            to_gui([id, gen, status = std::move(status)](Shared& self) { self.deliver(id, gen, status, false); });
        };
        callbacks.on_canvas = [to_gui, id](std::uint64_t gen, nlohmann::json result) {
            to_gui([id, gen, result = std::move(result)](Shared& self) { self.canvas(id, gen, result); });
        };
        auto started = ElegooCC2Session::start(target, mqtt_port, client_id, std::move(callbacks), timings);
        std::lock_guard<std::mutex> lock(mutex);
        session = std::move(started);
    }

    // GUI thread.
    void connected(std::uint64_t id, std::uint64_t gen, bool ok, const std::string& reason)
    {
        GUI::GUI_App* app = running_app();
        if (app && app->is_closing())
            return;
        OnLocalConnectedFn callback;
        std::string device;
        bool refresh = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (id != attempt)
                return;
            callback = on_local_connect;
            device   = dev_id;
            if (!ok) {
                refresh = reason == "unauthorized" && !token_refreshed;
                token_refreshed |= refresh;
            }
        }
        if (ok) {
            if (current(id, gen) && callback)
                callback(ConnectStatusOk, device, "");
            return;
        }
        // A 401 may only mean the access code changed in the preset since the session started: try that once.
        if (refresh) {
            const auto target = resolve(device);
            std::string old_token;
            {
                std::lock_guard<std::mutex> lock(mutex);
                old_token = token;
            }
            if (target && target->token != old_token) {
                if (auto stopped = release())
                    stopped->shutdown();
                start(*target);
                return;
            }
        }
        // The session has given up for good.
        leave();
        // Neutral reasons only: the GUI clears the access code on "5" and shows a network hint on "-1".
        if (callback)
            callback(ConnectStatusFailed, device, reason);
    }

    // GUI thread. A status, or another answer the GUI parses like one when always is set.
    void deliver(std::uint64_t id, std::uint64_t gen, const nlohmann::json& message, bool always)
    {
        if (!current(id, gen))
            return;
        OnMessageFn callback;
        std::string device;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if ((!always && !pushing) || !on_local_message)
                return;
            callback = on_local_message;
            device   = dev_id;
            // Only what the GUI actually receives: it is the job the user acts on.
            if (const auto print = message.find("print"); print != message.end() && print->is_object())
                shown_job = read_string(*print, "job_id").value_or("");
        }
        callback(device, message.dump());
    }

    // GUI thread. A CANVAS read the session made on its own (after a reconnect or a filament change) updates the slots;
    // a failed one (null) withdraws their readiness.
    void canvas(std::uint64_t id, std::uint64_t gen, const nlohmann::json& result)
    {
        if (!current(id, gen))
            return;
        GUI::GUI_App* app = running_app();
        if (!app || app->is_closing())
            return;
        std::string device;
        {
            std::lock_guard<std::mutex> lock(mutex);
            device = dev_id;
        }
        MachineObject* obj = find_machine(app, device);
        if (!obj)
            return;
        // The filament presets are needed only to apply valid slots; a failed read withdraws the readiness without them.
        try {
            std::vector<CanvasUnit> units;
            if (app->preset_bundle && parse_canvas_info(result, units) == Error::None) {
                apply_snapshot(*obj, to_ams_slots(units, app->preset_bundle->filaments));
                return;
            }
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 CANVAS update failed: " << e.what();
        }
        mark_snapshot_failed(*obj);
    }

    // GUI thread.
    void notify_failure(std::uint64_t id, std::uint64_t gen, const std::string& command, bool timed_out)
    {
        if (!current(id, gen))
            return;
        GUI::GUI_App* app = running_app();
        if (app && app->is_closing())
            return;
        std::string device;
        {
            std::lock_guard<std::mutex> lock(mutex);
            device = dev_id;
        }
        std::string message;
        if (timed_out)
            message = _u8L("The printer did not answer in time.");
        else if (command == "pause")
            message = _u8L("The printer did not pause the print.");
        else if (command == "resume")
            message = _u8L("The printer did not resume the print.");
        else
            message = _u8L("The printer did not stop the print.");
        notify(find_machine(app, device), message);
    }

    // GUI thread. Sends pause (1021), resume (1023) or stop (1022) for the job without waiting for the answer;
    // the session sends it only while that job and generation are still the printer's.
    void job_command(const std::shared_ptr<ElegooCC2Session>& live,
                     std::uint64_t id,
                     std::uint64_t gen,
                     const std::string& command,
                     const std::string& named_job)
    {
        const int method = command == "pause" ? 1021 : command == "resume" ? 1023 : 1022;
        std::string job;
        std::vector<std::future<void>> finished;
        {
            std::lock_guard<std::mutex> lock(mutex);
            job = named_job.empty() ? shown_job : named_job;
            if (!commands_in_flight.emplace(command, job, gen).second)
                return; // the same command for the same job is still waiting for its answer
            const auto done = std::partition(commands.begin(), commands.end(), [](const std::future<void>& task) {
                return task.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
            });
            std::move(done, commands.end(), std::back_inserter(finished));
            commands.erase(done, commands.end());
        }
        // Built in place: a moved-from InFlight would erase the key when it goes.
        std::shared_ptr<InFlight> in_flight(new InFlight{weak_from_this(), CommandKey{command, job, gen}});
        const auto deadline = Clock::now() + timings.rpc_default;
        auto run = [weak = weak_from_this(), live, id, gen, command, method, job, deadline, timings_rpc = timings.rpc_default,
                    in_flight]() mutable {
            const auto keep_key = std::move(in_flight);
            enum class Notice { None, Refused, Late } notice = Notice::None;
            try {
                // The session checks the deadline, job and generation where it queues the request; the deadline also
                // ends the call, so the timeout argument is not used.
                const ElegooCC2Session::Guard guard{gen, job, deadline};
                static_cast<void>(live->rpc(method, nlohmann::json::object(), timings_rpc, guard).get());
            } catch (const ElegooCC2Session::Stale&) {
                // Also a new generation; the GUI drops the notice then.
                BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 " << command << " not sent: the printer's job is not the one shown";
                notice = Notice::Refused;
            } catch (const ElegooCC2Session::PrinterError& e) {
                BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 " << command << " refused, error code " << e.error_code;
                notice = Notice::Refused;
            } catch (const ElegooCC2Session::BadReply&) {
                BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 " << command << " got an invalid answer";
                notice = Notice::Refused;
            } catch (const ElegooCC2Session::Timeout&) {
                notice = Notice::Late;
            } catch (const std::exception& e) {
                // Shutdown, disconnect or a new generation: nobody waits for this command any more.
                BOOST_LOG_TRIVIAL(info) << "Elegoo CC2 " << command << " ended: " << e.what();
            }
            if (notice == Notice::None)
                return;
            if (auto self = weak.lock())
                self->post([weak, id, gen, command, late = notice == Notice::Late] {
                    if (auto self = weak.lock())
                        self->notify_failure(id, gen, command, late);
                });
        };
        auto task = std::async(std::launch::async, std::move(run));
        std::lock_guard<std::mutex> lock(mutex);
        commands.push_back(std::move(task));
    }

    // GUI thread.
    void start_timer()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (timer.joinable())
            return;
        timer_stop = false;
        timer      = std::thread([weak = weak_from_this(), period = flag_check] {
            try {
                for (;;) {
                    // The agent joins this thread before it releases its state, so the lock always succeeds.
                    const auto self = weak.lock();
                    if (!self)
                        return;
                    std::unique_lock<std::mutex> lock(self->mutex);
                    if (self->timer_wake.wait_for(lock, period, [&] { return self->timer_stop; }))
                        return;
                    lock.unlock();
                    self->post([weak] {
                        if (auto self = weak.lock())
                            self->check_flag();
                    });
                }
            } catch (const std::exception& e) {
                BOOST_LOG_TRIVIAL(error) << "Elegoo CC2 flag check stopped: " << e.what();
            }
        });
    }

    // GUI thread, never from the timer thread.
    void stop_timer()
    {
        std::thread stopped;
        {
            std::lock_guard<std::mutex> lock(mutex);
            timer_stop = true;
            stopped    = std::move(timer);
        }
        timer_wake.notify_all();
        if (stopped.joinable())
            stopped.join();
    }

    // GUI thread: use_printer_agents switched off ends session mode.
    void check_flag()
    {
        if (read_flag())
            return;
        BOOST_LOG_TRIVIAL(info) << "Elegoo CC2 session closed: use_printer_agents is off";
        set_session_mode(false);
        leave();
    }

    void set_session_mode(bool on)
    {
        std::lock_guard<std::mutex> lock(mutex);
        session_mode = on;
    }
};

ElegooCC2PrinterAgent::ElegooCC2PrinterAgent(std::string log_dir)
    : ElegooCC2PrinterAgent(std::move(log_dir),
                            read_use_printer_agents,
                            notify_in_app,
                            TestConnection{resolve_from_preset, cc2_mqtt_port, nullptr, std::chrono::seconds(10)})
{}

ElegooCC2PrinterAgent::ElegooCC2PrinterAgent(std::string /*log_dir*/,
                                             std::function<bool()> read_flag,
                                             std::function<void(const MachineObject*, const std::string&)> notify,
                                             TestConnection connection)
    : m_client_id(make_client_id())
    , m_shared(std::make_shared<Shared>(m_client_id, std::move(read_flag), std::move(notify), std::move(connection)))
{}

// No command task, timer or session callback may outlive the agent's state.
ElegooCC2PrinterAgent::~ElegooCC2PrinterAgent() { m_shared->leave(); }

std::optional<std::string> ElegooCC2PrinterAgent::job_command(const std::string& json_str)
{
    const nlohmann::json doc = nlohmann::json::parse(json_str, nullptr, false);
    if (!doc.is_object())
        return std::nullopt;
    const auto command = [&](const char* section) -> std::string {
        const auto it = doc.find(section);
        return it != doc.end() && it->is_object() ? read_string(*it, "command").value_or("") : "";
    };
    const std::string print = command("print");
    if (print == "pause" || print == "resume" || print == "stop")
        return print;
    const std::string pushing = command("pushing");
    if (pushing == "pushall")
        return pushing;
    if (pushing == "start" || pushing == "stop")
        return "push_" + pushing;
    if (command("info") == "get_version")
        return std::string("get_version");
    return std::nullopt;
}

std::optional<std::vector<ElegooCC2PrinterAgent::CanvasUnit>> ElegooCC2PrinterAgent::dialog_canvas() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_dialog_canvas;
}

std::shared_ptr<ElegooCC2Session> ElegooCC2PrinterAgent::session() const
{
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    return m_shared->session;
}

AgentInfo ElegooCC2PrinterAgent::get_agent_info_static()
{ return AgentInfo{ELEGOO_CC2_PRINTER_AGENT_ID, "Elegoo CC2", "0.1.0", "Elegoo Centauri Carbon 2 CANVAS filament sync"}; }

// No cloud: the printer is reached over LAN only.
void ElegooCC2PrinterAgent::set_cloud_agent(std::shared_ptr<ICloudServiceAgent>) {}

int ElegooCC2PrinterAgent::send_message(std::string, std::string, int, int) { return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED; }

// Runs on the GUI thread. With use_printer_agents off nothing connects: the filament read opens its own short session.
int ElegooCC2PrinterAgent::connect_printer(const PrinterConnectionParams& params)
{
    const bool use_session = m_shared->read_flag();
    m_shared->set_session_mode(use_session);
    m_shared->leave();
    if (!use_session)
        return BAMBU_NETWORK_SUCCESS;

    // The access code comes from the preset only, never from the connection parameters.
    const auto target = m_shared->resolve(params.dev_id);
    if (!target) {
        BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2: the printer preset does not point at the selected printer";
        return BAMBU_NETWORK_ERR_CONNECT_FAILED;
    }
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        m_shared->dev_id          = params.dev_id;
        m_shared->token_refreshed = false;
        m_shared->pushing         = true;
        m_shared->shown_job.clear();
    }
    m_shared->start(*target);
    m_shared->start_timer();
    return BAMBU_NETWORK_SUCCESS;
}

int ElegooCC2PrinterAgent::disconnect_printer()
{
    m_shared->leave();
    return BAMBU_NETWORK_SUCCESS;
}

// Runs on the GUI thread. Answers come back through the local message callback, like a printer's own.
int ElegooCC2PrinterAgent::send_message_to_printer(std::string dev_id, std::string json_str, int, int)
{
    const auto command = job_command(json_str);
    if (!command)
        return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED;
    std::shared_ptr<ElegooCC2Session> live;
    std::uint64_t id = 0;
    std::string session_dev_id;
    bool session_mode = false;
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        live           = m_shared->session;
        id             = m_shared->attempt;
        session_dev_id = m_shared->dev_id;
        session_mode   = m_shared->session_mode;
    }
    // Outside session mode (use_printer_agents off) the agent answers as in PR-1.
    if (!session_mode)
        return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED;
    // The session belongs to one printer; nothing true can be answered for another or without a live generation.
    const std::uint64_t gen = live ? live->generation() : 0;
    if (dev_id != session_dev_id || gen == 0)
        return BAMBU_NETWORK_ERR_SEND_MSG_FAILED;

    if (*command == "push_start" || *command == "push_stop") {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        m_shared->pushing = *command == "push_start";
    } else if (*command == "pushall") {
        m_shared->post([weak = std::weak_ptr<Shared>(m_shared), id, gen, status = live->status_snapshot().push_status()] {
            if (auto self = weak.lock())
                self->deliver(id, gen, status, true);
        });
    } else if (*command == "get_version") {
        const auto info = live->system_info();
        if (!info || info->ota_version.empty())
            return BAMBU_NETWORK_ERR_SEND_MSG_FAILED;
        m_shared->post([weak = std::weak_ptr<Shared>(m_shared), id, gen,
                        version = ElegooCC2Status::version_info(info->ota_version, info->machine_model)] {
            if (auto self = weak.lock())
                self->deliver(id, gen, version, true);
        });
    } else {
        m_shared->job_command(live, id, gen, *command, envelope_job_id(json_str));
    }
    return BAMBU_NETWORK_SUCCESS;
}

// No discovery: GUI_App::select_machine creates the machine from the preset's print_host.
bool ElegooCC2PrinterAgent::start_discovery(bool, bool) { return true; }

int ElegooCC2PrinterAgent::bind_detect(std::string, std::string, detectResult&) { return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED; }

int ElegooCC2PrinterAgent::set_server_callback(OnServerErrFn) { return BAMBU_NETWORK_SUCCESS; }

std::string ElegooCC2PrinterAgent::get_user_selected_machine()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_selected_machine;
}

int ElegooCC2PrinterAgent::set_user_selected_machine(std::string dev_id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_selected_machine = std::move(dev_id);
    return BAMBU_NETWORK_SUCCESS;
}

int ElegooCC2PrinterAgent::start_print(PrintParams, OnUpdateStatusFn, WasCancelledFn, OnWaitFn)
{ return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED; }

int ElegooCC2PrinterAgent::start_local_print_with_record(PrintParams, OnUpdateStatusFn, WasCancelledFn, OnWaitFn)
{ return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED; }

int ElegooCC2PrinterAgent::start_send_gcode_to_sdcard(PrintParams, OnUpdateStatusFn, WasCancelledFn, OnWaitFn)
{ return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED; }

int ElegooCC2PrinterAgent::start_local_print(PrintParams, OnUpdateStatusFn, WasCancelledFn) { return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED; }

int ElegooCC2PrinterAgent::start_sdcard_print(PrintParams, OnUpdateStatusFn, WasCancelledFn) { return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED; }

int ElegooCC2PrinterAgent::set_on_ssdp_msg_fn(OnMsgArrivedFn) { return BAMBU_NETWORK_SUCCESS; }

int ElegooCC2PrinterAgent::set_on_printer_connected_fn(OnPrinterConnectedFn) { return BAMBU_NETWORK_SUCCESS; }

int ElegooCC2PrinterAgent::set_on_subscribe_failure_fn(GetSubscribeFailureFn) { return BAMBU_NETWORK_SUCCESS; }

int ElegooCC2PrinterAgent::set_on_message_fn(OnMessageFn) { return BAMBU_NETWORK_SUCCESS; }

int ElegooCC2PrinterAgent::set_on_user_message_fn(OnMessageFn) { return BAMBU_NETWORK_SUCCESS; }

int ElegooCC2PrinterAgent::set_on_local_connect_fn(OnLocalConnectedFn fn)
{
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    m_shared->on_local_connect = std::move(fn);
    return BAMBU_NETWORK_SUCCESS;
}

int ElegooCC2PrinterAgent::set_on_local_message_fn(OnMessageFn fn)
{
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    m_shared->on_local_message = std::move(fn);
    return BAMBU_NETWORK_SUCCESS;
}

int ElegooCC2PrinterAgent::set_queue_on_main_fn(QueueOnMainFn fn)
{
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    m_shared->queue_on_main = std::move(fn);
    return BAMBU_NETWORK_SUCCESS;
}

bool ElegooCC2PrinterAgent::fetch_from_session(const std::string& dev_id)
{
    // One budget for the whole read, so the GUI thread waits at most this long.
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    std::shared_ptr<ElegooCC2Session> live;
    std::string session_dev_id;
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        live           = m_shared->session;
        session_dev_id = m_shared->dev_id;
    }
    // A short session with the same client id would make the printer drop the persistent one, and the persistent one
    // belongs to its own printer only.
    std::vector<CanvasUnit> units;
    Error error = !live ? Error::ConnectFailed : session_dev_id != dev_id ? Error::NoTarget : Error::None;
    if (error == Error::None && !live->ready())
        error = Error::ConnectFailed;
    if (error == Error::None) {
        auto answer = live->rpc(canvas_method, nlohmann::json::object(), remaining(deadline));
        if (answer.wait_until(deadline) != std::future_status::ready) {
            error = Error::Timeout;
        } else {
            try {
                error = parse_canvas_info(answer.get(), units);
            } catch (const ElegooCC2Session::Timeout&) {
                error = Error::Timeout;
            } catch (const ElegooCC2Session::PrinterError&) {
                error = Error::BadResponse;
            } catch (const ElegooCC2Session::BadReply&) {
                error = Error::BadResponse;
            } catch (const std::exception&) {
                error = Error::ConnectFailed;
            }
        }
    }

    GUI::GUI_App* app  = running_app();
    MachineObject* obj = find_machine(app, dev_id);
    // Without the application (unit tests only) there is nothing to apply the slots to.
    if (error == Error::None && app) {
        if (!obj || !app->preset_bundle) {
            error = Error::NoTarget;
        } else {
            try {
                apply_snapshot(*obj, to_ams_slots(units, app->preset_bundle->filaments));
            } catch (const std::exception&) {
                error = Error::Exception;
            }
        }
    }
    if (error == Error::None) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_dialog_canvas = std::move(units);
        return true;
    }
    BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 filament sync through the session failed: " << error_name(error);
    if (obj)
        mark_snapshot_failed(*obj);
    return false;
}

bool ElegooCC2PrinterAgent::fetch_filament_info(std::string dev_id, FilamentSyncMode /*sync_mode*/)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_dialog_canvas.reset();
    }
    if (m_shared->read_flag())
        return fetch_from_session(dev_id);
    // use_printer_agents is off: commands answer as in PR-1 from now on. If it was just turned off, the short session below
    // must not overlap the persistent one with the same client id, and closing that may take the GUI thread's budget, so
    // this read fails and the next one takes the PR-1 path. With nothing open the PR-1 read runs at once.
    bool open = false;
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        m_shared->session_mode = false;
        open = m_shared->session || m_shared->timer.joinable() || !m_shared->commands.empty();
    }
    if (open) {
        m_shared->leave();
        BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 session closed before the filament read: use_printer_agents is off";
        if (MachineObject* obj = find_machine(running_app(), dev_id))
            mark_snapshot_failed(*obj);
        return false;
    }
    // Without the application (unit tests only) the read below has no preset or machine to work with.
    if (!running_app())
        return false;

    // One budget for the whole read, so the GUI thread waits at most this long.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);

    MachineObject* obj = nullptr;
    std::string host;
    SystemInfo info;
    Error error = Error::None;
    try {
        error = [&] {
            GUI::GUI_App& app             = GUI::wxGetApp();
            PresetBundle* preset_bundle   = app.preset_bundle;
            DeviceManager* device_manager = app.getDeviceManager();
            if (device_manager)
                obj = device_manager->get_my_machine(dev_id);
            if (!preset_bundle || !obj)
                return Error::NoTarget;

            Preset& printer     = preset_bundle->printers.get_edited_preset();
            const auto model_id = printer_model_id(printer, preset_bundle);
            if (!model_id)
                return Error::NoTarget;
            const auto target = resolve_target(printer.config, *model_id, dev_id);
            if (!target)
                return Error::NoTarget;
            host = target->host;

            unsigned http_status = 0;
            std::string body;
            const std::string authority = target->http_port.empty() ? target->host : target->host + ":" + target->http_port;
            // The token goes only in the query, never in a header, so libcurl has no credential header of Orca's to forward on a redirect.
            Http::get("http://" + authority + "/system/info?X-Token=" + Http::url_encode(target->token))
                .timeout_connect(1)
                .timeout_max(1)
                .size_limit(64 * 1024)
                .on_complete([&](std::string response, unsigned status) {
                    body        = std::move(response);
                    http_status = status;
                })
                .on_error([&](std::string response, std::string, unsigned status) {
                    body        = std::move(response);
                    http_status = status;
                })
                .perform_sync();
            Error step = parse_system_info(http_status, body, info);
            if (step != Error::None)
                return step;

            nlohmann::json canvas_result;
            step = query_canvas(target->host, cc2_mqtt_port, info.sn, target->token, m_client_id, deadline, canvas_result);
            if (step != Error::None)
                return step;

            std::vector<CanvasUnit> units;
            step = parse_canvas_info(canvas_result, units);
            if (step != Error::None)
                return step;
            apply_snapshot(*obj, to_ams_slots(units, preset_bundle->filaments));
            return Error::None;
        }();
    } catch (const std::exception&) {
        error = Error::Exception;
    }
    if (error == Error::None)
        return true;

    BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 filament sync failed: " << error_name(error) << ", host " << host << ", SN "
                               << mask_serial(info.sn);
    if (obj)
        mark_snapshot_failed(*obj);
    return false;
}

} // namespace Slic3r
