#include "ElegooCC2Start.hpp"

#include "ElegooCC2PrinterAgent.hpp"
#include "bambu_networking.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::ElegooCC2Start {

namespace {

using CanvasTray = ElegooCC2PrinterAgent::CanvasTray;
using CanvasUnit = ElegooCC2PrinterAgent::CanvasUnit;

bool loaded(const CanvasTray& tray) { return tray.status == 1 || tray.status == 2; }

// "#RRGGBB" from the printer and "RRGGBBAA" from the print dialog as upper-case RRGGBBAA, alpha included: a transparent
// placeholder is not black. nullopt for anything else, an empty colour among them.
std::optional<std::string> rgba(const std::string& colour)
{
    std::string hex = !colour.empty() && colour.front() == '#' ? colour.substr(1) : colour;
    if ((hex.size() != 6 && hex.size() != 8) || hex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
        return std::nullopt;
    if (hex.size() == 6)
        hex += "FF";
    for (char& c : hex)
        if (c >= 'a' && c <= 'f')
            c = static_cast<char>(c - 'a' + 'A');
    return hex;
}

constexpr const char* FILE_KEYS[] = {"filename", "size", "create_time", "color_map"};

bool in_canvas(int tray) { return tray >= 0 && tray <= 3; }

std::optional<int> non_negative(const nlohmann::json& object, const char* key)
{
    const auto value = ElegooCC2PrinterAgent::integer<int>(object, key);
    return value && *value >= 0 ? value : std::nullopt;
}

} // namespace

std::optional<std::vector<int>> file_filaments(const nlohmann::json& color_map)
{
    if (!color_map.is_array() || color_map.empty())
        return std::nullopt;
    std::vector<int> filaments;
    std::set<int> seen;
    for (const auto& entry : color_map) {
        const auto t = entry.is_object() ? non_negative(entry, "t") : std::nullopt;
        if (!t || !seen.insert(*t).second)
            return std::nullopt;
        filaments.push_back(*t);
    }
    return filaments;
}

bool is_uploaded(const nlohmann::json& details, const std::string& filename, std::uintmax_t size)
{
    const auto name  = details.find("filename");
    const auto bytes = details.find("size");
    return (name == details.end() || *name == filename) && (bytes == details.end() || *bytes == size);
}

bool same_file(const nlohmann::json& before, const nlohmann::json& after)
{
    return std::all_of(std::begin(FILE_KEYS), std::end(FILE_KEYS), [&](const char* key) {
        return before.value(key, nlohmann::json()) == after.value(key, nlohmann::json());
    });
}

std::optional<std::string> plate_side(const std::string& task_bed_type)
{
    // Side B is the smooth low-temperature side of the CC2 plate, side A the textured high-temperature one.
    if (task_bed_type == "cool_plate" || task_bed_type == "textured_cool_plate" || task_bed_type == "supertack_plate")
        return "B";
    if (task_bed_type == "eng_plate" || task_bed_type == "hot_plate" || task_bed_type == "textured_plate")
        return "A";
    return std::nullopt;
}

MapError plan_slots(const nlohmann::json& color_map,
                    const std::optional<std::vector<CanvasUnit>>& canvas,
                    bool task_use_ams,
                    const std::optional<std::vector<int>>& ams_mapping,
                    SlotPlan& out)
{
    out                  = {};
    const auto filaments = file_filaments(color_map);
    if (!filaments)
        return MapError::BadFile;

    // No CANVAS confirmed and none chosen in the dialog: the printer feeds from its external spool.
    if (!canvas && !task_use_ams)
        return MapError::None;
    if (!canvas || canvas->empty() || !task_use_ams || !ams_mapping)
        return MapError::NeedsRemap;

    SlotPlan plan{true, {}};
    for (const int t : *filaments) {
        if (static_cast<std::size_t>(t) >= ams_mapping->size())
            return MapError::NeedsRemap;
        const int tray = (*ams_mapping)[static_cast<std::size_t>(t)];
        if (!in_canvas(tray) || !loaded(canvas->front()[static_cast<std::size_t>(tray)]))
            return MapError::NeedsRemap;
        plan.t_to_tray.emplace_back(t, tray);
    }
    out = std::move(plan);
    return MapError::None;
}

bool mapped_from(const SlotPlan& plan, const std::string& ams_mapping_info, const std::vector<CanvasUnit>& snapshot)
{
    if (plan.t_to_tray.empty())
        return true;
    const auto info = nlohmann::json::parse(ams_mapping_info, nullptr, false);
    if (!info.is_array() || snapshot.empty())
        return false;
    return std::all_of(plan.t_to_tray.begin(), plan.t_to_tray.end(), [&](const std::pair<int, int>& slot) {
        const auto [t, tray] = slot;
        if (!in_canvas(tray) || t < 0 || static_cast<std::size_t>(t) >= info.size() || !info[t].is_object())
            return false;
        const auto& entry = info[t];
        const auto ams    = non_negative(entry, "ams");
        const auto target = entry.contains("targetColor") && entry.at("targetColor").is_string() ?
                                rgba(entry.at("targetColor").get<std::string>()) :
                                std::nullopt;
        const auto colour = rgba(snapshot.front()[static_cast<std::size_t>(tray)].color);
        return ams == tray && target && target == colour;
    });
}

bool connected_canvas_is_zero(const nlohmann::json& result_2005)
{
    const auto info = result_2005.find("canvas_info");
    if (info == result_2005.end() || !info->is_object())
        return false;
    const auto list = info->find("canvas_list");
    if (list == info->end() || !list->is_array())
        return false;
    const auto first = std::find_if(list->begin(), list->end(),
                                    [](const nlohmann::json& unit) { return unit.is_object() && non_negative(unit, "connected") == 1; });
    return first != list->end() && non_negative(*first, "canvas_id") == 0;
}

bool slots_unchanged(const SlotPlan& plan, const std::vector<CanvasUnit>& at_dialog, const std::vector<CanvasUnit>& now)
{
    if (plan.t_to_tray.empty())
        return true;
    if (at_dialog.empty() || now.empty())
        return false;
    return std::all_of(plan.t_to_tray.begin(), plan.t_to_tray.end(), [&](const std::pair<int, int>& slot) {
        if (!in_canvas(slot.second))
            return false;
        const CanvasTray& before = at_dialog.front()[static_cast<std::size_t>(slot.second)];
        const CanvasTray& after  = now.front()[static_cast<std::size_t>(slot.second)];
        const auto colour        = rgba(before.color);
        return loaded(before) && loaded(after) && !before.type.empty() && before.type == after.type && colour &&
               colour == rgba(after.color);
    });
}

nlohmann::json start_params(const std::string& filename, const PrintParams& p, const SlotPlan& plan, bool force_leveling)
{
    auto slot_map = nlohmann::json::array();
    for (const auto& [t, tray] : plan.t_to_tray)
        slot_map.push_back({{"canvas_id", 0}, {"t", t}, {"tray_id", tray}});
    return {
        {"filename", filename},
        {"storage_media", "local"},
        {"config",
         {{"printer_check", p.task_bed_leveling},
          {"bedlevel_force", force_leveling},
          {"delay_video", p.task_record_timelapse},
          {"print_layout", plate_side(p.task_bed_type).value_or("")},
          {"slot_map", std::move(slot_map)}}},
    };
}

} // namespace Slic3r::ElegooCC2Start
