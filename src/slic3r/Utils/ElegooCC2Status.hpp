#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

// The status of an Elegoo Centauri Carbon 2, kept from its full status (method 1002) and the
// deltas that follow it (method 6000), and rendered as the Bambu push_status that MachineObject
// parses. Pure: no I/O, no locking, and time only as the caller passes it; the session that owns it calls it from
// one thread.
class ElegooCC2Status
{
public:
    using Clock = std::chrono::steady_clock;
    enum class GcodeState { Idle, Running, Pause, Finish, Failed };
    // Gap and Reset mean the deltas no longer add up to the printer's status: the caller asks for a
    // full status (1002).
    enum class Delta { Applied, Gap, Reset };

    // Replaces the merged status with a full status. The CANVAS info, which a full status does not carry, is kept.
    void apply_full(const nlohmann::json& result_1002, Clock::time_point now = Clock::now());
    // Merges a delta: objects recursively, arrays and exception_status replaced whole.
    Delta apply_delta(int id, const nlohmann::json& result_6000, Clock::time_point now = Clock::now());
    // Whether a delta was applied, so that the next one can show a gap.
    bool counts_deltas() const { return m_last_delta_id.has_value(); }
    // A delta that cannot be merged, because an earlier one was lost or no full status came yet. The next full status
    // replaces it, except that it does not say which jobs ran or ended in between, nor in which order. apply_delta does
    // this for a Gap or Reset.
    void miss_delta(const nlohmann::json& result_6000);
    // The canvas_info of a CANVAS read (2005) sent during run `run`; anything but an object, for a read that failed,
    // withdraws the slots. An active run keeps its last displayed tray while it refreshes it. A read sent before
    // a new job began says nothing of that job's tray.
    void apply_canvas(const nlohmann::json& canvas_info, std::uint64_t run, Clock::time_point now = Clock::now());
    // The merged CANVAS info in the shape of a 2005 answer, for the slots; null before a CANVAS list arrived.
    nlohmann::json canvas_result() const;
    // The current run of a job (see JobState); a job's CANVAS read is applied only while its run lasts.
    std::uint64_t run_serial() const { return m_run_serial; }
    // A run of a job lasts: preparing, printing or paused. A job the printer still names after its run ended (a finish,
    // a failure, an activity outside a print) has none.
    bool job_running() const { return m_job_state == JobState::Started || m_job_state == JobState::Printing || m_job_state == JobState::Paused; }
    // The status names the run's job, by a uuid that is the run's own and not one a finished run left. Job commands
    // need it.
    bool job_confirmed() const { return job_running() && known_job() && job_uuid() == m_run_uuid; }
    // The confirmed job reported its own pause, for a user or an exception: not while it is still pausing (2501), and not
    // while the printer recovers from a power loss (status 15).
    bool resumable() const;
    // The job fields are well formed and agree with the status: the uuid is a string, empty only where the status and
    // state speak of no print, the state is one the printer is known to report, an idle printer does not say that it
    // prints or is paused, and a printer that prints does not say complete before the print's end.
    bool consistent() const;
    // The run prints and does not know its tray: one CANVAS read tells it.
    bool needs_job_tray() const { return m_job_state == JobState::Printing && !m_last_tray; }
    // The canvas_info of a CANVAS read made for run_serial run: applied only while that run still needs its tray, so a
    // tray a delta reported first, another job or a failed read leaves everything as it is. Returns whether it applied.
    bool apply_job_canvas(const nlohmann::json& canvas_info, std::uint64_t run, Clock::time_point now = Clock::now());
    // The layer count from the file details (1046) of the job with this uuid; ignored for any other job and
    // for a count that is not positive.
    void set_total_layers(const std::string& uuid, int layers);

    GcodeState gcode_state() const;
    // Whether a new job may be started now: a consistent status 1 and Idle with no current job, Finish, or Failed after
    // a stop (2504). The end of the job before allows nothing once the printer names another one.
    bool start_allowed() const;
    std::string job_uuid() const;
    // The file name reported for this run; empty without a job or before its name arrived.
    std::string job_filename() const;
    // Whether a start of the file name began: the printer runs a job other than previous_uuid, reported with that name.
    bool started_after(const std::string& previous_uuid, const std::string& name) const;
    // machine_status.status, -1 when unknown.
    int raw_status() const;

    // {"print":{"command":"push_status",...}} at a time; data the printer did not report is left out.
    nlohmann::json push_status(Clock::time_point now = Clock::now()) const;

    // Forgets everything, for a disconnect or a new session generation.
    void clear();

    // The get_version answer for MachineObject; throws std::invalid_argument for an empty ota_version.
    static nlohmann::json version_info(const std::string& ota_version, const std::string& machine_model);

private:
    // Follows the job, latches and releases FINISH and keeps the running stage, from the fields the incoming
    // frame (a delta or a full status) carries: values only inherited in the merged status may be stale.
    // replaced: the merged status a full status took the place of; null for a delta.
    void track_job(const nlohmann::json& frame, const nlohmann::json* replaced);
    void end_run();
    // Merges a delta and follows the job in it.
    void follow(const nlohmann::json& delta);
    // Follows the job through the missed deltas, in their order, up to the full status that repairs the gap. The deltas
    // lost between them are unknown, so in doubt the job that the full status names is over.
    void follow_missed(const nlohmann::json& full);
    // Opens, advances and closes the filament change window from the fields the incoming frame carries.
    void track_filament_change(const nlohmann::json& frame, Clock::time_point now);
    // Keeps m_inherited_sub_status from a frame and the status and sub status before it: a delta (full_same_job
    // nullopt), or a full status, of the job before it (true) or of another one (false).
    void track_inherited_sub_status(const nlohmann::json& frame, std::optional<bool> full_same_job,
                                    std::optional<int> last_status, std::optional<int> last_sub);
    // Running a job: Running, and not because of an activity outside a print.
    bool printing_run() const;
    // The job of the last run has a uuid and is not known to be over.
    bool known_job() const { return !m_run_uuid.empty() && m_run_uuid != m_over_uuid; }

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
    // An activity outside a print came after the last run: the printer's "complete" is of a print it superseded.
    bool m_complete_superseded = false;
    std::optional<int> m_running_stage; // of the run
    // A run of a job: from the first frame that shows it printing or paused until a frame shows neither (the end).
    // None before any run and Ended after one read alike: no run. Started: preparing, or resumed, until a frame
    // carries 2075 (Printing). The tray (m_last_tray) and the stage belong to the run.
    enum class JobState { None, Started, Printing, Paused, Ended };
    JobState m_job_state = JobState::None;
    // The uuid the run belongs to, from the merged status when it began; "" until a uuid comes (the printer clears
    // the uuid at the end of a print), and the first one names the run. Any other uuid is a new job. Between runs, the
    // uuid of the last job that ended, also of one whose run only its end showed.
    std::string m_run_uuid;
    std::uint64_t m_run_serial = 0; // counts the runs
    // The uuid of the last job known to be over. The printer may keep it into the next run, which is not that job; a
    // delta that names it during a run takes it back, a full status only repeats it.
    std::string m_over_uuid;
    // m_job_uuid was named outside a run and without its own end: the end in the status is the job before's.
    bool m_job_unstarted = false;
    // The sub status in the status came before m_job_uuid and is not of its run: a full status that has none does not keep it.
    bool m_sub_of_last_job = false;
    std::optional<std::string> m_paused_uuid; // m_run_uuid of the run that last reported a pause (2502 or 2505) of its own
    // The phase in the status is that of a job that ended without another one ("complete", or Idle alone), or that a missed
    // delta replaced; the printer has reported none since.
    bool m_phase_ended = false;
    std::vector<nlohmann::json> m_missed; // the deltas missed since the last full status, in their order
    // The sub status an activity outside a print began over, or the one it ended over, until a frame reports one.
    std::optional<int> m_inherited_sub_status;

    // A CANVAS filament change during a print: from the tray leaving the toolhead (active_tray_id -1) until the
    // nozzle waited for the new filament's temperature (the second M109 of the change), at most a fixed time.
    struct FilamentChange
    {
        Clock::time_point opened;
        bool loaded = false;                          // a new tray reached the toolhead
        std::optional<Clock::time_point> wait_began;  // the latest nozzle wait (1045) after that
        bool waited = false;                          // a nozzle wait of a few seconds ended (1066)
    };
    std::optional<FilamentChange> m_filament_change;
    std::optional<int> m_last_tray; // the latest active_tray_id a frame carried during the run
    bool m_tray_unplugged = false;  // that was none because the CANVAS was unplugged
};

} // namespace Slic3r
