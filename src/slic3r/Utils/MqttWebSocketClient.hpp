#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r::Mqtt {

// Callers supply MQTT topic names, filters and UTF-8 strings. Fields that exceed
// their wire length throw std::length_error. Invalid identifiers throw std::invalid_argument.
std::vector<std::uint8_t> encode_connect(const std::string& client_id,
                                         const std::string& user,
                                         const std::string& password,
                                         std::uint16_t keepalive_s);
std::vector<std::uint8_t> encode_subscribe(std::uint16_t packet_id, const std::vector<std::string>& topics);
std::vector<std::uint8_t> encode_publish(const std::string& topic, const std::string& payload);
std::vector<std::uint8_t> encode_puback(std::uint16_t packet_id);
std::vector<std::uint8_t> encode_pingreq();
std::vector<std::uint8_t> encode_disconnect();

struct Packet
{
    std::uint8_t type  = 0;
    std::uint8_t flags = 0;
    std::vector<std::uint8_t> body;
};

class PacketDecoder
{
public:
    void feed(const std::uint8_t* data, std::size_t size);
    std::optional<Packet> next();
    bool failed() const { return m_failed; }

private:
    void read_header();

    std::deque<std::uint8_t> m_buffer;
    std::size_t m_header_size = 0;
    std::size_t m_body_size   = 0;
    bool m_failed             = false;
};

struct Publish
{
    std::string topic;
    std::string payload;
    std::optional<std::uint16_t> packet_id;
};

std::optional<Publish> parse_publish(const Packet& p);

// The connect timeout for the next resolved address: an equal share of the time left, rounded up to whole milliseconds,
// so the last address gets all of it and time an earlier one did not use carries over. nullopt once the time is up.
std::optional<std::chrono::milliseconds> connect_attempt_timeout(std::chrono::steady_clock::duration time_left, std::size_t endpoints_left);

} // namespace Slic3r::Mqtt

namespace Slic3r {

// One MQTT session. Its absolute deadline covers the synchronous operations through close() or entry to run().
class MqttWebSocketClient
{
public:
    enum class Status { Ok, Timeout, ConnectFailed, HandshakeFailed, ConnackRejected, SubscribeRejected, ProtocolError, Closed };

    explicit MqttWebSocketClient(std::chrono::steady_clock::time_point deadline);
    ~MqttWebSocketClient();
    Status connect(const std::string& host,
                   const std::string& port,
                   const std::string& client_id,
                   const std::string& user,
                   const std::string& password,
                   std::uint8_t& connack_code);
    Status subscribe(const std::vector<std::string>& topics);
    Status publish(const std::string& topic, const std::string& payload);
    Status wait_for(const std::function<bool(const std::string& topic, const std::string& payload)>& accept, std::string& payload_out);
    void close();

    // After connect() and subscribe(), run both callbacks on the calling thread. Both intervals must be positive.
    // Send PINGREQ every keepalive interval and return Timeout if the next interval passes without PINGRESP.
    // Only post() and stop() may be called concurrently with run().
    Status run(const std::function<void(const std::string& topic, const std::string& payload)>& on_message,
               const std::function<void()>& on_tick, std::chrono::milliseconds tick, std::chrono::seconds keepalive);
    // Queue a QoS 0 publication. True when the running session took it. No write of it starts after its deadline, and
    // one still unfinished then ends the session with Timeout. What the system has taken by then is beyond recall, so the
    // peer may still get a message whose write began in time.
    bool post(std::string topic, std::string payload,
              std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());
    void stop(); // Causes run() to return Closed even if stop() races with entry to run().

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace Slic3r
