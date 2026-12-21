#include "ElegooCC2PrinterAgent.hpp"

#include "ElegooCC2Session.hpp"
#include "ElegooCC2Start.hpp"
#include "ElegooCC2Status.hpp"
#include "ElegooCC2Upload.hpp"
#include "FilamentSync.hpp"
#include "Http.hpp"
#include "IPrinterAgent.hpp"
#include "MqttWebSocketClient.hpp"
#include "NetworkAgentFactory.hpp"
#include "PrintHost.hpp"
#include "PrinterAgentJob.hpp"
#include "bambu_networking.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/format.hpp"
#include "slic3r/GUI/DeviceCore/DevDefs.h"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <boost/system/error_code.hpp>
#include <nlohmann/json.hpp>
#include <wx/app.h>
#include <wx/string.h>
#include <wx/thread.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <iterator>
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

constexpr char cc2_model_id[]      = "elegoo-elegoo-centauri-carbon-2";
constexpr char cc2_mqtt_port[]     = "9001";
constexpr char cc2_default_token[] = "123456"; // What ElegooLink sends when the access code is empty
constexpr int canvas_request_id    = 1;
constexpr int canvas_method        = 2005;
constexpr int spool_request_id     = 2;
constexpr int spool_method         = 1061; // The filament set on the external spool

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

// The machine's Ext tray with nothing on it, as a CC2 shows it while it knows no spool to show.
DevAmsTray empty_ext_tray() { return DevAmsTray(std::to_string(VIRTUAL_TRAY_MAIN_ID)); }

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

std::string authority(const ElegooCC2PrinterAgent::Target& target)
{ return target.http_port.empty() ? target.host : target.host + ":" + target.http_port; }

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

    const auto error_code = integer<int>(doc, "error_code");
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

    const auto error_code = integer<int>(result, "error_code");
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
        const auto connected = integer<int>(unit_json, "connected");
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

            const auto tray_id = integer<int>(tray_json, "tray_id");
            if (!tray_id.has_value() || *tray_id < 0 || *tray_id >= 4 || seen[static_cast<std::size_t>(*tray_id)])
                return Error::BadResponse;

            const auto status = integer<int>(tray_json, "status");
            if (!status.has_value() || *status < 0 || *status > 2)
                return Error::BadResponse;

            CanvasTray tray;
            tray.status          = *status;
            tray.brand           = read_string(tray_json, "brand").value_or("");
            tray.name            = read_string(tray_json, "filament_name").value_or("");
            tray.type            = read_string(tray_json, "filament_type").value_or("");
            tray.color           = read_string(tray_json, "filament_color").value_or("");
            tray.max_nozzle_temp = integer<int>(tray_json, "max_nozzle_temp").value_or(0);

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
                                                                 nlohmann::json& canvas_result,
                                                                 nlohmann::json& spool_result)
{
    using Status                    = MqttWebSocketClient::Status;
    canvas_result                   = nullptr;
    spool_result                    = nullptr;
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

        const auto request = [&](int id, int method, nlohmann::json& out) {
            Status status = client.publish(session_topic + "api_request", nlohmann::json{{"id", id}, {"method", method}}.dump());
            if (status == Status::Ok)
                status = client.wait_for(
                    [&](const std::string& topic, const std::string& body) {
                        if (topic != session_topic + "api_response")
                            return false;
                        const nlohmann::json doc = nlohmann::json::parse(body, nullptr, false);
                        return integer<int>(doc, "id") == id && integer<int>(doc, "method") == method;
                    },
                    payload);
            if (status != Status::Ok)
                return to_error(status);

            nlohmann::json doc = nlohmann::json::parse(payload, nullptr, false);
            const auto result  = doc.find("result");
            if (result == doc.end())
                return Error::BadResponse;
            out = std::move(*result);
            return Error::None;
        };
        if (const Error canvas_error = request(canvas_request_id, canvas_method, canvas_result); canvas_error != Error::None)
            return canvas_error;

        // Without a CANVAS the printer feeds from its external spool. That read is extra: a failed one, or a refusal (error_code
        // missing or not 0), leaves the spool unknown.
        std::vector<CanvasUnit> units;
        if (parse_canvas_info(canvas_result, units) == Error::NoCanvas &&
            (request(spool_request_id, spool_method, spool_result) != Error::None || integer<int>(spool_result, "error_code") != 0))
            spool_result = nullptr;
        return Error::None;
    }();
    client.close();
    return error;
}

ElegooCC2PrinterAgent::Error ElegooCC2PrinterAgent::apply_canvas_result(MachineObject& obj,
                                                                        const nlohmann::json& canvas_result,
                                                                        const nlohmann::json& spool_result,
                                                                        const PresetCollection& filaments)
{
    std::vector<CanvasUnit> units;
    const Error error = parse_canvas_info(canvas_result, units);
    if (error != Error::None && error != Error::NoCanvas)
        return error;
    apply_external_spool(obj, canvas_result, spool_result, filaments);
    apply_snapshot(obj, to_ams_slots(units, filaments));
    return Error::None;
}

std::optional<ElegooCC2PrinterAgent::CanvasTray> ElegooCC2PrinterAgent::parse_external_spool(const nlohmann::json& result)
{
    if (!result.is_object() || integer<int>(result, "error_code") != 0)
        return std::nullopt;
    const auto info = result.find("mono_filament_info");
    if (info == result.end() || !info->is_object())
        return std::nullopt;

    CanvasTray tray;
    tray.status = 1;
    tray.brand  = read_string(*info, "brand").value_or("");
    tray.name   = read_string(*info, "filament_name").value_or("");
    tray.type   = read_string(*info, "filament_type").value_or("");
    tray.color  = read_string(*info, "filament_color").value_or("");
    // A spool with no type or colour set on the printer holds no filament.
    if (normalize_type(tray.type).empty() || !FilamentSync::parse_hex_rgb(tray.color))
        return std::nullopt;
    // The firmware mixes units here: tenths of a degree (2300) or degrees (240). Not above 0 means none.
    const int max_nozzle_temp = integer<int>(*info, "max_nozzle_temp").value_or(0);
    tray.max_nozzle_temp      = max_nozzle_temp > 500 ? max_nozzle_temp / 10 : std::max(max_nozzle_temp, 0);
    return tray;
}

void ElegooCC2PrinterAgent::apply_snapshot(MachineObject& obj, const std::vector<std::array<FilamentSync::AmsSlot, 4>>& slots)
{
    DevFilaSystemParser::ParseV1_0(FilamentSync::build_ams_print_json(slots, "CANVAS"), &obj, obj.GetFilaSystem().get(), false);
    mark_snapshot_ready(obj);
}

void ElegooCC2PrinterAgent::apply_external_spool(MachineObject& obj,
                                                 const nlohmann::json& canvas_result,
                                                 const nlohmann::json& spool_result,
                                                 const PresetCollection& filaments)
{
    if (obj.vt_slot.empty())
        return;
    // The external spool counts only without a CANVAS; with one, or with no CANVAS state known, the Ext tray goes back to
    // the machine's empty default.
    std::vector<CanvasUnit> units;
    DevAmsTray ext = empty_ext_tray();
    if (const auto spool = parse_canvas_info(canvas_result, units) == Error::NoCanvas ? parse_external_spool(spool_result) : std::nullopt) {
        CanvasUnit unit{};
        unit[0]                          = *spool;
        const FilamentSync::AmsSlot slot = to_ams_slots({unit}, filaments)[0][0];
        // Field by field: MachineObject::parse_vt_tray looks the type up through the running application. An unmatched
        // spool keeps its type and colour without a placeholder, like an unrecognised CANVAS slot.
        ext.setting_id  = slot.filament_id;
        ext.m_fila_type = slot.type;
        ext.UpdateColorFromStr(slot.color_rgba);
        ext.cols  = {slot.color_rgba};
        ext.ctype = 1;
        if (slot.nozzle_temp_max > 0)
            ext.nozzle_temp_max = std::to_string(slot.nozzle_temp_max);
    }
    obj.vt_slot[0] = std::move(ext);
}

void ElegooCC2PrinterAgent::mark_snapshot_ready(MachineObject& obj)
{
    obj.printer_type = cc2_model_id;
    obj.set_filament_snapshot_ready(true);
}

void ElegooCC2PrinterAgent::mark_snapshot_failed(MachineObject& obj) { obj.set_filament_snapshot_ready(false); }

void ElegooCC2PrinterAgent::mark_canvas_unknown(MachineObject& obj)
{
    mark_snapshot_failed(obj);
    if (!obj.vt_slot.empty())
        obj.vt_slot[0] = empty_ext_tray();
}

namespace {

using Clock = std::chrono::steady_clock;

// Null in the unit tests, which run without the application.
GUI::GUI_App* running_app() { return wxTheApp ? &GUI::wxGetApp() : nullptr; }

bool read_use_printer_agents()
{
    GUI::GUI_App* app = running_app();
    return app && app->app_config && app->app_config->get_bool("use_printer_agents");
}

// GUI thread. Empty without the application, so the unit tests get a random client id.
std::string installation_id()
{
    GUI::GUI_App* app = running_app();
    return app && app->app_config ? app->app_config->get("slicer_uuid") : std::string();
}

void notify_in_app(const MachineObject* obj, const std::string& msg)
{
    if (GUI::GUI_App* app = running_app())
        app->push_notification(obj, wxString::FromUTF8(msg));
}

std::optional<ElegooCC2PrinterAgent::Target> resolve_from_preset(const std::string& dev_id)
{
    GUI::GUI_App* app = running_app();
    if (!app || app->is_closing() || !app->preset_bundle)
        return std::nullopt;
    Preset& printer     = app->preset_bundle->printers.get_edited_preset();
    const auto model_id = ElegooCC2PrinterAgent::printer_model_id(printer, app->preset_bundle);
    return model_id ? ElegooCC2PrinterAgent::resolve_target(printer.config, *model_id, dev_id) : std::nullopt;
}

// A Print or Send checks the edited preset from its worker thread. Only the GUI thread reads the preset bundle.
std::optional<ElegooCC2PrinterAgent::Target> resolve_selected_target(const std::string& dev_id)
{
    if (wxIsMainThread())
        return resolve_from_preset(dev_id);
    if (!wxTheApp)
        return std::nullopt;
    auto read = std::make_shared<std::packaged_task<std::optional<ElegooCC2PrinterAgent::Target>()>>(
        [dev_id] { return resolve_from_preset(dev_id); });
    auto result = read->get_future();
    wxTheApp->CallAfter([read] { (*read)(); });
    // Shutdown may stop the event loop before the callback runs.
    return result.wait_for(std::chrono::seconds(3)) == std::future_status::ready ? result.get() : std::nullopt;
}

MachineObject* find_machine(GUI::GUI_App* app, const std::string& dev_id)
{
    DeviceManager* manager = app ? app->getDeviceManager() : nullptr;
    return manager ? manager->get_my_machine(dev_id) : nullptr;
}


} // namespace

ElegooCC2PrinterAgent::Error ElegooCC2PrinterAgent::read_system_info(const Target& target,
                                                                     SystemInfo& info,
                                                                     const std::function<bool()>& cancelled)
{
    unsigned http_status = 0;
    std::string body;
    // The token goes only in the query, never in a header, so libcurl has no credential header of Orca's to forward on a redirect.
    auto http = Http::get("http://" + authority(target) + "/system/info?X-Token=" + Http::url_encode(target.token));
    http.timeout_connect(1)
        // A slow answer on Wi-Fi may take over a second; the query still has the rest of the 3 s budget.
        .timeout_max(2)
        .size_limit(64 * 1024)
        .on_complete([&](std::string response, unsigned status) {
            body        = std::move(response);
            http_status = status;
        })
        .on_error([&](std::string response, std::string, unsigned status) {
            body        = std::move(response);
            http_status = status;
        });
    if (cancelled)
        http.on_progress([&](Http::Progress, bool& cancel) { cancel = cancelled(); });
    http.perform_sync();
    return parse_system_info(http_status, body, info);
}

std::string ElegooCC2PrinterAgent::normalize_address(std::string address)
{
    for (char& c : address)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    if (address.rfind("http://", 0) == 0)
        address.erase(0, 7);
    while (!address.empty() && address.back() == '/')
        address.pop_back();
    if (address.size() > 3 && address.compare(address.size() - 3, 3, ":80") == 0)
        address.resize(address.size() - 3);
    return address;
}

namespace {

// The free bytes of the internal storage from a 1048 answer; nullopt unless it holds two integers with 0 <= used <= total.
std::optional<std::int64_t> free_storage(const nlohmann::json& result)
{
    const auto internal = result.find("internal");
    if (internal == result.end() || !internal->is_object())
        return std::nullopt;
    const auto total = ElegooCC2PrinterAgent::integer<std::int64_t>(*internal, "total_bytes");
    const auto used  = ElegooCC2PrinterAgent::integer<std::int64_t>(*internal, "used_bytes");
    if (!total || !used || *used < 0 || *total < *used)
        return std::nullopt;
    return *total - *used;
}

// One Print or Send per printer at a time, whichever agent runs it, until its outcome is known.
class PrinterLock
{
public:
    explicit PrinterLock(std::string sn) : m_sn(std::move(sn))
    {
        std::lock_guard<std::mutex> lock(mutex());
        m_held = busy().insert(m_sn).second;
    }
    ~PrinterLock()
    {
        if (!m_held)
            return;
        std::lock_guard<std::mutex> lock(mutex());
        busy().erase(m_sn);
    }
    PrinterLock(const PrinterLock&)            = delete;
    PrinterLock& operator=(const PrinterLock&) = delete;
    bool held() const { return m_held; }

private:
    static std::mutex& mutex()
    {
        static std::mutex m;
        return m;
    }
    static std::set<std::string>& busy()
    {
        static std::set<std::string> printers;
        return printers;
    }
    const std::string m_sn;
    bool m_held = false;
};

// Ends a Print or Send with this message for the user, or without one when cancelled.
struct JobFailed
{
    std::string message;
};
struct JobCancelled
{};

// The messages more than one step of a job ends with.
std::string not_connected() { return _u8L("The printer is not connected."); }
std::string not_answered() { return _u8L("The printer did not answer in time."); }
std::string printer_printing() { return _u8L("The printer is printing. Wait until it is idle."); }
std::string retrieving_status() { return _u8L("Retrieving printer information, please try again later."); }
std::string file_printing() { return _u8L("A file with this name is printing on the printer."); }
std::string slots_changed() { return _u8L("The filament slots changed. Map the filaments again."); }
std::string unreadable_file() { return _u8L("The G-code file could not be read."); }
std::string rejected_access_code() { return _u8L("The printer rejected the access code. Check the access code in the printer preset."); }
std::string unreadable_filaments() { return _u8L("The printer could not read the filament list of the file."); }
std::string upload_failed() { return _u8L("The upload to the printer failed. Check the connection and try again."); }

// Rounded up, so the session's deadline is never earlier than the caller's.
std::chrono::milliseconds remaining(Clock::time_point deadline)
{ return std::max(std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()), std::chrono::milliseconds(0)); }

// The job a pause, resume or stop envelope names; empty when it names none or not as a string.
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
        , job_entered(std::move(connection.job_entered))
    {}

    // A pause, resume or stop in flight: the command, the job it is meant for and the generation it was accepted in.
    using CommandKey = std::tuple<std::string, std::string, std::uint64_t>;

    const std::string client_id;
    // The flag and notification run on the GUI thread. The resolver marshals preset access there for a job.
    const std::function<bool()> read_flag;
    const std::function<void(const MachineObject*, const std::string&)> notify;
    const std::function<std::optional<Target>(const std::string&)> resolve;
    const std::string mqtt_port;
    const ElegooCC2Timings timings;
    const std::chrono::milliseconds flag_check;
    const std::function<void()> job_entered; // test-only

    std::mutex mutex; // guards everything below
    OnLocalConnectedFn on_local_connect;
    OnMessageFn on_local_message;
    QueueOnMainFn queue_on_main;
    // Chosen by the last use_printer_agents read on the GUI thread: with it on, commands answer for the session even
    // while it is reconnecting or has failed; with it off they answer as in PR-1.
    bool session_mode   = false;
    std::string dev_id; // the printer of the running session
    // Of the running session, from the preset on the GUI thread: its token tells whether the preset changed it, and
    // Print and Send reach the printer at its address.
    Target target;
    bool token_refreshed = false;
    bool full_notified   = false; // a refusal for too many clients was shown since the last connect or selection
    // Raised by every start and stop, so callbacks of an earlier session are dropped even while generations read zero.
    std::uint64_t attempt = 0;
    std::shared_ptr<ElegooCC2Session> session;
    bool pushing = true;
    // The CANVAS units of the Print dialog's last read that succeeded, with the connection they came over. The dialog maps
    // again after each such read, so its mapping is made from them; a read that fails leaves both. A Print takes them when
    // it begins, and only over that connection: another one may be to another printer.
    struct DialogCanvas
    {
        std::uint64_t attempt    = 0;
        std::uint64_t generation = 0;
        std::vector<CanvasUnit> units;
    };
    std::optional<DialogCanvas> dialog_canvas;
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

    // GUI thread. The selected preset still points at the printer of the session. Emptying or changing its host does not end
    // the session, so until the user selects the printer again only its status is shown: no job command is sent, and its
    // slots and camera are withheld. An access code changed alone names no other printer.
    bool target_selected()
    {
        std::string device;
        Target connected;
        {
            std::lock_guard<std::mutex> lock(mutex);
            device    = dev_id;
            connected = target;
        }
        const auto selected = resolve(device);
        return selected && selected->host == connected.host && selected->http_port == connected.http_port;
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

    // GUI thread, with no session running. A replacement at the same target inherits its last registered serial.
    void start(const Target& target, std::string confirmed_sn = {})
    {
        std::uint64_t id;
        {
            std::lock_guard<std::mutex> lock(mutex);
            id = ++attempt;
            if (!(this->target == target))
                confirmed_sn.clear();
            this->target = target;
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
        callbacks.on_spool = [to_gui, id](std::uint64_t gen, nlohmann::json result) {
            to_gui([id, gen, result = std::move(result)](Shared& self) { self.spool(id, gen, result); });
        };
        auto started = ElegooCC2Session::start(target, mqtt_port, client_id, std::move(callbacks), timings, std::move(confirmed_sn));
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
        const bool full = !ok && reason == "too_many_clients";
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
            if (!current(id, gen))
                return;
            {
                std::lock_guard<std::mutex> lock(mutex);
                full_notified = false;
            }
            if (callback)
                callback(ConnectStatusOk, device, "");
            return;
        }
        // The session retries a full client list by itself. A failure would make the GUI deselect the printer, which
        // ends the session, so the printer stays selected and offline and the reason is shown once per series.
        if (full) {
            // Generation 0: the session still waits for a slot. Once a retry got in, the refusal is old news.
            if (!current(id, 0))
                return;
            bool first_full;
            {
                std::lock_guard<std::mutex> lock(mutex);
                first_full    = !full_notified;
                full_notified = true;
            }
            if (first_full) {
                const MachineObject* obj = find_machine(app, device);
                notify(obj, format(_u8L("Connect %s failed! [SN:%s, code=%s]"), obj ? obj->get_dev_name() : device, device, reason));
            }
            return;
        }
        // A 401 may only mean the access code changed in the preset since the session started: try that once.
        if (refresh) {
            const auto target = resolve(device);
            std::string old_token;
            {
                std::lock_guard<std::mutex> lock(mutex);
                old_token = this->target.token;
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
        if (GUI::GUI_App* app = running_app(); app && app->is_closing())
            return;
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
        }
        callback(device, message.dump());
    }

    // GUI thread. A CANVAS read the session made on its own (after a reconnect or a filament change) updates the slots;
    // a failed one (null), a caller's failed one too, or one of a printer the preset no longer points at, withdraws their
    // readiness and empties the Ext tray.
    void canvas(std::uint64_t id, std::uint64_t gen, const nlohmann::json& result)
    {
        const auto live = current(id, gen);
        if (!live)
            return;
        // A failed read that a later successful one replaced while this waited in the queue changes nothing.
        if (result.is_null() && !live->status_snapshot().canvas_result().is_null())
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
        // A printer with no CANVAS unit connected answered too, with no slots, and its Ext tray shows the latest spool
        // answer.
        try {
            if (target_selected() && app->preset_bundle &&
                apply_canvas_result(*obj, result, live->external_spool(), app->preset_bundle->filaments) == Error::None)
                return;
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 CANVAS update failed: " << e.what();
        }
        mark_canvas_unknown(*obj);
    }

    // GUI thread. A read of the external spool (at connect, after a resync, when a CANVAS was plugged in or out, or for
    // the Print dialog or the sync) shows it on the Ext tray while no CANVAS is connected; a failed one (null) empties it.
    // One that a later answer replaced while this waited in the queue changes nothing: the later one is shown already or
    // is on its way.
    void spool(std::uint64_t id, std::uint64_t gen, const nlohmann::json& result)
    {
        const auto live = current(id, gen);
        if (!live || live->external_spool() != result)
            return;
        GUI::GUI_App* app = running_app();
        if (!app || app->is_closing() || !target_selected() || !app->preset_bundle)
            return;
        std::string device;
        {
            std::lock_guard<std::mutex> lock(mutex);
            device = dev_id;
        }
        // The session's merged CANVAS state decides, as a CANVAS answer would.
        if (MachineObject* obj = find_machine(app, device))
            apply_external_spool(*obj, live->status_snapshot().canvas_result(), result, app->preset_bundle->filaments);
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

    // GUI thread. Sends pause (1021), resume (1023) or stop (1022) for the job the GUI named, without waiting for the
    // answer; the session sends it only when a full status it reads for it shows that job running, so one for no job never.
    void job_command(const std::shared_ptr<ElegooCC2Session>& live,
                     std::uint64_t id,
                     std::uint64_t gen,
                     const std::string& command,
                     const std::string& job)
    {
        const int method = command == "pause" ? 1021 : command == "resume" ? 1023 : 1022;
        std::vector<std::future<void>> finished;
        {
            std::lock_guard<std::mutex> lock(mutex);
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
                    in_flight = std::move(in_flight)]() mutable {
            enum class Notice { None, Refused, Late } notice = Notice::None;
            try {
                // The session checks the job and the generation and reads the full status before it queues the request, all
                // within the deadline. Only a transition reported after dispatch can extend the wait for the answer.
                const ElegooCC2Session::Guard guard{gen, job, deadline};
                static_cast<void>(live->rpc(method, nlohmann::json::object(), timings_rpc, guard).get());
            } catch (const ElegooCC2Session::Stale& e) {
                // Also a new generation; the GUI drops the notice then.
                BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 " << command << " refused: " << e.what();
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
            in_flight.reset(); // the user can retry as soon as the refusal is shown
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
            } catch (...) {
                BOOST_LOG_TRIVIAL(error) << "Elegoo CC2 flag check stopped";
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
        if (GUI::GUI_App* app = running_app(); app && app->is_closing())
            return;
        if (read_flag())
            return;
        BOOST_LOG_TRIVIAL(info) << "Elegoo CC2 session closed: use_printer_agents is off";
        leave_session_mode();
    }

    // GUI thread, outside every mutex: use_printer_agents is off. Leaves session mode, with no session, timer or command
    // left running, and withdraws what the session showed of its printer: the slots and the Ext tray, until the read
    // without a session takes them again. Whether a session, timer or command still ran.
    bool leave_session_mode()
    {
        std::string device;
        bool was_on = false, running = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            running      = session || timer.joinable() || !commands.empty();
            was_on       = session_mode || running;
            session_mode = false;
            device       = dev_id;
        }
        if (!was_on)
            return false;
        leave();
        if (MachineObject* obj = find_machine(running_app(), device))
            mark_canvas_unknown(*obj);
        return running;
    }

    void set_session_mode(bool on)
    {
        std::lock_guard<std::mutex> lock(mutex);
        session_mode = on;
    }

    // GUI thread or job thread: whether live is still the agent's session. Released, shut down or replaced, it will
    // not answer again.
    bool is_live(const ElegooCC2Session& live)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return session.get() == &live;
    }

    // The job thread of a Print (start) or Send. The job owns this state and the session through the caller's
    // shared_ptr and its own, so releasing the agent ends the job with an error rather than freeing what it uses.
    int run_job(const PrintParams& params, const OnUpdateStatusFn& update_fn, const WasCancelledFn& cancel_fn, bool start)
    {
        if (job_entered)
            job_entered();
        std::shared_ptr<ElegooCC2Session> live;
        std::string device;
        Target printer;
        // The CANVAS read the print dialog mapped from, as the job begins.
        std::optional<DialogCanvas> read;
        bool mode = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            live    = session;
            device  = dev_id;
            printer = target;
            if (dialog_canvas && dialog_canvas->attempt == attempt)
                read = dialog_canvas;
            mode = session_mode;
        }
        const std::uint64_t gen = live ? live->generation() : 0;
        const auto dialog       = read && read->generation == gen ? std::optional<std::vector<CanvasUnit>>(std::move(read->units)) :
                                                                    std::nullopt;
        // Outside session mode (use_printer_agents off) the agent answers as in PR-1.
        if (!mode)
            return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED;
        const bool verify_only = PrinterAgentJob::is_verify_job(params, static_cast<bool>(update_fn));
        const char* job        = verify_only ? "verify" : start ? "print" : "send";
        try {
            if (verify_only)
                verify(params, device, printer);
            else
                transfer(live, gen, params, device, printer, update_fn, [&] { return cancel_fn && cancel_fn(); }, dialog, start);
            BOOST_LOG_TRIVIAL(info) << "Elegoo CC2 " << job << " succeeded";
            return BAMBU_NETWORK_SUCCESS;
        } catch (const JobCancelled&) {
            BOOST_LOG_TRIVIAL(info) << "Elegoo CC2 " << job << " cancelled";
            return BAMBU_NETWORK_ERR_CANCELED;
        } catch (const JobFailed& failure) {
            BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 " << job << " failed: " << failure.message;
            if (update_fn)
                update_fn(PrintingStageERROR, BAMBU_NETWORK_ERR_SEND_MSG_FAILED, failure.message);
        } catch (const std::exception& e) {
            // Every step that may follow a written start catches its own errors, so the print did not start.
            BOOST_LOG_TRIVIAL(error) << "Elegoo CC2 " << job << " failed: " << e.what();
            if (update_fn)
                update_fn(PrintingStageERROR, BAMBU_NETWORK_ERR_SEND_MSG_FAILED,
                          start ? _u8L("The printer did not start the print.") : upload_failed());
        }
        return BAMBU_NETWORK_ERR_SEND_MSG_FAILED;
    }

    // A test of the address and access code that sends nothing to the printer. The dialog's access code is ignored: the
    // preset's is the one the agent uses.
    static void verify(const PrintParams& params, const std::string& device, const Target& printer)
    {
        if (printer.host.empty() || params.dev_id != device || normalize_address(params.dev_ip) != normalize_address(authority(printer)))
            throw JobFailed{_u8L("The printer address does not match the printer preset. Fix the preset and try again.")};
        SystemInfo info;
        const Error error = read_system_info(printer, info);
        if (error == Error::Unauthorized)
            throw JobFailed{rejected_access_code()};
        if (error != Error::None)
            throw JobFailed{not_connected()};
    }

    static std::string wrong_printer()
    {
        // TRN The selected preset no longer points at the printer Orca is connected to.
        return _u8L("The printer at the preset address is not the connected printer.");
    }

    // The HTTP receiver at the preset's address is the printer the session talks to: the same model and serial number.
    static void check_receiver(const Target& printer, const std::string& sn)
    {
        SystemInfo info;
        const Error error = read_system_info(printer, info);
        BOOST_LOG_TRIVIAL(info) << "Elegoo CC2 receiver check: "
                                << (error != Error::None ? error_name(error) : info.sn == sn ? "the connected printer" : "another printer");
        if (error == Error::Unauthorized)
            throw JobFailed{rejected_access_code()};
        if (error == Error::NotCC2 || (error == Error::None && info.sn != sn))
            throw JobFailed{wrong_printer()};
        if (error != Error::None)
            throw JobFailed{not_answered()};
    }

    // Why the status ends a Print or Send: the printer is busy, or what it does is not known, while a gap in the deltas is
    // repaired (nullopt), over a status that contradicts itself or over a run of no confirmed job. A printer that may start by
    // now is not busy either.
    static std::string refusal_message(const std::optional<ElegooCC2Status>& status)
    {
        const bool known = status && status->consistent() && (!status->job_running() || status->job_confirmed());
        return known && !status->start_allowed() ? printer_printing() : retrieving_status();
    }

    // Nothing is sent while a Print would not start, or while the printer prints a file of this name or one whose name
    // it does not report, or its status contradicts itself.
    static void check_state(const ElegooCC2Status& status, bool start, const std::string& name)
    {
        if (status.start_allowed())
            return;
        if (start || !status.consistent())
            throw JobFailed{refusal_message(status)};
        const std::string active = status.job_filename();
        if (active == name)
            throw JobFailed{file_printing()};
        if (active.empty())
            throw JobFailed{refusal_message(status)};
    }

    // PrintJob passes the project name and SendJob the project name with .gcode.3mf, so both upload
    // <project name>.gcode with every dot of the project name kept. Without a project name the archive names the file.
    static std::string upload_name(const PrintParams& params, bool start)
    {
        if (params.project_name.empty())
            return PrinterAgentJob::upload_file_name(params.filename);
        return PrinterAgentJob::upload_file_name(start ? params.project_name + ".gcode.3mf" : params.project_name);
    }

    // An answer the job needs before it starts a print. nullopt when the printer refused it or answered something else.
    static std::optional<nlohmann::json> call(ElegooCC2Session& live, int method, nlohmann::json params, std::chrono::milliseconds timeout)
    {
        try {
            return live.rpc(method, std::move(params), timeout).get();
        } catch (const ElegooCC2Session::Timeout&) {
            throw JobFailed{not_answered()};
        } catch (const ElegooCC2Session::PrinterError& e) {
            BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 job: method " << method << " refused, error code " << e.error_code;
        } catch (const ElegooCC2Session::BadReply&) {
            BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 job: method " << method << " got an invalid answer";
        } catch (const std::exception&) {
            throw JobFailed{not_connected()};
        }
        return std::nullopt;
    }

    // What the printer says of a file it stores (1046); nullopt when it refused to.
    std::optional<nlohmann::json> file_details(ElegooCC2Session& live, const std::string& name) const
    { return call(live, 1046, {{"storage_media", "local"}, {"filename", name}}, timings.rpc_default); }

    // The printer's status from a full status read now, in the generation the job began in.
    static ElegooCC2Status fresh_status(ElegooCC2Session& live, std::uint64_t gen, std::chrono::milliseconds timeout)
    {
        if (!call(live, 1002, nlohmann::json::object(), timeout))
            throw JobFailed{not_answered()};
        if (live.generation() != gen)
            throw JobFailed{not_connected()};
        // A gap in the deltas found after that read leaves the model unproven until the session repairs it.
        auto status = live.synced_status();
        if (!status)
            throw JobFailed{retrieving_status()};
        return std::move(*status);
    }

    void transfer(const std::shared_ptr<ElegooCC2Session>& live,
                  std::uint64_t gen,
                  const PrintParams& params,
                  const std::string& device,
                  const Target& printer,
                  const OnUpdateStatusFn& update_fn,
                  const std::function<bool()>& cancelled,
                  const std::optional<std::vector<CanvasUnit>>& dialog,
                  bool start)
    {
        const std::string sn = live ? live->sn() : std::string();
        if (gen == 0 || sn.empty() || params.dev_id != device)
            throw JobFailed{not_connected()};
        const auto selected = resolve(device);
        if (!selected || !(*selected == printer))
            throw JobFailed{wrong_printer()};
        const PrinterLock lock(sn);
        if (!lock.held())
            throw JobFailed{_u8L("The printer is busy with another operation.")};
        if (cancelled())
            throw JobCancelled{};
        // The wrong side of the plate could ruin the print or the plate, so none is guessed.
        if (start && !ElegooCC2Start::plate_side(params.task_bed_type))
            throw JobFailed{_u8L("The selected bed type does not match the file. Please confirm before starting the print.")};
        // The start could not tell whether the mapped slots still hold what the dialog showed.
        if (start && params.task_use_ams && !dialog)
            throw JobFailed{slots_changed()};

        std::optional<PrinterAgentJob::TempFile> gcode;
        switch (PrinterAgentJob::extract_plate_gcode(params.filename, params.plate_index, gcode)) {
        case PrinterAgentJob::PlateError::None: break;
        case PrinterAgentJob::PlateError::NoPlate: throw JobFailed{_u8L("The project has no G-code for this plate.")};
        case PrinterAgentJob::PlateError::SeveralPlates: throw JobFailed{_u8L("The project has several plates. Send them one at a time.")};
        case PrinterAgentJob::PlateError::BadArchive: throw JobFailed{unreadable_file()};
        }
        boost::system::error_code ec;
        const auto size = boost::filesystem::file_size(gcode->path(), ec);
        if (ec)
            throw JobFailed{unreadable_file()};
        const std::string name = upload_name(params, start);

        check_state(fresh_status(*live, gen, timings.rpc_default), start, name);
        std::optional<nlohmann::json> storage;
        try {
            storage = call(*live, 1048, {{"storage_media", "local"}}, timings.rpc_default);
        } catch (const JobFailed&) {
            // No answer or no connection: the user's error stays the read's own.
            BOOST_LOG_TRIVIAL(info) << "Elegoo CC2 free storage check: no answer";
            throw;
        }
        const auto available = storage ? free_storage(*storage) : std::nullopt;
        const bool enough = available && static_cast<std::uint64_t>(*available) >= size;
        BOOST_LOG_TRIVIAL(info) << "Elegoo CC2 free storage check: " << (!available ? "no valid answer" : enough ? "enough" : "not enough");
        if (!available)
            throw JobFailed{not_answered()};
        if (!enough)
            throw JobFailed{_u8L("The printer does not have enough free storage for this file.")};
        if (cancelled())
            throw JobCancelled{};

        std::optional<std::string> refusal;
        bool first_chunk = true;
        const auto uploaded = ElegooCC2Upload::upload(
            authority(printer), printer.token, gcode->path(), name,
            [&](int percent) {
                if (update_fn)
                    update_fn(PrintingStageUpload, percent, std::to_string(percent) + "%");
            },
            [&] {
                // A cancelled job stops, and so does a stale one: a new generation may be another printer at the same
                // address. Nothing is sent for either, the receiver check included.
                if (cancelled() || live->generation() != gen)
                    return true;
                if (!std::exchange(first_chunk, false)) {
                    // Another client may start the file while it is being replaced, so the upload also ends when the
                    // session cannot tell: while it repairs a gap in the deltas, over a status that contradicts itself, or
                    // over a run of no known job or file.
                    // Nothing else the printer reports stops it, as the printer may report the upload itself.
                    const auto status = live->synced_status();
                    if (!status)
                        refusal = retrieving_status();
                    else if (status->job_running() && status->job_filename() == name)
                        refusal = file_printing();
                    else if (!status->consistent() ||
                             (status->job_running() && (!status->job_confirmed() || status->job_filename().empty())))
                        refusal = refusal_message(status);
                    return refusal.has_value();
                }
                // Right before the first chunk, after the slow reads and the checksum, the HTTP receiver at the preset's
                // address must be the printer the session talks to. That check waits for the network: a cancel during
                // it wins over its outcome, and the connection and the state are checked again after it.
                std::optional<std::string> receiver;
                try {
                    check_receiver(printer, sn);
                } catch (const JobFailed& failure) {
                    receiver = failure.message;
                }
                if (cancelled())
                    return true;
                if (receiver) {
                    refusal = std::move(receiver);
                    return true;
                }
                if (live->generation() != gen)
                    return true;
                const auto status = live->synced_status();
                if (!status) {
                    refusal = retrieving_status();
                    return true;
                }
                try {
                    check_state(*status, start, name);
                } catch (const JobFailed& failure) {
                    refusal = failure.message;
                    return true;
                }
                return false;
            });
        switch (uploaded) {
        case ElegooCC2Upload::Result::Ok: break;
        case ElegooCC2Upload::Result::Unauthorized: throw JobFailed{rejected_access_code()};
        case ElegooCC2Upload::Result::Rejected: throw JobFailed{_u8L("The printer refused the file.")};
        case ElegooCC2Upload::Result::NetworkError: throw JobFailed{upload_failed()};
        case ElegooCC2Upload::Result::ReadError: throw JobFailed{unreadable_file()};
        case ElegooCC2Upload::Result::Cancelled:
            if (refusal)
                throw JobFailed{*refusal};
            if (cancelled())
                throw JobCancelled{};
            throw JobFailed{not_connected()};
        }
        // The connection may have changed during the last chunk.
        if (live->generation() != gen)
            throw JobFailed{not_connected()};
        if (start)
            start_print(*live, gen, sn, name, size, params, cancelled, dialog);
    }

    void start_print(ElegooCC2Session& live,
                     std::uint64_t gen,
                     const std::string& sn,
                     const std::string& name,
                     std::uintmax_t size,
                     const PrintParams& params,
                     const std::function<bool()>& cancelled,
                     const std::optional<std::vector<CanvasUnit>>& dialog)
    {
        // The printer files a large upload (status 11) before it can start it. Each read and wait fits in what is left
        // of the limit, and an answer that comes after it does not count.
        const auto filed_by = Clock::now() + timings.file_sending_limit;
        const auto budget   = [&] { return std::min(timings.rpc_default, remaining(filed_by)); };
        ElegooCC2Status status = fresh_status(live, gen, budget());
        while (status.raw_status() == 11) {
            if (!is_live(live))
                throw JobFailed{not_connected()};
            if (cancelled())
                throw JobCancelled{};
            std::this_thread::sleep_for(std::min(timings.file_sending_poll, remaining(filed_by)));
            status = fresh_status(live, gen, budget());
        }
        if (Clock::now() >= filed_by)
            throw JobFailed{not_answered()};
        if (!status.start_allowed())
            throw JobFailed{refusal_message(status)};
        const std::string uuid = status.job_uuid();

        const auto file                = file_details(live, name);
        const nlohmann::json color_map = file ? file->value("color_map", nlohmann::json()) : nlohmann::json();
        if (!ElegooCC2Start::file_filaments(color_map))
            throw JobFailed{unreadable_filaments()};
        // The file that starts is the one sent: another client may have put one of the same name in its place. The time the
        // printer stored it is by the printer's own clock, so it is compared between the reads, not with the upload's.
        if (!ElegooCC2Start::is_uploaded(*file, name, size))
            throw JobFailed{upload_failed()};

        // A missing mesh (1026) allows exactly one more start, which levels the bed first.
        for (const bool force_leveling : {false, true}) {
            const auto plan = checked_plan(live, gen, uuid, color_map, params, dialog, cancelled);
            // Read after the plan, so a file replaced while it was made is seen too. What the plan read is checked once
            // more where the start is queued.
            const auto now = file_details(live, name);
            if (cancelled())
                throw JobCancelled{};
            if (!now || !ElegooCC2Start::same_file(*file, *now))
                throw JobFailed{upload_failed()};
            if (send_start(live, gen, sn, uuid, name, params, plan, dialog, force_leveling))
                return;
        }
    }

    // Every condition of a start, read again before each 1020: the job is not cancelled, the printer may still start on
    // the job and connection the start was planned for, and the slots the dialog mapped still hold what it showed. The
    // reads wait for the printer, so every check of what they return, cancellation first, comes after both, and the
    // start follows at once.
    ElegooCC2Start::SlotPlan checked_plan(ElegooCC2Session& live,
                                          std::uint64_t gen,
                                          const std::string& uuid,
                                          const nlohmann::json& color_map,
                                          const PrintParams& params,
                                          const std::optional<std::vector<CanvasUnit>>& dialog,
                                          const std::function<bool()>& cancelled)
    {
        if (cancelled())
            throw JobCancelled{};
        const ElegooCC2Status status = fresh_status(live, gen, timings.rpc_default);
        std::optional<nlohmann::json> canvas_answer;
        try {
            canvas_answer = live.rpc(2005, nlohmann::json::object(), timings.rpc_default).get();
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 job: CANVAS read failed: " << e.what();
        }
        // A session that is no longer the agent's ended the read; any other failed read leaves the slots unproven.
        if (!canvas_answer && !is_live(live))
            throw JobFailed{not_connected()};

        if (cancelled())
            throw JobCancelled{};
        // A start the 1002 already refuses (another job began) is refused for that, before a failed CANVAS read.
        if (!status.start_allowed() || status.job_uuid() != uuid)
            throw JobFailed{refusal_message(status)};
        std::vector<CanvasUnit> now;
        const Error read = canvas_answer ? parse_canvas_info(*canvas_answer, now) : Error::BadResponse;
        if (read != Error::None && read != Error::NoCanvas)
            throw JobFailed{slots_changed()};
        ElegooCC2Start::SlotPlan plan;
        switch (ElegooCC2Start::plan_slots(color_map, read == Error::None ? std::optional<std::vector<CanvasUnit>>(now) : std::nullopt,
                                           params.task_use_ams, PrinterAgentJob::parse_ams_mapping(params.ams_mapping), plan)) {
        case ElegooCC2Start::MapError::None: break;
        case ElegooCC2Start::MapError::BadFile: throw JobFailed{unreadable_filaments()};
        case ElegooCC2Start::MapError::NeedsRemap: throw JobFailed{slots_changed()};
        }
        // The dialog's own mapping info proves that it mapped from the read kept for it.
        // The start names CANVAS 0, so the module the read shows must be that one.
        if (plan.use_canvas && (!dialog || !ElegooCC2Start::connected_canvas_is_zero(*canvas_answer) ||
                                !ElegooCC2Start::mapped_from(plan, params.ams_mapping_info, *dialog) ||
                                !ElegooCC2Start::slots_unchanged(plan, *dialog, now)))
            throw JobFailed{slots_changed()};
        return plan;
    }

    // Writes one start; false when the printer has no bed mesh (1026). Where it is queued the session checks the
    // generation, the job and that the printer may start. A start that was never queued ends the job; after one that
    // was, without an answer, the start is never written again: the status tells whether it began.
    bool send_start(ElegooCC2Session& live,
                    std::uint64_t gen,
                    const std::string& sn,
                    const std::string& uuid,
                    const std::string& name,
                    const PrintParams& params,
                    const ElegooCC2Start::SlotPlan& plan,
                    const std::optional<std::vector<CanvasUnit>>& dialog,
                    bool force_leveling)
    {
        ElegooCC2Session::Guard guard{gen, uuid, Clock::now() + timings.rpc_start, true};
        guard.slots_unchanged = [&](const ElegooCC2Status& status) {
            const auto canvas = status.canvas_result();
            std::vector<CanvasUnit> slots;
            const Error read = parse_canvas_info(canvas, slots);
            if (!plan.use_canvas)
                return read == Error::NoCanvas;
            return dialog && read == Error::None && ElegooCC2Start::connected_canvas_is_zero(canvas) &&
                   ElegooCC2Start::slots_unchanged(plan, *dialog, slots);
        };
        try {
            static_cast<void>(
                live.rpc(1020, ElegooCC2Start::start_params(name, params, plan, force_leveling), timings.rpc_start, guard).get());
            return true;
        } catch (const ElegooCC2Session::SlotsChanged&) {
            throw JobFailed{slots_changed()};
        } catch (const ElegooCC2Session::Stale&) {
            throw JobFailed{live.generation() != gen ? not_connected() : refusal_message(live.synced_status())};
        } catch (const ElegooCC2Session::Expired&) {
            throw JobFailed{not_answered()};
        } catch (const ElegooCC2Session::NotSent&) {
            throw JobFailed{not_connected()};
        } catch (const ElegooCC2Session::PrinterError& e) {
            BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 start refused, error code " << e.error_code;
            if (e.error_code == 1026 && !force_leveling)
                return false;
            throw JobFailed{_u8L("The printer did not start the print.")};
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 start not confirmed: " << e.what();
            confirm_start(live, sn, uuid, name);
            return true;
        }
    }

    // The answer to a written start is unknown: it began when the same printer runs a new job of our file. A session
    // that is no longer the agent's never answers again, so the wait ends with it.
    void confirm_start(ElegooCC2Session& live, const std::string& sn, const std::string& uuid, const std::string& name)
    {
        const auto until = Clock::now() + timings.outcome_limit;
        while (is_live(live)) {
            try {
                static_cast<void>(live.rpc(1002, nlohmann::json::object(), std::min(timings.rpc_default, remaining(until))).get());
                const auto status = live.synced_status();
                if (status && live.sn() == sn && status->started_after(uuid, name))
                    return;
            } catch (const std::exception&) {
                // No answer or a reconnect: ask again until the limit.
            }
            if (Clock::now() + timings.outcome_poll >= until)
                break;
            std::this_thread::sleep_for(timings.outcome_poll);
        }
        // TRN Shown when the answer to a print start was lost: the print may or may not have started.
        throw JobFailed{_u8L("The printer did not confirm the start. Check the printer before printing again.")};
    }
};

ElegooCC2PrinterAgent::ElegooCC2PrinterAgent(std::string log_dir)
    : ElegooCC2PrinterAgent(std::move(log_dir),
                            read_use_printer_agents,
                            notify_in_app,
                            TestConnection{resolve_selected_target, cc2_mqtt_port, nullptr, std::chrono::seconds(10)})
{}

ElegooCC2PrinterAgent::ElegooCC2PrinterAgent(std::string /*log_dir*/,
                                             std::function<bool()> read_flag,
                                             std::function<void(const MachineObject*, const std::string&)> notify,
                                             TestConnection connection)
    : m_shared(std::make_shared<Shared>(client_id_for(installation_id()), std::move(read_flag), std::move(notify), std::move(connection)))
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
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    return m_shared->dialog_canvas ? std::optional<std::vector<CanvasUnit>>(m_shared->dialog_canvas->units) : std::nullopt;
}

std::string ElegooCC2PrinterAgent::client_id_for(const std::string& install_id)
{
    std::string id = "orca";
    for (const char c : install_id)
        if (id.size() < 10 && std::isxdigit(static_cast<unsigned char>(c)))
            id += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return id.size() == 10 ? id : make_client_id();
}

AgentInfo ElegooCC2PrinterAgent::get_agent_info_static()
{ return AgentInfo{ELEGOO_CC2_PRINTER_AGENT_ID, "Elegoo CC2", "0.1.0",
                     "Elegoo Centauri Carbon 2 over LAN: status, print, send, pause, resume, stop and CANVAS filament sync"}; }

// No cloud: the printer is reached over LAN only.
void ElegooCC2PrinterAgent::set_cloud_agent(std::shared_ptr<ICloudServiceAgent>) {}

int ElegooCC2PrinterAgent::send_message(std::string, std::string, int, int) { return ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED; }

// Runs on the GUI thread. With use_printer_agents off nothing connects: the filament read opens its own short session.
int ElegooCC2PrinterAgent::connect_printer(const PrinterConnectionParams& params)
{
    if (!m_shared->read_flag()) {
        m_shared->leave_session_mode();
        return BAMBU_NETWORK_SUCCESS;
    }
    m_shared->set_session_mode(true);
    std::string confirmed_sn;
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        if (m_shared->session)
            confirmed_sn = m_shared->session->confirmed_sn();
    }
    m_shared->leave();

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
        m_shared->full_notified   = false;
        m_shared->pushing         = true;
    }
    m_shared->start(*target, std::move(confirmed_sn));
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
    } else if (!m_shared->target_selected()) {
        m_shared->notify(find_machine(running_app(), dev_id), Shared::wrong_printer());
        return BAMBU_NETWORK_ERR_SEND_MSG_FAILED;
    } else {
        m_shared->job_command(live, id, gen, *command, envelope_job_id(json_str));
    }
    return BAMBU_NETWORK_SUCCESS;
}

// Runs on the GUI thread. Reads the live session's cached serial number without network I/O or blocking.
std::optional<std::string> ElegooCC2PrinterAgent::display_serial(const std::string& dev_id) const
{
    std::shared_ptr<ElegooCC2Session> live;
    std::string session_dev_id;
    bool session_mode = false;
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        live           = m_shared->session;
        session_dev_id = m_shared->dev_id;
        session_mode   = m_shared->session_mode;
    }
    if (!session_mode || !live || dev_id != session_dev_id || !m_shared->read_flag())
        return std::nullopt;
    const auto info = live->system_info();
    if (!info || info->sn.empty())
        return std::nullopt;
    return info->sn;
}

CameraStreamMode ElegooCC2PrinterAgent::get_camera_stream_mode() const
{ return get_camera_url().empty() ? CameraStreamMode::none : CameraStreamMode::http; }

// Read on every Monitor refresh, and a changed URL stops the preview, so it is built from the session's preset target
// alone: no I/O, and nothing the printer reports. The camera server's port and path are fixed on the CC2 and need no
// token. Empty until the session has confirmed the printer, so nothing connects to a host that is not the preset's CC2, and
// once the preset no longer points at it.
std::string ElegooCC2PrinterAgent::get_camera_url() const
{
    std::string host;
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        if (!m_shared->session_mode || !m_shared->session || m_shared->session->confirmed_sn().empty())
            return {};
        host = m_shared->target.host;
    }
    if (host.empty() || !m_shared->read_flag() || !m_shared->target_selected())
        return {};
    return "http://" + host + ":8080/?action=stream";
}

std::optional<std::string> ElegooCC2PrinterAgent::display_picture() const
{
    const std::string& dir = resources_dir();
    if (dir.empty())
        return std::nullopt;
    return (boost::filesystem::path(dir) / "profiles" / "Elegoo" / "Elegoo Centauri Carbon 2_cover.png")
        .make_preferred()
        .string();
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

// Runs on the job thread. The job keeps the agent's state alive itself, so the agent may be released while it runs.
int ElegooCC2PrinterAgent::start_send_gcode_to_sdcard(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn)
{
    const auto shared = m_shared;
    return shared->run_job(params, update_fn, cancel_fn, false);
}

// Runs on the job thread, like Send.
int ElegooCC2PrinterAgent::start_local_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn)
{
    const auto shared = m_shared;
    return shared->run_job(params, update_fn, cancel_fn, true);
}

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

bool ElegooCC2PrinterAgent::fetch_from_session(const std::string& dev_id, bool for_print)
{
    // One budget for the whole read, so the GUI thread waits at most this long.
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    std::shared_ptr<ElegooCC2Session> live;
    std::string session_dev_id;
    Shared::DialogCanvas read;
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        live           = m_shared->session;
        session_dev_id = m_shared->dev_id;
        read.attempt   = m_shared->attempt;
    }
    read.generation = live ? live->generation() : 0;
    // A short session with the same client id would make the printer drop the persistent one, and the persistent one
    // belongs to its own printer only.
    std::vector<CanvasUnit> units;
    Error error = !live ? Error::ConnectFailed : session_dev_id != dev_id ? Error::NoTarget : Error::None;
    if (error == Error::None && !m_shared->target_selected())
        error = Error::NoTarget;
    if (error == Error::None && !live->ready())
        error = Error::ConnectFailed;
    nlohmann::json canvas_answer;
    nlohmann::json spool_answer; // null: no data
    if (error == Error::None) {
        // The external spool too, for the Print dialog to map to; it neither fails nor holds up the CANVAS read.
        auto spool  = live->read_external_spool(remaining(deadline));
        auto answer = live->rpc(canvas_method, nlohmann::json::object(), remaining(deadline));
        if (answer.wait_until(deadline) != std::future_status::ready) {
            error = Error::Timeout;
        } else {
            try {
                canvas_answer = answer.get();
                error         = parse_canvas_info(canvas_answer, units);
                // A printer with no CANVAS unit connected answered too, with an empty list.
                if (error == Error::NoCanvas)
                    error = Error::None;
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
        if (error == Error::None) {
            // Answered, failed or out of time: what counts is the answer to the latest read, this one's or a later one's.
            static_cast<void>(spool.answer.wait_until(deadline));
            // The CANVAS may have changed while the spool read waited, and a spool answer counts only when it was asked
            // after the last change. The read gives the CANVAS as the session knows it at that moment, its own answer
            // merged in, so the slots, the Ext tray and the dialog's units agree with that answer.
            spool_answer = live->settle_external_spool(spool.read, &canvas_answer);
            units.clear();
            error = parse_canvas_info(canvas_answer, units);
            if (error == Error::NoCanvas)
                error = Error::None;
        }
        // Slots and a spool of a connection that has ended since are not shown as the printer's.
        if (error == Error::None && !m_shared->current(read.attempt, read.generation))
            error = Error::ConnectFailed;
    }

    GUI::GUI_App* app  = running_app();
    MachineObject* obj = find_machine(app, dev_id);
    // Without the application (unit tests only) there is nothing to apply the slots to.
    if (error == Error::None && app) {
        if (!obj || !app->preset_bundle) {
            error = Error::NoTarget;
        } else {
            try {
                error = apply_canvas_result(*obj, canvas_answer, spool_answer, app->preset_bundle->filaments);
            } catch (const std::exception&) {
                error = Error::Exception;
            }
        }
    }
    if (error == Error::None) {
        if (for_print) {
            read.units = std::move(units);
            std::lock_guard<std::mutex> lock(m_shared->mutex);
            m_shared->dialog_canvas = std::move(read);
        }
        return true;
    }
    BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 filament sync through the session failed: " << error_name(error);
    if (obj)
        mark_canvas_unknown(*obj);
    return false;
}

bool ElegooCC2PrinterAgent::fetch_filament_info_for_print(std::string dev_id)
{
    if (m_shared->read_flag())
        return fetch_from_session(dev_id, true);
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        m_shared->dialog_canvas.reset();
    }
    return fetch_filament_info(std::move(dev_id));
}

bool ElegooCC2PrinterAgent::fetch_filament_info(std::string dev_id, FilamentSyncMode /*sync_mode*/)
{
    if (m_shared->read_flag())
        return fetch_from_session(dev_id, false);
    // use_printer_agents is off: commands answer as in PR-1 from now on. If it was just turned off, the short session below
    // must not overlap the persistent one with the same client id, and closing that may take the GUI thread's budget, so
    // this read fails and the next one takes the PR-1 path. With nothing open the PR-1 read runs at once.
    if (m_shared->leave_session_mode()) {
        BOOST_LOG_TRIVIAL(warning) << "Elegoo CC2 session closed before the filament read: use_printer_agents is off";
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
            const std::string client_id   = client_id_for(installation_id());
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

            Error step = read_system_info(*target, info);
            if (step != Error::None)
                return step;

            nlohmann::json canvas_result;
            nlohmann::json spool_result;
            step = query_canvas(target->host, cc2_mqtt_port, info.sn, target->token, client_id, deadline, canvas_result, spool_result);
            if (step != Error::None)
                return step;

            return apply_canvas_result(*obj, canvas_result, spool_result, preset_bundle->filaments);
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

std::string ElegooCC2PrinterAgent::get_printer_web_url(const std::string& dev_id) const
{
    PresetBundle* preset_bundle = GUI::wxGetApp().preset_bundle;
    if (!preset_bundle)
        return {};
    Preset& printer     = preset_bundle->printers.get_edited_preset();
    const auto model_id = printer_model_id(printer, preset_bundle);
    // Only for the printer the edited preset points at, so the panel never gets another printer's access code.
    if (!model_id || !resolve_target(printer.config, *model_id, dev_id))
        return {};
    return PrintHost::get_print_host_webui(&printer.config);
}

} // namespace Slic3r
