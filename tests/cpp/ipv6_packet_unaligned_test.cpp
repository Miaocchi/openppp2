#define BOOST_TEST_MODULE ipv6_packet_unaligned_test
#include <boost/test/included/unit_test.hpp>

#include <ppp/ipv6/IPv6Packet.h>

#include <cstdint>
#include <cstring>
#include <vector>

namespace {

std::vector<ppp::Byte> MakeIpv6Packet() {
    std::vector<ppp::Byte> packet(ppp::ipv6::IPv6_HEADER_MIN_SIZE + 8, 0);
    packet[0] = 0x60;
    packet[4] = 0;
    packet[5] = 8;
    packet[6] = 17;
    packet[7] = 64;
    packet[8] = 0x20;
    packet[9] = 0x01;
    packet[10] = 0x0d;
    packet[11] = 0xb8;
    packet[23] = 0x01;
    packet[24] = 0x20;
    packet[25] = 0x01;
    packet[26] = 0x0d;
    packet[27] = 0xb8;
    packet[39] = 0x02;
    return packet;
}

}  // namespace

BOOST_AUTO_TEST_CASE(aligned_ipv6_header_parses) {
    auto packet = MakeIpv6Packet();
    boost::asio::ip::address_v6 source;
    boost::asio::ip::address_v6 destination;
    ppp::Byte next_header = 0;
    int payload_length = 0;

    BOOST_REQUIRE(ppp::ipv6::TryParsePacket(
        packet.data(), static_cast<int>(packet.size()), source, destination, &next_header, &payload_length));
    BOOST_TEST(next_header == 17);
    BOOST_TEST(payload_length == 8);
    BOOST_TEST(source.to_string() == "2001:db8::1");
    BOOST_TEST(destination.to_string() == "2001:db8::2");
}

BOOST_AUTO_TEST_CASE(odd_aligned_ipv6_header_parses_without_ubsan) {
    auto packet = MakeIpv6Packet();
    std::vector<ppp::Byte> unaligned(packet.size() + 1, 0);
    std::memcpy(unaligned.data() + 1, packet.data(), packet.size());

    boost::asio::ip::address_v6 source;
    boost::asio::ip::address_v6 destination;
    ppp::Byte next_header = 0;
    int payload_length = 0;

    BOOST_REQUIRE((reinterpret_cast<std::uintptr_t>(unaligned.data() + 1) & 1u) == 1u);
    BOOST_REQUIRE(ppp::ipv6::TryParsePacket(
        unaligned.data() + 1, static_cast<int>(packet.size()), source, destination, &next_header, &payload_length));
    BOOST_TEST(next_header == 17);
    BOOST_TEST(payload_length == 8);
    BOOST_TEST(source.to_string() == "2001:db8::1");
    BOOST_TEST(destination.to_string() == "2001:db8::2");
}

BOOST_AUTO_TEST_CASE(odd_aligned_non_ipv6_is_rejected) {
    auto packet = MakeIpv6Packet();
    packet[0] = 0x40;
    std::vector<ppp::Byte> unaligned(packet.size() + 1, 0);
    std::memcpy(unaligned.data() + 1, packet.data(), packet.size());

    boost::asio::ip::address_v6 source;
    boost::asio::ip::address_v6 destination;
    BOOST_TEST(!ppp::ipv6::TryParsePacket(
        unaligned.data() + 1, static_cast<int>(packet.size()), source, destination));
}
