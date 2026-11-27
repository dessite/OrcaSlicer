#pragma once

#include <boost/filesystem/path.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r::ElegooCC2Upload {

struct Chunk
{
    std::uint64_t start;
    std::uint64_t end;
}; // end inclusive

std::vector<Chunk> chunks(std::uint64_t size);
std::string content_range(const Chunk& c, std::uint64_t total);
std::string file_name_header(const std::string& name_utf8);
std::optional<std::string> md5_lower(const boost::filesystem::path& file);

enum class Result {
    Ok,           // Every chunk was accepted with HTTP 200 and integer error_code 0.
    Unauthorized, // A chunk answered HTTP 401; upload stopped without retrying.
    Rejected,     // A chunk got another HTTP status, malformed JSON or error_code != 0.
    NetworkError, // A chunk got no HTTP answer (connection failure, reset or timeout).
    Cancelled,    // cancelled() returned true before sending a chunk.
    ReadError,    // The file is empty, unreadable, failed MD5 or returned a short chunk read.
};

// Blocking chunked upload via Http::put2 to http://<authority>/upload with the token only in X-Token;
// no chunk retry. The caller must pass an already validated host[:port] authority (I5). Both progress
// and cancelled may be empty. Cancellation is checked only before each chunk, so a cancel during an
// active PUT waits up to one chunk's Http timeout (180 s).
Result upload(const std::string& authority,
              const std::string& token,
              const boost::filesystem::path& file,
              const std::string& name_utf8,
              const std::function<void(int percent)>& progress,
              const std::function<bool()>& cancelled);

} // namespace Slic3r::ElegooCC2Upload
