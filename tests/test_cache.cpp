// Hand-rolled test harness: zero dependencies, assert-style checks with a
// running count. Exit code is non-zero if any check fails.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "cacheforge/cache.hpp"
#include "cacheforge/protocol.hpp"
#include "cacheforge/snapshot.hpp"

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool cond, const char* expr, int line) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    std::cerr << "FAIL line " << line << ": " << expr << "\n";
  }
}

#define CHECK(cond) check(static_cast<bool>(cond), #cond, __LINE__)

using cacheforge::Cache;
using namespace std::chrono_literals;

void test_basic_get_set_del() {
  Cache c(100);
  std::string v;
  CHECK(!c.get("nope", v));
  c.set("a", "1");
  CHECK(c.get("a", v) && v == "1");
  c.set("a", "2");  // overwrite
  CHECK(c.get("a", v) && v == "2");
  CHECK(c.size() == 1);
  CHECK(c.erase("a"));
  CHECK(!c.erase("a"));
  CHECK(!c.get("a", v));
  CHECK(c.size() == 0);
}

void test_lru_eviction_order() {
  // Single shard so capacity/eviction order is exact, not hash-dependent.
  Cache c(3, 1);
  std::string v;
  c.set("a", "1");
  c.set("b", "2");
  c.set("c", "3");
  CHECK(c.get("a", v));  // a now MRU; b is LRU
  c.set("d", "4");       // evicts b
  CHECK(!c.get("b", v));
  CHECK(c.get("a", v) && c.get("c", v) && c.get("d", v));
  CHECK(c.size() == 3);
  CHECK(c.stats().evictions == 1);

  // Updating an existing key refreshes its recency too.
  Cache c2(2, 1);
  c2.set("x", "1");
  c2.set("y", "2");
  c2.set("x", "9");   // x MRU, y LRU
  c2.set("z", "3");   // evicts y
  CHECK(c2.get("x", v) && v == "9");
  CHECK(!c2.get("y", v));
  CHECK(c2.get("z", v));
}

void test_capacity_never_exceeded() {
  Cache c(50);  // default 16 shards
  for (int i = 0; i < 500; ++i) c.set("k" + std::to_string(i), "v");
  CHECK(c.size() <= c.capacity());
  CHECK(c.stats().evictions > 0);
}

void test_ttl_lazy_expiry() {
  Cache c(100);
  std::string v;
  c.set("short", "lived", 60);      // 60 ms
  c.set("forever", "stays");        // no TTL
  CHECK(c.get("short", v) && v == "lived");
  std::this_thread::sleep_for(90ms);
  CHECK(!c.get("short", v));        // lazily expired on access
  CHECK(c.get("forever", v));
  CHECK(c.stats().expirations == 1);
  CHECK(c.size() == 1);
}

void test_ttl_update_and_erase_expired() {
  Cache c(100);
  std::string v;
  c.set("k", "v1", 50);
  c.set("k", "v2");  // overwrite clears TTL
  std::this_thread::sleep_for(80ms);
  CHECK(c.get("k", v) && v == "v2");

  c.set("gone", "x", 40);
  std::this_thread::sleep_for(70ms);
  CHECK(!c.erase("gone"));  // already expired: not a live delete
  CHECK(c.stats().expirations == 1);
}

void test_active_sweep() {
  Cache c(100);
  c.set("a", "1", 40);
  c.set("b", "2", 40);
  c.set("c", "3");  // no TTL
  std::this_thread::sleep_for(70ms);
  CHECK(c.sweep_expired() == 2);
  CHECK(c.sweep_expired() == 0);  // idempotent
  CHECK(c.size() == 1);
  CHECK(c.stats().expirations == 2);
}

void test_stats_accuracy() {
  Cache c(2, 1);
  std::string v;
  c.set("a", "1");
  c.set("b", "2");
  CHECK(c.get("a", v));    // hit
  CHECK(!c.get("zz", v));  // miss
  c.set("c", "3");         // evicts b (a was refreshed)
  const auto st = c.stats();
  CHECK(st.hits == 1);
  CHECK(st.misses == 1);
  CHECK(st.evictions == 1);
  CHECK(st.expirations == 0);
  CHECK(st.size == 2);
  CHECK(st.capacity == 2);
}

const char* kSnapPath = "cacheforge-test.snapshot";

void test_snapshot_round_trip() {
  {
    Cache c(100);
    c.set("plain", "value");
    c.set("with space key", "value with spaces");  // length-prefixed format
    c.set("timed", "soon", 60'000);                // 60 s TTL survives
    c.set("dead", "gone", 30);
    std::this_thread::sleep_for(60ms);  // dead expires before snapshot
    std::string err;
    CHECK(cacheforge::save_snapshot(c, kSnapPath, err));
  }
  Cache restored(100);
  restored.set("stale", "should be replaced");
  std::string err;
  CHECK(cacheforge::load_snapshot(restored, kSnapPath, err));
  std::string v;
  CHECK(restored.get("plain", v) && v == "value");
  CHECK(restored.get("with space key", v) && v == "value with spaces");
  CHECK(restored.get("timed", v) && v == "soon");
  CHECK(!restored.get("dead", v));    // expired entries are not snapshotted
  CHECK(!restored.get("stale", v));   // load replaces, not merges
  std::remove(kSnapPath);
}

void test_snapshot_corrupt_and_truncated() {
  Cache c(100);
  c.set("keep", "me");
  std::string err;

  CHECK(!cacheforge::load_snapshot(c, "does-not-exist.snapshot", err));
  CHECK(!err.empty());

  {  // garbage file
    std::ofstream out(kSnapPath, std::ios::binary);
    out << "this is not a snapshot at all........";
  }
  CHECK(!cacheforge::load_snapshot(c, kSnapPath, err));

  {  // valid header, truncated record
    Cache src(100);
    src.set("somekey", "somevalue");
    CHECK(cacheforge::save_snapshot(src, kSnapPath, err));
    std::ifstream in(kSnapPath, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
    std::ofstream out(kSnapPath, std::ios::binary | std::ios::trunc);
    out << bytes.substr(0, bytes.size() - 3);  // chop the tail
  }
  CHECK(!cacheforge::load_snapshot(c, kSnapPath, err));

  // Failed loads must leave the existing cache untouched.
  std::string v;
  CHECK(c.get("keep", v) && v == "me");
  std::remove(kSnapPath);
}

void test_protocol_parsing() {
  using cacheforge::CommandType;
  using cacheforge::parse_command;

  CHECK(parse_command("PING").type == CommandType::Ping);
  CHECK(parse_command("  ping  ").type == CommandType::Ping);
  CHECK(parse_command("").type == CommandType::Empty);
  CHECK(parse_command("   ").type == CommandType::Empty);

  auto get = parse_command("GET user:42");
  CHECK(get.type == CommandType::Get && get.key == "user:42");

  auto set = parse_command("SET k v");
  CHECK(set.type == CommandType::Set && !set.ttl_seconds.has_value());

  auto set_ttl = parse_command("set k v ttl 60");
  CHECK(set_ttl.type == CommandType::Set);
  CHECK(set_ttl.ttl_seconds.has_value() && *set_ttl.ttl_seconds == 60);

  CHECK(parse_command("SET k v TTL 0").type == CommandType::Invalid);
  CHECK(parse_command("SET k v TTL -5").type == CommandType::Invalid);
  CHECK(parse_command("SET k v TTL abc").type == CommandType::Invalid);
  CHECK(parse_command("SET k").type == CommandType::Invalid);
  CHECK(parse_command("GET").type == CommandType::Invalid);
  CHECK(parse_command("GET a b").type == CommandType::Invalid);
  CHECK(parse_command("BOGUS a").type == CommandType::Invalid);
  CHECK(parse_command("DEL k").type == CommandType::Del);
  CHECK(parse_command("STATS").type == CommandType::Stats);
  CHECK(parse_command("QUIT").type == CommandType::Quit);
}

void test_protocol_execution() {
  Cache c(100);
  auto run = [&c](const std::string& line) {
    return cacheforge::execute_command(c, cacheforge::parse_command(line));
  };
  CHECK(run("PING") == "PONG");
  CHECK(run("SET a 1") == "OK");
  CHECK(run("GET a") == "VALUE 1");
  CHECK(run("GET missing") == "NOT_FOUND");
  CHECK(run("DEL a") == "DELETED 1");
  CHECK(run("DEL a") == "DELETED 0");
  CHECK(run("SET t v TTL 60") == "OK");
  CHECK(run("GET t") == "VALUE v");
  CHECK(run("STATS").rfind("STATS hits=", 0) == 0);
  CHECK(run("nonsense").rfind("ERROR ", 0) == 0);
  CHECK(run("") == "");
  CHECK(run("QUIT") == "BYE");
}

void test_concurrent_stress() {
  Cache c(1000);  // 16 shards
  constexpr int kThreads = 8;
  constexpr int kOpsPerThread = 20000;
  std::atomic<std::uint64_t> get_calls{0};

  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&c, &get_calls, t] {
      std::string v;
      for (int i = 0; i < kOpsPerThread; ++i) {
        // Overlapping key space across threads: real contention on shards.
        const std::string key = "key:" + std::to_string((i * 31 + t) % 500);
        switch (i % 4) {
          case 0: c.set(key, "v" + std::to_string(i)); break;
          case 1: c.set(key, "v", 5000); break;
          case 2:
            c.get(key, v);
            get_calls.fetch_add(1, std::memory_order_relaxed);
            break;
          default: c.erase(key); break;
        }
      }
    });
  }
  for (auto& th : threads) th.join();

  const auto st = c.stats();
  CHECK(st.size <= st.capacity);
  // Every get is accounted as exactly one hit or one miss.
  CHECK(st.hits + st.misses == get_calls.load());
}

void test_concurrent_same_key() {
  Cache c(100);
  constexpr int kThreads = 8;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&c, t] {
      std::string v;
      for (int i = 0; i < 5000; ++i) {
        c.set("hot", "t" + std::to_string(t));
        c.get("hot", v);
      }
    });
  }
  for (auto& th : threads) th.join();
  std::string v;
  CHECK(c.get("hot", v));
  CHECK(v.rfind("t", 0) == 0);
  CHECK(c.size() == 1);
}

}  // namespace

int main() {
  test_basic_get_set_del();
  test_lru_eviction_order();
  test_capacity_never_exceeded();
  test_ttl_lazy_expiry();
  test_ttl_update_and_erase_expired();
  test_active_sweep();
  test_stats_accuracy();
  test_snapshot_round_trip();
  test_snapshot_corrupt_and_truncated();
  test_protocol_parsing();
  test_protocol_execution();
  test_concurrent_stress();
  test_concurrent_same_key();

  std::cout << g_checks << " checks, " << g_failures << " failures\n";
  if (g_failures == 0) std::cout << "ALL TESTS PASSED\n";
  return g_failures == 0 ? 0 : 1;
}
