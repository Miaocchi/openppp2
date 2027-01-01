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
    int sends = 0;
    bool SendDnsDatagram(
        const boost::asio::ip::udp::endpoint&,
        const boost::asio::ip::udp::endpoint&,
        const void*, int) noexcept override {
        ++sends;
        return true;
    }
};

class FakePolicy final : public dns::IDnsPolicy {
public:
    bool accept = true;
    bool HandleQuery(
        const dns::DnsQueryContext&,
        const std::shared_ptr<const dns::DnsSessionContext>&,
        const std::shared_ptr<ppp::net::packet::IPFrame>&,
        const std::shared_ptr<ppp::net::packet::UdpFrame>&,
        const std::shared_ptr<ppp::net::packet::BufferSegment>&) noexcept override {
        return accept;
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

}  // namespace

BOOST_AUTO_TEST_CASE(successful_handle_query_still_consumes_udp53) {
    BOOST_TEST(client::DnsUdp53ShouldConsume(true, false));
    BOOST_TEST(client::DnsUdp53ShouldConsume(true, true));
}

BOOST_AUTO_TEST_CASE(failed_handle_query_falls_back_only_when_session_can_send) {
    BOOST_TEST(client::DnsUdp53CanTunnelFallback(true, false, true));
    BOOST_TEST(client::DnsUdp53ShouldConsume(false, true));
}

BOOST_AUTO_TEST_CASE(failed_handle_query_does_not_swallow_before_dns_ready_or_after_close) {
    BOOST_TEST(!client::DnsUdp53CanTunnelFallback(false, false, false));
    BOOST_TEST(!client::DnsUdp53CanTunnelFallback(true, true, true));
    BOOST_TEST(!client::DnsUdp53CanTunnelFallback(true, false, false));
    BOOST_TEST(!client::DnsUdp53ShouldConsume(false, false));
}

BOOST_AUTO_TEST_CASE(controller_handle_query_fails_when_closed_or_session_inactive) {
    auto policy = std::make_unique<FakePolicy>();
    auto controller = std::make_shared<dns::DnsController>(
        std::move(policy), std::make_shared<FakeTimers>());
    auto transport = std::make_shared<FakeTransport>();
    auto session = controller->OpenSession(transport);
    BOOST_REQUIRE(session);

    BOOST_TEST(!controller->HandleQuery(session, nullptr, nullptr, nullptr));
    BOOST_TEST(client::DnsUdp53CanTunnelFallback(true, controller->IsClosed(), session->IsActive()));

    controller->Close();
    BOOST_TEST(controller->IsClosed());
    BOOST_TEST(!controller->HandleQuery(session, nullptr, nullptr, nullptr));
    BOOST_TEST(!client::DnsUdp53CanTunnelFallback(
        true, controller->IsClosed(), session && session->IsActive()));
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

    const auto source = boost::asio::ip::udp::endpoint(
        boost::asio::ip::make_address("10.0.0.2"), 5353);
    const auto dest = boost::asio::ip::udp::endpoint(
        boost::asio::ip::make_address("10.0.0.1"), 53);
    dns::DnsResponseHandler::HandleWithPorts(
        ports, MakeQuery(), source, dest, ppp::vector<ppp::Byte>{});

    BOOST_TEST(tunnel_called);
    BOOST_TEST(client::DnsUdp53ShouldConsume(false, true));
}
