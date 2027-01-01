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
#include <list>
#include <memory>
#include <unordered_map>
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

struct MuxRtxEntry;
struct MuxRtxPosition final {
    std::uint64_t key;
    MuxRtxEntry* entry;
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
    std::uint32_t                 fast_rtx_mark = 0;   ///< largest-acked value at the last fast retransmit (dedup).
    std::uint16_t                 orig_link_id = 0;  ///< Carrier link the frame was FIRST sent on (for per-link RTT attribution).
    std::uint16_t                 last_link_id = 0;  ///< Carrier link the frame was most recently (re)sent on (for per-link PTO).
    MuxDeliveryStamp delivery_stamp;
    std::size_t payload_bytes = 0;
    std::list<MuxRtxPosition>::iterator order;
};

class MuxRetransmitBuffer final {
public:
    // The order list and flow maps hold references into one another.
    MuxRetransmitBuffer() = default;
    MuxRetransmitBuffer(const MuxRetransmitBuffer&) = delete;
    MuxRetransmitBuffer& operator=(const MuxRetransmitBuffer&) = delete;
    MuxRetransmitBuffer(MuxRetransmitBuffer&&) = default;
    MuxRetransmitBuffer& operator=(MuxRetransmitBuffer&&) = default;

    /** Pack (connection_id, sequence) into one ordering key. */
    static constexpr std::uint64_t Key(std::uint32_t connection_id, std::uint32_t sequence) noexcept {
        return (static_cast<std::uint64_t>(connection_id) << 32) | sequence;
    }

    static constexpr std::uint32_t KeyCid(std::uint64_t key) noexcept {
        return static_cast<std::uint32_t>(key >> 32);
    }

    /**
     * Retain one freshly-sent frame.
     * @return false for an empty/invalid frame or when the byte cap would be exceeded.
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
        std::uint64_t initial_fast_delay_ms = 0) {
        const std::uint64_t key = Key(connection_id, sequence);
        // A duplicate consumes no additional credit, even at the cap.
        if (length <= 0 || (byte_cap > 0 &&
                (bytes_ >= byte_cap || static_cast<std::size_t>(length) > byte_cap - bytes_))) {
            return Find(key) != nullptr;
        }

        auto [flow, created] = cid_flight_.try_emplace(connection_id);
        auto& flight = flow->second;
        auto& entries = flight.entries;
        // Newly opened or stop-and-wait flows can reuse only the bucket
        // array from the previous drain. No key, stamp or frame survives.
        if (created && spare_.bucket_count() > 1) entries.swap(spare_);
        MuxRtxEntry* retained = nullptr;
        try {
            const auto [it, inserted] = entries.try_emplace(key);
            if (!inserted) return true;
            retained = &it->second;
            order_.push_back({key, retained});
            AddLinkBytes(link_id, static_cast<std::size_t>(length));
        } catch (...) {
            if (retained) {
                if (!order_.empty() && order_.back().entry == retained) order_.pop_back();
                entries.erase(key);
            }
            if (entries.empty()) cid_flight_.erase(flow);
            throw;
        }
        auto& entry = *retained;
        entry.buffer = buffer;
        entry.length = length;
        entry.first_sent_tick = now;
        entry.last_sent_tick = now;
        entry.orig_link_id = link_id;
        entry.last_link_id = link_id;
        entry.delivery_stamp = delivery_stamp;
        entry.payload_bytes = payload_bytes;
        entry.retry_delay_ms = initial_fast_delay_ms;
        // A fast ACK must be strictly ahead of this DSN. Zero itself is a
        // valid largest after wrap, so it cannot serve as the initial mark.
        entry.fast_rtx_mark = sequence;
        entry.order = (--order_.end());
        bytes_ += static_cast<std::size_t>(length);
        flight.bytes += static_cast<std::size_t>(length);
        flight.low = std::min(flight.low, sequence);
        flight.high = std::max(flight.high, sequence);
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
     * @p collect_fast is false, skip fast retries but still timestamp
     * newly observed gaps for the independent stall timer.
     * If supplied, @p cumulative_payload accumulates newly acknowledged payload
     * bytes across calls, saturating at UINT64_MAX regardless of carrier attribution.
     * If supplied, @p acknowledged_keys receives the keys released by this ACK.
     * @return RTT sample in ms from the first newly-acked entry that was never
     *         retransmitted (Karn's rule); 0 when no usable sample exists.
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
        std::uint64_t rtt_sample = 0;
        if (acknowledged_keys) acknowledged_keys->clear();
        if (nullptr != out_link_id) {
            *out_link_id = 0;
        }
        if (nullptr != out_link_acked_bytes) {
            out_link_acked_bytes->clear();
        }

        if (out_deliveries) out_deliveries->clear();

        // Late ACKs for a drained/reset flow require no scan of other flows.
        auto flow = cid_flight_.find(connection_id);
        if (flow == cid_flight_.end()) return 0;
        auto& flight = flow->second;
        auto& entries = flight.entries;
        bool newly_acked = false;
        std::uint32_t newest_acked = 0;
        const auto release = [&](auto it) {
            const auto seq = static_cast<std::uint32_t>(it->first);
            if (!newly_acked || largest - seq < largest - newest_acked) newest_acked = seq;
            newly_acked = true;
            const auto& entry = it->second;
            if (rtt_sample == 0 && entry.attempts == 0 && now >= entry.first_sent_tick) {
                rtt_sample = now - entry.first_sent_tick;
                if (out_link_id) *out_link_id = entry.orig_link_id;
            }
            // Delivery belongs to the link carrying the final transmission.
            // RTT sampling above intentionally remains tied to orig_link_id
            // and Karn's rule; these are separate accounting concepts.
            if (out_link_acked_bytes && entry.last_link_id != 0) {
                (*out_link_acked_bytes)[entry.last_link_id] += static_cast<std::size_t>(entry.length);
            }
            // Only an unambiguous first send can anchor a delivery sample.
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
            ReleaseLinkBytes(entry.last_link_id, static_cast<std::size_t>(entry.length));
            bytes_ -= static_cast<std::size_t>(entry.length);
            flight.bytes -= static_cast<std::size_t>(entry.length);
            flight.latest_acked_send = std::max(flight.latest_acked_send, entry.first_sent_tick);
            order_.erase(entry.order);
            return entries.erase(it);
        };

        // Clip cumulative ACK history to this CID's live sequence space.
        // Bound point lookups by the flight, not by any peer-supplied span.
        // A single range is cheap to test during a scan. For multiple ranges,
        // allow more point lookups to avoid testing each entry against each range.
        // Wide or sparse ranges still fall back to one walk of this CID.
        auto budget = entries.size() / (ranges.size() == 1 ? 4 : 2);
        auto pending = ranges.begin();
        for (; pending != ranges.end(); ++pending) {
            const auto& range = *pending;
            const auto first = std::max(range.start, flight.low);
            const auto last = std::min(range.end, flight.high);
            if (last < first) continue;
            // A dense flight and one range give an exact completion count.
            // Reserve once, never allocating for holes or stale ACK history.
            if (last != first && acknowledged_keys && ranges.size() == 1 &&
                flight.high - flight.low == entries.size() - 1) {
                acknowledged_keys->reserve(static_cast<std::size_t>(last - first) + 1);
            }
            if (last - first >= budget) break;
            budget -= last - first + 1;
            for (auto seq = last; ; --seq) {
                auto it = entries.find(Key(connection_id, seq));
                if (it != entries.end()) release(it);
                if (seq == first) break;
            }
            // At least half the entries remain, so these updates cannot wrap.
            if (first == flight.low) flight.low = last + 1;
            if (last == flight.high) flight.high = first - 1;
        }
        // Earlier ranges are exhausted. Only the unprocessed suffix can
        // match a remaining entry, even when ranges overlap or arrive unsorted.
        if (pending != ranges.end()) {
            std::uint32_t low = UINT32_MAX, high = 0;
            for (auto it = entries.begin(); it != entries.end();) {
                const auto seq = static_cast<std::uint32_t>(it->first);
                if (std::any_of(pending, ranges.end(), [seq](const MuxAckRange& range) {
                        return seq >= range.start && seq <= range.end;
                    })) {
                    it = release(it);
                } else {
                    low = std::min(low, seq);
                    high = std::max(high, seq);
                    ++it;
                }
            }
            if (entries.empty()) {
                if (entries.bucket_count() <= 16) entries.swap(spare_);
                cid_flight_.erase(flow);
                return rtt_sample;
            }
            flight.low = low;
            flight.high = high;
        }

        // In ordinary order, earlier DSNs can also sit across the wrap.
        const auto may_have_older = [&](std::uint32_t seq) {
            return flight.low < seq || flight.high - seq >= 0x80000000u;
        };
        const bool check_gaps = newly_acked && may_have_older(newest_acked);
        const bool check_fast = collect_fast && may_have_older(largest);
        if (!check_fast && !check_gaps) return rtt_sample;

        // Only a newly released frame starts the stall clock. A duplicate ACK
        // can still satisfy the fast retransmit time threshold for an old gap.
        for (auto& [key, entry] : entries) {
            const auto seq = static_cast<std::uint32_t>(key);
            const std::uint32_t gap = newest_acked - seq;
            if (check_gaps && !entry.gap_observed_tick && gap != 0 && gap < 0x80000000u) {
                entry.gap_observed_tick = now;
            }
            const std::uint32_t distance = largest - seq;
            if (!check_fast || entry.retry_source || distance >= 0x80000000u ||
                distance < fast_threshold || distance <= entry.fast_rtx_mark - seq ||
                now < entry.last_sent_tick ||
                now - entry.last_sent_tick < std::max(fast_time_threshold, entry.retry_delay_ms)) continue;
            // ACKs from the original flight say nothing about a replacement.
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
     * WIP-side variant: @p observed_gaps_only restricts collection to frames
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
        for (const auto& position : order_) {
            if (expired.size() >= max_count) {
                break;
            }
            const MuxRtxEntry& entry = *position.entry;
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
                expired.push_back(position.key);
            }
        }
    }

public:
    MuxRtxEntry* Find(std::uint64_t key) noexcept {
        auto flow = cid_flight_.find(KeyCid(key));
        if (flow == cid_flight_.end()) return nullptr;
        auto& entries = flow->second.entries;
        auto it = entries.find(key);
        return it == entries.end() ? nullptr : &it->second;
    }

    static std::uint64_t BackedOffPto(std::uint64_t base, std::uint32_t attempts,
        std::uint64_t maximum) noexcept {
        const auto shift = std::min<std::uint32_t>(attempts, 5);
        return base > (maximum >> shift) ? maximum : base << shift;
    }

    /** Multiple loss signals share one pending retry until it is actually written. */
    bool QueueRetry(std::uint64_t key, std::vector<std::uint64_t>& pending, const char* source) {
        auto* entry = Find(key);
        if (!entry || entry->retry_source) return false;
        pending.push_back(key);
        entry->retry_source = source;
        return true;
    }

    /** Account one retransmission of @p key on @p link_id. */
    void MarkRetransmitted(std::uint64_t key, std::uint64_t now,
        std::uint16_t link_id = 0, std::uint64_t retry_delay_ms = 0) noexcept {
        MuxRtxEntry* entry = Find(key);
        if (nullptr != entry) {
            entry->retry_source = nullptr;
            entry->retry_delay_ms = retry_delay_ms;
            if (entry->last_link_id != link_id) {
                try {
                    AddLinkBytes(link_id, static_cast<std::size_t>(entry->length));
                } catch (...) {
                    ReleaseLinkBytes(entry->last_link_id, static_cast<std::size_t>(entry->length));
                    entry->last_link_id = 0;
                    entry->attempts++;
                    entry->last_sent_tick = now;
                    return;
                }
                ReleaseLinkBytes(entry->last_link_id, static_cast<std::size_t>(entry->length));
            }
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
    void TakeLinkInflight(std::uint16_t link_id, std::vector<std::uint64_t>& out) {
        if (link_id == 0) {
            return;
        }
        for (const auto& [key, entry] : order_) {
            if (entry->last_link_id != link_id) {
                continue;
            }
            ReleaseLinkBytes(link_id, static_cast<std::size_t>(entry->length));
            // The numeric ID may be reused before this frame is retransmitted.
            // A late ACK must not supply an RTT/rate sample to its replacement.
            entry->orig_link_id = 0;
            entry->last_link_id = 0;
            entry->last_sent_tick = 0;
            if (!entry->retry_source) out.push_back(key);
            entry->retry_source = "exit";
        }
    }

    /** Drop every entry of one connection space (flow reset / flow release). */
    void EraseCid(std::uint32_t connection_id) {
        auto flow = cid_flight_.find(connection_id);
        if (flow == cid_flight_.end()) return;
        for (const auto& kv : flow->second.entries) {
            const auto& entry = kv.second;
            ReleaseLinkBytes(entry.last_link_id, static_cast<std::size_t>(entry.length));
            order_.erase(entry.order);
        }
        bytes_ -= flow->second.bytes;
        cid_flight_.erase(flow);
    }

    void Clear() noexcept {
        order_.clear();
        cid_flight_.clear();
        link_bytes_.clear();
        bytes_ = 0;
    }

    std::size_t size() const noexcept { return order_.size(); }
    std::size_t bytes() const noexcept { return bytes_; }

    /** Unacked bytes retained for one connection space (released by Ack / EraseCid). */
    std::size_t CidBytes(std::uint32_t connection_id) const noexcept {
        auto it = cid_flight_.find(connection_id);
        return it == cid_flight_.end() ? 0 : it->second.bytes;
    }

    /** Unacked bytes whose most recent transmission is assigned to @p link_id. */
    std::size_t LinkBytes(std::uint16_t link_id) const noexcept {
        if (link_id == 0) return 0;
        auto it = link_bytes_.find(link_id);
        return it == link_bytes_.end() ? 0 : it->second;
    }

private:
    void AddLinkBytes(std::uint16_t link_id, std::size_t length) {
        if (link_id != 0) {
            link_bytes_[link_id] += length;
        }
    }

    void ReleaseLinkBytes(std::uint16_t link_id, std::size_t length) noexcept {
        if (link_id == 0) return;
        auto it = link_bytes_.find(link_id);
        if (it == link_bytes_.end()) return;
        if (it->second <= length) it->second = 0;
        else it->second -= length;
    }

    struct CidFlight {
        std::unordered_map<std::uint64_t, MuxRtxEntry> entries;
        std::size_t bytes = 0;
        std::uint64_t latest_acked_send = 0;
        // Inclusive bounds in ordinary uint32 order. After a partial ACK
        // the bounds may include holes; they never exclude a live DSN.
        std::uint32_t low = UINT32_MAX;
        std::uint32_t high = 0;
    };

    // A single small empty table per session, never a cache of CIDs.
    std::unordered_map<std::uint64_t, MuxRtxEntry> spare_;

    // Rehash preserves entry addresses. Unlink before erasing the owning
    // map node so global PTO/exit scans can follow pointers without hashing.
    std::list<MuxRtxPosition>                                     order_;
    std::unordered_map<std::uint32_t, CidFlight>                   cid_flight_;
    std::unordered_map<std::uint16_t, std::size_t>                 link_bytes_;
    std::size_t                                                    bytes_ = 0;
};

} // namespace ppp::app::mux
