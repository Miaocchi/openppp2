#define BOOST_TEST_MODULE vmux_ack_tracker_test
#include <boost/test/included/unit_test.hpp>

#include <algorithm>
#include <cstdint>
#include <vector>

#include <ppp/app/mux/MuxAckTracker.h>

namespace mux = ppp::app::mux;

BOOST_AUTO_TEST_CASE(merges_contiguous_sequences_into_one_range) {
    mux::MuxAckTracker tracker;
    tracker.Add(1, 24);
    tracker.Add(2, 24);
    tracker.Add(3, 24);

    BOOST_REQUIRE_EQUAL(tracker.size(), 1u);
    BOOST_TEST(tracker.ranges()[0].start == 1u);
    BOOST_TEST(tracker.ranges()[0].end == 3u);
    BOOST_TEST(tracker.largest() == 3u);
}

BOOST_AUTO_TEST_CASE(bridges_a_gap_when_the_missing_sequence_arrives) {
    mux::MuxAckTracker tracker;
    tracker.Add(1, 24);
    tracker.Add(3, 24);
    BOOST_REQUIRE_EQUAL(tracker.size(), 2u);

    tracker.Add(4, 24);
    BOOST_REQUIRE_EQUAL(tracker.size(), 2u);

    tracker.Add(2, 24);
    BOOST_REQUIRE_EQUAL(tracker.size(), 1u);
    BOOST_TEST(tracker.ranges()[0].start == 1u);
    BOOST_TEST(tracker.ranges()[0].end == 4u);
}

BOOST_AUTO_TEST_CASE(duplicate_and_inside_range_adds_are_noops) {
    mux::MuxAckTracker tracker;
    tracker.Add(10, 24);
    tracker.Add(12, 24);
    tracker.Add(11, 24); // bridges into [10,12]
    tracker.Add(11, 24); // duplicate
    tracker.Add(10, 24); // inside range

    BOOST_REQUIRE_EQUAL(tracker.size(), 1u);
    BOOST_TEST(tracker.ranges()[0].start == 10u);
    BOOST_TEST(tracker.ranges()[0].end == 12u);
}

BOOST_AUTO_TEST_CASE(cap_drops_oldest_ranges) {
    mux::MuxAckTracker tracker;
    for (std::uint32_t seq = 1; seq <= 20; seq += 2) {
        tracker.Add(seq, 3);
    }

    BOOST_REQUIRE_EQUAL(tracker.size(), 3u);
    // The three NEWEST singleton ranges survive.
    BOOST_TEST(tracker.ranges()[0].start == 15u);
    BOOST_TEST(tracker.ranges()[2].start == 19u);
}

BOOST_AUTO_TEST_CASE(late_retries_survive_ack_coalescing_at_the_range_limit) {
    constexpr std::size_t limit = 24;
    mux::MuxAckTracker tracker;
    for (unsigned i = 0; i < limit; ++i) {
        BOOST_TEST(tracker.Add(100 + 2 * i, limit) == (i + 1 == limit));
    }
    tracker.MarkReported();
    // The retransmission predates every retained range. Several more sparse
    // frames arrive before the next ACK gets sent.
    BOOST_TEST(!tracker.Add(50, limit));
    BOOST_TEST(!tracker.Add(150, limit));
    BOOST_TEST(!tracker.Add(152, limit));
    const mux::MuxAckBlock block{1, tracker.largest(), tracker.ranges()};
    std::vector<std::uint8_t> wire(mux::MuxAckFrameMaxSize(1, limit));
    const auto n = mux::EncodeMuxAckFrame(&block, 1, wire.data(), wire.size(), limit);
    std::vector<mux::MuxAckBlock> decoded;
    BOOST_REQUIRE(mux::DecodeMuxAckFrame(wire.data(), n, 1, limit, decoded));
    const auto& ranges = decoded.front().ranges;
    BOOST_REQUIRE_EQUAL(ranges.size(), limit);
    BOOST_TEST(ranges.front().start == 50u);
    BOOST_TEST(ranges.front().end == 50u);
    for (const auto& range : ranges) {
        BOOST_TEST(range.start == range.end);
        BOOST_TEST(range.start % 2 == 0u);
    }
    // Coalescing at high fragmentation requests an early ACK only after
    // the remaining previously reported ranges have all been replaced.
    for (unsigned i = 3; i < limit; ++i) {
        BOOST_TEST(tracker.Add(152 + 2 * i, limit) == (i + 1 == limit));
    }
    tracker.MarkReported();
    BOOST_TEST(!tracker.Add(50, limit));
}

BOOST_AUTO_TEST_CASE(uint32_max_merges_with_adjacent_range_below) {
    mux::MuxAckTracker tracker;
    tracker.Add(0xFFFFFFFEu, 24);
    tracker.Add(0xFFFFFFFFu, 24);

    BOOST_REQUIRE_EQUAL(tracker.size(), 1u);
    BOOST_TEST(tracker.ranges()[0].start == 0xFFFFFFFEu);
    BOOST_TEST(tracker.ranges()[0].end == 0xFFFFFFFFu);
    BOOST_TEST(tracker.largest() == 0xFFFFFFFFu);
}

BOOST_AUTO_TEST_CASE(wrap_heuristic_resets_the_tracker) {
    mux::MuxAckTracker tracker;
    tracker.Add(0xFFFFFFF0u, 24);
    tracker.Add(5u, 24); // counter wrapped

    BOOST_REQUIRE_EQUAL(tracker.size(), 1u);
    BOOST_TEST(tracker.ranges()[0].start == 5u);
    BOOST_TEST(tracker.ranges()[0].end == 5u);
}

BOOST_AUTO_TEST_CASE(encode_decode_roundtrip_preserves_blocks) {
    mux::MuxAckBlock blocks[2];
    blocks[0].connection_id = 0;
    blocks[0].largest = 100;
    blocks[0].ranges = { {1, 50}, {60, 100} };
    blocks[1].connection_id = 77;
    blocks[1].largest = 9;
    blocks[1].ranges = { {2, 4}, {9, 9} };

    std::vector<std::uint8_t> wire(mux::MuxAckFrameMaxSize(8, 24));
    const std::size_t len = mux::EncodeMuxAckFrame(blocks, 2, wire.data(), wire.size(), 24);
    BOOST_REQUIRE(len > 0);

    std::vector<mux::MuxAckBlock> decoded;
    BOOST_REQUIRE(mux::DecodeMuxAckFrame(wire.data(), len, 8, 24, decoded));
    BOOST_REQUIRE_EQUAL(decoded.size(), 2u);

    BOOST_TEST(decoded[0].connection_id == 0u);
    BOOST_TEST(decoded[0].largest == 100u);
    BOOST_REQUIRE_EQUAL(decoded[0].ranges.size(), 2u);
    BOOST_TEST(decoded[0].ranges[0].start == 1u);
    BOOST_TEST(decoded[0].ranges[0].end == 50u);
    BOOST_TEST(decoded[0].ranges[1].start == 60u);
    BOOST_TEST(decoded[0].ranges[1].end == 100u);

    BOOST_TEST(decoded[1].connection_id == 77u);
    BOOST_TEST(decoded[1].largest == 9u);
    BOOST_REQUIRE_EQUAL(decoded[1].ranges.size(), 2u);
    BOOST_TEST(decoded[1].ranges[0].start == 2u);
    BOOST_TEST(decoded[1].ranges[0].end == 4u);
    BOOST_TEST(decoded[1].ranges[1].start == 9u);
    BOOST_TEST(decoded[1].ranges[1].end == 9u);
}

BOOST_AUTO_TEST_CASE(encode_respects_output_capacity) {
    mux::MuxAckBlock block;
    block.connection_id = 1;
    block.largest = 5;
    block.ranges = { {1, 5} };

    std::uint8_t tiny[4] = {};
    BOOST_TEST(mux::EncodeMuxAckFrame(&block, 1, tiny, sizeof(tiny), 24) == 0u);
}


BOOST_AUTO_TEST_CASE(ack_block_selection_round_robins_past_wire_block_cap) {
    std::vector<std::uint32_t> ids;
    for (std::uint32_t id = 1; id <= 24; ++id) ids.emplace_back(id);

    std::vector<std::uint32_t> selected;
    mux::SelectMuxAckBlockIds(ids, 0, 8, selected);
    BOOST_REQUIRE_EQUAL(selected.size(), 8u);
    BOOST_TEST(selected.front() == 1u);
    BOOST_TEST(selected.back() == 8u);

    mux::SelectMuxAckBlockIds(ids, selected.back(), 8, selected);
    BOOST_TEST(selected.front() == 9u);
    BOOST_TEST(selected.back() == 16u);

    mux::SelectMuxAckBlockIds(ids, selected.back(), 8, selected);
    BOOST_TEST(selected.front() == 17u);
    BOOST_TEST(selected.back() == 24u);

    mux::SelectMuxAckBlockIds(ids, selected.back(), 8, selected);
    BOOST_TEST(selected.front() == 1u);
    BOOST_TEST(selected.back() == 8u);
}
BOOST_AUTO_TEST_CASE(decode_rejects_malformed_payloads) {
    std::vector<mux::MuxAckBlock> decoded;

    // Empty payload.
    BOOST_TEST(!mux::DecodeMuxAckFrame(nullptr, 0, 8, 24, decoded));

    // block_count = 0.
    const std::uint8_t zero_blocks[] = { 0 };
    BOOST_TEST(!mux::DecodeMuxAckFrame(zero_blocks, sizeof(zero_blocks), 8, 24, decoded));

    // Truncated block header.
    const std::uint8_t truncated[] = { 1, 0, 0 };
    BOOST_TEST(!mux::DecodeMuxAckFrame(truncated, sizeof(truncated), 8, 24, decoded));

    // range_count = 0.
    const std::uint8_t no_ranges[] = { 1, 0, 0, 0, 1, 0, 0, 0, 5, 0 };
    BOOST_TEST(!mux::DecodeMuxAckFrame(no_ranges, sizeof(no_ranges), 8, 24, decoded));

    // start > end.
    const std::uint8_t inverted[] = { 1, 0, 0, 0, 1, 0, 0, 0, 5, 1,
        0, 0, 0, 5, 0, 0, 0, 3 };
    BOOST_TEST(!mux::DecodeMuxAckFrame(inverted, sizeof(inverted), 8, 24, decoded));

    // end > largest.
    const std::uint8_t beyond[] = { 1, 0, 0, 0, 1, 0, 0, 0, 5, 1,
        0, 0, 0, 1, 0, 0, 0, 6 };
    BOOST_TEST(!mux::DecodeMuxAckFrame(beyond, sizeof(beyond), 8, 24, decoded));

    // Trailing garbage after a valid block.
    const std::uint8_t garbage[] = { 1, 0, 0, 0, 1, 0, 0, 0, 5, 1,
        0, 0, 0, 1, 0, 0, 0, 5, 0xAA };
    BOOST_TEST(!mux::DecodeMuxAckFrame(garbage, sizeof(garbage), 8, 24, decoded));
}

BOOST_AUTO_TEST_CASE(exact_ack_size_includes_only_the_newest_encodable_ranges) {
    mux::MuxAckBlock blocks[] = {
        {0, 4, {{1, 4}}},
        {UINT32_MAX, 11, {{2, 3}, {7, 7}, {9, 11}}}
    };
    const auto size = mux::MuxAckFrameSize(blocks, 2, 2);
    BOOST_REQUIRE_EQUAL(size, 1u + 2 * 9 + 3 * 8);
    std::vector<std::uint8_t> wire(size + 1, 0xa5);
    BOOST_TEST(mux::EncodeMuxAckFrame(blocks, 2, wire.data(), size - 1, 2) == 0u);
    BOOST_TEST(std::all_of(wire.begin(), wire.end(), [](auto b) { return b == 0xa5; }));
    BOOST_REQUIRE_EQUAL(mux::EncodeMuxAckFrame(blocks, 2, wire.data(), size, 2), size);
    BOOST_TEST(wire.back() == 0xa5);
    std::vector<mux::MuxAckBlock> decoded;
    BOOST_REQUIRE(mux::DecodeMuxAckFrame(wire.data(), size, 2, 2, decoded));
    BOOST_REQUIRE_EQUAL(decoded.size(), 2u);
    BOOST_TEST(decoded[1].connection_id == UINT32_MAX);
    BOOST_REQUIRE_EQUAL(decoded[1].ranges.size(), 2u);
    BOOST_TEST(decoded[1].ranges[0].start == 7u);
    BOOST_TEST(decoded[1].ranges[1].end == 11u);
}

BOOST_AUTO_TEST_CASE(ack_size_rejects_empty_or_overflowing_wire_counts_before_writing) {
    mux::MuxAckBlock block{1, 511, {}};
    BOOST_TEST(mux::MuxAckFrameSize(&block, 1, 24) == 0u);
    for (unsigned i = 0; i < 256; ++i) block.ranges.push_back({2 * i, 2 * i});
    BOOST_TEST(mux::MuxAckFrameSize(nullptr, 1, 24) == 0u);
    BOOST_TEST(mux::MuxAckFrameSize(&block, 0, 24) == 0u);
    BOOST_TEST(mux::MuxAckFrameSize(&block, 256, 24) == 0u);
    BOOST_TEST(mux::MuxAckFrameSize(&block, 1, 0) == 0u);
    BOOST_TEST(mux::MuxAckFrameSize(&block, 1, 255) == mux::MuxAckFrameMaxSize(1, 255));
    std::vector<std::uint8_t> wire(mux::MuxAckFrameMaxSize(1, 256), 0xa5);
    BOOST_TEST(mux::EncodeMuxAckFrame(&block, 1, wire.data(), wire.size(), 256) == 0u);
    BOOST_TEST(wire.front() == 0xa5);
}

BOOST_AUTO_TEST_CASE(reused_decode_output_cannot_leak_old_blocks_or_partial_credit) {
    std::vector<mux::MuxAckBlock> blocks(8);
    for (unsigned i = 0; i < blocks.size(); ++i) {
        blocks[i].connection_id = i;
        blocks[i].largest = 47;
        for (unsigned j = 1; j <= 47; j += 2) blocks[i].ranges.push_back({j, j});
    }
    const auto cap = mux::MuxAckFrameMaxSize(8, 24);
    std::vector<std::uint8_t> wire(cap);
    BOOST_REQUIRE_EQUAL(mux::MuxAckFrameSize(blocks.data(), 8, 24), cap);
    BOOST_REQUIRE_EQUAL(mux::EncodeMuxAckFrame(blocks.data(), 8, wire.data(), cap, 24), cap);
    std::vector<mux::MuxAckBlock> out;
    BOOST_REQUIRE(mux::DecodeMuxAckFrame(wire.data(), cap, 8, 24, out));
    BOOST_REQUIRE_EQUAL(out.size(), 8u);
    BOOST_REQUIRE_EQUAL(out.back().ranges.size(), 24u);
    const mux::MuxAckBlock small{9, 2, {{2, 2}}};
    std::uint8_t one[18] = {};
    BOOST_REQUIRE_EQUAL(mux::EncodeMuxAckFrame(&small, 1, one, sizeof(one), 24), sizeof(one));
    BOOST_REQUIRE(mux::DecodeMuxAckFrame(one, sizeof(one), 8, 24, out));
    BOOST_REQUIRE_EQUAL(out.size(), 1u);
    BOOST_TEST(out[0].connection_id == 9u);
    BOOST_REQUIRE_EQUAL(out[0].ranges.size(), 1u);
    BOOST_TEST(out[0].ranges[0].start == 2u);
    BOOST_TEST(!mux::DecodeMuxAckFrame(wire.data(), cap - 1, 8, 24, out));
    BOOST_TEST(out.empty());
    BOOST_REQUIRE(mux::DecodeMuxAckFrame(wire.data(), cap, 8, 24, out));
    BOOST_TEST(!mux::DecodeMuxAckFrame(nullptr, 0, 8, 24, out));
    BOOST_TEST(out.empty());
}
