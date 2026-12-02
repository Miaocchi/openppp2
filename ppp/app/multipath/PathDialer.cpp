#include <ppp/app/multipath/PathDialer.h>

#include <ppp/net/Socket.h>
#include <ppp/diagnostics/TelemetryFwd.h>
#include <ppp/threading/Executors.h>
#include <ppp/coroutines/asio/asio.h>
#include <ppp/transmissions/IWebsocketTransmission.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <string>

namespace ppp::app::multipath {
    PathAttempt::PathAttempt(const ContextPtr& context, const StrandPtr& strand) noexcept {
        timer_ = strand
            ? ppp::make_shared_object<boost::asio::steady_timer>(*strand)
            : (context ? ppp::make_shared_object<boost::asio::steady_timer>(*context) : nullptr);
    }

    std::shared_ptr<PathAttempt> PathAttempt::Start(
        const ContextPtr& context, const StrandPtr& strand, std::uint32_t timeout_ms,
        const ppp::function<void()>& on_timeout) noexcept {
        if (!context || timeout_ms == 0) {
            return nullptr;
        }
        std::shared_ptr<PathAttempt> attempt;
        try { attempt.reset(new PathAttempt(context, strand)); }
        catch (...) { return nullptr; }
        if (!attempt || !attempt->timer_) {
            return nullptr;
        }
        attempt->on_timeout_ = on_timeout;
        attempt->timer_->expires_after(std::chrono::milliseconds(timeout_ms));
        attempt->timer_->async_wait([attempt](const boost::system::error_code& ec) noexcept {
            if (ec || !attempt->active_.exchange(false, std::memory_order_acq_rel)) {
                return;
            }
            attempt->CancelResources();
            auto on_timeout = std::move(attempt->on_timeout_);
            if (on_timeout) {
                try { on_timeout(); }
                catch (...) {}
            }
        });
        return attempt;
    }

    PathAttempt::~PathAttempt() noexcept {
        Complete();
    }

    bool PathAttempt::AddCancel(const ppp::function<void()>& cancel) noexcept {
        if (!cancel) {
            return IsActive();
        }
        bool cancel_now = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (active_.load(std::memory_order_acquire)) {
                try { cancellations_.emplace_back(cancel); }
                catch (...) { cancel_now = true; }
            }
            else {
                cancel_now = true;
            }
        }
        if (cancel_now) {
            try { cancel(); }
            catch (...) {}
            return false;
        }
        return true;
    }

    bool PathAttempt::AddLifetime(const std::shared_ptr<void>& lifetime) noexcept {
        if (!lifetime) {
            return IsActive();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_.load(std::memory_order_acquire)) {
            return false;
        }
        try { lifetimes_.emplace_back(lifetime); }
        catch (...) { return false; }
        return true;
    }

    std::shared_ptr<void> PathAttempt::TakeLifetime() noexcept {
        std::vector<std::shared_ptr<void>> lifetimes;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lifetimes.swap(lifetimes_);
        }
        if (lifetimes.empty()) {
            return nullptr;
        }
        try {
            return std::static_pointer_cast<void>(
                ppp::make_shared_object<std::vector<std::shared_ptr<void>>>(std::move(lifetimes)));
        }
        catch (...) {
            return nullptr;
        }
    }

    void PathAttempt::CancelResources() noexcept {
        std::vector<ppp::function<void()>> cancellations;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cancellations.swap(cancellations_);
        }
        for (const auto& cancel : cancellations) {
            if (cancel) {
                try { cancel(); }
                catch (...) {}
            }
        }
    }

    void PathAttempt::Complete() noexcept {
        if (!active_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        if (timer_) {
            try { timer_->cancel(); }
            catch (...) {}
        }
        std::lock_guard<std::mutex> lock(mutex_);
        cancellations_.clear();
        lifetimes_.clear();
        on_timeout_ = {};
    }

    PathDialer::TransmissionPtr PathDialer::Connect(
        const ContextPtr& context,
        const StrandPtr& strand,
        const std::shared_ptr<ppp::configurations::AppConfiguration>& configuration,
        const ppp::configurations::MultipathConfiguration::Path& path,
        const std::shared_ptr<PathAttempt>& attempt,
        const AddressLeaseAcquire& acquire_address,
        const Protector& protect,
        const TransmissionFactory& create_transmission,
        ppp::coroutines::YieldContext& y) noexcept {
        if (!context || !configuration || path.connect_host.empty() || path.port < 1 || path.port > 65535 ||
            !create_transmission || !attempt || !attempt->IsActive()) {
            return nullptr;
        }

        const auto dns_started = std::chrono::steady_clock::now();
        std::shared_ptr<boost::asio::ip::tcp::resolver> resolver = strand
            ? ppp::make_shared_object<boost::asio::ip::tcp::resolver>(*strand)
            : ppp::make_shared_object<boost::asio::ip::tcp::resolver>(*context);
        if (!resolver) {
            return nullptr;
        }
        if (!attempt->AddCancel([resolver]() noexcept { resolver->cancel(); })) {
            return nullptr;
        }
        const std::string service = std::to_string(path.port);
        using ResolveResults = boost::asio::ip::tcp::resolver::results_type;
        auto resolve_results = ppp::make_shared_object<ResolveResults>();
        auto resolve_state = ppp::make_shared_object<std::atomic_int>(0);
        if (!resolve_results || !resolve_state) {
            return nullptr;
        }
        const auto anchor = y.Arm();
        if (!anchor || !attempt->AddCancel([resolver, resolve_state, anchor]() noexcept {
                resolver->cancel();
                int expected = 0;
                if (resolve_state->compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) {
                    anchor.R();
                }
            })) {
            return nullptr;
        }
        try {
            resolver->async_resolve(path.connect_host, service,
                [resolve_results, resolve_state, anchor](const boost::system::error_code& ec,
                    const ResolveResults& results) noexcept {
                    int expected = 0;
                    if (!resolve_state->compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
                        return;
                    }
                    if (!ec) {
                        *resolve_results = results;
                    }
                    anchor.R();
                });
        }
        catch (...) {
            int expected = 0;
            if (resolve_state->compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) {
                anchor.R();
            }
        }
        y.Suspend(anchor);
        if (resolve_state->load(std::memory_order_acquire) != 1 || !attempt->IsActive()) {
            return nullptr;
        }

        using Clock = std::chrono::steady_clock;
        ppp::telemetry::Histogram("multipath.dial.dns_ms",
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - dns_started).count());
        Endpoints endpoints;
        try {
            for (const auto& resolved : *resolve_results) {
                const auto endpoint = resolved.endpoint();
                if (std::find(endpoints.begin(), endpoints.end(), endpoint) == endpoints.end()) {
                    endpoints.push_back(endpoint);
                }
                if (endpoints.size() == 16) break;
            }
        }
        catch (...) { return nullptr; }
        return ConnectResolved(context, strand, configuration, path, attempt, std::move(endpoints),
            acquire_address, protect, create_transmission, y);
    }

    PathDialer::TransmissionPtr PathDialer::ConnectResolved(
        const ContextPtr& context, const StrandPtr& strand,
        const std::shared_ptr<ppp::configurations::AppConfiguration>& configuration,
        const ppp::configurations::MultipathConfiguration::Path& path,
        const std::shared_ptr<PathAttempt>& attempt, Endpoints endpoints,
        const AddressLeaseAcquire& acquire_address, const Protector& protect,
        const TransmissionFactory& create_transmission, ppp::coroutines::YieldContext& y) noexcept {
        if (!context || !configuration || !attempt || !attempt->IsActive() ||
            !create_transmission || endpoints.empty()) return nullptr;

        using Clock = std::chrono::steady_clock;
        using YieldContext = ppp::coroutines::YieldContext;
        constexpr auto stagger = std::chrono::milliseconds(250);
        if (endpoints.size() > 16) endpoints.resize(16);
        if (endpoints.size() > 2) {
            auto second = endpoints.begin() + 1;
            auto other_family = std::find_if(second, endpoints.end(), [&](const auto& endpoint) {
                return endpoint.protocol() != endpoints.front().protocol();
            });
            if (other_family != endpoints.end()) std::rotate(second, other_family, other_family + 1);
        }

        // The parent prepares sockets. Each candidate publishes TCP and upgrade
        // completions independently so a pending upgrade cannot stall dialing.
        struct Wake final {
            std::mutex mutex;
            YieldContext::Anchor anchor;

            void Notify() noexcept {
                YieldContext::Anchor waiting;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    waiting = anchor;
                }
                waiting.R();
            }
        };
        enum class Result { Connecting, Connected, Upgrading, Ready, Failed, Cancelled };
        struct Candidate final {
            SocketPtr socket;
            std::shared_ptr<void> lease;
            std::shared_ptr<std::atomic<Result>> result;
            TransmissionPtr transmission;

            void Cancel() noexcept {
                if (result) result->store(Result::Cancelled, std::memory_order_release);
                if (transmission) transmission->Dispose();
                if (socket) ppp::net::Socket::Closesocket(socket);
                *this = {};
            }
        };
        std::array<Candidate, 2> candidates;
        const auto wake = ppp::make_shared_object<Wake>();
        const auto timer = strand ? ppp::make_shared_object<boost::asio::steady_timer>(*strand)
            : ppp::make_shared_object<boost::asio::steady_timer>(*context);
        if (!wake || !timer || !attempt->AddCancel([wake]() noexcept { wake->Notify(); })) return nullptr;

        const auto begin = [&](const boost::asio::ip::tcp::endpoint& endpoint, Candidate& candidate) noexcept {
            Candidate pending;
            if (acquire_address && !acquire_address(endpoint.address(), pending.lease)) return false;
            pending.socket = strand ? ppp::make_shared_object<Socket>(*strand)
                : ppp::make_shared_object<Socket>(*context);
            pending.result = ppp::make_shared_object<std::atomic<Result>>(Result::Connecting);
            if (!pending.socket || !pending.result) return false;
            const auto& socket = pending.socket;
            const std::weak_ptr<Socket> weak_socket = socket;
            if (!attempt->AddCancel([weak_socket]() noexcept {
                if (auto socket = weak_socket.lock()) ppp::net::Socket::Closesocket(socket);
            })) return false;

            boost::system::error_code ec;
            socket->open(endpoint.protocol(), ec);
            if (ec) return false;
            ppp::net::Socket::SetWindowSizeIfNotZero(
                socket->native_handle(), configuration->tcp.cwnd, configuration->tcp.rwnd);
            ppp::net::Socket::AdjustSocketOptional(*socket, endpoint.address().is_v4(),
                configuration->tcp.fast_open, configuration->tcp.turbo || configuration->mux.intent.enabled);
            if ((protect && !protect(socket, endpoint, y)) || !attempt->IsActive()) return false;

            const auto started = Clock::now();
            try {
                socket->async_connect(endpoint, [wake, result = pending.result, started](
                    const boost::system::error_code& error) noexcept {
                    if (error != boost::asio::error::operation_aborted) {
                        ppp::telemetry::Histogram("multipath.dial.tcp_ms",
                            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count());
                    }
                    auto expected = Result::Connecting;
                    if (result->compare_exchange_strong(expected, error ? Result::Failed : Result::Connected)) {
                        wake->Notify();
                    }
                });
            }
            catch (...) { return false; }
            candidate = std::move(pending);
            return true;
        };

        const auto start_upgrade = [&](Candidate& candidate) noexcept {
            candidate.transmission = create_transmission(path, candidate.socket);
            if (!candidate.transmission) return Result::Failed;
            const std::weak_ptr<ppp::transmissions::ITransmission> weak_transmission = candidate.transmission;
            if (!attempt->AddCancel([weak_transmission]() noexcept {
                if (auto transmission = weak_transmission.lock()) transmission->Dispose();
            })) return Result::Failed;

            auto ws = std::dynamic_pointer_cast<ppp::transmissions::IWebsocketTransmission>(candidate.transmission);
            auto wss = std::dynamic_pointer_cast<ppp::transmissions::ISslWebsocketTransmission>(candidate.transmission);
            if (!ws && !wss) return Result::Ready;

            candidate.result->store(Result::Upgrading, std::memory_order_release);
            const bool spawned = YieldContext::Spawn(configuration->GetBufferAllocator().get(),
                *context, strand.get(), [ws, wss, wake, result = candidate.result](
                    YieldContext& upgrade_y) noexcept {
                    if (result->load(std::memory_order_acquire) != Result::Upgrading) return;
                    const auto started = Clock::now();
                    const bool ok = ws ? ws->UpgradeOnly(true, upgrade_y) : wss->UpgradeOnly(true, upgrade_y);
                    auto expected = Result::Upgrading;
                    if (result->compare_exchange_strong(expected, ok ? Result::Ready : Result::Failed)) {
                        ppp::telemetry::Histogram("multipath.dial.upgrade_ms",
                            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count());
                        wake->Notify();
                    }
                });
            return spawned ? Result::Upgrading : Result::Failed;
        };

        std::size_t next = 0;
        auto next_launch = Clock::time_point::min();
        TransmissionPtr winner;
        while (attempt->IsActive()) {
            // Consume completed attempts before launching any more sockets.
            for (auto& candidate : candidates) {
                if (!candidate.result) continue;
                auto result = candidate.result->load(std::memory_order_acquire);
                if (result == Result::Connected) result = start_upgrade(candidate);
                if (result == Result::Connecting || result == Result::Upgrading) continue;
                if (result == Result::Ready && attempt->AddLifetime(candidate.lease)) {
                    winner = std::move(candidate.transmission);
                    candidate = {};
                    break;
                }
                candidate.Cancel();
                next_launch = Clock::time_point::min();
                if (!attempt->IsActive()) break;
            }
            if (winner || !attempt->IsActive()) break;

            auto free = std::find_if(candidates.begin(), candidates.end(),
                [](const Candidate& candidate) { return !candidate.result; });
            const bool can_launch = free != candidates.end() && next < endpoints.size();
            if (can_launch && Clock::now() >= next_launch) {
                if (begin(endpoints[next++], *free)) next_launch = Clock::now() + stagger;
                continue;
            }
            if (!can_launch && !candidates[0].result && !candidates[1].result) break;

            const auto waiting = y.Arm();
            if (!waiting) break;
            {
                std::lock_guard<std::mutex> lock(wake->mutex);
                wake->anchor = waiting;
            }
            // A completion may have arrived before the anchor was published.
            if (!attempt->IsActive() || std::any_of(candidates.begin(), candidates.end(),
                [](const Candidate& candidate) {
                    if (!candidate.result) return false;
                    const auto result = candidate.result->load(std::memory_order_acquire);
                    return result != Result::Connecting && result != Result::Upgrading;
                })) {
                continue;
            }
            if (can_launch) {
                timer->expires_at(next_launch);
                timer->async_wait([waiting](const boost::system::error_code& ec) noexcept {
                    if (!ec) waiting.R();
                });
            }
            y.Suspend(waiting);
            if (can_launch) ppp::net::Socket::Cancel(*timer);
        }
        for (auto& candidate : candidates) candidate.Cancel();
        return winner;
    }
}
