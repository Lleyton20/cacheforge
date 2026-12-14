#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

#include "cacheforge/cache.hpp"
#include "cacheforge/protocol.hpp"
#include "cacheforge/server.hpp"
#include "cacheforge/snapshot.hpp"

namespace {

void print_usage(const char* prog) {
  std::cout
      << "CacheForge - in-memory cache engine (LRU + TTL, sharded)\n\n"
      << "Usage:\n"
      << "  " << prog << " demo\n"
      << "  " << prog << " server [port=7379] [capacity=100000]\n"
      << "  " << prog << " client <host> <port> [command...]\n"
      << "      With no command, reads commands from stdin, one per line.\n\n"
      << "Protocol: PING | SET k v [TTL seconds] | GET k | DEL k | STATS | "
         "QUIT\n";
}

bool parse_port(const std::string& s, std::uint16_t& port) {
  try {
    std::size_t used = 0;
    const long v = std::stol(s, &used);
    if (used != s.size() || v < 1 || v > 65535) return false;
    port = static_cast<std::uint16_t>(v);
    return true;
  } catch (...) {
    return false;
  }
}

bool parse_capacity(const std::string& s, std::size_t& cap) {
  try {
    std::size_t used = 0;
    const long long v = std::stoll(s, &used);
    if (used != s.size() || v < 1) return false;
    cap = static_cast<std::size_t>(v);
    return true;
  } catch (...) {
    return false;
  }
}

int run_demo() {
  using namespace cacheforge;
  Cache cache(1000);  // 1000 entries, 16 shards
  auto show = [&cache](const std::string& line) {
    std::cout << "> " << line << "\n"
              << execute_command(cache, parse_command(line)) << "\n";
  };

  show("SET user:42 Lleyton");
  show("SET session:abc token-xyz TTL 1");
  show("GET user:42");
  show("GET missing");
  std::cout << "(waiting 1.1s for session:abc to expire)\n";
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  show("GET session:abc");
  show("STATS");

  const std::string path = "cacheforge-demo.snapshot";
  std::string error;
  if (!save_snapshot(cache, path, error)) {
    std::cerr << "snapshot save failed: " << error << "\n";
    return 1;
  }
  Cache restored(1000);
  if (!load_snapshot(restored, path, error)) {
    std::cerr << "snapshot load failed: " << error << "\n";
    return 1;
  }
  std::remove(path.c_str());
  std::string value;
  std::cout << "snapshot round-trip: GET user:42 -> "
            << (restored.get("user:42", value) ? value : std::string("NOT_FOUND"))
            << "\n";
  return 0;
}

int connect_to(const std::string& host, const std::string& port) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0) return -1;
  int fd = -1;
  for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
    fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (fd < 0) continue;
    if (::connect(fd, p->ai_addr, p->ai_addrlen) == 0) break;
    ::close(fd);
    fd = -1;
  }
  ::freeaddrinfo(res);
  return fd;
}

// Sends one command line, reads one response line. Returns false on EOF/error.
bool round_trip(int fd, const std::string& command, std::string& response,
                std::string& buffer) {
  std::string wire = command + "\n";
  std::size_t sent = 0;
  while (sent < wire.size()) {
    const ssize_t n = ::send(fd, wire.data() + sent, wire.size() - sent, 0);
    if (n <= 0) return false;
    sent += static_cast<std::size_t>(n);
  }
  std::size_t nl;
  while ((nl = buffer.find('\n')) == std::string::npos) {
    char chunk[4096];
    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) return false;
    buffer.append(chunk, static_cast<std::size_t>(n));
  }
  response = buffer.substr(0, nl);
  buffer.erase(0, nl + 1);
  return true;
}

int run_client(const std::string& host, const std::string& port,
               const std::string& one_shot) {
  const int fd = connect_to(host, port);
  if (fd < 0) {
    std::cerr << "cannot connect to " << host << ":" << port << "\n";
    return 1;
  }
  std::string buffer, response;
  int rc = 0;
  if (!one_shot.empty()) {
    if (round_trip(fd, one_shot, response, buffer)) {
      std::cout << response << "\n";
    } else {
      std::cerr << "no response from server\n";
      rc = 1;
    }
  } else {
    std::string line;
    while (std::getline(std::cin, line)) {
      if (line.empty()) continue;
      if (!round_trip(fd, line, response, buffer)) break;
      std::cout << response << "\n" << std::flush;
      if (response == "BYE") break;
    }
  }
  ::close(fd);
  return rc;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string mode = argc > 1 ? argv[1] : "demo";

  if (mode == "demo" && argc == 2) return run_demo();

  if (mode == "server") {
    std::uint16_t port = 7379;
    std::size_t capacity = 100000;
    if (argc > 2 && !parse_port(argv[2], port)) {
      std::cerr << "invalid port: " << argv[2] << "\n";
      return 2;
    }
    if (argc > 3 && !parse_capacity(argv[3], capacity)) {
      std::cerr << "invalid capacity: " << argv[3] << "\n";
      return 2;
    }
    if (argc > 4) {
      print_usage(argv[0]);
      return 2;
    }
    std::string error;
    const int rc = cacheforge::run_server(port, capacity, error);
    if (rc != 0) std::cerr << "server failed: " << error << "\n";
    return rc;
  }

  if (mode == "client" && argc >= 4) {
    std::string one_shot;
    for (int i = 4; i < argc; ++i) {
      if (!one_shot.empty()) one_shot += " ";
      one_shot += argv[i];
    }
    return run_client(argv[2], argv[3], one_shot);
  }

  if (mode == "--help" || mode == "-h" || mode == "help") {
    print_usage(argv[0]);
    return 0;
  }

  print_usage(argv[0]);
  return 2;
}
