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


#include "harness.hpp"

#include <limits>

#include "lqf/classify/classifier.hpp"
#include "lqf/domain/counter.hpp"

using namespace lqf;
using namespace lqf::test;

namespace {

const MetricId kRxLevel(MetricFamily::SignalPower, "rx.level");
const MetricId kSnr(MetricFamily::SignalRatio, "snr");
const MetricId kErrors(MetricFamily::ErrorCounter, "errors.uncorrectable");
const MetricId kTemperature(MetricFamily::Environmental, "temperature");

constexpr i64 kSecond = 1'000'000'000LL;

SourceIdentity source_named(const std::string& name, u64 incarnation = 1) {
  return SourceIdentity(SourceId(name), SourceIncarnation(incarnation));
}

LaneDimension lane(u32 index) { return LaneDimension(LaneId(index)); }

// One fabric on a manual clock, with short names for what the cases do.
struct Bench {
  std::shared_ptr<Fixture> fixture{};
  u64 next_sequence{1};

  Bench() {
    Outcome<std::shared_ptr<Fixture>> created = Fixture::create();
    LQF_CHECK_STATUS_OK(created);
    fixture = created.value();
  }
  Fabric& fabric() { return *fixture->fabric; }
  ManualClock& clock() { return *fixture->clock; }
  const LinkIdentity& link() const { return fixture->link; }
  const SourceIdentity& source() const { return fixture->source; }

  void declare(const SourceIdentity& who, const std::vector<MetricId>& metrics, u32 lanes = 0,
               i64 validity_nanos = 0, EvidenceClass evidence_class = EvidenceClass::Real) {
    CapabilityDeclaration declaration = make_capability(link(), who, metrics);
    declaration.evidence_class = evidence_class;
    for (MetricCapability& capability : declaration.metrics) {
      capability.lanes_declared = lanes > 0;
      capability.lane_count = lanes;
      capability.validity_nanos = validity_nanos;
    }
    LQF_CHECK_STATUS_OK(fabric().declare_capability(declaration));
  }
  void level(const SourceIdentity& who, double value,
             std::optional<LaneDimension> where = std::nullopt, u64 authority = 1) {
    LQF_CHECK_STATUS_OK(fabric().ingest(
        make_gauge(link(), who, kRxLevel, value, next_sequence++, clock().now().wall_nanos,
                   Unit::DecibelMilliwatt, where, AuthorityRank(authority))));
  }
  void errors(const SourceIdentity& who, u64 value, CounterWidth width = CounterWidth::Bits64) {
    LQF_CHECK_STATUS_OK(fabric().ingest(make_counter(link(), who, kErrors, value, next_sequence++,
                                                     clock().now().wall_nanos, Unit::Count,
                                                     width)));
  }
  LinkQualityReport report() {
    QualityQuery query;
    query.link = link();
    return report(query);
  }
  LinkQualityReport report(QualityQuery query) {
    query.link = link();
    Outcome<LinkQualityReport> answer = fabric().query(query);
    LQF_CHECK_STATUS_OK(answer);
    return answer.value();
  }
  MetricAssessment assessed(const MetricId& metric) {
    const LinkQualityReport answer = report();
    for (const MetricAssessment& assessment : answer.metrics) {
      if (assessment.metric == metric) {
        return assessment;
      }
    }
    fail(__FILE__, __LINE__, "metric is not in the report");
  }
  InspectionReport inspection() {
    Outcome<InspectionReport> answer = fabric().inspect(InspectionFilter{});
    LQF_CHECK_STATUS_OK(answer);
    return answer.value();
  }
  // Publishes the default document after `change` edited the rule of `metric`.
  template <class Change>
  void publish(const MetricId& metric, Change change) {
    PolicyDocument document = default_policy_document();
    for (MetricRule& rule : document.rules) {
      if (rule.metric == metric) {
        change(rule);
      }
    }
    LQF_CHECK_STATUS_OK(fabric().publish_policy(document));
  }
};

CounterObservation reading(u64 value, CounterWidth width, i64 observed, u64 sequence,
                           u64 incarnation = 1) {
  CounterObservation observation;
  observation.value = value;
  observation.width = width;
  observation.observed_nanos = observed;
  observation.received_steady_nanos = 0;
  observation.sequence = SequenceNumber(sequence);
  observation.incarnation = SourceIncarnation(incarnation);
  observation.link_generation = LinkGeneration(1);
  return observation;
}

CounterContinuityConfig wrapping(double ceiling = 0.75, double floor = 0.25) {
  CounterContinuityConfig config;
  config.wrap_inference = true;
  config.wrap_ceiling_fraction = ceiling;
  config.wrap_floor_fraction = floor;
  return config;
}

ThresholdBand band(const char* id, double lower, std::optional<double> upper, QualityState state) {
  ThresholdBand entry;
  entry.id = RuleId(std::string(id));
  entry.lower = lower;
  entry.upper = upper;
  entry.state = state;
  return entry;
}

constexpr double kLowest = -std::numeric_limits<double>::infinity();

}  // namespace

// ---------------------------------------------------------------- counters

LQF_TEST(contract, late_reading_never_disturbs_the_baseline) {
  // Older than the accepted watermark, and declared with another width.
  CounterContinuity width;
  (void)width.observe(reading(100, CounterWidth::Bits64, 10 * kSecond, 10), wrapping());
  const CounterStep other_width =
      width.observe(reading(50, CounterWidth::Bits32, 9 * kSecond, 9), wrapping());
  LQF_CHECK(other_width.event == CounterEvent::SequenceRegressed);
  LQF_CHECK_EQ(width.last_value(), u64{100});
  const CounterStep after =
      width.observe(reading(130, CounterWidth::Bits64, 11 * kSecond, 11), wrapping());
  LQF_CHECK(after.event == CounterEvent::Advance);
  LQF_CHECK(after.delta.has_value() && after.delta->delta == 30U);

  // Older, and with a value that does not even fit.
  CounterContinuity range;
  (void)range.observe(reading(100, CounterWidth::Bits32, 10 * kSecond, 10), wrapping());
  const CounterStep too_large =
      range.observe(reading(0x1FFFFFFFFULL, CounterWidth::Bits32, 9 * kSecond, 9), wrapping());
  LQF_CHECK(too_large.event == CounterEvent::SequenceRegressed);
  LQF_CHECK(range.has_baseline());
}

LQF_TEST(contract, out_of_range_value_never_becomes_a_baseline) {
  CounterContinuity continuity;
  (void)continuity.observe(reading(10, CounterWidth::Bits32, 0, 1, 1), wrapping());
  const CounterStep restarted = continuity.observe(
      reading(1ULL << 33U, CounterWidth::Bits32, kSecond, 1, 2), wrapping());
  LQF_CHECK(restarted.event == CounterEvent::OutOfRange);
  LQF_CHECK(!continuity.has_baseline());
  // The next reading must not wrap from a value the counter can never hold.
  const CounterStep next =
      continuity.observe(reading(5, CounterWidth::Bits32, 2 * kSecond, 2, 2), wrapping());
  LQF_CHECK(!next.delta.has_value());
}

LQF_TEST(contract, wrap_needs_a_reading_at_the_exact_ceiling_fraction) {
  // 0.7 * 2^32 = 3006477107.2, so 3006477107 is still below the ceiling.
  CounterContinuity below;
  (void)below.observe(reading(3006477107ULL, CounterWidth::Bits32, 0, 1), wrapping(0.7, 0.3));
  LQF_CHECK(below.observe(reading(5, CounterWidth::Bits32, kSecond, 2), wrapping(0.7, 0.3)).event ==
            CounterEvent::DecreaseUnproven);
  CounterContinuity at;
  (void)at.observe(reading(3006477108ULL, CounterWidth::Bits32, 0, 1), wrapping(0.7, 0.3));
  const CounterStep wrapped =
      at.observe(reading(5, CounterWidth::Bits32, kSecond, 2), wrapping(0.7, 0.3));
  LQF_CHECK(wrapped.event == CounterEvent::Wrap);
  LQF_CHECK(wrapped.delta.has_value() && wrapped.delta->delta == 1288490193ULL);
}

LQF_TEST(contract, wrap_is_exact_at_the_edges_of_both_widths) {
  const u64 top32 = 0xFFFFFFFFULL;
  CounterContinuity narrow;
  (void)narrow.observe(reading(top32, CounterWidth::Bits32, 0, 1), wrapping());
  const CounterStep one = narrow.observe(reading(0, CounterWidth::Bits32, kSecond, 2), wrapping());
  LQF_CHECK(one.event == CounterEvent::Wrap && one.delta.has_value() && one.delta->delta == 1U);
  const u64 top64 = std::numeric_limits<u64>::max();
  CounterContinuity wide;
  (void)wide.observe(reading(top64, CounterWidth::Bits64, 0, 1), wrapping());
  const CounterStep full = wide.observe(reading(0, CounterWidth::Bits64, kSecond, 2), wrapping());
  LQF_CHECK(full.event == CounterEvent::Wrap && full.delta.has_value() && full.delta->delta == 1U);
  // Exactly at the ceiling and exactly at the floor of 2^64.
  CounterContinuity edge;
  (void)edge.observe(reading(3ULL << 62U, CounterWidth::Bits64, 0, 1), wrapping());
  const CounterStep edges =
      edge.observe(reading(1ULL << 62U, CounterWidth::Bits64, kSecond, 2), wrapping());
  LQF_CHECK(edges.event == CounterEvent::Wrap);
  LQF_CHECK(edges.delta.has_value() && edges.delta->delta == (1ULL << 63U));
}

LQF_TEST(contract, clock_that_moved_backwards_never_becomes_an_interval) {
  const i64 far = std::numeric_limits<i64>::max() - 5;
  CounterContinuity continuity;
  (void)continuity.observe(reading(100, CounterWidth::Bits64, far, 1), wrapping());
  const CounterStep step =
      continuity.observe(reading(200, CounterWidth::Bits64, -far, 2), wrapping());
  LQF_CHECK(step.delta.has_value() && step.delta->elapsed_nanos == 0);
  LQF_CHECK(step.delta.has_value() && step.delta->spans_gap);
  LQF_CHECK(step.delta.has_value() && !step.delta->rate_per_second(0).has_value());
}

LQF_TEST(contract, repeated_last_sequence_misses_no_samples) {
  const u64 last = std::numeric_limits<u64>::max();
  CounterContinuity continuity;
  (void)continuity.observe(reading(1, CounterWidth::Bits64, 0, last), wrapping());
  (void)continuity.observe(reading(2, CounterWidth::Bits64, kSecond, last), wrapping());
  LQF_CHECK_EQ(continuity.missing_samples(), u64{0});
}

// --------------------------------------------------- counters in the report

LQF_TEST(contract, delta_rule_classifies_the_delta) {
  Bench bench;
  bench.declare(bench.source(), {kErrors});
  bench.publish(kErrors, [](MetricRule& rule) {
    rule.basis = MetricBasis::CounterDelta;
    rule.bands = {band("few", kLowest, 50.0, QualityState::Healthy),
                  band("many", 50.0, std::nullopt, QualityState::Severe)};
  });
  bench.errors(bench.source(), 0);
  bench.clock().advance_seconds(10);
  bench.errors(bench.source(), 100);
  // One hundred errors in ten seconds: the rate is 10, the delta is 100.
  const MetricAssessment assessment = bench.assessed(kErrors);
  LQF_CHECK(assessment.state == QualityState::Severe);
  LQF_CHECK(assessment.value.has_value() && *assessment.value == 100.0);
  LQF_CHECK(assessment.rate_per_second.has_value() && *assessment.rate_per_second == 10.0);
}

LQF_TEST(contract, new_generation_applies_its_continuity_gap_to_the_same_evidence) {
  Bench bench;
  bench.declare(bench.source(), {kErrors});
  bench.errors(bench.source(), 0);
  bench.clock().advance_seconds(10);
  bench.errors(bench.source(), 0);
  LQF_CHECK(bench.assessed(kErrors).state == QualityState::Healthy);
  bench.publish(kErrors, [](MetricRule& rule) { rule.max_continuity_gap_nanos = 5 * kSecond; });
  const LinkQualityReport report = bench.report();
  LQF_CHECK_EQ(report.policy.generation.value(), u64{2});
  LQF_CHECK(report.metrics.size() == 1U && report.metrics[0].state == QualityState::Incomplete);
  LQF_CHECK(has_reason(report.metrics[0].reasons, ReasonCode::ContinuityGapExceeded));
}

LQF_TEST(contract, new_generation_applies_its_wrap_rule_to_the_same_evidence) {
  Bench bench;
  bench.declare(bench.source(), {kErrors});
  bench.errors(bench.source(), std::numeric_limits<u64>::max());
  bench.clock().advance_seconds(1);
  bench.errors(bench.source(), 4);
  LQF_CHECK(bench.assessed(kErrors).state == QualityState::Incomplete);
  bench.publish(kErrors, [](MetricRule& rule) { rule.wrap_inference = true; });
  const MetricAssessment assessment = bench.assessed(kErrors);
  LQF_CHECK(assessment.rate_per_second.has_value() && *assessment.rate_per_second == 5.0);
  // A delta that was inferred says so wherever its rate is used.
  LQF_CHECK(has_reason(assessment.reasons, ReasonCode::CounterWrapInferred));
}

LQF_TEST(contract, inferred_wrap_is_named_in_the_report) {
  Bench bench;
  bench.declare(bench.source(), {kErrors});
  bench.publish(kErrors, [](MetricRule& rule) { rule.wrap_inference = true; });
  bench.errors(bench.source(), std::numeric_limits<u64>::max());
  bench.clock().advance_seconds(1);
  bench.errors(bench.source(), 4);
  const LinkQualityReport report = bench.report();
  LQF_CHECK(report.metrics.size() == 1U && report.metrics[0].state == QualityState::Degraded);
  LQF_CHECK(has_reason(report.metrics[0].reasons, ReasonCode::CounterWrapInferred));
  LQF_CHECK(has_reason(report.reasons, ReasonCode::CounterWrapInferred));
}

LQF_TEST(contract, incomplete_rate_names_the_reason_that_applies) {
  Bench close;
  close.declare(close.source(), {kErrors});
  close.errors(close.source(), 0);
  close.clock().advance_nanos(1000);
  close.errors(close.source(), 1);
  const MetricAssessment too_short = close.assessed(kErrors);
  LQF_CHECK(too_short.state == QualityState::Incomplete);
  LQF_CHECK(has_reason(too_short.reasons, ReasonCode::RateIntervalTooShort));
  LQF_CHECK(!has_reason(too_short.reasons, ReasonCode::CounterBaselineOnly));

  Bench wide;
  wide.declare(wide.source(), {kErrors});
  wide.errors(wide.source(), 0);
  wide.clock().advance_seconds(100);
  wide.errors(wide.source(), 1);
  const MetricAssessment gap = wide.assessed(kErrors);
  LQF_CHECK(gap.state == QualityState::Incomplete);
  LQF_CHECK(has_reason(gap.reasons, ReasonCode::ContinuityGapExceeded));
  LQF_CHECK(!has_reason(gap.reasons, ReasonCode::CounterBaselineOnly));
}

LQF_TEST(contract, as_of_question_stands_at_the_newest_sequence_of_that_instant) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel});
  const auto send = [&bench](double value, u64 sequence) {
    LQF_CHECK_STATUS_OK(bench.fabric().ingest(
        make_gauge(bench.link(), bench.source(), kRxLevel, value, sequence,
                   bench.clock().now().wall_nanos, Unit::DecibelMilliwatt)));
    bench.clock().advance_seconds(1);
  };
  send(-3.0, 1);
  send(-13.0, 3);
  send(-3.0, 2);  // arrives late and never becomes the current reading
  const i64 instant = bench.clock().now().steady_nanos;
  LQF_CHECK(bench.report().overall == QualityState::Degraded);
  bench.clock().advance_seconds(1);
  send(-3.0, 4);
  WindowQuery question;
  question.link = bench.link();
  question.assess_as_of = true;
  question.as_of_steady_nanos = instant;
  Outcome<WindowResult> answer = bench.fabric().window(question);
  LQF_CHECK_STATUS_OK(answer);
  const std::optional<LinkQualityReport> then = answer.value().as_of_report;
  LQF_CHECK(then.has_value() && then->overall == QualityState::Degraded);
}

// ------------------------------------------------------ evidence and sources

LQF_TEST(contract, evidence_that_decided_the_state_is_marked_as_used) {
  Bench bench;
  const SourceIdentity second = source_named("src-b");
  bench.declare(bench.source(), {kRxLevel});
  bench.declare(second, {kRxLevel});
  bench.level(bench.source(), -3.0, std::nullopt, 1);
  bench.level(second, -13.0, std::nullopt, 5);
  const MetricAssessment assessment = bench.assessed(kRxLevel);
  LQF_CHECK_EQ(assessment.evidence.size(), std::size_t{2});
  for (const EvidenceRef& reference : assessment.evidence) {
    LQF_CHECK_EQ(reference.used, reference.source == second);
  }
  LQF_CHECK(render_assessment(assessment, 0).find("used=true") != std::string::npos);
}

LQF_TEST(contract, claimants_of_a_conflict_survive_a_long_evidence_list) {
  Bench bench;
  std::vector<SourceIdentity> sources;
  for (int index = 0; index < 10; ++index) {
    sources.push_back(source_named("src-" + std::to_string(index)));
    bench.declare(sources.back(), {kRxLevel});
  }
  for (std::size_t index = 0; index < 8; ++index) {
    bench.level(sources[index], -3.0);
  }
  bench.clock().advance_seconds(30);
  bench.level(sources[8], -3.0);
  bench.level(sources[9], -20.0);
  const LinkQualityReport report = bench.report();
  LQF_CHECK(report.metrics.size() == 1U && report.metrics[0].state == QualityState::Conflicting);
  std::size_t claimants = 0;
  for (const EvidenceRef& reference : report.metrics[0].evidence) {
    if (reference.source == sources[8] || reference.source == sources[9]) {
      claimants += 1;
    }
  }
  LQF_CHECK_EQ(claimants, std::size_t{2});
  LQF_CHECK_EQ(report.evidence_considered, u64{10});
  LQF_CHECK(report.truncated);
  const InspectionReport inspection = bench.inspection();
  LQF_CHECK_EQ(inspection.conflicts.size(), std::size_t{1});
  LQF_CHECK_EQ(inspection.conflicts[0].claimants.size(), std::size_t{2});
  LQF_CHECK(inspection.conflicts[0].claimants[0].source == sources[8]);
}

LQF_TEST(contract, restarted_source_neither_contradicts_nor_confirms_itself) {
  Bench bench;
  const SourceIdentity before = source_named("src-r", 1);
  const SourceIdentity after = source_named("src-r", 2);
  bench.declare(before, {kRxLevel});
  bench.declare(after, {kRxLevel});
  bench.level(before, -3.0);
  bench.clock().advance_seconds(1);
  bench.level(after, -13.0);
  const MetricAssessment assessment = bench.assessed(kRxLevel);
  LQF_CHECK(assessment.state == QualityState::Degraded);
  LQF_CHECK(assessment.confidence == ConfidenceLevel::Medium);
  LQF_CHECK(has_reason(assessment.reasons, ReasonCode::FencedIncarnation));

  Bench agreeing;
  agreeing.declare(before, {kRxLevel});
  agreeing.declare(after, {kRxLevel});
  agreeing.level(before, -3.0);
  agreeing.level(after, -3.0);
  LQF_CHECK(agreeing.assessed(kRxLevel).confidence == ConfidenceLevel::Medium);
}

LQF_TEST(contract, confidence_measures_the_margin_of_the_reading_that_decided) {
  Bench bench;
  const SourceIdentity patient = source_named("src-a-patient");
  const SourceIdentity brief = source_named("src-b-brief");
  bench.declare(patient, {kRxLevel}, 0, 100 * kSecond);
  bench.declare(brief, {kRxLevel}, 0, 2 * kSecond);
  bench.level(brief, -3.0);
  bench.clock().advance_millis(1500);
  // 1.5 of its 2 seconds are gone; the window of the other source is no margin.
  const MetricAssessment assessment = bench.assessed(kRxLevel);
  LQF_CHECK(assessment.state == QualityState::Healthy);
  LQF_CHECK(assessment.confidence == ConfidenceLevel::Low);

  Bench ranked;
  const SourceIdentity ignored = source_named("src-low");
  ranked.declare(ranked.source(), {kRxLevel});
  ranked.declare(ignored, {kRxLevel});
  ranked.level(ranked.source(), -3.0, std::nullopt, 9);
  ranked.clock().advance_seconds(14);
  ranked.level(ignored, -3.0, std::nullopt, 1);
  LQF_CHECK(ranked.assessed(kRxLevel).confidence == ConfidenceLevel::Low);
}

LQF_TEST(contract, gauge_expires_with_the_window_it_declares_itself) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel});
  Observation observation =
      make_gauge(bench.link(), bench.source(), kRxLevel, -3.0, 1, bench.clock().now().wall_nanos,
                 Unit::DecibelMilliwatt);
  observation.reading = GaugeReading{-3.0, 2 * kSecond};
  LQF_CHECK_STATUS_OK(bench.fabric().ingest(observation));
  LQF_CHECK(bench.assessed(kRxLevel).state == QualityState::Healthy);
  bench.clock().advance_seconds(3);
  LQF_CHECK(bench.assessed(kRxLevel).state == QualityState::Stale);
}

LQF_TEST(contract, longer_window_of_a_reading_never_outlives_the_policy) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel});
  Observation observation =
      make_gauge(bench.link(), bench.source(), kRxLevel, -3.0, 1, bench.clock().now().wall_nanos,
                 Unit::DecibelMilliwatt);
  observation.reading = GaugeReading{-3.0, 3600 * kSecond};
  LQF_CHECK_STATUS_OK(bench.fabric().ingest(observation));
  bench.clock().advance_seconds(16);
  LQF_CHECK(bench.assessed(kRxLevel).state == QualityState::Stale);
}

LQF_TEST(contract, reading_of_a_declared_generator_is_never_reported_as_real) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel}, 0, 0, EvidenceClass::Synthetic);
  bench.level(bench.source(), -3.0);
  const MetricAssessment assessment = bench.assessed(kRxLevel);
  LQF_CHECK_EQ(assessment.evidence.size(), std::size_t{1});
  LQF_CHECK(assessment.evidence[0].evidence_class == EvidenceClass::Synthetic);
}

LQF_TEST(contract, recovered_evidence_is_present_and_listed_as_stale) {
  TempDir directory("quality");
  const std::string journal = directory.file("state.lqf");
  LinkIdentity link;
  {
    Outcome<std::shared_ptr<Fixture>> first = Fixture::create("link-a", "src-a", true, journal);
    LQF_CHECK_STATUS_OK(first);
    const Fixture& self = *first.value();
    link = self.link;
    LQF_CHECK_STATUS_OK(
        self.fabric->declare_capability(make_capability(self.link, self.source, {kRxLevel})));
    LQF_CHECK_STATUS_OK(self.fabric->ingest(make_gauge(self.link, self.source, kRxLevel, -3.0, 1,
                                                       self.clock->now().wall_nanos,
                                                       Unit::DecibelMilliwatt)));
    LQF_CHECK_STATUS_OK(self.fabric->close());
  }
  Outcome<std::shared_ptr<Fixture>> second = Fixture::create("link-a", "src-a", true, journal);
  LQF_CHECK_STATUS_OK(second);
  QualityQuery query;
  query.link = link;
  Outcome<LinkQualityReport> report = second.value()->fabric->query(query);
  LQF_CHECK_STATUS_OK(report);
  LQF_CHECK(report.value().overall == QualityState::Stale);
  LQF_CHECK(report.value().evidence_present);
  Outcome<InspectionReport> inspection = second.value()->fabric->inspect(InspectionFilter{});
  LQF_CHECK_STATUS_OK(inspection);
  LQF_CHECK_EQ(inspection.value().stale.size(), std::size_t{1});
  LQF_CHECK(inspection.value().stale[0].origin == EvidenceOrigin::Recovered);
  LQF_CHECK(inspection.value().stale[0].reason == ReasonCode::RecoveredEvidenceOnly);
}

LQF_TEST(contract, inspection_reports_the_age_of_the_newest_evidence) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel});
  bench.level(bench.source(), -3.0);
  bench.clock().advance_seconds(4);
  const InspectionReport fresh = bench.inspection();
  LQF_CHECK_EQ(fresh.freshness.size(), std::size_t{1});
  LQF_CHECK_EQ(fresh.freshness[0].newest_age_nanos, 4 * kSecond);
  bench.clock().advance_seconds(20);
  const InspectionReport expired = bench.inspection();
  LQF_CHECK_EQ(expired.freshness[0].newest_age_nanos, 24 * kSecond);
  LQF_CHECK_EQ(expired.freshness[0].stale_sources, std::uint32_t{1});
}

// ------------------------------------------------------------ bounded lists

LQF_TEST(contract, roll_up_covers_the_metrics_a_short_list_leaves_out) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel, kSnr});
  bench.level(bench.source(), -3.0);
  LQF_CHECK_STATUS_OK(bench.fabric().ingest(
      make_gauge(bench.link(), bench.source(), kSnr, 1.0, 1, bench.clock().now().wall_nanos,
                 Unit::Decibel)));
  QualityQuery query;
  query.max_metrics = 1;
  const LinkQualityReport report = bench.report(query);
  LQF_CHECK_EQ(report.metrics.size(), std::size_t{1});
  LQF_CHECK(report.truncated);
  LQF_CHECK(report.overall == QualityState::Severe);
}

LQF_TEST(contract, repeated_metrics_never_crowd_another_one_out) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel, kSnr});
  bench.level(bench.source(), -3.0);
  QualityQuery query;
  query.metrics = {kRxLevel, kRxLevel, kSnr};
  query.max_metrics = 2;
  const LinkQualityReport report = bench.report(query);
  LQF_CHECK_EQ(report.metrics.size(), std::size_t{2});
  LQF_CHECK(!report.truncated);
}

LQF_TEST(contract, evidence_is_left_out_when_the_caller_declines_it) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel});
  bench.level(bench.source(), -3.0);
  QualityQuery query;
  query.include_evidence = false;
  const LinkQualityReport report = bench.report(query);
  LQF_CHECK(report.metrics.size() == 1U && report.metrics[0].evidence.empty());
  LQF_CHECK_EQ(report.evidence_considered, u64{1});
  LQF_CHECK(report.overall == QualityState::Healthy);
}

// ------------------------------------------------------------------- lanes

LQF_TEST(contract, lane_without_fresh_evidence_is_a_missing_lane) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel}, 2);
  bench.level(bench.source(), -3.0, lane(1));
  bench.clock().advance_seconds(16);
  bench.level(bench.source(), -3.0, lane(0));
  const MetricAssessment assessment = bench.assessed(kRxLevel);
  LQF_CHECK(assessment.state == QualityState::Stale);
  LQF_CHECK_EQ(assessment.missing_lanes.size(), std::size_t{1});
  LQF_CHECK_EQ(assessment.missing_lanes[0].value(), u32{1});
  LQF_CHECK(has_reason(assessment.reasons, ReasonCode::MissingLanes));
}

LQF_TEST(contract, incomplete_lanes_have_low_confidence) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel}, 2);
  bench.level(bench.source(), -3.0, lane(0));
  const MetricAssessment assessment = bench.assessed(kRxLevel);
  LQF_CHECK(assessment.state == QualityState::Incomplete);
  LQF_CHECK(assessment.confidence == ConfidenceLevel::Low);
}

LQF_TEST(contract, lanes_that_were_never_measured_are_unknown) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel}, 4);
  const MetricAssessment assessment = bench.assessed(kRxLevel);
  LQF_CHECK(assessment.state == QualityState::Unknown);
  LQF_CHECK(assessment.confidence == ConfidenceLevel::None);
  LQF_CHECK_EQ(assessment.missing_lanes.size(), std::size_t{4});
}

LQF_TEST(contract, measured_lane_without_a_rule_is_not_missing) {
  Bench bench;
  const MetricId level(MetricFamily::SignalPower, "tx.level");
  bench.declare(bench.source(), {level}, 1);
  LQF_CHECK_STATUS_OK(bench.fabric().ingest(
      make_gauge(bench.link(), bench.source(), level, -3.0, 1, bench.clock().now().wall_nanos,
                 Unit::DecibelMilliwatt, lane(0))));
  const MetricAssessment assessment = bench.assessed(level);
  LQF_CHECK(assessment.state == QualityState::Unknown);
  LQF_CHECK(assessment.missing_lanes.empty());
  LQF_CHECK(has_reason(assessment.reasons, ReasonCode::NoRuleForMetric));
}

LQF_TEST(contract, source_with_many_lanes_is_counted_once) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel}, 4);
  for (u32 index = 0; index < 4; ++index) {
    bench.level(bench.source(), -3.0, lane(index));
  }
  const MetricAssessment assessment = bench.assessed(kRxLevel);
  LQF_CHECK(assessment.state == QualityState::Healthy);
  LQF_CHECK_EQ(assessment.sources_with_evidence, std::uint32_t{1});
  LQF_CHECK_EQ(assessment.sources_fresh, std::uint32_t{1});
  const InspectionReport inspection = bench.inspection();
  LQF_CHECK_EQ(inspection.freshness[0].fresh_sources, std::uint32_t{1});
}

LQF_TEST(contract, link_wide_reading_counts_next_to_lane_readings) {
  Bench bench;
  const SourceIdentity whole = source_named("src-whole");
  bench.declare(bench.source(), {kRxLevel}, 1);
  bench.declare(whole, {kRxLevel});
  bench.level(bench.source(), -3.0, lane(0));
  bench.level(whole, -20.0);
  const MetricAssessment assessment = bench.assessed(kRxLevel);
  LQF_CHECK(assessment.state == QualityState::Severe);
  LQF_CHECK_EQ(assessment.sources_with_evidence, std::uint32_t{2});
}

LQF_TEST(contract, evidence_of_the_worst_lane_is_never_cut) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel}, 12);
  for (u32 index = 0; index < 12; ++index) {
    bench.level(bench.source(), index == 11 ? -20.0 : -3.0, lane(index));
  }
  const LinkQualityReport report = bench.report();
  LQF_CHECK(report.overall == QualityState::Severe);
  LQF_CHECK(report.truncated);
  bool shown = false;
  for (const EvidenceRef& reference : report.metrics[0].evidence) {
    shown = shown || reference.lane == lane(11);
  }
  LQF_CHECK(shown);
}

LQF_TEST(contract, conflict_in_a_lane_is_inspected_with_its_claimants_and_spread) {
  Bench bench;
  const SourceIdentity second = source_named("src-b");
  bench.declare(bench.source(), {kRxLevel}, 2);
  bench.declare(second, {kRxLevel}, 2);
  bench.level(bench.source(), -3.0, lane(0));
  bench.level(second, -3.0, lane(0));
  bench.level(bench.source(), -3.0, lane(1));
  bench.level(second, -8.0, lane(1));
  const InspectionReport inspection = bench.inspection();
  LQF_CHECK_EQ(inspection.conflicts.size(), std::size_t{1});
  LQF_CHECK_EQ(inspection.conflicts[0].spread, 5.0);
  LQF_CHECK(inspection.conflicts[0].lane == lane(1));
  LQF_CHECK_EQ(inspection.conflicts[0].claimants.size(), std::size_t{2});
}

LQF_TEST(contract, lane_nobody_declares_is_named_as_such) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel}, 2);
  bench.declare(source_named("src-t"), {kTemperature});
  QualityQuery query;
  query.metrics = {kRxLevel, kTemperature};
  query.lane = lane(7);
  const LinkQualityReport report = bench.report(query);
  LQF_CHECK_EQ(report.metrics.size(), std::size_t{2});
  LQF_CHECK(has_reason(report.metrics[0].reasons, ReasonCode::LaneOutOfRange));
  LQF_CHECK(has_reason(report.metrics[1].reasons, ReasonCode::LaneNotDeclared));
}

// ---------------------------------------------------------------- roll-up

LQF_TEST(contract, classified_link_keeps_a_confidence) {
  Bench bench;
  bench.declare(bench.source(), {kRxLevel, kTemperature});
  bench.level(bench.source(), -20.0);
  const LinkQualityReport report = bench.report();
  LQF_CHECK(report.overall == QualityState::Severe);
  LQF_CHECK(report.confidence == ConfidenceLevel::Low);
}

LQF_TEST(contract, bands_are_total_and_half_open) {
  const PolicyDocument document = default_policy_document();
  const MetricRule* rule = document.find_rule(MetricId(MetricFamily::SignalRatio, "margin"));
  LQF_CHECK(rule != nullptr);
  const double limit = std::numeric_limits<double>::max();
  LQF_CHECK(rule != nullptr && rule->classify(-0.0) == rule->classify(0.0));
  LQF_CHECK(rule != nullptr && rule->classify(0.0)->state == QualityState::Degraded);
  LQF_CHECK(rule != nullptr && rule->classify(4.0)->state == QualityState::Healthy);
  LQF_CHECK(rule != nullptr && rule->classify(-limit)->state == QualityState::Severe);
  LQF_CHECK(rule != nullptr && rule->classify(limit)->state == QualityState::Healthy);
  LQF_CHECK(rule != nullptr &&
            rule->classify(std::numeric_limits<double>::quiet_NaN()) == nullptr);
}

LQF_TEST(contract, every_name_reads_back_as_its_value) {
  for (u16 raw = 0; raw < static_cast<u16>(ReasonCode::Count); ++raw) {
    ReasonCode code = ReasonCode::Count;
    LQF_CHECK_STATUS_OK(parse_reason_code(to_string(static_cast<ReasonCode>(raw)), code));
    LQF_CHECK(code == static_cast<ReasonCode>(raw));
  }
  for (u8 raw = 0; raw < kQualityStateCount; ++raw) {
    QualityState state = QualityState::Unknown;
    LQF_CHECK_STATUS_OK(parse_quality_state(to_string(static_cast<QualityState>(raw)), state));
    LQF_CHECK(state == static_cast<QualityState>(raw));
  }
  for (u8 raw = 0; raw <= static_cast<u8>(Unit::MilliDegreeCelsius); ++raw) {
    Unit unit = Unit::None;
    LQF_CHECK_STATUS_OK(parse_unit(to_string(static_cast<Unit>(raw)), unit));
    LQF_CHECK(unit == static_cast<Unit>(raw));
  }
  for (u8 raw = 0; raw < static_cast<u8>(MetricFamily::Count); ++raw) {
    MetricFamily family = MetricFamily::Count;
    LQF_CHECK_STATUS_OK(parse_metric_family(to_string(static_cast<MetricFamily>(raw)), family));
    LQF_CHECK(family == static_cast<MetricFamily>(raw));
  }
  for (u8 raw = 0; raw < static_cast<u8>(TransportKind::Count); ++raw) {
    TransportKind kind = TransportKind::Count;
    LQF_CHECK_STATUS_OK(parse_transport_kind(to_string(static_cast<TransportKind>(raw)), kind));
    LQF_CHECK(kind == static_cast<TransportKind>(raw));
  }
}
