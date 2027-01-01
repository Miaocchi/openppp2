#pragma once

/**
 * @file MuxRetransmitBuffer.h
 * @brief Sender-side retransmission buffer for the vmux reliability
 *        sub-protocol (QUIC-style ACK + fast retransmit + PTO).
 * @license GPL-3.0
 *
 * Retains a shared_ptr copy of every reliably-sent frame until the peer's ACK
 * covers it, so a lost frame can be re-sent on another live carrier link with
 * its ORIGINAL sequence number (the receiver deduplicates). Keyed by
 * (connection_id, sequence); under ordering_compat the caller uses
 * connection_id 0 because the sequence space is already session-global.
 *
 * Bounded: a session-wide byte cap (Track fails when exceeded; the caller
 * degrades to fail_flow / session rebuild) and per-frame attempt accounting
 * (the caller tears down when attempts are exhausted). The caller also uses
 * bytes() / CidBytes() as a send window before frames go out (see
 * MuxTxBackpressure.h), so the Track cap is only a hard bound.
 *
 * Not thread-safe: strand-affine by design, like the rest of vmux state.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <unordered_map>
#include <tuple>
#include <utility>
#include <vector>

#include <ppp/app/mux/MuxAckTracker.h>

namespace ppp::app::mux {

// State of the carrier delivery clock when a new payload frame is sent.
struct MuxDeliveryStamp final {
    std::uint64_t prior_delivered = 0;
    std::uint64_t delivered_tick = 0;
    std::uint64_t first_sent_tick = 0;
    bool is_app_limited = false;
    bool valid = false;
};

struct MuxAckDelivery final {
    std::uint64_t bytes = 0;
    std::uint64_t sent_tick = 0;
    MuxDeliveryStamp stamp;

    void Merge(const MuxAckDelivery& delivery) noexcept {
        bytes += delivery.bytes;
        if (!stamp.valid || delivery.stamp.prior_delivered > stamp.prior_delivered ||
            (delivery.stamp.prior_delivered == stamp.prior_delivered &&
                (delivery.sent_tick > sent_tick || (delivery.sent_tick == sent_tick &&
                    stamp.is_app_limited && !delivery.stamp.is_app_limited)))) {
            sent_tick = delivery.sent_tick;
            stamp = delivery.stamp;
        }
    }
};

/** One retained outbound frame awaiting peer acknowledgment. */
struct MuxRtxEntry final {
    std::shared_ptr<std::uint8_t> buffer;         ///< Full vmux frame (header + payload).
    int                           length = 0;     ///< Frame length in bytes.
    std::uint32_t                 attempts = 0;   ///< Retransmissions already performed.
    std::uint64_t                 first_sent_tick = 0; ///< Tick of the first transmission.
    std::uint64_t                 last_sent_tick = 0;  ///< Tick of the most recent (re)transmission.
    const char*                   retry_source = nullptr; ///< One outstanding retry request across ACK, PTO and carrier exit.
    std::uint64_t                 retry_delay_ms = 0; ///< Initial carrier RTT for fast loss detection, then the replacement feedback interval.
    std::uint64_t                 gap_observed_tick = 0; ///< First ACK above the outstanding sequence.
    std::uint32_t                 fast_rtx_mark = 0;   ///< DSN until the first fast retry, then the advancing ACK watermark.
    std::uint16_t                 orig_link_id = 0;  ///< Carrier link the frame was FIRST sent on (for per-link RTT attribution).
    std::uint16_t                 last_link_id = 0;  ///< Carrier link the frame was most recently (re)sent on (for per-link PTO).
    MuxDeliveryStamp delivery_stamp;
    std::size_t payload_bytes = 0;
};

class MuxRetransmitBuffer final {
public:
    MuxRetransmitBuffer() = default;
    MuxRetransmitBuffer(const MuxRetransmitBuffer&) = delete;
    MuxRetransmitBuffer& operator=(const MuxRetransmitBuffer&) = delete;
    MuxRetransmitBuffer(MuxRetransmitBuffer&& other) { Swap(other); }
    MuxRetransmitBuffer& operator=(MuxRetransmitBuffer&& other) noexcept {
        if (this != &other) {
            Clear();
            Swap(other);
        }
        return *this;
    }

    /** Pack (connection_id, sequence) into one ordering key. */
    static constexpr std::uint64_t Key(std::uint32_t connection_id, std::uint32_t sequence) noexcept {
        return (static_cast<std::uint64_t>(connection_id) << 32) | sequence;
    }

    static constexpr std::uint32_t KeyCid(std::uint64_t key) noexcept {
        return static_cast<std::uint32_t>(key >> 32);
    }

    /**
     * Retain one freshly-sent frame.
     * @return false for invalid length, exhausted capacity or allocation failure.
     */
    bool Track(
        std::uint32_t connection_id,
        std::uint32_t sequence,
        const std::shared_ptr<std::uint8_t>& buffer,
        int length,
        std::uint64_t now,
        std::size_t byte_cap,
        std::uint16_t link_id = 0,
        const MuxDeliveryStamp& delivery_stamp = {},
        std::size_t payload_bytes = 0,
        std::uint64_t initial_fast_delay_ms = 0) noexcept {
        const auto key = Key(connection_id, sequence);
        const auto charge = static_cast<std::size_t>(length);
        const auto cap = byte_cap ? byte_cap : SIZE_MAX;
        if (length <= 0 || bytes_ > cap || charge > cap - bytes_) {
            return Find(key) != nullptr; // Retracking a live key is always a no-op.
        }

        // Commit owner and link accounting before publishing the non-owning
        // send-order links. The caller can fail just this flow on exhaustion.
        Node* retained = nullptr;
        try {
            auto& flight = cid_flight_[connection_id];
            auto& frames = flight.frames;
            // Monotonic sends append with a hint; allow wrap and sparse DSNs.
            auto hint = frames.end();
            if (!frames.empty() && key <= frames.rbegin()->first) {
                hint = frames.lower_bound(key);
                if (hint != frames.end() && hint->first == key) return true;
            }
            // The search above already ruled out duplicates. Construct the
            // frame once at the known position without a second key lookup.
            retained = &*frames.emplace_hint(hint, std::piecewise_construct,
                std::forward_as_tuple(key), std::tuple<>());
            AddLinkBytes(link_id, charge);
            flight.bytes += charge;
        } catch (...) {
            auto flow = cid_flight_.find(connection_id);
            if (flow != cid_flight_.end()) {
                if (retained) flow->second.frames.erase(key);
                if (flow->second.frames.empty()) cid_flight_.erase(flow);
            }
            return false;
        }

        auto& entry = retained->second.entry;
        entry.buffer = buffer;
        entry.length = length;
        entry.first_sent_tick = now;
        entry.last_sent_tick = now;
        entry.orig_link_id = link_id;
        entry.last_link_id = link_id;
        entry.delivery_stamp = delivery_stamp;
        entry.payload_bytes = payload_bytes;
        entry.retry_delay_ms = initial_fast_delay_ms;
        entry.fast_rtx_mark = sequence; // Zero is a valid ACK after wrap.
        sent_.Push(*retained);
        bytes_ += charge;
        return true;
    }

    /**
     * Release every entry of @p connection_id covered by the ACK ranges and
     * collect fast-retransmit candidates. A gap must be at least
     * @p fast_threshold sequence numbers behind @p largest and the most recent
     * send must be at least @p fast_time_threshold old. For a retransmitted
     * frame, its carrier feedback interval must also have elapsed and the
     * peer must have acknowledged data first sent after the retransmission.
     * A candidate is reported at most once per advancing @p largest. When
     * @p collect_fast is false, the fast-retry watermark is not advanced;
     * newly observed holes still start the independent gap timer.
     * If supplied, @p cumulative_payload accumulates newly acknowledged payload
     * bytes across calls, saturating at UINT64_MAX regardless of carrier attribution.
     * If supplied, @p acknowledged_keys is replaced even on an empty/late ACK.
     * @return RTT in ms from the newest newly-acked DSN with an unambiguous
     *         first send (Karn's rule); 0 when no usable sample exists.
     */
    std::uint64_t Ack(
        std::uint32_t connection_id,
        std::uint32_t largest,
        const std::vector<MuxAckRange>& ranges,
        std::uint64_t now,
        std::uint32_t fast_threshold,
        std::uint64_t fast_time_threshold,
        std::vector<std::uint64_t>& fast_candidates,
        std::uint16_t* out_link_id = nullptr,
        std::unordered_map<std::uint16_t, std::size_t>* out_link_acked_bytes = nullptr,
        std::unordered_map<std::uint16_t, MuxAckDelivery>* out_deliveries = nullptr,
        std::uint64_t* cumulative_payload = nullptr,
        bool collect_fast = true,
        std::vector<std::uint64_t>* acknowledged_keys = nullptr) {
        if (out_link_id) *out_link_id = 0;
        if (out_link_acked_bytes) out_link_acked_bytes->clear();
        if (out_deliveries) out_deliveries->clear();
        if (acknowledged_keys) acknowledged_keys->clear();

        auto flow = cid_flight_.find(connection_id);
        if (flow == cid_flight_.end()) return 0;
        auto& flight = flow->second;
        auto& frames = flight.frames;
        bool newly_acked = false;
        std::uint32_t newest_acked = 0;
        std::uint64_t rtt_sample = 0;
        std::uint32_t sample_seq = 0;

        // ACK ranges are inclusive, not necessarily disjoint or sorted. Walk
        // just the live DSNs in this flow, never the numeric width of a range.
        for (const auto& range : ranges) {
            if (frames.empty()) break;
            const auto start = Key(connection_id, range.start);
            const auto end = Key(connection_id, range.end);
            if (end < frames.begin()->first || start > frames.rbegin()->first) continue;
            auto it = start <= frames.begin()->first ? frames.begin() : frames.lower_bound(start);
            while (it != frames.end() && it->first <= end) {
                const auto seq = static_cast<std::uint32_t>(it->first);
                const auto& entry = it->second.entry;
                if (entry.attempts == 0 && now > entry.first_sent_tick &&
                    (!rtt_sample || largest - seq < largest - sample_seq)) {
                    sample_seq = seq;
                    rtt_sample = now - entry.first_sent_tick;
                    if (out_link_id) *out_link_id = entry.orig_link_id;
                }
                // Credit the final carrier, but use only an original send
                // to anchor a delivery sample or an RTT.
                if (out_link_acked_bytes && entry.last_link_id != 0) {
                    (*out_link_acked_bytes)[entry.last_link_id] += static_cast<std::size_t>(entry.length);
                }
                if (out_deliveries && entry.last_link_id != 0 && entry.attempts == 0 &&
                    entry.delivery_stamp.valid && entry.payload_bytes != 0) {
                    (*out_deliveries)[entry.last_link_id].Merge(
                        {entry.payload_bytes, entry.first_sent_tick, entry.delivery_stamp});
                }
                if (cumulative_payload) {
                    *cumulative_payload = entry.payload_bytes > UINT64_MAX - *cumulative_payload
                        ? UINT64_MAX : *cumulative_payload + entry.payload_bytes;
                }
                if (acknowledged_keys) acknowledged_keys->push_back(it->first);
                if (!newly_acked || largest - seq < largest - newest_acked) newest_acked = seq;
                newly_acked = true;
                flight.bytes -= static_cast<std::size_t>(entry.length);
                flight.latest_acked_send = std::max(flight.latest_acked_send, entry.first_sent_tick);
                Release(*it);
                it = frames.erase(it);
            }
        }
        if (frames.empty()) {
            cid_flight_.erase(flow);
            return rtt_sample;
        }

        // In the common in-order case not even the first remaining DSN
        // precedes the feedback. Across wrap the older DSNs can be at the
        // high end of the numeric tree, so never stop at the low prefix then.
        const auto high = static_cast<std::uint32_t>(frames.rbegin()->first);
        const auto wraps = [high](std::uint32_t ref) {
            return high > ref && high - ref > 0x80000000u;
        };
        const bool wrapped = (newly_acked && wraps(newest_acked)) || (collect_fast && wraps(largest));
        const auto limit = collect_fast ? std::max(largest, newest_acked) : newest_acked;
        for (auto& [key, item] : frames) {
            const auto seq = static_cast<std::uint32_t>(key);
            if (!wrapped && seq >= limit) break;
            auto& entry = item.entry;
            // New delivery starts the hole clock only once. A duplicate ACK
            // may still satisfy the time threshold for a fast retry.
            const std::uint32_t gap = newest_acked - seq;
            if (newly_acked && entry.gap_observed_tick == 0 && gap && gap < 0x80000000u) {
                entry.gap_observed_tick = now;
                if (now && !entry.attempts && entry.last_link_id) {
                    auto& link = link_flight_.find(entry.last_link_id)->second;
                    if (!link.gaps || now < link.first_gap) link.first_gap = now;
                    ++link.gaps;
                }
            }
            const std::uint32_t distance = largest - seq;
            if (!collect_fast || entry.retry_source || distance >= 0x80000000u ||
                distance < fast_threshold || distance <= entry.fast_rtx_mark - seq ||
                now < entry.last_sent_tick ||
                now - entry.last_sent_tick < std::max(fast_time_threshold, entry.retry_delay_ms)) continue;
            // An ACK from the original flight cannot spend a replacement's retry budget.
            if (entry.attempts != 0 && flight.latest_acked_send <= entry.last_sent_tick) continue;
            fast_candidates.push_back(key);
            entry.fast_rtx_mark = largest;
        }
        return rtt_sample;
    }

    /**
     * Collect keys whose last (re)transmission is older than the per-entry
     * exponential-backoff PTO, oldest first, bounded by @p max_count.
     * A nonzero link_id restricts collection to that carrier's current flight.
     *
     * Each entry's timeout is  base_pto << min(attempts, 5)  using saturating
     * shift-left (so it never overflows to zero), then clamped to @p pto_max.
     * This prevents the 8 retransmissions from firing in a flat 8*PTO burst
     * and instead follows the QUIC/RFC 6298 exponential backoff principle.
     *
     * @p link_ptos optionally overrides base_pto with the current carrier's
     * feedback interval.
     */
    void CollectExpired(std::uint64_t now, std::uint64_t base_pto,
        std::uint64_t pto_max, std::size_t max_count,
        std::vector<std::uint64_t>& expired, std::uint16_t link_id = 0,
        const std::unordered_map<std::uint16_t, std::uint64_t>* link_ptos = nullptr) const {
        CollectExpiredImpl(now, base_pto, pto_max, max_count, expired, link_id,
            link_ptos, false);
    }

    /**
     * With @p observed_gaps_only, restrict collection to frames
     * whose hole was first observed by a later ACK at least @p base_pto ago and
     * that have never been retransmitted — a carrier-wide ACK clock can keep
     * moving while one flow is stuck behind an older missing DSN.
     */
    void CollectExpired(std::uint64_t now, std::uint64_t base_pto,
        std::uint64_t pto_max, std::size_t max_count,
        std::vector<std::uint64_t>& expired, std::uint16_t link_id,
        bool observed_gaps_only,
        const std::unordered_map<std::uint16_t, std::uint64_t>* link_ptos = nullptr) const {
        CollectExpiredImpl(now, base_pto, pto_max, max_count, expired, link_id,
            link_ptos, observed_gaps_only);
    }

private:
    void CollectExpiredImpl(std::uint64_t now, std::uint64_t base_pto,
        std::uint64_t pto_max, std::size_t max_count,
        std::vector<std::uint64_t>& expired, std::uint16_t link_id,
        const std::unordered_map<std::uint16_t, std::uint64_t>* link_ptos,
        bool observed_gaps_only) const {
        if (link_id) {
            const auto carrier = link_flight_.find(link_id);
            if (carrier == link_flight_.end() || !carrier->second.bytes) return;
            // Most maintenance ticks have no mature original hole. A
            // conservative minimum can admit an early scan but never hide
            // a candidate. Global PTO/exit scans keep original send order.
            const auto& link = carrier->second;
            if (observed_gaps_only && (!link.gaps || now < link.first_gap ||
                    now - link.first_gap < base_pto)) return;
        }
        for (auto node = sent_.head; node; node = node->second.sent.next) {
            if (expired.size() >= max_count) {
                break;
            }
            const auto& entry = node->second.entry;
            if (entry.retry_source || (link_id != 0 && entry.last_link_id != link_id)) {
                continue;
            }
            if (now < entry.last_sent_tick) {
                continue;
            }
            if (observed_gaps_only && (entry.attempts != 0 ||
                    entry.gap_observed_tick == 0 || now < entry.gap_observed_tick ||
                    now - entry.gap_observed_tick < base_pto)) {
                continue;
            }
            // Saturating shift-left: base_pto << shift, clamped to UINT64_MAX.
            std::uint64_t effective = base_pto;
            if (link_ptos) {
                const auto carrier = link_ptos->find(entry.last_link_id);
                if (carrier != link_ptos->end()) effective = carrier->second;
            }
            effective = BackedOffPto(effective, entry.attempts, pto_max);
            if (entry.attempts != 0) effective = std::max(effective, entry.retry_delay_ms);
            if ((now - entry.last_sent_tick) >= effective) {
                expired.push_back(node->first);
            }
        }
    }

public:
    /** Borrowed until release. Use the buffer's operations to change retry and link state. */
    MuxRtxEntry* Find(std::uint64_t key) noexcept {
        auto node = FindNode(key);
        return node ? &node->second.entry : nullptr;
    }

private:
    struct Frame;
    // Point both FIFO hooks at the map element itself. Its immutable packed
    // key serves ACK lookups, timeouts and retries without a second key copy.
    using Node = std::pair<const std::uint64_t, Frame>;

    Node* FindNode(std::uint64_t key) noexcept {
        auto flow = cid_flight_.find(KeyCid(key));
        if (flow == cid_flight_.end()) return nullptr;
        auto& frames = flow->second.frames;
        // The window check normally asks about the next unsent DSN.
        if (frames.empty() || key > frames.rbegin()->first) return nullptr;
        auto it = frames.find(key);
        return it == frames.end() ? nullptr : &*it;
    }

public:
    static std::uint64_t BackedOffPto(std::uint64_t base, std::uint32_t attempts,
        std::uint64_t maximum) noexcept {
        const auto shift = std::min<std::uint32_t>(attempts, 5);
        return base > (maximum >> shift) ? maximum : base << shift;
    }

    /** One live retry per frame. ACK, reset and send unlink it immediately. */
    bool QueueRetry(std::uint64_t key, const char* source,
        std::vector<std::uint64_t>* added = nullptr) {
        auto node = FindNode(key);
        if (!node || !source || node->second.entry.retry_source) return false;
        if (added) added->push_back(key);
        Enqueue(*node, source);
        return true;
    }

    /** Also report the newly queued key to callers collecting a batch. */
    bool QueueRetry(std::uint64_t key, std::vector<std::uint64_t>& added, const char* source) {
        return QueueRetry(key, source, &added);
    }

    std::size_t PendingCount() const noexcept { return retries_.size; }

    /** Peek without removing. A refusal must leave this hole at the head. */
    const MuxRtxEntry* NextRetry(std::uint64_t& key) const noexcept {
        if (!retries_.head) return nullptr;
        key = retries_.head->first;
        return &retries_.head->second.entry;
    }

    bool HasPendingRetry(std::uint32_t connection_id) const noexcept {
        if (!retries_.head) return false;
        const auto flow = cid_flight_.find(connection_id);
        return flow != cid_flight_.end() && flow->second.pending != 0;
    }

    void CancelRetry(std::uint64_t key) noexcept {
        if (auto node = FindNode(key)) Dequeue(*node);
    }

    /** Account one retransmission of @p key on @p link_id. */
    void MarkRetransmitted(std::uint64_t key, std::uint64_t now,
        std::uint16_t link_id = 0, std::uint64_t retry_delay_ms = 0) noexcept {
        if (auto node = FindNode(key)) {
            Dequeue(*node);
            auto entry = &node->second.entry;
            entry->retry_delay_ms = retry_delay_ms;
            if (entry->last_link_id != link_id) {
                try {
                    AddLinkBytes(link_id, static_cast<std::size_t>(entry->length));
                } catch (...) {
                    // The write already happened. Do not retain credit on the
                    // old carrier or count an unrecorded delivery on the new one.
                    link_id = 0;
                }
            }
            ReleaseLink(*entry, entry->last_link_id == link_id);
            entry->attempts++;
            entry->last_sent_tick = now;
            entry->last_link_id = link_id;
        }
    }

    /**
     * Carrier exit: collect, oldest first, every unacked entry whose most recent
     * (re)transmission went out on @p link_id, and orphan it (last_link_id = 0,
     * last_sent_tick = 0) so it is re-sent on a live carrier exactly once and a
     * later carrier reusing the same id cannot claim it. link_id 0 is "unknown"
     * and never matches.
     */
    void TakeLinkInflight(std::uint16_t link_id, std::vector<std::uint64_t>* added = nullptr) {
        if (!LinkBytes(link_id)) return;
        for (auto node = sent_.head; node; node = node->second.sent.next) {
            auto& entry = node->second.entry;
            if (entry.last_link_id != link_id) continue;
            if (added && !entry.retry_source) added->push_back(node->first);
            Enqueue(*node, "exit");
            ReleaseLink(entry);
            // A late ACK must not supply a sample to a carrier reusing this ID.
            entry.orig_link_id = 0;
            entry.last_link_id = 0;
            entry.last_sent_tick = 0;
        }
    }

    void TakeLinkInflight(std::uint16_t link_id, std::vector<std::uint64_t>& added) {
        TakeLinkInflight(link_id, &added);
    }

    /** Visit live keys without allocating a second index. Do not mutate the flight during the visit. */
    template <class Visitor>
    void VisitCidKeys(std::uint32_t connection_id, Visitor&& visit) const {
        auto flow = cid_flight_.find(connection_id);
        if (flow == cid_flight_.end()) return;
        for (const auto& kv : flow->second.frames) visit(kv.first);
    }

    /** Drop every entry of one connection space (flow reset / flow release). */
    void EraseCid(std::uint32_t connection_id) {
        auto flow = cid_flight_.find(connection_id);
        if (flow == cid_flight_.end()) return;
        for (auto& kv : flow->second.frames) Release(kv);
        cid_flight_.erase(flow);
    }

    void Clear() noexcept {
        sent_ = {};
        retries_ = {};
        cid_flight_.clear();
        link_flight_.clear();
        bytes_ = 0;
    }

    std::size_t size() const noexcept { return sent_.size; }
    std::size_t bytes() const noexcept { return bytes_; }

    /** Unacked bytes retained for one connection space (released by Ack / EraseCid). */
    std::size_t CidBytes(std::uint32_t connection_id) const noexcept {
        auto it = cid_flight_.find(connection_id);
        return it == cid_flight_.end() ? 0 : it->second.bytes;
    }

    /** Unacked bytes whose most recent transmission is assigned to @p link_id. */
    std::size_t LinkBytes(std::uint16_t link_id) const noexcept {
        if (link_id == 0) return 0;
        auto it = link_flight_.find(link_id);
        return it == link_flight_.end() ? 0 : it->second.bytes;
    }

private:
    struct LinkFlight {
        std::size_t bytes = 0;
        std::size_t gaps = 0;        // Observed holes still on their first attempt.
        std::uint64_t first_gap = 0; // Lower bound until the last hole leaves.
    };

    void AddLinkBytes(std::uint16_t link_id, std::size_t length) {
        if (link_id != 0) link_flight_[link_id].bytes += length;
    }

    void ReleaseLink(const MuxRtxEntry& entry, bool same_carrier_retry = false) noexcept {
        if (!entry.last_link_id) return;
        auto& link = link_flight_.find(entry.last_link_id)->second;
        if (!entry.attempts && entry.gap_observed_tick) --link.gaps;
        if (!same_carrier_retry) link.bytes -= static_cast<std::size_t>(entry.length);
    }

    // The per-CID trees own the frames; their addresses stay stable on
    // insertion and rehash. Each frame can be on two independent FIFO lists:
    // original send order for PTO, and first request order for pending repair.
    // Neither list allocates, shifts a backlog, or outlives the owner.
    struct Links {
        Node* prev = nullptr;
        Node* next = nullptr;
    };

    struct Frame {
        MuxRtxEntry entry;
        Links sent;
        Links retry;
    };

    template <Links Frame::* Hook>
    struct Chain {
        Node* head = nullptr;
        Node* tail = nullptr;
        std::size_t size = 0;

        static Links& HookOf(Node& node) noexcept { return node.second.*Hook; }

        void Push(Node& node) noexcept {
            HookOf(node).prev = tail;
            if (tail) HookOf(*tail).next = &node;
            else head = &node;
            tail = &node;
            ++size;
        }

        void Erase(Node& node) noexcept {
            auto& links = HookOf(node);
            if (links.prev) HookOf(*links.prev).next = links.next;
            else head = links.next;
            if (links.next) HookOf(*links.next).prev = links.prev;
            else tail = links.prev;
            links = {};
            --size;
        }
    };

    struct CidFlight {
        std::map<std::uint64_t, Frame> frames;
        std::size_t bytes = 0;
        std::size_t pending = 0;
        std::uint64_t latest_acked_send = 0;
    };

    void Enqueue(Node& node, const char* source) noexcept {
        if (!node.second.entry.retry_source) {
            retries_.Push(node);
            ++cid_flight_.find(KeyCid(node.first))->second.pending;
        }
        node.second.entry.retry_source = source;
    }

    void Dequeue(Node& node) noexcept {
        if (node.second.entry.retry_source) {
            retries_.Erase(node);
            --cid_flight_.find(KeyCid(node.first))->second.pending;
            node.second.entry.retry_source = nullptr;
        }
    }

    void Release(Node& node) noexcept {
        const auto length = static_cast<std::size_t>(node.second.entry.length);
        ReleaseLink(node.second.entry);
        bytes_ -= length;
        Dequeue(node);
        sent_.Erase(node);
    }

    void Swap(MuxRetransmitBuffer& other) noexcept {
        cid_flight_.swap(other.cid_flight_);
        link_flight_.swap(other.link_flight_);
        std::swap(sent_, other.sent_);
        std::swap(retries_, other.retries_);
        std::swap(bytes_, other.bytes_);
    }

    Chain<&Frame::sent> sent_;
    Chain<&Frame::retry> retries_;
    std::size_t bytes_ = 0;
    std::unordered_map<std::uint32_t, CidFlight> cid_flight_;
    std::unordered_map<std::uint16_t, LinkFlight> link_flight_;
};

} // namespace ppp::app::mux
