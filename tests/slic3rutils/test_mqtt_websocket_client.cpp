#include "slic3r/Utils/MqttWebSocketClient.hpp"

#include "fake_mqtt_broker.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/system/system_error.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Mqtt = Slic3r::Mqtt;
using Bytes    = std::vector<std::uint8_t>;

TEST_CASE("CONNECT carries protocol level 4, clean session and credentials", "[MqttWebSocketClient]")
{
    const Bytes expected{0x10, 38,  0,   4,   'M', 'Q', 'T', 'T', 4,   0xc2, 0,   30,  0, 10, 'o', 'r', 'c', 'a', '1', '2',
                         '3',  '4', '5', '6', 0,   6,   'e', 'l', 'e', 'g',  'o', 'o', 0, 6,  '1', '2', '3', '4', '5', '6'};
    CHECK(Mqtt::encode_connect("orca123456", "elegoo", "123456", 30) == expected);
}

TEST_CASE("SUBSCRIBE uses reserved flags 0010 and a non zero packet id", "[MqttWebSocketClient]")
{
    CHECK(Mqtt::encode_subscribe(1, {"a/b", "c"}) == Bytes{0x82, 12, 0, 1, 0, 3, 'a', '/', 'b', 1, 0, 1, 'c', 1});
    CHECK_THROWS_AS(Mqtt::encode_subscribe(0, {"a/b"}), std::invalid_argument);
}

TEST_CASE("PUBLISH at QoS 0 has no packet identifier", "[MqttWebSocketClient]")
{
    CHECK(Mqtt::encode_publish("t", "{}") == Bytes{0x30, 5, 0, 1, 't', '{', '}'});
    CHECK_THROWS_AS(Mqtt::encode_publish(std::string(65536, 't'), "{}"), std::length_error);
}

TEST_CASE("A remaining length over 127 uses two bytes", "[MqttWebSocketClient]")
{
    const std::string payload(200, 'x');
    const Bytes bytes = Mqtt::encode_publish("t", payload);
    REQUIRE(bytes.size() == 206);
    CHECK(bytes[1] == 0xcb);
    CHECK(bytes[2] == 1);
    Mqtt::PacketDecoder decoder;
    decoder.feed(bytes.data(), 2);
    CHECK_FALSE(decoder.next());
    decoder.feed(bytes.data() + 2, bytes.size() - 2);
    const auto packet = decoder.next();
    REQUIRE(packet);
    const auto publish = Mqtt::parse_publish(*packet);
    REQUIRE(publish);
    CHECK(publish->topic == "t");
    CHECK(publish->payload == payload);
    CHECK_FALSE(publish->packet_id);
}

TEST_CASE("The decoder splits packets that arrive glued and reassembles split ones", "[MqttWebSocketClient]")
{
    Mqtt::PacketDecoder decoder;
    const Bytes replies{0x20, 2, 0, 0, 0x90, 3, 0, 1, 1};
    decoder.feed(replies.data(), replies.size());
    const auto connack = decoder.next();
    REQUIRE(connack);
    CHECK(connack->type == 2);
    CHECK(connack->body == Bytes{0, 0});
    const auto suback = decoder.next();
    REQUIRE(suback);
    CHECK(suback->type == 9);
    CHECK(suback->body == Bytes{0, 1, 1});
    CHECK_FALSE(decoder.next());

    const Bytes bytes{0x30, 5, 0, 1, 't', '{', '}'};
    for (std::size_t i = 0; i + 1 < bytes.size(); ++i) {
        decoder.feed(&bytes[i], 1);
        CHECK_FALSE(decoder.next());
        CHECK_FALSE(decoder.failed());
    }
    decoder.feed(&bytes.back(), 1);
    const auto packet = decoder.next();
    REQUIRE(packet);
    CHECK(packet->type == 3);
    CHECK(packet->flags == 0);
    CHECK(packet->body == Bytes{0, 1, 't', '{', '}'});
    CHECK_FALSE(decoder.next());
}

TEST_CASE("A remaining length longer than four bytes fails the decoder", "[MqttWebSocketClient]")
{
    Mqtt::PacketDecoder decoder;
    const Bytes bytes{0x30, 0xff, 0xff, 0xff, 0xff, 0x01};
    decoder.feed(bytes.data(), bytes.size());
    CHECK(decoder.failed());
    CHECK_FALSE(decoder.next());
    const Bytes valid{0x20, 2, 0, 0};
    decoder.feed(valid.data(), valid.size());
    CHECK(decoder.failed());
    CHECK_FALSE(decoder.next());
}

TEST_CASE("A QoS 1 PUBLISH exposes its packet identifier", "[MqttWebSocketClient]")
{
    const Bytes bytes{0x32, 8, 0, 1, 't', 0, 7, 'a', 0, 'b'};
    Mqtt::PacketDecoder decoder;
    decoder.feed(bytes.data(), bytes.size());
    const auto packet = decoder.next();
    REQUIRE(packet);
    const auto publish = Mqtt::parse_publish(*packet);
    REQUIRE(publish);
    CHECK(publish->topic == "t");
    CHECK(publish->payload == std::string("a\0b", 3));
    CHECK(publish->packet_id == 7);
    CHECK_FALSE(Mqtt::parse_publish({3, 2, {0, 1, 't', 0}}));
    CHECK_FALSE(Mqtt::parse_publish({3, 2, {0, 1, 't', 0, 0}}));
}

TEST_CASE("A PUBLISH whose topic length exceeds the body is rejected", "[MqttWebSocketClient]")
{
    CHECK_FALSE(Mqtt::parse_publish({3, 0, {0, 2, 't'}}));
    CHECK_FALSE(Mqtt::parse_publish({3, 0, {0}}));
}

TEST_CASE("PUBACK carries the packet identifier and DISCONNECT has an empty body", "[MqttWebSocketClient]")
{
    CHECK(Mqtt::encode_puback(0x1234) == Bytes{0x40, 2, 0x12, 0x34});
    CHECK(Mqtt::encode_disconnect() == Bytes{0xe0, 0});
}

TEST_CASE("The decoder accepts one MiB of buffered data and fails above it", "[MqttWebSocketClient]")
{
    Bytes bytes(1024 * 1024);
    bytes[0] = 0x30;
    bytes[1] = 0xfc;
    bytes[2] = 0xff;
    bytes[3] = 0x3f;
    Mqtt::PacketDecoder decoder;
    decoder.feed(bytes.data(), bytes.size());
    REQUIRE_FALSE(decoder.failed());
    const auto packet = decoder.next();
    REQUIRE(packet);
    CHECK(packet->body.size() == bytes.size() - 4);

    decoder.feed(bytes.data(), bytes.size());
    decoder.feed(bytes.data(), 1);
    CHECK(decoder.failed());
    CHECK_FALSE(decoder.next());
}

TEST_CASE("A single address gets all the time left", "[MqttWebSocketClient]")
{
    using std::chrono::milliseconds;
    CHECK(Mqtt::connect_attempt_timeout(milliseconds(1000), 1) == milliseconds(1000));
}

TEST_CASE("Time an address that fails at once leaves carries over to the next", "[MqttWebSocketClient]")
{
    using std::chrono::milliseconds;
    CHECK(Mqtt::connect_attempt_timeout(milliseconds(1000), 2) == milliseconds(500));
    // The first address refused after 1 ms: the last one gets the whole remainder, not half of the start.
    CHECK(Mqtt::connect_attempt_timeout(milliseconds(999), 1) == milliseconds(999));
}

TEST_CASE("An address that uses up its share leaves the rest to the next", "[MqttWebSocketClient]")
{
    using std::chrono::milliseconds;
    CHECK(Mqtt::connect_attempt_timeout(milliseconds(900), 3) == milliseconds(300));
    CHECK(Mqtt::connect_attempt_timeout(milliseconds(600), 2) == milliseconds(300));
    CHECK(Mqtt::connect_attempt_timeout(milliseconds(300), 1) == milliseconds(300));
}

TEST_CASE("A share is rounded up to whole milliseconds and is never zero", "[MqttWebSocketClient]")
{
    using std::chrono::milliseconds;
    CHECK(Mqtt::connect_attempt_timeout(milliseconds(1), 2) == milliseconds(1));
    CHECK(Mqtt::connect_attempt_timeout(milliseconds(1000), 3) == milliseconds(334));
    CHECK(Mqtt::connect_attempt_timeout(std::chrono::microseconds(1), 1) == milliseconds(1));
}

TEST_CASE("No address is tried once the deadline has passed", "[MqttWebSocketClient]")
{
    using std::chrono::milliseconds;
    CHECK_FALSE(Mqtt::connect_attempt_timeout(milliseconds(0), 1).has_value());
    CHECK_FALSE(Mqtt::connect_attempt_timeout(milliseconds(-5), 2).has_value());
}

namespace {
using mqtt_test::FakeMqttBroker;
using Session = FakeMqttBroker::Session;
using Client  = Slic3r::MqttWebSocketClient;
using Status  = Client::Status;
using Clock   = std::chrono::steady_clock;
using namespace std::chrono_literals;

Status connect(Client& client, const std::string& port)
{
    std::uint8_t code = 0xff;
    return client.connect("127.0.0.1", port, "test-client", "user", "password", code);
}

void accept_connect(Session& session)
{
    session.read_packet();
    session.send({0x20, 2, 0, 0});
}

bool want_all(const std::string&, const std::string&) { return true; }

void accept_subscription(Session& session)
{
    accept_connect(session);
    session.read_packet();
    session.send({0x90, 3, 0, 1, 1});
}

// Reads until the client closes the connection, so the broker ends with it rather than after a stall.
void until_closed(Session& session)
{
    try {
        for (;;)
            session.read_packet();
    } catch (const boost::system::system_error&) {
    }
}

void subscribe(Client& client, const FakeMqttBroker& broker)
{
    REQUIRE(connect(client, broker.port()) == Status::Ok);
    REQUIRE(client.subscribe({"events"}) == Status::Ok);
}
} // namespace

TEST_CASE("PINGREQ is two bytes", "[MqttWebSocketClient]")
{
    CHECK(Mqtt::encode_pingreq() == Bytes{0xc0, 0});
}

TEST_CASE("A running session delivers published messages in order", "[MqttWebSocketClient]")
{
    Mqtt::Packet ack;
    FakeMqttBroker broker([&](Session& session) {
        accept_connect(session);
        session.read_packet();
        session.send(Mqtt::encode_publish("events", "early"));
        // SUBACK and the first publication share a WebSocket message.
        session.send({0x90, 3, 0, 1, 1, 0x30, 9, 0, 6, 'e', 'v', 'e', 'n', 't', 's', '1'});
        session.send({0x32, 11, 0, 6, 'e', 'v', 'e', 'n', 't', 's', 0x12, 0x34, '2'});
        ack = session.read_packet();
        session.send(Mqtt::encode_publish("events", "3"));
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    std::vector<std::pair<std::string, std::string>> received;
    const auto result = client.run([&](const auto& topic, const auto& payload) { received.emplace_back(topic, payload); },
                                   [] {}, 100ms, 30s);
    REQUIRE(result == Status::Closed);
    broker.join();
    CHECK(ack.type == 4);
    CHECK(ack.body == Bytes{0x12, 0x34});
    CHECK(received == decltype(received){{"events", "early"}, {"events", "1"}, {"events", "2"}, {"events", "3"}});
}

TEST_CASE("A message posted from another thread reaches the broker", "[MqttWebSocketClient]")
{
    std::vector<std::string> received;
    bool qos_zero = true;
    FakeMqttBroker broker([&](Session& session) {
        accept_subscription(session);
        session.send(Mqtt::encode_publish("events", "ready"));
        for (unsigned i = 0; i < 3; ++i) {
            const auto message = Mqtt::parse_publish(session.read_packet());
            if (!message)
                break;
            received.push_back(message->topic + "/" + message->payload);
            qos_zero = qos_zero && !message->packet_id;
        }
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    std::promise<void> ready;
    auto started = ready.get_future();
    auto result = std::async(std::launch::async, [&] {
        return client.run([&](const auto&, const auto&) { ready.set_value(); }, [] {}, 100ms, 30s);
    });
    REQUIRE(started.wait_for(1s) == std::future_status::ready);
    CHECK(client.post("request", "one"));
    CHECK(client.post("request", "two"));
    CHECK(client.post("request", "three"));
    REQUIRE(result.wait_for(2s) == std::future_status::ready);
    CHECK(result.get() == Status::Closed);
    broker.join();
    CHECK(received == std::vector<std::string>{"request/one", "request/two", "request/three"});
    CHECK(qos_zero);
}

TEST_CASE("A message still queued at its deadline is never written", "[MqttWebSocketClient]")
{
    std::vector<std::string> received;
    FakeMqttBroker broker([&](Session& session) {
        accept_subscription(session);
        session.send(Mqtt::encode_publish("events", "ready"));
        for (unsigned i = 0; i < 2; ++i)
            if (const auto message = Mqtt::parse_publish(session.read_packet()))
                received.push_back(message->payload);
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    const auto result = client.run(
        [&](const auto&, const auto&) {
            // The client writes only after this callback returns: by then the second message's time is up.
            const auto deadline = Clock::now() + 20ms;
            client.post("request", "one");
            client.post("request", "late", deadline);
            client.post("request", "three", Clock::now() + 30s);
            std::this_thread::sleep_until(deadline);
        },
        [] {}, 100ms, 30s);
    CHECK(result == Status::Closed);
    broker.join();
    CHECK(received == std::vector<std::string>{"one", "three"});
}

TEST_CASE("A write unfinished at its deadline ends the session", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_subscription(session);
        session.send(Mqtt::encode_publish("events", "ready"));
        session.stall(); // two seconds without reading
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    // More than the socket buffers hold, so one message stays partly written. Closing the connection is the only way
    // to keep its rest from a printer that reads again.
    const std::string large(900 * 1024, 'x');
    Clock::time_point deadline;
    const auto result = client.run(
        [&](const auto&, const auto&) {
            deadline = Clock::now() + 300ms;
            for (unsigned i = 0; i < 16; ++i)
                client.post("request", large, deadline);
        },
        [] {}, 100ms, 30s);
    const auto end = Clock::now();
    CHECK(result == Status::Timeout);
    CHECK(end >= deadline);
    CHECK(end < deadline + 1s);
    CHECK_NOTHROW(broker.join());
}

TEST_CASE("The session sends PINGREQ and survives PINGRESP", "[MqttWebSocketClient]")
{
    unsigned pings = 0;
    FakeMqttBroker broker([&](Session& session) {
        accept_subscription(session);
        for (int i = 0; i < 2; ++i) {
            const auto ping = session.read_packet();
            if (ping.type == 12 && ping.flags == 0 && ping.body.empty())
                ++pings;
            session.send({0xd0, 0});
        }
        // Delivered after the second PINGRESP, so the client still runs once it has taken that one.
        session.send(Mqtt::encode_publish("events", "alive"));
        until_closed(session);
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    auto result = std::async(std::launch::async, [&] {
        return client.run([&](const auto&, const auto& payload) {
            if (payload == "alive")
                client.stop();
        }, [] {}, 100ms, 1s);
    });
    // A regression that never sends the event fails the case instead of holding it: stopping the client also ends the
    // broker's wait on the connection.
    const bool finished = result.wait_for(10s) == std::future_status::ready;
    if (!finished)
        client.stop();
    const auto status = result.get();
    CHECK_NOTHROW(broker.join());
    CHECK(finished);
    CHECK(status == Status::Closed);
    CHECK(pings == 2);
}

TEST_CASE("A missing PINGRESP ends the session", "[MqttWebSocketClient]")
{
    std::promise<Clock::time_point> ping_time;
    auto ping = ping_time.get_future();
    FakeMqttBroker broker([&](Session& session) {
        accept_subscription(session);
        if (session.read_packet().type == 12)
            ping_time.set_value(Clock::now());
        session.stall();
    });
    Client client(Clock::now() + 3s);
    subscribe(client, broker);
    const auto start = Clock::now();
    const auto result = client.run([](const auto&, const auto&) {}, [] {}, 100ms, 1s);
    const auto end = Clock::now();
    REQUIRE(result == Status::Timeout);
    REQUIRE(ping.wait_for(0s) == std::future_status::ready);
    CHECK(end - start >= 2s);
    CHECK(end - ping.get() < 1s + 1s);
    CHECK_FALSE(client.post("request", "late"));
}

TEST_CASE("Stop ends the session from another thread", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_subscription(session);
        session.send(Mqtt::encode_publish("events", "ready"));
        session.stall();
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    std::promise<void> ready;
    auto started = ready.get_future();
    auto result = std::async(std::launch::async, [&] {
        return client.run([&](const auto&, const auto&) { ready.set_value(); }, [] {}, 10s, 30s);
    });
    REQUIRE(started.wait_for(1s) == std::future_status::ready);
    const auto start = Clock::now();
    client.stop();
    REQUIRE(result.wait_for(500ms) == std::future_status::ready);
    CHECK(result.get() == Status::Closed);
    CHECK(Clock::now() - start < 500ms);
    CHECK_FALSE(client.post("request", "late"));
}

TEST_CASE("A malformed PINGRESP ends the session with a protocol error", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_subscription(session);
        session.send({0xd0, 1, 0});
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    CHECK(client.run([](const auto&, const auto&) {}, [] {}, 100ms, 30s) == Status::ProtocolError);
}

TEST_CASE("Stopping in a message callback skips the remaining buffered publications", "[MqttWebSocketClient]")
{
    const bool before_suback = GENERATE(false, true);
    FakeMqttBroker broker([before_suback](Session& session) {
        accept_connect(session);
        session.read_packet();
        if (!before_suback)
            session.send({0x90, 3, 0, 1, 1});
        auto frame = Mqtt::encode_publish("events", "1");
        const auto second = Mqtt::encode_publish("events", "2");
        frame.insert(frame.end(), second.begin(), second.end());
        session.send(frame);
        if (before_suback)
            session.send({0x90, 3, 0, 1, 1});
        session.stall();
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    std::vector<std::string> received;
    const auto result = client.run([&](const auto&, const auto& payload) {
        received.push_back(payload);
        if (received.size() == 1)
            client.stop();
    }, [] {}, 10s, 30s);
    CHECK(received == std::vector<std::string>{"1"});
    CHECK(result == Status::Closed);
}

TEST_CASE("Stopping in a message callback takes precedence over a later malformed packet", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_subscription(session);
        auto frame = Mqtt::encode_publish("events", "1");
        frame.insert(frame.end(), {0xd0, 1, 0});
        session.send(frame);
        session.stall();
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    int messages = 0;
    const auto result = client.run([&](const auto&, const auto&) {
        ++messages;
        client.stop();
    }, [] {}, 10s, 30s);
    CHECK(messages == 1);
    CHECK(result == Status::Closed);
}

TEST_CASE("Stopping on the first tick ends the session after one callback", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_subscription(session);
        session.stall();
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    int ticks = 0;
    const auto result = client.run([](const auto&, const auto&) {}, [&] {
        if (++ticks == 1)
            client.stop();
    }, 10ms, 30s);
    CHECK(ticks == 1);
    CHECK(result == Status::Closed);
}

TEST_CASE("Ticks run on the session thread", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_subscription(session);
        until_closed(session);
    });
    Client client(Clock::now() + 2s);
    subscribe(client, broker);
    int ticks = 0;
    bool same_thread = true;
    auto result = std::async(std::launch::async, [&] {
        const auto caller = std::this_thread::get_id();
        return client.run([](const auto&, const auto&) {}, [&] {
            same_thread = same_thread && std::this_thread::get_id() == caller;
            if (++ticks == 3)
                client.stop();
        }, 100ms, 30s);
    });
    // As above: a regression that never ticks fails the case instead of holding it.
    const bool finished = result.wait_for(10s) == std::future_status::ready;
    if (!finished)
        client.stop();
    const auto status = result.get();
    CHECK_NOTHROW(broker.join());
    CHECK(finished);
    CHECK(status == Status::Closed);
    CHECK(ticks == 3);
    CHECK(same_thread);
}

TEST_CASE("A broker that accepts gets CONNECT, SUBSCRIBE and a published message", "[MqttWebSocketClient]")
{
    std::vector<std::uint8_t> types;
    Bytes subscribe_body;
    std::string request;
    FakeMqttBroker broker([&](Session& session) {
        types.push_back(session.read_packet().type);
        session.send({0x20, 2, 0, 0});
        const auto subscription = session.read_packet();
        types.push_back(subscription.type);
        subscribe_body = subscription.body;
        session.send({0x90, 3, 0, 1, 1});
        const auto packet = session.read_packet();
        types.push_back(packet.type);
        if (auto publish = Mqtt::parse_publish(packet))
            request = publish->payload;
        session.send(Mqtt::encode_publish("x/y", "hello"));
        types.push_back(session.read_packet().type);
        session.close();
    });
    Client client(Clock::now() + 3s);
    std::uint8_t code = 0xff;
    REQUIRE(client.connect("127.0.0.1", broker.port(), "test-client", "user", "password", code) == Status::Ok);
    CHECK(code == 0);
    REQUIRE(client.subscribe({"x/y"}) == Status::Ok);
    REQUIRE(client.publish("request", "fetch") == Status::Ok);
    std::string payload;
    REQUIRE(client.wait_for([](const auto& topic, const auto&) { return topic == "x/y"; }, payload) == Status::Ok);
    CHECK(payload == "hello");
    client.close();
    client.close();
    broker.join();
    CHECK(types == Bytes{1, 8, 3, 14});
    CHECK(subscribe_body == Bytes{0, 1, 0, 3, 'x', '/', 'y', 1});
    CHECK(broker.published_topics() == std::vector<std::string>{"request"});
    CHECK(request == "fetch");
}

TEST_CASE("A host name is resolved before connecting", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker(accept_connect);
    // Windows may try ::1 first and retry its SYN for about two seconds before it reaches 127.0.0.1.
    Client client(Clock::now() + 5s);
    std::uint8_t code = 0xff;
    REQUIRE(client.connect("localhost", broker.port(), "test-client", "user", "password", code) == Status::Ok);
    CHECK(code == 0);
    broker.join();
}

TEST_CASE("A missing host or port fails connection validation", "[MqttWebSocketClient]")
{
    const bool missing_host = GENERATE(true, false);
    Client client(Clock::now() + 3s);
    std::uint8_t code = 0xff;
    CHECK(client.connect(missing_host ? "" : "localhost", missing_host ? "9001" : "", "test-client", "user", "password", code) ==
          Status::ConnectFailed);
}

TEST_CASE("The handshake offers the mqtt subprotocol", "[MqttWebSocketClient]")
{
    std::string protocol;
    FakeMqttBroker broker([&](Session& session) {
        protocol = session.subprotocol();
        accept_connect(session);
    });
    Client client(Clock::now() + 3s);
    REQUIRE(connect(client, broker.port()) == Status::Ok);
    broker.join();
    CHECK(protocol == "mqtt");
}

TEST_CASE("A rejected CONNACK reports its return code", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        session.read_packet();
        session.send({0x20, 2, 0, 5});
    });
    Client client(Clock::now() + 3s);
    std::uint8_t code = 0xff;
    CHECK(client.connect("127.0.0.1", broker.port(), "test-client", "user", "password", code) == Status::ConnackRejected);
    CHECK(code == 5);
}

TEST_CASE("A SUBACK failure code rejects the subscription", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_connect(session);
        session.read_packet();
        session.send({0x90, 4, 0, 1, 1, 0x80});
    });
    Client client(Clock::now() + 3s);
    REQUIRE(connect(client, broker.port()) == Status::Ok);
    CHECK(client.subscribe({"first", "second"}) == Status::SubscribeRejected);
}

TEST_CASE("A QoS 1 message is acknowledged with its packet id", "[MqttWebSocketClient]")
{
    Mqtt::Packet ack{};
    FakeMqttBroker broker([&](Session& session) {
        accept_connect(session);
        session.send({0x32, 6, 0, 1, 't', 0, 9, 'x'});
        ack = session.read_packet();
    });
    Client client(Clock::now() + 3s);
    REQUIRE(connect(client, broker.port()) == Status::Ok);
    std::string payload;
    REQUIRE(client.wait_for(want_all, payload) == Status::Ok);
    client.close();
    broker.join();
    CHECK(ack.type == 4);
    CHECK(ack.flags == 0);
    CHECK(ack.body == Bytes{0, 9});
}

TEST_CASE("Messages the caller does not want are skipped", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_connect(session);
        session.send({0x30, 8, 0, 5, 'o', 't', 'h', 'e', 'r', 'a', 0x30, 9});
        session.send({0, 6, 'w', 'a', 'n', 't', 'e', 'd', 'b'});
    });
    Client client(Clock::now() + 3s);
    REQUIRE(connect(client, broker.port()) == Status::Ok);
    std::string payload;
    CHECK(client.wait_for([](const auto& topic, const auto&) { return topic == "wanted"; }, payload) == Status::Ok);
    CHECK(payload == "b");
    broker.join();
}

TEST_CASE("A silent broker makes the session fail within the deadline", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        session.read_packet();
        session.stall();
    });
    const auto start = Clock::now();
    Client client(start + 500ms);
    CHECK(connect(client, broker.port()) == Status::Timeout);
    client.close();
    CHECK(Clock::now() - start < 1500ms);
}

TEST_CASE("A broker that never finishes the handshake times out", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session&) {}, FakeMqttBroker::Handshake::Stall);
    const auto start = Clock::now();
    Client client(start + 500ms);
    CHECK(connect(client, broker.port()) == Status::Timeout);
    CHECK(Clock::now() - start < 1500ms);
}

TEST_CASE("An unreachable port fails the session before the deadline", "[MqttWebSocketClient]")
{
    boost::asio::io_context ioc;
    boost::asio::ip::tcp::acceptor acceptor{ioc, {boost::asio::ip::make_address("127.0.0.1"), 0}};
    const auto port = std::to_string(acceptor.local_endpoint().port());
    acceptor.close();
    const auto deadline = Clock::now() + 5s;
    Client client(deadline);
    CHECK(connect(client, port) == Status::ConnectFailed);
    CHECK(Clock::now() < deadline);
}

TEST_CASE("A closed connection while waiting reports Closed", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_connect(session);
        session.read_packet();
        session.send({0x90, 3, 0, 1, 1});
        session.close();
    });
    Client client(Clock::now() + 3s);
    REQUIRE(connect(client, broker.port()) == Status::Ok);
    REQUIRE(client.subscribe({"x"}) == Status::Ok);
    std::string payload;
    CHECK(client.wait_for(want_all, payload) == Status::Closed);
}

TEST_CASE("A session rejects unexpected CONNACK types and flags", "[MqttWebSocketClient]")
{
    const auto header = GENERATE(0xf0, 0x21);
    FakeMqttBroker broker([&](Session& session) {
        session.read_packet();
        session.send({static_cast<std::uint8_t>(header), 2, 0, 0});
    });
    Client client(Clock::now() + 3s);
    CHECK(connect(client, broker.port()) == Status::ProtocolError);
}

TEST_CASE("A SUBACK for another packet identifier fails the session", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_connect(session);
        session.read_packet();
        session.send({0x90, 3, 0, 2, 1});
    });
    Client client(Clock::now() + 3s);
    REQUIRE(connect(client, broker.port()) == Status::Ok);
    CHECK(client.subscribe({"x"}) == Status::ProtocolError);
}

TEST_CASE("A broker that ignores the close handshake does not hold the client past the close bound", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_connect(session);
        session.read_packet();
        session.stall();
    });
    const auto start = Clock::now();
    Client client(start + 500ms);
    REQUIRE(connect(client, broker.port()) == Status::Ok);
    client.close();
    client.close();
    CHECK(Clock::now() - start < 1500ms);
}

TEST_CASE("Closing after DISCONNECT waits only briefly for the close handshake", "[MqttWebSocketClient]")
{
    FakeMqttBroker broker([](Session& session) {
        accept_connect(session);
        session.read_packet();
        session.stall();
    });
    Client client(Clock::now() + 3s);
    REQUIRE(connect(client, broker.port()) == Status::Ok);
    const auto start = Clock::now();
    client.close();
    // The client waits at most 250 ms for the close echo, far short of the three second deadline.
    CHECK(Clock::now() - start < 750ms);
}

TEST_CASE("A publication arriving before SUBACK is acknowledged and delivered", "[MqttWebSocketClient]")
{
    Mqtt::Packet ack{};
    FakeMqttBroker broker([&](Session& session) {
        accept_connect(session);
        session.read_packet();
        session.send({0x32, 6, 0, 1, 't', 0, 7, 'x'});
        ack = session.read_packet();
        session.send({0x90, 3, 0, 1, 1});
    });
    Client client(Clock::now() + 3s);
    REQUIRE(connect(client, broker.port()) == Status::Ok);
    REQUIRE(client.subscribe({"t"}) == Status::Ok);
    std::string payload;
    REQUIRE(client.wait_for(want_all, payload) == Status::Ok);
    CHECK(payload == "x");
    broker.join();
    CHECK(ack.type == 4);
    CHECK(ack.body == Bytes{0, 7});
}
