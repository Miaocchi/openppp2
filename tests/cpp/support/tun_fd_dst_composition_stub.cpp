// Composition stubs for the TUN-fd DST harness.
//
// ppp/stdafx.cpp wires global bootstrap to DNS, ICMP, HTTP proxy, and related
// runtime entry points. The DST binary exercises the real TAP/VEthernet/lwIP
// packet path and does not start those control-plane services.
//
// References:
// - docs/development/TESTING.md, standalone tests/cpp suite: focused
//   executables without configuring the full native runtime.
// - docs/architecture/PACKET_LIFECYCLE.md: this binary stops at the
//   VEthernet/ITap packet path and does not start exchanger transport.

#include <ppp/stdafx.h>
#include <ppp/net/asio/vdns.h>

namespace ppp {
    namespace app {
        namespace client {
            namespace proxys {
                void VEthernetHttpProxyConnection_cctor() noexcept {}
            }
        }
    }

    namespace net {
        namespace asio {
            namespace vdns {
                std::atomic<bool> enabled{false};
                std::atomic<int> ttl{0};
                IPEndPointVectorPtr servers;

                void vdns_ctor() noexcept {}
                void UpdateAsync() noexcept {}
                bool ResolveAsync(
                    boost::asio::io_context&,
                    const char*,
                    int,
                    const ppp::vector<boost::asio::ip::udp::endpoint>&,
                    const ppp::function<void(const boost::asio::ip::address&)>&) noexcept {
                    return false;
                }
            }

            void InternetControlMessageProtocol_DoEvents() noexcept {}
        }
    }
}
