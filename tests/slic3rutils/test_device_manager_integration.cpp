// McpTools.hpp reaches wx's MSW headers through GLCanvas3D.hpp after OCCT has hidden the USER and GDI
// declarations they need; the Windows headers first keep them, as in test_mcp_tools.cpp.
#ifdef WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <Windows.h>
    #include <CommCtrl.h>
#endif

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_all.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <slic3r/GUI/DeviceCore/DevConfig.h>
#include <slic3r/GUI/DeviceCore/DevConfigUtil.h>
#include <slic3r/GUI/DeviceCore/DevDefs.h>
#include <slic3r/GUI/DeviceCore/DevFan.h>
#include <slic3r/GUI/DeviceCore/DevManager.h>
#include <slic3r/GUI/DeviceCore/DevFirmware.h>
#include <slic3r/GUI/DeviceCore/DevStorage.h>
#include <slic3r/GUI/DeviceManager.hpp>
#include <slic3r/GUI/MediaPlayCtrl.h>
#include <slic3r/GUI/StatusPanel.hpp>
#include <slic3r/GUI/UpgradePanel.hpp>
#include <slic3r/GUI/Widgets/FanControl.hpp>
#include <slic3r/GUI/Mcp/McpTools.hpp>
#include <slic3r/GUI/Operations/Outcome.hpp>
#include <slic3r/GUI/Operations/PrinterOps.hpp>
#include <libslic3r/AppConfig.hpp>
#include <libslic3r/Utils.hpp>
#include <boost/filesystem/path.hpp>
#include "catch2/catch_message.hpp"
#include "slic3r/Utils/BBLPrinterAgent.hpp"
#include "slic3r/Utils/IPrinterAgent.hpp"
#include "slic3r/Utils/CloudProvider.hpp"
#include "slic3r/Utils/ElegooCC2PrinterAgent.hpp"
#include "slic3r/Utils/ElegooCC2Status.hpp"
#include <slic3r/Utils/NetworkAgent.hpp>
#include <slic3r/Utils/NetworkAgentFactory.hpp>
#include <slic3r/Utils/OrcaCloudServiceAgent.hpp>
#include <slic3r/Utils/OrcaPrinterAgent.hpp>

#include <nlohmann/json.hpp>
#include <wx/datetime.h>
#include <wx/image.h>
#include <wx/string.h>

#include <chrono>
#include <cmath>
#include <memory>
#include <map>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;
using json = nlohmann::json;

namespace {

class StubCloudAgent final : public OrcaCloudServiceAgent
{
public:
    StubCloudAgent() : OrcaCloudServiceAgent("") {}

    int get_user_print_info(unsigned int* http_code, std::string* http_body) override
    {
        if (http_code)
            *http_code = 200;
        if (http_body)
            *http_body = R"({"devices":[]})";
        return 0;
    }

    std::string get_user_name() override { return "integration-test-user"; }
};

class TestPrinterAgent final : public OrcaPrinterAgent
{
public:
    explicit TestPrinterAgent(std::string id)
        : OrcaPrinterAgent(""), m_info{std::move(id), "Integration Test Agent", "1.0", "test agent"}
    {
    }

    AgentInfo get_agent_info() override { return m_info; }

    int send_message(std::string dev_id, std::string json_str, int, int) override
    {
        published_device = std::move(dev_id);
        published_message = json::parse(json_str);
        return reply;
    }

    int send_message_to_printer(std::string dev_id, std::string json_str, int qos, int flag) override
    {
        return send_message(std::move(dev_id), std::move(json_str), qos, flag);
    }

    bool supports_fan_control() const override { return offers_fan_control && OrcaPrinterAgent::supports_fan_control(); }
    bool camera_autoplay() const override { return autoplays_camera || OrcaPrinterAgent::camera_autoplay(); }
    bool clears_filament_path_without_tray() const override
    { return clears_path_without_tray || OrcaPrinterAgent::clears_filament_path_without_tray(); }

    bool reports_speed_percent() const override { return speed_percent && OrcaPrinterAgent::reports_speed_percent(); }

    bool fetch_filament_info(std::string, FilamentSyncMode) override { return ++fetches > 0; }

    bool binds_job_commands() const override { return binds_jobs || OrcaPrinterAgent::binds_job_commands(); }

    int connect_printer(const PrinterConnectionParams& params) override
    {
        connected_ca_file = params.ca_file;
        return 0;
    }

    int set_user_selected_machine(std::string dev_id) override
    {
        ++selections;
        return OrcaPrinterAgent::set_user_selected_machine(std::move(dev_id));
    }

    std::string published_device;
    json published_message;
    std::string connected_ca_file;
    int reply = 0; // what a send returns: 0 when the printer took the message
    bool offers_fan_control = true; // false stands in for an agent without fan control, such as the CC2's
    bool autoplays_camera = false;  // true stands in for an agent that opts in to camera autoplay, such as the CC2
    bool clears_path_without_tray = false; // true stands in for an agent that opts in, such as the CC2
    bool speed_percent = true; // false stands in for an agent that opts out, such as the CC2
    bool binds_jobs = false; // true stands in for an agent that opts in, such as the CC2
    int selections{0};
    int fetches{0};

private:
    AgentInfo m_info;
};

struct ScopedAppConfig
{
    AppConfig config;
};

std::string machine_list_response(const std::string& provider, const std::string& agent_id,
                                  std::uint64_t generation, const std::string& name)
{
    json machine;
    machine["dev_id"]      = "integration-device";
    machine["dev_name"]    = name;
    machine["dev_online"]  = true;
    machine["task_status"] = "idle";

    json response;
    response["provider"]   = provider;
    response["agent_id"]   = agent_id;
    response["generation"] = generation;
    response["devices"]    = json::array({machine});
    return response.dump();
}

// A LAN machine as discovery inserts it: no status push has arrived yet.
struct LocalMachine
{
    ScopedAppConfig app_config;
    std::shared_ptr<TestPrinterAgent> agent = std::make_shared<TestPrinterAgent>("integration-agent");
    NetworkAgent network{nullptr, agent};
    DeviceManager manager{&network, false, &app_config.config};
    MachineObject* object = nullptr;

    LocalMachine()
    {
        BBLocalMachine machine;
        machine.dev_id       = "integration-lan-device";
        machine.dev_name     = "Integration LAN device";
        machine.dev_ip       = "192.0.2.10";
        machine.printer_type = "C11";
        object               = manager.insert_local_device(machine, "lan", "free", "", "access-code");
    }
};

} // namespace

TEST_CASE("Network agent stamps user-machine responses with request context", "[DeviceManager][integration]")
{
    auto cloud = std::make_shared<StubCloudAgent>();
    NetworkAgent network(cloud, nullptr);
    network.set_printer_agent(std::make_shared<TestPrinterAgent>("integration-agent-a"));

    const std::uint64_t generation_before = network.get_user_machine_list_generation();
    unsigned int        http_code         = 0;
    std::string         body;
    REQUIRE(network.get_user_print_info(&http_code, &body, ORCA_CLOUD_PROVIDER) == 0);

    const json response = json::parse(body);
    CHECK(http_code == 200);
    CHECK(response["provider"] == ORCA_CLOUD_PROVIDER);
    CHECK(response["agent_id"] == "integration-agent-a");
    CHECK(response["generation"] == generation_before + 1);
}

TEST_CASE("Device manager ignores stale cloud machine responses", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    NetworkAgent network(nullptr, std::make_shared<TestPrinterAgent>("integration-agent"));
    network.set_printer_agent(std::make_shared<TestPrinterAgent>("integration-agent"));
    DeviceManager manager(&network, false, &app_config.config);

    const std::uint64_t current_generation = network.get_user_machine_list_generation();
    manager.parse_user_print_info(machine_list_response(ORCA_CLOUD_PROVIDER, "integration-agent",
                                                        current_generation, "Fresh name"));

    auto machines = manager.get_user_machinelist();
    REQUIRE(machines.size() == 1);
    REQUIRE(machines.at("integration-device") != nullptr);
    CHECK(machines.at("integration-device")->get_dev_name() == "Fresh name");

    manager.parse_user_print_info(machine_list_response(BBL_CLOUD_PROVIDER, "integration-agent",
                                                        current_generation, "Stale provider"));
    manager.parse_user_print_info(machine_list_response(ORCA_CLOUD_PROVIDER, "other-agent",
                                                        current_generation, "Stale agent"));
    manager.parse_user_print_info(machine_list_response(ORCA_CLOUD_PROVIDER, "integration-agent",
                                                        current_generation + 1, "Stale generation"));

    machines = manager.get_user_machinelist();
    REQUIRE(machines.size() == 1);
    CHECK(machines.at("integration-device")->get_dev_name() == "Fresh name");
}

TEST_CASE("Device manager filters and rehomes devices by printer-agent ownership", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    auto agent_a = std::make_shared<TestPrinterAgent>("integration-agent-a");
    auto agent_b = std::make_shared<TestPrinterAgent>("integration-agent-b");
    NetworkAgent network(nullptr, agent_a);
    DeviceManager manager(&network, false, &app_config.config);

    BBLocalMachine machine;
    machine.dev_id       = "integration-lan-device";
    machine.dev_name     = "Integration LAN device";
    machine.dev_ip       = "192.0.2.10";
    machine.printer_type = "C11";

    MachineObject* object = manager.insert_local_device(machine, "lan", "free", "", "access-code");
    REQUIRE(object != nullptr);
    CHECK(object->printer_agent_id == "integration-agent-a");
    CHECK(manager.get_my_machine_list("integration-agent-a").count(machine.dev_id) == 1);
    CHECK(manager.get_my_machine_list("integration-agent-b").empty());

    network.set_printer_agent(agent_b);
    CHECK(manager.get_my_machine_list("integration-agent-b").empty());

    manager.on_machine_alive(R"({
        "dev_name":"Rediscovered device",
        "dev_id":"integration-lan-device",
        "dev_ip":"192.0.2.10",
        "dev_type":"C11",
        "dev_signal":"strong",
        "connect_type":"lan",
        "bind_state":"free"
    })");

    CHECK(object->printer_agent_id == "integration-agent-b");
    CHECK(manager.get_my_machine_list("integration-agent-a").empty());
    CHECK(manager.get_my_machine_list("integration-agent-b").count(machine.dev_id) == 1);
}

TEST_CASE("A non-Bambu device without a model is not given Bambu's C11 model", "[DeviceManager][integration]")
{
    const std::string agent_id = GENERATE(std::string(MOONRAKER_PRINTER_AGENT_ID),
                                          std::string(QIDI_PRINTER_AGENT_ID),
                                          std::string(SNAPMAKER_PRINTER_AGENT_ID),
                                          std::string(CREALITYPRINT_PRINTER_AGENT_ID),
                                          std::string("integration-agent"));
    CAPTURE(agent_id);

    ScopedAppConfig app_config;
    auto agent = std::make_shared<TestPrinterAgent>(agent_id);
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &app_config.config);

    BBLocalMachine machine;
    machine.dev_id   = "moonraker-device";
    machine.dev_name = "Moonraker printer";
    machine.dev_ip   = "192.0.2.20";

    MachineObject* object = manager.insert_local_device(machine, "lan", "free", "", "access-code");
    REQUIRE(object != nullptr);
    CHECK(object->printer_agent_id == agent_id);
    CHECK(object->printer_type.empty());
}

TEST_CASE("A Bambu device without a model still gets the C11 fallback", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    auto agent = std::make_shared<TestPrinterAgent>(BBL_PRINTER_AGENT_ID);
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &app_config.config);

    BBLocalMachine machine;
    machine.dev_id   = "bambu-device";
    machine.dev_name = "Bambu printer";
    machine.dev_ip   = "192.0.2.21";

    MachineObject* object = manager.insert_local_device(machine, "lan", "free", "", "access-code");
    REQUIRE(object != nullptr);
    CHECK(object->printer_type == "C11");
}

TEST_CASE("A known model survives a non-Bambu rebind that does not name one", "[DeviceManager][integration]")
{
    const std::string agent_id = GENERATE(std::string(MOONRAKER_PRINTER_AGENT_ID),
                                          std::string(QIDI_PRINTER_AGENT_ID),
                                          std::string(SNAPMAKER_PRINTER_AGENT_ID),
                                          std::string(CREALITYPRINT_PRINTER_AGENT_ID),
                                          std::string("integration-agent"));
    CAPTURE(agent_id);

    ScopedAppConfig app_config;
    auto agent = std::make_shared<TestPrinterAgent>(agent_id);
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &app_config.config);

    BBLocalMachine machine;
    machine.dev_id       = "known-model-device";
    machine.dev_name     = "Known model printer";
    machine.dev_ip       = "192.0.2.22";
    machine.printer_type = "test_model";

    MachineObject* object = manager.insert_local_device(machine, "lan", "free", "", "access-code");
    REQUIRE(object != nullptr);
    REQUIRE(object->printer_type == "test_model");

    machine.printer_type.clear();
    REQUIRE(manager.insert_local_device(machine, "lan", "free", "", "access-code") == object);
    CHECK(object->printer_type == "test_model");
}

TEST_CASE("A Bambu rebind without a model keeps the C11 fallback", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    auto agent = std::make_shared<TestPrinterAgent>(BBL_PRINTER_AGENT_ID);
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &app_config.config);

    BBLocalMachine machine;
    machine.dev_id       = "known-model-device";
    machine.dev_name     = "Known model printer";
    machine.dev_ip       = "192.0.2.22";
    machine.printer_type = "BL-P001";

    MachineObject* object = manager.insert_local_device(machine, "lan", "free", "", "access-code");
    REQUIRE(object != nullptr);
    REQUIRE(object->printer_type == "BL-P001");

    machine.printer_type.clear();
    REQUIRE(manager.insert_local_device(machine, "lan", "free", "", "access-code") == object);
    CHECK(object->printer_type == "C11");
}

TEST_CASE("Device manager remembers the last selected machine per printer agent", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    auto agent_a = std::make_shared<TestPrinterAgent>("integration-agent-a");
    auto agent_b = std::make_shared<TestPrinterAgent>("integration-agent-b");
    NetworkAgent network(nullptr, agent_a);
    DeviceManager manager(&network, false, &app_config.config);

    manager.record_user_last_machine("machine-of-a");
    network.set_printer_agent(agent_b);
    manager.record_user_last_machine("machine-of-b");

    network.set_printer_agent(agent_a);
    CHECK(manager.get_user_last_machine() == "machine-of-a");
    network.set_printer_agent(agent_b);
    CHECK(manager.get_user_last_machine() == "machine-of-b");

    network.set_printer_agent(nullptr);
    manager.record_user_last_machine("machine-without-agent");
    CHECK(app_config.config.get_section("last_selected_machine").size() == 2);

    // A forget leaves no entry behind, an empty one included.
    network.set_printer_agent(agent_b);
    manager.record_user_last_machine("");
    CHECK(app_config.config.get_section("last_selected_machine").count("integration-agent-b") == 0);
    app_config.config.set("last_selected_machine", "integration-agent-b", "");
    manager.record_user_last_machine("");
    CHECK(app_config.config.get_section("last_selected_machine").count("integration-agent-b") == 0);
    network.set_printer_agent(agent_a);
    CHECK(manager.get_user_last_machine() == "machine-of-a");
}

TEST_CASE("Device manager reads the pre-per-agent last machine for Bambu printers until it records one", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    app_config.config.set("user_last_selected_machine", "legacy-machine");
    auto other = std::make_shared<TestPrinterAgent>("integration-agent");
    NetworkAgent network(nullptr, other);
    DeviceManager manager(&network, false, &app_config.config);

    CHECK(manager.get_user_last_machine() != "legacy-machine");
    network.set_printer_agent(std::make_shared<TestPrinterAgent>(BBL_PRINTER_AGENT_ID));
    CHECK(manager.get_user_last_machine() == "legacy-machine");

    // A forget is a record too: the legacy machine must not come back after it.
    manager.record_user_last_machine("");
    CHECK_FALSE(app_config.config.has("user_last_selected_machine"));
    CHECK(manager.get_user_last_machine() != "legacy-machine");
}

TEST_CASE("Device manager keeps a pending last-machine restore until a cloud list is accepted", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    NetworkAgent network(nullptr, std::make_shared<TestPrinterAgent>("integration-agent"));
    network.set_printer_agent(std::make_shared<TestPrinterAgent>("integration-agent"));
    DeviceManager manager(&network, false, &app_config.config);
    // Remembered but in no list yet, as a cloud printer is until the account's list arrives.
    manager.record_user_last_machine("remembered-cloud-machine");

    manager.restore_last_machine();
    REQUIRE(manager.has_pending_last_machine_restore());

    const std::uint64_t generation = network.get_user_machine_list_generation();
    manager.parse_user_print_info(machine_list_response(ORCA_CLOUD_PROVIDER, "integration-agent", generation + 1, "Superseded"));
    CHECK(manager.has_pending_last_machine_restore());
    // Responses that leave the list as it is, with no device list or one that can't be read, don't settle it either.
    manager.parse_user_print_info("{}");
    manager.parse_user_print_info(R"({"devices":null})");
    manager.parse_user_print_info(R"({"devices":"not a list"})");
    CHECK(manager.has_pending_last_machine_restore());

    // Parsed directly, as the Device tab's printer list and the print dialogs do.
    manager.parse_user_print_info(machine_list_response(ORCA_CLOUD_PROVIDER, "integration-agent", generation, "Accepted"));
    CHECK(manager.get_user_machinelist().count("integration-device") == 1);
    CHECK_FALSE(manager.has_pending_last_machine_restore());
}

TEST_CASE("Logging out cancels a pending last-machine restore", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    NetworkAgent network(nullptr, std::make_shared<TestPrinterAgent>("integration-agent"));
    network.set_printer_agent(std::make_shared<TestPrinterAgent>("integration-agent"));
    DeviceManager manager(&network, false, &app_config.config);
    manager.record_user_last_machine("remembered-cloud-machine");

    manager.restore_last_machine();
    REQUIRE(manager.has_pending_last_machine_restore());
    manager.clean_user_info(true);
    CHECK_FALSE(manager.has_pending_last_machine_restore());
}

TEST_CASE("A cloud server connection selects a cloud printer again but leaves a LAN printer alone", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    auto agent = std::make_shared<TestPrinterAgent>("integration-agent");
    NetworkAgent network(nullptr, agent);
    network.set_printer_agent(agent);
    DeviceManager manager(&network, false, &app_config.config);

    BBLocalMachine machine;
    machine.dev_id       = "integration-lan-device";
    machine.dev_name     = "Integration LAN device";
    machine.dev_ip       = "192.0.2.10";
    machine.printer_type = "C11";
    REQUIRE(manager.insert_local_device(machine, "lan", "free", "", "access-code") != nullptr);
    manager.parse_user_print_info(machine_list_response(ORCA_CLOUD_PROVIDER, "integration-agent",
                                                        network.get_user_machine_list_generation(), "Cloud printer"));
    REQUIRE(manager.get_user_machinelist().count("integration-device") == 1);

    // The agent names the LAN printer once it is connected, as the Bambu network plugin does.
    agent->set_user_selected_machine(machine.dev_id);
    agent->selections = 0;
    manager.reselect_cloud_machine();
    CHECK(agent->selections == 0);

    agent->set_user_selected_machine("integration-device");
    agent->selections = 0;
    manager.reselect_cloud_machine();
    CHECK(agent->selections == 1);
    CHECK(agent->get_user_selected_machine() == "integration-device");
}

TEST_CASE("A CA file stays with the agent that saved it when a device is rebound", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    auto agent_a = std::make_shared<TestPrinterAgent>("integration-agent-a");
    auto agent_b = std::make_shared<TestPrinterAgent>("integration-agent-b");
    NetworkAgent network(nullptr, agent_a);
    DeviceManager manager(&network, false, &app_config.config);

    BBLocalMachine machine;
    machine.dev_id       = "integration-lan-device";
    machine.dev_name     = "Integration LAN device";
    machine.dev_ip       = "192.0.2.10";
    machine.printer_type = "C11";

    MachineObject* object = manager.insert_local_device(machine, "lan", "free", "", "access-code");
    REQUIRE(object != nullptr);
    object->set_ca_file("agent-a-ca.crt");
    CHECK(app_config.config.get_local_machines().at(machine.dev_id).ca_file == "agent-a-ca.crt");

    // Rebinding under the same agent keeps the CA file.
    manager.insert_local_device(machine, "lan", "free", "", "access-code");
    CHECK(object->get_ca_file() == "agent-a-ca.crt");

    network.set_printer_agent(agent_b);
    manager.insert_local_device(machine, "lan", "free", "", "access-code");
    CHECK(object->printer_agent_id == "integration-agent-b");
    CHECK(object->get_ca_file().empty());
    CHECK(app_config.config.get_local_machines().at(machine.dev_id).ca_file.empty());
}

TEST_CASE("A device saved without an agent id connects with the CA file of the agent that connects it", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    const std::string agent_id = GENERATE(std::string(BBL_PRINTER_AGENT_ID), std::string("integration-agent"));
    auto agent = std::make_shared<TestPrinterAgent>(agent_id);
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &app_config.config);
    MachineObject object(&manager, &network, "Test printer", "integration-device", "192.0.2.10");
    object.set_access_code("access-code", false);
    object.set_ca_file("device-ca.crt", false);
    REQUIRE(object.printer_agent_id.empty());

    REQUIRE(object.connect() == 0);
    // Other agents take the CA from the printer preset, which this test has none of.
    CHECK(agent->connected_ca_file == (agent_id == BBL_PRINTER_AGENT_ID ? "device-ca.crt" : ""));
}

TEST_CASE("AMS filament settings keep legacy single-color commands compatible", "[DeviceManager][AMSMaterialsSetting][integration]")
{
    ScopedAppConfig app_config;
    auto agent = std::make_shared<TestPrinterAgent>("integration-agent");
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &app_config.config);
    MachineObject object(&manager, &network, "Test printer", "integration-device", "192.0.2.10");
    object.dev_connection_type = GENERATE("lan", "cloud");

    REQUIRE(object.command_ams_filament_settings(1, 2, "filament-id", "setting-id", "FF000080", "PLA", 190, 220) == 0);

    const json& payload = agent->published_message.at("print");
    CHECK(agent->published_device == object.get_dev_id());
    CHECK(payload.at("command") == "ams_filament_setting");
    CHECK(payload.at("ams_id") == 1);
    CHECK(payload.at("slot_id") == 2);
    CHECK(payload.at("tray_color") == "FF000080");
    CHECK_FALSE(payload.contains("cols"));
    CHECK_FALSE(payload.contains("ctype"));
}

TEST_CASE("AMS filament settings preserve ordered gradient and multicolor RGBA components", "[DeviceManager][AMSMaterialsSetting][integration]")
{
    ScopedAppConfig app_config;
    auto agent = std::make_shared<TestPrinterAgent>("integration-agent");
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &app_config.config);
    MachineObject object(&manager, &network, "Test printer", "integration-device", "192.0.2.10");
    object.dev_connection_type = GENERATE("lan", "cloud");
    const int color_type = GENERATE(0, 1);
    const std::vector<std::string> colors{"FF000000", "0000FF40", "00FF00FF", "FF000000", "12345601", "FEDCBAFE", "ABCDEF80"};

    REQUIRE(object.command_ams_filament_settings(1, 2, "filament-id", "setting-id", colors.front(), "PLA", 190, 220,
                                                 colors, color_type) == 0);

    const json& payload = agent->published_message.at("print");
    CHECK(payload.at("tray_color") == colors.front());
    CHECK(payload.at("cols").get<std::vector<std::string>>() == colors);
    CHECK(payload.at("ctype") == color_type);
}

TEST_CASE("AMS filament settings default a supplied single-color list to type two", "[DeviceManager][AMSMaterialsSetting][integration]")
{
    ScopedAppConfig app_config;
    auto agent = std::make_shared<TestPrinterAgent>("integration-agent");
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &app_config.config);
    MachineObject object(&manager, &network, "Test printer", "integration-device", "192.0.2.10");
    object.dev_connection_type = GENERATE("lan", "cloud");
    const std::vector<std::string> colors{"FF000080"};

    REQUIRE(object.command_ams_filament_settings(1, 2, "filament-id", "setting-id", colors.front(), "PLA", 190, 220,
                                                 colors) == 0);

    const json& payload = agent->published_message.at("print");
    CHECK(payload.at("cols").get<std::vector<std::string>>() == colors);
    CHECK(payload.at("ctype") == 2);
}

TEST_CASE("A filament snapshot makes a pull machine ready for filament sync", "[DeviceManager][integration]")
{
    LocalMachine local;
    MachineObject* obj = local.object;
    REQUIRE(obj != nullptr);
    CHECK_FALSE(obj->is_info_ready());
    CHECK_FALSE(obj->is_filament_info_ready());

    obj->set_filament_snapshot_ready(true);

    CHECK(obj->is_filament_info_ready());
    CHECK_FALSE(obj->is_info_ready());

    obj->set_filament_snapshot_ready(false);

    CHECK_FALSE(obj->is_filament_info_ready());
}

TEST_CASE("The snapshot flag does not touch the push counters", "[DeviceManager][integration]")
{
    LocalMachine local;
    MachineObject* obj = local.object;
    REQUIRE(obj != nullptr);

    obj->set_filament_snapshot_ready(true);

    CHECK(obj->m_push_count == 0);
    CHECK(obj->m_full_msg_count == 0);
    CHECK(obj->module_vers.empty());
    CHECK(obj->GetStorage()->get_sdcard_state() == DevStorage::NO_SDCARD);
}

TEST_CASE("Resetting a machine clears its filament snapshot", "[DeviceManager][integration]")
{
    LocalMachine local;
    MachineObject* obj = local.object;
    REQUIRE(obj != nullptr);
    obj->set_filament_snapshot_ready(true);
    REQUIRE(obj->is_filament_info_ready());

    obj->reset();

    CHECK_FALSE(obj->is_filament_info_ready());
}

TEST_CASE("A machine with a full status stays filament ready without a snapshot", "[DeviceManager][integration]")
{
    LocalMachine local;
    MachineObject* obj = local.object;
    REQUIRE(obj != nullptr);
    obj->module_vers["ota"] = DevFirmwareVersionInfo();
    obj->m_push_count       = 1;
    obj->m_full_msg_count   = 1;
    obj->last_push_time     = std::chrono::system_clock::now();

    CHECK(obj->is_info_ready());
    CHECK(obj->is_filament_info_ready());
    // Only a pull agent's snapshot sets this flag, so the sync keeps judging a push printer by its pushes.
    CHECK_FALSE(obj->is_filament_snapshot_ready());
}

namespace {

// A printer in `state`, connected through the printer agent double, whose serial number (dev_id) is SERIAL-0123.
struct ConnectedPrinter
{
    ScopedAppConfig                   app_config;
    std::shared_ptr<TestPrinterAgent> agent = std::make_shared<TestPrinterAgent>("integration-agent");
    NetworkAgent                      network{nullptr, agent};
    DeviceManager                     manager{&network, false, &app_config.config};
    MachineObject                     printer{&manager, &network, "Test printer", "SERIAL-0123", "192.0.2.10"};

    explicit ConnectedPrinter(const std::string& state)
    {
        printer.print_status        = state;
        printer.dev_connection_type = "lan";
    }
};

// The code of the refusal of `command` to `printer`, or "" for none.
std::string refusal_code(MachineObject* printer, GUI::Ops::JobCommand command)
{
    const std::optional<GUI::Ops::Refusal> refusal = GUI::Ops::job_command_refusal(printer, command);
    return refusal ? refusal->code : "";
}

// Points DevPrinterConfigUtil at the source tree's resources/printers/*.json for the test's scope.
struct ScopedPrinterResources
{
    const std::string previous = DevPrinterConfigUtil::FilePath();
    ScopedPrinterResources()
    {
        DevPrinterConfigUtil::InitFilePath(boost::filesystem::path(PROFILES_DIR).parent_path().string());
    }
    ~ScopedPrinterResources()
    {
        DevPrinterConfigUtil::InitFilePath(previous);
    }
};

} // namespace

TEST_CASE("A job command is refused unless the printer's state allows it", "[DeviceManager][Printer]")
{
    using GUI::Ops::JobCommand;
    CHECK(refusal_code(nullptr, JobCommand::Pause) == "no_printer_connected");
    CHECK(refusal_code(nullptr, JobCommand::Resume) == "no_printer_connected");
    CHECK(refusal_code(nullptr, JobCommand::Stop) == "no_printer_connected");

    // Pause, Resume and Stop, as the Device tab enables its buttons: can_pause(), can_resume(), can_abort().
    const auto [state, pause, resume, stop] = GENERATE(table<std::string, std::string, std::string, std::string>({
        {"RUNNING", "", "printer_state", ""},
        {"PAUSE", "printer_state", "", ""},
        {"IDLE", "printer_state", "printer_state", "printer_state"},
    }));
    INFO(state);
    ConnectedPrinter p(state);
    CHECK(refusal_code(&p.printer, JobCommand::Pause) == pause);
    CHECK(refusal_code(&p.printer, JobCommand::Resume) == resume);
    CHECK(refusal_code(&p.printer, JobCommand::Stop) == stop);
    // A refusal by the state names it.
    if (const std::optional<GUI::Ops::Refusal> refusal = GUI::Ops::job_command_refusal(&p.printer, JobCommand::Resume))
        CHECK(refusal->args == std::vector<std::string>{state});
}

TEST_CASE("Resume is refused where the job resumes only at the printer, and nothing is published", "[DeviceManager][Printer]")
{
    ConnectedPrinter p("PAUSE");
    // A processing task such as laser, which check_resume_condition() tells the person to resume at the printer.
    p.printer.jobState_ = 2;
    REQUIRE(p.printer.resume_only_at_printer());
    const GUI::Ops::Outcome<GUI::Ops::JobCommandSent> sent = GUI::Ops::send_job_command(&p.printer, GUI::Ops::JobCommand::Resume);
    REQUIRE_FALSE(sent);
    CHECK(std::string(sent.refusal().code) == "resume_at_printer");
    CHECK(p.agent->published_message.is_null());
}

TEST_CASE("Pause, resume and stop publish the printer's command", "[DeviceManager][Printer]")
{
    using GUI::Ops::JobCommand;
    const auto [state, command, published] = GENERATE(table<std::string, JobCommand, std::string>({
        {"RUNNING", JobCommand::Pause, "pause"},
        {"PAUSE", JobCommand::Resume, "resume"},
        {"PAUSE", JobCommand::Stop, "stop"},
    }));
    INFO(published);
    ConnectedPrinter p(state);
    const GUI::Ops::Outcome<GUI::Ops::JobCommandSent> sent = GUI::Ops::send_job_command(&p.printer, command);
    REQUIRE(sent);
    CHECK(sent.value().printer == "Test printer");
    CHECK(sent.value().state == state);
    CHECK(p.agent->published_device == "SERIAL-0123");
    CHECK(p.agent->published_message.at("print").at("command") == published);
}

namespace {

// Sends pause, resume or stop as the Device tab's buttons do, for the job they were offered for.
int send_offered(MachineObject& printer, const std::string& command, const std::optional<MachineObject::ShownJob>& offered)
{
    return command == "pause"  ? printer.command_task_pause(offered) :
           command == "resume" ? printer.command_task_resume(offered) :
                                 printer.command_task_abort(offered);
}

} // namespace

TEST_CASE("A job command names the job it was offered for when the agent binds job commands", "[DeviceManager][Printer]")
{
    const std::string command = GENERATE(as<std::string>{}, "pause", "resume", "stop");
    CAPTURE(command);
    ConnectedPrinter p("RUNNING");
    p.agent->binds_jobs = true;
    p.printer.job_id_   = "job-A";
    const auto offered  = p.printer.shown_job();

    CHECK(p.printer.is_shown_job(offered));
    CHECK(send_offered(p.printer, command, offered) == 0);
    REQUIRE(p.agent->published_message.is_object());
    CHECK(p.agent->published_message.at("print").at("command") == command);
    CHECK(p.agent->published_message.at("print").value("job_id", "") == "job-A");
}

TEST_CASE("A job command offered for a job or printer no longer shown publishes nothing", "[DeviceManager][Printer]")
{
    const std::string command = GENERATE(as<std::string>{}, "pause", "resume", "stop");
    const std::string changed = GENERATE(as<std::string>{}, "job", "printer", "nothing offered");
    CAPTURE(command, changed);
    ConnectedPrinter p("RUNNING");
    p.agent->binds_jobs = true;
    p.printer.job_id_   = "job-A";
    // What the Stop confirmation keeps when it opens, and the Pause button when it is refreshed.
    auto offered = p.printer.shown_job();

    MachineObject other{&p.manager, &p.network, "Other printer", "SERIAL-4567", "192.0.2.11"};
    other.dev_connection_type = "lan";
    other.job_id_             = "job-A";
    if (changed == "job")
        p.printer.job_id_ = "job-B";
    else if (changed == "nothing offered")
        offered.reset();
    MachineObject& selected = changed == "printer" ? other : p.printer;

    CHECK_FALSE(selected.is_shown_job(offered));
    CHECK(send_offered(selected, command, offered) != 0);
    CHECK(p.agent->published_message.is_null());

    // Offered again for what is shown now, it is sent.
    CHECK(send_offered(selected, command, selected.shown_job()) == 0);
    REQUIRE(p.agent->published_message.is_object());
    CHECK(p.agent->published_message.at("print").value("job_id", "?") == selected.job_id_);
}

TEST_CASE("A job command is not published while the printer shows no job", "[DeviceManager][Printer]")
{
    const std::string command = GENERATE(as<std::string>{}, "pause", "resume", "stop");
    const bool offered_before = GENERATE(true, false);
    CAPTURE(command, offered_before);
    ConnectedPrinter p("RUNNING");
    p.agent->binds_jobs = true;
    p.printer.job_id_   = offered_before ? "job-A" : "";
    const auto offered  = p.printer.shown_job();
    p.printer.job_id_.clear();

    // Neither for the job shown before nor for the empty one shown now.
    for (const auto& job : {offered, p.printer.shown_job()}) {
        CHECK_FALSE(p.printer.is_shown_job(job));
        CHECK(send_offered(p.printer, command, job) != 0);
    }
    CHECK(p.agent->published_message.is_null());
}

TEST_CASE("A confirmation stays void after its printer is selected again", "[DeviceManager][Printer]")
{
    const std::string command = GENERATE(as<std::string>{}, "pause", "resume", "stop");
    const bool binds_jobs     = GENERATE(true, false);
    CAPTURE(command, binds_jobs);
    LocalMachine local;
    REQUIRE(local.object != nullptr);
    MachineObject& printer  = *local.object;
    local.agent->binds_jobs = binds_jobs;
    REQUIRE(local.manager.set_selected_machine(printer.get_dev_id()));
    printer.job_id_    = "job-A";
    const auto offered = printer.shown_job();
    REQUIRE(printer.is_shown_job(offered));

    // The selection goes away and comes back, and the printer still runs job-A.
    local.manager.clean_user_info();
    REQUIRE(local.manager.set_selected_machine(printer.get_dev_id()));
    printer.job_id_ = "job-A";
    local.agent->published_message = nullptr;

    // An agent that does not bind job commands keeps sending it.
    CHECK(printer.is_shown_job(offered) == !binds_jobs);
    CHECK((send_offered(printer, command, offered) == 0) == !binds_jobs);
    CHECK(local.agent->published_message.is_null() == binds_jobs);

    // Offered after the selection came back, it is sent either way.
    CHECK(send_offered(printer, command, printer.shown_job()) == 0);
    CHECK(local.agent->published_message.is_object());
}

TEST_CASE("A job command is published as before when the agent does not bind job commands", "[DeviceManager][Printer]")
{
    const std::string command = GENERATE(as<std::string>{}, "pause", "resume", "stop");
    CAPTURE(command);
    CHECK_FALSE(BBLPrinterAgent().binds_job_commands());
    CHECK_FALSE(OrcaPrinterAgent("").binds_job_commands());
    ConnectedPrinter p("RUNNING");
    p.printer.job_id_  = "job-A";
    const auto offered = p.printer.shown_job();
    CHECK_FALSE(offered.has_value());
    // Another job begins while the confirmation is open: the command still goes out, without a job.
    p.printer.job_id_ = "job-B";

    const std::string sequence_id = std::to_string(MachineObject::m_sequence_id);
    CHECK(send_offered(p.printer, command, offered) == 0);
    CHECK(p.agent->published_message == json{{"print", {{"command", command}, {"param", ""}, {"sequence_id", sequence_id}}}});
}

TEST_CASE("A confirmation does not carry over to a printer of another agent", "[DeviceManager][Printer]")
{
    const bool bound_first = GENERATE(true, false);
    CAPTURE(bound_first);
    ConnectedPrinter p("RUNNING");
    p.printer.job_id_   = "job-A";
    p.agent->binds_jobs = bound_first;
    const auto offered  = p.printer.shown_job();
    p.agent->binds_jobs = !bound_first;

    CHECK(p.printer.command_task_abort(offered) != 0);
    CHECK(p.agent->published_message.is_null());
}

TEST_CASE("A job command sent by the operations names the job shown", "[DeviceManager][Printer]")
{
    using GUI::Ops::JobCommand;
    const auto [state, command] = GENERATE(table<std::string, JobCommand>({
        {"RUNNING", JobCommand::Pause},
        {"PAUSE", JobCommand::Resume},
        {"RUNNING", JobCommand::Stop},
    }));
    CAPTURE(state);
    ConnectedPrinter p(state);
    p.agent->binds_jobs = true;
    p.printer.job_id_   = "job-A";
    REQUIRE(GUI::Ops::send_job_command(&p.printer, command));
    CHECK(p.agent->published_message.at("print").value("job_id", "") == "job-A");
}

TEST_CASE("A job command the printer did not take is not reported sent", "[DeviceManager][Printer]")
{
    ConnectedPrinter p("RUNNING");
    p.agent->reply = -1;
    const GUI::Ops::Outcome<GUI::Ops::JobCommandSent> sent = GUI::Ops::send_job_command(&p.printer, GUI::Ops::JobCommand::Pause);
    REQUIRE_FALSE(sent);
    CHECK(std::string(sent.refusal().code) == "not_sent");
    CHECK(sent.refusal().args == std::vector<std::string>{"-1"});
}

TEST_CASE("A command the printer's agent cannot send is named unsupported", "[DeviceManager][Printer]")
{
    CHECK(std::string(GUI::Ops::job_command_failure(ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED).code) == "command_not_supported");
    CHECK(std::string(GUI::Ops::job_command_failure(ORCA_NETWORK_ERR_CAP_NOT_AVAILABLE).code) == "command_not_supported");
    CHECK(std::string(GUI::Ops::job_command_failure(-1).code) == "not_sent");
}

TEST_CASE("The printer's status is read from the machine, publishes nothing and leaves out its serial number", "[DeviceManager][Printer]")
{
    CHECK(GUI::Mcp::printer_status_reply(GUI::Ops::printer_status(nullptr)) == json{{"connected", false}});

    ConnectedPrinter p("RUNNING");
    p.printer.printer_type     = "test-model";
    p.printer.mc_print_stage   = 2;
    p.printer.mc_print_percent = 42;
    p.printer.mc_left_time     = 600;
    p.printer.curr_layer       = 3;
    p.printer.total_layers     = 100;
    p.printer.subtask_name     = "cube";
    p.printer.print_error      = 0;
    const json reply = GUI::Mcp::printer_status_reply(GUI::Ops::printer_status(&p.printer));
    INFO(reply.dump());
    CHECK(reply.at("connected") == true);
    CHECK(reply.at("name") == "Test printer");
    CHECK(reply.at("printer_type") == "test-model");
    // No preset bundle and no printer file names the model, so it is unknown.
    CHECK(reply.at("model").is_null());
    CHECK(reply.at("state") == "RUNNING");
    CHECK(reply.at("stage") == 2);
    CHECK(reply.at("percent") == 42);
    CHECK(reply.at("remaining_seconds") == 600);
    CHECK(reply.at("layer") == 3);
    CHECK(reply.at("total_layers") == 100);
    CHECK(reply.at("file") == "cube");
    CHECK(reply.at("error_code") == 0);
    CHECK(reply.at("temperatures").at("nozzles").is_array());
    CHECK(reply.at("temperatures").contains("bed"));
    CHECK(reply.at("temperatures").contains("chamber"));
    CHECK(reply.dump().find("SERIAL-0123") == std::string::npos);
    CHECK(p.agent->published_message.is_null());

    // A time left the printer does not know yet (-1 minute, shown as N/A) is null, not a negative time
    p.printer.mc_left_time = -60;
    CHECK(GUI::Mcp::printer_status_reply(GUI::Ops::printer_status(&p.printer)).at("remaining_seconds").is_null());

    // A model the tab names without a bundle.
    p.printer.printer_type = "orcasonar";
    CHECK(GUI::Ops::printer_model_name(p.printer, nullptr) == "OrcaSonar Printer");
}

TEST_CASE("A status without the chamber display flag does not show chamber temperature", "[DeviceManager]")
{
    ConnectedPrinter p("IDLE");
    ScopedPrinterResources resources;
    p.network.set_printer_agent(std::make_shared<ElegooCC2PrinterAgent>("")); // opts in, so only the flag is missing
    p.printer.printer_type = "C12"; // Bambu P1S: enclosed chamber, no chamber temperature sensor
    REQUIRE(p.printer.get_printer_series() == PrinterSeries::SERIES_P1P);
    p.printer.chamber_temp = 32.0f;

    // Default state before any config payload.
    CHECK_FALSE(p.printer.GetConfig()->SupportChamberTempDisplayExplicit());
    auto status = GUI::Ops::printer_status(&p.printer);
    REQUIRE(status.has_value());
    CHECK_FALSE(status->chamber.current.has_value());

    // P1S-like config: support_chamber is true, without the display flag.
    p.printer.GetConfig()->ParseConfig(json{{"support_chamber", true}});
    CHECK(p.printer.GetConfig()->HasChamber());
    CHECK(p.printer.GetConfig()->SupportChamberTempDisplay());
    CHECK_FALSE(p.printer.GetConfig()->SupportChamberTempDisplayExplicit());
    status = GUI::Ops::printer_status(&p.printer);
    REQUIRE(status.has_value());
    CHECK_FALSE(status->chamber.current.has_value());

    // An explicit false also stays off.
    p.printer.GetConfig()->ParseConfig(json{{"support_chamber", true}, {"support_chamber_temp_display", false}});
    CHECK_FALSE(p.printer.GetConfig()->SupportChamberTempDisplayExplicit());
    status = GUI::Ops::printer_status(&p.printer);
    REQUIRE(status.has_value());
    CHECK_FALSE(status->chamber.current.has_value());
}

TEST_CASE("The chamber display flag puts the temperature in the printer's status only for an agent that opts in", "[DeviceManager][Printer]")
{
    ConnectedPrinter p("RUNNING");
    ScopedPrinterResources resources;
    p.printer.printer_type = "C12"; // Bambu P1S, not an X1
    REQUIRE(p.printer.get_printer_series() == PrinterSeries::SERIES_P1P);
    p.printer.chamber_temp = 32.0f;
    const auto current     = [&p] { return GUI::Ops::printer_status(&p.printer).value().chamber.current; };

    // The same printer and the same flag for every agent.
    p.printer.GetConfig()->ParseConfig(json{{"support_chamber_temp_display", true}});
    REQUIRE(p.printer.GetConfig()->SupportChamberTempDisplayExplicit());
    CHECK_FALSE(current().has_value());
    p.network.set_printer_agent(std::make_shared<BBLPrinterAgent>());
    CHECK_FALSE(current().has_value());

    p.network.set_printer_agent(std::make_shared<ElegooCC2PrinterAgent>(""));
    REQUIRE(current().has_value());
    CHECK_THAT(*current(), Catch::Matchers::WithinAbs(32.0f, 1e-4f));

    // The opt-in alone shows nothing.
    p.printer.GetConfig()->ParseConfig(json{{"support_chamber_temp_display", false}});
    CHECK_FALSE(current().has_value());
}

TEST_CASE("A CC2 reconnect whose first full status has no chamber shows no chamber reading", "[DeviceManager]")
{
    ConnectedPrinter p("RUNNING");
    p.network.set_printer_agent(std::make_shared<ElegooCC2PrinterAgent>(""));
    p.printer.chamber_temp = 28.0f;
    const json idle        = {{"machine_status", {{"status", 1}, {"sub_status", 0}}}};
    auto with_chamber      = idle;
    with_chamber["ztemperature_sensor"] = {{"temperature", 28}};

    // Generation A reports the chamber; a delta without it keeps the reading within that generation.
    ElegooCC2Status a;
    a.apply_full(with_chamber);
    p.printer.GetConfig()->ParseConfig(a.push_status().at("print"));
    REQUIRE(p.printer.GetConfig()->SupportChamberTempDisplayExplicit());
    a.apply_delta(1, {{"heater_bed", {{"temperature", 40}}}});
    p.printer.GetConfig()->ParseConfig(a.push_status().at("print"));
    CHECK(p.printer.GetConfig()->SupportChamberTempDisplayExplicit());
    CHECK(GUI::Ops::printer_status(&p.printer).value().chamber.current.has_value());

    // The session reconnects without a reset of the printer object; generation B starts from its own full status.
    ElegooCC2Status b;
    b.apply_full(idle);
    p.printer.GetConfig()->ParseConfig(b.push_status().at("print"));
    CHECK_FALSE(p.printer.GetConfig()->SupportChamberTempDisplayExplicit());
    const auto status = GUI::Ops::printer_status(&p.printer);
    REQUIRE(status.has_value());
    CHECK_FALSE(status->chamber.current.has_value());
}

TEST_CASE("A CC2 status is a push the fan's response handler accepts", "[DeviceManager]")
{
    ConnectedPrinter p("IDLE");
    ElegooCC2Status status;
    status.apply_full(json{{"machine_status", {{"status", 1}, {"sub_status", 0}}}});
    // -1 is the "error reponse" warning MachineObject::parse_json would log for every status.
    CHECK(p.printer.GetFan()->command_handle_response(status.push_status().at("print")) == 0);
}

TEST_CASE("An X1 printer shows chamber temperature without the explicit display flag", "[DeviceManager][Printer]")
{
    ConnectedPrinter p("RUNNING");
    ScopedPrinterResources resources;
    p.printer.printer_type        = "BL-P001"; // Bambu Lab X1 Carbon (series_x1)
    REQUIRE(p.printer.get_printer_series() == PrinterSeries::SERIES_X1);
    p.printer.chamber_temp        = 41.0f;
    p.printer.chamber_temp_target = 0.0f;

    CHECK_FALSE(p.printer.GetConfig()->SupportChamberTempDisplayExplicit());
    const auto status = GUI::Ops::printer_status(&p.printer);
    REQUIRE(status.has_value());
    REQUIRE(status->chamber.current.has_value());
    CHECK_THAT(*status->chamber.current, Catch::Matchers::WithinAbs(41.0f, 1e-4f));
    CHECK_FALSE(status->chamber.target.has_value());
}

TEST_CASE("A printer agent does not report a display serial by default", "[DeviceManager]")
{
    TestPrinterAgent agent("integration-agent");
    CHECK_FALSE(agent.display_serial("192.0.2.10").has_value());
    CHECK_FALSE(agent.display_serial("SERIAL-0123").has_value());
}

TEST_CASE("Device info keeps a reported serial verbatim and uppercases dev_id without one", "[DeviceManager]")
{
    // A serial reported by an opting-in agent keeps its original case.
    CHECK(MachineObject::format_display_serial("192.0.2.10", std::optional<std::string>("Abc-42xY")) == wxString("Abc-42xY"));
    // Without a reported serial, dev_id is upper-cased as before (including lower-case hostnames).
    CHECK(MachineObject::format_display_serial("serial-0123", std::nullopt) == wxString("SERIAL-0123"));
    CHECK(MachineObject::format_display_serial("cc2.local:8080", std::nullopt) == wxString("CC2.LOCAL:8080"));
    // An empty reported serial falls back to dev_id upper-cased.
    CHECK(MachineObject::format_display_serial("printer.local", std::optional<std::string>("")) == wxString("PRINTER.LOCAL"));
}

TEST_CASE("A printer whose agent offers no firmware update shows no update controls and no latest-version claim", "[DeviceManager]")
{
    ConnectedPrinter p("IDLE");
    CHECK(GUI::MachineInfoPanel::firmware_update_info(false, p.printer).current_version_text == "-");

    p.printer.module_vers["ota"].sw_ver = "02.01.01.13";
    p.printer.upgrade_new_version       = true;
    p.printer.ota_new_version_number    = "02.02.00.00";
    const auto info = GUI::MachineInfoPanel::firmware_update_info(false, p.printer);
    CHECK_FALSE(info.show_controls);
    CHECK(info.current_version_text == "02.01.01.13");
}

TEST_CASE("A printer whose agent offers firmware updates keeps the update controls and the version suffix", "[DeviceManager]")
{
    ConnectedPrinter p("IDLE");
    p.printer.module_vers["ota"].sw_ver = "01.06.01.00";
    const auto info = GUI::MachineInfoPanel::firmware_update_info(p.agent->supports_firmware_update(), p.printer);
    CHECK(info.show_controls);
    CHECK(info.current_version_text == "01.06.01.00(Latest version)");
}

TEST_CASE("An agent that opts in to camera autoplay starts the preview when the Device tab shows", "[DeviceManager]")
{
    TestPrinterAgent agent("integration-agent");
    agent.autoplays_camera = true;
    CHECK(GUI::MediaPlayCtrl::autoplay_due(&agent, false, 0));
    // A refused connection is retried a few times (Stop() spaces the attempts out), then left to the user.
    CHECK(GUI::MediaPlayCtrl::autoplay_due(&agent, false, 2));
    CHECK_FALSE(GUI::MediaPlayCtrl::autoplay_due(&agent, false, 3));
    // A preview the user stopped stays stopped.
    CHECK_FALSE(GUI::MediaPlayCtrl::autoplay_due(&agent, true, 0));
}

TEST_CASE("Agents without the opt-in keep the manual start", "[DeviceManager]")
{
    TestPrinterAgent orca("integration-agent");
    const BBLPrinterAgent bbl;
    CHECK_FALSE(orca.camera_autoplay());
    CHECK_FALSE(bbl.camera_autoplay());
    CHECK_FALSE(GUI::MediaPlayCtrl::autoplay_due(&orca, false, 0));
    CHECK_FALSE(GUI::MediaPlayCtrl::autoplay_due(&bbl, false, 0));
    CHECK_FALSE(GUI::MediaPlayCtrl::autoplay_due(nullptr, false, 0));
}

TEST_CASE("An extruder without filament or a reported slot clears the path drawn last only with the opt-in", "[DeviceManager]")
{
    // A CC2 unload ends in one status: no tray in the toolhead (tray_now 255, no slot) and no filament at once.
    TestPrinterAgent agent("integration-agent");
    const BBLPrinterAgent bbl;
    CHECK(GUI::StatusPanel::unloaded_path_ams(&agent, "", "0") == "");
    CHECK(GUI::StatusPanel::unloaded_path_ams(&bbl, "", "0") == "");
    CHECK(GUI::StatusPanel::unloaded_path_ams(nullptr, "", "0") == "");
    agent.clears_path_without_tray = true;
    CHECK(GUI::StatusPanel::unloaded_path_ams(&agent, "", "0") == "0");
    // A reported slot keeps its own path, with or without the opt-in.
    CHECK(GUI::StatusPanel::unloaded_path_ams(&agent, "1", "0") == "1");
}

TEST_CASE("The speed of a printer that reports no percent is its mode, or a dash while that is unknown", "[DeviceManager]")
{
    TestPrinterAgent agent("integration-agent");
    const BBLPrinterAgent bbl;
    const auto label = [](const IPrinterAgent* a, int level) { return GUI::StatusPanel::speed_label(a, DevPrintingSpeedLevel(level), 124); };
    CHECK(label(&agent, 3) == "124%");
    CHECK(label(&bbl, 3) == "124%");
    CHECK(label(nullptr, 3) == "124%");
    agent.speed_percent = false;
    const auto [level, text] = GENERATE(table<int, std::string>({{1, "Silent"}, {2, "Standard"}, {3, "Sport"}, {4, "Ludicrous"}, {0, "-"}, {5, "-"}}));
    CAPTURE(level);
    CHECK(label(&agent, level) == text);
}

TEST_CASE("The speed button offers a choice of speeds only for a printer that reports a percent", "[DeviceManager]")
{
    TestPrinterAgent agent("integration-agent");
    const BBLPrinterAgent bbl;
    const ElegooCC2PrinterAgent cc2("");
    CHECK(GUI::StatusPanel::offers_speeds(&agent));
    CHECK(GUI::StatusPanel::offers_speeds(&bbl));
    CHECK(GUI::StatusPanel::offers_speeds(nullptr));
    CHECK_FALSE(GUI::StatusPanel::offers_speeds(&cc2));
    agent.speed_percent = false;
    CHECK_FALSE(GUI::StatusPanel::offers_speeds(&agent));
}

TEST_CASE("The Print dialog's filament read is the ordinary read unless an agent keeps it", "[DeviceManager]")
{
    TestPrinterAgent agent("integration-agent");
    CHECK(agent.fetch_filament_info_for_print("printer"));
    CHECK(agent.fetches == 1);
}

TEST_CASE("A stage for a printer that names no reason has a text of its own", "[DeviceManager]")
{
    CHECK(get_stage_string(ORCA_STAGE_BUSY) == "Busy");
    CHECK(get_stage_string(ORCA_STAGE_PAUSED) == "Printing Pause");
}

TEST_CASE("A CC2 busy outside a print after a finished print shows no job values", "[DeviceManager]")
{
    // parse_json needs the running app for every status push; the flag is read by the same call it makes.
    ConnectedPrinter p("IDLE");
    const auto parse = [&](const ElegooCC2Status& status) {
        const json print = status.push_status().at("print");
        p.printer.parse_outside_print(print);
        return print;
    };

    ElegooCC2Status status;
    status.apply_full({{"machine_status", {{"status", 2}, {"sub_status", 2075}, {"progress", 64}}},
                       {"print_status", {{"uuid", "job-1"}, {"filename", "cube.gcode"}, {"remaining_time_sec", 2400}, {"current_layer", 21}}}});
    json print = parse(status);
    REQUIRE(print.at("gcode_state") == "RUNNING");
    CHECK(print.at("mc_percent") == 64);
    CHECK_FALSE(p.printer.outside_print);
    // The end of the print: the printer still reports its progress and last layer afterwards.
    status.apply_delta(1, {{"machine_status", {{"sub_status", 2077}}}});
    status.apply_delta(2, {{"machine_status", {{"status", 1}, {"sub_status", 0}, {"progress", 100}}},
                           {"print_status", {{"uuid", ""}, {"remaining_time_sec", 0}, {"current_layer", 45}, {"state", "complete"}}}});
    print = parse(status);
    REQUIRE(print.at("gcode_state") == "FINISH");
    CHECK_FALSE(p.printer.outside_print);

    // A filament load: busy with its stage, and none of the print's progress, time or layer.
    status.apply_delta(3, {{"machine_status", {{"status", 3}}}});
    print = parse(status);
    CHECK(print.at("gcode_state") == "RUNNING");
    CHECK(print.at("stg_cur") == 24); // Filament loading
    CHECK(p.printer.outside_print);
    for (const char* key : {"mc_percent", "mc_remaining_time", "layer_num", "total_layer_num"}) {
        CAPTURE(key);
        CHECK_FALSE(print.contains(key));
    }
    CHECK(print.at("job_id") == "");

    // The load ends: the normal idle view.
    status.apply_delta(4, {{"machine_status", {{"status", 1}, {"sub_status", 0}}}});
    print = parse(status);
    CHECK(print.at("gcode_state") == "IDLE");
    CHECK_FALSE(p.printer.outside_print);
}

TEST_CASE("A status without the outside-print key shows the job as before", "[DeviceManager]")
{
    ConnectedPrinter p("IDLE");
    p.printer.outside_print = true; // as a CC2 left it before another agent's status
    const json push = {{"command", "push_status"}, {"gcode_state", "RUNNING"}, {"mc_percent", 42}};
    // The two reads parse_json makes of a status push's progress and flag.
    p.printer.update_print_progress(push.at("mc_percent"));
    p.printer.parse_outside_print(push);
    CHECK_FALSE(p.printer.outside_print);
    REQUIRE(p.printer.get_subtask() != nullptr);
    CHECK(p.printer.get_subtask()->task_progress == 42);
    // A value that is not a boolean counts as missing.
    p.printer.parse_outside_print({{"orca_outside_print", 1}});
    CHECK_FALSE(p.printer.outside_print);
}

TEST_CASE("The outside-print flag ends when the printer object is reset for a new connection", "[DeviceManager]")
{
    ConnectedPrinter p("RUNNING");
    p.printer.parse_outside_print({{"orca_outside_print", true}});
    REQUIRE(p.printer.outside_print);
    p.printer.reset();
    CHECK_FALSE(p.printer.outside_print);
}

TEST_CASE("A click on the video area toggles play only with the opt-in", "[DeviceManager]")
{
    TestPrinterAgent agent("integration-agent");
    const BBLPrinterAgent bbl;
    CHECK_FALSE(GUI::MediaPlayCtrl::click_toggles_play(&agent, true));
    CHECK_FALSE(GUI::MediaPlayCtrl::click_toggles_play(&bbl, true));
    CHECK_FALSE(GUI::MediaPlayCtrl::click_toggles_play(nullptr, true));
    agent.autoplays_camera = true;
    CHECK(GUI::MediaPlayCtrl::click_toggles_play(&agent, true));
    // A button released on the video after a drag that began elsewhere is no click.
    CHECK_FALSE(GUI::MediaPlayCtrl::click_toggles_play(&agent, false));
}

TEST_CASE("Showing the view again or a printer back online lets an opt-in agent play at once", "[DeviceManager]")
{
    TestPrinterAgent agent("integration-agent");
    agent.autoplays_camera = true;
    // Three refused attempts, the last with liveview/auto_retry off, which waits a day.
    wxDateTime next_retry = wxDateTime::Now() + wxTimeSpan::Days(1);
    int failed_attempts   = 3;
    REQUIRE_FALSE(GUI::MediaPlayCtrl::autoplay_due(&agent, false, failed_attempts));
    GUI::MediaPlayCtrl::reset_autoplay(&agent, next_retry, failed_attempts);
    CHECK_FALSE(next_retry.IsValid());
    CHECK(failed_attempts == 0);
    CHECK(GUI::MediaPlayCtrl::autoplay_due(&agent, false, failed_attempts));
}

TEST_CASE("The end of an opt-in agent's camera forgets its URL and a stop by click", "[DeviceManager]")
{
    // The CC2's camera played, and the user stopped it by a click; then its stream mode left http (the session ended or
    // the flag went off), or another printer was selected.
    bool autoplay_camera   = true;
    std::string camera_url = "http://192.0.2.10:8080/?action=stream";
    bool user_stopped      = true;
    CHECK(GUI::MediaPlayCtrl::end_autoplay_camera(autoplay_camera, camera_url, user_stopped));
    // The same URL coming back is a new camera, which plays by itself.
    CHECK(camera_url.empty());
    CHECK_FALSE(user_stopped);
    CHECK_FALSE(autoplay_camera);
    // Ended once: nothing is left to stop.
    CHECK_FALSE(GUI::MediaPlayCtrl::end_autoplay_camera(autoplay_camera, camera_url, user_stopped));
}

TEST_CASE("Selecting another printer, or none, ends an opt-in agent's camera", "[DeviceManager]")
{
    const std::string a = "192.0.2.10", b = "192.0.2.20";
    const std::string url = "http://192.0.2.10:8080/?action=stream";
    bool autoplay_camera   = true;
    std::string camera_url = url;
    bool user_stopped      = true;
    // A refresh with the same printer leaves its camera as it is.
    CHECK_FALSE(GUI::MediaPlayCtrl::selection_ends_camera(a, a, autoplay_camera, camera_url, user_stopped));
    CHECK(autoplay_camera);
    CHECK(camera_url == url);
    CHECK(user_stopped);
    for (const std::string& selected : {b, std::string()}) {
        CAPTURE(selected);
        autoplay_camera = true;
        camera_url      = url;
        user_stopped    = true;
        CHECK(GUI::MediaPlayCtrl::selection_ends_camera(a, selected, autoplay_camera, camera_url, user_stopped));
        CHECK_FALSE(autoplay_camera);
        CHECK(camera_url.empty());
        CHECK_FALSE(user_stopped);
        // Later refreshes, with the new printer still offline, have nothing left to stop.
        CHECK_FALSE(GUI::MediaPlayCtrl::selection_ends_camera(a, selected, autoplay_camera, camera_url, user_stopped));
    }
    // Without the opt-in the camera stays, as before.
    autoplay_camera = false;
    camera_url      = url;
    CHECK_FALSE(GUI::MediaPlayCtrl::selection_ends_camera(a, b, autoplay_camera, camera_url, user_stopped));
    CHECK(camera_url == url);
}

TEST_CASE("The camera of an agent without the opt-in is not ended with the mode or the selection", "[DeviceManager]")
{
    bool autoplay_camera   = false;
    std::string camera_url = "http://192.0.2.10:8080/stream";
    bool user_stopped      = true;
    CHECK_FALSE(GUI::MediaPlayCtrl::end_autoplay_camera(autoplay_camera, camera_url, user_stopped));
    CHECK(camera_url == "http://192.0.2.10:8080/stream");
    CHECK(user_stopped);
}

TEST_CASE("Resetting autoplay leaves the retry wait and the failed attempts of agents without the opt-in", "[DeviceManager]")
{
    // reset_autoplay() runs when the view shows again, the printer is back online or the camera comes back. The view
    // showing again (on_show_hide) also zeroes the failed attempts for every agent itself; only the wait stays.
    TestPrinterAgent orca("integration-agent");
    const BBLPrinterAgent bbl;
    const wxDateTime later = wxDateTime::Now() + wxTimeSpan::Seconds(10);
    for (const IPrinterAgent* agent : {static_cast<const IPrinterAgent*>(&orca), static_cast<const IPrinterAgent*>(&bbl),
                                       static_cast<const IPrinterAgent*>(nullptr)}) {
        wxDateTime next_retry = later;
        int failed_attempts   = 2;
        GUI::MediaPlayCtrl::reset_autoplay(agent, next_retry, failed_attempts);
        CHECK(next_retry == later);
        CHECK(failed_attempts == 2);
    }
}

TEST_CASE("A printer whose agent supplies no picture keeps its model thumbnail", "[DeviceManager]")
{
    ConnectedPrinter p("IDLE");
    ScopedPrinterResources resources;
    p.printer.printer_type = "C12";
    CHECK_FALSE(p.agent->display_picture().has_value());
    const auto source = GUI::MachineInfoPanel::printer_picture_source(p.printer);
    CHECK_FALSE(source.custom_file.has_value());
    CHECK(source.fallback_resource == p.printer.get_printer_thumbnail_img_str() + "_png");
    CHECK_FALSE(GUI::MachineInfoPanel::load_printer_picture_image("", 160).has_value());
    CHECK_FALSE(GUI::MachineInfoPanel::load_printer_picture_image("/nonexistent/printer_picture.png", 160).has_value());
}

namespace {

// What the two click paths of a fan card did: the toggle, with its warning while printing, and a press passed on to
// the speed buttons, which warn and send the command themselves.
struct FanCardClickLog
{
    int confirmations = 0;
    int toggles       = 0;
    int presses       = 0;

    explicit FanCardClickLog(const GUI::FanCardClicks& clicks)
    {
        if (clicks.toggle([this] { ++confirmations; return true; }))
            ++toggles;
        clicks.press([this] { ++presses; });
    }
};

// The text a read-only card shows for a fan speed DevFan holds (0-255), rounded to tens as the fan popup does.
wxString reading(const MachineObject& printer, AIR_FUN fan, int speed)
{
    return GUI::FanControlNew::reading_text(&printer, fan, int(std::round(speed / 25.5f)));
}

// The texts of the part, auxiliary and chamber fan cards.
std::vector<wxString> readings(MachineObject& printer)
{
    DevFan& fan = *printer.GetFan();
    return {reading(printer, AIR_FUN::FAN_COOLING_0_AIRDOOR, fan.GetCoolingFanSpeed()),
            reading(printer, AIR_FUN::FAN_REMOTE_COOLING_0_IDX, fan.GetBigFan1Speed()),
            reading(printer, AIR_FUN::FAN_CHAMBER_0_IDX, fan.GetBigFan2Speed())};
}

// What the device manager does with each status push: the config, then the fans.
void receive(MachineObject& printer, const json& print)
{
    printer.GetConfig()->ParseConfig(print);
    printer.GetFan()->ParseV1_0(print);
}

using Readings = std::vector<wxString>;

} // namespace

TEST_CASE("Fan cards are read-only when the agent offers no fan control", "[DeviceManager]")
{
    ConnectedPrinter p("RUNNING");
    p.agent->offers_fan_control = false;
    GUI::FanCardClicks clicks;
    clicks.set_machine_obj(&p.printer);
    CHECK(clicks.read_only());

    // Neither click path asks for the warning dialog or goes on to a command.
    const FanCardClickLog log(clicks);
    CHECK(log.confirmations == 0);
    CHECK(log.toggles == 0);
    CHECK(log.presses == 0);
}

TEST_CASE("Fan cards stay interactive when the agent offers fan control", "[DeviceManager]")
{
    ConnectedPrinter p("RUNNING");
    GUI::FanCardClicks clicks;
    clicks.set_machine_obj(&p.printer);
    CHECK_FALSE(clicks.read_only());

    const FanCardClickLog log(clicks);
    CHECK(log.confirmations == 1);
    CHECK(log.toggles == 1);
    CHECK(log.presses == 1);
    // A declined warning stops the toggle, as before.
    CHECK_FALSE(clicks.toggle([] { return false; }));

    // Without a printer, a network agent or a printer agent the cards stay as they were.
    CHECK_FALSE(GUI::FanCardClicks::is_read_only(nullptr));
    MachineObject offline(&p.manager, nullptr, "Offline printer", "SERIAL-0456", "192.0.2.11");
    CHECK_FALSE(GUI::FanCardClicks::is_read_only(&offline));
    NetworkAgent no_printer_agent(nullptr, nullptr);
    MachineObject unbound(&p.manager, &no_printer_agent, "Unbound printer", "SERIAL-0789", "192.0.2.12");
    CHECK_FALSE(GUI::FanCardClicks::is_read_only(&unbound));
}

TEST_CASE("A read-only fan card shows a dash until the printer reports that fan's speed", "[DeviceManager]")
{
    ConnectedPrinter p("RUNNING");
    p.agent->offers_fan_control = false;

    // A full status without the fans: DevFan holds 0 for each, which is no reading, not a stopped fan.
    ElegooCC2Status status;
    status.apply_full({{"machine_status", {{"status", 1}, {"sub_status", 0}}}});
    receive(p.printer, status.push_status().at("print"));
    CHECK(readings(p.printer) == Readings{"-", "-", "-"});

    // Two fans read: their cards show their speeds, the stopped one too; only the chamber fan's card keeps its dash.
    // fan_gear waits for all three, so the cards take the speeds from the Orca-only key.
    status.apply_delta(1, {{"fans", {{"fan", {{"speed", 255}}}, {"aux_fan", {{"speed", 0}}}}}});
    receive(p.printer, status.push_status().at("print"));
    CHECK(readings(p.printer) == Readings{"100%", "0%", "-"});

    status.apply_delta(2, {{"fans", {{"box_fan", {{"speed", 25.5}}}}}});
    receive(p.printer, status.push_status().at("print"));
    CHECK(readings(p.printer) == Readings{"100%", "0%", "10%"});
}

TEST_CASE("Each read-only fan card shows its own fan's reading", "[DeviceManager]")
{
    ConnectedPrinter p("RUNNING");
    p.agent->offers_fan_control = false;

    ElegooCC2Status status;
    status.apply_full({{"machine_status", {{"status", 1}, {"sub_status", 0}}}, {"fans", {{"aux_fan", {{"speed", 0}}}}}});
    receive(p.printer, status.push_status().at("print"));
    CHECK(readings(p.printer) == Readings{"-", "0%", "-"});
}

TEST_CASE("A fan speed outside one byte in the Orca-only key shows as no reading", "[DeviceManager]")
{
    ConnectedPrinter p("RUNNING");
    p.agent->offers_fan_control = false;
    receive(p.printer, json{{"orca_fan_speeds_read", json::array({510, -1, 1e300})}});
    CHECK(readings(p.printer) == Readings{"-", "-", "-"});

    receive(p.printer, json{{"orca_fan_speeds_read", json::array({255, 0, 127.5})}});
    CHECK(readings(p.printer) == Readings{"100%", "0%", "-"});
}

TEST_CASE("Fan cards show every speed when the printer does not say which fans it has read", "[DeviceManager]")
{
    // Every other printer sends no orca_fan_speeds_read; a stopped fan reads 0%, as before.
    ConnectedPrinter p("RUNNING");
    p.agent->offers_fan_control = false;
    CHECK(readings(p.printer) == Readings{"0%", "0%", "0%"});

    receive(p.printer, json{{"fan_gear", 255u | (128u << 16)}});
    CHECK(readings(p.printer) == Readings{"100%", "0%", "50%"});
}

TEST_CASE("The fan readings flags end when the printer object is reset for a new connection", "[DeviceManager]")
{
    ConnectedPrinter p("RUNNING");
    p.agent->offers_fan_control = false;
    ElegooCC2Status status;
    status.apply_full({{"machine_status", {{"status", 1}, {"sub_status", 0}}}});
    receive(p.printer, status.push_status().at("print"));
    REQUIRE(readings(p.printer) == Readings{"-", "-", "-"});

    // The device manager reuses the object for the next connection, whose status lacks the key.
    p.printer.reset();
    receive(p.printer, json{{"fan_gear", 255u}});
    CHECK(readings(p.printer) == Readings{"100%", "0%", "0%"});
}

TEST_CASE("A CC2 reconnect whose first full status has no fans shows no fan reading", "[DeviceManager]")
{
    ConnectedPrinter p("RUNNING");
    p.agent->offers_fan_control = false;
    const json idle = {{"machine_status", {{"status", 1}, {"sub_status", 0}}}};
    auto with_fans  = idle;
    with_fans["fans"] = {{"fan", {{"speed", 255}}}, {"aux_fan", {{"speed", 0}}}, {"box_fan", {{"speed", 25.5}}}};

    ElegooCC2Status a;
    a.apply_full(with_fans);
    receive(p.printer, a.push_status().at("print"));
    REQUIRE(readings(p.printer) == Readings{"100%", "0%", "10%"});

    // The session reconnects without a reset of the printer object; generation B starts from its own full status.
    ElegooCC2Status b;
    b.apply_full(idle);
    receive(p.printer, b.push_status().at("print"));
    CHECK(readings(p.printer) == Readings{"-", "-", "-"});
}

TEST_CASE("Selecting a preset migrates only the saved name of the same printer model", "[DeviceManager][SavedModel][Regression]")
{
    auto [saved_model, owner, model_id, expected_model] = GENERATE(table<std::string, std::string, std::string, std::string>({
        {"Target model", "moonraker", "target-model", "target-model"},
        {"saved-model", "moonraker", "target-model", "saved-model"},
        {"Other model", "moonraker", "target-model", "Other model"},
        {"target-model", "moonraker", "target-model", "target-model"},
        {"", "moonraker", "target-model", ""},
        {"Target model", "moonraker", "", "Target model"},
        {"Target model", "other-agent", "target-model", "Target model"},
    }));
    CAPTURE(saved_model, owner, model_id);

    AppConfig config;
    DeviceManager manager(nullptr, false, &config);
    MachineObject machine(nullptr, nullptr, "Saved printer", "192.0.2.10:7125", "192.0.2.10:7125");
    machine.printer_agent_id = owner;
    machine.printer_type = saved_model;
    machine.dev_connection_type = "lan";
    machine.bind_state = "free";
    machine.set_access_code("fixture-key", false);
    DeviceManager::update_local_machine(machine, &config);
    REQUIRE(config.get_local_machines().at(machine.get_dev_id()).printer_type == saved_model);

    manager.migrate_local_machine_model(machine, "moonraker", "Target model", model_id);

    CHECK(machine.printer_type == expected_model);
    const auto& saved = config.get_local_machines().at(machine.get_dev_id());
    CHECK(saved.printer_type == expected_model);
    CHECK(saved.printer_agent_id == owner);
}

TEST_CASE("Device capabilities allow chamber temperature display and optional external spools", "[DeviceManager][integration]")
{
    DevConfig config(nullptr);
    CHECK_FALSE(config.SupportChamberTempDisplay());
    CHECK_FALSE(config.SupportChamberTempDisplayExplicit());
    CHECK(config.SupportExternalSpool());

    // An enclosure does not imply a chamber temperature sensor (e.g. P1S).
    config.ParseConfig(json{{"support_chamber", true}});
    CHECK(config.SupportChamberTempDisplay());
    CHECK_FALSE(config.SupportChamberTempDisplayExplicit());

    config.ParseConfig(json{{"support_chamber_temp_display", true}, {"support_external_spool", false}});
    CHECK(config.SupportChamberTempDisplay());
    CHECK(config.SupportChamberTempDisplayExplicit());
    CHECK_FALSE(config.SupportExternalSpool());

    // Partial status updates must not reset advertised capabilities.
    config.ParseConfig(json::object());
    CHECK(config.SupportChamberTempDisplay());
    CHECK(config.SupportChamberTempDisplayExplicit());
    CHECK_FALSE(config.SupportExternalSpool());

    config.ParseConfig(json{{"support_chamber_temp_display", false}, {"support_external_spool", true}});
    CHECK_FALSE(config.SupportChamberTempDisplay());
    CHECK_FALSE(config.SupportChamberTempDisplayExplicit());
    CHECK(config.SupportExternalSpool());
}

TEST_CASE("A print host reuses another dev_id's entry for its address only from the active agent", "[DeviceManager][integration]")
{
    ScopedAppConfig app_config;
    auto agent_a = std::make_shared<TestPrinterAgent>("integration-agent-a");
    NetworkAgent network(nullptr, agent_a);
    DeviceManager manager(&network, false, &app_config.config);

    // Bound from the Device tab: saved under the printer's own id, not its address.
    BBLocalMachine machine;
    machine.dev_id   = "integration-serial";
    machine.dev_name = "Integration printer";
    machine.dev_ip   = "192.0.2.10";
    REQUIRE(manager.insert_local_device(machine, "lan", "free", "", "access-code") != nullptr);

    std::string dev_id = "192.0.2.10";
    CHECK(manager.find_local_machine_for_host("integration-agent-b", dev_id) == nullptr);
    CHECK(dev_id == "192.0.2.10");

    MachineObject* found = manager.find_local_machine_for_host("integration-agent-a", dev_id);
    REQUIRE(found != nullptr);
    CHECK(found->get_dev_id() == "integration-serial");
    CHECK(dev_id == "integration-serial");

    // An entry saved under dev_id itself is found for any agent.
    dev_id = "integration-serial";
    CHECK(manager.find_local_machine_for_host("integration-agent-b", dev_id) == found);
}

TEST_CASE("Only an unbound or another preset's LAN entry moves to the active printer agent", "[DeviceManager]")
{
    auto [owner, dev_id, connection, expected] = GENERATE(table<std::string, std::string, std::string, bool>({
        {"moonraker", "192.0.2.10", "lan", true},
        {"orca", "192.0.2.10", "lan", true},
        {"orca", "integration-serial", "lan", true},
        {"snapmaker", "192.0.2.10", "lan", false},
        {"bbl", "192.0.2.10", "lan", false},
        {"moonraker", "integration-serial", "lan", false},
        {"moonraker", "192.0.2.10", "cloud", false},
    }));
    CAPTURE(owner, dev_id, connection);

    MachineObject machine(nullptr, nullptr, "Saved printer", dev_id, "192.0.2.10");
    machine.printer_agent_id    = owner;
    machine.dev_connection_type = connection;

    CHECK(DeviceManager::local_machine_needs_rebind(machine, "snapmaker") == expected);
}
