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

enum class Result { Ok, Unauthorized, Rejected, NetworkError, Cancelled, ReadError };

// Sends the file chunk by chunk with Http::put2; token only in the X-Token header;
// success per chunk = HTTP 200 and error_code 0; no chunk retry.
Result upload(const std::string& authority,
              const std::string& token,
              const boost::filesystem::path& file,
              const std::string& name_utf8,
              const std::function<void(int percent)>& progress,
              const std::function<bool()>& cancelled);

} // namespace Slic3r::ElegooCC2Upload
