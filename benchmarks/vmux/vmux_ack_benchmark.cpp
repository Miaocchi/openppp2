// Offline VMUX bookkeeping, not network throughput. From the repository root:
// c++ -std=c++17 -O3 -DNDEBUG -I. benchmarks/vmux/vmux_ack_benchmark.cpp -o /tmp/vmux-ack
// To compare a header overlay, add -I/path/to/overlay before -I. for the same source.
#include <ppp/app/mux/MuxRetransmitBuffer.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

namespace {
using Buffer = ppp::app::mux::MuxRetransmitBuffer;
using Clock = std::chrono::steady_clock;
constexpr int Frame = 512;
constexpr int Payload = 480;
enum class Work { AckTrack, Duplicate, EraseRefill };

void Check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

void Run(Work work, const char* name, std::uint32_t flows, std::uint32_t rounds, std::uint32_t window = 8) {
    // Compat has one global sequence space (CID 0). Flow-v2 uses nonzero CIDs.
    const std::uint32_t begin = flows == 1 ? 0 : 1;
    const std::uint32_t end = begin + flows;
    const std::uint32_t on_first_link = flows == 1 ? 1 : flows / 2;
    Buffer tx;
    // A shared frame isolates metadata processing from payload allocation and copying.
    const std::shared_ptr<std::uint8_t> frame(new std::uint8_t[Frame]{}, std::default_delete<std::uint8_t[]>());
    const auto cap = std::size_t(flows) * window * Frame;
    const auto track = [&](std::uint32_t cid, std::uint32_t seq) {
        Check(tx.Track(cid, seq, frame, Frame, seq, cap, 1 + cid % 2, {}, Payload), "track");
    };
    for (std::uint32_t seq = 1; seq <= window; ++seq)
        for (std::uint32_t cid = begin; cid < end; ++cid) track(cid, seq);

    std::uint64_t delivered = 0;
    std::vector<std::uint64_t> fast;
    std::vector<ppp::app::mux::MuxAckRange> ranges{{1, 1}};
    const auto ack = [&](std::uint32_t cid, std::uint32_t seq, bool duplicate) {
        std::vector<std::uint64_t> released;
        std::uint16_t link = 0;
        ranges.front().end = seq;
        const auto rtt = tx.Ack(cid, seq, ranges, seq + window, 3, 0, fast,
            &link, nullptr, nullptr, &delivered, false, &released); // Default: fast RTX off.
        Check(fast.empty(), "unexpected retry");
        if (duplicate) {
            Check(rtt == 0 && !link && released.empty(), "duplicate ACK");
        } else {
            Check(rtt == window && link == 1 + cid % 2 && released.size() == 1 &&
                released.front() == Buffer::Key(cid, seq), "fresh ACK");
            track(cid, seq + window);
        }
    };
    // Confirm sequence 1 once per CID so duplicates hit live, nonempty flows.
    for (std::uint32_t cid = begin; cid < end; ++cid) ack(cid, 1, false);

    std::uint32_t first = 2;
    const auto ops = flows * rounds;
    std::array<double, 7> samples{};
    for (double& ns : samples) {
        const auto before = delivered;
        const auto start = Clock::now();
        for (std::uint32_t round = 0; round < rounds; ++round) {
            for (std::uint32_t cid = begin; cid < end; ++cid) {
                if (work == Work::EraseRefill) {
                    tx.EraseCid(cid);
                    Check(tx.CidBytes(cid) == 0, "erase");
                    for (std::uint32_t i = 0; i < window; ++i) track(cid, first + window + i);
                } else {
                    ack(cid, work == Work::Duplicate ? 1 : first, work == Work::Duplicate);
                }
            }
            if (work == Work::AckTrack) ++first;
            if (work == Work::EraseRefill) first += window;
        }
        ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count() / ops;
        Check(delivered - before == (work == Work::AckTrack ? ops * Payload : 0u), "payload");
        Check(tx.size() == flows * window && tx.bytes() == cap &&
            tx.LinkBytes(1) == on_first_link * window * Frame &&
            tx.LinkBytes(2) == (flows - on_first_link) * window * Frame, "accounting");
        for (std::uint32_t cid = begin; cid < end; ++cid) {
            Check(tx.CidBytes(cid) == window * Frame, "flow credit");
            for (std::uint32_t i = 0; i < window; ++i)
                Check(tx.Find(Buffer::Key(cid, first + i)) != nullptr, "retained key");
        }
    }
    std::sort(samples.begin(), samples.end());
    std::cout << name << ',' << flows << ',' << window << ',' << ops << ',' << samples.size()
              << ',' << samples[samples.size() / 2] << '\n';
}
} // namespace

int main() try {
    std::cout << "work,flows,window,ops_per_sample,samples,median_ns_per_op\n" << std::fixed << std::setprecision(2);
    struct Load { std::uint32_t flows, rounds; };
    for (const auto load : {Load{1, 32768}, Load{8, 2048}, Load{100, 40}, Load{1000, 2}}) {
        Run(Work::AckTrack, "ack_track", load.flows, load.rounds);
        Run(Work::Duplicate, "duplicate_ack", load.flows, load.rounds);
        Run(Work::EraseRefill, "erase_refill", load.flows, load.rounds);
    }
    // A larger single-CID flight catches regressions hidden by short queues.
    Run(Work::AckTrack, "ack_track", 1, 8192, 256);
    return 0;
} catch (const std::exception& e) {
    std::cerr << "vmux_ack_benchmark: " << e.what() << '\n';
    return 1;
}
