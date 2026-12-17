#include "slic3r/Utils/ElegooCC2Status.hpp"
#include "slic3r/Utils/ElegooCC2PrinterAgent.hpp"
#include "slic3r/GUI/DeviceCore/DevDefs.h"
#include "slic3r/GUI/DeviceCore/DevFan.h"

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace Slic3r;
using json       = nlohmann::json;
using GcodeState = ElegooCC2Status::GcodeState;
using Delta      = ElegooCC2Status::Delta;

namespace {

// Frames recorded on a CC2 with firmware 02.01.01.13; none of them carries the serial number.

// method 1002 on an idle printer (diagnostics fixture cc2_02.01.01.13_get_basic_info_idle.json).
const char* const IDLE_1002 = R"({"id":1,"method":1002,"result":{"error_code":0,
"external_device":{"camera":true,"type":"0303","u_disk":false},
"extruder":{"filament_detect_enable":1,"filament_detected":0,"target":0,"temperature":26},
"fans":{"aux_fan":{"speed":0},"box_fan":{"speed":0},"controller_fan":{"speed":0},"fan":{"speed":0},"heater_fan":{"speed":0}},
"gcode_move":{"extruder":0,"speed":1500,"speed_mode":1,"x":5,"y":5,"z":0.076937},
"heater_bed":{"target":0,"temperature":24},"led":{"status":1},
"machine_status":{"exception_status":[],"progress":0,"status":1,"sub_status":0,"sub_status_reason_code":0},
"print_status":{"bed_mesh_detect":false,"current_layer":0,"enable":false,"filament_detect":false,"filename":"",
"print_duration":0,"remaining_time_sec":0,"state":"","total_duration":0,"uuid":""},
"tool_head":{"homed_axes":""},
"ztemperature_sensor":{"measured_max_temperature":0,"measured_min_temperature":0,"temperature":25}}})";

// method 1002 during a print (canvas_probe_192.168.100.10_1795344801147.json, 2026-11-22).
const char* const PRINT_1002 = R"({"id":1,"method":1002,"result":{"error_code":0,
"external_device":{"camera":true,"type":"0303","u_disk":false},
"extruder":{"filament_detect_enable":1,"filament_detected":1,"target":210,"temperature":209},
"fans":{"aux_fan":{"speed":0.0},"box_fan":{"speed":25.5},"controller_fan":{"speed":255.0},"fan":{"speed":255.0},"heater_fan":{"speed":255.0}},
"gcode_move":{"extruder":968.8924299984064,"speed":4500,"speed_mode":1,"x":112.925,"y":121.118,"z":3.556},
"heater_bed":{"target":30,"temperature":34},"led":{"status":1},
"machine_status":{"exception_status":[],"progress":64,"status":2,"sub_status":2075,"sub_status_reason_code":0},
"print_status":{"bed_mesh_detect":true,"current_layer":21,"enable":true,"filament_detect":false,
"filename":"ECC2_0.4_Pill+Pill+Organizer+-+7+Day+Unit+-+Morning+&+Night+Compartments_OrcaSlicer_CC2_Elegoo PLA _0.2_1h55m.gcode",
"print_duration":4403,"remaining_time_sec":2400,"state":"printing","total_duration":5275,"uuid":"1d545abf-472f-4319-ad80-23c8a98deaae"},
"tool_head":{"homed_axes":"xyz"},
"ztemperature_sensor":{"measured_max_temperature":0,"measured_min_temperature":0,"temperature":28}}})";

const std::string PRINT_UUID = "1d545abf-472f-4319-ad80-23c8a98deaae";
const std::string PRINT_FILE =
    "ECC2_0.4_Pill+Pill+Organizer+-+7+Day+Unit+-+Morning+&+Night+Compartments_OrcaSlicer_CC2_Elegoo PLA _0.2_1h55m.gcode";

// The end of a print: 6000 frames 63171-63174 with their arrival times
// (canvas_probe_192.168.100.10_1795369483597.json, 2026-11-22). The whole sequence takes 87 ms.
struct Frame
{
    const char* received;
    const char* text;
};
const std::vector<Frame> END_OF_PRINT = {
    {"2026-11-22T17:14:34.743Z", R"({"id":63171,"method":6000,"result":{"machine_status":{"sub_status":2077}}})"},
    {"2026-11-22T17:14:34.812Z",
     R"({"id":63172,"method":6000,"result":{"machine_status":{"progress":0},"print_status":{"current_layer":0,"filename":"","print_duration":0,"remaining_time_sec":0,"total_duration":0,"total_layer":0,"uuid":""}}})"},
    {"2026-11-22T17:14:34.814Z", R"({"id":63173,"method":6000,"result":{"machine_status":{"status":1,"sub_status":0}}})"},
    {"2026-11-22T17:14:34.830Z",
     R"({"id":63174,"method":6000,"result":{"fans":{"box_fan":{"speed":0.0},"controller_fan":{"speed":0.0}},"machine_status":{"progress":100},"print_status":{"current_layer":45,"print_duration":6930,"state":"complete","total_duration":7814},"tool_head":{"homed_axes":""}}})"},
};

json result_of(const char* frame) { return json::parse(frame).at("result"); }

void apply_frame(ElegooCC2Status& status, const char* frame)
{
    const json j = json::parse(frame);
    status.apply_delta(j.at("id").get<int>(), j.at("result"));
}

json machine_status(int status, int sub_status) { return {{"machine_status", {{"status", status}, {"sub_status", sub_status}}}}; }

json exceptions(std::vector<int> codes) { return {{"machine_status", {{"exception_status", codes}}}}; }

json job_status(int status, int sub_status, const std::string& uuid)
{ return {{"machine_status", {{"status", status}, {"sub_status", sub_status}}}, {"print_status", {{"uuid", uuid}}}}; }

std::uint32_t fan_gear(const ElegooCC2Status& status) { return status.push_status().at("print").at("fan_gear").get<std::uint32_t>(); }

// Bambu push_status puts the stages in "stg" and the current one in "stg_cur".
std::vector<int> stages(const json& print) { return print.at("stg").get<std::vector<int>>(); }

// The CANVAS of the prints recorded on 2026-11-29 (canvas_probe_192.168.100.10_1795959429646.json, 2005 at 13:22:20):
// four ELEGOO PLA trays; tray_list status 2 marks the tray in the toolhead, -1 none.
json canvas_info(int active_tray)
{
    const char* const colors[] = {"#000000", "#F72221", "#FFFFFF", "#09C299"};
    const char* const names[]  = {"RAPID PLA+", "PLA PRO", "PLA", "PLA"};
    json trays                 = json::array();
    for (int tray = 0; tray < 4; ++tray)
        trays.push_back({{"brand", "ELEGOO"}, {"filament_color", colors[tray]}, {"filament_name", names[tray]}, {"filament_type", "PLA"},
                         {"max_nozzle_temp", 230}, {"min_nozzle_temp", 190}, {"status", tray == active_tray ? 2 : 1}, {"tray_id", tray}});
    return {{"active_canvas_id", 0},
            {"active_tray_id", active_tray},
            {"auto_refill", false},
            {"canvas_list", json::array({{{"canvas_id", 0}, {"connected", 1}, {"tray_list", trays}}})}};
}

// A recorded delta at its arrival time, in seconds from the first frame of its sequence.
struct TimedDelta
{
    double at;
    json result;
};

// The stage pushed at a time on the test clock (at()): a filament change window shows until it closes or its time
// runs out. "stg" lists the same stage, and is empty without one: MachineObject clears the stage it shows only from an
// empty "stg".
int stage_of(const ElegooCC2Status& status, ElegooCC2Status::Clock::time_point now)
{
    const json print = status.push_status(now).at("print");
    const int stage  = print.contains("stg_cur") ? print.at("stg_cur").get<int>() : -1;
    CHECK(stages(print) == (stage >= 0 ? std::vector<int>{stage} : std::vector<int>{}));
    return stage;
}

json delta_tray(int tray) { return {{"canvas_info", {{"active_tray_id", tray}, {"canvas_list", canvas_info(tray).at("canvas_list")}}}}; }
json delta_sub(int sub_status) { return {{"machine_status", {{"sub_status", sub_status}}}}; }
json delta_detected(int detected) { return {{"extruder", {{"filament_detected", detected}}}}; }

// Colour changes from tray 2 to tray 0 during a print, as the CC2 reported them: the frames that carry the tray, the
// sub status, the nozzle target or the filament sensor (the others carry positions, temperatures and counters only).
// Print 1: canvas_probe_192.168.100.10_1795960329832.json, ids 22077-22119 from 13:40:58.196Z.
// Print 2: canvas_probe_192.168.100.10_1795981140179.json, ids 2399-2446 from 19:26:24.025Z.
// In both the change ends after the second nozzle wait: the first (1045/1066 within a second) is already at
// temperature, the second waits 14-16 s for the new filament's temperature.
struct ColourChange
{
    const char* name;
    std::vector<TimedDelta> frames;
    std::size_t first_wait_end; // index of the 2075 after the first wait's 1066
};

std::vector<ColourChange> colour_changes()
{
    return {
        {"print 1, 13:40:58",
         {{0.000, delta_tray(-1)},       {0.000, delta_detected(0)},       {4.993, delta_detected(1)},  {5.995, delta_tray(0)},
          {15.987, delta_sub(1045)},     {15.994, delta_sub(2075)},        {16.990, delta_sub(1066)},   {16.991, delta_sub(2075)},
          {20.036, delta_sub(1045)},     {20.995, delta_sub(2075)},        {20.998, {{"extruder", {{"target", 220}}}}},
          {34.042, delta_sub(1066)},     {34.998, delta_sub(2075)}},
         7},
        {"print 2, 19:26:24",
         {{0.000, delta_tray(-1)},       {0.000, delta_detected(0)},       {15.001, delta_detected(1)}, {16.002, delta_tray(0)},
          {20.552, delta_sub(1045)},     {20.558, delta_sub(1066)},        {20.995, delta_sub(2075)},   {24.606, delta_sub(1045)},
          {24.996, delta_sub(2075)},     {25.007, {{"extruder", {{"target", 220}}}}},
          {40.615, delta_sub(1066)},     {41.003, delta_sub(2075)}},
         6},
    };
}

ElegooCC2Status::Clock::time_point at(double seconds)
{
    return ElegooCC2Status::Clock::time_point{} + std::chrono::hours(1) +
           std::chrono::duration_cast<ElegooCC2Status::Clock::duration>(std::chrono::duration<double>(seconds));
}

// A print on tray 2, as at connect: the full status and the CANVAS read.
ElegooCC2Status printing_on_tray_2()
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002), at(-10));
    status.apply_canvas(canvas_info(2), status.run_serial(), at(-10));
    return status;
}

} // namespace

TEST_CASE("A status carries the sequence id Bambu printers give a status push", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    // A string, as MachineObject reads it; never one of the numbers its own commands wait for.
    CHECK(status.push_status().at("print").at("sequence_id") == "0");
}

TEST_CASE("A full status renders idle with no job fields", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));

    const json print = status.push_status().at("print");
    CHECK(print.at("command") == "push_status");
    CHECK(print.at("msg") == 0);
    CHECK(print.at("gcode_state") == "IDLE");
    CHECK(print.at("mc_print_stage") == 0);
    CHECK(print.at("job_id") == "");
    CHECK_FALSE(print.contains("total_layer_num"));
    CHECK(print.at("subtask_name") == "");
    CHECK(stages(print).empty());
    CHECK(status.job_uuid().empty());
    CHECK(status.raw_status() == 1);
}

TEST_CASE("Deltas merge nested objects and replace arrays", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002)); // fan 255, aux_fan 0, box_fan 25.5

    status.apply_delta(1, {{"fans", {{"aux_fan", {{"speed", 10}}}}}});
    const std::uint32_t fan_gear = status.push_status().at("print").at("fan_gear").get<std::uint32_t>();
    CHECK((fan_gear & 0xFF) == 255);       // fans.fan kept
    CHECK(((fan_gear >> 8) & 0xFF) == 10); // fans.aux_fan merged

    status.apply_delta(2, machine_status(2, 2502));
    status.apply_delta(3, exceptions({1202}));
    CHECK(status.push_status().at("print").at("stg_cur") == 6);
    status.apply_delta(4, exceptions({}));
    // An empty exception_status replaces [1202]: the pause has no known cause again.
    CHECK(status.push_status().at("print").at("stg_cur") == ORCA_STAGE_PAUSED);
}

TEST_CASE("A gap or a reset in the delta counter asks for a full status", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    const json delta = {{"extruder", {{"temperature", 30}}}};

    CHECK(status.apply_delta(5, delta) == Delta::Applied);
    CHECK(status.apply_delta(6, delta) == Delta::Applied);
    CHECK(status.apply_delta(8, delta) == Delta::Gap);
    CHECK(status.apply_delta(8, delta) == Delta::Reset); // a duplicate
    CHECK(status.apply_delta(3, delta) == Delta::Reset); // the counter went back: the printer restarted
    CHECK(status.apply_delta(4, delta) == Delta::Applied);
}

TEST_CASE("A printing status reports progress, layers and stage", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));

    json print = status.push_status().at("print");
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(print.at("gcode_state") == "RUNNING");
    CHECK(print.at("mc_print_stage") == 1);
    CHECK(print.at("mc_percent") == 64);
    CHECK(print.at("mc_remaining_time") == 40); // 2400 s
    CHECK(print.at("layer_num") == 21);
    CHECK(print.at("subtask_name") == PRINT_FILE);
    CHECK(print.at("gcode_file") == PRINT_FILE);
    CHECK(print.at("job_id") == PRINT_UUID);
    CHECK(print.at("print_error") == 0);
    CHECK(print.at("mc_print_error_code") == 0);
    CHECK(stages(print) == std::vector<int>{0}); // 2075 Printing
    CHECK(print.at("stg_cur") == 0);
    CHECK_FALSE(print.contains("total_layer_num")); // not in 1002 during a print

    status.set_total_layers("another-job", 99);
    CHECK_FALSE(status.push_status().at("print").contains("total_layer_num"));

    status.set_total_layers(PRINT_UUID, 45);
    CHECK(status.push_status().at("print").at("total_layer_num") == 45);

    // A remaining time that is not a whole minute rounds up.
    status.apply_delta(1, {{"print_status", {{"remaining_time_sec", 61}}}});
    CHECK(status.push_status().at("print").at("mc_remaining_time") == 2);
}

TEST_CASE("A printing status reports temperatures, fans, light and speed", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));

    const json print = status.push_status().at("print");
    CHECK(print.at("nozzle_temper") == 209);
    CHECK(print.at("nozzle_target_temper") == 210);
    CHECK(print.at("bed_temper") == 34);
    CHECK(print.at("bed_target_temper") == 30);
    CHECK(print.at("chamber_temper") == 28);
    CHECK(print.at("support_chamber_temp_display") == true);
    // Bytes: 0 part fan (255), 1 aux fan (0), 2 box fan (25.5 rounds to 26).
    CHECK(print.at("fan_gear").get<std::uint32_t>() == (255u | (0u << 8) | (26u << 16)));
    CHECK(print.at("orca_fan_speeds_read") == json::array({255, 0, 26}));
    CHECK(print.at("lights_report") == json::parse(R"([{"node":"chamber_light","mode":"on"}])"));
    CHECK(print.at("spd_lvl") == 2); // speed_mode 1
    CHECK(print.at("support_send_to_sd") == true);
    CHECK(print.at("support_timelapse") == true);
    CHECK(print.at("support_bed_leveling") == 1);
    CHECK_FALSE(print.contains("support_ota_sn_display"));

    status.apply_delta(1, {{"led", {{"status", 0}}}, {"fans", {{"fan", {{"speed", 300}}}}}});
    const json next = status.push_status().at("print");
    CHECK(next.at("lights_report").at(0).at("mode") == "off");
    CHECK((next.at("fan_gear").get<std::uint32_t>() & 0xFF) == 255); // clamped
}

TEST_CASE("A CC2 status announces its auxiliary and chamber fans", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));

    const json print = status.push_status().at("print");
    CHECK(print.at("support_aux_fan") == true);
    CHECK(print.at("support_chamber_fan") == true);

    // The Device tab's fan popup makes one card per part DevFan lists: part, auxiliary and chamber fan.
    DevFan fan(nullptr);
    fan.ParseV1_0(print);
    fan.ParseV2_0(print);
    fan.converse_to_duct(true, fan.GetSupportAuxFanData(), fan.GetSupportChamberFan());
    std::vector<int> cards;
    for (const AirParts& part : fan.GetAirDuctData().parts)
        cards.push_back(part.id);
    CHECK(cards == std::vector<int>{int(AIR_FUN::FAN_COOLING_0_AIRDOOR), int(AIR_FUN::FAN_REMOTE_COOLING_0_IDX),
                                    int(AIR_FUN::FAN_CHAMBER_0_IDX)});
    CHECK(fan.GetCoolingFanSpeed() == 255);
    CHECK(fan.GetBigFan1Speed() == 0);
    CHECK(fan.GetBigFan2Speed() == 26);
}

TEST_CASE("Data the printer did not report is left out", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full({{"machine_status", {{"status", 1}, {"sub_status", 0}}}});

    const json print = status.push_status().at("print");
    for (const char* key : {"nozzle_temper", "bed_temper", "chamber_temper", "fan_gear", "lights_report",
                            "mc_percent", "layer_num", "ams"}) {
        CAPTURE(key);
        CHECK_FALSE(print.contains(key));
    }
    // Said explicitly, so a status without the chamber withdraws a display an earlier connection turned on.
    CHECK(print.at("support_chamber_temp_display") == false);
    // Said explicitly too, so the fan cards tell no reading from a stopped fan.
    CHECK(print.at("orca_fan_speeds_read") == json::array({nullptr, nullptr, nullptr}));
}

TEST_CASE("The built-in storage is always reported present", "[ElegooCC2Status]")
{
    // The CC2 stores uploads in built-in storage, so it is always there; reporting it missing would read as
    // "no SD card", which blocks Print and Send. How full it is matters only to the check before an upload.
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));

    const json print = status.push_status().at("print");
    CHECK(print.at("sdcard") == true);
    CHECK(print.at("home_flag") == (1 << 8)); // HAS_SDCARD_NORMAL in bits 8-9, every other bit 0
}

TEST_CASE("The active slot follows active_tray_id in status deltas", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    CHECK_FALSE(status.push_status().at("print").contains("ams")); // no CANVAS info yet

    status.apply_canvas(canvas_info(2), status.run_serial());
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "2");
    // The tray leaves the toolhead, then another one arrives; each delta carries the tray alone or with the list.
    status.apply_delta(1, {{"canvas_info", {{"active_tray_id", -1}}}});
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "255");
    status.apply_delta(2, {{"canvas_info", canvas_info(0)}});
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "0");
    // A tray beyond the CANVAS is not reported.
    status.apply_delta(3, {{"canvas_info", {{"active_tray_id", 4}}}});
    CHECK_FALSE(status.push_status().at("print").contains("ams"));
}

TEST_CASE("The toolhead filament sensor is reported as the extruder switch", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002)); // filament_detected 1
    CHECK(status.push_status().at("print").at("hw_switch_state") == 1);
    status.apply_delta(1, {{"extruder", {{"filament_detected", 0}}}});
    CHECK(status.push_status().at("print").at("hw_switch_state") == 0);
    status.apply_delta(2, {{"extruder", {{"filament_detected", "1"}}}});
    CHECK_FALSE(status.push_status().at("print").contains("hw_switch_state"));
}

TEST_CASE("A full status keeps the CANVAS info it does not carry", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_canvas(canvas_info(2), status.run_serial());
    status.apply_full(result_of(PRINT_1002));
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "2");
    CHECK(status.canvas_result().at("canvas_info").at("active_canvas_id") == 0);

    // A failed read withdraws the list; the run keeps showing its last tray until its own read answers.
    status.apply_canvas(nullptr, status.run_serial());
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "2");
    CHECK(status.canvas_result().is_null());
}

TEST_CASE("CANVAS info without a list gives no slots", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_canvas(nullptr, status.run_serial()); // a failed read
    status.apply_delta(1, {{"canvas_info", {{"active_tray_id", 2}}}});
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "2");
    CHECK(status.canvas_result().is_null());
    status.apply_delta(2, {{"canvas_info", {{"canvas_list", canvas_info(2).at("canvas_list")}}}});
    CHECK(status.canvas_result().at("canvas_info").at("active_tray_id") == 2);
}

TEST_CASE("The CANVAS info merges a delta's list into the last CANVAS read", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    CHECK(status.canvas_result().is_null());
    status.apply_canvas(canvas_info(2), status.run_serial());
    status.apply_delta(1, {{"canvas_info", {{"active_tray_id", -1}, {"canvas_list", canvas_info(-1).at("canvas_list")}}}});

    const json result = status.canvas_result();
    CHECK(result.at("error_code") == 0);
    const json& info = result.at("canvas_info");
    CHECK(info.at("active_tray_id") == -1);
    CHECK(info.at("active_canvas_id") == 0); // from the read: a delta does not carry it
    CHECK(info.at("auto_refill") == false);
    CHECK(info.at("canvas_list") == canvas_info(-1).at("canvas_list"));
}

TEST_CASE("Pause, stop and error states win over a running status", "[ElegooCC2Status]")
{
    const auto [status_code, sub_status, expected] = GENERATE(table<int, int, GcodeState>({
        {2, 2501, GcodeState::Pause},
        {2, 2502, GcodeState::Pause},
        {2, 2505, GcodeState::Pause},
        {15, 0, GcodeState::Pause},
        {2, 2503, GcodeState::Failed},
        {2, 2504, GcodeState::Failed},
        {14, 0, GcodeState::Failed},
        {2, 2077, GcodeState::Finish},
        {2, 2401, GcodeState::Running},
        {2, 1405, GcodeState::Running},
    }));
    CAPTURE(status_code, sub_status);

    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(status_code, sub_status));
    CHECK(status.gcode_state() == expected);
}

TEST_CASE("The end of a print stays finished until the next job", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.set_total_layers(PRINT_UUID, 45);

    for (const Frame& frame : END_OF_PRINT) {
        CAPTURE(frame.received, frame.text);
        apply_frame(status, frame.text);
        const json print = status.push_status().at("print");
        CHECK(status.gcode_state() == GcodeState::Finish);
        CHECK(print.at("gcode_state") == "FINISH");
        CHECK(print.at("mc_print_stage") == 3);
        CHECK(print.at("subtask_name") == PRINT_FILE);
        CHECK(print.at("total_layer_num") == 45);
        CHECK(stages(print).empty());
    }
    CHECK(status.push_status().at("print").at("mc_percent") == 100);
    CHECK(status.start_allowed());

    // The next job starts.
    status.apply_delta(63175, {{"machine_status", {{"status", 2}, {"sub_status", 1405}}},
                               {"print_status", {{"state", "printing"}, {"uuid", "next-job"}, {"filename", "next.gcode"}}}});
    CHECK(status.gcode_state() == GcodeState::Running);
    const json next = status.push_status().at("print");
    CHECK(next.at("subtask_name") == "next.gcode");
    CHECK_FALSE(next.contains("total_layer_num"));
    CHECK(stages(next) == std::vector<int>{2}); // 1405 Heatbed preheating

    status.clear();
    CHECK(status.gcode_state() == GcodeState::Idle);
    CHECK(status.raw_status() == -1);
}

TEST_CASE("A disconnect forgets a finished print", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    for (const Frame& frame : END_OF_PRINT)
        apply_frame(status, frame.text);
    REQUIRE(status.gcode_state() == GcodeState::Finish);

    status.clear();
    // The printer, still idle after the print but no longer saying "complete", reads as idle.
    status.apply_full(result_of(IDLE_1002));
    CHECK(status.gcode_state() == GcodeState::Idle);
    CHECK(status.push_status().at("print").at("subtask_name") == "");
}

TEST_CASE("FileSending, initialization and video composing read as idle and do not allow a start", "[ElegooCC2Status]")
{
    const int status_code = GENERATE(0, 11, 12);
    CAPTURE(status_code);

    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, machine_status(status_code, 0));
    CHECK(status.gcode_state() == GcodeState::Idle);
    CHECK_FALSE(status.start_allowed());
}

TEST_CASE("Only an idle printer without a job, a finished or a stopped print allows a start", "[ElegooCC2Status]")
{
    const auto [status_code, sub_status, uuid, allowed] = GENERATE(table<int, int, std::string, bool>({
        {1, 0, "", true},        // idle
        {1, 2077, "", true},     // print complete
        {1, 2504, "", true},     // print stopped
        {1, 2501, "", false},    // pausing
        {1, 2503, "", false},    // stopping
        {1, 0, "job", false},    // a job is still active
        {1, 1405, "", false},    // a preparation phase
        {14, 2504, "", false},   // emergency stop
        {11, 2077, "", false},   // FileSending
        {2, 2077, "job", false}, // still printing status
    }));
    CAPTURE(status_code, sub_status, uuid);

    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, job_status(status_code, sub_status, uuid));
    CHECK(status.start_allowed() == allowed);
}

TEST_CASE("A completed sub status left over under another status does not allow a start", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2077));
    status.apply_delta(2, {{"machine_status", {{"status", 11}}}}); // FileSending, sub_status still 2077
    CHECK_FALSE(status.start_allowed());
}

TEST_CASE("A preparation phase of a job reads as running outside status 2", "[ElegooCC2Status]")
{
    const auto [sub_status, stage] = GENERATE(table<int, int>({
        {1405, 2},  // Heatbed preheating
        {1045, 7},  // Heating nozzle
        {2801, 13}, // Homing toolhead
        {2901, 1},  // Auto bed leveling
        {1150, 24}, // Filament loading
        {1166, 22}, // Filament unloading
    }));
    CAPTURE(sub_status);

    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, job_status(1, sub_status, "job"));
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(status.push_status().at("print").at("stg_cur") == stage);
}

TEST_CASE("A filament change or resume without a job does not read as running", "[ElegooCC2Status]")
{
    const int sub_status = GENERATE(1150, 1166, 2401);
    CAPTURE(sub_status);

    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, job_status(1, sub_status, ""));
    CHECK(status.gcode_state() == GcodeState::Idle);
}

TEST_CASE("A new job whose uuid comes before its status does not stay finished", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    for (const Frame& frame : END_OF_PRINT)
        apply_frame(status, frame.text);
    REQUIRE(status.gcode_state() == GcodeState::Finish);

    // The finished print's state "complete" stays in the merged status until the new job reports "printing".
    status.apply_delta(63175, {{"print_status", {{"uuid", "next-job"}, {"filename", "next.gcode"}}}});
    CHECK(status.gcode_state() != GcodeState::Finish);
    status.apply_delta(63176, {{"extruder", {{"temperature", 30}}}});
    CHECK(status.gcode_state() != GcodeState::Finish);

    status.apply_delta(63177, {{"machine_status", {{"status", 2}, {"sub_status", 1405}}}, {"print_status", {{"state", "printing"}}}});
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(stages(status.push_status().at("print")) == std::vector<int>{2}); // Heatbed preheating
}

TEST_CASE("A running frame releases a finished print", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2077));
    REQUIRE(status.gcode_state() == GcodeState::Finish);

    status.apply_delta(2, machine_status(2, 2075));
    CHECK(status.gcode_state() == GcodeState::Running);
}

TEST_CASE("A preparation phase after a completed print does not allow a start", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, job_status(1, 2077, ""));
    REQUIRE(status.start_allowed());

    status.apply_delta(2, {{"machine_status", {{"sub_status", 1405}}}});
    CHECK_FALSE(status.start_allowed());
}

TEST_CASE("A bare uuid of a new job does not inherit the finished state", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2077));
    REQUIRE(status.gcode_state() == GcodeState::Finish);

    // The 2077 of the job that ended stays in the merged status.
    status.apply_delta(2, {{"print_status", {{"uuid", "job-b"}}}});
    CHECK(status.gcode_state() != GcodeState::Finish);
    status.apply_delta(3, {{"extruder", {{"temperature", 200}}}});
    CHECK(status.gcode_state() != GcodeState::Finish);
}

TEST_CASE("A fresh complete for the current job finishes it", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, {{"machine_status", {{"status", 1}, {"sub_status", 0}}}, {"print_status", {{"state", "complete"}}}});
    CHECK(status.gcode_state() == GcodeState::Finish);

    status.apply_delta(2, {{"print_status", {{"state", ""}}}});
    CHECK(status.gcode_state() == GcodeState::Finish);
}

TEST_CASE("A new job that ends before its name is read has no name", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.set_total_layers(PRINT_UUID, 45);
    status.apply_delta(1, machine_status(2, 2077));

    // The printer's filename is still the finished job's when the next job's uuid arrives.
    status.apply_delta(2, {{"print_status", {{"uuid", "job-b"}}}});
    status.apply_delta(3, {{"machine_status", {{"sub_status", 2077}}}, {"print_status", {{"filename", ""}}}});

    const json print = status.push_status().at("print");
    REQUIRE(print.at("gcode_state") == "FINISH");
    CHECK(print.at("subtask_name") == "");
    CHECK_FALSE(print.contains("total_layer_num"));
}

TEST_CASE("The job file name is the one reported for the current job only", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, {{"print_status", {{"filename", "last.gcode"}}}});
    CHECK(status.job_filename().empty()); // no job

    status.apply_full(result_of(PRINT_1002));
    REQUIRE(status.job_uuid() == PRINT_UUID);
    CHECK_FALSE(status.job_filename().empty());

    // A new job whose name has not arrived yet: the merged status still holds the previous job's name.
    status.apply_delta(2, {{"print_status", {{"uuid", "job-b"}}}});
    CHECK(status.job_filename().empty());
    status.apply_delta(3, {{"print_status", {{"filename", "b.gcode"}}}});
    CHECK(status.job_filename() == "b.gcode");
}

TEST_CASE("A start counts as begun only for a new job reported with the file's own name", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(job_status(2, 2075, "job-a"));
    status.apply_delta(1, {{"print_status", {{"filename", "cube.gcode"}}}});
    REQUIRE(status.gcode_state() == GcodeState::Running);
    CHECK_FALSE(status.started_after("job-a", "cube.gcode")); // the job that was there before the start
    CHECK(status.started_after("", "cube.gcode"));
    CHECK_FALSE(status.started_after("", "other.gcode"));

    // A new job whose name has not arrived yet: the merged status still holds cube.gcode from job-a.
    status.apply_delta(2, {{"print_status", {{"uuid", "job-b"}}}});
    CHECK_FALSE(status.started_after("job-a", "cube.gcode"));
    status.apply_delta(3, {{"print_status", {{"filename", "cube.gcode"}}}});
    CHECK(status.started_after("job-a", "cube.gcode"));

    status.apply_delta(4, machine_status(1, 0));
    CHECK_FALSE(status.started_after("job-a", "cube.gcode")); // not running
}

TEST_CASE("A layer count of zero after a print does not erase its layers", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.set_total_layers(PRINT_UUID, 45);
    status.apply_delta(1, machine_status(2, 2077));

    status.set_total_layers(PRINT_UUID, 0);
    CHECK(status.push_status().at("print").at("total_layer_num") == 45);
}

TEST_CASE("A failure after a finished print shows none of its data", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.set_total_layers(PRINT_UUID, 45);
    for (const Frame& frame : END_OF_PRINT)
        apply_frame(status, frame.text);
    REQUIRE(status.gcode_state() == GcodeState::Finish);

    status.apply_delta(63175, {{"machine_status", {{"status", 14}}}}); // emergency stop
    const json print = status.push_status().at("print");
    REQUIRE(print.at("gcode_state") == "FAILED");
    CHECK(print.at("subtask_name") == "");
    CHECK_FALSE(print.contains("total_layer_num"));
}

TEST_CASE("A running status split over two frames releases a finished print", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, job_status(1, 2077, ""));
    REQUIRE(status.gcode_state() == GcodeState::Finish);

    // Status 2 while 2077 is still current is how the end sequence itself looks.
    status.apply_delta(2, {{"machine_status", {{"status", 2}}}});
    CHECK(status.gcode_state() == GcodeState::Finish);
    status.apply_delta(3, {{"machine_status", {{"sub_status", 2075}}}});
    CHECK(status.gcode_state() == GcodeState::Running);
}

TEST_CASE("A malformed status field does not release a finished print", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2077));
    REQUIRE(status.gcode_state() == GcodeState::Finish);

    status.apply_delta(2, {{"machine_status", {{"sub_status", "bad"}}}});
    CHECK(status.gcode_state() == GcodeState::Finish);
    status.apply_delta(3, {{"machine_status", {{"status", "x"}}}});
    CHECK(status.gcode_state() == GcodeState::Finish);
    status.apply_delta(4, machine_status(2, 2075));
    CHECK(status.gcode_state() == GcodeState::Running);
}

TEST_CASE("A finished print keeps the name and layers it ended with", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full({{"machine_status", {{"status", 2}, {"sub_status", 2075}}},
                       {"print_status", {{"uuid", "job-a"}, {"filename", "a.gcode"}, {"state", "printing"}}}});
    status.set_total_layers("job-a", 45);
    status.apply_delta(1, machine_status(2, 2077));
    REQUIRE(status.gcode_state() == GcodeState::Finish);

    status.set_total_layers("job-a", 46);
    CHECK(status.push_status().at("print").at("total_layer_num") == 45);

    status.apply_delta(2, {{"print_status", {{"filename", "b.gcode"}}}});
    const json print = status.push_status().at("print");
    CHECK(print.at("subtask_name") == "a.gcode");
    CHECK(print.at("gcode_file") == "a.gcode");
    CHECK(print.at("total_layer_num") == 45);
}

TEST_CASE("A delta out of order is not applied", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    REQUIRE(status.apply_delta(100, {{"extruder", {{"temperature", 210}}}}) == Delta::Applied);
    const json before = status.push_status();

    // A delayed frame from the end of the print.
    CHECK(status.apply_delta(99, machine_status(2, 2077)) == Delta::Reset);
    CHECK(status.push_status() == before);
    CHECK(status.apply_delta(150, {{"extruder", {{"temperature", 99}}}}) == Delta::Gap);
    CHECK(status.push_status() == before);

    // The full status the caller asks for next shows the print still running.
    status.apply_full(result_of(PRINT_1002));
    CHECK(status.gcode_state() == GcodeState::Running);
}

TEST_CASE("The delta counter wraps without overflow", "[ElegooCC2Status]")
{
    const int max = std::numeric_limits<int>::max();
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    CHECK(status.apply_delta(max, {}) == Delta::Applied);
    CHECK(status.apply_delta(0, {}) == Delta::Reset);
    CHECK(status.apply_delta(1, {}) == Delta::Applied);
}

TEST_CASE("A finished print keeps the name and layers it was printed with", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.set_total_layers(PRINT_UUID, 45);
    status.apply_delta(1, machine_status(2, 2077));
    status.apply_delta(2, {{"print_status", {{"filename", ""}}}}); // the name goes first, the uuid stays
    status.set_total_layers("another-job", 7);

    const json print = status.push_status().at("print");
    REQUIRE(print.at("gcode_state") == "FINISH");
    CHECK(print.at("subtask_name") == PRINT_FILE);
    CHECK(print.at("gcode_file") == PRINT_FILE);
    CHECK(print.at("total_layer_num") == 45);
}

TEST_CASE("A finished print whose name was never read has no name", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full({{"machine_status", {{"status", 1}, {"sub_status", 0}}},
                       {"print_status", {{"state", "complete"}, {"uuid", ""}, {"filename", ""}}}});

    const json print = status.push_status().at("print");
    REQUIRE(print.at("gcode_state") == "FINISH");
    CHECK(print.at("subtask_name") == "");
    CHECK(print.at("gcode_file") == "");
    CHECK_FALSE(print.contains("total_layer_num"));
}

TEST_CASE("A layer count of zero is not reported", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.set_total_layers(PRINT_UUID, 0);
    CHECK_FALSE(status.push_status().at("print").contains("total_layer_num"));
}

TEST_CASE("Fan speeds are reported once all three fans are known", "[ElegooCC2Status]")
{
    // fan_gear only whole, since a missing byte would read as a stopped fan; the Orca-only key carries each speed as
    // soon as it is read, for the CC2's fan cards. The controller fan has no card.
    ElegooCC2Status status;
    status.apply_full({{"fans", {{"aux_fan", {{"speed", 10}}}, {"controller_fan", {{"speed", 255}}}}}});
    CHECK_FALSE(status.push_status().at("print").contains("fan_gear"));
    CHECK(status.push_status().at("print").at("orca_fan_speeds_read") == json::array({nullptr, 10, nullptr}));

    status.apply_delta(1, {{"fans", {{"fan", {{"speed", 255}}}, {"box_fan", {{"speed", 0}}}}}});
    CHECK(fan_gear(status) == (255u | (10u << 8) | (0u << 16)));
    CHECK(status.push_status().at("print").at("orca_fan_speeds_read") == json::array({255, 10, 0}));
}

TEST_CASE("A fan speed beyond a byte is clamped and a non-number is not a reading", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));

    status.apply_delta(1, {{"fans", {{"fan", {{"speed", 1e20}}}, {"aux_fan", {{"speed", -1e20}}}}}});
    CHECK((fan_gear(status) & 0xFF) == 255);
    CHECK(((fan_gear(status) >> 8) & 0xFF) == 0);

    const json speed = GENERATE(json(std::numeric_limits<double>::quiet_NaN()), json(std::numeric_limits<double>::infinity()), json("fast"));
    CAPTURE(speed.dump());
    status.apply_delta(2, {{"fans", {{"fan", {{"speed", speed}}}}}});
    CHECK_FALSE(status.push_status().at("print").contains("fan_gear"));
    CHECK(status.push_status().at("print").at("orca_fan_speeds_read") == json::array({nullptr, 0, 26}));
}

TEST_CASE("A remaining time is whole minutes rounded up and never negative", "[ElegooCC2Status]")
{
    const auto [seconds, minutes] = GENERATE(table<json, json>({
        {json(61), json(2)},
        {json(60), json(1)},
        {json(0), json(0)},
        // MachineObject computes the seconds from the minutes as an int.
        {json(std::numeric_limits<int>::max()), json(std::numeric_limits<int>::max() / 60)},
        {json(-120), json()},
        {json(1e12), json()},
        {json(90.5), json()},
    }));
    CAPTURE(seconds.dump());

    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, {{"print_status", {{"remaining_time_sec", seconds}}}});
    const json print = status.push_status().at("print");
    if (minutes.is_null())
        CHECK_FALSE(print.contains("mc_remaining_time"));
    else
        CHECK(print.at("mc_remaining_time") == minutes);
}

TEST_CASE("A status number beyond the int range is not read as another status", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, {{"machine_status", {{"status", std::int64_t{4294967298}}}}}); // 2 in its low 32 bits
    CHECK(status.raw_status() == -1);
    CHECK(status.gcode_state() != GcodeState::Running);
}

TEST_CASE("Mistyped status fields do not throw", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    CHECK_NOTHROW(status.apply_full(
        {{"machine_status", {{"status", "2"}, {"sub_status", json::array({2501})}, {"exception_status", {{"code", 1202}}}}},
         {"print_status", {{"uuid", 7}, {"remaining_time_sec", "60"}}},
         {"fans", "on"}}));
    CHECK_NOTHROW(status.push_status());
    CHECK(status.raw_status() == -1);

    CHECK_NOTHROW(status.apply_delta(1, {{"machine_status", {{"status", 2}, {"sub_status", 2502}, {"exception_status", "1202"}}}}));
    json print;
    CHECK_NOTHROW(print = status.push_status().at("print"));
    CHECK(print.at("gcode_state") == "PAUSE");
    CHECK(print.at("stg_cur") == ORCA_STAGE_PAUSED); // a mistyped exception_status counts as no reason
}

TEST_CASE("A pause reason maps to the existing stage", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2502));

    status.apply_delta(2, exceptions({1202}));
    CHECK(status.push_status().at("print").at("stg_cur") == 6); // Paused (filament ran out)

    status.apply_delta(3, exceptions({9999}));
    CHECK(stages(status.push_status().at("print")) == std::vector<int>{ORCA_STAGE_PAUSED});

    status.apply_delta(4, exceptions({9999, 1210}));
    json print = status.push_status().at("print");
    CHECK(stages(print) == std::vector<int>{26}); // Pause (AMS offline)
    CHECK(print.at("stg_cur") == 26);

    // An interruption without a known reason is a pause, whatever the one before it was.
    status.apply_delta(5, machine_status(2, 2505));
    status.apply_delta(6, exceptions({}));
    CHECK(stages(status.push_status().at("print")) == std::vector<int>{ORCA_STAGE_PAUSED});
}

TEST_CASE("A running stage the map does not know keeps the previous one", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2901)); // Auto bed leveling
    status.apply_delta(2, machine_status(2, 2902)); // not in the map
    CHECK(status.push_status().at("print").at("stg_cur") == 1);
}

TEST_CASE("A colour change shows Changing filament until the nozzle is ready again", "[ElegooCC2Status]")
{
    const auto changes = colour_changes();
    const auto& change = changes.at(GENERATE(0, 1));
    CAPTURE(change.name);

    ElegooCC2Status status = printing_on_tray_2();
    REQUIRE(stage_of(status, at(0)) == 0); // Printing
    int id = 1;
    for (std::size_t i = 0; i < change.frames.size(); ++i) {
        CAPTURE(i);
        status.apply_delta(id++, change.frames[i].result, at(change.frames[i].at));
        CHECK(status.gcode_state() == GcodeState::Running);
        // Bambu stage 4 "Changing filament" until the 2075 after the second wait, which is the last frame; the
        // 2075 after the first wait, more than 5 s after the new tray, does not end it.
        CHECK(stage_of(status, at(change.frames[i].at)) == (i + 1 < change.frames.size() ? 4 : 0));
    }
    CHECK(change.first_wait_end < change.frames.size() - 1);
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "0");
}

TEST_CASE("The changing-filament window closes on pause and after 120 s", "[ElegooCC2Status]")
{
    SECTION("a pause wins and closes the window")
    {
        ElegooCC2Status status = printing_on_tray_2();
        status.apply_delta(1, delta_tray(-1), at(0));
        REQUIRE(stage_of(status, at(0)) == 4);
        status.apply_delta(2, {{"machine_status", {{"status", 2}, {"sub_status", 2501}}}}, at(3));
        CHECK(status.gcode_state() == GcodeState::Pause);
        CHECK(stage_of(status, at(3)) == ORCA_STAGE_PAUSED);
        // The resume does not reopen it.
        status.apply_delta(3, machine_status(2, 2075), at(30));
        CHECK(stage_of(status, at(30)) == 0);
        status.apply_delta(4, delta_tray(0), at(31));
        CHECK(stage_of(status, at(31)) == 0);
    }
    SECTION("a failure wins and closes the window")
    {
        ElegooCC2Status status = printing_on_tray_2();
        status.apply_delta(1, delta_tray(-1), at(0));
        status.apply_delta(2, machine_status(14, 0), at(3));
        CHECK(status.gcode_state() == GcodeState::Failed);
        CHECK(stage_of(status, at(3)) == -1);
        // The same job prints again within 120 s: the window did not outlive the failure.
        status.apply_delta(3, machine_status(2, 2075), at(10));
        REQUIRE(status.gcode_state() == GcodeState::Running);
        CHECK(stage_of(status, at(10)) == 0);
    }
    SECTION("a window that never sees the nozzle wait ends after 120 s")
    {
        ElegooCC2Status status = printing_on_tray_2();
        status.apply_delta(1, delta_tray(-1), at(0));
        status.apply_delta(2, delta_tray(0), at(6));
        status.apply_delta(3, delta_sub(2075), at(119.9));
        CHECK(stage_of(status, at(119.9)) == 4);
        status.apply_delta(4, {{"extruder", {{"temperature", 220}}}}, at(120));
        CHECK(stage_of(status, at(120)) == 0);
    }
    SECTION("the time runs out without another frame: the next heartbeat shows printing")
    {
        ElegooCC2Status status = printing_on_tray_2();
        status.apply_delta(1, delta_tray(-1), at(0));
        CHECK(stage_of(status, at(119.9)) == 4);
        CHECK(stage_of(status, at(120)) == 0);
    }
    SECTION("the end of the print closes the window")
    {
        ElegooCC2Status status = printing_on_tray_2();
        status.apply_delta(1, delta_tray(-1), at(0));
        status.apply_delta(2, delta_sub(2077), at(3));
        CHECK(status.gcode_state() == GcodeState::Finish);
        CHECK(stage_of(status, at(3)) == -1);
        // The same job prints again within 120 s: the window did not outlive the end.
        status.apply_delta(3, machine_status(2, 2075), at(10));
        REQUIRE(status.gcode_state() == GcodeState::Running);
        CHECK(stage_of(status, at(10)) == 0);
    }
    SECTION("a failed CANVAS read closes the window")
    {
        ElegooCC2Status status = printing_on_tray_2();
        status.apply_delta(1, delta_tray(-1), at(0));
        status.apply_canvas(nullptr, status.run_serial(), at(1));
        CHECK(stage_of(status, at(1)) == 0);
    }
}

TEST_CASE("Manual loading and unloading show their own stages during a filament change", "[ElegooCC2Status]")
{
    const int sub_status = GENERATE(1150, 1160, 1166);
    const int stage      = sub_status <= 1158 ? 24 : 22; // Filament loading, Filament unloading
    CAPTURE(sub_status);
    ElegooCC2Status status = printing_on_tray_2();
    SECTION("the manual step after the tray left")
    {
        status.apply_delta(1, delta_tray(-1), at(0));
        REQUIRE(stage_of(status, at(0)) == 4);
        status.apply_delta(2, delta_sub(sub_status), at(1));
        CHECK(stage_of(status, at(1)) == stage);
    }
    SECTION("the tray leaving in a delta of its own during the manual step")
    {
        status.apply_delta(1, delta_sub(sub_status), at(0));
        status.apply_delta(2, {{"canvas_info", {{"active_tray_id", -1}}}}, at(1));
        CHECK(stage_of(status, at(1)) == stage);
    }
    SECTION("a full status without a sub status during the manual step")
    {
        status.apply_delta(1, delta_sub(sub_status), at(0));
        json full = result_of(PRINT_1002);
        full["machine_status"].erase("sub_status");
        status.apply_full(full, at(1));
        CHECK(stage_of(status, at(1)) == stage);
        status.apply_delta(2, {{"canvas_info", {{"active_tray_id", -1}}}}, at(2));
        CHECK(stage_of(status, at(2)) == stage);
    }
}

TEST_CASE("A repeated end of a short nozzle wait does not end a filament change", "[ElegooCC2Status]")
{
    ElegooCC2Status status = printing_on_tray_2();
    status.apply_delta(1, delta_tray(-1), at(0));
    status.apply_delta(2, delta_tray(0), at(5));
    status.apply_delta(3, delta_sub(1045), at(10));
    status.apply_delta(4, delta_sub(1066), at(11)); // the short first wait
    status.apply_delta(5, delta_sub(2075), at(11.5));
    status.apply_delta(6, delta_sub(1066), at(20)); // repeated, with no wait before it
    status.apply_delta(7, delta_sub(2075), at(20.5));
    CHECK(stage_of(status, at(20.5)) == 4);
}

TEST_CASE("A full status read during a nozzle wait does not restart the wait", "[ElegooCC2Status]")
{
    ElegooCC2Status status = printing_on_tray_2();
    status.apply_delta(1, delta_tray(-1), at(0));
    status.apply_delta(2, delta_tray(0), at(5));
    status.apply_delta(3, delta_sub(1045), at(10));
    json waiting                                 = result_of(PRINT_1002);
    waiting["machine_status"]["sub_status"]      = 1045;
    status.apply_full(waiting, at(14));
    status.apply_delta(4, delta_sub(1066), at(16)); // 6 s after the wait began
    status.apply_delta(5, delta_sub(2075), at(16.5));
    CHECK(stage_of(status, at(16.5)) == 0);
}

TEST_CASE("A new job inherits neither the tray nor the printing state of the job before", "[ElegooCC2Status]")
{
    const bool one_frame = GENERATE(true, false);
    CAPTURE(one_frame);
    // The previous job printed on tray 2; the new one starts from the external spool.
    ElegooCC2Status status = printing_on_tray_2();
    int id                 = 1;
    if (one_frame) {
        status.apply_delta(id++,
                           {{"machine_status", {{"status", 2}}}, {"print_status", {{"uuid", "job2"}}}, {"canvas_info", {{"active_tray_id", -1}}}},
                           at(0));
    } else {
        status.apply_delta(id++, {{"print_status", {{"uuid", "job2"}}}}, at(0));
        CHECK(stage_of(status, at(0)) == 0); // no stage of its own yet: the sub status left from the job before
        status.apply_delta(id++, delta_tray(-1), at(0.5));
    }
    CHECK(stage_of(status, at(1)) == 0);
    // Its preparation shows: the 2075 left over from the job before does not count as printing.
    status.apply_delta(id++, delta_sub(1045), at(2));
    CHECK(stage_of(status, at(2)) == 7); // Heating nozzle
    status.apply_delta(id++, delta_sub(2075), at(10));
    CHECK(stage_of(status, at(10)) == 0);
    // Once it prints, a tray that arrives and leaves again is a CANVAS change.
    status.apply_delta(id++, delta_tray(1), at(30));
    status.apply_delta(id++, delta_tray(-1), at(60));
    CHECK(stage_of(status, at(60)) == 4);
}

TEST_CASE("A new job whose state comes before its uuid shows its preparation", "[ElegooCC2Status]")
{
    ElegooCC2Status status = printing_on_tray_2();
    status.apply_delta(1, delta_sub(2077), at(0));
    status.apply_delta(2, machine_status(1, 0), at(0.1));
    status.apply_delta(3, machine_status(2, 1045), at(10));
    CHECK(stage_of(status, at(10)) == 7); // Heating nozzle
    status.apply_delta(4, {{"print_status", {{"uuid", "job2"}}}}, at(10.1));
    CHECK(stage_of(status, at(10.1)) == 7);
}

TEST_CASE("A new job that prints before its uuid arrives keeps printing", "[ElegooCC2Status]")
{
    ElegooCC2Status status = printing_on_tray_2();
    status.apply_delta(1, delta_sub(2077), at(0));
    status.apply_delta(2, {{"print_status", {{"uuid", ""}}}}, at(0.07)); // the printer clears the job (END_OF_PRINT)
    status.apply_delta(3, machine_status(1, 0), at(0.1));
    // The next job: printing, then its uuid; its first nozzle pulse is not its preparation.
    status.apply_delta(4, machine_status(2, 2075), at(10));
    status.apply_delta(5, {{"print_status", {{"uuid", "job2"}}}}, at(10.1));
    status.apply_delta(6, delta_sub(1045), at(20));
    CHECK(stage_of(status, at(20)) == 0);
    // Its own colour change shows.
    status.apply_delta(7, delta_tray(1), at(30));
    status.apply_delta(8, delta_tray(-1), at(60));
    CHECK(stage_of(status, at(60)) == 4);
}

// Table rows B12, B13.
TEST_CASE("A print that is named late keeps its stage and its filament change", "[ElegooCC2Status]")
{
    ElegooCC2Status status = printing_on_tray_2();
    status.apply_delta(1, delta_sub(2077), at(0));
    status.apply_delta(2, {{"print_status", {{"uuid", ""}}}}, at(0.07));
    status.apply_delta(3, machine_status(1, 0), at(0.1));
    status.apply_delta(4, machine_status(2, 2075), at(10));
    SECTION("its stage")
    {
        status.apply_delta(5, delta_sub(1045), at(20));
        CHECK(stage_of(status, at(20)) == 0);
        status.apply_delta(6, {{"print_status", {{"uuid", "job2"}}}}, at(21));
        CHECK(stage_of(status, at(21)) == 0);
        // The name holds: another uuid is the next job, with a preparation of its own.
        status.apply_delta(7, job_status(2, 1045, "job3"), at(40));
        CHECK(stage_of(status, at(40)) == 7);
    }
    SECTION("its filament change")
    {
        status.apply_delta(5, delta_tray(2), at(20));
        status.apply_delta(6, delta_tray(-1), at(30));
        CHECK(stage_of(status, at(30)) == 4);
        status.apply_delta(7, {{"print_status", {{"uuid", "job2"}}}}, at(31));
        CHECK(stage_of(status, at(31)) == 4);
        // The name holds: the next job, from the external spool, does not inherit the change.
        status.apply_delta(8,
                           {{"machine_status", {{"status", 2}, {"sub_status", 2075}}},
                            {"print_status", {{"uuid", "job3"}}},
                            {"canvas_info", {{"active_tray_id", -1}}}},
                           at(40));
        CHECK(stage_of(status, at(40)) == 0);
    }
}

// Table rows A3, B1, B2, B18.
TEST_CASE("A tray reported between jobs is not the next job's", "[ElegooCC2Status]")
{
    const int source = GENERATE(0, 1, 2);
    CAPTURE(source); // 0 a CANVAS read at connect, 1 a delta while idle, 2 a delta during a filament unload
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002), at(0));
    int id = 1;
    if (source == 0) {
        status.apply_canvas(canvas_info(2), status.run_serial(), at(0));
    } else {
        if (source == 2)
            status.apply_delta(id++, {{"machine_status", {{"status", 4}}}}, at(1));
        status.apply_delta(id++, delta_tray(2), at(2));
        if (source == 2)
            status.apply_delta(id++, machine_status(1, 0), at(3));
    }
    // A print from the external spool starts with one frame.
    status.apply_delta(id++,
                       {{"machine_status", {{"status", 2}, {"sub_status", 2075}}},
                        {"print_status", {{"uuid", "job1"}}},
                        {"canvas_info", {{"active_tray_id", -1}}}},
                       at(10));
    CHECK(stage_of(status, at(10)) == 0);
}

// Table row B3.
TEST_CASE("A print from the external spool started after a CANVAS read at connect shows no colour change", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002), at(0));
    status.apply_canvas(canvas_info(2), status.run_serial(), at(0));
    status.apply_delta(1, job_status(2, 1045, "job1"), at(10));
    CHECK(stage_of(status, at(10)) == 7);
    status.apply_delta(2, delta_sub(2075), at(20));
    CHECK(stage_of(status, at(20)) == 0);
    status.apply_delta(3, delta_tray(-1), at(21));
    CHECK(stage_of(status, at(21)) == 0);
}

// Table rows B7, B8, B9.
TEST_CASE("A uuid announced while idle names the job that starts after it", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002), at(0));
    status.apply_delta(1, {{"print_status", {{"uuid", "job1"}}}}, at(1));
    status.apply_delta(2, {{"heater_bed", {{"temperature", 40}}}}, at(2));
    status.apply_delta(3, machine_status(2, 1045), at(10));
    CHECK(stage_of(status, at(10)) == 7);
    status.apply_delta(4, delta_sub(2075), at(20));
    status.apply_delta(5, delta_tray(2), at(21));
    CHECK(stage_of(status, at(21)) == 0);
    SECTION("the next job's first frame from the external spool")
    {
        status.apply_delta(6,
                           {{"machine_status", {{"status", 2}, {"sub_status", 2075}}},
                            {"print_status", {{"uuid", "job2"}}},
                            {"canvas_info", {{"active_tray_id", -1}}}},
                           at(30));
        CHECK(stage_of(status, at(30)) == 0);
    }
    SECTION("the next job's uuid, then its preparation")
    {
        status.apply_delta(6, {{"print_status", {{"uuid", "job2"}}}}, at(30));
        status.apply_delta(7, delta_sub(1045), at(31));
        CHECK(stage_of(status, at(31)) == 7);
    }
}

// Table row B15.
TEST_CASE("A job that leaves printing for a moment does not hand its tray to the next job", "[ElegooCC2Status]")
{
    const int pause = GENERATE(0, 1, 2);
    CAPTURE(pause); // 0 file transfer (11), 1 a filament load (3), 2 the end of the print (2077)
    ElegooCC2Status status  = printing_on_tray_2();
    const std::uint64_t run = status.run_serial();
    status.apply_delta(1, pause == 2 ? delta_sub(2077) : machine_status(pause == 0 ? 11 : 3, 0), at(0));
    status.apply_delta(2, machine_status(2, 2075), at(5));
    // Back to printing: a run of its own, which does not know its tray yet.
    CHECK(status.run_serial() == run + 1);
    CHECK(status.needs_job_tray());
    status.apply_delta(3, delta_tray(2), at(6));
    status.apply_delta(4,
                       {{"machine_status", {{"status", 2}, {"sub_status", 2075}}},
                        {"print_status", {{"uuid", "job2"}}},
                        {"canvas_info", {{"active_tray_id", -1}}}},
                       at(10));
    CHECK(stage_of(status, at(10)) == 0);
}

// Table row B16.
TEST_CASE("A new job after a paused one shows its preparation", "[ElegooCC2Status]")
{
    ElegooCC2Status status  = printing_on_tray_2();
    const std::uint64_t run = status.run_serial();
    status.apply_delta(1, machine_status(2, 2501), at(0));
    REQUIRE(stage_of(status, at(0)) == ORCA_STAGE_PAUSED);
    status.apply_delta(2, job_status(2, 1045, "job2"), at(10));
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(stage_of(status, at(10)) == 7);
    // job2 prints in a run of its own, without job1's tray: its tray leaving changes no colour.
    status.apply_delta(3, delta_sub(2075), at(20));
    CHECK(status.run_serial() == run + 1);
    CHECK(status.needs_job_tray());
    status.apply_delta(4, delta_tray(-1), at(21));
    CHECK(stage_of(status, at(21)) == 0);
}

// Table row D16 (decision 3).
TEST_CASE("A resumed print heats its nozzle again before it prints", "[ElegooCC2Status]")
{
    ElegooCC2Status status  = printing_on_tray_2();
    const std::uint64_t run = status.run_serial();
    status.apply_delta(1, machine_status(2, 2501), at(0));
    REQUIRE(stage_of(status, at(0)) == ORCA_STAGE_PAUSED);
    status.apply_delta(2, delta_sub(1045), at(10));
    CHECK(stage_of(status, at(10)) == 7); // Heating nozzle
    status.apply_delta(3, delta_sub(2075), at(20));
    CHECK(stage_of(status, at(20)) == 0);
    // Printing again, a nozzle wait is a pulse; the run, and the tray it knows, are the same.
    status.apply_delta(4, delta_sub(1045), at(30));
    CHECK(stage_of(status, at(30)) == 0);
    CHECK(status.run_serial() == run);
    CHECK_FALSE(status.needs_job_tray());
}

// Table rows F1, F2, F3.
TEST_CASE("A CANVAS read sent before the next job began gives that job no tray", "[ElegooCC2Status]")
{
    // jobA prints on tray 2 and reads the CANVAS; jobC begins before the answer comes.
    ElegooCC2Status status    = printing_on_tray_2();
    const std::uint64_t run_a = status.run_serial();
    json job_c                = job_status(2, 2075, "jobC");
    SECTION("an answer changes the slots, not the tray jobC still needs")
    {
        status.apply_delta(1, job_c, at(0));
        status.apply_canvas(canvas_info(2), run_a, at(1));
        CHECK(status.push_status(at(1)).at("print").at("ams").at("tray_now") == "2");
        CHECK(status.needs_job_tray());
        // jobC's own read says it prints from the external spool.
        REQUIRE(status.apply_job_canvas(canvas_info(-1), status.run_serial(), at(2)));
        status.apply_delta(2, delta_tray(-1), at(3));
        CHECK(stage_of(status, at(3)) == 0);
    }
    SECTION("an answer opens no filament change in jobC")
    {
        job_c["canvas_info"] = {{"active_tray_id", 2}};
        status.apply_delta(1, job_c, at(0));
        status.apply_canvas(canvas_info(-1), run_a, at(1));
        // The slots are the answer's.
        CHECK(status.canvas_result().at("canvas_info") == canvas_info(-1));
        CHECK(status.push_status(at(1)).at("print").at("ams").at("tray_now") == "255");
        CHECK(stage_of(status, at(1)) == 0);
        // jobC's own tray leaving is its colour change.
        status.apply_delta(2, delta_tray(-1), at(2));
        CHECK(stage_of(status, at(2)) == 4);
    }
    SECTION("a failed read forgets the slots, not jobC's tray")
    {
        job_c["canvas_info"] = {{"active_tray_id", 2}};
        status.apply_delta(1, job_c, at(0));
        status.apply_canvas(nullptr, run_a, at(1));
        CHECK(status.canvas_result().is_null());
        status.apply_delta(2, delta_tray(-1), at(2));
        CHECK(stage_of(status, at(2)) == 4);
    }
}

// Table row C2.
TEST_CASE("A CANVAS read after a gap in the same job shows the change the gap hid", "[ElegooCC2Status]")
{
    ElegooCC2Status status = printing_on_tray_2();
    status.apply_delta(1, delta_sub(2075), at(0));
    REQUIRE(status.apply_delta(3, delta_sub(2075), at(1)) == Delta::Gap);
    status.apply_full(result_of(PRINT_1002), at(2));
    status.apply_canvas(canvas_info(-1), status.run_serial(), at(2.5));
    CHECK(stage_of(status, at(2.5)) == 4);
}

// Table row C2, with a missed delta.
TEST_CASE("A missed delta that names the printing job again leaves its run and its filament change", "[ElegooCC2Status]")
{
    ElegooCC2Status status = printing_on_tray_2();
    status.apply_delta(1, delta_sub(2075), at(0));
    status.apply_delta(2, delta_tray(-1), at(1));
    REQUIRE(stage_of(status, at(1)) == 4);
    const auto run = status.run_serial();
    status.miss_delta({{"print_status", {{"uuid", PRINT_UUID}, {"current_layer", 5}}}});
    status.apply_full(result_of(PRINT_1002), at(2));
    CHECK(status.run_serial() == run);
    CHECK_FALSE(status.needs_job_tray());
    CHECK(stage_of(status, at(2)) == 4);
}

// Table rows C6, C7.
TEST_CASE("A full status without a sub status keeps a pause or a failure only for the same job", "[ElegooCC2Status]")
{
    const int sub_status = GENERATE(2501, 2503);
    CAPTURE(sub_status);
    ElegooCC2Status status = printing_on_tray_2();
    status.apply_delta(1, machine_status(2, sub_status), at(0));
    REQUIRE(status.apply_delta(3, delta_sub(sub_status), at(1)) == Delta::Gap);
    json full = result_of(PRINT_1002);
    full["machine_status"].erase("sub_status");
    SECTION("the same job")
    {
        status.apply_full(full, at(2));
        CHECK(status.gcode_state() == (sub_status == 2501 ? GcodeState::Pause : GcodeState::Failed));
        if (sub_status == 2501)
            CHECK(stage_of(status, at(2)) == ORCA_STAGE_PAUSED);
    }
    SECTION("another job")
    {
        full["print_status"]["uuid"] = "job2";
        status.apply_full(full, at(2));
        CHECK(status.gcode_state() == GcodeState::Running);
        CHECK(stage_of(status, at(2)) == -1);
    }
}

// Table row C7, with the new job named before the full status.
TEST_CASE("A job named by a delta takes no pause or failure of the job before from a full status without a sub status", "[ElegooCC2Status]")
{
    const int sub_status = GENERATE(2501, 2503);
    const bool missed    = GENERATE(true, false); // in a delta gap
    CAPTURE(sub_status, missed);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, sub_status));
    const json named_b = {{"print_status", {{"uuid", "job-b"}}}};
    if (missed)
        status.miss_delta(named_b);
    else
        status.apply_delta(2, named_b);
    const json full = {{"machine_status", {{"status", 2}}}, {"print_status", {{"uuid", "job-b"}}}};
    for (int i = 0; i < 2; ++i) {
        status.apply_full(full);
        CHECK(status.gcode_state() == GcodeState::Running);
        CHECK(status.job_confirmed());
    }
    // One that job-b reports is its own.
    status.apply_delta(missed ? 2 : 3, delta_sub(sub_status));
    status.apply_full(full);
    CHECK(status.gcode_state() == (sub_status == 2501 ? GcodeState::Pause : GcodeState::Failed));
}

TEST_CASE("A print that is named late keeps its pause through a full status without a sub status", "[ElegooCC2Status]")
{
    const bool kept = GENERATE(true, false); // whether the printer still names the job before until then
    CAPTURE(kept);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, kept ? machine_status(1, 0) : job_status(1, 0, ""));
    status.apply_delta(2, machine_status(2, 2075));
    status.apply_delta(3, delta_sub(2501));
    status.apply_delta(4, {{"print_status", {{"uuid", "job-b"}}}});
    status.apply_full({{"machine_status", {{"status", 2}}}, {"print_status", {{"uuid", "job-b"}}}});
    CHECK(status.gcode_state() == GcodeState::Pause);
    CHECK(status.job_confirmed());
}

TEST_CASE("A print that was named late and then interrupted does not hold up the next start", "[ElegooCC2Status]")
{
    const bool late = GENERATE(true, false);
    CAPTURE(late);
    ElegooCC2Status status;
    status.apply_full(job_status(1, 0, ""));
    if (late) {
        status.apply_delta(1, machine_status(2, 1045));
        status.apply_delta(2, {{"print_status", {{"uuid", "job-b"}}}});
    } else {
        status.apply_delta(1, {{"print_status", {{"uuid", "job-b"}}}});
        status.apply_delta(2, machine_status(2, 1045));
    }
    REQUIRE(status.job_confirmed());
    status.apply_delta(3, {{"machine_status", {{"status", 3}}}}); // a filament load from the panel
    CHECK_FALSE(status.start_allowed());
    status.apply_delta(4, machine_status(1, 0));
    CHECK(status.start_allowed());
}

// Table row D13.
TEST_CASE("Trays a job's preparation moves open no filament change", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002), at(0));
    status.apply_delta(1, job_status(2, 1045, "job1"), at(1));
    status.apply_delta(2, delta_tray(2), at(2));
    status.apply_delta(3, delta_tray(-1), at(3));
    CHECK(stage_of(status, at(3)) == 7);
    status.apply_delta(4, delta_tray(0), at(8));
    CHECK(stage_of(status, at(8)) == 7);
    // The tray it loaded is the one a colour change leaves.
    status.apply_delta(5, delta_sub(2075), at(20));
    status.apply_delta(6, delta_tray(-1), at(30));
    CHECK(stage_of(status, at(30)) == 4);
}

TEST_CASE("The first frame of a new job from the external spool shows no colour change", "[ElegooCC2Status]")
{
    // The job before printed on tray 2 and its end was never seen.
    ElegooCC2Status status = printing_on_tray_2();
    SECTION("one frame names the job, prints and empties the toolhead")
    {
        status.apply_delta(1,
                           {{"machine_status", {{"status", 2}, {"sub_status", 2075}}},
                            {"print_status", {{"uuid", "job2"}}},
                            {"canvas_info", {{"active_tray_id", -1}}}},
                           at(0));
        CHECK(stage_of(status, at(0)) == 0);
    }
    SECTION("a gap, then the full status of the new job and the CANVAS read")
    {
        status.apply_delta(1, delta_sub(2075), at(0));
        REQUIRE(status.apply_delta(3, delta_sub(2075), at(1)) == Delta::Gap);
        json full                        = result_of(PRINT_1002);
        full["print_status"]["uuid"]     = "job2";
        full["print_status"]["filename"] = "job2.gcode";
        status.apply_full(full, at(2));
        status.apply_canvas(canvas_info(-1), status.run_serial(), at(2.5));
        CHECK(stage_of(status, at(2.5)) == 0);
    }
}

TEST_CASE("A tray number beyond the CANVAS plays no part in a filament change", "[ElegooCC2Status]")
{
    SECTION("an unknown tray before the external spool opens no window")
    {
        ElegooCC2Status status;
        status.apply_full(result_of(PRINT_1002), at(-10));
        status.apply_canvas(canvas_info(-1), status.run_serial(), at(-10));
        status.apply_delta(1, {{"canvas_info", {{"active_tray_id", 4}}}}, at(0));
        status.apply_delta(2, delta_tray(-1), at(1));
        CHECK(stage_of(status, at(1)) == 0);
    }
    SECTION("an unknown tray does not hide the tray that leaves")
    {
        ElegooCC2Status status = printing_on_tray_2();
        status.apply_delta(1, {{"canvas_info", {{"active_tray_id", -2}}}}, at(0));
        status.apply_delta(2, delta_tray(-1), at(1));
        CHECK(stage_of(status, at(1)) == 4);
    }
}

TEST_CASE("A short nozzle heating pulse during printing does not change the stage", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    // Before the job prints, a nozzle wait is its preparation.
    status.apply_delta(1, job_status(2, 1045, "job"));
    CHECK(stage_of(status, at(0)) == 7); // Heating nozzle
    status.apply_delta(2, delta_sub(1066));
    CHECK(stage_of(status, at(0)) == 7);
    status.apply_delta(3, delta_sub(2075));
    CHECK(stage_of(status, at(0)) == 0);
    // Once it prints, 1045 and 1066 are sub-second pulses around a wait (print-observe-2: 7 pulses in print 2).
    status.apply_delta(4, delta_sub(1045));
    CHECK(stage_of(status, at(0)) == 0);
    status.apply_delta(5, delta_sub(1066));
    CHECK(stage_of(status, at(0)) == 0);
    // Manual loading and unloading still show.
    status.apply_delta(6, delta_sub(1150));
    CHECK(stage_of(status, at(0)) == 24);
    status.apply_delta(7, delta_sub(1166));
    CHECK(stage_of(status, at(0)) == 22);
    // The next job has its own preparation.
    status.apply_delta(8, job_status(2, 1045, "next job"));
    CHECK(stage_of(status, at(0)) == 7);
}

TEST_CASE("A print from the external spool never shows Changing filament", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002), at(0));
    status.apply_canvas(canvas_info(-1), status.run_serial(), at(0));
    status.apply_delta(1, delta_tray(-1), at(1));
    CHECK(stage_of(status, at(1)) == 0);
    status.apply_delta(2, delta_sub(1045), at(2));
    status.apply_delta(3, delta_sub(2075), at(3));
    status.apply_delta(4, delta_sub(1066), at(20));
    CHECK(stage_of(status, at(20)) == 0);
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "255");
    // A tray that arrives and leaves again is a CANVAS change.
    status.apply_delta(5, delta_tray(1), at(30));
    status.apply_delta(6, delta_tray(-1), at(90));
    CHECK(stage_of(status, at(90)) == 4);
}

// The CANVAS unplugged and plugged in again on a running printer (no-CANVAS check run 2, 2026-12-16, sniff lines 403, 545
// and 567): the printer keeps the trays and the active tray of an unplugged CANVAS in its CANVAS read.
const char* const PLUG_6000 = R"({"id":341157,"method":6000,"result":{"canvas_info":{"canvas_list":[{"canvas_id":0,"connected":1,"tray_list":[
{"brand":"ELEGOO","filament_code":"0x000A","filament_color":"#000000","filament_name":"RAPID PLA+","filament_type":"PLA","max_nozzle_temp":230,"min_nozzle_temp":190,"status":1,"tray_id":0},
{"brand":"ELEGOO","filament_code":"0x0002","filament_color":"#F72221","filament_name":"PLA PRO","filament_type":"PLA","max_nozzle_temp":230,"min_nozzle_temp":190,"status":2,"tray_id":1},
{"brand":"ELEGOO","filament_code":"0x0000","filament_color":"#FFFFFF","filament_name":"PLA","filament_type":"PLA","max_nozzle_temp":230,"min_nozzle_temp":190,"status":1,"tray_id":2},
{"brand":"ELEGOO","filament_code":"0x0000","filament_color":"#09C299","filament_name":"PLA","filament_type":"PLA","max_nozzle_temp":230,"min_nozzle_temp":190,"status":1,"tray_id":3}]}]},
"external_device":{"type":"0303"}}})";
const char* const UNPLUG_6000 =
    R"({"id":341209,"method":6000,"result":{"canvas_info":{"canvas_list":[{"canvas_id":0,"connected":0,"tray_list":[]}]},"external_device":{"type":"0"}}})";
const char* const UNPLUGGED_2005 = R"({"id":9,"method":2005,"result":{"canvas_info":{"active_canvas_id":0,"active_tray_id":1,"auto_refill":false,
"canvas_list":[{"canvas_id":0,"connected":0,"tray_list":[
{"brand":"ELEGOO","filament_code":"0x000A","filament_color":"#000000","filament_name":"RAPID PLA+","filament_type":"PLA","max_nozzle_temp":230,"min_nozzle_temp":190,"status":1,"tray_id":0},
{"brand":"ELEGOO","filament_code":"0x0002","filament_color":"#F72221","filament_name":"PLA PRO","filament_type":"PLA","max_nozzle_temp":230,"min_nozzle_temp":190,"status":2,"tray_id":1},
{"brand":"ELEGOO","filament_code":"0x0000","filament_color":"#FFFFFF","filament_name":"PLA","filament_type":"PLA","max_nozzle_temp":230,"min_nozzle_temp":190,"status":1,"tray_id":2},
{"brand":"ELEGOO","filament_code":"0x0000","filament_color":"#09C299","filament_name":"PLA","filament_type":"PLA","max_nozzle_temp":230,"min_nozzle_temp":190,"status":1,"tray_id":3}]}]},
"error_code":0}})";

std::string tray_now_of(const ElegooCC2Status& status) { return status.push_status().at("print").at("ams").at("tray_now"); }

// Table row G1.
TEST_CASE("An unplugged CANVAS puts no tray in the toolhead, whatever tray its read still names", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_canvas(result_of(UNPLUGGED_2005).at("canvas_info"), status.run_serial());
    CHECK(tray_now_of(status) == "255");
    // A full status keeps the CANVAS info, and so the tray stays out.
    status.apply_full(result_of(IDLE_1002));
    CHECK(tray_now_of(status) == "255");
}

// The agent publishes the session's external spool against this state: Ext shows it only without a CANVAS connected.
TEST_CASE("The merged CANVAS state reads as no CANVAS once it is unplugged and as one once it is plugged in again", "[ElegooCC2Status]")
{
    using Agent = ElegooCC2PrinterAgent;
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    // Before a CANVAS list the state is not known, which is not "no CANVAS".
    std::vector<Agent::CanvasUnit> units;
    CHECK(status.canvas_result().is_null());
    CHECK(Agent::parse_canvas_info(status.canvas_result(), units) != Agent::Error::NoCanvas);
    // A connection that begins with the CANVAS unplugged: the read still lists its trays.
    status.apply_canvas(result_of(UNPLUGGED_2005).at("canvas_info"), status.run_serial());
    CHECK(Agent::parse_canvas_info(status.canvas_result(), units) == Agent::Error::NoCanvas);
    status.apply_canvas(canvas_info(1), status.run_serial());
    CHECK(Agent::parse_canvas_info(status.canvas_result(), units) == Agent::Error::None);
    status.apply_delta(1, result_of(UNPLUG_6000));
    CHECK(Agent::parse_canvas_info(status.canvas_result(), units) == Agent::Error::NoCanvas);
    status.apply_delta(2, result_of(PLUG_6000));
    CHECK(Agent::parse_canvas_info(status.canvas_result(), units) == Agent::Error::None);
}

// Table rows G2 and G4.
TEST_CASE("Unplugging the CANVAS takes its tray out of the toolhead and plugging it in brings the printer's back", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_canvas(canvas_info(1), status.run_serial());
    REQUIRE(tray_now_of(status) == "1");
    status.apply_delta(1, result_of(UNPLUG_6000));
    CHECK(tray_now_of(status) == "255");
    // The next read of the CANVAS still names tray 1.
    status.apply_canvas(result_of(UNPLUGGED_2005).at("canvas_info"), status.run_serial());
    CHECK(tray_now_of(status) == "255");
    // Plugged in again: the delta carries the list alone, and the tray is the one the printer names.
    status.apply_delta(2, result_of(PLUG_6000));
    CHECK(tray_now_of(status) == "1");
}

// Table rows G2 and G4.
TEST_CASE("Unplugging the CANVAS during a print opens no filament change", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002), at(0));
    status.apply_canvas(canvas_info(1), status.run_serial(), at(0));
    status.apply_delta(1, delta_sub(2075), at(1));
    REQUIRE(stage_of(status, at(1)) == 0);
    const json unplug = result_of(UNPLUG_6000);
    status.apply_delta(2, unplug, at(2));
    CHECK(stage_of(status, at(2)) == 0);
    CHECK(tray_now_of(status) == "255");
    // A read that still names tray 1, then plugged in again with no tray reported: the tray the printer names is in the
    // toolhead, and its leaving is a filament change.
    status.apply_canvas(result_of(UNPLUGGED_2005).at("canvas_info"), status.run_serial(), at(3));
    CHECK(stage_of(status, at(3)) == 0);
    status.apply_delta(3, result_of(PLUG_6000), at(4));
    CHECK(stage_of(status, at(4)) == 0);
    status.apply_delta(4, delta_tray(-1), at(5));
    CHECK(stage_of(status, at(5)) == 4);
}

// Table row G6.
TEST_CASE("A CANVAS delta with the list alone gives a new print no tray from the print before", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002), at(0));
    status.apply_delta(1, job_status(2, 2075, "job1"), at(1));
    status.apply_delta(2, delta_tray(1), at(2));
    status.apply_delta(3, job_status(1, 0, ""), at(3));
    status.apply_delta(4, job_status(2, 2075, "job2"), at(4));
    // The list alone, of a CANVAS that stayed plugged in: nothing says which tray this print loaded.
    status.apply_delta(5, {{"canvas_info", {{"canvas_list", canvas_info(1).at("canvas_list")}}}}, at(5));
    status.apply_delta(6, delta_tray(-1), at(6));
    CHECK(stage_of(status, at(6)) == 0);
}

// Table row G5.
TEST_CASE("Unplugging the CANVAS during a filament change ends it", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002), at(0));
    status.apply_canvas(canvas_info(1), status.run_serial(), at(0));
    status.apply_delta(1, delta_sub(2075), at(1));
    status.apply_delta(2, delta_tray(-1), at(2));
    REQUIRE(stage_of(status, at(2)) == 4);
    status.apply_delta(3, result_of(UNPLUG_6000), at(3));
    CHECK(stage_of(status, at(3)) == 0);
}

// Table row G3.
TEST_CASE("A print from the external spool with the CANVAS unplugged takes no tray from the job's CANVAS read", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002), at(0));
    status.apply_canvas(result_of(UNPLUGGED_2005).at("canvas_info"), status.run_serial(), at(0));
    status.apply_delta(1, job_status(2, 2075, "job1"), at(1));
    REQUIRE(status.needs_job_tray());
    CHECK(status.apply_job_canvas(result_of(UNPLUGGED_2005).at("canvas_info"), status.run_serial(), at(2)));
    CHECK_FALSE(status.needs_job_tray());
    CHECK(tray_now_of(status) == "255");
    CHECK(stage_of(status, at(2)) == 0);
}

TEST_CASE("The version answer needs a firmware version", "[ElegooCC2Status]")
{
    const json info = ElegooCC2Status::version_info("02.01.01.13", "Centauri Carbon 2").at("info");
    CHECK(info.at("command") == "get_version");
    REQUIRE(info.at("module").size() == 1);
    CHECK(info.at("module").at(0).at("name") == "ota");
    CHECK(info.at("module").at(0).at("sw_ver") == "02.01.01.13");
    CHECK(info.at("module").at(0).at("product_name") == "Centauri Carbon 2");
    CHECK_FALSE(info.at("module").at(0).contains("sn"));

    CHECK_THROWS_AS(ElegooCC2Status::version_info("", "Centauri Carbon 2"), std::invalid_argument);
}

namespace {

// The full status at connect before the load and unload below (sniff.log of 2026-11-30, 1002 id 4): idle, no filament
// in the toolhead.
json idle_before_load()
{
    json result = result_of(IDLE_1002);
    result["gcode_move"]["x"] = 52.5;
    result["gcode_move"]["y"] = 264.0;
    return result;
}

// A filament load and an unload started from the printer's panel (diagnostics/filament-load-20261130/sniff.log,
// 2026-11-30 10:06-10:15): the 6000 deltas that carry the status, the sub status, the filament sensor or the CANVAS
// (the others carry temperatures, fans and positions). The recorded ids are in the comments; the tests number the
// deltas in order, since the frames left out would otherwise read as gaps. The CANVAS lists are the recorded trays
// without their filament codes.
struct RecordedDelta
{
    int id;
    json result;
    int stage; // stg_cur after it, -1 for none
};

std::vector<RecordedDelta> recorded_load()
{
    json loaded = delta_tray(1);
    loaded["gcode_move"] = {{"extruder", 25.0}, {"speed", 150}};
    return {
        {1724, {{"machine_status", {{"status", 3}}}}, 24},
        {1725, delta_sub(1150), 24},
        {1726, delta_sub(1151), 24},
        {1727, delta_sub(1045), 7}, // the nozzle heats to 140 °C
        {1750, delta_sub(1066), 24},
        {1751, delta_sub(1045), 7}, // then to 230 °C
        {1783, delta_sub(1066), 24},
        {1784, delta_sub(1152), 24},
        {1785, delta_sub(1153), 24},
        {1786, delta_sub(1154), 24},
        {1787, delta_sub(1155), 24},
        {1790, {{"extruder", {{"filament_detected", 1}, {"temperature", 232}}}}, 24},
        {1791, loaded, 24},
        {1795, delta_sub(1156), 24},
        {1808, delta_sub(1157), 24},
        {1809, machine_status(1, 0), -1},
    };
}

std::vector<RecordedDelta> recorded_unload()
{
    json unloaded = delta_tray(-1);
    unloaded["extruder"]   = {{"filament_detected", 0}, {"temperature", 250}};
    unloaded["gcode_move"] = {{"extruder", 15.0}, {"speed", 3000}};
    return {
        {1837, {{"machine_status", {{"status", 4}}}}, 22},
        {1838, delta_sub(1160), 22},
        {1839, delta_sub(1161), 22},
        {1840, delta_sub(1045), 7},
        {1862, delta_sub(1066), 22},
        {1863, delta_sub(1162), 22},
        {1864, delta_sub(1163), 22},
        {1875, delta_sub(1164), 22},
        {1877, unloaded, 22}, // tray 1 leaves the toolhead (status 2 -> 1) and the sensor reads no filament
        {1878, delta_sub(1165), 22},
        {1879, machine_status(1, 0), -1},
    };
}

// Replays deltas after the ones already applied, checking each against its expected stage.
void replay(ElegooCC2Status& status, int& next_id, const std::vector<RecordedDelta>& deltas)
{
    for (const RecordedDelta& delta : deltas) {
        CAPTURE(delta.id, delta.result.dump());
        REQUIRE(status.apply_delta(next_id++, delta.result) == Delta::Applied);
        const json print = status.push_status().at("print");
        const bool busy  = delta.stage >= 0;
        CHECK(print.at("gcode_state") == (busy ? "RUNNING" : "IDLE"));
        CHECK(stage_of(status, at(0)) == delta.stage);
        CHECK(status.start_allowed() == !busy);
        CHECK(print.at("orca_outside_print") == busy);
        if (busy) {
            // No job: no file name, no progress, time or layers.
            CHECK(print.at("subtask_name") == "");
            CHECK(print.at("gcode_file") == "");
            for (const char* key : {"mc_percent", "mc_remaining_time", "layer_num", "total_layer_num"}) {
                CAPTURE(key);
                CHECK_FALSE(print.contains(key));
            }
            CHECK(print.at("job_id") == "");
        }
    }
}

} // namespace

TEST_CASE("A filament load and an unload from the recording show the printer busy with the right stage", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(idle_before_load());
    status.apply_canvas(canvas_info(-1), status.run_serial());
    int next_id = 1;

    replay(status, next_id, recorded_load());
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "1");
    replay(status, next_id, recorded_unload());
}

TEST_CASE("After the recorded unload the CANVAS view shows no filament loaded", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(idle_before_load());
    status.apply_canvas(canvas_info(-1), status.run_serial());
    int next_id = 1;
    replay(status, next_id, recorded_load());
    const json loaded = status.canvas_result();
    REQUIRE(loaded.at("canvas_info").at("canvas_list").at(0).at("tray_list").at(1).at("status") == 2);
    replay(status, next_id, recorded_unload());

    const json print = status.push_status().at("print");
    CHECK(print.at("ams").at("tray_now") == "255");
    CHECK(print.at("hw_switch_state") == 0);
    const json unloaded = status.canvas_result();
    const json& trays   = unloaded.at("canvas_info").at("canvas_list").at(0).at("tray_list");
    REQUIRE(trays.size() == 4);
    CHECK(trays.at(1).at("status") == 1); // the tray that left the toolhead
    for (const json& tray : trays)
        CHECK(tray.at("status") == 1);
}

TEST_CASE("Bed leveling outside a print shows leveling", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, {{"machine_status", {{"status", 5}}}});
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(stage_of(status, at(0)) == 1); // Auto bed leveling
    status.apply_delta(2, delta_sub(2901));
    CHECK(stage_of(status, at(0)) == 1);
    status.apply_delta(3, delta_sub(2902));
    CHECK(stage_of(status, at(0)) == 1);
    status.apply_delta(4, machine_status(1, 0));
    CHECK(status.gcode_state() == GcodeState::Idle);
    CHECK(stage_of(status, at(0)) == -1);
}

TEST_CASE("PID calibration, resonance test, self-check and firmware update show the printer busy", "[ElegooCC2Status]")
{
    const auto [status_code, sub_status, stage] = GENERATE(table<int, int, int>({
        {6, 1503, ORCA_STAGE_BUSY}, // PID calibration: no Bambu stage fits
        {7, 5934, 3},  // resonance test: Vibration compensation
        {8, 1503, ORCA_STAGE_BUSY}, // self-check, its PID step
        {8, 5934, 3},  // self-check, its resonance step
        {8, 2901, 1},  // self-check, its bed leveling step
        {9, 2061, ORCA_STAGE_BUSY}, // firmware update: no Bambu stage fits
        {9, 2075, ORCA_STAGE_BUSY}, // a failed update is not printing
        {10, 2801, 13}, // homing: Homing toolhead
        {13, 1061, 24}, // extruder loading
        {13, 1062, 22}, // extruder unloading
    }));
    CAPTURE(status_code, sub_status);

    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, machine_status(status_code, sub_status));
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(stage_of(status, at(0)) == stage);
    CHECK(status.push_status().at("print").at("subtask_name") == "");
}

TEST_CASE("An unknown status shows busy, not idle", "[ElegooCC2Status]")
{
    const int status_code = GENERATE(99, -1, -2);
    CAPTURE(status_code);

    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, machine_status(status_code, 0));
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(stage_of(status, at(0)) == ORCA_STAGE_BUSY);
    CHECK_FALSE(status.start_allowed());
}

TEST_CASE("None of these allows a print to start", "[ElegooCC2Status]")
{
    const int status_code = GENERATE(3, 4, 5, 6, 7, 8, 9, 10, 13, 99);
    CAPTURE(status_code);

    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, machine_status(status_code, 0));
    CHECK_FALSE(status.start_allowed());
}

TEST_CASE("Returning to status 1 shows idle, not the print before the activity", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.set_total_layers(PRINT_UUID, 45);
    for (const Frame& frame : END_OF_PRINT)
        apply_frame(status, frame.text);
    REQUIRE(status.gcode_state() == GcodeState::Finish);

    // A load after the print: the printer still reports the print's progress (100) and last layer (45).
    status.apply_delta(63175, {{"machine_status", {{"status", 3}}}});
    json print = status.push_status().at("print");
    CHECK(print.at("gcode_state") == "RUNNING");
    CHECK(print.at("orca_outside_print") == true);
    CHECK(print.at("subtask_name") == "");
    for (const char* key : {"mc_percent", "mc_remaining_time", "layer_num", "total_layer_num"}) {
        CAPTURE(key);
        CHECK_FALSE(print.contains(key));
    }
    CHECK(print.at("job_id") == "");
    CHECK(stage_of(status, at(0)) == 24);

    status.apply_delta(63176, machine_status(1, 0));
    print = status.push_status().at("print");
    CHECK(print.at("gcode_state") == "IDLE");
    CHECK(print.at("orca_outside_print") == false);
    CHECK(print.at("subtask_name") == "");
    CHECK(stage_of(status, at(0)) == -1);
    CHECK(status.start_allowed());
}

TEST_CASE("A status that is missing or not a number reads as no activity", "[ElegooCC2Status]")
{
    json full = result_of(IDLE_1002);
    full["machine_status"]["status"] = GENERATE(json(), json("3"));
    CAPTURE(full["machine_status"].dump());

    ElegooCC2Status status;
    status.apply_full(full);
    CHECK(status.gcode_state() == GcodeState::Idle);
    CHECK_FALSE(status.start_allowed());
}

TEST_CASE("A self-check step without a stage clears the stage of the step before", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, machine_status(8, 2901));
    CHECK(stage_of(status, at(0)) == 1); // Auto bed leveling
    status.apply_delta(2, delta_sub(1503));
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(stage_of(status, at(0)) == ORCA_STAGE_BUSY); // its PID step: no Bambu stage fits
}

TEST_CASE("An activity shows no stage from the sub status it began over until a delta reports it", "[ElegooCC2Status]")
{
    // The status before, the activity's status, the stage before a delta reports the sub status, and after.
    const auto [before, activity_status, inherited_stage, reported_stage] = GENERATE(table<json, int, int, int>({
        {machine_status(2, 2901), 8, ORCA_STAGE_BUSY, 1}, // leveling in a print, then a self-check: its leveling step only when reported
        {machine_status(2, 1045), 4, 22, 7}, // a nozzle wait in a print, then an unload: Heating nozzle only when reported
    }));
    CAPTURE(before.dump(), activity_status);

    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, before);
    status.apply_delta(2, {{"machine_status", {{"status", activity_status}}}});
    REQUIRE(status.gcode_state() == GcodeState::Running);
    CHECK(stage_of(status, at(0)) == inherited_stage);
    status.apply_delta(3, delta_sub(before.at("machine_status").at("sub_status").get<int>()));
    CHECK(stage_of(status, at(0)) == reported_stage);
}

TEST_CASE("An error or a pause reported during an activity is not hidden by the activity", "[ElegooCC2Status]")
{
    // -1: no stage for a failure.
    const auto row = GENERATE(table<int, GcodeState, int>({{2503, GcodeState::Failed, -1}, {2501, GcodeState::Pause, ORCA_STAGE_PAUSED}}));
    const int sub_status    = std::get<0>(row);
    const GcodeState shown  = std::get<1>(row);
    const int stage         = std::get<2>(row);
    CAPTURE(sub_status);

    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    json full_during_load = result_of(IDLE_1002);
    full_during_load["machine_status"]["status"]     = 3;
    full_during_load["machine_status"]["sub_status"] = sub_status;
    const auto check_shown = [&] {
        CHECK(status.gcode_state() == shown);
        CHECK(stage_of(status, at(0)) == stage);
        CHECK_FALSE(status.start_allowed());
    };
    const auto check_loading = [&] {
        CHECK(status.gcode_state() == GcodeState::Running);
        CHECK(stage_of(status, at(0)) == 24); // Filament loading
    };

    SECTION("its own delta during the activity, then a delta repeating the activity's status and a full status")
    {
        status.apply_delta(1, {{"machine_status", {{"status", 3}}}});
        check_loading();
        status.apply_delta(2, delta_sub(sub_status));
        check_shown();
        status.apply_delta(3, {{"machine_status", {{"status", 3}}}});
        check_shown();
        status.apply_full(full_during_load);
        check_shown();
    }
    SECTION("a delta repeating the activity's status with it")
    {
        status.apply_delta(1, machine_status(1, sub_status));
        status.apply_delta(2, {{"machine_status", {{"status", 3}}}});
        check_loading(); // the first frame of the load inherits the sub status
        status.apply_delta(3, machine_status(3, sub_status));
        check_shown();
    }
    SECTION("its own delta, the same sub status the activity began over")
    {
        status.apply_delta(1, machine_status(1, sub_status));
        status.apply_delta(2, {{"machine_status", {{"status", 3}}}});
        check_loading();
        status.apply_delta(3, delta_sub(sub_status));
        check_shown();
    }
    SECTION("its own delta after a full status that repeats the inherited sub status")
    {
        status.apply_delta(1, machine_status(1, sub_status));
        status.apply_delta(2, {{"machine_status", {{"status", 3}}}});
        status.apply_full(full_during_load);
        check_loading(); // a full status reports nothing new
        status.apply_delta(3, delta_sub(sub_status));
        check_shown();
    }
    SECTION("a full status that begins the activity over the sub status before it")
    {
        status.apply_delta(1, machine_status(1, sub_status));
        status.apply_full(full_during_load); // the frame with the status alone fell in a gap
        check_loading();
    }
}

TEST_CASE("The end of an activity after a print begins no run of that print", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    REQUIRE(status.job_running());
    // A load after the print, which the printer still names: the frame that ends it carries status 1 alone, over the
    // load's last step, and the next one its own sub status.
    status.apply_delta(1, {{"machine_status", {{"status", 3}}}});
    status.apply_delta(2, delta_sub(1157));
    REQUIRE_FALSE(status.job_running());
    status.apply_delta(3, {{"machine_status", {{"status", 1}}}});
    CHECK(status.gcode_state() == GcodeState::Idle);
    CHECK_FALSE(status.job_running());
    CHECK(stage_of(status, at(0)) == -1);
    status.apply_delta(4, delta_sub(0));
    CHECK(status.gcode_state() == GcodeState::Idle);
    CHECK_FALSE(status.job_running());

    // A new print's preparation, which reports its own sub status, still begins a run.
    status.apply_delta(5, job_status(1, 1045, "job-b"));
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(status.job_running());
    CHECK(stage_of(status, at(0)) == 7); // Heating nozzle
}

TEST_CASE("A full status that names a new job preparing after an activity begins its run", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, {{"machine_status", {{"status", 3}}}});
    status.apply_delta(2, delta_sub(1157));
    // Whether the frame that ends the load, status 1 alone over its last step, came before the gap.
    const bool ended = GENERATE(false, true);
    CAPTURE(ended);
    if (ended)
        status.apply_delta(3, {{"machine_status", {{"status", 1}}}});
    REQUIRE_FALSE(status.job_running());
    // A gap; the full status that repairs it reports a new job preparing with the same step, which is that job's own.
    json full = result_of(IDLE_1002);
    full["machine_status"]["sub_status"] = 1157;
    full["print_status"]["uuid"]         = "job-b";
    status.apply_full(full);
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(status.job_running());
    CHECK(status.job_uuid() == "job-b");
    CHECK(stage_of(status, at(0)) == 24); // Filament loading
    // Another read of the same changes nothing.
    status.apply_full(full);
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(status.job_running());
}

TEST_CASE("A job that prepares under Idle keeps its run when its printing phase comes before status 2", "[ElegooCC2Status]")
{
    const bool read_again = GENERATE(true, false);
    CAPTURE(read_again);
    ElegooCC2Status status;
    status.apply_full(job_status(1, 1150, "job-b"));
    REQUIRE(status.job_confirmed());
    const auto run = status.run_serial();
    status.apply_delta(1, delta_sub(2075));
    if (read_again)
        status.apply_full(job_status(1, 2075, "job-b"));
    CHECK(status.job_confirmed());
    status.apply_delta(2, {{"machine_status", {{"status", 2}}}});
    CHECK(status.job_confirmed());
    CHECK(status.run_serial() == run);
}

TEST_CASE("A job whose preparation under Idle began in a delta gap keeps its run", "[ElegooCC2Status]")
{
    const bool announced = GENERATE(true, false); // before the gap, or job-b follows a print that ended in it
    const int step       = GENERATE(1150, 1157);  // the one the gap shows; the full status shows the last
    CAPTURE(announced, step);
    ElegooCC2Status status;
    if (announced) {
        status.apply_full(job_status(1, 0, "job-b"));
    } else {
        status.apply_full(result_of(PRINT_1002));
        status.miss_delta(machine_status(1, 0));
    }
    status.miss_delta(delta_sub(step));
    status.miss_delta(delta_sub(1157));
    status.apply_full(job_status(1, 1157, "job-b"));
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(status.job_confirmed());
    const auto run = status.run_serial();
    status.apply_delta(1, machine_status(2, 2075));
    CHECK(status.job_confirmed());
    CHECK(status.run_serial() == run);
}

TEST_CASE("A full status without a job during an activity keeps the inherited pause or failure ignored", "[ElegooCC2Status]")
{
    const auto [sub_status, shown] = GENERATE(table<int, GcodeState>({{2501, GcodeState::Pause}, {2503, GcodeState::Failed}}));
    const bool omitted             = GENERATE(false, true); // the uuid cleared, or no print_status at all
    CAPTURE(sub_status, omitted);

    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, delta_sub(sub_status));
    REQUIRE(status.gcode_state() == shown);
    status.apply_delta(2, {{"machine_status", {{"status", 3}}}}); // a load begins over it
    REQUIRE(status.gcode_state() == GcodeState::Running);

    json full                            = result_of(PRINT_1002);
    full["machine_status"]["status"]     = 3;
    full["machine_status"]["sub_status"] = sub_status;
    if (omitted)
        full.erase("print_status");
    else
        full["print_status"]["uuid"] = "";
    status.apply_full(full);
    CHECK(status.gcode_state() == GcodeState::Running);
    CHECK(stage_of(status, at(0)) == 24); // Filament loading

    // One the load reports itself still shows.
    status.apply_delta(3, delta_sub(sub_status));
    CHECK(status.gcode_state() == shown);
}

TEST_CASE("A job reported during an activity does not confirm a start", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, {{"machine_status", {{"status", 3}}}, {"print_status", {{"uuid", "job-b"}, {"filename", "cube.gcode"}}}});
    REQUIRE(status.gcode_state() == GcodeState::Running);
    CHECK_FALSE(status.started_after("", "cube.gcode"));
}

TEST_CASE("A full status during an activity after a print does not bring the finished print back", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    for (const Frame& frame : END_OF_PRINT)
        apply_frame(status, frame.text);
    REQUIRE(status.gcode_state() == GcodeState::Finish);
    status.apply_delta(63175, {{"machine_status", {{"status", 3}}}});
    REQUIRE(status.gcode_state() == GcodeState::Running);

    // A resync or a reconnect during the load: the printer still reports the print as complete.
    json full = result_of(IDLE_1002);
    full["machine_status"]["status"]   = 3;
    full["machine_status"]["progress"] = 100;
    full["print_status"]["state"]      = "complete";
    full["print_status"]["current_layer"] = 45;
    status.apply_full(full);
    CHECK(status.gcode_state() == GcodeState::Running);

    status.apply_delta(63176, machine_status(1, 0));
    CHECK(status.gcode_state() == GcodeState::Idle);
    CHECK(status.start_allowed());
}

TEST_CASE("A full status after an activity does not bring the finished print back", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    for (const Frame& frame : END_OF_PRINT)
        apply_frame(status, frame.text);
    REQUIRE(status.gcode_state() == GcodeState::Finish);
    status.apply_delta(63175, {{"machine_status", {{"status", 3}}}});
    REQUIRE(status.gcode_state() == GcodeState::Running);

    // Idle after the load, as a resync or a reconnect reads it: the printer still says "complete" of the print before.
    json idle_complete = result_of(IDLE_1002);
    idle_complete["machine_status"]["progress"]   = 100;
    idle_complete["print_status"]["state"]         = "complete";
    idle_complete["print_status"]["current_layer"] = 45;
    int next_id = 63176;
    SECTION("the delta that ends the activity, then a full status")
    {
        status.apply_delta(next_id++, machine_status(1, 0));
        REQUIRE(status.gcode_state() == GcodeState::Idle);
        status.apply_full(idle_complete);
    }
    SECTION("a full status that is the first to show the end of the activity")
    {
        status.apply_full(idle_complete);
        REQUIRE(status.raw_status() == 1);
    }
    CHECK(status.gcode_state() == GcodeState::Idle);
    CHECK(status.push_status().at("print").at("subtask_name") == "");
    CHECK(status.start_allowed());

    // The next print ends, and a full status read after a gap shows its end: that one finishes.
    status.apply_delta(next_id++, {{"machine_status", {{"status", 2}, {"sub_status", 2075}}},
                                   {"print_status", {{"state", "printing"}, {"uuid", "next-job"}, {"filename", "next.gcode"}}}});
    REQUIRE(status.gcode_state() == GcodeState::Running);
    status.apply_full(idle_complete);
    CHECK(status.gcode_state() == GcodeState::Finish);
    CHECK(status.push_status().at("print").at("subtask_name") == "next.gcode");
}

TEST_CASE("A filament change window neither opens nor stays open during an activity outside a print", "[ElegooCC2Status]")
{
    ElegooCC2Status status = printing_on_tray_2();

    SECTION("a window open when the activity begins closes")
    {
        status.apply_delta(1, delta_tray(-1), at(0));
        REQUIRE(stage_of(status, at(1)) == 4); // Changing filament
        status.apply_delta(2, {{"machine_status", {{"status", 3}}}}, at(2));
        status.apply_delta(3, machine_status(2, 2075), at(3));
        CHECK(stage_of(status, at(4)) == 0); // Printing
    }
    SECTION("an unload outside the print opens none")
    {
        status.apply_delta(1, {{"machine_status", {{"status", 4}}}}, at(0));
        status.apply_delta(2, delta_tray(-1), at(1));
        status.apply_delta(3, machine_status(2, 2075), at(2));
        CHECK(stage_of(status, at(3)) == 0); // Printing
    }
}

TEST_CASE("A stopped print followed by a panel activity allows a start once idle again",
          "[ElegooCC2Status]")
{
    // The printer keeps the stopped job's uuid (not observed on a device: no stop recording).
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, {{"machine_status", {{"status", 1}, {"sub_status", 2504}}}, {"print_status", {{"state", ""}}}}); // uuid kept
    REQUIRE(status.start_allowed());
    status.apply_delta(2, {{"machine_status", {{"status", 3}}}});
    status.apply_delta(3, delta_sub(1157));
    status.apply_delta(4, machine_status(1, 0)); // the load ends as recorded on the device
    REQUIRE(status.gcode_state() == GcodeState::Idle);
    CHECK(status.start_allowed());
}

TEST_CASE("An activity that ends with the status alone allows a start", "[ElegooCC2Status]")
{
    // Status 1 alone over the activity's last step (the device sends status 1 and sub status 0 together).
    const int last_step = GENERATE(1157, 1045, 2801, 2901);
    CAPTURE(last_step);
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, {{"machine_status", {{"status", 3}}}});
    status.apply_delta(2, delta_sub(last_step));
    status.apply_delta(3, {{"machine_status", {{"status", 1}}}});
    REQUIRE(status.gcode_state() == GcodeState::Idle);
    CHECK(status.start_allowed());
}

TEST_CASE("A pause inherited at the end of an activity reopens no run of the job before",
          "[ElegooCC2Status]")
{
    // 2/2075 uuid A -> status 3 -> 2501 -> status 1 alone.
    const int inherited = GENERATE(2501, 2503);
    CAPTURE(inherited);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, {{"machine_status", {{"status", 3}}}});
    status.apply_delta(2, delta_sub(inherited));
    REQUIRE_FALSE(status.job_running());
    const std::uint64_t run = status.run_serial();
    status.apply_delta(3, {{"machine_status", {{"status", 1}}}});
    CHECK_FALSE(status.job_running());
    CHECK(status.run_serial() == run);
    CHECK(status.gcode_state() == GcodeState::Idle);
}

TEST_CASE("A new run that reports its state before its uuid names no file of the job before",
          "[ElegooCC2Status]")
{
    // FINISH with the uuid kept, then the next run's preparation before its uuid.
    ElegooCC2Status status;
    status.apply_full(job_status(2, 2075, "job-a"));
    status.apply_delta(1, {{"print_status", {{"filename", "a.gcode"}}}});
    status.apply_delta(2, machine_status(2, 2077));
    status.apply_delta(3, machine_status(1, 2077));
    REQUIRE(status.gcode_state() == GcodeState::Finish);
    status.apply_delta(4, machine_status(2, 1045)); // the next run prepares, uuid still job-a
    REQUIRE(status.job_running());
    CHECK(status.job_filename().empty());
    status.apply_delta(5, {{"print_status", {{"filename", "b.gcode"}}}});
    CHECK(status.job_filename() == "b.gcode");
}

TEST_CASE("An Idle status that contradicts itself allows no start", "[ElegooCC2Status]")
{
    const std::string kind = GENERATE(as<std::string>{}, "printing without a uuid", "uuid that is not a string");
    CAPTURE(kind);
    json full = {{"machine_status", {{"status", 1}}}, {"print_status", {{"state", "printing"}, {"filename", "a.gcode"}}}};
    if (kind == "uuid that is not a string")
        full["print_status"]["uuid"] = 7;
    ElegooCC2Status status;
    status.apply_full(full);
    CHECK_FALSE(status.start_allowed());
}

TEST_CASE("A stop of the job before does not allow a start once another job is named", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(job_status(1, 2504, "job-a"));
    REQUIRE(status.start_allowed());
    status.apply_delta(1, {{"print_status", {{"uuid", "job-b"}}}});
    CHECK_FALSE(status.start_allowed());
}

TEST_CASE("A status outside printing reported alone over 2075 ends the run", "[ElegooCC2Status]")
{
    const int code = GENERATE(0, 11, 12);
    CAPTURE(code);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    REQUIRE(status.job_running());
    status.apply_delta(1, {{"machine_status", {{"status", code}}}});
    CHECK_FALSE(status.job_running());
}

// Table row W34.
TEST_CASE("Idle reported alone over the phase of a print ends that print", "[ElegooCC2Status]")
{
    const int sub_status = GENERATE(2075, 1045, 2502);
    const bool by_delta  = GENERATE(true, false); // or a full status that repeats the phase
    CAPTURE(sub_status, by_delta);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, sub_status));
    const auto run = status.run_serial();
    REQUIRE(status.job_confirmed());
    for (int i = 0; i < 2; ++i) {
        if (by_delta && i == 0)
            status.apply_delta(2, {{"machine_status", {{"status", 1}}}});
        else
            status.apply_full(job_status(1, sub_status, PRINT_UUID));
        CHECK(status.gcode_state() == GcodeState::Idle);
        CHECK_FALSE(status.job_running());
        CHECK_FALSE(status.start_allowed());
    }
    CHECK(status.run_serial() == run);
    status.apply_full(job_status(2, 1045, PRINT_UUID)); // the next run, still under that uuid
    CHECK(status.run_serial() == run + 1);
    CHECK_FALSE(status.job_confirmed());
}

TEST_CASE("Idle over the printing phase of a job named for the first time is no run of it", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    if (GENERATE(true, false)) // or the first status of a connection
        status.apply_full(result_of(PRINT_1002));
    const auto run = status.run_serial();
    for (int i = 0; i < 2; ++i) {
        status.apply_full(job_status(1, 2075, "job-b"));
        CHECK(status.gcode_state() == GcodeState::Idle);
        CHECK_FALSE(status.job_running());
        CHECK(status.run_serial() == run);
    }
}

TEST_CASE("A print seen in a delta gap is over when the full status says Idle over its phase", "[ElegooCC2Status]")
{
    const bool cleared = GENERATE(true, false); // the uuid of the print before, which finished
    CAPTURE(cleared);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2077));
    status.apply_delta(2, cleared ? job_status(1, 0, "") : machine_status(1, 0));
    status.miss_delta(delta_sub(2075)); // job-b: its name and its status 2 were lost
    status.miss_delta({{"machine_status", {{"status", 1}}}});
    status.apply_full(job_status(1, 2075, "job-b"));
    CHECK_FALSE(status.job_running());
    status.apply_full(job_status(2, 1045, "job-b")); // the next run, still under that uuid
    REQUIRE(status.job_running());
    CHECK_FALSE(status.job_confirmed());
}

TEST_CASE("Idle next to the name of a new job opens no run from the phase of the job before", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    const auto run = status.run_serial();
    status.apply_delta(1, {{"machine_status", {{"status", 1}}}, {"print_status", {{"uuid", "job-b"}}}});
    CHECK_FALSE(status.job_running());
    CHECK(status.run_serial() == run);
    status.apply_delta(2, machine_status(2, 1045));
    CHECK(status.job_confirmed());
    CHECK(status.run_serial() == run + 1);
}

TEST_CASE("A start needs a well-formed uuid field and a state that agrees with Idle", "[ElegooCC2Status]")
{
    // print_status of a printer that says status 1. The recorded Idle has "" for both, and a finished print "complete".
    const auto [print_status, allowed] = GENERATE(table<std::string, bool>({
        {R"({"uuid":"","state":""})", true},
        {R"({"uuid":"","state":"complete"})", true},
        {R"({"uuid":""})", true},
        {R"({"state":""})", false},
        {R"({"uuid":null,"state":""})", false},
        {R"({"uuid":"","state":7})", false},
        {R"({"uuid":"","state":"printing"})", false},
        {R"({"uuid":"","state":"paused"})", false},
        {R"({"uuid":"","state":"unknown"})", false},
    }));
    CAPTURE(print_status);
    ElegooCC2Status status;
    status.apply_full({{"machine_status", {{"status", 1}, {"sub_status", 0}}}, {"print_status", json::parse(print_status)}});
    CHECK(status.consistent() == allowed);
    CHECK(status.start_allowed() == allowed);

    // A delta that breaks the field counts as well.
    status.apply_delta(1, {{"print_status", {{"uuid", 7}}}});
    CHECK_FALSE(status.start_allowed());
}

TEST_CASE("A printing status whose state has not followed yet is consistent", "[ElegooCC2Status]")
{
    // canvas_probe_192.168.100.10_1795959429646.json: the preparation reports status 2 and its uuid with state "".
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, {{"machine_status", {{"status", 2}}}});
    status.apply_delta(2, {{"print_status", {{"uuid", "job-a"}, {"filename", "a.gcode"}}}});
    CHECK(status.consistent());
}

TEST_CASE("A job that runs and is complete at once is inconsistent", "[ElegooCC2Status]")
{
    const auto [sub_status, consistent] = GENERATE(table<int, bool>({{2075, false}, {1045, false}, {2502, false}, {2077, true}}));
    CAPTURE(sub_status);
    json full                     = job_status(2, sub_status, "job-a");
    full["print_status"]["state"] = "complete";
    ElegooCC2Status status;
    status.apply_full(full);
    CHECK(status.consistent() == consistent);
}

TEST_CASE("A printing status without a uuid is inconsistent and an activity without one is not", "[ElegooCC2Status]")
{
    const auto [code, state, consistent] = GENERATE(table<int, std::string, bool>(
        {{2, "", false}, {15, "", false}, {4, "", true}, {11, "", true}, {11, "printing", false}, {4, "paused", false}}));
    CAPTURE(code, state);
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, {{"machine_status", {{"status", code}}}, {"print_status", {{"state", state}}}});
    CHECK(status.consistent() == consistent);
}

// Table rows W7, W8.
TEST_CASE("The end of the job before does not allow a start while another job is named", "[ElegooCC2Status]")
{
    json ended = job_status(1, 0, "job-a"); // the printer kept the uuid
    if (GENERATE(true, false))
        ended["machine_status"]["sub_status"] = 2504; // stopped
    else
        ended["print_status"]["state"] = "complete";
    CAPTURE(ended.dump());
    ElegooCC2Status status;
    status.apply_full(ended);
    REQUIRE(status.start_allowed());

    status.apply_delta(1, {{"print_status", {{"uuid", "job-b"}}}});
    CHECK_FALSE(status.start_allowed());
    // A full status repeats the old end next to the new uuid.
    json repeated                    = ended;
    repeated["print_status"]["uuid"] = "job-b";
    status.apply_full(repeated);
    CHECK_FALSE(status.start_allowed());
    CHECK(status.gcode_state() != GcodeState::Finish); // job-b never ran

    SECTION("Until the named job reports its own end")
    {
        status.apply_delta(2, ended.at("machine_status").at("sub_status") == 2504 ? delta_sub(2504) :
                                                                                    json{{"print_status", {{"state", "complete"}}}});
        CHECK(status.start_allowed());
    }
    SECTION("Until the named job has run")
    {
        status.apply_delta(2, machine_status(2, 2075));
        CHECK(status.job_confirmed());
        status.apply_delta(3, {{"machine_status", {{"status", 3}}}}); // a filament load from the panel
        status.apply_delta(4, machine_status(1, 0));
        CHECK(status.start_allowed());
    }
    SECTION("Until the printer names no job")
    {
        status.apply_delta(2, {{"print_status", {{"uuid", ""}}}});
        CHECK(status.start_allowed());
        CHECK(status.gcode_state() != GcodeState::Finish);
    }
}

// Table rows W1-W4.
TEST_CASE("A run that begins under the uuid of a finished print has no confirmed job", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    REQUIRE(status.job_confirmed());
    if (GENERATE(true, false))
        status.apply_delta(1, machine_status(2, 2077)); // finished; the printer keeps the uuid
    else
        status.apply_delta(1, machine_status(2, 2504)); // stopped
    CHECK_FALSE(status.job_confirmed());
    status.apply_delta(2, machine_status(2, 1045));
    REQUIRE(status.job_running());
    REQUIRE(status.job_uuid() == PRINT_UUID);
    CHECK_FALSE(status.job_confirmed());

    SECTION("A full status repeats the kept uuid")
    {
        json full                           = result_of(PRINT_1002);
        full["machine_status"]["sub_status"] = 1045;
        status.apply_full(full);
        CHECK_FALSE(status.job_confirmed());
        status.apply_delta(3, delta_sub(2075));
        CHECK_FALSE(status.job_confirmed());
    }
    SECTION("The run's own uuid confirms it")
    {
        status.apply_delta(3, {{"print_status", {{"uuid", "job-b"}}}});
        CHECK(status.job_confirmed());
    }
    SECTION("A delta that names the same uuid again confirms it")
    {
        status.apply_delta(3, {{"print_status", {{"uuid", PRINT_UUID}}}});
        CHECK(status.job_confirmed());
    }
}

TEST_CASE("A print the connection already found finished does not confirm the next run", "[ElegooCC2Status]")
{
    // Complete, stopped, stopping or failed, and an emergency stop; Idle or not.
    const auto [code, sub_status, state] = GENERATE(table<int, int, std::string>(
        {{1, 0, "complete"}, {2, 2077, "printing"}, {1, 2504, ""}, {1, 2503, ""}, {2, 2503, "printing"}, {14, 0, "printing"}}));
    CAPTURE(code, sub_status, state);
    ElegooCC2Status status;
    json full                     = result_of(PRINT_1002);
    full["machine_status"]        = {{"status", code}, {"sub_status", sub_status}};
    full["print_status"]["state"] = state;
    status.apply_full(full);
    REQUIRE_FALSE(status.job_running());
    status.apply_delta(1, {{"machine_status", {{"status", 2}, {"sub_status", 1045}}}});
    REQUIRE(status.job_running());
    CHECK_FALSE(status.job_confirmed());
}

TEST_CASE("A run whose uuid the printer cleared has no confirmed job until it is named again", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2502));
    REQUIRE(status.resumable());
    status.apply_delta(2, {{"print_status", {{"uuid", ""}}}});
    REQUIRE(status.job_running());
    CHECK_FALSE(status.job_confirmed());
    CHECK_FALSE(status.resumable());
    status.apply_delta(3, {{"print_status", {{"uuid", PRINT_UUID}}}});
    CHECK(status.job_confirmed());
    CHECK(status.resumable());
}

// Table row W15.
TEST_CASE("An end in a delta the status could not take closes the job it was of", "[ElegooCC2Status]")
{
    const json finished = machine_status(2, 2077), named_b = {{"print_status", {{"uuid", "job-b"}}}};
    const auto [missed, uuid, confirmed] = GENERATE_COPY(table<std::vector<json>, std::string, bool>({
        {{finished}, PRINT_UUID, false},
        {{machine_status(2, 2504)}, PRINT_UUID, false},
        {{machine_status(2, 2503)}, PRINT_UUID, false},
        {{machine_status(14, 0)}, PRINT_UUID, false},
        {{machine_status(1, 0)}, PRINT_UUID, false},
        {{{{"print_status", {{"state", "complete"}}}}}, PRINT_UUID, false},
        {{finished, machine_status(2, 2075)}, PRINT_UUID, false},       // the next print was seen, its uuid was not
        {{machine_status(2, 2502), delta_sub(2075)}, PRINT_UUID, true}, // no end
        {{finished, named_b}, "job-b", true},                           // the end of the job before
        {{named_b, finished}, "job-b", false},
    }));
    CAPTURE(json(missed).dump(), uuid);
    const bool known = GENERATE(true, false); // whether a full status came before the deltas
    CAPTURE(known);
    ElegooCC2Status status;
    if (known)
        status.apply_full(result_of(PRINT_1002));
    for (const json& delta : missed)
        status.miss_delta(delta);
    status.apply_full(job_status(2, 1045, uuid)); // the next run
    REQUIRE(status.job_running());
    CHECK(status.job_confirmed() == confirmed);
    // It concerns that full status alone: the run's own uuid confirms it, and later full statuses repeat that one.
    status.apply_delta(1, {{"print_status", {{"uuid", "job-c"}}}});
    CHECK(status.job_confirmed());
    status.apply_full(job_status(2, 1045, "job-c"));
    CHECK(status.job_confirmed());
}

// Table row W15, with another job after the end.
TEST_CASE("An end in a missed delta is not of the job that printed after it when the one before is known", "[ElegooCC2Status]")
{
    const bool known = GENERATE(true, false);
    CAPTURE(known);
    ElegooCC2Status status;
    if (known)
        status.apply_full(result_of(PRINT_1002));
    status.miss_delta(machine_status(1, 0));
    status.miss_delta(machine_status(2, 2075));
    json full                     = job_status(2, 2075, "job-b");
    full["print_status"]["state"] = "printing";
    status.apply_full(full);
    REQUIRE(status.job_running());
    CHECK(status.job_confirmed() == known); // of no known job, the end may be of job-b
}

TEST_CASE("A print goes on through a delta gap that shows no end of it", "[ElegooCC2Status]")
{
    const json missed = GENERATE(json{{"heater_bed", {{"temperature", 35}}}}, delta_sub(1045), machine_status(2, 2502));
    CAPTURE(missed.dump());
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    const auto run = status.run_serial();
    status.miss_delta(missed);
    status.apply_full(result_of(PRINT_1002));
    CHECK(status.run_serial() == run);
    CHECK(status.job_confirmed());
}

TEST_CASE("The delta that reveals a gap can be the end of the job", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, delta_sub(2075));
    const auto run = status.run_serial();
    REQUIRE(status.apply_delta(3, machine_status(2, 2077)) == ElegooCC2Status::Delta::Gap);
    status.apply_full(job_status(2, 1045, PRINT_UUID));
    CHECK(status.run_serial() == run + 1);
    CHECK_FALSE(status.job_confirmed());
}

// Table row W22.
TEST_CASE("The uuid of a job that ended confirms no run after the printer was idle", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    const json idle = job_status(1, 0, "job-b");
    const bool gap  = GENERATE(true, false); // job-b began and ended while a gap was repaired, or ended without a run
    CAPTURE(gap);
    if (gap) {
        status.miss_delta({{"print_status", {{"uuid", "job-b"}}}});
        status.miss_delta(machine_status(2, 2504));
    } else {
        status.apply_delta(1, machine_status(2, 2077));
        status.apply_delta(2, job_status(2, 2504, "job-b"));
        status.apply_delta(3, machine_status(1, 0));
    }
    status.apply_full(idle);
    status.apply_full(idle);
    status.apply_delta(4, machine_status(2, 1045)); // the next run, still under the uuid of job-b
    REQUIRE(status.job_running());
    REQUIRE(status.job_uuid() == "job-b");
    CHECK_FALSE(status.job_confirmed());
    status.apply_delta(5, {{"print_status", {{"uuid", "job-c"}}}});
    CHECK(status.job_confirmed());
}

// Table row W23.
TEST_CASE("The end of the job before opens no run for the job named over it", "[ElegooCC2Status]")
{
    const auto [code, sub_status] = GENERATE(table<int, int>({{2, 2077}, {2, 2503}, {2, 2504}, {14, 0}}));
    CAPTURE(code, sub_status);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    const auto run = status.run_serial();
    status.apply_delta(1, machine_status(code, sub_status));
    REQUIRE_FALSE(status.job_running());
    const bool by_delta = GENERATE(true, false);
    CAPTURE(by_delta);
    json named                     = job_status(code, sub_status, "job-b");
    named["print_status"]["state"] = "printing";
    for (int i = 0; i < 2; ++i) {
        if (by_delta)
            status.apply_delta(2 + i, {{"print_status", {{"uuid", "job-b"}}}});
        else
            status.apply_full(named);
        CHECK_FALSE(status.job_confirmed());
        CHECK(status.gcode_state() != GcodeState::Finish);
        CHECK(status.run_serial() == run);
    }
    status.apply_full(job_status(2, 1045, "job-b"));
    CHECK(status.job_confirmed());
    CHECK(status.run_serial() == run + 1);
}

TEST_CASE("An end left under an activity opens no run when the status alone returns to printing", "[ElegooCC2Status]")
{
    const int sub_status = GENERATE(2077, 2503, 2504);
    CAPTURE(sub_status);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    const auto run = status.run_serial();
    status.apply_delta(1, machine_status(2, sub_status));
    status.apply_delta(2, {{"machine_status", {{"status", 3}}}}); // a filament load from the panel
    status.apply_delta(3, {{"machine_status", {{"status", 2}}}});
    CHECK_FALSE(status.job_running());
    CHECK(status.run_serial() == run);
    status.apply_delta(4, delta_sub(1045)); // the next print's own phase
    CHECK(status.run_serial() == run + 1);
}

// Table rows W24, W34.
TEST_CASE("A filament change of a job that ended in a gap does not show in the next job", "[ElegooCC2Status]")
{
    // The next job is named, or still comes under the uuid of the one before.
    const auto [ended, next, stage] = GENERATE(table<json, json, int>({
        {machine_status(2, 2077), job_status(2, 2075, "job-b"), 0},
        {json({{"machine_status", {{"status", 1}}}}), job_status(2, 1045, PRINT_UUID), 7},
    }));
    CAPTURE(ended.dump());
    ElegooCC2Status status = printing_on_tray_2();
    status.apply_delta(1, delta_sub(2075), at(0));
    const auto run = status.run_serial();
    status.apply_delta(2, delta_tray(-1), at(1));
    REQUIRE(stage_of(status, at(1)) == 4);
    REQUIRE(status.apply_delta(4, ended, at(2)) == ElegooCC2Status::Delta::Gap);
    status.apply_full(next, at(3));
    CHECK(status.run_serial() == run + 1);
    CHECK(stage_of(status, at(3)) == stage);
    CHECK(status.job_confirmed() == (status.job_uuid() != PRINT_UUID));
}

// Table row W27.
TEST_CASE("A print seen only while a gap was repaired is over once the printer is idle", "[ElegooCC2Status]")
{
    const json named_b = {{"print_status", {{"uuid", "job-b"}}}}, prints_b = job_status(2, 2075, "job-b");
    const json finished = machine_status(2, 2077), preparing = machine_status(2, 1045);
    const auto [missed, confirmed] = GENERATE_COPY(table<std::vector<json>, bool>({
        {{prints_b}, false},
        {{named_b, preparing}, false},
        {{preparing, named_b}, false},
        {{job_status(2, 2502, "job-b")}, false},
        {{delta_sub(2075)}, false}, // its name was lost: the idle status gives it
        {{delta_sub(2075), finished}, false},
        {{finished, preparing, named_b}, false},                    // the end is of the job before
        {{prints_b, {{"machine_status", {{"status", 3}}}}}, false}, // a filament load from the panel
        // job-b is only announced, and nothing of it was seen to run.
        {{named_b}, true},
        {{finished}, true},
        {{delta_sub(2075), finished, named_b}, true},
        {{{{"machine_status", {{"status", 3}}}}, delta_sub(1045), named_b}, true}, // steps of a filament load
        {{finished, {{"machine_status", {{"status", 3}}}}, delta_sub(1045), machine_status(1, 0), named_b}, true},
    }));
    CAPTURE(json(missed).dump(), confirmed);
    // What the full status repairing the gap shows, which the status before the gap may have shown of the job before.
    const int sub_status = GENERATE(0, 2504);
    CAPTURE(sub_status);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    if (sub_status == 2504)
        status.apply_delta(1, machine_status(2, 2504));
    for (const json& delta : missed)
        status.miss_delta(delta);
    for (int i = 0; i < 2; ++i)
        status.apply_full(job_status(1, sub_status, "job-b"));
    REQUIRE_FALSE(status.job_running());
    status.apply_delta(2, machine_status(2, 1045)); // the next run
    REQUIRE(status.job_running());
    CHECK(status.job_confirmed() == confirmed);
    status.apply_delta(3, {{"print_status", {{"uuid", "job-c"}}}});
    CHECK(status.job_confirmed());
}

TEST_CASE("A print seen while a gap was repaired and then interrupted is over once the printer is idle", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.miss_delta(job_status(2, 2075, "job-b"));
    status.apply_full(job_status(3, 1150, "job-b")); // a filament load from the panel
    REQUIRE_FALSE(status.job_running());
    status.apply_delta(1, machine_status(1, 0));
    status.apply_delta(2, machine_status(2, 1045));
    REQUIRE(status.job_running());
    CHECK_FALSE(status.job_confirmed());
}

TEST_CASE("A print that ended while a gap was repaired shows as ended like the one before it", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2077));
    status.miss_delta(job_status(2, 2075, "job-b"));
    if (GENERATE(true, false)) {
        status.apply_full(job_status(2, 2077, "job-c")); // named after the end of job-b
        CHECK(status.gcode_state() != GcodeState::Finish);
        return;
    }
    status.apply_full(job_status(2, 2077, "job-b"));
    CHECK(status.gcode_state() == GcodeState::Finish);
    status.apply_delta(2, machine_status(2, 1045));
    REQUIRE(status.job_running());
    CHECK_FALSE(status.job_confirmed());
}

// Table row W33.
TEST_CASE("A print whose name was lost in a gap has ended when the full status repeats the end before it", "[ElegooCC2Status]")
{
    const auto [before, missed, full, shown] = GENERATE(table<json, json, json, GcodeState>({
        {machine_status(2, 2077), machine_status(2, 2075), job_status(2, 2077, "job-b"), GcodeState::Finish},
        {machine_status(2, 2503), machine_status(2, 2075), job_status(2, 2503, "job-b"), GcodeState::Failed},
        {machine_status(2, 2504), machine_status(2, 2075), job_status(2, 2504, "job-b"), GcodeState::Failed},
        {machine_status(14, 0), machine_status(2, 2075), job_status(14, 0, "job-b"), GcodeState::Failed},
        {machine_status(14, 0), delta_sub(1045), job_status(14, 1045, "job-b"), GcodeState::Failed}, // the status 2 was lost too
    }));
    CAPTURE(missed.dump(), full.dump());
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, before);
    status.miss_delta(missed);
    status.apply_full(full);
    CHECK(status.gcode_state() == shown);
    CHECK_FALSE(status.job_running());
    if (GENERATE(true, false))
        status.apply_delta(2, machine_status(1, 0));
    status.apply_full(job_status(2, 1045, "job-b")); // the next run, still under that uuid
    REQUIRE(status.job_running());
    CHECK_FALSE(status.job_confirmed());
}

// Table row W29.
TEST_CASE("A job that began in a delta gap takes commands only while its own run goes on", "[ElegooCC2Status]")
{
    const json complete = {{"print_status", {{"state", "complete"}}}};
    const json named_b = {{"print_status", {{"uuid", "job-b"}}}}, named_c = {{"print_status", {{"uuid", "job-c"}}}};
    const json ends    = GENERATE_COPY(machine_status(2, 2077), machine_status(1, 0), job_status(1, 0, ""), machine_status(14, 0), complete,
                                       json({{"machine_status", {{"status", 1}}}}));
    const json named_a = GENERATE(json({{"print_status", {{"uuid", PRINT_UUID}}}}), job_status(2, 2075, PRINT_UUID));
    // The last two are half a machine status, as the printer reports only what changed.
    const json prints  = GENERATE(machine_status(2, 2075), machine_status(2, 2502), json({{"machine_status", {{"status", 2}}}}),
                                  delta_sub(2075));
    const json cleared = {{"print_status", {{"uuid", ""}}}};
    // The order of what was missed, then whether job-b takes commands when the full status shows it printing, and when that
    // one is idle and the next run comes under its uuid.
    const auto [missed, printing, next_run] = GENERATE_COPY(table<std::vector<json>, bool, bool>({
        {{}, true, true},
        {{ends}, true, true},
        {{cleared}, true, true}, // the printer clears the uuid after an end
        {{prints}, true, false}, // idle: it may have been job-b, its name lost
        {{prints, ends}, true, false},
        {{ends, prints}, true, false},
        {{prints, ends, prints}, true, false},
        {{ends, prints, ends}, false, false}, // the second end may be job-b's
        {{ends, named_b}, true, true},
        {{prints, ends, named_b}, true, true},
        {{ends, prints, named_b}, true, false},
        {{named_b, ends}, false, false},
        {{named_b, ends, prints}, false, false},
        {{ends, prints, named_b, ends}, false, false},
        // A delta that names the job before again, or one that has ended since, tells nothing of job-b.
        {{named_a}, true, true},
        {{named_a, prints}, true, false},
        {{named_a, ends}, true, true},
        {{named_a, ends, prints}, true, false},
        {{named_a, ends, prints, ends}, false, false},
        {{named_c, ends, prints}, true, false},
    }));
    CAPTURE(json(missed).dump());
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    for (const json& delta : missed)
        status.miss_delta(delta);
    if (GENERATE(true, false)) {
        json full                     = job_status(2, 2075, "job-b");
        full["print_status"]["state"] = "printing";
        status.apply_full(full);
        REQUIRE(status.job_running());
        CHECK(status.job_confirmed() == printing);
        status.apply_full(full); // repeats it
        CHECK(status.job_confirmed() == printing);
        status.apply_delta(1, machine_status(2, 2077));
        CHECK_FALSE(status.job_confirmed());
        status.apply_delta(2, machine_status(2, 1045)); // still under the uuid of job-b
        CHECK_FALSE(status.job_confirmed());
    } else {
        status.apply_full(job_status(1, 0, "job-b"));
        REQUIRE_FALSE(status.job_running());
        status.apply_delta(1, machine_status(2, 1045));
        REQUIRE(status.job_running());
        CHECK(status.job_confirmed() == next_run);
    }
}

// Table row W30.
TEST_CASE("An end missed in a delta gap closes the job that can have ended", "[ElegooCC2Status]")
{
    // The printer before the gap: not read yet, idle, running a print whose uuid has not come, busy with a filament load
    // that interrupted a print, one that has reported half of a failure, or complete over the last phase of a print.
    enum { Unknown, Idle, Nameless, Interrupted, Failed, Complete };
    const json ended  = GENERATE(machine_status(2, 2077), machine_status(14, 0), delta_sub(2504));
    const json idle   = GENERATE(machine_status(1, 0), job_status(1, 0, "")); // the uuid may stay into the next run
    const json prints = machine_status(2, 2075), upload = machine_status(11, 3000);
    const json named_b = {{"print_status", {{"uuid", "job-b"}}}}, named_c = {{"print_status", {{"uuid", "job-c"}}}};
    // As in row W29: whether job-b, which the full status names, takes commands.
    const auto [before, missed, printing, next_run] = GENERATE_COPY(table<int, std::vector<json>, bool, bool>({
        {Unknown, {ended, prints}, false, false},
        {Unknown, {named_c, ended}, true, true},
        {Idle, {idle}, true, true}, // the end of a file transfer, no job's
        {Idle, {upload, idle}, true, true},
        {Idle, {idle, prints}, true, false},
        {Idle, {ended}, false, false}, // of a job whose beginning was lost
        {Idle, {upload, ended}, false, false},
        {Idle, {named_c, ended}, true, true},
        {Idle, {named_c, prints}, true, true},
        {Nameless, {named_b}, true, false},
        {Nameless, {prints}, true, false},
        {Nameless, {ended}, false, false},
        {Nameless, {ended, named_b}, true, true},
        {Interrupted, {ended}, true, true},
        {Failed, {delta_sub(2504)}, true, true}, // its other half
        {Failed, {delta_sub(0)}, true, true},
        {Complete, {idle}, true, true},
        {Complete, {ended}, false, false}, // "complete" comes last
    }));
    CAPTURE(before, json(missed).dump());
    ElegooCC2Status status;
    int id = 0;
    if (before == Idle)
        status.apply_full(result_of(IDLE_1002));
    if (before != Unknown && before != Idle)
        status.apply_full(result_of(PRINT_1002));
    if (before == Nameless)
        for (const json& delta : {ended, idle, machine_status(2, 1045)})
            status.apply_delta(++id, delta);
    if (before == Interrupted)
        status.apply_delta(++id, machine_status(3, 1150));
    if (before == Failed)
        status.apply_delta(++id, {{"machine_status", {{"status", 14}}}});
    if (before == Complete)
        status.apply_delta(++id, {{"print_status", {{"state", "complete"}}}});
    for (const json& delta : missed)
        status.miss_delta(delta);
    if (GENERATE(true, false)) {
        status.apply_full(job_status(2, 2075, "job-b"));
        REQUIRE(status.job_running());
        CHECK(status.job_confirmed() == printing);
    } else {
        status.apply_full(job_status(1, 0, "job-b"));
        status.apply_delta(++id, machine_status(2, 1045));
        REQUIRE(status.job_running());
        CHECK(status.job_confirmed() == next_run);
    }
}

// Table row W31.
TEST_CASE("A full status that still says complete does not end the print that began since", "[ElegooCC2Status]")
{
    // A recorded start reports the status alone, the uuid 41 ms later and the state, "complete" until then, after 0.8 s.
    const std::vector<json> start = GENERATE(values<std::vector<json>>({
        {{{"machine_status", {{"status", 2}}}}, {{"print_status", {{"uuid", "job-b"}}}}},
        {job_status(2, 1045, "job-b")},
    }));
    const bool gap                = GENERATE(true, false);
    CAPTURE(json(start).dump(), gap);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    std::vector<json> deltas;
    for (const Frame& frame : END_OF_PRINT)
        deltas.push_back(result_of(frame.text));
    deltas.insert(deltas.end(), start.begin(), start.end());
    json full = result_of(PRINT_1002);
    int id    = 0;
    for (const json& delta : deltas) {
        if (gap)
            status.miss_delta(delta);
        else
            status.apply_delta(++id, delta);
        full.merge_patch(delta);
    }
    REQUIRE(full.at("print_status").at("state") == "complete");
    for (int i = 0; i < 2; ++i) {
        status.apply_full(full);
        CHECK(status.gcode_state() == GcodeState::Running);
        CHECK(status.job_confirmed());
    }
}

TEST_CASE("Missed deltas with none lost between them allow no more than the same deltas in order", "[ElegooCC2Status]")
{
    const auto named = [](const char* uuid) { return json{{"print_status", {{"uuid", uuid}}}}; };
    const auto state = [](const char* value) { return json{{"print_status", {{"state", value}}}}; };
    json paused = job_status(2, 2502, "job-a"), finished = job_status(1, 0, "");
    paused["print_status"]["state"]   = "paused";
    finished["print_status"]["state"] = "complete";
    const json before = GENERATE_COPY(result_of(PRINT_1002), result_of(IDLE_1002), job_status(2, 2077, "job-a"), paused, finished);
    const std::vector<json> reports = {{{"machine_status", {{"status", 2}}}}, delta_sub(1405), delta_sub(2075), delta_sub(2502), delta_sub(2077),
                                       delta_sub(2504), machine_status(1, 0), named("job-b"), named(""), state("printing"), state("complete")};
    std::vector<std::string> looser;
    const auto compare = [&](const ElegooCC2Status& gap, const ElegooCC2Status& order, const json& missed) {
        if ((gap.job_confirmed() && !order.job_confirmed()) || (gap.resumable() && !order.resumable()) ||
            (gap.start_allowed() && !order.start_allowed()))
            looser.push_back(missed.dump());
    };
    for (const json& first : reports)
        for (const json& second : reports) {
            ElegooCC2Status gap, order;
            gap.apply_full(before);
            order.apply_full(before);
            json full = before, missed = json::array();
            for (const json& delta : {first, second}) {
                const json last = full;
                full.merge_patch(delta);
                if (full == last)
                    continue; // the printer reports changes
                gap.miss_delta(delta);
                order.apply_delta(static_cast<int>(missed.size()) + 1, delta);
                missed.push_back(delta);
            }
            gap.apply_full(full);
            order.apply_full(full);
            compare(gap, order, missed);
            gap.apply_delta(1, machine_status(2, 1045)); // the next run
            order.apply_delta(static_cast<int>(missed.size()) + 1, machine_status(2, 1045));
            compare(gap, order, missed);
        }
    CAPTURE(looser.empty() ? "" : looser.front());
    CHECK(looser.size() == 0);
}

// Table row W28.
TEST_CASE("A phase left by a job that is complete opens no run for the job named over it", "[ElegooCC2Status]")
{
    // 15: recovering from a power loss.
    const auto [code, sub_status] = GENERATE(table<int, int>({{2, 2075}, {2, 1045}, {2, 2502}, {15, 0}}));
    const bool by_delta           = GENERATE(true, false);
    CAPTURE(code, sub_status, by_delta);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(code, sub_status));
    status.apply_delta(2, {{"print_status", {{"state", "complete"}}}});
    const auto run = status.run_serial();
    json named                     = job_status(code, sub_status, "job-b");
    named["print_status"]["state"] = "complete";
    for (int i = 0; i < 2; ++i) {
        if (by_delta)
            status.apply_delta(3 + i, {{"print_status", {{"uuid", "job-b"}}}});
        else
            status.apply_full(named);
        CHECK_FALSE(status.job_confirmed());
        CHECK(status.gcode_state() != GcodeState::Finish);
        CHECK(status.gcode_state() != GcodeState::Running);
        CHECK(status.run_serial() == run);
    }
    status.apply_delta(by_delta ? 5 : 3, machine_status(2, 2075)); // job-b's own, "complete" still in the status
    CHECK(status.job_confirmed());
    CHECK(status.run_serial() == run + 1);
}

// Table row W32.
TEST_CASE("A print that is complete over its pause takes no more commands", "[ElegooCC2Status]")
{
    const auto [code, sub_status] = GENERATE(table<int, int>({{2, 2502}, {15, 0}})); // 15: recovering from a power loss
    CAPTURE(code, sub_status);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(code, sub_status));
    REQUIRE(status.job_confirmed());
    REQUIRE(status.resumable() == (code == 2));
    status.apply_delta(2, {{"print_status", {{"state", "complete"}}}});
    CHECK(status.gcode_state() == GcodeState::Finish);
    CHECK_FALSE(status.job_confirmed());
    CHECK_FALSE(status.resumable());
    status.apply_delta(3, machine_status(2, GENERATE(1045, 2502))); // the next run keeps the uuid
    REQUIRE(status.job_running());
    CHECK_FALSE(status.job_confirmed());
}

TEST_CASE("A full status that repeats the complete of a print keeps it finished", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, {{"print_status", {{"state", "complete"}}}});
    json full                     = result_of(PRINT_1002);
    full["print_status"]["state"] = "complete";
    status.apply_full(full);
    CHECK(status.gcode_state() == GcodeState::Finish);
    status.apply_delta(2, machine_status(1, 0));
    CHECK(status.gcode_state() == GcodeState::Finish);
    CHECK(status.start_allowed());
}

TEST_CASE("A print seen only in a delta gap is finished when the idle printer says complete", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    for (const Frame& frame : END_OF_PRINT)
        apply_frame(status, frame.text);
    status.miss_delta(job_status(2, 2075, "job-b"));
    json full                     = job_status(1, 0, "job-b");
    full["print_status"]["state"] = "complete"; // as of the print before
    status.apply_full(full);
    CHECK(status.gcode_state() == GcodeState::Finish);
    CHECK(status.start_allowed());
}

TEST_CASE("A full status that shows another phase or state begins the run of the job named after a complete one", "[ElegooCC2Status]")
{
    const auto [sub_status, state] = GENERATE(table<int, std::string>({{2075, "printing"}, {1045, "complete"}}));
    CAPTURE(sub_status, state);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2075));
    status.apply_delta(2, {{"print_status", {{"state", "complete"}}}});
    const auto run                = status.run_serial();
    json full                     = job_status(2, sub_status, "job-b");
    full["print_status"]["state"] = state;
    status.apply_full(full);
    CHECK(status.job_confirmed());
    CHECK(status.run_serial() == run + 1);
}

TEST_CASE("An idle status over the phase of a complete job opens no run until the printer prints again", "[ElegooCC2Status]")
{
    const bool by_delta = GENERATE(true, false);
    CAPTURE(by_delta);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2075));
    status.apply_delta(2, {{"print_status", {{"state", "complete"}}}});
    const auto run                = status.run_serial();
    json full                     = job_status(1, 2075, "job-b");
    full["print_status"]["state"] = "complete";
    if (by_delta) {
        status.apply_delta(3, {{"machine_status", {{"status", 1}}}});
        status.apply_delta(4, {{"print_status", {{"uuid", "job-b"}}}});
    } else {
        status.apply_full(full);
    }
    CHECK_FALSE(status.job_running());
    CHECK(status.run_serial() == run);
    full["machine_status"]["status"] = 2;
    status.apply_full(full);
    CHECK(status.job_confirmed());
    CHECK(status.run_serial() == run + 1);
}

TEST_CASE("A run without a uuid has no confirmed job until it is named", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    for (const Frame& frame : END_OF_PRINT)
        apply_frame(status, frame.text); // the printer clears the uuid
    status.apply_delta(63175, machine_status(2, 2075));
    REQUIRE(status.job_running());
    CHECK_FALSE(status.job_confirmed());
    status.apply_delta(63176, {{"print_status", {{"uuid", "job-b"}}}});
    CHECK(status.job_confirmed());
}

TEST_CASE("A uuid announced while idle confirms the run that follows", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    for (const Frame& frame : END_OF_PRINT)
        apply_frame(status, frame.text);
    status.apply_delta(63175, {{"print_status", {{"uuid", "job-b"}}}});
    status.apply_delta(63176, machine_status(2, 1045));
    CHECK(status.job_confirmed());
}

// Table rows W5, W6.
TEST_CASE("A print interrupted outside printing is confirmed again when it goes on", "[ElegooCC2Status]")
{
    // Nothing said that it finished: a file transfer, or a filament load from the panel while it is paused.
    const int interruption = GENERATE(0, 11, 12, 3);
    const int sub_status   = GENERATE(2075, 2502);
    CAPTURE(interruption, sub_status);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, sub_status));
    const auto run = status.run_serial();
    REQUIRE(status.job_confirmed());

    status.apply_delta(2, {{"machine_status", {{"status", interruption}}}});
    CHECK_FALSE(status.job_running());
    CHECK_FALSE(status.job_confirmed());
    CHECK_FALSE(status.start_allowed());

    status.apply_delta(3, machine_status(2, sub_status));
    CHECK(status.run_serial() == run + 1);
    CHECK(status.job_confirmed());
}

// Table row W9.
TEST_CASE("Only a print that has paused can be resumed", "[ElegooCC2Status]")
{
    const auto [code, sub_status, resumable] = GENERATE(table<int, int, bool>({
        {2, 2502, true},
        {2, 2505, true},
        {2, 2501, false},  // pausing
        {2, 2075, false},  // printing
        {2, 2401, false},  // resuming
        {2, 2503, false},  // stopping
        {15, 0, false},    // recovering from a power loss
        {15, 2502, false},
        {14, 2502, false}, // emergency stop
        {11, 2502, false}, // file transfer
        {3, 2502, false},  // filament loading
    }));
    CAPTURE(code, sub_status);
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(code, sub_status));
    CHECK(status.resumable() == resumable);
}

TEST_CASE("A pause under the uuid of a finished print cannot be resumed", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2077));
    status.apply_delta(2, machine_status(2, 2502));
    REQUIRE(status.gcode_state() == GcodeState::Pause);
    CHECK_FALSE(status.resumable());
}

TEST_CASE("A pause of the job before does not allow a resume of the job named over it", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2502));
    REQUIRE(status.resumable());
    status.apply_delta(2, {{"heater_bed", {{"temperature", 60}}}});
    const bool by_delta = GENERATE(true, false);
    CAPTURE(by_delta);
    if (by_delta)
        status.apply_delta(3, {{"print_status", {{"uuid", "job-b"}}}});
    else
        status.apply_full(job_status(2, 2502, "job-b"));
    REQUIRE(status.job_confirmed());
    CHECK_FALSE(status.resumable());
    status.apply_full(job_status(2, 2502, "job-b")); // repeats the pause
    CHECK_FALSE(status.resumable());
    status.apply_delta(by_delta ? 4 : 3, delta_sub(2502)); // job-b's own
    CHECK(status.resumable());
}

TEST_CASE("A pause found after a delta gap can be resumed when a missed delta showed another phase before it", "[ElegooCC2Status]")
{
    // Without one, the full status may repeat the pause of the job before.
    const auto [missed, resumable] = GENERATE(table<std::vector<json>, bool>({
        {{delta_sub(1405)}, true},
        {{machine_status(1, 0), machine_status(2, 2075), delta_sub(2502)}, true},
        {{{{"machine_status", {{"status", 2}}}}}, false},
        {{{{"print_status", {{"uuid", "job-b"}}}}}, false},
    }));
    CAPTURE(json(missed).dump());
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2502));
    for (const json& delta : missed)
        status.miss_delta(delta);
    status.apply_full(job_status(2, 2502, "job-b"));
    REQUIRE(status.job_confirmed());
    CHECK(status.resumable() == resumable);
}

TEST_CASE("A pause reported before the run's uuid can be resumed once the uuid arrives", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, machine_status(2, 2075));
    status.apply_delta(2, machine_status(2, 2502));
    CHECK_FALSE(status.resumable());
    status.apply_delta(3, {{"print_status", {{"uuid", "job-b"}}}});
    CHECK(status.resumable());
}

TEST_CASE("A pause interrupted outside printing can be resumed when it shows again", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2502));
    status.apply_delta(2, {{"machine_status", {{"status", 11}}}});
    REQUIRE_FALSE(status.resumable());
    status.apply_delta(3, {{"machine_status", {{"status", 2}}}}); // the status alone, over the pause
    CHECK(status.resumable());
}

TEST_CASE("A new job without a name clears the name of the job before", "[ElegooCC2Status]")
{
    // MachineObject keeps the value of a key that a status leaves out, so the status says the name is gone.
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    REQUIRE(status.push_status().at("print").at("subtask_name") == PRINT_FILE);
    status.apply_delta(1, job_status(2, 1045, "job-b"));
    const json print = status.push_status().at("print");
    CHECK(print.at("job_id") == "job-b");
    CHECK(print.at("subtask_name") == "");
    CHECK(print.at("gcode_file") == "");
}

TEST_CASE("A status without a job clears the job id of the job before", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    REQUIRE(status.push_status().at("print").at("job_id") == PRINT_UUID);
    for (const Frame& frame : END_OF_PRINT)
        status.apply_delta(json::parse(frame.text).at("id").get<int>(), result_of(frame.text));
    REQUIRE(status.job_uuid().empty());
    CHECK(status.push_status().at("print").at("job_id") == "");
}

TEST_CASE("The first status of a new connection names no job of the connection before", "[ElegooCC2Status]")
{
    // A new connection starts a new model, while MachineObject still holds the job of the one before.
    ElegooCC2Status status;
    status.apply_full(GENERATE(job_status(2, 2075, "job-b"), machine_status(1, 0), machine_status(2, 1045), machine_status(1, 2504)));
    const json print = status.push_status().at("print");
    CAPTURE(print.dump());
    CHECK(print.at("job_id") == status.job_uuid());
    CHECK(print.at("subtask_name") == "");
    CHECK(print.at("gcode_file") == "");
}

TEST_CASE("A pause whose cause has not arrived names no cause", "[ElegooCC2Status]")
{
    // canvas_probe_192.168.100.10_1795964033168.json, 2026-11-29: 2501, 2502 about 5 s later, then exception 1243 of a
    // print that had come off the plate.
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    const int sub_status = GENERATE(2501, 2502, 2505);
    CAPTURE(sub_status);
    status.apply_delta(1, delta_sub(sub_status));
    REQUIRE(status.gcode_state() == GcodeState::Pause);
    CHECK(stage_of(status, at(0)) == ORCA_STAGE_PAUSED);
    // The printer's own text for these codes only asks to check for a clog.
    const int code = GENERATE(1205, 1208, 1243, 1252);
    CAPTURE(code);
    status.apply_delta(2, exceptions({code}));
    CHECK(stage_of(status, at(0)) == ORCA_STAGE_PAUSED);
    status.apply_delta(3, exceptions({code, 1202}));
    CHECK(stage_of(status, at(0)) == 6); // Paused (filament ran out)
}

TEST_CASE("An activity without a matching Bambu stage still says that the printer is busy", "[ElegooCC2Status]")
{
    const int code = GENERATE(6, 9, 42);
    CAPTURE(code);
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    status.apply_delta(1, {{"machine_status", {{"status", code}}}});
    const json print = status.push_status().at("print");
    REQUIRE(print.at("gcode_state") == "RUNNING");
    REQUIRE(print.at("orca_outside_print") == true);
    CHECK(stages(print) == std::vector<int>{ORCA_STAGE_BUSY});
    CHECK(print.at("stg_cur") == ORCA_STAGE_BUSY);
}

TEST_CASE("A failed print keeps its name after the printer clears the job", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, delta_sub(2504));
    REQUIRE(status.push_status().at("print").at("subtask_name") == PRINT_FILE);
    status.apply_delta(2, {{"print_status", {{"uuid", ""}, {"filename", ""}}}});
    const json print = status.push_status().at("print");
    REQUIRE(print.at("gcode_state") == "FAILED");
    // MachineObject keeps the name a status leaves out.
    CHECK_FALSE(print.contains("subtask_name"));
    CHECK(print.at("job_id") == "");
}

TEST_CASE("The speed mode is said in every status, as none until the printer reports one of its four", "[ElegooCC2Status]")
{
    // MachineObject keeps a key a message leaves out, so a new connection would show the mode of the one before.
    const auto [mode, level] = GENERATE(table<json, int>(
        {{json(), 0}, {json(0), 1}, {json(1), 2}, {json(2), 3}, {json(3), 4}, {json(4), 0}, {json(-1), 0}, {json("1"), 0}}));
    CAPTURE(mode.dump());
    json full = result_of(PRINT_1002);
    if (mode.is_null())
        full["gcode_move"].erase("speed_mode");
    else
        full["gcode_move"]["speed_mode"] = mode;
    ElegooCC2Status status;
    status.apply_full(full);
    CHECK(status.push_status().at("print").at("spd_lvl") == level);
}
