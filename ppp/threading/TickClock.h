#pragma once

/**
 * @file TickClock.h
 * @brief Shared monotonic millisecond clock and one-shot timer seam.
 *
 * Production VMUX already reads time through Executors::GetTickCount(), which
 * wraps ppp::GetTickCount() (steady_clock milliseconds). That source is not
 * injectable. PolicyUpdateClock is a separate wall-clock abstraction for the
 * policy updater and is not used on the VMUX hot path.
 *
 * TickClock / TickTimer are the shared seam: production defaults to the
 * existing tick and boost::asio::steady_timer; tests supply a fake clock and
 * a manually fired timer. A null clock pointer keeps the production hot path
 * on Executors::GetTickCount() with one predictable branch.
 */

#include <cstdint>
#include <functional>

namespace ppp::threading {

class TickClock {
public:
    virtual ~TickClock() = default;
    virtual std::uint64_t NowMs() const noexcept = 0;
};

class TickTimer {
public:
    using Callback = std::function<void()>;

    virtual ~TickTimer() = default;
    virtual void Cancel() noexcept = 0;
    virtual bool Arm(std::uint64_t delay_ms, Callback callback) noexcept = 0;
};

} // namespace ppp::threading
