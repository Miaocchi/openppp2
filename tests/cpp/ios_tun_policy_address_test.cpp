#define BOOST_TEST_MODULE ios_tun_policy_address_test
#include <boost/test/included/unit_test.hpp>

#include <ppp/app/client/dns/FakeIpPool.h>

#include <boost/asio/ip/address_v4.hpp>

#include <cstdint>

#if defined(_WIN32)
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

namespace client_dns = ppp::app::client::dns;

namespace {
// Matches ios/OpenPPP2PacketTunnelBridge.cpp normalize_tunnel_addresses:
// IPEndPoint::ToEndPoint stores ntohl(boost to_uint()), and GetAddress()
// returns that network-order value.
uint32_t NetworkOrderLikeIosBridge(const char* text) {
    boost::system::error_code ec;
    const auto address = boost::asio::ip::make_address_v4(text, ec);
    BOOST_REQUIRE(!ec);
    return ntohl(address.to_uint());
}
}

BOOST_AUTO_TEST_CASE(network_order_tun_address_must_be_converted_before_fake_ip_check) {
    client_dns::FakeIpPool pool;
    BOOST_REQUIRE(pool.Configure("198.18.0.1/16"));

    const uint32_t inside_network = NetworkOrderLikeIosBridge("198.18.0.2");
    const uint32_t outside_network = NetworkOrderLikeIosBridge("10.8.0.2");
    const uint32_t inside_host = ntohl(inside_network);
    const uint32_t outside_host = ntohl(outside_network);

    boost::system::error_code ec;
    BOOST_TEST(inside_host == boost::asio::ip::make_address_v4("198.18.0.2", ec).to_uint());
    BOOST_REQUIRE(!ec);
    BOOST_TEST(outside_host == boost::asio::ip::make_address_v4("10.8.0.2", ec).to_uint());
    BOOST_REQUIRE(!ec);

    // Passing the raw GetAddress() value treats network-order bytes as host
    // order and misses a collision with the default fake-IP pool.
    if (inside_network != inside_host) {
        BOOST_TEST(!pool.ContainsHostOrder(inside_network));
    }
    BOOST_TEST(pool.ContainsHostOrder(inside_host));
    BOOST_TEST(!pool.ContainsHostOrder(outside_host));
}
