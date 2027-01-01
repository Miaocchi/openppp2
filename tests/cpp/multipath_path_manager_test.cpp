#define BOOST_TEST_MODULE multipath_path_manager_test
#include <boost/test/included/unit_test.hpp>

#include <ppp/app/multipath/PathManager.h>

#include <chrono>
#include <atomic>
#include <future>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mp = ppp::app::multipath;
namespace cfg = ppp::configurations;

namespace {
cfg::MultipathConfiguration MakeConfig(int paths, int connections_per_path,
    int max_connections, int max_concurrent) {
    cfg::MultipathConfiguration config;
    config.enabled = true;
    config.max_connections = max_connections;
    config.max_concurrent_connects = max_concurrent;
    for (int i = 0; i < paths; ++i) {
        cfg::MultipathConfiguration::Path path;
        path.id = "path-" + std::to_string(i);
        path.transport = "tcp";
        path.connect_host = "path.example.test";
        path.port = 443;
        path.connections = connections_per_path;
        config.paths.emplace_back(std::move(path));
    }
    return config;
}
}

BOOST_AUTO_TEST_CASE(attempts_are_bounded_by_concurrency_and_connection_budget) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(8, 4, 32, 4)));
    BOOST_TEST(manager.SlotCount() == 32u);

    mp::PathManager::Attempt attempts[4];
    for (auto& attempt : attempts) BOOST_REQUIRE(manager.BeginAttempt(0, attempt));
    mp::PathManager::Attempt overflow;
    BOOST_TEST(!manager.BeginAttempt(0, overflow));
    BOOST_TEST(manager.ActiveAttempts() == 4u);

    for (const auto& attempt : attempts) BOOST_REQUIRE(manager.MarkJoined(attempt));
    BOOST_TEST(manager.ActiveAttempts() == 0u);
    BOOST_TEST(manager.JoinedCarriers() == 4u);
}

BOOST_AUTO_TEST_CASE(lazy_pool_can_cover_each_path_before_opening_additional_slots) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(3, 4, 12, 4)));
    mp::PathManager::Attempt attempts[4];
    for (auto& attempt : attempts) BOOST_REQUIRE(manager.BeginAttempt(10, attempt, true));
    BOOST_TEST(attempts[0].path_index == 0u);
    BOOST_TEST(attempts[1].path_index == 1u);
    BOOST_TEST(attempts[2].path_index == 2u);
    BOOST_TEST(attempts[3].path_index == 0u);
    for (const auto& attempt : attempts) BOOST_REQUIRE(manager.MarkJoined(attempt));
    BOOST_TEST(manager.JoinedCarriers() == 4u);
}

BOOST_AUTO_TEST_CASE(pool_trial_can_dial_the_path_carrying_demand) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(3, 2, 6, 4)));
    mp::PathManager::Attempt attempt;
    for (uint16_t path = 0; path < 3; ++path) {
        BOOST_REQUIRE(manager.BeginAttempt(10, attempt, true, 2));
        BOOST_TEST(attempt.path_index == path);
        BOOST_REQUIRE(manager.MarkJoined(attempt));
    }
    BOOST_REQUIRE(manager.BeginAttempt(10, attempt, true, 2));
    BOOST_TEST(attempt.path_index == 2u);
    BOOST_REQUIRE(manager.MarkJoined(attempt));
    BOOST_REQUIRE(manager.BeginAttempt(10, attempt, true, 2));
    BOOST_TEST(attempt.path_index != 2u);
}

BOOST_AUTO_TEST_CASE(partial_path_failure_does_not_withdraw_joined_carrier) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(2, 1, 2, 2)));
    mp::PathManager::Attempt first;
    mp::PathManager::Attempt second;
    BOOST_REQUIRE(manager.BeginAttempt(10, first));
    BOOST_REQUIRE(manager.BeginAttempt(10, second));
    BOOST_REQUIRE(manager.MarkJoined(first));
    BOOST_REQUIRE(manager.Fail(second, 10, mp::PathManager::Failure::Network));
    BOOST_TEST(manager.JoinedCarriers() == 1u);
    BOOST_TEST(manager.ActiveAttempts() == 0u);
    mp::PathManager::SlotSnapshot second_state;
    BOOST_REQUIRE(manager.GetSlot(second.slot, second_state));
    BOOST_CHECK(second_state.state == mp::PathManager::State::Backoff);
}

BOOST_AUTO_TEST_CASE(adaptive_trials_rotate_after_rejection_and_count_inflight_carriers) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(3, 2, 6, 2)));
    mp::PathManager::Attempt primary, trial, pending, last;
    BOOST_REQUIRE(manager.BeginAttempt(0, primary));
    BOOST_REQUIRE_EQUAL(primary.path_index, 0u);
    BOOST_REQUIRE(manager.MarkJoined(primary));

    for (unsigned expected : {1u, 2u, 1u}) {
        BOOST_REQUIRE(manager.BeginAttempt(1, trial, true));
        BOOST_REQUIRE_EQUAL(trial.path_index, expected);
        BOOST_REQUIRE(manager.MarkJoined(trial));
        BOOST_REQUIRE(manager.CarrierRetired(trial));
    }

    BOOST_REQUIRE(manager.BeginAttempt(2, pending, true));
    BOOST_REQUIRE_EQUAL(pending.path_index, 2u);
    BOOST_REQUIRE(manager.BeginAttempt(2, trial, true));
    BOOST_REQUIRE_EQUAL(trial.path_index, 1u);
    BOOST_TEST(!manager.BeginAttempt(2, last, true));
    BOOST_REQUIRE(manager.MarkJoined(pending));
    BOOST_REQUIRE(manager.MarkJoined(trial));
    // All three paths now have one live carrier. Fill their remaining slots.
    for (unsigned expected : {2u, 0u, 1u}) {
        BOOST_REQUIRE(manager.BeginAttempt(3, last, true));
        BOOST_REQUIRE_EQUAL(last.path_index, expected);
        BOOST_REQUIRE(manager.MarkJoined(last));
    }
    BOOST_TEST(!manager.BeginAttempt(4, last, true));
}

BOOST_AUTO_TEST_CASE(adaptive_trials_distinguish_slot_zero_demand_from_no_preference) {
    for (bool prefer_unused : {false, true}) {
        mp::PathManager manager;
        BOOST_REQUIRE(manager.Start(MakeConfig(2, 1, 2, 1)));
        mp::PathManager::Attempt trial;
        BOOST_REQUIRE(manager.BeginAttempt(0, trial, true));
        BOOST_REQUIRE_EQUAL(trial.slot, 0u);
        BOOST_REQUIRE(manager.MarkJoined(trial));
        BOOST_REQUIRE(manager.CarrierRetired(trial));

        // Both paths are idle and the trial cursor now points at path 1.
        BOOST_REQUIRE(manager.BeginAttempt(1, trial, true, prefer_unused, std::uint16_t{0}));
        BOOST_TEST(trial.slot == 0u);
        BOOST_REQUIRE(manager.MarkJoined(trial));
        BOOST_REQUIRE(manager.CarrierRetired(trial));
        BOOST_REQUIRE(manager.BeginAttempt(2, trial, true, prefer_unused, std::nullopt));
        BOOST_TEST(trial.slot == 1u);
    }
}

BOOST_AUTO_TEST_CASE(adaptive_trials_skip_backoff_and_other_dials_follow_configuration_order) {
    auto config = MakeConfig(3, 2, 6, 2);
    config.paths[1].connections = 1;
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(config));
    mp::PathManager::Attempt primary, failed, next;
    BOOST_REQUIRE(manager.BeginAttempt(0, primary));
    BOOST_REQUIRE(manager.MarkJoined(primary));
    BOOST_REQUIRE(manager.BeginAttempt(1, failed, true));
    BOOST_REQUIRE_EQUAL(failed.path_index, 1u);
    BOOST_REQUIRE(manager.Fail(failed, 1, mp::PathManager::Failure::Network));
    BOOST_REQUIRE(manager.BeginAttempt(2, next, true));
    BOOST_REQUIRE_EQUAL(next.path_index, 2u);
    BOOST_REQUIRE(manager.CarrierRetired(primary));
    BOOST_REQUIRE(manager.BeginAttempt(2, next, true));
    BOOST_REQUIRE_EQUAL(next.path_index, 0u);
    BOOST_REQUIRE(manager.MarkJoined(next));
    BOOST_REQUIRE(manager.BeginAttempt(3, next, true));
    BOOST_REQUIRE_EQUAL(next.path_index, 2u);

    for (bool failover : {false, true}) {
        config.policy = failover ? "failover" : "adaptive";
        BOOST_REQUIRE(manager.Start(config));
        BOOST_REQUIRE(manager.BeginAttempt(0, primary));
        BOOST_REQUIRE(manager.MarkJoined(primary));
        BOOST_REQUIRE(manager.BeginAttempt(1, next, failover));
        BOOST_REQUIRE_EQUAL(next.path_index, 0u);
    }
}

BOOST_AUTO_TEST_CASE(child_refill_leaves_a_slot_for_primary_reconnect) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(2, 1, 2, 2)));
    mp::PathManager::Attempt child;
    mp::PathManager::Attempt primary;
    BOOST_REQUIRE(manager.BeginAttemptReserved(0, child, 1));
    BOOST_TEST(!manager.BeginAttemptReserved(0, primary, 1));
    BOOST_REQUIRE(manager.MarkJoined(child));
    BOOST_TEST(!manager.BeginAttemptReserved(0, primary, 1));
    BOOST_REQUIRE(manager.BeginAttempt(0, primary));
    BOOST_REQUIRE(manager.MarkJoined(primary));
    BOOST_TEST(manager.JoinedCarriers() == 2u);
}

BOOST_AUTO_TEST_CASE(primary_retry_rotates_across_paths_even_when_earlier_slots_are_due) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(3, 2, 6, 1)));
    mp::PathManager::Attempt attempt;
    std::optional<std::uint16_t> previous_path;
    std::uint64_t now = 1000;
    for (std::uint16_t expected : {0, 1, 2, 0}) {
        BOOST_REQUIRE(manager.BeginAttemptReserved(now, attempt, 0, previous_path));
        BOOST_TEST(attempt.path_index == expected);
        previous_path = attempt.path_index;
        BOOST_REQUIRE(manager.Fail(attempt, now, mp::PathManager::Failure::Network));
        now += 30000;
    }
}

BOOST_AUTO_TEST_CASE(retry_backoff_is_jittered_bounded_and_stale_attempts_cannot_complete_retry) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));
    mp::PathManager::Attempt stale;
    BOOST_REQUIRE(manager.BeginAttempt(1000, stale));
    BOOST_REQUIRE(manager.Fail(stale, 1000, mp::PathManager::Failure::Network));
    mp::PathManager::SlotSnapshot first_state;
    BOOST_REQUIRE(manager.GetSlot(stale.slot, first_state));
    BOOST_TEST(first_state.retry_at_ms >= 2000u);
    BOOST_TEST(first_state.retry_at_ms <= 2200u);
    mp::PathManager::Attempt too_early;
    BOOST_TEST(!manager.BeginAttempt(first_state.retry_at_ms - 1, too_early));

    mp::PathManager::Attempt retry;
    BOOST_REQUIRE(manager.BeginAttempt(first_state.retry_at_ms, retry));
    BOOST_TEST(!manager.MarkJoined(stale));
    BOOST_TEST(!manager.Fail(stale, first_state.retry_at_ms, mp::PathManager::Failure::Network));
    BOOST_TEST(manager.IsCurrent(retry));
    BOOST_REQUIRE(manager.MarkAuthenticating(retry));
    BOOST_REQUIRE(manager.MarkJoined(retry));
    BOOST_TEST(manager.JoinedCarriers() == 1u);
}

BOOST_AUTO_TEST_CASE(repeated_retry_backoff_caps_at_thirty_seconds) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));
    std::uint64_t now = 0;
    for (int i = 0; i < 9; ++i) {
        mp::PathManager::Attempt attempt;
        BOOST_REQUIRE(manager.BeginAttempt(now, attempt));
        BOOST_REQUIRE(manager.Fail(attempt, now, mp::PathManager::Failure::Network));
        mp::PathManager::SlotSnapshot slot;
        BOOST_REQUIRE(manager.GetSlot(0, slot));
        const std::uint64_t delay = slot.retry_at_ms - now;
        BOOST_TEST(delay >= 1000u);
        BOOST_TEST(delay <= 30000u);
        now = slot.retry_at_ms;
    }
}

BOOST_AUTO_TEST_CASE(authentication_failure_is_reported_and_rate_limited) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));
    mp::PathManager::Attempt attempt;
    BOOST_REQUIRE(manager.BeginAttempt(50, attempt));
    BOOST_REQUIRE(manager.Fail(attempt, 50, mp::PathManager::Failure::Authentication));
    mp::PathManager::SlotSnapshot slot;
    BOOST_REQUIRE(manager.GetSlot(0, slot));
    BOOST_CHECK(slot.failure == mp::PathManager::Failure::Authentication);
    BOOST_TEST(slot.retry_at_ms - 50 == 30000u);
}

BOOST_AUTO_TEST_CASE(stop_invalidates_tokens_and_resets_attempt_accounting) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 2, 2, 2)));
    mp::PathManager::Attempt attempt;
    BOOST_REQUIRE(manager.BeginAttempt(0, attempt));
    manager.Stop();
    BOOST_TEST(manager.ActiveAttempts() == 0u);
    BOOST_TEST(manager.JoinedCarriers() == 0u);
    BOOST_TEST(!manager.IsCurrent(attempt));
    BOOST_TEST(!manager.Fail(attempt, 1, mp::PathManager::Failure::Network));
    BOOST_TEST(!manager.BeginAttempt(1, attempt));
}

BOOST_AUTO_TEST_CASE(stop_transitions_path_control_to_stopped) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));
    mp::PathManager::Attempt attempt;
    BOOST_REQUIRE(manager.BeginAttempt(0, attempt));

    manager.Stop();
    mp::PathControlSnapshot snapshot;
    BOOST_REQUIRE(manager.GetPathControlSnapshot(0, snapshot));
    BOOST_TEST(static_cast<int>(snapshot.state) == static_cast<int>(mp::PathState::Stopped));
}

BOOST_AUTO_TEST_CASE(path_control_snapshot_projects_legacy_slot_state) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));

    mp::PathControlSnapshot snapshot;
    BOOST_REQUIRE(manager.GetPathControlSnapshot(0, snapshot));
    BOOST_TEST(snapshot.path_id == "path-0");
    BOOST_TEST(static_cast<int>(snapshot.state) == static_cast<int>(mp::PathState::Disabled));
    BOOST_TEST(static_cast<int>(snapshot.last_failure) == static_cast<int>(mp::FailureClass::None));
    BOOST_TEST(snapshot.deadline_ms == 0u);
    BOOST_TEST(snapshot.telemetry.sample_count == 0u);
    BOOST_TEST(!snapshot.capabilities.pacing);

    mp::PathManager::Attempt attempt;
    BOOST_REQUIRE(manager.BeginAttempt(100, attempt));
    BOOST_REQUIRE(manager.Fail(attempt, 100, mp::PathManager::Failure::Authentication));
    BOOST_REQUIRE(manager.GetPathControlSnapshot(0, snapshot));
    BOOST_TEST(static_cast<int>(snapshot.state) == static_cast<int>(mp::PathState::Backoff));
    BOOST_TEST(static_cast<int>(snapshot.last_failure) == static_cast<int>(mp::FailureClass::Authentication));
    BOOST_TEST(snapshot.retry_at_ms == 30100u);
}

BOOST_AUTO_TEST_CASE(path_control_owner_tracks_legacy_lifecycle) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));

    mp::PathManager::Attempt attempt;
    BOOST_REQUIRE(manager.BeginAttempt(100, attempt));
    mp::PathControlSnapshot snapshot;
    BOOST_REQUIRE(manager.GetPathControlSnapshot(0, snapshot));
    BOOST_TEST(static_cast<int>(snapshot.state) == static_cast<int>(mp::PathState::Probing));

    BOOST_REQUIRE(manager.MarkAuthenticating(attempt));
    BOOST_REQUIRE(manager.GetPathControlSnapshot(0, snapshot));
    BOOST_TEST(static_cast<int>(snapshot.state) == static_cast<int>(mp::PathState::Warming));

    BOOST_REQUIRE(manager.MarkJoined(attempt));
    BOOST_REQUIRE(manager.GetPathControlSnapshot(0, snapshot));
    BOOST_TEST(static_cast<int>(snapshot.state) == static_cast<int>(mp::PathState::Warming));

    BOOST_REQUIRE(manager.CarrierLost(attempt, 200));
    BOOST_REQUIRE(manager.GetPathControlSnapshot(0, snapshot));
    BOOST_TEST(static_cast<int>(snapshot.state) == static_cast<int>(mp::PathState::Backoff));

    mp::PathManager::Attempt retry;
    mp::PathManager::SlotSnapshot slot;
    BOOST_REQUIRE(manager.GetSlot(0, slot));
    BOOST_REQUIRE(manager.BeginAttempt(slot.retry_at_ms, retry));
    BOOST_REQUIRE(manager.GetPathControlSnapshot(0, snapshot));
    BOOST_TEST(static_cast<int>(snapshot.state) == static_cast<int>(mp::PathState::Probing));
}

BOOST_AUTO_TEST_CASE(last_carrier_loss_allows_a_bounded_immediate_primary_retry) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));
    mp::PathManager::Attempt initial, retry;
    BOOST_REQUIRE(manager.BeginAttempt(10, initial));
    BOOST_REQUIRE(manager.MarkJoined(initial));

    bool immediate = false;
    BOOST_REQUIRE(manager.CarrierLost(initial, 100, &immediate));
    BOOST_TEST(immediate);
    BOOST_REQUIRE(manager.BeginAttempt(100, retry));
    BOOST_REQUIRE(manager.MarkJoined(retry));

    BOOST_REQUIRE(manager.CarrierLost(retry, 101, &immediate));
    BOOST_TEST(!immediate);
    BOOST_TEST(!manager.BeginAttempt(101, retry));
    mp::PathManager::SlotSnapshot slot;
    BOOST_REQUIRE(manager.GetSlot(0, slot));
    BOOST_REQUIRE(manager.BeginAttempt(slot.retry_at_ms, retry));
    BOOST_REQUIRE(manager.MarkJoined(retry));
    BOOST_REQUIRE(manager.CarrierLost(retry, slot.retry_at_ms + 1, &immediate));
    BOOST_TEST(immediate);
    BOOST_REQUIRE(manager.BeginAttempt(slot.retry_at_ms + 1, retry));
    BOOST_REQUIRE(manager.Fail(retry, slot.retry_at_ms + 2, mp::PathManager::Failure::Network));
    BOOST_TEST(!manager.BeginAttempt(slot.retry_at_ms + 2, retry));
}

BOOST_AUTO_TEST_CASE(primary_loss_with_another_live_carrier_keeps_backoff) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(2, 1, 2, 2)));
    mp::PathManager::Attempt primary, child, retry;
    BOOST_REQUIRE(manager.BeginAttempt(10, primary));
    BOOST_REQUIRE(manager.BeginAttempt(10, child));
    BOOST_REQUIRE(manager.MarkJoined(primary));
    BOOST_REQUIRE(manager.MarkJoined(child));

    bool immediate = true;
    BOOST_REQUIRE(manager.CarrierLost(primary, 100, &immediate));
    BOOST_TEST(!immediate);
    BOOST_TEST(!manager.BeginAttempt(100, retry));

    BOOST_REQUIRE(manager.CarrierLost(child, 150, &immediate));
    BOOST_TEST(immediate);
    BOOST_TEST(manager.JoinedCarriers() == 0u);
    BOOST_REQUIRE(manager.BeginAttempt(150, retry));
    BOOST_TEST(retry.path_index == child.path_index);
    BOOST_TEST(manager.ActiveAttempts() == 1u);

    BOOST_TEST(!manager.CarrierLost(child, 151, &immediate));
    BOOST_TEST(!immediate);
    BOOST_REQUIRE(manager.Fail(retry, 152, mp::PathManager::Failure::Network));
    BOOST_TEST(!manager.BeginAttempt(152, retry));
}

BOOST_AUTO_TEST_CASE(planned_retirement_releases_slot_without_failure_backoff) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));
    mp::PathManager::Attempt first, next;
    BOOST_REQUIRE(manager.BeginAttempt(100, first));
    BOOST_REQUIRE(manager.MarkJoined(first));
    BOOST_REQUIRE(manager.CarrierRetired(first));
    BOOST_TEST(manager.JoinedCarriers() == 0u);
    mp::PathManager::SlotSnapshot slot;
    BOOST_REQUIRE(manager.GetSlot(0, slot));
    BOOST_TEST(slot.failures == 0u);
    BOOST_REQUIRE(manager.BeginAttempt(100, next));
    BOOST_REQUIRE(manager.MarkJoined(next));
    BOOST_TEST(!manager.CarrierRetired(first));
    BOOST_TEST(manager.JoinedCarriers() == 1u);
}

BOOST_AUTO_TEST_CASE(carrier_lease_release_observes_committed_state_without_manager_lock) {
    enum class Exit { Lost, Retired, Stop, Restart };
    for (Exit exit : {Exit::Lost, Exit::Retired, Exit::Stop, Exit::Restart}) {
        mp::PathManager manager;
        const auto config = MakeConfig(1, 1, 1, 1);
        BOOST_REQUIRE(manager.Start(config));
        mp::PathManager::Attempt attempt;
        BOOST_REQUIRE(manager.BeginAttempt(0, attempt));

        std::future<bool> observed;
        bool unlocked = false;
        // A separate reader lets a lock regression fail with a bounded wait
        // instead of hanging the test on a same-thread reentrant call.
        auto lease = std::shared_ptr<void>(&manager, [&](void*) {
            observed = std::async(std::launch::async, [&] {
                mp::PathManager::SlotSnapshot slot;
                using State = mp::PathManager::State;
                const auto expected = exit == Exit::Lost ? State::Backoff :
                    exit == Exit::Stop ? State::Stopped : State::Waiting;
                return manager.JoinedCarriers() == 0 && manager.GetSlot(0, slot) && slot.state == expected;
            });
            unlocked = observed.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        });
        BOOST_REQUIRE(manager.MarkJoined(attempt, lease));
        lease.reset();
        BOOST_REQUIRE(!observed.valid());
        switch (exit) {
        case Exit::Lost: BOOST_REQUIRE(manager.CarrierLost(attempt, 1)); break;
        case Exit::Retired: BOOST_REQUIRE(manager.CarrierRetired(attempt)); break;
        case Exit::Stop: manager.Stop(); break;
        case Exit::Restart: BOOST_REQUIRE(manager.Start(config)); break;
        }
        BOOST_REQUIRE(observed.valid());
        BOOST_TEST(observed.get());
        BOOST_TEST(unlocked);
    }
}

BOOST_AUTO_TEST_CASE(concurrent_snapshots_and_late_attempts_survive_stop_restart) {
    mp::PathManager manager;
    const auto config = MakeConfig(4, 2, 8, 4);
    BOOST_REQUIRE(manager.Start(config));
    mp::PathManager::Attempt stale;
    BOOST_REQUIRE(manager.BeginAttempt(0, stale));
    manager.Stop();
    BOOST_REQUIRE(manager.Start(config));
    BOOST_TEST(!manager.MarkJoined(stale));
    BOOST_TEST(!manager.Fail(stale, 0, mp::PathManager::Failure::Network));

    std::atomic_bool done{false};
    std::atomic_int errors{0};
    std::vector<std::thread> readers;
    for (int reader = 0; reader < 4; ++reader) {
        readers.emplace_back([&]() {
            while (!done.load(std::memory_order_acquire)) {
                const std::size_t count = manager.SlotCount();
                if (count != 0 && count != 8) ++errors;
                for (std::size_t i = 0; i < count; ++i) {
                    mp::PathManager::SlotSnapshot snapshot;
                    if (!manager.GetSlot(i, snapshot) || snapshot.path_index >= 4) ++errors;
                }
            }
        });
    }
    std::thread lifecycle([&]() {
        for (int i = 0; i < 500; ++i) {
            mp::PathManager::Attempt attempt;
            if (manager.BeginAttempt(static_cast<std::uint64_t>(i) * 30000, attempt)) {
                if ((i % 2) == 0) manager.MarkJoined(attempt);
                else manager.Fail(attempt, static_cast<std::uint64_t>(i) * 30000,
                    mp::PathManager::Failure::Network);
            }
            if ((i % 17) == 0) {
                manager.Stop();
                manager.Start(config);
            }
        }
        manager.Stop();
        done.store(true, std::memory_order_release);
    });
    lifecycle.join();
    for (auto& reader : readers) reader.join();
    BOOST_TEST(errors.load() == 0);
    BOOST_TEST(manager.ActiveAttempts() == 0u);
    BOOST_TEST(manager.JoinedCarriers() == 0u);
}

namespace {
void CheckSlotProjection(mp::PathManager& manager, std::size_t index,
    mp::PathState control_state, mp::PathManager::State slot_state) {
    mp::PathManager::SlotSnapshot slot;
    mp::PathControlSnapshot control;
    BOOST_REQUIRE(manager.GetSlot(index, slot));
    BOOST_REQUIRE(manager.GetPathControlSnapshot(index, control));
    BOOST_TEST(static_cast<int>(control.state) == static_cast<int>(control_state));
    BOOST_TEST(static_cast<int>(slot.state) == static_cast<int>(slot_state));
    BOOST_TEST(slot.retry_at_ms == control.retry_at_ms);
}
}

BOOST_AUTO_TEST_CASE(slot_snapshot_is_a_pure_projection_of_path_control) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));
    CheckSlotProjection(manager, 0, mp::PathState::Disabled, mp::PathManager::State::Waiting);

    mp::PathManager::Attempt attempt;
    BOOST_REQUIRE(manager.BeginAttempt(1000, attempt));
    CheckSlotProjection(manager, 0, mp::PathState::Probing, mp::PathManager::State::Connecting);

    BOOST_REQUIRE(manager.MarkAuthenticating(attempt));
    CheckSlotProjection(manager, 0, mp::PathState::Warming, mp::PathManager::State::Authenticating);

    BOOST_REQUIRE(manager.MarkJoined(attempt));
    CheckSlotProjection(manager, 0, mp::PathState::Warming, mp::PathManager::State::Joined);

    BOOST_REQUIRE(manager.CarrierLost(attempt, 2000));
    CheckSlotProjection(manager, 0, mp::PathState::Backoff, mp::PathManager::State::Backoff);

    mp::PathControlSnapshot control;
    BOOST_REQUIRE(manager.GetPathControlSnapshot(0, control));
    BOOST_TEST(control.retry_at_ms >= 3000u);
    BOOST_TEST(control.retry_at_ms <= 3200u);
    BOOST_TEST(static_cast<int>(control.last_failure) == static_cast<int>(mp::FailureClass::Network));
    mp::PathManager::SlotSnapshot slot;
    BOOST_REQUIRE(manager.GetSlot(0, slot));
    BOOST_TEST(static_cast<int>(slot.failure) == static_cast<int>(mp::PathManager::Failure::Network));
    BOOST_TEST(slot.failures == 1u);

    mp::PathManager::Attempt too_early;
    BOOST_TEST(!manager.BeginAttempt(control.retry_at_ms - 1, too_early));
    mp::PathManager::Attempt retry;
    BOOST_REQUIRE(manager.BeginAttempt(control.retry_at_ms, retry));
    CheckSlotProjection(manager, 0, mp::PathState::Probing, mp::PathManager::State::Connecting);
    BOOST_TEST(manager.IsCurrent(retry));

    BOOST_REQUIRE(manager.GetPathControlSnapshot(0, control));
    BOOST_TEST(control.rejected_events == 0u);
    BOOST_TEST(control.stale_events == 0u);
    BOOST_TEST(manager.ActiveAttempts() == 1u);
}

BOOST_AUTO_TEST_CASE(control_rejections_are_visible_to_callers) {
    mp::PathManager manager;
    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));
    mp::PathManager::Attempt attempt;
    BOOST_REQUIRE(manager.BeginAttempt(0, attempt));
    manager.Stop();
    BOOST_TEST(!manager.BeginAttempt(1, attempt));
    BOOST_TEST(!manager.MarkAuthenticating(attempt));
    BOOST_TEST(!manager.MarkJoined(attempt));
    BOOST_TEST(!manager.CarrierLost(attempt, 1));
    CheckSlotProjection(manager, 0, mp::PathState::Stopped, mp::PathManager::State::Stopped);

    BOOST_REQUIRE(manager.Start(MakeConfig(1, 1, 1, 1)));
    mp::PathManager::Attempt undialed;
    BOOST_TEST(!manager.MarkJoined(undialed));
    CheckSlotProjection(manager, 0, mp::PathState::Disabled, mp::PathManager::State::Waiting);

    mp::PathManager::Attempt failed;
    BOOST_REQUIRE(manager.BeginAttempt(0, failed));
    BOOST_REQUIRE(manager.Fail(failed, 0, mp::PathManager::Failure::Network));
    BOOST_TEST(!manager.MarkJoined(failed));
    BOOST_TEST(!manager.MarkAuthenticating(failed));
    CheckSlotProjection(manager, 0, mp::PathState::Backoff, mp::PathManager::State::Backoff);
    BOOST_TEST(manager.ActiveAttempts() == 0u);

    mp::PathManager::SlotSnapshot slot;
    BOOST_REQUIRE(manager.GetSlot(0, slot));
    mp::PathManager::Attempt retry;
    BOOST_REQUIRE(manager.BeginAttempt(slot.retry_at_ms, retry));
    BOOST_REQUIRE(manager.MarkJoined(retry));
    BOOST_TEST(!manager.MarkJoined(retry));
    BOOST_TEST(!manager.Fail(retry, slot.retry_at_ms + 1, mp::PathManager::Failure::Network));
    CheckSlotProjection(manager, 0, mp::PathState::Warming, mp::PathManager::State::Joined);
    BOOST_TEST(manager.JoinedCarriers() == 1u);
    BOOST_TEST(manager.ActiveAttempts() == 0u);
}
