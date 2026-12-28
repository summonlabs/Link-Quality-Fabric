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

// The field archive: limits hold for every kind of field, a failure ends the
// message, and a hostile count is not paid for with memory.

#include "harness.hpp"

#include <string>
#include <vector>

#include "lqf/persist/archive.hpp"
#include "lqf/persist/codec.hpp"
#include "lqf/runtime/config.hpp"

namespace lqf::contract {

// Counts how many elements a decoder creates.
struct Counted {
  Counted() { constructed += 1; }
  Counted(const Counted&) = default;
  Counted(Counted&&) = default;
  Counted& operator=(const Counted&) = default;
  Counted& operator=(Counted&&) = default;
  ~Counted() = default;

  u64 value{0};
  static inline std::size_t constructed = 0;
};

template <class Archive>
void visit_fields(Archive& archive, Counted& counted) {
  archive.field(counted.value);
}

}  // namespace lqf::contract

using namespace lqf;
using namespace lqf::test;

LQF_TEST(contract, codec_numbers_count_against_the_byte_limit) {
  CodecLimits limits;
  limits.max_total_bytes = 20;
  Writer writer(limits);
  writer.put_u64(1);
  writer.put_u64(2);
  LQF_CHECK(writer.ok());
  writer.put_u64(3);
  LQF_CHECK(writer.status().code() == StatusCode::LimitExceeded);
  // Nothing is appended behind the failure either.
  writer.put_u16(4);
  writer.put_f64(5.0);
  LQF_CHECK_EQ(writer.size(), std::size_t{16});
}

LQF_TEST(contract, codec_nothing_is_read_behind_a_failure) {
  const std::string bytes(32, '\1');
  Reader reader(bytes);
  reader.fail(StatusCode::Protocol, "the message is malformed");
  u16 narrow = 0;
  u32 middle = 0;
  u64 wide = 0;
  double number = 0.0;
  LQF_CHECK(!reader.get_u16(narrow));
  LQF_CHECK(!reader.get_u32(middle));
  LQF_CHECK(!reader.get_u64(wide));
  LQF_CHECK(!reader.get_f64(number));
  LQF_CHECK_EQ(reader.offset(), std::size_t{0});
}

LQF_TEST(contract, codec_a_list_grows_only_with_the_input_that_is_there) {
  CodecLimits limits;
  limits.max_items = 4096;
  Writer writer(limits);
  writer.put_u32(4000);
  for (u64 index = 0; index < 500; ++index) {
    writer.put_u64(index);
  }
  Reader reader(writer.buffer(), limits);
  Decoder decoder(reader, limits);
  std::vector<contract::Counted> list;
  contract::Counted::constructed = 0;
  decoder.field(list);
  LQF_CHECK(!decoder.ok());
  LQF_CHECK(contract::Counted::constructed < 600);
}

// A list the limits allow can be encoded, however small the other limits are.
LQF_TEST(contract, codec_every_list_the_limits_allow_fits) {
  FabricLimits limits;
  limits.max_evidence_batch = 8;
  limits.max_metrics_per_query = 8;
  limits.max_global_history = 8;
  LQF_CHECK_STATUS_OK(limits.validate());
  const std::size_t items = codec_limits_for(limits).max_items;
  LQF_CHECK(items >= limits.max_policy_rules);
  LQF_CHECK(items >= limits.max_bands_per_rule);
  LQF_CHECK(items >= limits.max_metrics_per_capability);
  LQF_CHECK(items >= limits.max_dedup_window);
}
