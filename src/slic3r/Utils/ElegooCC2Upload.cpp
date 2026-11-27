#include "ElegooCC2Upload.hpp"

#include "Http.hpp"

#include <boost/filesystem/fstream.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <boost/system/error_code.hpp>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <ios>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::ElegooCC2Upload {

namespace {

constexpr std::uint64_t chunk_bytes    = 1048576ULL;
constexpr std::size_t md5_buffer_bytes = 64 * 1024;
constexpr long connect_timeout_seconds = 30;
constexpr long request_timeout_seconds = 180;

struct ChunkOutcome
{
    Result result        = Result::NetworkError;
    unsigned http_status = 0;
    std::string error_code;
    std::string curl_error;
};

struct ParsedErrorCode
{
    bool is_zero = false;
    std::string text;
};

const char* result_name(Result result)
{
    switch (result) {
    case Result::Ok: return "Ok";
    case Result::Unauthorized: return "Unauthorized";
    case Result::Rejected: return "Rejected";
    case Result::NetworkError: return "NetworkError";
    case Result::Cancelled: return "Cancelled";
    case Result::ReadError: return "ReadError";
    }
    return "Unknown";
}

std::optional<ParsedErrorCode> parse_error_code(const std::string& body)
{
    const nlohmann::json doc = nlohmann::json::parse(body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
        return std::nullopt;
    const auto it = doc.find("error_code");
    if (it == doc.end() || !it->is_number_integer())
        return std::nullopt;
    return ParsedErrorCode{it->get<std::int64_t>() == 0, it->dump()};
}

unsigned last_header_status(const std::string& headers)
{
    unsigned status = 0;
    std::istringstream stream(headers);
    std::string line;
    while (std::getline(stream, line)) {
        if (line.rfind("HTTP/", 0) != 0)
            continue;
        const std::size_t space = line.find(' ');
        if (space == std::string::npos || space + 4 > line.size())
            continue;
        const char a = line[space + 1];
        const char b = line[space + 2];
        const char c = line[space + 3];
        if (a >= '1' && a <= '5' && b >= '0' && b <= '9' && c >= '0' && c <= '9' &&
            (space + 4 == line.size() || line[space + 4] == ' ' || line[space + 4] == '\r'))
            status = static_cast<unsigned>((a - '0') * 100 + (b - '0') * 10 + (c - '0'));
    }
    return status;
}

bool read_chunk(const boost::filesystem::path& file, const Chunk& chunk, std::string& out)
{
    const auto length = static_cast<std::size_t>(chunk.end - chunk.start + 1);
    boost::filesystem::ifstream stream(file, std::ios::binary);
    if (!stream.is_open())
        return false;
    stream.seekg(static_cast<std::streamoff>(chunk.start), std::ios::beg);
    if (!stream)
        return false;

    out.resize(length);
    stream.read(out.data(), static_cast<std::streamsize>(length));
    return !stream.bad() && static_cast<std::size_t>(stream.gcount()) == length;
}

ChunkOutcome upload_chunk(const std::string& url,
                          const std::string& token,
                          const std::string& encoded_name,
                          const std::string& md5,
                          const Chunk& chunk,
                          std::uint64_t total,
                          const std::string& payload)
{
    bool completed       = false;
    bool error_called    = false;
    unsigned http_status = 0;
    std::string received_headers;
    std::string response_body;
    std::string curl_error;

    Http::put2(url)
        .timeout_connect(connect_timeout_seconds)
        .timeout_max(request_timeout_seconds)
        .header("Accept", "application/json")
        .header("Content-Type", "application/octet-stream")
        .header("Content-Range", content_range(chunk, total))
        .header("X-File-Name", encoded_name)
        .header("X-File-MD5", md5)
        .header("X-Token", token)
        .set_post_body(payload)
        .on_header_callback([&](std::string headers) { received_headers = std::move(headers); })
        .on_complete([&](std::string body, unsigned status) {
            completed     = true;
            http_status   = status;
            response_body = std::move(body);
        })
        .on_error([&](std::string body, std::string error, unsigned status) {
            error_called  = true;
            http_status   = status;
            response_body = std::move(body);
            curl_error    = std::move(error);
        })
        .perform_sync();

    ChunkOutcome outcome;
    outcome.http_status = http_status;
    outcome.curl_error  = std::move(curl_error);
    if (error_called && http_status == 0) {
        outcome.result = Result::NetworkError;
        return outcome;
    }
    if (http_status == 0 && !received_headers.empty()) {
        http_status         = last_header_status(received_headers);
        outcome.http_status = http_status;
    }
    const auto parsed_code = parse_error_code(response_body);
    if (parsed_code)
        outcome.error_code = parsed_code->text;
    if (http_status == 401) {
        outcome.result = Result::Unauthorized;
        return outcome;
    }
    if (completed && http_status == 200 && parsed_code && parsed_code->is_zero) {
        outcome.result = Result::Ok;
        return outcome;
    }
    outcome.result = (completed || error_called || !received_headers.empty()) ? Result::Rejected : Result::NetworkError;
    return outcome;
}

Result log_outcome(const std::string& authority, std::size_t chunk_index, std::size_t chunk_count, const ChunkOutcome& outcome)
{
    std::ostringstream line;
    line << "ElegooCC2Upload: upload to " << authority << " chunk " << chunk_index << "/" << chunk_count
         << " finished: " << result_name(outcome.result);
    if (outcome.result != Result::Ok && outcome.result != Result::Cancelled) {
        if (outcome.http_status != 0)
            line << " http=" << outcome.http_status;
        if (!outcome.error_code.empty())
            line << " error_code=" << outcome.error_code;
        if (!outcome.curl_error.empty()) {
            std::string flat = outcome.curl_error;
            for (char& ch : flat)
                if (ch == '\r' || ch == '\n')
                    ch = ' ';
            line << " curl=\"" << flat << '"';
        }
        BOOST_LOG_TRIVIAL(warning) << line.str();
    } else {
        BOOST_LOG_TRIVIAL(info) << line.str();
    }
    return outcome.result;
}

} // namespace

std::vector<Chunk> chunks(std::uint64_t size)
{
    std::vector<Chunk> out;
    for (std::uint64_t start = 0; start < size;) {
        const std::uint64_t len = std::min<std::uint64_t>(chunk_bytes, size - start);
        out.push_back(Chunk{start, start + len - 1});
        start += len;
    }
    return out;
}

std::string content_range(const Chunk& c, std::uint64_t total)
{
    return "bytes " + std::to_string(c.start) + "-" + std::to_string(c.end) + "/" + std::to_string(total);
}

std::string file_name_header(const std::string& name_utf8) { return Http::url_encode(name_utf8); }

std::optional<std::string> md5_lower(const boost::filesystem::path& file)
{
    boost::system::error_code ec;
    if (!boost::filesystem::is_regular_file(file, ec) || ec)
        return std::nullopt;

    boost::filesystem::ifstream stream(file, std::ios::binary);
    if (!stream.is_open())
        return std::nullopt;

    using EvpCtxPtr = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    EvpCtxPtr ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_md5(), nullptr) != 1)
        return std::nullopt;

    std::vector<char> buffer(md5_buffer_bytes);
    while (stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || stream.gcount() > 0) {
        const auto count = static_cast<std::size_t>(stream.gcount());
        if (count > 0 && EVP_DigestUpdate(ctx.get(), buffer.data(), count) != 1)
            return std::nullopt;
        if (stream.eof())
            break;
    }
    if (stream.bad() || !stream.eof())
        return std::nullopt;

    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &digest_len) != 1 || digest_len != 16)
        return std::nullopt;

    constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest_len * 2);
    for (unsigned int i = 0; i < digest_len; ++i) {
        out.push_back(hex[(digest[i] >> 4) & 0x0FU]);
        out.push_back(hex[digest[i] & 0x0FU]);
    }
    return out;
}

Result upload(const std::string& authority,
              const std::string& token,
              const boost::filesystem::path& file,
              const std::string& name_utf8,
              const std::function<void(int percent)>& progress,
              const std::function<bool()>& cancelled)
{
    boost::system::error_code ec;
    const std::uint64_t total = boost::filesystem::file_size(file, ec);
    if (ec || total == 0)
        return log_outcome(authority, 0, 0, {Result::ReadError, 0, {}, {}});

    const auto md5 = md5_lower(file);
    if (!md5)
        return log_outcome(authority, 0, 0, {Result::ReadError, 0, {}, {}});

    const auto plan                = chunks(total);
    const std::string url          = "http://" + authority + "/upload";
    const std::string encoded_name = file_name_header(name_utf8);
    std::string payload;

    for (std::size_t i = 0; i < plan.size(); ++i) {
        const std::size_t chunk_no = i + 1;
        if (cancelled && cancelled())
            return log_outcome(authority, chunk_no, plan.size(), {Result::Cancelled, 0, {}, {}});
        if (!read_chunk(file, plan[i], payload))
            return log_outcome(authority, chunk_no, plan.size(), {Result::ReadError, 0, {}, {}});

        const ChunkOutcome outcome = upload_chunk(url, token, encoded_name, *md5, plan[i], total, payload);
        if (outcome.result != Result::Ok)
            return log_outcome(authority, chunk_no, plan.size(), outcome);

        if (progress) {
            const std::uint64_t acknowledged = plan[i].end + 1;
            progress(static_cast<int>((acknowledged * 100ULL) / total));
        }
    }

    return log_outcome(authority, plan.size(), plan.size(), {Result::Ok, 200, "0", {}});
}

} // namespace Slic3r::ElegooCC2Upload
