#pragma once

#include "libslic3r/Utils.hpp"

#include <boost/log/core/core.hpp>
#include <boost/log/sinks/sync_frontend.hpp>
#include <boost/log/sinks/text_ostream_backend.hpp>
#include <boost/smart_ptr/make_shared_object.hpp>
#include <boost/smart_ptr/shared_ptr.hpp>

#include <cstddef>
#include <sstream>
#include <string>

namespace log_test {

// Collects every log line written while it lives, trace included, so a line of any severity is seen.
class LogCapture
{
public:
    LogCapture()
    {
        m_sink->locked_backend()->add_stream(m_stream);
        boost::log::core::get()->add_sink(m_sink);
        Slic3r::set_logging_level(5);
    }
    ~LogCapture()
    {
        Slic3r::set_logging_level(m_previous_level);
        boost::log::core::get()->remove_sink(m_sink);
    }
    LogCapture(const LogCapture&)            = delete;
    LogCapture& operator=(const LogCapture&) = delete;

    // Read under the sink's lock, so a line another thread writes meanwhile is either whole or absent.
    std::string text() const
    {
        auto backend = m_sink->locked_backend();
        backend->flush();
        return m_stream->str();
    }

    std::size_t count(const std::string& part) const
    {
        const std::string all = text();
        std::size_t n         = 0;
        for (auto pos = all.find(part); pos != std::string::npos; pos = all.find(part, pos + part.size()))
            ++n;
        return n;
    }

private:
    using Sink = boost::log::sinks::synchronous_sink<boost::log::sinks::text_ostream_backend>;

    const unsigned m_previous_level                = Slic3r::get_logging_level();
    boost::shared_ptr<std::ostringstream> m_stream = boost::make_shared<std::ostringstream>();
    boost::shared_ptr<Sink> m_sink                 = boost::make_shared<Sink>();
};

} // namespace log_test
