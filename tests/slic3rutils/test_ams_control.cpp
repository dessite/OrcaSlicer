#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "slic3r/GUI/Widgets/AMSControl.hpp"
#include "slic3r/GUI/Widgets/AMSItem.hpp"

#include <string>

using namespace Slic3r::GUI;

TEST_CASE("No slot and no filament clear the path drawn for the last AMS", "[AMSControl]")
{
    CHECK(AMSControl::path_ams_id("", AMSPassRoadSTEP::AMS_ROAD_STEP_NONE, "1") == "1");
}

TEST_CASE("No slot clears nothing when no path was drawn", "[AMSControl]")
{
    CHECK(AMSControl::path_ams_id("", AMSPassRoadSTEP::AMS_ROAD_STEP_NONE, "").empty());
}

TEST_CASE("A reported slot keeps its own AMS path", "[AMSControl]")
{
    const AMSPassRoadSTEP step = GENERATE(AMSPassRoadSTEP::AMS_ROAD_STEP_NONE, AMSPassRoadSTEP::AMS_ROAD_STEP_COMBO_LOAD_STEP2,
                                          AMSPassRoadSTEP::AMS_ROAD_STEP_COMBO_LOAD_STEP3);
    CHECK(AMSControl::path_ams_id("0", step, "1") == "0");
}

// A two-extruder printer (ExtderSystemParser::ParseV2_0) reports an empty slot as "255" and shares
// the last AMS id with the other extruder, so its "no slot" must not clear the other extruder's path.
TEST_CASE("An empty slot of a two-extruder printer keeps its own id", "[AMSControl]")
{
    CHECK(AMSControl::path_ams_id("255", AMSPassRoadSTEP::AMS_ROAD_STEP_NONE, "0") == "255");
}

TEST_CASE("No slot with filament in the toolhead does not redraw the last AMS path", "[AMSControl]")
{
    const AMSPassRoadSTEP step = GENERATE(AMSPassRoadSTEP::AMS_ROAD_STEP_1, AMSPassRoadSTEP::AMS_ROAD_STEP_2,
                                          AMSPassRoadSTEP::AMS_ROAD_STEP_3, AMSPassRoadSTEP::AMS_ROAD_STEP_COMBO_LOAD_STEP1,
                                          AMSPassRoadSTEP::AMS_ROAD_STEP_COMBO_LOAD_STEP2, AMSPassRoadSTEP::AMS_ROAD_STEP_COMBO_LOAD_STEP3);
    CHECK(AMSControl::path_ams_id("", step, "1").empty());
}
