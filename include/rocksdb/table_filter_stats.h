#pragma once
#include <atomic>
#include <cstdint>

namespace ROCKSDB_NAMESPACE {

// Per-SST counters used by substring/range pruning.
// Kept tiny and header-only (complete type) to avoid incomplete-type issues.
struct TableFilterStats {
  std::atomic<uint64_t> probes{0};         // how many times this SST was considered
  std::atomic<uint64_t> misses{0};         // how many times it was pruned
  std::atomic<uint32_t> diva_bpk{0};       // optional: per-table diva bits-per-key (if you later use budgets)
  std::atomic<uint32_t> ngram_bpk{0};      // optional: per-table ngram bits-per-key
  std::atomic<bool>     disable_range{false};
  std::atomic<int>      level{0};
};

}  // namespace ROCKSDB_NAMESPACE
