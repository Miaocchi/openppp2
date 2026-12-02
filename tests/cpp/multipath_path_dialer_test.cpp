#define BOOST_TEST_MODULE multipath_path_dialer_test
#include <boost/test/included/unit_test.hpp>

#include "multipath_test_certificate.h"

#include <ppp/app/multipath/PathDialer.h>
#include <ppp/configurations/AppConfiguration.h>
#include <ppp/configurations/MultipathConfiguration.h>
#include <ppp/coroutines/YieldContext.h>
#include <ppp/transmissions/IWebsocketTransmission.h>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

namespace {
namespace asio = boost::asio;
using tcp = asio::ip::tcp;
using namespace std::chrono_literals;

int GetIntOption(int handle, int level, int name) noexcept {
#if defined(_WIN32)
    int value = 0;
    int length = sizeof(value);
    if (::getsockopt(static_cast<SOCKET>(handle), level, name,
            reinterpret_cast<char*>(&value), &length) == SOCKET_ERROR) {
        return -1;
    }
    return value;
#else
    int value = 0;
    socklen_t length = sizeof(value);
    if (::getsockopt(handle, level, name, &value, &length) == -1) {
        return -1;
    }
    return value;
#endif
}

bool WaitFor(const std::function<bool()>& predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return predicate();
}

#if defined(__linux__)
class TestTcpTransmission final : public ppp::transmissions::ITransmission {
public:
    TestTcpTransmission(const ContextPtr& context, const StrandPtr& strand,
        const AppConfigurationPtr& configuration, const std::shared_ptr<tcp::socket>& socket)
        : ITransmission(context, strand, configuration), socket_(socket) {}

    bool ShiftToScheduler() noexcept override { return false; }
    tcp::endpoint GetRemoteEndPoint() noexcept override {
        boost::system::error_code error;
        return socket_->remote_endpoint(error);
    }

protected:
    std::shared_ptr<ppp::Byte> DoReadBytes(YieldContext&, int) noexcept override { return nullptr; }
    bool DoWriteBytes(std::shared_ptr<ppp::Byte>, int, int,
        const AsynchronousWriteBytesCallback&) noexcept override { return false; }

private:
    std::shared_ptr<tcp::socket> socket_;
};
#endif

void CheckStalledUpgrade(const multipath_test::EphemeralCa* certificate) {
    using namespace ppp::app::multipath;
    using ppp::coroutines::YieldContext;
    using ppp::transmissions::ISslWebsocketTransmission;
    using ppp::transmissions::IWebsocketTransmission;
    auto context = std::make_shared<asio::io_context>();
    auto strand = std::make_shared<ppp::threading::Executors::Strand>(asio::make_strand(*context));
    auto configuration = std::make_shared<ppp::configurations::AppConfiguration>();
    auto server_configuration = std::make_shared<ppp::configurations::AppConfiguration>();
    configuration->tcp.connect.timeout = server_configuration->tcp.connect.timeout = 5;
    if (certificate) {
        server_configuration->websocket.ssl.certificate_file = certificate->CertificateFile();
        server_configuration->websocket.ssl.certificate_key_file = certificate->KeyFile();
        server_configuration->websocket.ssl.certificate_chain_file = certificate->CertificateFile();
    }

    const auto make_transmission = [&](const PathDialer::SocketPtr& socket, bool client)
        -> PathDialer::TransmissionPtr {
        const auto& config = client ? configuration : server_configuration;
        if (certificate) {
            auto wss = std::make_shared<ISslWebsocketTransmission>(context, strand, socket, config);
            wss->HttpHost = wss->Host = "localhost";
            wss->TlsServerName = "localhost";
            wss->ForceVerifyPeer = client;
            wss->Path = "/multipath";
            return wss;
        }
        auto ws = std::make_shared<IWebsocketTransmission>(context, strand, socket, config);
        ws->Host = "localhost";
        ws->Path = "/multipath";
        return ws;
    };

    const auto loopback = asio::ip::address_v4::loopback();
    tcp::acceptor stalled(*context, tcp::endpoint(loopback, 0));
    tcp::acceptor healthy(*context, tcp::endpoint(loopback, 0));
    const auto stalled_endpoint = stalled.local_endpoint();
    const auto healthy_endpoint = healthy.local_endpoint();
    tcp::socket stalled_peer(*context);
    stalled.async_accept(stalled_peer, [](const boost::system::error_code&) {});
    auto healthy_peer = std::make_shared<tcp::socket>(*strand);
    bool server_upgraded = false;
    bool server_spawned = false;
    healthy.async_accept(*healthy_peer, [&](const boost::system::error_code& error) {
        if (error) return;
        auto transmission = make_transmission(healthy_peer, false);
        server_spawned = YieldContext::Spawn(nullptr, *context, strand.get(),
            [&, transmission](YieldContext& y) noexcept {
                if (certificate) {
                    server_upgraded = std::static_pointer_cast<ISslWebsocketTransmission>(
                        transmission)->UpgradeOnly(false, y);
                }
                else {
                    server_upgraded = std::static_pointer_cast<IWebsocketTransmission>(
                        transmission)->UpgradeOnly(false, y);
                }
            });
    });

    bool timed_out = false;
    auto attempt = PathAttempt::Start(context, strand, 3000, [&]() noexcept { timed_out = true; });
    BOOST_REQUIRE(attempt);
    PathDialer::TransmissionPtr winner;
    std::shared_ptr<void> lease;
    std::vector<std::weak_ptr<void>> leases;
    auto elapsed = 0ms;
    BOOST_REQUIRE(YieldContext::Spawn(nullptr, *context, strand.get(), [&](YieldContext& y) noexcept {
        const auto started = std::chrono::steady_clock::now();
        winner = PathDialer::ConnectResolved(context, strand, configuration, {}, attempt,
            {stalled_endpoint, healthy_endpoint},
            [&](const asio::ip::address&, std::shared_ptr<void>& lifetime) {
                lifetime = std::make_shared<int>(1);
                leases.emplace_back(lifetime);
                return true;
            }, {},
            [&](const ppp::configurations::MultipathConfiguration::Path&, const PathDialer::SocketPtr& socket) {
                return make_transmission(socket, true);
            }, y);
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);
        lease = attempt->TakeLifetime();
        attempt->Complete();
        boost::system::error_code ignored;
        stalled.cancel(ignored);
        healthy.cancel(ignored);
    }));
    context->run();

    BOOST_TEST(!timed_out);
    BOOST_REQUIRE(winner);
    BOOST_TEST(server_spawned);
    BOOST_TEST(server_upgraded);
    BOOST_TEST((winner->GetRemoteEndPoint() == healthy_endpoint));
    BOOST_TEST(elapsed.count() >= 240);
    BOOST_TEST(elapsed.count() < 2500);
    BOOST_REQUIRE_EQUAL(leases.size(), 2);
    BOOST_TEST(leases[0].expired());
    BOOST_TEST(!leases[1].expired());
    lease.reset();
    BOOST_TEST(leases[1].expired());

    // Inspect the actual peer after draining close handlers. A moved-from
    // client socket alone cannot show that the upgrade started or was closed.
    BOOST_REQUIRE(stalled_peer.is_open());
    stalled_peer.non_blocking(true);
    char buffer[1024];
    std::string request;
    boost::system::error_code error;
    while (!error) {
        const auto length = stalled_peer.read_some(asio::buffer(buffer), error);
        request.append(buffer, length);
    }
    BOOST_TEST((error == asio::error::eof || error == asio::error::connection_reset));
    if (certificate) {
        BOOST_REQUIRE(!request.empty());
        BOOST_TEST(static_cast<unsigned char>(request.front()) == 0x16); // TLS handshake record.
    }
    else {
        BOOST_TEST(request.find("GET /multipath HTTP/1.1") == 0);
    }
}
}

// The multipath dialer builds its own TCP socket instead of going through the
// primary NewAsynchronousSocket() helper.  It must still apply the configured
// TCP window overrides and transport options before connect, otherwise
// multipath carriers run with kernel defaults while the main link does not.
BOOST_AUTO_TEST_CASE(connect_applies_primary_tcp_socket_options) {
    constexpr int window = 64 * 1024;

    auto context = std::make_shared<asio::io_context>();
    auto guard = asio::make_work_guard(*context);
    tcp::acceptor acceptor(*context, tcp::endpoint(asio::ip::address_v4::loopback(), 0));
    auto peer = std::make_shared<tcp::socket>(*context);
    acceptor.async_accept(*peer, [](const boost::system::error_code&) noexcept {});

    auto configuration = std::make_shared<ppp::configurations::AppConfiguration>();
    configuration->tcp.cwnd = window;
    configuration->tcp.rwnd = window;
    configuration->tcp.turbo = true;
    configuration->tcp.fast_open = false;

    ppp::configurations::MultipathConfiguration::Path path;
    path.id = "dialer-options";
    path.transport = "tcp";
    path.connect_host = "127.0.0.1";
    path.port = acceptor.local_endpoint().port();

    auto strand = std::make_shared<ppp::threading::Executors::Strand>(asio::make_strand(*context));
    auto attempt = ppp::app::multipath::PathAttempt::Start(context, strand, 5000, []() noexcept {});
    BOOST_REQUIRE(attempt);

    std::atomic<bool> captured{false};
    std::atomic<int> sndbuf{0};
    std::atomic<int> rcvbuf{0};
    std::atomic<int> nodelay{0};
    std::atomic<int> keepalive{0};
    std::atomic<bool> finished{false};

    const bool spawned = ppp::coroutines::YieldContext::Spawn(nullptr, *context, strand.get(),
        [&](ppp::coroutines::YieldContext& y) noexcept {
            const ppp::app::multipath::PathDialer::TransmissionFactory factory =
                [&](const ppp::configurations::MultipathConfiguration::Path&,
                    const ppp::app::multipath::PathDialer::SocketPtr& socket) noexcept
                    -> ppp::app::multipath::PathDialer::TransmissionPtr {
                    if (socket && socket->is_open()) {
                        const int handle = socket->native_handle();
                        sndbuf.store(GetIntOption(handle, SOL_SOCKET, SO_SNDBUF));
                        rcvbuf.store(GetIntOption(handle, SOL_SOCKET, SO_RCVBUF));
                        nodelay.store(GetIntOption(handle, IPPROTO_TCP, TCP_NODELAY));
                        keepalive.store(GetIntOption(handle, SOL_SOCKET, SO_KEEPALIVE));
                        captured.store(true);
                    }
                    return nullptr;
                };
            ppp::app::multipath::PathDialer::Connect(context, strand, configuration, path, attempt,
                ppp::app::multipath::PathDialer::AddressLeaseAcquire(),
                ppp::app::multipath::PathDialer::Protector(),
                factory, y);
            finished.store(true);
        });

    std::thread runner;
    if (spawned) {
        runner = std::thread([context]() noexcept { context->run(); });
    }
    const bool completed = spawned && WaitFor([&]() { return finished.load(); });

    guard.reset();
    context->stop();
    if (runner.joinable()) {
        runner.join();
    }

    BOOST_REQUIRE(spawned);
    BOOST_REQUIRE(completed);
    BOOST_TEST(captured.load());
    BOOST_TEST(nodelay.load() == 1);
    BOOST_TEST(keepalive.load() == 1);
    BOOST_TEST(sndbuf.load() >= window);
    BOOST_TEST(rcvbuf.load() >= window);
}

#if defined(__linux__)
BOOST_AUTO_TEST_CASE(stalled_first_tcp_address_yields_to_the_second_and_releases_its_lease) {
    using namespace ppp::app::multipath;
    auto context = std::make_shared<asio::io_context>();
    auto strand = std::make_shared<ppp::threading::Executors::Strand>(asio::make_strand(*context));
    auto configuration = std::make_shared<ppp::configurations::AppConfiguration>();

    const auto loopback = asio::ip::address_v4::loopback();
    tcp::acceptor stalled(*context);
    stalled.open(tcp::v4());
    stalled.bind(tcp::endpoint(loopback, 0));
    stalled.listen(0);
    tcp::socket filler(*context);
    filler.connect(stalled.local_endpoint()); // Occupy the sole accept queue entry.
    tcp::acceptor healthy(*context, tcp::endpoint(loopback, 0));
    const auto healthy_endpoint = healthy.local_endpoint();

    auto attempt = PathAttempt::Start(context, strand, 3000, {});
    BOOST_REQUIRE(attempt);
    PathDialer::TransmissionPtr winner;
    std::shared_ptr<void> lease;
    std::vector<std::weak_ptr<void>> leases;
    std::vector<std::shared_ptr<tcp::socket>> sockets;
    auto elapsed = 0ms;
    BOOST_REQUIRE(ppp::coroutines::YieldContext::Spawn(nullptr, *context, strand.get(),
        [&](ppp::coroutines::YieldContext& y) noexcept {
            const auto started = std::chrono::steady_clock::now();
            winner = PathDialer::ConnectResolved(context, strand, configuration, {}, attempt,
                {stalled.local_endpoint(), healthy_endpoint},
                [&](const asio::ip::address&, std::shared_ptr<void>& lifetime) {
                    lifetime = std::make_shared<int>(1);
                    leases.emplace_back(lifetime);
                    return true;
                },
                [&](const PathDialer::SocketPtr& socket, const tcp::endpoint&,
                    ppp::coroutines::YieldContext&) {
                    sockets.push_back(socket);
                    return true;
                },
                [&](const ppp::configurations::MultipathConfiguration::Path&, const PathDialer::SocketPtr& socket) {
                    return std::make_shared<TestTcpTransmission>(context, strand, configuration, socket);
                }, y);
            elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
            lease = attempt->TakeLifetime();
            attempt->Complete();
        }));
    context->run();

    BOOST_REQUIRE(winner);
    BOOST_TEST((winner->GetRemoteEndPoint() == healthy_endpoint));
    BOOST_TEST(elapsed.count() >= 240);
    BOOST_TEST(elapsed.count() < 2500);
    BOOST_REQUIRE_EQUAL(sockets.size(), 2);
    BOOST_TEST(!sockets[0]->is_open());
    BOOST_TEST(sockets[1]->is_open());
    BOOST_REQUIRE_EQUAL(leases.size(), 2);
    BOOST_TEST(leases[0].expired());
    BOOST_TEST(!leases[1].expired());
    lease.reset();
    BOOST_TEST(leases[1].expired());
}
#endif

BOOST_AUTO_TEST_CASE(stalled_http_upgrade_yields_to_the_second_address) {
    CheckStalledUpgrade(nullptr);
}

BOOST_AUTO_TEST_CASE(stalled_tls_handshake_yields_to_the_second_address) {
    const multipath_test::EphemeralCa certificate;
    CheckStalledUpgrade(&certificate);
}
