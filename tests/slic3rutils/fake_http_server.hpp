#pragma once

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/read.hpp>
#include <boost/beast/http/string_body.hpp>
#include <boost/beast/http/write.hpp>

#include <cstddef>
#include <functional>
#include <mutex>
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

private:
    void accept()
    {
        m_socket  = tcp::socket(m_context);
        m_request = {};
        m_buffer.consume(m_buffer.size());
        m_acceptor.async_accept(m_socket, [this](boost::beast::error_code ec) {
            if (ec)
                return;
            boost::beast::http::async_read(m_socket, m_buffer, m_request, [this](boost::beast::error_code read_error, std::size_t) {
                if (read_error)
                    return accept();
                std::size_t index;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    index = m_requests.size();
                    m_requests.push_back(m_request);
                }
                m_response = m_script(m_request, index);
                m_response.keep_alive(false);
                m_response.prepare_payload();
                boost::beast::http::async_write(m_socket, m_response, [this](boost::beast::error_code, std::size_t) { accept(); });
            });
        });
    }

    Script m_script;
    boost::asio::io_context m_context;
    tcp::acceptor m_acceptor{m_context, {boost::asio::ip::make_address("127.0.0.1"), 0}};
    const unsigned short m_port = m_acceptor.local_endpoint().port();
    tcp::socket m_socket{m_context};
    boost::beast::flat_buffer m_buffer;
    Request m_request;
    Response m_response;
    mutable std::mutex m_mutex;
    std::vector<Request> m_requests;
    std::thread m_thread;
};
} // namespace http_test
