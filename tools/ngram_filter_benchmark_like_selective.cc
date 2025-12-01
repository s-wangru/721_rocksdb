//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under both the GPLv2 (found in the
//  COPYING file in the root directory) and Apache 2.0 License
//  (found in the LICENSE.Apache file in the root directory).

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <random>
#include <vector>

#include "rocksdb/slice.h"
#include "util/ngram_sstable_filter.h"
#include "util/random.h"

namespace ROCKSDB_NAMESPACE {

// Benchmark statistics
struct BenchmarkStats {
  std::string name;
  uint64_t num_queries = 0;
  uint64_t num_found = 0;
  uint64_t filter_rejections = 0;
  double elapsed_ms = 0.0;
  double throughput_qps = 0.0;
  size_t memory_bytes = 0;

  void Print() const {
    std::cout << "\n=== " << name << " ===" << std::endl;
    std::cout << "  Queries: " << num_queries << std::endl;
    std::cout << "  Matches: " << num_found << std::endl;
    if (filter_rejections > 0) {
      std::cout << "  Filter Rejections: " << filter_rejections << " ("
                << (100.0 * static_cast<double>(filter_rejections) / num_queries) << "%)" << std::endl;
    }
    std::cout << "  Time: " << elapsed_ms << " ms" << std::endl;
    std::cout << "  Throughput: " << throughput_qps << " queries/sec" << std::endl;
    std::cout << "  Memory: " << memory_bytes / 1024.0 / 1024.0 << " MB" << std::endl;
  }
};

// Check if haystack contains needle (LIKE pattern matching)
bool ContainsSubstring(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

// Benchmark 1: Baseline - no filter, check every key
BenchmarkStats BenchmarkBaseline(const std::vector<std::string>& keys,
                                  const std::vector<std::string>& queries) {
  BenchmarkStats stats;
  stats.name = "Baseline (No Filter - Linear Search)";
  stats.num_queries = queries.size();
  stats.memory_bytes = 0;

  auto start = std::chrono::high_resolution_clock::now();

  for (const auto& query : queries) {
    for (const auto& key : keys) {
      if (ContainsSubstring(key, query)) {
        stats.num_found++;
      }
    }
  }

  auto end = std::chrono::high_resolution_clock::now();
  stats.elapsed_ms = std::chrono::duration<double, std::milli>(end - start).count();
  stats.throughput_qps = static_cast<double>(stats.num_queries) / stats.elapsed_ms * 1000.0;

  return stats;
}

// Benchmark 2: With n-gram filter
BenchmarkStats BenchmarkWithFilter(const std::vector<std::string>& keys,
                                    const std::vector<std::string>& queries,
                                    const NGramSSTableFilterConfig& config) {
  BenchmarkStats stats;
  stats.name = "With N-gram Filter (gram=" + std::to_string(config.gram_len) +
               ", probes=" + std::to_string(config.num_probes) +
               ", bits_per_token=" + std::to_string(config.bits_per_token) + ")";
  stats.num_queries = queries.size();

  // Build filter from keys
  NGramSSTableFilter filter(config);
  std::vector<Slice> key_slices;
  for (const auto& key : keys) {
    key_slices.emplace_back(key);
  }
  filter.Build(key_slices);

  if (!filter.IsValid()) {
    std::cerr << "Error: Failed to build n-gram filter" << std::endl;
    return stats;
  }

  stats.memory_bytes = filter.GetFilterSizeBytes();

  auto start = std::chrono::high_resolution_clock::now();

  for (const auto& query : queries) {
    Slice q(query);
    bool may_exist = filter.MayExist(q);

    if (may_exist) {
      // Filter says key might exist - do full search
      for (const auto& key : keys) {
        if (ContainsSubstring(key, query)) {
          stats.num_found++;
        }
      }
    } else {
      // Filter says key definitely not in dataset - skip search
      stats.filter_rejections++;
    }
  }

  auto end = std::chrono::high_resolution_clock::now();
  stats.elapsed_ms = std::chrono::duration<double, std::milli>(end - start).count();
  stats.throughput_qps = static_cast<double>(stats.num_queries) / stats.elapsed_ms * 1000.0;

  return stats;
}

// Main benchmark
void RunBenchmark() {
  std::cout << "=============================================" << std::endl;
  std::cout << "N-gram Filter Benchmark - LIKE Queries" << std::endl;
  std::cout << "(Real substring matching with selectivity)" << std::endl;
  std::cout << "=============================================" << std::endl;

  // Benchmark parameters - Note: queries with LOW hit rate
  const size_t NUM_KEYS = 50000;
  const size_t KEY_SIZE = 64;
  const size_t NUM_QUERIES = 10000;
  const size_t QUERY_SIZE = 4;

  std::cout << "\nBenchmark Configuration:" << std::endl;
  std::cout << "  Dataset size: " << NUM_KEYS << " strings" << std::endl;
  std::cout << "  String length: " << KEY_SIZE << " characters" << std::endl;
  std::cout << "  Query count: " << NUM_QUERIES << std::endl;
  std::cout << "  Query pattern length: " << QUERY_SIZE << " characters" << std::endl;
  std::cout << "  Operation: Substring matching (LIKE %pattern%)" << std::endl;
  std::cout << "  Expected selectivity: ~1-2% (low hit rate)" << std::endl;

  // Generate dataset with random alphanumeric strings
  std::cout << "\nGenerating dataset..." << std::endl;
  std::vector<std::string> keys;
  Random rng(0xdeadbeef);

  for (size_t i = 0; i < NUM_KEYS; ++i) {
    std::string key;
    for (size_t j = 0; j < KEY_SIZE; ++j) {
      key += static_cast<char>('a' + rng.Uniform(26));
    }
    keys.push_back(key);
  }

  std::cout << "  Sample keys:" << std::endl;
  for (size_t i = 0; i < 5 && i < keys.size(); ++i) {
    std::cout << "    " << keys[i] << std::endl;
  }

  // Generate queries (RANDOM patterns, mostly won't match)
  std::cout << "\nGenerating queries..." << std::endl;
  std::vector<std::string> queries;
  for (size_t i = 0; i < NUM_QUERIES; ++i) {
    std::string query;
    for (size_t j = 0; j < QUERY_SIZE; ++j) {
      query += static_cast<char>('a' + rng.Uniform(26));
    }
    queries.push_back(query);
  }

  std::cout << "  Sample queries (random patterns):" << std::endl;
  for (size_t i = 0; i < 5 && i < queries.size(); ++i) {
    std::cout << "    \"" << queries[i] << "\"" << std::endl;
  }

  // Run benchmarks
  std::cout << "\n[1/4] Running baseline benchmark..." << std::endl;
  auto baseline_stats = BenchmarkBaseline(keys, queries);

  std::cout << "[2/4] Running light filter benchmark..." << std::endl;
  NGramSSTableFilterConfig light_config;
  light_config.gram_len = 4;
  light_config.num_probes = 2;
  light_config.bits_per_token = 12;
  auto light_stats = BenchmarkWithFilter(keys, queries, light_config);

  std::cout << "[3/4] Running medium filter benchmark..." << std::endl;
  NGramSSTableFilterConfig medium_config;
  medium_config.gram_len = 5;
  medium_config.num_probes = 3;
  medium_config.bits_per_token = 12;
  auto medium_stats = BenchmarkWithFilter(keys, queries, medium_config);

  std::cout << "[4/4] Running heavy filter benchmark..." << std::endl;
  NGramSSTableFilterConfig heavy_config;
  heavy_config.gram_len = 6;
  heavy_config.num_probes = 2;
  heavy_config.bits_per_token = 12;
  auto heavy_stats = BenchmarkWithFilter(keys, queries, heavy_config);

  // Print results
  std::cout << "\n" << std::string(70, '=') << std::endl;
  std::cout << "RESULTS" << std::endl;
  std::cout << std::string(70, '=') << std::endl;

  baseline_stats.Print();
  light_stats.Print();
  medium_stats.Print();
  heavy_stats.Print();

  // Analysis
  std::cout << "\n" << std::string(70, '=') << std::endl;
  std::cout << "PERFORMANCE ANALYSIS" << std::endl;
  std::cout << std::string(70, '=') << std::endl;

  double light_speedup = baseline_stats.elapsed_ms / light_stats.elapsed_ms;
  double medium_speedup = baseline_stats.elapsed_ms / medium_stats.elapsed_ms;
  double heavy_speedup = baseline_stats.elapsed_ms / heavy_stats.elapsed_ms;

  std::cout << "\nSpeedup vs Baseline:" << std::endl;
  std::cout << "  Light Filter:  " << light_speedup << "x "
            << (light_speedup > 1 ? "FASTER ✓" : "SLOWER ✗") << std::endl;
  std::cout << "  Medium Filter: " << medium_speedup << "x "
            << (medium_speedup > 1 ? "FASTER ✓" : "SLOWER ✗") << std::endl;
  std::cout << "  Heavy Filter:  " << heavy_speedup << "x "
            << (heavy_speedup > 1 ? "FASTER ✓" : "SLOWER ✗") << std::endl;

  std::cout << "\nFilter Rejection Rate (queries skipped):" << std::endl;
  std::cout << "  Light Filter:  " << light_stats.filter_rejections << "/" << baseline_stats.num_queries
            << " (" << (100.0 * static_cast<double>(light_stats.filter_rejections) / baseline_stats.num_queries)
            << "%)" << std::endl;
  std::cout << "  Medium Filter: " << medium_stats.filter_rejections << "/" << baseline_stats.num_queries
            << " (" << (100.0 * static_cast<double>(medium_stats.filter_rejections) / baseline_stats.num_queries)
            << "%)" << std::endl;
  std::cout << "  Heavy Filter:  " << heavy_stats.filter_rejections << "/" << baseline_stats.num_queries
            << " (" << (100.0 * static_cast<double>(heavy_stats.filter_rejections) / baseline_stats.num_queries)
            << "%)" << std::endl;

  std::cout << "\nMemory Overhead:" << std::endl;
  std::cout << "  Light Filter: " << light_stats.memory_bytes / 1024.0 << " KB" << std::endl;
  std::cout << "  Medium Filter: " << medium_stats.memory_bytes / 1024.0 << " KB" << std::endl;
  std::cout << "  Heavy Filter: " << heavy_stats.memory_bytes / 1024.0 << " KB" << std::endl;

  std::cout << "\nWork Saved (filter searches prevented):" << std::endl;
  uint64_t baseline_searches = baseline_stats.num_queries * NUM_KEYS;
  uint64_t light_searches = light_stats.num_queries * NUM_KEYS - light_stats.filter_rejections * NUM_KEYS;
  uint64_t medium_searches = medium_stats.num_queries * NUM_KEYS - medium_stats.filter_rejections * NUM_KEYS;
  uint64_t heavy_searches = heavy_stats.num_queries * NUM_KEYS - heavy_stats.filter_rejections * NUM_KEYS;

  std::cout << "  Baseline: " << baseline_searches << " string comparisons" << std::endl;
  std::cout << "  Light Filter: " << light_searches << " comparisons ("
            << (100.0 * (1.0 - static_cast<double>(light_searches) / baseline_searches)) << "% saved)"
            << std::endl;
  std::cout << "  Medium Filter: " << medium_searches << " comparisons ("
            << (100.0 * (1.0 - static_cast<double>(medium_searches) / baseline_searches)) << "% saved)"
            << std::endl;
  std::cout << "  Heavy Filter: " << heavy_searches << " comparisons ("
            << (100.0 * (1.0 - static_cast<double>(heavy_searches) / baseline_searches)) << "% saved)"
            << std::endl;

  std::cout << "\nResults Consistency:" << std::endl;
  std::cout << "  Baseline: " << baseline_stats.num_found << " matches" << std::endl;
  std::cout << "  Light Filter: " << light_stats.num_found << " matches "
            << (light_stats.num_found == baseline_stats.num_found ? "✓" : "✗") << std::endl;
  std::cout << "  Medium Filter: " << medium_stats.num_found << " matches "
            << (medium_stats.num_found == baseline_stats.num_found ? "✓" : "✗") << std::endl;
  std::cout << "  Heavy Filter: " << heavy_stats.num_found << " matches "
            << (heavy_stats.num_found == baseline_stats.num_found ? "✓" : "✗") << std::endl;

  // Summary
  std::cout << "\n" << std::string(70, '=') << std::endl;
  std::cout << "RECOMMENDATION" << std::endl;
  std::cout << std::string(70, '=') << std::endl;

  bool light_better = light_speedup > 1;
  bool medium_better = medium_speedup > 1;
  bool heavy_better = heavy_speedup > 1;

  if (medium_better && medium_speedup >= light_speedup && medium_speedup >= heavy_speedup) {
    std::cout << "\n✓ RECOMMENDED: Medium Filter Configuration" << std::endl;
    std::cout << "  - Speedup: " << medium_speedup << "x faster" << std::endl;
    std::cout << "  - Memory: " << medium_stats.memory_bytes / 1024.0 << " KB" << std::endl;
    std::cout << "  - Rejection Rate: "
              << (100.0 * static_cast<double>(medium_stats.filter_rejections) / baseline_stats.num_queries)
              << "%" << std::endl;
    std::cout << "  - Work Saved: "
              << (100.0 * (1.0 - static_cast<double>(medium_searches) / baseline_searches)) << "%" << std::endl;
  } else if (light_better && light_speedup >= medium_speedup && light_speedup >= heavy_speedup) {
    std::cout << "\n✓ RECOMMENDED: Light Filter Configuration" << std::endl;
    std::cout << "  - Speedup: " << light_speedup << "x faster" << std::endl;
    std::cout << "  - Memory: " << light_stats.memory_bytes / 1024.0 << " KB (minimal)" << std::endl;
    std::cout << "  - Work Saved: "
              << (100.0 * (1.0 - static_cast<double>(light_searches) / baseline_searches)) << "%" << std::endl;
  } else if (heavy_better) {
    std::cout << "\n✓ RECOMMENDED: Heavy Filter Configuration" << std::endl;
    std::cout << "  - Speedup: " << heavy_speedup << "x faster" << std::endl;
    std::cout << "  - Rejection Rate: "
              << (100.0 * static_cast<double>(heavy_stats.filter_rejections) / baseline_stats.num_queries)
              << "%" << std::endl;
  } else {
    std::cout << "\n✗ Filters not beneficial for this workload" << std::endl;
  }

  std::cout << "\nKey Insights:" << std::endl;
  std::cout << "  - N-gram filters excel at rejecting non-matching patterns" << std::endl;
  std::cout << "  - Filter effectiveness increases with lower selectivity (more rejections)" << std::endl;
  std::cout << "  - Minimal memory overhead for significant I/O savings" << std::endl;
  std::cout << "  - Ideal for: search queries, pattern matching, LIKE operations" << std::endl;
  std::cout << "  - Real-world benefit: LSM trees with multiple SSTables to search" << std::endl;

  std::cout << std::endl;
}

}  // namespace ROCKSDB_NAMESPACE

// Entry point
int main(int argc, char** argv) {
  ROCKSDB_NAMESPACE::RunBenchmark();
  return 0;
}
