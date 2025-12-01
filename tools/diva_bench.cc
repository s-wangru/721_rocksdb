// tools/diva_range_bench.cc
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <gflags/gflags.h>

#include "rocksdb/db.h"
#include "rocksdb/options.h"
#include "rocksdb/slice.h"
#include "rocksdb/env.h"
#include "table/diva/diva_range_filter.h"  // toggle API

using rocksdb::DB;
using rocksdb::Iterator;
using rocksdb::Options;
using rocksdb::ReadOptions;
using rocksdb::Slice;
using rocksdb::Status;

DEFINE_string(db, "/tmp/rocksdb", "Path to an existing RocksDB database");
DEFINE_bool(readonly, true, "Open DB read-only");
DEFINE_int32(threads, 1, "Number of reader threads");
DEFINE_uint64(num, 100000, "Total number of range queries across all threads");
DEFINE_uint64(keyspace, 1000000, "Approx keyspace size (for generating start keys)");
DEFINE_int32(range_len, 100, "Max keys to scan per range query (if no upper bound)");
DEFINE_bool(use_upper_bound, true, "Use iterate_upper_bound to cap range");
DEFINE_string(diva_mode, "both", "Diva mode: on|off|both");
DEFINE_bool(verify_checksums, false, "ReadOptions.verify_checksums");
DEFINE_bool(fill_cache, false, "ReadOptions.fill_cache");

static inline std::string FormatKey(uint64_t k) {
  // Matches db_bench’s default 16-digit decimal format
  char buf[32];
  snprintf(buf, sizeof(buf), "%016" PRIu64, k);
  return std::string(buf);
}

struct RunConfig {
  bool diva_on;
};

struct RunResult {
  double secs = 0.0;
  uint64_t ops = 0;
  uint64_t keys_scanned = 0;
};

static RunResult RunOnce(DB* db, const RunConfig& cfg) {
  // Toggle Diva globally
  rocksdb::DivaRangeFilter::SetEnabled(cfg.diva_on);

  std::atomic<uint64_t> issued{0};
  std::atomic<uint64_t> scanned{0};

  auto* env = rocksdb::Env::Default();
  const uint64_t start_us = env->NowMicros();

  auto worker = [&](int tid) {
    std::mt19937_64 rng(static_cast<uint64_t>(tid) ^ 0x9e3779b97f4a7c15ULL);
    std::uniform_int_distribution<uint64_t> dist(0, FLAGS_keyspace ? FLAGS_keyspace - 1 : 0);

    while (true) {
      uint64_t my_idx = issued.fetch_add(1, std::memory_order_relaxed);
      if (my_idx >= FLAGS_num) break;

      // Pick a start key (db_bench-compatible format).
      std::string s = FormatKey(dist(rng));

      std::unique_ptr<const Slice> ub_guard;
      Slice upper;

      ReadOptions ro;
      ro.verify_checksums = FLAGS_verify_checksums;
      ro.fill_cache = FLAGS_fill_cache;

      if (FLAGS_use_upper_bound) {
        // cheap upper bound: next decimal key after adding range_len
        std::string u = FormatKey(std::min<uint64_t>(UINT64_MAX, std::stoull(s) + (uint64_t)FLAGS_range_len));
        upper = Slice(u);
        ro.iterate_upper_bound = &upper;
      }

      std::unique_ptr<Iterator> it(db->NewIterator(ro));
      uint64_t local_scanned = 0;

      for (it->Seek(s); it->Valid(); it->Next()) {
        ++local_scanned;
        if (!FLAGS_use_upper_bound && local_scanned >= (uint64_t)FLAGS_range_len) break;
      }
      scanned.fetch_add(local_scanned, std::memory_order_relaxed);
    }
  };

  std::vector<std::thread> threads;
  threads.reserve(FLAGS_threads);
  for (int t = 0; t < FLAGS_threads; ++t) threads.emplace_back(worker, t);
  for (auto& th : threads) th.join();

  const uint64_t end_us = env->NowMicros();
  RunResult r;
  r.secs = (end_us - start_us) / 1e6;
  r.ops = issued.load();
  r.keys_scanned = scanned.load();
  return r;
}

int main(int argc, char** argv) {
  gflags::SetUsageMessage("diva_range_bench --db=<path> [--diva_mode=on|off|both] "
                          "[--num=N] [--threads=T] [--keyspace=K] "
                          "[--range_len=L] [--use_upper_bound=true|false]");
  gflags::ParseCommandLineFlags(&argc, &argv, true);

  Options opts;
  opts.create_if_missing = false;  // we do not generate data here

  std::unique_ptr<DB> db;
  Status st;
  if (FLAGS_readonly) {
    st = DB::OpenForReadOnly(opts, FLAGS_db, &db);
  } else {
    st = DB::Open(opts, FLAGS_db, &db);
  }
  if (!st.ok()) {
    fprintf(stderr, "open error: %s\n", st.ToString().c_str());
    return 1;
  }

  auto print_result = [&](const char* tag, const RunResult& r, bool diva_on) {
    double qps = r.secs > 0 ? r.ops / r.secs : 0.0;
    double kpqs = r.secs > 0 ? r.keys_scanned / r.secs : 0.0;
    printf("=== %s (diva=%s) ===\n", tag, diva_on ? "on" : "off");
    printf("ops: %" PRIu64 ", time: %.4fs, ops/sec: %.2f, keys_scanned: %" PRIu64 ", keys/sec: %.2f\n",
           r.ops, r.secs, qps, r.keys_scanned, kpqs);
  };

  const std::string mode = FLAGS_diva_mode;
  if (mode == "on") {
    RunResult r = RunOnce(db.get(), RunConfig{true});
    print_result("readrange", r, true);
  } else if (mode == "off") {
    RunResult r = RunOnce(db.get(), RunConfig{false});
    print_result("readrange", r, false);
  } else if (mode == "both") {
    RunResult r0 = RunOnce(db.get(), RunConfig{false});
    print_result("readrange", r0, false);
    RunResult r1 = RunOnce(db.get(), RunConfig{true});
    print_result("readrange", r1, true);
  } else {
    fprintf(stderr, "--diva_mode must be on|off|both (got %s)\n", mode.c_str());
    return 2;
  }

  return 0;
}
