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

#include "lqf/classify/classifier.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "lqf/core/text.hpp"

namespace lqf {
namespace {

// One reading that may decide the state.
struct Candidate {
  double value{0.0};             // what the rule classifies
  std::optional<double> rate{};  // the rate of a counter, whatever the basis
  AuthorityRank authority{};
  SourceIdentity source{};
  SequenceNumber sequence{};
  i64 age_nanos{0};
  i64 validity_nanos{0};
  std::size_t evidence_index{0};
};

// Sources behind a count, each listed once.
using SourceList = std::vector<SourceIdentity>;

void add_source(SourceList& sources, const SourceIdentity& source) {
  if (std::find(sources.begin(), sources.end(), source) == sources.end()) {
    sources.push_back(source);
  }
}

void add_sources(SourceList& sources, const SourceList& others) {
  for (const SourceIdentity& source : others) {
    add_source(sources, source);
  }
}

struct LaneContext {
  bool has_fresh_reading{false};
  bool recovered_only{true};
  ReasonList reasons{};
  std::vector<Candidate> candidates{};
  std::vector<EvidenceRef> evidence{};
  std::optional<double> interval_rate{};
  SourceList with_evidence{};
  SourceList fresh{};
};

// An assessment before its evidence list is cut to the size the caller asked
// for, with the sources behind the counts so that a roll-up counts each once.
struct DetailedAssessment {
  MetricAssessment summary{};
  SourceList with_evidence{};
  SourceList fresh{};
  SourceList conflicting{};
  LaneDimension deciding_lane{};
  std::vector<MetricAssessment> conflicts{};  // one per dimension that conflicts
};

// Evidence received after the instant being evaluated cannot be evidence for
// that instant. This is what makes an as-of query a real historical question
// rather than a relabelled current query.
bool received_after(const EvidenceRecord& record, const ClockReading& now, FabricEpoch epoch) {
  if (record.origin != EvidenceOrigin::Live || record.received.epoch != epoch) {
    return false;
  }
  return record.received.steady_nanos > now.steady_nanos;
}

// The reading a stream stood at, and the one before it. Both follow the order
// in which the store advances a stream: a late reading with an older sequence
// is kept as history and never becomes the current one.
struct StreamPosition {
  const EvidenceRecord* newest{nullptr};
  const EvidenceRecord* previous{nullptr};
  bool live{false};      // the stream still stands at this reading
  bool previous_is_certain{false};
};

StreamPosition position_at(const StreamState& stream, const ClockReading& now, FabricEpoch epoch) {
  StreamPosition position;
  position.live =
      stream.latest_fed.has_value() && !received_after(*stream.latest_fed, now, epoch);
  if (position.live && !is_counter(stream.latest_fed->observation.reading)) {
    position.newest = &*stream.latest_fed;  // a gauge stands for itself
    return position;
  }
  std::size_t previous_index = 0;
  std::size_t newest_index = 0;
  std::size_t index = 0;
  for (const EvidenceRecord& entry : stream.recent) {
    if (!received_after(entry, now, epoch) &&
        (position.newest == nullptr ||
         entry.observation.sequence > position.newest->observation.sequence)) {
      position.previous = position.newest;
      previous_index = newest_index;
      position.newest = &entry;
      newest_index = index;
    }
    ++index;
  }
  // The oldest retained record may itself have been a late one whose
  // predecessor is gone, so it only counts while nothing was evicted.
  position.previous_is_certain =
      position.previous != nullptr && (previous_index > 0 || stream.stats.evicted == 0);
  if (position.live) {
    if (position.newest == nullptr ||
        position.newest->observation.sequence != stream.latest_fed->observation.sequence) {
      position.previous = nullptr;
      position.previous_is_certain = false;
    }
    position.newest = &*stream.latest_fed;
  }
  return position;
}

CounterObservation counter_observation_of(const EvidenceRecord& record) {
  CounterObservation observation;
  const auto* counter = as_counter(record.observation.reading);
  if (counter != nullptr) {
    observation.value = counter->value;
    observation.width = counter->width;
    observation.reset_declared = counter->reset_declared;
  }
  observation.observed_nanos = record.observation.observed_at.unix_nanos;
  observation.received_steady_nanos = record.received.steady_nanos;
  observation.sequence = record.observation.sequence;
  observation.incarnation = record.observation.source.incarnation;
  observation.link_generation = record.observation.link.generation;
  return observation;
}

struct CounterState {
  std::optional<CounterDelta> delta{};
  bool rate_admissible{false};
  ReasonCode reason{ReasonCode::None};
};

// The last step of a counter under the policy generation the report names. It
// is recomputed from the two retained readings, because the stream carries the
// step as it was judged under the generation that was current at ingest.
CounterState counter_state_at(const StreamState& stream, const StreamPosition& position,
                              const CounterContinuityConfig& config) {
  CounterState state;
  const bool recompute =
      position.previous != nullptr && is_counter(position.previous->observation.reading) &&
      (position.previous_is_certain || !position.live);
  if (recompute || !position.live) {
    CounterContinuity continuity;
    if (recompute) {
      (void)continuity.observe(counter_observation_of(*position.previous), config);
    }
    const CounterStep step = continuity.observe(counter_observation_of(*position.newest), config);
    state.delta = step.delta;
    state.rate_admissible = continuity.rate_admissible();
    state.reason = step.reason;
    return state;
  }
  state.delta = stream.last_delta;
  state.rate_admissible = stream.rate_admissible;
  state.reason = stream.last_counter_reason;
  if (state.delta.has_value()) {
    state.delta->spans_gap =
        state.delta->elapsed_nanos <= 0 || state.delta->elapsed_nanos > config.max_gap_nanos;
    state.rate_admissible = !state.delta->spans_gap;
  }
  return state;
}

i64 validity_for(const PolicyGenerationRecord& policy, const MetricRule* rule, MetricFamily family,
                 const DeclaredSource* declaration) {
  if (rule != nullptr && rule->validity_nanos > 0) {
    return rule->validity_nanos;
  }
  if (declaration != nullptr && declaration->validity_nanos > 0) {
    return declaration->validity_nanos;
  }
  return policy.document.freshness.validity_for(family);
}

// One stream that has a reading at the evaluated instant.
struct StreamEvidence {
  const StreamState* stream{nullptr};
  const DeclaredSource* declaration{nullptr};
  StreamPosition position{};
};

void collect_lane(const ClassifierContext& context, const PolicyGenerationRecord& policy,
                  const LinkIdentity& link, const MetricId& metric, const LaneDimension& lane,
                  const std::vector<DeclaredSource>& declared, LaneContext& lane_context) {
  const MetricRule* rule = policy.document.find_rule(metric);
  const bool delta_basis = rule != nullptr && rule->basis == MetricBasis::CounterDelta;

  std::vector<StreamEvidence> present;
  for (const StreamState* stream : context.store->streams_for(link, metric)) {
    if (!(stream->key.lane == lane)) {
      continue;
    }
    StreamEvidence entry;
    entry.stream = stream;
    for (const DeclaredSource& source : declared) {
      if (source.source == stream->key.source) {
        entry.declaration = &source;
        break;
      }
    }
    if (entry.declaration == nullptr) {
      continue;  // evidence from a source that withdrew its declaration
    }
    entry.position = position_at(*stream, context.now, context.epoch);
    if (entry.position.newest == nullptr) {
      continue;
    }
    present.push_back(entry);
  }

  for (std::size_t index = 0; index < present.size(); ++index) {
    const StreamEvidence& entry = present[index];
    const EvidenceRecord& record = *entry.position.newest;
    const SourceIdentity& source = record.observation.source;
    // A restarted source is one source, not two: what its earlier incarnation
    // said is history as soon as the new one has spoken. The store lists the
    // streams of one lane by source, the incarnations of one source in order.
    const bool superseded = index + 1 < present.size() &&
                            present[index + 1].stream->key.source.id == source.id;
    const auto* gauge = as_gauge(record.observation.reading);
    const auto* counter = as_counter(record.observation.reading);

    i64 validity = validity_for(policy, rule, metric.family, entry.declaration);
    if (gauge != nullptr && gauge->validity_nanos > 0) {
      validity = std::min(validity, gauge->validity_nanos);
    }
    i64 age = 0;
    const bool fresh = record_is_fresh(record, validity, context.now, context.epoch, age);

    EvidenceRef reference;
    reference.source = source;
    reference.sequence = record.observation.sequence;
    reference.lane = record.observation.lane;
    reference.metric = record.observation.metric;
    reference.observed_at = record.observation.observed_at;
    reference.received = record.received;
    reference.origin = record.origin;
    // A source that declared itself a generator stays one, also when a single
    // reading leaves the class at its default.
    reference.evidence_class =
        record.observation.provenance.evidence_class == EvidenceClass::Real
            ? entry.declaration->evidence_class
            : record.observation.provenance.evidence_class;
    reference.authority = record.observation.authority;
    reference.unit = record.observation.unit;
    reference.fresh = fresh;
    reference.age_nanos = age;
    reference.rendered = render_reading(record.observation.reading, record.observation.unit);
    reference.provenance = record.observation.provenance.origin.empty()
                               ? record.observation.provenance.producer
                               : record.observation.provenance.origin;
    if (gauge != nullptr) {
      reference.value = gauge->value;
    }
    if (counter != nullptr) {
      reference.counter_reading = counter->value;
    }
    if (superseded) {
      add_reason(lane_context.reasons, ReasonCode::FencedIncarnation);
      lane_context.evidence.push_back(std::move(reference));
      continue;
    }

    add_source(lane_context.with_evidence, source);
    if (record.origin == EvidenceOrigin::Live) {
      lane_context.recovered_only = false;
    }
    if (fresh) {
      // The reading itself is fresh evidence even when no rate can be derived
      // from it: that distinction is what separates INCOMPLETE from STALE.
      add_source(lane_context.fresh, source);
      lane_context.has_fresh_reading = true;
    }

    Candidate candidate;
    candidate.authority = record.observation.authority;
    candidate.source = source;
    candidate.sequence = record.observation.sequence;
    candidate.age_nanos = age;
    candidate.validity_nanos = validity;
    candidate.evidence_index = lane_context.evidence.size();
    bool usable = false;

    if (gauge != nullptr) {
      candidate.value = gauge->value;
      usable = fresh;
    } else if (counter != nullptr) {
      CounterContinuityConfig config = counter_config_for(policy.document, metric);
      config.declared_width = entry.declaration->counter_width;
      const CounterState state = counter_state_at(*entry.stream, entry.position, config);
      if (state.delta.has_value()) {
        const CounterDelta& delta = *state.delta;
        reference.delta = delta;
        if (delta.from_wrap) {
          add_reason(lane_context.reasons, ReasonCode::CounterWrapInferred);
        }
        candidate.rate = delta.rate_per_second(policy.document.freshness.min_rate_interval_nanos);
        const bool measurable = delta_basis ? delta.elapsed_nanos > 0 : candidate.rate.has_value();
        if (measurable && state.rate_admissible && fresh && delta.elapsed_nanos <= validity) {
          candidate.value = delta_basis ? static_cast<double>(delta.delta) : *candidate.rate;
          reference.value = candidate.value;
          usable = true;
        } else {
          if (candidate.rate.has_value()) {
            lane_context.interval_rate = candidate.rate;
          }
          if (!measurable) {
            add_reason(lane_context.reasons, ReasonCode::RateIntervalTooShort);
          } else if (!state.rate_admissible) {
            add_reason(lane_context.reasons, ReasonCode::ContinuityGapExceeded);
          } else if (fresh) {
            add_reason(lane_context.reasons, ReasonCode::PartiallyFreshEvidence);
          }
        }
      } else {
        add_reason(lane_context.reasons, state.reason);
      }
    }
    if (usable) {
      lane_context.candidates.push_back(candidate);
    }
    lane_context.evidence.push_back(std::move(reference));
  }
}

// Confidence in a state that was rolled up from several parts: never more than
// its weakest part, `none` only for a state that asserts nothing.
ConfidenceLevel settled_confidence(QualityState state, ConfidenceLevel weakest) {
  switch (state) {
    case QualityState::Unknown:
    case QualityState::Unsupported:
      return ConfidenceLevel::None;
    case QualityState::Stale:
    case QualityState::Incomplete:
    case QualityState::Conflicting:
      return ConfidenceLevel::Low;
    default:
      break;
  }
  return std::max(weakest, ConfidenceLevel::Low);
}

// Confidence in a classified state: agreement of distinct sources first, then
// the margin of the freshest reading that decided it.
ConfidenceLevel confidence_for(const std::vector<Candidate>& winners) {
  const Candidate* freshest = &winners.front();
  for (const Candidate& candidate : winners) {
    if (!(candidate.source.id == winners.front().source.id)) {
      return ConfidenceLevel::High;
    }
    if (candidate.age_nanos < freshest->age_nanos) {
      freshest = &candidate;
    }
  }
  return freshest->age_nanos <= freshest->validity_nanos / 2 ? ConfidenceLevel::Medium
                                                             : ConfidenceLevel::Low;
}

DetailedAssessment assess_lane(const ClassifierContext& context,
                               const PolicyGenerationRecord& policy, const LinkIdentity& link,
                               const MetricId& metric, const LaneDimension& lane,
                               const MetricCapabilityView& view) {
  DetailedAssessment detail;
  detail.deciding_lane = lane;
  MetricAssessment& assessment = detail.summary;
  assessment.metric = metric;
  assessment.lane = lane;
  assessment.capability_declared = view.supported();
  SourceList declared;
  for (const DeclaredSource& source : view.declared_by) {
    add_source(declared, source.source);
  }
  assessment.sources_declared = static_cast<std::uint32_t>(declared.size());

  if (!view.supported()) {
    assessment.state = QualityState::Unsupported;
    assessment.confidence = ConfidenceLevel::None;
    add_reason(assessment.reasons, view.explicitly_unsupported() ? ReasonCode::DeclaredUnsupported
                                                                 : ReasonCode::MetricNotDeclared);
    return detail;
  }

  LaneContext lane_context;
  collect_lane(context, policy, link, metric, lane, view.declared_by, lane_context);
  assessment.sources_with_evidence =
      static_cast<std::uint32_t>(lane_context.with_evidence.size());
  assessment.sources_fresh = static_cast<std::uint32_t>(lane_context.fresh.size());
  assessment.evidence = std::move(lane_context.evidence);
  assessment.reasons = std::move(lane_context.reasons);
  assessment.interval_rate_per_second = lane_context.interval_rate;
  detail.with_evidence = std::move(lane_context.with_evidence);
  detail.fresh = std::move(lane_context.fresh);

  if (detail.with_evidence.empty()) {
    assessment.state = QualityState::Unknown;
    assessment.confidence = ConfidenceLevel::None;
    add_reason(assessment.reasons, ReasonCode::NoEvidence);
    return detail;
  }

  if (lane_context.candidates.empty()) {
    assessment.confidence = ConfidenceLevel::Low;
    if (!lane_context.has_fresh_reading) {
      assessment.state = QualityState::Stale;
      add_reason(assessment.reasons, lane_context.recovered_only
                                         ? ReasonCode::RecoveredEvidenceOnly
                                         : ReasonCode::EvidenceExpired);
      return detail;
    }
    // Every counter that could not support a rate has named its reason.
    assessment.state = QualityState::Incomplete;
    return detail;
  }

  // Strictly greater authority wins outright; equal authority must agree.
  AuthorityRank best{};
  for (const Candidate& candidate : lane_context.candidates) {
    best = std::max(best, candidate.authority);
  }
  std::vector<Candidate> winners;
  for (const Candidate& candidate : lane_context.candidates) {
    if (candidate.authority == best) {
      winners.push_back(candidate);
      assessment.evidence[candidate.evidence_index].used = true;
    } else {
      add_reason(assessment.reasons, ReasonCode::LowerAuthorityIgnored);
    }
  }
  std::sort(winners.begin(), winners.end(), [](const Candidate& lhs, const Candidate& rhs) {
    if (!(lhs.source == rhs.source)) {
      return lhs.source < rhs.source;
    }
    return lhs.sequence < rhs.sequence;
  });

  const MetricRule* rule = policy.document.find_rule(metric);
  const double tolerance = rule != nullptr ? rule->conflict_tolerance : 0.0;
  double lowest = winners.front().value;
  double highest = winners.front().value;
  for (const Candidate& candidate : winners) {
    lowest = std::min(lowest, candidate.value);
    highest = std::max(highest, candidate.value);
  }
  double spread = highest - lowest;
  if (!std::isfinite(spread)) {
    spread = std::numeric_limits<double>::infinity();
  }
  assessment.disagreement = spread;

  if (winners.size() >= 2 && !(spread <= tolerance)) {
    assessment.state = QualityState::Conflicting;
    assessment.confidence = ConfidenceLevel::Low;
    for (const Candidate& candidate : winners) {
      add_source(detail.conflicting, candidate.source);
    }
    assessment.sources_conflicting = static_cast<std::uint32_t>(detail.conflicting.size());
    add_reason(assessment.reasons, ReasonCode::EqualAuthorityDisagreement);
    detail.conflicts.push_back(assessment);
    return detail;
  }

  if (rule == nullptr) {
    assessment.state = QualityState::Unknown;
    assessment.confidence = ConfidenceLevel::None;
    add_reason(assessment.reasons, ReasonCode::NoRuleForMetric);
    return detail;
  }

  const double value = winners.front().value;
  assessment.value = value;
  assessment.rate_per_second = winners.front().rate;
  const ThresholdBand* band = rule->classify(value);
  if (band == nullptr) {
    assessment.state = QualityState::Unknown;
    assessment.confidence = ConfidenceLevel::None;
    return detail;
  }
  assessment.state = band->state;
  assessment.rules.push_back(band->id);
  add_reason(assessment.reasons, ReasonCode::BandMatched);
  assessment.confidence = settled_confidence(assessment.state, confidence_for(winners));
  return detail;
}

DetailedAssessment aggregate_lanes(const ClassifierContext& context,
                                   const PolicyGenerationRecord& policy, const LinkIdentity& link,
                                   const MetricId& metric, const MetricCapabilityView& view,
                                   const std::vector<LaneId>& lanes) {
  std::vector<DetailedAssessment> parts;
  for (const LaneId& lane : lanes) {
    parts.push_back(assess_lane(context, policy, link, metric, LaneDimension(lane), view));
  }
  // A link-wide reading of the same metric belongs into the roll-up as well.
  DetailedAssessment whole =
      assess_lane(context, policy, link, metric, LaneDimension::aggregate_dimension(), view);
  if (parts.empty() || !whole.with_evidence.empty()) {
    parts.push_back(std::move(whole));
  }

  const SeverityTable& severity = policy.document.aggregation.severity;
  const DetailedAssessment* worst = &parts.front();
  for (const DetailedAssessment& part : parts) {
    if (severity.of(part.summary.state) > severity.of(worst->summary.state)) {
      worst = &part;
    }
  }

  DetailedAssessment detail;
  detail.deciding_lane = worst->summary.lane;
  MetricAssessment& aggregate = detail.summary;
  aggregate.metric = metric;
  aggregate.lane = LaneDimension::aggregate_dimension();
  aggregate.capability_declared = view.supported();
  aggregate.state = worst->summary.state;
  aggregate.value = worst->summary.value;
  aggregate.rate_per_second = worst->summary.rate_per_second;
  aggregate.interval_rate_per_second = worst->summary.interval_rate_per_second;
  aggregate.disagreement = worst->summary.disagreement;
  aggregate.rules = worst->summary.rules;
  aggregate.sources_declared = worst->summary.sources_declared;
  ConfidenceLevel weakest = worst->summary.confidence;
  for (const DetailedAssessment& part : parts) {
    for (const ReasonCode reason : part.summary.reasons) {
      add_reason(aggregate.reasons, reason);
    }
    add_sources(detail.with_evidence, part.with_evidence);
    add_sources(detail.fresh, part.fresh);
    add_sources(detail.conflicting, part.conflicting);
    detail.conflicts.insert(detail.conflicts.end(), part.conflicts.begin(), part.conflicts.end());
    weakest = std::min(weakest, part.summary.confidence);
    if (!part.summary.lane.is_aggregate() && part.fresh.empty()) {
      aggregate.missing_lanes.push_back(part.summary.lane.value());
      add_reason(aggregate.reasons, ReasonCode::MissingLanes);
    }
    aggregate.evidence.insert(aggregate.evidence.end(), part.summary.evidence.begin(),
                              part.summary.evidence.end());
  }
  // One source that reports eight lanes is one source.
  aggregate.sources_with_evidence = static_cast<std::uint32_t>(detail.with_evidence.size());
  aggregate.sources_fresh = static_cast<std::uint32_t>(detail.fresh.size());
  aggregate.sources_conflicting = static_cast<std::uint32_t>(detail.conflicting.size());
  // An aggregate that hides an unmeasured lane would be a false roll-up. When no
  // lane was ever measured there is nothing to be incomplete about: that metric
  // is unknown.
  if (!aggregate.missing_lanes.empty() && !detail.with_evidence.empty()) {
    const QualityState with_missing = severity.worst(aggregate.state, QualityState::Incomplete);
    if (with_missing != aggregate.state) {
      add_reason(aggregate.reasons, ReasonCode::LaneCoveragePartial);
    }
    aggregate.state = with_missing;
  }
  aggregate.confidence = settled_confidence(aggregate.state, weakest);
  return detail;
}

std::vector<MetricId> resolve_metrics(const QualityQuery& query,
                                      const std::vector<MetricCapabilityView>& views) {
  std::vector<MetricId> metrics = query.metrics;
  if (metrics.empty()) {
    for (const MetricCapabilityView& view : views) {
      metrics.push_back(view.metric);
    }
  }
  std::sort(metrics.begin(), metrics.end());
  metrics.erase(std::unique(metrics.begin(), metrics.end()), metrics.end());
  return metrics;
}

// Cuts an evidence list to its bound. What decided the state stays first in
// line, so a long list can never hide the readings behind the conclusion.
bool limit_evidence(std::vector<EvidenceRef>& evidence, std::size_t limit,
                    const LaneDimension& deciding_lane) {
  if (evidence.size() <= limit) {
    return false;
  }
  const auto priority = [&deciding_lane](const EvidenceRef& reference) {
    if (reference.used) {
      return reference.lane == deciding_lane ? 0 : 1;
    }
    return reference.fresh ? 2 : 3;
  };
  std::vector<std::size_t> order(evidence.size());
  for (std::size_t index = 0; index < order.size(); ++index) {
    order[index] = index;
  }
  std::stable_sort(order.begin(), order.end(),
                   [&evidence, &priority](std::size_t lhs, std::size_t rhs) {
                     return priority(evidence[lhs]) < priority(evidence[rhs]);
                   });
  order.resize(limit);
  std::sort(order.begin(), order.end());
  std::vector<EvidenceRef> kept;
  kept.reserve(limit);
  for (const std::size_t index : order) {
    kept.push_back(std::move(evidence[index]));
  }
  evidence = std::move(kept);
  return true;
}

const MetricCapabilityView* find_view(const std::vector<MetricCapabilityView>& views,
                                      const MetricId& metric) {
  for (const MetricCapabilityView& view : views) {
    if (view.metric == metric) {
      return &view;
    }
  }
  return nullptr;
}

}  // namespace

Status ClassifierContext::validate() const {
  if (links == nullptr || store == nullptr || capabilities == nullptr || policy == nullptr ||
      limits == nullptr) {
    return Status::error(StatusCode::Internal, "classifier context is incomplete");
  }
  return Status::success();
}

bool record_is_fresh(const EvidenceRecord& record, i64 validity_nanos, const ClockReading& now,
                     FabricEpoch epoch, i64& age_nanos) {
  if (record.origin != EvidenceOrigin::Live || record.received.epoch != epoch) {
    // Recovered evidence can never be fresh, whatever the clock says. The age is
    // reported from the wall clock so an operator can see how old it really is.
    const i64 wall_age = now.wall_nanos - record.received.wall_nanos;
    age_nanos = wall_age < 0 ? 0 : wall_age;
    return false;
  }
  const i64 steady_age = now.steady_nanos - record.received.steady_nanos;
  age_nanos = steady_age < 0 ? 0 : steady_age;
  if (validity_nanos <= 0) {
    return false;
  }
  return age_nanos <= validity_nanos;
}

namespace {

// The report over every resolved metric. The assessments are returned next to
// it with their complete evidence; the callers cut them to the asked size.
LinkQualityReport derive_link(const ClassifierContext& context, const QualityQuery& query,
                              std::vector<DetailedAssessment>& details) {
  LinkQualityReport report;
  report.link = query.link;
  report.epoch = context.epoch;
  report.generated_wall_nanos = context.now.wall_nanos;
  report.generated_steady_nanos = context.now.steady_nanos;

  const Status validation = context.validate();
  if (!validation.ok()) {
    report.overall = QualityState::Unknown;
    add_reason(report.reasons, ReasonCode::NoSourcesForLink);
    return report;
  }
  report.policy = context.policy->stamp;

  const LinkState* link_state = context.links->find(query.link);
  report.link_registered = link_state != nullptr;
  if (link_state == nullptr) {
    add_reason(report.reasons, ReasonCode::LinkNotRegistered);
  } else if (link_state->superseded) {
    add_reason(report.reasons, ReasonCode::FencedGeneration);
  }

  const std::vector<MetricCapabilityView> views = context.capabilities->view_for_link(query.link);
  const std::vector<MetricId> metrics = resolve_metrics(query, views);
  if (views.empty()) {
    report.overall = QualityState::Unsupported;
    report.confidence = ConfidenceLevel::None;
    add_reason(report.reasons, ReasonCode::NoSourcesForLink);
    return report;
  }

  for (const MetricId& metric : metrics) {
    const MetricCapabilityView* view = find_view(views, metric);
    MetricCapabilityView standalone;
    if (view == nullptr) {
      standalone.metric = metric;
      view = &standalone;
      if (std::find(context.policy->document.unsupported_metrics.begin(),
                    context.policy->document.unsupported_metrics.end(),
                    metric) != context.policy->document.unsupported_metrics.end()) {
        standalone.declared_unsupported_by.push_back(DeclaredSource{});
      }
    }
    u32 declared_lanes = 0;
    for (const DeclaredSource& source : view->declared_by) {
      if (source.lanes_declared) {
        declared_lanes = std::max(declared_lanes, source.lane_count);
      }
    }
    if (query.lane.has_value() && !query.lane->is_aggregate()) {
      details.push_back(
          assess_lane(context, *context.policy, query.link, metric, *query.lane, *view));
      if (view->supported() && query.lane->value().value() >= declared_lanes) {
        add_reason(details.back().summary.reasons, declared_lanes == 0
                                                       ? ReasonCode::LaneNotDeclared
                                                       : ReasonCode::LaneOutOfRange);
      }
      continue;
    }
    std::vector<LaneId> lanes;
    for (u32 lane = 0; lane < declared_lanes; ++lane) {
      lanes.push_back(LaneId(lane));
    }
    if (lanes.empty()) {
      details.push_back(assess_lane(context, *context.policy, query.link, metric,
                                    LaneDimension::aggregate_dimension(), *view));
    } else {
      details.push_back(
          aggregate_lanes(context, *context.policy, query.link, metric, *view, lanes));
    }
  }

  const SeverityTable& severity = context.policy->document.aggregation.severity;
  QualityState overall = QualityState::Unknown;
  bool first = true;
  ConfidenceLevel weakest = ConfidenceLevel::High;
  bool any_conflict = false;
  for (const DetailedAssessment& detail : details) {
    const MetricAssessment& assessment = detail.summary;
    overall = first ? assessment.state : severity.worst(overall, assessment.state);
    first = false;
    weakest = std::min(weakest, assessment.confidence);
    if (assessment.state == QualityState::Conflicting) {
      any_conflict = true;
    }
    for (const ReasonCode reason : assessment.reasons) {
      add_reason(report.reasons, reason);
    }
    report.evidence_considered += assessment.evidence.size();
    for (const EvidenceRef& reference : assessment.evidence) {
      report.evidence_present = true;
      if (reference.fresh) {
        report.evidence_fresh += 1;
      }
      if (reference.origin == EvidenceOrigin::Recovered) {
        report.evidence_recovered += 1;
      }
    }
  }
  if (any_conflict && context.policy->document.aggregation.conflicting_dominates) {
    overall = QualityState::Conflicting;
  }
  report.overall = overall;
  report.confidence = settled_confidence(overall, weakest);
  return report;
}

}  // namespace

LinkQualityReport classify_link(const ClassifierContext& context, const QualityQuery& query) {
  std::vector<DetailedAssessment> details;
  LinkQualityReport report = derive_link(context, query, details);
  if (details.empty()) {
    return report;
  }
  // The roll-up above covers every metric. The lists below are bounded by the
  // query and by the configured limits, and a cut list says so.
  const std::size_t max_metrics =
      std::min(query.max_metrics, context.limits->max_metrics_per_query);
  const std::size_t max_evidence =
      std::min(query.max_evidence_per_metric, context.limits->max_evidence_per_metric);
  if (details.size() > max_metrics) {
    details.resize(max_metrics);
    report.truncated = true;
  }
  report.metrics.reserve(details.size());
  for (DetailedAssessment& detail : details) {
    if (!query.include_evidence) {
      detail.summary.evidence.clear();
    } else if (limit_evidence(detail.summary.evidence, max_evidence, detail.deciding_lane)) {
      report.truncated = true;
    }
    report.metrics.push_back(std::move(detail.summary));
  }
  return report;
}

InspectionReport inspect_fabric(const ClassifierContext& context, const InspectionFilter& filter) {
  InspectionReport report;
  report.epoch = context.epoch;
  report.generated_wall_nanos = context.now.wall_nanos;
  if (!context.validate().ok()) {
    return report;
  }
  report.policy = context.policy->stamp;
  const std::size_t max_entries =
      std::min(filter.max_entries, context.limits->max_inspection_entries);

  std::vector<LinkIdentity> links;
  for (const LinkState& state : context.links->snapshot()) {
    if (filter.link.has_value() && !(state.identity == *filter.link)) {
      continue;
    }
    links.push_back(state.identity);
  }
  std::sort(links.begin(), links.end());
  if (links.size() > max_entries) {
    report.entries_dropped += links.size() - max_entries;
    links.resize(max_entries);
    report.truncated = true;
  }
  report.links_inspected = links.size();
  const auto drop_entry = [&report]() {
    report.entries_dropped += 1;
    report.truncated = true;
  };

  for (const LinkIdentity& link : links) {
    QualityQuery query;
    query.link = link;
    std::vector<DetailedAssessment> details;
    (void)derive_link(context, query, details);
    for (const DetailedAssessment& detail : details) {
      const MetricAssessment& assessment = detail.summary;
      if (filter.metric.has_value() && !(assessment.metric == *filter.metric)) {
        continue;
      }
      FreshnessEntry freshness;
      freshness.link = link;
      freshness.metric = assessment.metric;
      freshness.lane = assessment.lane;
      freshness.declared_sources = assessment.sources_declared;
      freshness.fresh_sources = assessment.sources_fresh;
      freshness.has_fresh_evidence = assessment.sources_fresh > 0;
      SourceList stale_sources;
      SourceList recovered_sources;
      bool has_age = false;
      bool age_is_fresh = false;
      for (const EvidenceRef& reference : assessment.evidence) {
        // The newest age is that of the freshest reading; an expired one only
        // speaks for a metric that has nothing fresh.
        if (!has_age || (reference.fresh && !age_is_fresh) ||
            (reference.fresh == age_is_fresh &&
             reference.age_nanos < freshness.newest_age_nanos)) {
          freshness.newest_age_nanos = reference.age_nanos;
          age_is_fresh = reference.fresh;
          has_age = true;
        }
        if (reference.fresh) {
          continue;
        }
        const bool recovered = reference.origin == EvidenceOrigin::Recovered;
        add_source(recovered ? recovered_sources : stale_sources, reference.source);
        if (report.stale.size() >= max_entries) {
          drop_entry();
          continue;
        }
        StaleEntry entry;
        entry.link = link;
        entry.metric = assessment.metric;
        entry.lane = reference.lane;
        entry.source = reference.source;
        entry.origin = reference.origin;
        entry.age_nanos = reference.age_nanos;
        entry.received = reference.received;
        entry.reason =
            recovered ? ReasonCode::RecoveredEvidenceOnly : ReasonCode::EvidenceExpired;
        report.stale.push_back(std::move(entry));
      }
      freshness.stale_sources = static_cast<std::uint32_t>(stale_sources.size());
      freshness.recovered_sources = static_cast<std::uint32_t>(recovered_sources.size());

      const MetricRule* rule = context.policy->document.find_rule(assessment.metric);
      for (const MetricAssessment& conflict : detail.conflicts) {
        if (report.conflicts.size() >= max_entries) {
          drop_entry();
          continue;
        }
        ConflictEntry entry;
        entry.link = link;
        entry.metric = conflict.metric;
        entry.lane = conflict.lane;
        entry.spread = conflict.disagreement.value_or(0.0);
        entry.tolerance = rule != nullptr ? rule->conflict_tolerance : 0.0;
        for (const EvidenceRef& reference : conflict.evidence) {
          if (!reference.used) {
            continue;  // ignored or expired readings claim nothing here
          }
          if (entry.claimants.size() >= filter.max_claimants_per_conflict) {
            report.truncated = true;
            break;
          }
          entry.claimants.push_back(reference);
        }
        report.conflicts.push_back(std::move(entry));
      }
      if (report.freshness.size() < max_entries) {
        report.freshness.push_back(std::move(freshness));
      } else {
        drop_entry();
      }
    }
  }
  return report;
}

}  // namespace lqf
