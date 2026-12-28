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

#include "lqf/transport/socket.hpp"

#include <mutex>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace lqf {
namespace {

// The mutex is held across WSAStartup: a second thread must not open a socket
// while the first one is still starting the library.
std::mutex g_winsock_mutex;
int g_winsock_references = 0;

#if defined(_WIN32)
SOCKET to_native(lqf_native_socket handle) { return handle; }
lqf_native_socket from_native(SOCKET handle) { return handle; }
#else
int to_native(lqf_native_socket handle) { return handle; }
lqf_native_socket from_native(int handle) { return handle; }
#endif

// send and recv take an int on Windows and a size_t elsewhere.
#if defined(_WIN32)
using IoSize = int;
IoSize io_size(std::size_t size, std::size_t limit) {
  return static_cast<int>(size < limit ? size : limit);
}
#else
using IoSize = std::size_t;
IoSize io_size(std::size_t size, std::size_t limit) { return size < limit ? size : limit; }
#endif

// A peer that is gone must be an error of the send, not a SIGPIPE that ends the
// process.
#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

int last_error() {
#if defined(_WIN32)
  return WSAGetLastError();
#else
  return errno;
#endif
}

bool would_block(int error) {
#if defined(_WIN32)
  return error == WSAEWOULDBLOCK;
#else
  return error == EAGAIN || error == EINTR;
#endif
}

// Waits for one direction of the socket and for the wakeup channel. A negative
// timeout waits without a bound; an expired one leaves both flags unset.
Status wait_for_socket(lqf_native_socket socket, bool writable, lqf_native_socket wake,
                       int timeout_millis, bool& socket_ready, bool& wake_ready) {
  socket_ready = false;
  wake_ready = false;
  if (socket == lqf_invalid_socket && wake == lqf_invalid_socket) {
    return Status::error(StatusCode::Internal, "no socket to wait on");
  }
  for (;;) {
#if defined(_WIN32)
    fd_set read_set;
    fd_set write_set;
    FD_ZERO(&read_set);
    FD_ZERO(&write_set);
    if (socket != lqf_invalid_socket) {
      if (writable) {
        FD_SET(to_native(socket), &write_set);
      } else {
        FD_SET(to_native(socket), &read_set);
      }
    }
    if (wake != lqf_invalid_socket) {
      FD_SET(to_native(wake), &read_set);
    }
    timeval bound{};
    bound.tv_sec = timeout_millis / 1000;
    bound.tv_usec = (timeout_millis % 1000) * 1000;
    const int result =
        ::select(0, &read_set, &write_set, nullptr, timeout_millis < 0 ? nullptr : &bound);
#else
    // poll, not select: an fd_set has room for descriptors below FD_SETSIZE only,
    // and a server with many connections hands out higher ones.
    pollfd entries[2] = {};
    entries[0].fd = socket;
    entries[0].events = POLLIN;
    if (writable) {
      entries[0].events = POLLOUT;
    }
    entries[1].fd = wake;
    entries[1].events = POLLIN;
    const int result = ::poll(entries, 2, timeout_millis);
#endif
    if (result < 0) {
      if (would_block(last_error())) {
        continue;
      }
      return last_socket_error_status("waiting for a socket");
    }
#if defined(_WIN32)
    socket_ready = socket != lqf_invalid_socket &&
                   FD_ISSET(to_native(socket), writable ? &write_set : &read_set) != 0;
    wake_ready = wake != lqf_invalid_socket && FD_ISSET(to_native(wake), &read_set) != 0;
#else
    socket_ready = entries[0].revents != 0;
    wake_ready = entries[1].revents != 0;
#endif
    if (socket_ready || wake_ready || timeout_millis >= 0) {
      return Status::success();
    }
  }
}

}  // namespace

Status last_socket_error_status(const char* what) {
  return Status::error(StatusCode::Io,
                       std::string(what) + " failed with socket error " +
                           std::to_string(last_error()));
}

Status SocketRuntime::ensure() {
  const std::lock_guard<std::mutex> guard(g_winsock_mutex);
#if defined(_WIN32)
  if (g_winsock_references == 0) {
    WSADATA data;
    const int result = WSAStartup(MAKEWORD(2, 2), &data);
    if (result != 0) {
      return Status::error(StatusCode::Io,
                           "WSAStartup failed with error " + std::to_string(result));
    }
  }
#endif
  g_winsock_references += 1;
  return Status::success();
}

void SocketRuntime::release() noexcept {
  const std::lock_guard<std::mutex> guard(g_winsock_mutex);
  if (g_winsock_references == 0) {
    return;
  }
  g_winsock_references -= 1;
#if defined(_WIN32)
  if (g_winsock_references == 0) {
    WSACleanup();
  }
#endif
}

Socket::~Socket() { close(); }

Socket::Socket(Socket&& other) noexcept : handle_(other.handle_) {
  other.handle_ = lqf_invalid_socket;
}

Socket& Socket::operator=(Socket&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = other.handle_;
    other.handle_ = lqf_invalid_socket;
  }
  return *this;
}

Outcome<Socket> Socket::listen_loopback(u16 port, int backlog, u16& bound_port) {
  const Status runtime = SocketRuntime::ensure();
  if (!runtime.ok()) {
    return runtime;
  }
#if defined(_WIN32)
  SOCKET handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (handle == INVALID_SOCKET) {
    return last_socket_error_status("socket");
  }
#else
  const int handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (handle < 0) {
    return last_socket_error_status("socket");
  }
#endif
  Socket socket(from_native(handle));
  int reuse = 1;
#if defined(_WIN32)
  // SO_REUSEADDR on Windows lets a second socket bind a port that is still
  // listening; exclusive use makes that second bind fail instead.
  (void)::setsockopt(to_native(socket.handle_), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#else
  (void)::setsockopt(to_native(socket.handle_), SOL_SOCKET, SO_REUSEADDR,
                     reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#endif

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(port);
  if (::bind(to_native(socket.handle_), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    return last_socket_error_status("bind");
  }
  if (::listen(to_native(socket.handle_), backlog) != 0) {
    return last_socket_error_status("listen");
  }
  sockaddr_in bound{};
#if defined(_WIN32)
  int bound_length = sizeof(bound);
#else
  socklen_t bound_length = sizeof(bound);
#endif
  if (::getsockname(to_native(socket.handle_), reinterpret_cast<sockaddr*>(&bound), &bound_length) !=
      0) {
    return last_socket_error_status("getsockname");
  }
  bound_port = ntohs(bound.sin_port);
  return socket;
}

Outcome<Socket> Socket::connect_loopback(u16 port) {
  const Status runtime = SocketRuntime::ensure();
  if (!runtime.ok()) {
    return runtime;
  }
#if defined(_WIN32)
  SOCKET handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (handle == INVALID_SOCKET) {
    return last_socket_error_status("socket");
  }
#else
  const int handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (handle < 0) {
    return last_socket_error_status("socket");
  }
#endif
  Socket socket(from_native(handle));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(port);
  if (::connect(to_native(socket.handle_), reinterpret_cast<sockaddr*>(&address), sizeof(address)) !=
      0) {
    return last_socket_error_status("connect");
  }
  return socket;
}

Outcome<Socket> Socket::accept() const {
  sockaddr_in peer{};
#if defined(_WIN32)
  int peer_length = sizeof(peer);
#else
  socklen_t peer_length = sizeof(peer);
#endif
  const auto handle = ::accept(to_native(handle_), reinterpret_cast<sockaddr*>(&peer), &peer_length);
#if defined(_WIN32)
  if (handle == INVALID_SOCKET) {
    return last_socket_error_status("accept");
  }
#else
  if (handle < 0) {
    return last_socket_error_status("accept");
  }
#endif
  return Socket(from_native(handle));
}

Status Socket::send_all(std::string_view data) const {
  std::size_t sent = 0;
  while (sent < data.size()) {
    const std::size_t remaining = data.size() - sent;
    const IoSize chunk = io_size(remaining, 1U << 20U);
    const auto result = ::send(to_native(handle_), data.data() + sent, chunk, kSendFlags);
    if (result <= 0) {
      if (result < 0 && would_block(last_error())) {
        continue;
      }
      return last_socket_error_status("send");
    }
    sent += static_cast<std::size_t>(result);
  }
  return Status::success();
}

Status Socket::set_nonblocking() const {
#if defined(_WIN32)
  u_long enabled = 1;
  if (::ioctlsocket(to_native(handle_), static_cast<long>(FIONBIO), &enabled) != 0) {
    return last_socket_error_status("ioctlsocket");
  }
#else
  const int flags = ::fcntl(to_native(handle_), F_GETFL, 0);
  if (flags < 0 || ::fcntl(to_native(handle_), F_SETFL, flags | O_NONBLOCK) != 0) {
    return last_socket_error_status("fcntl");
  }
#endif
  return Status::success();
}

Status Socket::send_available(std::string_view data, std::size_t& sent) const {
  sent = 0;
  while (sent < data.size()) {
    const std::size_t remaining = data.size() - sent;
    const IoSize chunk = io_size(remaining, 1U << 16U);
    const auto result = ::send(to_native(handle_), data.data() + sent, chunk, kSendFlags);
    if (result < 0) {
      if (would_block(last_error())) {
        return Status::success();
      }
      return last_socket_error_status("send");
    }
    sent += static_cast<std::size_t>(result);
  }
  return Status::success();
}

Status Socket::recv_exact(void* out, std::size_t size) const {
  auto* bytes = static_cast<unsigned char*>(out);
  std::size_t received = 0;
  while (received < size) {
    const std::size_t remaining = size - received;
    const IoSize chunk = io_size(remaining, 1U << 20U);
    const auto result = ::recv(to_native(handle_), reinterpret_cast<char*>(bytes + received), chunk, 0);
    if (result == 0) {
      return Status::error(StatusCode::Cancelled, "peer closed the connection mid message");
    }
    if (result < 0) {
      const int error = last_error();
      if (would_block(error)) {
        continue;
      }
      return last_socket_error_status("recv");
    }
    received += static_cast<std::size_t>(result);
  }
  return Status::success();
}

Outcome<std::size_t> Socket::recv_some(void* out, std::size_t size) const {
  const IoSize chunk = io_size(size, 1U << 20U);
  const auto result = ::recv(to_native(handle_), static_cast<char*>(out), chunk, 0);
  if (result == 0) {
    return Status::error(StatusCode::Cancelled, "peer closed the connection");
  }
  if (result < 0) {
    if (would_block(last_error())) {
      return std::size_t{0};
    }
    return last_socket_error_status("recv");
  }
  return static_cast<std::size_t>(result);
}

void Socket::shutdown_both() noexcept {
  if (handle_ == lqf_invalid_socket) {
    return;
  }
#if defined(_WIN32)
  (void)::shutdown(to_native(handle_), SD_BOTH);
#else
  (void)::shutdown(to_native(handle_), SHUT_RDWR);
#endif
}

void Socket::shutdown_send() noexcept {
  if (handle_ == lqf_invalid_socket) {
    return;
  }
#if defined(_WIN32)
  (void)::shutdown(to_native(handle_), SD_SEND);
#else
  (void)::shutdown(to_native(handle_), SHUT_WR);
#endif
}

void Socket::close() noexcept {
  if (handle_ == lqf_invalid_socket) {
    return;
  }
#if defined(_WIN32)
  (void)::closesocket(to_native(handle_));
#else
  (void)::close(to_native(handle_));
#endif
  handle_ = lqf_invalid_socket;
}

u16 Socket::local_port() const {
  sockaddr_in bound{};
#if defined(_WIN32)
  int bound_length = sizeof(bound);
#else
  socklen_t bound_length = sizeof(bound);
#endif
  if (::getsockname(to_native(handle_), reinterpret_cast<sockaddr*>(&bound), &bound_length) != 0) {
    return 0;
  }
  return ntohs(bound.sin_port);
}

std::string Socket::peer_text() const {
  sockaddr_in peer{};
#if defined(_WIN32)
  int peer_length = sizeof(peer);
#else
  socklen_t peer_length = sizeof(peer);
#endif
  if (::getpeername(to_native(handle_), reinterpret_cast<sockaddr*>(&peer), &peer_length) != 0) {
    return "unknown";
  }
  char buffer[INET_ADDRSTRLEN] = {0};
  if (::inet_ntop(AF_INET, &peer.sin_addr, buffer, sizeof(buffer)) == nullptr) {
    return "unknown";
  }
  return std::string(buffer) + ":" + std::to_string(ntohs(peer.sin_port));
}

Status Socket::wait_readable(lqf_native_socket socket, lqf_native_socket wake, bool& socket_ready,
                             bool& wake_ready) {
  return wait_for_socket(socket, false, wake, -1, socket_ready, wake_ready);
}

Status Socket::wait_writable(lqf_native_socket socket, lqf_native_socket wake, bool& socket_ready,
                             bool& wake_ready) {
  return wait_for_socket(socket, true, wake, -1, socket_ready, wake_ready);
}

Status Socket::wait_readable_for(lqf_native_socket socket, lqf_native_socket wake,
                                 int timeout_millis, bool& socket_ready, bool& wake_ready) {
  return wait_for_socket(socket, false, wake, timeout_millis < 0 ? 0 : timeout_millis,
                         socket_ready, wake_ready);
}

WakeupPair::~WakeupPair() { close(); }

Outcome<WakeupPair> WakeupPair::create() {
  u16 port = 0;
  Outcome<Socket> listener = Socket::listen_loopback(0, 1, port);
  if (!listener.ok()) {
    return listener.status();
  }
  Outcome<Socket> writer = Socket::connect_loopback(port);
  if (!writer.ok()) {
    return writer.status();
  }
  const u16 writer_port = writer.value().local_port();
  if (writer_port == 0) {
    return last_socket_error_status("getsockname");
  }
  const std::string writer_text = "127.0.0.1:" + std::to_string(writer_port);
  // Any program on this host can connect to the listener in this moment. Only
  // the connection of our own writer may become the reader: a pair with a
  // stranger in it would never be woken.
  for (;;) {
    Outcome<Socket> reader = listener.value().accept();
    if (!reader.ok()) {
      return reader.status();
    }
    if (reader.value().peer_text() != writer_text) {
      continue;
    }
    WakeupPair pair;
    pair.reader_ = std::move(reader.value());
    pair.writer_ = std::move(writer.value());
    return pair;
  }
}

Status WakeupPair::wake() {
  if (!writer_.valid()) {
    return Status::error(StatusCode::Unavailable, "wakeup channel is closed");
  }
  const char byte = 1;
  return writer_.send_all(std::string_view(&byte, 1));
}

Status WakeupPair::drain() {
  if (!reader_.valid()) {
    return Status::error(StatusCode::Unavailable, "wakeup channel is closed");
  }
  char buffer[64];
  const Outcome<std::size_t> read = reader_.recv_some(buffer, sizeof(buffer));
  if (!read.ok()) {
    return read.status();
  }
  return Status::success();
}

void WakeupPair::close() {
  reader_.close();
  writer_.close();
}

}  // namespace lqf
