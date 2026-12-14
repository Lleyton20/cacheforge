// Mixed GET/SET benchmark. Usage:
//   cacheforge-bench [threads=4] [total_ops=2000000] [keys=100000]
// Workload: 80% GET / 20% SET over a pre-populated key space, uniform random.
// Per-operation latency is measured with steady_clock around each call, so
// percentiles include timer overhead (tens of ns); throughput is total
// wall-clock for the whole run.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "cacheforge/cache.hpp"

namespace {

struct XorShift64 {
  std::uint64_t state;
  std::uint64_t next() {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1DULL;
  }
};

std::uint64_t percentile(const std::vector<std::uint32_t>& sorted, double p) {
  if (sorted.empty()) return 0;
  const std::size_t idx = static_cast<std::size_t>(
      p * static_cast<double>(sorted.size() - 1) + 0.5);
  return sorted[idx];
}

}  // namespace

int main(int argc, char** argv) {
  const int threads = argc > 1 ? std::stoi(argv[1]) : 4;
  const std::uint64_t total_ops =
      argc > 2 ? std::stoull(argv[2]) : 2'000'000;
  const std::size_t num_keys = argc > 3 ? std::stoull(argv[3]) : 100'000;
  if (threads < 1 || total_ops == 0 || num_keys == 0) {
    std::cerr << "usage: cacheforge-bench [threads] [total_ops] [keys]\n";
    return 2;
  }

  std::vector<std::string> keys;
  keys.reserve(num_keys);
  for (std::size_t i = 0; i < num_keys; ++i)
    keys.push_back("key:" + std::to_string(i));
  const std::string value(32, 'x');

  cacheforge::Cache cache(num_keys * 2);  // headroom: measure ops, not eviction
  for (const auto& k : keys) cache.set(k, value);

  const std::uint64_t ops_per_thread = total_ops / threads;
  std::vector<std::vector<std::uint32_t>> latencies(threads);

  const auto start = std::chrono::steady_clock::now();
  std::vector<std::thread> workers;
  for (int t = 0; t < threads; ++t) {
    workers.emplace_back([&, t] {
      XorShift64 rng{0x9E3779B97F4A7C15ULL + static_cast<std::uint64_t>(t + 1)};
      auto& lat = latencies[t];
      lat.reserve(ops_per_thread);
      std::string out;
      for (std::uint64_t i = 0; i < ops_per_thread; ++i) {
        const std::string& key = keys[rng.next() % num_keys];
        const bool is_get = (rng.next() % 100) < 80;
        const auto t0 = std::chrono::steady_clock::now();
        if (is_get) {
          cache.get(key, out);
        } else {
          cache.set(key, value);
        }
        const auto t1 = std::chrono::steady_clock::now();
        lat.push_back(static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                .count()));
      }
    });
  }
  for (auto& w : workers) w.join();
  const auto end = std::chrono::steady_clock::now();

  const double seconds =
      std::chrono::duration_cast<std::chrono::duration<double>>(end - start)
          .count();
  const std::uint64_t done = ops_per_thread * threads;

  std::vector<std::uint32_t> all;
  all.reserve(done);
  for (auto& lat : latencies) all.insert(all.end(), lat.begin(), lat.end());
  std::sort(all.begin(), all.end());

  const auto st = cache.stats();
  std::cout << "threads=" << threads << " ops=" << done
            << " keys=" << num_keys << " workload=80% GET / 20% SET\n"
            << "elapsed=" << seconds << "s\n"
            << "throughput=" << static_cast<std::uint64_t>(done / seconds)
            << " ops/sec\n"
            << "latency p50=" << percentile(all, 0.50) / 1000.0 << "us"
            << " p95=" << percentile(all, 0.95) / 1000.0 << "us"
            << " p99=" << percentile(all, 0.99) / 1000.0 << "us\n"
            << "hits=" << st.hits << " misses=" << st.misses
            << " evictions=" << st.evictions << " size=" << st.size << "\n";
  return 0;
}
