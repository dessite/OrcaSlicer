#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>

namespace Slic3r {

// The status of an Elegoo Centauri Carbon 2, kept from its full status (method 1002) and the
// deltas that follow it (method 6000), and rendered as the Bambu push_status that MachineObject
// parses. Pure: no I/O, no clock, no locking; the session that owns it calls it from one thread.
class ElegooCC2Status
{
public:
    enum class GcodeState { Idle, Running, Pause, Finish, Failed };
    // Gap and Reset mean the deltas no longer add up to the printer's status: the caller asks for a
    // full status (1002).
    enum class Delta { Applied, Gap, Reset };

    // Replaces the merged status with a full status.
    void apply_full(const nlohmann::json& result_1002);
    // Merges a delta: objects recursively, arrays (exception_status among them) replaced whole.
    Delta apply_delta(int id, const nlohmann::json& result_6000);
    // The layer count from the file details (1046) of the job with this uuid; ignored for any other job and
    // for a count that is not positive.
    void set_total_layers(const std::string& uuid, int layers);
    // The internal storage's capacity from 1048; nullopt when the printer did not answer it. It is kept for the
    // free-space check before an upload and does not change push_status: the storage is built in, always present.
    void set_storage(std::optional<std::int64_t> total, std::optional<std::int64_t> used);
    // The CANVAS tray in the toolhead from 2005; -1 for none, nullopt when unknown.
    void set_tray_now(std::optional<int> active_tray_id);

    GcodeState gcode_state() const;
    // Whether a new job may be started now: status 1 and Idle without a job, Finish, or Failed after a stop (2504).
    bool start_allowed() const;
    std::string job_uuid() const;
    std::string job_filename() const;
    // machine_status.status, -1 when unknown.
    int raw_status() const;

    // {"print":{"command":"push_status",...}}; data the printer did not report is left out.
    nlohmann::json push_status() const;

    // Forgets everything, for a disconnect or a new session generation.
    void clear();

    // The get_version answer for MachineObject; throws std::invalid_argument for an empty ota_version.
    static nlohmann::json version_info(const std::string& ota_version,
                                       const std::string& machine_model,
                                       const std::string& sn = {});

private:
    // Follows the job, latches and releases FINISH and keeps the running stage, from the fields the incoming
    // frame (a delta or a full status) carries: values only inherited in the merged status may be stale.
    void track_job(const nlohmann::json& frame);

    nlohmann::json m_status = nlohmann::json::object(); // the merged 1002 and 6000 results
    std::optional<int> m_last_delta_id;
    // The latest job the printer reported, with the name and layer count read for it. The printer clears
    // the job about 70 ms after the end of a print, so FINISH shows the job from here.
    std::string m_job_uuid;
    std::string m_job_name;
    int m_job_layers = 0;
    // FINISH latch: the job that ended ("" uuid when none was known), with the name and layers it had when
    // the end was reported, from the end of a print until the next job.
    struct FinishedJob
    {
        std::string uuid;
        std::string name;
        int layers = 0;
    };
    std::optional<FinishedJob> m_finished_job;
    std::optional<int> m_running_stage; // of m_job_uuid
    std::optional<std::int64_t> m_storage_total;
    std::optional<std::int64_t> m_storage_used;
    std::optional<int> m_tray_now;
};

} // namespace Slic3r
