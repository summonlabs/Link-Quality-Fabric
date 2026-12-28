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

// The journal: whatever was accepted is recovered, damage in the middle never
// costs the intact records behind it, and the header says who wrote the file.

#include "harness.hpp"

#include <atomic>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "lqf/persist/journal.hpp"

using namespace lqf;
using namespace lqf::test;

namespace {

JournalConfig config_for(const std::string& path) {
  JournalConfig config;
  config.enabled = true;
  config.path = path;
  config.fsync_on_flush = false;
  return config;
}

ClockReading reading_at(i64 wall_nanos) {
  ClockReading reading;
  reading.wall_nanos = wall_nanos;
  return reading;
}

std::string read_bytes(const std::string& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream bytes;
  bytes << stream.rdbuf();
  return bytes.str();
}

void write_bytes(const std::string& path, const std::string& bytes) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

u64 number_at(const std::string& bytes, std::size_t offset, std::size_t width) {
  u64 value = 0;
  for (std::size_t index = 0; index < width; ++index) {
    value |= static_cast<u64>(static_cast<unsigned char>(bytes[offset + index])) << (index * 8U);
  }
  return value;
}

struct Recovered {
  std::vector<JournalRecord> records{};
  RecoveryReport report{};
};

Recovered recover(const std::string& path, const JournalConfig& config) {
  Recovered recovered;
  JournalReader reader;
  LQF_CHECK_STATUS_OK(reader.open(path, config));
  for (;;) {
    JournalRecord record;
    const Outcome<bool> more = reader.next(record);
    LQF_CHECK_STATUS_OK(more);
    if (!more.value()) {
      break;
    }
    recovered.records.push_back(record);
  }
  recovered.report = reader.report();
  return recovered;
}

// A journal of `count` small records.
void write_journal(const JournalConfig& config, u64 count) {
  BackgroundJournal journal(config);
  LQF_CHECK_STATUS_OK(journal.open(FabricEpoch(7), reading_at(1000)));
  for (u64 index = 0; index < count; ++index) {
    LQF_CHECK_STATUS_OK(
        journal.append(JournalRecordKind::Evidence, IngestOrdinal(index), std::string(40, 'e')));
  }
  LQF_CHECK_STATUS_OK(journal.stop());
}

// How a journal is looked at without being the runtime that owns it.
template <class Reader>
Outcome<RecoveryReport> inspect(Reader& reader, const JournalConfig& config) {
  if constexpr (requires { reader.open_for_inspection(config.path, config); }) {
    return reader.open_for_inspection(config.path, config);
  } else {
    return reader.open(config.path, config);
  }
}

}  // namespace

LQF_TEST(contract, journal_every_accepted_record_is_recovered) {
  const TempDir directory("contract-accepted");
  JournalConfig config = config_for(directory.file("state.lqf"));
  config.max_record_bytes = 256;
  std::vector<std::size_t> accepted;
  {
    BackgroundJournal journal(config);
    LQF_CHECK_STATUS_OK(journal.open(FabricEpoch(7), reading_at(1000)));
    // Every size around the limit; ordinals are only used up by accepted records.
    for (std::size_t size = 240; size <= 260; ++size) {
      const Status status = journal.append(JournalRecordKind::Evidence, IngestOrdinal(accepted.size()),
                                           std::string(size, 'x'));
      if (status.ok()) {
        accepted.push_back(size);
      } else {
        LQF_CHECK(status.code() == StatusCode::LimitExceeded);
      }
    }
    LQF_CHECK_STATUS_OK(
        journal.append(JournalRecordKind::Evidence, IngestOrdinal(accepted.size()), "last"));
    accepted.push_back(4);
    LQF_CHECK_STATUS_OK(journal.stop());
  }
  const Recovered recovered = recover(config.path, config);
  LQF_CHECK(!recovered.report.torn_tail);
  LQF_CHECK_EQ(recovered.records.size(), accepted.size());
  for (std::size_t index = 0; index < accepted.size(); ++index) {
    LQF_CHECK_EQ(recovered.records[index].body.size(), accepted[index]);
  }
}

LQF_TEST(contract, journal_a_snapshot_that_was_accepted_is_recovered) {
  for (std::size_t size = 244; size <= 256; ++size) {
    const TempDir directory("contract-snapshot");
    JournalConfig config = config_for(directory.file("state.lqf"));
    config.max_record_bytes = 256;
    Status compacted;
    {
      BackgroundJournal journal(config);
      LQF_CHECK_STATUS_OK(journal.open(FabricEpoch(7), reading_at(1000)));
      LQF_CHECK_STATUS_OK(journal.append(JournalRecordKind::Evidence, IngestOrdinal(0), "first"));
      compacted = journal.compact(IngestOrdinal(0), std::string(size, 's'));
      LQF_CHECK_STATUS_OK(journal.stop());
    }
    // Compacted or refused: in both cases the history is complete.
    const Recovered recovered = recover(config.path, config);
    LQF_CHECK(!recovered.report.torn_tail);
    LQF_CHECK_EQ(recovered.records.size(), std::size_t{1});
    LQF_CHECK_EQ(recovered.report.snapshot_loaded, compacted.ok());
  }
}

// One damaged byte in a length field must not cost the records behind it.
LQF_TEST(contract, journal_a_damaged_length_is_not_a_torn_tail) {
  const TempDir directory("contract-length");
  const JournalConfig config = config_for(directory.file("state.lqf"));
  write_journal(config, 5);
  const std::string intact = read_bytes(config.path);
  const std::size_t second{40 + 8 + number_at(intact, 40, 4)};
  // Above every limit, past the end of the file, and shorter than a record.
  for (const std::pair<std::size_t, char>& damage :
       {std::pair<std::size_t, char>{3, '\x7f'}, {1, '\x40'}, {0, '\x02'}}) {
    std::string damaged = intact;
    damaged[second + damage.first] = damage.second;
    write_bytes(config.path, damaged);
    const Recovered recovered = recover(config.path, config);
    LQF_CHECK_EQ(recovered.records.size(), std::size_t{1});
    LQF_CHECK(recovered.report.degraded);
    LQF_CHECK(!recovered.report.torn_tail);
  }
}

// The last record alone is a torn tail, as before.
LQF_TEST(contract, journal_a_damaged_last_record_is_a_torn_tail) {
  const TempDir directory("contract-tail");
  const JournalConfig config = config_for(directory.file("state.lqf"));
  write_journal(config, 3);
  std::string bytes = read_bytes(config.path);
  bytes.resize(bytes.size() - 5);
  write_bytes(config.path, bytes);
  const Recovered recovered = recover(config.path, config);
  LQF_CHECK_EQ(recovered.records.size(), std::size_t{2});
  LQF_CHECK(recovered.report.torn_tail);
  LQF_CHECK(!recovered.report.degraded);
}

LQF_TEST(contract, journal_a_history_of_exactly_the_limit_is_complete) {
  const TempDir directory("contract-limit");
  JournalConfig config = config_for(directory.file("state.lqf"));
  write_journal(config, 4);
  config.max_recovery_records = 4;
  const Recovered complete = recover(config.path, config);
  LQF_CHECK_EQ(complete.records.size(), std::size_t{4});
  LQF_CHECK(!complete.report.limit_reached);
  config.max_recovery_records = 3;
  LQF_CHECK(recover(config.path, config).report.limit_reached);
}

LQF_TEST(contract, journal_the_header_names_its_producer) {
  const TempDir directory("contract-header");
  const JournalConfig config = config_for(directory.file("state.lqf"));
  // Recovery comes first, as in the runtime, and creates the file.
  LQF_CHECK_EQ(recover(config.path, config).records.size(), std::size_t{0});
  {
    BackgroundJournal journal(config);
    LQF_CHECK_STATUS_OK(journal.open(FabricEpoch(77), reading_at(123456789)));
    LQF_CHECK_STATUS_OK(journal.append(JournalRecordKind::Evidence, IngestOrdinal(0), "first"));
    LQF_CHECK_STATUS_OK(journal.flush());
    const std::string bytes = read_bytes(config.path);
    LQF_CHECK_EQ(number_at(bytes, 16, 8), u64{77});
    LQF_CHECK_EQ(number_at(bytes, 24, 8), u64{123456789});
    LQF_CHECK_STATUS_OK(journal.compact(IngestOrdinal(0), "snapshot"));
    LQF_CHECK_STATUS_OK(journal.stop());
  }
  const std::string compacted = read_bytes(config.path);
  LQF_CHECK_EQ(number_at(compacted, 16, 8), u64{77});
  LQF_CHECK_EQ(number_at(compacted, 24, 8), u64{123456789});
  LQF_CHECK_EQ(recover(config.path, config).records.size(), std::size_t{1});
}

LQF_TEST(contract, journal_a_compaction_counts_what_it_wrote) {
  const TempDir directory("contract-count");
  const JournalConfig config = config_for(directory.file("state.lqf"));
  BackgroundJournal journal(config);
  LQF_CHECK_STATUS_OK(journal.open(FabricEpoch(7), reading_at(1000)));
  LQF_CHECK_STATUS_OK(journal.append(JournalRecordKind::Evidence, IngestOrdinal(0), "first"));
  LQF_CHECK_STATUS_OK(journal.flush());
  const u64 before = journal.stats().bytes_written;
  LQF_CHECK_STATUS_OK(journal.compact(IngestOrdinal(0), std::string(5000, 's')));
  LQF_CHECK_EQ(journal.stats().bytes_written - before, journal.file_size_bytes());
  LQF_CHECK_STATUS_OK(journal.stop());
}

LQF_TEST(contract, journal_a_failed_compaction_leaves_no_temporary_file) {
  const TempDir directory("contract-temporary");
  const JournalConfig config = config_for(directory.file("state.lqf"));
  BackgroundJournal journal(config);
  LQF_CHECK_STATUS_OK(journal.open(FabricEpoch(7), reading_at(1000)));
  LQF_CHECK_STATUS_OK(journal.append(JournalRecordKind::Evidence, IngestOrdinal(0), "first"));
  LQF_CHECK_STATUS_OK(journal.flush());
  {
    // On Windows an open reader keeps the journal from being replaced.
    std::ifstream reader(config.path, std::ios::binary);
    LQF_CHECK(reader.is_open());
    const Status compacted = journal.compact(IngestOrdinal(0), "snapshot");
    (void)compacted;
  }
  LQF_CHECK(!file_exists(config.path + ".tmp"));
  LQF_CHECK_STATUS_OK(journal.append(JournalRecordKind::Evidence, IngestOrdinal(1), "second"));
  LQF_CHECK_STATUS_OK(journal.stop());
}

LQF_TEST(contract, journal_two_threads_may_stop_it) {
  for (int round = 0; round < 200; ++round) {
    const TempDir directory("contract-stop");
    BackgroundJournal journal(config_for(directory.file("state.lqf")));
    LQF_CHECK_STATUS_OK(journal.open(FabricEpoch(7), reading_at(1000)));
    LQF_CHECK_STATUS_OK(journal.append(JournalRecordKind::Evidence, IngestOrdinal(0), "first"));
    std::atomic<int> ready{0};
    std::vector<Status> stopped(2);
    std::vector<std::thread> threads;
    for (std::size_t index = 0; index < stopped.size(); ++index) {
      threads.emplace_back([&, index]() {
        ready.fetch_add(1);
        while (ready.load() < 2) {
        }
        stopped[index] = journal.stop();
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    LQF_CHECK_STATUS_OK(stopped[0]);
    LQF_CHECK_STATUS_OK(stopped[1]);
    LQF_CHECK_EQ(journal.stats().records_written, u64{1});
  }
}

// Records arrive faster than they are written for as long as the flush runs.
LQF_TEST(contract, journal_a_flush_ends_while_records_arrive) {
  const TempDir directory("contract-flush");
  JournalConfig config = config_for(directory.file("state.lqf"));
  config.max_queue_depth = 4096;
  BackgroundJournal journal(config);
  LQF_CHECK_STATUS_OK(journal.open(FabricEpoch(7), reading_at(1000)));
  std::atomic<bool> flushed{false};
  std::atomic<u64> refused{0};
  std::thread producer([&]() {
    u64 ordinal = 0;
    while (!flushed.load()) {
      if (journal.append(JournalRecordKind::Evidence, IngestOrdinal(ordinal), std::string(8192, 'e'))
              .ok()) {
        ordinal += 1;
      } else {
        refused.fetch_add(1);
      }
    }
  });
  while (refused.load() == 0) {
    std::this_thread::yield();
  }
  const Status status = journal.flush();
  flushed.store(true);
  producer.join();
  LQF_CHECK_STATUS_OK(status);
  LQF_CHECK_STATUS_OK(journal.stop());
}

// Looking at a journal leaves it, and everything beside it, as it is.
LQF_TEST(contract, journal_an_inspection_changes_nothing) {
  const TempDir directory("contract-inspection");
  const JournalConfig config = config_for(directory.file("state.lqf"));
  JournalReader reader;
  LQF_CHECK(inspect(reader, config).status().code() == StatusCode::NotFound);
  LQF_CHECK(!file_exists(config.path));

  write_bytes(config.path, "");
  Outcome<RecoveryReport> empty = inspect(reader, config);
  LQF_CHECK_STATUS_OK(empty);
  LQF_CHECK(empty.value().header_valid);
  JournalRecord record;
  LQF_CHECK(!reader.next(record).value());
  reader.close();
  LQF_CHECK_EQ(read_bytes(config.path).size(), std::size_t{0});

  write_bytes(config.path, "");
  write_journal(config, 3);
  std::string bytes = read_bytes(config.path);
  bytes.resize(bytes.size() - 5);
  write_bytes(config.path, bytes);
  write_bytes(config.path + ".tmp", "a compaction that runs right now");
  LQF_CHECK_STATUS_OK(inspect(reader, config));
  std::size_t records = 0;
  while (reader.next(record).value()) {
    records += 1;
  }
  LQF_CHECK_EQ(records, std::size_t{2});
  LQF_CHECK(reader.report().torn_tail);
  LQF_CHECK(reader.repair_torn_tail().code() == StatusCode::Refused);
  reader.close();
  LQF_CHECK(read_bytes(config.path) == bytes);
  LQF_CHECK(file_exists(config.path + ".tmp"));
}
