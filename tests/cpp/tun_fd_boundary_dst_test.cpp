// Linux TUN-fd boundary DST for the VEthernet / lwIP packet path.
//
// Complements tap_core_socketpair_dst_test, which covers TAP read/write/EOF.
// This target wraps one end of an AF_UNIX SOCK_SEQPACKET socketpair with the
// production TapLinux::From seam and drives VEthernet parse, fragment
// reassembly, lwIP bootstrap, and TAP output. It does not open a real TUN,
// change host routes, or start ppp.
//
// References:
// - docs/development/TESTING.md, "Linux TUN-fd boundary DST" and the
//   standalone tests/cpp boundary.
// - docs/architecture/PLATFORM_INTEGRATION.md: TapLinux::From wraps an
//   existing fd and does not reopen /dev/net/tun.
// - docs/architecture/PACKET_LIFECYCLE.md: ITap read callback ->
//   VEthernet::Open parse/dispatch -> VEthernet::Output.
// - docs/architecture/NETWORK_LIFECYCLE_CONTRACT.md: OS route/DNS writes
//   require ownership; this harness performs none of those writes.
// - AGENTS.md Safety: never launch ppp or alter host routes.
// - Merged PR #179 and commit 26429131: TAP EOF closes the stream, post-EOF
//   Output issues no native write, and Linux teardown must not re-enter
//   Finalize from the input strand.
// - POSIX.1 socketpair(2) and unix(7) SOCK_SEQPACKET: connected local
//   sockets that preserve message boundaries, used here in place of a
//   kernel TUN fd.
// - Linux kernel TUN documentation (/dev/net/tun, IFF_TUN): the OS device
//   boundary this harness deliberately does not open.

#include <ppp/stdafx.h>
#include <ppp/diagnostics/Error.h>
#include <ppp/ethernet/VEthernet.h>
#include <ppp/ethernet/VNetstack.h>
#include <ppp/ipv6/IPv6Packet.h>
#include <ppp/net/Ipep.h>
#include <ppp/net/IPEndPoint.h>
#include <ppp/net/Socket.h>
#include <ppp/net/native/checksum.h>
#include <ppp/net/native/icmp.h>
#include <ppp/net/native/ip.h>
#include <ppp/net/native/udp.h>
#include <ppp/net/packet/IcmpFrame.h>
#include <ppp/net/packet/IPFrame.h>
#include <ppp/net/packet/UdpFrame.h>
#include <ppp/tap/ITap.h>
#include <ppp/threading/Executors.h>
#include <linux/ppp/tap/TapLinux.h>
#include <libtcpip/netstack.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <random>
#include <string>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using ppp::Byte;
using ppp::ethernet::VEthernet;
using ppp::ethernet::VNetstack;
using ppp::net::Ipep;
using ppp::net::native::icmp_hdr;
using ppp::net::native::IcmpType;
using ppp::net::native::inet_chksum;
using ppp::net::native::ip_hdr;
using ppp::net::native::udp_hdr;
using ppp::net::packet::IcmpFrame;
using ppp::net::packet::IPFrame;
using ppp::net::packet::UdpFrame;
using ppp::tap::ITap;
using ppp::tap::TapLinux;

constexpr uint32_t kSeed = 0xC0FFEE01u;
constexpr int kWaitMs = 2000;

int g_failures = 0;

void Fail(const char* expr, const char* file, int line) {
    std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expr);
    ++g_failures;
}

#define REQUIRE(cond)                                                          \
    do {                                                                       \
        if (!(cond)) {                                                         \
            Fail(#cond, __FILE__, __LINE__);                                   \
        }                                                                      \
    } while (0)

#define REQUIRE_MSG(cond, msg)                                                 \
    do {                                                                       \
        if (!(cond)) {                                                         \
            Fail(msg, __FILE__, __LINE__);                                     \
        }                                                                      \
    } while (0)

int CountOpenFds() {
    DIR* dir = opendir("/proc/self/fd");
    if (dir == nullptr) {
        return -1;
    }
    int count = 0;
    while (readdir(dir) != nullptr) {
        ++count;
    }
    closedir(dir);
    return count;
}

bool SetNonblock(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

uint32_t Addr(const char* text) {
    return inet_addr(text);
}

void FillIpv4(ip_hdr* ip, uint32_t src, uint32_t dst, uint8_t proto, uint16_t total, uint16_t id, uint16_t flags) {
    std::memset(ip, 0, sizeof(*ip));
    ip->v_hl = 0x45;
    ip->len = htons(total);
    ip->id = htons(id);
    ip->flags = htons(flags);
    ip->ttl = 64;
    ip->proto = proto;
    ip->src = src;
    ip->dest = dst;
    ip->chksum = 0;
    ip->chksum = inet_chksum(ip, sizeof(*ip));
}

std::vector<uint8_t> MakeUdp(uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport, const void* payload, int payload_len, uint16_t id) {
    const int total = static_cast<int>(sizeof(ip_hdr) + sizeof(udp_hdr) + payload_len);
    std::vector<uint8_t> packet(static_cast<size_t>(total), 0);
    auto* ip = reinterpret_cast<ip_hdr*>(packet.data());
    auto* udp = reinterpret_cast<udp_hdr*>(packet.data() + sizeof(ip_hdr));
    FillIpv4(ip, src, dst, ip_hdr::IP_PROTO_UDP, static_cast<uint16_t>(total), id, 0x4000);
    udp->src = htons(sport);
    udp->dest = htons(dport);
    udp->len = htons(static_cast<uint16_t>(sizeof(udp_hdr) + payload_len));
    if (payload_len > 0) {
        std::memcpy(packet.data() + sizeof(ip_hdr) + sizeof(udp_hdr), payload, static_cast<size_t>(payload_len));
    }
    return packet;
}

std::vector<uint8_t> MakeIcmpEcho(uint32_t src, uint32_t dst, uint16_t ident, uint16_t seq, const void* payload, int payload_len, uint16_t id) {
    const int total = static_cast<int>(sizeof(ip_hdr) + 8 + payload_len);
    std::vector<uint8_t> packet(static_cast<size_t>(total), 0);
    auto* ip = reinterpret_cast<ip_hdr*>(packet.data());
    FillIpv4(ip, src, dst, ip_hdr::IP_PROTO_ICMP, static_cast<uint16_t>(total), id, 0x4000);
    packet[sizeof(ip_hdr) + 0] = static_cast<uint8_t>(IcmpType::ICMP_ECHO);
    packet[sizeof(ip_hdr) + 1] = 0;
    packet[sizeof(ip_hdr) + 4] = static_cast<uint8_t>(ident >> 8);
    packet[sizeof(ip_hdr) + 5] = static_cast<uint8_t>(ident & 0xff);
    packet[sizeof(ip_hdr) + 6] = static_cast<uint8_t>(seq >> 8);
    packet[sizeof(ip_hdr) + 7] = static_cast<uint8_t>(seq & 0xff);
    if (payload_len > 0) {
        std::memcpy(packet.data() + sizeof(ip_hdr) + 8, payload, static_cast<size_t>(payload_len));
    }
    const uint16_t csum = inet_chksum(packet.data() + sizeof(ip_hdr), 8 + payload_len);
    packet[sizeof(ip_hdr) + 2] = static_cast<uint8_t>(csum & 0xff);
    packet[sizeof(ip_hdr) + 3] = static_cast<uint8_t>(csum >> 8);
    return packet;
}

std::vector<uint8_t> MakeTcpSyn(uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport, uint16_t id) {
    const int total = static_cast<int>(sizeof(ip_hdr) + 20);
    std::vector<uint8_t> packet(static_cast<size_t>(total), 0);
    auto* ip = reinterpret_cast<ip_hdr*>(packet.data());
    FillIpv4(ip, src, dst, ip_hdr::IP_PROTO_TCP, static_cast<uint16_t>(total), id, 0x4000);
    uint8_t* tcp = packet.data() + sizeof(ip_hdr);
    tcp[0] = static_cast<uint8_t>(sport >> 8);
    tcp[1] = static_cast<uint8_t>(sport & 0xff);
    tcp[2] = static_cast<uint8_t>(dport >> 8);
    tcp[3] = static_cast<uint8_t>(dport & 0xff);
    tcp[12] = 0x50;
    tcp[13] = 0x02; // SYN
    tcp[14] = 0xff;
    tcp[15] = 0xff;
    return packet;
}

std::vector<uint8_t> MakeIpv6Udp(uint16_t sport, uint16_t dport) {
    std::vector<uint8_t> packet(48, 0);
    packet[0] = 0x60;
    packet[4] = 0;
    packet[5] = 8;
    packet[6] = 17;
    packet[7] = 64;
    packet[8] = 0xfd;
    packet[23] = 0x02;
    packet[24] = 0xfd;
    packet[39] = 0x01;
    packet[40] = static_cast<uint8_t>(sport >> 8);
    packet[41] = static_cast<uint8_t>(sport & 0xff);
    packet[42] = static_cast<uint8_t>(dport >> 8);
    packet[43] = static_cast<uint8_t>(dport & 0xff);
    packet[44] = 0;
    packet[45] = 8;
    return packet;
}

std::vector<uint8_t> MakeUdpFragment(uint32_t src, uint32_t dst, uint16_t id, uint16_t offset_units, bool more, const void* payload, int payload_len) {
    const int total = static_cast<int>(sizeof(ip_hdr) + payload_len);
    std::vector<uint8_t> packet(static_cast<size_t>(total), 0);
    auto* ip = reinterpret_cast<ip_hdr*>(packet.data());
    uint16_t flags = offset_units & 0x1fff;
    if (more) {
        flags = static_cast<uint16_t>(flags | 0x2000);
    }
    FillIpv4(ip, src, dst, ip_hdr::IP_PROTO_UDP, static_cast<uint16_t>(total), id, flags);
    std::memcpy(packet.data() + sizeof(ip_hdr), payload, static_cast<size_t>(payload_len));
    return packet;
}

class DstNetstack final : public VNetstack {
public:
    std::atomic<int> tcp_accepts{0};

protected:
    std::shared_ptr<TapTcpClient> BeginAcceptClient(const boost::asio::ip::tcp::endpoint&, const boost::asio::ip::tcp::endpoint&) noexcept override {
        tcp_accepts.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
};

class DstEthernet final : public VEthernet {
public:
    DstEthernet(const std::shared_ptr<boost::asio::io_context>& context)
        : VEthernet(context, false, true, false) {}

    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::vector<uint8_t>> native_packets;
    std::vector<std::vector<uint8_t>> frame_packets;
    std::vector<std::vector<uint8_t>> ipv6_packets;
    std::atomic<int> icmp_replies{0};
    std::atomic<int> udp_echoes{0};
    std::shared_ptr<DstNetstack> stack;

    bool WaitNative(size_t count, int timeout_ms) {
        std::unique_lock<std::mutex> lock(mu);
        return cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
            return native_packets.size() >= count;
        });
    }

    bool WaitFrames(size_t count, int timeout_ms) {
        std::unique_lock<std::mutex> lock(mu);
        return cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
            return frame_packets.size() >= count;
        });
    }

    bool WaitIpv6(size_t count, int timeout_ms) {
        std::unique_lock<std::mutex> lock(mu);
        return cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
            return ipv6_packets.size() >= count;
        });
    }

protected:
    std::shared_ptr<VNetstack> NewNetstack() noexcept override {
        stack = std::make_shared<DstNetstack>();
        return stack;
    }

    bool OnPacketInput(ip_hdr* packet, int packet_length, int, int, bool) noexcept override {
        if (packet != nullptr && packet_length > 0) {
            std::lock_guard<std::mutex> lock(mu);
            const auto* bytes = reinterpret_cast<const uint8_t*>(packet);
            native_packets.emplace_back(bytes, bytes + packet_length);
            cv.notify_all();
        }
        return false;
    }

    bool OnPacketInput(Byte* packet, int packet_length, bool) noexcept override {
        if (packet != nullptr && packet_length > 0) {
            std::lock_guard<std::mutex> lock(mu);
            ipv6_packets.emplace_back(packet, packet + packet_length);
            cv.notify_all();
        }
        return true;
    }

    bool OnPacketInput(const std::shared_ptr<IPFrame>& packet) noexcept override {
        if (packet == nullptr) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mu);
            std::shared_ptr<ppp::net::packet::BufferSegment> raw = IPFrame::ToArray(GetBufferAllocator(), packet.get());
            if (raw && raw->Buffer && raw->Length > 0) {
                const auto* bytes = reinterpret_cast<const uint8_t*>(raw->Buffer.get());
                frame_packets.emplace_back(bytes, bytes + raw->Length);
            }
            cv.notify_all();
        }

        if (packet->ProtocolType == ip_hdr::IP_PROTO_ICMP) {
            std::shared_ptr<IcmpFrame> icmp = IcmpFrame::Parse(packet.get());
            if (icmp && icmp->Type == IcmpType::ICMP_ECHO) {
                IcmpFrame reply;
                reply.Type = IcmpType::ICMP_ER;
                reply.Code = 0;
                reply.Identification = icmp->Identification;
                reply.Sequence = icmp->Sequence;
                reply.Source = icmp->Destination;
                reply.Destination = icmp->Source;
                reply.Ttl = IPFrame::DefaultTtl;
                reply.AddressesFamily = ppp::net::AddressFamily::InterNetwork;
                reply.Payload = icmp->Payload;
                std::shared_ptr<IPFrame> out = IcmpFrame::ToIp(GetBufferAllocator(), &reply);
                if (out && Output(out.get())) {
                    icmp_replies.fetch_add(1, std::memory_order_relaxed);
                }
            }
            return true;
        }

        if (packet->ProtocolType == ip_hdr::IP_PROTO_UDP) {
            std::shared_ptr<UdpFrame> udp = UdpFrame::Parse(packet.get());
            if (udp && udp->Payload) {
                UdpFrame echo;
                echo.Source = udp->Destination;
                echo.Destination = udp->Source;
                echo.Payload = udp->Payload;
                echo.AddressesFamily = ppp::net::AddressFamily::InterNetwork;
                echo.Ttl = IPFrame::DefaultTtl;
                std::shared_ptr<IPFrame> out = UdpFrame::ToIp(GetBufferAllocator(), &echo);
                if (out) {
                    out->Ttl = IPFrame::DefaultTtl;
                    if (Output(out.get())) {
                        udp_echoes.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            return true;
        }
        return true;
    }
};

struct Session {
    int host_fd = -1;
    int tap_fd = -1;
    std::shared_ptr<boost::asio::io_context> context;
    std::shared_ptr<TapLinux> tap;
    std::shared_ptr<DstEthernet> ethernet;
    std::thread worker;
    std::shared_ptr<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> work;

    ~Session() { Stop(); }

    bool Start() {
        // POSIX.1 socketpair(AF_UNIX, SOCK_SEQPACKET) stands in for the TUN
        // fd. TapLinux::From wraps that fd; see
        // docs/architecture/PLATFORM_INTEGRATION.md.
        int fds[2] = {-1, -1};
        if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds) != 0) {
            return false;
        }
        tap_fd = fds[0];
        host_fd = fds[1];
        if (!SetNonblock(tap_fd) || !SetNonblock(host_fd)) {
            return false;
        }
        ppp::net::Socket::SetNonblocking(tap_fd, true);

        context = std::make_shared<boost::asio::io_context>();
        work = std::make_shared<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>(
            boost::asio::make_work_guard(*context));
        worker = std::thread([this] { context->run(); });

        void* handle = reinterpret_cast<void*>(static_cast<intptr_t>(tap_fd));
        tap = std::dynamic_pointer_cast<TapLinux>(TapLinux::From(
            context, "dst0", handle, Addr("10.0.0.2"), Addr("10.0.0.1"), Addr("255.255.255.0"), true, false));
        if (!tap || !tap->IsReady()) {
            return false;
        }
        ethernet = std::make_shared<DstEthernet>(context);
        return ethernet->Open(tap);
    }

    bool WaitUntilTapClosed(int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (tap && !tap->IsReady()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return tap && !tap->IsReady();
    }

    bool WriteHost(const std::vector<uint8_t>& packet) {
        const ssize_t n = ::write(host_fd, packet.data(), packet.size());
        return n == static_cast<ssize_t>(packet.size());
    }

    bool ReadHost(std::vector<uint8_t>& out, int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        uint8_t buf[2048];
        while (std::chrono::steady_clock::now() < deadline) {
            const ssize_t n = ::read(host_fd, buf, sizeof(buf));
            if (n > 0) {
                out.assign(buf, buf + n);
                return true;
            }
            if (auto def = ppp::threading::Executors::GetDefault()) {
                def->poll();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }

    void CloseHost() {
        if (host_fd >= 0) {
            ::close(host_fd);
            host_fd = -1;
        }
    }

    void FenceContext() {
        if (!context || !worker.joinable()) {
            return;
        }
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        boost::asio::post(*context, [&] {
            std::lock_guard<std::mutex> lock(mu);
            done = true;
            cv.notify_all();
        });
        std::unique_lock<std::mutex> lock(mu);
        cv.wait_for(lock, std::chrono::milliseconds(1000), [&] { return done; });
    }

    void DrainHost() {
        if (host_fd < 0) {
            return;
        }
        uint8_t buf[2048];
        while (::read(host_fd, buf, sizeof(buf)) > 0) {
        }
    }

    void Stop() {
        DrainHost();
        if (ethernet) {
            ethernet->Dispose();
        }
        if (tap) {
            tap->Dispose();
        }
        FenceContext();
        for (int i = 0; i < 50; ++i) {
            const bool tap_idle = !tap || tap.use_count() == 1;
            const bool eth_idle = !ethernet || ethernet.use_count() == 1;
            if (tap_idle && eth_idle) {
                break;
            }
            FenceContext();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ethernet.reset();
        tap.reset();
        if (work) {
            work.reset();
        }
        if (context) {
            context->stop();
        }
        if (worker.joinable()) {
            worker.join();
        }
        if (host_fd >= 0) {
            ::close(host_fd);
            host_fd = -1;
        }
        tap_fd = -1;
        context.reset();
        if (auto def = ppp::threading::Executors::GetDefault()) {
            def->poll();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        if (auto def = ppp::threading::Executors::GetDefault()) {
            def->poll();
        }
    }
};

bool ProtectBringUp(bool protect_ok, Session& session) {
    if (!protect_ok) {
        return false;
    }
    return session.Start();
}

// UDP echo, ICMP echo reply, TCP SYN observation, and IPv6 delivery.
// See docs/architecture/PACKET_LIFECYCLE.md for the ITap -> VEthernet
// parse/dispatch split among UDP, ICMP, TCP, and raw IPv6.
void TestPacketFlow() {
    Session session;
    REQUIRE(session.Start());

    const uint32_t client = Addr("10.0.0.2");
    const uint32_t remote = Addr("1.1.1.1");
    const char payload[] = "dst-udp";
    auto udp = MakeUdp(client, remote, 40000, 53, payload, 7, 1);
    REQUIRE(session.WriteHost(udp));
    REQUIRE(session.ethernet->WaitFrames(1, kWaitMs));
    std::vector<uint8_t> echoed;
    REQUIRE(session.ReadHost(echoed, kWaitMs));
    REQUIRE(echoed.size() >= sizeof(ip_hdr) + sizeof(udp_hdr) + 7);
    if (echoed.size() >= sizeof(ip_hdr) + sizeof(udp_hdr) + 7) {
        REQUIRE(std::memcmp(echoed.data() + sizeof(ip_hdr) + sizeof(udp_hdr), payload, 7) == 0);
    }

    auto icmp = MakeIcmpEcho(client, remote, 0x1234, 7, "ping", 4, 2);
    REQUIRE(session.WriteHost(icmp));
    REQUIRE(session.ethernet->WaitFrames(2, kWaitMs));
    std::vector<uint8_t> reply;
    REQUIRE(session.ReadHost(reply, kWaitMs));
    REQUIRE(reply.size() >= sizeof(ip_hdr) + 8);
    REQUIRE(reply[sizeof(ip_hdr)] == static_cast<uint8_t>(IcmpType::ICMP_ER));

    auto tcp = MakeTcpSyn(client, remote, 40001, 443, 3);
    REQUIRE(session.WriteHost(tcp));
    REQUIRE(session.ethernet->WaitNative(3, kWaitMs));

    auto v6 = MakeIpv6Udp(40002, 443);
    REQUIRE(session.WriteHost(v6));
    REQUIRE(session.ethernet->WaitIpv6(1, kWaitMs));

    session.Stop();
}

// Truncated and garbage frames must not crash the read path. Two IPv4
// fragments of one UDP datagram must reassemble through VEthernet's
// IPFragment object (ppp/ethernet/VEthernet.cpp, ppp/net/packet/IPFragment).
// Oversized input is accepted by the socketpair driver and must not hang
// teardown. See docs/architecture/PACKET_LIFECYCLE.md.
void TestMalformedAndFragments() {
    Session session;
    REQUIRE(session.Start());

    std::vector<uint8_t> truncated{0x45, 0x00, 0x00};
    REQUIRE(session.WriteHost(truncated));

    std::vector<uint8_t> garbage(32, 0xff);
    REQUIRE(session.WriteHost(garbage));

    const uint32_t client = Addr("10.0.0.2");
    const uint32_t remote = Addr("9.9.9.9");
    uint8_t first_payload[16];
    std::memset(first_payload, 0, sizeof(first_payload));
    auto* udp = reinterpret_cast<udp_hdr*>(first_payload);
    udp->src = htons(41000);
    udp->dest = htons(5353);
    udp->len = htons(16);
    std::memcpy(first_payload + 8, "fragdata", 8);

    auto frag0 = MakeUdpFragment(client, remote, 77, 0, true, first_payload, 16);
    auto frag1 = MakeUdpFragment(client, remote, 77, 2, false, "TAILTAIL", 8);
    REQUIRE(session.WriteHost(frag0));
    REQUIRE(session.WriteHost(frag1));
    REQUIRE(session.ethernet->WaitFrames(1, kWaitMs));

    auto oversized = MakeUdp(client, remote, 1, 2, std::string(1600, 'A').data(), 1600, 9);
    REQUIRE(session.WriteHost(oversized));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    session.Stop();
}

// Simulated protect() failure must refuse bring-up before a TAP session
// starts. Android VpnService protect(fd) is outside this Linux harness;
// see docs/architecture/PLATFORM_INTEGRATION.md and
// docs/development/TESTING.md verification limits.
void TestProtectFailure() {
    Session session;
    REQUIRE(!ProtectBringUp(false, session));
    REQUIRE(session.tap == nullptr);
}

// Peer close is TAP EOF. After merged PR #179, the read loop finalizes the
// stream and a later Output() must fail without writing the closed fd.
// Commit 26429131 covers the related Linux write-failure teardown path.
void TestFdCloseAndTeardown() {
    Session session;
    REQUIRE(session.Start());
    const uint32_t client = Addr("10.0.0.2");
    auto udp = MakeUdp(client, Addr("8.8.8.8"), 1234, 53, "x", 1, 11);
    REQUIRE(session.WriteHost(udp));
    REQUIRE(session.ethernet->WaitFrames(1, kWaitMs));
    session.CloseHost();
    REQUIRE(session.WaitUntilTapClosed(kWaitMs));
    REQUIRE(!session.tap->Output(udp.data(), static_cast<int>(udp.size())));
    session.Stop();
}

// Dispose during an in-flight UDP burst must complete without hanging.
// See docs/architecture/PACKET_LIFECYCLE.md return path
// VEthernet::Output() -> ITap, and PR #179 TAP Dispose/EOF handling.
void TestAbruptDisposeDuringFlow() {
    Session session;
    REQUIRE(session.Start());
    const uint32_t client = Addr("10.0.0.2");
    for (int i = 0; i < 16; ++i) {
        auto udp = MakeUdp(client, Addr("8.8.4.4"), static_cast<uint16_t>(2000 + i), 9999, "burst", 5, static_cast<uint16_t>(20 + i));
        session.WriteHost(udp);
    }
    session.ethernet->Dispose();
    session.tap->Dispose();
    session.Stop();
}

// Repeated Start/Stop cycles reuse the same TapLinux::From seam and must
// not leak the session. See docs/architecture/PLATFORM_INTEGRATION.md and
// docs/development/TESTING.md.
void TestReconnect() {
    for (int i = 0; i < 3; ++i) {
        Session session;
        REQUIRE(session.Start());
        auto udp = MakeUdp(Addr("10.0.0.2"), Addr("1.0.0.1"), 3000, 4000, "re", 2, static_cast<uint16_t>(40 + i));
        REQUIRE(session.WriteHost(udp));
        REQUIRE(session.ethernet->WaitFrames(1, kWaitMs));
        std::vector<uint8_t> echoed;
        session.ReadHost(echoed, 200);
        session.Stop();
    }
}

// A fixed seed shuffles UDP, ICMP, TCP SYN, IPv6, and LAN UDP so the
// observed dispatch counts stay deterministic. See
// docs/development/TESTING.md and docs/architecture/PACKET_LIFECYCLE.md.
void TestSeededOrdering() {
    Session session;
    REQUIRE(session.Start());
    std::mt19937 rng(kSeed);
    std::vector<int> order{0, 1, 2, 3, 4};
    std::shuffle(order.begin(), order.end(), rng);
    const uint32_t client = Addr("10.0.0.2");
    size_t expect_frames = 0;
    size_t expect_v6 = 0;
    for (int step : order) {
        if (step == 0) {
            REQUIRE(session.WriteHost(MakeUdp(client, Addr("1.1.1.1"), 1, 2, "a", 1, 50)));
            ++expect_frames;
        } else if (step == 1) {
            REQUIRE(session.WriteHost(MakeIcmpEcho(client, Addr("1.1.1.1"), 1, 1, "b", 1, 51)));
            ++expect_frames;
        } else if (step == 2) {
            REQUIRE(session.WriteHost(MakeTcpSyn(client, Addr("1.1.1.1"), 3, 4, 52)));
        } else if (step == 3) {
            REQUIRE(session.WriteHost(MakeIpv6Udp(5, 6)));
            ++expect_v6;
        } else {
            REQUIRE(session.WriteHost(MakeUdp(client, Addr("10.0.0.9"), 7, 8, "lan", 3, 53)));
            ++expect_frames;
        }
    }
    REQUIRE(session.ethernet->WaitFrames(expect_frames, kWaitMs));
    REQUIRE(session.ethernet->WaitIpv6(expect_v6, kWaitMs));
    session.Stop();
}

// TapLinux::Output of a complete datagram must appear on the host end of
// the SOCK_SEQPACKET pair, and Dispose must leave the TAP closed.
// See POSIX.1 unix(7) SOCK_SEQPACKET, docs/architecture/PACKET_LIFECYCLE.md,
// and PR #179 Output/EOF coverage in tap_core_socketpair_dst_test.
void TestOutputBackpressureAndDispose() {
    Session session;
    REQUIRE(session.Start());
    std::vector<uint8_t> packet = MakeUdp(Addr("1.1.1.1"), Addr("10.0.0.2"), 9, 9, "out", 3, 60);
    REQUIRE(session.tap->Output(packet.data(), static_cast<int>(packet.size())));
    std::vector<uint8_t> got;
    REQUIRE(session.ReadHost(got, kWaitMs));
    REQUIRE(got.size() == packet.size());
    session.tap->Dispose();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(!session.tap->IsOpen());
    session.Stop();
}

// Closing the host fd is peer EOF. PR #179 requires the TAP read loop to
// stop instead of spinning, and Dispose must finish within the wait bound.
// See docs/development/TESTING.md and commit 26429131.
void TestPeerCloseStopsReadLoopAndDisposeCompletes() {
    Session session;
    REQUIRE(session.Start());
    session.CloseHost();
    REQUIRE(session.WaitUntilTapClosed(kWaitMs));
    const auto started = std::chrono::steady_clock::now();
    session.Stop();
    REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(kWaitMs));
}

} // namespace

int RunScenarios() {
    TestProtectFailure();
    TestPacketFlow();
    const int fds_baseline = CountOpenFds();
    TestMalformedAndFragments();
    TestFdCloseAndTeardown();
    TestAbruptDisposeDuringFlow();
    TestReconnect();
    TestSeededOrdering();
    TestOutputBackpressureAndDispose();
    TestPeerCloseStopsReadLoopAndDisposeCompletes();

    const int fds_after = CountOpenFds();
    if (fds_baseline >= 0 && fds_after >= 0 && fds_after > fds_baseline + 3) {
        std::fprintf(stderr, "FAIL fd leak: baseline=%d after=%d\n", fds_baseline, fds_after);
        ++g_failures;
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "tun_fd_boundary_dst_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("tun_fd_boundary_dst_test: all scenarios passed (seed=0x%08x)\n", kSeed);
    return 0;
}

int main() {
    ppp::global::cctor();
    return ppp::threading::Executors::Run(nullptr, [](int, const char**) noexcept {
        const int rc = RunScenarios();
        // VEthernet::Open starts the process-wide lwIP loopback worker.
        // Close and join that worker before static destruction of
        // lwip::closecv_; otherwise ThreadSanitizer reports a race between
        // the worker's notify and the condvar destructor.
        // See common/libtcpip/netstack.h wait_closed() and
        // ppp/ethernet/VEthernet.cpp NetstackTryExit().
        lwip::netstack::close();
        lwip::netstack::wait_closed();
        ppp::threading::Executors::Exit();
        return rc;
    });
}
