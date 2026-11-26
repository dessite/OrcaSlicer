#pragma once

#include <boost/filesystem/path.hpp>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {
struct PrintParams;

namespace PrinterAgentJob {

// Owns the file at path() and removes it on destruction.
class TempFile
{
public:
    explicit TempFile(boost::filesystem::path p);
    ~TempFile();
    TempFile(const TempFile&)            = delete;
    TempFile& operator=(const TempFile&) = delete;
    TempFile(TempFile&& other) noexcept;
    TempFile& operator=(TempFile&& other) noexcept;

    const boost::filesystem::path& path() const { return m_path; }

private:
    boost::filesystem::path m_path;
};

enum class PlateError { None, NoPlate, SeveralPlates, BadArchive };

// A positive index selects that exact plate. Send All (index <= 0) requires exactly one plate.
// On error, out is empty.
PlateError extract_plate_gcode(const std::string& archive_utf8, int plate_index, std::optional<TempFile>& out);

std::string upload_file_name(const std::string& filename_utf8);
std::optional<std::vector<int>> parse_ams_mapping(const std::string& text);
bool is_verify_job(const PrintParams& params, bool has_update_fn);

} // namespace PrinterAgentJob
} // namespace Slic3r
