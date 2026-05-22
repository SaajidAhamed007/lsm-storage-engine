#include <CLI/CLI.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "lsmdb/storage_engine.h"
#include "lsmdb/utils/version.h"

namespace {

using Clock = std::chrono::steady_clock;

struct Stats {
  double ops_per_sec{0};
  double p50_us{0};
  double p99_us{0};
  double total_ms{0};
};

Stats Summarize(const std::vector<double> &latencies_us, double total_ms) {
  Stats s;
  s.total_ms = total_ms;
  if (latencies_us.empty()) {
    return s;
  }
  auto sorted = latencies_us;
  std::sort(sorted.begin(), sorted.end());
  s.p50_us = sorted[sorted.size() / 2];
  s.p99_us = sorted[static_cast<std::size_t>(sorted.size() * 0.99)];
  s.ops_per_sec = (latencies_us.size() * 1000.0) / total_ms;
  return s;
}

void PrintStats(const std::string &name, const Stats &s) {
  std::cout << name << ": " << s.ops_per_sec << " ops/s, p50=" << s.p50_us
            << " us, p99=" << s.p99_us << " us, total=" << s.total_ms
            << " ms\n";
}

// Defaults to the system temp dir, which on many Linux setups is tmpfs — where
// fsync is a no-op and every durability number is meaningless. Use --dir to
// point the benchmark at real storage.
std::filesystem::path g_bench_root;

std::filesystem::path BenchDb(const std::string &name) {
  const auto base = g_bench_root.empty()
                        ? std::filesystem::temp_directory_path()
                        : g_bench_root;
  auto path = base / ("lsmdb_bench_" + name);
  std::filesystem::remove_all(path);
  return path;
}

} // namespace

int main(int argc, char **argv) {
  CLI::App app{"lsmdb benchmarks"};
  std::size_t n = 10000;
  std::string out_path;
  bool sync_writes = false;
  app.add_option("-n,--ops", n, "Number of operations")->capture_default_str();
  app.add_option("-o,--output", out_path, "Optional results file path");
  app.add_flag("-s,--sync", sync_writes,
               "fsync the WAL on every write (durable, far slower)");
  std::string dir;
  app.add_option("-d,--dir", dir,
                 "Parent directory for benchmark databases (default: system "
                 "temp dir, which is often tmpfs and makes fsync a no-op)");
  CLI11_PARSE(app, argc, argv);

  g_bench_root = dir;

  const auto root_for_report = g_bench_root.empty()
                                   ? std::filesystem::temp_directory_path()
                                   : g_bench_root;
  std::cout << "lsmdb bench " << lsmdb::VersionString() << " n=" << n
            << " sync_writes=" << (sync_writes ? "true" : "false")
            << " dir=" << root_for_report.string() << '\n';

  std::ostringstream report;

  // Write benchmark
  {
    const auto root = BenchDb("write");
    lsmdb::DBOptions opts;
    opts.db_path = root;
    opts.options.sync_writes = sync_writes;
    opts.options.write_buffer_size = 1 * 1024 * 1024;
    auto opened = lsmdb::StorageEngine::Open(opts);
    if (!opened.ok()) {
      std::cerr << opened.status().ToString() << '\n';
      return 1;
    }
    auto &db = opened.value();
    std::vector<double> lats;
    lats.reserve(n);
    const auto t0 = Clock::now();
    for (std::size_t i = 0; i < n; ++i) {
      const auto key = "k" + std::to_string(i);
      const auto val = "v" + std::to_string(i);
      const auto a = Clock::now();
      if (!db.Put(key, val).ok()) {
        std::cerr << "put failed\n";
        return 1;
      }
      const auto b = Clock::now();
      lats.push_back(std::chrono::duration<double, std::micro>(b - a).count());
    }
    const auto t1 = Clock::now();
    const double total_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    const auto stats = Summarize(lats, total_ms);
    PrintStats("write", stats);
    report << "write," << stats.ops_per_sec << ',' << stats.p50_us << ','
           << stats.p99_us << ',' << stats.total_ms << '\n';
    (void)db.Close();
    std::filesystem::remove_all(root);
  }

  // Read benchmark
  {
    const auto root = BenchDb("read");
    lsmdb::DBOptions opts;
    opts.db_path = root;
    opts.options.sync_writes = sync_writes;
    opts.options.write_buffer_size = 512 * 1024;
    auto opened = lsmdb::StorageEngine::Open(opts);
    if (!opened.ok()) {
      return 1;
    }
    auto &db = opened.value();
    for (std::size_t i = 0; i < n; ++i) {
      if (!db.Put("k" + std::to_string(i), "v" + std::to_string(i)).ok()) {
        return 1;
      }
    }
    (void)db.Flush();

    std::vector<double> lats;
    lats.reserve(n);
    const auto t0 = Clock::now();
    for (std::size_t i = 0; i < n; ++i) {
      const auto a = Clock::now();
      auto got = db.Get("k" + std::to_string(i));
      const auto b = Clock::now();
      if (!got.ok()) {
        return 1;
      }
      lats.push_back(std::chrono::duration<double, std::micro>(b - a).count());
    }
    const auto t1 = Clock::now();
    const double total_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    const auto stats = Summarize(lats, total_ms);
    PrintStats("read", stats);
    report << "read," << stats.ops_per_sec << ',' << stats.p50_us << ','
           << stats.p99_us << ',' << stats.total_ms << '\n';

    // Missing-key lookups exercise bloom filters.
    const auto m0 = Clock::now();
    for (std::size_t i = 0; i < n; ++i) {
      (void)db.Get("missing-" + std::to_string(i));
    }
    const auto m1 = Clock::now();
    const double missing_ms =
        std::chrono::duration<double, std::milli>(m1 - m0).count();
    std::cout << "missing_read: " << (n * 1000.0) / missing_ms
              << " ops/s, total=" << missing_ms << " ms\n";
    report << "missing_read," << (n * 1000.0) / missing_ms << ",,,"
           << missing_ms << '\n';

    (void)db.Close();
    std::filesystem::remove_all(root);
  }

  // Recovery benchmark
  {
    const auto root = BenchDb("recovery");
    lsmdb::DBOptions opts;
    opts.db_path = root;
    opts.options.sync_writes = sync_writes;
    {
      auto opened = lsmdb::StorageEngine::Open(opts);
      if (!opened.ok()) {
        return 1;
      }
      auto &db = opened.value();
      for (std::size_t i = 0; i < n; ++i) {
        if (!db.Put("k" + std::to_string(i), "v").ok()) {
          return 1;
        }
      }
      (void)db.Close();
    }
    const auto t0 = Clock::now();
    auto opened = lsmdb::StorageEngine::Open(opts);
    const auto t1 = Clock::now();
    if (!opened.ok()) {
      return 1;
    }
    const double total_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::cout << "recovery: " << total_ms << " ms for " << n << " keys\n";
    report << "recovery_ms," << total_ms << ",,," << n << '\n';
    (void)opened.value().Close();
    std::filesystem::remove_all(root);
  }

  // Compaction benchmark
  {
    const auto root = BenchDb("compaction");
    lsmdb::DBOptions opts;
    opts.db_path = root;
    opts.options.sync_writes = sync_writes;
    opts.options.write_buffer_size = 8 * 1024;
    opts.options.size_tiered_threshold = 4;
    auto opened = lsmdb::StorageEngine::Open(opts);
    if (!opened.ok()) {
      return 1;
    }
    auto &db = opened.value();
    for (std::size_t i = 0; i < n; ++i) {
      if (!db.Put("k" + std::to_string(i % 100), "v" + std::to_string(i))
               .ok()) {
        return 1;
      }
      if (i % 200 == 0) {
        (void)db.Flush();
      }
    }
    const auto t0 = Clock::now();
    if (!db.Compact().ok()) {
      return 1;
    }
    const auto t1 = Clock::now();
    const double total_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::cout << "compaction: " << total_ms << " ms\n";
    report << "compaction_ms," << total_ms << '\n';
    (void)db.Close();
    std::filesystem::remove_all(root);
  }

  // Range scan benchmark
  {
    const auto root = BenchDb("range");
    lsmdb::DBOptions opts;
    opts.db_path = root;
    opts.options.sync_writes = sync_writes;
    auto opened = lsmdb::StorageEngine::Open(opts);
    if (!opened.ok()) {
      return 1;
    }
    auto &db = opened.value();
    for (std::size_t i = 0; i < n; ++i) {
      if (!db.Put("k" + std::to_string(i), "v").ok()) {
        return 1;
      }
    }
    (void)db.Flush();
    const auto t0 = Clock::now();
    std::size_t count = 0;
    auto it = db.NewIterator();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      ++count;
    }
    const auto t1 = Clock::now();
    const double total_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double ops = (count * 1000.0) / total_ms;
    std::cout << "range_scan: " << ops << " keys/s, count=" << count
              << ", total=" << total_ms << " ms\n";
    report << "range_scan," << ops << ",,," << count << ',' << total_ms << '\n';
    (void)db.Close();
    std::filesystem::remove_all(root);
  }

  if (!out_path.empty()) {
    std::filesystem::create_directories(
        std::filesystem::path(out_path).parent_path());
    std::ofstream out(out_path);
    out << "metric,ops_per_sec_or_ms,p50_us,p99_us,extra\n";
    out << report.str();
    std::cout << "wrote " << out_path << '\n';
  }

  return 0;
}
