// The promises of the framed transport: every refusal reaches its peer, no peer
// can hold up a stop, and an answer always belongs to the question before it.

#include "harness.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "lqf/core/hash.hpp"
#include "lqf/persist/codec.hpp"
#include "lqf/transport/client.hpp"
#include "lqf/transport/messages.hpp"
#include "lqf/transport/server.hpp"
#include "lqf/transport/socket.hpp"

using namespace lqf;
using namespace lqf::test;

namespace {

const char* const kToken = "contract-token";

// A clock that runs a hook once, from inside whatever asks for the time. The
// server asks while it handles a query, so the hook runs in a connection handler.
class HookClock final : public Clock {
 public:
  [[nodiscard]] ClockReading now() const override {
    if (armed.exchange(false)) {
      hook();
    }
    return ClockReading{1'700'000'000'000'000'000LL, 1'000'000'000LL};
  }
  [[nodiscard]] const char* name() const noexcept override { return "hook"; }

  mutable std::atomic<bool> armed{false};
  std::function<void()> hook{};
};

ServerConfig armed_config() {
  ServerConfig config;
  config.shutdown_token = kToken;
  return config;
}

std::shared_ptr<Fabric> open_fabric(std::shared_ptr<Clock> clock = nullptr) {
  FabricConfig config;
  config.clock = clock != nullptr ? std::move(clock) : std::make_shared<ManualClock>();
  config.forced_epoch = FabricEpoch(0x70002ULL);
  Outcome<std::shared_ptr<Fabric>> fabric = Fabric::open(config);
  LQF_CHECK_STATUS_OK(fabric);
  return fabric.value();
}

FabricClient connect_to(u16 port) {
  ClientConfig config;
  config.port = port;
  Outcome<FabricClient> client = FabricClient::connect(config);
  LQF_CHECK_STATUS_OK(client);
  return std::move(client.value());
}

Socket raw_connection(u16 port) {
  Outcome<Socket> socket = Socket::connect_loopback(port);
  LQF_CHECK_STATUS_OK(socket);
  return std::move(socket.value());
}

template <class T>
std::string body_of(const T& value) {
  Writer writer;
  Encoder encoder(writer, CodecLimits{});
  encoder.field(value);
  LQF_CHECK(encoder.ok());
  return writer.buffer();
}

std::string frame_of(MessageType type, const std::string& body) {
  Frame frame;
  frame.type = type;
  frame.body = body;
  std::string out;
  LQF_CHECK_STATUS_OK(encode_frame(frame, out, FrameLimits{}));
  return out;
}

std::string header_of(u32 length) {
  std::string out(kFrameHeaderBytes, '\0');
  for (std::size_t index = 0; index < 4; ++index) {
    out[index] = static_cast<char>((length >> (index * 8U)) & 0xFFU);
  }
  return out;
}

Status read_frame(const Socket& socket, Frame& out) {
  unsigned char header[kFrameHeaderBytes];
  Status status = socket.recv_exact(header, kFrameHeaderBytes);
  if (!status.ok()) {
    return status;
  }
  u32 length = 0;
  u32 crc = 0;
  status = decode_frame_header(header, FrameLimits{}, length, crc);
  if (!status.ok()) {
    return status;
  }
  std::string payload(length, '\0');
  status = socket.recv_exact(payload.data(), length);
  if (!status.ok()) {
    return status;
  }
  return decode_frame_payload(payload, crc, out);
}

// The code of the Error reply that comes next, or Ok when something else comes.
StatusCode next_error(const Socket& socket) {
  Frame frame;
  LQF_CHECK_STATUS_OK(read_frame(socket, frame));
  if (frame.type != MessageType::Error) {
    return StatusCode::Ok;
  }
  ErrorReply error;
  LQF_CHECK_STATUS_OK(decode_error_reply(frame.body, error));
  return error.code;
}

std::string hello_frame(u32 version) {
  HelloRequest hello;
  hello.protocol_version = version;
  hello.client_name = "contract";
  return frame_of(MessageType::Hello, body_of(hello));
}

QualityQuery some_query() {
  QualityQuery query;
  query.link = LinkIdentity(LinkId(std::string("link-c")), LinkGeneration(1));
  return query;
}

}  // namespace

LQF_TEST(contract, an_oversized_frame_is_answered_while_its_body_arrives) {
  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  const Socket peer = raw_connection(server.port());
  LQF_CHECK_STATUS_OK(peer.send_all(header_of(0x00FFFFFFU) + std::string(65536, 'x')));
  while (server.stats().protocol_errors == 0) {
    sleep_millis(1);
  }
  sleep_millis(100);
  LQF_CHECK(next_error(peer) == StatusCode::Protocol);
  // The connection ends behind the answer, and the server keeps serving.
  char byte = 0;
  LQF_CHECK(!peer.recv_exact(&byte, 1).ok());
  FabricClient client = connect_to(server.port());
  LQF_CHECK_STATUS_OK(client.handshake());
  client.close();
  LQF_CHECK_STATUS_OK(server.stop());
}

LQF_TEST(contract, a_connection_above_the_limit_reads_why_it_was_refused) {
  ServerConfig config = armed_config();
  config.max_connections = 1;
  FabricServer server(open_fabric(), config);
  LQF_CHECK_STATUS_OK(server.start());
  FabricClient first = connect_to(server.port());
  LQF_CHECK_STATUS_OK(first.handshake());
  const Socket second = raw_connection(server.port());
  LQF_CHECK_STATUS_OK(second.send_all(hello_frame(1)));
  while (server.stats().connections_rejected == 0) {
    sleep_millis(1);
  }
  sleep_millis(100);
  LQF_CHECK(next_error(second) == StatusCode::Busy);
  LQF_CHECK_STATUS_OK(first.stats());
  first.close();
  LQF_CHECK_STATUS_OK(server.stop());
}

LQF_TEST(contract, a_peer_that_never_reads_does_not_hold_up_a_stop) {
  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  const Socket peer = raw_connection(server.port());
  std::string requests;
  for (int index = 0; index < 1000; ++index) {
    requests.append(frame_of(MessageType::Stats, std::string()));
  }
  std::thread sender([&peer, &requests]() {
    while (peer.send_all(requests).ok()) {
    }
  });
  // The server is stuck in its answer once the count of sent frames stands still.
  u64 last = 0;
  for (;;) {
    sleep_millis(300);
    const u64 sent = server.stats().frames_out;
    if (sent != 0 && sent == last) {
      break;
    }
    last = sent;
  }
  const Status stopped = server.stop();
  sender.join();
  LQF_CHECK_STATUS_OK(stopped);
  LQF_CHECK_EQ(server.stats().active_connections, std::size_t{0});
}

LQF_TEST(contract, a_peer_with_half_a_frame_does_not_hold_up_a_stop) {
  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  const Socket in_header = raw_connection(server.port());
  LQF_CHECK_STATUS_OK(in_header.send_all(std::string(3, '\0')));
  const Socket in_body = raw_connection(server.port());
  LQF_CHECK_STATUS_OK(in_body.send_all(header_of(100) + std::string(5, 'x')));
  while (server.stats().active_connections < 2) {
    sleep_millis(1);
  }
  LQF_CHECK_STATUS_OK(server.stop());
  LQF_CHECK_EQ(server.stats().active_connections, std::size_t{0});
}

LQF_TEST(contract, a_stop_from_a_handler_is_refused_and_changes_nothing) {
  auto clock = std::make_shared<HookClock>();
  FabricServer server(open_fabric(clock), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  FabricClient client = connect_to(server.port());
  LQF_CHECK_STATUS_OK(client.handshake());
  Status inside = Status::success();
  clock->hook = [&server, &inside]() { inside = server.stop(); };
  clock->armed.store(true);
  LQF_CHECK_STATUS_OK(client.query(some_query()));
  LQF_CHECK(inside.code() == StatusCode::Refused);
  LQF_CHECK(server.running());
  LQF_CHECK(!server.stats().stop_requested);
  LQF_CHECK_STATUS_OK(client.stats());
  FabricClient second = connect_to(server.port());
  LQF_CHECK_STATUS_OK(second.handshake());
  LQF_CHECK_STATUS_OK(server.stop());
  LQF_CHECK_EQ(server.stats().active_connections, std::size_t{0});
}

LQF_TEST(contract, a_second_stop_returns_after_every_thread_is_joined) {
  auto clock = std::make_shared<HookClock>();
  FabricServer server(open_fabric(clock), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  FabricClient client = connect_to(server.port());
  LQF_CHECK_STATUS_OK(client.handshake());
  std::atomic<bool> inside{false};
  std::atomic<bool> release{false};
  clock->hook = [&inside, &release]() {
    inside.store(true);
    while (!release.load()) {
      sleep_millis(1);
    }
  };
  clock->armed.store(true);
  std::thread asker([&client]() { (void)client.query(some_query()); });
  while (!inside.load()) {
    sleep_millis(1);
  }
  std::thread first([&server]() { (void)server.stop(); });
  while (server.running()) {
    sleep_millis(1);
  }
  sleep_millis(100);
  std::atomic<bool> returned{false};
  std::thread second([&server, &returned]() {
    (void)server.stop();
    returned.store(true);
  });
  sleep_millis(200);
  const bool early = returned.load();
  release.store(true);
  asker.join();
  first.join();
  second.join();
  LQF_CHECK(!early);
  LQF_CHECK_EQ(server.stats().active_connections, std::size_t{0});
}

LQF_TEST(contract, a_server_a_peer_has_shut_down_starts_again_only_after_stop) {
  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  FabricClient client = connect_to(server.port());
  LQF_CHECK_STATUS_OK(client.shutdown(kToken));
  server.wait();
  while (server.running()) {
    sleep_millis(1);
  }
  LQF_CHECK(server.start().code() == StatusCode::Busy);
  LQF_CHECK_STATUS_OK(server.stop());
  LQF_CHECK_STATUS_OK(server.start());
  FabricClient again = connect_to(server.port());
  LQF_CHECK_STATUS_OK(again.handshake());
  again.close();
  LQF_CHECK_STATUS_OK(server.stop());
}

LQF_TEST(contract, wait_returns_when_the_server_does_not_run) {
  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.stop());
  server.wait();
  LQF_CHECK(!server.running());
}

LQF_TEST(contract, repeated_stop_requests_never_block) {
  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  LQF_CHECK_STATUS_OK(server.request_stop());
  while (server.running()) {
    sleep_millis(1);
  }
  for (int index = 0; index < 1'000'000; ++index) {
    LQF_CHECK_STATUS_OK(server.request_stop());
  }
  LQF_CHECK_STATUS_OK(server.stop());
}

LQF_TEST(contract, an_unarmed_runtime_refuses_a_shutdown_with_an_error) {
  FabricServer server(open_fabric(), ServerConfig{});
  LQF_CHECK_STATUS_OK(server.start());
  FabricClient client = connect_to(server.port());
  LQF_CHECK(client.shutdown(kToken).status().code() == StatusCode::Refused);
  LQF_CHECK(client.shutdown(std::string()).status().code() == StatusCode::Refused);
  LQF_CHECK_STATUS_OK(client.stats());
  LQF_CHECK(!server.stats().stop_requested);
  client.close();
  LQF_CHECK_STATUS_OK(server.stop());
}

LQF_TEST(contract, an_answer_above_the_frame_limit_is_an_error) {
  ServerConfig config = armed_config();
  config.frames.max_frame_bytes = 1024;
  FabricServer server(open_fabric(), config);
  LQF_CHECK_STATUS_OK(server.start());
  FabricClient client = connect_to(server.port());
  LQF_CHECK(client.policy_document(PolicyGeneration(0)).status().code() ==
            StatusCode::LimitExceeded);
  // Only the answer was refused: the connection still serves smaller ones.
  LQF_CHECK_STATUS_OK(client.stats());
  client.close();
  LQF_CHECK_STATUS_OK(server.stop());
}

LQF_TEST(contract, a_refusal_with_a_long_reason_reaches_the_peer) {
  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  FabricClient client = connect_to(server.port());
  PolicyDocument document = default_policy_document();
  LQF_CHECK(!document.rules.empty() && document.rules[0].bands.size() >= 2);
  for (ThresholdBand& band : document.rules[0].bands) {
    band.id = RuleId(std::string(600, 'b'));
  }
  const Status refused = client.publish_policy(document).status();
  LQF_CHECK(refused.code() == StatusCode::Invalid);
  LQF_CHECK(!refused.message().empty() && refused.message().size() <= 512);
  LQF_CHECK_STATUS_OK(client.stats());
  client.close();
  LQF_CHECK_STATUS_OK(server.stop());

  // The cut does not leave half a character behind.
  ErrorReply reply;
  reply.code = StatusCode::Conflict;
  reply.message = std::string(511, 'a') + "\xC3\xA9";
  std::string body;
  LQF_CHECK_STATUS_OK(encode_error_reply(reply, body));
  ErrorReply decoded;
  LQF_CHECK_STATUS_OK(decode_error_reply(body, decoded));
  LQF_CHECK_EQ(decoded.message, std::string(511, 'a'));
}

LQF_TEST(contract, a_link_with_many_metrics_can_be_explained) {
  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  FabricClient client = connect_to(server.port());
  const QualityQuery query = some_query();
  // Every gauge of the catalog, measured by four sources that agree.
  std::vector<MetricDescriptor> gauges;
  std::vector<MetricId> metrics;
  for (const MetricDescriptor& descriptor :
       MetricCatalog::with_builtin_descriptors().snapshot()) {
    if (descriptor.semantics == SampleSemantics::Gauge) {
      gauges.push_back(descriptor);
      metrics.push_back(descriptor.id);
    }
  }
  for (int index = 0; index < 4; ++index) {
    const SourceIdentity source(SourceId("src-" + std::to_string(index)), SourceIncarnation(1));
    LQF_CHECK_STATUS_OK(client.declare_capability(make_capability(query.link, source, metrics)));
    std::vector<Observation> batch;
    for (const MetricDescriptor& gauge : gauges) {
      batch.push_back(make_gauge(query.link, source, gauge.id, 0.5, 1,
                                 1'700'000'000'000'000'000LL, gauge.unit));
    }
    const Outcome<BatchOutcome> stored = client.ingest(batch);
    LQF_CHECK_STATUS_OK(stored);
    LQF_CHECK_EQ(stored.value().rejected, u64{0});
  }
  const Outcome<LinkQualityReport> report = client.query(query);
  LQF_CHECK_STATUS_OK(report);
  LQF_CHECK_EQ(report.value().metrics.size(), metrics.size());
  LQF_CHECK(render_report(report.value()).size() > 4096);
  const Outcome<Explanation> explanation = client.explain(query);
  LQF_CHECK_STATUS_OK(explanation);
  LQF_CHECK(explanation.value().text.size() > 4096);
  client.close();
  LQF_CHECK_STATUS_OK(server.stop());
}

LQF_TEST(contract, the_rest_of_a_failed_answer_is_not_the_next_answer) {
  u16 port = 0;
  Outcome<Socket> listener = Socket::listen_loopback(0, 1, port);
  LQF_CHECK_STATUS_OK(listener);
  FabricStats forged;
  forged.observations_accepted = 777;
  const std::string answer =
      header_of(8U << 20U) + frame_of(MessageType::StatsReply, body_of(forged));
  std::thread peer([&listener, &answer]() {
    const Outcome<Socket> accepted = listener.value().accept();
    if (!accepted.ok()) {
      return;
    }
    Frame request;
    (void)read_frame(accepted.value(), request);
    (void)accepted.value().send_all(answer);
    char byte = 0;
    (void)accepted.value().recv_exact(&byte, 1);
  });
  FabricClient client = connect_to(port);
  const Status failed = client.query(some_query()).status();
  const Outcome<FabricStats> next = client.stats();
  const bool connected = client.connected();
  client.close();
  peer.join();
  LQF_CHECK(failed.code() == StatusCode::Protocol);
  LQF_CHECK(!next.ok());
  LQF_CHECK(!connected);
}

LQF_TEST(contract, an_error_reply_never_carries_the_success_code) {
  ErrorReply reply;
  LQF_CHECK(!decode_error_reply(std::string(5, '\0'), reply).ok());
}

LQF_TEST(contract, flag_bytes_are_zero_or_one) {
  ShutdownAck ack;
  ack.accepted = 1;
  std::string body = body_of(ack);
  for (const char raw : {'\0', '\1', '\2'}) {
    body[0] = raw;
    Reader reader(body);
    Decoder decoder(reader, CodecLimits{});
    ShutdownAck decoded;
    decoder.field(decoded);
    LQF_CHECK_EQ(decoder.ok(), raw != '\2');
    if (decoder.ok()) {
      LQF_CHECK_EQ(decoded.accepted != 0, raw == '\1');
    }
  }
}

LQF_TEST(contract, a_refused_protocol_version_ends_the_connection) {
  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  const Socket peer = raw_connection(server.port());
  LQF_CHECK_STATUS_OK(peer.send_all(hello_frame(99)));
  Frame frame;
  LQF_CHECK_STATUS_OK(read_frame(peer, frame));
  LQF_CHECK(frame.type == MessageType::Welcome);
  (void)peer.send_all(frame_of(MessageType::Stats, std::string()));
  LQF_CHECK(!read_frame(peer, frame).ok());
  LQF_CHECK_STATUS_OK(server.stop());
}

LQF_TEST(contract, a_request_without_fields_refuses_extra_bytes) {
  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  const Socket peer = raw_connection(server.port());
  for (const MessageType type : {MessageType::Stats, MessageType::Flush, MessageType::Compact}) {
    LQF_CHECK_STATUS_OK(peer.send_all(frame_of(type, "x")));
    LQF_CHECK(next_error(peer) == StatusCode::Protocol);
  }
  LQF_CHECK_STATUS_OK(server.stop());
}

LQF_TEST(contract, an_address_other_than_loopback_is_refused) {
  ServerConfig config = armed_config();
  config.bind_address = "192.0.2.1";
  FabricServer elsewhere(open_fabric(), config);
  LQF_CHECK(!elsewhere.start().ok());

  FabricServer server(open_fabric(), armed_config());
  LQF_CHECK_STATUS_OK(server.start());
  ClientConfig client;
  client.port = server.port();
  client.address = "192.0.2.1";
  LQF_CHECK(!FabricClient::connect(client).ok());
  LQF_CHECK_STATUS_OK(server.stop());
}

LQF_TEST(contract, the_first_sockets_of_several_threads_all_work) {
  std::atomic<int> failures{0};
  for (int round = 0; round < 200; ++round) {
    std::atomic<int> ready{0};
    std::vector<std::thread> threads;
    for (int index = 0; index < 8; ++index) {
      threads.emplace_back([&ready, &failures]() {
        ready.fetch_add(1);
        while (ready.load() < 8) {
        }
        u16 port = 0;
        if (!Socket::listen_loopback(0, 1, port).ok()) {
          failures.fetch_add(1);
        }
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    for (int index = 0; index < 8; ++index) {
      SocketRuntime::release();
    }
  }
  LQF_CHECK_EQ(failures.load(), 0);
}

LQF_TEST(contract, a_closed_connection_gives_its_slot_back) {
  ServerConfig config = armed_config();
  config.max_connections = 2;
  FabricServer server(open_fabric(), config);
  LQF_CHECK_STATUS_OK(server.start());
  for (int round = 0; round < 20; ++round) {
    while (server.stats().active_connections != 0) {
      sleep_millis(1);
    }
    FabricClient first = connect_to(server.port());
    LQF_CHECK_STATUS_OK(first.handshake());
    FabricClient second = connect_to(server.port());
    LQF_CHECK_STATUS_OK(second.handshake());
  }
  LQF_CHECK_EQ(server.stats().connections_accepted, u64{40});
  LQF_CHECK_EQ(server.stats().connections_rejected, u64{0});
  LQF_CHECK_STATUS_OK(server.stop());
}
