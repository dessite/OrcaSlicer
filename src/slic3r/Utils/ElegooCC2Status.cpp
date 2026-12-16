#include "ElegooCC2Status.hpp"

#include "slic3r/GUI/DeviceCore/DevDefs.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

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

// An integer, or an integral double, within the int range; anything else from the printer counts as missing.
std::optional<int> to_int(const json& j)
{
    constexpr int lowest  = std::numeric_limits<int>::min();
    constexpr int highest = std::numeric_limits<int>::max();
    if (j.is_number_unsigned()) {
        const std::uint64_t value = j.get<std::uint64_t>();
        if (value <= static_cast<std::uint64_t>(highest))
            return static_cast<int>(value);
    } else if (j.is_number_integer()) {
        const std::int64_t value = j.get<std::int64_t>();
        if (value >= lowest && value <= highest)
            return static_cast<int>(value);
    } else if (j.is_number_float()) {
        const double value = j.get<double>();
        if (std::isfinite(value) && value == std::trunc(value) && value >= lowest && value <= highest)
            return static_cast<int>(value);
    }
    return std::nullopt;
}

std::optional<int> int_at(const json& j, std::initializer_list<const char*> path)
{
    const json* node = find(j, path);
    return node ? to_int(*node) : std::nullopt;
}

std::optional<double> finite_at(const json& j, std::initializer_list<const char*> path)
{
    const json* node = find_number(j, path);
    if (!node)
        return std::nullopt;
    const double value = node->get<double>();
    return std::isfinite(value) ? std::optional<double>(value) : std::nullopt;
}

// The longest a filament change shows when the printer never reports its end.
constexpr std::chrono::seconds FILAMENT_CHANGE_LIMIT{120};

// The CANVAS info lists no connected unit. The printer keeps the trays and the active tray of an unplugged CANVAS in its
// CANVAS read (no-CANVAS check, 2026-12-16).
bool canvas_unplugged(const json& j)
{
    const json* list = find(j, {"canvas_info", "canvas_list"});
    return list && list->is_array() &&
           std::none_of(list->begin(), list->end(), [](const json& unit) { return int_at(unit, {"connected"}) == 1; });
}

// The CANVAS tray in the toolhead (0-3) or none (-1) that a frame reports, with merged the status it is part of: an
// unplugged CANVAS has none. A CANVAS plugged in again (replugged) has the tray the printer names, though the frame
// carries the list alone. Any other number is not read.
std::optional<int> tray_at(const json& frame, const json& merged, bool replugged = false)
{
    if (!find(frame, {"canvas_info"}))
        return std::nullopt;
    if (canvas_unplugged(merged))
        return -1;
    const std::optional<int> tray = int_at(replugged ? merged : frame, {"canvas_info", "active_tray_id"});
    return tray && *tray >= -1 && *tray <= 3 ? tray : std::nullopt;
}

int sub_status_of(const json& status) { return int_at(status, {"machine_status", "sub_status"}).value_or(-1); }

// A manual filament load or unload during a print, which has stages of its own.
bool manual_filament_step(int sub_status) { return sub_status >= 1150 && sub_status <= 1166; }

std::string string_at(const json& j, std::initializer_list<const char*> path)
{
    const json* node = find(j, path);
    return node && node->is_string() ? node->get<std::string>() : std::string();
}

// Objects merge key by key; anything else, arrays included, replaces the old value, and so does exception_status
// whatever its type: a delta lists every exception the printer has now.
void merge(json& into, const json& delta)
{
    for (auto it = delta.begin(); it != delta.end(); ++it) {
        json& slot = into[it.key()];
        if (slot.is_object() && it->is_object() && it.key() != "exception_status")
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

// Orca's stage for an exception code that pauses a print; nullopt for a code that does not say what is wrong, as 1205,
// 1208, 1243 and 1252, whose text only asks to check for a clog (1243 was recorded on a print that had come off the plate).
std::optional<int> pause_stage(int code)
{
    static const std::map<int, int> STAGES = {
        {1202, 6},  {1211, 6},  {1267, 6},                         // Paused (filament ran out)
        {1210, 26},                                                // Pause (AMS offline)
        {1261, 17}, {707, 17},                                     // Pause (front cover fall off)
        {103, 20},  {104, 20},  {105, 20},  {107, 20},             // Pause (nozzle temperature malfunction)
        {101, 21},  {102, 21},  {106, 21},  {108, 21},             // Pause (heatbed temperature malfunction)
        {702, 27},                                                 // Pause (low speed of the heatbreak fan)
        {205, 28},  {206, 28},  {901, 28},  {902, 28},  {907, 28}, // Pause (chamber temperature control problem)
        {1231, 33}, {709, 33},  {1232, 33}, {1262, 33}, {708, 33}, // Pause (cutter error)
    };
    const auto it = STAGES.find(code);
    return it != STAGES.end() ? std::optional<int>(it->second) : std::nullopt;
}

// A status of something the printer does outside a print (SDK elegoo_fdm_cc2_message_adapter.cpp:726-890: 3 filament
// loading, 4 unloading, 5 bed leveling, 6 PID calibration, 7 resonance test, 8 self-check, 9 firmware update, 10 homing,
// 13 extruder loading or unloading) or one this code does not know, negative ones included. 0 initialization, 11 file
// transfer, 12 video composing and a status that is missing or not a number read as idle; start_allowed() still
// refuses them.
bool activity_code(std::optional<int> code)
{ return code && (*code < 0 || (*code >= 3 && *code != 11 && *code != 12 && *code != 14 && *code != 15)); }

bool activity(const json& status) { return activity_code(int_at(status, {"machine_status", "status"})); }

bool failed_sub_status(int sub_status) { return sub_status == 2503 || sub_status == 2504; }
bool end_sub_status(int sub_status) { return sub_status == 2077 || failed_sub_status(sub_status); }
bool paused_sub_status(int sub_status) { return sub_status == 2501 || sub_status == 2502 || sub_status == 2505; }

// Whether a frame says that a job finished, failed or was stopped. A full status that repeats what the status it replaced
// said does not.
bool reports_end(const json& frame, const json* replaced)
{
    const auto status = int_at(frame, {"machine_status", "status"}), sub = int_at(frame, {"machine_status", "sub_status"});
    return (sub && end_sub_status(*sub) && !(replaced && sub_status_of(*replaced) == *sub)) ||
           (status == 14 && !(replaced && int_at(*replaced, {"machine_status", "status"}) == 14)) ||
           (string_at(frame, {"print_status", "state"}) == "complete" &&
            !(replaced && string_at(*replaced, {"print_status", "state"}) == "complete"));
}

// Orca's stage (get_stage_string) for an activity outside a print, nullopt where no Bambu stage fits (PID calibration,
// firmware update, an unknown status or step).
std::optional<int> activity_stage(int status, int sub_status)
{
    switch (status) {
    case 3: return sub_status == 1045 ? 7 : 24; // Heating nozzle, Filament loading
    case 4: return sub_status == 1045 ? 7 : 22; // Heating nozzle, Filament unloading
    case 5: return 1;                           // Auto bed leveling
    case 7: return 3;                           // Vibration compensation: the resonance test
    case 8:                                     // self-check: its leveling and resonance steps
        if (sub_status == 2901 || sub_status == 2902)
            return 1;
        if (sub_status >= 5934 && sub_status <= 5936)
            return 3;
        break;
    case 10: return 13; // Homing toolhead
    case 13:
        if (sub_status == 1061 || sub_status == 1063)
            return 24;
        if (sub_status == 1062 || sub_status == 1064)
            return 22;
        break;
    }
    return std::nullopt;
}

// A sub_status of a job's active phase: printing, its preparation, a filament change or a resume.
bool active_phase(int sub_status)
{ return running_stage(sub_status) || manual_filament_step(sub_status) || sub_status == 2401 || sub_status == 2402; }

} // namespace

void ElegooCC2Status::apply_full(const json& result_1002, Clock::time_point now)
{
    // A full status has no canvas_info: the CANVAS info stays as the last CANVAS read and the merged deltas left it. A
    // full status without a sub status keeps the last one a frame reported of the same job.
    const json full                   = result_1002.is_object() ? result_1002 : json::object();
    json canvas                       = m_status.contains("canvas_info") ? m_status.at("canvas_info") : json();
    follow_missed(full);
    const std::optional<int> last_sub    = int_at(m_status, {"machine_status", "sub_status"});
    const std::optional<int> last_status = int_at(m_status, {"machine_status", "status"});
    const bool same_job                  = job_uuid() == string_at(full, {"print_status", "uuid"});
    const json replaced                  = std::exchange(m_status, full);
    if (canvas.is_object() && !m_status.contains("canvas_info"))
        m_status["canvas_info"] = std::move(canvas);
    // Only within one job: another job's pause or failure is not this one's.
    if (const auto machine = m_status.find("machine_status");
        same_job && !m_sub_of_last_job && last_sub && machine != m_status.end() && machine->is_object() &&
        !int_at(*machine, {"sub_status"}))
        (*machine)["sub_status"] = *last_sub;
    // Only what the full status itself says: the kept values belong to what came before it.
    // A new job only for a uuid it names: a cleared or missing one may still be the activity's frame.
    const std::string full_uuid = string_at(full, {"print_status", "uuid"});
    track_inherited_sub_status(full, full_uuid.empty() || same_job, last_status, last_sub);
    track_job(full, &replaced);
    track_filament_change(full, now);
}

ElegooCC2Status::Delta ElegooCC2Status::apply_delta(int id, const json& result_6000, Clock::time_point now)
{
    const bool next   = !m_last_delta_id || (*m_last_delta_id < std::numeric_limits<int>::max() && id == *m_last_delta_id + 1);
    const Delta delta = next ? Delta::Applied : id > *m_last_delta_id ? Delta::Gap : Delta::Reset;
    m_last_delta_id   = id;
    // A delta out of order does not add up to the printer's status; the full status the caller asks for replaces it.
    if (delta != Delta::Applied) {
        miss_delta(result_6000);
        return delta;
    }
    if (!result_6000.is_object())
        return delta;
    follow(result_6000);
    track_filament_change(result_6000, now);
    return delta;
}

void ElegooCC2Status::miss_delta(const json& result_6000)
{
    if (result_6000.is_object())
        m_missed.push_back(result_6000);
}

void ElegooCC2Status::follow(const json& delta)
{
    const std::optional<int> last_status = int_at(m_status, {"machine_status", "status"});
    const std::optional<int> last_sub    = int_at(m_status, {"machine_status", "sub_status"});
    merge(m_status, delta);
    track_inherited_sub_status(delta, std::nullopt, last_status, last_sub);
    track_job(delta, nullptr);
}

void ElegooCC2Status::follow_missed(const json& full)
{
    if (m_missed.empty())
        return;
    const auto uuid_of          = [](const json& frame) { return string_at(frame, {"print_status", "uuid"}); };
    const std::string full_uuid = uuid_of(full);
    const int full_status       = int_at(full, {"machine_status", "status"}).value_or(-1);
    const int full_sub          = sub_status_of(full);
    const bool full_prints      = full_status == 2 && !end_sub_status(full_sub);
    const int sub_before        = sub_status_of(m_status);
    const auto name_job         = [&] {
        if (!full_uuid.empty() && full_uuid != m_job_uuid)
            follow({{"print_status", {{"uuid", full_uuid}}}});
    };
    // From here on no delta names a job, so the one that named the job of the full status may be lost. The last one may name
    // the job before the gap again, which tells nothing of another.
    const auto unnamed = std::find_if(m_missed.rbegin(), m_missed.rend(), [&](const json& delta) { return !uuid_of(delta).empty(); }).base();
    const bool no_other = unnamed == m_missed.begin() || uuid_of(*std::prev(unnamed)) == m_job_uuid;
    bool reported       = false; // a machine status, by the deltas so far
    for (auto delta = m_missed.begin(); delta != m_missed.end(); ++delta) {
        const auto status = int_at(*delta, {"machine_status", "status"}), sub = int_at(*delta, {"machine_status", "sub_status"});
        const bool end_code = status == 14 || end_sub_status(sub.value_or(-1));
        const bool ends     = status == 1 || reports_end(*delta, nullptr);
        const bool known    = known_job();
        const bool nameless = !known && job_running();
        // An end of no known job: the first report of the printer, or a code that is no part of the end of the job before.
        const bool part   = (raw_status() == 2 || raw_status() == 14) && !m_phase_ended;
        const bool unseen = !known && !m_job_unstarted && (raw_status() == -1 ? ends : end_code && !part);
        if (delta >= unnamed && (nameless || unseen))
            name_job();
        // Half a machine status, the other half lost: a status alone over an end, or a phase alone over Idle or a failure, is
        // of the next print, unless the full status shows a job that prepares under Idle.
        if (status == 2 && !sub && end_sub_status(sub_status_of(m_status)))
            (*delta)["machine_status"]["sub_status"] = 0;
        if (!status && sub && active_phase(*sub) && (raw_status() == 1 || raw_status() == 14) &&
            !(full_status == 1 && full_sub != 2075 && active_phase(full_sub)))
            (*delta)["machine_status"]["status"] = 2;
        // A new job named before any machine status was reported has not begun: the phase is of the job before.
        if (const std::string uuid = uuid_of(*delta); !reported && !nameless && !uuid.empty() && uuid != m_job_uuid)
            m_phase_ended = true;
        reported = reported || status || sub;
        follow(*delta);
        if (ends && !m_job_uuid.empty())
            m_run_uuid = m_over_uuid = m_job_uuid; // though its run may never have been seen
        // When the full status shows no print, a phase may have been of its job, not of the one that ran before, unless a
        // delta named another job, which still runs.
        if (delta >= unnamed && (no_other || !known_job()) && (status || sub) && job_running() && !full_prints)
            name_job();
    }
    // An end code that the status before the gap showed may be that one still.
    if (end_sub_status(sub_before) && sub_before == full_sub)
        merge(m_status, {{"machine_status", {{"sub_status", sub_before}}}});
    m_missed.clear();
}

void ElegooCC2Status::end_run()
{
    m_job_state = JobState::Ended;
    m_last_tray.reset();
    m_tray_unplugged = false;
    m_running_stage.reset();
    m_filament_change.reset();
}

void ElegooCC2Status::track_job(const json& frame, const json* replaced)
{
    // A new job: the frame names a uuid other than the current one.
    const std::string frame_uuid = string_at(frame, {"print_status", "uuid"});
    const bool new_job = !frame_uuid.empty() && frame_uuid != m_job_uuid;
    if (new_job) {
        m_job_uuid = frame_uuid;
        m_job_name.clear();
        m_job_layers = 0;
        m_finished_job.reset();
        m_complete_superseded = false;
    }
    if (!replaced && !frame_uuid.empty() && frame_uuid == m_over_uuid)
        m_over_uuid.clear();
    // A uuid during a run names it when it had none, and is a new job, whose end was not seen, when it had another.
    const bool in_run                  = job_running();
    const std::optional<int> frame_sub = int_at(frame, {"machine_status", "sub_status"});
    if (frame_sub)
        m_sub_of_last_job = false;
    else if (new_job)
        m_sub_of_last_job = !in_run || known_job(); // a run without a job of its own is the new job's
    if (in_run && !frame_uuid.empty() && frame_uuid != m_run_uuid) {
        if (m_run_uuid.empty()) {
            if (m_paused_uuid == m_run_uuid)
                m_paused_uuid = frame_uuid;
            m_run_uuid = frame_uuid;
        } else {
            end_run();
        }
    }
    // A name belongs to the current job only when a frame carries it while that job is current, never
    // because the previous job's name is still in the merged status.
    const std::string uuid = job_uuid();
    const std::string name = uuid.empty() ? std::string{} : string_at(frame, {"print_status", "filename"});
    if (!name.empty())
        m_job_name = name;

    // The latch holds FINISH through the end sequence (2077, the job cleared, Idle, "complete"), which the
    // printer spreads over separate frames: set by a frame carrying 2077 or "complete", released by a new job
    // or by a frame changing the status or sub status to running (2 without 2077, which may come in two frames).
    // A field that is not a valid integer counts as missing, so it changes nothing.
    const int sub_status                  = sub_status_of(m_status);
    const std::optional<int> frame_status = int_at(frame, {"machine_status", "status"});
    const bool status_change              = frame_status || frame_sub;
    if (status_change && ((raw_status() == 2 && sub_status != 2077) || activity(m_status)))
        m_finished_job.reset();
    // An end the frame reports is the current job's. Next to a uuid named for the first time, an end it only repeats is
    // the job before's.
    if (reports_end(frame, replaced))
        m_job_unstarted = false;
    else if (new_job)
        m_job_unstarted = !job_running();
    // "complete" ends a job without another status, and so does Idle: over a phase it does not report again, or reported next
    // to printing (2075), as a job may only prepare under Idle. The phase in the status is then the ended job's until the
    // printer reports one, or a status other than Idle. What a full status repeats next to "complete", or of the same job
    // next to Idle, it does not report.
    const bool complete    = string_at(frame, {"print_status", "state"}) == "complete";
    const bool repeats     = replaced && complete;
    const bool same_status = replaced && int_at(*replaced, {"machine_status", "status"}) == frame_status;
    const bool same_sub    = !frame_sub || (replaced && sub_status_of(*replaced) == *frame_sub);
    if (complete && !(replaced && string_at(*replaced, {"print_status", "state"}) == "complete"))
        m_phase_ended = true;
    else if (frame_status == 1 && same_sub && !(replaced && new_job))
        m_phase_ended = m_phase_ended || !same_status;
    else if (frame_status == 1 && frame_sub == 2075)
        m_phase_ended = true;
    else if ((frame_sub && !(repeats && same_sub)) || (frame_status && *frame_status != 1 && !(repeats && same_status)))
        m_phase_ended = false;
    // The current job, or the last one once the printer has cleared it, as it is now: later reads of the job
    // do not change what the finished print shows. A job that never ran has not finished. During an activity, and
    // after it until the next run or job, a full status still says "complete" of the print before, which the activity
    // superseded, and so does one read in the first second of a print, whose phase the printer reported since.
    if (activity(m_status))
        m_complete_superseded = true;
    if (!activity(m_status) && !m_job_unstarted &&
        (frame_sub == 2077 || (!m_complete_superseded && complete && (m_phase_ended || raw_status() != 2))))
        m_finished_job = FinishedJob{m_job_uuid, m_job_name, m_job_layers};

    // The run, from the merged state. An activity outside a print, with its own stages (push_status), a pause or a
    // failure reported during one included, ends it like Idle, FINISH and FAILED.
    const bool no_run = m_job_state == JobState::None || m_job_state == JobState::Ended;
    const bool paused = gcode_state() == GcodeState::Pause && !activity(m_status);
    if (printing_run() || paused) {
        if (no_run) {
            m_job_unstarted = false;
            m_run_uuid      = job_uuid();
            ++m_run_serial;
            m_job_name = name; // the preceding run may have kept its uuid
            m_complete_superseded = false;
        }
        if (paused)
            m_job_state = JobState::Paused;
        else if (frame_sub == 2075) // only a frame carrying it: a 2075 left in the merged status may be the job before's
            m_job_state = JobState::Printing;
        else if (m_job_state != JobState::Printing)
            m_job_state = JobState::Started; // preparing, or resumed until the next 2075
    } else if (!no_run) {
        end_run();
    }
    // A full status that repeats the pause of the status it replaced may repeat the job before's.
    if (job_running() && (frame_sub == 2502 || frame_sub == 2505) && !(replaced && sub_status_of(*replaced) == *frame_sub))
        m_paused_uuid = m_run_uuid;
    // A job is over once it finished or failed, or the printer is idle. One interrupted by something outside a print (an
    // activity, a file transfer) may go on as the same job.
    if (!job_running()) {
        const GcodeState state = gcode_state();
        const bool over        = state == GcodeState::Finish || state == GcodeState::Failed;
        if (over && !m_job_unstarted && !job_uuid().empty())
            m_run_uuid = m_over_uuid = job_uuid(); // the job's run may never have been seen
        else if ((over || raw_status() == 1) && !m_run_uuid.empty())
            m_over_uuid = m_run_uuid;
    }
    // Once the run prints, a nozzle wait (1045) is a pulse of under a second around a temperature change, as 1066 ends
    // one: it keeps the stage.
    if (printing_run())
        if (const std::optional<int> stage = running_stage(sub_status); stage && !(sub_status == 1045 && m_job_state == JobState::Printing))
            m_running_stage = stage;
}

void ElegooCC2Status::track_inherited_sub_status(const json& frame, std::optional<bool> full_same_job,
                                                 std::optional<int> last_status, std::optional<int> last_sub)
{
    // The frame that begins an activity carries the status alone, over the sub status of what came before, which
    // says nothing of the activity, and so does the frame that ends one, over the activity's last step. A delta that
    // reports a sub status, the same one included, reports the status's own; a full status of the same job reports
    // nothing new, so it keeps what was inherited and what was reported, and changes the status over an unchanged sub
    // status as that frame would. A full status of another job reports that job's own.
    const bool full                 = full_same_job.has_value();
    const std::optional<int> status = int_at(m_status, {"machine_status", "status"});
    const std::optional<int> sub    = int_at(m_status, {"machine_status", "sub_status"});
    const bool reported             = int_at(frame, {"machine_status", "sub_status"}).has_value();
    const bool fresh                = reported && (!full || !*full_same_job);
    if (status != last_status && sub == last_sub && !fresh && (activity_code(status) || activity_code(last_status)))
        m_inherited_sub_status = sub;
    else if (status != last_status || fresh || (full && sub != m_inherited_sub_status))
        m_inherited_sub_status.reset();
}

void ElegooCC2Status::set_total_layers(const std::string& uuid, int layers)
{
    if (layers > 0 && !uuid.empty() && uuid == m_job_uuid)
        m_job_layers = layers;
}

void ElegooCC2Status::track_filament_change(const json& frame, Clock::time_point now)
{
    using namespace std::chrono_literals;
    // A colour change moves the tray out (-1), loads the new one about 5 s later, then the nozzle waits twice: at
    // once at the flushing temperature, and 14-22 s for the new filament's (print-observe-2, 11 changes in two prints).
    // A 1066 that ends a wait of 5 s or more tells the second from the first, which also ends 5-12 s after the tray.
    // Only a run that prints changes colour, and only from a tray reported during the run: the tray a preparation
    // loads or unloads opens no window, and one reported between runs is not the next run's.
    const bool in_run = job_running();
    // Unplugging the CANVAS takes its tray out without a change of colour. Plugged in again during the run, it brings
    // back the tray the printer names; a list alone outside that names no tray of the run.
    const bool replugged = m_tray_unplugged && !canvas_unplugged(m_status);
    if (const std::optional<int> tray = tray_at(frame, m_status, replugged); tray && in_run) {
        if (*tray == -1 && m_last_tray && *m_last_tray >= 0 && m_job_state == JobState::Printing && !canvas_unplugged(m_status))
            m_filament_change = FilamentChange{now};
        else if (*tray >= 0 && m_filament_change)
            m_filament_change->loaded = true;
        m_last_tray      = tray;
        m_tray_unplugged = canvas_unplugged(m_status);
    }
    const int sub_status = int_at(frame, {"machine_status", "sub_status"}).value_or(-1);
    if (m_filament_change && m_filament_change->loaded) {
        auto& wait_began = m_filament_change->wait_began;
        switch (sub_status) {
        case 1045: // a full status read during the wait repeats it
            if (!wait_began)
                wait_began = now;
            break;
        case 1066:
            m_filament_change->waited |= wait_began && now - *wait_began >= 5s;
            wait_began.reset();
            break;
        case 2075:
            if (m_filament_change->waited)
                m_filament_change.reset();
            break;
        }
    }
    // A pause, a failure, the end of the print or an activity outside it wins, and so does a manual load or unload
    // (1150-1166) in the merged status, whichever frame said it, which shows its own stage, or a CANVAS unplugged, which
    // loads no tray; a change the printer never finishes shows for a limited time (push_status ends it on time).
    if (m_filament_change && (m_job_state != JobState::Printing || manual_filament_step(sub_status_of(m_status)) ||
                              canvas_unplugged(m_status) || now - m_filament_change->opened >= FILAMENT_CHANGE_LIMIT))
        m_filament_change.reset();
}

void ElegooCC2Status::apply_canvas(const json& canvas_info, std::uint64_t run, Clock::time_point now)
{
    // The slots are the printer's whichever run read them; the tray and the window are only the reading run's.
    const bool reading_run = run == m_run_serial;
    if (!canvas_info.is_object()) {
        // Withdraw stale slots. Keep the last displayed tray of an active run until its own read answers.
        const auto tray = tray_at(m_status, m_status);
        m_status.erase("canvas_info");
        if (reading_run && job_running() && tray)
            m_status["canvas_info"] = {{"active_tray_id", *tray}};
        if (reading_run) {
            m_last_tray.reset();
            m_tray_unplugged = false;
            m_filament_change.reset();
        }
        return;
    }
    m_status["canvas_info"] = canvas_info;
    if (reading_run)
        track_filament_change({{"canvas_info", canvas_info}}, now);
}

bool ElegooCC2Status::apply_job_canvas(const json& canvas_info, std::uint64_t run, Clock::time_point now)
{
    if (!canvas_info.is_object() || run != m_run_serial || !needs_job_tray())
        return false;
    apply_canvas(canvas_info, run, now);
    return true;
}

json ElegooCC2Status::canvas_result() const
{
    const json* canvas = find(m_status, {"canvas_info"});
    const json* list   = find(m_status, {"canvas_info", "canvas_list"});
    return list && list->is_array() ? json{{"error_code", 0}, {"canvas_info", *canvas}} : json();
}

ElegooCC2Status::GcodeState ElegooCC2Status::gcode_state() const
{
    // The first matching row wins: a print that pauses, stops or ends still reports status 2. An activity outside a
    // print comes first, as its first frame carries the status alone, over the sub status of what came before; a
    // failure or a pause reported during the activity still wins.
    const int status       = raw_status();
    const int sub_status   = sub_status_of(m_status);
    const std::string uuid = job_uuid();
    if (activity(m_status) &&
        (sub_status == m_inherited_sub_status || !(failed_sub_status(sub_status) || paused_sub_status(sub_status))))
        return GcodeState::Running;
    if (status == 14 || (sub_status != m_inherited_sub_status && failed_sub_status(sub_status)))
        return GcodeState::Failed;
    // Initialization (0), FileSending (11) and video composing (12) are no print, whatever pause or phase is left over.
    const bool outside_print = status == 0 || status == 11 || status == 12;
    if (!m_phase_ended && (status == 15 || (!outside_print && sub_status != m_inherited_sub_status && paused_sub_status(sub_status))))
        return GcodeState::Pause;
    if (m_finished_job && (uuid.empty() || uuid == m_finished_job->uuid))
        return GcodeState::Finish;
    // A phase the end of an activity left over is the activity's step, not a job's. An end that is neither a failure nor
    // a finished print here is the job before's: the job named now, or the next one, has not begun.
    if (!m_phase_ended &&
        ((status == 2 && !end_sub_status(sub_status)) ||
         (!outside_print && !uuid.empty() && active_phase(sub_status) && sub_status != m_inherited_sub_status)))
        return GcodeState::Running;
    // Idle (1), and also the statuses outside a print and a missing one: start_allowed() tells them apart.
    return GcodeState::Idle;
}

bool ElegooCC2Status::resumable() const
{
    const int sub_status = sub_status_of(m_status);
    return m_job_state == JobState::Paused && job_confirmed() && m_paused_uuid == m_run_uuid && raw_status() != 15 &&
           (sub_status == 2502 || sub_status == 2505);
}

bool ElegooCC2Status::consistent() const
{
    const json* uuid  = find(m_status, {"print_status", "uuid"});
    const json* state = find(m_status, {"print_status", "state"});
    if (!uuid || !uuid->is_string())
        return false;
    const int status    = raw_status();
    const bool printing = state && (*state == "printing" || *state == "paused");
    const bool complete = state && *state == "complete";
    // The states seen on a printer; the one after a stop has not been recorded. Any other one confirms nothing.
    if (state && !printing && !complete && *state != "")
        return false;
    const bool print_on = status == 2 || status == 15;
    const int sub       = sub_status_of(m_status);
    if ((printing && (status == 1 || job_uuid().empty())) || (complete && print_on && !end_sub_status(sub)))
        return false;
    return !job_uuid().empty() || !print_on;
}

bool ElegooCC2Status::start_allowed() const
{
    if (raw_status() != 1 || !consistent() || (m_job_unstarted && !job_uuid().empty()))
        return false;
    const int sub_status = sub_status_of(m_status);
    if (sub_status != m_inherited_sub_status && (active_phase(sub_status) || paused_sub_status(sub_status) || sub_status == 2503))
        return false;
    switch (gcode_state()) {
    case GcodeState::Idle: return job_uuid().empty() || m_complete_superseded;
    case GcodeState::Finish: return true;
    case GcodeState::Failed: return sub_status == 2504; // the print was stopped
    default: return false;
    }
}

std::string ElegooCC2Status::job_uuid() const { return string_at(m_status, {"print_status", "uuid"}); }

std::string ElegooCC2Status::job_filename() const
{
    const std::string uuid = job_uuid();
    return !uuid.empty() && uuid == m_job_uuid ? m_job_name : std::string();
}

bool ElegooCC2Status::started_after(const std::string& previous_uuid, const std::string& name) const
{
    const std::string uuid = job_uuid();
    return printing_run() && !uuid.empty() && uuid != previous_uuid && job_filename() == name;
}

bool ElegooCC2Status::printing_run() const { return gcode_state() == GcodeState::Running && !activity(m_status); }

int ElegooCC2Status::raw_status() const { return int_at(m_status, {"machine_status", "status"}).value_or(-1); }

json ElegooCC2Status::push_status(Clock::time_point now) const
{
    static const char* const STATE_NAMES[] = {"IDLE", "RUNNING", "PAUSE", "FINISH", "FAILED"};
    const GcodeState state                 = gcode_state();

    json p;
    p["command"] = "push_status";
    // As a Bambu printer's status push: a string MachineObject's command handlers read, and never the number of a
    // command they wait for (those count up from START_SEQ_ID).
    p["sequence_id"]         = "0";
    p["msg"]                 = 0;
    p["gcode_state"]         = STATE_NAMES[static_cast<int>(state)];
    p["mc_print_stage"]      = static_cast<int>(state);
    p["print_error"]         = 0;
    p["mc_print_error_code"] = 0;

    // Busy outside a print: no job. The Orca-only orca_outside_print, always said so that the end of the activity
    // turns it off, has the Device tab show the stage without job values, so the progress, time and layer of the last
    // print, which the printer still reports, are left out.
    const bool outside_print = activity(m_status);
    p["orca_outside_print"]  = outside_print;
    if (!outside_print) {
        if (const std::optional<int> percent = int_at(m_status, {"machine_status", "progress"}))
            p["mc_percent"] = *percent;
        if (const std::optional<int> seconds = int_at(m_status, {"print_status", "remaining_time_sec"}); seconds && *seconds >= 0)
            // MachineObject computes the seconds from these minutes as an int.
            p["mc_remaining_time"] = std::min(*seconds / 60 + (*seconds % 60 != 0 ? 1 : 0), std::numeric_limits<int>::max() / 60);
        if (const std::optional<int> layer = int_at(m_status, {"print_status", "current_layer"}))
            p["layer_num"] = *layer;
    }

    // A job shows the name and layers read for it; FINISH shows the job that ended as the latch captured it
    // (the printer clears the job right after the end of a print). Idle without a job shows the printer's
    // file name, "" included. Without a name for the job the empty one is said, as is the empty job id without a job:
    // MachineObject keeps a key a message leaves out, so it would show the job before, also one of an earlier connection.
    // Only a failure whose job the printer has cleared leaves the name out, so that the failed print keeps it.
    const std::string uuid = job_uuid();
    p["job_id"]            = outside_print ? std::string() : uuid;
    if (!outside_print && (state == GcodeState::Finish || !uuid.empty())) {
        const bool finished     = state == GcodeState::Finish;
        const std::string& name = finished ? m_finished_job->name : m_job_name;
        const int layers        = finished ? m_finished_job->layers : m_job_layers;
        p["subtask_name"]       = name;
        p["gcode_file"]         = name;
        if (layers > 0)
            p["total_layer_num"] = layers;
    } else if (const json* name = find(m_status, {"print_status", "filename"}); state == GcodeState::Idle && name && name->is_string()) {
        p["subtask_name"] = *name;
        p["gcode_file"]   = *name;
    } else if (outside_print || state != GcodeState::Failed || m_job_uuid.empty() || m_finished_job) {
        p["subtask_name"] = "";
        p["gcode_file"]   = "";
    }

    std::optional<int> stage;
    if (state == GcodeState::Running && outside_print) {
        // A sub status the activity began over says nothing of it until a delta reports it.
        const int sub_status = sub_status_of(m_status);
        stage = activity_stage(raw_status(), sub_status == m_inherited_sub_status ? -1 : sub_status).value_or(ORCA_STAGE_BUSY);
    } else if (state == GcodeState::Running) {
        // 4: Changing filament, until the window closes or its time runs out without another frame (a heartbeat).
        const bool changing = m_filament_change && now - m_filament_change->opened < FILAMENT_CHANGE_LIMIT;
        stage               = changing ? std::optional<int>(4) : m_running_stage;
    } else if (state == GcodeState::Pause) {
        // The printer says why it paused only in its exception codes, seconds after the pause.
        const json* codes = find(m_status, {"machine_status", "exception_status"});
        if (codes && codes->is_array())
            for (const json& code : *codes)
                if (const std::optional<int> value = to_int(code); value && (stage = pause_stage(*value)))
                    break;
        stage = stage.value_or(ORCA_STAGE_PAUSED);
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
    // The opt-in is always said, so the first full status of a new connection replaces one an earlier connection
    // turned on: MachineObject keeps a key a message leaves out.
    const json* chamber               = find_number(m_status, {"ztemperature_sensor", "temperature"});
    p["support_chamber_temp_display"] = chamber != nullptr;
    if (chamber)
        p["chamber_temper"] = *chamber;

    // fan_gear bytes as DevFan reads them: 0 part fan, 1 aux fan, 2 box (chamber) fan; only with all three read,
    // since a missing byte would read as a stopped fan. The Orca-only orca_fan_speeds_read carries each byte as soon as
    // it is read, null before, for the CC2's fan cards. Always said, so a new connection's first full status replaces
    // an earlier one's.
    std::uint32_t gear = 0;
    int shift          = 0;
    bool all_read      = true;
    json read          = json::array();
    for (const char* fan : {"fan", "aux_fan", "box_fan"}) {
        const std::optional<double> speed = finite_at(m_status, {"fans", fan, "speed"});
        all_read                          = all_read && speed;
        if (speed) {
            const long byte = std::lround(std::clamp(*speed, 0.0, 255.0));
            gear |= static_cast<std::uint32_t>(byte) << shift;
            read.push_back(byte);
        } else {
            read.push_back(nullptr);
        }
        shift += 8;
    }
    if (all_read)
        p["fan_gear"] = gear;
    p["orca_fan_speeds_read"] = read;
    // The CC2 has all three fans, so the fan popup shows a card for each.
    p["support_aux_fan"]     = true;
    p["support_chamber_fan"] = true;

    if (const std::optional<int> led = int_at(m_status, {"led", "status"}))
        p["lights_report"] = json::array({{{"node", "chamber_light"}, {"mode", *led != 0 ? "on" : "off"}}});
    // Silent, balanced, sport and ludicrous are 0 to 3 here and 1 to 4 as the Bambu level, whose 0 is no known level. Always
    // said, so a new connection's first full status replaces an earlier one's.
    const int mode = int_at(m_status, {"gcode_move", "speed_mode"}).value_or(-1);
    p["spd_lvl"]   = mode >= 0 && mode <= 3 ? mode + 1 : 0;
    // The CANVAS tray in the toolhead, 255 for none, an unplugged CANVAS included; with the filament sensor in the toolhead
    // as the extruder switch, the Device tab draws the path from that tray.
    if (const std::optional<int> tray = tray_at(m_status, m_status))
        p["ams"]["tray_now"] = *tray >= 0 ? std::to_string(*tray) : std::string("255");
    if (const std::optional<int> detected = int_at(m_status, {"extruder", "filament_detected"}); detected == 0 || detected == 1)
        p["hw_switch_state"] = *detected;

    // The built-in storage is always there; reporting it missing would block Print and Send. home_flag bits 8-9
    // carry it (1 = HAS_SDCARD_NORMAL), every other bit stays 0.
    p["home_flag"]            = 1 << 8;
    p["sdcard"]               = true;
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
