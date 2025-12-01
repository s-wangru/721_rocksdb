// tools/diva_sparse_loader.cc
#include <cassert>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <memory>
#include <chrono>
#include <iostream>
#include <type_traits>

#include "rocksdb/db.h"
#include "rocksdb/options.h"
#include "rocksdb/slice.h"
#include "rocksdb/write_batch.h"
#include "table/diva/diva_range_filter.h" 

using namespace rocksdb;

static std::string Key(uint64_t k) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%016" PRIu64, k);
  return std::string(buf);
}

struct Args {
  std::string db = "/tmp/diva_db";
  uint64_t total_keys = 100000000;  // logical keyspace size
  uint64_t stripe_period = 1600000; // distance between stripe starts
  uint64_t stripe_width  = 1000000; // keys written per stripe
  uint32_t value_size = 32;
  uint32_t batch = 1000;
};

static Args parse(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    auto s = std::string(argv[i]);
    auto eat = [&](const char* flag, auto& out) {
      std::string p = std::string(flag) + "=";
      if (s.rfind(p, 0) == 0) {
        if constexpr (std::is_same_v<std::decay_t<decltype(out)>, std::string>) {
          out = s.substr(p.size());
        } else {
          using T = std::decay_t<decltype(out)>;
          unsigned long long v = std::strtoull(s.c_str() + p.size(), nullptr, 10);
          out = static_cast<T>(v);
        }
        return true;
      }
      return false;
    };
    if (eat("--db", a.db)) continue;
    if (eat("--total_keys", a.total_keys)) continue;
    if (eat("--stripe_period", a.stripe_period)) continue;
    if (eat("--stripe_width", a.stripe_width)) continue;
    if (eat("--value_size", a.value_size)) continue;
    if (eat("--batch", a.batch)) continue;
    if (s == "--help" || s == "-h") {
      std::cout <<
        "usage: diva_sparse_loader "
        "[--db=/path]\n"
        "[--total_keys=N] [--stripe_period=N] [--stripe_width=N]\n"
        "[--value_size=B] [--batch=N]\n";
      std::exit(0);
    }
  }
  if (a.stripe_width == 0 || a.stripe_period == 0 || a.stripe_width > a.stripe_period) {
    std::cerr << "Invalid stripe params: need 0 < stripe_width <= stripe_period\n";
    std::exit(2);
  }
  return a;
}

int main(int argc, char** argv) {
  Args args = parse(argc, argv);

  Options opts;
  opts.create_if_missing = true;
  // Keep files small & fragmented, avoid compression requirements:
  opts.compression = kNoCompression;
  opts.disable_auto_compactions = true;
  opts.level_compaction_dynamic_level_bytes = false;
  opts.target_file_size_base = 8ull << 20; // 8MB sst
  opts.write_buffer_size = 8ull << 20;     // 8MB memtable
  opts.max_write_buffer_number = 8;
  opts.max_background_flushes = 8;
  opts.max_background_compactions = 1;

  DB* db_raw = nullptr;
  Status s = DB::Open(opts, args.db, &db_raw);
  if (!s.ok()) {
    std::cerr << "Open failed: " << s.ToString() << "\n";
    return 1;
  }
  std::unique_ptr<DB> db(db_raw);
  rocksdb::DivaRangeFilter::SetEnabled(false);

  std::string value(args.value_size, 'v');
  WriteOptions wopt;
  wopt.disableWAL = true;

  uint64_t written = 0;
  auto t0 = std::chrono::steady_clock::now();

  for (uint64_t base = 0; base < args.total_keys; base += args.stripe_period) {
    uint64_t start = base;
    uint64_t end   = std::min(base + args.stripe_width, args.total_keys);

    WriteBatch wb;
    uint32_t in_batch = 0;

    for (uint64_t k = start; k < end; ++k) {
      wb.Put(Key(k), value);
      if (++in_batch >= args.batch) {
        s = db->Write(wopt, &wb);
        if (!s.ok()) { std::cerr << "Write failed: " << s.ToString() << "\n"; return 1; }
        wb.Clear(); in_batch = 0;
      }
    }
    if (in_batch) {
      s = db->Write(wopt, &wb);
      if (!s.ok()) { std::cerr << "Write failed: " << s.ToString() << "\n"; return 1; }
    }

    // Force a small SST per stripe to keep fragmentation high.
    FlushOptions fopt; fopt.wait = true;
    s = db->Flush(fopt);
    if (!s.ok()) { std::cerr << "Flush failed: " << s.ToString() << "\n"; return 1; }

    written += (end - start);
    if ((written / args.stripe_width) % 10 == 0) {
      std::cerr << "stripes written: " << (written / args.stripe_width) << "\n";
    }
  }

  auto t1 = std::chrono::steady_clock::now();
  double sec = std::chrono::duration<double>(t1 - t0).count();
  std::cout << "Wrote " << written << " keys in " << sec << " sec ("
            << (written / std::max(1.0, sec)) << " ops/s)\n";
  return 0;
}
