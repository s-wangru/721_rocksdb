//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under both the GPLv2 (found in the
//  COPYING file in the root directory) and Apache 2.0 License
//  (found in the LICENSE.Apache file in the root directory).

#pragma once

#include <cstdint>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include "rocksdb/slice.h"
#include "util/coding.h"
#include "util/hash.h"

namespace ROCKSDB_NAMESPACE {

// Configuration for N-gram SSTable filter
struct NGramSSTableFilterConfig {
  int gram_len = 3;            // Length of n-grams (e.g., 3 for trigrams)
  int num_probes = 2;          // Number of hash probes for lookup
  uint32_t bits_per_token = 8; // Bits allocated per token
  uint64_t seed = 0x3a87f8a4b5c2d9e1ULL; // Random seed for hashing

  NGramSSTableFilterConfig() = default;

  NGramSSTableFilterConfig(int gram, int probes, uint32_t bits_per_tok, uint64_t s)
      : gram_len(std::max(1, gram)),
        num_probes(std::max(1, probes)),
        bits_per_token(std::max(1u, bits_per_tok)),
        seed(s) {}
};

// N-gram filter for a single SSTable
// Uses a Bloom-like filter based on n-grams extracted from keys
class NGramSSTableFilter {
 public:
  NGramSSTableFilter() = default;

  explicit NGramSSTableFilter(const NGramSSTableFilterConfig& config)
      : config_(config), bitset_(nullptr), bitlen_(0), ok_(false) {}

  // Build a filter from a list of keys
  void Build(const std::vector<Slice>& keys);

  // Check if a key may exist in the filter
  // Returns true if the key might exist (conservative), false if definitely not
  bool MayExist(const Slice& key) const;

  // Serialize the filter for storage
  std::string Serialize() const;

  // Deserialize a filter from stored data
  static std::unique_ptr<NGramSSTableFilter> Deserialize(
      const Slice& data, const NGramSSTableFilterConfig& config);

  // Get the size of the filter in bytes
  size_t GetFilterSizeBytes() const;

  // Check if filter is valid
  bool IsValid() const { return ok_; }

 private:
  struct Header {
    uint32_t magic = 0x47535446; // 'GSTF' - ngram SSTable filter magic
    uint8_t gram_len = 0;
    uint8_t num_probes = 0;
    uint16_t reserved = 0;
    uint32_t bits_per_token_x10 = 0;
    uint64_t seed = 0;
    uint64_t bitlen = 0;
  };

  // Helper to extract n-grams from a key
  void ExtractNGrams(const Slice& key, std::vector<uint64_t>& hashes) const;

  // Hash function for n-grams
  static inline uint64_t HashNGram(const char* data, size_t n, uint64_t seed) {
    uint32_t h1 = Hash(data, static_cast<int>(n), static_cast<uint32_t>(seed));
    uint32_t h2 = Hash(data, static_cast<int>(n), static_cast<uint32_t>(seed >> 32));
    return (uint64_t(h1) << 32) | h2;
  }

  // Strong 64-bit mixer
  static inline uint64_t Mix64(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
  }

  // Bit manipulation helpers
  static inline void SetBit(uint8_t* base, uint64_t bitpos) {
    base[bitpos >> 3] |= uint8_t(1u << (bitpos & 7));
  }

  static inline bool TestBit(const uint8_t* base, uint64_t bitpos) {
    return (base[bitpos >> 3] >> (bitpos & 7)) & 1u;
  }

  NGramSSTableFilterConfig config_;
  std::unique_ptr<uint8_t[]> bitset_;
  uint64_t bitlen_ = 0;
  bool ok_ = false;
};

// Manager for n-gram filters across multiple SSTables
// Maps file number to filter
class NGramSSTableFilterManager {
 public:
  explicit NGramSSTableFilterManager(const NGramSSTableFilterConfig& config)
      : config_(config) {}

  // Add a filter for an SSTable (indexed by file number)
  void AddFilter(uint64_t file_number,
                 std::unique_ptr<NGramSSTableFilter> filter);

  // Get filter for an SSTable
  const NGramSSTableFilter* GetFilter(uint64_t file_number) const;

  // Remove filter for an SSTable
  void RemoveFilter(uint64_t file_number);

  // Check if key may exist in an SSTable
  bool MayExist(uint64_t file_number, const Slice& key) const;

  // Get number of filters stored
  size_t GetFilterCount() const { return filters_.size(); }

  // Clear all filters
  void Clear() { filters_.clear(); }

  // Get total memory used by all filters
  size_t GetTotalMemoryUsed() const;

 private:
  NGramSSTableFilterConfig config_;
  std::unordered_map<uint64_t, std::unique_ptr<NGramSSTableFilter>> filters_;
};

}  // namespace ROCKSDB_NAMESPACE
