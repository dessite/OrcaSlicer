#include "slic3r/Utils/ElegooCC2Status.hpp"
#include "slic3r/GUI/DeviceCore/DevFan.h"

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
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
    CHECK_FALSE(print.contains("job_id"));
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
    // An empty exception_status replaces [1202]: the pause shows "Paused by the user" again.
    CHECK(status.push_status().at("print").at("stg_cur") == 16);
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
    CHECK(print.at("orca_chamber_temp_display") == true);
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
    for (const char* key : {"nozzle_temper", "bed_temper", "chamber_temper", "support_chamber_temp_display", "fan_gear", "lights_report",
                            "spd_lvl", "mc_percent", "layer_num", "subtask_name", "ams"}) {
        CAPTURE(key);
        CHECK_FALSE(print.contains(key));
    }
    // Said explicitly, so a status without the chamber withdraws a display an earlier connection turned on.
    CHECK(print.at("orca_chamber_temp_display") == false);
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

TEST_CASE("The active tray is reported as last set", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(IDLE_1002));
    CHECK_FALSE(status.push_status().at("print").contains("ams"));

    status.set_tray_now(2);
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "2");
    status.set_tray_now(-1);
    CHECK(status.push_status().at("print").at("ams").at("tray_now") == "255");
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

TEST_CASE("FileSending, update and unknown states do not allow a start", "[ElegooCC2Status]")
{
    const int status_code = GENERATE(0, 11, 12, 99);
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
    CHECK_FALSE(print.contains("subtask_name"));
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
    CHECK(print.value("subtask_name", std::string()) != PRINT_FILE);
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
    CHECK_FALSE(print.contains("subtask_name"));
    CHECK_FALSE(print.contains("gcode_file"));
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
        {json(std::numeric_limits<int>::max()), json(std::numeric_limits<int>::max() / 60 + 1)},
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
    CHECK(print.at("stg_cur") == 16); // a mistyped exception_status counts as no reason: paused by the user
}

TEST_CASE("A pause reason maps to the existing stage", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2502));

    status.apply_delta(2, exceptions({1202}));
    CHECK(status.push_status().at("print").at("stg_cur") == 6); // Paused (filament ran out)

    status.apply_delta(3, exceptions({9999}));
    CHECK(stages(status.push_status().at("print")).empty());

    status.apply_delta(4, exceptions({9999, 1210}));
    json print = status.push_status().at("print");
    CHECK(stages(print) == std::vector<int>{26}); // Pause (AMS offline)
    CHECK(print.at("stg_cur") == 26);

    // An interruption without a known reason has no stage.
    status.apply_delta(5, machine_status(2, 2505));
    status.apply_delta(6, exceptions({}));
    CHECK(stages(status.push_status().at("print")).empty());
}

TEST_CASE("A running stage the map does not know keeps the previous one", "[ElegooCC2Status]")
{
    ElegooCC2Status status;
    status.apply_full(result_of(PRINT_1002));
    status.apply_delta(1, machine_status(2, 2901)); // Auto bed leveling
    status.apply_delta(2, machine_status(2, 2902)); // not in the map
    CHECK(status.push_status().at("print").at("stg_cur") == 1);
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
