// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
// What the evidence store, the registries, the clock and the lock audit promise.
#include "harness.hpp"

#include <atomic>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "lqf/core/hash.hpp"
#include "lqf/core/lock_tracker.hpp"
#include "lqf/store/capability_registry.hpp"
#include "lqf/store/evidence_store.hpp"
#include "lqf/store/link_registry.hpp"

using namespace lqf;
using namespace lqf::test;

namespace {

const MetricId kRxLevel(MetricFamily::SignalPower, "rx.level");
const MetricId kErrors(MetricFamily::ErrorCounter, "errors.uncorrectable");

constexpr i64 kWall = 1'700'000'000'000'000'000LL;

LinkIdentity link_generation(u64 generation) {
  return LinkIdentity(LinkId(std::string("link-a")), LinkGeneration(generation));
}

SourceIdentity one_source() {
  return SourceIdentity(SourceId(std::string("src-a")), SourceIncarnation(1));
}

Observation level(double value, u64 sequence) {
  return make_gauge(link_generation(1), one_source(), kRxLevel, value, sequence, kWall,
                    Unit::DecibelMilliwatt);
}

Outcome<IngestOutcome> put(EvidenceStore& store, const Observation& observation, u64 ordinal) {
  return store.append(observation, ReceiveStamp{kWall, 1, FabricEpoch(1)}, IngestOrdinal(ordinal),
                      EvidenceOrigin::Live, CounterContinuityConfig{});
}

StreamKey key_of(const Observation& observation) {
  return StreamKey{observation.link, observation.metric, observation.lane, observation.source};
}

}  // namespace

LQF_TEST(contract, a_sequence_at_the_edge_of_the_replay_window_is_not_accepted_again) {
  FabricLimits limits;
  limits.max_stream_history = 4;
  limits.max_dedup_window = 4;
  EvidenceStore store(limits);
  for (u64 sequence = 1; sequence <= 5; ++sequence) {
    LQF_CHECK(put(store, level(-3.0, sequence), sequence).value().accepted);
  }
  // Sequence 1 has just left the window of 4; 2 is the oldest it still knows.
  const Outcome<IngestOutcome> replayed = put(store, level(-3.0, 1), 6);
  LQF_CHECK(!replayed.ok());
  LQF_CHECK(replayed.status().code() == StatusCode::Fenced);
  LQF_CHECK(put(store, level(-3.0, 2), 7).value().duplicate);
}

LQF_TEST(contract, a_sequence_with_any_other_content_is_an_identity_mismatch) {
  EvidenceStore store{FabricLimits{}};
  const Observation original = level(-3.0, 1);
  LQF_CHECK(put(store, original, 1).value().accepted);
  LQF_CHECK(put(store, original, 2).value().duplicate);
  std::vector<Observation> others(4, original);
  std::get<GaugeReading>(others[0].reading).validity_nanos = 5;
  others[1].interval_nanos = 1000;
  others[2].provenance.origin = "somewhere-else";
  others[3].provenance.producer = "another-producer";
  for (const Observation& other : others) {
    const Outcome<IngestOutcome> outcome = put(store, other, 3);
    LQF_CHECK(!outcome.ok());
    LQF_CHECK(outcome.status().code() == StatusCode::IdMismatch);
  }
}

LQF_TEST(contract, a_replay_window_of_the_first_release_still_identifies_a_duplicate) {
  const Observation original = level(-3.0, 1);
  // The digest as release 1.0.0 wrote it into its journals.
  const std::string released =
      render_metric_id(original.metric) + "|18446744073709551615|" + to_string(original.unit) +
      "|" + render_reading(original.reading, original.unit) + "|" +
      text::format_i64(original.observed_at.unix_nanos) + "|" +
      text::format_u64(original.authority.value()) + "|" +
      to_string(original.provenance.evidence_class);
  EvidenceStore store{FabricLimits{}};
  LQF_CHECK_STATUS_OK(store.seed_dedup_window(key_of(original), {{1, fnv1a64(released)}}));
  LQF_CHECK(put(store, original, 1).value().duplicate);
  LQF_CHECK(put(store, level(-9.0, 1), 2).status().code() == StatusCode::IdMismatch);
}

LQF_TEST(contract, a_late_counter_reading_is_no_baseline) {
  EvidenceStore store{FabricLimits{}};
  const auto sample = [](u64 value, u64 sequence) {
    return make_counter(link_generation(1), one_source(), kErrors, value, sequence,
                        kWall + static_cast<i64>(sequence) * 1'000'000'000LL, Unit::Count);
  };
  LQF_CHECK(put(store, sample(10, 1), 1).value().counter_event == CounterEvent::Baseline);
  LQF_CHECK(put(store, sample(30, 3), 2).value().counter_event == CounterEvent::Advance);
  const Outcome<IngestOutcome> late = put(store, sample(20, 2), 3);
  LQF_CHECK_STATUS_OK(late.status());
  LQF_CHECK(late.value().reordered);
  LQF_CHECK(late.value().counter_event == CounterEvent::SequenceRegressed);
  LQF_CHECK(late.value().reason == ReasonCode::CounterSequenceRegressed);
  // The baseline did not move: the next step starts at 30.
  LQF_CHECK(put(store, sample(34, 4), 4).value().counter_event == CounterEvent::Advance);
  const StreamState* stream = store.find(key_of(sample(34, 4)));
  LQF_CHECK(stream != nullptr && stream->last_delta.has_value() && stream->last_delta->delta == 4);
}

LQF_TEST(contract, retained_generations_of_a_link_are_bounded_for_late_evidence_too) {
  FabricLimits limits;
  limits.max_generations_per_link = 3;
  LinkRegistry registry(limits);
  const Timestamp at{kWall, true};
  const ReceiveStamp received{kWall, 1, FabricEpoch(1)};
  LQF_CHECK_STATUS_OK(registry.observe(link_generation(100), at, received));
  for (u64 generation = 1; generation <= 20; ++generation) {
    (void)registry.observe(link_generation(generation), at, received);
  }
  LQF_CHECK(registry.size() <= 3);
  // The next generation evicts the oldest retained one, not the newest.
  LQF_CHECK_STATUS_OK(registry.observe(link_generation(101), at, received));
  LQF_CHECK(registry.size() <= 3);
  LQF_CHECK(registry.contains(link_generation(100)));
  LQF_CHECK(!registry.contains(link_generation(1)));
}

LQF_TEST(contract, a_revision_with_another_long_note_is_no_duplicate) {
  FabricLimits limits;
  limits.max_string_bytes = 1024;
  CapabilityRegistry registry(limits);
  const MetricCatalog catalog = MetricCatalog::with_builtin_descriptors();
  CapabilityDeclaration declaration =
      make_capability(link_generation(1), one_source(), {kRxLevel});
  declaration.note = std::string(600, 'a');
  LQF_CHECK_STATUS_OK(registry.declare(declaration, catalog));
  LQF_CHECK(registry.declare(declaration, catalog).code() == StatusCode::Duplicate);
  declaration.metrics[0].validity_nanos = 5;
  LQF_CHECK(registry.declare(declaration, catalog).code() == StatusCode::IdMismatch);
}

LQF_TEST(contract, a_clock_reading_never_mixes_two_instants) {
  ManualClock clock(kWall, 0);
  std::atomic<bool> stop{false};
  std::thread advancing([&]() {
    while (!stop.load()) {
      clock.advance_nanos(1000);
    }
  });
  u64 mixed = 0;
  for (int round = 0; round < 2'000'000; ++round) {
    const ClockReading reading = clock.now();
    if (reading.wall_nanos - reading.steady_nanos != kWall) {
      mixed += 1;
    }
  }
  stop.store(true);
  advancing.join();
  LQF_CHECK_EQ(mixed, u64{0});
}

LQF_TEST(contract, a_new_lock_does_not_inherit_the_order_of_a_destroyed_one) {
  locks::reset_tracking();
  std::optional<locks::TrackedMutex> first;
  std::optional<locks::TrackedMutex> second;
  first.emplace("old-first");
  second.emplace("old-second");
  {
    const locks::UniqueLock outer(*first);
    const locks::UniqueLock inner(*second);
  }
  // Two other locks at the same addresses, used in their own order.
  first.emplace("new-inner");
  second.emplace("new-outer");
  {
    const locks::UniqueLock outer(*second);
    const locks::UniqueLock inner(*first);
  }
  LQF_CHECK_EQ(locks::inversion_count(), std::size_t{0});
  locks::reset_tracking();
}

#if defined(LQF_LOCK_TRACKING)  // without the audit nothing is detected

LQF_TEST(contract, the_lock_audit_still_works_after_many_locks_came_and_went) {
  locks::reset_tracking();
  {
    std::vector<std::unique_ptr<locks::TrackedMutex>> past;
    for (int index = 0; index < 1200; ++index) {
      past.push_back(std::make_unique<locks::TrackedMutex>("past-outer"));
      past.push_back(std::make_unique<locks::TrackedMutex>("past-inner"));
      const locks::UniqueLock outer(*past[past.size() - 2]);
      const locks::UniqueLock inner(*past[past.size() - 1]);
    }
  }
  locks::TrackedMutex first("first");
  locks::TrackedMutex second("second");
  {
    const locks::UniqueLock outer(first);
    const locks::UniqueLock inner(second);
  }
  {
    const locks::UniqueLock outer(second);
    const locks::UniqueLock inner(first);
  }
  LQF_CHECK_EQ(locks::inversion_count(), std::size_t{1});
  locks::reset_tracking();
}

#endif

LQF_TEST(contract, a_lock_attempt_that_failed_records_no_order) {
  locks::reset_tracking();
  locks::TrackedMutex held("held");
  locks::TrackedMutex tried("tried");
  std::atomic<int> phase{0};
  std::thread other([&]() {
    const locks::UniqueLock guard(tried);
    phase.store(1);
    while (phase.load() != 2) {
      std::this_thread::yield();
    }
  });
  while (phase.load() != 1) {
    std::this_thread::yield();
  }
  bool taken = true;
  {
    const locks::UniqueLock guard(held);
    taken = tried.try_lock();
  }
  phase.store(2);
  other.join();
  LQF_CHECK(!taken);
  {
    const locks::UniqueLock outer(tried);
    const locks::UniqueLock inner(held);
  }
  LQF_CHECK_EQ(locks::inversion_count(), std::size_t{0});
  locks::reset_tracking();
}
