#pragma once

#include "FilamentSync.hpp"
#include "IPrinterAgent.hpp"
#include "bambu_networking.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;
class ICloudServiceAgent;
class MachineObject;
class Preset;
class PresetBundle;
class PresetCollection;
struct ElegooCC2Timings;

// Reads the CANVAS filament slots of an Elegoo Centauri Carbon 2 on demand, over LAN. With use_printer_agents on it also
// keeps a persistent session that reports the printer's status and pauses, resumes and stops its print.
class ElegooCC2PrinterAgent final : public IPrinterAgent
{
public:
    enum class Error {
        None,
        Unauthorized,
        HttpError,
        BadSystemInfo,
        NotCC2,
        ConnectFailed,
        Timeout,
        MqttRejected,
        SubscribeRejected,
        RegisterRejected,
        TooManyClients,
        BadResponse,
        NoCanvas,
        NoTarget,  // No CC2 preset, machine or application state to read for
        Exception, // Something threw during the read
    };

    struct SystemInfo
    {
        std::string sn;
        std::string machine_model;
        std::string ota_version;
    };

    struct CanvasTray
    {
        int status = 0;
        std::string brand;
        std::string name;
        std::string type;
        std::string color;
        int max_nozzle_temp = 0;
    };

    using CanvasUnit = std::array<CanvasTray, 4>;

    // The integer at key of object within T's range; nullopt for anything else, a float or a missing key included.
    template<class T> static std::optional<T> integer(const nlohmann::json& object, const char* key)
    {
        static_assert(std::is_signed_v<T>, "a signed integer type");
        const auto it = object.find(key);
        if (it == object.end() || !it->is_number_integer())
            return std::nullopt;
        if (it->is_number_unsigned()) {
            const auto value = it->template get<std::uint64_t>();
            return value <= static_cast<std::uint64_t>(std::numeric_limits<T>::max()) ? std::optional<T>(static_cast<T>(value)) :
                                                                                         std::nullopt;
        }
        const auto value = it->template get<std::int64_t>();
        return value >= std::numeric_limits<T>::min() && value <= std::numeric_limits<T>::max() ?
                   std::optional<T>(static_cast<T>(value)) :
                   std::nullopt;
    }

    static Error parse_system_info(unsigned http_status, const std::string& body, SystemInfo& out);
    static Error parse_canvas_info(const nlohmann::json& result, std::vector<CanvasUnit>& out);
    static std::vector<std::array<FilamentSync::AmsSlot, 4>> to_ams_slots(const std::vector<CanvasUnit>& units,
                                                                          const PresetCollection& filaments);

    struct Target
    {
        std::string dev_id;
        std::string host;
        std::string http_port;
        std::string token;
        bool operator==(const Target& other) const
        {
            return dev_id == other.dev_id && host == other.host && http_port == other.http_port && token == other.token;
        }
    };

    // GET /system/info at the target, within about a second; cancelled, when given, may end it early.
    static Error read_system_info(const Target& target, SystemInfo& info, const std::function<bool()>& cancelled = {});

    // The vendor model id of the printer preset, or nullopt when the preset has no printer_model to look up.
    static std::optional<std::string> printer_model_id(Preset& printer, PresetBundle* preset_bundle);
    // The printer the preset points at, when it is a CC2 preset whose host is the device dev_id names.
    static std::optional<Target> resolve_target(const DynamicPrintConfig& printer_cfg,
                                                const std::string& model_id,
                                                const std::string& dev_id);
    // Registers client_id with the printer and reads its CANVAS state (method 2005) before the deadline. Without a
    // connected CANVAS it also reads the external spool (method 1061); spool_result stays null when that read fails.
    static Error query_canvas(const std::string& host,
                              const std::string& mqtt_port,
                              const std::string& sn,
                              const std::string& token,
                              const std::string& client_id,
                              std::chrono::steady_clock::time_point deadline,
                              nlohmann::json& canvas_result,
                              nlohmann::json& spool_result);
    // The filament set on the external spool in an answer to 1061; nullopt when it names no type and colour.
    static std::optional<CanvasTray> parse_external_spool(const nlohmann::json& result);
    // Publishes the CANVAS answer into the machine. A printer with no CANVAS unit connected answered too, with an empty
    // list, and then its external spool fills the Ext tray.
    static Error apply_canvas_result(MachineObject& obj,
                                     const nlohmann::json& canvas_result,
                                     const nlohmann::json& spool_result,
                                     const PresetCollection& filaments);
    // Publishes a complete CANVAS read into the machine.
    static void apply_snapshot(MachineObject& obj, const std::vector<std::array<FilamentSync::AmsSlot, 4>>& slots);
    // Publishes the Ext tray (vt_slot[0]), for the sync and the Print dialog alike: while canvas_result, a CANVAS answer
    // (2005), shows no CANVAS unit connected, the spool of spool_result, an answer to 1061, field by field with its matching
    // filament preset; otherwise, or for a spool that names no filament, the machine's empty Ext tray.
    static void apply_external_spool(MachineObject& obj,
                                     const nlohmann::json& canvas_result,
                                     const nlohmann::json& spool_result,
                                     const PresetCollection& filaments);
    static void mark_snapshot_ready(MachineObject& obj);
    // Leaves the trays alone; only the readiness of the snapshot is withdrawn.
    static void mark_snapshot_failed(MachineObject& obj);
    // The session no longer knows the CANVAS state: a failed read, or leaving session mode. Withdraws the readiness and
    // empties the Ext tray, which shows the external spool only while no CANVAS is known to be connected.
    static void mark_canvas_unknown(MachineObject& obj);

    // The address as the user may write it, for comparing: lower case, without the http scheme, a trailing slash or
    // port 80. No name is resolved.
    static std::string normalize_address(std::string address);

    // "pause", "resume", "stop", "pushall", "push_start", "push_stop" or "get_version" for the envelopes the agent serves.
    static std::optional<std::string> job_command(const std::string& json_str);

    // Test-only: what the default constructor takes from the preset (resolve_target on the GUI thread), port 9001,
    // the default session timings and a ten-second flag check.
    struct TestConnection
    {
        std::function<std::optional<Target>(const std::string& dev_id)> resolve;
        std::string mqtt_port;
        std::shared_ptr<const ElegooCC2Timings> timings; // a pointer only because ElegooCC2Session.hpp includes this header
        std::chrono::milliseconds flag_check{10000};
        // Runs on the job thread after a Print or Send took the agent's state, before it reads any of it.
        std::function<void()> job_entered;
    };

    explicit ElegooCC2PrinterAgent(std::string log_dir);
    // Test-only: replaces the use_printer_agents read, the notification and the connection inputs.
    ElegooCC2PrinterAgent(std::string log_dir,
                          std::function<bool()> read_flag,
                          std::function<void(const MachineObject*, const std::string&)> notify,
                          TestConnection connection);
    ~ElegooCC2PrinterAgent() override;

    static AgentInfo get_agent_info_static();
    AgentInfo get_agent_info() override { return get_agent_info_static(); }
    // The MQTT client id for an installation: "orca" and the first six hex digits of install_id, so a
    // restarted Orca reuses its registration on the printer instead of taking one of its four slots.
    // Random when install_id has fewer than six hex digits.
    static std::string client_id_for(const std::string& install_id);

    void set_cloud_agent(std::shared_ptr<ICloudServiceAgent> cloud) override;
    int send_message(std::string dev_id, std::string json_str, int qos, int flag) override;
    int connect_printer(const PrinterConnectionParams& params) override;
    int disconnect_printer() override;
    int send_message_to_printer(std::string dev_id, std::string json_str, int qos, int flag) override;
    bool start_discovery(bool start, bool sending) override;
    int bind_detect(std::string dev_ip, std::string sec_link, detectResult& detect) override;
    int set_server_callback(OnServerErrFn fn) override;
    std::string get_user_selected_machine() override;
    int set_user_selected_machine(std::string dev_id) override;
    int start_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn wait_fn) override;
    int start_local_print_with_record(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn wait_fn) override;
    int start_send_gcode_to_sdcard(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn wait_fn) override;
    int start_local_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn) override;
    int start_sdcard_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn) override;
    int set_on_ssdp_msg_fn(OnMsgArrivedFn fn) override;
    int set_on_printer_connected_fn(OnPrinterConnectedFn fn) override;
    int set_on_subscribe_failure_fn(GetSubscribeFailureFn fn) override;
    int set_on_message_fn(OnMessageFn fn) override;
    int set_on_user_message_fn(OnMessageFn fn) override;
    int set_on_local_connect_fn(OnLocalConnectedFn fn) override;
    int set_on_local_message_fn(OnMessageFn fn) override;
    int set_queue_on_main_fn(QueueOnMainFn fn) override;

    FilamentSyncMode get_filament_sync_mode() const override { return FilamentSyncMode::pull; }
    // Runs on the GUI thread and returns within about three seconds.
    bool fetch_filament_info(std::string dev_id, FilamentSyncMode sync_mode = FilamentSyncMode::pull) override;
    // Keeps the slots it read for the start check of the job the dialog begins. Only its next success replaces them, as the
    // dialog maps again then, and never for a job that has begun.
    bool fetch_filament_info_for_print(std::string dev_id) override;
    // Runs on the GUI thread: cached serial of the live session for dev_id, or nullopt.
    std::optional<std::string> display_serial(const std::string& dev_id) const override;
    bool supports_firmware_update() const override { return false; }
    bool supports_fan_control() const override { return false; }
    // The CANVAS reads a spool's RFID only during a load started on the printer: no request re-reads a slot.
    bool supports_ams_slot_refresh() const override { return false; }
    // The printer reports its speed mode alone; the percent each mode stands for is not in its status.
    bool reports_speed_percent() const override { return false; }
    // An unload reports the tray leaving and the filament sensor going off in one status delta.
    bool clears_filament_path_without_tray() const override { return true; }
    // The printer's own pause, resume and stop name no job, so the agent sends one only for the job the GUI named.
    bool binds_job_commands() const override { return true; }
    bool reports_chamber_temperature() const override { return true; }
    std::optional<std::string> display_picture() const override;
    // GUI thread: the MJPEG stream at the preset host while a session runs with use_printer_agents on.
    CameraStreamMode get_camera_stream_mode() const override;
    std::string get_camera_url() const override;
    bool camera_autoplay() const override { return !get_camera_url().empty(); }
    // The CANVAS units of the Print dialog's last read that succeeded at use_printer_agents on; nullopt after one at off.
    // Without the application (unit tests) a parsed read counts as that success.
    std::optional<std::vector<CanvasUnit>> dialog_canvas() const;
    // The ElegooLink panel, the same page the Device tab shows without printer agents.
    std::string get_printer_web_url(const std::string& dev_id) const override;

private:
    // State that queued GUI work and session callbacks reach through a weak_ptr, so it outlives neither side.
    struct Shared;

    // The flag-true filament read: CANVAS (2005) through the persistent session. for_print keeps it as the dialog's.
    bool fetch_from_session(const std::string& dev_id, bool for_print);

    const std::shared_ptr<Shared> m_shared;

    std::mutex m_mutex;
    std::string m_selected_machine;
};

} // namespace Slic3r
