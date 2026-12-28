// The promises of the lqf command line tool: exit code 0 only for work that was
// done and printed, and no argument that is guessed at.

#include "harness.hpp"

#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "lqf/core/hash.hpp"
#include "lqf/persist/journal.hpp"
#include "lqf/transport/client.hpp"
#include "lqf/transport/server.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace lqf;
using namespace lqf::test;

namespace {

const char* const kToken = "contract-token";

std::string read_all(const std::string& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

void write_all(const std::string& path, const std::string& content) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << content;
  stream.flush();
  LQF_CHECK(stream.good());
}

// One run of the tool. Its output goes to files, or into a pipe nobody reads.
class Tool {
 public:
  Tool(const TempDir& directory, const std::string& label)
      : out_path_(directory.file(label + ".out")), error_path_(directory.file(label + ".err")) {}
  ~Tool() {
    if (started_) {
      end();
      (void)wait();
    }
  }
  Tool(const Tool&) = delete;
  Tool& operator=(const Tool&) = delete;

  void start(const std::vector<std::string>& arguments, bool broken_output = false);
  int wait();
  void end();
  [[nodiscard]] const std::string& out_path() const noexcept { return out_path_; }
  [[nodiscard]] std::string out() const { return read_all(out_path_); }
  [[nodiscard]] std::string error() const { return read_all(error_path_); }

 private:
  std::string out_path_;
  std::string error_path_;
  bool started_{false};
#if defined(_WIN32)
  HANDLE process_{nullptr};
#else
  pid_t process_{0};
#endif
};

#if defined(_WIN32)
void Tool::start(const std::vector<std::string>& arguments, bool broken_output) {
  SECURITY_ATTRIBUTES inherited{};
  inherited.nLength = sizeof(inherited);
  inherited.bInheritHandle = TRUE;
  const DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE;
  HANDLE output = nullptr;
  if (broken_output) {
    HANDLE reader = nullptr;
    LQF_CHECK(CreatePipe(&reader, &output, &inherited, 0) != 0);
    CloseHandle(reader);
  } else {
    output = CreateFileA(out_path_.c_str(), GENERIC_WRITE, sharing, &inherited, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  }
  const HANDLE errors = CreateFileA(error_path_.c_str(), GENERIC_WRITE, sharing, &inherited,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  const HANDLE input = CreateFileA("NUL", GENERIC_READ, sharing, &inherited, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
  std::string command = std::string("\"") + LQF_CLI_EXE + "\"";
  for (const std::string& argument : arguments) {
    command.append(" \"").append(argument).append("\"");
  }
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = input;
  startup.hStdOutput = output;
  startup.hStdError = errors;
  PROCESS_INFORMATION information{};
  std::vector<char> line(command.begin(), command.end());
  line.push_back('\0');
  const BOOL created = CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE, 0, nullptr,
                                      nullptr, &startup, &information);
  CloseHandle(input);
  CloseHandle(output);
  CloseHandle(errors);
  LQF_CHECK(created != 0);
  CloseHandle(information.hThread);
  process_ = information.hProcess;
  started_ = true;
}

int Tool::wait() {
  LQF_CHECK(started_);
  WaitForSingleObject(process_, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(process_, &code);
  CloseHandle(process_);
  started_ = false;
  return static_cast<int>(code);
}

void Tool::end() { TerminateProcess(process_, 9); }
#else
void Tool::start(const std::vector<std::string>& arguments, bool broken_output) {
  std::vector<std::string> texts;
  texts.emplace_back(LQF_CLI_EXE);
  texts.insert(texts.end(), arguments.begin(), arguments.end());
  std::vector<char*> line;
  for (std::string& text : texts) {
    line.push_back(text.data());
  }
  line.push_back(nullptr);
  const pid_t child = fork();
  LQF_CHECK(child >= 0);
  if (child == 0) {
    int output = -1;
    if (broken_output) {
      int ends[2] = {-1, -1};
      if (pipe(ends) == 0) {
        close(ends[0]);
        output = ends[1];
      }
      std::signal(SIGPIPE, SIG_IGN);
    } else {
      output = open(out_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    }
    const int errors = open(error_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    dup2(output, 1);
    dup2(errors, 2);
    execv(line[0], line.data());
    _exit(127);
  }
  process_ = child;
  started_ = true;
}

int Tool::wait() {
  LQF_CHECK(started_);
  int status = 0;
  (void)waitpid(process_, &status, 0);
  started_ = false;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 255;
}

void Tool::end() { (void)kill(process_, SIGKILL); }
#endif

int run(const TempDir& directory, const std::vector<std::string>& arguments) {
  Tool tool(directory, "run");
  tool.start(arguments);
  return tool.wait();
}

bool contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

struct Served {
  explicit Served(const std::string& token = kToken) {
    Outcome<std::shared_ptr<Fabric>> opened = Fabric::open(FabricConfig{});
    LQF_CHECK_STATUS_OK(opened);
    ServerConfig config;
    config.shutdown_token = token;
    server = std::make_unique<FabricServer>(opened.value(), config);
    LQF_CHECK_STATUS_OK(server->start());
    port = text::format_u64(server->port());
  }
  std::unique_ptr<FabricServer> server{};
  std::string port{};
};

// A journal the runtime itself has written.
std::string make_journal(const TempDir& directory) {
  const std::string path = directory.file("state.lqf");
  Outcome<std::shared_ptr<Fixture>> fixture = Fixture::create("link-a", "src-a", true, path);
  LQF_CHECK_STATUS_OK(fixture);
  LQF_CHECK_STATUS_OK(fixture.value()->fabric->close());
  return path;
}

}  // namespace

LQF_TEST(contract, a_repeated_option_is_refused) {
  TempDir directory("cli-repeated");
  const std::string journal = make_journal(directory);
  LQF_CHECK_EQ(run(directory, {"journal-dump", "--journal", journal, "--limit", "1"}), 0);
  LQF_CHECK_EQ(
      run(directory, {"journal-dump", "--journal", journal, "--limit", "1", "--limit", "2"}), 2);
  LQF_CHECK_EQ(run(directory, {"journal-verify", "--journal", journal, "--journal=" + journal}), 2);
}

LQF_TEST(contract, a_forgotten_value_is_not_the_next_option) {
  TempDir directory("cli-forgotten");
  LQF_CHECK_EQ(run(directory, {"journal-dump", "--journal", "--limit"}), 2);
  LQF_CHECK_EQ(run(directory, {"journal-dump", "--journal", ""}), 2);
  LQF_CHECK_EQ(run(directory, {"journal-dump", "--journal="}), 2);
}

LQF_TEST(contract, malformed_arguments_end_with_the_usage_code) {
  TempDir directory("cli-malformed");
  const std::vector<std::vector<std::string>> lines = {
      {},
      {"no-such-command"},
      {"journal-dump"},
      {"journal-dump", "--journal", "x", "--limit", "-1"},
      {"journal-dump", "--journal", "x", "--limit", "1x"},
      {"journal-dump", "--journal", "x", "--limit", "18446744073709551616"},
      {"journal-dump", "--journal", "x", "--limit", "0"},
      {"journal-dump", "--journal", "x", "--typo"},
      {"journal-dump", "--journal", "x", "extra"},
      {"query", "--port", "70000", "--link", "a"},
      {"query", "--port", "0", "--link", "a"},
      {"query", "--port", "1", "--link", "a", "--json=true"},
      {"policy"},
  };
  for (const std::vector<std::string>& line : lines) {
    LQF_CHECK_EQ(run(directory, line), 2);
  }
}

LQF_TEST(contract, a_pause_that_would_wrap_is_refused) {
  TempDir directory("cli-pause");
  const Served served;
  LQF_CHECK_EQ(run(directory, {"emit", "--port", served.port, "--link", "link-a", "--source",
                               "src-a", "--count", "2", "--interval-ms", "18446744073709551615"}),
               2);
  LQF_CHECK_EQ(served.server->stats().connections_accepted, u64{0});
}

LQF_TEST(contract, emit_works_however_often_the_source_was_declared) {
  TempDir directory("cli-emit");
  const Served served;
  for (int round = 0; round < 18; ++round) {
    Tool tool(directory, "emit");
    tool.start({"emit", "--port", served.port, "--link", "link-a", "--source", "src-a",
                "--synthetic"});
    LQF_CHECK_EQ(tool.wait(), 0);
    LQF_CHECK(contains(tool.out(), "accepted=1 "));
  }
}

LQF_TEST(contract, emitted_evidence_says_that_it_is_synthetic) {
  TempDir directory("cli-synthetic");
  const Served served;
  LQF_CHECK_EQ(run(directory, {"emit", "--port", served.port, "--link", "link-a", "--source",
                               "src-a", "--count", "3"}),
               0);
  ClientConfig config;
  config.port = served.server->port();
  Outcome<FabricClient> client = FabricClient::connect(config);
  LQF_CHECK_STATUS_OK(client);
  WindowQuery window;
  window.link = LinkIdentity(LinkId(std::string("link-a")), LinkGeneration(1));
  const Outcome<WindowResult> stored = client.value().window(window);
  LQF_CHECK_STATUS_OK(stored);
  LQF_CHECK_EQ(stored.value().records.size(), std::size_t{3});
  for (const EvidenceRecord& record : stored.value().records) {
    LQF_CHECK(record.observation.provenance.evidence_class == EvidenceClass::Synthetic);
    LQF_CHECK(record.observation.provenance.transport == TransportKind::Synthetic);
  }
}

LQF_TEST(contract, output_that_was_not_written_is_no_success) {
  TempDir directory("cli-output");
  const std::string journal = make_journal(directory);
  const std::vector<std::vector<std::string>> lines = {
      {"--version"}, {"--help"}, {"journal-dump", "--journal", journal},
      {"journal-verify", "--journal", journal}};
  for (const std::vector<std::string>& line : lines) {
    Tool tool(directory, "broken");
    tool.start(line, true);
    LQF_CHECK_EQ(tool.wait(), 1);
    LQF_CHECK(contains(tool.error(), "could not be written"));
  }
}

LQF_TEST(contract, an_inspection_writes_and_deletes_nothing) {
  TempDir directory("cli-inspection");
  const std::string journal = make_journal(directory);
  const std::string before = read_all(journal);
  // What a running compaction of a live runtime looks like from outside.
  write_all(journal + ".tmp", "half written");
  const std::string empty = directory.file("empty.lqf");
  write_all(empty, std::string());
  const std::string missing = directory.file("missing.lqf");
  for (const char* const command : {"journal-verify", "journal-dump"}) {
    LQF_CHECK_EQ(run(directory, {command, "--journal", journal}), 0);
    (void)run(directory, {command, "--journal", empty});
    LQF_CHECK_EQ(run(directory, {command, "--journal", missing}), 1);
  }
  LQF_CHECK_EQ(read_all(journal + ".tmp"), std::string("half written"));
  LQF_CHECK(read_all(journal) == before);
  LQF_CHECK(read_all(empty).empty());
  LQF_CHECK(!file_exists(missing));
}

#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
LQF_TEST(contract, a_journal_that_was_not_read_to_its_end_is_not_verified) {
  TempDir directory("cli-limit");
  const std::string journal = make_journal(directory);
  // One record more than a recovery reads, behind the header of a real journal.
  std::string content = read_all(journal).substr(0, 40);
  const std::size_t count = JournalConfig{}.max_recovery_records + 1U;
  content.reserve(content.size() + count * 17U);
  const auto put = [](std::string& out, u64 value, std::size_t bytes) {
    for (std::size_t index = 0; index < bytes; ++index) {
      out.push_back(static_cast<char>((value >> (index * 8U)) & 0xFFU));
    }
  };
  std::string payload;
  for (std::size_t index = 0; index < count; ++index) {
    payload.clear();
    put(payload, index, 8);
    payload.push_back(static_cast<char>(JournalRecordKind::Evidence));
    put(content, payload.size(), 4);
    put(content, crc32c(payload), 4);
    content.append(payload);
  }
  write_all(journal, content);
  Tool tool(directory, "verify");
  tool.start({"journal-verify", "--journal", journal});
  LQF_CHECK_EQ(tool.wait(), 1);
  LQF_CHECK(contains(tool.out(), "limit-reached true"));
}
#endif

LQF_TEST(contract, a_refused_shutdown_is_no_success) {
  TempDir directory("cli-shutdown");
  const Served armed;
  LQF_CHECK_EQ(run(directory, {"shutdown", "--port", armed.port, "--token", "wrong"}), 1);
  LQF_CHECK(armed.server->running());
  const Served unarmed{std::string()};
  LQF_CHECK_EQ(run(directory, {"shutdown", "--port", unarmed.port, "--token", kToken}), 1);
  LQF_CHECK(unarmed.server->running());
  LQF_CHECK_EQ(run(directory, {"shutdown", "--port", armed.port, "--token", kToken}), 0);
  armed.server->wait();
}

LQF_TEST(contract, the_quick_start_works_in_its_documented_order) {
  TempDir directory("cli-quick-start");
  const std::string journal = directory.file("state.lqf");
  Tool runtime(directory, "serve");
  runtime.start({"serve", "--journal", journal, "--port", "0", "--shutdown-token", "secret"});
  std::string port;
  while (port.empty()) {
    const std::string text = runtime.out();
    const std::size_t end = text.find('\n');
    if (end != std::string::npos && text.compare(0, 10, "listening ") == 0) {
      port = text.substr(10, end - 10);
      while (!port.empty() && port.back() == '\r') {
        port.pop_back();
      }
    } else {
      LQF_CHECK_MSG(runtime.error().empty(), runtime.error());
      sleep_millis(5);
    }
  }
  const std::vector<std::vector<std::string>> lines = {
      {"emit", "--port", port, "--link", "link-a", "--source", "src-a", "--count", "5",
       "--synthetic"},
      {"query", "--port", port, "--link", "link-a"},
      {"explain", "--port", port, "--link", "link-a"},
      {"inspect", "--port", port},
      {"metrics", "--port", port, "--link", "link-a"},
      {"policy", "--port", port},
      {"journal-verify", "--journal", journal},
      {"journal-dump", "--journal", journal, "--limit", "20"},
      {"shutdown", "--port", port, "--token", "secret"},
  };
  for (const std::vector<std::string>& line : lines) {
    Tool tool(directory, "step");
    tool.start(line);
    const int code = tool.wait();
    LQF_CHECK_MSG(code == 0, line.front() + ": " + tool.error());
  }
  LQF_CHECK_EQ(runtime.wait(), 0);
  LQF_CHECK(contains(runtime.out(), "stopped " + port));
  LQF_CHECK_EQ(run(directory, {"journal-verify", "--journal", journal}), 0);
}
