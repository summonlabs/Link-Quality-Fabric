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

#include "lqf/persist/journal.hpp"

#include <cerrno>
#include <algorithm>
#include <cstring>
#include <string_view>

#include "lqf/core/hash.hpp"
#include "lqf/core/text.hpp"
#include "lqf/persist/archive.hpp"
#include "lqf/persist/codec.hpp"
#include "lqf/version.hpp"

#if defined(_WIN32)
#include <io.h>
#include <share.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace lqf {
namespace {

constexpr char kMagic[8] = {'L', 'Q', 'F', 'J', 'R', 'N', 'L', '1'};
constexpr std::size_t kFileHeaderBytes = 40;
constexpr std::size_t kRecordHeaderBytes = 8;
constexpr std::size_t kRecordPrefixBytes = 9;  // ordinal + kind

void encode_u32(unsigned char* out, u32 value) {
  out[0] = static_cast<unsigned char>(value & 0xFFU);
  out[1] = static_cast<unsigned char>((value >> 8U) & 0xFFU);
  out[2] = static_cast<unsigned char>((value >> 16U) & 0xFFU);
  out[3] = static_cast<unsigned char>((value >> 24U) & 0xFFU);
}

u32 decode_u32(const unsigned char* in) {
  return static_cast<u32>(in[0]) | (static_cast<u32>(in[1]) << 8U) |
         (static_cast<u32>(in[2]) << 16U) | (static_cast<u32>(in[3]) << 24U);
}

void encode_u64(unsigned char* out, u64 value) {
  for (std::size_t index = 0; index < 8; ++index) {
    out[index] = static_cast<unsigned char>((value >> (index * 8U)) & 0xFFU);
  }
}

u64 decode_u64(const unsigned char* in) {
  u64 value = 0;
  for (std::size_t index = 0; index < 8; ++index) {
    value |= static_cast<u64>(in[index]) << (index * 8U);
  }
  return value;
}

std::FILE* open_file(const std::string& path, const char* mode) {
#if defined(_WIN32)
  return _fsopen(path.c_str(), mode, _SH_DENYNO);
#else
  return std::fopen(path.c_str(), mode);
#endif
}

// Opens a file for update and creates it only when it does not exist. A journal
// that cannot be opened at the moment must never be replaced by an empty one.
std::FILE* open_or_create(const std::string& path) {
  errno = 0;
  std::FILE* file = open_file(path, "r+b");
  if (file == nullptr && errno == ENOENT) {
    file = open_file(path, "w+bx");
  }
  return file;
}

#if !defined(_WIN32)
// A rename is durable once the directory that holds the name is flushed.
bool sync_directory_of(const std::string& path) {
  const std::size_t slash = path.find_last_of('/');
  const std::string directory =
      slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
  const int descriptor = ::open(directory.c_str(), O_RDONLY);
  if (descriptor < 0) {
    return false;
  }
  const bool synced = ::fsync(descriptor) == 0;
  ::close(descriptor);
  return synced;
}
#endif

int seek_file(std::FILE* file, i64 offset, int origin) {
#if defined(_WIN32)
  return _fseeki64(file, offset, origin);
#else
  return fseeko(file, static_cast<off_t>(offset), origin);
#endif
}

i64 tell_file(std::FILE* file) {
#if defined(_WIN32)
  return _ftelli64(file);
#else
  return static_cast<i64>(ftello(file));
#endif
}

Status sync_file(std::FILE* file, bool durable) {
  if (std::fflush(file) != 0) {
    return Status::error(StatusCode::Io, "flush failed");
  }
  if (!durable) {
    return Status::success();
  }
#if defined(_WIN32)
  if (_commit(_fileno(file)) != 0) {
    return Status::error(StatusCode::Io, "commit failed");
  }
#else
  if (fsync(fileno(file)) != 0) {
    return Status::error(StatusCode::Io, "fsync failed");
  }
#endif
  return Status::success();
}

std::string build_file_header(u64 producer_epoch, i64 created_wall_nanos) {
  std::string header(kFileHeaderBytes, '\0');
  std::memcpy(header.data(), kMagic, sizeof(kMagic));
  encode_u32(reinterpret_cast<unsigned char*>(header.data()) + 8, LQF_JOURNAL_FORMAT_VERSION);
  encode_u32(reinterpret_cast<unsigned char*>(header.data()) + 12, 0);
  encode_u64(reinterpret_cast<unsigned char*>(header.data()) + 16, producer_epoch);
  encode_u64(reinterpret_cast<unsigned char*>(header.data()) + 24,
             static_cast<u64>(created_wall_nanos));
  const u32 crc = crc32c(header.data(), 32);
  encode_u32(reinterpret_cast<unsigned char*>(header.data()) + 32, crc);
  encode_u32(reinterpret_cast<unsigned char*>(header.data()) + 36, 0);
  return header;
}

Status validate_file_header(const std::string& header, u64& producer_epoch) {
  if (header.size() != kFileHeaderBytes) {
    return Status::error(StatusCode::Corrupt, "journal header is truncated");
  }
  if (std::memcmp(header.data(), kMagic, sizeof(kMagic)) != 0) {
    return Status::error(StatusCode::Corrupt, "journal magic does not match");
  }
  const auto* bytes = reinterpret_cast<const unsigned char*>(header.data());
  const u32 version = decode_u32(bytes + 8);
  if (version != LQF_JOURNAL_FORMAT_VERSION) {
    return Status::error(StatusCode::Unsupported,
                         "journal format version " + text::format_u64(version) +
                             " is not supported by this build");
  }
  if (decode_u32(bytes + 32) != crc32c(header.data(), 32)) {
    return Status::error(StatusCode::Corrupt, "journal header checksum does not match");
  }
  producer_epoch = decode_u64(bytes + 16);
  return Status::success();
}

std::string encode_record_bytes(const JournalRecord& record) {
  std::string payload;
  payload.resize(kRecordPrefixBytes);
  encode_u64(reinterpret_cast<unsigned char*>(payload.data()), record.ordinal.value());
  payload[kRecordPrefixBytes - 1] = static_cast<char>(record.kind);
  payload.append(record.body);

  std::string out;
  out.resize(kRecordHeaderBytes);
  encode_u32(reinterpret_cast<unsigned char*>(out.data()),
             static_cast<u32>(payload.size()));
  encode_u32(reinterpret_cast<unsigned char*>(out.data()) + 4, crc32c(payload));
  out.append(payload);
  return out;
}

}  // namespace

const char* to_string(JournalRecordKind kind) noexcept {
  switch (kind) {
    case JournalRecordKind::Capability: return "capability";
    case JournalRecordKind::Policy: return "policy";
    case JournalRecordKind::LinkObserved: return "link-observed";
    case JournalRecordKind::LinkGenerationAdvanced: return "link-generation-advanced";
    case JournalRecordKind::Evidence: return "evidence";
    case JournalRecordKind::Snapshot: return "snapshot";
    case JournalRecordKind::DedupWindow: return "dedup-window";
    case JournalRecordKind::Count: break;
  }
  return "invalid";
}

Status parse_journal_record_kind(u8 raw, JournalRecordKind& out) {
  if (raw == 0 || raw >= static_cast<u8>(JournalRecordKind::Count)) {
    return Status::error(StatusCode::Protocol, "journal record kind is out of range");
  }
  out = static_cast<JournalRecordKind>(raw);
  return Status::success();
}

Status encode_record_bundle(const std::vector<JournalRecord>& records, std::string& out,
                            std::size_t max_bytes) {
  CodecLimits limits;
  limits.max_items = 1U << 20U;
  limits.max_string_bytes = 1U << 20U;
  limits.max_total_bytes = max_bytes;
  Writer writer(limits);
  if (records.size() > 0xFFFFFFFFULL) {
    return Status::error(StatusCode::LimitExceeded, "record bundle count does not fit");
  }
  writer.put_u32(static_cast<u32>(records.size()));
  for (const JournalRecord& record : records) {
    writer.put_u64(record.ordinal.value());
    writer.put_u8(static_cast<u8>(record.kind));
    writer.put_bytes(record.body);
    if (!writer.ok()) {
      return writer.status();
    }
  }
  if (!writer.ok()) {
    return writer.status();
  }
  out = writer.release();
  return Status::success();
}

Status decode_record_bundle(std::string_view body, std::vector<JournalRecord>& out,
                            std::size_t max_records, std::size_t max_bytes) {
  CodecLimits limits;
  limits.max_items = 1U << 20U;
  limits.max_string_bytes = 1U << 20U;
  limits.max_total_bytes = max_bytes;
  Reader reader(body, limits);
  u32 count = 0;
  if (!reader.get_u32(count)) {
    return reader.status();
  }
  if (count > max_records) {
    return Status::error(StatusCode::LimitExceeded, "record bundle exceeds the record limit");
  }
  out.clear();
  for (u32 index = 0; index < count; ++index) {
    JournalRecord record;
    u64 ordinal = 0;
    u8 kind = 0;
    if (!reader.get_u64(ordinal) || !reader.get_u8(kind)) {
      return reader.status();
    }
    const Status kind_status = parse_journal_record_kind(kind, record.kind);
    if (!kind_status.ok()) {
      return kind_status;
    }
    record.ordinal = IngestOrdinal(ordinal);
    std::string payload;
    u32 length = 0;
    if (!reader.get_u32(length)) {
      return reader.status();
    }
    if (length > max_bytes) {
      return Status::error(StatusCode::LimitExceeded, "record body exceeds the byte limit");
    }
    if (!reader.get_bytes(payload, length)) {
      return reader.status();
    }
    record.body = std::move(payload);
    out.push_back(std::move(record));
  }
  if (!reader.empty()) {
    return Status::error(StatusCode::Protocol, "record bundle has trailing bytes");
  }
  return Status::success();
}

JournalReader::~JournalReader() { close(); }

void JournalReader::begin(const std::string& path, const JournalConfig& config) {
  close();
  path_ = path;
  config_ = config;
  report_ = RecoveryReport{};
  last_good_offset_ = 0;
  have_ordinal_ = false;
  expected_ordinal_ = 0;
  reached_end_ = false;
  read_only_ = false;
}

Outcome<RecoveryReport> JournalReader::open_for_inspection(const std::string& path,
                                                          const JournalConfig& config) {
  begin(path, config);
  read_only_ = true;
  errno = 0;
  file_ = open_file(path, "rb");
  if (file_ == nullptr) {
    return errno == ENOENT
               ? Status::error(StatusCode::NotFound, "there is no journal at " + path)
               : Status::error(StatusCode::Io, "the journal could not be opened for reading");
  }
  report_.opened = true;
  return read_header();
}

Outcome<RecoveryReport> JournalReader::open(const std::string& path, const JournalConfig& config) {
  begin(path, config);
  const std::string temporary = path + ".tmp";
  if (file_exists(temporary)) {
    const Status removed = remove_file(temporary);
    report_.temp_discarded = true;
    if (!removed.ok()) {
      return Status::error(StatusCode::Io,
                           "an interrupted compaction left a temporary file that could not be "
                           "removed: " + removed.message());
    }
  }

  file_ = open_or_create(path);
  if (file_ == nullptr) {
    return Status::error(StatusCode::Io, "journal file could not be opened for recovery");
  }
  report_.opened = true;
  return read_header();
}

Outcome<RecoveryReport> JournalReader::read_header() {

  std::string header(kFileHeaderBytes, '\0');
  const std::size_t read = std::fread(header.data(), 1, kFileHeaderBytes, file_);
  if (std::ferror(file_) != 0) {
    return Status::error(StatusCode::Io, "the journal header could not be read");
  }
  if (read == 0 && read_only_) {
    // An empty file is initialised by the runtime, not by an inspection.
    report_.header_valid = true;
    report_.detail = "the journal is empty";
    reached_end_ = true;
    return report_;
  }
  if (read == 0) {
    // A zero length file is an uninitialised journal, not a corrupt one.
    (void)seek_file(file_, 0, SEEK_SET);
    const std::string fresh = build_file_header(0, 0);
    if (std::fwrite(fresh.data(), 1, fresh.size(), file_) != fresh.size()) {
      return Status::error(StatusCode::Io, "journal header could not be written");
    }
    const Status synced = sync_file(file_, true);
    if (!synced.ok()) {
      return synced;
    }
    report_.header_valid = true;
    last_good_offset_ = static_cast<i64>(kFileHeaderBytes);
    reached_end_ = true;
    return report_;
  }
  if (read < kFileHeaderBytes) {
    report_.torn_tail = true;
    report_.detail = "journal header is truncated";
    report_.bytes_discarded = kFileHeaderBytes - read;
    report_.first_bad_offset = 0;
    return Status::error(StatusCode::Corrupt, "journal header is truncated");
  }
  u64 producer_epoch = 0;
  const Status header_status = validate_file_header(header, producer_epoch);
  if (!header_status.ok()) {
    report_.status = header_status;
    report_.detail = header_status.message();
    return header_status;
  }
  report_.header_valid = true;
  last_good_offset_ = static_cast<i64>(kFileHeaderBytes);
  return report_;
}

void JournalReader::stop_at_damage(const char* torn, const char* followed) {
  report_.first_bad_offset = static_cast<u64>(last_good_offset_);
  if (intact_record_follows(last_good_offset_ + 1)) {
    report_.degraded = true;
    report_.detail = followed;
  } else {
    report_.torn_tail = true;
    report_.detail = torn;
  }
  reached_end_ = true;
}

Outcome<bool> JournalReader::next(JournalRecord& out) {
  if (file_ == nullptr) {
    return Status::error(StatusCode::Unavailable, "journal reader is not open");
  }
  if (reached_end_) {
    return false;
  }
  unsigned char header[kRecordHeaderBytes];
  const std::size_t got = std::fread(header, 1, kRecordHeaderBytes, file_);
  if (std::ferror(file_) != 0) {
    // Not a torn tail: what could not be read may be intact and must not be cut.
    return Status::error(StatusCode::Io, "a journal record could not be read");
  }
  if (got == 0 && std::feof(file_) != 0) {
    reached_end_ = true;
    return false;
  }
  if (report_.records_read >= config_.max_recovery_records ||
      report_.bytes_read >= config_.max_recovery_bytes) {
    report_.limit_reached = true;
    report_.detail = "recovery stopped at the configured record or byte limit";
    reached_end_ = true;
    return false;
  }
  if (got < kRecordHeaderBytes) {
    report_.torn_tail = true;
    report_.first_bad_offset = static_cast<u64>(last_good_offset_);
    report_.detail = "a record header is truncated at the end of the journal";
    reached_end_ = true;
    return false;
  }
  const u32 payload_length = decode_u32(header);
  const u32 expected_crc = decode_u32(header + 4);
  // Records written before the prefix counted against the limit may exceed it by
  // the size of the prefix.
  if (payload_length < kRecordPrefixBytes ||
      payload_length > config_.max_record_bytes + kRecordPrefixBytes) {
    stop_at_damage("a record length is outside the permitted range",
                   "a record length is outside the permitted range and intact records follow it");
    return false;
  }

  std::string payload;
  payload.resize(payload_length);
  const std::size_t payload_read = std::fread(payload.data(), 1, payload_length, file_);
  if (std::ferror(file_) != 0) {
    return Status::error(StatusCode::Io, "a journal record could not be read");
  }
  if (payload_read < payload_length) {
    stop_at_damage("a record body is truncated at the end of the journal",
                   "a record length reaches past the journal and intact records follow it");
    return false;
  }
  if (crc32c(payload) != expected_crc) {
    stop_at_damage("a record checksum does not match at the end of the journal",
                   "a record checksum does not match and intact records follow it");
    return false;
  }

  const auto* bytes = reinterpret_cast<const unsigned char*>(payload.data());
  const u64 ordinal = decode_u64(bytes);
  JournalRecordKind kind = JournalRecordKind::Evidence;
  const Status kind_status = parse_journal_record_kind(bytes[8], kind);
  if (!kind_status.ok()) {
    report_.degraded = true;
    report_.first_bad_offset = static_cast<u64>(last_good_offset_);
    report_.detail = "a record kind is not recognised; recovery stopped conservatively";
    reached_end_ = true;
    return false;
  }
  if (have_ordinal_ && ordinal <= expected_ordinal_ - 1U) {
    report_.degraded = true;
    report_.first_bad_offset = static_cast<u64>(last_good_offset_);
    report_.detail = "journal ordinals are not strictly increasing; recovery stopped";
    reached_end_ = true;
    return false;
  }
  if (have_ordinal_ && ordinal != expected_ordinal_) {
    report_.degraded = true;
    report_.first_bad_offset = static_cast<u64>(last_good_offset_);
    report_.detail = "journal ordinals have a gap; recovery stopped conservatively";
    reached_end_ = true;
    return false;
  }

  out.kind = kind;
  out.ordinal = IngestOrdinal(ordinal);
  out.body = payload.substr(kRecordPrefixBytes);

  last_good_offset_ += static_cast<i64>(kRecordHeaderBytes + payload_length);
  report_.records_read += 1;
  report_.bytes_read += kRecordHeaderBytes + payload_length;
  have_ordinal_ = true;
  expected_ordinal_ = ordinal + 1U;
  if (kind == JournalRecordKind::Snapshot) {
    report_.snapshot_loaded = true;
  }
  return true;
}

bool JournalReader::intact_record_follows(i64 from_offset) {
  if (file_ == nullptr || from_offset < 0) {
    return false;
  }
  if (seek_file(file_, from_offset, SEEK_SET) != 0) {
    return false;
  }
  std::string buffer;
  const std::size_t chunk = 1U << 16U;
  std::vector<char> raw(chunk);
  std::size_t total = 0;
  while (total < config_.max_recovery_bytes) {
    const std::size_t read = std::fread(raw.data(), 1, chunk, file_);
    if (read == 0) {
      break;
    }
    buffer.append(raw.data(), read);
    total += read;
  }
  if (buffer.size() < kRecordHeaderBytes) {
    return false;
  }
  const auto* bytes = reinterpret_cast<const unsigned char*>(buffer.data());
  for (std::size_t offset = 0; offset + kRecordHeaderBytes <= buffer.size(); ++offset) {
    const u32 length = decode_u32(bytes + offset);
    const u32 crc = decode_u32(bytes + offset + 4);
    if (length < kRecordPrefixBytes || length > config_.max_record_bytes + kRecordPrefixBytes) {
      continue;
    }
    if (offset + kRecordHeaderBytes + length > buffer.size()) {
      continue;
    }
    if (crc32c(std::string_view(buffer.data() + offset + kRecordHeaderBytes, length)) == crc) {
      return true;
    }
  }
  return false;
}

Status JournalReader::repair_torn_tail() {
  if (file_ == nullptr) {
    return Status::error(StatusCode::Unavailable, "journal reader is not open");
  }
  if (read_only_) {
    return Status::error(StatusCode::Refused, "a journal opened for inspection is not repaired");
  }
  if (!report_.torn_tail) {
    return Status::error(StatusCode::Refused,
                         "the journal tail is intact; no repair is performed");
  }
  Outcome<u64> size = file_size_bytes(path_);
  if (!size.ok()) {
    return size.status();
  }
  const u64 truncated = size.value() > static_cast<u64>(last_good_offset_)
                            ? size.value() - static_cast<u64>(last_good_offset_)
                            : 0;
  if (std::fflush(file_) != 0) {
    return Status::error(StatusCode::Io, "journal flush before repair failed");
  }
#if defined(_WIN32)
  if (_chsize_s(_fileno(file_), last_good_offset_) != 0) {
    return Status::error(StatusCode::Io, "journal could not be truncated to the last good record");
  }
#else
  if (ftruncate(fileno(file_), static_cast<off_t>(last_good_offset_)) != 0) {
    return Status::error(StatusCode::Io, "journal could not be truncated to the last good record");
  }
#endif
  const Status synced = sync_file(file_, true);
  if (!synced.ok()) {
    return synced;
  }
  report_.bytes_discarded = truncated;
  report_.truncated_file = true;
  report_.detail.append(report_.detail.empty() ? "" : "; ");
  report_.detail.append("the damaged tail was truncated to the last verified record");
  return Status::success();
}

void JournalReader::close() {
  if (file_ != nullptr) {
    std::fclose(file_);
    file_ = nullptr;
  }
}

BackgroundJournal::BackgroundJournal(JournalConfig config) : config_(std::move(config)) {}

BackgroundJournal::~BackgroundJournal() {
  const Status status = stop();
  (void)status;
}

Status BackgroundJournal::open(FabricEpoch epoch, const ClockReading& now) {
  if (!config_.enabled) {
    return Status::error(StatusCode::Refused, "the journal is disabled by configuration");
  }
  std::unique_lock<std::mutex> lock(queue_mutex_);
  if (open_) {
    return Status::error(StatusCode::Busy, "the journal is already open");
  }
  const std::string temporary = config_.path + ".tmp";
  if (file_exists(temporary)) {
    const Status removed = remove_file(temporary);
    if (!removed.ok()) {
      return removed;
    }
  }
  file_ = open_or_create(config_.path);
  if (file_ == nullptr) {
    return Status::error(StatusCode::Io, "journal file could not be opened for append");
  }
  const i64 position = seek_file(file_, 0, SEEK_END) == 0 ? tell_file(file_) : i64{-1};
  if (position < 0) {
    std::fclose(file_);
    file_ = nullptr;
    return Status::error(StatusCode::Io, "the end of the journal could not be found");
  }
  header_epoch_ = epoch.value();
  header_created_nanos_ = now.wall_nanos;
  if (position > static_cast<i64>(kFileHeaderBytes)) {
    std::string header(kFileHeaderBytes, '\0');
    if (seek_file(file_, 0, SEEK_SET) == 0 &&
        std::fread(header.data(), 1, kFileHeaderBytes, file_) == kFileHeaderBytes) {
      header_epoch_ = decode_u64(reinterpret_cast<const unsigned char*>(header.data()) + 16);
      header_created_nanos_ =
          static_cast<i64>(decode_u64(reinterpret_cast<const unsigned char*>(header.data()) + 24));
    }
    if (seek_file(file_, 0, SEEK_END) != 0) {
      std::fclose(file_);
      file_ = nullptr;
      return Status::error(StatusCode::Io, "the end of the journal could not be found");
    }
  } else {
    // No record yet: recovery wrote at most a header that names no producer.
    (void)seek_file(file_, 0, SEEK_SET);
    const std::string header = build_file_header(epoch.value(), now.wall_nanos);
    if (std::fwrite(header.data(), 1, header.size(), file_) != header.size()) {
      std::fclose(file_);
      file_ = nullptr;
      return Status::error(StatusCode::Io, "journal header could not be written");
    }
    const Status synced = sync_file(file_, config_.fsync_on_flush);
    if (!synced.ok()) {
      std::fclose(file_);
      file_ = nullptr;
      return synced;
    }
  }
  open_ = true;
  accepting_ = true;
  stopping_ = false;
  failed_ = false;
  failure_ = Status::success();
  stats_.open = true;
  writer_ = std::thread([this]() { writer_loop(); });
  (void)config_.overflow;
  return Status::success();
}

void BackgroundJournal::writer_loop() {
  for (;;) {
    JournalRecord record;
    {
      std::unique_lock<std::mutex> lock(queue_mutex_);
      queue_cv_.wait(lock, [this]() {
        return (!queue_.empty() && !writer_paused_) || stopping_ || failed_;
      });
      if (writer_paused_) {
        // A compaction holds the file, also while the journal is being stopped.
        queue_cv_.wait(lock, [this]() { return !writer_paused_; });
        continue;
      }
      if (queue_.empty()) {
        if (stopping_ || failed_) {
          break;
        }
        continue;
      }
      record = std::move(queue_.front());
      queue_.pop_front();
      writing_ = true;
    }

    Status write_status = Status::success();
    if (file_ == nullptr) {
      write_status = Status::error(StatusCode::Unavailable, "journal file is not open");
    } else {
      const std::string encoded = encode_record_bytes(record);
      if (std::fwrite(encoded.data(), 1, encoded.size(), file_) != encoded.size()) {
        write_status = Status::error(StatusCode::Io, "journal record could not be written");
      }
    }

    {
      std::unique_lock<std::mutex> lock(queue_mutex_);
      writing_ = false;
      if (write_status.ok()) {
        stats_.records_written += 1;
        stats_.bytes_written += kRecordHeaderBytes + kRecordPrefixBytes + record.body.size();
        last_ordinal_written_ = record.ordinal.value();
        expected_ordinal_ = record.ordinal.value() + 1U;
        has_expected_ordinal_ = true;
      } else {
        failed_ = true;
        failure_ = write_status;
        // The record that could not be written is lost as well.
        stats_.records_dropped += queue_.size() + 1U;
        queue_.clear();
      }
      stats_.queue_depth = queue_.size();
      idle_cv_.notify_all();
      queue_cv_.notify_all();
    }
  }

  if (file_ != nullptr) {
    const Status synced = sync_file(file_, config_.fsync_on_flush);
    if (!synced.ok()) {
      std::unique_lock<std::mutex> lock(queue_mutex_);
      failed_ = true;
      failure_ = synced;
    }
  }
  {
    std::unique_lock<std::mutex> lock(queue_mutex_);
    writing_ = false;
    stats_.queue_depth = queue_.size();
    idle_cv_.notify_all();
  }
}

Status BackgroundJournal::append(JournalRecordKind kind, IngestOrdinal ordinal, std::string body) {
  if (!config_.enabled) {
    return Status::error(StatusCode::Refused, "the journal is disabled by configuration");
  }
  // Ordinal and kind belong to the record: the reader counts them, and a record
  // above its limit would end the next recovery.
  if (body.size() + kRecordPrefixBytes > config_.max_record_bytes) {
    return Status::error(StatusCode::LimitExceeded, "journal record exceeds the record limit");
  }
  locks::SharedLock compaction(compaction_mutex_);
  std::unique_lock<std::mutex> lock(queue_mutex_);
  if (!open_ || !accepting_) {
    return Status::error(StatusCode::Unavailable, "the journal is not accepting records");
  }
  if (failed_) {
    return failure_;
  }
  if (queue_.size() >= config_.max_queue_depth) {
    stats_.rejected_appends += 1;
    return Status::error(StatusCode::Busy, "journal queue is full; the record was refused");
  }
  if (has_enqueued_ordinal_ && ordinal.value() != last_enqueued_ordinal_ + 1U) {
    return Status::error(StatusCode::Internal,
                         "journal ordinals must increase by exactly one; the record was refused");
  }
  last_enqueued_ordinal_ = ordinal.value();
  has_enqueued_ordinal_ = true;
  JournalRecord record;
  record.kind = kind;
  record.ordinal = ordinal;
  record.body = std::move(body);
  queue_.push_back(std::move(record));
  stats_.queue_depth = queue_.size();
  stats_.queue_high_water = std::max(stats_.queue_high_water, stats_.queue_depth);
  lock.unlock();
  queue_cv_.notify_all();
  return Status::success();
}

Status BackgroundJournal::flush() {
  if (!config_.enabled) {
    return Status::error(StatusCode::Refused, "the journal is disabled by configuration");
  }
  locks::SharedLock compaction(compaction_mutex_);
  std::unique_lock<std::mutex> lock(queue_mutex_);
  // Everything appended up to now, not an empty queue: with records arriving
  // faster than they are written the queue never gets empty.
  const u64 newest = last_enqueued_ordinal_;
  idle_cv_.wait(lock, [this, newest]() {
    return (queue_.empty() && !writing_) || (has_expected_ordinal_ && expected_ordinal_ > newest) ||
           failed_ || !open_;
  });
  if (!open_) {
    return Status::error(StatusCode::Unavailable, "the journal is not open");
  }
  if (failed_) {
    return failure_;
  }
  if (file_ != nullptr) {
    const Status synced = sync_file(file_, config_.fsync_on_flush);
    if (!synced.ok()) {
      failed_ = true;
      failure_ = synced;
      return synced;
    }
  }
  stats_.flushes += 1;
  return Status::success();
}

Status BackgroundJournal::compact(IngestOrdinal snapshot_ordinal, std::string snapshot_body) {
  if (!config_.enabled) {
    return Status::error(StatusCode::Refused, "the journal is disabled by configuration");
  }
  if (snapshot_body.size() + kRecordPrefixBytes > config_.max_record_bytes) {
    return Status::error(StatusCode::LimitExceeded,
                         "snapshot exceeds the journal record limit; compaction refused");
  }
  locks::UniqueLock compaction(compaction_mutex_);
  {
    std::unique_lock<std::mutex> lock(queue_mutex_);
    idle_cv_.wait(lock, [this]() {
      return (queue_.empty() && !writing_) || failed_ || !open_ || stopping_;
    });
    if (!open_ || stopping_) {
      // The writer may be gone already, and stop() closes the file.
      return Status::error(StatusCode::Unavailable, "the journal is not open");
    }
    if (failed_) {
      return failure_;
    }
    if (has_expected_ordinal_ && expected_ordinal_ > snapshot_ordinal.value() + 1U) {
      return Status::error(StatusCode::Internal,
                           "compaction was requested for an ordinal that is already superseded");
    }
    writer_paused_ = true;
  }

  const std::string temporary = config_.path + ".tmp";
  Status status = Status::success();
  u64 written_bytes = 0;
  if (file_ != nullptr) {
    std::fclose(file_);
    file_ = nullptr;
  }
  std::FILE* fresh = open_file(temporary, "wb");
  if (fresh == nullptr) {
    status = Status::error(StatusCode::Io, "compaction temporary file could not be created");
  } else {
    const std::string header = build_file_header(header_epoch_, header_created_nanos_);
    if (std::fwrite(header.data(), 1, header.size(), fresh) != header.size()) {
      status = Status::error(StatusCode::Io, "compaction header could not be written");
    }
    if (status.ok()) {
      JournalRecord record;
      record.kind = JournalRecordKind::Snapshot;
      record.ordinal = snapshot_ordinal;
      record.body = std::move(snapshot_body);
      const std::string encoded = encode_record_bytes(record);
      written_bytes = kFileHeaderBytes + encoded.size();
      if (std::fwrite(encoded.data(), 1, encoded.size(), fresh) != encoded.size()) {
        status = Status::error(StatusCode::Io, "compaction snapshot could not be written");
      }
    }
    if (status.ok()) {
      status = sync_file(fresh, config_.fsync_on_flush);
    }
    if (std::fclose(fresh) != 0 && status.ok()) {
      status = Status::error(StatusCode::Io, "compaction temporary file could not be closed");
    }
  }
  if (status.ok()) {
    status = replace_file_atomically(temporary, config_.path);
  }
  if (!status.ok() && fresh != nullptr) {
    (void)std::remove(temporary.c_str());
  }
  // Statistics and ordinals are read under the queue lock.
  std::unique_lock<std::mutex> lock(queue_mutex_);
  if (status.ok()) {
    file_ = open_file(config_.path, "r+b");
    if (file_ == nullptr) {
      status = Status::error(StatusCode::Io, "journal could not be reopened after compaction");
    } else {
      (void)seek_file(file_, 0, SEEK_END);
      stats_.compactions += 1;
      stats_.bytes_written += written_bytes;
      last_ordinal_written_ = snapshot_ordinal.value();
      expected_ordinal_ = snapshot_ordinal.value() + 1U;
      has_expected_ordinal_ = true;
      last_enqueued_ordinal_ = snapshot_ordinal.value();
      has_enqueued_ordinal_ = true;
    }
  }
  if (!status.ok() && file_ == nullptr) {
    file_ = open_file(config_.path, "r+b");
    // The journal is untouched by a failed compaction and is reopened for
    // append. Records are written at the current position, which "r+b" puts at
    // the start, so the next record overwrote the file header.
    if (file_ != nullptr && seek_file(file_, 0, SEEK_END) != 0) {
      std::fclose(file_);
      file_ = nullptr;
    }
    if (file_ == nullptr) {
      failed_ = true;
      failure_ = status;
      open_ = false;
      accepting_ = false;
      stats_.open = false;
    }
  }

  writer_paused_ = false;
  stats_.queue_depth = queue_.size();
  lock.unlock();
  queue_cv_.notify_all();
  return status;
}

Status BackgroundJournal::stop() {
  std::thread writer;
  {
    std::unique_lock<std::mutex> lock(queue_mutex_);
    if (open_ || writer_.joinable()) {
      stopping_ = true;
      accepting_ = false;
      idle_cv_.notify_all();
    }
    if (writer_.joinable()) {
      writer = std::move(writer_);
    } else if (open_) {
      // Another thread is stopping the journal; it is stopped once that is done.
      idle_cv_.wait(lock, [this]() { return !open_; });
      return failed_ ? failure_ : Status::success();
    }
  }
  queue_cv_.notify_all();
  if (writer.joinable()) {
    writer.join();
  }
  std::unique_lock<std::mutex> lock(queue_mutex_);
  Status result = Status::success();
  if (failed_) {
    result = failure_;
  }
  if (file_ != nullptr) {
    const Status synced = sync_file(file_, config_.fsync_on_flush);
    if (!synced.ok() && result.ok()) {
      result = synced;
    }
    std::fclose(file_);
    file_ = nullptr;
  }
  open_ = false;
  accepting_ = false;
  stats_.open = false;
  stats_.queue_depth = queue_.size();
  idle_cv_.notify_all();
  return result;
}

bool BackgroundJournal::has_capacity() const {
  if (!config_.enabled) {
    return false;
  }
  std::unique_lock<std::mutex> lock(queue_mutex_);
  return open_ && accepting_ && !failed_ && queue_.size() < config_.max_queue_depth;
}

Status BackgroundJournal::admission(std::size_t records) const {
  if (!config_.enabled) {
    return Status::error(StatusCode::Refused, "the journal is disabled by configuration");
  }
  std::unique_lock<std::mutex> lock(queue_mutex_);
  if (failed_) {
    return failure_;
  }
  if (!open_ || !accepting_) {
    return Status::error(StatusCode::Unavailable, "the journal is not accepting records");
  }
  if (records > config_.max_queue_depth - std::min(queue_.size(), config_.max_queue_depth)) {
    return Status::error(StatusCode::Busy, "the journal queue is full");
  }
  return Status::success();
}

JournalStats BackgroundJournal::stats() const {
  std::unique_lock<std::mutex> lock(queue_mutex_);
  JournalStats copy = stats_;
  copy.queue_depth = queue_.size();
  return copy;
}

u64 BackgroundJournal::file_size_bytes() const {
  Outcome<u64> size = lqf::file_size_bytes(config_.path);
  return size.ok() ? size.value() : 0;
}

Status replace_file_atomically(const std::string& temporary_path, const std::string& final_path) {
#if defined(_WIN32)
  // While a reader has the target open (an inspection, a backup, an antivirus
  // or indexing scan) the replace fails until the reader closes the file, so it
  // is retried for a bounded time (about 2 s). A directory in the way is not
  // transient and fails at once.
  for (int attempt = 0;; ++attempt) {
    if (MoveFileExA(temporary_path.c_str(), final_path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
      return Status::success();
    }
    const DWORD error = GetLastError();
    const DWORD attributes = GetFileAttributesA(final_path.c_str());
    const bool directory =
        attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool transient = (error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION ||
                            error == ERROR_LOCK_VIOLATION) &&
                           !directory;
    if (!transient || attempt >= 100) {
      return Status::error(StatusCode::Io,
                           "atomic replace failed with error " +
                               text::format_u64(static_cast<u64>(error)));
    }
    Sleep(20);
  }
#else
  if (std::rename(temporary_path.c_str(), final_path.c_str()) != 0) {
    return Status::error(StatusCode::Io, "atomic replace failed");
  }
  if (!sync_directory_of(final_path)) {
    return Status::error(StatusCode::Io, "the directory of the journal could not be synced");
  }
  return Status::success();
#endif
}

bool file_exists(const std::string& path) {
  std::FILE* file = open_file(path, "rb");
  if (file == nullptr) {
    return false;
  }
  std::fclose(file);
  return true;
}

Status remove_file(const std::string& path) {
  if (std::remove(path.c_str()) != 0) {
    return Status::error(StatusCode::Io, "file could not be removed: " + path);
  }
  return Status::success();
}

Outcome<u64> file_size_bytes(const std::string& path) {
  std::FILE* file = open_file(path, "rb");
  if (file == nullptr) {
    return Status::error(StatusCode::NotFound, "file could not be opened: " + path);
  }
#if defined(_WIN32)
  const __int64 size = _filelengthi64(_fileno(file));
  std::fclose(file);
  if (size < 0) {
    return Status::error(StatusCode::Io, "file size could not be read");
  }
  return static_cast<u64>(size);
#else
  if (std::fseek(file, 0, SEEK_END) != 0) {
    std::fclose(file);
    return Status::error(StatusCode::Io, "file size could not be read");
  }
  const long size = std::ftell(file);
  std::fclose(file);
  if (size < 0) {
    return Status::error(StatusCode::Io, "file size could not be read");
  }
  return static_cast<u64>(size);
#endif
}

}  // namespace lqf
