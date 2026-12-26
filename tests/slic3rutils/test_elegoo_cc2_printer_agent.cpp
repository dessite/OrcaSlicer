#ifdef _WIN32
// DeviceManager.hpp includes COM headers whose byte typedef must precede std::byte.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "slic3r/Utils/ElegooCC2PrinterAgent.hpp"

#include "fake_http_server.hpp"
#include "fake_mqtt_broker.hpp"
#include "filament_test_collection.hpp"
#include "log_capture.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Zipper.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/DeviceCore/DevConfigUtil.h"
#include "slic3r/GUI/DeviceCore/DevDefs.h"
#include "slic3r/GUI/DeviceCore/DevExtruderSystem.h"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevMapping.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/UpgradePanel.hpp"
#include "slic3r/Utils/ElegooCC2Session.hpp"
#include "slic3r/Utils/FilamentSync.hpp"
#include "slic3r/Utils/IPrinterAgent.hpp"
#include "slic3r/Utils/MqttWebSocketClient.hpp"
#include "slic3r/Utils/NetworkAgentFactory.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"
#include "slic3r/Utils/bambu_networking.hpp"
#include "test_utils.hpp"

#include <boost/asio/error.hpp>
#include <boost/beast/http/status.hpp>
#include <boost/beast/http/verb.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/system/system_error.hpp>
#include <wx/image.h>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <map>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using Slic3r::ElegooCC2PrinterAgent;
using Error      = ElegooCC2PrinterAgent::Error;
using SystemInfo = ElegooCC2PrinterAgent::SystemInfo;
using CanvasTray = ElegooCC2PrinterAgent::CanvasTray;
using CanvasUnit = ElegooCC2PrinterAgent::CanvasUnit;

using filament_test::ecc2_filaments;
using filament_test::FilamentTestCollection;
using filament_test::populate;
using filament_test::ScopedLatinCtype;

namespace {

constexpr const char* cc2_model_id = "elegoo-elegoo-centauri-carbon-2";

constexpr const char* cc2_system_info_body = R"json({
  "error_code": 0,
  "system_info": {
    "hardware_version": "",
    "hostname": "Elegoo Centauri Carbon 2",
    "ip": "192.0.2.10",
    "machine_model": "Centauri Carbon 2",
    "protocol_version": "1.0.0",
    "sn": "TESTSN01",
    "software_version": {
      "mcu_version": "00.00.00.00",
      "ota_version": "02.01.01.13",
      "soc_version": ""
    }
  }
})json";

// Captured "result" of method 2005 from an Elegoo Centauri Carbon 2 Combo, firmware 02.01.01.13, slot 0 loaded.
constexpr const char* cc2_canvas_result_fixture = R"json({
  "canvas_info": {
    "active_canvas_id": 0,
    "active_tray_id": -1,
    "auto_refill": false,
    "canvas_list": [
      {
        "canvas_id": 0,
        "connected": 1,
        "tray_list": [
          {
            "brand": "ELEGOO",
            "filament_code": "0x000A",
            "filament_color": "#000000",
            "filament_name": "RAPID PLA+",
            "filament_type": "PLA",
            "max_nozzle_temp": 230,
            "min_nozzle_temp": 190,
            "status": 1,
            "tray_id": 0
          },
          {
            "brand": "",
            "filament_code": "0x0000",
            "filament_color": "",
            "filament_name": "",
            "filament_type": "",
            "max_nozzle_temp": 0,
            "min_nozzle_temp": 0,
            "status": 0,
            "tray_id": 1
          },
          {
            "brand": "",
            "filament_code": "0x0000",
            "filament_color": "",
            "filament_name": "",
            "filament_type": "",
            "max_nozzle_temp": 0,
            "min_nozzle_temp": 0,
            "status": 0,
            "tray_id": 2
          },
          {
            "brand": "",
            "filament_code": "0x0000",
            "filament_color": "",
            "filament_name": "",
            "filament_type": "",
            "max_nozzle_temp": 0,
            "min_nozzle_temp": 0,
            "status": 0,
            "tray_id": 3
          }
        ]
      }
    ]
  },
  "error_code": 0
})json";

// Captured "result" of method 1061 (external spool) from an Elegoo Centauri Carbon 2.
constexpr const char* cc2_spool_result_fixture =
    R"json({"error_code":0,"mono_filament_info":{"brand":"ELEGOO","filament_code":"0x0001","filament_color":"#FFFFFF","filament_name":"PLA","filament_type":"PLA","max_nozzle_temp":2300,"min_nozzle_temp":1900,"status":0,"tray_id":0}})json";

// The same read after TPU was set on the printer's screen: these temperatures are in °C.
constexpr const char* cc2_tpu_spool_result_fixture =
    R"json({"error_code":0,"mono_filament_info":{"brand":"ELEGOO","filament_code":"0x0301","filament_color":"#DBF47A","filament_name":"TPU 95A","filament_type":"TPU","max_nozzle_temp":240,"min_nozzle_temp":220,"status":0,"tray_id":0}})json";

const nlohmann::json no_canvas_result = {
    {"error_code", 0},
    {"canvas_info", {{"canvas_list", nlohmann::json::array()}}},
};

nlohmann::json make_tray(const nlohmann::json& tray_id, const nlohmann::json& status = 0, const std::string& name = "")
{
    return {
        {"brand", ""},          {"filament_code", "0x0000"}, {"filament_color", ""}, {"filament_name", name}, {"filament_type", ""},
        {"max_nozzle_temp", 0}, {"min_nozzle_temp", 0},      {"status", status},     {"tray_id", tray_id},
    };
}

nlohmann::json make_canvas_result(const nlohmann::json& tray_list)
{
    return {
        {"error_code", 0},
        {"canvas_info", {{"canvas_list", nlohmann::json::array({{{"canvas_id", 0}, {"connected", 1}, {"tray_list", tray_list}}})}}},
    };
}

} // namespace

TEST_CASE("The CC2 system info gives serial and model", "[ElegooCC2PrinterAgent]")
{
    SystemInfo info;
    CHECK(ElegooCC2PrinterAgent::parse_system_info(200, cc2_system_info_body, info) == Error::None);
    CHECK(info.sn == "TESTSN01");
    CHECK(info.machine_model == "Centauri Carbon 2");
}

TEST_CASE("A 401 HTML answer is reported as unauthorized", "[ElegooCC2PrinterAgent]")
{
    SystemInfo info;
    const std::string html = "<!DOCTYPE html><html><head><title>401 Unauthorized</title></head><body>401 Unauthorized</body></html>";
    CHECK(ElegooCC2PrinterAgent::parse_system_info(401, html, info) == Error::Unauthorized);
}

TEST_CASE("System info exposes the reported firmware and accepts a missing version", "[ElegooCC2PrinterAgent]")
{
    SystemInfo info;
    auto doc = nlohmann::json::parse(cc2_system_info_body);
    REQUIRE(ElegooCC2PrinterAgent::parse_system_info(200, doc.dump(), info) == Error::None);
    CHECK(info.ota_version == "02.01.01.13");
    doc["system_info"]["software_version"].erase("ota_version");
    REQUIRE(ElegooCC2PrinterAgent::parse_system_info(200, doc.dump(), info) == Error::None);
    CHECK(info.ota_version.empty());
}

TEST_CASE("A system info request that got no HTTP status is reported as a failed connection", "[ElegooCC2PrinterAgent]")
{
    SystemInfo info;
    CHECK(ElegooCC2PrinterAgent::parse_system_info(0, "", info) == Error::ConnectFailed);
}

TEST_CASE("A non 200 HTTP status or unparsable system info JSON is rejected", "[ElegooCC2PrinterAgent]")
{
    SystemInfo info;
    CHECK(ElegooCC2PrinterAgent::parse_system_info(500, cc2_system_info_body, info) == Error::HttpError);
    CHECK(ElegooCC2PrinterAgent::parse_system_info(404, "not found", info) == Error::HttpError);
    CHECK(ElegooCC2PrinterAgent::parse_system_info(200, "{not valid json", info) == Error::BadSystemInfo);
}

TEST_CASE("A non zero error code or a serial with topic characters is rejected", "[ElegooCC2PrinterAgent]")
{
    SystemInfo info;
    nlohmann::json bad_code = nlohmann::json::parse(cc2_system_info_body);
    bad_code["error_code"]  = 1;
    CHECK(ElegooCC2PrinterAgent::parse_system_info(200, bad_code.dump(), info) == Error::BadSystemInfo);

    const std::string bad_sn = GENERATE(std::string("a/b"), std::string("a+b"), std::string("a#b"), std::string(""), std::string(65, 'A'));
    CAPTURE(bad_sn);
    nlohmann::json doc       = nlohmann::json::parse(cc2_system_info_body);
    doc["system_info"]["sn"] = bad_sn;
    CHECK(ElegooCC2PrinterAgent::parse_system_info(200, doc.dump(), info) == Error::BadSystemInfo);
}

TEST_CASE("Another machine model is not a CC2", "[ElegooCC2PrinterAgent]")
{
    SystemInfo info;
    nlohmann::json doc                  = nlohmann::json::parse(cc2_system_info_body);
    doc["system_info"]["machine_model"] = "Centauri 2";
    CHECK(ElegooCC2PrinterAgent::parse_system_info(200, doc.dump(), info) == Error::NotCC2);
}

TEST_CASE("The CC2 fixture yields one unit with a black PLA in slot zero and three empty slots", "[ElegooCC2PrinterAgent]")
{
    const nlohmann::json result = nlohmann::json::parse(cc2_canvas_result_fixture);
    std::vector<CanvasUnit> units;
    REQUIRE(ElegooCC2PrinterAgent::parse_canvas_info(result, units) == Error::None);
    REQUIRE(units.size() == 1);

    const CanvasTray& slot0 = units[0][0];
    CHECK(slot0.status == 1);
    CHECK(slot0.type == "PLA");
    CHECK(slot0.name == "RAPID PLA+");
    CHECK(slot0.brand == "ELEGOO");
    CHECK(slot0.color == "#000000");
    CHECK(slot0.max_nozzle_temp == 230);

    for (std::size_t i = 1; i < 4; ++i)
        CHECK(units[0][i].status == 0);
}

TEST_CASE("Slots are placed by tray id, not by list order", "[ElegooCC2PrinterAgent]")
{
    const nlohmann::json result = make_canvas_result(nlohmann::json::array({
        make_tray(3, 0, "slot3"),
        make_tray(1, 0, "slot1"),
        make_tray(0, 1, "slot0"),
        make_tray(2, 0, "slot2"),
    }));
    std::vector<CanvasUnit> units;
    REQUIRE(ElegooCC2PrinterAgent::parse_canvas_info(result, units) == Error::None);
    REQUIRE(units.size() == 1);
    CHECK(units[0][0].name == "slot0");
    CHECK(units[0][0].status == 1);
    CHECK(units[0][1].name == "slot1");
    CHECK(units[0][2].name == "slot2");
    CHECK(units[0][3].name == "slot3");
}

TEST_CASE("A missing, duplicated or out of range tray id rejects the whole answer", "[ElegooCC2PrinterAgent]")
{
    const std::string kind = GENERATE(std::string("missing"), std::string("duplicate"), std::string("out_of_range"),
                                      std::string("negative"), std::string("string_id"));
    CAPTURE(kind);

    nlohmann::json trays = nlohmann::json::array();
    if (kind == "missing") {
        trays = nlohmann::json::array({make_tray(0), make_tray(1), make_tray(3)});
    } else if (kind == "duplicate") {
        trays = nlohmann::json::array({make_tray(0), make_tray(1), make_tray(1), make_tray(3)});
    } else if (kind == "out_of_range") {
        trays = nlohmann::json::array({make_tray(0), make_tray(1), make_tray(2), make_tray(4)});
    } else if (kind == "negative") {
        trays = nlohmann::json::array({make_tray(0), make_tray(1), make_tray(2), make_tray(-1)});
    } else {
        trays = nlohmann::json::array({make_tray("0"), make_tray(1), make_tray(2), make_tray(3)});
    }

    std::vector<CanvasUnit> units;
    CHECK(ElegooCC2PrinterAgent::parse_canvas_info(make_canvas_result(trays), units) == Error::BadResponse);
    CHECK(units.empty());
}

TEST_CASE("An unknown slot status rejects the whole answer", "[ElegooCC2PrinterAgent]")
{
    const nlohmann::json bad_status = GENERATE(nlohmann::json(3), nlohmann::json(-1), nlohmann::json("1"));
    CAPTURE(bad_status);

    const nlohmann::json trays = nlohmann::json::array({
        make_tray(0, bad_status),
        make_tray(1, 0),
        make_tray(2, 0),
        make_tray(3, 0),
    });
    std::vector<CanvasUnit> units;
    CHECK(ElegooCC2PrinterAgent::parse_canvas_info(make_canvas_result(trays), units) == Error::BadResponse);
    CHECK(units.empty());
}

TEST_CASE("A bad second connected unit leaves the output empty", "[ElegooCC2PrinterAgent]")
{
    const nlohmann::json valid_unit = {
        {"canvas_id", 0},
        {"connected", 1},
        {"tray_list", nlohmann::json::array({make_tray(0), make_tray(1), make_tray(2), make_tray(3)})},
    };
    const nlohmann::json bad_unit = {
        {"canvas_id", 1},
        {"connected", 1},
        {"tray_list", nlohmann::json::array({make_tray(0), make_tray(1), make_tray(3)})},
    };
    const nlohmann::json result = {
        {"error_code", 0},
        {"canvas_info", {{"canvas_list", nlohmann::json::array({valid_unit, bad_unit})}}},
    };

    std::vector<CanvasUnit> units;
    CHECK(ElegooCC2PrinterAgent::parse_canvas_info(result, units) == Error::BadResponse);
    CHECK(units.empty());
}

TEST_CASE("A unit whose connected flag is missing or not 0 or 1 rejects the whole answer", "[ElegooCC2PrinterAgent]")
{
    const bool malformed_first = GENERATE(true, false);
    const std::string kind     = GENERATE(as<std::string>{}, "missing", "string", "float", "two", "negative");
    CAPTURE(malformed_first, kind);

    const auto trays          = nlohmann::json::array({make_tray(0), make_tray(1), make_tray(2), make_tray(3)});
    nlohmann::json valid_unit = {{"canvas_id", 0}, {"connected", 1}, {"tray_list", trays}};
    nlohmann::json bad_unit   = {{"canvas_id", 1}, {"tray_list", trays}};
    if (kind == "string")
        bad_unit["connected"] = "1";
    else if (kind == "float")
        bad_unit["connected"] = 1.0;
    else if (kind == "two")
        bad_unit["connected"] = 2;
    else if (kind == "negative")
        bad_unit["connected"] = -1;
    const auto canvas_list      = malformed_first ? nlohmann::json::array({bad_unit, valid_unit}) :
                                                    nlohmann::json::array({valid_unit, bad_unit});
    const nlohmann::json result = {{"error_code", 0}, {"canvas_info", {{"canvas_list", canvas_list}}}};

    std::vector<CanvasUnit> units;
    CHECK(ElegooCC2PrinterAgent::parse_canvas_info(result, units) == Error::BadResponse);
    CHECK(units.empty());
}

TEST_CASE("No connected unit means no CANVAS", "[ElegooCC2PrinterAgent]")
{
    const nlohmann::json empty_list = {
        {"error_code", 0},
        {"canvas_info", {{"canvas_list", nlohmann::json::array()}}},
    };
    std::vector<CanvasUnit> units;
    CHECK(ElegooCC2PrinterAgent::parse_canvas_info(empty_list, units) == Error::NoCanvas);
    CHECK(units.empty());

    const nlohmann::json disconnected = {
        {"error_code", 0},
        {"canvas_info",
         {{"canvas_list",
           nlohmann::json::array({{{"canvas_id", 0},
                                   {"connected", 0},
                                   {"tray_list", nlohmann::json::array({make_tray(0), make_tray(1), make_tray(2), make_tray(3)})}}})}}},
    };
    CHECK(ElegooCC2PrinterAgent::parse_canvas_info(disconnected, units) == Error::NoCanvas);
    CHECK(units.empty());
}

TEST_CASE("More than seven connected units reject the whole answer", "[ElegooCC2PrinterAgent]")
{
    const std::size_t unit_count = GENERATE(std::size_t(7), std::size_t(8));
    nlohmann::json canvas_list   = nlohmann::json::array();
    for (std::size_t i = 0; i < unit_count; ++i)
        canvas_list.push_back({{"canvas_id", i},
                               {"connected", 1},
                               {"tray_list", nlohmann::json::array({make_tray(0), make_tray(1), make_tray(2), make_tray(3)})}});
    const nlohmann::json result = {{"error_code", 0}, {"canvas_info", {{"canvas_list", canvas_list}}}};

    CAPTURE(unit_count);
    std::vector<CanvasUnit> units;
    if (unit_count == 7) {
        CHECK(ElegooCC2PrinterAgent::parse_canvas_info(result, units) == Error::None);
        CHECK(units.size() == 7);
    } else {
        CHECK(ElegooCC2PrinterAgent::parse_canvas_info(result, units) == Error::BadResponse);
        CHECK(units.empty());
    }
}

TEST_CASE("A canvas answer without canvas_info or with error_code is rejected", "[ElegooCC2PrinterAgent]")
{
    const std::string kind = GENERATE(std::string("empty"), std::string("no_canvas_info"), std::string("nonzero_error"),
                                      std::string("missing_error_code"), std::string("non_integer_error_code"));
    CAPTURE(kind);

    nlohmann::json result;
    if (kind == "empty") {
        result = nlohmann::json::object();
    } else if (kind == "no_canvas_info") {
        result = {{"error_code", 0}};
    } else if (kind == "nonzero_error") {
        result               = nlohmann::json::parse(cc2_canvas_result_fixture);
        result["error_code"] = 5;
    } else if (kind == "missing_error_code") {
        result = nlohmann::json::parse(cc2_canvas_result_fixture);
        result.erase("error_code");
    } else {
        result               = nlohmann::json::parse(cc2_canvas_result_fixture);
        result["error_code"] = "0";
    }

    std::vector<CanvasUnit> units;
    CHECK(ElegooCC2PrinterAgent::parse_canvas_info(result, units) == Error::BadResponse);
    CHECK(units.empty());
}

TEST_CASE("Status two counts as a present spool", "[ElegooCC2PrinterAgent]")
{
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);

    CanvasUnit unit{};
    unit[0] = {2, "ELEGOO", "PLA", "PLA", "#112233", 220};

    const auto slots = ElegooCC2PrinterAgent::to_ams_slots({unit}, filaments);
    REQUIRE(slots.size() == 1);
    CHECK(slots[0][0].present);
    CHECK(slots[0][0].type == "PLA");
    CHECK(slots[0][0].color_rgba == "112233FF");
    CHECK(slots[0][0].filament_id == "OFvgE0Zh");
    CHECK(slots[0][0].nozzle_temp_max == 220);
}

TEST_CASE("An unrecognised spool stays present without a preset", "[ElegooCC2PrinterAgent]")
{
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);

    CanvasUnit unit{};
    unit[0] = {1, "ELEGOO", "RAPID PLA+", "", "#FF0000", 230};
    unit[1] = {1, "ELEGOO", "RAPID PLA+", "PLA", "", 230};
    unit[2] = {1, "ELEGOO", "RAPID PLA+", "   ", "#00FF00", 230};

    const auto slots = ElegooCC2PrinterAgent::to_ams_slots({unit}, filaments);
    REQUIRE(slots.size() == 1);

    CHECK(slots[0][0].present);
    CHECK(slots[0][0].type.empty());
    CHECK(slots[0][0].color_rgba == "FF0000FF");
    CHECK(slots[0][0].filament_id.empty());

    CHECK(slots[0][1].present);
    CHECK(slots[0][1].color_rgba.empty());
    CHECK(slots[0][1].filament_id.empty());

    CHECK(slots[0][2].present);
    CHECK(slots[0][2].type.empty());
    CHECK(slots[0][2].color_rgba == "00FF00FF");
    CHECK(slots[0][2].filament_id.empty());
}

TEST_CASE("Slot types are trimmed and uppercased and non positive nozzle temperatures are omitted", "[ElegooCC2PrinterAgent]")
{
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);

    CanvasUnit unit{};
    unit[0] = {1, "ELEGOO", "PLA", "  pla\t", "#44f1ff", -5};

    const auto slots = ElegooCC2PrinterAgent::to_ams_slots({unit}, filaments);
    REQUIRE(slots.size() == 1);
    CHECK(slots[0][0].present);
    CHECK(slots[0][0].type == "PLA");
    CHECK(slots[0][0].color_rgba == "44F1FFFF");
    CHECK(slots[0][0].filament_id == "OFvgE0Zh");
    CHECK(slots[0][0].nozzle_temp_max == 0);
}

TEST_CASE("A slot type is upper cased in its ASCII letters only, whatever the locale", "[ElegooCC2PrinterAgent]")
{
    const ScopedLatinCtype latin;
    FilamentTestCollection filaments;

    CanvasUnit unit{};
    // "pla" and U+54D1 in UTF-8: a single-byte locale would upper case the lead byte 0xE5 and break the sequence.
    unit[0] = {1, "", "", "\tpla \xE5\x93\x91 ", "#000000", 0};

    const auto slots = ElegooCC2PrinterAgent::to_ams_slots({unit}, filaments);
    REQUIRE(slots.size() == 1);
    CHECK(slots[0][0].type == "PLA \xE5\x93\x91");
}

TEST_CASE("The fixture maps slot zero to the Rapid PLA+ preset", "[ElegooCC2PrinterAgent]")
{
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);

    const nlohmann::json result = nlohmann::json::parse(cc2_canvas_result_fixture);
    std::vector<CanvasUnit> units;
    REQUIRE(ElegooCC2PrinterAgent::parse_canvas_info(result, units) == Error::None);

    const auto slots = ElegooCC2PrinterAgent::to_ams_slots(units, filaments);
    REQUIRE(slots.size() == 1);
    CHECK(slots[0][0].present);
    CHECK(slots[0][0].type == "PLA");
    CHECK(slots[0][0].filament_id == "OFkhhUS0");
    CHECK(slots[0][0].color_rgba == "000000FF");
    CHECK(slots[0][0].nozzle_temp_max == 230);
    CHECK_FALSE(slots[0][1].present);
    CHECK_FALSE(slots[0][2].present);
    CHECK_FALSE(slots[0][3].present);
}

TEST_CASE("The external spool answer gives the filament set on the printer", "[ElegooCC2PrinterAgent]")
{
    const auto spool = ElegooCC2PrinterAgent::parse_external_spool(nlohmann::json::parse(cc2_spool_result_fixture));
    REQUIRE(spool.has_value());
    CHECK(spool->brand == "ELEGOO");
    CHECK(spool->name == "PLA");
    CHECK(spool->type == "PLA");
    CHECK(spool->color == "#FFFFFF");
    // The printer reports tenths of a degree here.
    CHECK(spool->max_nozzle_temp == 230);
}

TEST_CASE("The external spool answer for TPU gives its filament in degrees", "[ElegooCC2PrinterAgent]")
{
    const auto spool = ElegooCC2PrinterAgent::parse_external_spool(nlohmann::json::parse(cc2_tpu_spool_result_fixture));
    REQUIRE(spool.has_value());
    CHECK(spool->brand == "ELEGOO");
    CHECK(spool->name == "TPU 95A");
    CHECK(spool->type == "TPU");
    CHECK(spool->color == "#DBF47A");
    CHECK(spool->max_nozzle_temp == 240);
}

TEST_CASE("An external spool temperature above 500 is in tenths of a degree and one not above 0 is none", "[ElegooCC2PrinterAgent]")
{
    const auto [reported, expected] = GENERATE(table<int, int>({{2300, 230}, {501, 50}, {500, 500}, {240, 240}, {0, 0}, {-10, 0}}));
    CAPTURE(reported);
    nlohmann::json result                           = nlohmann::json::parse(cc2_spool_result_fixture);
    result["mono_filament_info"]["max_nozzle_temp"] = reported;
    const auto spool                                = ElegooCC2PrinterAgent::parse_external_spool(result);
    REQUIRE(spool.has_value());
    CHECK(spool->max_nozzle_temp == expected);
}

TEST_CASE("An external spool answer that names no filament gives none", "[ElegooCC2PrinterAgent]")
{
    const nlohmann::json valid = nlohmann::json::parse(cc2_spool_result_fixture);
    nlohmann::json result      = valid;
    const int variant          = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
    CAPTURE(variant);
    switch (variant) {
    case 0: result["error_code"] = 1; break;
    case 1: result.erase("error_code"); break;
    case 2: result.erase("mono_filament_info"); break;
    case 3: result["mono_filament_info"] = "PLA"; break;
    case 4: result["mono_filament_info"]["filament_type"] = ""; break;
    case 5: result["mono_filament_info"]["filament_type"] = " \t "; break;
    case 6: result["mono_filament_info"]["filament_color"] = "white"; break;
    case 7: result = nlohmann::json::array({valid}); break;
    }
    CHECK_FALSE(ElegooCC2PrinterAgent::parse_external_spool(result).has_value());
}

namespace {

using mqtt_test::FakeMqttBroker;
using Session = FakeMqttBroker::Session;
using Clock   = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr const char* printer_ip = "192.168.100.10";

Slic3r::DynamicPrintConfig make_printer_config(const std::string& host, const std::string& port, const std::string& apikey)
{
    Slic3r::DynamicPrintConfig config;
    config.set_key_value("print_host", new Slic3r::ConfigOptionString(host));
    config.set_key_value("printhost_port", new Slic3r::ConfigOptionString(port));
    config.set_key_value("printhost_apikey", new Slic3r::ConfigOptionString(apikey));
    return config;
}

// What a CC2 broker answers. An empty register_error leaves the registration unanswered.
struct BrokerScript
{
    std::uint8_t connack_code  = 0;
    std::string register_error = "ok";
    std::map<int, std::vector<nlohmann::json>> responses; // By request method; a method with none is left unanswered
};

// What the broker saw, written by its thread and read after join().
struct BrokerLog
{
    std::string client_id;
    std::string user;
    std::string password;
    std::uint16_t subscribe_packet_id = 0;
    std::vector<std::pair<std::string, std::uint8_t>> subscriptions; // Filter and requested QoS
    std::vector<std::string> payloads;
    bool disconnected = false;
};

std::uint16_t read_u16(const std::vector<std::uint8_t>& body, std::size_t pos)
{ return static_cast<std::uint16_t>((body.at(pos) << 8) | body.at(pos + 1)); }

// Throws on a string that runs past the body, which fails the broker and so the test.
std::string read_mqtt_string(const std::vector<std::uint8_t>& body, std::size_t& pos)
{
    const std::size_t size = read_u16(body, pos);
    if (size > body.size() - pos - 2)
        throw std::out_of_range("MQTT string runs past the packet");
    std::string out(body.begin() + pos + 2, body.begin() + pos + 2 + size);
    pos += 2 + size;
    return out;
}

bool ends_with(const std::string& s, const std::string& suffix)
{ return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0; }

std::function<void(Session&)> cc2_broker(const BrokerScript& script, BrokerLog& log)
{
    return [script, &log](Session& session) {
        // CONNECT body: protocol name, level, flags, keepalive, then client id, user and password.
        const auto connect = session.read_packet();
        std::size_t pos    = 10;
        log.client_id      = read_mqtt_string(connect.body, pos);
        log.user           = read_mqtt_string(connect.body, pos);
        log.password       = read_mqtt_string(connect.body, pos);
        session.send({0x20, 2, 0, script.connack_code});
        if (script.connack_code != 0)
            return;
        // SUBSCRIBE body: packet id, then each filter with its requested QoS.
        const auto subscribe    = session.read_packet();
        log.subscribe_packet_id = read_u16(subscribe.body, 0);
        for (std::size_t sub_pos = 2; sub_pos < subscribe.body.size();) {
            std::string filter = read_mqtt_string(subscribe.body, sub_pos);
            log.subscriptions.emplace_back(std::move(filter), subscribe.body.at(sub_pos++));
        }
        session.send(
            {0x90, 4, static_cast<std::uint8_t>(log.subscribe_packet_id >> 8), static_cast<std::uint8_t>(log.subscribe_packet_id), 1, 1});

        const std::string prefix = "elegoo/TESTSN01/" + log.client_id + "/";
        try {
            for (;;) {
                const auto packet = session.read_packet();
                if (packet.type == 14) {
                    log.disconnected = true;
                    return;
                }
                const auto publish = Slic3r::Mqtt::parse_publish(packet);
                if (!publish)
                    continue;
                log.payloads.push_back(publish->payload);
                if (ends_with(publish->topic, "/api_register") && !script.register_error.empty()) {
                    const nlohmann::json answer = {{"client_id", log.client_id}, {"error", script.register_error}};
                    session.send(Slic3r::Mqtt::encode_publish(prefix + "register_response", answer.dump()));
                } else if (ends_with(publish->topic, "/api_request")) {
                    const auto method = nlohmann::json::parse(publish->payload, nullptr, false).value("method", 0);
                    if (const auto it = script.responses.find(method); it != script.responses.end())
                        for (const auto& response : it->second)
                            session.send(Slic3r::Mqtt::encode_publish(prefix + "api_response", response.dump()));
                }
            }
        } catch (const boost::system::system_error& error) {
            // A client past its deadline closes the connection without DISCONNECT. The platform reports that as an end of
            // file or a reset (Windows), or as a broken pipe when a write hits it. Any other error still fails the test.
            namespace asio_error = boost::asio::error;
            const auto code      = error.code();
            if (code != asio_error::eof && code != asio_error::connection_reset && code != asio_error::connection_aborted &&
                code != asio_error::broken_pipe)
                throw;
        }
    };
}

nlohmann::json canvas_response(int id, int method)
{ return {{"id", id}, {"method", method}, {"result", nlohmann::json::parse(cc2_canvas_result_fixture)}}; }

Error query(const FakeMqttBroker& broker,
            const std::string& client_id,
            nlohmann::json& result,
            nlohmann::json& spool_result,
            Clock::duration budget = 3s)
{
    return ElegooCC2PrinterAgent::query_canvas("127.0.0.1", broker.port(), "TESTSN01", "tok", client_id, Clock::now() + budget, result,
                                               spool_result);
}

struct LocalMachine
{
    Slic3r::AppConfig config;
    Slic3r::DeviceManager manager{nullptr, false, &config};
    Slic3r::MachineObject* obj = nullptr;

    explicit LocalMachine(const std::string& dev_id, const std::string& access_code = "")
    {
        Slic3r::BBLocalMachine machine;
        machine.dev_id = dev_id;
        machine.dev_ip = dev_id;
        obj            = manager.insert_local_device(machine, "lan", "free", "", access_code);
    }
};

} // namespace

// The session's reads of the external spool (at connect, after a resync, on a CANVAS plugged in or out, for the Print
// dialog) publish through the same rule as the sync's CANVAS read.
TEST_CASE("Without a CANVAS the session's external spool fills the Ext tray with its matching preset", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-session-ext-spool");
    REQUIRE(machine.obj != nullptr);
    REQUIRE(machine.obj->vt_slot.size() == 1);
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);

    ElegooCC2PrinterAgent::apply_external_spool(*machine.obj, no_canvas_result, nlohmann::json::parse(cc2_spool_result_fixture), filaments);
    const Slic3r::DevAmsTray& ext = machine.obj->vt_slot[0];
    CHECK(ext.id == std::to_string(VIRTUAL_TRAY_MAIN_ID));
    CHECK(ext.setting_id == "OFvgE0Zh");
    CHECK(ext.m_fila_type == "PLA");
    CHECK(ext.color == "FFFFFFFF");
    CHECK(ext.cols == std::vector<std::string>{"FFFFFFFF"});
    CHECK(ext.ctype == 1);
    CHECK_FALSE(ext.is_slot_placeholder);
    CHECK(ext.nozzle_temp_max == "230");

    // A failed or unanswered read (null) empties it.
    ElegooCC2PrinterAgent::apply_external_spool(*machine.obj, no_canvas_result, nullptr, filaments);
    CHECK(machine.obj->vt_slot[0].id == std::to_string(VIRTUAL_TRAY_MAIN_ID));
    CHECK(machine.obj->vt_slot[0].setting_id.empty());
    CHECK(machine.obj->vt_slot[0].m_fila_type.empty());
    CHECK(machine.obj->vt_slot[0].nozzle_temp_max.empty());
}

TEST_CASE("The session's TPU external spool answered in degrees fills the Ext tray with its preset", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-session-ext-tpu");
    REQUIRE(machine.obj != nullptr);
    auto specs = ecc2_filaments;
    specs.push_back({"Elegoo TPU 95A @ECC2", "OFqHQNoZ", "TPU", "Elegoo", true});
    FilamentTestCollection filaments;
    populate(filaments, specs);

    // The live TPU 95A answered max_nozzle_temp 240, in degrees, where PLA answered 2300.
    ElegooCC2PrinterAgent::apply_external_spool(*machine.obj, no_canvas_result, nlohmann::json::parse(cc2_tpu_spool_result_fixture),
                                                filaments);
    const auto& ext = machine.obj->vt_slot.at(0);
    CHECK(ext.setting_id == "OFqHQNoZ");
    CHECK(ext.m_fila_type == "TPU");
    CHECK(ext.color == "DBF47AFF");
    CHECK(ext.nozzle_temp_max == "240");
}

TEST_CASE("The session's external spool leaves the Ext tray empty while a CANVAS is connected or not known", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-session-ext-canvas");
    REQUIRE(machine.obj != nullptr);
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);
    const nlohmann::json spool = nlohmann::json::parse(cc2_spool_result_fixture);
    ElegooCC2PrinterAgent::apply_external_spool(*machine.obj, no_canvas_result, spool, filaments);
    REQUIRE(machine.obj->vt_slot.at(0).setting_id == "OFvgE0Zh");

    // The printer answers 1061 with the set filament whether a CANVAS is connected or not; a null CANVAS state is a
    // session that has no CANVAS list yet.
    const bool connected = GENERATE(true, false);
    CAPTURE(connected);
    ElegooCC2PrinterAgent::apply_external_spool(*machine.obj, connected ? nlohmann::json::parse(cc2_canvas_result_fixture) : nlohmann::json(),
                                                spool, filaments);
    const auto& ext = machine.obj->vt_slot.at(0);
    CHECK(ext.id == "255");
    CHECK(ext.setting_id.empty());
    CHECK(ext.m_fila_type.empty());
    CHECK(ext.color.empty());
    CHECK(ext.ctype == 0);
}

TEST_CASE("A failed session CANVAS read empties a filled Ext tray and withdraws the readiness", "[ElegooCC2PrinterAgent]")
{
    // Ext filled without a CANVAS, then a CANVAS read of the session fails, with no external spool answer after it.
    LocalMachine machine("cc2-session-ext-unknown");
    REQUIRE(machine.obj != nullptr);
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);
    REQUIRE(ElegooCC2PrinterAgent::apply_canvas_result(*machine.obj, no_canvas_result, nlohmann::json::parse(cc2_spool_result_fixture),
                                                       filaments) == Error::None);
    REQUIRE(machine.obj->vt_slot.at(0).setting_id == "OFvgE0Zh");

    ElegooCC2PrinterAgent::mark_canvas_unknown(*machine.obj);
    CHECK_FALSE(machine.obj->is_filament_snapshot_ready());
    const auto& ext = machine.obj->vt_slot.at(0);
    CHECK(ext.id == "255");
    CHECK(ext.setting_id.empty());
    CHECK(ext.m_fila_type.empty());
    CHECK(ext.color.empty());
    CHECK(ext.nozzle_temp_max.empty());
}

TEST_CASE("Without a CANVAS a plate filament of the external spool's type maps to the Ext tray", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-external-spool-mapping");
    REQUIRE(machine.obj != nullptr);
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);
    ElegooCC2PrinterAgent::apply_external_spool(*machine.obj, no_canvas_result, nlohmann::json::parse(cc2_spool_result_fixture), filaments);
    Slic3r::FilamentInfo pla;
    pla.type  = "PLA";
    pla.color = "#FFFFFFFF";
    std::vector<Slic3r::FilamentInfo> result;
    // A single nozzle with no AMS slots, as the Print dialog maps it (SelectMachineDialog::do_ams_mapping).
    std::vector<bool> map_opt(4, false);
    map_opt[Slic3r::MappingOption::USE_RIGHT_EXT] = true;
    Slic3r::DevMappingUtil::ams_filament_mapping(machine.obj, {pla}, result, map_opt);
    REQUIRE(result.size() == 1);
    CHECK(result[0].ams_id == std::to_string(VIRTUAL_TRAY_MAIN_ID));
    // The type the Print dialog compares with the plate's to warn of an unknown external filament.
    CHECK(result[0].type == "PLA");
}

TEST_CASE("A CC2 preset with a host yields a target bound to its device id", "[ElegooCC2PrinterAgent]")
{
    const auto config = make_printer_config(printer_ip, "", "abc");
    const auto target = ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id,
                                                              Slic3r::MachineObject::dev_id_from_address(printer_ip, ""));
    REQUIRE(target.has_value());
    CHECK(target->host == printer_ip);
    CHECK(target->token == "abc");
}

TEST_CASE("The agent accepts the model id of the Centauri Carbon 2 system profile", "[ElegooCC2PrinterAgent]")
{
    std::ifstream profile(std::string(PROFILES_DIR) + "/Elegoo/machine/ECC2/Elegoo Centauri Carbon 2.json");
    REQUIRE(profile.is_open());
    const std::string model_id = nlohmann::json::parse(profile).at("model_id").get<std::string>();

    const auto config = make_printer_config(printer_ip, "", "abc");
    CHECK(ElegooCC2PrinterAgent::resolve_target(config, model_id, Slic3r::MachineObject::dev_id_from_address(printer_ip, "")).has_value());
}

TEST_CASE("An empty access code falls back to the ElegooLink default", "[ElegooCC2PrinterAgent]")
{
    const auto config = make_printer_config(printer_ip, "", "");
    const auto target = ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id,
                                                              Slic3r::MachineObject::dev_id_from_address(printer_ip, ""));
    REQUIRE(target.has_value());
    CHECK(target->token == "123456");
}

TEST_CASE("A preset for another model yields no target", "[ElegooCC2PrinterAgent]")
{
    const auto config = make_printer_config(printer_ip, "", "abc");
    CHECK_FALSE(ElegooCC2PrinterAgent::resolve_target(config, "Elegoo-C2", Slic3r::MachineObject::dev_id_from_address(printer_ip, "")));
}

TEST_CASE("A device id that does not belong to the preset yields no target", "[ElegooCC2PrinterAgent]")
{
    const auto config = make_printer_config(printer_ip, "", "abc");
    CHECK_FALSE(
        ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id, Slic3r::MachineObject::dev_id_from_address("192.168.100.11", "")));
}

TEST_CASE("A host with a scheme, a path and a port yields the bare host and that port", "[ElegooCC2PrinterAgent]")
{
    const std::string print_host = "http://192.168.100.10:8080/index.html";
    const auto config            = make_printer_config(print_host, "", "abc");
    const auto target            = ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id,
                                                                         Slic3r::MachineObject::dev_id_from_address(print_host, ""));
    REQUIRE(target.has_value());
    CHECK(target->host == printer_ip);
    CHECK(target->http_port == "8080");
}

TEST_CASE("The preset port overrides a port written into the host", "[ElegooCC2PrinterAgent]")
{
    const std::string print_host = "192.168.100.10:8080";
    const auto config            = make_printer_config(print_host, "3030", "abc");
    const auto target            = ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id,
                                                                         Slic3r::MachineObject::dev_id_from_address(print_host, "3030"));
    REQUIRE(target.has_value());
    CHECK(target->host == printer_ip);
    CHECK(target->http_port == "3030");
}

TEST_CASE("A host that is not a plain name or IPv4 address yields no target", "[ElegooCC2PrinterAgent]")
{
    const std::string print_host = GENERATE(as<std::string>{}, "192.168.100.10?token=abc", "user@192.168.100.10", "[fe80::1]:80",
                                            "192.168.100.10:80a", "192.168.100.10:", "", "http://", "http://192.168.100.10/path?X-Token=x",
                                            "http://192.168.100.10/path#X-Token=x", "http://192.168.100.10/path@x");
    CAPTURE(print_host);
    const auto config = make_printer_config(print_host, "", "abc");
    CHECK_FALSE(ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id, Slic3r::MachineObject::dev_id_from_address(print_host, "")));
}

TEST_CASE("A host with an explicit https scheme yields no target", "[ElegooCC2PrinterAgent]")
{
    // The agent speaks plain HTTP and WebSocket only, and must not send the access code unencrypted to a secure address.
    const std::string print_host = GENERATE(as<std::string>{}, "https://192.168.100.10", "https://192.168.100.10:8443/index.html",
                                            "HTTPS://192.168.100.10");
    CAPTURE(print_host);
    const auto config = make_printer_config(print_host, "", "abc");
    CHECK_FALSE(ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id, Slic3r::MachineObject::dev_id_from_address(print_host, "")));
}

TEST_CASE("A host with a byte outside ASCII yields no target", "[ElegooCC2PrinterAgent]")
{
    // A single-byte locale classifies such bytes as letters, so the check must not depend on the locale.
    const ScopedLatinCtype latin;
    const std::string print_host = "printer\xE9.local";
    const auto config            = make_printer_config(print_host, "", "abc");
    CHECK_FALSE(ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id, Slic3r::MachineObject::dev_id_from_address(print_host, "")));
}

TEST_CASE("A preset port that is not a number yields no target", "[ElegooCC2PrinterAgent]")
{
    const auto config = make_printer_config(printer_ip, "80/x", "abc");
    CHECK_FALSE(ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id, Slic3r::MachineObject::dev_id_from_address(printer_ip, "80/x")));
}

TEST_CASE("A config without the host keys yields no target", "[ElegooCC2PrinterAgent]")
{
    const Slic3r::DynamicPrintConfig config;
    CHECK_FALSE(ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id, ""));
    CHECK_FALSE(ElegooCC2PrinterAgent::resolve_target(config, cc2_model_id, printer_ip));
}

TEST_CASE("A printer preset without a printer model has no model id", "[ElegooCC2PrinterAgent]")
{
    Slic3r::Preset printer(Slic3r::Preset::TYPE_PRINTER, "CC2");
    CHECK_FALSE(ElegooCC2PrinterAgent::printer_model_id(printer, nullptr));
    printer.config.set_key_value("printer_model", new Slic3r::ConfigOptionString("Elegoo Centauri Carbon 2"));
    CHECK(ElegooCC2PrinterAgent::printer_model_id(printer, nullptr).has_value());
}

TEST_CASE("The query registers, reads CANVAS, then disconnects", "[ElegooCC2PrinterAgent]")
{
    BrokerLog log;
    BrokerScript script;
    script.responses[2005] = {canvas_response(1, 2005)};
    FakeMqttBroker broker(cc2_broker(script, log));

    nlohmann::json result;
    nlohmann::json spool;
    CHECK(query(broker, "orcaabc123", result, spool) == Error::None);
    broker.join();

    CHECK(result.contains("canvas_info"));
    // A connected CANVAS needs no external spool read.
    CHECK(spool.is_null());
    CHECK(broker.published_topics() == std::vector<std::string>{"elegoo/TESTSN01/api_register", "elegoo/TESTSN01/orcaabc123/api_request"});
    CHECK(log.client_id == "orcaabc123");
    CHECK(log.user == "elegoo");
    CHECK(log.password == "tok");
    CHECK(log.subscribe_packet_id != 0);
    CHECK(log.subscriptions == std::vector<std::pair<std::string, std::uint8_t>>{{"elegoo/TESTSN01/orcaabc123/register_response", 1},
                                                                                 {"elegoo/TESTSN01/orcaabc123/api_response", 1}});
    REQUIRE(log.payloads.size() == 2);
    const auto registration = nlohmann::json::parse(log.payloads[0]);
    CHECK(registration.at("client_id") == "orcaabc123");
    CHECK(registration.at("request_id") == "orcaabc123");
    for (const auto& payload : log.payloads) {
        CAPTURE(payload);
        CHECK(nlohmann::json::parse(payload).value("method", 0) != 1048);
    }
    CHECK(nlohmann::json::parse(log.payloads[1]) == nlohmann::json{{"id", 1}, {"method", 2005}});
    CHECK(log.disconnected);
}

TEST_CASE("Already registered is accepted", "[ElegooCC2PrinterAgent]")
{
    BrokerLog log;
    BrokerScript script;
    script.register_error = "already registered";
    script.responses[2005] = {canvas_response(1, 2005)};
    FakeMqttBroker broker(cc2_broker(script, log));

    nlohmann::json result;
    nlohmann::json spool;
    CHECK(query(broker, "orcaabc123", result, spool) == Error::None);
    broker.join();
    CHECK(result.contains("canvas_info"));
}

TEST_CASE("A too-many-clients answer fails without retrying", "[ElegooCC2PrinterAgent]")
{
    BrokerLog log;
    BrokerScript script;
    script.register_error = "too many clients";
    script.responses[2005] = {canvas_response(1, 2005)};
    FakeMqttBroker broker(cc2_broker(script, log));

    nlohmann::json result;
    nlohmann::json spool;
    CHECK(query(broker, "orcaabc123", result, spool) == Error::TooManyClients);
    broker.join();
    CHECK(broker.published_topics() == std::vector<std::string>{"elegoo/TESTSN01/api_register"});
}

TEST_CASE("A response with another id or method is ignored until the right one arrives", "[ElegooCC2PrinterAgent]")
{
    BrokerLog log;
    BrokerScript script;
    auto expected                = canvas_response(1, 2005);
    expected["result"]["marker"] = "expected";
    script.responses[2005]       = {canvas_response(7, 2005), canvas_response(1, 2004), expected};
    FakeMqttBroker broker(cc2_broker(script, log));

    nlohmann::json result;
    nlohmann::json spool;
    CHECK(query(broker, "orcaabc123", result, spool) == Error::None);
    broker.join();
    CHECK(result.value("marker", "") == "expected");
}

TEST_CASE("A wrong password is an MQTT rejection", "[ElegooCC2PrinterAgent]")
{
    BrokerLog log;
    BrokerScript script;
    script.connack_code = 5;
    FakeMqttBroker broker(cc2_broker(script, log));

    // A result left from an earlier query must not survive a failed one.
    nlohmann::json result = {{"stale", true}};
    nlohmann::json spool  = {{"stale", true}};
    CHECK(query(broker, "orcaabc123", result, spool) == Error::MqttRejected);
    CHECK(result.is_null());
    CHECK(spool.is_null());
}

TEST_CASE("A silent printer makes the query time out within the budget", "[ElegooCC2PrinterAgent]")
{
    BrokerLog log;
    BrokerScript script;
    script.register_error.clear();
    FakeMqttBroker broker(cc2_broker(script, log));

    nlohmann::json result;
    nlohmann::json spool;
    const auto start = Clock::now();
    CHECK(query(broker, "orcaabc123", result, spool, 500ms) == Error::Timeout);
    CHECK(Clock::now() - start < 1500ms);
}

TEST_CASE("Without a CANVAS the query also reads the external spool in the same session", "[ElegooCC2PrinterAgent]")
{
    BrokerLog log;
    BrokerScript script;
    script.responses[2005] = {{{"id", 1}, {"method", 2005}, {"result", no_canvas_result}}};
    script.responses[1061] = {{{"id", 2}, {"method", 1061}, {"result", nlohmann::json::parse(cc2_spool_result_fixture)}}};
    FakeMqttBroker broker(cc2_broker(script, log));

    nlohmann::json result;
    nlohmann::json spool;
    CHECK(query(broker, "orcaabc123", result, spool) == Error::None);
    broker.join();

    CHECK(result == no_canvas_result);
    CHECK(spool.contains("mono_filament_info"));
    REQUIRE(log.payloads.size() == 3);
    CHECK(nlohmann::json::parse(log.payloads[0]).at("client_id") == "orcaabc123");
    CHECK(nlohmann::json::parse(log.payloads[1]) == nlohmann::json{{"id", 1}, {"method", 2005}});
    CHECK(nlohmann::json::parse(log.payloads[2]) == nlohmann::json{{"id", 2}, {"method", 1061}});
    CHECK(log.disconnected);
}

TEST_CASE("An unanswered external spool read leaves the spool unknown and the query successful", "[ElegooCC2PrinterAgent]")
{
    BrokerLog log;
    BrokerScript script;
    script.responses[2005] = {{{"id", 1}, {"method", 2005}, {"result", no_canvas_result}}};
    FakeMqttBroker broker(cc2_broker(script, log));

    nlohmann::json result;
    nlohmann::json spool = {{"stale", true}};
    const auto start     = Clock::now();
    CHECK(query(broker, "orcaabc123", result, spool, 500ms) == Error::None);
    CHECK(Clock::now() - start < 1500ms);
    broker.join();

    CHECK(result == no_canvas_result);
    CHECK(spool.is_null());
    REQUIRE(log.payloads.size() == 3);
    CHECK(nlohmann::json::parse(log.payloads[2]) == nlohmann::json{{"id", 2}, {"method", 1061}});
}

TEST_CASE("A refused external spool read leaves the spool unknown and the CANVAS answer intact", "[ElegooCC2PrinterAgent]")
{
    const nlohmann::json refusal = GENERATE(nlohmann::json{{"error_code", 1}},
                                            nlohmann::json{{"mono_filament_info",
                                                            nlohmann::json::parse(cc2_spool_result_fixture).at("mono_filament_info")}});
    CAPTURE(refusal);
    BrokerLog log;
    BrokerScript script;
    script.responses[2005] = {{{"id", 1}, {"method", 2005}, {"result", no_canvas_result}}};
    script.responses[1061] = {{{"id", 2}, {"method", 1061}, {"result", refusal}}};
    FakeMqttBroker broker(cc2_broker(script, log));

    nlohmann::json result;
    nlohmann::json spool;
    CHECK(query(broker, "orcaabc123", result, spool) == Error::None);
    broker.join();

    CHECK(result == no_canvas_result);
    CHECK(spool.is_null());
    CHECK(log.payloads.size() == 3);
}

TEST_CASE("A snapshot makes the machine ready for filament sync without status data", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-snapshot");
    REQUIRE(machine.obj != nullptr);
    CHECK_FALSE(machine.obj->is_filament_info_ready());

    ElegooCC2PrinterAgent::mark_snapshot_ready(*machine.obj);

    CHECK(machine.obj->is_filament_info_ready());
    CHECK_FALSE(machine.obj->is_info_ready());
    CHECK(machine.obj->printer_type == cc2_model_id);
    CHECK(machine.obj->m_push_count == 0);
    CHECK(machine.obj->module_vers.empty());
}

TEST_CASE("A failed read after a successful one clears the snapshot readiness and keeps the trays", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-failed-read");
    REQUIRE(machine.obj != nullptr);

    auto doc = Slic3r::FilamentSync::build_ams_print_json(
        {{Slic3r::FilamentSync::AmsSlot{true, "PLA", "000000FF", "OFkhhUS0", 230}, {}, {}, {}}});
    // ParseV1_0 resolves these fields through wxGetApp().preset_bundle, even for empty trays.
    for (auto& tray : doc.at("ams").at("ams").at(0).at("tray")) {
        tray.erase("tray_info_idx");
        tray.erase("tray_type");
    }
    const auto system = machine.obj->GetFilaSystem();
    Slic3r::DevFilaSystemParser::ParseV1_0(doc, machine.obj, system.get(), false);
    ElegooCC2PrinterAgent::mark_snapshot_ready(*machine.obj);

    ElegooCC2PrinterAgent::mark_snapshot_failed(*machine.obj);

    CHECK_FALSE(machine.obj->is_filament_info_ready());
    // With no push the empty-list message stays "not connected" rather than "no filament system".
    CHECK(machine.obj->m_push_count == 0);
    const auto* unit = system->GetAmsById("0");
    REQUIRE(unit != nullptr);
    const auto* tray = unit->GetTray("0");
    REQUIRE(tray != nullptr);
    CHECK(tray->is_exists);
}

TEST_CASE("A printer without a connected CANVAS unit gives a ready, empty filament system", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-no-canvas");
    REQUIRE(machine.obj != nullptr);

    // A unit from an earlier read, before the CANVAS was unplugged.
    auto doc = Slic3r::FilamentSync::build_ams_print_json(
        {{Slic3r::FilamentSync::AmsSlot{true, "PLA", "000000FF", "OFkhhUS0", 230}, {}, {}, {}}});
    // ParseV1_0 resolves these fields through wxGetApp().preset_bundle, even for empty trays.
    for (auto& tray : doc.at("ams").at("ams").at(0).at("tray")) {
        tray.erase("tray_info_idx");
        tray.erase("tray_type");
    }
    const auto system = machine.obj->GetFilaSystem();
    Slic3r::DevFilaSystemParser::ParseV1_0(doc, machine.obj, system.get(), false);
    REQUIRE(system->GetAmsById("0") != nullptr);

    FilamentTestCollection filaments;
    CHECK(ElegooCC2PrinterAgent::apply_canvas_result(*machine.obj, no_canvas_result, nullptr, filaments) == Error::None);

    // The empty CANVAS snapshot is ready without any status push, so the sync treats the printer as reachable, not as unconnected.
    CHECK(machine.obj->is_filament_snapshot_ready());
    CHECK(machine.obj->m_push_count == 0);
    CHECK(system->GetAmsById("0") == nullptr);
}

TEST_CASE("A malformed CANVAS answer publishes nothing", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-bad-canvas");
    REQUIRE(machine.obj != nullptr);

    // A unit from an earlier read, which a malformed answer must leave alone.
    auto doc = Slic3r::FilamentSync::build_ams_print_json(
        {{Slic3r::FilamentSync::AmsSlot{true, "PLA", "000000FF", "OFkhhUS0", 230}, {}, {}, {}}});
    // ParseV1_0 resolves these fields through wxGetApp().preset_bundle, even for empty trays.
    for (auto& tray : doc.at("ams").at("ams").at(0).at("tray")) {
        tray.erase("tray_info_idx");
        tray.erase("tray_type");
    }
    const auto system = machine.obj->GetFilaSystem();
    Slic3r::DevFilaSystemParser::ParseV1_0(doc, machine.obj, system.get(), false);
    REQUIRE(system->GetAmsById("0") != nullptr);

    FilamentTestCollection filaments;
    CHECK(ElegooCC2PrinterAgent::apply_canvas_result(*machine.obj, {{"error_code", 0}}, nullptr, filaments) == Error::BadResponse);
    CHECK_FALSE(machine.obj->is_filament_snapshot_ready());
    CHECK(system->GetAmsById("0") != nullptr);
}

TEST_CASE("Without a CANVAS the external spool fills the Ext tray with its matching preset", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-ext-spool");
    REQUIRE(machine.obj != nullptr);
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);

    CHECK(ElegooCC2PrinterAgent::apply_canvas_result(*machine.obj, no_canvas_result, nlohmann::json::parse(cc2_spool_result_fixture),
                                                     filaments) == Error::None);

    REQUIRE(machine.obj->vt_slot.size() == 1);
    const auto& ext = machine.obj->vt_slot[0];
    CHECK(ext.id == "255");
    CHECK(ext.setting_id == "OFvgE0Zh");
    CHECK(ext.m_fila_type == "PLA");
    CHECK(ext.color == "FFFFFFFF");
    CHECK(ext.cols == std::vector<std::string>{"FFFFFFFF"});
    CHECK(ext.ctype == 1);
    CHECK_FALSE(ext.is_slot_placeholder);
    CHECK(ext.nozzle_temp_max == "230");
    CHECK(machine.obj->is_filament_snapshot_ready());
    CHECK(machine.obj->m_push_count == 0);
}

TEST_CASE("Without a CANVAS a TPU set for the external spool fills the Ext tray with its preset", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-ext-tpu");
    REQUIRE(machine.obj != nullptr);
    auto specs = ecc2_filaments;
    specs.push_back({"Elegoo TPU 95A @ECC2", "OFqHQNoZ", "TPU", "Elegoo", true});
    FilamentTestCollection filaments;
    populate(filaments, specs);

    CHECK(ElegooCC2PrinterAgent::apply_canvas_result(*machine.obj, no_canvas_result, nlohmann::json::parse(cc2_tpu_spool_result_fixture),
                                                     filaments) == Error::None);

    const auto& ext = machine.obj->vt_slot.at(0);
    CHECK(ext.setting_id == "OFqHQNoZ");
    CHECK(ext.m_fila_type == "TPU");
    CHECK(ext.color == "DBF47AFF");
    CHECK(ext.nozzle_temp_max == "240");
    CHECK_FALSE(ext.is_slot_placeholder);
}

TEST_CASE("An external spool no preset matches keeps its type and colour without a preset or a placeholder", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-ext-unknown");
    REQUIRE(machine.obj != nullptr);
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);

    nlohmann::json spool                          = nlohmann::json::parse(cc2_spool_result_fixture);
    spool["mono_filament_info"]["filament_type"]  = "TPU";
    spool["mono_filament_info"]["filament_color"] = "#FF0000";
    CHECK(ElegooCC2PrinterAgent::apply_canvas_result(*machine.obj, no_canvas_result, spool, filaments) == Error::None);

    const auto& ext = machine.obj->vt_slot.at(0);
    CHECK(ext.setting_id.empty());
    CHECK(ext.m_fila_type == "TPU");
    CHECK(ext.color == "FF0000FF");
    CHECK_FALSE(ext.is_slot_placeholder);
}

TEST_CASE("Without a CANVAS or a spool set on the printer the Ext tray stays empty", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-ext-none");
    REQUIRE(machine.obj != nullptr);
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);

    CHECK(ElegooCC2PrinterAgent::apply_canvas_result(*machine.obj, no_canvas_result, nullptr, filaments) == Error::None);

    REQUIRE(machine.obj->vt_slot.size() == 1);
    CHECK(machine.obj->vt_slot[0].id == "255");
    CHECK(machine.obj->vt_slot[0].setting_id.empty());
    CHECK(machine.obj->vt_slot[0].m_fila_type.empty());
    CHECK(machine.obj->vt_slot[0].color.empty());
    CHECK(machine.obj->is_filament_snapshot_ready());
}

TEST_CASE("A filled Ext tray is emptied again once a CANVAS is back, whatever the spool answer", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-ext-replug");
    REQUIRE(machine.obj != nullptr);
    FilamentTestCollection filaments;
    populate(filaments, ecc2_filaments);
    const nlohmann::json spool = nlohmann::json::parse(cc2_spool_result_fixture);
    REQUIRE(ElegooCC2PrinterAgent::apply_canvas_result(*machine.obj, no_canvas_result, spool, filaments) == Error::None);
    REQUIRE(machine.obj->vt_slot.at(0).setting_id == "OFvgE0Zh");

    // The CANVAS unit that comes back. ParseV1_0 reaches wxGetApp() for every tray it updates, so its trays are held: the
    // test covers the Ext tray, not the CANVAS slots.
    auto doc = Slic3r::FilamentSync::build_ams_print_json(
        {{Slic3r::FilamentSync::AmsSlot{true, "PLA", "000000FF", "OFkhhUS0", 230}, {}, {}, {}}});
    for (auto& tray : doc.at("ams").at("ams").at(0).at("tray")) {
        tray.erase("tray_info_idx");
        tray.erase("tray_type");
    }
    const auto system = machine.obj->GetFilaSystem();
    Slic3r::DevFilaSystemParser::ParseV1_0(doc, machine.obj, system.get(), false);
    const auto* unit = system->GetAmsById("0");
    REQUIRE(unit != nullptr);
    REQUIRE(unit->GetTrays().size() == 4);
    for (const auto& tray : unit->GetTrays())
        tray.second->set_hold_count();

    // A valid spool answer, as a stale one would be, must not count with a CANVAS connected.
    CHECK(ElegooCC2PrinterAgent::apply_canvas_result(*machine.obj, nlohmann::json::parse(cc2_canvas_result_fixture), spool, filaments) ==
          Error::None);

    REQUIRE(machine.obj->vt_slot.size() == 1);
    const auto& ext = machine.obj->vt_slot[0];
    CHECK(ext.id == "255");
    CHECK(ext.setting_id.empty());
    CHECK(ext.m_fila_type.empty());
    CHECK(ext.color.empty());
    CHECK(ext.cols.empty());
    CHECK(ext.ctype == 0);
    CHECK_FALSE(ext.is_slot_placeholder);
    CHECK(ext.nozzle_temp_max.empty());
}

TEST_CASE("A snapshot satisfies the checks Sidebar::sync_ams_list runs after the fetch", "[ElegooCC2PrinterAgent]")
{
    LocalMachine machine("cc2-sync-checks");
    REQUIRE(machine.obj != nullptr);

    ElegooCC2PrinterAgent::mark_snapshot_ready(*machine.obj);

    CHECK(machine.obj->get_show_printer_type() == cc2_model_id);
    REQUIRE(machine.obj->GetExtderSystem() != nullptr);
    // The agent does not report a nozzle diameter, so any preset diameter matches.
    CHECK(machine.obj->GetExtderSystem()->NozzleDiameterMatchesOrUnknown(0, 0.4f));
    CHECK(Slic3r::DevPrinterConfigUtil::is_printer_model_compatible(cc2_model_id, *machine.obj));
    CHECK(machine.obj->is_lan_mode_printer());
}

TEST_CASE("A device inserted the way select_machine does is selectable for the CC2 agent", "[ElegooCC2PrinterAgent]")
{
    const std::string dev_id = Slic3r::MachineObject::dev_id_from_address(printer_ip, "");
    LocalMachine machine(dev_id, "88888888");
    REQUIRE(machine.obj != nullptr);
    // A live agent stamps its id on insertion; the manager here has none.
    const std::string agent_id    = ElegooCC2PrinterAgent::get_agent_info_static().id;
    machine.obj->printer_agent_id = agent_id;

    const auto machines = machine.manager.get_my_machine_list(agent_id);
    CHECK(machines.count(dev_id) == 1);
}

TEST_CASE("Unsupported operations say so instead of succeeding", "[ElegooCC2PrinterAgent]")
{
    ElegooCC2PrinterAgent agent("");
    Slic3r::PrintParams params;
    Slic3r::detectResult detect;
    CHECK(agent.send_message("dev", "{}", 0, 0) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    CHECK(agent.send_message_to_printer("dev", "{}", 0, 0) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    CHECK(agent.bind_detect(printer_ip, "secure", detect) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    CHECK(agent.start_print(params, nullptr, nullptr, nullptr) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    CHECK(agent.start_local_print_with_record(params, nullptr, nullptr, nullptr) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    CHECK(agent.start_send_gcode_to_sdcard(params, nullptr, nullptr, nullptr) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    CHECK(agent.start_local_print(params, nullptr, nullptr) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    CHECK(agent.start_sdcard_print(params, nullptr, nullptr) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
}

TEST_CASE("Connecting succeeds at once without a network session or a callback", "[ElegooCC2PrinterAgent]")
{
    ElegooCC2PrinterAgent agent("");
    bool called = false;
    CHECK(agent.set_on_local_connect_fn([&](int, std::string, std::string) { called = true; }) == 0);
    CHECK(agent.set_on_printer_connected_fn([&](std::string) { called = true; }) == 0);
    CHECK(agent.set_on_ssdp_msg_fn([&](std::string) { called = true; }) == 0);
    CHECK(agent.set_on_subscribe_failure_fn([&](std::string) { called = true; }) == 0);
    CHECK(agent.set_on_message_fn([&](std::string, std::string) { called = true; }) == 0);
    CHECK(agent.set_on_user_message_fn([&](std::string, std::string) { called = true; }) == 0);
    CHECK(agent.set_on_local_message_fn([&](std::string, std::string) { called = true; }) == 0);
    CHECK(agent.set_queue_on_main_fn([&](std::function<void()>) { called = true; }) == 0);
    CHECK(agent.set_server_callback([&](std::string, int) { called = true; }) == 0);

    Slic3r::PrinterConnectionParams params;
    params.dev_id    = printer_ip;
    params.host      = printer_ip;
    params.password  = "88888888";
    const auto start = Clock::now();
    CHECK(agent.connect_printer(params) == BAMBU_NETWORK_SUCCESS);
    CHECK(Clock::now() - start < 100ms);
    CHECK_FALSE(called);
    CHECK(agent.disconnect_printer() == BAMBU_NETWORK_SUCCESS);
    CHECK(agent.start_discovery(true, false));
    CHECK(agent.set_user_selected_machine(printer_ip) == 0);
    CHECK(agent.get_user_selected_machine() == printer_ip);
}

TEST_CASE("The client id comes from the installation id, so a restart reuses its registration", "[ElegooCC2PrinterAgent]")
{
    const std::string install_id = "3F2A9C1B-77de-4e1a-9b0c-5d6e7f809a1b";
    CHECK(ElegooCC2PrinterAgent::client_id_for(install_id) == "orca3f2a9c");
    CHECK(ElegooCC2PrinterAgent::client_id_for(install_id) == ElegooCC2PrinterAgent::client_id_for(install_id));
    CHECK(ElegooCC2PrinterAgent::client_id_for("a1-b2-c3-d4") == "orcaa1b2c3");

    // Without six hex digits to use, the id is random but has the same shape.
    for (const std::string missing : {"", "xyz", "12345"}) {
        const std::string id = ElegooCC2PrinterAgent::client_id_for(missing);
        CHECK(id.size() == 10);
        CHECK(id.rfind("orca", 0) == 0);
        CHECK(id.find_first_not_of("0123456789abcdef", 4) == std::string::npos);
    }
}

TEST_CASE("The agent pulls filament info and identifies itself as elegoo_cc2", "[ElegooCC2PrinterAgent]")
{
    ElegooCC2PrinterAgent agent("");
    CHECK(agent.get_filament_sync_mode() == Slic3r::FilamentSyncMode::pull);
    CHECK(agent.get_agent_info().id == "elegoo_cc2");
}

TEST_CASE("The factory creates the CC2 agent by its id", "[ElegooCC2PrinterAgent]")
{
    // create_printer_agent_by_id caches the agent; drop it so later tests start clean.
    struct CacheGuard
    {
        ~CacheGuard() { Slic3r::NetworkAgentFactory::clear_printer_agent_cache(); }
    } cache_guard;
    Slic3r::NetworkAgentFactory::register_all_agents();
    CHECK(Slic3r::NetworkAgentFactory::get_printer_agent_info(Slic3r::ELEGOO_CC2_PRINTER_AGENT_ID) != nullptr);
    const auto agent = Slic3r::NetworkAgentFactory::create_printer_agent_by_id("elegoo_cc2", nullptr, "");
    REQUIRE(agent != nullptr);
    CHECK(agent->get_agent_info().id == "elegoo_cc2");
}

namespace {

using HttpServer               = http_test::FakeHttpServer;
using log_test::LogCapture;
constexpr char agent_dev_id[]  = "cc2-agent";
constexpr char pause_failed[]  = "The printer did not pause the print.";
constexpr char not_answered[]  = "The printer did not answer in time.";

template<class Predicate> bool until(Predicate condition, std::chrono::milliseconds timeout = 3s)
{
    const auto end = Clock::now() + timeout;
    while (!condition() && Clock::now() < end)
        std::this_thread::sleep_for(2ms);
    return condition();
}

nlohmann::json idle_status()
{ return {{"machine_status", {{"status", 1}, {"sub_status", 0}}}, {"print_status", {{"uuid", ""}, {"filename", ""}}}}; }

// A CC2 that the agent reaches over HTTP and MQTT: its script is set before the servers start, the rest is shared with
// the broker thread under the mutex.
struct FakePrinter
{
    unsigned unauthorized_requests = 0; // the first n /system/info requests answer 401
    std::string machine_model      = "Centauri Carbon 2";
    std::string registration       = "ok";
    std::atomic<unsigned> full_for{0}, registrations{0}; // the first full_for registrations answer "too many clients"
    bool answer_full               = true; // false leaves 1002 unanswered, so the session never becomes ready
    // The result for pause, resume and stop; nullopt leaves them unanswered.
    std::optional<nlohmann::json> job_command_result = nlohmann::json{{"error_code", 0}};
    std::atomic<bool> refuse_canvas{false}; // later CANVAS reads answer with an error code
    // Called on the HTTP thread with the index of each upload chunk; nullopt accepts the chunk.
    std::function<std::optional<HttpServer::Response>(std::size_t)> on_put;
    std::atomic<std::size_t> puts{0};
    std::atomic<bool> other_serial{false}; // /system/info reports another CC2
    std::atomic<bool> refuse_token{false}; // /system/info answers 401
    std::atomic<bool> silent_canvas{false}; // CANVAS reads go unanswered
    std::atomic<bool> silent_spool{false};  // external spool reads (1061) go unanswered
    std::atomic<bool> drop_on_canvas{false}; // the next CANVAS read closes the connection instead of an answer
    // While set, /system/info answers and CANVAS answers wait (held reports that one waits); a start sets
    // hold_canvas when hold_canvas_after_start is set.
    std::atomic<bool> hold_info{false}, info_held{false}, hold_canvas{false}, canvas_held{false}, hold_canvas_after_start{false};
    std::atomic<unsigned> filing_reads{0};  // full statuses answered with status 11
    // The next delta skips an id; the next full status then waits while hold_full is set (full_held reports that).
    std::atomic<bool> gap_next_delta{false}, hold_full{false}, full_held{false};
    std::atomic<bool> drop_full{false}; // the next full status read goes unanswered
    // After an upload, the second full status is answered this much later, with Idle.
    std::chrono::milliseconds idle_late{0};

    // Guarded by the mutex below. What 1002 reports, the CANVAS (2005), the file's filament list (1046), the storage
    // (1048; nullopt leaves it unanswered) and the answers to 1020 in turn (nullopt leaves one unanswered; none left
    // answers error code 0). A status after the upload or after a start replaces the full status when either arrives.
    nlohmann::json full = {{"machine_status", {{"status", 2}, {"sub_status", 0}}},
                           {"print_status", {{"uuid", "job-A"}, {"filename", "a.gcode"}}}};
    nlohmann::json canvas    = nlohmann::json::parse(cc2_canvas_result_fixture);
    nlohmann::json color_map = nlohmann::json::parse(R"([{"t":0,"color":"#000000","name":"PLA"}])");
    // More fields of the 1046 answer (filename, size, create_time), and those of a file that takes its place after this
    // many reads, or at the next CANVAS read. Either may say another color_map, or an error_code.
    nlohmann::json file_details = nlohmann::json::object(), replaced_file_details;
    std::size_t replaced_after  = std::numeric_limits<std::size_t>::max();
    bool replaced_on_canvas     = false;
    std::optional<nlohmann::json> storage = nlohmann::json{{"internal", {{"total_bytes", 1024000}, {"used_bytes", 1024}}}};
    std::deque<std::optional<nlohmann::json>> start_answers;
    std::optional<nlohmann::json> full_after_upload, full_after_start;
    // Published as a delta right before the answer to the next storage (1048) or CANVAS (2005) read, once.
    std::optional<nlohmann::json> delta_on_storage, delta_on_canvas;
    // The same before the answer to the next full status (1002) read.
    std::optional<nlohmann::json> delta_on_full;
    // Once: the answer to the next CANVAS read comes only after the answer to the one that follows. Meanwhile the CANVAS
    // becomes this one, in a delta that is lost.
    std::optional<nlohmann::json> canvas_after_late_answer;
    // Published once, immediately after the next CANVAS (2005) reply.
    std::optional<nlohmann::json> delta_after_canvas;
    // Once, right before the answer to the second 1046, the last read before a start: the CANVAS becomes this one, in a delta
    // without an id. The next full status then waits while hold_full is set.
    std::optional<nlohmann::json> canvas_without_id;
    // Replaces the full status at the next CANVAS read, and the CANVAS at the next start, once.
    std::optional<nlohmann::json> full_after_canvas, canvas_after_start;
    // Published as a delta when the next packet after a start arrives, once.
    std::optional<nlohmann::json> delta_after_start;
    std::vector<nlohmann::json> starts;  // the params of every 1020
    std::vector<nlohmann::json> details; // the params of every 1046
    unsigned full_reads_since_upload = 0;

    std::mutex mutex;
    std::vector<int> methods;           // every requested method, in order
    std::vector<nlohmann::json> outbox; // delta results the broker publishes when the next packet arrives
    std::atomic<unsigned> connections{0}, closed{0};
    std::atomic<bool> drop{false}; // closes the connection at the next packet, so the session reconnects by itself

    unsigned count(int method)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return static_cast<unsigned>(std::count(methods.begin(), methods.end(), method));
    }

    // A change on the printer: it goes out as a delta, and a full status says it too.
    void push_delta(nlohmann::json result)
    {
        std::lock_guard<std::mutex> lock(mutex);
        full.merge_patch(result);
        outbox.push_back(std::move(result));
    }

    template<class Fn> auto locked(Fn fn)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return fn(*this);
    }
};

HttpServer::Script printer_http(std::shared_ptr<FakePrinter> printer)
{
    return [printer](const HttpServer::Request& request, std::size_t index) {
        if (request.method() == boost::beast::http::verb::put) {
            printer->locked([](FakePrinter& p) {
                if (p.full_after_upload)
                    p.full = *p.full_after_upload;
                p.full_reads_since_upload = 0;
                return 0;
            });
            const std::size_t chunk = printer->puts++;
            if (printer->on_put)
                if (auto answer = printer->on_put(chunk))
                    return std::move(*answer);
            return HttpServer::json_response(boost::beast::http::status::ok, R"({"error_code":0})");
        }
        if (printer->hold_info) {
            printer->info_held = true;
            until([&] { return !printer->hold_info; });
        }
        const auto status = index < printer->unauthorized_requests || printer->refuse_token ? boost::beast::http::status::unauthorized :
                                                                                              boost::beast::http::status::ok;
        auto body                             = nlohmann::json::parse(cc2_system_info_body);
        body["system_info"]["machine_model"] = printer->machine_model;
        if (printer->other_serial)
            body["system_info"]["sn"] = "OTHERSN9";
        HttpServer::Response response{status, 11};
        response.body() = body.dump();
        return response;
    };
}

std::function<void(Session&)> printer_broker(std::shared_ptr<FakePrinter> printer)
{
    return [printer](Session& peer) {
        ++printer->connections;
        struct CountClose
        {
            FakePrinter& printer;
            ~CountClose() { ++printer.closed; }
        } count_close{*printer};

        const auto connect = peer.read_packet();
        std::size_t pos    = 10;
        const auto client  = read_mqtt_string(connect.body, pos);
        peer.send({0x20, 2, 0, 0});
        const auto subscribe = peer.read_packet();
        std::vector<std::uint8_t> suback{0x90, 2, subscribe.body.at(0), subscribe.body.at(1)};
        for (pos = 2; pos < subscribe.body.size(); ++pos) {
            read_mqtt_string(subscribe.body, pos);
            suback.push_back(1);
            ++suback[1];
        }
        peer.send(suback);

        const std::string root  = std::string("elegoo/") + (printer->other_serial ? "OTHERSN9" : "TESTSN01") + "/";
        const std::string topic = root + client + "/";
        auto publish            = [&](const std::string& to, const nlohmann::json& value) {
            peer.send(Slic3r::Mqtt::encode_publish(to, value.dump()));
        };
        int delta_id = 0;
        std::optional<nlohmann::json> late_canvas_answer;
        // gap_next_delta skips an id, and the full status read that repairs the gap then waits for hold_full.
        auto next_delta_id = [&] {
            if (printer->gap_next_delta.exchange(false)) {
                ++delta_id;
                printer->hold_full = true;
            }
            return ++delta_id;
        };
        try {
            for (;;) {
                const auto packet = peer.read_packet();
                if (packet.type == 14 || printer->drop.exchange(false))
                    return;
                if (packet.type == 12) {
                    peer.send({0xd0, 0});
                    continue;
                }
                const auto message = Slic3r::Mqtt::parse_publish(packet);
                if (!message)
                    continue;
                std::vector<nlohmann::json> deltas;
                {
                    std::lock_guard<std::mutex> lock(printer->mutex);
                    deltas.swap(printer->outbox);
                }
                for (const auto& delta : deltas)
                    publish(root + "api_status", {{"method", 6000}, {"id", next_delta_id()}, {"result", delta}});

                if (message->topic == root + "api_register") {
                    const bool full = ++printer->registrations <= printer->full_for;
                    publish(topic + "register_response", {{"client_id", client}, {"error", full ? "too many clients" : printer->registration}});
                    continue;
                }
                const auto request = nlohmann::json::parse(message->payload);
                if (request.value("type", "") == "PING") {
                    publish(topic + "api_response", {{"type", "PONG"}});
                    continue;
                }
                const int method = request.at("method");
                {
                    std::lock_guard<std::mutex> lock(printer->mutex);
                    printer->methods.push_back(method);
                }
                nlohmann::json result = {{"error_code", 0}};
                switch (method) {
                case 1002: {
                    if (!printer->answer_full || printer->drop_full.exchange(false))
                        continue;
                    if (printer->hold_full) {
                        printer->full_held = true;
                        until([&] { return !printer->hold_full; });
                    }
                    const auto late = printer->locked([](FakePrinter& p) {
                        const bool slow = p.idle_late.count() > 0 && ++p.full_reads_since_upload == 2;
                        return slow ? p.idle_late : std::chrono::milliseconds(0);
                    });
                    if (late.count() > 0) {
                        std::this_thread::sleep_for(late);
                        printer->locked([](FakePrinter& p) { return p.full = idle_status(); });
                    }
                    if (const auto delta = printer->locked([](FakePrinter& p) { return std::exchange(p.delta_on_full, std::nullopt); }))
                        publish(root + "api_status", {{"method", 6000}, {"id", next_delta_id()}, {"result", *delta}});
                    result.update(printer->locked([](FakePrinter& p) { return p.full; }));
                    if (result.contains("machine_status") && result["machine_status"].value("status", 0) == 11)
                        ++printer->filing_reads;
                    break;
                }
                case 1046: {
                    result["layer"] = 10;
                    const auto changed = printer->locked([&](FakePrinter& p) -> std::optional<nlohmann::json> {
                        p.details.push_back(request.value("params", nlohmann::json::object()));
                        result["color_map"] = p.color_map;
                        result.update(p.details.size() > p.replaced_after ? p.replaced_file_details : p.file_details);
                        if (p.details.size() != 2 || !p.canvas_without_id)
                            return std::nullopt;
                        return p.canvas = *std::exchange(p.canvas_without_id, std::nullopt);
                    });
                    if (changed) {
                        printer->hold_full = true;
                        publish(root + "api_status", {{"method", 6000}, {"result", {{"canvas_info", changed->at("canvas_info")}}}});
                    }
                    break;
                }
                case 1048: {
                    const auto storage = printer->locked([](FakePrinter& p) { return p.storage; });
                    if (!storage)
                        continue;
                    if (const auto delta = printer->locked([](FakePrinter& p) { return std::exchange(p.delta_on_storage, std::nullopt); }))
                        publish(root + "api_status", {{"method", 6000}, {"id", next_delta_id()}, {"result", *delta}});
                    result.update(*storage);
                    break;
                }
                case 2005: {
                    if (printer->silent_canvas)
                        continue;
                    if (printer->drop_on_canvas.exchange(false))
                        return;
                    if (printer->hold_canvas) {
                        printer->canvas_held = true;
                        until([&] { return !printer->hold_canvas; });
                    }
                    const auto delta = printer->locked([](FakePrinter& p) {
                        if (p.full_after_canvas)
                            p.full = *std::exchange(p.full_after_canvas, std::nullopt);
                        if (std::exchange(p.replaced_on_canvas, false))
                            p.replaced_after = 0;
                        return std::exchange(p.delta_on_canvas, std::nullopt);
                    });
                    if (delta)
                        publish(root + "api_status", {{"method", 6000}, {"id", next_delta_id()}, {"result", *delta}});
                    if (const auto canvas = printer->locked(
                            [](FakePrinter& p) { return std::exchange(p.canvas_after_late_answer, std::nullopt); })) {
                        const auto old_canvas = printer->locked([&](FakePrinter& p) { return std::exchange(p.canvas, *canvas); });
                        late_canvas_answer    = {{"id", request.at("id")}, {"method", method}, {"result", old_canvas}};
                        for (const int skipped : {0, 1})
                            publish(root + "api_status", {{"method", 6000},
                                                          {"id", delta_id += 1 + skipped},
                                                          {"result", {{"heater_bed", {{"temperature", 58}}}}}});
                        continue;
                    }
                    result = printer->refuse_canvas ? nlohmann::json{{"error_code", 1}} : printer->locked([](FakePrinter& p) { return p.canvas; });
                    break;
                }
                case 1020: {
                    const auto answer = printer->locked([&](FakePrinter& p) {
                        p.starts.push_back(request.value("params", nlohmann::json::object()));
                        if (p.full_after_start)
                            p.full = *p.full_after_start;
                        if (p.canvas_after_start)
                            p.canvas = *std::exchange(p.canvas_after_start, std::nullopt);
                        if (p.hold_canvas_after_start)
                            p.hold_canvas = true;
                        if (p.delta_after_start)
                            p.outbox.push_back(*std::exchange(p.delta_after_start, std::nullopt));
                        std::optional<nlohmann::json> next = nlohmann::json{{"error_code", 0}};
                        if (!p.start_answers.empty()) {
                            next = p.start_answers.front();
                            p.start_answers.pop_front();
                        }
                        return next;
                    });
                    if (!answer)
                        continue;
                    result = *answer;
                    break;
                }
                case 1061:
                    if (printer->silent_spool)
                        continue;
                    break;
                case 1021:
                case 1022:
                case 1023:
                    if (!printer->job_command_result)
                        continue;
                    result = *printer->job_command_result;
                    break;
                }
                publish(topic + "api_response", {{"id", request.at("id")}, {"method", method}, {"result", result}});
                if (method == 2005 && late_canvas_answer)
                    publish(topic + "api_response", *std::exchange(late_canvas_answer, std::nullopt));
                if (method == 2005)
                    if (const auto after = printer->locked([](FakePrinter& p) { return std::exchange(p.delta_after_canvas, std::nullopt); })) {
                        publish(root + "api_status", {{"method", 6000}, {"id", next_delta_id()}, {"result", *after}});
                    }
            }
        } catch (const boost::system::system_error&) {
            // Shutting the session down closes the WebSocket under the fake printer.
        }
    };
}

// Stands in for the GUI event loop: the agent queues work here and the test runs it when it says so.
struct GuiQueue
{
    std::mutex mutex;
    std::vector<std::function<void()>> pending;

    void push(std::function<void()> fn)
    {
        std::lock_guard<std::mutex> lock(mutex);
        pending.push_back(std::move(fn));
    }
    std::vector<std::function<void()>> take()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return std::move(pending);
    }
    std::size_t size()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return pending.size();
    }
    void run()
    {
        for (auto& fn : take())
            fn();
    }
};

// Whether the last status the GUI received shows this bed temperature, with the GUI work it queued done.
template<class Rig> bool bed_shown(Rig& rig, double temperature)
{
    return !rig.messages.empty() && rig.messages.back().at("print").value("bed_temper", 0.0) == temperature && rig.gui->size() == 0;
}

nlohmann::json print_command(const std::string& command, const std::string& param = "")
{ return {{"print", {{"command", command}, {"param", param}, {"sequence_id", "1"}}}}; }

// An agent at flag true wired to a fake CC2, with every GUI callback recorded on the test thread.
struct AgentRig
{
    std::shared_ptr<FakePrinter> printer;
    HttpServer http;
    FakeMqttBroker broker;
    std::shared_ptr<GuiQueue> gui                = std::make_shared<GuiQueue>();
    std::shared_ptr<std::atomic<bool>> flag      = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<unsigned>> flag_reads = std::make_shared<std::atomic<unsigned>>(0);
    std::vector<std::string> tokens              = {"tok"}; // what the preset holds at each lookup; empty: no CC2 preset
    std::optional<std::string> target_port;                   // the preset's HTTP port; nullopt: the fake printer's
    // Runs on the job thread once a job has taken the agent's state; set before the job starts.
    std::shared_ptr<std::function<void()>> job_entered = std::make_shared<std::function<void()>>();
    std::atomic<unsigned> resolves{0};
    std::function<void()> on_resolve; // runs at each lookup of the preset
    std::vector<std::tuple<int, std::string, std::string>> connects;
    std::vector<nlohmann::json> messages;
    std::vector<std::pair<const Slic3r::MachineObject*, std::string>> notes;
    std::unique_ptr<ElegooCC2PrinterAgent> agent;

    explicit AgentRig(std::shared_ptr<FakePrinter> p                         = std::make_shared<FakePrinter>(),
                      unsigned connections                                   = 1,
                      std::chrono::milliseconds check                        = 10s,
                      std::function<void(Slic3r::ElegooCC2Timings&)> tune = {})
        : printer(p), http(printer_http(p)), broker(printer_broker(p), FakeMqttBroker::Handshake::Accept, connections)
    {
        auto timings           = std::make_shared<Slic3r::ElegooCC2Timings>();
        timings->tick          = 5ms;
        timings->app_ping      = 25ms;
        timings->pong_timeout  = 2000ms;
        timings->heartbeat     = 60s;
        timings->rpc_default   = 400ms;
        timings->reconnect_min = 25ms;
        timings->reconnect_max = 50ms;
        timings->rpc_start          = 300ms;
        timings->file_sending_poll  = 10ms;
        timings->file_sending_limit = 1s;
        timings->outcome_poll       = 10ms;
        timings->outcome_limit      = 600ms;
        if (tune)
            tune(*timings);

        ElegooCC2PrinterAgent::TestConnection connection;
        connection.resolve = [this](const std::string& dev_id) -> std::optional<ElegooCC2PrinterAgent::Target> {
            if (on_resolve)
                on_resolve();
            if (tokens.empty())
                return std::nullopt;
            const std::string token = tokens[std::min<std::size_t>(resolves++, tokens.size() - 1)];
            return ElegooCC2PrinterAgent::Target{dev_id, "127.0.0.1", target_port.value_or(http.port()), token};
        };
        connection.mqtt_port   = broker.port();
        connection.timings     = timings;
        connection.flag_check  = check;
        connection.job_entered = [hook = job_entered] {
            if (*hook)
                (*hook)();
        };
        agent                 = std::make_unique<ElegooCC2PrinterAgent>(
            "",
            [flag = flag, reads = flag_reads] {
                ++*reads;
                return flag->load();
            },
            [this](const Slic3r::MachineObject* obj, const std::string& msg) { notes.emplace_back(obj, msg); }, connection);
        agent->set_queue_on_main_fn([gui = gui](std::function<void()> fn) { gui->push(std::move(fn)); });
        agent->set_on_local_connect_fn([this](int status, std::string dev_id, std::string msg) { connects.emplace_back(status, dev_id, msg); });
        agent->set_on_local_message_fn([this](std::string, std::string msg) { messages.push_back(nlohmann::json::parse(msg)); });
    }

    bool connect()
    {
        Slic3r::PrinterConnectionParams params;
        params.dev_id   = agent_dev_id;
        params.host     = "127.0.0.1";
        params.password = "from-connection-params";
        return agent->connect_printer(params) == BAMBU_NETWORK_SUCCESS;
    }

    // Runs the queued GUI work until the condition holds.
    template<class Predicate> bool pump(Predicate condition, std::chrono::milliseconds timeout = 3s)
    {
        const auto end = Clock::now() + timeout;
        for (;;) {
            gui->run();
            if (condition())
                return true;
            if (Clock::now() >= end)
                return false;
            std::this_thread::sleep_for(2ms);
        }
    }
    void settle(std::chrono::milliseconds time = 200ms) { pump([] { return false; }, time); }
    // Connected, with the first status shown and the GUI work it queued done.
    bool connected() { return pump([&] { return !connects.empty() && !messages.empty() && gui->size() == 0; }); }
    int send(const nlohmann::json& envelope, const std::string& dev_id = agent_dev_id)
    { return agent->send_message_to_printer(dev_id, envelope.dump(), 1, 0); }
    // Pause, resume or stop as the GUI sends it: for the job of the last status it applied.
    nlohmann::json job_command(const std::string& command) const
    {
        auto envelope         = print_command(command);
        const auto shown      = std::find_if(messages.rbegin(), messages.rend(), [](const nlohmann::json& m) { return m.contains("print"); });
        envelope["print"]["job_id"] = shown == messages.rend() ? "" : shown->at("print").value("job_id", "");
        return envelope;
    }
    // The session has no live generation: a pushall then fails without a status to deliver.
    bool session_down() { return send({{"pushing", {{"command", "pushall"}}}}) == BAMBU_NETWORK_ERR_SEND_MSG_FAILED; }
    // Waits until the session has applied a delta the GUI has not been shown yet.
    void hidden_delta(nlohmann::json result)
    {
        const auto queued = gui->size();
        printer->push_delta(std::move(result));
        REQUIRE(until([&] { return gui->size() > queued; }));
    }

    void finish()
    {
        if (agent)
            agent->disconnect_printer();
        CHECK_NOTHROW(broker.join());
    }
};

} // namespace

TEST_CASE("Job commands are recognised by their envelope", "[ElegooCC2PrinterAgent]")
{
    using nlohmann::json;
    CHECK(ElegooCC2PrinterAgent::job_command(print_command("pause").dump()) == "pause");
    CHECK(ElegooCC2PrinterAgent::job_command(print_command("resume").dump()) == "resume");
    CHECK(ElegooCC2PrinterAgent::job_command(json{{"print", {{"command", "stop"}, {"param", ""}, {"job_id", "7"}}}}.dump()) == "stop");
    CHECK(ElegooCC2PrinterAgent::job_command(json{{"pushing", {{"command", "pushall"}, {"version", 1}, {"push_target", 1}}}}.dump()) ==
          "pushall");
    CHECK(ElegooCC2PrinterAgent::job_command(json{{"pushing", {{"command", "start"}}}}.dump()) == "push_start");
    CHECK(ElegooCC2PrinterAgent::job_command(json{{"pushing", {{"command", "stop"}}}}.dump()) == "push_stop");
    CHECK(ElegooCC2PrinterAgent::job_command(json{{"info", {{"command", "get_version"}}}}.dump()) == "get_version");

    const std::string other = GENERATE(as<std::string>{}, "", "{}", "not json", R"({"print":{"command":5}})",
                                       R"({"print":{"command":"gcode_line","param":"M140 S60"}})", R"({"info":{"command":"pause"}})",
                                       R"({"system":{"command":"get_access_code"}})", R"(["print"])");
    CAPTURE(other);
    CHECK_FALSE(ElegooCC2PrinterAgent::job_command(other));
}

TEST_CASE("With the flag off no session starts", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    *rig.flag = false;
    CHECK(rig.connect());
    rig.settle(500ms);
    CHECK(rig.http.requests().empty());
    CHECK(rig.printer->connections == 0);
    CHECK(rig.connects.empty());
    CHECK(rig.send(rig.job_command("pause")) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    rig.finish();
}

TEST_CASE("A connected session reports ok once and statuses through the local message callback", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();

    REQUIRE(rig.connects.size() == 1);
    CHECK(std::get<0>(rig.connects[0]) == Slic3r::ConnectStatusOk);
    CHECK(std::get<1>(rig.connects[0]) == agent_dev_id);
    CHECK(std::get<2>(rig.connects[0]).empty());
    CHECK(rig.messages.back().at("print").at("command") == "push_status");
    CHECK(rig.messages.back().at("print").at("job_id") == "job-A");
    // The access code comes from the preset, not from the connection parameters.
    REQUIRE_FALSE(rig.http.requests().empty());
    CHECK(rig.http.requests().front().target() == "/system/info?X-Token=tok");
    rig.finish();
}

TEST_CASE("A queued status of an old generation is dropped when it runs", "[ElegooCC2PrinterAgent]")
{
    const bool by_session = GENERATE(true, false);
    CAPTURE(by_session);
    AgentRig rig(std::make_shared<FakePrinter>(), 2);
    REQUIRE(rig.connect());
    // Connection, CANVAS and status of the first generation, held back.
    REQUIRE(until([&] { return rig.gui->size() >= 3; }));
    auto stale = rig.gui->take();

    if (by_session) {
        rig.printer->drop = true;
    } else {
        REQUIRE(rig.agent->disconnect_printer() == BAMBU_NETWORK_SUCCESS);
        REQUIRE(rig.connect());
    }
    REQUIRE(rig.connected());
    CHECK(rig.printer->connections == 2);
    rig.settle();
    const auto connects = rig.connects.size();
    const auto messages = rig.messages.size();

    for (auto& fn : stale)
        fn();
    CHECK(rig.connects.size() == connects);
    CHECK(rig.messages.size() == messages);
    CHECK(connects == 1);
    rig.finish();
}

TEST_CASE("Pause sends 1021 for the current job and is dropped when the job changed", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(until([&] { return rig.printer->count(1021) == 1; }));
    rig.settle();
    CHECK(rig.notes.empty());

    // The printer moves on to another job before the GUI has seen it.
    const auto queued = rig.gui->size();
    rig.printer->push_delta({{"print_status", {{"uuid", "job-B"}}}});
    REQUIRE(until([&] { return rig.gui->size() > queued; }));
    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return !rig.notes.empty(); }));
    rig.settle();

    CHECK(rig.printer->count(1021) == 1);
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].second == pause_failed);
    rig.finish();
}

TEST_CASE("A failed pause shows one notification", "[ElegooCC2PrinterAgent]")
{
    auto printer                    = std::make_shared<FakePrinter>();
    printer->job_command_result = nlohmann::json{{"error_code", 1}};
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return !rig.notes.empty(); }));
    rig.settle();

    CHECK(printer->count(1021) == 1);
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].first == nullptr); // no application: no machine to name
    CHECK(rig.notes[0].second == pause_failed);
    rig.finish();
}

TEST_CASE("Resume and stop send 1023 and 1022", "[ElegooCC2PrinterAgent]")
{
    auto printer                                  = std::make_shared<FakePrinter>();
    printer->full["machine_status"]["sub_status"] = GENERATE(2502, 2505); // paused, by a user or an exception
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    CHECK(rig.send(rig.job_command("resume")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.send(nlohmann::json{{"print", {{"command", "stop"}, {"param", ""}, {"job_id", "job-A"}}}}) == BAMBU_NETWORK_SUCCESS);
    until([&] { return rig.printer->count(1023) == 1 && rig.printer->count(1022) == 1; });
    CHECK(rig.printer->count(1023) == 1);
    CHECK(rig.printer->count(1022) == 1);
    rig.settle();
    CHECK(rig.printer->count(1021) == 0);
    CHECK(rig.notes.empty());
    rig.finish();
}

TEST_CASE("A failed transition lets the user retry the same job command immediately", "[ElegooCC2PrinterAgent]")
{
    const bool resume = GENERATE(true, false);
    const int method = resume ? 1023 : 1021;
    auto printer = std::make_shared<FakePrinter>();
    printer->full["machine_status"]["sub_status"] = resume ? 2502 : 2075;
    printer->job_command_result = std::nullopt;
    AgentRig rig(printer, 1, 10s, [](Slic3r::ElegooCC2Timings& t) { t.rpc_default = 1s; });
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    const auto command = rig.job_command(resume ? "resume" : "pause");
    REQUIRE(rig.send(command) == BAMBU_NETWORK_SUCCESS);
    REQUIRE(until([&] { return printer->count(method) == 1; }));
    printer->push_delta({{"machine_status", {{"sub_status", resume ? 2401 : 2501}}}});
    printer->push_delta({{"machine_status", {{"sub_status", resume ? 2502 : 2075}}}});
    REQUIRE(rig.pump([&] { return !rig.notes.empty(); }));
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes.front().second == (resume ? "The printer did not resume the print." : pause_failed));
    REQUIRE(rig.send(command) == BAMBU_NETWORK_SUCCESS);
    CHECK(until([&] { return printer->count(method) == 2; }));
    rig.finish();
}

TEST_CASE("Clearing the job during a stop gives no failure notification", "[ElegooCC2PrinterAgent]")
{
    auto printer = std::make_shared<FakePrinter>();
    printer->job_command_result = std::nullopt;
    AgentRig rig(printer, 1, 10s, [](Slic3r::ElegooCC2Timings& t) {
        t.rpc_default       = 750ms;
        t.job_command_limit = 1s;
    });
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    REQUIRE(rig.send(rig.job_command("stop")) == BAMBU_NETWORK_SUCCESS);
    REQUIRE(until([&] { return printer->count(1022) == 1; }));
    printer->push_delta({{"machine_status", {{"sub_status", 2503}}}});
    printer->push_delta({{"print_status", {{"uuid", ""}}}});
    printer->push_delta({{"machine_status", {{"status", 1}}}});
    CHECK_FALSE(rig.pump([&] { return !rig.notes.empty(); }, 1250ms));
    rig.finish();
}

TEST_CASE("An unanswered pause reports that the printer did not answer in time", "[ElegooCC2PrinterAgent]")
{
    auto printer                    = std::make_shared<FakePrinter>();
    printer->job_command_result = std::nullopt;
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return !rig.notes.empty(); }));
    rig.settle();

    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].second == not_answered);
    rig.finish();
}

TEST_CASE("A second pause while the first waits for its answer is ignored", "[ElegooCC2PrinterAgent]")
{
    auto printer                    = std::make_shared<FakePrinter>();
    printer->job_command_result = std::nullopt;
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    REQUIRE(until([&] { return rig.printer->count(1021) == 1; }));
    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return !rig.notes.empty(); }));
    rig.settle();

    CHECK(rig.printer->count(1021) == 1);
    CHECK(rig.notes.size() == 1);
    rig.finish();
}

TEST_CASE("Unsupported envelopes are refused", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    for (const auto& envelope : {print_command("gcode_line", "M140 S60"), print_command("print_speed", "2"),
                                 print_command("ams_change_filament"), print_command("set_ctt")}) {
        CAPTURE(envelope.dump());
        CHECK(rig.send(envelope) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    }
    rig.settle();
    for (const int method : {1021, 1022, 1023})
        CHECK(rig.printer->count(method) == 0);
    rig.finish();
}

TEST_CASE("Get version answers with the firmware of the live session", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    const nlohmann::json get_version = {{"info", {{"command", "get_version"}, {"sequence_id", "2"}}}};
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    CHECK(rig.send(get_version) == BAMBU_NETWORK_SUCCESS);
    const auto version = [&] {
        return std::find_if(rig.messages.begin(), rig.messages.end(), [](const nlohmann::json& m) { return m.contains("info"); });
    };
    REQUIRE(rig.pump([&] { return version() != rig.messages.end(); }));
    const auto module = version()->at("info").at("module").at(0);
    CHECK(module.at("name") == "ota");
    CHECK(module.at("sw_ver") == "02.01.01.13");
    CHECK(module.at("product_name") == "Centauri Carbon 2");

    rig.finish();
    const auto messages = rig.messages.size();
    CHECK(rig.send(get_version) != BAMBU_NETWORK_SUCCESS);
    rig.settle();
    CHECK(rig.messages.size() == messages);
}

TEST_CASE("Get version leaves the serial number out of the printer message", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    CHECK(rig.send(nlohmann::json{{"info", {{"command", "get_version"}, {"sequence_id", "2"}}}}) == BAMBU_NETWORK_SUCCESS);
    const auto version = [&] {
        return std::find_if(rig.messages.begin(), rig.messages.end(), [](const nlohmann::json& m) { return m.contains("info"); });
    };
    REQUIRE(rig.pump([&] { return version() != rig.messages.end(); }));
    const auto module = version()->at("info").at("module").at(0);
    CHECK(module.at("name") == "ota");
    CHECK_FALSE(module.contains("sn"));
    rig.finish();
}

TEST_CASE("Display serial returns the live session serial only for its own printer without logging it", "[ElegooCC2PrinterAgent]")
{
    LogCapture log;
    AgentRig rig;

    // Without a session, no serial is reported.
    CHECK_FALSE(rig.agent->display_serial(agent_dev_id).has_value());

    // Connecting with use_printer_agents off opens no session and reports no serial.
    *rig.flag = false;
    REQUIRE(rig.connect());
    CHECK_FALSE(rig.agent->display_serial(agent_dev_id).has_value());

    // Live session reports the serial only for its own dev_id while the flag stays on.
    *rig.flag = true;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    CHECK(rig.agent->display_serial(agent_dev_id) == std::optional<std::string>("TESTSN01"));
    CHECK_FALSE(rig.agent->display_serial("192.0.2.99").has_value());

    *rig.flag = false;
    CHECK_FALSE(rig.agent->display_serial(agent_dev_id).has_value());
    *rig.flag = true;
    CHECK(rig.agent->display_serial(agent_dev_id) == std::optional<std::string>("TESTSN01"));

    rig.finish();
    CHECK_FALSE(rig.agent->display_serial(agent_dev_id).has_value());
    CHECK(log.count("TESTSN01") == 0);
}

TEST_CASE("With the flag on the CC2 offers its camera stream from the preset host", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::none);
    CHECK(rig.agent->get_camera_url().empty());

    // The connection parameters name another host; the preset's (the rig resolves 127.0.0.1) is the one used.
    Slic3r::PrinterConnectionParams params;
    params.dev_id = agent_dev_id;
    params.host   = "192.0.2.50";
    REQUIRE(rig.agent->connect_printer(params) == BAMBU_NETWORK_SUCCESS);
    REQUIRE(rig.connected());
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::http);
    CHECK(rig.agent->get_camera_url() == "http://127.0.0.1:8080/?action=stream");

    rig.finish();
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::none);
    CHECK(rig.agent->get_camera_url().empty());
}

TEST_CASE("The CC2 shows its camera only once the printer is confirmed", "[ElegooCC2PrinterAgent]")
{
    auto printer       = std::make_shared<FakePrinter>();
    printer->hold_info = true;
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(until([&] { return printer->info_held.load(); }));
    rig.settle(50ms);
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::none);
    CHECK(rig.agent->get_camera_url().empty());

    printer->hold_info = false;
    REQUIRE(rig.connected());
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::http);
    rig.finish();
}

TEST_CASE("A CC2 that refuses the registration shows no camera", "[ElegooCC2PrinterAgent]")
{
    auto printer      = std::make_shared<FakePrinter>();
    printer->full_for = 100;
    AgentRig rig(printer, 2, 20ms, [](Slic3r::ElegooCC2Timings& t) { t.too_many_clients_retry = 150ms; });
    REQUIRE(rig.connect());
    REQUIRE(rig.pump([&] { return !rig.notes.empty(); }));
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::none);
    CHECK(rig.agent->get_camera_url().empty());
    rig.finish();
}

TEST_CASE("A reconnect to the confirmed CC2 keeps its camera", "[ElegooCC2PrinterAgent]")
{
    const bool by_session = GENERATE(true, false);
    CAPTURE(by_session);
    AgentRig rig(std::make_shared<FakePrinter>(), 2);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    const std::string url = rig.agent->get_camera_url();
    REQUIRE_FALSE(url.empty());

    // The new connection checks /system/info again; the camera stays while it waits.
    rig.printer->hold_info = true;
    if (by_session)
        rig.printer->drop = true;
    else
        REQUIRE(rig.connect());
    REQUIRE(until([&] { return rig.printer->info_held.load(); }));
    rig.settle(50ms);
    CHECK(rig.agent->get_camera_url() == url);

    rig.printer->hold_info = false;
    REQUIRE(rig.pump([&] { return rig.printer->connections == 2 && rig.connects.size() == 2; }));
    CHECK(rig.agent->get_camera_url() == url);
    rig.finish();
}

TEST_CASE("A CC2 that fails its check after a reconnect shows no camera until it is confirmed again", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig(std::make_shared<FakePrinter>(), 2);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    REQUIRE_FALSE(rig.agent->get_camera_url().empty());

    rig.printer->refuse_token = true;
    rig.printer->drop         = true;
    REQUIRE(rig.pump([&] { return rig.connects.size() == 2; }));
    CHECK(std::get<2>(rig.connects[1]) == "unauthorized");
    CHECK(rig.agent->get_camera_url().empty());

    rig.printer->refuse_token = false;
    rig.printer->hold_info    = true;
    REQUIRE(rig.connect());
    REQUIRE(until([&] { return rig.printer->info_held.load(); }));
    rig.settle(50ms);
    CHECK(rig.agent->get_camera_url().empty());
    rig.printer->hold_info = false;
    REQUIRE(rig.pump([&] { return !rig.agent->get_camera_url().empty(); }));
    rig.finish();
}

TEST_CASE("A CC2 connected again after its session ended shows no camera until it is confirmed again", "[ElegooCC2PrinterAgent]")
{
    const bool by_flag = GENERATE(false, true);
    CAPTURE(by_flag);
    AgentRig rig(std::make_shared<FakePrinter>(), 2);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    REQUIRE_FALSE(rig.agent->get_camera_url().empty());

    if (by_flag) {
        *rig.flag = false;
        REQUIRE(rig.connect()); // with the flag off the session ends
        *rig.flag = true;
    } else {
        REQUIRE(rig.agent->disconnect_printer() == BAMBU_NETWORK_SUCCESS);
    }
    rig.printer->hold_info = true;
    REQUIRE(rig.connect());
    REQUIRE(until([&] { return rig.printer->info_held.load(); }));
    rig.settle(50ms);
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::none);
    CHECK(rig.agent->get_camera_url().empty());

    rig.printer->hold_info = false;
    REQUIRE(rig.pump([&] { return !rig.agent->get_camera_url().empty(); }));
    rig.finish();
}

TEST_CASE("A printer the preset no longer points at shows no camera", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    REQUIRE_FALSE(rig.agent->get_camera_url().empty());

    rig.tokens.clear();
    CHECK_FALSE(rig.connect());
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::none);
    CHECK(rig.agent->get_camera_url().empty());
    rig.finish();
}

TEST_CASE("The CC2 starts its camera preview by itself only while it offers the stream", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    CHECK_FALSE(rig.agent->camera_autoplay());

    *rig.flag = false;
    REQUIRE(rig.connect());
    CHECK_FALSE(rig.agent->camera_autoplay());

    *rig.flag = true;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    CHECK(rig.agent->camera_autoplay());
    *rig.flag = false;
    CHECK_FALSE(rig.agent->camera_autoplay());
    *rig.flag = true;

    rig.finish();
    CHECK_FALSE(rig.agent->camera_autoplay());
}

TEST_CASE("A camera URL from the printer never changes the host", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.hidden_delta({{"url", "http://192.0.2.99:8081/stream"}, {"host", "192.0.2.99"}, {"ip", "192.0.2.99"}});
    REQUIRE(rig.pump([&] { return rig.gui->size() == 0; }));
    CHECK(rig.agent->get_camera_url() == "http://127.0.0.1:8080/?action=stream");
    rig.finish();
}

TEST_CASE("With the flag off the camera stays off", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    *rig.flag = false;
    REQUIRE(rig.connect());
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::none);
    CHECK(rig.agent->get_camera_url().empty());

    // Switched off under a live session, before the flag check closes it.
    *rig.flag = true;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    REQUIRE(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::http);
    *rig.flag = false;
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::none);
    CHECK(rig.agent->get_camera_url().empty());
    rig.finish();
}

TEST_CASE("Pushall delivers the current status at once", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    rig.messages.clear();

    CHECK(rig.send(nlohmann::json{{"pushing", {{"command", "pushall"}, {"version", 1}, {"push_target", 1}, {"sequence_id", "3"}}}}) ==
          BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return !rig.messages.empty(); }, 1s));
    REQUIRE(rig.messages.size() == 1);
    CHECK(rig.messages[0].at("print").at("job_id") == "job-A");
    rig.finish();
}

TEST_CASE("Pushing stop holds status updates until pushing start", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();

    CHECK(rig.send(nlohmann::json{{"pushing", {{"command", "stop"}}}}) == BAMBU_NETWORK_SUCCESS);
    rig.messages.clear();
    const auto queued = rig.gui->size();
    rig.printer->push_delta({{"print_status", {{"uuid", "job-B"}}}});
    REQUIRE(until([&] { return rig.gui->size() > queued; }));
    rig.settle();
    CHECK(rig.messages.empty());

    CHECK(rig.send(nlohmann::json{{"pushing", {{"command", "start"}}}}) == BAMBU_NETWORK_SUCCESS);
    rig.printer->push_delta({{"print_status", {{"uuid", "job-C"}}}});
    CHECK(rig.pump([&] { return !rig.messages.empty(); }));
    REQUIRE_FALSE(rig.messages.empty());
    CHECK(rig.messages.back().at("print").at("job_id") == "job-C");
    rig.finish();
}

TEST_CASE("At flag true the CANVAS read goes through the session", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    const auto reads = rig.printer->count(2005);

    // No application here, so there is no machine to apply the slots to: the parsed read is the success.
    const auto spool_reads = rig.printer->count(1061);
    CHECK(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    CHECK(rig.printer->count(2005) == reads + 1);
    // The external spool too, for the dialog to map to.
    CHECK(rig.printer->count(1061) == spool_reads + 1);
    CHECK(rig.printer->connections == 1);
    const auto canvas = rig.agent->dialog_canvas();
    REQUIRE(canvas);
    REQUIRE(canvas->size() == 1);
    CHECK((*canvas)[0][0].type == "PLA");
    CHECK((*canvas)[0][0].status == 1);
    rig.finish();
}

TEST_CASE("A session CANVAS read of a printer without CANVAS succeeds with no units", "[ElegooCC2PrinterAgent]")
{
    const bool for_print = GENERATE(false, true);
    CAPTURE(for_print);
    AgentRig rig;
    rig.printer->locked([](FakePrinter& p) {
        p.canvas = {{"error_code", 0}, {"canvas_info", {{"canvas_list", nlohmann::json::array({{{"connected", 0}}})}}}};
    });
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    CHECK((for_print ? rig.agent->fetch_filament_info_for_print(agent_dev_id) : rig.agent->fetch_filament_info(agent_dev_id)));
    const auto canvas = rig.agent->dialog_canvas();
    CHECK(static_cast<bool>(canvas) == for_print);
    if (canvas)
        CHECK(canvas->empty());
    rig.finish();
}

TEST_CASE("A CANVAS plugged in while the filament read waits for the external spool counts in that read", "[ElegooCC2PrinterAgent]")
{
    // The read's CANVAS answer finds none connected; the CANVAS is plugged in right after it, while the external spool
    // read is still unanswered. The read then gives the CANVAS as it stands, not the answer from before.
    AgentRig rig;
    rig.printer->locked([](FakePrinter& p) {
        p.canvas = {{"error_code", 0}, {"canvas_info", {{"canvas_list", nlohmann::json::array({{{"connected", 0}}})}}}};
    });
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.printer->silent_spool = true;
    rig.printer->locked([](FakePrinter& p) {
        p.delta_after_canvas = nlohmann::json{{"canvas_info", nlohmann::json::parse(cc2_canvas_result_fixture).at("canvas_info")}};
    });

    const auto spool_reads = rig.printer->count(1061);
    CHECK(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    // The plug-in made the session read the spool again.
    CHECK(rig.printer->count(1061) == spool_reads + 2);
    const auto canvas = rig.agent->dialog_canvas();
    REQUIRE(canvas);
    REQUIRE(canvas->size() == 1);
    CHECK((*canvas)[0][0].type == "PLA");
    rig.finish();
}

TEST_CASE("An unanswered external spool read does not fail the session's filament read", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.printer->silent_spool = true;
    const auto start = Clock::now();
    CHECK(rig.agent->fetch_filament_info(agent_dev_id));
    // It waits for the answer until the end of the GUI thread's budget, and no longer.
    CHECK(Clock::now() - start > 2500ms);
    CHECK(Clock::now() - start < 3500ms);
    rig.finish();
}

TEST_CASE("A filament read whose connection ends while it waits for the external spool fails", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.printer->silent_spool = true;
    // The CANVAS answers at once; the connection ends while the external spool read waits.
    std::thread drop([&] {
        std::this_thread::sleep_for(500ms);
        rig.printer->drop = true;
    });
    CHECK_FALSE(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    drop.join();
    rig.finish();
}

TEST_CASE("A CANVAS read without a live session fails at once", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    CHECK(rig.agent->fetch_filament_info_for_print(agent_dev_id));

    rig.finish();
    const auto start = Clock::now();
    CHECK_FALSE(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    CHECK(Clock::now() - start < 100ms);
    CHECK(rig.printer->connections == 1);
}

TEST_CASE("A 401 retries once with an access code changed in the preset", "[ElegooCC2PrinterAgent]")
{
    auto printer                   = std::make_shared<FakePrinter>();
    printer->unauthorized_requests = 1;
    AgentRig rig(printer);
    rig.tokens = {"old", "new"};
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    REQUIRE(rig.connects.size() == 1);
    CHECK(std::get<0>(rig.connects[0]) == Slic3r::ConnectStatusOk);
    const auto requests = rig.http.requests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[0].target() == "/system/info?X-Token=old");
    CHECK(requests[1].target() == "/system/info?X-Token=new");
    rig.finish();
}

TEST_CASE("A 401 with an unchanged access code or a second 401 fails as unauthorized", "[ElegooCC2PrinterAgent]")
{
    const bool changed             = GENERATE(false, true);
    auto printer                   = std::make_shared<FakePrinter>();
    printer->unauthorized_requests = changed ? 2 : 1;
    AgentRig rig(printer);
    rig.tokens = changed ? std::vector<std::string>{"old", "new"} : std::vector<std::string>{"tok"};
    CAPTURE(changed);
    REQUIRE(rig.connect());
    CHECK(rig.pump([&] { return !rig.connects.empty(); }));
    rig.settle();

    REQUIRE(rig.connects.size() == 1);
    CHECK(std::get<0>(rig.connects[0]) == Slic3r::ConnectStatusFailed);
    CHECK(std::get<1>(rig.connects[0]) == agent_dev_id);
    CHECK(std::get<2>(rig.connects[0]) == "unauthorized");
    CHECK(rig.http.requests().size() == (changed ? 2u : 1u));
    CHECK(rig.printer->connections == 0);
    rig.finish();
}

TEST_CASE("Turning the flag off shuts the session down at the next check", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig(std::make_shared<FakePrinter>(), 1, 50ms);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle(); // checks with the flag still on keep the session
    CHECK(rig.printer->closed == 0);

    *rig.flag = false;
    CHECK(rig.pump([&] { return rig.printer->closed == 1; }, 2s));
    // The check that found the flag off was the last one.
    rig.settle();
    const unsigned reads = *rig.flag_reads;
    rig.settle();
    CHECK(*rig.flag_reads == reads);
    CHECK(rig.send(rig.job_command("pause")) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    rig.finish();
}

TEST_CASE("Disconnecting stops the flag check without waiting for its interval", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig; // the default ten-second check
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    const auto start = Clock::now();
    CHECK(rig.agent->disconnect_printer() == BAMBU_NETWORK_SUCCESS);
    CHECK(Clock::now() - start < 1s);
    CHECK(rig.pump([&] { return rig.printer->closed == 1; }, 1s));
    rig.finish();
}

TEST_CASE("A stop for a named job writes nothing while the printer runs another", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    // The GUI sees job-B, but the Stop button still names job-A.
    rig.hidden_delta({{"print_status", {{"uuid", "job-B"}}}});
    rig.settle();
    REQUIRE(rig.messages.back().at("print").at("job_id") == "job-B");

    CHECK(rig.send(nlohmann::json{{"print", {{"command", "stop"}, {"param", ""}, {"job_id", "job-A"}}}}) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return !rig.notes.empty(); }));
    rig.settle();

    CHECK(rig.printer->count(1022) == 0);
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].second == "The printer did not stop the print.");
    rig.finish();
}

TEST_CASE("Job commands for a print an activity ended write nothing", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    REQUIRE(rig.messages.back().at("print").at("job_id") == "job-A");
    // A filament load begins: the delta carries the status alone, and the printer still reports job-A's uuid. The GUI
    // has not applied it yet, so its buttons still name job-A.
    rig.hidden_delta({{"machine_status", {{"status", 3}}}});

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.send(rig.job_command("resume")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.send(nlohmann::json{{"print", {{"command", "stop"}, {"param", ""}, {"job_id", "job-A"}}}}) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return rig.notes.size() == 3; }));
    rig.settle();

    CHECK(rig.printer->count(1021) == 0);
    CHECK(rig.printer->count(1022) == 0);
    CHECK(rig.printer->count(1023) == 0);
    CHECK(rig.notes.size() == 3);
    rig.finish();
}

TEST_CASE("Job commands for a print whose activity is ending write nothing", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    REQUIRE(rig.messages.back().at("print").at("job_id") == "job-A");
    // A load after job-A, which the printer still names, ends: status 1 alone comes over the load's last step (1157)
    // before the sub status 0. The GUI has applied none of it, so its buttons still name job-A.
    rig.hidden_delta({{"machine_status", {{"status", 3}}}});
    rig.hidden_delta({{"machine_status", {{"sub_status", 1157}}}});
    rig.hidden_delta({{"machine_status", {{"status", 1}}}});

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.send(rig.job_command("resume")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.send(nlohmann::json{{"print", {{"command", "stop"}, {"param", ""}, {"job_id", "job-A"}}}}) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return rig.notes.size() == 3; }));
    rig.settle();

    CHECK(rig.printer->count(1021) == 0);
    CHECK(rig.printer->count(1022) == 0);
    CHECK(rig.printer->count(1023) == 0);
    CHECK(rig.notes.size() == 3);

    // The load ends with its own sub status: job-A still runs nothing.
    rig.hidden_delta({{"machine_status", {{"sub_status", 0}}}});
    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.send(rig.job_command("resume")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.send(nlohmann::json{{"print", {{"command", "stop"}, {"param", ""}, {"job_id", "job-A"}}}}) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return rig.notes.size() == 6; }));
    rig.settle();
    CHECK(rig.printer->count(1021) == 0);
    CHECK(rig.printer->count(1022) == 0);
    CHECK(rig.printer->count(1023) == 0);
    CHECK(rig.notes.size() == 6);
    rig.finish();
}

TEST_CASE("A full status that names a new job preparing after an activity runs that job", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    // A load after job-A, then a gap; the full status that repairs it reports job-B preparing with a load step.
    rig.hidden_delta({{"machine_status", {{"status", 3}}}});
    rig.hidden_delta({{"machine_status", {{"sub_status", 1157}}}});
    rig.printer->locked([](FakePrinter& p) {
        return p.full = {{"machine_status", {{"status", 1}, {"sub_status", 1157}}}, {"print_status", {{"uuid", "job-B"}, {"filename", "b.gcode"}}}};
    });
    rig.printer->gap_next_delta = true;
    rig.printer->push_delta({{"heater_bed", {{"temperature", 41}}}});
    REQUIRE(until([&] { return rig.printer->full_held.load(); }));
    const auto queued         = rig.gui->size();
    rig.printer->hold_full    = false;
    REQUIRE(until([&] { return rig.gui->size() > queued; }));
    rig.settle();
    CHECK(rig.messages.back().at("print").at("job_id") == "job-B");
    CHECK(rig.messages.back().at("print").at("gcode_state") == "RUNNING");

    // Once the printer reports job-B in print, a stop for it is sent and one for job-A is refused.
    rig.printer->locked([](FakePrinter& p) { return p.full["machine_status"]["status"] = 2; });
    CHECK(rig.send(nlohmann::json{{"print", {{"command", "stop"}, {"param", ""}, {"job_id", "job-A"}}}}) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return rig.notes.size() == 1; }));
    CHECK(rig.send(nlohmann::json{{"print", {{"command", "stop"}, {"param", ""}, {"job_id", "job-B"}}}}) == BAMBU_NETWORK_SUCCESS);
    CHECK(until([&] { return rig.printer->count(1022) == 1; }));
    rig.settle();
    CHECK(rig.printer->count(1022) == 1);
    CHECK(rig.notes.size() == 1);
    rig.finish();
}

TEST_CASE("A pause targets the job of the last status the GUI received", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    CHECK(rig.send(nlohmann::json{{"pushing", {{"command", "stop"}}}}) == BAMBU_NETWORK_SUCCESS);
    // With pushing off the GUI keeps showing job-A while the printer moves to job-B.
    rig.hidden_delta({{"print_status", {{"uuid", "job-B"}}}});
    rig.settle();

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return !rig.notes.empty(); }));
    rig.settle();

    CHECK(rig.printer->count(1021) == 0);
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].second == pause_failed);
    rig.finish();
}

TEST_CASE("A command targets the job the GUI has applied, not one still queued for it", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    // As in the application, the GUI parses each status in a call it queues behind the agent's own work.
    rig.agent->set_on_local_message_fn([&rig](std::string, std::string msg) {
        rig.gui->push([&rig, msg] { rig.messages.push_back(nlohmann::json::parse(msg)); });
    });
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    REQUIRE(rig.messages.back().at("print").at("job_id") == "job-A");

    // Status B reaches the agent, which hands it to the GUI; the GUI has not parsed it yet.
    rig.hidden_delta({{"print_status", {{"uuid", "job-B"}}}});
    rig.gui->run();
    REQUIRE(rig.messages.back().at("print").at("job_id") == "job-A");

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.send(rig.job_command("stop")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return rig.notes.size() == 2; }));
    rig.settle();
    CHECK(rig.printer->count(1021) == 0);
    CHECK(rig.printer->count(1022) == 0);
    CHECK(rig.printer->count(1023) == 0);
    REQUIRE(rig.notes.size() == 2);
    std::set<std::string> notes{rig.notes[0].second, rig.notes[1].second};
    CHECK(notes == std::set<std::string>{pause_failed, "The printer did not stop the print."});

    // Both queued calls have run: the GUI shows job B, and the command targets it.
    REQUIRE(rig.messages.back().at("print").at("job_id") == "job-B");
    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return rig.printer->count(1021) == 1; }));
    rig.finish();
}

TEST_CASE("While a delta gap is repaired a pause is not sent", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    // A first delta, so the next one can miss an id; shown once the GUI has applied it.
    rig.printer->push_delta({{"heater_bed", {{"temperature", 40}}}});
    REQUIRE(rig.pump([&] { return bed_shown(rig, 40.0); }));
    // A delta is missing; the full status that repairs the model waits.
    rig.printer->gap_next_delta = true;
    rig.printer->push_delta({{"heater_bed", {{"temperature", 41}}}});
    REQUIRE(until([&] { return rig.printer->full_held.load(); }));

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return !rig.notes.empty(); }));
    // The repairing status is recognisable by its bed temperature; it reaches the GUI once the session applied it.
    rig.printer->locked([](FakePrinter& p) { return p.full["heater_bed"] = {{"temperature", 55}}; });
    rig.printer->hold_full = false;
    REQUIRE(rig.pump([&] { return bed_shown(rig, 55.0); }));
    CHECK(rig.printer->count(1021) == 0);
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].second == pause_failed);

    // Once the repair is applied the pause is sent.
    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(until([&] { return rig.printer->count(1021) == 1; }));
    rig.finish();
}

TEST_CASE("Commands and CANVAS reads for another printer are refused", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    const auto reads = rig.printer->count(2005);

    CHECK(rig.send(nlohmann::json{{"print", {{"command", "stop"}, {"param", ""}}}}, "other-cc2") == BAMBU_NETWORK_ERR_SEND_MSG_FAILED);
    CHECK_FALSE(rig.agent->fetch_filament_info_for_print("other-cc2"));
    rig.settle();

    CHECK(rig.printer->count(1022) == 0);
    CHECK(rig.printer->count(2005) == reads);
    CHECK_FALSE(rig.agent->dialog_canvas());
    rig.finish();
}

TEST_CASE("A malformed answer to a job command shows the command's own message", "[ElegooCC2PrinterAgent]")
{
    const std::string command = GENERATE(as<std::string>{}, "pause", "resume", "stop");
    const bool missing_code   = GENERATE(true, false);
    CAPTURE(command, missing_code);
    auto printer                = std::make_shared<FakePrinter>();
    printer->job_command_result = missing_code ? nlohmann::json::object() : nlohmann::json{{"error_code", "0"}};
    printer->full["machine_status"]["sub_status"] = 2502; // paused, so each of the three is sent
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    CHECK(rig.send(rig.job_command(command)) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return !rig.notes.empty(); }));
    rig.settle();

    const std::map<std::string, std::string> expected = {{"pause", "The printer did not pause the print."},
                                                         {"resume", "The printer did not resume the print."},
                                                         {"stop", "The printer did not stop the print."}};
    CHECK(printer->count(1021) + printer->count(1022) + printer->count(1023) == 1);
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].second == expected.at(command));
    rig.finish();
}

TEST_CASE("A pause for a new job is sent while the pause for the old one waits", "[ElegooCC2PrinterAgent]")
{
    auto printer                = std::make_shared<FakePrinter>();
    printer->job_command_result = std::nullopt;
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    REQUIRE(until([&] { return rig.printer->count(1021) == 1; }));
    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS); // job-A again: still waiting
    rig.printer->push_delta({{"print_status", {{"uuid", "job-B"}}}});
    // Shown once the GUI work queued with the status has run.
    rig.pump([&] { return rig.messages.back().at("print").value("job_id", "") == "job-B" && rig.gui->size() == 0; });
    REQUIRE(rig.messages.back().at("print").value("job_id", "") == "job-B");
    REQUIRE(rig.gui->size() == 0);

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    CHECK(until([&] { return rig.printer->count(1021) == 2; }));
    rig.settle();
    CHECK(rig.printer->count(1021) == 2);
    rig.finish();
}

TEST_CASE("A supported command without a live session fails and an unknown one is unsupported", "[ElegooCC2PrinterAgent]")
{
    auto printer         = std::make_shared<FakePrinter>();
    printer->answer_full = false;
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(until([&] { return rig.printer->connections == 1; }));
    rig.settle();

    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_ERR_SEND_MSG_FAILED);
    CHECK(rig.send(nlohmann::json{{"info", {{"command", "get_version"}}}}) == BAMBU_NETWORK_ERR_SEND_MSG_FAILED);
    CHECK(rig.send(print_command("gcode_line", "M140 S60")) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    rig.finish();
}

TEST_CASE("Turning the flag off then syncing filaments only closes the session in that call", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig; // the ten-second check does not run during the test
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    REQUIRE(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    REQUIRE(rig.agent->dialog_canvas());

    *rig.flag = false;
    LogCapture log;
    CHECK_FALSE(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    CHECK(until([&] { return rig.printer->closed == 1; }, 500ms));
    CHECK(rig.printer->connections == 1);
    CHECK_FALSE(rig.agent->dialog_canvas());
    CHECK(log.count("session closed before the filament read") == 1);

    // The next read takes the PR-1 path, which has no preset to read here. That it opens the short session is verified
    // in the application check, where a CC2 preset exists.
    CHECK_FALSE(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    CHECK(log.count("session closed before the filament read") == 1);
    CHECK(rig.send(rig.job_command("pause")) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    rig.finish();
}

TEST_CASE("Another model fails with its neutral reason and no retry", "[ElegooCC2PrinterAgent]")
{
    auto printer           = std::make_shared<FakePrinter>();
    printer->machine_model = "Centauri Carbon";
    AgentRig rig(printer, 1, 20ms);
    REQUIRE(rig.connect());
    REQUIRE(rig.pump([&] { return !rig.connects.empty(); }));
    rig.settle(300ms);

    REQUIRE(rig.connects.size() == 1);
    CHECK(std::get<0>(rig.connects[0]) == Slic3r::ConnectStatusFailed);
    CHECK(std::get<2>(rig.connects[0]) == "not_cc2");
    CHECK(rig.http.requests().size() == 1);
    // No flag checks and no session left behind, yet commands still answer for session mode: the flag is on.
    const unsigned reads = *rig.flag_reads;
    rig.settle();
    CHECK(*rig.flag_reads == reads);
    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_ERR_SEND_MSG_FAILED);
    rig.finish();
}

TEST_CASE("A full client list keeps the printer selected, notifies once and connects when a slot frees", "[ElegooCC2PrinterAgent]")
{
    auto printer      = std::make_shared<FakePrinter>();
    printer->full_for = 2;
    AgentRig rig(printer, 3, 20ms, [](Slic3r::ElegooCC2Timings& t) { t.too_many_clients_retry = 150ms; });
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    // No failure reaches the GUI, which would deselect the printer and so end the retries.
    REQUIRE(rig.connects.size() == 1);
    CHECK(std::get<0>(rig.connects[0]) == Slic3r::ConnectStatusOk);
    CHECK(printer->registrations == 3);
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].second == std::string("Connect ") + agent_dev_id + " failed! [SN:" + agent_dev_id + ", code=too_many_clients]");
    rig.finish();
}

TEST_CASE("A full client list the GUI learns of only after the retry got in shows no notice", "[ElegooCC2PrinterAgent]")
{
    LogCapture log;
    auto printer      = std::make_shared<FakePrinter>();
    printer->full_for = 1;
    AgentRig rig(printer, 2, 20ms, [](Slic3r::ElegooCC2Timings& t) { t.too_many_clients_retry = 100ms; });
    REQUIRE(rig.connect());
    // The GUI is busy until the retry got in (the serial number shows only on a ready connection): the refusal
    // waits in its queue meanwhile.
    REQUIRE(until([&] { return rig.agent->display_serial(agent_dev_id).has_value(); }));
    CHECK(printer->registrations == 2);
    REQUIRE(rig.pump([&] { return !rig.connects.empty(); }));
    CHECK(std::get<0>(rig.connects[0]) == Slic3r::ConnectStatusOk);
    CHECK(rig.notes.empty());
    CHECK(log.count("too_many_clients, retry in 100 ms") == 1); // only the session logs the retry
    rig.finish();
}

TEST_CASE("A full client list after a reconnect notifies again", "[ElegooCC2PrinterAgent]")
{
    auto printer      = std::make_shared<FakePrinter>();
    printer->full_for = 1;
    AgentRig rig(printer, 4, 20ms, [](Slic3r::ElegooCC2Timings& t) { t.too_many_clients_retry = 150ms; });
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    REQUIRE(printer->registrations == 2);
    REQUIRE(rig.notes.size() == 1);

    // The connection drops, and the printer's client list is full again for the reconnect: a new series of refusals.
    printer->full_for = 3;
    printer->drop     = true;
    REQUIRE(rig.pump([&] { return printer->registrations == 4 && rig.agent->display_serial(agent_dev_id).has_value(); }));
    rig.settle();
    REQUIRE(rig.notes.size() == 2);
    CHECK(rig.notes[1].second == rig.notes[0].second);
    rig.finish();
}

TEST_CASE("Deselecting the printer, turning the flag off or closing the app ends the retries after too many clients",
          "[ElegooCC2PrinterAgent]")
{
    const int way = GENERATE(0, 1, 2);
    CAPTURE(way);
    LogCapture log;
    auto printer      = std::make_shared<FakePrinter>();
    printer->full_for = 100;
    AgentRig rig(printer, 4, 20ms, [](Slic3r::ElegooCC2Timings& t) { t.too_many_clients_retry = 100ms; });
    REQUIRE(rig.connect());
    REQUIRE(rig.pump([&] { return !rig.notes.empty(); }));
    // Each way shuts the session down before it returns; the flag is noticed by its timer on the GUI thread. A retry
    // may come in before that on a slow machine, so only the attempts after it count.
    if (way == 0)
        rig.agent->disconnect_printer();
    else if (way == 1) {
        *rig.flag = false;
        REQUIRE(rig.pump([&] { return log.count("use_printer_agents is off") == 1; }));
    } else
        rig.agent.reset();
    const unsigned registrations = printer->registrations;
    const std::size_t requests   = rig.http.requests().size();
    rig.settle(300ms); // three retry intervals
    CHECK(printer->registrations == registrations);
    CHECK(rig.http.requests().size() == requests);
    CHECK(rig.connects.empty());
    CHECK(rig.notes.size() == 1);
    rig.finish();
}

TEST_CASE("Connecting without a CC2 preset for the printer starts nothing", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig(std::make_shared<FakePrinter>(), 1, 20ms);
    rig.tokens.clear();
    CHECK_FALSE(rig.connect());
    rig.settle();
    CHECK(rig.http.requests().empty());
    CHECK(rig.connects.empty());
    CHECK(*rig.flag_reads == 1);
    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_ERR_SEND_MSG_FAILED);
    rig.finish();
}

TEST_CASE("A failed CANVAS read after a filament change keeps the dialog snapshot", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    REQUIRE(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    const auto reads = rig.printer->count(2005);

    rig.printer->refuse_canvas = true;
    rig.printer->push_delta({{"machine_status", {{"sub_status", 1150}}}});
    rig.printer->push_delta({{"machine_status", {{"sub_status", 0}}}});
    REQUIRE(until([&] { return rig.printer->count(2005) == reads + 1; }));
    rig.settle();

    const auto canvas = rig.agent->dialog_canvas();
    REQUIRE(canvas);
    CHECK((*canvas)[0][0].type == "PLA");
    rig.finish();
}

TEST_CASE("Destroying the agent drops its queued GUI work", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(until([&] { return rig.gui->size() >= 3; }));

    rig.agent.reset();
    rig.gui->run();
    CHECK(rig.connects.empty());
    CHECK(rig.messages.empty());
    rig.finish();
}

TEST_CASE("Destroying the agent with a pause in flight ends it without a notification", "[ElegooCC2PrinterAgent]")
{
    auto printer                = std::make_shared<FakePrinter>();
    printer->job_command_result = std::nullopt;
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_SUCCESS);
    REQUIRE(until([&] { return rig.printer->count(1021) == 1; }));

    const auto start = Clock::now();
    rig.agent.reset();
    CHECK(Clock::now() - start < 1s);
    rig.settle(600ms); // past the pause's deadline
    CHECK(rig.notes.empty());
    rig.finish();
}

TEST_CASE("Without a session to close the first flag-off sync takes the PR-1 path", "[ElegooCC2PrinterAgent]")
{
    const bool terminal_failure = GENERATE(false, true);
    CAPTURE(terminal_failure);
    auto printer           = std::make_shared<FakePrinter>();
    printer->machine_model = "Centauri Carbon";
    AgentRig rig(printer);
    if (terminal_failure) {
        REQUIRE(rig.connect());
        REQUIRE(rig.pump([&] { return !rig.connects.empty(); })); // the session is released
    } else {
        rig.tokens.clear(); // no CC2 preset: nothing starts
        REQUIRE_FALSE(rig.connect());
    }
    CHECK(rig.send(rig.job_command("pause")) == BAMBU_NETWORK_ERR_SEND_MSG_FAILED);

    *rig.flag = false;
    LogCapture log;
    CHECK_FALSE(rig.agent->fetch_filament_info(agent_dev_id));
    CHECK(log.count("session closed before the filament read") == 0);
    // The last flag read said off, so commands answer as in PR-1.
    CHECK(rig.send(rig.job_command("pause")) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
    rig.finish();
}

namespace {

constexpr char not_connected[]      = "The printer is not connected.";
constexpr char busy[]               = "The printer is busy with another operation.";
constexpr char printing[]           = "The printer is printing. Wait until it is idle.";
constexpr char retrieving[]         = "Retrieving printer information, please try again later.";
constexpr char name_printing[]      = "A file with this name is printing on the printer.";
constexpr char no_storage[]         = "The printer does not have enough free storage for this file.";
constexpr char several_plates[]     = "The project has several plates. Send them one at a time.";
constexpr char no_plate[]           = "The project has no G-code for this plate.";
constexpr char unreadable[]         = "The G-code file could not be read.";
constexpr char remap[]              = "The filament slots changed. Map the filaments again.";
constexpr char unconfirmed[]        = "The printer did not confirm the start. Check the printer before printing again.";
constexpr char not_started[]        = "The printer did not start the print.";
constexpr char bad_access_code[]    = "The printer rejected the access code. Check the access code in the printer preset.";
constexpr char refused_file[]       = "The printer refused the file.";
constexpr char upload_failed[]      = "The upload to the printer failed. Check the connection and try again.";
constexpr char unreadable_colours[] = "The printer could not read the filament list of the file.";
constexpr char wrong_plate[]        = "The selected bed type does not match the file. Please confirm before starting the print.";
constexpr char upload_name[]        = "Cube.gcode";

nlohmann::json printer_status(int status, int sub_status, const std::string& uuid = "", const std::string& filename = "")
{ return {{"machine_status", {{"status", status}, {"sub_status", sub_status}}}, {"print_status", {{"uuid", uuid}, {"filename", filename}}}}; }

const nlohmann::json idle         = printer_status(1, 0);
const nlohmann::json file_sending = printer_status(11, 3000);

std::shared_ptr<FakePrinter> idle_printer()
{
    auto printer  = std::make_shared<FakePrinter>();
    printer->full = idle;
    return printer;
}

// A project archive with the given plates, each holding gcode_size bytes of G-code.
std::string project(const boost::filesystem::path& dir, std::initializer_list<int> plates = {1}, std::size_t gcode_size = 64)
{
    const std::string path = (dir / "Cube.gcode.3mf").string();
    Slic3r::Zipper zip(path);
    const std::string gcode(gcode_size, 'G');
    for (const int plate : plates)
        zip.add_entry("Metadata/plate_" + std::to_string(plate) + ".gcode", gcode.data(), gcode.size());
    zip.finalize();
    return path;
}

// What the print dialog hands the job for the fixture's black PLA in tray 0.
Slic3r::PrintParams print_params(const std::string& archive)
{
    Slic3r::PrintParams params{};
    params.dev_id                = agent_dev_id;
    params.dev_ip                = "127.0.0.1";
    params.password              = "from-dialog";
    params.connection_type       = "lan";
    params.project_name          = "Cube";
    params.filename              = archive;
    params.plate_index           = 1;
    params.task_use_ams          = true;
    params.ams_mapping           = "[0]";
    params.ams_mapping_info      = R"([{"ams":0,"targetColor":"000000FF","filamentType":"PLA"}])";
    params.task_bed_leveling     = true;
    params.task_record_timelapse = false;
    params.task_bed_type         = "cool_plate";
    return params;
}

struct JobRun
{
    int result = 1;
    std::vector<std::tuple<int, int, std::string>> updates;

    std::vector<std::string> errors() const
    {
        std::vector<std::string> out;
        for (const auto& [stage, code, msg] : updates)
            if (stage == Slic3r::PrintingStageERROR)
                out.push_back(msg);
        return out;
    }
    bool reached(int stage) const
    {
        return std::any_of(updates.begin(), updates.end(), [&](const auto& update) { return std::get<0>(update) == stage; });
    }
};

// Runs Print (start) or Send on the calling thread, which stands in for the job thread.
JobRun run_job(ElegooCC2PrinterAgent& agent, const Slic3r::PrintParams& params, bool start, std::function<bool()> cancel = [] { return false; })
{
    JobRun run;
    auto update = [&run](int stage, int code, std::string msg) { run.updates.emplace_back(stage, code, std::move(msg)); };
    run.result  = start ? agent.start_local_print(params, update, cancel) : agent.start_send_gcode_to_sdcard(params, update, cancel, nullptr);
    return run;
}

// An agent connected to the printer, after the print dialog read its CANVAS.
bool dialog_ready(AgentRig& rig)
{ return rig.connect() && rig.connected() && rig.agent->fetch_filament_info_for_print(agent_dev_id); }

std::vector<nlohmann::json> starts(FakePrinter& printer)
{ return printer.locked([](FakePrinter& p) { return p.starts; }); }

} // namespace

TEST_CASE("A print uploads the plate and starts it on the mapped slot", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.result == BAMBU_NETWORK_SUCCESS);
    CHECK(run.errors().empty());
    CHECK(run.reached(Slic3r::PrintingStageUpload));
    // The job ends without the finished stage: the device page follows the start from the status.
    CHECK_FALSE(run.reached(Slic3r::PrintingStageFinished));

    CHECK(rig.printer->puts == 1);
    const auto puts = rig.http.requests();
    REQUIRE_FALSE(puts.empty());
    CHECK(puts.back()["X-Token"] == "tok");
    const auto sent = starts(*rig.printer);
    REQUIRE(sent.size() == 1);
    CHECK(sent[0] == nlohmann::json::parse(R"({"filename":"Cube.gcode","storage_media":"local","config":{"printer_check":true,
        "bedlevel_force":false,"delay_video":false,"print_layout":"B","slot_map":[{"canvas_id":0,"t":0,"tray_id":0}]}})"));
    rig.finish();
}

TEST_CASE("A printer without CANVAS starts with an empty slot map", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer    = idle_printer();
    printer->canvas = {{"error_code", 0}, {"canvas_info", {{"canvas_list", nlohmann::json::array({{{"connected", 0}}})}}}};
    AgentRig rig(printer);
    // With or without the print dialog's read, which finds no CANVAS.
    const bool dialog_read = GENERATE(false, true);
    CAPTURE(dialog_read);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    if (dialog_read)
        REQUIRE(rig.agent->fetch_filament_info_for_print(agent_dev_id));

    auto params         = print_params(project(dir.path()));
    params.task_use_ams = false;
    params.ams_mapping  = "[-1]";
    const auto run      = run_job(*rig.agent, params, true);
    CHECK(run.result == BAMBU_NETWORK_SUCCESS);
    const auto sent = starts(*rig.printer);
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].at("config").at("slot_map") == nlohmann::json::array());
    rig.finish();
}

TEST_CASE("A slot whose type or colour changed since the dialog read refuses the start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // The sidebar may read the slots again after the dialog mapped them; the job still compares with the dialog's colours.
    const bool sidebar_sync = GENERATE(false, true);
    CAPTURE(sidebar_sync);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));

    rig.printer->locked([](FakePrinter& p) { return p.canvas["canvas_info"]["canvas_list"][0]["tray_list"][0]["filament_color"] = "#FFFFFF"; });
    if (sidebar_sync)
        REQUIRE(rig.agent->fetch_filament_info(agent_dev_id));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.result != BAMBU_NETWORK_SUCCESS);
    CHECK(run.errors() == std::vector<std::string>{remap});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A CANVAS the start cannot name or a tray of unknown type refuses the start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const bool other_module = GENERATE(true, false);
    CAPTURE(other_module);
    ScopedTemporaryDir dir("cc2-print");
    auto printer = idle_printer();
    auto& units  = printer->canvas["canvas_info"]["canvas_list"];
    if (other_module) {
        // Module 0 is unplugged and module 1 holds the black PLA the dialog shows; a start always names module 0.
        units[0]["canvas_id"] = 1;
        units.insert(units.begin(), nlohmann::json{{"canvas_id", 0}, {"connected", 0}});
    } else {
        units[0]["tray_list"][0]["filament_type"] = "";
    }
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{remap});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A mapping the printer cannot follow or a bad filament list refuses the start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const int variant = GENERATE(0, 1, 2);
    CAPTURE(variant);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));

    auto params          = print_params(project(dir.path()));
    std::string expected = remap;
    if (variant == 0)
        params.ams_mapping = "[1]"; // an empty tray
    else if (variant == 1)
        rig.printer->locked([](FakePrinter& p) { return p.color_map = nlohmann::json::array(); });
    else
        rig.printer->refuse_canvas = true;
    if (variant == 1)
        expected = unreadable_colours;

    const auto run = run_job(*rig.agent, params, true);
    CHECK(run.errors() == std::vector<std::string>{expected});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A job started elsewhere after the upload refuses our start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer               = idle_printer();
    printer->full_after_upload = printer_status(2, 2075, "job-X", "other.gcode");
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{printing});
    CHECK(rig.printer->puts == 1);
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A 1026 answer retries once with forced leveling", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const int second = GENERATE(0, 1026);
    CAPTURE(second);
    ScopedTemporaryDir dir("cc2-print");
    auto printer           = idle_printer();
    printer->start_answers = {nlohmann::json{{"error_code", 1026}}, nlohmann::json{{"error_code", second}}};
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));

    const auto run  = run_job(*rig.agent, print_params(project(dir.path())), true);
    const auto sent = starts(*rig.printer);
    REQUIRE(sent.size() == 2);
    CHECK(sent[0].at("config").at("bedlevel_force") == false);
    CHECK(sent[1].at("config").at("bedlevel_force") == true);
    if (second == 0) {
        CHECK(run.result == BAMBU_NETWORK_SUCCESS);
        CHECK(run.errors().empty());
    } else {
        CHECK(run.errors() == std::vector<std::string>{not_started});
    }
    rig.finish();
}

TEST_CASE("Another refusal of 1020 ends the job without a retry", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer           = idle_printer();
    printer->start_answers = {nlohmann::json{{"error_code", 5}}};
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{not_started});
    CHECK(starts(*rig.printer).size() == 1);
    rig.finish();
}

TEST_CASE("A lost answer to 1020 is resolved from status without a second start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // Only a new job of our file counts: not the old (empty) job, not another file, not an idle printer.
    const int after = GENERATE(0, 1, 2, 3);
    CAPTURE(after);
    const nlohmann::json statuses[] = {printer_status(2, 2075, "job-new", upload_name), idle, printer_status(2, 2075, "job-new", "other.gcode"),
                                       printer_status(2, 2075, "", upload_name)};
    ScopedTemporaryDir dir("cc2-print");
    auto printer              = idle_printer();
    printer->start_answers    = {std::nullopt};
    printer->full_after_start = statuses[after];
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto params = print_params(project(dir.path()));

    const auto run = run_job(*rig.agent, params, true);
    CHECK(starts(*rig.printer).size() == 1);
    if (after == 0) {
        CHECK(run.result == BAMBU_NETWORK_SUCCESS);
        CHECK(run.errors().empty());
    } else {
        CHECK(run.errors() == std::vector<std::string>{unconfirmed});
    }
    if (after == 1) {
        // The printer started after all. Printing again, as the GUI's generic failure text suggests, is refused
        // before any upload.
        rig.printer->locked([](FakePrinter& p) { return p.full = printer_status(2, 2075, "job-new", upload_name); });
        const auto again = run_job(*rig.agent, params, true);
        CHECK(again.errors() == std::vector<std::string>{printing});
        CHECK(rig.printer->puts == 1);
    }
    rig.finish();
}

TEST_CASE("A full status without a valid status is a failed read before the upload", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const bool start = GENERATE(true, false);
    CAPTURE(start);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    // The cached status is Idle; the next full status names no machine status.
    rig.printer->locked([](FakePrinter& p) { return p.full = {{"print_status", {{"uuid", ""}, {"filename", ""}}}}; });

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), start);
    CHECK(run.errors() == std::vector<std::string>{not_answered});
    CHECK(rig.printer->puts == 0);
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A full status without a valid status does not confirm a lost start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer               = idle_printer();
    printer->start_answers     = {std::nullopt};
    printer->full_after_start  = nlohmann::json{{"print_status", {{"uuid", "job-new"}, {"filename", upload_name}}}};
    printer->delta_after_start = printer_status(2, 2075, "job-new", upload_name);
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(starts(*rig.printer).size() == 1);
    CHECK(run.errors() == std::vector<std::string>{unconfirmed});
    rig.finish();
}

TEST_CASE("While a delta gap is repaired a Print sends nothing", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // A delta is missing before the job, whose reads are answered while the one that repairs the model is not, or it is missing
    // after the job's first status read.
    const bool before = GENERATE(true, false);
    CAPTURE(before);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer(), 1, 10s, [](Slic3r::ElegooCC2Timings& t) { t.rpc_default = 5s; });
    REQUIRE(dialog_ready(rig));
    // A first delta, so the next one can miss an id; shown once the GUI has applied it.
    rig.printer->push_delta({{"heater_bed", {{"temperature", 40}}}});
    REQUIRE(rig.pump([&] { return bed_shown(rig, 40.0); }));
    const nlohmann::json warmer = {{"heater_bed", {{"temperature", 41}}}};
    rig.printer->gap_next_delta = true;
    if (before) {
        rig.printer->drop_full = true;
        rig.printer->push_delta(warmer);
        REQUIRE(until([&] { return !rig.printer->drop_full; }));
        rig.printer->hold_full = false;
    } else {
        rig.printer->locked([&](FakePrinter& p) { return p.delta_on_storage = warmer; });
    }

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    // The job may refuse once the gap is seen, before the fake printer has read the repair request.
    if (!before)
        CHECK(until([&] { return rig.printer->full_held.load(); }));
    rig.printer->hold_full = false;
    CHECK(run.errors() == std::vector<std::string>{retrieving});
    CHECK(rig.printer->puts == 0);
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A session lost during upload aborts before 1020", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // Print with two chunks stops before the second; Send with one chunk fails after it.
    const bool start = GENERATE(true, false);
    CAPTURE(start);
    ScopedTemporaryDir dir("cc2-print");
    auto printer     = idle_printer();
    printer->storage = nlohmann::json{{"internal", {{"total_bytes", 8 * 1048576}, {"used_bytes", 0}}}};
    auto released    = std::make_shared<std::atomic<bool>>(false);
    // The first chunk drops the session and is accepted only once the test saw the session go down.
    printer->on_put = [p = printer.get(), released](std::size_t chunk) -> std::optional<HttpServer::Response> {
        if (chunk == 0) {
            p->drop = true;
            until([&] { return released->load(); });
        }
        return std::nullopt;
    };
    AgentRig rig(printer, 2);
    REQUIRE(dialog_ready(rig));
    const auto params = print_params(project(dir.path(), {1}, start ? 1048577 : 64));

    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, start); });
    const bool uploading = until([&] { return rig.printer->puts == 1; });
    const bool down      = until([&] { return rig.session_down(); });
    *released            = true;
    job.join();

    REQUIRE(uploading);
    REQUIRE(down);
    CHECK(run.errors() == std::vector<std::string>{not_connected});
    CHECK(rig.printer->puts == 1);
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("Send uploads without starting", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // A print of another file does not stop a send.
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), false);
    CHECK(run.result == BAMBU_NETWORK_SUCCESS);
    CHECK(run.errors().empty());
    CHECK_FALSE(run.reached(Slic3r::PrintingStageFinished));
    CHECK(rig.printer->puts == 1);
    CHECK(rig.printer->count(1020) == 0);
    rig.finish();
}

TEST_CASE("A file name that is printing is not overwritten", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer  = std::make_shared<FakePrinter>();
    printer->full = printer_status(2, 2075, "job-A", upload_name);
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), false);
    CHECK(run.errors() == std::vector<std::string>{name_printing});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A verify job sends nothing to the printer", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    const auto methods  = rig.printer->locked([](FakePrinter& p) { return p.methods.size(); });
    const auto requests = rig.http.requests().size();

    Slic3r::PrintParams params{};
    params.dev_id       = agent_dev_id;
    params.project_name = "verify_job";
    params.filename     = (dir.path() / "check_access_code.txt").string();
    params.password     = "from-dialog";
    // The address as the dialog may write it: scheme and case differ, a trailing slash is added.
    const bool written_out = GENERATE(false, true);
    params.dev_ip          = (written_out ? "HTTP://127.0.0.1:" : "127.0.0.1:") + rig.http.port() + (written_out ? "/" : "");
    CAPTURE(params.dev_ip);
    CHECK(rig.agent->start_send_gcode_to_sdcard(params, nullptr, nullptr, nullptr) == BAMBU_NETWORK_SUCCESS);
    const auto all = rig.http.requests();
    REQUIRE(all.size() == requests + 1);
    // The preset's access code, not the dialog's, and no upload.
    CHECK(all.back().method() == boost::beast::http::verb::get);
    CHECK(all.back().target() == "/system/info?X-Token=tok");

    params.dev_ip = "192.0.2.77";
    CHECK(rig.agent->start_send_gcode_to_sdcard(params, nullptr, nullptr, nullptr) != BAMBU_NETWORK_SUCCESS);
    CHECK(rig.http.requests().size() == requests + 1);
    CHECK(rig.printer->locked([](FakePrinter& p) { return p.methods.size(); }) == methods);
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A second Print on the same printer is refused while one runs", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer               = idle_printer();
    printer->full_after_upload = file_sending;
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto params = print_params(project(dir.path()));

    JobRun first;
    std::thread job([&] { first = run_job(*rig.agent, params, true); });
    // The first job waits for the printer to file its upload.
    const bool waiting = until([&] { return rig.printer->filing_reads > 0; });
    const auto second  = run_job(*rig.agent, params, true);
    rig.printer->locked([](FakePrinter& p) { return p.full = idle; });
    job.join();

    REQUIRE(waiting);
    CHECK(second.errors() == std::vector<std::string>{busy});
    CHECK(rig.printer->puts == 1);
    CHECK(first.result == BAMBU_NETWORK_SUCCESS);
    CHECK(starts(*rig.printer).size() == 1);
    rig.finish();
}

TEST_CASE("The printer busy before the upload refuses without uploading", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig; // printing job-A
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{printing});
    CHECK(rig.printer->puts == 0);
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("Too little free storage or no valid storage answer refuses without uploading", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const auto storage = GENERATE(as<std::optional<nlohmann::json>>{}, std::nullopt,
                                  nlohmann::json{{"internal", {{"total_bytes", 1000}, {"used_bytes", 990}}}},
                                  nlohmann::json{{"internal", {{"total_bytes", 1000}, {"used_bytes", 2000}}}},
                                  nlohmann::json{{"internal", {{"total_bytes", 1000}, {"used_bytes", -1}}}},
                                  nlohmann::json{{"internal", {{"total_bytes", 1000.5}, {"used_bytes", 1}}}},
                                  nlohmann::json{{"internal", {{"used_bytes", 1}}}});
    CAPTURE(storage);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    rig.printer->locked([&](FakePrinter& p) { return p.storage = storage; });

    const auto run      = run_job(*rig.agent, print_params(project(dir.path())), true);
    const bool too_full = storage && storage->at("internal").value("total_bytes", nlohmann::json()) == 1000 &&
                          storage->at("internal").at("used_bytes") == 990;
    CHECK(run.errors() == std::vector<std::string>{too_full ? no_storage : not_answered});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A project without one plate to send is refused before the upload", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const int variant = GENERATE(0, 1, 2);
    CAPTURE(variant);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));

    auto params = print_params(project(dir.path(), {1, 2}));
    std::string expected;
    if (variant == 0) {
        params.plate_index = 0; // send all
        expected           = several_plates;
    } else if (variant == 1) {
        params.plate_index = 3;
        expected           = no_plate;
    } else {
        params.filename = (dir.path() / "missing.gcode.3mf").string();
        expected        = unreadable;
    }
    const auto run = run_job(*rig.agent, params, false);
    CHECK(run.errors() == std::vector<std::string>{expected});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("An upload the printer refuses ends the job with its reason", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const int variant = GENERATE(0, 1, 2);
    CAPTURE(variant);
    ScopedTemporaryDir dir("cc2-print");
    auto printer    = idle_printer();
    printer->on_put = [variant](std::size_t) -> std::optional<HttpServer::Response> {
        if (variant == 0)
            return HttpServer::json_response(boost::beast::http::status::unauthorized, R"({"error_code":401})");
        if (variant == 1)
            return HttpServer::json_response(boost::beast::http::status::ok, R"({"error_code":3})");
        return HttpServer::drop_connection();
    };
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));

    const auto run         = run_job(*rig.agent, print_params(project(dir.path())), true);
    const char* expected[] = {bad_access_code, refused_file, upload_failed};
    CHECK(run.errors() == std::vector<std::string>{expected[variant]});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A cancelled job ends without an error message", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true, [] { return true; });
    CHECK(run.result == BAMBU_NETWORK_ERR_CANCELED);
    CHECK(run.errors().empty());
    CHECK(rig.printer->puts == 0);
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A printer that keeps filing the upload refuses the start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer               = idle_printer();
    printer->full_after_upload = file_sending;
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{not_answered});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("Without a connected session Print and Send say the printer is not connected", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    REQUIRE(rig.agent->disconnect_printer() == BAMBU_NETWORK_SUCCESS);

    const bool start = GENERATE(true, false);
    const auto run   = run_job(*rig.agent, print_params(project(dir.path())), start);
    CHECK(run.errors() == std::vector<std::string>{not_connected});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("Releasing the agent while a job waits does not free the session under it", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer               = idle_printer();
    printer->full_after_upload = file_sending;
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto params = print_params(project(dir.path()));

    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, true); });
    // The job polls the status while the printer files the upload.
    const bool waiting = until([&] { return rig.printer->filing_reads > 0; });
    rig.agent.reset();
    job.join();

    REQUIRE(waiting);
    CHECK(run.result != BAMBU_NETWORK_SUCCESS);
    CHECK(run.errors() == std::vector<std::string>{not_connected});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

namespace {
constexpr char not_this_printer[] = "The printer at the preset address is not the connected printer.";
} // namespace

TEST_CASE("Print and Send refuse a preset that no longer points at the connected printer", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const bool start = GENERATE(true, false);
    const bool empty = GENERATE(true, false);
    CAPTURE(start, empty);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    if (empty)
        rig.tokens.clear();
    else
        rig.target_port = "1";
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), start);
    CHECK(run.errors() == std::vector<std::string>{not_this_printer});
    CHECK(rig.printer->puts == 0);
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("The upload goes only to the printer the session is connected to", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const bool start = GENERATE(true, false);
    CAPTURE(start);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    // Another CC2 answers HTTP at the preset's address now.
    rig.printer->other_serial = true;

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), start);
    CHECK(run.errors() == std::vector<std::string>{not_this_printer});
    CHECK(rig.printer->puts == 0);
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("An access code the receiver refuses stops the job before the upload", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    rig.printer->refuse_token = true;

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), false);
    CHECK(run.errors() == std::vector<std::string>{bad_access_code});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A retry after 1026 checks the start conditions again", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // While the first start waits for its 1026: a used slot changes colour, the job is cancelled, the printer leaves the start
    // state without a job, or it stays idle but no longer names the job that is over.
    const int change = GENERATE(0, 1, 2, 3);
    CAPTURE(change);
    ScopedTemporaryDir dir("cc2-print");
    auto printer           = idle_printer();
    printer->start_answers = {nlohmann::json{{"error_code", 1026}}};
    if (change == 0) {
        auto white = printer->canvas;
        white["canvas_info"]["canvas_list"][0]["tray_list"][0]["filament_color"] = "#FFFFFF";
        printer->canvas_after_start                                               = white;
    } else if (change == 2) {
        printer->full_after_start = file_sending;
    } else if (change == 3) {
        printer->full                          = printer_status(1, 0, "job-A", "a.gcode");
        printer->full["print_status"]["state"] = "complete";
        printer->full_after_start              = idle;
    }
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true,
                             [&, change] { return change == 1 && !starts(*rig.printer).empty(); });
    CHECK(starts(*rig.printer).size() == 1);
    if (change == 1) {
        CHECK(run.result == BAMBU_NETWORK_ERR_CANCELED);
        CHECK(run.errors().empty());
    } else {
        CHECK(run.errors() == std::vector<std::string>{change == 0 ? remap : change == 2 ? printing : retrieving});
    }
    rig.finish();
}

TEST_CASE("A start refused where it is queued ends the job even when the status later shows our file",
          "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer = idle_printer();
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    // Between the last CANVAS read and the start the printer leaves the start state, then reports a job of our file.
    rig.printer->locked([](FakePrinter& p) {
        p.delta_on_canvas   = nlohmann::json{{"machine_status", {{"status", 11}, {"sub_status", 3000}}}};
        p.full_after_canvas = printer_status(2, 2075, "job-new", upload_name);
        return 0;
    });

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.result != BAMBU_NETWORK_SUCCESS);
    CHECK(run.errors() == std::vector<std::string>{printing});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A job that starts our file during the storage read stops the upload", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const bool start = GENERATE(true, false);
    CAPTURE(start);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    rig.printer->locked([](FakePrinter& p) { return p.delta_on_storage = printer_status(2, 2075, "job-Z", upload_name); });

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), start);
    CHECK(run.errors() == std::vector<std::string>{start ? printing : name_printing});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("Send waits for a running job whose file name is unknown", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer  = std::make_shared<FakePrinter>();
    printer->full = printer_status(2, 2075, "job-A", "");
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), false);
    CHECK(run.errors() == std::vector<std::string>{printing});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("Send treats a new job whose name has not arrived as unknown", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig; // printing job-A, a.gcode
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    // Between the storage read and the first chunk the printer starts job-B, whose name comes later.
    rig.printer->locked([](FakePrinter& p) { return p.delta_on_storage = nlohmann::json{{"print_status", {{"uuid", "job-B"}}}}; });

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), false);
    CHECK(run.errors() == std::vector<std::string>{printing});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A dotted project name keeps every dot in the uploaded name", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // What PrintJob (the project name) and SendJob (the project name with .gcode.3mf) pass for the same project, and a
    // Print without a project name, which uploads under the archive's own name.
    struct Case
    {
        bool start;
        const char* project_name;
        const char* uploaded;
    };
    const Case cases[] = {
        {true, "Cube.v2", "Cube.v2.gcode"},
        {false, "Cube.v2.gcode.3mf", "Cube.v2.gcode"},
        {true, "Cube.gcode.3mf", "Cube.gcode.3mf.gcode"},
        {false, "Cube.gcode.3mf.gcode.3mf", "Cube.gcode.3mf.gcode"},
        {true, "", "Cube.gcode"},
    };
    const auto& c = cases[GENERATE(0, 1, 2, 3, 4)];
    CAPTURE(c.start, c.project_name);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));

    auto params         = print_params(project(dir.path()));
    params.project_name = c.project_name;
    const auto run      = run_job(*rig.agent, params, c.start);
    CHECK(run.errors().empty());
    const auto requests = rig.http.requests();
    REQUIRE_FALSE(requests.empty());
    CHECK(requests.back()["X-File-Name"] == c.uploaded);
    if (c.start) {
        const auto sent = starts(*rig.printer);
        REQUIRE(sent.size() == 1);
        CHECK(sent[0].at("filename") == c.uploaded);
        const auto details = rig.printer->locked([](FakePrinter& p) { return p.details; });
        REQUIRE_FALSE(details.empty());
        CHECK(details.back().at("filename") == c.uploaded);
    }
    rig.finish();
}

TEST_CASE("A printer that answers Idle only after the filing limit does not start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer               = idle_printer();
    printer->full_after_upload = file_sending;
    printer->idle_late         = 250ms;
    AgentRig rig(printer, 1, 10s, [](Slic3r::ElegooCC2Timings& t) { t.file_sending_limit = 150ms; });
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{not_answered});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("Releasing the agent while the start's outcome is unknown ends the job at once", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer              = idle_printer();
    printer->start_answers    = {std::nullopt};
    printer->full_after_start = idle;
    AgentRig rig(printer, 1, 10s, [](Slic3r::ElegooCC2Timings& t) { t.outcome_limit = 5s; });
    REQUIRE(dialog_ready(rig));
    const auto params = print_params(project(dir.path()));

    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, true); });
    // The start went out, then the job asks for the status to learn its outcome.
    const bool sent    = until([&] { return starts(*rig.printer).size() == 1; });
    const auto reads   = rig.printer->count(1002);
    const bool polling = until([&] { return rig.printer->count(1002) > reads; });
    const auto released_at = Clock::now();
    rig.agent.reset();
    job.join();
    const auto ended_after = Clock::now() - released_at;

    REQUIRE(sent);
    REQUIRE(polling);
    CHECK(ended_after < 2s);
    CHECK(run.errors() == std::vector<std::string>{unconfirmed});
    CHECK(starts(*rig.printer).size() == 1);
    rig.finish();
}

TEST_CASE("Releasing the agent right after a job takes its state does not touch the agent", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    const auto params = print_params(project(dir.path()));

    // The job stops once it holds the agent's state and before it reads the dialog's snapshot, until the agent is gone.
    std::atomic<bool> entered{false}, released{false};
    *rig.job_entered = [&] {
        entered = true;
        until([&] { return released.load(); });
    };
    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, true); });
    const bool in_job = until([&] { return entered.load(); });
    rig.agent.reset();
    released = true;
    job.join();

    REQUIRE(in_job);
    CHECK(run.errors() == std::vector<std::string>{not_connected});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A bad filament list is reported even when CANVAS cannot be read", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    rig.printer->locked([](FakePrinter& p) { return p.color_map = nlohmann::json::array(); });
    rig.printer->silent_canvas = true;

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{unreadable_colours});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("An unanswered CANVAS read before the start asks for a new mapping", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    rig.printer->silent_canvas = true;

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{remap});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

namespace {
Slic3r::PrintParams verify_params(const boost::filesystem::path& dir, const std::string& dev_ip)
{
    Slic3r::PrintParams params{};
    params.dev_id       = agent_dev_id;
    params.project_name = "verify_job";
    params.filename     = (dir / "check_access_code.txt").string();
    params.password     = "from-dialog";
    params.dev_ip       = dev_ip;
    return params;
}
constexpr char address_mismatch[] = "The printer address does not match the printer preset. Fix the preset and try again.";
} // namespace

TEST_CASE("A verify job logs why the address or access code fails", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    const auto requests = rig.http.requests().size();
    LogCapture log;

    // A secure address is refused before any request, like any other address the preset does not hold.
    const std::string address = GENERATE(as<std::string>{}, "https://127.0.0.1:", "192.0.2.77:");
    CAPTURE(address);
    auto params = verify_params(dir.path(), address + rig.http.port());
    CHECK(rig.agent->start_send_gcode_to_sdcard(params, nullptr, nullptr, nullptr) != BAMBU_NETWORK_SUCCESS);
    CHECK(rig.http.requests().size() == requests);
    CHECK(log.count(address_mismatch) == 1);

    // The right address with an access code the printer refuses.
    rig.printer->refuse_token = true;
    params.dev_ip             = "127.0.0.1:" + rig.http.port();
    CHECK(rig.agent->start_send_gcode_to_sdcard(params, nullptr, nullptr, nullptr) != BAMBU_NETWORK_SUCCESS);
    CHECK(rig.http.requests().size() == requests + 1);
    CHECK(log.count(bad_access_code) == 1);
    rig.finish();
}

TEST_CASE("Addresses compare without the http scheme, case, a trailing slash or port 80", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const auto plain = ElegooCC2PrinterAgent::normalize_address("127.0.0.1");
    for (const char* same : {"127.0.0.1", "127.0.0.1:80", "http://127.0.0.1:80/", "HTTP://127.0.0.1", "127.0.0.1//"}) {
        CAPTURE(same);
        CHECK(ElegooCC2PrinterAgent::normalize_address(same) == plain);
    }
    CHECK(ElegooCC2PrinterAgent::normalize_address("Printer.Local:8080/") == "printer.local:8080");
    for (const char* other : {"https://127.0.0.1", "127.0.0.1:8080", "127.0.0.2", "127.0.0.1:800"}) {
        CAPTURE(other);
        CHECK(ElegooCC2PrinterAgent::normalize_address(other) != plain);
    }
}

TEST_CASE("Cancelling during the last reads before a start writes no start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // The CANVAS read right before the first start, or before the start that follows a 1026, is held while the user
    // cancels.
    const bool retry = GENERATE(false, true);
    CAPTURE(retry);
    ScopedTemporaryDir dir("cc2-print");
    auto printer = idle_printer();
    if (retry) {
        printer->start_answers           = {nlohmann::json{{"error_code", 1026}}};
        printer->hold_canvas_after_start = true;
    }
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    if (!retry)
        rig.printer->hold_canvas = true;
    const auto params = print_params(project(dir.path()));

    std::atomic<bool> cancel{false};
    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, true, [&] { return cancel.load(); }); });
    const bool held          = until([&] { return rig.printer->canvas_held.load(); });
    cancel                   = true;
    rig.printer->hold_canvas = false;
    job.join();

    REQUIRE(held);
    CHECK(run.result == BAMBU_NETWORK_ERR_CANCELED);
    CHECK(run.errors().empty());
    CHECK(starts(*rig.printer).size() == (retry ? 1u : 0u));
    rig.finish();
}

TEST_CASE("A job that starts our file or a cancel during the receiver check stops the upload", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // 0: a job of our file starts; 1: the user cancels; 2: the user cancels and the held answer is then a 401.
    const int variant = GENERATE(0, 1, 2);
    CAPTURE(variant);
    const bool cancel_it = variant > 0;
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    const auto params      = print_params(project(dir.path()));
    rig.printer->hold_info = true;

    std::atomic<bool> cancel{false};
    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, false, [&] { return cancel.load(); }); });
    // While /system/info is held, the printer starts a job of our file and the session applies it, or the user cancels.
    const bool checking = until([&] { return rig.printer->info_held.load(); });
    bool applied        = true;
    if (cancel_it) {
        cancel = true;
        rig.printer->refuse_token = variant == 2;
    } else {
        const auto queued = rig.gui->size();
        rig.printer->push_delta(printer_status(2, 2075, "job-Z", upload_name));
        applied = until([&] { return rig.gui->size() > queued; });
    }
    rig.printer->hold_info = false;
    job.join();

    REQUIRE(checking);
    REQUIRE(applied);
    if (cancel_it) {
        CHECK(run.result == BAMBU_NETWORK_ERR_CANCELED);
        CHECK(run.errors().empty());
    } else {
        CHECK(run.errors() == std::vector<std::string>{name_printing});
    }
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A lost answer is not confirmed by the job that was there before the start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer  = std::make_shared<FakePrinter>();
    // A finished job of our file: the printer may start, and its job keeps a uuid.
    printer->full = {{"machine_status", {{"status", 1}, {"sub_status", 0}}},
                     {"print_status", {{"uuid", "job-old"}, {"filename", upload_name}, {"state", "complete"}}}};
    printer->start_answers    = {std::nullopt};
    printer->full_after_start = printer_status(2, 2075, "job-old", upload_name);
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{unconfirmed});
    CHECK(starts(*rig.printer).size() == 1);
    rig.finish();
}

TEST_CASE("A CANVAS read before a start fails with the session or asks for a new mapping", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // The agent closes its session while the read waits, or the printer drops the connection instead of answering.
    const bool session_closed = GENERATE(true, false);
    CAPTURE(session_closed);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    const auto params = print_params(project(dir.path()));
    if (session_closed)
        rig.printer->hold_canvas = true;
    else
        rig.printer->drop_on_canvas = true;

    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, true); });
    bool held = true;
    if (session_closed) {
        held = until([&] { return rig.printer->canvas_held.load(); });
        rig.agent->disconnect_printer();
        rig.printer->hold_canvas = false;
    }
    job.join();

    REQUIRE(held);
    CHECK(run.errors() == std::vector<std::string>{session_closed ? not_connected : remap});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A printer that files the upload while it arrives does not stop the upload", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer     = idle_printer();
    printer->storage = nlohmann::json{{"internal", {{"total_bytes", 8 * 1048576}, {"used_bytes", 0}}}};
    // After the first chunk the printer reports status 11, marked by a bed temperature no other status carries; the
    // chunk is accepted once the test saw the session apply it.
    auto filing = file_sending;
    filing["heater_bed"] = {{"temperature", 77}};
    auto released        = std::make_shared<std::atomic<bool>>(false);
    auto held            = std::make_shared<std::atomic<bool>>(false); // the test, not the wait's limit, released the chunk
    printer->on_put      = [p = printer.get(), filing, released, held](std::size_t chunk) -> std::optional<HttpServer::Response> {
        if (chunk == 0) {
            p->push_delta(filing);
            *held = until([&] { return released->load(); });
            p->locked([](FakePrinter& f) { return f.full = idle; }); // filed
        }
        return std::nullopt;
    };
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto params = print_params(project(dir.path(), {1}, 1048577));

    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, true); });
    const bool first_chunk = until([&] { return rig.printer->puts == 1; });
    // The session's own status, as pushall delivers it to the GUI.
    const bool filing_seen = until([&] {
        rig.send({{"pushing", {{"command", "pushall"}}}});
        rig.gui->run();
        return !rig.messages.empty() && rig.messages.back().at("print").value("bed_temper", 0.0) == 77.0;
    });
    *released = true;
    job.join();

    REQUIRE(first_chunk);
    CHECK(filing_seen);
    CHECK(*held);
    CHECK(rig.printer->puts == 2);
    CHECK(run.errors().empty());
    CHECK(run.result == BAMBU_NETWORK_SUCCESS);
    CHECK(starts(*rig.printer).size() == 1);
    rig.finish();
}

TEST_CASE("A job whose session ended before the upload sends no receiver check", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    const auto params        = print_params(project(dir.path()));
    const auto storage_reads = rig.printer->count(1048);

    // The job asks whether it is cancelled after its storage read; there it waits until the agent disconnected.
    std::atomic<bool> paused{false}, released{false};
    auto cancelled = [&] {
        if (!paused && rig.printer->count(1048) > storage_reads) {
            paused = true;
            until([&] { return released.load(); });
        }
        return false;
    };
    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, true, cancelled); });
    const bool at_upload = until([&] { return paused.load(); });
    const auto requests  = rig.http.requests().size();
    rig.agent->disconnect_printer();
    released = true;
    job.join();

    REQUIRE(at_upload);
    CHECK(run.errors() == std::vector<std::string>{not_connected});
    CHECK(rig.http.requests().size() == requests);
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A job logs what it is and the results of the receiver and storage checks", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    LogCapture log;

    CHECK(rig.agent->start_send_gcode_to_sdcard(verify_params(dir.path(), "127.0.0.1:" + rig.http.port()), nullptr, nullptr,
                                                nullptr) == BAMBU_NETWORK_SUCCESS);
    CHECK(log.count("Elegoo CC2 verify succeeded") == 1);
    CHECK(log.count("Elegoo CC2 send succeeded") == 0);

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), false);
    REQUIRE(run.result == BAMBU_NETWORK_SUCCESS);
    // Each line ends with its result: no serial number, access code, file name or address follows it.
    CHECK(log.count("Elegoo CC2 receiver check: the connected printer\n") == 1);
    CHECK(log.count("Elegoo CC2 free storage check: enough\n") == 1);
    CHECK(log.count("Elegoo CC2 send succeeded") == 1);
    CHECK(log.count("TESTSN01") == 0);
    rig.finish();
}

TEST_CASE("A lost storage answer is logged as the free storage check's result", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.printer->locked([](FakePrinter& p) { return p.storage = std::nullopt; }); // 1048 goes unanswered
    LogCapture log;

    const auto run = run_job(*rig.agent, print_params(project(dir.path())), false);
    CHECK(run.errors() == std::vector<std::string>{not_answered});
    CHECK(rig.printer->puts == 0);
    CHECK(log.count("Elegoo CC2 free storage check: no answer\n") == 1);
    rig.finish();
}

TEST_CASE("The CC2 agent offers no firmware update", "[ElegooCC2PrinterAgent]")
{
    ElegooCC2PrinterAgent agent("");
    CHECK_FALSE(agent.supports_firmware_update());
}

TEST_CASE("The CC2 agent offers no slot refresh, which it cannot send", "[ElegooCC2PrinterAgent]")
{
    // The CANVAS reads a spool's RFID only during a load started on the printer [OWNER 2026-12-26]
    ElegooCC2PrinterAgent agent("");
    CHECK_FALSE(agent.supports_ams_slot_refresh());
    CHECK(agent.command_ams_refresh_rfid("dev", 0, 0, 0, true) == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED);
}

TEST_CASE("The CC2 agent offers no fan control", "[ElegooCC2PrinterAgent]")
{
    ElegooCC2PrinterAgent agent("");
    CHECK_FALSE(agent.supports_fan_control());
}

TEST_CASE("The CC2 agent reports a speed mode and no percent", "[ElegooCC2PrinterAgent]")
{
    ElegooCC2PrinterAgent agent("");
    CHECK_FALSE(agent.reports_speed_percent());
}

TEST_CASE("The CC2 agent clears the filament path its one-status unload leaves", "[ElegooCC2PrinterAgent]")
{
    ElegooCC2PrinterAgent agent("");
    CHECK(agent.clears_filament_path_without_tray());
}

TEST_CASE("The CC2 printer type resolves to its own picture", "[ElegooCC2PrinterAgent]")
{
    const boost::filesystem::path profiles(PROFILES_DIR);
    const Slic3r::ScopeGuard restore_resources([previous = Slic3r::resources_dir()] { Slic3r::set_resources_dir(previous); });
    auto agent = std::make_shared<ElegooCC2PrinterAgent>("");

    Slic3r::set_resources_dir("");
    CHECK_FALSE(agent->display_picture().has_value());

    Slic3r::set_resources_dir(profiles.parent_path().string());
    const auto picture = agent->display_picture();
    REQUIRE(picture.has_value());
    REQUIRE(boost::filesystem::is_regular_file(*picture));
    CHECK(boost::filesystem::equivalent(*picture, profiles / "Elegoo" / "Elegoo Centauri Carbon 2_cover.png"));

    Slic3r::NetworkAgent network(nullptr, agent);
    Slic3r::MachineObject printer(nullptr, &network, "CC2", "test-device", "192.0.2.10");
    printer.printer_type = cc2_model_id;
    const auto source = Slic3r::GUI::MachineInfoPanel::printer_picture_source(printer);
    REQUIRE(source.custom_file.has_value());
    CHECK(*source.custom_file == *picture);
    CHECK(source.fallback_resource == "printer_thumbnail_png");

    static bool handlers_initialized = [] {
        wxImage::InitStandardHandlers();
        wxInitAllImageHandlers();
        return true;
    }();
    (void) handlers_initialized;
    const auto image = Slic3r::GUI::MachineInfoPanel::load_printer_picture_image(*picture, 160);
    REQUIRE(image.has_value());
    CHECK(image->IsOk());
    CHECK(image->GetWidth() == 160);
    CHECK(image->GetHeight() == 160);
}

TEST_CASE("A slot change the session received after the last CANVAS read stops the start",
          "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // the 2005 answer matches the dialog, then a 6000 delta turns the mapped tray 0 white before the 1020.
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    rig.printer->locked([](FakePrinter& p) {
        auto white = p.canvas.at("canvas_info");
        white["canvas_list"][0]["tray_list"][0]["filament_color"] = "#FFFFFF";
        p.delta_after_canvas = nlohmann::json{{"canvas_info", white}, {"heater_bed", {{"temperature", 59}}}};
        return 0;
    });
    // Seeing the temperature from the same delta proves the session applied the slot change.
    const auto reads = rig.printer->count(2005);
    bool applied = false;
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true, [&] {
        if (rig.printer->count(2005) > reads && !applied)
            applied = rig.pump([&] { return bed_shown(rig, 59); });
        return false;
    });
    REQUIRE(applied);
    CHECK(starts(*rig.printer).empty());
    CHECK(run.errors() == std::vector<std::string>{remap});
    rig.finish();
}

TEST_CASE("Another CC2 at the address that refuses the registration shows no camera",
          "[ElegooCC2PrinterAgent]")
{
    // the confirmed printer A is replaced by B at the same address; B's client list is full.
    auto printer = std::make_shared<FakePrinter>();
    AgentRig rig(printer, 4, 20ms, [](Slic3r::ElegooCC2Timings& t) { t.too_many_clients_retry = 100ms; });
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    REQUIRE_FALSE(rig.agent->get_camera_url().empty());

    printer->other_serial = true;
    printer->full_for     = 100;
    printer->drop         = true;
    REQUIRE(rig.pump([&] { return !rig.notes.empty(); })); // B refused the registration
    CHECK(rig.agent->get_camera_url().empty());
    printer->full_for = 0;
    REQUIRE(rig.pump([&] { return rig.agent->display_serial(agent_dev_id) == "OTHERSN9"; }));
    CHECK_FALSE(rig.agent->get_camera_url().empty());
    rig.finish();
}

TEST_CASE("A stop confirmed for a print that ended does not stop the next print", "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    REQUIRE(rig.messages.back().at("print").at("job_id") == "job-A");
    // A stop meant for job-A that does not say so, as MachineObject sends it for an agent that does not bind commands.
    const auto confirmed = print_command("stop");

    rig.hidden_delta({{"machine_status", {{"sub_status", 2077}}}});
    rig.hidden_delta({{"print_status", {{"uuid", ""}, {"filename", ""}}}});
    rig.hidden_delta({{"machine_status", {{"status", 1}, {"sub_status", 0}}}, {"print_status", {{"state", "complete"}}}});
    auto job_b                     = printer_status(2, 2075, "job-B", "b.gcode");
    job_b["print_status"]["state"] = "printing";
    rig.hidden_delta(job_b);
    rig.settle();
    REQUIRE(rig.messages.back().at("print").at("job_id") == "job-B");

    rig.send(confirmed);
    rig.settle();
    CHECK(rig.printer->count(1022) == 0);
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].second == "The printer did not stop the print.");

    // A stop for the print now shown is sent.
    rig.send(rig.job_command("stop"));
    CHECK(rig.pump([&] { return rig.printer->count(1022) == 1; }));
    rig.finish();
}

TEST_CASE("A job command without a valid job id is refused", "[ElegooCC2PrinterAgent]")
{
    const std::string command = GENERATE(as<std::string>{}, "pause", "resume", "stop");
    const auto job_id         = GENERATE(std::optional<nlohmann::json>(), std::optional<nlohmann::json>(7),
                                         std::optional<nlohmann::json>(nlohmann::json(nullptr)), std::optional<nlohmann::json>(""));
    const bool cleared        = GENERATE(false, true); // the printer clears the uuid while the print goes on
    CAPTURE(command, job_id ? job_id->dump() : "missing", cleared);
    auto printer                                  = std::make_shared<FakePrinter>();
    printer->full["machine_status"]["sub_status"] = 2502; // paused, so each of the three would be sent
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    if (cleared) {
        rig.hidden_delta({{"print_status", {{"uuid", ""}}}});
        rig.settle();
    }
    auto envelope = print_command(command);
    if (job_id)
        envelope["print"]["job_id"] = *job_id;
    rig.send(envelope);
    CHECK(rig.pump([&] { return !rig.notes.empty(); }));
    rig.settle();
    CHECK(rig.printer->count(1021) + rig.printer->count(1022) + rig.printer->count(1023) == 0);
    CHECK(rig.notes.size() == 1);
    rig.finish();
}

TEST_CASE("The CC2 agent binds job commands to the job shown", "[ElegooCC2PrinterAgent]")
{ CHECK(ElegooCC2PrinterAgent("").binds_job_commands()); }

namespace {
nlohmann::json stop_for(const nlohmann::json& job_id) { return {{"print", {{"command", "stop"}, {"param", ""}, {"job_id", job_id}}}}; }
} // namespace

TEST_CASE("A stop for a finished print is not sent to the next run before its uuid arrives",
          "[ElegooCC2PrinterAgent]")
{
    AgentRig rig;
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    // job-A ends and the printer keeps its uuid; the next run prepares before it names its own.
    rig.hidden_delta({{"machine_status", {{"status", 2}, {"sub_status", 2077}}}});
    rig.settle();
    REQUIRE(rig.messages.back().at("print").at("gcode_state") == "FINISH");
    rig.hidden_delta({{"machine_status", {{"status", 2}, {"sub_status", 1045}}}});
    rig.settle();
    REQUIRE(rig.messages.back().at("print").at("gcode_state") == "RUNNING");

    rig.send(stop_for("job-A"));
    rig.settle();
    CHECK(rig.printer->count(1022) == 0);
    rig.finish();
}

TEST_CASE("A resume is sent only to a paused print", "[ElegooCC2PrinterAgent]")
{
    // Printing; still pausing (2501); recovering from a power loss (15).
    const auto [status, sub_status] = GENERATE(table<int, int>({{2, 2075}, {2, 2501}, {15, 0}}));
    CAPTURE(status, sub_status);
    auto printer  = std::make_shared<FakePrinter>();
    printer->full = printer_status(status, sub_status, "job-A", "a.gcode");
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    rig.send(rig.job_command("resume"));
    rig.settle();
    CHECK(printer->count(1023) == 0);
    rig.finish();
}

TEST_CASE("A job command is refused when the printer has moved on unseen", "[ElegooCC2PrinterAgent]")
{
    const std::string command = GENERATE(as<std::string>{}, "pause", "resume", "stop");
    const auto now            = GENERATE(idle_status(), printer_status(2, 2075, "job-B", "b.gcode"));
    CAPTURE(command, now.dump());
    auto printer  = std::make_shared<FakePrinter>();
    printer->full = printer_status(2, 2502, "job-A", "a.gcode"); // paused, so each of the three would be sent
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.settle();
    printer->locked([&](FakePrinter& p) { return p.full = now; }); // the deltas that said so were lost
    rig.send(rig.job_command(command));
    CHECK(rig.pump([&] { return !rig.notes.empty(); }));
    rig.settle();
    CHECK(printer->count(1021) + printer->count(1022) + printer->count(1023) == 0);
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].second == "The printer did not " + command + " the print.");
    rig.finish();
}

TEST_CASE("Send refuses a status that contradicts itself about a job", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // Idle, but printing: our file without a job, or another file. Idle with a state this code does not know. Printing
    // another file that is complete.
    const std::string full = GENERATE(as<std::string>{},
        R"({"machine_status":{"status":1},"print_status":{"state":"printing","filename":"Cube.gcode"}})",
        R"({"machine_status":{"status":1},"print_status":{"uuid":"job-A","state":"printing","filename":"other.gcode"}})",
        R"({"machine_status":{"status":1,"sub_status":0},"print_status":{"uuid":"","state":"unknown"}})",
        R"({"machine_status":{"status":2,"sub_status":2075},"print_status":{"uuid":"job-A","state":"complete","filename":"other.gcode"}})");
    CAPTURE(full);
    ScopedTemporaryDir dir("cc2-print");
    auto printer  = std::make_shared<FakePrinter>();
    printer->full = nlohmann::json::parse(full);
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), false);
    CHECK(run.errors() == std::vector<std::string>{retrieving});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A Print is refused while the printer's idle status says a state it cannot have", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const std::string state = GENERATE(as<std::string>{}, "unknown", "printing", "paused");
    CAPTURE(state);
    ScopedTemporaryDir dir("cc2-print");
    auto printer                           = idle_printer();
    printer->full["print_status"]["state"] = state;
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{retrieving});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A job the status read reports next to a CANVAS change stops the upload", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    // No delta names the job: only the answer of the job's own read does, after a delta with the active tray alone.
    rig.printer->locked([](FakePrinter& p) {
        p.delta_on_full = nlohmann::json{{"canvas_info", {{"active_tray_id", 1}}}};
        p.full          = printer_status(2, 2075, "job-B", upload_name);
        return 0;
    });
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), false);
    CHECK(run.errors() == std::vector<std::string>{name_printing});
    CHECK(rig.printer->puts == 0);
    rig.finish();
}

TEST_CASE("A CANVAS answer that comes after a newer one does not allow the start", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    // The mapped tray 0 turns white in a lost delta while the job reads the CANVAS. The read that repairs the gap shows it
    // white, then the answer to the job's read still shows it black.
    rig.printer->locked([](FakePrinter& p) {
        auto white = p.canvas;
        white["canvas_info"]["canvas_list"][0]["tray_list"][0]["filament_color"] = "#FFFFFF";
        p.canvas_after_late_answer = white;
        return 0;
    });
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(starts(*rig.printer).empty());
    CHECK(run.errors() == std::vector<std::string>{remap});
    rig.finish();
}

TEST_CASE("A CANVAS connected after the last read stops a start without a slot map",
          "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer         = idle_printer();
    const auto connected = printer->canvas.at("canvas_info");
    printer->canvas      = {{"error_code", 0}, {"canvas_info", {{"canvas_list", nlohmann::json::array({{{"connected", 0}}})}}}};
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    rig.printer->locked([&](FakePrinter& p) {
        p.delta_after_canvas = nlohmann::json{{"canvas_info", connected}, {"heater_bed", {{"temperature", 59}}}};
        return 0;
    });

    auto params         = print_params(project(dir.path()));
    params.task_use_ams = false;
    params.ams_mapping  = "[-1]";
    const auto reads    = rig.printer->count(2005);
    bool applied        = false;
    const auto run      = run_job(*rig.agent, params, true, [&] {
        if (rig.printer->count(2005) > reads && !applied)
            applied = rig.pump([&] { return bed_shown(rig, 59); });
        return false;
    });
    REQUIRE(applied);
    CHECK(starts(*rig.printer).empty());
    CHECK(run.errors() == std::vector<std::string>{remap});
    rig.finish();
}

TEST_CASE("A start follows a CANVAS change in a delta without an id only once the CANVAS is read again",
          "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // During the last read before the start the mapped tray 0 turns from PLA to PETG, a printer without a CANVAS gets one, or
    // tray 1, which the file does not use, changes.
    enum { MappedTray, Connected, OtherTray };
    const int change    = GENERATE(MappedTray, Connected, OtherTray);
    const bool repaired = change == OtherTray || GENERATE(false, true); // the session has read it again before the start
    CAPTURE(change, repaired);
    ScopedTemporaryDir dir("cc2-print");
    auto printer = idle_printer();
    auto params  = print_params(project(dir.path()));
    auto changed = printer->canvas;
    if (change == Connected) {
        printer->canvas     = {{"error_code", 0}, {"canvas_info", {{"canvas_list", nlohmann::json::array({{{"connected", 0}}})}}}};
        params.task_use_ams = false;
        params.ams_mapping  = "[-1]";
    } else {
        changed["canvas_info"]["canvas_list"][0]["tray_list"][change == MappedTray ? 0 : 1]["filament_type"] = "PETG";
    }
    printer->canvas_without_id = changed;
    AgentRig rig(printer, 1, 10s, [](Slic3r::ElegooCC2Timings& t) { t.rpc_default = 5s; });
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    if (change != Connected)
        REQUIRE(rig.agent->fetch_filament_info_for_print(agent_dev_id));

    // The job asks whether it is cancelled between that last read and the start.
    const auto run = run_job(*rig.agent, params, true, [&] {
        if (repaired && rig.printer->hold_full) {
            const auto reads       = rig.printer->count(2005);
            rig.printer->hold_full = false;
            if (until([&] { return rig.printer->count(2005) > reads; }, 1s))
                (void) rig.agent->fetch_filament_info(agent_dev_id); // its answer comes after the one to the session's own read
        }
        return false;
    });

    rig.printer->hold_full = false;
    CHECK(starts(*rig.printer).size() == (change == OtherTray ? 1 : 0));
    if (change == OtherTray)
        CHECK(run.errors().empty());
    else
        CHECK(run.errors() == std::vector<std::string>{repaired ? remap : retrieving});
    rig.finish();
}

TEST_CASE("A CANVAS answer older than a slot change the session received does not allow the start",
          "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    // The mapped tray 0 turns white; the 2005 answer that follows the delta still shows it black.
    rig.printer->locked([](FakePrinter& p) {
        auto white = p.canvas.at("canvas_info");
        white["canvas_list"][0]["tray_list"][0]["filament_color"] = "#FFFFFF";
        p.delta_on_canvas = nlohmann::json{{"canvas_info", white}};
        return 0;
    });
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    REQUIRE(rig.printer->locked([](FakePrinter& p) { return !p.delta_on_canvas.has_value(); }));
    CHECK(starts(*rig.printer).empty());
    CHECK(run.errors() == std::vector<std::string>{remap});
    rig.finish();
}

TEST_CASE("Only a job of the file being uploaded stops its later chunks", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const bool our_file = GENERATE(true, false);
    const bool start    = our_file && GENERATE(true, false);
    CAPTURE(our_file, start);
    ScopedTemporaryDir dir("cc2-print");
    auto printer     = idle_printer();
    printer->storage = nlohmann::json{{"internal", {{"total_bytes", 8 * 1048576}, {"used_bytes", 0}}}};
    auto foreign          = printer_status(2, 2075, "job-Z", our_file ? upload_name : "Other.gcode");
    foreign["heater_bed"] = {{"temperature", 77}};
    auto released         = std::make_shared<std::atomic<bool>>(false);
    printer->on_put       = [p = printer.get(), foreign, released](std::size_t chunk) -> std::optional<HttpServer::Response> {
        if (chunk == 0) {
            p->push_delta(foreign);
            until([&] { return released->load(); });
        }
        return std::nullopt;
    };
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto params = print_params(project(dir.path(), {1}, 1048577));

    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, start); });
    const bool seen = until([&] {
        rig.send({{"pushing", {{"command", "pushall"}}}});
        rig.gui->run();
        return !rig.messages.empty() && rig.messages.back().at("print").value("bed_temper", 0.0) == 77.0;
    });
    *released = true;
    job.join();

    REQUIRE(seen);
    CHECK(rig.printer->puts == (our_file ? 1 : 2));
    CHECK(run.errors() == (our_file ? std::vector<std::string>{name_printing} : std::vector<std::string>{}));
    rig.finish();
}

TEST_CASE("A file on the printer that is not the uploaded one is not started", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // The 1046 answer carries filename and size (canvas_probe_192.168.100.10_1795959429646.json); ours has 64 bytes.
    const nlohmann::json details = GENERATE(nlohmann::json{{"filename", "Cube.gcode"}, {"size", 4581147}},
                                            nlohmann::json{{"filename", "Other.gcode"}, {"size", 64}});
    CAPTURE(details.dump());
    ScopedTemporaryDir dir("cc2-print");
    auto printer          = idle_printer();
    printer->file_details = details;
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{upload_failed});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A file replaced by one of the same name and size before a start is not started",
          "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // The file's details are read after the upload and before each start; the second start follows a missing mesh (1026).
    const std::size_t starts_before = GENERATE(0, 1);
    CAPTURE(starts_before);
    ScopedTemporaryDir dir("cc2-print");
    auto printer                   = idle_printer();
    printer->start_answers         = {nlohmann::json{{"error_code", 1026}}};
    printer->file_details          = {{"filename", upload_name}, {"size", 64}, {"create_time", 1795701408}};
    printer->replaced_file_details = {{"filename", upload_name}, {"size", 64}, {"create_time", 1795701410}};
    printer->replaced_after        = 1 + starts_before;
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{upload_failed});
    CHECK(starts(*rig.printer).size() == starts_before);
    rig.finish();
}

TEST_CASE("A start whose file can no longer be read as the same is refused", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // The printer names neither the file nor its size or time, so only the answer itself tells. The later read is refused,
    // answered without the filaments, or tells other filaments; it precedes the first start, or the one after 1026.
    const nlohmann::json later      = GENERATE(nlohmann::json{{"error_code", 1003}},
                                               nlohmann::json{{"color_map", nullptr}},
                                               nlohmann::json::parse(R"({"color_map":[{"t":0,"color":"#FF0000","name":"PETG"}]})"));
    const std::size_t starts_before = GENERATE(0, 1);
    CAPTURE(later.dump(), starts_before);
    ScopedTemporaryDir dir("cc2-print");
    auto printer                   = idle_printer();
    printer->start_answers         = {nlohmann::json{{"error_code", 1026}}};
    printer->replaced_file_details = later;
    printer->replaced_after        = 1 + starts_before;
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{upload_failed});
    CHECK(starts(*rig.printer).size() == starts_before);
    rig.finish();
}

TEST_CASE("A file replaced while the start is checked is not started", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer                   = idle_printer();
    printer->file_details          = {{"filename", upload_name}, {"size", 64}, {"create_time", 1795701408}};
    printer->replaced_file_details = {{"filename", upload_name}, {"size", 64}, {"create_time", 1795701410}};
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    rig.printer->locked([](FakePrinter& p) { return p.replaced_on_canvas = true; });
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{upload_failed});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A print cancelled while its file is read again is not started", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true, [&] { return rig.printer->count(1046) == 2; });
    CHECK(run.result == BAMBU_NETWORK_ERR_CANCELED);
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("An upload stops once the session cannot tell which file the printer prints", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // Between the chunks a delta is lost and the read that repairs it waits (null), a print begins that names no job, or
    // the status contradicts itself: idle and printing at once, in a state no printer is known to report, or complete
    // before the print's end.
    auto contradiction = [](int status, int sub_status, const std::string& filename, const std::string& state) {
        auto result                     = printer_status(status, sub_status, "job-Z", filename);
        result["print_status"]["state"] = state;
        return result;
    };
    const nlohmann::json change = GENERATE_COPY(nlohmann::json(), printer_status(2, 2075), contradiction(1, 0, upload_name, "printing"),
                                                contradiction(1, 0, "Other.gcode", "resting"),
                                                contradiction(2, 2075, "Other.gcode", "complete"));
    const bool gap              = change.is_null();
    const bool start            = GENERATE(true, false);
    CAPTURE(change.dump(), start);
    ScopedTemporaryDir dir("cc2-print");
    auto printer     = idle_printer();
    printer->storage = nlohmann::json{{"internal", {{"total_bytes", 8 * 1048576}, {"used_bytes", 0}}}};
    auto released    = std::make_shared<std::atomic<bool>>(false);
    printer->on_put  = [p = printer.get(), gap, change, released](std::size_t chunk) -> std::optional<HttpServer::Response> {
        if (chunk == 0) {
            p->gap_next_delta = gap;
            auto next         = gap ? nlohmann::json::object() : change;
            next["heater_bed"] = {{"temperature", 77}};
            p->push_delta(next);
            until([&] { return released->load(); });
        }
        return std::nullopt;
    };
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    // A first delta, so the next one can miss an id.
    rig.printer->push_delta({{"heater_bed", {{"temperature", 40}}}});
    REQUIRE(rig.pump([&] { return bed_shown(rig, 40.0); }));
    const auto params = print_params(project(dir.path(), {1}, 1048577));

    JobRun run;
    std::thread job([&] { run = run_job(*rig.agent, params, start); });
    const bool seen = until([&] {
        rig.send({{"pushing", {{"command", "pushall"}}}});
        rig.gui->run();
        return gap ? rig.printer->full_held.load() : bed_shown(rig, 77.0);
    });
    *released = true;
    job.join();
    rig.printer->hold_full = false;

    REQUIRE(seen);
    CHECK(rig.printer->puts == 1);
    CHECK(run.errors() == std::vector<std::string>{retrieving});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("A run that still has the finished job's uuid refuses a Print or Send as unknown", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // job-A is over and the next run begins before the printer names its job. A Print is refused before the upload; a Send,
    // which a print of another file does not stop, at its second chunk.
    const bool start = GENERATE(true, false);
    CAPTURE(start);
    ScopedTemporaryDir dir("cc2-print");
    auto printer                           = idle_printer();
    printer->storage                       = nlohmann::json{{"internal", {{"total_bytes", 8 * 1048576}, {"used_bytes", 0}}}};
    printer->full                          = printer_status(1, 0, "job-A", "a.gcode");
    printer->full["print_status"]["state"] = "complete";
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    rig.printer->locked([](FakePrinter& p) { return p.full = printer_status(2, 1045, "job-A", "a.gcode"); });
    const auto run = run_job(*rig.agent, print_params(project(dir.path(), {1}, 1048577)), start);
    CHECK(run.errors() == std::vector<std::string>{retrieving});
    CHECK(rig.printer->puts == (start ? 0 : 1));
    rig.finish();
}

TEST_CASE("A start over a status that contradicts itself is refused", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    ScopedTemporaryDir dir("cc2-print");
    auto printer = idle_printer();
    // Idle while it prints the uploaded file, as a full status after the upload says it.
    auto status                     = printer_status(1, 0, "job-Z", upload_name);
    status["print_status"]["state"] = "printing";
    printer->full_after_upload      = status;
    AgentRig rig(printer);
    REQUIRE(dialog_ready(rig));
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(rig.printer->puts == 1);
    CHECK(run.errors() == std::vector<std::string>{retrieving});
    CHECK(starts(*rig.printer).empty());
    rig.finish();
}

TEST_CASE("Slots read while the connection changed are not shown", "[ElegooCC2PrinterAgent]")
{
    // Both outlive the rig, whose lookups use them; the hook stays in place, so nothing destroys it while it runs.
    bool dropped = false, reconnected = false;
    AgentRig rig(idle_printer(), 2);
    REQUIRE(dialog_ready(rig));
    const auto reads = rig.printer->count(2005);
    // The session reconnects after the read began and before it asks the printer.
    rig.on_resolve = [&] {
        if (std::exchange(dropped, true))
            return;
        rig.printer->drop = true;
        reconnected       = until([&] { return rig.printer->connections == 2 && rig.printer->count(1048) == 2; }) &&
                      until([&] { return rig.agent->display_serial(agent_dev_id).has_value(); });
    };
    CHECK_FALSE(rig.agent->fetch_filament_info(agent_dev_id));
    REQUIRE(reconnected);
    CHECK(rig.printer->count(2005) == reads + 2); // the new connection's own read and this one, which was answered
    CHECK(rig.agent->fetch_filament_info(agent_dev_id));
    rig.finish();
}

TEST_CASE("A command for a printer the preset no longer points at is refused", "[ElegooCC2PrinterAgent]")
{
    const std::string command = GENERATE(as<std::string>{}, "pause", "resume", "stop");
    const bool empty          = GENERATE(true, false);
    CAPTURE(command, empty);
    auto printer = std::make_shared<FakePrinter>();
    if (command == "resume")
        printer->full["machine_status"]["sub_status"] = 2502;
    AgentRig rig(printer);
    REQUIRE(rig.connect());
    REQUIRE(rig.connected());
    const auto preset = rig.tokens;
    if (empty)
        rig.tokens.clear();
    else
        rig.target_port = "1";
    CHECK(rig.send(rig.job_command(command)) == BAMBU_NETWORK_ERR_SEND_MSG_FAILED);
    rig.settle();
    CHECK(printer->count(1021) + printer->count(1022) + printer->count(1023) == 0);
    REQUIRE(rig.notes.size() == 1);
    CHECK(rig.notes[0].second == not_this_printer);

    // The status still follows the connected printer, and the preset that points at it again takes the command.
    const auto shown = rig.messages.size();
    CHECK(rig.send({{"pushing", {{"command", "pushall"}}}}) == BAMBU_NETWORK_SUCCESS);
    CHECK(rig.pump([&] { return rig.messages.size() > shown; }));
    rig.tokens = preset;
    rig.target_port.reset();
    CHECK(rig.send(rig.job_command(command)) == BAMBU_NETWORK_SUCCESS);
    CHECK(until([&] { return printer->count(1021) + printer->count(1022) + printer->count(1023) == 1; }));
    rig.finish();
}

TEST_CASE("The slots and the camera of a printer the preset no longer points at are withheld", "[ElegooCC2PrinterAgent]")
{
    const bool empty = GENERATE(true, false);
    CAPTURE(empty);
    AgentRig rig;
    REQUIRE(dialog_ready(rig));
    REQUIRE_FALSE(rig.agent->get_camera_url().empty());
    const auto reads = rig.printer->count(2005);
    if (empty)
        rig.tokens.clear();
    else
        rig.target_port = "1";
    CHECK_FALSE(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    CHECK(rig.printer->count(2005) == reads);
    CHECK(rig.agent->get_camera_url().empty());
    CHECK(rig.agent->get_camera_stream_mode() == Slic3r::CameraStreamMode::none);
    CHECK_FALSE(rig.agent->camera_autoplay());

    rig.tokens = {"another access code"}; // the same printer
    rig.target_port.reset();
    CHECK(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    CHECK_FALSE(rig.agent->get_camera_url().empty());
    rig.finish();
}

TEST_CASE("A start checks the slots its dialog read, whatever was read later", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const bool changed = GENERATE(true, false);
    CAPTURE(changed);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig)); // the dialog maps black PLA in tray 0
    if (changed) {
        // Its type alone changes, which the mapping the dialog hands the job does not name; another reader sees it first.
        rig.printer->locked(
            [](FakePrinter& p) { return p.canvas["canvas_info"]["canvas_list"][0]["tray_list"][0]["filament_type"] = "PETG"; });
        REQUIRE(rig.agent->fetch_filament_info(agent_dev_id));
    } else {
        // Nor does a read that failed, another reader's or the dialog's own, take away the one the mapping was made from.
        rig.printer->refuse_canvas = true;
        REQUIRE_FALSE(rig.agent->fetch_filament_info(agent_dev_id));
        REQUIRE_FALSE(rig.agent->fetch_filament_info_for_print(agent_dev_id));
        rig.printer->refuse_canvas = false;
    }
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == (changed ? std::vector<std::string>{remap} : std::vector<std::string>{}));
    CHECK(starts(*rig.printer).size() == (changed ? 0 : 1));
    rig.finish();
}

TEST_CASE("A Print read is for the mapping made from it and not for a job that began before",
          "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    // The dialog maps again after each read that succeeds, so a read before the job is the job's and one after is not.
    const bool began = GENERATE(true, false);
    CAPTURE(began);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig)); // black PLA in tray 0
    bool read          = false;
    const auto refresh = [&] {
        rig.printer->locked(
            [](FakePrinter& p) { return p.canvas["canvas_info"]["canvas_list"][0]["tray_list"][0]["filament_type"] = "PETG"; });
        read = rig.agent->fetch_filament_info_for_print(agent_dev_id);
    };
    if (began)
        rig.printer->on_put = [&](std::size_t) -> std::optional<HttpServer::Response> {
            refresh();
            return std::nullopt;
        };
    else
        refresh();
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    REQUIRE(read);
    CHECK(run.errors() == (began ? std::vector<std::string>{remap} : std::vector<std::string>{}));
    CHECK(starts(*rig.printer).size() == (began ? 0 : 1));
    rig.finish();
}

TEST_CASE("Slots the dialog read over an earlier connection are refused before the upload",
          "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const bool by_session = GENERATE(true, false);
    CAPTURE(by_session);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer(), 2);
    REQUIRE(dialog_ready(rig));
    if (by_session)
        rig.printer->drop = true;
    else
        REQUIRE(rig.connect());
    const auto shown = rig.messages.size();
    REQUIRE(rig.pump([&] { return rig.printer->connections == 2 && rig.messages.size() > shown && !rig.session_down(); }));
    const auto run = run_job(*rig.agent, print_params(project(dir.path())), true);
    CHECK(run.errors() == std::vector<std::string>{remap});
    CHECK(rig.printer->puts == 0);

    // The dialog maps again over the new connection.
    REQUIRE(rig.agent->fetch_filament_info_for_print(agent_dev_id));
    CHECK(run_job(*rig.agent, print_params(project(dir.path())), true).result == BAMBU_NETWORK_SUCCESS);
    rig.finish();
}

TEST_CASE("A plate type without a known side is refused before the upload", "[ElegooCC2PrinterAgent][ElegooCC2Print]")
{
    const std::string plate = GENERATE(as<std::string>{}, "unknown", "");
    CAPTURE(plate);
    ScopedTemporaryDir dir("cc2-print");
    AgentRig rig(idle_printer());
    REQUIRE(dialog_ready(rig));
    auto params          = print_params(project(dir.path()));
    params.task_bed_type = plate;
    const auto run       = run_job(*rig.agent, params, true);
    CHECK(run.errors() == std::vector<std::string>{wrong_plate});
    CHECK(rig.printer->puts == 0);
    CHECK(starts(*rig.printer).empty());
    // A file sent without a start needs no side.
    CHECK(run_job(*rig.agent, params, false).result == BAMBU_NETWORK_SUCCESS);
    rig.finish();
}
