#define BOOST_TEST_MODULE vmux_retransmit_buffer_test
#include <boost/test/included/unit_test.hpp>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <ppp/app/mux/MuxRetransmitBuffer.h>

namespace mux = ppp::app::mux;

namespace {
    std::shared_ptr<std::uint8_t> make_frame(int value) {
        auto buffer = std::make_shared<std::uint8_t>(static_cast<std::uint8_t>(value));
        return buffer;
    }
}

BOOST_AUTO_TEST_CASE(track_retain_and_release_on_ack) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_TEST(rtx.Track(7, 1, make_frame(1), 100, 1000, 1 << 20));
    BOOST_TEST(rtx.Track(7, 2, make_frame(2), 100, 1010, 1 << 20));
    BOOST_TEST(rtx.size() == 2u);
    BOOST_TEST(rtx.bytes() == 200u);

    std::vector<std::uint64_t> fast;
    std::vector<mux::MuxAckRange> ranges = { {1, 1} };
    const std::uint64_t sample = rtx.Ack(7, 1, ranges, 1100, 3, 0, fast);

    BOOST_TEST(sample == 100u); // 1100 - 1000, entry never retransmitted.
    BOOST_TEST(rtx.size() == 1u);
    BOOST_TEST(rtx.bytes() == 100u);
    BOOST_TEST(fast.empty());
}

BOOST_AUTO_TEST_CASE(orphaned_carrier_cannot_measure_a_replacement_with_the_same_id) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_REQUIRE(rtx.Track(7, 1, make_frame(1), 100, 1000, 1024, 3));
    std::vector<std::uint64_t> pending;
    rtx.TakeLinkInflight(3, pending);
    BOOST_REQUIRE_EQUAL(pending.size(), 1u);
    BOOST_TEST(rtx.LinkBytes(3) == 0u);
    BOOST_REQUIRE(rtx.Track(7, 2, make_frame(2), 50, 1050, 1024, 3));
    std::vector<std::uint64_t> fast;
    std::uint16_t sample_link = 9;
    std::unordered_map<std::uint16_t, std::size_t> acknowledged;
    rtx.Ack(7, 1, {{1, 1}}, 1100, 3, 0, fast, &sample_link, &acknowledged);
    BOOST_TEST(sample_link == 0u);
    BOOST_TEST(acknowledged.empty());
    BOOST_TEST(rtx.LinkBytes(3) == 50u);
}

BOOST_AUTO_TEST_CASE(track_refuses_to_exceed_the_byte_cap) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_TEST(rtx.Track(0, 1, make_frame(1), 400, 1000, 500));
    BOOST_TEST(!rtx.Track(0, 2, make_frame(2), 400, 1000, 500));
    BOOST_TEST(!rtx.Track(1, 1, make_frame(3), 0, 1000, 0));
    BOOST_TEST(!rtx.Track(1, 1, make_frame(3), -1, 1000, 0));
    BOOST_TEST(rtx.size() == 1u);
    BOOST_TEST(rtx.bytes() == 400u);
}

BOOST_AUTO_TEST_CASE(disabled_fast_retransmit_releases_acked_frames_without_marking_holes) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_REQUIRE(rtx.Track(7, 1, make_frame(1), 100, 1000, 1024, 2));
    BOOST_REQUIRE(rtx.Track(7, 4, make_frame(4), 100, 1010, 1024, 3));
    BOOST_REQUIRE(rtx.Track(9, 4, make_frame(4), 40, 1020, 1024, 1));

    std::vector<std::uint64_t> fast;
    std::uint16_t link = 0;
    std::unordered_map<std::uint16_t, std::size_t> acked;
    const auto sample = rtx.Ack(7, 4, {{4, 4}}, 1100, 3, 0, fast, &link, &acked,
        nullptr, nullptr, false);
    BOOST_TEST(sample == 90u);
    BOOST_TEST(link == 3u);
    BOOST_TEST(acked.at(3) == 100u);
    BOOST_TEST(rtx.CidBytes(7) == 100u);
    BOOST_TEST(rtx.CidBytes(9) == 40u);
    BOOST_TEST(fast.empty());

    // A duplicate ACK can still discover the hole if collection is requested.
    rtx.Ack(7, 4, {{4, 4}}, 1101, 3, 0, fast, &link, &acked);
    BOOST_REQUIRE_EQUAL(fast.size(), 1u);
    BOOST_TEST(fast.front() == mux::MuxRetransmitBuffer::Key(7, 1));
    BOOST_TEST(acked.empty());

    rtx.EraseCid(7);
    link = 9;
    acked[3] = 100;
    BOOST_TEST(rtx.Ack(7, 4, {{1, 4}}, 1102, 3, 0, fast, &link, &acked) == 0u);
    BOOST_TEST(link == 0u);
    BOOST_TEST(acked.empty());
    BOOST_TEST(fast.size() == 1u);
    BOOST_TEST(rtx.bytes() == 40u);
}

BOOST_AUTO_TEST_CASE(fast_retransmit_candidates_follow_the_distance_rule) {
    mux::MuxRetransmitBuffer rtx;
    for (std::uint32_t seq = 1; seq <= 6; ++seq) {
        BOOST_TEST(rtx.Track(3, seq, make_frame((int)seq), 10, 1000, 1 << 20));
    }

    // ACK covers 4..6 with largest 6: seq 1..3 sit at least 3 below largest.
    std::vector<std::uint64_t> fast;
    std::vector<mux::MuxAckRange> ranges = { {4, 6} };
    rtx.Ack(3, 6, ranges, 2000, 3, 0, fast);

    BOOST_TEST(rtx.size() == 3u); // 4..6 released.
    BOOST_REQUIRE_EQUAL(fast.size(), 3u);
    for (std::uint64_t key : fast) {
        const std::uint32_t seq = static_cast<std::uint32_t>(key & 0xFFFFFFFFu);
        BOOST_TEST(seq <= 3u);
    }

    // Same largest again: no duplicate candidates (fast_rtx_mark dedup).
    std::vector<std::uint64_t> fast_again;
    std::vector<mux::MuxAckRange> ranges_again = { {7, 7} };
    rtx.Track(3, 7, make_frame(7), 10, 1000, 1 << 20);
    rtx.Ack(3, 6, ranges_again, 2100, 3, 0, fast_again); // largest unchanged at 6
    BOOST_TEST(fast_again.empty());
}

BOOST_AUTO_TEST_CASE(no_rtt_sample_from_retransmitted_frames) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_TEST(rtx.Track(0, 1, make_frame(1), 10, 1000, 1 << 20));
    rtx.MarkRetransmitted(mux::MuxRetransmitBuffer::Key(0, 1), 1500);

    std::vector<std::uint64_t> fast;
    std::vector<mux::MuxAckRange> ranges = { {1, 1} };
    const std::uint64_t sample = rtx.Ack(0, 1, ranges, 2000, 3, 0, fast);
    BOOST_TEST(sample == 0u); // Karn's rule: retransmitted frames give no sample.
}

BOOST_AUTO_TEST_CASE(advancing_acks_do_not_retry_a_recent_replacement) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_REQUIRE(rtx.Track(9, 1, make_frame(1), 100, 1000, 1024, 1));
    const auto key = rtx.Key(9, 1);
    std::vector<std::uint64_t> fast;
    rtx.Ack(9, 8, {{8, 8}}, 1200, 3, 50, fast);
    BOOST_REQUIRE_EQUAL(fast.size(), 1u);
    rtx.MarkRetransmitted(key, 1200, 2);

    // Delayed ACKs for later original packets arrive while the replacement
    // is still on its way. Acting on each hint used to spend all eight retries.
    for (std::uint32_t i = 1; i <= 10; ++i) {
        fast.clear();
        rtx.Ack(9, 8 + i, {{8 + i, 8 + i}}, 1200 + i, 3, 50, fast);
        if (!fast.empty()) rtx.MarkRetransmitted(key, 1200 + i, 2);
    }
    BOOST_TEST(rtx.Find(key)->attempts == 1u);
    fast.clear();
    BOOST_REQUIRE(rtx.Track(9, 22, make_frame(22), 100, 1201, 1024, 2));
    rtx.Ack(9, 22, {{22, 22}}, 1250, 3, 50, fast);
    BOOST_REQUIRE_EQUAL(fast.size(), 1u);
    BOOST_TEST(fast.front() == key);
}

BOOST_AUTO_TEST_CASE(delayed_original_acks_cannot_spend_the_replacements_retry_budget) {
    mux::MuxRetransmitBuffer rtx;
    for (unsigned seq = 1; seq <= 12; ++seq) {
        BOOST_REQUIRE(rtx.Track(9, seq, make_frame(seq), 100, 1000, 4096, 1));
    }
    const auto key = rtx.Key(9, 1);
    std::vector<std::uint64_t> fast;
    rtx.Ack(9, 4, {{2, 4}}, 1200, 3, 25, fast);
    BOOST_REQUIRE_EQUAL(fast.size(), 1u);
    rtx.MarkRetransmitted(key, 1200, 2);
    for (unsigned seq = 5; seq <= 12; ++seq) {
        fast.clear();
        const auto now = 1200 + 125 * (seq - 4);
        rtx.Ack(9, seq, {{2, seq}}, now, 3, 25, fast);
        if (!fast.empty()) rtx.MarkRetransmitted(key, now, 2);
    }
    BOOST_TEST(rtx.Find(key)->attempts == 1u);
    BOOST_REQUIRE(rtx.Track(9, 13, make_frame(13), 100, 2210, 4096, 1));
    fast.clear();
    rtx.Ack(9, 13, {{2, 13}}, 2300, 3, 25, fast);
    BOOST_REQUIRE_EQUAL(fast.size(), 1u);
    BOOST_TEST(fast.front() == key);
}

BOOST_AUTO_TEST_CASE(pending_hole_has_a_single_retry_across_ack_pto_and_carrier_exit) {
    mux::MuxRetransmitBuffer rtx;
    const auto key = rtx.Key(9, 1);
    BOOST_REQUIRE(rtx.Track(9, 1, make_frame(1), 100, 1000, 1024, 1));
    std::vector<std::uint64_t> pending, fast, expired;
    BOOST_REQUIRE(rtx.QueueRetry(key, pending, "fast"));
    rtx.Ack(9, 9, {{9, 9}}, 2000, 3, 50, fast);
    rtx.CollectExpired(2000, 100, 60000, 32, expired);
    BOOST_TEST(fast.empty());
    BOOST_TEST(expired.empty());
    rtx.TakeLinkInflight(1, pending);
    BOOST_REQUIRE_EQUAL(pending.size(), 1u);
    BOOST_TEST(rtx.Find(key)->last_link_id == 0u);
    BOOST_TEST(rtx.LinkBytes(1) == 0u);
    rtx.MarkRetransmitted(key, 2000, 2);
    BOOST_TEST(!rtx.Find(key)->retry_source);
    rtx.TakeLinkInflight(2, fast);
    BOOST_REQUIRE_EQUAL(fast.size(), 1u);
    BOOST_TEST(fast.front() == key);
}

BOOST_AUTO_TEST_CASE(pto_tracks_the_current_carrier_and_falls_back_for_unknown_links) {
    mux::MuxRetransmitBuffer rtx;
    const std::unordered_map<std::uint16_t, std::uint64_t> ptos = {{1, 900}, {2, 100}};
    for (std::uint16_t link = 1; link <= 3; ++link) {
        BOOST_REQUIRE(rtx.Track(9, link, make_frame(link), 100, 1000, 1024, link));
    }
    std::vector<std::uint64_t> expired;
    rtx.CollectExpired(1300, 200, 60000, 32, expired, 0, &ptos);
    BOOST_REQUIRE_EQUAL(expired.size(), 2u);
    BOOST_TEST(expired[0] == rtx.Key(9, 2));
    BOOST_TEST(expired[1] == rtx.Key(9, 3));
    rtx.MarkRetransmitted(expired[0], 1300, 1);
    expired.clear();
    rtx.CollectExpired(3099, 200, 60000, 32, expired, 1, &ptos);
    BOOST_REQUIRE_EQUAL(expired.size(), 1u);
    BOOST_TEST(expired[0] == rtx.Key(9, 1));
    expired.clear();
    rtx.CollectExpired(3100, 200, 60000, 32, expired, 1, &ptos);
    BOOST_REQUIRE_EQUAL(expired.size(), 2u);
    BOOST_TEST(expired[1] == rtx.Key(9, 2));
}

BOOST_AUTO_TEST_CASE(collect_expired_respects_pto_and_count_bound) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_TEST(rtx.Track(0, 1, make_frame(1), 10, 1000, 1 << 20));
    BOOST_TEST(rtx.Track(0, 2, make_frame(2), 10, 1500, 1 << 20));
    BOOST_TEST(rtx.Track(0, 3, make_frame(3), 10, 1900, 1 << 20));

    std::vector<std::uint64_t> expired;
    rtx.CollectExpired(2000, 400, 60000, 32, expired); // entries idle >= 400ms: seq 1 and 2
    BOOST_REQUIRE_EQUAL(expired.size(), 2u);

    std::vector<std::uint64_t> bounded;
    rtx.CollectExpired(2000, 400, 60000, 1, bounded);
    BOOST_REQUIRE_EQUAL(bounded.size(), 1u);

    std::vector<std::uint64_t> none;
    rtx.CollectExpired(1100, 400, 60000, 32, none);
    BOOST_TEST(none.empty());
}

BOOST_AUTO_TEST_CASE(erase_cid_drops_only_that_space) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_TEST(rtx.Track(1, 1, make_frame(1), 10, 1000, 1 << 20));
    BOOST_TEST(rtx.Track(2, 1, make_frame(2), 20, 1000, 1 << 20));

    rtx.EraseCid(1);
    BOOST_TEST(rtx.size() == 1u);
    BOOST_TEST(rtx.bytes() == 20u);
    BOOST_TEST(rtx.Find(mux::MuxRetransmitBuffer::Key(2, 1)) != nullptr);

    rtx.Clear();
    BOOST_TEST(rtx.size() == 0u);
    BOOST_TEST(rtx.bytes() == 0u);
}

BOOST_AUTO_TEST_CASE(duplicate_track_is_a_noop) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_TEST(rtx.Track(0, 5, make_frame(5), 10, 1000, 1 << 20));
    BOOST_TEST(rtx.Track(0, 5, make_frame(5), 10, 2000, 1 << 20));
    BOOST_TEST(rtx.size() == 1u);
    BOOST_TEST(rtx.bytes() == 10u);
}

BOOST_AUTO_TEST_CASE(take_link_inflight_returns_only_that_carriers_unacked_frames) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_TEST(rtx.Track(0, 1, make_frame(1), 10, 1000, 1 << 20, /*link_id=*/3));
    BOOST_TEST(rtx.Track(0, 2, make_frame(2), 10, 1001, 1 << 20, /*link_id=*/4));
    BOOST_TEST(rtx.Track(0, 3, make_frame(3), 10, 1002, 1 << 20, /*link_id=*/3));
    BOOST_TEST(rtx.Track(0, 4, make_frame(4), 10, 1003, 1 << 20, /*link_id=*/3));

    // seq 3 was acked; seq 4 was already re-sent on carrier 4.
    std::vector<std::uint64_t> fast;
    std::vector<mux::MuxAckRange> ranges = { {3, 3} };
    rtx.Ack(0, 3, ranges, 1100, 1000, 0, fast);
    rtx.MarkRetransmitted(mux::MuxRetransmitBuffer::Key(0, 4), 1101, 4);

    std::vector<std::uint64_t> lost;
    rtx.TakeLinkInflight(3, lost);
    BOOST_REQUIRE_EQUAL(lost.size(), 1u);
    BOOST_TEST(lost[0] == mux::MuxRetransmitBuffer::Key(0, 1));

    // Orphaned: the dead carrier's id no longer owns it, so a carrier that later
    // reuses id 3 cannot re-claim it, and a re-send is not suppressed by the
    // "already sent this tick" guard.
    const mux::MuxRtxEntry* entry = rtx.Find(lost[0]);
    BOOST_REQUIRE(entry != nullptr);
    BOOST_TEST(entry->last_link_id == 0u);
    BOOST_TEST(entry->last_sent_tick == 0u);
    std::vector<std::uint64_t> again;
    rtx.TakeLinkInflight(3, again);
    BOOST_TEST(again.empty());
}

BOOST_AUTO_TEST_CASE(take_link_inflight_preserves_send_order_and_ignores_unknown_link) {
    mux::MuxRetransmitBuffer rtx;
    for (std::uint32_t seq = 10; seq < 15; ++seq) {
        BOOST_TEST(rtx.Track(7, seq, make_frame((int)seq), 10, 1000 + seq, 1 << 20, /*link_id=*/2));
    }

    std::vector<std::uint64_t> none;
    rtx.TakeLinkInflight(0, none);
    BOOST_TEST(none.empty());

    std::vector<std::uint64_t> lost;
    rtx.TakeLinkInflight(2, lost);
    BOOST_REQUIRE_EQUAL(lost.size(), 5u);
    for (std::size_t i = 0; i < lost.size(); ++i) {
        BOOST_TEST(lost[i] == mux::MuxRetransmitBuffer::Key(7, (std::uint32_t)(10 + i)));
    }
}

BOOST_AUTO_TEST_CASE(cid_bytes_follow_track_ack_and_erase) {
    // The per-flow send window reads CidBytes(): it must shrink on ACK, or a
    // long-lived flow_v2 flow would hit its 2 MiB budget after 2 MiB total
    // sent and be failed even though nothing is outstanding.
    mux::MuxRetransmitBuffer rtx;
    BOOST_TEST(rtx.Track(7, 1, make_frame(1), 100, 1000, 1 << 20));
    BOOST_TEST(rtx.Track(7, 2, make_frame(2), 100, 1000, 1 << 20));
    BOOST_TEST(rtx.Track(9, 1, make_frame(3), 50, 1000, 1 << 20));
    BOOST_TEST(rtx.CidBytes(7) == 200u);
    BOOST_TEST(rtx.CidBytes(9) == 50u);
    BOOST_TEST(rtx.CidBytes(42) == 0u);

    std::vector<std::uint64_t> fast;
    std::vector<mux::MuxAckRange> ranges = { {1, 2} };
    rtx.Ack(7, 2, ranges, 1100, 3, 0, fast);
    BOOST_TEST(rtx.CidBytes(7) == 0u);
    BOOST_TEST(rtx.CidBytes(9) == 50u);
    BOOST_TEST(rtx.bytes() == 50u);

    BOOST_TEST(rtx.Track(7, 3, make_frame(4), 100, 1200, 1 << 20));
    rtx.EraseCid(9);
    BOOST_TEST(rtx.CidBytes(9) == 0u);
    BOOST_TEST(rtx.CidBytes(7) == 100u);

    rtx.Clear();
    BOOST_TEST(rtx.CidBytes(7) == 0u);
}

BOOST_AUTO_TEST_CASE(link_bytes_follow_ack_and_report_new_bytes_by_original_link) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_TEST(rtx.Track(1, 1, make_frame(1), 100, 1000, 1 << 20, 2));
    BOOST_TEST(rtx.Track(1, 2, make_frame(2), 200, 1010, 1 << 20, 3));
    BOOST_TEST(rtx.Track(1, 3, make_frame(3), 50, 1020, 1 << 20, 2));
    BOOST_TEST(rtx.LinkBytes(2) == 150u);
    BOOST_TEST(rtx.LinkBytes(3) == 200u);
    BOOST_TEST(rtx.LinkBytes(0) == 0u);

    std::vector<std::uint64_t> fast;
    std::vector<mux::MuxAckRange> ranges = { {1, 2} };
    std::unordered_map<std::uint16_t, std::size_t> newly_acked = { {99, 1} };
    rtx.Ack(1, 2, ranges, 1100, 1000, 0, fast, nullptr, &newly_acked);
    BOOST_REQUIRE_EQUAL(newly_acked.size(), 2u);
    BOOST_TEST(newly_acked[2] == 100u);
    BOOST_TEST(newly_acked[3] == 200u);
    BOOST_TEST(rtx.LinkBytes(2) == 50u);
    BOOST_TEST(rtx.LinkBytes(3) == 0u);

    newly_acked[99] = 9;
    rtx.Ack(1, 2, ranges, 1200, 1000, 0, fast, nullptr, &newly_acked);
    BOOST_TEST(newly_acked.empty()); // repeated ACK produces no new bytes
    BOOST_TEST(rtx.LinkBytes(2) == 50u);
}

BOOST_AUTO_TEST_CASE(link_bytes_and_ack_credit_follow_the_final_transmission) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_TEST(rtx.Track(4, 1, make_frame(1), 120, 1000, 1 << 20, 2));
    BOOST_TEST(rtx.Track(4, 2, make_frame(2), 80, 1010, 1 << 20, 2));
    rtx.MarkRetransmitted(mux::MuxRetransmitBuffer::Key(4, 1), 1100, 3);
    BOOST_TEST(rtx.LinkBytes(2) == 80u);
    BOOST_TEST(rtx.LinkBytes(3) == 120u);

    std::vector<std::uint64_t> fast;
    std::vector<mux::MuxAckRange> ranges = { {1, 2} };
    std::unordered_map<std::uint16_t, std::size_t> newly_acked;
    rtx.Ack(4, 2, ranges, 1200, 1000, 0, fast, nullptr, &newly_acked);
    BOOST_REQUIRE_EQUAL(newly_acked.size(), 2u);
    BOOST_TEST(newly_acked[2] == 80u);
    BOOST_TEST(newly_acked[3] == 120u);
    BOOST_TEST(rtx.LinkBytes(2) == 0u);
    BOOST_TEST(rtx.LinkBytes(3) == 0u);
}

BOOST_AUTO_TEST_CASE(cumulative_payload_counts_retransmitted_and_orphaned_frames_once) {
    mux::MuxRetransmitBuffer rtx;
    BOOST_REQUIRE(rtx.Track(4, 1, make_frame(1), 100, 1000, 1024, 2, {}, 80));
    BOOST_REQUIRE(rtx.Track(4, 2, make_frame(2), 60, 1010, 1024, 2, {}, 40));
    rtx.MarkRetransmitted(mux::MuxRetransmitBuffer::Key(4, 1), 1100, 3);
    std::vector<std::uint64_t> orphaned;
    rtx.TakeLinkInflight(2, orphaned);
    BOOST_REQUIRE_EQUAL(orphaned.size(), 1u);

    std::uint64_t total = UINT64_MAX - 110;
    std::vector<std::uint64_t> fast;
    rtx.Ack(4, 2, {{2, 2}}, 1200, 3, 0, fast, nullptr, nullptr, nullptr, &total);
    BOOST_TEST(total == UINT64_MAX - 70);
    rtx.Ack(4, 2, {{2, 2}}, 1210, 3, 0, fast, nullptr, nullptr, nullptr, &total);
    BOOST_TEST(total == UINT64_MAX - 70);
    rtx.Ack(4, 2, {{1, 2}}, 1220, 3, 0, fast, nullptr, nullptr, nullptr, &total);
    BOOST_TEST(total == UINT64_MAX);
}

BOOST_AUTO_TEST_CASE(link_exit_and_flow_clear_keep_reused_id_accounting_exact) {
    mux::MuxRetransmitBuffer rtx;
    const auto old_key = mux::MuxRetransmitBuffer::Key(10, 1);
    const auto new_key = mux::MuxRetransmitBuffer::Key(11, 1);
    BOOST_TEST(rtx.Track(10, 1, make_frame(1), 10, 1000, 1 << 20, 5));
    std::vector<std::uint64_t> lost;
    rtx.TakeLinkInflight(5, lost);
    BOOST_REQUIRE_EQUAL(lost.size(), 1u);
    BOOST_TEST(lost[0] == old_key);
    BOOST_TEST(rtx.LinkBytes(5) == 0u);

    BOOST_TEST(rtx.Track(11, 1, make_frame(2), 20, 1100, 1 << 20, 5));
    BOOST_TEST(rtx.LinkBytes(5) == 20u);
    std::vector<std::uint64_t> reused;
    rtx.TakeLinkInflight(5, reused);
    BOOST_REQUIRE_EQUAL(reused.size(), 1u);
    BOOST_TEST(reused[0] == new_key); // old orphan cannot be claimed by reused id
    BOOST_TEST(rtx.LinkBytes(5) == 0u);

    BOOST_TEST(rtx.Track(10, 2, make_frame(3), 30, 1200, 1 << 20, 5));
    BOOST_TEST(rtx.Track(11, 2, make_frame(4), 40, 1201, 1 << 20, 5));
    rtx.EraseCid(10);
    BOOST_TEST(rtx.LinkBytes(5) == 40u);
    rtx.EraseCid(11);
    BOOST_TEST(rtx.LinkBytes(5) == 0u);
    BOOST_TEST(rtx.LinkBytes(2) == 0u);
    BOOST_TEST(rtx.LinkBytes(3) == 0u);

    BOOST_TEST(rtx.Track(12, 1, make_frame(5), 50, 1300, 1 << 20, 5));
    rtx.Clear();
    BOOST_TEST(rtx.LinkBytes(5) == 0u);
}

BOOST_AUTO_TEST_CASE(sparse_ack_ages_only_holes_behind_newly_released_sequences) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    std::vector<std::uint64_t> fast;
    const auto track = [&](std::uint32_t seq) {
        BOOST_REQUIRE(rtx.Track(7, seq, make_frame(1), 10, 1000, 1024));
    };
    track(10);
    rtx.Ack(7, 10, {{10, 10}}, 1010, 3, 0, fast);
    for (auto seq : {2u, 3u, 5u, 6u, 8u, 9u}) track(seq);
    BOOST_REQUIRE(rtx.Track(8, 2, make_frame(2), 10, 1000, 1024));

    // DSN 10 is repeated. Only DSNs 3 and 6 supply new evidence.
    const std::vector<mux::MuxAckRange> ranges{{3, 3}, {6, 6}, {10, 10}};
    std::vector<std::uint64_t> released;
    rtx.Ack(7, 10, ranges, 1100, 3, 0, fast, nullptr, nullptr, nullptr, nullptr, false, &released);
    BOOST_REQUIRE_EQUAL(released.size(), 2u);
    for (auto seq : {2u, 5u, 8u, 9u}) {
        auto* entry = rtx.Find(Buffer::Key(7, seq));
        BOOST_REQUIRE(entry);
        BOOST_TEST(entry->gap_observed_tick == (seq < 6 ? 1100u : 0u));
    }
    BOOST_REQUIRE(rtx.Find(Buffer::Key(8, 2)));
    BOOST_TEST(rtx.Find(Buffer::Key(8, 2))->gap_observed_tick == 0u);

    // No new delivery, but fast retransmit must still examine the holes.
    rtx.Ack(7, 10, ranges, 1200, 3, 0, fast, nullptr, nullptr, nullptr, nullptr, true, &released);
    BOOST_TEST(released.empty());
    BOOST_TEST(fast.size() == 2u);
    BOOST_TEST(rtx.Find(Buffer::Key(7, 8))->gap_observed_tick == 0u);
    rtx.Ack(7, 10, {{9, 10}}, 1300, 3, 0, fast);
    BOOST_TEST(rtx.Find(Buffer::Key(7, 8))->gap_observed_tick == 1300u);
    BOOST_TEST(rtx.Find(Buffer::Key(7, 5))->gap_observed_tick == 1100u);
}

BOOST_AUTO_TEST_CASE(gap_observation_handles_wrap_and_excludes_exact_half_space) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    std::vector<std::uint64_t> fast;
    for (std::uint32_t seq : {0u, 1u, 0x7fffffffu, 0x80000000u, 0x80000001u, 0xfffffffeu, 0xffffffffu}) {
        BOOST_REQUIRE(rtx.Track(0, seq, make_frame(1), 10, 1000, 1024));
    }
    // Zero, not the numerically largest released DSN, is the newest here.
    rtx.Ack(0, 0, {{0, 0}, {0xfffffffeu, 0xfffffffeu}}, 1100, 3, 0, fast);
    for (auto seq : {1u, 0x7fffffffu, 0x80000000u, 0x80000001u, 0xffffffffu}) {
        auto* entry = rtx.Find(Buffer::Key(0, seq));
        BOOST_REQUIRE(entry);
        BOOST_TEST(entry->gap_observed_tick == (seq > 0x80000000u ? 1100u : 0u));
    }
}

BOOST_AUTO_TEST_CASE(aged_gap_is_eligible_for_one_cross_carrier_retry) {
    mux::MuxRetransmitBuffer rtx;
    const auto missing = mux::MuxRetransmitBuffer::Key(7, 1);
    BOOST_REQUIRE(rtx.Track(7, 1, make_frame(1), 10, 1000, 1000, 1));
    BOOST_REQUIRE(rtx.Track(7, 2, make_frame(2), 10, 1001, 1000, 2));
    BOOST_REQUIRE(rtx.Track(7, 3, make_frame(3), 10, 1002, 1000, 1));
    std::vector<std::uint64_t> expired;
    rtx.Ack(7, 2, {{2, 2}}, 1100, 3, 0, expired);
    BOOST_TEST(expired.empty());
    rtx.CollectExpired(1599, 500, 3000, 32, expired, 1, true);
    BOOST_TEST(expired.empty());
    rtx.CollectExpired(1600, 500, 3000, 32, expired, 1, true);
    BOOST_REQUIRE_EQUAL(expired.size(), 1u);
    BOOST_TEST(expired.front() == missing);
    rtx.MarkRetransmitted(missing, 1600, 2);
    expired.clear();
    rtx.CollectExpired(5000, 500, 3000, 32, expired, 2, true);
    BOOST_TEST(expired.empty());
}

BOOST_AUTO_TEST_CASE(ack_block_scratch_is_replaced_even_for_a_drained_flow) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    for (std::uint32_t seq = 1; seq <= 4; ++seq) {
        BOOST_REQUIRE(rtx.Track(3, seq, make_frame(seq), 10, 1000 + seq, 100, 1, {}, 8));
    }
    // Ranges may be unsorted or overlap. Charge each frame exactly once,
    // and pick the newest usable original even if the final DSN was retried.
    rtx.MarkRetransmitted(Buffer::Key(3, 4), 1050, 2);
    std::uint64_t payload = 0;
    std::vector<std::uint64_t> fast{77}, released;
    std::uint16_t link = 0;
    std::unordered_map<std::uint16_t, std::size_t> credit;
    const auto sample = rtx.Ack(3, 4, {{3, 4}, {1, 3}, {2, 2}}, 1100, 3, 0,
        fast, &link, &credit, nullptr, &payload, true, &released);
    BOOST_TEST(sample == 97u);
    BOOST_TEST(link == 1u);
    BOOST_TEST(credit.at(1) == 30u);
    BOOST_TEST(credit.at(2) == 10u);
    BOOST_TEST(payload == 32u);
    BOOST_REQUIRE_EQUAL(released.size(), 4u);
    std::sort(released.begin(), released.end());
    for (std::uint32_t i = 0; i < 4; ++i) BOOST_TEST(released[i] == Buffer::Key(3, i + 1));

    BOOST_TEST(rtx.Ack(3, 4, {{1, 4}}, 1110, 3, 0, fast, &link, &credit,
        nullptr, &payload, true, &released) == 0u);
    BOOST_TEST(released.empty());
    BOOST_TEST(credit.empty());
    BOOST_TEST(link == 0u);
    BOOST_TEST(payload == 32u);
    BOOST_REQUIRE_EQUAL(fast.size(), 1u);
    BOOST_TEST(fast.front() == 77u);
}

BOOST_AUTO_TEST_CASE(fast_retry_only_follows_advancing_feedback_across_dsn_wrap) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    const auto hole = UINT32_MAX - 3;
    for (auto seq : {hole, 0u, 2u}) {
        BOOST_REQUIRE(rtx.Track(7, seq, make_frame(1), 10, 1000, 1024));
    }
    std::vector<std::uint64_t> fast;
    // Exactly half the DSN space has no unambiguous direction.
    BOOST_REQUIRE(rtx.Track(8, 0x80000000u, make_frame(1), 10, 1000, 1024));
    rtx.Ack(8, 0, {{0, 0}}, 1100, 3, 0, fast);
    BOOST_TEST(fast.empty());
    rtx.Ack(7, 0, {{0, 0}}, 1100, 3, 0, fast);
    BOOST_REQUIRE_EQUAL(fast.size(), 1u);
    BOOST_TEST(fast.front() == Buffer::Key(7, hole));
    fast.clear();
    rtx.Ack(7, 0, {{0, 0}}, 1101, 3, 0, fast);
    BOOST_TEST(fast.empty());
    // A delayed pre-wrap ACK must not make the new DSN 2 look lost.
    rtx.Ack(7, UINT32_MAX, {{UINT32_MAX, UINT32_MAX}}, 1102, 3, 0, fast);
    BOOST_TEST(fast.empty());

    rtx.EraseCid(7);
    BOOST_REQUIRE(rtx.Track(7, 1, make_frame(1), 10, 1200, 1024));
    for (auto largest : {6u, 5u, 6u, 8u}) {
        rtx.Ack(7, largest, {{largest, largest}}, 1300, 3, 0, fast);
    }
    BOOST_TEST(fast.size() == 2u); // 6 then 8, never 5 or the repeated 6
}

BOOST_AUTO_TEST_CASE(per_flow_index_preserves_global_send_order_across_rehash_reset_and_move) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    auto frame = make_frame(3);
    std::vector<std::uint64_t> expected, fast;
    for (auto seq : {UINT32_MAX, 0u, 1u}) {
        for (unsigned cid = 1; cid <= 320; ++cid) {
            BOOST_REQUIRE(rtx.Track(cid, seq, frame, 10, 1000, 0, 5));
            if (cid % 3 != 1 && (cid != 320 || seq != 1)) expected.push_back(Buffer::Key(cid, seq));
        }
    }
    for (unsigned cid = 1; cid <= 320; cid += 3) rtx.EraseCid(cid);
    rtx.Ack(320, 1, {{1, 1}}, 1001, 3, 0, fast);
    BOOST_REQUIRE(rtx.Track(1, 0, frame, 10, 1100, 0, 5));
    expected.push_back(Buffer::Key(1, 0));

    Buffer moved(std::move(rtx));
    BOOST_TEST(rtx.size() == 0u);
    BOOST_TEST(rtx.bytes() == 0u);
    BOOST_REQUIRE(rtx.Track(9, 2, frame, 10, 1200, 0, 3));
    rtx = std::move(moved);
    BOOST_TEST(rtx.LinkBytes(3) == 0u);
    BOOST_TEST(rtx.LinkBytes(5) == expected.size() * 10);
    std::vector<std::uint64_t> retries;
    rtx.CollectExpired(2000, 30, 1000, 2000, retries);
    BOOST_CHECK_EQUAL_COLLECTIONS(retries.begin(), retries.end(), expected.begin(), expected.end());
    retries.clear();
    rtx.TakeLinkInflight(5, retries);
    BOOST_CHECK_EQUAL_COLLECTIONS(retries.begin(), retries.end(), expected.begin(), expected.end());
    BOOST_TEST(rtx.LinkBytes(5) == 0u);
    rtx.Clear();
    BOOST_TEST(rtx.size() == 0u);
    BOOST_TEST(frame.use_count() == 1);
}

BOOST_AUTO_TEST_CASE(live_repair_queue_tracks_ack_reset_reuse_and_carrier_exit) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    auto data = make_frame(3);
    auto add = [&](unsigned cid, unsigned seq) {
        BOOST_REQUIRE(rtx.Track(cid, seq, data, 10, 1000, 0, 4));
        return Buffer::Key(cid, seq);
    };
    const auto zero = add(0, 0);
    const auto a = add(1, 7);
    const auto b = add(2, 3);
    const auto c = add(1, 8);
    const auto d = add(3, 1);
    std::uint64_t front = UINT64_MAX;
    auto expect = [&](std::uint64_t key, std::size_t count) {
        BOOST_REQUIRE_EQUAL(rtx.PendingCount(), count);
        BOOST_REQUIRE(rtx.NextRetry(front) == rtx.Find(key));
        BOOST_TEST(front == key);
    };

    BOOST_TEST(!rtx.QueueRetry(b, nullptr));
    BOOST_REQUIRE(rtx.QueueRetry(zero, "pto"));
    BOOST_REQUIRE(rtx.QueueRetry(b, "fast"));
    BOOST_REQUIRE(rtx.QueueRetry(a, "pto"));
    BOOST_TEST(!rtx.QueueRetry(a, "fast"));
    expect(zero, 3); // Key(0,0) is valid; not an empty-queue sentinel.
    rtx.CancelRetry(zero);
    rtx.CancelRetry(zero);
    BOOST_TEST(!rtx.HasPendingRetry(0));
    rtx.TakeLinkInflight(4);
    expect(b, 5); // Preserve pending order. Orphans join in original send order.
    BOOST_TEST(rtx.LinkBytes(4) == 0u);
    std::vector<std::uint64_t> fast;
    rtx.Ack(1, 7, {{7, 7}}, 1100, 3, 0, fast); // unlink middle
    BOOST_TEST(rtx.HasPendingRetry(1)); // DSN 8 is still waiting
    expect(b, 4);
    rtx.EraseCid(2); // unlink head
    BOOST_REQUIRE(rtx.QueueRetry(add(2, 3), "pto")); // same key, different lifetime
    expect(zero, 4);
    rtx.MarkRetransmitted(zero, 1150, 5);
    expect(c, 3);
    rtx.Ack(1, 8, {{8, 8}}, 1200, 3, 0, fast);
    BOOST_TEST(!rtx.HasPendingRetry(1));
    expect(d, 2);
    rtx.EraseCid(2); // unlink tail
    expect(d, 1);
    rtx.MarkRetransmitted(d, 1250, 5);
    BOOST_TEST(!rtx.HasPendingRetry(3));
    BOOST_TEST(rtx.NextRetry(front) == nullptr);
    BOOST_TEST(rtx.PendingCount() == 0u);
    BOOST_TEST(rtx.LinkBytes(5) == 20u);
}

BOOST_AUTO_TEST_CASE(aged_gap_filter_survives_reorder_reset_retransmit_and_link_reuse) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    std::vector<std::uint64_t> candidates;
    auto hole = [&](std::uint32_t cid, std::uint64_t now) {
        BOOST_REQUIRE(rtx.Track(cid, 1, make_frame(1), 10, 1000, 0, 1));
        BOOST_REQUIRE(rtx.Track(cid, 2, make_frame(2), 10, 1001, 0, 2));
        rtx.Ack(cid, 2, {{2, 2}}, now, 3, 0, candidates);
        BOOST_REQUIRE(candidates.empty());
    };
    auto check = [&](std::uint64_t now, std::vector<std::uint64_t> expected) {
        std::vector<std::uint64_t> expired;
        rtx.CollectExpired(now, 500, 3000, 32, expired, 1, true);
        BOOST_CHECK_EQUAL_COLLECTIONS(expired.begin(), expired.end(), expected.begin(), expected.end());
    };

    hole(7, 1200);
    hole(8, 1100); // Delayed feedback can carry an earlier tick.
    check(1599, {});
    check(1600, {Buffer::Key(8, 1)});
    check(1700, {Buffer::Key(7, 1), Buffer::Key(8, 1)});
    rtx.EraseCid(8);
    check(1700, {Buffer::Key(7, 1)});
    rtx.MarkRetransmitted(Buffer::Key(7, 1), 1700, 1); // same carrier
    check(2500, {});
    BOOST_TEST(rtx.LinkBytes(1) == 10u);
    hole(9, 2600);
    check(3100, {Buffer::Key(9, 1)});
    rtx.TakeLinkInflight(1);
    hole(10, 3200);
    check(3699, {});
    check(3700, {Buffer::Key(10, 1)});
    rtx.Ack(10, 1, {{1, 1}}, 3800, 3, 0, candidates);
    check(4700, {});
}

BOOST_AUTO_TEST_CASE(hinted_tracking_preserves_a_live_key_across_wrap_and_full_window_reuse) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    auto packet = make_frame(1);
    const auto key = Buffer::Key(7, 0);
    BOOST_REQUIRE(rtx.Track(7, UINT32_MAX, packet, 10, 1000, 0, 1));
    BOOST_REQUIRE(rtx.Track(7, 0, packet, 10, 1001, 0, 1));
    const auto* retained = rtx.Find(key);
    BOOST_REQUIRE(retained && rtx.QueueRetry(key, "pto"));
    for (std::uint32_t i = 254; i; --i) {
        BOOST_REQUIRE(rtx.Track(7, i, packet, 10, 1002, 0, 1));
    }
    BOOST_REQUIRE(rtx.Track(7, 0, make_frame(2), 77, 2000, 0, 2));
    BOOST_REQUIRE(rtx.Find(key) == retained);
    BOOST_TEST(retained->first_sent_tick == 1001u);
    BOOST_TEST(retained->buffer.get() == packet.get());
    BOOST_TEST(rtx.size() == 256u);
    BOOST_TEST(rtx.LinkBytes(1) == 2560u);
    BOOST_TEST(rtx.LinkBytes(2) == 0u);
    std::vector<std::uint64_t> fast;
    rtx.Ack(7, 254, {{UINT32_MAX, UINT32_MAX}, {0, 254}}, 2100, 3, 0, fast);
    BOOST_TEST(rtx.bytes() == 0u);
    BOOST_TEST(rtx.PendingCount() == 0u);
    BOOST_TEST(packet.use_count() == 1);
    BOOST_REQUIRE(rtx.Track(7, 0, make_frame(3), 77, 2200, 0, 2));
    BOOST_TEST(rtx.Find(key)->first_sent_tick == 2200u);
    BOOST_TEST(rtx.LinkBytes(2) == 77u);
}

BOOST_AUTO_TEST_CASE(fast_retransmit_requires_forward_progress_across_wrap) {
    mux::MuxRetransmitBuffer rtx;
    for (auto seq : {UINT32_MAX - 2u, UINT32_MAX, 0u, 1u, 4u}) {
        BOOST_REQUIRE(rtx.Track(7, seq, make_frame(1), 100, 1000, 1024));
    }
    std::vector<std::uint64_t> fast;
    rtx.Ack(7, UINT32_MAX, {{UINT32_MAX, UINT32_MAX}}, 1100, 3, 0, fast);
    BOOST_TEST(fast.empty()); // Post-wrap frames are newer than this ACK.
    rtx.Ack(7, 0, {{0, 0}}, 1110, 3, 0, fast);
    BOOST_REQUIRE_EQUAL(fast.size(), 1u);
    BOOST_TEST(fast.front() == rtx.Key(7, UINT32_MAX - 2u));
    fast.clear();
    rtx.Ack(7, 1, {{1, 1}}, 1120, 3, 0, fast);
    BOOST_REQUIRE_EQUAL(fast.size(), 1u);
    fast.clear();
    rtx.Ack(7, 0, {{0, 0}}, 1130, 3, 0, fast);
    BOOST_TEST(fast.empty());
}

BOOST_AUTO_TEST_CASE(interleaved_flow_reset_preserves_global_expiry_order) {
    mux::MuxRetransmitBuffer rtx;
    for (auto seq : {1u, 2u}) {
        for (auto cid : {0u, 7u, 9u}) {
            BOOST_REQUIRE(rtx.Track(cid, seq, make_frame(1), 100, 1000, 1024, 3));
        }
    }
    std::vector<std::uint64_t> fast, released, expired;
    auto ack = [&] { rtx.Ack(7, 2, {{2, 2}}, 1100, 3, 0, fast, nullptr,
        nullptr, nullptr, nullptr, true, &released); };
    ack();
    BOOST_REQUIRE_EQUAL(released.size(), 1u);
    BOOST_TEST(released.front() == rtx.Key(7, 2));
    rtx.EraseCid(7);
    ack();
    BOOST_TEST(released.empty());
    BOOST_TEST(rtx.LinkBytes(3) == 400u);
    rtx.CollectExpired(1200, 100, 500, 10, expired);
    const std::vector<std::uint64_t> expected{rtx.Key(0, 1), rtx.Key(9, 1), rtx.Key(0, 2), rtx.Key(9, 2)};
    BOOST_TEST(expired == expected, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(cid_rehash_partial_ack_reset_and_reuse_preserve_carrier_order) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    auto frame = make_frame(1);
    // Grow the flow and frame indexes with interleaved, overlapping DSNs.
    std::vector<std::uint64_t> remaining;
    for (std::uint32_t seq = 1; seq <= 6; ++seq) {
        for (std::uint32_t cid = 1; cid <= 128; ++cid) {
            BOOST_REQUIRE(rtx.Track(cid, seq, frame, 10, 1000, 0, 1));
            if (cid == 31 || (cid == 17 && seq != 1 && seq != 4)) continue;
            remaining.push_back(Buffer::Key(cid, seq));
        }
    }
    // Remove head, adjacent internal nodes and overlapping ranges. The
    // advertised largest itself isn't in flight. Don't age another CID.
    std::vector<std::uint64_t> fast;
    rtx.Ack(17, 12, {{5, 6}, {2, 3}, {3, 3}}, 1100, 3, 0, fast,
        nullptr, nullptr, nullptr, nullptr, false);
    BOOST_TEST(fast.empty());
    BOOST_TEST(rtx.CidBytes(17) == 20u);
    for (auto cid : {17u, 18u}) {
        for (auto seq : {1u, 4u}) {
            const auto* entry = rtx.Find(Buffer::Key(cid, seq));
            BOOST_REQUIRE(entry);
            BOOST_TEST(entry->gap_observed_tick == (cid == 17 ? 1100u : 0u));
        }
    }

    rtx.EraseCid(31);
    rtx.EraseCid(31);
    BOOST_REQUIRE(rtx.Track(31, 1, frame, 10, 1110, 0, 1));
    remaining.push_back(Buffer::Key(31, 1));
    BOOST_TEST(rtx.LinkBytes(1) == remaining.size() * 10);
    std::vector<std::uint64_t> expired, lost;
    rtx.CollectExpired(1300, 100, 1000, 1024, expired);
    BOOST_TEST(expired == remaining, boost::test_tools::per_element());
    rtx.TakeLinkInflight(1, lost);
    BOOST_TEST(lost == remaining, boost::test_tools::per_element());
    BOOST_TEST(rtx.LinkBytes(1) == 0u);
    rtx.Clear();
    BOOST_TEST(frame.use_count() == 1);
}

BOOST_AUTO_TEST_CASE(overlapping_and_wide_ack_ranges_share_delivery_and_gap_state) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    auto frame = make_frame(1);
    constexpr std::uint32_t cid = 37;
    for (std::uint32_t seq = 0; seq < 16; ++seq)
        BOOST_REQUIRE(rtx.Track(cid, seq, frame, 100, 1000 + seq, 1600, 2, {}, 80));

    // Repeating a retained key still succeeds with no remaining credit.
    BOOST_TEST(rtx.Track(cid, 0, frame, 1, 9999, 1600, 9));
    BOOST_TEST(!rtx.Track(cid, 16, frame, 1, 9999, 1600, 9));
    std::vector<std::uint64_t> fast, released;
    std::uint64_t payload = 0;
    std::unordered_map<std::uint16_t, std::size_t> bytes;
    auto ack = [&](std::uint32_t largest, const std::vector<mux::MuxAckRange>& ranges, std::uint64_t now) {
        rtx.Ack(cid, largest, ranges, now, 3, 0, fast, nullptr, &bytes, nullptr, &payload, false, &released);
        BOOST_TEST(fast.empty());
    };

    // Probe both ends. The overlap covers sequence 1 twice, but releases it once.
    ack(15, {{0, 1}, {1, 2}, {15, 15}}, 1100);
    BOOST_TEST(released.size() == 4u);
    BOOST_TEST(payload == 320u);
    BOOST_TEST(bytes.at(2) == 400u);
    BOOST_TEST(rtx.LinkBytes(2) == 1200u);
    BOOST_TEST(rtx.LinkBytes(9) == 0u);
    ack(15, {{15, 15}, {0, 2}}, 1101);
    BOOST_TEST(released.empty());
    BOOST_TEST(bytes.empty());
    BOOST_TEST(payload == 320u);

    // Refill both ends and overlap a large range. Keep earlier releases
    // and the original gap age.
    BOOST_REQUIRE(rtx.Track(cid, 0, frame, 100, 1110, 1600, 2, {}, 80));
    BOOST_REQUIRE(rtx.Track(cid, 18, frame, 100, 1111, 1600, 2, {}, 80));
    ack(14, {{0, 0}, {4, 14}, {5, 10}}, 1200);
    BOOST_TEST(released.size() == 12u);
    BOOST_TEST(payload == 16u * 80u);
    BOOST_TEST(bytes.at(2) == 1200u);
    BOOST_TEST(rtx.CidBytes(cid) == 200u);
    const auto* hole = rtx.Find(Buffer::Key(cid, 3));
    const auto* tail = rtx.Find(Buffer::Key(cid, 18));
    BOOST_REQUIRE(hole && tail);
    BOOST_TEST(hole->gap_observed_tick == 1100u);
    BOOST_TEST(tail->gap_observed_tick == 0u);
    ack(UINT32_MAX, {{0, UINT32_MAX}}, 1250);
    BOOST_TEST(released.size() == 2u);
    BOOST_TEST(payload == 18u * 80u);
    BOOST_TEST(rtx.size() == 0u);
    BOOST_TEST(rtx.LinkBytes(2) == 0u);
    BOOST_TEST(frame.use_count() == 1);
}

BOOST_AUTO_TEST_CASE(sparse_wrapped_bounds_keep_gap_detection_and_late_fast_retry) {
    using Buffer = mux::MuxRetransmitBuffer;
    Buffer rtx;
    for (auto seq : {UINT32_MAX - 5u, UINT32_MAX, 0u, 1u, 6u, 8u, 9u, 10u})
        BOOST_REQUIRE(rtx.Track(0, seq, make_frame(1), 10, 1000, 100, 1));

    std::vector<std::uint64_t> fast;
    rtx.Ack(0, 0, {{0, 0}}, 1001, 3, 50, fast, nullptr, nullptr, nullptr, nullptr, false);
    const auto* gap = rtx.Find(Buffer::Key(0, UINT32_MAX - 5u));
    BOOST_REQUIRE(gap);
    BOOST_TEST(gap->gap_observed_tick == 1001u);
    rtx.Ack(0, UINT32_MAX, {{UINT32_MAX, UINT32_MAX}}, 1002, 3, 50, fast,
        nullptr, nullptr, nullptr, nullptr, false);
    BOOST_TEST(gap->gap_observed_tick == 1001u);

    // A duplicate ACK can cross the fast time threshold even if no
    // additional key was released. Retrying twice is not allowed.
    rtx.Ack(0, 6, {{6, 6}}, 1003, 3, 50, fast);
    BOOST_TEST(fast.empty());
    rtx.Ack(0, 6, {{6, 6}}, 1050, 3, 50, fast);
    BOOST_TEST(std::count(fast.begin(), fast.end(), Buffer::Key(0, 1)) == 1);
    BOOST_TEST(gap->gap_observed_tick == 1001u);
    const auto n = fast.size();
    rtx.Ack(0, 6, {{6, 6}}, 1051, 3, 50, fast);
    BOOST_TEST(fast.size() == n);
}
