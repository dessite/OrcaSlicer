#pragma once

#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http/error.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/parser.hpp>
#include <boost/beast/http/read.hpp>
#include <boost/beast/http/status.hpp>
#include <boost/beast/http/string_body.hpp>
#include <boost/beast/http/write.hpp>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace http_test {
class FakeHttpServer
{
    using tcp = boost::asio::ip::tcp;

public:
    using Request  = boost::beast::http::request<boost::beast::http::string_body>;
    using Response = boost::beast::http::response<boost::beast::http::string_body>;
    using Script   = std::function<Response(const Request&, std::size_t)>;

    // Explicit limit above 1 MiB so chunked PUT uploads do not hit Beast's default cap.
    static constexpr std::uint64_t default_body_limit = 4ULL * 1024ULL * 1024ULL;

    static Response json_response(boost::beast::http::status status, std::string body)
    {
        Response response{status, 11};
        response.set(boost::beast::http::field::content_type, "application/json");
        response.body() = std::move(body);
        return response;
    }

    // Returning this from a Script closes the connection without sending an HTTP response.
    static Response drop_connection() { return Response{boost::beast::http::status::unknown, 11}; }

    // Returning this from a Script sends headers declaring declared_length bytes, writes body, and closes the connection.
    static Response truncated_response(boost::beast::http::status status, std::string body, std::size_t declared_length)
    {
        Response response{status, 11};
        response.set(boost::beast::http::field::content_type, "application/json");
        response.content_length(declared_length);
        response.body() = std::move(body);
        return response;
    }

    explicit FakeHttpServer(Script script)
        : m_script(std::move(script)), m_thread([this] {
            accept();
            m_context.run();
        })
    {}

    ~FakeHttpServer()
    {
        // All socket operations are asynchronous, including reads of partial requests.
        m_context.stop();
        m_thread.join();
    }

    std::string port() const { return std::to_string(m_port); }

    std::vector<Request> requests() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_requests;
    }

    std::vector<std::string> errors() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_errors;
    }

    std::size_t handled_connections() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_handled;
    }

private:
    void record_error(std::string message)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_errors.push_back(std::move(message));
    }

    void finish_response()
    {
        boost::beast::error_code ignored;
        m_socket.shutdown(tcp::socket::shutdown_send, ignored);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_handled;
        }
        accept();
    }

    void accept()
    {
        m_socket = tcp::socket(m_context);
        m_parser.emplace();
        m_parser->body_limit(default_body_limit);
        m_buffer.consume(m_buffer.size());
        m_acceptor.async_accept(m_socket, [this](boost::beast::error_code ec) {
            if (ec)
                return;
            boost::beast::http::async_read(m_socket, m_buffer, *m_parser, [this](boost::beast::error_code read_error, std::size_t) {
                if (read_error) {
                    if (read_error == boost::asio::error::operation_aborted)
                        return;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (read_error != boost::beast::http::error::end_of_stream)
                            m_errors.push_back("Read error: " + read_error.message());
                        ++m_handled;
                    }
                    return accept();
                }
                Request request = m_parser->release();
                std::size_t index;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    index = m_requests.size();
                    m_requests.push_back(request);
                }
                try {
                    m_response = m_script(request, index);
                } catch (const std::exception& e) {
                    record_error(e.what());
                    m_response = Response{boost::beast::http::status::internal_server_error, 11};
                } catch (...) {
                    record_error("Unknown exception in FakeHttpServer script");
                    m_response = Response{boost::beast::http::status::internal_server_error, 11};
                }
                if (m_response.result() == boost::beast::http::status::unknown) {
                    boost::beast::error_code ignored;
                    m_socket.close(ignored);
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        ++m_handled;
                    }
                    return accept();
                }
                m_response.keep_alive(false);
                if (m_response.has_content_length()) {
                    std::ostringstream raw;
                    raw << "HTTP/" << (m_response.version() / 10) << '.' << (m_response.version() % 10) << ' ' << m_response.result_int()
                        << ' ' << m_response.reason() << "\r\n";
                    for (const auto& field : m_response)
                        raw << field.name_string() << ": " << field.value() << "\r\n";
                    raw << "\r\n" << m_response.body();
                    m_raw_response = raw.str();
                    boost::asio::async_write(m_socket, boost::asio::buffer(m_raw_response),
                                             [this](boost::beast::error_code, std::size_t) { finish_response(); });
                    return;
                }
                m_response.prepare_payload();
                boost::beast::http::async_write(m_socket, m_response, [this](boost::beast::error_code, std::size_t) { finish_response(); });
            });
        });
    }

    Script m_script;
    boost::asio::io_context m_context;
    tcp::acceptor m_acceptor{m_context, {boost::asio::ip::make_address("127.0.0.1"), 0}};
    const unsigned short m_port = m_acceptor.local_endpoint().port();
    tcp::socket m_socket{m_context};
    boost::beast::flat_buffer m_buffer;
    std::optional<boost::beast::http::request_parser<boost::beast::http::string_body>> m_parser;
    Response m_response;
    std::string m_raw_response;
    mutable std::mutex m_mutex;
    std::vector<Request> m_requests;
    std::vector<std::string> m_errors;
    std::size_t m_handled = 0;
    std::thread m_thread;
};
} // namespace http_test
