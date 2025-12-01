//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under both the GPLv2 (found in the
//  COPYING file in the root directory) and Apache 2.0 License
//  (found in the LICENSE.Apache file in the root directory).

#pragma once

#include <cstdint>
#include <vector>

#include "db/version_edit.h"
#include "rocksdb/slice.h"
#include "util/ngram_sstable_filter.h"

namespace ROCKSDB_NAMESPACE {

// Example integration pattern for using n-gram SSTable filters in Get operations
//
// The following is a conceptual example of how to integrate n-gram SSTable
// filtering into the SSTable lookup process. This would typically be integrated
// into GetImpl() or related functions that iterate through SSTables.

// Pseudo-code showing integration:
/*

Status DBImpl::GetImpl(const ReadOptions& read_options, const Slice& key,
                     GetImplOptions& get_impl_options) {
  // ... existing code ...

  for (int level = 0; level < num_levels; ++level) {
    for (const FileMetaData* f : level_files) {
      // PROBE PATH: Check n-gram filter before expensive I/O
      if (ngram_filter_manager_ && !MayExistInSSTable(f->fd.GetNumber(), key)) {
        // Key definitely doesn't exist in this SSTable, skip it
        ROCKS_LOG_DEBUG(info_log_, "Skipping SSTable %" PRIu64
                        " due to n-gram filter (key not found in filter)",
                        f->fd.GetNumber());
        continue;  // Skip this table - AVOID I/O
      }

      // Proceed with normal SSTable lookup (table cache, iterator, etc.)
      // ... existing SSTable lookup code ...
    }
  }

  // ... rest of existing code ...
}

*/

// Example of building n-gram filters when creating SSTables:
/*

void BuildNGramFilterForSSTable(
    uint64_t file_number,
    const std::vector<Slice>& keys,
    const NGramSSTableFilterConfig& config,
    NGramSSTableFilterManager* filter_manager) {
  auto filter = std::make_unique<NGramSSTableFilter>(config);
  filter->Build(keys);  // Build from all keys in the SSTable
  filter_manager->AddFilter(file_number, std::move(filter));
}

*/

// Example usage in tests or benchmarks:
/*

// Initialize filter manager with custom parameters
NGramSSTableFilterConfig config;
config.gram_len = 3;           // 3-grams (trigrams)
config.num_probes = 2;         // 2 probes per lookup
config.bits_per_token = 8;     // 8 bits per token
config.seed = 0x3a87f8a4b5c2d9e1ULL;

db_impl->InitNGramFilters(config);

// Build a filter for file number 12345 with some keys
std::vector<Slice> keys = {Slice("key1"), Slice("key2"), Slice("key3")};
auto filter = std::make_unique<NGramSSTableFilter>(config);
filter->Build(keys);
db_impl->ngram_filter_manager_->AddFilter(12345, std::move(filter));

// Probe the filter
if (db_impl->MayExistInSSTable(12345, Slice("key1"))) {
  // Key may exist in this SSTable
} else {
  // Key definitely doesn't exist, skip this SSTable
}

*/

}  // namespace ROCKSDB_NAMESPACE
