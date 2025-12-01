// tools/ngram_bench.cc
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <iomanip>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <mutex>

#include "rocksdb/cache.h"
#include "rocksdb/db.h"
#include "rocksdb/filter_policy.h"
#include "rocksdb/options.h"
#include "rocksdb/perf_level.h"
#include "rocksdb/slice.h"
#include "rocksdb/slice_transform.h"
#include "rocksdb/statistics.h"
#include "rocksdb/table.h"
#include "rocksdb/iostats_context.h"
#include "rocksdb/utilities/options_util.h"
#include "db/db_impl/db_impl.h"

// If your factory is declared in include/rocksdb/filter_policy.h, this is enough.
// If you kept a local declaration instead, this include is still harmless:
#include "util/ngram_filter_policy.h"

#ifndef ROCKSDB_NAMESPACE
#define ROCKSDB_NAMESPACE rocksdb
#endif
using namespace ROCKSDB_NAMESPACE;

static inline unsigned hexval(char c) {
  if ('0' <= c && c <= '9') return c - '0';
  if ('a' <= c && c <= 'f') return 10 + (c - 'a');
  if ('A' <= c && c <= 'F') return 10 + (c - 'A');
  return 0xFF;
}

struct Args {
  std::string db_path = "/tmp/rocks-ngram-bench";
  std::string policy = "ngram";   // ngram|bloom|none
  uint32_t bits = 6;              // bits per token (ngram) or per key (bloom)
  uint32_t gram = 3;              // n for n-gram
  uint32_t probes = 6;            // k probes for n-gram
  uint64_t num_keys = 5'000'000;
  uint32_t key_len = 16;
  uint32_t value_size = 100;
  uint64_t reads = 3'000'000;     // total ops across all threads
  uint32_t threads = 16;
  bool partitioned = true;
  uint32_t cache_mb = 512;

  // Seek+scan parameters (prefix-targeted scanning)
  uint32_t scan_len = 32;         // keys per seek+scan

  // Range/contains scan parameters
  uint32_t range_len = 1024;      // keys per range/contains scan
  uint32_t readahead_kb = 256;    // iterator readahead size

  // Prefix behavior (for seekscan workload)
  uint32_t prefix_len = 8;        // 0 disables prefix extractor

  // Workload types:
  //   get | seekscan | rangescan | containsscan | mixed (50% get, 50% rangescan)
  std::string workload = "containsscan";

  // %xxxx% needle setup
  std::string needle_ascii;       // e.g., "xxxx"
  std::string needle_hex;         // e.g., "78687878"
  uint32_t needle_len = 4;        // used if no needle provided => random needle per thread

  uint64_t seed = 42;
  bool compact_after_fill = true;
};

static std::string PadKey(uint64_t id, uint32_t key_len, uint32_t prefix_len) {
  // Format: [prefix (prefix_len bytes from high bits of id)][id big-endian in tail]
  std::string k(key_len, '\0');
  uint64_t prefix = (prefix_len > 0) ? (id >> 32) : 0;
  for (uint32_t i = 0; i < prefix_len && i < key_len; ++i) {
    k[i] = static_cast<char>((prefix >> (8 * (prefix_len - 1 - i))) & 0xFF);
  }
  for (uint32_t i = 0; i < 8 && (key_len - 1 - i) >= prefix_len; ++i) {
    k[key_len - 1 - i] = static_cast<char>((id >> (8 * i)) & 0xFF);
  }
  return k;
}

static void PrintHist(const char* name, const HistogramData& h) {
  std::cout << std::fixed << std::setprecision(2);
  std::cout << name
            << " p50=" << h.median
            << " p95=" << h.percentile95
            << " p99=" << h.percentile99
            << " avg=" << h.average
            << " max=" << h.max << " (micros)\n";
}

static void PrintTicker(Statistics* st, Tickers t, const char* name, uint64_t base=0) {
  uint64_t v = st ? st->getTickerCount(t) : 0;
  if (base) v -= base;
  std::cout << "  " << std::left << std::setw(28) << name << " : " << v << "\n";
}

static std::shared_ptr<const FilterPolicy> MakePolicy(const Args& a) {
  if (a.policy == "ngram") {
    return std::shared_ptr<const FilterPolicy>(NewNGramFilterPolicy(a.bits, a.gram, a.probes));
  } else if (a.policy == "bloom") {
    return std::shared_ptr<const FilterPolicy>(NewBloomFilterPolicy(a.bits));
  } else if (a.policy == "none") {
    return nullptr;
  } else {
    std::cerr << "Unknown policy: " << a.policy << " (falling back to bloom)\n";
    return std::shared_ptr<const FilterPolicy>(NewBloomFilterPolicy(a.bits));
  }
}

static Options MakeOptions(const Args& a, std::shared_ptr<Cache> cache, std::shared_ptr<const FilterPolicy> fp) {
  Options opts;
  opts.create_if_missing = true;
  opts.statistics = CreateDBStatistics();
  opts.stats_dump_period_sec = 30;

  BlockBasedTableOptions tbo;
  tbo.block_cache = cache;
  tbo.cache_index_and_filter_blocks = true;
  tbo.partition_filters = a.partitioned;
  tbo.whole_key_filtering = true;
  tbo.optimize_filters_for_memory = true;
  tbo.filter_policy = fp;

  if (a.prefix_len > 0) {
    opts.prefix_extractor.reset(NewFixedPrefixTransform(a.prefix_len));
  }

  opts.table_factory.reset(NewBlockBasedTableFactory(tbo));
  return opts;
}

static void FillDB(DB* db, const Args& a) {
  WriteOptions w;
  std::string value(a.value_size, 'x');
  for (uint64_t i = 0; i < a.num_keys; ++i) {
    std::string k = PadKey(i, a.key_len, a.prefix_len);
    Status s = db->Put(w, k, value);
    if (!s.ok()) {
      std::cerr << "Put failed: " << s.ToString() << "\n";
      std::exit(1);
    }
    if ((i + 1) % 1'000'000 == 0) std::cout << "  inserted " << (i + 1) << "\n";
  }
  if (a.compact_after_fill) {
    std::cout << "  Compacting...\n";
    db->Flush(FlushOptions());
    db->CompactRange(CompactRangeOptions(), nullptr, nullptr);
  }
}

struct BenchResult {
  double secs = 0.0;
  uint64_t ops = 0;
  HistogramData get_hist{};

  // Range/contains scan timing (whole scan latency)
  double scan_p50 = 0, scan_p95 = 0, scan_p99 = 0, scan_avg = 0, scan_max = 0;

  // Contains-scan counters
  uint64_t contains_keys_checked = 0;
  uint64_t contains_matches = 0;
};

static void ComputePercentiles(std::vector<double>& samples,
                               double* p50, double* p95, double* p99,
                               double* avg, double* maxv) {
  if (samples.empty()) { *p50=*p95=*p99=*avg=*maxv=0; return; }
  std::sort(samples.begin(), samples.end());
  auto pct = [&](double p) {
    size_t i = std::min(samples.size() - 1, static_cast<size_t>(p * (samples.size() - 1)));
    return samples[i];
  };
  double sum = 0; for (double v : samples) sum += v;
  *avg = sum / samples.size();
  *p50 = pct(0.50);
  *p95 = pct(0.95);
  *p99 = pct(0.99);
  *maxv = samples.back();
}

static std::string ParseNeedle(const Args& a, std::mt19937_64* rng) {
  if (!a.needle_hex.empty()) {
    const std::string& hex = a.needle_hex;
    if (hex.size() % 2 != 0) {
      std::cerr << "needle_hex must have even length\n";
      std::exit(1);
    }
    std::string out;
    out.resize(hex.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) {
      unsigned hi = hexval(hex[2*i]);
      unsigned lo = hexval(hex[2*i+1]);
      if (hi == 0xFF || lo == 0xFF) {
        std::cerr << "needle_hex contains non-hex char\n";
        std::exit(1);
      }
      out[i] = static_cast<char>((hi << 4) | lo);
    }
    return out;
  }
  if (!a.needle_ascii.empty()) return a.needle_ascii;
  // random needle of length needle_len
  std::string n(std::max(1u, a.needle_len), '\0');
  std::uniform_int_distribution<int> byte(0, 255);
  for (auto& c : n) c = static_cast<char>(byte(*rng));
  return n;
}

static bool ContainsBytes(const Slice& hay, const std::string& needle) {
  if (needle.empty()) return true;
  const char* h = hay.data();
  size_t n = hay.size(), m = needle.size();
  if (m > n) return false;
  // naive search is fine for small keys
  for (size_t i = 0; i + m <= n; ++i) {
    if (std::memcmp(h + i, needle.data(), m) == 0) return true;
  }
  return false;
}

static BenchResult RunReads(DB* db, const Args& a) {
  auto* st = db->GetOptions().statistics.get();

  // Enable timing counters and reset IO stats (portably).
  SetPerfLevel(PerfLevel::kEnableTime);
  get_iostats_context()->Reset();

  // Ticker baselines
  uint64_t base_bloom_useful = st ? st->getTickerCount(BLOOM_FILTER_USEFUL) : 0;
  uint64_t base_bloom_prefix_useful = st ? st->getTickerCount(BLOOM_FILTER_PREFIX_USEFUL) : 0;
  uint64_t base_cache_hit = st ? st->getTickerCount(BLOCK_CACHE_HIT) : 0;
  uint64_t base_cache_miss = st ? st->getTickerCount(BLOCK_CACHE_MISS) : 0;

  // IO stat baselines
  IOStatsContext* ios0 = get_iostats_context();
  uint64_t base_bytes_written    = ios0->bytes_written;
  uint64_t base_bytes_read       = ios0->bytes_read;
  uint64_t base_open_nanos       = ios0->open_nanos;
  uint64_t base_allocate_nanos   = ios0->allocate_nanos;
  uint64_t base_write_nanos      = ios0->write_nanos;
  uint64_t base_read_nanos       = ios0->read_nanos;
  uint64_t base_range_sync_nanos = ios0->range_sync_nanos;
  uint64_t base_fsync_nanos      = ios0->fsync_nanos;
  uint64_t base_prepare_write_ns = ios0->prepare_write_nanos;
  uint64_t base_logger_nanos     = ios0->logger_nanos;
  uint64_t base_cpu_write_nanos  = ios0->cpu_write_nanos;
  uint64_t base_cpu_read_nanos   = ios0->cpu_read_nanos;

  std::atomic<uint64_t> done{0};
  auto start = std::chrono::steady_clock::now();

  // Global aggregation
  static std::mutex agg_mu;
  static std::vector<double> all_scan_samples;
  static uint64_t all_contains_checked = 0;
  static uint64_t all_contains_matches = 0;
  all_scan_samples.clear();
  all_contains_checked = 0;
  all_contains_matches = 0;
  
  if (a.workload == "containsscan") {
   std::mt19937_64 seed_rng(a.seed);
   const std::string probe = ParseNeedle(a, &seed_rng); // your existing helper
   auto* dbi = static_cast<DBImpl*>(db);
   std::vector<uint64_t> cand;
   Status ps = dbi->PrefilterFilesByUserKey(Slice(probe), &cand, /*no_io=*/false);
   if (ps.ok()) {
     ColumnFamilyMetaData meta;
     db->GetColumnFamilyMetaData(&meta);
     size_t total = 0;
     for (auto& l : meta.levels) total += l.files.size();
     std::cout << "[prefilter] candidate ssts: " << cand.size()
               << " / " << total << " ("
               << (total ? (100.0 * cand.size() / total) : 0.0) << "%)\n";
   } else {
     std::cout << "[prefilter] skipped: " << ps.ToString() << "\n";
   }
 }

  auto worker = [&](uint32_t tid) {
    std::mt19937_64 rng(a.seed + tid);
    std::uniform_int_distribution<uint64_t> dist(0, a.num_keys - 1);
    std::uniform_int_distribution<int> coin(0, 1); // for mixed workload

    // establish this thread's needle (if not provided)
    const std::string thread_needle = ParseNeedle(a, &rng);

    ReadOptions ro;
    ro.verify_checksums = false;
    ro.readahead_size = static_cast<size_t>(a.readahead_kb) * 1024ULL; // for range/contains scans
    if (a.prefix_len == 0) ro.total_order_seek = true; // safer seeks without prefix extractor

    uint64_t local = 0;
    std::vector<double> scan_samples;
    scan_samples.reserve(4096);
    uint64_t contains_checked = 0;
    uint64_t contains_matches = 0;

    auto do_get = [&]() {
      uint64_t id = dist(rng);
      std::string key = PadKey(id, a.key_len, a.prefix_len);
      std::string v;
      Status s = db->Get(ro, key, &v);
      (void)s;
    };

    auto do_seekscan = [&]() {
      uint64_t id = dist(rng);
      std::string prefix = PadKey(id, a.key_len, a.prefix_len);
      for (uint32_t i = a.prefix_len; i < a.key_len; ++i) prefix[i] = 0;

      std::unique_ptr<Iterator> it(db->NewIterator(ro));
      it->Seek(prefix);
      uint32_t n = 0;
      volatile uint8_t sink = 0;
      for (; it->Valid() && n < a.scan_len; ++n) {
        Slice v = it->value();
        if (v.size()) sink ^= v.data()[0]; // touch value to force data block read
        it->Next();
      }
      (void)sink;
    };

    auto do_rangescan = [&]() {
      uint64_t id = dist(rng);
      std::string start_key = PadKey(id, a.key_len, a.prefix_len);

      auto t0 = std::chrono::high_resolution_clock::now();
      std::unique_ptr<Iterator> it(db->NewIterator(ro));
      it->Seek(start_key);

      uint32_t n = 0;
      volatile uint8_t sink = 0;
      for (; it->Valid() && n < a.range_len; ++n) {
        Slice v = it->value();
        if (v.size()) sink ^= v.data()[0];
        it->Next();
      }
      (void)sink;
      auto t1 = std::chrono::high_resolution_clock::now();
      double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
      if ((local & 7) == 0) scan_samples.push_back(us);
    };

    auto do_containsscan = [&]() {
      // LIKE '%needle%': start at a random key and scan forward range_len keys,
      // counting matches where key bytes contain the needle.
      uint64_t id = dist(rng);
      std::string start_key = PadKey(id, a.key_len, /*prefix_len=*/a.prefix_len);

      auto t0 = std::chrono::high_resolution_clock::now();
      std::unique_ptr<Iterator> it(db->NewIterator(ro));
      it->Seek(start_key);

      uint32_t n = 0;
      uint64_t local_checked = 0, local_matches = 0;
      volatile uint8_t sink = 0;
      for (; it->Valid() && n < a.range_len; ++n) {
        Slice k = it->key();
        if (ContainsBytes(k, thread_needle)) ++local_matches;
        ++local_checked;

        // touch value to ensure data block IO happens (realistic scan)
        Slice v = it->value();
        if (v.size()) sink ^= v.data()[0];

        it->Next();
      }
      (void)sink;
      contains_checked += local_checked;
      contains_matches += local_matches;

      auto t1 = std::chrono::high_resolution_clock::now();
      double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
      if ((local & 7) == 0) scan_samples.push_back(us);
    };

    // Single loop until global 'reads' reached
    while (true) {
      if (a.workload == "get") {
        do_get();
      } else if (a.workload == "seekscan") {
        do_seekscan();
      } else if (a.workload == "rangescan") {
        do_rangescan();
      } else if (a.workload == "containsscan") {
        do_containsscan();
      } else { // mixed: 50% get, 50% rangescan
        if (coin(rng) == 0) do_get(); else do_rangescan();
      }

      local++;
      if (done.fetch_add(1) + 1 >= a.reads) break;
    }

    // Merge TLS samples
    if (!scan_samples.empty() || contains_checked || contains_matches) {
      std::lock_guard<std::mutex> lg(agg_mu);
      all_scan_samples.insert(all_scan_samples.end(),
                              scan_samples.begin(), scan_samples.end());
      all_contains_checked += contains_checked;
      all_contains_matches += contains_matches;
    }
  };

  std::vector<std::thread> ts;
  ts.reserve(a.threads);
  for (uint32_t i = 0; i < a.threads; ++i) ts.emplace_back(worker, i);
  for (auto& t : ts) t.join();

  double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

  BenchResult r;
  r.secs = secs;
  r.ops = a.reads;

  // Pull GET histogram (portable across versions)
  if (st) {
    st->histogramData(Histograms::DB_GET, &r.get_hist);
  }

  // Current IO stats
  IOStatsContext* ios1 = get_iostats_context();

  // Print ticker/IO deltas
  std::cout << "\n=== Counter deltas ===\n";
  PrintTicker(st, BLOOM_FILTER_USEFUL, "BLOOM_FILTER_USEFUL", base_bloom_useful);
  PrintTicker(st, BLOOM_FILTER_PREFIX_USEFUL, "BLOOM_FILTER_PREFIX_USEFUL", base_bloom_prefix_useful);
  PrintTicker(st, BLOCK_CACHE_HIT, "BLOCK_CACHE_HIT", base_cache_hit);
  PrintTicker(st, BLOCK_CACHE_MISS, "BLOCK_CACHE_MISS", base_cache_miss);

  auto d = [&](uint64_t now, uint64_t base){ return now - base; };
  std::cout << "  BYTES_READ                 : " << d(ios1->bytes_read,       base_bytes_read) << "\n";
  std::cout << "  BYTES_WRITTEN              : " << d(ios1->bytes_written,    base_bytes_written) << "\n";
  std::cout << "  READ_NANOS                 : " << d(ios1->read_nanos,       base_read_nanos) << "\n";
  std::cout << "  WRITE_NANOS                : " << d(ios1->write_nanos,      base_write_nanos) << "\n";
  std::cout << "  OPEN_NANOS                 : " << d(ios1->open_nanos,       base_open_nanos) << "\n";
  std::cout << "  ALLOCATE_NANOS             : " << d(ios1->allocate_nanos,   base_allocate_nanos) << "\n";
  std::cout << "  RANGE_SYNC_NANOS           : " << d(ios1->range_sync_nanos, base_range_sync_nanos) << "\n";
  std::cout << "  FSYNC_NANOS                : " << d(ios1->fsync_nanos,      base_fsync_nanos) << "\n";
  std::cout << "  PREPARE_WRITE_NANOS        : " << d(ios1->prepare_write_nanos, base_prepare_write_ns) << "\n";
  std::cout << "  LOGGER_NANOS               : " << d(ios1->logger_nanos,     base_logger_nanos) << "\n";
  std::cout << "  CPU_READ_NANOS             : " << d(ios1->cpu_read_nanos,   base_cpu_read_nanos) << "\n";
  std::cout << "  CPU_WRITE_NANOS            : " << d(ios1->cpu_write_nanos,  base_cpu_write_nanos) << "\n";

  // Compute scan percentiles if any were recorded
  if (!all_scan_samples.empty()) {
    ComputePercentiles(all_scan_samples,
                       &r.scan_p50, &r.scan_p95, &r.scan_p99,
                       &r.scan_avg, &r.scan_max);
  }

  r.contains_keys_checked = all_contains_checked;
  r.contains_matches = all_contains_matches;
  return r;
}

static void usage(const char* prog) {
  std::cout <<
R"(Usage:
  )" << prog << R"( --db=/tmp/db --policy=ngram|bloom|none --bits=6 --gram=3 --probes=6
       [--num_keys=5000000] [--reads=3000000] [--threads=16]
       [--key_len=16] [--value_size=100] [--partitioned=1]
       [--cache_mb=512] [--scan_len=32] [--range_len=1024] [--readahead_kb=256]
       [--prefix_len=8]
       [--needle="xxxx"] [--needle_hex="78687878"] [--needle_len=4]
       [--workload=get|seekscan|rangescan|containsscan|mixed] [--seed=42]

Runs read workloads and prints latency histograms and ticker/IO deltas.
'containsscan' emulates LIKE '%needle%' by scanning range_len keys starting
at random keys and checking whether the key bytes contain the needle.)";
}

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string s(argv[i]);
    auto eq = s.find('=');
    std::string k = s.substr(0, eq);
    std::string v = (eq == std::string::npos) ? "" : s.substr(eq+1);
    auto to_u64 = [&](const std::string& x){ return std::stoull(x); };
    auto to_u32 = [&](const std::string& x){ return static_cast<uint32_t>(std::stoul(x)); };

    if (k == "--db") a.db_path = v;
    else if (k == "--policy") a.policy = v;
    else if (k == "--bits") a.bits = to_u32(v);
    else if (k == "--gram") a.gram = to_u32(v);
    else if (k == "--probes") a.probes = to_u32(v);
    else if (k == "--num_keys") a.num_keys = to_u64(v);
    else if (k == "--reads") a.reads = to_u64(v);
    else if (k == "--threads") a.threads = to_u32(v);
    else if (k == "--key_len") a.key_len = to_u32(v);
    else if (k == "--value_size") a.value_size = to_u32(v);
    else if (k == "--partitioned") a.partitioned = (v != "0");
    else if (k == "--cache_mb") a.cache_mb = to_u32(v);
    else if (k == "--scan_len") a.scan_len = to_u32(v);
    else if (k == "--range_len") a.range_len = to_u32(v);
    else if (k == "--readahead_kb") a.readahead_kb = to_u32(v);
    else if (k == "--prefix_len") a.prefix_len = to_u32(v);
    else if (k == "--needle") a.needle_ascii = v;
    else if (k == "--needle_hex") a.needle_hex = v;
    else if (k == "--needle_len") a.needle_len = to_u32(v);
    else if (k == "--workload") a.workload = v; // get|seekscan|rangescan|containsscan|mixed
    else if (k == "--seed") a.seed = to_u64(v);
    else if (k == "--help" || k == "-h") { usage(argv[0]); return 0; }
    else { std::cerr << "Unknown arg: " << s << "\n"; usage(argv[0]); return 1; }
  }

  // Build options & DB
  auto cache = NewLRUCache(static_cast<size_t>(a.cache_mb) * 1024 * 1024);
  auto fp = MakePolicy(a);
  Options opts = MakeOptions(a, cache, fp);

  // Recreate DB for a clean run
  DestroyDB(a.db_path, opts);
  DB* db = nullptr;
  Status s = DB::Open(opts, a.db_path, &db);
  if (!s.ok()) { std::cerr << "Open: " << s.ToString() << "\n"; return 1; }

  std::cout << "Filling DB (" << a.num_keys << " keys, value " << a.value_size << " bytes)...\n";
  FillDB(db, a);

  std::cout << "Running workload: " << a.workload << " with " << a.reads
            << " ops across " << a.threads << " threads...\n";
  BenchResult r = RunReads(db, a);

  std::cout << "\n=== Results (" << a.policy << ") ===\n";
  std::cout << "Throughput: " << (r.ops / r.secs) << " ops/sec; time = " << r.secs << " s\n";
  PrintHist("GET latency   ", r.get_hist);

  if (r.scan_max > 0) {
    std::cout << std::fixed << std::setprecision(2)
              << "Scan p50=" << r.scan_p50
              << " p95=" << r.scan_p95
              << " p99=" << r.scan_p99
              << " avg=" << r.scan_avg
              << " max=" << r.scan_max << " (micros)\n";
  }

  if (a.workload == "containsscan") {
    std::cout << "Contains-scan: checked " << r.contains_keys_checked
              << " keys; matches=" << r.contains_matches
              << " (needle length "
              << (a.needle_hex.empty() && a.needle_ascii.empty() ? std::to_string(a.needle_len)
                                                                 : std::to_string(a.needle_ascii.empty()
                                                                                   ? a.needle_hex.size()/2
                                                                                   : a.needle_ascii.size()))
              << " bytes)\n";
  }

  delete db;
  return 0;
}
