#include "cacheforge/server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <iostream>
#include <memory>
#include <thread>

#include "cacheforge/cache.hpp"
#include "cacheforge/protocol.hpp"

namespace cacheforge {
namespace {

constexpr std::size_t kMaxLineBytes = 64 * 1024;

bool send_all(int fd, const std::string& data) {
  std::size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

void handle_client(int fd, std::shared_ptr<Cache> cache) {
  std::string buffer;
  char chunk[4096];
  bool done = false;
  while (!done) {
    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;  // client closed
    buffer.append(chunk, static_cast<std::size_t>(n));

    std::size_t nl;
    while ((nl = buffer.find('\n')) != std::string::npos) {
      std::string line = buffer.substr(0, nl);
      buffer.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();

      const Command cmd = parse_command(line);
      const std::string response = execute_command(*cache, cmd);
      if (!response.empty() && !send_all(fd, response + "\n")) {
        done = true;
        break;
      }
      if (cmd.type == CommandType::Quit) {
        done = true;
        break;
      }
    }
    if (buffer.size() > kMaxLineBytes) {
      send_all(fd, "ERROR line too long\n");
      break;
    }
  }
  ::close(fd);
}

}  // namespace

int run_server(std::uint16_t port, std::size_t capacity, std::string& error) {
  std::signal(SIGPIPE, SIG_IGN);  // a vanished client must not kill us

  const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd < 0) {
    error = std::string("socket: ") + std::strerror(errno);
    return 1;
  }
  int yes = 1;
  ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 127.0.0.1 only
  if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    error = std::string("bind: ") + std::strerror(errno);
    ::close(listen_fd);
    return 1;
  }
  if (::listen(listen_fd, 128) < 0) {
    error = std::string("listen: ") + std::strerror(errno);
    ::close(listen_fd);
    return 1;
  }

  auto cache = std::make_shared<Cache>(capacity);

  // Active expiry: lazy checks alone would leave dead entries occupying
  // capacity until touched, so sweep once a second.
  std::thread([cache] {
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      cache->sweep_expired();
    }
  }).detach();

  std::cout << "cacheforge listening on 127.0.0.1:" << port
            << " capacity=" << cache->capacity()
            << " shards=" << cache->num_shards() << std::endl;

  for (;;) {
    const int client_fd = ::accept(listen_fd, nullptr, nullptr);
    if (client_fd < 0) {
      if (errno == EINTR) continue;
      error = std::string("accept: ") + std::strerror(errno);
      ::close(listen_fd);
      return 1;
    }
    int yes_tcp = 1;
    ::setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &yes_tcp,
                 sizeof(yes_tcp));
    std::thread(handle_client, client_fd, cache).detach();
  }
}

}  // namespace cacheforge
