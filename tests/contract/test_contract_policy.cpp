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

#include <algorithm>
#include <limits>

#include "lqf/classify/explain.hpp"
#include "lqf/domain/capability.hpp"
#include "lqf/domain/policy.hpp"

using namespace lqf;
using namespace lqf::test;

namespace {

const MetricId kRxLevel(MetricFamily::SignalPower, "rx.level");
const MetricId kErrors(MetricFamily::ErrorCounter, "errors.uncorrectable");

Status validated(const PolicyDocument& document) {
  return validate_policy(document, MetricCatalog::with_builtin_descriptors(), 128, 16);
}

ThresholdBand& first_band(PolicyDocument& document) { return document.rules.front().bands.front(); }

PolicyGenerationRecord recovered(PolicyDocument document, u64 generation) {
  PolicyGenerationRecord record;
  record.stamp.id = document.id;
  record.stamp.generation = PolicyGeneration(generation);
  record.published_at = Timestamp{5, true};
  record.document = std::move(document);
  return record;
}

PolicyDocument named(const std::string& name) {
  PolicyDocument document = default_policy_document();
  document.id = PolicyId(name);
  return document;
}

CapabilityDeclaration declaration_of(const MetricId& metric) {
  return make_capability(LinkIdentity(LinkId(std::string("link-a")), LinkGeneration(1)),
                         SourceIdentity(SourceId(std::string("src-a")), SourceIncarnation(1)),
                         {metric});
}

}  // namespace

LQF_TEST(contract, content_hash_covers_the_label_of_a_band) {
  PolicyDocument labelled = default_policy_document();
  first_band(labelled).label = "replace the module";
  LQF_CHECK_STATUS_OK(validated(labelled));
  LQF_CHECK(canonical_policy_text(labelled) != canonical_policy_text(default_policy_document()));
  PolicyDocument other = labelled;
  first_band(other).label = "clean the connector";
  LQF_CHECK(canonical_policy_text(labelled) != canonical_policy_text(other));
}

LQF_TEST(contract, content_hash_ignores_the_order_of_independent_entries) {
  PolicyDocument document = default_policy_document();
  document.unsupported_metrics = {MetricId(MetricFamily::Timing, "latency.roundtrip"),
                                  MetricId(MetricFamily::Bias, "bias.current")};
  PolicyDocument shuffled = document;
  std::reverse(shuffled.rules.begin(), shuffled.rules.end());
  std::reverse(shuffled.unsupported_metrics.begin(), shuffled.unsupported_metrics.end());
  std::reverse(shuffled.freshness.family_validity_nanos.begin(),
               shuffled.freshness.family_validity_nanos.end());
  LQF_CHECK_EQ(canonical_policy_text(document), canonical_policy_text(shuffled));
}

LQF_TEST(contract, band_never_asserts_a_state_that_describes_evidence) {
  for (const QualityState state :
       {QualityState::Unknown, QualityState::Unsupported, QualityState::Incomplete,
        QualityState::Stale, QualityState::Conflicting}) {
    PolicyDocument document = default_policy_document();
    first_band(document).state = state;
    LQF_CHECK(validated(document).code() == StatusCode::Invalid);
  }
  LQF_CHECK_STATUS_OK(validated(default_policy_document()));
}

LQF_TEST(contract, second_freshness_window_for_one_family_is_refused) {
  PolicyDocument document = default_policy_document();
  document.freshness.family_validity_nanos.emplace_back(MetricFamily::Timing, 60'000'000'000LL);
  LQF_CHECK(validated(document).code() == StatusCode::Invalid);
}

LQF_TEST(contract, band_id_follows_the_grammar_of_every_identity) {
  for (const std::string& id : {std::string("two words"), std::string("line\nbreak"),
                                std::string(kMaxIdentityBytes + 1, 'x')}) {
    PolicyDocument document = default_policy_document();
    first_band(document).id = RuleId(id);
    LQF_CHECK(validated(document).code() == StatusCode::Invalid);
  }
}

LQF_TEST(contract, history_that_starts_after_the_first_generation_is_restored) {
  // What a compaction keeps after more publications than are retained.
  const MetricCatalog catalog = MetricCatalog::with_builtin_descriptors();
  PolicyRegistry registry(default_policy_document(), Timestamp{1, true}, 8);
  LQF_CHECK_STATUS_OK(registry.restore(recovered(named("third"), 3), catalog, 128, 16));
  LQF_CHECK_STATUS_OK(registry.restore(recovered(named("fourth"), 4), catalog, 128, 16));
  LQF_CHECK_EQ(registry.current().stamp.generation.value(), u64{4});
  LQF_CHECK_EQ(registry.generation_count(), std::size_t{2});
  LQF_CHECK(!registry.get(PolicyGeneration(1)).has_value());
  const Outcome<PolicyGenerationRecord> next =
      registry.publish(named("fifth"), Timestamp{9, true}, catalog, 128, 16);
  LQF_CHECK(next.ok() && next.value().stamp.generation.value() == 5U);
}

LQF_TEST(contract, journaled_first_generation_replaces_the_configured_one) {
  const MetricCatalog catalog = MetricCatalog::with_builtin_descriptors();
  PolicyRegistry registry(named("configured"), Timestamp{1, true}, 8);
  LQF_CHECK_STATUS_OK(registry.restore(recovered(named("journaled"), 1), catalog, 128, 16));
  const PolicyGenerationRecord current = registry.current();
  LQF_CHECK_EQ(current.stamp.id.value(), std::string("journaled"));
  LQF_CHECK_EQ(registry.generation_count(), std::size_t{1});
}

LQF_TEST(contract, restored_history_keeps_its_fences) {
  const MetricCatalog catalog = MetricCatalog::with_builtin_descriptors();
  PolicyRegistry registry(default_policy_document(), Timestamp{1, true}, 8);
  LQF_CHECK(registry.restore(recovered(default_policy_document(), 1), catalog, 128, 16).code() ==
            StatusCode::Duplicate);
  LQF_CHECK_STATUS_OK(registry.restore(recovered(named("second"), 2), catalog, 128, 16));
  LQF_CHECK(registry.restore(recovered(named("second"), 2), catalog, 128, 16).code() ==
            StatusCode::Duplicate);
  LQF_CHECK(registry.restore(recovered(named("other"), 2), catalog, 128, 16).code() ==
            StatusCode::IdMismatch);
  LQF_CHECK(registry.restore(recovered(named("gap"), 4), catalog, 128, 16).code() ==
            StatusCode::Corrupt);
  LQF_CHECK_EQ(registry.current().stamp.generation.value(), u64{2});
}

LQF_TEST(contract, document_an_older_build_accepted_is_still_restored) {
  const MetricCatalog catalog = MetricCatalog::with_builtin_descriptors();
  PolicyDocument document = named("older");
  first_band(document).state = QualityState::Stale;
  first_band(document).id = RuleId(std::string("two words"));
  document.freshness.family_validity_nanos.emplace_back(MetricFamily::Timing, 60'000'000'000LL);
  PolicyRegistry registry(default_policy_document(), Timestamp{1, true}, 8);
  LQF_CHECK(registry.restore(recovered(default_policy_document(), 1), catalog, 128, 16).code() ==
            StatusCode::Duplicate);
  LQF_CHECK_STATUS_OK(registry.restore(recovered(document, 2), catalog, 128, 16));
}

LQF_TEST(contract, value_outside_its_enumeration_is_refused_before_it_is_stored) {
  const MetricCatalog catalog = MetricCatalog::with_builtin_descriptors();
  const ObservationLimits limits;
  CapabilityDeclaration transport = declaration_of(kRxLevel);
  transport.transport = TransportKind::Count;
  LQF_CHECK(!validate_capability(transport, catalog, limits, 16).ok());
  CapabilityDeclaration evidence = declaration_of(kRxLevel);
  evidence.evidence_class = EvidenceClass::Count;
  LQF_CHECK(!validate_capability(evidence, catalog, limits, 16).ok());
  CapabilityDeclaration width = declaration_of(kErrors);
  width.metrics.front().counter_width = static_cast<CounterWidth>(9);
  LQF_CHECK(!validate_capability(width, catalog, limits, 16).ok());
  Provenance provenance;
  provenance.transport = static_cast<TransportKind>(200);
  LQF_CHECK(!validate_provenance(provenance, 96).ok());
  PolicyDocument basis = default_policy_document();
  for (MetricRule& rule : basis.rules) {
    if (rule.metric == kErrors) {
      rule.basis = static_cast<MetricBasis>(9);
    }
  }
  LQF_CHECK(!validated(basis).ok());
}

LQF_TEST(contract, producer_text_has_its_own_limit) {
  ObservationLimits limits;
  limits.max_origin_bytes = 96;
  limits.max_producer_bytes = 64;
  Observation observation =
      make_gauge(LinkIdentity(LinkId(std::string("link-a")), LinkGeneration(1)),
                 SourceIdentity(SourceId(std::string("src-a")), SourceIncarnation(1)), kRxLevel,
                 -3.0, 1, 0, Unit::DecibelMilliwatt);
  observation.provenance.origin = std::string(96, 'o');
  observation.provenance.producer = std::string(64, 'p');
  LQF_CHECK_STATUS_OK(validate_observation(observation, nullptr, limits));
  observation.provenance.producer = std::string(65, 'p');
  LQF_CHECK(validate_observation(observation, nullptr, limits).code() == StatusCode::Invalid);
}

LQF_TEST(contract, descriptor_with_another_width_is_a_conflict) {
  MetricCatalog catalog(4);
  MetricDescriptor counter;
  counter.id = kErrors;
  counter.unit = Unit::Count;
  counter.semantics = SampleSemantics::Counter;
  counter.basis = MetricBasis::CounterRatePerSecond;
  counter.counter_width = CounterWidth::Bits64;
  LQF_CHECK_STATUS_OK(catalog.register_descriptor(counter));
  LQF_CHECK(catalog.register_descriptor(counter).code() == StatusCode::Duplicate);
  counter.counter_width = CounterWidth::Bits32;
  LQF_CHECK(catalog.register_descriptor(counter).code() == StatusCode::Conflict);
}

LQF_TEST(contract, printed_policy_shows_every_window_it_applies) {
  const std::string text = render_policy_document(default_policy_document());
  LQF_CHECK(text.find("timing") != std::string::npos);
  LQF_CHECK(text.find("5000000000") != std::string::npos);
  LQF_CHECK(text.find("conflicting-dominates=true") != std::string::npos);
}

LQF_TEST(contract, severity_table_must_rank_every_state_once) {
  SeverityTable table = SeverityTable::defaults();
  LQF_CHECK(table.is_total_order());
  for (std::size_t index = 0; index < kQualityStateCount; ++index) {
    SeverityTable repeated = table;
    repeated.rank[index] = repeated.rank[(index + 1) % kQualityStateCount];
    LQF_CHECK(!repeated.is_total_order());
  }
}
