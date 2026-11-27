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
#include <string>
#include <utility>
#include <vector>

namespace Slic3r::ElegooCC2Upload {

namespace {

constexpr std::uint64_t chunk_bytes      = 1048576ULL;
constexpr std::size_t md5_buffer_bytes   = 64 * 1024;
constexpr std::size_t max_response_bytes = 64 * 1024;
constexpr long connect_timeout_seconds   = 30;
constexpr long request_timeout_seconds   = 180;

// RFC 3986 section 2.3 unreserved characters; kept verbatim in X-File-Name.
bool is_unreserved(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
}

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

bool has_zero_error_code(const std::string& body)
{
    const nlohmann::json doc = nlohmann::json::parse(body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
        return false;
    const auto it = doc.find("error_code");
    if (it == doc.end() || !it->is_number_integer())
        return false;
    return it->is_number_unsigned() ? it->get<std::uint64_t>() == 0 : it->get<std::int64_t>() == 0;
}

bool read_chunk(const boost::filesystem::path& file, const Chunk& chunk, std::string& out)
{
    if (chunk.end < chunk.start)
        return false;
    const std::uint64_t length_u64 = chunk.end - chunk.start + 1;
    if (length_u64 > chunk_bytes)
        return false;

    const auto length = static_cast<std::size_t>(length_u64);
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

Result upload_chunk(const std::string& url,
                    const std::string& token,
                    const std::string& encoded_name,
                    const std::string& md5,
                    const Chunk& chunk,
                    std::uint64_t total,
                    const std::string& payload)
{
    bool completed       = false;
    bool error_called    = false;
    bool headers_seen    = false;
    unsigned http_status = 0;
    std::string response_body;

    Http::put2(url)
        .timeout_connect(connect_timeout_seconds)
        .timeout_max(request_timeout_seconds)
        .size_limit(max_response_bytes)
        .header("Accept", "application/json")
        .header("Content-Type", "application/octet-stream")
        .header("Content-Range", content_range(chunk, total))
        .header("X-File-Name", encoded_name)
        .header("X-File-MD5", md5)
        .header("X-Token", token)
        .set_post_body(payload)
        .on_header_callback([&](std::string) { headers_seen = true; })
        .on_complete([&](std::string body, unsigned status) {
            completed     = true;
            http_status   = status;
            response_body = std::move(body);
        })
        .on_error([&](std::string body, std::string, unsigned status) {
            error_called  = true;
            http_status   = status;
            response_body = std::move(body);
        })
        .perform_sync();

    if (error_called && http_status == 0)
        return Result::NetworkError;
    if (http_status == 401)
        return Result::Unauthorized;
    if (completed && http_status == 200 && has_zero_error_code(response_body))
        return Result::Ok;
    if (completed || error_called || headers_seen)
        return Result::Rejected;
    return Result::NetworkError;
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

std::string file_name_header(const std::string& name_utf8)
{
    constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(name_utf8.size());
    for (const char ch : name_utf8) {
        const auto byte = static_cast<unsigned char>(ch);
        if (is_unreserved(byte)) {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(hex[(byte >> 4) & 0x0FU]);
            out.push_back(hex[byte & 0x0FU]);
        }
    }
    return out;
}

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
    auto finish = [&](Result result) {
        if (result == Result::Ok || result == Result::Cancelled)
            BOOST_LOG_TRIVIAL(info) << "ElegooCC2Upload: upload to " << authority << " (" << name_utf8
                                    << ") finished: " << result_name(result);
        else
            BOOST_LOG_TRIVIAL(warning) << "ElegooCC2Upload: upload to " << authority << " (" << name_utf8
                                       << ") failed: " << result_name(result);
        return result;
    };

    boost::system::error_code ec;
    if (!boost::filesystem::is_regular_file(file, ec) || ec)
        return finish(Result::ReadError);
    const std::uint64_t total = boost::filesystem::file_size(file, ec);
    if (ec || total == 0)
        return finish(Result::ReadError);

    const auto md5 = md5_lower(file);
    if (!md5)
        return finish(Result::ReadError);

    const auto plan = chunks(total);
    if (plan.empty())
        return finish(Result::ReadError);

    const std::string url          = "http://" + authority + "/upload";
    const std::string encoded_name = file_name_header(name_utf8);
    std::string payload;

    for (const Chunk& chunk : plan) {
        if (cancelled && cancelled())
            return finish(Result::Cancelled);
        if (!read_chunk(file, chunk, payload))
            return finish(Result::ReadError);

        const Result chunk_result = upload_chunk(url, token, encoded_name, *md5, chunk, total, payload);
        if (chunk_result != Result::Ok)
            return finish(chunk_result);

        if (progress) {
            const std::uint64_t acknowledged = chunk.end + 1;
            progress(static_cast<int>((acknowledged * 100ULL) / total));
        }
    }

    return finish(Result::Ok);
}

} // namespace Slic3r::ElegooCC2Upload
