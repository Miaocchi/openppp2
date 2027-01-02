/**
 * Deterministic simulation test for production VMUX reliability and
 * multipath path-manager / scheduler components.
 *
 * Invariants (implementation-independent):
 * 1. Reliable streams deliver offered bytes intact, in order, without
 *    duplication. Sources: RFC 9293 §2.2 (TCP byte stream);
 *    docs/design/MULTIPATH_DESIGN_CN.md §11 (逐字节一致且无重复交付);
 *    docs/reference/VMUX_VALIDATION.md "Reliability sub-protocol"
 *    (original sequence re-injection; duplicates dropped);
 *    GitHub issue #156 (six-flow integrity held even when throughput missed).
 * 2. Retransmit, reorder, ACK-range, connect, and receive-queue state stay
 *    bounded. Sources: docs/reference/VMUX_VALIDATION.md "Receive
 *    backpressure" and "Send backpressure";
 *    docs/reference/configuration/mux.md reliability.rtx.bytes,
 *    flow.reorder.bytes, congestions;
 *    docs/design/MUX_RELIABILITY_FEC_DESIGN_CN.md §§3,6,7;
 *    docs/design/MULTIPATH_DESIGN_CN.md §7.
 * 3. After faults stop, transfers complete within a simulated-time bound.
 *    Sources: docs/reference/VMUX_VALIDATION.md carrier-exit re-injection;
 *    docs/design/MULTIPATH_DESIGN_CN.md §1 and §6 (single-path failure is
 *    isolated; failed paths back off and rejoin);
 *    GitHub issue #162 (healthy paths must survive another path's
 *    network_unavailable).
 * 4. Teardown releases retransmit, reorder, path-manager, and carrier
 *    write state. Sources: docs/design/MULTIPATH_DESIGN_CN.md §6
 *    (cancel releases sockets and timers);
 *    docs/reference/VMUX_VALIDATION.md carrier exit retires the link.
 * 5. One seed owns time, delivery order, delay, reordering, duplication,
 *    and carrier failure/recovery. The same seed is run twice and the
 *    event traces must match. No wall-clock sleep is used.
 *
 * vmux_net is not driven here: vmux_net::now_tick() reads
 * Executors::GetTickCount(), reliability_timer_ is a wall-clock
 * boost::asio::steady_timer, and the type links through openppp2_lib.
 * The missing seam is an injectable clock for now_tick() and the
 * reliability timer, plus a root-linked FakeMuxTransport like
 * tests/cpp/vmux_net_churn_integration_test.cpp.
 *
 * Environment:
 *   OPENPPP2_VMUX_DST_SEED   run only this seed
 *   OPENPPP2_VMUX_DST_SEEDS  number of sweep seeds (default 48)
 */

#include "support/VmuxMultipathDstLab.h"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Report(const ppp::test::dst::RunResult& result, const char* label) {
    if (result.ok) {
        return;
    }
    ++g_failures;
    std::cerr << "FAIL " << label << " seed=" << result.seed
              << " error=" << result.error << std::endl;
    std::cerr << result.trace << std::endl;
}

ppp::test::dst::RunResult RunSeed(std::uint64_t seed) {
    ppp::test::dst::Lab lab(seed);
    return lab.Run();
}

bool ProveDeterminism(std::uint64_t seed) {
    const auto first = RunSeed(seed);
    const auto second = RunSeed(seed);
    if (!first.ok || !second.ok) {
        Report(first, "determinism-first");
        Report(second, "determinism-second");
        return false;
    }
    if (first.trace != second.trace || first.events != second.events ||
        first.delivered_bytes != second.delivered_bytes) {
        ++g_failures;
        std::cerr << "FAIL determinism seed=" << seed
                  << " traces diverged" << std::endl;
        return false;
    }
    std::cout << "determinism seed=" << seed
              << " events=" << first.events
              << " delivered_bytes=" << first.delivered_bytes << std::endl;
    return true;
}

std::uint64_t ParseU64(const char* text, std::uint64_t fallback) {
    if (!text || !*text) {
        return fallback;
    }
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (end == text) {
        return fallback;
    }
    return static_cast<std::uint64_t>(value);
}

} // namespace

int main() {
    const char* only_seed = std::getenv("OPENPPP2_VMUX_DST_SEED");
    const std::uint64_t sweep = ParseU64(std::getenv("OPENPPP2_VMUX_DST_SEEDS"), 48);

    // Pinned seeds: 156 and 162 name the GitHub issues that motivated the
    // high-RTT and 32-carrier scenarios. Seed 1 is the determinism witness.
    const std::vector<std::uint64_t> pinned = {1, 156, 162};

    if (only_seed && *only_seed) {
        const std::uint64_t seed = ParseU64(only_seed, 1);
        ProveDeterminism(seed);
        Report(RunSeed(seed), "override");
    } else {
        for (const auto seed : pinned) {
            ProveDeterminism(seed);
            Report(RunSeed(seed), "pinned");
        }
        for (std::uint64_t i = 1; i <= sweep; ++i) {
            const auto result = RunSeed(i);
            if (!result.ok) {
                Report(result, "sweep");
            }
        }
        std::cout << "sweep seeds=1.." << sweep << std::endl;
    }

    if (g_failures != 0) {
        std::cerr << g_failures << " DST failure(s)" << std::endl;
        return 1;
    }
    std::cout << "vmux_multipath_dst_test passed" << std::endl;
    return 0;
}
