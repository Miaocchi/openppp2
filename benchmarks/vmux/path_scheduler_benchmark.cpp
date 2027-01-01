// Offline cost of Select plus VMUX probe observations, not link throughput.
#include <ppp/app/multipath/Scheduler.h>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <vector>

namespace {
using Scheduler = ppp::app::multipath::PathScheduler;
constexpr unsigned Picks = 100000;

void Run(unsigned count, bool churn) {
    Scheduler scheduler(100);
    std::vector<Scheduler::Candidate> paths(count);
    for (unsigned i = 0; i < count; ++i) {
        auto& c = paths[i];
        c.id = static_cast<std::uint16_t>(i + 1);
        c.generation = 1;
        c.eligible = true;
        c.send_credit_bytes = 1u << 20;
        c.rtt_ms = (i % 2) ? 80 : 5;
        c.throughput_bytes_per_second = (i % 2 ? 16u : 4u) << 20;
        c.last_active_ms = c.metrics_updated_ms = 1;
    }

    std::uint64_t checksum = 0;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < Picks; ++i) {
        const auto now = 1 + i / 32;
        if (churn && i % 256 == 0) {
            auto& c = paths[(i / 256) % count];
            ++c.generation;
            c.sent_payload_bytes = 0;
        }
        auto& pressured = paths.front();
        pressured.send_credit_bytes = (i % 16 == 0) ? 0 : (1u << 20);
        scheduler.SetProbeDiagnosticsEnabled(false);
        const auto result = scheduler.Select(Scheduler::Policy::Adaptive, paths, now,
            i % 8 ? 16384 : 512);
        if (result.status == Scheduler::Status::Selected) {
            paths[result.carrier_id - 1].sent_payload_bytes += result.payload_bytes;
        }
        checksum = checksum * 31 + result.carrier_id + result.estimated_arrival_ms +
            static_cast<unsigned>(result.status) + static_cast<unsigned>(result.probe);
        for (const auto& c : paths) checksum += scheduler.ProbeRemainingBytes(c);
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto ns = std::chrono::duration<double, std::nano>(elapsed).count() / Picks;
    std::cout << count << ',' << churn << ',' << Picks << ',' << ns << ',' << checksum << '\n';
}
}

int main() {
    std::cout << "carriers,churn,picks,ns_per_pick,checksum\n";
    for (unsigned count : {1u, 2u, 8u, 32u}) {
        Run(count, false);
        Run(count, true);
    }
}
