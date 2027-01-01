// Minimal stubs for TAP / VEthernet standalone tests. Production ITap,
// TapLinux::From, VEthernet::Open, and ip_hdr::Parse stay real.
#include <ppp/stdafx.h>
#include <ppp/diagnostics/TelemetryFwd.h>
#include <ppp/ethernet/VEthernet.h>
#include <ppp/ethernet/VNetstack.h>
#include <ppp/net/Socket.h>
#include <ppp/net/packet/IPFragment.h>
#include <ppp/net/packet/IPFrame.h>
#include <ppp/threading/BufferswapAllocator.h>
#include <ppp/threading/Executors.h>
#include <ppp/threading/Timer.h>

#include <cstdarg>
#include <cstdio>
#include <fcntl.h>

#include <libtcpip/netstack.h>
#include <lwip/pbuf.h>

namespace ppp {
    bool RT = false;

    int64_t GetCurrentThreadId() noexcept {
        return 0;
    }

    void SetThreadPriorityToMaxLevel() noexcept {}

    bool SetThreadName(const char*) noexcept {
        return true;
    }

    namespace telemetry {
        void Log(Level, const char*, const char*, ...) noexcept {}
        void Count(const char*, int64_t) noexcept {}
        void Gauge(const char*, int64_t) noexcept {}
        void Histogram(const char*, int64_t) noexcept {}
    }

    namespace net {
        int Socket::GetDefaultTTL() noexcept {
            return 64;
        }

        bool Socket::Closestream(boost::asio::posix::stream_descriptor* stream) noexcept {
            if (NULLPTR == stream) {
                return false;
            }
            boost::system::error_code ec;
            if (stream->is_open()) {
                stream->cancel(ec);
                ec.clear();
                stream->close(ec);
            }
            return true;
        }

        bool Socket::SetNonblocking(int fd, bool nonblocking) noexcept {
            if (fd < 0) {
                return false;
            }
#if defined(_WIN32)
            (void)nonblocking;
            return true;
#else
            int flags = fcntl(fd, F_GETFL, 0);
            if (flags < 0) {
                return false;
            }
            if (nonblocking) {
                flags |= O_NONBLOCK;
            }
            else {
                flags &= ~O_NONBLOCK;
            }
            return fcntl(fd, F_SETFL, flags) == 0;
#endif
        }
    }

    namespace threading {
        uint64_t Executors::GetTickCount() noexcept {
            return 0;
        }

        std::shared_ptr<boost::asio::io_context> Executors::GetDefault() noexcept {
            return NULLPTR;
        }

        std::shared_ptr<boost::asio::io_context> Executors::GetCurrent(bool) noexcept {
            return NULLPTR;
        }

        Executors::Awaitable::Awaitable() noexcept = default;

        void Executors::Awaitable::Processed() noexcept {
            std::unique_lock<std::mutex> lock(mtx);
            processed = true;
            completed = true;
            cv.notify_one();
        }

        bool Executors::Awaitable::Await() noexcept {
            std::unique_lock<std::mutex> lock(mtx);
            cv.wait(lock, [this]() { return completed; });
            return processed;
        }

        void* BufferswapAllocator::Alloc(uint32_t) noexcept {
            return NULLPTR;
        }

        bool BufferswapAllocator::Free(const void*) noexcept {
            return false;
        }

        Timer::Timer() = default;
        Timer::~Timer() noexcept = default;
        void Timer::Dispose() noexcept {}

        std::shared_ptr<Timer> Timer::Timeout(
            const std::shared_ptr<boost::asio::io_context>&,
            int,
            const TimeoutEventHandler&) noexcept {
            return NULLPTR;
        }
    }

    namespace ethernet {
        VNetstack::VNetstack() noexcept = default;
        VNetstack::~VNetstack() noexcept = default;

        bool VNetstack::Open(bool, const int&) noexcept {
            return true;
        }

        void VNetstack::Release() noexcept {}

        bool VNetstack::Input(ip_hdr*, tcp_hdr*, int) noexcept {
            return false;
        }

        bool VNetstack::Update(uint64_t) noexcept {
            return true;
        }

        int VNetstack::LwIpBeginAccept(
            boost::asio::ip::tcp::endpoint&,
            boost::asio::ip::tcp::endpoint&,
            uint32_t,
            uint32_t,
            uint16_t) noexcept {
            return 0;
        }

        uint64_t VNetstack::GetMaxConnectTimeout() noexcept { return 0; }
        uint64_t VNetstack::GetMaxFinalizeTimeout() noexcept { return 0; }
        uint64_t VNetstack::GetMaxEstablishedTimeout() noexcept { return 0; }
    }

    namespace net {
        namespace packet {
            bool IPFragment::Input(const std::shared_ptr<IPFrame>&) noexcept {
                return false;
            }

            bool IPFragment::Output(const IPFrame*) noexcept {
                return false;
            }

            int IPFragment::Update(uint64_t) noexcept {
                return 0;
            }

            void IPFragment::Release() noexcept {}

            void IPFragment::OnInput(PacketInputEventArgs&) noexcept {}
            void IPFragment::OnOutput(PacketOutputEventArgs&) noexcept {}

            std::shared_ptr<IPFrame> IPFrame::Parse(
                const std::shared_ptr<ppp::threading::BufferswapAllocator>&,
                const void*,
                int) noexcept {
                return NULLPTR;
            }
        }
    }

}

namespace lwip {
    LIBTCPIP_IPV4_OUTPUT netstack::output;
    LIBTCPIP_CLOSED_EVENT netstack::closed;
    LIBTCPIP_ACCEPT_EVENT netstack::accept;
    uint32_t netstack::IP = 0;
    uint32_t netstack::GW = 0;
    uint32_t netstack::MASK = 0;
    int netstack::Localhost = 0;
    std::shared_ptr<boost::asio::io_context> netstack::Executor;

    bool netstack::open() noexcept {
        return true;
    }

    void netstack::close() noexcept {}

    void netstack::close(const LIBTCPIP_CLOSED_EVENT& event) noexcept {
        if (event) {
            event();
        }
    }

    bool netstack::wait_closed() noexcept {
        return true;
    }

    bool netstack::input(const void*, int) noexcept {
        return false;
    }

    bool netstack::input(struct pbuf*) noexcept {
        return false;
    }

    pbuf* netstack_pbuf_copy(const void*, int) noexcept {
        return NULLPTR;
    }

    void netstack_pbuf_free(pbuf*) noexcept {}
}
