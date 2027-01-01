#include <ppp/ethernet/VEthernet.h>
#include <ppp/ethernet/VNetstack.h>
#include <ppp/tap/ITap.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <thread>
#include <unistd.h>
#include <vector>

#include <sys/socket.h>

#if defined(_LINUX)
#include <linux/ppp/tap/TapLinux.h>
#endif

std::atomic<int> g_watched_fd{-1};
std::atomic<int> g_watched_writes{0};

namespace {

int failures = 0;

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << std::endl;
        ++failures;
    }
}

class SocketTap final : public ppp::tap::ITap {
public:
    SocketTap(const std::shared_ptr<boost::asio::io_context>& context, int fd)
        : ITap(context, "socketpair-tap", reinterpret_cast<void*>(static_cast<std::intptr_t>(fd)),
              htonl(0x0a000002), htonl(0x0a000001), htonl(0xffffff00), false) {}

    bool SetInterfaceMtu(int) noexcept override {
        return true;
    }
};

class TestVEthernet final : public ppp::ethernet::VEthernet {
public:
    TestVEthernet(const std::shared_ptr<boost::asio::io_context>& context, bool mta)
        : VEthernet(context, false, false, mta) {}

protected:
    std::shared_ptr<ppp::ethernet::VNetstack> NewNetstack() noexcept override {
        return ppp::make_shared_object<StubNetstack>();
    }

private:
    class StubNetstack final : public ppp::ethernet::VNetstack {
    protected:
        std::shared_ptr<TapTcpClient> BeginAcceptClient(
            const boost::asio::ip::tcp::endpoint&,
            const boost::asio::ip::tcp::endpoint&) noexcept override {
            return NULLPTR;
        }
    };
};

bool SetNonblock(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

void Pump(boost::asio::io_context& context, int milliseconds) {
    context.restart();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
        context.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (context.stopped()) {
            break;
        }
    }
}

void CloseTap(const std::shared_ptr<ppp::tap::ITap>& tap, boost::asio::io_context& context) {
    if (!tap) {
        return;
    }
    tap->SetPacketInput(NULLPTR);
    tap->Dispose();
    Pump(context, 30);
}

}  // namespace

extern "C" ssize_t __real_write(int fd, const void* buf, size_t count);

extern "C" ssize_t __wrap_write(int fd, const void* buf, size_t count) {
    if (fd == g_watched_fd.load(std::memory_order_relaxed)) {
        g_watched_writes.fetch_add(1, std::memory_order_relaxed);
    }
    return __real_write(fd, buf, count);
}

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    auto context = std::make_shared<boost::asio::io_context>();

    {
        auto invalid_tap = ppp::make_shared_object<SocketTap>(context, -1);
        Check(invalid_tap != nullptr, "invalid-fd TAP constructs");
        Check(!invalid_tap->IsReady(), "POSIX IsReady rejects fd -1");
        CloseTap(invalid_tap, *context);
        invalid_tap.reset();
        Pump(*context, 10);
    }

    int pair[2] = {-1, -1};
    Check(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "socketpair created");
    Check(SetNonblock(pair[0]) && SetNonblock(pair[1]), "socketpair set nonblocking");

    auto tap = ppp::make_shared_object<SocketTap>(context, pair[0]);
    Check(tap != nullptr && tap->IsReady(), "socketpair TAP is ready");
    Check(SetNonblock(pair[0]) && SetNonblock(pair[1]), "TAP fd remains nonblocking after stream wrap");

    std::atomic<int> reads{0};
    std::atomic<int> last_len{0};
    tap->SetPacketInput([&](ppp::tap::ITap*, ppp::tap::ITap::PacketInputEventArgs& e) noexcept {
        reads.fetch_add(1, std::memory_order_relaxed);
        last_len.store(e.PacketLength, std::memory_order_relaxed);
        return true;
    });

    Check(tap->Open(), "socketpair TAP opens");
    Pump(*context, 20);

    const char payload[] = "tap-dst-frame";
    Check(write(pair[1], payload, sizeof(payload)) == static_cast<ssize_t>(sizeof(payload)),
        "peer wrote inbound TAP frame");
    Pump(*context, 50);
    Check(reads.load() == 1, "read loop delivered one inbound frame");
    Check(last_len.load() == static_cast<int>(sizeof(payload)), "inbound frame length matches");

    const char outbound[] = "tap-dst-out";
    Check(tap->Output(outbound, static_cast<int>(sizeof(outbound))), "Output accepts a live TAP write");
    Pump(*context, 50);
    char received[64] = {};
    const ssize_t nread = read(pair[1], received, sizeof(received));
    Check(nread == static_cast<ssize_t>(sizeof(outbound)), "peer received full TAP write");
    Check(std::memcmp(received, outbound, sizeof(outbound)) == 0, "peer received TAP write bytes");

    // Fill the stream so write_some can complete a later packet after the peer drains.
    int sndbuf = 2048;
    setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    std::vector<char> blob(1024, 'A');
    int accepted = 0;
    for (int i = 0; i < 32; ++i) {
        if (tap->Output(blob.data(), static_cast<int>(blob.size()))) {
            ++accepted;
        }
        Pump(*context, 2);
    }
    Check(accepted > 0, "Output queued packets against a live socketpair");
    std::vector<char> drained(64 * 1024);
    ssize_t total = 0;
    for (;;) {
        const ssize_t got = read(pair[1], drained.data(), drained.size());
        if (got <= 0) {
            break;
        }
        total += got;
        Pump(*context, 5);
    }
    Pump(*context, 50);
    for (;;) {
        const ssize_t got = read(pair[1], drained.data(), drained.size());
        if (got <= 0) {
            break;
        }
        total += got;
    }
    Check(total >= static_cast<ssize_t>(blob.size()), "short/queued writes eventually reach the peer");

    close(pair[1]);
    pair[1] = -1;

    int polls = 0;
    const auto spin_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    while (std::chrono::steady_clock::now() < spin_deadline) {
        polls += static_cast<int>(context->poll());
        if (polls > 10000) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Check(polls <= 10000, "EOF/fatal read does not busy-spin the TAP strand");
    Check(!tap->IsReady(), "EOF closes the TAP stream instead of re-arming reads");
    Check(!tap->Output(outbound, static_cast<int>(sizeof(outbound))),
        "Output fails after peer close / fatal TAP error");

    {
        const int saved_stdin = dup(STDIN_FILENO);
        int fd0_pair[2] = {-1, -1};
        Check(saved_stdin >= 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, fd0_pair) == 0, "fd 0 fixture created");
        Check(SetNonblock(fd0_pair[0]) && SetNonblock(fd0_pair[1]), "fd 0 fixture nonblocking");
        Check(dup2(fd0_pair[0], STDIN_FILENO) == STDIN_FILENO, "dup2 TAP fd onto stdin");
        close(fd0_pair[0]);
        auto fd0_context = std::make_shared<boost::asio::io_context>();
        auto fd0_tap = ppp::make_shared_object<SocketTap>(fd0_context, STDIN_FILENO);
        Check(fd0_tap != nullptr && fd0_tap->IsReady(), "POSIX IsReady accepts fd 0");
        CloseTap(fd0_tap, *fd0_context);
        fd0_tap.reset();
        Pump(*fd0_context, 10);
        dup2(saved_stdin, STDIN_FILENO);
        close(saved_stdin);
        close(fd0_pair[1]);
    }

#if defined(_LINUX)
    {
        int from_pair[2] = {-1, -1};
        Check(socketpair(AF_UNIX, SOCK_STREAM, 0, from_pair) == 0, "From() socketpair created");
        auto from_context = std::make_shared<boost::asio::io_context>();
        void* tun = reinterpret_cast<void*>(static_cast<std::intptr_t>(from_pair[0]));
        auto from_tap = ppp::tap::TapLinux::From(
            from_context, "from-tap", tun, htonl(0x0a000002), htonl(0x0a000001), htonl(0xffffff00), false, false);
        Check(from_tap != nullptr && from_tap->IsReady(), "TapLinux::From succeeds on desktop Linux socketpair fd");
        if (from_tap) {
            Check(from_tap->Open(), "TapLinux::From opens the socketpair TUN fd");
            Pump(*from_context, 20);
            close(from_pair[1]);
            from_pair[1] = -1;
            Pump(*from_context, 50);
            Check(!from_tap->IsReady(), "TapLinux EOF closes the From() TAP");
            Check(!from_tap->IsOpen(), "TapLinux EOF leaves the From() TAP closed");
            g_watched_writes.store(0, std::memory_order_relaxed);
            g_watched_fd.store(from_pair[0], std::memory_order_relaxed);
            const char after_eof[] = "after-eof";
            Check(!from_tap->Output(after_eof, static_cast<int>(sizeof(after_eof))),
                "TapLinux Output fails after EOF");
            Check(g_watched_writes.load(std::memory_order_relaxed) == 0,
                "TapLinux Output issues zero native writes after EOF");
            g_watched_fd.store(-1, std::memory_order_relaxed);
            CloseTap(from_tap, *from_context);
            from_tap.reset();
            Pump(*from_context, 10);
        }
        else {
            close(from_pair[0]);
        }
        if (from_pair[1] >= 0) {
            close(from_pair[1]);
        }

        auto failed = ppp::tap::TapLinux::From(
            from_context, "from-tap", reinterpret_cast<void*>(static_cast<std::intptr_t>(-1)),
            htonl(0x0a000002), htonl(0x0a000001), htonl(0xffffff00), false, false);
        Check(failed == nullptr, "TapLinux::From rejects invalid fd");
    }

    {
        // A reply can fail while OnInput is running on the TAP strand. A
        // fatal write must not re-enter Finalize under the output lock.
        int reply_pair[2] = {-1, -1};
        Check(socketpair(AF_UNIX, SOCK_STREAM, 0, reply_pair) == 0, "reply socketpair created");
        auto reply_context = std::make_shared<boost::asio::io_context>();
        void* tun = reinterpret_cast<void*>(static_cast<std::intptr_t>(reply_pair[0]));
        auto reply_tap = ppp::tap::TapLinux::From(
            reply_context, "reply-tap", tun, htonl(0x0a000002), htonl(0x0a000001), htonl(0xffffff00), false, false);
        Check(reply_tap != nullptr, "reply TAP created");
        if (reply_tap) {
            bool rejected = false;
            reply_tap->SetPacketInput([&rejected](ppp::tap::ITap* sender, ppp::tap::ITap::PacketInputEventArgs&) noexcept {
                rejected = !sender->Output("r", 1);
                return true;
            });
            Check(reply_tap->Open(), "reply TAP opens");
            Check(shutdown(reply_pair[1], SHUT_RD) == 0, "peer refuses replies");
            Check(write(reply_pair[1], "q", 1) == 1, "peer sent request");
            Pump(*reply_context, 50);
            Check(rejected, "fatal write on input strand rejects reply");
            Check(!reply_tap->IsReady(), "fatal reply closes TAP");
            CloseTap(reply_tap, *reply_context);
        } else {
            close(reply_pair[0]);
        }
        close(reply_pair[1]);
    }

    {
        int race_pair[2] = {-1, -1};
        Check(socketpair(AF_UNIX, SOCK_STREAM, 0, race_pair) == 0, "concurrent From() socketpair created");
        auto race_context = std::make_shared<boost::asio::io_context>();
        void* tun = reinterpret_cast<void*>(static_cast<std::intptr_t>(race_pair[0]));
        auto race_tap = ppp::tap::TapLinux::From(
            race_context, "race-tap", tun, htonl(0x0a000002), htonl(0x0a000001), htonl(0xffffff00), false, false);
        Check(race_tap != nullptr && race_tap->IsReady(), "concurrent From() TAP is ready");
        if (race_tap) {
            Check(race_tap->Open(), "concurrent From() TAP opens");
            Pump(*race_context, 20);
            std::atomic<bool> stop_writer{false};
            std::thread writer([&]() {
                const char payload[] = "race-out";
                while (!stop_writer.load(std::memory_order_relaxed)) {
                    race_tap->Output(payload, static_cast<int>(sizeof(payload)));
                }
            });
            close(race_pair[1]);
            race_pair[1] = -1;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
            while (race_tap->IsReady() && std::chrono::steady_clock::now() < deadline) {
                Pump(*race_context, 5);
            }
            stop_writer.store(true, std::memory_order_relaxed);
            writer.join();
            Check(!race_tap->IsReady(), "concurrent EOF closes the From() TAP");
            g_watched_writes.store(0, std::memory_order_relaxed);
            g_watched_fd.store(race_pair[0], std::memory_order_relaxed);
            const char after_eof[] = "after-race";
            Check(!race_tap->Output(after_eof, static_cast<int>(sizeof(after_eof))),
                "concurrent Output fails after EOF");
            Check(g_watched_writes.load(std::memory_order_relaxed) == 0,
                "concurrent Output issues zero native writes after EOF");
            g_watched_fd.store(-1, std::memory_order_relaxed);
            CloseTap(race_tap, *race_context);
            race_tap.reset();
            Pump(*race_context, 10);
        }
        else {
            close(race_pair[0]);
        }
        if (race_pair[1] >= 0) {
            close(race_pair[1]);
        }
    }
#endif

    {
        int veth_pair[2] = {-1, -1};
        Check(socketpair(AF_UNIX, SOCK_STREAM, 0, veth_pair) == 0, "VEthernet socketpair created");
        Check(SetNonblock(veth_pair[0]) && SetNonblock(veth_pair[1]), "VEthernet socketpair nonblocking");
        auto veth_context = std::make_shared<boost::asio::io_context>();
        auto veth_tap = ppp::make_shared_object<SocketTap>(veth_context, veth_pair[0]);
        auto ethernet = ppp::make_shared_object<TestVEthernet>(veth_context, true);
        int ssmt = 1;
        ethernet->Ssmt(&ssmt);
        const bool opened = ethernet->Open(veth_tap);
        Check(!opened, "VEthernet::Open fails when ForkAllSsmt cannot bind a non-TapLinux device");
        Pump(*veth_context, 30);
        Check(!veth_tap->GetPacketInput(), "ForkAllSsmt failure clears the TAP packet callback");
        Check(!veth_tap->IsReady(), "ForkAllSsmt failure closes the TAP");
        ethernet->Dispose();
        Pump(*veth_context, 30);
        ethernet.reset();
        CloseTap(veth_tap, *veth_context);
        veth_tap.reset();
        Pump(*veth_context, 10);
        close(veth_pair[1]);
    }

    CloseTap(tap, *context);
    tap.reset();
    Pump(*context, 10);

    if (failures != 0) {
        return 1;
    }
    std::cout << "PASS: tap_core_socketpair_dst_test" << std::endl;
    return 0;
}
