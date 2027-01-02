#pragma once

/**
 * @file VmuxMultipathDstLab.h
 * @brief Deterministic simulation lab for production VMUX reliability and
 *        multipath path-manager / scheduler components.
 *
 * The lab fakes only time, a seeded RNG, and TCP-carrier delivery. ACK
 * tracking, retransmit buffering, reorder storage, send/receive admission,
 * FEC, path management, and scheduling are the production types.
 *
 * Sources actually relied on:
 * - RFC 9293 §2.2: TCP is a reliable, in-order byte stream. A live carrier
 *   therefore neither loses nor reorders VMUX frames. Cross-carrier delay
 *   may still reorder frames at the VMUX receiver.
 * - docs/reference/VMUX_VALIDATION.md, "Reliability sub-protocol":
 *   carriers are reliable streams; default recovery is carrier-exit
 *   re-injection of the original sequence; PTO and fast retransmit are
 *   opt-in; duplicates are dropped after reliability is negotiated.
 * - docs/reference/VMUX_VALIDATION.md, "Receive backpressure" and
 *   "Send backpressure (retransmit window)": reorder caps are soft;
 *   send windows park flows; hard bounds are twice the window.
 * - docs/reference/VMUX_VALIDATION.md, "Per-flow transmit queue and
 *   XON/XOFF ordering": versioned XON/XOFF; resume at half the threshold.
 * - docs/reference/configuration/mux.md: reliability.rtx.*, ack.delay,
 *   gap.timeout, fec.*, flow.reorder.*, congestions.
 * - docs/design/MUX_RELIABILITY_FEC_DESIGN_CN.md §§3–6: ACK ranges,
 *   original-sequence retransmission, ACK delay, FEC single-loss recovery.
 * - docs/design/MULTIPATH_DESIGN_CN.md §1, §6, §7, §11: one path failure
 *   must not destroy other paths; backoff; adaptive scheduling; byte
 *   integrity without duplicate delivery; bounded reorder memory.
 * - GitHub issue #162: 32-carrier join/backoff must not tear down healthy
 *   paths when one path reports network_unavailable.
 * - GitHub issue #156: high-RTT multi-path transfers must keep per-flow
 *   byte integrity under ACK delay and reordering. The 95% throughput
 *   gate is a live-network measurement and is not asserted here.
 */

#include <ppp/stdafx.h>
#include <ppp/app/mux/MuxAckTracker.h>
#include <ppp/app/mux/MuxFecCodec.h>
#include <ppp/app/mux/MuxFlowReorderBuffer.h>
#include <ppp/app/mux/MuxLinkDrainState.h>
#include <ppp/app/mux/MuxRetransmitBuffer.h>
#include <ppp/app/mux/MuxRxBackpressure.h>
#include <ppp/app/mux/MuxRxQueueLimit.h>
#include <ppp/app/mux/MuxTxBackpressure.h>
#include <ppp/app/multipath/PathManager.h>
#include <ppp/app/multipath/Scheduler.h>
#include <ppp/configurations/MultipathConfiguration.h>

#include "FakeClock.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ppp::test::dst {

namespace mux = ppp::app::mux;
namespace mp = ppp::app::multipath;
namespace cfg = ppp::configurations;

inline constexpr std::size_t kSessionWindow = 32u << 10;
inline constexpr std::size_t kFlowWindow = 8u << 10;
inline constexpr std::size_t kReorderSoft = 8u << 10;
inline constexpr std::size_t kReorderEntryCap = 64;
inline constexpr std::int64_t kCongestionThreshold = 4 << 10;
inline constexpr std::uint64_t kAckDelayMs = 10;
inline constexpr std::uint64_t kGapTimeoutMs = 3000;
inline constexpr std::uint64_t kTickMs = 10;
inline constexpr std::uint32_t kMaxAttempts = 8;
inline constexpr std::uint64_t kPtoMin = 200;
inline constexpr std::uint64_t kPtoMax = 3000;
inline constexpr std::uint64_t kPtoInit = 500;
inline constexpr std::uint32_t kFastThreshold = 3;
inline constexpr int kFecGroup = 8;

class SeededRng final {
public:
    explicit SeededRng(std::uint64_t seed) noexcept : state_(seed ? seed : 0x9e3779b97f4a7c15ULL) {}

    std::uint64_t Next() noexcept {
        // SplitMix64: one seed owns every later choice.
        std::uint64_t z = (state_ += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }

    std::uint32_t Bounded(std::uint32_t n) noexcept {
        return n == 0 ? 0 : static_cast<std::uint32_t>(Next() % n);
    }

    bool Chance(std::uint32_t numer, std::uint32_t denom) noexcept {
        return denom != 0 && Bounded(denom) < numer;
    }

private:
    std::uint64_t state_;
};

struct FrameBytes {
    std::uint32_t cid = 0;
    std::uint32_t dsn = 0;
    std::uint16_t link = 0;
    std::uint32_t generation = 0;
    std::vector<std::uint8_t> payload;
    std::vector<std::uint8_t> wire;
};

struct RunResult {
    bool ok = false;
    std::string error;
    std::string trace;
    std::uint64_t seed = 0;
    std::uint64_t events = 0;
    std::uint64_t delivered_bytes = 0;
};

class Lab final {
public:
    explicit Lab(std::uint64_t seed) : seed_(seed), rng_(seed) {}

    RunResult Run() {
        RunResult result;
        result.seed = seed_;
        try {
            ConfigureFromSeed();
            BringUpPathManager();
            OpenCarriers();
            DriveTransfer();
            DrainAfterFaults();
            CheckIntegrity();
            Teardown();
            result.ok = true;
        } catch (const std::exception& ex) {
            result.ok = false;
            result.error = ex.what();
        }
        result.trace = trace_.str();
        result.events = event_count_;
        result.delivered_bytes = delivered_bytes_;
        return result;
    }

private:
    enum class EventKind : std::uint8_t { Data, Ack, Fec, Fail, Recover, Tick };

    struct Event {
        std::uint64_t time = 0;
        std::uint64_t seq = 0;
        EventKind kind = EventKind::Tick;
        int carrier = 0;
        bool reverse = false;
        FrameBytes frame;
        std::vector<std::uint8_t> ack;
        mux::MuxFecFrameView fec;
        bool operator>(const Event& other) const noexcept {
            return time > other.time || (time == other.time && seq > other.seq);
        }
    };

    struct Carrier {
        std::uint16_t id = 0;
        std::uint16_t path_index = 0;
        std::uint64_t delay_ms = 1;
        std::uint64_t rtt_ms = 2;
        bool up = false;
        bool paused = false;
        std::uint64_t pause_started_ms = 0;
        std::uint32_t generation = 1;
        std::uint64_t last_fwd_deliver = 0;
        std::uint64_t last_rev_deliver = 0;
        std::size_t queued_bytes = 0;
        std::uint64_t sent_payload = 0;
        std::unique_ptr<mux::MuxLinkDrainState> drain = std::make_unique<mux::MuxLinkDrainState>();
        mp::PathManager::Attempt attempt;
    };

    struct FlowRx {
        std::uint32_t next_dsn = 1;
        std::vector<std::uint8_t> delivered;
        mux::MuxAckTracker ack;
        mux::MuxFlowReorderBuffer<FrameBytes> reorder;
        std::uint64_t gap_since = 0;
        std::int64_t backlog = 0;
        bool peer_running = true;
        std::uint32_t last_xon_version = 0;
        bool have_xon_version = false;
        std::uint32_t frames_since_ack = 0;
        std::uint64_t oldest_unacked_tick = 0;
    };

    struct FlowTx {
        std::uint32_t next_dsn = 1;
        std::vector<std::uint8_t> offered;
        std::size_t sent_bytes = 0;
        bool parked = false;
        bool finished = false;
    };

    struct Endpoint {
        mux::MuxRetransmitBuffer rtx;
        std::map<std::uint32_t, FlowTx> tx;
        std::map<std::uint32_t, FlowRx> rx;
        mp::PathScheduler scheduler;
        mux::MuxFecEncoder fec;
        std::map<std::uint64_t, FrameBytes> fec_cache;
        std::uint64_t srtt_ms = 0;
    };

    void Fail(const std::string& message) const {
        throw std::runtime_error(message + " seed=" + std::to_string(seed_));
    }

    void Trace(const std::string& line) {
        trace_ << clock_.now() << ' ' << line << '\n';
        ++event_count_;
    }

    void ConfigureFromSeed() {
        carrier_count_ = 3 + static_cast<int>(rng_.Bounded(3));
        flow_count_ = 2 + static_cast<int>(rng_.Bounded(5));
        bidirectional_ = rng_.Chance(1, 2);
        enable_pto_ = rng_.Chance(1, 4);
        enable_fast_ = rng_.Chance(1, 4);
        enable_fec_ = rng_.Chance(1, 5);
        high_rtt_ = rng_.Chance(1, 2) || seed_ == 156;
        fault_until_ms_ = 80 + rng_.Bounded(120);
        drain_budget_ms_ = 8000;
        payload_bytes_ = 48 + static_cast<int>(rng_.Bounded(80));
        frames_per_flow_ = 8 + static_cast<int>(rng_.Bounded(12));
        Trace("config carriers=" + std::to_string(carrier_count_) +
              " flows=" + std::to_string(flow_count_) +
              " bidir=" + std::to_string(bidirectional_ ? 1 : 0) +
              " pto=" + std::to_string(enable_pto_ ? 1 : 0) +
              " fast=" + std::to_string(enable_fast_ ? 1 : 0) +
              " fec=" + std::to_string(enable_fec_ ? 1 : 0));
    }

    cfg::MultipathConfiguration MakePathConfig(int paths, int connections,
                                               int max_connections, int concurrent) const {
        cfg::MultipathConfiguration config;
        config.enabled = true;
        config.policy = "adaptive";
        config.max_connections = max_connections;
        config.max_concurrent_connects = concurrent;
        for (int i = 0; i < paths; ++i) {
            cfg::MultipathConfiguration::Path path;
            path.id = "path-" + std::to_string(i);
            path.transport = "tcp";
            path.connect_host = "path.example.test";
            path.port = 443;
            path.connections = connections;
            config.paths.emplace_back(std::move(path));
        }
        return config;
    }

    void BringUpPathManager() {
        // Issue #162 topology: 8 paths x 4 connections, 32 carriers, 8 concurrent dials.
        const int paths = 8;
        const int connections = 4;
        if (!paths32_.Start(MakePathConfig(paths, connections, 32, 8))) {
            Fail("path manager refused the 32-carrier configuration");
        }
        if (paths32_.SlotCount() != 32u) {
            Fail("path manager slot count is not 32");
        }

        std::vector<mp::PathManager::Attempt> inflight;
        auto pump = [&](std::uint64_t now) {
            while (paths32_.ActiveAttempts() < 8) {
                mp::PathManager::Attempt attempt;
                if (!paths32_.BeginAttempt(now, attempt)) {
                    break;
                }
                if (!paths32_.MarkAuthenticating(attempt)) {
                    Fail("MarkAuthenticating failed");
                }
                inflight.push_back(attempt);
            }
            if (paths32_.ActiveAttempts() > 8) {
                Fail("concurrent connect budget exceeded");
            }
        };

        std::uint64_t now = 0;
        pump(now);
        while (!inflight.empty() || paths32_.JoinedCarriers() < 32u) {
            if (inflight.empty()) {
                now += 1000;
                if (now > 120000) {
                    Fail("32-carrier path manager did not finish joining");
                }
                pump(now);
                continue;
            }
            const auto attempt = inflight.front();
            inflight.erase(inflight.begin());
            // One path reports network_unavailable after join attempts; healthy
            // paths must keep their joined carriers (issue #162, design §1/§6).
            const bool fail = (attempt.path_index == 3 && rng_.Chance(1, 2));
            if (fail) {
                if (!paths32_.Fail(attempt, now, mp::PathManager::Failure::Network)) {
                    Fail("Fail() rejected a current attempt");
                }
                mp::PathManager::SlotSnapshot snap;
                if (!paths32_.GetSlot(attempt.slot, snap) ||
                    snap.state != mp::PathManager::State::Backoff) {
                    Fail("failed slot did not enter backoff");
                }
            } else if (!paths32_.MarkJoined(attempt)) {
                Fail("MarkJoined failed");
            }
            if (paths32_.JoinedCarriers() + paths32_.ActiveAttempts() > 32u) {
                Fail("joined+in-flight carriers exceeded max_connections");
            }
            pump(now);
            if (paths32_.JoinedCarriers() >= 28u && inflight.empty()) {
                break;
            }
        }

        const auto joined_before = paths32_.JoinedCarriers();
        if (joined_before == 0) {
            Fail("no carrier joined in the 32-carrier scenario");
        }
        Trace("path32 joined=" + std::to_string(joined_before));
    }

    void OpenCarriers() {
        carriers_.resize(static_cast<std::size_t>(carrier_count_));
        if (!paths_.Start(MakePathConfig(carrier_count_, 1, carrier_count_, carrier_count_))) {
            Fail("data-plane path manager start failed");
        }
        static const std::uint64_t kIssue156Rtt[3] = {90, 125, 180};
        for (int i = 0; i < carrier_count_; ++i) {
            Carrier& c = carriers_[static_cast<std::size_t>(i)];
            c.id = static_cast<std::uint16_t>(i + 1);
            c.path_index = static_cast<std::uint16_t>(i);
            if (high_rtt_ && i < 3) {
                c.rtt_ms = kIssue156Rtt[i];
            } else {
                c.rtt_ms = 10 + rng_.Bounded(40);
            }
            c.delay_ms = std::max<std::uint64_t>(1, c.rtt_ms / 2);
            mp::PathManager::Attempt attempt;
            if (!paths_.BeginAttempt(clock_.now(), attempt) ||
                !paths_.MarkAuthenticating(attempt) ||
                !paths_.MarkJoined(attempt)) {
                Fail("data-plane carrier join failed");
            }
            c.attempt = attempt;
            c.up = true;
            Trace("carrier-up id=" + std::to_string(c.id) +
                  " rtt=" + std::to_string(c.rtt_ms));
        }

        auto open_flows = [&](Endpoint& ep, std::uint32_t cid_base) {
            for (int f = 0; f < flow_count_; ++f) {
                const std::uint32_t cid = cid_base + static_cast<std::uint32_t>(f);
                FlowTx tx;
                tx.offered.resize(static_cast<std::size_t>(frames_per_flow_ * payload_bytes_));
                for (std::size_t i = 0; i < tx.offered.size(); ++i) {
                    tx.offered[i] = static_cast<std::uint8_t>(
                        (cid * 31u + static_cast<std::uint32_t>(i) * 17u + 0x5Au) & 0xFFu);
                }
                ep.tx.emplace(cid, std::move(tx));
            }
        };
        open_flows(client_, 1);
        if (bidirectional_) {
            open_flows(server_, 1001);
        }
        client_.fec.Reset(clock_.now());
        server_.fec.Reset(clock_.now());
        ScheduleTick();
        MaybeScheduleFaults();
    }

    void ScheduleTick() {
        Event ev;
        ev.time = clock_.now() + kTickMs;
        ev.seq = next_event_seq_++;
        ev.kind = EventKind::Tick;
        events_.push(ev);
    }

    void MaybeScheduleFaults() {
        if (carrier_count_ < 2) {
            return;
        }
        const int victim = 1 + static_cast<int>(rng_.Bounded(static_cast<std::uint32_t>(carrier_count_ - 1)));
        Event fail;
        fail.time = 20 + rng_.Bounded(static_cast<std::uint32_t>(fault_until_ms_ / 2 + 1));
        fail.seq = next_event_seq_++;
        fail.kind = EventKind::Fail;
        fail.carrier = victim;
        events_.push(fail);

        Event recover;
        recover.time = fail.time + 30 + rng_.Bounded(80);
        recover.seq = next_event_seq_++;
        recover.kind = EventKind::Recover;
        recover.carrier = victim;
        events_.push(recover);
        faults_stop_ms_ = std::max(fault_until_ms_, recover.time);
    }

    int LiveCarriers() const {
        int n = 0;
        for (const auto& c : carriers_) {
            if (c.up) {
                ++n;
            }
        }
        return n;
    }

    int PickCarrier(Endpoint& ep, std::size_t payload) {
        std::vector<mp::PathScheduler::Candidate> candidates;
        std::vector<mux::MuxLinkLoad> loads;
        candidates.reserve(carriers_.size());
        loads.reserve(carriers_.size());
        for (const auto& c : carriers_) {
            mp::PathScheduler::Candidate cand;
            cand.id = c.id;
            cand.eligible = c.up && !c.paused;
            cand.queue_bytes = c.queued_bytes;
            cand.unacked_bytes = ep.rtx.LinkBytes(c.id);
            cand.sent_payload_bytes = c.sent_payload;
            const std::uint64_t credit = c.queued_bytes >= static_cast<std::size_t>(PPP_MUX_LINK_BYTE_HIGH_WATER)
                ? 0
                : static_cast<std::uint64_t>(PPP_MUX_LINK_BYTE_HIGH_WATER) - c.queued_bytes;
            cand.send_credit_bytes = credit;
            cand.rtt_ms = c.rtt_ms;
            cand.min_rtt_ms = c.rtt_ms;
            cand.last_active_ms = clock_.now();
            cand.metrics_updated_ms = clock_.now();
            cand.path_id = "path-" + std::to_string(c.path_index);
            candidates.push_back(cand);

            mux::MuxLinkLoad load;
            load.queued_bytes = c.queued_bytes;
            load.srtt_ms = c.rtt_ms;
            load.has_rtt = true;
            load.has_credit = cand.eligible && credit >= payload;
            loads.push_back(load);
        }

        const auto selected = ep.scheduler.Select(
            mp::PathScheduler::Policy::Adaptive, candidates, clock_.now(), payload);
        if (selected.status == mp::PathScheduler::Status::Selected) {
            for (std::size_t i = 0; i < carriers_.size(); ++i) {
                if (carriers_[i].id == selected.carrier_id && carriers_[i].up && !carriers_[i].paused) {
                    return static_cast<int>(i);
                }
            }
        }
        // Compat / credit fallback uses the production least-loaded picker
        // (VMUX_VALIDATION.md, "Send scheduling").
        return mux::MuxPickLeastLoaded(loads);
    }

    Carrier* CarrierById(std::uint16_t id) {
        for (auto& c : carriers_) {
            if (c.id == id) {
                return &c;
            }
        }
        return nullptr;
    }

    void EnqueueWire(int carrier_index, bool reverse, EventKind kind, FrameBytes frame,
                     std::vector<std::uint8_t> ack, mux::MuxFecFrameView fec) {
        Carrier& c = carriers_[static_cast<std::size_t>(carrier_index)];
        if (!c.up) {
            Fail("attempted to write a retired carrier");
        }
        auto ticket = c.drain->BeginWrite();
        if (!ticket) {
            Fail("retired carrier accepted a write");
        }
        // RFC 9293 §2.2: one carrier is an in-order byte stream, so later
        // frames on the same carrier cannot overtake earlier ones.
        std::uint64_t& last = reverse ? c.last_rev_deliver : c.last_fwd_deliver;
        const std::uint64_t deliver_at = std::max(clock_.now() + c.delay_ms, last);
        last = deliver_at;
        c.queued_bytes += frame.payload.size() + ack.size() + 16;
        Event ev;
        ev.time = deliver_at;
        ev.seq = next_event_seq_++;
        ev.kind = kind;
        ev.carrier = carrier_index;
        ev.reverse = reverse;
        ev.frame = std::move(frame);
        ev.ack = std::move(ack);
        ev.fec = std::move(fec);
        events_.push(ev);
        if (!c.drain->CompleteWrite(ticket)) {
            Fail("write ticket completion failed");
        }
    }

    std::shared_ptr<std::uint8_t> ShareWire(const std::vector<std::uint8_t>& wire) {
        auto buf = std::shared_ptr<std::uint8_t>(new std::uint8_t[wire.size()],
                                                 std::default_delete<std::uint8_t[]>());
        std::memcpy(buf.get(), wire.data(), wire.size());
        return buf;
    }

    void TrySend(Endpoint& ep, bool reverse) {
        for (auto& kv : ep.tx) {
            FlowTx& tx = kv.second;
            if (tx.finished) {
                continue;
            }
            while (tx.sent_bytes < tx.offered.size()) {
                const std::size_t remain = tx.offered.size() - tx.sent_bytes;
                const std::size_t chunk = std::min(remain, static_cast<std::size_t>(payload_bytes_));
                const auto admit = mux::AdmitTxFrame(
                    ep.rtx.bytes(), ep.rtx.CidBytes(kv.first), chunk + 16, kSessionWindow, kFlowWindow);
                if (admit != mux::MuxTxAdmit::Send) {
                    tx.parked = true;
                    break;
                }
                const int carrier_index = PickCarrier(ep, chunk);
                if (carrier_index < 0) {
                    break;
                }
                FrameBytes frame;
                frame.cid = kv.first;
                frame.dsn = tx.next_dsn;
                frame.link = carriers_[static_cast<std::size_t>(carrier_index)].id;
                frame.generation = carriers_[static_cast<std::size_t>(carrier_index)].generation;
                frame.payload.assign(tx.offered.begin() + static_cast<std::ptrdiff_t>(tx.sent_bytes),
                                     tx.offered.begin() + static_cast<std::ptrdiff_t>(tx.sent_bytes + chunk));
                frame.wire = frame.payload;
                frame.wire.insert(frame.wire.begin(), {
                    static_cast<std::uint8_t>(frame.cid >> 24),
                    static_cast<std::uint8_t>(frame.cid >> 16),
                    static_cast<std::uint8_t>(frame.cid >> 8),
                    static_cast<std::uint8_t>(frame.cid),
                    static_cast<std::uint8_t>(frame.dsn >> 24),
                    static_cast<std::uint8_t>(frame.dsn >> 16),
                    static_cast<std::uint8_t>(frame.dsn >> 8),
                    static_cast<std::uint8_t>(frame.dsn)});
                if (mux::MuxTxOverHardCap(ep.rtx.bytes(), frame.wire.size(), kSessionWindow,
                                          PPP_MUX_RTX_HARD_FACTOR)) {
                    Fail("retransmit buffer crossed the hard cap");
                }
                if (!ep.rtx.Track(frame.cid, frame.dsn, ShareWire(frame.wire),
                                  static_cast<int>(frame.wire.size()), clock_.now(),
                                  mux::MuxTxHardCap(kSessionWindow, PPP_MUX_RTX_HARD_FACTOR),
                                  frame.link, {}, chunk)) {
                    tx.parked = true;
                    break;
                }
                EnqueueWire(carrier_index, reverse, EventKind::Data, frame, {}, {});
                carriers_[static_cast<std::size_t>(carrier_index)].sent_payload += chunk;
                tx.sent_bytes += chunk;
                ++tx.next_dsn;
                tx.parked = false;
                Trace(std::string(reverse ? "s-send" : "c-send") +
                      " cid=" + std::to_string(frame.cid) +
                      " dsn=" + std::to_string(frame.dsn) +
                      " link=" + std::to_string(frame.link));
                if (enable_fec_) {
                    ep.fec.Add(frame.cid, frame.dsn, frame.wire.data(),
                               static_cast<int>(frame.wire.size()));
                    if (ep.fec.count() >= kFecGroup) {
                        EmitFec(ep, reverse);
                    }
                }
            }
            if (tx.sent_bytes >= tx.offered.size()) {
                tx.finished = true;
            }
        }
    }

    void EmitFec(Endpoint& ep, bool reverse) {
        std::vector<std::uint8_t> payload(ep.fec.MaxPayloadSize());
        const int n = ep.fec.Build(payload.data(), static_cast<int>(payload.size()));
        if (n <= 0) {
            ep.fec.Reset(clock_.now());
            return;
        }
        payload.resize(static_cast<std::size_t>(n));
        mux::MuxFecFrameView view;
        if (!mux::ParseMuxFecFrame(payload.data(), n, 255, view)) {
            Fail("production FEC encoder produced an unparsable group");
        }
        const int carrier_index = PickCarrier(ep, payload.size());
        if (carrier_index >= 0) {
            EnqueueWire(carrier_index, reverse, EventKind::Fec, {}, {}, view);
            Trace(std::string(reverse ? "s-fec" : "c-fec"));
        }
        ep.fec.Reset(clock_.now());
    }

    Endpoint& TxEndpoint(bool reverse) { return reverse ? server_ : client_; }
    Endpoint& RxEndpoint(bool reverse) { return reverse ? client_ : server_; }

    void OnData(bool reverse, FrameBytes frame) {
        Endpoint& rx = RxEndpoint(reverse);
        auto& flow = rx.rx[frame.cid];
        if (frame.dsn < flow.next_dsn || flow.reorder.Contains(frame.dsn)) {
            // Reliability drops duplicates, then repeats the cumulative ACK so a
            // lost ACK (for example on a carrier that just exited) is covered.
            // Sources: VMUX_VALIDATION.md reliability; MUX_RELIABILITY_FEC_DESIGN_CN.md §6.
            Trace("dup-drop cid=" + std::to_string(frame.cid) + " dsn=" + std::to_string(frame.dsn));
            SendAck(rx, reverse, frame.cid);
            return;
        }
        if (mux::MuxIsNoopPush(static_cast<int>(frame.payload.size()))) {
            Fail("zero-length PUSH entered the data path");
        }

        flow.ack.Add(frame.dsn, PPP_MUX_ACK_MAX_RANGES);
        if (flow.ack.size() > static_cast<std::size_t>(PPP_MUX_ACK_MAX_RANGES)) {
            Fail("ACK tracker exceeded PPP_MUX_ACK_MAX_RANGES");
        }
        rx.fec_cache[mux::MuxRetransmitBuffer::Key(frame.cid, frame.dsn)] = frame;

        if (frame.dsn == flow.next_dsn) {
            DeliverInOrder(flow, frame);
            DrainReorder(flow);
        } else {
            const auto admit = mux::AdmitReorderBytes(
                flow.reorder.buffered_bytes(), frame.payload.size(), kReorderSoft,
                PPP_MUX_REORDER_HARD_FACTOR);
            if (admit == mux::MuxReorderAdmit::Reject) {
                Fail("reorder buffer crossed the hard cap");
            }
            if (!flow.reorder.TryInsert(frame.dsn, flow.next_dsn - 1, frame, frame.payload.size(),
                                        mux::MuxReorderHardCap(kReorderSoft, PPP_MUX_REORDER_HARD_FACTOR),
                                        kReorderEntryCap)) {
                Fail("reorder insert rejected a frame within the hard cap");
            }
            flow.gap_since = mux::MuxGapClockOnBuffered(flow.gap_since, clock_.now());
            if (admit == mux::MuxReorderAdmit::AcceptAndPause) {
                PauseCarrier(frame.link);
            }
        }
        ++flow.frames_since_ack;
        if (flow.oldest_unacked_tick == 0) {
            flow.oldest_unacked_tick = clock_.now();
        }
        if (flow.frames_since_ack >= 2) {
            SendAck(rx, reverse, frame.cid);
        }
        CheckBounds();
    }

    void DeliverInOrder(FlowRx& flow, const FrameBytes& frame) {
        flow.delivered.insert(flow.delivered.end(), frame.payload.begin(), frame.payload.end());
        delivered_bytes_ += frame.payload.size();
        ++flow.next_dsn;
        flow.backlog += static_cast<std::int64_t>(frame.payload.size());
        const auto action = mux::MuxFlowControlNext(flow.peer_running, flow.backlog, kCongestionThreshold);
        if (action == mux::MuxFlowControlAction::SendXoff) {
            ApplyXonXoff(flow, false, ++xon_version_);
        }
        // Application drain: consume half the backlog each delivery so XON can fire.
        if (flow.backlog > 0) {
            flow.backlog = std::max<std::int64_t>(0, flow.backlog - static_cast<std::int64_t>(frame.payload.size() / 2 + 1));
        }
        const auto resume = mux::MuxFlowControlNext(flow.peer_running, flow.backlog, kCongestionThreshold);
        if (resume == mux::MuxFlowControlAction::SendXon) {
            ApplyXonXoff(flow, true, ++xon_version_);
        }
        flow.gap_since = mux::MuxGapClockAfterAdvance(clock_.now(), !flow.reorder.empty());
        MaybeResumeCarriers(flow);
        Trace("deliver cid=" + std::to_string(frame.cid) +
              " dsn=" + std::to_string(frame.dsn) +
              " bytes=" + std::to_string(flow.delivered.size()));
    }

    void DrainReorder(FlowRx& flow) {
        FrameBytes next;
        while (flow.reorder.Take(flow.next_dsn, next)) {
            DeliverInOrder(flow, next);
        }
    }

    void ApplyXonXoff(FlowRx& flow, bool xon, std::uint32_t version) {
        if (!mux::MuxFlowControlIsFresh(flow.have_xon_version, flow.last_xon_version, version)) {
            return;
        }
        flow.have_xon_version = true;
        flow.last_xon_version = version;
        flow.peer_running = xon;
        Trace(std::string(xon ? "xon" : "xoff") + " ver=" + std::to_string(version));
    }

    void PauseCarrier(std::uint16_t link) {
        Carrier* c = CarrierById(link);
        if (!c || c->paused) {
            return;
        }
        std::size_t paused = 0;
        for (const auto& carrier : carriers_) {
            if (carrier.paused) {
                ++paused;
            }
        }
        if (mux::MuxPauseWouldStallAll(paused + 1, static_cast<std::size_t>(LiveCarriers()))) {
            for (auto& carrier : carriers_) {
                carrier.paused = false;
            }
            Trace("rx-release-all");
            return;
        }
        c->paused = true;
        c->pause_started_ms = clock_.now();
        Trace("rx-pause link=" + std::to_string(link));
    }

    void MaybeResumeCarriers(const FlowRx& flow) {
        if (!mux::MuxReorderShouldResume(flow.reorder.buffered_bytes(), kReorderSoft)) {
            return;
        }
        for (auto& c : carriers_) {
            if (c.paused) {
                c.paused = false;
                Trace("rx-resume link=" + std::to_string(c.id));
            }
        }
    }

    void SendAck(Endpoint& rx, bool reverse_data, std::uint32_t cid) {
        auto& flow = rx.rx[cid];
        mux::MuxAckBlock block;
        block.connection_id = cid;
        block.largest = flow.ack.largest();
        flow.ack.CopyRanges(block.ranges);
        if (block.ranges.empty()) {
            return;
        }
        std::vector<std::uint8_t> wire(mux::MuxAckFrameMaxSize(1, PPP_MUX_ACK_MAX_RANGES));
        const std::size_t n = mux::EncodeMuxAckFrame(
            &block, 1, wire.data(), wire.size(), PPP_MUX_ACK_MAX_RANGES);
        if (n == 0) {
            Fail("ACK encode failed");
        }
        wire.resize(n);
        flow.ack.MarkReported();
        flow.frames_since_ack = 0;
        flow.oldest_unacked_tick = 0;
        const int carrier_index = PickCarrier(rx, n);
        if (carrier_index < 0) {
            return;
        }
        // ACK travels opposite the data that triggered it.
        EnqueueWire(carrier_index, !reverse_data, EventKind::Ack, {}, std::move(wire), {});
        Trace("ack cid=" + std::to_string(cid) + " largest=" + std::to_string(block.largest));
    }

    void OnAck(bool reverse_ack, const std::vector<std::uint8_t>& wire) {
        std::vector<mux::MuxAckBlock> blocks;
        if (!mux::DecodeMuxAckFrame(wire.data(), wire.size(), PPP_MUX_ACK_MAX_BLOCKS,
                                    PPP_MUX_ACK_MAX_RANGES, blocks)) {
            Fail("ACK decode rejected a lab-encoded frame");
        }
        Endpoint& tx = reverse_ack ? client_ : server_;
        for (const auto& block : blocks) {
            std::vector<std::uint64_t> fast;
            const std::uint64_t sample = tx.rtx.Ack(
                block.connection_id, block.largest, block.ranges, clock_.now(),
                enable_fast_ ? kFastThreshold : 0x7fffffff,
                enable_fast_ ? 1 : 0x7fffffff, fast);
            if (sample > 0) {
                tx.srtt_ms = tx.srtt_ms == 0 ? sample : (tx.srtt_ms * 7 + sample) / 8;
            }
            if (enable_fast_) {
                // ACK travel direction is opposite the data it acknowledges.
                for (const auto key : fast) {
                    Retransmit(tx, key, !reverse_ack, "fast");
                }
            }
            auto it = tx.tx.find(block.connection_id);
            if (it != tx.tx.end()) {
                it->second.parked = false;
            }
        }
        CheckBounds();
    }

    void Retransmit(Endpoint& ep, std::uint64_t key, bool reverse, const char* source) {
        mux::MuxRtxEntry* entry = ep.rtx.Find(key);
        if (!entry) {
            return;
        }
        if (entry->attempts >= kMaxAttempts) {
            Fail(std::string("retransmit attempts exhausted source=") + source);
        }
        const int carrier_index = PickCarrier(ep, static_cast<std::size_t>(entry->length));
        if (carrier_index < 0) {
            ep.rtx.QueueRetry(key, source);
            return;
        }
        FrameBytes frame;
        frame.cid = mux::MuxRetransmitBuffer::KeyCid(key);
        frame.dsn = static_cast<std::uint32_t>(key);
        frame.link = carriers_[static_cast<std::size_t>(carrier_index)].id;
        frame.generation = carriers_[static_cast<std::size_t>(carrier_index)].generation;
        frame.wire.assign(entry->buffer.get(), entry->buffer.get() + entry->length);
        if (frame.wire.size() >= 8) {
            frame.payload.assign(frame.wire.begin() + 8, frame.wire.end());
        }
        ep.rtx.MarkRetransmitted(key, clock_.now(), frame.link, carriers_[static_cast<std::size_t>(carrier_index)].rtt_ms);
        EnqueueWire(carrier_index, reverse, EventKind::Data, frame, {}, {});
        Trace(std::string("rtx-") + source + " cid=" + std::to_string(frame.cid) +
              " dsn=" + std::to_string(frame.dsn));
    }

    void OnFec(bool reverse, const mux::MuxFecFrameView& view) {
        Endpoint& rx = RxEndpoint(reverse);
        int missing = -1;
        int missing_count = 0;
        std::vector<const std::uint8_t*> present(view.entries.size(), nullptr);
        std::vector<int> lengths(view.entries.size(), 0);
        std::vector<FrameBytes> held(view.entries.size());
        for (std::size_t i = 0; i < view.entries.size(); ++i) {
            const auto key = mux::MuxRetransmitBuffer::Key(
                view.entries[i].connection_id, view.entries[i].sequence);
            auto it = rx.fec_cache.find(key);
            if (it == rx.fec_cache.end()) {
                missing = static_cast<int>(i);
                ++missing_count;
            } else {
                held[i] = it->second;
                present[i] = held[i].wire.data();
                lengths[i] = static_cast<int>(held[i].wire.size());
            }
        }
        if (missing_count != 1) {
            return;
        }
        std::vector<std::uint8_t> recovered(view.parity.size());
        const int n = mux::MuxFecRecover(view, present.data(), lengths.data(), missing,
                                         recovered.data(), static_cast<int>(recovered.size()));
        if (n < 8) {
            return;
        }
        recovered.resize(static_cast<std::size_t>(n));
        FrameBytes frame;
        frame.cid = view.entries[static_cast<std::size_t>(missing)].connection_id;
        frame.dsn = view.entries[static_cast<std::size_t>(missing)].sequence;
        frame.wire = recovered;
        frame.payload.assign(recovered.begin() + 8, recovered.end());
        Trace("fec-recover cid=" + std::to_string(frame.cid) + " dsn=" + std::to_string(frame.dsn));
        OnData(reverse, std::move(frame));
    }

    void FailCarrier(int index) {
        if (index < 0 || index >= carrier_count_) {
            return;
        }
        Carrier& c = carriers_[static_cast<std::size_t>(index)];
        if (!c.up) {
            return;
        }
        // Keep carrier 0 alive so a remaining path can finish the transfer
        // after faults stop (design §1: one path failure is isolated).
        if (c.id == 1) {
            return;
        }
        c.drain->BeginRetire();
        c.up = false;
        c.paused = false;
        ++c.generation;
        bool retry_immediately = false;
        paths_.CarrierLost(c.attempt, clock_.now(), &retry_immediately);
        std::vector<std::uint64_t> reinject;
        client_.rtx.TakeLinkInflight(c.id, reinject);
        for (const auto key : reinject) {
            Retransmit(client_, key, false, "exit");
        }
        reinject.clear();
        server_.rtx.TakeLinkInflight(c.id, reinject);
        for (const auto key : reinject) {
            Retransmit(server_, key, true, "exit");
        }
        Trace("carrier-fail id=" + std::to_string(c.id));
        RepeatAcks();
        CheckBounds();
    }

    void RepeatAcks() {
        auto repeat = [&](Endpoint& ep, bool reverse_data) {
            for (auto& kv : ep.rx) {
                if (!kv.second.ack.empty()) {
                    SendAck(ep, reverse_data, kv.first);
                }
            }
        };
        repeat(server_, false);
        if (bidirectional_) {
            repeat(client_, true);
        }
    }

    void RecoverCarrier(int index) {
        if (index < 0 || index >= carrier_count_) {
            return;
        }
        Carrier& c = carriers_[static_cast<std::size_t>(index)];
        if (c.up) {
            return;
        }
        mp::PathManager::SlotSnapshot snap;
        paths_.GetSlot(c.attempt.slot, snap);
        std::uint64_t now = clock_.now();
        if (snap.state == mp::PathManager::State::Backoff && snap.retry_at_ms > now) {
            Event ev;
            ev.time = snap.retry_at_ms;
            ev.seq = next_event_seq_++;
            ev.kind = EventKind::Recover;
            ev.carrier = index;
            events_.push(ev);
            return;
        }
        mp::PathManager::Attempt attempt;
        if (!paths_.BeginAttempt(now, attempt, false, false, c.path_index)) {
            Event ev;
            ev.time = now + 10;
            ev.seq = next_event_seq_++;
            ev.kind = EventKind::Recover;
            ev.carrier = index;
            events_.push(ev);
            return;
        }
        if (!paths_.MarkAuthenticating(attempt) || !paths_.MarkJoined(attempt)) {
            Fail("recovered carrier failed to rejoin");
        }
        c.attempt = attempt;
        c.up = true;
        c.drain = std::make_unique<mux::MuxLinkDrainState>();
        c.last_fwd_deliver = now;
        c.last_rev_deliver = now;
        c.queued_bytes = 0;
        Trace("carrier-recover id=" + std::to_string(c.id));
    }

    void OnTick() {
        auto flush = [&](Endpoint& ep, bool reverse_data) {
            for (auto& kv : ep.rx) {
                FlowRx& flow = kv.second;
                if (flow.frames_since_ack > 0 && flow.oldest_unacked_tick != 0 &&
                    clock_.now() >= flow.oldest_unacked_tick + kAckDelayMs) {
                    SendAck(ep, reverse_data, kv.first);
                } else if (!flow.ack.empty() &&
                           ((reverse_data ? server_.rtx.size() : client_.rtx.size()) > 0) &&
                           (clock_.now() % 50) < kTickMs) {
                    // Cumulative ACK is repeated while the peer still holds
                    // unacked frames, covering ACK loss on a reliable carrier
                    // that later exits (MUX_RELIABILITY_FEC_DESIGN_CN.md §6).
                    SendAck(ep, reverse_data, kv.first);
                }
                if (mux::MuxGapExpired(flow.gap_since, clock_.now(), kGapTimeoutMs) &&
                    !flow.reorder.empty() && LiveCarriers() > 0 && clock_.now() > faults_stop_ms_) {
                    Fail("gap timeout after faults stopped cid=" + std::to_string(kv.first));
                }
            }
        };
        flush(server_, false);
        if (bidirectional_) {
            flush(client_, true);
        }

        auto pto = [&](Endpoint& ep, bool reverse) {
            if (!enable_pto_) {
                return;
            }
            const std::uint64_t base = ep.srtt_ms == 0
                ? kPtoInit
                : std::min(kPtoMax, std::max(kPtoMin, ep.srtt_ms * 2));
            std::vector<std::uint64_t> expired;
            ep.rtx.CollectExpired(clock_.now(), base, kPtoMax, 32, expired);
            for (const auto key : expired) {
                Retransmit(ep, key, reverse, "pto");
            }
        };
        pto(client_, false);
        if (bidirectional_) {
            pto(server_, true);
        }

        // Pause lease: a single pause lasts at most PPP_MUX_RX_PAUSE_MAX_MS.
        for (auto& c : carriers_) {
            if (c.paused && clock_.now() >= c.pause_started_ms + PPP_MUX_RX_PAUSE_MAX_MS) {
                c.paused = false;
                Trace("rx-lease-expired link=" + std::to_string(c.id));
            }
            if (c.queued_bytes > 0) {
                c.queued_bytes = c.queued_bytes > 64 ? c.queued_bytes - 64 : 0;
            }
        }

        TrySend(client_, false);
        if (bidirectional_) {
            TrySend(server_, true);
        }
        ScheduleTick();
        CheckBounds();
    }

    void CheckBounds() {
        if (client_.rtx.bytes() > mux::MuxTxHardCap(kSessionWindow, PPP_MUX_RTX_HARD_FACTOR) ||
            server_.rtx.bytes() > mux::MuxTxHardCap(kSessionWindow, PPP_MUX_RTX_HARD_FACTOR)) {
            Fail("in-flight retransmit bytes exceeded the hard window");
        }
        auto check_rx = [&](Endpoint& ep) {
            std::size_t session = 0;
            for (const auto& kv : ep.rx) {
                session += kv.second.reorder.buffered_bytes();
                if (kv.second.reorder.buffered_bytes() >
                    mux::MuxReorderHardCap(kReorderSoft, PPP_MUX_REORDER_HARD_FACTOR)) {
                    Fail("per-flow reorder bytes exceeded the hard cap");
                }
                if (mux::MuxRxQueueOverflows(kv.second.delivered.size(),
                                             static_cast<std::int64_t>(kv.second.backlog),
                                             0, static_cast<int>(kCongestionThreshold * 64))) {
                    Fail("receive backlog exceeded the hard queue cap");
                }
            }
            if (session > mux::MuxReorderHardCap(kReorderSoft * 4, PPP_MUX_REORDER_HARD_FACTOR)) {
                Fail("session reorder bytes exceeded the hard cap");
            }
        };
        check_rx(client_);
        check_rx(server_);
        if (paths_.JoinedCarriers() + paths_.ActiveAttempts() > static_cast<std::size_t>(carrier_count_)) {
            Fail("data-plane path manager exceeded its connection budget");
        }
    }

    bool TransferComplete() const {
        auto done = [](const Endpoint& tx, const Endpoint& rx) {
            for (const auto& kv : tx.tx) {
                auto rit = rx.rx.find(kv.first);
                if (rit == rx.rx.end() || rit->second.delivered != kv.second.offered) {
                    return false;
                }
            }
            return tx.rtx.size() == 0;
        };
        if (!done(client_, server_)) {
            return false;
        }
        if (bidirectional_ && !done(server_, client_)) {
            return false;
        }
        return true;
    }

    void DriveTransfer() {
        TrySend(client_, false);
        if (bidirectional_) {
            TrySend(server_, true);
        }
        const std::uint64_t deadline = faults_stop_ms_ + drain_budget_ms_;
        while (!events_.empty() && clock_.now() <= deadline) {
            Event ev = events_.top();
            events_.pop();
            if (ev.time > clock_.now()) {
                clock_.advance(ev.time - clock_.now());
            }
            Handle(ev);
            if (TransferComplete() && clock_.now() >= faults_stop_ms_) {
                break;
            }
        }
    }

    void DrainAfterFaults() {
        // After faults stop, remaining carriers stay up and the transfer must
        // finish within drain_budget_ms_ of simulated time.
        for (auto& c : carriers_) {
            if (!c.up) {
                RecoverCarrier(static_cast<int>(c.path_index));
            }
            c.paused = false;
        }
        const std::uint64_t start = clock_.now();
        while (!TransferComplete() && clock_.now() < start + drain_budget_ms_) {
            if (events_.empty()) {
                clock_.advance(1);
                OnTick();
                continue;
            }
            Event ev = events_.top();
            events_.pop();
            if (ev.time > clock_.now()) {
                clock_.advance(ev.time - clock_.now());
            }
            if (ev.kind == EventKind::Fail) {
                continue; // faults have stopped
            }
            Handle(ev);
        }
        if (!TransferComplete()) {
            Fail("transfer did not complete within the post-fault bound");
        }
        Trace("complete t=" + std::to_string(clock_.now()));
    }

    void Handle(const Event& ev) {
        switch (ev.kind) {
        case EventKind::Data:
            if (ev.carrier >= 0 && ev.carrier < carrier_count_ &&
                carriers_[static_cast<std::size_t>(ev.carrier)].generation != ev.frame.generation &&
                ev.frame.generation != 0) {
                // Stale generation after recovery: the TCP stream that carried
                // this copy is gone. Drop it; reliability re-injects if needed.
                Trace("stale-drop link=" + std::to_string(ev.frame.link));
                break;
            }
            if (ev.carrier >= 0 && ev.carrier < carrier_count_ &&
                !carriers_[static_cast<std::size_t>(ev.carrier)].up &&
                ev.frame.generation == carriers_[static_cast<std::size_t>(ev.carrier)].generation) {
                Trace("inflight-lost link=" + std::to_string(ev.frame.link));
                break;
            }
            OnData(ev.reverse, ev.frame);
            break;
        case EventKind::Ack:
            if (ev.carrier >= 0 && ev.carrier < carrier_count_ &&
                !carriers_[static_cast<std::size_t>(ev.carrier)].up) {
                break;
            }
            OnAck(ev.reverse, ev.ack);
            break;
        case EventKind::Fec:
            if (ev.carrier >= 0 && ev.carrier < carrier_count_ &&
                !carriers_[static_cast<std::size_t>(ev.carrier)].up) {
                break;
            }
            OnFec(ev.reverse, ev.fec);
            break;
        case EventKind::Fail:
            FailCarrier(ev.carrier);
            break;
        case EventKind::Recover:
            RecoverCarrier(ev.carrier);
            break;
        case EventKind::Tick:
            OnTick();
            break;
        }
    }

    void CheckIntegrity() {
        auto check = [&](const Endpoint& tx, const Endpoint& rx, const char* dir) {
            for (const auto& kv : tx.tx) {
                auto rit = rx.rx.find(kv.first);
                if (rit == rx.rx.end()) {
                    Fail(std::string(dir) + " missing receive flow");
                }
                if (rit->second.delivered != kv.second.offered) {
                    Fail(std::string(dir) + " stream bytes diverged cid=" + std::to_string(kv.first));
                }
                if (!rit->second.reorder.empty()) {
                    Fail(std::string(dir) + " reorder buffer not drained");
                }
            }
        };
        check(client_, server_, "c2s");
        if (bidirectional_) {
            check(server_, client_, "s2c");
        }
        if (paths32_.JoinedCarriers() == 0) {
            Fail("healthy 32-carrier joins disappeared");
        }
    }

    void Teardown() {
        client_.rtx.Clear();
        server_.rtx.Clear();
        client_.rx.clear();
        server_.rx.clear();
        client_.tx.clear();
        server_.tx.clear();
        client_.fec_cache.clear();
        server_.fec_cache.clear();
        paths_.Stop();
        paths32_.Stop();
        if (client_.rtx.size() != 0 || client_.rtx.bytes() != 0 ||
            server_.rtx.size() != 0 || server_.rtx.bytes() != 0) {
            Fail("teardown left retransmit state");
        }
        if (paths_.IsRunning() || paths32_.IsRunning() ||
            paths_.JoinedCarriers() != 0 || paths32_.JoinedCarriers() != 0) {
            Fail("teardown left path-manager state");
        }
        for (auto& c : carriers_) {
            if (c.up) {
                c.drain->BeginRetire();
            }
            if (c.drain->inflight() != 0) {
                Fail("teardown left carrier write inflight");
            }
        }
        Trace("teardown");
    }

    std::uint64_t seed_;
    SeededRng rng_;
    FakeClock clock_;
    std::ostringstream trace_;
    std::uint64_t event_count_ = 0;
    std::uint64_t delivered_bytes_ = 0;
    std::uint64_t next_event_seq_ = 1;
    std::priority_queue<Event, std::vector<Event>, std::greater<Event>> events_;

    int carrier_count_ = 3;
    int flow_count_ = 2;
    int payload_bytes_ = 64;
    int frames_per_flow_ = 8;
    bool bidirectional_ = false;
    bool enable_pto_ = false;
    bool enable_fast_ = false;
    bool enable_fec_ = false;
    bool high_rtt_ = false;
    std::uint64_t fault_until_ms_ = 80;
    std::uint64_t faults_stop_ms_ = 80;
    std::uint64_t drain_budget_ms_ = 8000;
    std::uint32_t xon_version_ = 1;

    mp::PathManager paths_;
    mp::PathManager paths32_;
    std::vector<Carrier> carriers_;
    Endpoint client_;
    Endpoint server_;
};

} // namespace ppp::test::dst
