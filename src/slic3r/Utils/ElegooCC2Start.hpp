#pragma once

#include "ElegooCC2PrinterAgent.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {
struct PrintParams;

// The start of a print on an Elegoo Centauri Carbon 2 (method 1020) and the checks before it. Pure: no I/O.
namespace ElegooCC2Start {

// The side of the build plate (print_layout) for a bed type string of bed_type_to_gcode_string: "B" for the cool and
// SuperTack plates, "A" for the engineering, high temperature and textured PEI plates; nullopt for any other string.
std::optional<std::string> plate_side(const std::string& task_bed_type);

struct SlotPlan
{
    bool use_canvas = false;
    std::vector<std::pair<int, int>> t_to_tray; // filament index t of the file -> CANVAS tray 0-3; empty when !use_canvas
};

enum class MapError { None, BadFile, NeedsRemap };

// The filament indices t of the printer's filament list of a file (color_map of 1046), in order; nullopt when the list
// is empty, malformed or repeats a filament.
std::optional<std::vector<int>> file_filaments(const nlohmann::json& color_map);

// Whether the file details (1046) are those of a file uploaded with this name and size; a detail the printer leaves out
// tells nothing against it.
bool is_uploaded(const nlohmann::json& details, const std::string& filename, std::uintmax_t size);

// Whether two reads of the file details (1046) are of one file: the same name, size, filaments and time it was stored.
bool same_file(const nlohmann::json& before, const nlohmann::json& after);

// color_map from the file details (1046), canvas from a fresh CANVAS read (2005; nullopt when the printer has no CANVAS
// connected), task_use_ams and the parsed ams_mapping from the print dialog. BadFile: the printer's filament list of the
// file is empty, malformed or repeats a filament. NeedsRemap: the mapping does not fit the printer as it is now.
MapError plan_slots(const nlohmann::json& color_map,
                    const std::optional<std::vector<ElegooCC2PrinterAgent::CanvasUnit>>& canvas,
                    bool task_use_ams,
                    const std::optional<std::vector<int>>& ams_mapping,
                    SlotPlan& out);

// Whether snapshot is the CANVAS read the print dialog mapped from: for every planned slot the dialog's mapping info
// (PrintParams::ams_mapping_info) names that tray with the colour the snapshot holds there.
bool mapped_from(const SlotPlan& plan, const std::string& ams_mapping_info, const std::vector<ElegooCC2PrinterAgent::CanvasUnit>& snapshot);

// Whether the first connected module of a CANVAS read (2005) is CANVAS 0, the one a start names.
bool connected_canvas_is_zero(const nlohmann::json& result_2005);

// The slots the dialog mapped still hold the same, known type and colour.
bool slots_unchanged(const SlotPlan& plan,
                     const std::vector<ElegooCC2PrinterAgent::CanvasUnit>& at_dialog,
                     const std::vector<ElegooCC2PrinterAgent::CanvasUnit>& now);

// The params of 1020 for an uploaded file. The caller has checked that the plate type has a side.
nlohmann::json start_params(const std::string& filename, const PrintParams& p, const SlotPlan& plan, bool force_leveling);

} // namespace ElegooCC2Start
} // namespace Slic3r
