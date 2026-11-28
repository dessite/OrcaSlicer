#include "slic3r/Utils/PrinterAgentJob.hpp"

#include "libslic3r/Zipper.hpp"
#include "slic3r/Utils/bambu_networking.hpp"
#include "log_capture.hpp"
#include "test_utils.hpp"

#include <boost/filesystem/fstream.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/utf8_codecvt.hpp>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstdlib>
#include <initializer_list>
#include <ios>
#include <iterator>
#include <optional>
#include <ostream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace Slic3r::PrinterAgentJob;
namespace fs = boost::filesystem;

namespace {

const boost::nowide::utf8_codecvt<wchar_t> utf8;

std::string write_archive(const fs::path& path, std::initializer_list<std::pair<std::string, std::string>> entries)
{
    const std::string filename = path.string(utf8);
    Slic3r::Zipper zip(filename);
    for (const auto& [name, contents] : entries)
        zip.add_entry(name, contents.data(), contents.size());
    zip.finalize();
    return filename;
}

std::string contents(const TempFile& file)
{
    fs::ifstream input(file.path(), std::ios::binary);
    REQUIRE(input.is_open());
    return {std::istreambuf_iterator<char>(input), {}};
}

// Points the temporary folder at one that does not exist, for the scope.
class ScopedMissingTempDir
{
public:
    explicit ScopedMissingTempDir(const std::string& missing)
    {
        for (const char* name : {"TMPDIR", "TMP", "TEMP", "TEMPDIR"}) {
            const char* value = std::getenv(name);
            m_saved.emplace_back(name, value ? std::optional<std::string>(value) : std::nullopt);
            set(name, missing.c_str());
        }
    }
    ~ScopedMissingTempDir()
    {
        for (const auto& [name, value] : m_saved)
            value ? set(name.c_str(), value->c_str()) : unset(name.c_str());
    }
    ScopedMissingTempDir(const ScopedMissingTempDir&)            = delete;
    ScopedMissingTempDir& operator=(const ScopedMissingTempDir&) = delete;

private:
    static void set(const char* name, const char* value)
    {
#ifdef _WIN32
        _putenv_s(name, value);
#else
        setenv(name, value, 1);
#endif
    }
    static void unset(const char* name)
    {
#ifdef _WIN32
        _putenv_s(name, "");
#else
        unsetenv(name);
#endif
    }
    std::vector<std::pair<std::string, std::optional<std::string>>> m_saved;
};

} // namespace

TEST_CASE("A temporary folder that cannot hold the G-code is logged with its cause", "[PrinterAgentJob]")
{
    ScopedTemporaryFile bundle(".3mf");
    const auto archive = write_archive(bundle.path(), {{"Metadata/plate_1.gcode", "G28"}});
    log_test::LogCapture log;
    {
        const ScopedMissingTempDir missing((bundle.path().parent_path() / fs::unique_path("missing-%%%%-%%%%")).string());
        std::optional<TempFile> out;
        CHECK(extract_plate_gcode(archive, 1, out) == PlateError::BadArchive);
        CHECK_FALSE(out);
    }
    CHECK(log.count("Printer agent job: no temporary folder for the G-code: ") == 1);
}

TEST_CASE("A plate index picks that plate's G-code", "[PrinterAgentJob]")
{
    ScopedTemporaryFile bundle(".3mf");
    const auto archive = write_archive(bundle.path(), {{"Metadata/plate_1.gcode", "G28"}, {"Metadata/plate_2.gcode", "G1 X2"}});
    std::optional<TempFile> out;
    REQUIRE(extract_plate_gcode(archive, 2, out) == PlateError::None);
    REQUIRE(out);
    CHECK(contents(*out) == "G1 X2");
}

TEST_CASE("A missing plate is an error and never another plate", "[PrinterAgentJob]")
{
    ScopedTemporaryFile bundle(".3mf");
    const auto archive = write_archive(bundle.path(), {{"Metadata/plate_1.gcode", "G28"}});
    std::optional<TempFile> out;
    REQUIRE(extract_plate_gcode(archive, 1, out) == PlateError::None);
    REQUIRE(out);
    const auto previous = out->path();
    CHECK(extract_plate_gcode(archive, 2, out) == PlateError::NoPlate);
    CHECK_FALSE(out);
    CHECK_FALSE(fs::exists(previous));
}

TEST_CASE("Send all takes the only plate", "[PrinterAgentJob]")
{
    const int index = GENERATE(0, -1);
    ScopedTemporaryFile bundle(".3mf");
    const auto archive = write_archive(bundle.path(), {{"Metadata/plate_27.gcode", "G1 X27"}, {"Metadata/plate_27.png", "preview"}});
    std::optional<TempFile> out;
    REQUIRE(extract_plate_gcode(archive, index, out) == PlateError::None);
    REQUIRE(out);
    CHECK(contents(*out) == "G1 X27");
}

TEST_CASE("Send all refuses a project with several plates", "[PrinterAgentJob]")
{
    ScopedTemporaryFile bundle(".3mf");
    const auto archive = write_archive(bundle.path(), {{"Metadata/plate_1.gcode", "G28"}, {"Metadata/plate_2.gcode", "G1 X2"}});
    std::optional<TempFile> out;
    CHECK(extract_plate_gcode(archive, 0, out) == PlateError::SeveralPlates);
    CHECK_FALSE(out);
}

TEST_CASE("Send all reports a missing plate when no entry matches", "[PrinterAgentJob]")
{
    ScopedTemporaryFile bundle(".3mf");
    const auto archive = write_archive(bundle.path(), {{"plate_1.gcode", "G28"}, {"Metadata/plate_A.gcode", "G28"}});
    std::optional<TempFile> out;
    CHECK(extract_plate_gcode(archive, 0, out) == PlateError::NoPlate);
    CHECK_FALSE(out);
}

TEST_CASE("An empty or broken archive is an error", "[PrinterAgentJob]")
{
    const char* data = GENERATE("", "random bytes");
    ScopedTemporaryFile bundle(".3mf");
    REQUIRE(fs::ofstream(bundle.path(), std::ios::binary) << data);
    std::optional<TempFile> out;
    CHECK(extract_plate_gcode(bundle.path().string(utf8), 1, out) == PlateError::BadArchive);
    CHECK_FALSE(out);
}

TEST_CASE("A UTF-8 path with spaces is read", "[PrinterAgentJob]")
{
    ScopedTemporaryDir root;
    const auto dir = root.path() / fs::path(u8"zażółć dir", utf8);
    REQUIRE(fs::create_directory(dir));
    const auto archive = write_archive(dir / "p.gcode.3mf", {{"Metadata/plate_1.gcode", "G1 X1"}});
    std::optional<TempFile> out;
    REQUIRE(extract_plate_gcode(archive, 1, out) == PlateError::None);
    REQUIRE(out);
    CHECK(contents(*out) == "G1 X1");
}

TEST_CASE("The temporary file is removed with its owner", "[PrinterAgentJob]")
{
    static_assert(!std::is_copy_constructible_v<TempFile>);
    static_assert(!std::is_copy_assignable_v<TempFile>);
    ScopedTemporaryFile bundle(".3mf");
    const auto archive = write_archive(bundle.path(), {{"Metadata/plate_1.gcode", "G28"}});
    fs::path path;
    {
        std::optional<TempFile> out;
        REQUIRE(extract_plate_gcode(archive, 1, out) == PlateError::None);
        REQUIRE(out);
        path = out->path();
        TempFile owner(std::move(*out));
        out.reset();
        CHECK(fs::exists(path));
        REQUIRE(extract_plate_gcode(archive, 1, out) == PlateError::None);
        REQUIRE(out);
        const auto replaced = out->path();
        *out                = std::move(owner);
        CHECK_FALSE(fs::exists(replaced));
        CHECK(contents(*out) == "G28");
    }
    CHECK_FALSE(fs::exists(path));
}

TEST_CASE("The upload name ends in gcode", "[PrinterAgentJob]")
{
    CHECK(upload_file_name("a/b/Cube.gcode.3mf") == "Cube.gcode");
    CHECK(upload_file_name("x.3mf") == "x.gcode");
    CHECK(upload_file_name(u8"Zażółć kot.gcode.3mf") == u8"Zażółć kot.gcode");
    CHECK(upload_file_name("a/b/Cube.v2.3mf") == "Cube.v2.gcode");
}

TEST_CASE("An ams mapping parses strictly", "[PrinterAgentJob]")
{
    CHECK(parse_ams_mapping("[0,-1,3]") == std::vector<int>{0, -1, 3});
    CHECK(parse_ams_mapping("[]") == std::vector<int>{});
    CHECK(parse_ams_mapping("[255]") == std::vector<int>{255});
    CHECK(parse_ams_mapping("[0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19]") ==
          std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19});
    for (const char* invalid : {"", "[]x", R"([0,"1"])", "[0.5]", "[256]", "[-2]", "{}", "[18446744073709551615]", "[true]"}) {
        CAPTURE(invalid);
        CHECK_FALSE(parse_ams_mapping(invalid));
    }
    CHECK_FALSE(parse_ams_mapping(std::string("[]\0x", 4)));
}

TEST_CASE("A verify job is recognised by its file and missing callbacks", "[PrinterAgentJob]")
{
    Slic3r::PrintParams params{};
    params.project_name = "verify_job";
    params.filename     = "resources/check_access_code.txt";
    CHECK(is_verify_job(params, false));
    CHECK_FALSE(is_verify_job(params, true));
    params.project_name = "Cube";
    CHECK_FALSE(is_verify_job(params, false));
    params.project_name = "verify_job";
    params.filename     = "resources/my_check_access_code.txt";
    CHECK_FALSE(is_verify_job(params, false));
}
