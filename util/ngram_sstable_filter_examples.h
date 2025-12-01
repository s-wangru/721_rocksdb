//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under both the GPLv2 (found in the
//  COPYING file in the root directory) and Apache 2.0 License
//  (found in the LICENSE.Apache file in the root directory).

#pragma once

#include <vector>

#include "db/db_impl/db_impl.h"
#include "rocksdb/slice.h"
#include "util/ngram_sstable_filter.h"

namespace ROCKSDB_NAMESPACE {

// ============================================================================
// PRACTICAL EXAMPLES: Using N-gram SSTable Filters in RocksDB
// ============================================================================

// Example 1: Initialize filters with custom configuration
// ============================================================================
//
// This shows how to initialize the filter manager in DBImpl with a custom
// configuration tailored for your specific workload.
//
void Example1_Initialize() {
  // Create custom configuration
  // Parameters:
  //   - gram_len: 3 (trigrams - good balance)
  //   - num_probes: 2 (2 hash probes - reasonable accuracy)
  //   - bits_per_token: 8 (8 bits per token - ~1% false positive rate)
  //   - seed: custom seed for reproducibility
  NGramSSTableFilterConfig config(
      3,                           // gram_len
      2,                           // num_probes
      8,                           // bits_per_token
      0x3a87f8a4b5c2d9e1ULL       // seed
  );

  // In your DB initialization code:
  // db_impl->InitNGramFilters(config);
}

// Example 2: Aggressive configuration for memory-constrained environments
// ============================================================================
//
// When memory is limited, use smaller parameters. This trades some accuracy
// for significant memory savings.
//
void Example2_MemoryConstrained() {
  NGramSSTableFilterConfig config(
      2,   // 2-grams - fewer tokens per key
      1,   // 1 probe - fast lookup
      4,   // 4 bits per token - very compact
      0x3a87f8a4b5c2d9e1ULL
  );

  // Result: ~4-8x less memory than default, but higher false positive rate
  // Best for: Mobile/embedded, systems with <100MB cache
}

// Example 3: High-accuracy configuration for read-heavy workloads
// ============================================================================
//
// For workloads where filtering accuracy is critical (many lookups for
// non-existent keys), use more probes and higher bit allocation.
//
void Example3_HighAccuracy() {
  NGramSSTableFilterConfig config(
      4,   // 4-grams - more specific patterns
      3,   // 3 probes - higher accuracy
      16,  // 16 bits per token - very accurate
      0x3a87f8a4b5c2d9e1ULL
  );

  // Result: ~0.5% false positive rate, 2-4x more memory
  // Best for: Read-heavy workloads with many point queries
}

// Example 4: Building a filter for an SSTable
// ============================================================================
//
// This example shows how to build and store a filter when creating a new
// SSTable (e.g., during flush or compaction).
//
void Example4_BuildFilter() {
  // Configuration
  NGramSSTableFilterConfig config(3, 2, 8, 0x3a87f8a4b5c2d9e1ULL);

  // Simulate collecting all keys from an SSTable being built
  std::vector<Slice> keys = {
      Slice("user:1001"),
      Slice("user:1002"),
      Slice("user:1003"),
      Slice("profile:1001"),
      Slice("profile:1002"),
  };

  // Create and build the filter
  auto filter = std::make_unique<NGramSSTableFilter>(config);
  filter->Build(keys);

  // Store the filter in the manager (e.g., file number 12345)
  // uint64_t file_number = 12345;
  // db_impl->ngram_filter_manager_->AddFilter(file_number, std::move(filter));
}

// Example 5: Using filters in Get operations
// ============================================================================
//
// This is the key integration point - using filters to skip SSTables
// before doing expensive I/O.
//
// INTEGRATION LOCATION: DBImpl::GetImpl() or similar lookup functions
//
void Example5_GetIntegration() {
  // Pseudo-code showing integration pattern:
  /*

  Status DBImpl::GetImpl(const ReadOptions& read_options, const Slice& key,
                       GetImplOptions& get_impl_options) {
    // ... existing code ...

    // Iterate through SSTables at different levels
    for (int level = 0; level < num_levels; ++level) {
      for (const FileMetaData* f : level_files) {
        // ===== PROBE PATH: Check n-gram filter =====
        // This lightweight check avoids expensive SSTable I/O for keys that
        // definitely don't exist in this table.
        if (ngram_filter_manager_ &&
            !MayExistInSSTable(f->fd.GetNumber(), key)) {
          // Key definitely doesn't exist in this SSTable
          ROCKS_LOG_DEBUG(info_log_,
              "Skipping SSTable %" PRIu64 " due to n-gram filter",
              f->fd.GetNumber());
          continue;  // AVOID I/O - this is the optimization!
        }

        // Proceed with normal SSTable lookup (may do I/O)
        // ... existing SSTable lookup code ...
      }
    }

    // ... rest of existing code ...
  }

  */
}

// Example 6: Serializing filters for persistent storage
// ============================================================================
//
// Filters can be serialized and stored (e.g., in SSTable metadata) and
// later deserialized.
//
void Example6_Serialization() {
  NGramSSTableFilterConfig config(3, 2, 8, 0x3a87f8a4b5c2d9e1ULL);

  // Build a filter
  std::vector<Slice> keys = {Slice("key1"), Slice("key2"), Slice("key3")};
  auto filter = std::make_unique<NGramSSTableFilter>(config);
  filter->Build(keys);

  // Serialize to bytes
  std::string serialized = filter->Serialize();

  // Later, deserialize from bytes
  auto restored = NGramSSTableFilter::Deserialize(
      Slice(serialized), config);

  // Restored filter works identically to original
  // if (restored && restored->MayExist(Slice("key1"))) { ... }
}

// Example 7: Monitoring filter effectiveness
// ============================================================================
//
// Track how many lookups are filtered out to assess effectiveness.
//
void Example7_Monitoring() {
  // You can extend the filter manager to track statistics:
  struct FilterStats {
    uint64_t probes = 0;        // Total probe attempts
    uint64_t filtered_out = 0;  // Lookups filtered out (no I/O needed)
    uint64_t false_positives = 0; // Unnecessary I/O due to false positives

    double GetFilteringRate() const {
      return probes > 0 ? (double)filtered_out / probes : 0.0;
    }

    double GetFalsePositiveRate() const {
      return probes > 0 ? (double)false_positives / probes : 0.0;
    }
  };

  // Track stats during operation
  FilterStats stats;
  // stats.probes++ on each probe
  // stats.filtered_out++ when filter rejects a key
  // stats.false_positives++ when we find key missing after I/O

  // After running for a while:
  // printf("Filtering rate: %.2f%%\n", stats.GetFilteringRate() * 100);
  // printf("False positive rate: %.2f%%\n",
  //        stats.GetFalsePositiveRate() * 100);
}

// Example 8: Tuning for specific key patterns
// ============================================================================
//
// Different key patterns benefit from different gram lengths.
//
void Example8_TuneForKeyPatterns() {
  // Pattern 1: Long keys with shared prefixes (e.g., URLs)
  // Benefits from larger gram_len to capture more specific patterns
  NGramSSTableFilterConfig config_urls(
      4,   // 4-grams for URL patterns like "/path/to/..."
      2, 8, 0x3a87f8a4b5c2d9e1ULL
  );

  // Pattern 2: Short keys with varied patterns (e.g., user IDs)
  // Benefits from smaller gram_len since keys are shorter
  NGramSSTableFilterConfig config_ids(
      2,   // 2-grams for short IDs
      3, 8, 0x3a87f8a4b5c2d9e1ULL  // More probes for higher accuracy
  );

  // Pattern 3: Very long keys (e.g., serialized objects)
  // Can use aggressive settings since many n-grams per key
  NGramSSTableFilterConfig config_objects(
      3, 1, 4, 0x3a87f8a4b5c2d9e1ULL  // Aggressive for memory
  );
}

// Example 9: Filter manager operations
// ============================================================================
//
// Complete lifecycle of filter management.
//
void Example9_ManagerOperations() {
  NGramSSTableFilterConfig config(3, 2, 8, 0x3a87f8a4b5c2d9e1ULL);
  NGramSSTableFilterManager manager(config);

  // Add filters for multiple files
  for (uint64_t file_num = 1000; file_num < 1100; ++file_num) {
    std::vector<Slice> keys;  // Collect keys from file
    auto filter = std::make_unique<NGramSSTableFilter>(config);
    filter->Build(keys);
    manager.AddFilter(file_num, std::move(filter));
  }

  // Query filters
  if (manager.MayExist(1050, Slice("some_key"))) {
    // Key may exist in file 1050
  }

  // Get statistics
  size_t count = manager.GetFilterCount();
  size_t memory = manager.GetTotalMemoryUsed();
  // printf("Filters: %zu, Memory: %zu bytes\n", count, memory);

  // Cleanup when file is deleted
  manager.RemoveFilter(1050);

  // Clear all filters
  manager.Clear();
}

// Example 10: Benchmarking filter performance
// ============================================================================
//
// Measure the performance impact of n-gram filters.
//
void Example10_Benchmarking() {
  // Benchmark pseudo-code:
  /*

  // Create filters
  NGramSSTableFilterConfig config(3, 2, 8, seed);
  std::vector<Slice> keys = { ... millions of keys ... };
  auto filter = std::make_unique<NGramSSTableFilter>(config);
  filter->Build(keys);

  // Benchmark filter probes (should be nanoseconds)
  auto start = std::chrono::high_resolution_clock::now();
  for (int i = 0; i < 1000000; ++i) {
    bool result = filter->MayExist(test_key);
    (void)result;  // Prevent optimization
  }
  auto end = std::chrono::high_resolution_clock::now();
  auto ns_per_probe = std::chrono::duration_cast<std::chrono::nanoseconds>(
      end - start).count() / 1000000.0;

  printf("Time per probe: %.2f ns\n", ns_per_probe);
  // Expected: 10-100 ns depending on CPU and cache

  // Compare with SSTable I/O (microseconds)
  // Filter overhead is typically 1000x faster than I/O
  */
}

}  // namespace ROCKSDB_NAMESPACE
