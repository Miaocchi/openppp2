#define BOOST_TEST_MODULE client_dns_udp53_dispatch_test
#include <boost/test/included/unit_test.hpp>

#include <ppp/app/client/ClientDnsUdp53Dispatch.h>
#include <ppp/app/client/dns/DnsController.h>
#include <ppp/app/client/dns/DnsResponseHandler.h>
#include <ppp/net/packet/IPFrame.h>

#include <functional>

namespace client = ppp::app::client;
namespace dns = ppp::app::client::dns;

namespace {

class FakeTimers final : public dns::IDnsTimerScheduler {
public:
    uint64_t Schedule(int64_t, std::function<void()>) noexcept override { return 1; }
    bool Cancel(uint64_t) noexcept override { return true; }
    void CancelAll() noexcept override {}
};

class FakeTransport final : public dns::IDnsTunnelTransport {
public:
    explicit FakeTransport(bool accept) noexcept : accept_(accept) {}

    int sends = 0;
    bool SendDnsDatagram(
        const boost::asio::ip::udp::endpoint&,
        const boost::asio::ip::udp::endpoint&,
        const void*, int) noexcept override {
        ++sends;
        return accept_;
    }

private:
    bool accept_ = true;
};

class FakePolicy final : public dns::IDnsPolicy {
public:
    bool HandleQuery(
        const dns::DnsQueryContext&,
        const std::shared_ptr<const dns::DnsSessionContext>&,
        const std::shared_ptr<ppp::net::packet::IPFrame>&,
        const std::shared_ptr<ppp::net::packet::UdpFrame>&,
        const std::shared_ptr<ppp::net::packet::BufferSegment>&) noexcept override {
        return false;
    }
    void Close() noexcept override {}
};

std::shared_ptr<ppp::net::packet::BufferSegment> MakeQuery() {
    auto segment = ppp::make_shared_object<ppp::net::packet::BufferSegment>();
    segment->Buffer = std::shared_ptr<ppp::Byte>(new ppp::Byte[4], std::default_delete<ppp::Byte[]>());
    segment->Buffer.get()[0] = 0x12;
    segment->Buffer.get()[1] = 0x34;
    segment->Buffer.get()[2] = 0x01;
    segment->Buffer.get()[3] = 0x00;
    segment->Length = 4;
    return segment;
}

dns::DnsQueryContext MakeQueryContext() {
    dns::DnsQueryContext context;
    context.datagram_output = [](const auto&, const auto&, const auto&, void*, int, bool) noexcept {
        return true;
    };
    context.tap = std::shared_ptr<ppp::tap::ITap>(reinterpret_cast<ppp::tap::ITap*>(1), [](auto*) {});
    context.configuration = std::shared_ptr<ppp::configurations::AppConfiguration>(
        reinterpret_cast<ppp::configurations::AppConfiguration*>(1), [](auto*) {});
    context.io_context = std::make_shared<boost::asio::io_context>();
    context.emplace_timeout = [](void*, const auto&) { return true; };
    context.delete_timeout = [](void*) { return true; };
    context.handle_resolver_response = [](const auto&, const auto&, const auto&, auto) {};
    return context;
}

boost::asio::ip::udp::endpoint MakeEndpoint(const char* address, uint16_t port) {
    boost::system::error_code ec;
    return boost::asio::ip::udp::endpoint(boost::asio::ip::make_address(address, ec), port);
}

}  // namespace

BOOST_AUTO_TEST_CASE(successful_handle_query_still_consumes_udp53) {
    BOOST_TEST(client::DnsUdp53ShouldConsume(true, false));
    BOOST_TEST(client::DnsUdp53ShouldConsume(true, true));
}

BOOST_AUTO_TEST_CASE(failed_handle_query_consumes_only_when_fallback_is_accepted) {
    BOOST_TEST(client::DnsUdp53ShouldConsume(false, true));
    BOOST_TEST(!client::DnsUdp53ShouldConsume(false, false));
}

BOOST_AUTO_TEST_CASE(try_tunnel_fallback_accepts_successful_transport) {
    auto controller = std::make_shared<dns::DnsController>(
        std::make_unique<FakePolicy>(), std::make_shared<FakeTimers>());
    BOOST_REQUIRE(controller->Configure(MakeQueryContext()));
    auto transport = std::make_shared<FakeTransport>(true);
    auto session = controller->OpenSession(transport);
    BOOST_REQUIRE(session);
    BOOST_REQUIRE(!controller->HandleQuery(session, nullptr, nullptr, nullptr));

    const bool sent = controller->TryTunnelFallback(
        session, MakeQuery(), MakeEndpoint("10.0.0.2", 5353), MakeEndpoint("10.0.0.1", 53));
    BOOST_TEST(session->IsActive());
    BOOST_TEST(transport->sends == 1);
    BOOST_TEST(sent);
    BOOST_TEST(client::DnsUdp53ShouldConsume(false, sent));
}

BOOST_AUTO_TEST_CASE(try_tunnel_fallback_rejects_unaccepted_transport) {
    auto controller = std::make_shared<dns::DnsController>(
        std::make_unique<FakePolicy>(), std::make_shared<FakeTimers>());
    BOOST_REQUIRE(controller->Configure(MakeQueryContext()));
    auto transport = std::make_shared<FakeTransport>(false);
    auto session = controller->OpenSession(transport);
    BOOST_REQUIRE(session);
    BOOST_REQUIRE(!controller->HandleQuery(session, nullptr, nullptr, nullptr));

    const bool sent = controller->TryTunnelFallback(
        session, MakeQuery(), MakeEndpoint("10.0.0.2", 5353), MakeEndpoint("10.0.0.1", 53));
    BOOST_TEST(session->IsActive());
    BOOST_TEST(transport->sends == 1);
    BOOST_TEST(!sent);
    BOOST_TEST(!client::DnsUdp53ShouldConsume(false, sent));
}

BOOST_AUTO_TEST_CASE(try_tunnel_fallback_fails_after_controller_close) {
    auto controller = std::make_shared<dns::DnsController>(
        std::make_unique<FakePolicy>(), std::make_shared<FakeTimers>());
    BOOST_REQUIRE(controller->Configure(MakeQueryContext()));
    auto transport = std::make_shared<FakeTransport>(true);
    auto session = controller->OpenSession(transport);
    BOOST_REQUIRE(session);

    controller->Close();
    BOOST_TEST(controller->IsClosed());
    BOOST_TEST(!controller->HandleQuery(session, nullptr, nullptr, nullptr));
    const bool sent = controller->TryTunnelFallback(
        session, MakeQuery(), MakeEndpoint("10.0.0.2", 5353), MakeEndpoint("10.0.0.1", 53));
    BOOST_TEST(!sent);
    BOOST_TEST(transport->sends == 0);
    BOOST_TEST(!client::DnsUdp53ShouldConsume(false, sent));
}

BOOST_AUTO_TEST_CASE(empty_response_fallback_still_tunnels_when_session_active) {
    bool tunnel_called = false;
    dns::DnsResponseHandlerPorts ports;
    ports.tunnel_send =
        [&tunnel_called](const boost::asio::ip::udp::endpoint&,
            const boost::asio::ip::udp::endpoint&,
            const void*,
            int) noexcept {
            tunnel_called = true;
            return true;
        };

    BOOST_TEST(dns::DnsResponseHandler::HandleWithPorts(
        ports, MakeQuery(), MakeEndpoint("10.0.0.2", 5353), MakeEndpoint("10.0.0.1", 53),
        ppp::vector<ppp::Byte>{}));
    BOOST_TEST(tunnel_called);
}
