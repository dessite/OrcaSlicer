#include "fake_http_server.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/ElegooCC2PrinterAgent.hpp"
#include "slic3r/Utils/ElegooCC2Start.hpp"
#include "slic3r/Utils/ElegooCC2Upload.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/bambu_networking.hpp"
#include "test_utils.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/http/error.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/http/status.hpp>
#include <boost/beast/http/verb.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/core.hpp>
#include <boost/log/sinks/sync_frontend.hpp>
#include <boost/log/sinks/text_ostream_backend.hpp>
#include <boost/smart_ptr/make_shared_object.hpp>
#include <boost/smart_ptr/shared_ptr.hpp>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <ios>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace Upload = Slic3r::ElegooCC2Upload;
namespace http   = boost::beast::http;
using HttpServer = http_test::FakeHttpServer;

constexpr std::uint64_t one_mib = 1048576ULL;
constexpr char test_token[]     = "UploadSecretToken42";

std::string make_pattern(std::size_t size, unsigned mul, unsigned add)
{
    std::string data(size, '\0');
    for (std::size_t i = 0; i < size; ++i)
        data[i] = static_cast<char>((i * mul + add) & 0xFFU);
    return data;
}

boost::filesystem::path write_file(const boost::filesystem::path& dir, const std::string& name, const std::string& data)
{
    const auto path = dir / name;
    boost::filesystem::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.close();
    REQUIRE(out.good());
    return path;
}

std::string authority_of(const HttpServer& server) { return "127.0.0.1:" + server.port(); }

HttpServer::Response accept_chunk(const HttpServer::Request&, std::size_t)
{
    return HttpServer::json_response(http::status::ok, R"({"error_code":0})");
}

std::vector<std::string> split_lines(const std::string& text)
{
    std::vector<std::string> lines;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
        if (!line.empty())
            lines.push_back(line);
    return lines;
}

bool has_line_with(const std::vector<std::string>& lines, std::initializer_list<std::string> tokens)
{
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) {
        return std::all_of(tokens.begin(), tokens.end(), [&](const std::string& token) { return line.find(token) != std::string::npos; });
    });
}

struct LogCapture
{
    using Sink                                   = boost::log::sinks::synchronous_sink<boost::log::sinks::text_ostream_backend>;
    unsigned previous_level                      = Slic3r::get_logging_level();
    boost::shared_ptr<std::ostringstream> stream = boost::make_shared<std::ostringstream>();
    boost::shared_ptr<Sink> sink                 = boost::make_shared<Sink>();
    LogCapture()
    {
        sink->locked_backend()->add_stream(stream);
        boost::log::core::get()->add_sink(sink);
        // Capture every severity down to trace so debug/info leaks cannot hide behind the default filter.
        Slic3r::set_logging_level(5);
    }
    ~LogCapture()
    {
        Slic3r::set_logging_level(previous_level);
        boost::log::core::get()->remove_sink(sink);
    }
    std::string text()
    {
        sink->flush();
        return stream->str();
    }
};
} // namespace

TEST_CASE("Chunks cover the file with inclusive ends", "[ElegooCC2Print]")
{
    CHECK(Upload::chunks(0).empty());

    const auto one = Upload::chunks(1);
    REQUIRE(one.size() == 1);
    CHECK(one[0].start == 0);
    CHECK(one[0].end == 0);
    CHECK(Upload::content_range(one[0], 1) == "bytes 0-0/1");

    const auto exact = Upload::chunks(one_mib);
    REQUIRE(exact.size() == 1);
    CHECK(exact[0].start == 0);
    CHECK(exact[0].end == one_mib - 1);
    CHECK(Upload::content_range(exact[0], one_mib) == "bytes 0-1048575/1048576");

    const auto two = Upload::chunks(one_mib + 1);
    REQUIRE(two.size() == 2);
    CHECK(two[0].start == 0);
    CHECK(two[0].end == one_mib - 1);
    CHECK(two[1].start == one_mib);
    CHECK(two[1].end == one_mib);
    CHECK(Upload::content_range(two[0], one_mib + 1) == "bytes 0-1048575/1048577");
    CHECK(Upload::content_range(two[1], one_mib + 1) == "bytes 1048576-1048576/1048577");

    const auto exact_two = Upload::chunks(2 * one_mib);
    REQUIRE(exact_two.size() == 2);
    CHECK(exact_two[1].start == one_mib);
    CHECK(exact_two[1].end == 2 * one_mib - 1);
}

TEST_CASE("The file name header is percent-encoded", "[ElegooCC2Print]")
{
    CHECK(Upload::file_name_header("Za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87 kot.gcode") == "Za%C5%BC%C3%B3%C5%82%C4%87%20kot.gcode");
    CHECK(Upload::file_name_header("O'Brien!(v2)*.gcode") == "O%27Brien%21%28v2%29%2A.gcode");
    CHECK(Upload::file_name_header("AZaz09-._~") == "AZaz09-._~");
    CHECK(Upload::file_name_header("a+b%20c/d?e#f\r\n.gcode") == "a%2Bb%2520c%2Fd%3Fe%23f%0D%0A.gcode");
}

TEST_CASE("The MD5 is lower case", "[ElegooCC2Print]")
{
    ScopedTemporaryDir temp("elegoo-cc2-md5");
    const auto abc   = write_file(temp.path(), "abc.gcode", "abc");
    const auto empty = write_file(temp.path(), "empty.gcode", "");
    const auto multi = write_file(temp.path(), "multi.gcode", make_pattern(70000, 13, 3));

    CHECK(Upload::md5_lower(abc) == std::optional<std::string>("900150983cd24fb0d6963f7d28e17f72"));
    CHECK(Upload::md5_lower(empty) == std::optional<std::string>("d41d8cd98f00b204e9800998ecf8427e"));
    CHECK(Upload::md5_lower(multi) == std::optional<std::string>("fee13d0bc4c6ac6e6a02b0c4df9ed7f0"));
    CHECK_FALSE(Upload::md5_lower(temp.path() / "missing.gcode").has_value());
    CHECK_FALSE(Upload::md5_lower(temp.path()).has_value());
}

TEST_CASE("An upload sends the token only in the X-Token header", "[ElegooCC2Print]")
{
    ScopedTemporaryDir temp("elegoo-cc2-upload");
    const std::string payload = make_pattern(static_cast<std::size_t>(one_mib) + 17, 31, 7);
    const auto file           = write_file(temp.path(), "plate.gcode", payload);
    const std::string name    = "Za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87 kot.gcode";

    HttpServer server(accept_chunk);

    std::vector<int> progress_values;
    const auto result = Upload::upload(
        authority_of(server), test_token, file, name, [&](int pct) { progress_values.push_back(pct); }, [] { return false; });

    CHECK(result == Upload::Result::Ok);
    CHECK(server.errors().empty());
    CHECK(progress_values == std::vector<int>{99, 100});

    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    const std::vector<std::string> expected_ranges{"bytes 0-1048575/1048593", "bytes 1048576-1048592/1048593"};
    const std::vector<std::size_t> expected_sizes{static_cast<std::size_t>(one_mib), 17};
    std::string received;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        CAPTURE(i);
        const auto& req = requests[i];
        CHECK(req.method() == http::verb::put);
        CHECK(req.target() == "/upload");
        CHECK(std::string(req.target()).find("X-Token") == std::string::npos);
        CHECK(std::string(req.target()).find(test_token) == std::string::npos);
        CHECK(req["X-Token"] == test_token);
        CHECK(req["X-File-Name"] == "Za%C5%BC%C3%B3%C5%82%C4%87%20kot.gcode");
        CHECK(req["X-File-MD5"] == "ec44d86550a74d4be24feae4f44586f4");
        CHECK(req[http::field::content_type] == "application/octet-stream");
        CHECK(req[http::field::content_range] == expected_ranges[i]);
        CHECK(req[http::field::content_length] == std::to_string(expected_sizes[i]));
        CHECK(req.count(http::field::content_length) == 1);
        CHECK(req.body().size() == expected_sizes[i]);
        received += req.body();
    }
    CHECK(received == payload);
}

TEST_CASE("A response larger than 64 KiB still succeeds or reports unauthorized", "[ElegooCC2Print]")
{
    ScopedTemporaryDir temp("elegoo-cc2-large-resp");
    const auto file         = write_file(temp.path(), "plate.gcode", make_pattern(static_cast<std::size_t>(one_mib) + 11, 29, 4));
    const std::string large = std::string(70000, 'x');

    SECTION("HTTP 200 with error code 0 and a body over 64 KiB succeeds")
    {
        const std::string body = std::string(R"({"error_code":0,"detail":")") + large + R"("})";
        HttpServer server([&](const HttpServer::Request&, std::size_t) { return HttpServer::json_response(http::status::ok, body); });

        std::vector<int> progress_values;
        const auto result = Upload::upload(
            authority_of(server), test_token, file, "plate.gcode", [&](int pct) { progress_values.push_back(pct); }, [] { return false; });

        CHECK(result == Upload::Result::Ok);
        CHECK(server.errors().empty());
        CHECK(server.requests().size() == 2);
        CHECK(progress_values == std::vector<int>{99, 100});
    }

    SECTION("HTTP 401 with a body over 64 KiB reports unauthorized")
    {
        const std::string body = std::string(R"({"error_code":401,"detail":")") + large + R"("})";
        HttpServer server(
            [&](const HttpServer::Request&, std::size_t) { return HttpServer::json_response(http::status::unauthorized, body); });

        std::vector<int> progress_values;
        const auto result = Upload::upload(
            authority_of(server), test_token, file, "plate.gcode", [&](int pct) { progress_values.push_back(pct); }, [] { return false; });

        CHECK(result == Upload::Result::Unauthorized);
        CHECK(server.errors().empty());
        CHECK(server.requests().size() == 1);
        CHECK(progress_values.empty());
    }
}

TEST_CASE("A 401 is unauthorized and stops at the first chunk", "[ElegooCC2Print]")
{
    ScopedTemporaryDir temp("elegoo-cc2-401");
    const auto file = write_file(temp.path(), "plate.gcode", make_pattern(static_cast<std::size_t>(one_mib) + 5, 17, 1));
    HttpServer server([](const HttpServer::Request&, std::size_t) {
        return HttpServer::json_response(http::status::unauthorized, R"({"error_code":401})");
    });

    std::vector<int> progress_values;
    const auto result = Upload::upload(
        authority_of(server), test_token, file, "plate.gcode", [&](int pct) { progress_values.push_back(pct); }, [] { return false; });

    CHECK(result == Upload::Result::Unauthorized);
    CHECK(server.errors().empty());
    CHECK(server.requests().size() == 1);
    CHECK(progress_values.empty());
}

TEST_CASE("Any answer other than HTTP 200 with error code 0 is rejected", "[ElegooCC2Print]")
{
    struct Case
    {
        http::status status;
        std::string body;
    };
    const auto tc = GENERATE(Case{http::status::ok, R"({"error_code":1})"},
                             Case{http::status::ok, R"({"error_code":-1})"},
                             Case{http::status::ok, R"({})"},
                             Case{http::status::ok, R"({"error_code":"0"})"},
                             Case{http::status::ok, R"({"error_code":0.0})"},
                             Case{http::status::ok, R"({"error_code":false})"},
                             Case{http::status::ok, "not json"},
                             Case{http::status::ok, "[0]"},
                             Case{http::status::created, R"({"error_code":0})"},
                             Case{http::status::multiple_choices, R"({"error_code":0})"},
                             Case{http::status::internal_server_error, R"({"error_code":0})"});
    CAPTURE(static_cast<unsigned>(tc.status), tc.body);

    ScopedTemporaryDir temp("elegoo-cc2-reject");
    const auto file = write_file(temp.path(), "plate.gcode", make_pattern(static_cast<std::size_t>(one_mib) + 3, 7, 2));
    HttpServer server([&](const HttpServer::Request&, std::size_t) { return HttpServer::json_response(tc.status, tc.body); });

    std::vector<int> progress_values;
    const auto result = Upload::upload(
        authority_of(server), test_token, file, "plate.gcode", [&](int pct) { progress_values.push_back(pct); }, [] { return false; });

    CHECK(result == Upload::Result::Rejected);
    CHECK(server.errors().empty());
    CHECK(server.requests().size() == 1);
    CHECK(progress_values.empty());
}

TEST_CASE("Cancelling between chunks stops the upload", "[ElegooCC2Print]")
{
    ScopedTemporaryDir temp("elegoo-cc2-cancel");
    const auto file = write_file(temp.path(), "plate.gcode", make_pattern(static_cast<std::size_t>(one_mib) + 7, 11, 5));
    HttpServer server(accept_chunk);

    SECTION("Cancelling before the first chunk sends nothing")
    {
        std::vector<int> progress_values;
        const auto result = Upload::upload(
            authority_of(server), test_token, file, "plate.gcode", [&](int pct) { progress_values.push_back(pct); }, [] { return true; });

        CHECK(result == Upload::Result::Cancelled);
        CHECK(server.requests().empty());
        CHECK(progress_values.empty());
    }

    SECTION("Cancelling after the first chunk stops before the second chunk")
    {
        bool stop = false;
        std::vector<int> progress_values;
        const auto result = Upload::upload(
            authority_of(server),
            test_token,
            file,
            "plate.gcode",
            [&](int pct) {
                progress_values.push_back(pct);
                stop = true;
            },
            [&] { return stop; });

        CHECK(result == Upload::Result::Cancelled);
        CHECK(server.errors().empty());
        CHECK(server.requests().size() == 1);
        CHECK(progress_values == std::vector<int>{99});
    }
}

TEST_CASE("An empty or unreadable file returns a read error without sending a request", "[ElegooCC2Print]")
{
    enum class Input { Empty, Missing, Directory };
    const auto kind = GENERATE(Input::Empty, Input::Missing, Input::Directory);

    ScopedTemporaryDir temp("elegoo-cc2-read-err");
    boost::filesystem::path target;
    if (kind == Input::Empty) {
        target = write_file(temp.path(), "empty.gcode", "");
    } else if (kind == Input::Missing) {
        target = temp.path() / "missing.gcode";
    } else {
        target = temp.path();
        REQUIRE(boost::filesystem::is_directory(target));
    }
    CAPTURE(target.string());

    HttpServer server(accept_chunk);
    std::vector<int> progress_values;
    const auto result = Upload::upload(
        authority_of(server), test_token, target, "empty.gcode", [&](int pct) { progress_values.push_back(pct); }, [] { return false; });

    CHECK(result == Upload::Result::ReadError);
    CHECK(server.requests().empty());
    CHECK(progress_values.empty());
}

TEST_CASE("A short read between chunks returns a read error without sending another request", "[ElegooCC2Print]")
{
    ScopedTemporaryDir temp("elegoo-cc2-short-read");
    const auto file = write_file(temp.path(), "plate.gcode", make_pattern(static_cast<std::size_t>(one_mib) + 16, 23, 9));
    HttpServer server(accept_chunk);

    std::vector<int> progress_values;
    const auto result = Upload::upload(
        authority_of(server),
        test_token,
        file,
        "plate.gcode",
        [&](int pct) {
            progress_values.push_back(pct);
            boost::filesystem::resize_file(file, one_mib + 4);
        },
        [] { return false; });

    CHECK(result == Upload::Result::ReadError);
    CHECK(server.errors().empty());
    CHECK(server.requests().size() == 1);
    CHECK(progress_values == std::vector<int>{99});
}

TEST_CASE("A connection failure returns a network error without retrying", "[ElegooCC2Print]")
{
    ScopedTemporaryDir temp("elegoo-cc2-net-err");
    const auto file = write_file(temp.path(), "plate.gcode", make_pattern(static_cast<std::size_t>(one_mib) + 5, 19, 3));
    HttpServer server([](const HttpServer::Request&, std::size_t) { return HttpServer::drop_connection(); });

    std::vector<int> progress_values;
    const auto result = Upload::upload(
        authority_of(server), test_token, file, "plate.gcode", [&](int pct) { progress_values.push_back(pct); }, [] { return false; });

    CHECK(result == Upload::Result::NetworkError);
    CHECK(server.errors().empty());
    CHECK(server.requests().size() == 1);
    CHECK(progress_values.empty());
}

TEST_CASE("A throwing fake server script returns 500 and records the error", "[ElegooCC2Print]")
{
    ScopedTemporaryDir temp("elegoo-cc2-script-throw");
    const auto file = write_file(temp.path(), "plate.gcode", "G28\n");
    HttpServer server([](const HttpServer::Request&, std::size_t) -> HttpServer::Response { throw std::runtime_error("script boom"); });

    unsigned http_status = 0;
    Slic3r::Http::put2("http://" + authority_of(server) + "/upload")
        .set_post_body(std::string("G28\n"))
        .on_complete([&](std::string, unsigned status) { http_status = status; })
        .on_error([&](std::string, std::string, unsigned status) { http_status = status; })
        .perform_sync();
    CHECK(http_status == 500);

    const auto result = Upload::upload(authority_of(server), test_token, file, "plate.gcode", {}, {});
    CHECK(result == Upload::Result::Rejected);

    const auto errors = server.errors();
    REQUIRE(errors.size() == 2);
    CHECK(errors[0].find("script boom") != std::string::npos);
    CHECK(errors[1].find("script boom") != std::string::npos);
}

TEST_CASE("The fake server records request read errors other than clean close", "[ElegooCC2Print]")
{
    HttpServer server(accept_chunk);
    const auto port = static_cast<unsigned short>(std::stoul(server.port()));

    {
        boost::asio::io_context ioc;
        boost::asio::ip::tcp::socket clean(ioc);
        clean.connect({boost::asio::ip::make_address("127.0.0.1"), port});
        clean.close();
    }

    {
        boost::asio::io_context ioc;
        boost::asio::ip::tcp::socket bad(ioc);
        bad.connect({boost::asio::ip::make_address("127.0.0.1"), port});
        const std::string oversized = "PUT /upload HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 99999999\r\n\r\n";
        boost::asio::write(bad, boost::asio::buffer(oversized));
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (server.handled_connections() < 2 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

    REQUIRE(server.handled_connections() == 2);
    const auto errors = server.errors();
    REQUIRE(errors.size() == 1);
    const std::string expected_body_limit = http::make_error_code(http::error::body_limit).message();
    CHECK(errors[0].find(expected_body_limit) != std::string::npos);
    CHECK(server.requests().empty());
}

TEST_CASE("Failure logs keep the HTTP status from headers and the exact integer error code", "[ElegooCC2Print]")
{
    LogCapture capture;
    ScopedTemporaryDir temp("elegoo-cc2-log-detail");
    const auto file = write_file(temp.path(), "plate.gcode", "G28\n");

    HttpServer server([](const HttpServer::Request&, std::size_t index) {
        if (index == 0)
            return HttpServer::json_response(http::status::multiple_choices, R"({"error_code":0})");
        return HttpServer::json_response(http::status::ok, R"({"error_code":18446744073709551615})");
    });

    const std::string auth = authority_of(server);
    CHECK(Upload::upload(auth, test_token, file, "plate.gcode", {}, {}) == Upload::Result::Rejected);
    CHECK(Upload::upload(auth, test_token, file, "plate.gcode", {}, {}) == Upload::Result::Rejected);

    const auto lines = split_lines(capture.text());
    CHECK(has_line_with(lines, {auth, "chunk 1/1", "finished: Rejected", "http=300"}));
    CHECK(has_line_with(lines, {auth, "chunk 1/1", "finished: Rejected", "http=200", "error_code=18446744073709551615"}));
}

TEST_CASE("A truncated HTTP response returns a network error and logs its status", "[ElegooCC2Print]")
{
    LogCapture capture;
    ScopedTemporaryDir temp("elegoo-cc2-truncated-resp");
    const auto file = write_file(temp.path(), "plate.gcode", "G28\n");

    HttpServer server([](const HttpServer::Request&, std::size_t) {
        return HttpServer::truncated_response(http::status::service_unavailable, R"({"error_code":)", 64);
    });

    const std::string auth = authority_of(server);
    CHECK(Upload::upload(auth, test_token, file, "plate.gcode", {}, {}) == Upload::Result::NetworkError);
    CHECK(server.errors().empty());
    CHECK(server.requests().size() == 1);

    const auto lines = split_lines(capture.text());
    CHECK(has_line_with(lines, {auth, "chunk 1/1", "finished: NetworkError", "http=503", "curl="}));
}

TEST_CASE("No log line contains the token", "[ElegooCC2Print]")
{
    LogCapture capture;

    ScopedTemporaryDir temp("elegoo-cc2-log");
    const std::string token_name = std::string("plate-") + test_token + ".gcode";
    const auto file              = write_file(temp.path(), token_name, "G28\nG1 X10\n");

    HttpServer server([](const HttpServer::Request&, std::size_t index) {
        if (index == 0)
            return HttpServer::json_response(http::status::ok, R"({"error_code":0})");
        if (index == 1)
            return HttpServer::json_response(http::status::unauthorized, R"({"error_code":401,"echo":"UploadSecretToken42"})");
        if (index == 2)
            return HttpServer::json_response(http::status::ok, R"({"error_code":5,"echo":"UploadSecretToken42"})");
        return HttpServer::drop_connection();
    });

    const std::string auth = authority_of(server);
    CHECK(Upload::upload(auth, test_token, file, token_name, {}, {}) == Upload::Result::Ok);
    CHECK(Upload::upload(auth, test_token, file, token_name, {}, {}) == Upload::Result::Unauthorized);
    CHECK(Upload::upload(auth, test_token, file, token_name, {}, {}) == Upload::Result::Rejected);
    CHECK(Upload::upload(auth, test_token, file, token_name, {}, {}) == Upload::Result::NetworkError);
    CHECK(Upload::upload(auth, test_token, file, token_name, {}, [] { return true; }) == Upload::Result::Cancelled);
    CHECK(Upload::upload(auth, test_token, temp.path() / "missing.gcode", token_name, {}, {}) == Upload::Result::ReadError);

    const auto log   = capture.text();
    const auto lines = split_lines(log);
    CHECK(log.find(test_token) == std::string::npos);
    CHECK(log.find(token_name) == std::string::npos);
    CHECK(has_line_with(lines, {auth, "chunk 1/1", "finished: Ok"}));
    CHECK(has_line_with(lines, {auth, "chunk 1/1", "finished: Unauthorized", "http=401", "error_code=401"}));
    CHECK(has_line_with(lines, {auth, "chunk 1/1", "finished: Rejected", "http=200", "error_code=5"}));
    CHECK(has_line_with(lines, {auth, "chunk 1/1", "finished: NetworkError", "curl="}));
    CHECK(has_line_with(lines, {auth, "chunk 1/1", "finished: Cancelled"}));
    CHECK(has_line_with(lines, {auth, "chunk 0/0", "finished: ReadError"}));
}

namespace {
namespace Start  = Slic3r::ElegooCC2Start;
using CanvasUnit = Slic3r::ElegooCC2PrinterAgent::CanvasUnit;
using CanvasTray = Slic3r::ElegooCC2PrinterAgent::CanvasTray;

// A CANVAS with every tray loaded: tray i holds PLA of colour colours[i]; an empty colour leaves the tray empty.
std::vector<CanvasUnit> canvas_with(const std::vector<std::string>& colours)
{
    CanvasUnit unit{};
    for (std::size_t i = 0; i < colours.size() && i < unit.size(); ++i)
        if (!colours[i].empty())
            unit[i] = CanvasTray{1, "ELEGOO", "PLA+", "PLA", colours[i], 230};
    return {unit};
}

nlohmann::json color_map(std::initializer_list<int> ts)
{
    auto map = nlohmann::json::array();
    for (const int t : ts)
        map.push_back({{"t", t}, {"color", "#09C299"}, {"name", "PLA"}});
    return map;
}

nlohmann::json mapping_info(std::initializer_list<std::pair<int, std::string>> entries)
{
    auto info = nlohmann::json::array();
    for (const auto& [tray, colour] : entries)
        info.push_back({{"ams", tray}, {"targetColor", colour}, {"filamentType", "PLA"}});
    return info;
}
} // namespace

TEST_CASE("A cool plate prints on side B and every other plate on side A", "[ElegooCC2Print]")
{
    for (const char* cool : {"cool_plate", "textured_cool_plate", "supertack_plate"}) {
        CAPTURE(cool);
        CHECK(Start::plate_side(cool) == "B");
    }
    for (const char* other : {"eng_plate", "hot_plate", "textured_plate", "unknown", ""}) {
        CAPTURE(other);
        CHECK(Start::plate_side(other) == "A");
    }
}

TEST_CASE("Leveling maps to printer_check and never forces", "[ElegooCC2Print]")
{
    const bool leveling  = GENERATE(true, false);
    const bool timelapse = GENERATE(true, false);
    CAPTURE(leveling, timelapse);
    Slic3r::PrintParams params;
    params.task_bed_leveling     = leveling;
    params.task_record_timelapse = timelapse;
    params.task_bed_type         = "cool_plate";

    const auto start = Start::start_params("Cube plate.gcode", params, {}, false);
    CHECK(start.at("filename") == "Cube plate.gcode");
    CHECK(start.at("storage_media") == "local");
    const auto& config = start.at("config");
    CHECK(config.at("printer_check") == leveling);
    CHECK(config.at("bedlevel_force") == false);
    CHECK(config.at("delay_video") == timelapse);
    CHECK(config.at("print_layout") == "B");
    // Only the retry after a missing mesh (1026) forces the leveling.
    CHECK(Start::start_params("Cube plate.gcode", params, {}, true).at("config").at("bedlevel_force") == true);
}

TEST_CASE("Without CANVAS the start carries an empty slot map", "[ElegooCC2Print]")
{
    Start::SlotPlan plan{true, {{0, 0}}};
    REQUIRE(Start::plan_slots(color_map({0}), std::nullopt, false, std::nullopt, plan) == Start::MapError::None);
    CHECK_FALSE(plan.use_canvas);
    CHECK(plan.t_to_tray.empty());

    const auto slot_map = Start::start_params("a.gcode", Slic3r::PrintParams{}, plan, false).at("config").at("slot_map");
    CHECK(slot_map.is_array());
    CHECK(slot_map.empty());
}

TEST_CASE("Each filament of the file goes to its mapped slot", "[ElegooCC2Print]")
{
    Start::SlotPlan plan;
    REQUIRE(Start::plan_slots(color_map({3, 0, 2}), canvas_with({"#FF0000", "#00FF00", "#0000FF", "#FFFFFF"}), true,
                              std::vector<int>{1, -1, 3, 0}, plan) == Start::MapError::None);
    CHECK(plan.use_canvas);
    CHECK(plan.t_to_tray == std::vector<std::pair<int, int>>{{3, 0}, {0, 1}, {2, 3}});

    const auto slot_map = Start::start_params("a.gcode", Slic3r::PrintParams{}, plan, false).at("config").at("slot_map");
    CHECK(slot_map == nlohmann::json::parse(R"([{"canvas_id":0,"t":3,"tray_id":0},{"canvas_id":0,"t":0,"tray_id":1},
                                                {"canvas_id":0,"t":2,"tray_id":3}])"));
}

TEST_CASE("A mapping to an empty slot or a missing filament asks for a new mapping", "[ElegooCC2Print]")
{
    const auto canvas = canvas_with({"#FF0000", "", "#0000FF", "#FFFFFF"});
    struct Case
    {
        const char* what;
        std::optional<std::vector<CanvasUnit>> canvas;
        bool use_ams;
        std::optional<std::vector<int>> mapping;
    };
    const Case cases[] = {
        {"empty slot", canvas, true, std::vector<int>{1}},
        {"filament not mapped", canvas, true, std::vector<int>{-1}},
        {"filament beyond the mapping", canvas, true, std::vector<int>{}},
        {"tray out of range", canvas, true, std::vector<int>{4}},
        {"no mapping", canvas, true, std::nullopt},
        {"CANVAS present but not used", canvas, false, std::vector<int>{0}},
        {"no CANVAS but the dialog used it", std::nullopt, true, std::vector<int>{0}},
    };
    for (const auto& c : cases) {
        CAPTURE(c.what);
        Start::SlotPlan plan;
        CHECK(Start::plan_slots(color_map({0}), c.canvas, c.use_ams, c.mapping, plan) == Start::MapError::NeedsRemap);
        CHECK(plan.t_to_tray.empty());
    }
    Start::SlotPlan plan;
    CHECK(Start::plan_slots(color_map({0, 1}), canvas, true, std::vector<int>{0}, plan) == Start::MapError::NeedsRemap);
}

TEST_CASE("A filament list that is empty, negative or repeated is a bad file", "[ElegooCC2Print]")
{
    const std::string bad = GENERATE(as<std::string>{}, "[]", "{}", "null", R"([{"t":-1}])", R"([{"t":0},{"t":0}])", R"([{"color":"#000000"}])",
                                     R"([{"t":"0"}])", R"([{"t":1.5}])", R"([5])");
    CAPTURE(bad);
    Start::SlotPlan plan;
    CHECK(Start::plan_slots(nlohmann::json::parse(bad), canvas_with({"#FF0000"}), true, std::vector<int>{0, 0}, plan) ==
          Start::MapError::BadFile);
    CHECK_FALSE(Start::file_filaments(nlohmann::json::parse(bad)));
}

TEST_CASE("The filaments of a file are its color_map indices in order", "[ElegooCC2Print]")
{
    CHECK(Start::file_filaments(color_map({3, 0, 2})) == std::vector<int>{3, 0, 2});
}

TEST_CASE("Slots compare by type and colour where the file uses them", "[ElegooCC2Print]")
{
    const Start::SlotPlan plan{true, {{0, 0}, {1, 2}}};
    const auto at_dialog = canvas_with({"#ff0000", "#00FF00", "#0000FF", "#FFFFFF"});

    CHECK(Start::slots_unchanged(plan, at_dialog, canvas_with({"#FF0000", "#00FF00", "#0000ff", "#FFFFFF"})));
    // A slot the file does not use may change.
    CHECK(Start::slots_unchanged(plan, at_dialog, canvas_with({"#FF0000", "#123456", "#0000FF", ""})));

    CHECK_FALSE(Start::slots_unchanged(plan, at_dialog, canvas_with({"#FF0000", "#00FF00", "#0000FE", "#FFFFFF"})));
    auto retyped          = at_dialog;
    retyped[0][2].type    = "PETG";
    CHECK_FALSE(Start::slots_unchanged(plan, at_dialog, retyped));
    CHECK_FALSE(Start::slots_unchanged(plan, at_dialog, canvas_with({"#FF0000", "#00FF00", "", "#FFFFFF"})));
    CHECK_FALSE(Start::slots_unchanged(plan, at_dialog, {}));
    // A transparent placeholder is not black, and a tray outside the CANVAS is never unchanged.
    auto placeholder        = at_dialog;
    placeholder[0][0].color = "00000000";
    CHECK_FALSE(Start::slots_unchanged(Start::SlotPlan{true, {{0, 0}}}, canvas_with({"#000000"}), placeholder));
    CHECK_FALSE(Start::slots_unchanged(Start::SlotPlan{true, {{0, 4}}}, at_dialog, at_dialog));
    CHECK_FALSE(Start::slots_unchanged(Start::SlotPlan{true, {{0, -1}}}, at_dialog, at_dialog));
    // An unknown type proves nothing, even when it is unknown on both sides.
    auto untyped          = at_dialog;
    untyped[0][0].type    = "";
    CHECK_FALSE(Start::slots_unchanged(plan, untyped, untyped));
}

TEST_CASE("Only a first connected module with CANVAS id 0 is the CANVAS a start names", "[ElegooCC2Print]")
{
    const auto unit = [](const nlohmann::json& id, int connected) {
        return nlohmann::json{{"canvas_id", id}, {"connected", connected}, {"tray_list", nlohmann::json::array()}};
    };
    const auto answer = [](nlohmann::json list) { return nlohmann::json{{"error_code", 0}, {"canvas_info", {{"canvas_list", list}}}}; };

    CHECK(Start::connected_canvas_is_zero(answer({unit(0, 1)})));
    CHECK(Start::connected_canvas_is_zero(answer({unit(1, 0), unit(0, 1)})));
    CHECK_FALSE(Start::connected_canvas_is_zero(answer({unit(0, 0), unit(1, 1)})));
    CHECK_FALSE(Start::connected_canvas_is_zero(answer({unit(1, 1), unit(0, 1)})));
    CHECK_FALSE(Start::connected_canvas_is_zero(answer({unit("0", 1)})));
    CHECK_FALSE(Start::connected_canvas_is_zero(answer(nlohmann::json::array())));
    CHECK_FALSE(Start::connected_canvas_is_zero(nlohmann::json::object()));
}

TEST_CASE("The dialog's mapping info must name the colours of the snapshot it mapped from", "[ElegooCC2Print]")
{
    const Start::SlotPlan plan{true, {{0, 0}, {2, 3}}};
    const auto snapshot = canvas_with({"#FF0000", "", "", "#0a0b0c"});
    const auto info     = mapping_info({{0, "FF0000FF"}, {-1, ""}, {3, "#0A0B0C"}}).dump();

    CHECK(Start::mapped_from(plan, info, snapshot));
    CHECK(Start::mapped_from(Start::SlotPlan{}, "", {}));

    CHECK_FALSE(Start::mapped_from(plan, mapping_info({{0, "FF0000FF"}, {-1, ""}, {3, "0A0B0DFF"}}).dump(), snapshot));
    CHECK_FALSE(Start::mapped_from(plan, mapping_info({{0, "FF0000FF"}, {-1, ""}, {2, "0A0B0CFF"}}).dump(), snapshot));
    CHECK_FALSE(Start::mapped_from(plan, mapping_info({{0, "FF0000FF"}}).dump(), snapshot));
    CHECK_FALSE(Start::mapped_from(plan, "not json", snapshot));
    CHECK_FALSE(Start::mapped_from(plan, info, {}));
    CHECK_FALSE(Start::mapped_from(plan, info, canvas_with({"#FF0000", "", "", ""})));
    // The dialog's colour carries alpha: a transparent placeholder is not the black PLA in the tray.
    CHECK_FALSE(Start::mapped_from(Start::SlotPlan{true, {{0, 0}}}, mapping_info({{0, "00000000"}}).dump(), canvas_with({"#000000"})));
    CHECK(Start::mapped_from(Start::SlotPlan{true, {{0, 0}}}, mapping_info({{0, "000000FF"}}).dump(), canvas_with({"#000000"})));
    CHECK_FALSE(Start::mapped_from(Start::SlotPlan{true, {{0, 4}}}, mapping_info({{4, "000000FF"}}).dump(), canvas_with({"#000000"})));
}
