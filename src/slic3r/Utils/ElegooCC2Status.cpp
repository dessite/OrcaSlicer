#include "ElegooCC2Status.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>

namespace Slic3r {

namespace {

using json = nlohmann::json;

// The value at a path of object keys, or nullptr.
const json* find(const json& j, std::initializer_list<const char*> path)
{
    const json* node = &j;
    for (const char* key : path) {
        if (!node->is_object())
            return nullptr;
        const auto it = node->find(key);
        if (it == node->end())
            return nullptr;
        node = &*it;
    }
    return node;
}

const json* find_number(const json& j, std::initializer_list<const char*> path)
{
    const json* node = find(j, path);
    return node && node->is_number() ? node : nullptr;
}

int int_at(const json& j, std::initializer_list<const char*> path, int fallback)
{
    const json* node = find_number(j, path);
    return node ? node->get<int>() : fallback;
}

std::string string_at(const json& j, std::initializer_list<const char*> path)
{
    const json* node = find(j, path);
    return node && node->is_string() ? node->get<std::string>() : std::string();
}

// Objects merge key by key; anything else, arrays included, replaces the old value.
void merge(json& into, const json& delta)
{
    for (auto it = delta.begin(); it != delta.end(); ++it) {
        json& slot = into[it.key()];
        if (slot.is_object() && it->is_object())
            merge(slot, *it);
        else
            slot = *it;
    }
}

// Orca's stage (get_stage_string) for a running sub_status; nullopt keeps the previous stage.
std::optional<int> running_stage(int sub_status)
{
    switch (sub_status) {
    case 2075: return 0;  // Printing
    case 2901: return 1;  // Auto bed leveling
    case 1405: return 2;  // Heatbed preheating
    case 1045: return 7;  // Heating nozzle
    case 2801: return 13; // Homing toolhead
    }
    if (sub_status >= 1150 && sub_status <= 1158)
        return 24; // Filament loading
    if (sub_status >= 1160 && sub_status <= 1166)
        return 22; // Filament unloading
    return std::nullopt;
}

// Orca's stage for an exception code that pauses a print.
std::optional<int> pause_stage(int code)
{
    static const std::map<int, int> STAGES = {
        {1202, 6},  {1211, 6},  {1267, 6},                          // Paused (filament ran out)
        {1210, 26},                                                 // Pause (AMS offline)
        {1261, 17}, {707, 17},                                      // Pause (front cover fall off)
        {103, 20},  {104, 20},  {105, 20},  {107, 20},              // Pause (nozzle temperature malfunction)
        {101, 21},  {102, 21},  {106, 21},  {108, 21},              // Pause (heatbed temperature malfunction)
        {1205, 35}, {1243, 35}, {1208, 35}, {1252, 35},             // Pause (nozzle clog)
        {702, 27},                                                  // Pause (low speed of the heatbreak fan)
        {205, 28},  {206, 28},  {901, 28},  {902, 28},  {907, 28},  // Pause (chamber temperature control problem)
        {1231, 33}, {709, 33},  {1232, 33}, {1262, 33}, {708, 33},  // Pause (cutter error)
    };
    const auto it = STAGES.find(code);
    return it != STAGES.end() ? std::optional<int>(it->second) : std::nullopt;
}

} // namespace

void ElegooCC2Status::apply_full(const json& result_1002)
{
    m_status = result_1002.is_object() ? result_1002 : json::object();
    track_job();
}

ElegooCC2Status::Delta ElegooCC2Status::apply_delta(int id, const json& result_6000)
{
    const Delta delta = !m_last_delta_id || id == *m_last_delta_id + 1 ? Delta::Applied :
                        id > *m_last_delta_id                           ? Delta::Gap :
                                                                          Delta::Reset;
    m_last_delta_id = id;
    if (result_6000.is_object())
        merge(m_status, result_6000);
    track_job();
    return delta;
}

void ElegooCC2Status::track_job()
{
    const std::string uuid = job_uuid();
    if (!uuid.empty() && uuid != m_job_uuid) {
        m_job_uuid = uuid;
        m_job_filename.clear();
        m_finished = false;
        m_running_stage.reset();
    }
    if (!uuid.empty() && !job_filename().empty())
        m_job_filename = job_filename();

    const int sub_status = int_at(m_status, {"machine_status", "sub_status"}, -1);
    if (sub_status == 2077 || (raw_status() == 1 && string_at(m_status, {"print_status", "state"}) == "complete"))
        m_finished = true;

    if (gcode_state() == GcodeState::Running)
        if (const std::optional<int> stage = running_stage(sub_status))
            m_running_stage = stage;
}

void ElegooCC2Status::set_total_layers(const std::string& uuid, int layers)
{
    m_layers_uuid  = uuid;
    m_total_layers = layers;
}

void ElegooCC2Status::set_storage(std::optional<std::int64_t> total, std::optional<std::int64_t> used)
{
    if (total && used)
        m_storage_ok = *total > *used && *used >= 0;
    else
        m_storage_ok.reset();
}

void ElegooCC2Status::set_tray_now(std::optional<int> active_tray_id) { m_tray_now = active_tray_id; }

ElegooCC2Status::GcodeState ElegooCC2Status::gcode_state() const
{
    // The first matching row wins: a print that pauses, stops or ends still reports status 2.
    const int status     = raw_status();
    const int sub_status = int_at(m_status, {"machine_status", "sub_status"}, -1);
    if (status == 14 || sub_status == 2503 || sub_status == 2504)
        return GcodeState::Failed;
    if (status == 15 || sub_status == 2501 || sub_status == 2502 || sub_status == 2505)
        return GcodeState::Pause;
    if (sub_status == 2077 || m_finished || (status == 1 && string_at(m_status, {"print_status", "state"}) == "complete"))
        return GcodeState::Finish;
    if (status == 2 || sub_status == 2401 || sub_status == 2402 ||
        (!job_uuid().empty() && sub_status >= 1150 && sub_status <= 1166))
        return GcodeState::Running;
    // Idle, and also FileSending (11), initialization, update and unknown states: start_allowed() tells them apart.
    return GcodeState::Idle;
}

bool ElegooCC2Status::start_allowed() const
{
    const int sub_status = int_at(m_status, {"machine_status", "sub_status"}, -1);
    return (raw_status() == 1 && job_uuid().empty()) || sub_status == 2077 || sub_status == 2504;
}

std::string ElegooCC2Status::job_uuid() const { return string_at(m_status, {"print_status", "uuid"}); }

std::string ElegooCC2Status::job_filename() const { return string_at(m_status, {"print_status", "filename"}); }

int ElegooCC2Status::raw_status() const { return int_at(m_status, {"machine_status", "status"}, -1); }

json ElegooCC2Status::push_status() const
{
    static const char* const STATE_NAMES[] = {"IDLE", "RUNNING", "PAUSE", "FINISH", "FAILED"};
    const GcodeState state = gcode_state();

    json p;
    p["command"]             = "push_status";
    p["msg"]                 = 0;
    p["gcode_state"]         = STATE_NAMES[static_cast<int>(state)];
    p["mc_print_stage"]      = static_cast<int>(state);
    p["print_error"]         = 0;
    p["mc_print_error_code"] = 0;

    if (const json* n = find_number(m_status, {"machine_status", "progress"}))
        p["mc_percent"] = n->get<int>();
    if (const json* n = find_number(m_status, {"print_status", "remaining_time_sec"}))
        p["mc_remaining_time"] = (n->get<int>() + 59) / 60;
    if (const json* n = find_number(m_status, {"print_status", "current_layer"}))
        p["layer_num"] = n->get<int>();

    // After the end of a print the printer clears the job; FINISH keeps showing the job that ended.
    const bool        ended = state == GcodeState::Finish && job_uuid().empty() && !m_job_uuid.empty();
    const std::string uuid  = ended ? m_job_uuid : job_uuid();
    if (ended) {
        p["subtask_name"] = m_job_filename;
        p["gcode_file"]   = m_job_filename;
    } else if (const json* name = find(m_status, {"print_status", "filename"}); name && name->is_string()) {
        p["subtask_name"] = *name;
        p["gcode_file"]   = *name;
    }
    if (!job_uuid().empty())
        p["job_id"] = job_uuid();
    if (!uuid.empty() && uuid == m_layers_uuid)
        p["total_layer_num"] = m_total_layers;

    std::optional<int> stage;
    if (state == GcodeState::Running) {
        stage = m_running_stage;
    } else if (state == GcodeState::Pause) {
        const json* codes = find(m_status, {"machine_status", "exception_status"});
        const bool  any   = codes && codes->is_array() && !codes->empty();
        if (any)
            for (const json& code : *codes)
                if (code.is_number_integer() && (stage = pause_stage(code.get<int>())))
                    break;
        const int sub_status = int_at(m_status, {"machine_status", "sub_status"}, -1);
        if (!any && (sub_status == 2501 || sub_status == 2502))
            stage = 16; // Paused by the user
    }
    p["stg"] = stage ? json::array({*stage}) : json::array();
    if (stage)
        p["stg_cur"] = *stage;

    if (const json* n = find_number(m_status, {"extruder", "temperature"}))
        p["nozzle_temper"] = *n;
    if (const json* n = find_number(m_status, {"extruder", "target"}))
        p["nozzle_target_temper"] = *n;
    if (const json* n = find_number(m_status, {"heater_bed", "temperature"}))
        p["bed_temper"] = *n;
    if (const json* n = find_number(m_status, {"heater_bed", "target"}))
        p["bed_target_temper"] = *n;
    if (const json* n = find_number(m_status, {"ztemperature_sensor", "temperature"})) {
        p["chamber_temper"]               = *n;
        p["support_chamber_temp_display"] = true;
    }

    // fan_gear bytes as DevFan reads them: 0 part fan, 1 aux fan, 2 box (chamber) fan.
    if (const json* fans = find(m_status, {"fans"}); fans && fans->is_object()) {
        std::uint32_t gear  = 0;
        int           shift = 0;
        for (const char* fan : {"fan", "aux_fan", "box_fan"}) {
            const json* speed = find_number(*fans, {fan, "speed"});
            const long  value = speed ? std::lround(speed->get<double>()) : 0;
            gear |= static_cast<std::uint32_t>(std::clamp(value, 0L, 255L)) << shift;
            shift += 8;
        }
        p["fan_gear"] = gear;
    }

    if (const json* n = find_number(m_status, {"led", "status"}))
        p["lights_report"] = json::array({{{"node", "chamber_light"}, {"mode", n->get<int>() != 0 ? "on" : "off"}}});
    if (const json* n = find_number(m_status, {"gcode_move", "speed_mode"}))
        p["spd_lvl"] = n->get<int>() + 1;
    if (m_tray_now)
        p["ams"]["tray_now"] = *m_tray_now >= 0 ? std::to_string(*m_tray_now) : std::string("255");

    // home_flag bits 8-9 carry the storage state (1 = HAS_SDCARD_NORMAL); every other bit stays 0.
    p["home_flag"] = m_storage_ok.value_or(false) ? 1 << 8 : 0;
    if (m_storage_ok)
        p["sdcard"] = *m_storage_ok;
    p["support_send_to_sd"]   = true;
    p["support_timelapse"]    = true;
    p["support_bed_leveling"] = 1;

    return {{"print", p}};
}

void ElegooCC2Status::clear() { *this = ElegooCC2Status(); }

json ElegooCC2Status::version_info(const std::string& ota_version, const std::string& machine_model)
{
    if (ota_version.empty())
        throw std::invalid_argument("The printer reported no firmware version");
    json module;
    module["name"]         = "ota";
    module["product_name"] = machine_model;
    module["sw_ver"]       = ota_version;
    json info;
    info["command"] = "get_version";
    info["module"]  = json::array({module});
    return {{"info", info}};
}

} // namespace Slic3r
