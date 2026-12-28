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
// What the runtime promises about its state, its journal and its lifecycle.
#include "harness.hpp"

#include <algorithm>
#include <atomic>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <sys/resource.h>
#endif

using namespace lqf;
using namespace lqf::test;

namespace {

const MetricId kRxLevel(MetricFamily::SignalPower, "rx.level");
const MetricId kSnr(MetricFamily::SignalRatio, "snr");
const MetricId kErrors(MetricFamily::ErrorCounter, "errors.uncorrectable");

constexpr i64 kWall = 1'700'000'000'000'000'000LL;
constexpr i64 kSecond = 1'000'000'000LL;

LinkIdentity link_named(const std::string& name, u64 generation = 1) {
  return LinkIdentity(LinkId(std::string(name)), LinkGeneration(generation));
}

SourceIdentity source_named(const std::string& name) {
  return SourceIdentity(SourceId(std::string(name)), SourceIncarnation(1));
}

FabricConfig journaled(const std::string& path, u64 epoch) {
  FabricConfig config;
  config.clock = std::make_shared<ManualClock>(kWall, 0);
  config.forced_epoch = FabricEpoch(epoch);
  config.journal.enabled = true;
  config.journal.path = path;
  return config;
}

FabricConfig in_memory() {
  FabricConfig config;
  config.clock = std::make_shared<ManualClock>(kWall, 0);
  config.forced_epoch = FabricEpoch(7);
  return config;
}

std::shared_ptr<Fabric> opened(const FabricConfig& config) {
  Outcome<std::shared_ptr<Fabric>> fabric = Fabric::open(config);
  LQF_CHECK_STATUS_OK(fabric.status());
  return fabric.value();
}

Observation level(const LinkIdentity& link, const SourceIdentity& source, double value,
                  u64 sequence) {
  return make_gauge(link, source, kRxLevel, value, sequence, kWall, Unit::DecibelMilliwatt);
}

std::size_t retained(const Fabric& fabric, const LinkIdentity& link) {
  WindowQuery window;
  window.link = link;
  window.limit = 4096;
  const Outcome<WindowResult> result = fabric.window(window);
  LQF_CHECK_STATUS_OK(result.status());
  return result.value().records.size();
}

// A policy with one rule, small enough for a journal with small records.
PolicyDocument small_policy() {
  PolicyDocument document = default_policy_document();
  document.id = PolicyId(std::string("small"));
  document.rules.resize(1);
  return document;
}

// Makes every write behind the present end of the file fail while it exists.
class FullDisk {
 public:
  explicit FullDisk(const std::string& path) {
    const Outcome<u64> size = file_size_bytes(path);
    const u64 end = size.ok() ? size.value() : 0;
#if defined(_WIN32)
    handle_ = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                          OPEN_EXISTING, 0, nullptr);
    if (handle_ != INVALID_HANDLE_VALUE) {
      OVERLAPPED range{};
      range.Offset = static_cast<DWORD>(end & 0xFFFFFFFFULL);
      range.OffsetHigh = static_cast<DWORD>(end >> 32U);
      active_ = LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
                           1U << 24U, 0, &range) != 0;
    }
#else
    (void)std::signal(SIGXFSZ, SIG_IGN);
    if (getrlimit(RLIMIT_FSIZE, &before_) == 0) {
      rlimit limit = before_;
      limit.rlim_cur = end;
      active_ = setrlimit(RLIMIT_FSIZE, &limit) == 0;
    }
#endif
  }
  ~FullDisk() {
#if defined(_WIN32)
    if (handle_ != INVALID_HANDLE_VALUE) {
      CloseHandle(handle_);
    }
#else
    if (active_) {
      (void)setrlimit(RLIMIT_FSIZE, &before_);
    }
#endif
  }
  FullDisk(const FullDisk&) = delete;
  FullDisk& operator=(const FullDisk&) = delete;

  [[nodiscard]] bool active() const noexcept { return active_; }

 private:
#if defined(_WIN32)
  HANDLE handle_{INVALID_HANDLE_VALUE};
#else
  rlimit before_{};
#endif
  bool active_{false};
};

}  // namespace

// ------------------------------------------------------------------ recovery

LQF_TEST(contract, state_survives_a_compaction_after_many_policy_generations) {
  TempDir directory("many-policies");
  const std::string path = directory.file("state.lqf");
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  PolicyStamp active;
  {
    const std::shared_ptr<Fabric> fabric = opened(journaled(path, 1));
    LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kRxLevel})));
    LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, 1)));
    for (int index = 0; index < 12; ++index) {
      PolicyDocument document = default_policy_document();
      document.id = PolicyId(std::string("p") + text::format_u64(static_cast<u64>(index)));
      LQF_CHECK_STATUS_OK(fabric->publish_policy(document));
    }
    LQF_CHECK_STATUS_OK(fabric->compact());
    active = fabric->current_policy();
    LQF_CHECK_EQ(active.generation.value(), u64{13});
    LQF_CHECK_STATUS_OK(fabric->close());
  }
  const std::shared_ptr<Fabric> fabric = opened(journaled(path, 2));
  LQF_CHECK_EQ(fabric->current_policy().generation.value(), u64{13});
  LQF_CHECK_EQ(fabric->current_policy().content_hash, active.content_hash);
  LQF_CHECK_EQ(retained(*fabric, link), std::size_t{1});
  // The numbering continues, and the capability is still there.
  LQF_CHECK_EQ(fabric->publish_policy(default_policy_document()).value().generation.value(),
               u64{14});
  LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, 2)));
  LQF_CHECK_STATUS_OK(fabric->close());
}

LQF_TEST(contract, the_journaled_generation_wins_over_the_configured_document) {
  TempDir directory("initial-policy");
  const std::string path = directory.file("state.lqf");
  PolicyStamp before;
  {
    FabricConfig config = journaled(path, 1);
    config.initial_policy = small_policy();
    config.has_initial_policy = true;
    const std::shared_ptr<Fabric> fabric = opened(config);
    before = fabric->current_policy();
    LQF_CHECK_STATUS_OK(fabric->close());
  }
  // The next start does not repeat the document. Generation 1 is what it was.
  const std::shared_ptr<Fabric> fabric = opened(journaled(path, 2));
  LQF_CHECK_EQ(fabric->current_policy().generation.value(), u64{1});
  LQF_CHECK_EQ(fabric->current_policy().content_hash, before.content_hash);
  LQF_CHECK_STATUS_OK(fabric->close());
}

LQF_TEST(contract, a_journal_that_does_not_fit_the_limits_is_not_opened_in_part) {
  TempDir directory("smaller-limits");
  const std::string path = directory.file("state.lqf");
  {
    const std::shared_ptr<Fabric> fabric = opened(journaled(path, 1));
    for (const char* name : {"link-a", "link-b", "link-c"}) {
      LQF_CHECK_STATUS_OK(fabric->register_link(link_named(name), Timestamp{kWall, true}));
    }
    LQF_CHECK_STATUS_OK(fabric->close());
  }
  FabricConfig smaller = journaled(path, 2);
  smaller.limits.max_links = 1;
  const Outcome<std::shared_ptr<Fabric>> refused = Fabric::open(smaller);
  LQF_CHECK(!refused.ok());
  LQF_CHECK(refused.status().code() == StatusCode::LimitExceeded);
  // Nothing was lost by the attempt.
  const std::shared_ptr<Fabric> fabric = opened(journaled(path, 3));
  LQF_CHECK_EQ(fabric->stats().links, std::size_t{3});
  LQF_CHECK_STATUS_OK(fabric->close());
}

LQF_TEST(contract, a_journal_longer_than_the_recovery_limit_is_not_appended_to) {
  TempDir directory("recovery-limit");
  const std::string path = directory.file("state.lqf");
  {
    const std::shared_ptr<Fabric> fabric = opened(journaled(path, 1));
    for (u64 index = 0; index < 12; ++index) {
      LQF_CHECK_STATUS_OK(fabric->register_link(link_named("link-" + text::format_u64(index)),
                                                Timestamp{kWall, true}));
    }
    LQF_CHECK_STATUS_OK(fabric->close());
  }
  for (const bool by_bytes : {false, true}) {
    FabricConfig limited = journaled(path, 2);
    if (by_bytes) {
      limited.journal.max_recovery_bytes = 300;
    } else {
      limited.journal.max_recovery_records = 5;
    }
    const Outcome<std::shared_ptr<Fabric>> refused = Fabric::open(limited);
    LQF_CHECK(!refused.ok());
    LQF_CHECK(refused.status().code() == StatusCode::LimitExceeded);
  }
  const std::shared_ptr<Fabric> fabric = opened(journaled(path, 3));
  LQF_CHECK_EQ(fabric->stats().links, std::size_t{12});
  LQF_CHECK_STATUS_OK(fabric->close());
}

LQF_TEST(contract, a_snapshot_counts_as_one_record_of_the_recovery_scan) {
  TempDir directory("snapshot-records");
  const std::string path = directory.file("state.lqf");
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  {
    const std::shared_ptr<Fabric> fabric = opened(journaled(path, 1));
    LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kRxLevel})));
    for (u64 sequence = 1; sequence <= 40; ++sequence) {
      LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, sequence)));
    }
    LQF_CHECK_STATUS_OK(fabric->compact());
    LQF_CHECK_STATUS_OK(fabric->close());
  }
  FabricConfig config = journaled(path, 2);
  config.journal.max_recovery_records = 20;
  const std::shared_ptr<Fabric> fabric = opened(config);
  LQF_CHECK_EQ(retained(*fabric, link), std::size_t{40});
  LQF_CHECK_STATUS_OK(fabric->close());
}

LQF_TEST(contract, a_snapshot_restores_what_a_replay_restores) {
  // The third sample arrives before the second. Replay and snapshot must report
  // the same step of the counter, now and after another restart.
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  QualityQuery query;
  query.link = link;
  std::vector<std::string> reports;
  for (const bool compacted : {false, true}) {
    TempDir directory("both-ways");
    const std::string path = directory.file("state.lqf");
    {
      const std::shared_ptr<Fabric> fabric = opened(journaled(path, 1));
      LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kErrors})));
      const auto sample = [&](u64 value, u64 sequence, i64 seconds) {
        return make_counter(link, source, kErrors, value, sequence, kWall + seconds * kSecond,
                            Unit::Count);
      };
      LQF_CHECK_STATUS_OK(fabric->ingest(sample(0, 1, 0)));
      LQF_CHECK_STATUS_OK(fabric->ingest(sample(30, 3, 2)));
      LQF_CHECK_STATUS_OK(fabric->ingest(sample(5, 2, 1)));
      if (compacted) {
        LQF_CHECK_STATUS_OK(fabric->compact());
      }
      LQF_CHECK_STATUS_OK(fabric->close());
    }
    for (u64 restart = 0; restart < 2; ++restart) {
      const std::shared_ptr<Fabric> fabric = opened(journaled(path, 2));
      const Outcome<LinkQualityReport> report = fabric->query(query);
      LQF_CHECK_STATUS_OK(report.status());
      LQF_CHECK_EQ(report.value().evidence_fresh, u64{0});
      LQF_CHECK(report.value().metrics.size() == 1 &&
                report.value().metrics[0].interval_rate_per_second.has_value());
      LQF_CHECK_EQ(*report.value().metrics[0].interval_rate_per_second, 15.0);
      reports.push_back(render_report(report.value()));
      LQF_CHECK_STATUS_OK(fabric->close());
    }
  }
  for (const std::string& report : reports) {
    LQF_CHECK_EQ(report, reports.front());
  }
}

LQF_TEST(contract, an_evicted_generation_stays_evicted_after_a_restart) {
  TempDir directory("evicted");
  const std::string path = directory.file("state.lqf");
  const SourceIdentity source = source_named("src-a");
  const LinkIdentity first = link_named("link-a", 1);
  FabricConfig config = journaled(path, 1);
  config.limits.max_generations_per_link = 2;
  {
    const std::shared_ptr<Fabric> fabric = opened(config);
    LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(first, source, {kRxLevel})));
    LQF_CHECK_STATUS_OK(fabric->ingest(level(first, source, -3.0, 1)));
    LQF_CHECK_STATUS_OK(fabric->register_link(link_named("link-a", 2), Timestamp{kWall, true}));
    LQF_CHECK_STATUS_OK(fabric->register_link(link_named("link-a", 3), Timestamp{kWall, true}));
    LQF_CHECK_EQ(retained(*fabric, first), std::size_t{0});
    LQF_CHECK_STATUS_OK(fabric->close());
  }
  config.forced_epoch = FabricEpoch(2);
  const std::shared_ptr<Fabric> fabric = opened(config);
  LQF_CHECK_EQ(retained(*fabric, first), std::size_t{0});
  LQF_CHECK_EQ(fabric->stats().streams, std::size_t{0});
  LQF_CHECK_STATUS_OK(fabric->close());
}

LQF_TEST(contract, evidence_of_more_sources_than_the_limit_can_still_be_replayed) {
  TempDir directory("older-sources");
  const std::string path = directory.file("state.lqf");
  const LinkIdentity link = link_named("link-a");
  {
    const std::shared_ptr<Fabric> fabric = opened(journaled(path, 1));
    for (const char* name : {"src-a", "src-b", "src-c"}) {
      const SourceIdentity source = source_named(name);
      LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kRxLevel})));
      LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, 1)));
    }
    LQF_CHECK_STATUS_OK(fabric->close());
  }
  FabricConfig config = journaled(path, 2);
  config.limits.max_sources_per_link = 2;
  const std::shared_ptr<Fabric> fabric = opened(config);
  LQF_CHECK_EQ(retained(*fabric, link), std::size_t{3});
  LQF_CHECK_STATUS_OK(fabric->close());
}

// ----------------------------------------------------- journal before the state

LQF_TEST(contract, accepted_evidence_of_new_links_is_durable_with_the_smallest_queue) {
  TempDir directory("small-queue");
  const std::string path = directory.file("state.lqf");
  const SourceIdentity source = source_named("src-a");
  constexpr u64 kLinks = 200;
  {
    FabricConfig config = journaled(path, 1);
    config.journal.max_queue_depth = 1;
    const std::shared_ptr<Fabric> fabric = opened(config);
    CapabilityDeclaration declaration =
        make_capability(link_named("link-0"), source, {kRxLevel});
    declaration.link_scope.reset();
    Outcome<CapabilityAck> declared = fabric->declare_capability(declaration);
    while (!declared.ok() && declared.status().code() == StatusCode::Busy) {
      std::this_thread::yield();
      declared = fabric->declare_capability(declaration);
    }
    LQF_CHECK_STATUS_OK(declared.status());
    for (u64 index = 0; index < kLinks; ++index) {
      const Observation observation =
          level(link_named("link-" + text::format_u64(index)), source, -3.0, 1);
      Outcome<IngestOutcome> outcome = fabric->ingest(observation);
      while (!outcome.ok() && outcome.status().code() == StatusCode::Busy) {
        std::this_thread::yield();
        outcome = fabric->ingest(observation);
      }
      LQF_CHECK_STATUS_OK(outcome.status());
      LQF_CHECK(outcome.value().accepted);
    }
    LQF_CHECK_STATUS_OK(fabric->close());
  }
  const std::shared_ptr<Fabric> fabric = opened(journaled(path, 2));
  LQF_CHECK_EQ(fabric->stats().observations_recovered, kLinks);
  LQF_CHECK_STATUS_OK(fabric->close());
}

LQF_TEST(contract, an_operation_whose_record_is_too_large_changes_nothing) {
  TempDir directory("large-record");
  const std::string path = directory.file("state.lqf");
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  FabricConfig config = journaled(path, 1);
  config.initial_policy = small_policy();
  config.has_initial_policy = true;
  config.limits.max_string_bytes = 4096;
  config.journal.max_record_bytes = 1024;
  const std::shared_ptr<Fabric> fabric = opened(config);

  const Outcome<PolicyStamp> published = fabric->publish_policy(default_policy_document());
  LQF_CHECK(!published.ok());
  LQF_CHECK(published.status().code() == StatusCode::LimitExceeded);
  LQF_CHECK_EQ(fabric->current_policy().generation.value(), u64{1});

  CapabilityDeclaration declaration = make_capability(link, source, {kRxLevel});
  declaration.note = std::string(2000, 'n');
  LQF_CHECK(fabric->declare_capability(declaration).status().code() == StatusCode::LimitExceeded);
  LQF_CHECK(fabric->capabilities(link).value().empty());

  declaration.note.clear();
  LQF_CHECK_STATUS_OK(fabric->declare_capability(declaration));
  Observation observation = level(link, source, -3.0, 1);
  observation.provenance.origin = std::string(80, 'o');
  LQF_CHECK_STATUS_OK(fabric->ingest(observation));
  LQF_CHECK_STATUS_OK(fabric->close());

  config.forced_epoch = FabricEpoch(2);
  const std::shared_ptr<Fabric> again = opened(config);
  LQF_CHECK_EQ(again->current_policy().generation.value(), u64{1});
  LQF_CHECK_EQ(retained(*again, link), std::size_t{1});
  LQF_CHECK_STATUS_OK(again->close());
}

LQF_TEST(contract, a_failed_journal_refuses_with_its_reason_and_every_close_reports_it) {
  TempDir directory("failed-journal");
  const std::string path = directory.file("state.lqf");
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  const std::shared_ptr<Fabric> fabric = opened(journaled(path, 1));
  LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kRxLevel})));
  LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, 1)));
  LQF_CHECK_STATUS_OK(fabric->flush());
  {
    const FullDisk disk(path);
    LQF_CHECK(disk.active());
    LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, 2)));
    LQF_CHECK(fabric->flush().code() == StatusCode::Io);
    // Busy would ask the caller to try again; this journal does not come back.
    LQF_CHECK(fabric->ingest(level(link, source, -3.0, 3)).status().code() == StatusCode::Io);
    LQF_CHECK(fabric->publish_policy(default_policy_document()).status().code() == StatusCode::Io);
    LQF_CHECK(fabric->register_link(link_named("link-b"), Timestamp{kWall, true}).code() ==
              StatusCode::Io);
    LQF_CHECK_EQ(retained(*fabric, link), std::size_t{2});
    LQF_CHECK_EQ(fabric->current_policy().generation.value(), u64{1});
    LQF_CHECK_EQ(fabric->stats().links, std::size_t{1});
    LQF_CHECK(!fabric->stats().journal_enabled);
    LQF_CHECK(!fabric->close().ok());
    LQF_CHECK(!fabric->close().ok());
  }
}

LQF_TEST(contract, a_duplicate_writes_no_record_and_is_not_recovered_twice) {
  TempDir directory("duplicates");
  const std::string path = directory.file("state.lqf");
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  {
    const std::shared_ptr<Fabric> fabric = opened(journaled(path, 1));
    LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kRxLevel})));
    LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, 1)));
    LQF_CHECK_STATUS_OK(fabric->flush());
    const u64 records = fabric->journal_stats().records_written;
    for (int round = 0; round < 5; ++round) {
      const Outcome<IngestOutcome> repeated = fabric->ingest(level(link, source, -3.0, 1));
      LQF_CHECK_STATUS_OK(repeated.status());
      LQF_CHECK(repeated.value().duplicate);
    }
    LQF_CHECK_STATUS_OK(fabric->flush());
    LQF_CHECK_EQ(fabric->journal_stats().records_written, records);
    LQF_CHECK_EQ(fabric->stats().observations_duplicate, u64{5});
    LQF_CHECK_STATUS_OK(fabric->close());
  }
  const std::shared_ptr<Fabric> fabric = opened(journaled(path, 2));
  LQF_CHECK_EQ(fabric->stats().observations_recovered, u64{1});
  LQF_CHECK_STATUS_OK(fabric->close());
}

LQF_TEST(contract, advancing_to_the_current_generation_records_nothing) {
  TempDir directory("no-advance");
  const std::shared_ptr<Fabric> fabric = opened(journaled(directory.file("state.lqf"), 1));
  const LinkId link(std::string("link-a"));
  LQF_CHECK_STATUS_OK(fabric->advance_link_generation(link, LinkGeneration(2), ReasonCode::None));
  LQF_CHECK_STATUS_OK(fabric->flush());
  const u64 records = fabric->journal_stats().records_written;
  LQF_CHECK_STATUS_OK(fabric->advance_link_generation(link, LinkGeneration(2), ReasonCode::None));
  LQF_CHECK_STATUS_OK(fabric->flush());
  LQF_CHECK_EQ(fabric->journal_stats().records_written, records);
  LQF_CHECK_EQ(fabric->stats().generations_advanced, u64{1});
  LQF_CHECK_STATUS_OK(fabric->close());
}

// ---------------------------------------------------------------- compaction

LQF_TEST(contract, the_byte_threshold_starts_a_compaction) {
  TempDir directory("compact-bytes");
  const std::string path = directory.file("state.lqf");
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  FabricConfig config = journaled(path, 1);
  config.limits.max_stream_history = 4;
  config.journal.compact_after_records = 0;
  config.journal.compact_after_bytes = 8192;
  const std::shared_ptr<Fabric> fabric = opened(config);
  LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kRxLevel})));
  for (u64 sequence = 1; sequence <= 200; ++sequence) {
    LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, sequence)));
  }
  LQF_CHECK(fabric->stats().compactions > 0);
  LQF_CHECK_STATUS_OK(fabric->close());
}

LQF_TEST(contract, a_state_too_large_to_compact_still_opens) {
  TempDir directory("compact-on-open");
  const std::string path = directory.file("state.lqf");
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  FabricConfig config = journaled(path, 1);
  config.initial_policy = small_policy();
  config.has_initial_policy = true;
  config.journal.max_record_bytes = 2048;
  {
    const std::shared_ptr<Fabric> fabric = opened(config);
    LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kRxLevel})));
    for (u64 sequence = 1; sequence <= 40; ++sequence) {
      LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, sequence)));
    }
    LQF_CHECK_STATUS_OK(fabric->close());
  }
  config.forced_epoch = FabricEpoch(2);
  config.journal.compact_on_open = true;
  const std::shared_ptr<Fabric> fabric = opened(config);
  LQF_CHECK_EQ(retained(*fabric, link), std::size_t{40});
  LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, 41)));
  LQF_CHECK_STATUS_OK(fabric->close());
}

// ------------------------------------------------------------------- closing

LQF_TEST(contract, everything_accepted_while_closing_is_recovered) {
  constexpr std::size_t kThreads = 16;
  for (int round = 0; round < 6; ++round) {
    TempDir directory("closing");
    const std::string path = directory.file("state.lqf");
    const LinkIdentity link = link_named("link-a");
    std::atomic<u64> accepted{0};
    {
      const std::shared_ptr<Fabric> fabric = opened(journaled(path, 1));
      for (std::size_t index = 0; index < kThreads; ++index) {
        LQF_CHECK_STATUS_OK(fabric->declare_capability(
            make_capability(link, source_named("src-" + std::to_string(index)), {kRxLevel})));
      }
      std::vector<std::thread> threads;
      for (std::size_t index = 0; index < kThreads; ++index) {
        threads.emplace_back([&, index]() {
          const SourceIdentity source = source_named("src-" + std::to_string(index));
          for (u64 sequence = 1; fabric->is_open(); ++sequence) {
            const Outcome<IngestOutcome> outcome =
                fabric->ingest(level(link, source, -3.0, sequence));
            if (outcome.ok() && outcome.value().accepted) {
              accepted.fetch_add(1);
            }
          }
        });
      }
      while (accepted.load() < 500) {
        std::this_thread::yield();
      }
      const Status closed = fabric->close();
      for (std::thread& thread : threads) {
        thread.join();
      }
      LQF_CHECK_STATUS_OK(closed);
    }
    const std::shared_ptr<Fabric> fabric = opened(journaled(path, 2));
    LQF_CHECK_EQ(fabric->stats().observations_recovered, accepted.load());
    LQF_CHECK_STATUS_OK(fabric->close());
  }
}

LQF_TEST(contract, a_closed_runtime_is_not_reported_as_running_without_persistence) {
  TempDir directory("closed");
  const std::shared_ptr<Fabric> fabric = opened(journaled(directory.file("state.lqf"), 1));
  LQF_CHECK_STATUS_OK(fabric->flush());
  LQF_CHECK_STATUS_OK(fabric->close());
  LQF_CHECK(fabric->flush().code() == StatusCode::Unavailable);
  LQF_CHECK(fabric->compact().code() == StatusCode::Unavailable);
}

// -------------------------------------------------------- admission of evidence

LQF_TEST(contract, a_source_may_declare_some_metrics_globally_and_others_for_a_link) {
  const std::shared_ptr<Fabric> fabric = opened(in_memory());
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  CapabilityDeclaration everywhere = make_capability(link, source, {kRxLevel});
  everywhere.link_scope.reset();
  LQF_CHECK_STATUS_OK(fabric->declare_capability(everywhere));
  LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kSnr})));
  LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, 1)));
  LQF_CHECK_STATUS_OK(
      fabric->ingest(make_gauge(link, source, kSnr, 30.0, 1, kWall, Unit::Decibel)));
}

LQF_TEST(contract, evidence_from_far_before_the_epoch_is_refused_as_stale) {
  const std::shared_ptr<Fabric> fabric = opened(in_memory());
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kRxLevel})));
  Observation ancient = level(link, source, -3.0, 1);
  ancient.observed_at.unix_nanos = std::numeric_limits<i64>::min();
  LQF_CHECK(fabric->ingest(ancient).status().code() == StatusCode::Stale);
  ancient.observed_at.unix_nanos = std::numeric_limits<i64>::min() + kWall / 2;
  LQF_CHECK(fabric->ingest(ancient).status().code() == StatusCode::Stale);
}

LQF_TEST(contract, the_declared_width_applies_to_a_reading_that_states_none) {
  FabricConfig config = in_memory();
  config.initial_policy = default_policy_document();
  config.has_initial_policy = true;
  for (MetricRule& rule : config.initial_policy.rules) {
    if (rule.metric == kErrors) {
      rule.wrap_inference = true;
    }
  }
  const std::shared_ptr<Fabric> fabric = opened(config);
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  CapabilityDeclaration declaration = make_capability(link, source, {kErrors});
  declaration.metrics[0].counter_width = CounterWidth::Bits32;
  LQF_CHECK_STATUS_OK(fabric->declare_capability(declaration));
  const auto sample = [&](u64 value, u64 sequence) {
    return make_counter(link, source, kErrors, value, sequence,
                        kWall + static_cast<i64>(sequence) * kSecond, Unit::Count,
                        CounterWidth::Unspecified);
  };
  const u64 modulus = 1ULL << 32U;
  LQF_CHECK(fabric->ingest(sample(modulus, 1)).status().code() == StatusCode::Invalid);
  LQF_CHECK_STATUS_OK(fabric->ingest(sample(modulus - 10, 1)));
  const Outcome<IngestOutcome> wrapped = fabric->ingest(sample(5, 2));
  LQF_CHECK_STATUS_OK(wrapped.status());
  LQF_CHECK(wrapped.value().counter_event == CounterEvent::Wrap);
}

LQF_TEST(contract, an_evicted_generation_is_not_admitted_again) {
  FabricConfig config = in_memory();
  config.limits.max_generations_per_link = 2;
  const std::shared_ptr<Fabric> fabric = opened(config);
  const SourceIdentity source = source_named("src-a");
  CapabilityDeclaration declaration = make_capability(link_named("link-a"), source, {kRxLevel});
  declaration.link_scope.reset();
  LQF_CHECK_STATUS_OK(fabric->declare_capability(declaration));
  for (u64 generation = 1; generation <= 4; ++generation) {
    LQF_CHECK_STATUS_OK(fabric->ingest(level(link_named("link-a", generation), source, -3.0, 1)));
  }
  // The replay window of generation 1 went with it: its frames cannot be told
  // from replays, and the number of retained generations is bounded.
  const Outcome<IngestOutcome> replayed =
      fabric->ingest(level(link_named("link-a", 1), source, -3.0, 1));
  LQF_CHECK(!replayed.ok());
  LQF_CHECK(replayed.status().code() == StatusCode::Fenced);
  LQF_CHECK_EQ(fabric->stats().links, std::size_t{2});
  // A generation that is older but still retained keeps accepting late evidence.
  LQF_CHECK_STATUS_OK(fabric->ingest(level(link_named("link-a", 3), source, -4.0, 2)));
}

LQF_TEST(contract, declarations_of_evicted_generations_do_not_use_up_the_capacity) {
  FabricConfig config = in_memory();
  config.limits.max_generations_per_link = 2;
  config.limits.max_capability_declarations = 4;
  const std::shared_ptr<Fabric> fabric = opened(config);
  const SourceIdentity source = source_named("src-a");
  for (u64 generation = 1; generation <= 12; ++generation) {
    const LinkIdentity link = link_named("link-a", generation);
    LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kRxLevel})));
    LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, 1)));
  }
}

LQF_TEST(contract, a_refusal_inside_a_batch_names_its_reason_and_stops_nothing) {
  const std::shared_ptr<Fabric> fabric = opened(in_memory());
  const LinkIdentity link = link_named("link-a");
  const SourceIdentity source = source_named("src-a");
  LQF_CHECK_STATUS_OK(fabric->declare_capability(make_capability(link, source, {kRxLevel})));
  LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source, -3.0, 1)));
  const Outcome<BatchOutcome> batch = fabric->ingest_batch(
      {level(link, source, -3.0, 2), level(link, source, -9.0, 1), level(link, source, -3.0, 3)});
  LQF_CHECK_STATUS_OK(batch.status());
  LQF_CHECK_EQ(batch.value().accepted, u64{2});
  LQF_CHECK_EQ(batch.value().rejected, u64{1});
  LQF_CHECK(batch.value().first_code == StatusCode::IdMismatch);
  LQF_CHECK(batch.value().first_reason == ReasonCode::EvidenceIdMismatch);
  const Outcome<BatchOutcome> undeclared = fabric->ingest_batch(
      {make_gauge(link, source, kSnr, 30.0, 1, kWall, Unit::Decibel)});
  LQF_CHECK(undeclared.value().first_reason == ReasonCode::CapabilityMissing);
}

LQF_TEST(contract, batches_that_arrive_together_are_all_counted) {
  const std::shared_ptr<Fabric> fabric = opened(in_memory());
  constexpr std::size_t kThreads = 8;
  constexpr u64 kRounds = 20000;
  std::vector<std::thread> threads;
  for (std::size_t index = 0; index < kThreads; ++index) {
    threads.emplace_back([&]() {
      for (u64 round = 0; round < kRounds; ++round) {
        (void)fabric->ingest_batch({});
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  LQF_CHECK_EQ(fabric->stats().ingest_batches, static_cast<u64>(kThreads) * kRounds);
}

// -------------------------------------------------------------------- limits

LQF_TEST(contract, the_source_limit_of_a_link_is_enforced_and_counted) {
  FabricConfig config = in_memory();
  config.limits.max_sources_per_link = 2;
  const std::shared_ptr<Fabric> fabric = opened(config);
  const LinkIdentity link = link_named("link-a");
  for (const char* name : {"src-a", "src-b", "src-c"}) {
    LQF_CHECK_STATUS_OK(
        fabric->declare_capability(make_capability(link, source_named(name), {kRxLevel, kSnr})));
  }
  LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source_named("src-a"), -3.0, 1)));
  LQF_CHECK_STATUS_OK(fabric->ingest(level(link, source_named("src-b"), -3.0, 1)));
  const Outcome<IngestOutcome> third = fabric->ingest(level(link, source_named("src-c"), -3.0, 1));
  LQF_CHECK(!third.ok());
  LQF_CHECK(third.status().code() == StatusCode::LimitExceeded);
  LQF_CHECK_EQ(fabric->stats().limit_rejections, u64{1});
  // A source that is already known may still open another stream.
  LQF_CHECK_STATUS_OK(fabric->ingest(
      make_gauge(link, source_named("src-a"), kSnr, 30.0, 1, kWall, Unit::Decibel)));
}

LQF_TEST(contract, the_policy_generation_limit_of_the_limits_is_applied) {
  FabricConfig config = in_memory();
  config.limits.max_policy_generations = 2;
  const std::shared_ptr<Fabric> fabric = opened(config);
  for (int round = 0; round < 5; ++round) {
    LQF_CHECK_STATUS_OK(fabric->publish_policy(default_policy_document()));
  }
  LQF_CHECK_EQ(fabric->policy_history().size(), std::size_t{2});
  LQF_CHECK_EQ(fabric->current_policy().generation.value(), u64{6});
}

LQF_TEST(contract, queries_beyond_the_limits_are_refused) {
  FabricConfig config = in_memory();
  config.limits.max_metrics_per_query = 2;
  config.limits.max_evidence_per_metric = 4;
  config.limits.max_inspection_entries = 16;
  const std::shared_ptr<Fabric> fabric = opened(config);
  QualityQuery many;
  many.link = link_named("link-a");
  many.metrics = {kRxLevel, kSnr, kErrors};
  LQF_CHECK(fabric->query(many).status().code() == StatusCode::LimitExceeded);
  LQF_CHECK(fabric->explain(many).status().code() == StatusCode::LimitExceeded);
  // What a request asks for by default stays usable under lower limits.
  QualityQuery plain;
  plain.link = many.link;
  LQF_CHECK_STATUS_OK(fabric->query(plain));
  LQF_CHECK_STATUS_OK(fabric->explain(plain));
  LQF_CHECK_STATUS_OK(fabric->inspect(InspectionFilter{}));
}

LQF_TEST(contract, an_as_of_instant_before_the_process_started_is_refused) {
  const std::shared_ptr<Fabric> fabric = opened(in_memory());
  WindowQuery window;
  window.link = link_named("link-a");
  window.assess_as_of = true;
  window.as_of_steady_nanos = -1;
  LQF_CHECK(fabric->window(window).status().code() == StatusCode::Invalid);
}

LQF_TEST(contract, a_recovery_bound_of_zero_bytes_is_refused_at_startup) {
  TempDir directory("zero-bytes");
  FabricConfig config = journaled(directory.file("state.lqf"), 1);
  config.journal.max_recovery_bytes = 0;
  const Outcome<std::shared_ptr<Fabric>> fabric = Fabric::open(config);
  LQF_CHECK(!fabric.ok());
  LQF_CHECK(fabric.status().code() == StatusCode::Invalid);
}
