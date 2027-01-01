#include <ppp/net/native/checksum.h>
#include <ppp/net/native/ip.h>

#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

int failures = 0;

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << std::endl;
        ++failures;
    }
}

std::vector<ppp::Byte> MakeIpv4UdpPacket(int payload_bytes) {
    const int total = 20 + 8 + payload_bytes;
    std::vector<ppp::Byte> packet(static_cast<std::size_t>(total), 0);
    auto* iphdr = reinterpret_cast<ppp::net::native::ip_hdr*>(packet.data());
    iphdr->v_hl = 0x45;
    iphdr->len = htons(static_cast<uint16_t>(total));
    iphdr->ttl = 64;
    iphdr->proto = ppp::net::native::ip_hdr::IP_PROTO_UDP;
    iphdr->src = htonl(0x0a000001);
    iphdr->dest = htonl(0x0a000002);
    return packet;
}

}  // namespace

int main() {
    using ppp::net::native::ip_hdr;

    {
        auto packet = MakeIpv4UdpPacket(4);
        const uint16_t original_len = reinterpret_cast<ip_hdr*>(packet.data())->len;
        int len = static_cast<int>(packet.size());
        ip_hdr* parsed = ip_hdr::Parse(packet.data(), len);
        Check(parsed != nullptr, "valid IPv4 datagram parses");
        Check(len == static_cast<int>(packet.size()), "valid datagram keeps caller length");
        Check(reinterpret_cast<ip_hdr*>(packet.data())->len == original_len,
            "valid parse does not mutate header length");
    }

    {
        auto packet = MakeIpv4UdpPacket(4);
        packet.resize(packet.size() + 6, 0x5a);
        const uint16_t original_len = reinterpret_cast<ip_hdr*>(packet.data())->len;
        int len = static_cast<int>(packet.size());
        ip_hdr* parsed = ip_hdr::Parse(packet.data(), len);
        Check(parsed != nullptr, "padded IPv4 datagram parses");
        Check(len == ntohs(original_len), "padding is excluded from framed length");
        Check(reinterpret_cast<ip_hdr*>(packet.data())->len == original_len,
            "padding path does not mutate header length");
    }

    {
        auto packet = MakeIpv4UdpPacket(12);
        auto* iphdr = reinterpret_cast<ip_hdr*>(packet.data());
        const uint16_t claimed = iphdr->len;
        packet.resize(24);  // shorter than claimed total length
        int len = static_cast<int>(packet.size());
        ip_hdr* parsed = ip_hdr::Parse(packet.data(), len);
        Check(parsed == nullptr, "truncated datagram is rejected");
        Check(iphdr->len == claimed, "truncated parse does not rewrite iphdr->len");
        Check(len == static_cast<int>(packet.size()), "truncated parse leaves caller length unchanged");
    }

    {
        auto packet = MakeIpv4UdpPacket(0);
        auto* iphdr = reinterpret_cast<ip_hdr*>(packet.data());
        iphdr->len = htons(10);  // claimed length shorter than IPv4 header
        int len = static_cast<int>(packet.size());
        ip_hdr* parsed = ip_hdr::Parse(packet.data(), len);
        Check(parsed == nullptr, "claimed length below header size is rejected");
        Check(ntohs(iphdr->len) == 10, "malformed claimed length is left intact");
    }

    if (failures != 0) {
        return 1;
    }
    std::cout << "PASS: ip_hdr_parse_regression_test" << std::endl;
    return 0;
}
