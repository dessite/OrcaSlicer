#include "PrinterAgentJob.hpp"

#include "bambu_networking.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/miniz_extension.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/utf8_codecvt.hpp>
#include <boost/system/error_code.hpp>
#include <miniz.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <regex>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::PrinterAgentJob {
namespace fs = boost::filesystem;

namespace {
const boost::nowide::utf8_codecvt<wchar_t> utf8;
}

TempFile::TempFile(fs::path p) : m_path(std::move(p)) {}

TempFile::~TempFile()
{
    if (!m_path.empty()) {
        boost::system::error_code ec;
        fs::remove(m_path, ec);
    }
}

TempFile::TempFile(TempFile&& other) noexcept { m_path.swap(other.m_path); }

TempFile& TempFile::operator=(TempFile&& other) noexcept
{
    TempFile incoming(std::move(other));
    m_path.swap(incoming.m_path);
    return *this;
}

PlateError extract_plate_gcode(const std::string& archive_utf8, int plate_index, std::optional<TempFile>& out)
{
    out.reset();
    mz_zip_archive zip{};
    if (!open_zip_reader(&zip, archive_utf8))
        return PlateError::BadArchive;
    ScopeGuard close([&zip] { close_zip_reader(&zip); });

    int index = -1;
    if (plate_index >= 1) {
        const auto name = (boost::format(GCODE_FILE_FORMAT) % plate_index).str();
        index           = mz_zip_reader_locate_file(&zip, name.c_str(), nullptr, MZ_ZIP_FLAG_CASE_SENSITIVE);
    } else {
        static const std::regex plate_name(R"(Metadata/plate_[0-9]+\.gcode)");
        for (mz_uint i = 0, n = mz_zip_reader_get_num_files(&zip); i < n; ++i) {
            mz_zip_archive_file_stat stat;
            if (!mz_zip_reader_file_stat(&zip, i, &stat))
                return PlateError::BadArchive;
            if (!stat.m_is_directory && std::regex_match(stat.m_filename, plate_name)) {
                if (index >= 0)
                    return PlateError::SeveralPlates;
                index = static_cast<int>(i);
            }
        }
    }
    if (index < 0 || mz_zip_reader_is_file_a_directory(&zip, index))
        return PlateError::NoPlate;

    // The causes only: never a path or the file's content.
    boost::system::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec);
    if (ec) {
        BOOST_LOG_TRIVIAL(error) << "Printer agent job: no temporary folder for the G-code: " << ec.message();
        return PlateError::BadArchive;
    }
    const fs::path name = fs::unique_path("orca-plate-%%%%-%%%%-%%%%-%%%%.gcode", ec);
    if (ec) {
        BOOST_LOG_TRIVIAL(error) << "Printer agent job: no temporary file name for the G-code: " << ec.message();
        return PlateError::BadArchive;
    }
    TempFile file(extended_path(dir / name));
    if (!extract_zip_entry_to_file(&zip, index, file.path())) {
        BOOST_LOG_TRIVIAL(error) << "Printer agent job: the G-code could not be written to a temporary file: "
                                 << mz_zip_get_error_string(mz_zip_get_last_error(&zip));
        return PlateError::BadArchive;
    }
    out.emplace(std::move(file));
    return PlateError::None;
}

std::string upload_file_name(const std::string& filename_utf8)
{
    const std::string extension = ".gcode";
    const fs::path name         = fs::path(filename_utf8, utf8).filename();
    std::string stem            = name.stem().string(utf8);
    if (boost::iequals(name.extension().string(utf8), ".3mf") && boost::iends_with(stem, extension))
        stem.resize(stem.size() - extension.size());
    return stem + extension;
}

std::optional<std::vector<int>> parse_ams_mapping(const std::string& text)
{
    // The JSON lexer treats a NUL byte as end of input.
    if (text.find('\0') != std::string::npos)
        return std::nullopt;
    const auto mapping = nlohmann::json::parse(text, nullptr, false);
    if (!mapping.is_array())
        return std::nullopt;

    std::vector<int> slots;
    slots.reserve(mapping.size());
    for (const auto& slot : mapping) {
        if (!slot.is_number_integer() || slot < -1 || slot > 255u)
            return std::nullopt;
        slots.push_back(slot.get<int>());
    }
    return slots;
}

bool is_verify_job(const PrintParams& params, bool has_update_fn)
{
    if (has_update_fn || params.project_name != "verify_job")
        return false;
    return fs::path(params.filename, utf8).filename() == "check_access_code.txt";
}

} // namespace Slic3r::PrinterAgentJob
