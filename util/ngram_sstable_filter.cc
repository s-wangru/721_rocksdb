//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under both the GPLv2 (found in the
//  COPYING file in the root directory) and Apache 2.0 License
//  (found in the LICENSE.Apache file in the root directory).

#include "util/ngram_sstable_filter.h"

#include <algorithm>
#include <cstring>

#include "util/coding.h"

namespace ROCKSDB_NAMESPACE {

void NGramSSTableFilter::ExtractNGrams(const Slice& key,
                                        std::vector<uint64_t>& hashes) const {
  hashes.clear();
  const char* p = key.data();
  const size_t len = key.size();

  if (config_.gram_len <= 0 || len == 0) {
    return;
  }

  // If key is shorter than gram length, treat the whole key as one token
  if (size_t(config_.gram_len) > len) {
    hashes.push_back(HashNGram(p, len, config_.seed));
    return;
  }

  // Extract overlapping n-grams
  for (size_t i = 0; i + size_t(config_.gram_len) <= len; ++i) {
    uint64_t h = HashNGram(p + i, size_t(config_.gram_len), config_.seed);
    hashes.push_back(h);
  }
}

void NGramSSTableFilter::Build(const std::vector<Slice>& keys) {
  std::vector<uint64_t> all_hashes;

  // Extract n-grams from all keys
  for (const auto& key : keys) {
    std::vector<uint64_t> key_hashes;
    ExtractNGrams(key, key_hashes);
    all_hashes.insert(all_hashes.end(), key_hashes.begin(), key_hashes.end());
  }

  if (all_hashes.empty()) {
    ok_ = false;
    return;
  }

  // Calculate bitlen: bits_per_token * num_tokens, rounded up to 64-bit boundary
  uint64_t num_tokens = all_hashes.size();
  uint64_t raw_bits = uint64_t(config_.bits_per_token) * num_tokens;
  bitlen_ = std::max<uint64_t>(64, (raw_bits + 63) & ~63ULL);

  // Allocate bitset
  size_t bytes_needed = (bitlen_ + 7) / 8;
  bitset_ = std::make_unique<uint8_t[]>(bytes_needed);
  std::memset(bitset_.get(), 0, bytes_needed);

  // Set bits using double hashing
  for (uint64_t hv : all_hashes) {
    uint64_t h1 = Mix64(hv);
    uint64_t h2 = Mix64(hv ^ (config_.seed + 0x5851f42d4c957f2dULL)) | 1ULL; // ensure odd

    for (int i = 0; i < config_.num_probes; ++i) {
      uint64_t pos = (h1 + uint64_t(i) * h2) % bitlen_;
      SetBit(bitset_.get(), pos);
    }
  }

  ok_ = true;
}

bool NGramSSTableFilter::MayExist(const Slice& key) const {
  if (!ok_ || bitlen_ == 0) {
    return true; // Conservative: if filter is invalid, assume key may exist
  }

  std::vector<uint64_t> hashes;
  ExtractNGrams(key, hashes);

  if (hashes.empty()) {
    return true; // No n-grams extracted, be conservative
  }

  // All extracted n-grams must exist in the filter
  for (uint64_t hv : hashes) {
    uint64_t h1 = Mix64(hv);
    uint64_t h2 = Mix64(hv ^ (config_.seed + 0x5851f42d4c957f2dULL)) | 1ULL;

    bool all_bits_set = true;
    for (int i = 0; i < config_.num_probes; ++i) {
      uint64_t pos = (h1 + uint64_t(i) * h2) % bitlen_;
      if (!TestBit(bitset_.get(), pos)) {
        all_bits_set = false;
        break;
      }
    }

    // If any n-gram has all its bits set, key may exist
    if (all_bits_set) {
      return true;
    }
  }

  // No n-gram matched, key definitely doesn't exist
  return false;
}

std::string NGramSSTableFilter::Serialize() const {
  if (!ok_) {
    return "";
  }

  Header header;
  header.gram_len = static_cast<uint8_t>(config_.gram_len);
  header.num_probes = static_cast<uint8_t>(config_.num_probes);
  header.bits_per_token_x10 = config_.bits_per_token * 10;
  header.seed = config_.seed;
  header.bitlen = bitlen_;

  size_t bits_bytes = (bitlen_ + 7) / 8;
  std::string result;
  result.reserve(sizeof(Header) + bits_bytes);

  // Serialize header
  char buf[sizeof(Header)];
  char* p = buf;
  EncodeFixed32(p, header.magic);
  p += 4;
  *(p++) = header.gram_len;
  *(p++) = header.num_probes;
  *(p++) = 0;
  *(p++) = 0;
  EncodeFixed32(p, header.bits_per_token_x10);
  p += 4;
  EncodeFixed64(p, header.seed);
  p += 8;
  EncodeFixed64(p, header.bitlen);

  result.append(buf, sizeof(Header));
  if (bitset_) {
    result.append(reinterpret_cast<char*>(bitset_.get()), bits_bytes);
  }

  return result;
}

std::unique_ptr<NGramSSTableFilter> NGramSSTableFilter::Deserialize(
    const Slice& data, const NGramSSTableFilterConfig& config) {
  if (data.size() < sizeof(Header)) {
    return nullptr;
  }

  const char* p = data.data();
  uint32_t magic = DecodeFixed32(p);
  if (magic != 0x47535446) { // 'GSTF'
    return nullptr;
  }

  auto filter = std::make_unique<NGramSSTableFilter>(config);
  filter->config_.gram_len = static_cast<int>(*(p + 4));
  filter->config_.num_probes = static_cast<int>(*(p + 5));
  filter->config_.bits_per_token = DecodeFixed32(p + 8) / 10;
  filter->config_.seed = DecodeFixed64(p + 12);
  filter->bitlen_ = DecodeFixed64(p + 20);

  if (filter->config_.gram_len <= 0 || filter->config_.num_probes <= 0 ||
      filter->bitlen_ == 0) {
    return nullptr;
  }

  size_t bits_bytes = (filter->bitlen_ + 7) / 8;
  size_t expected_size = sizeof(Header) + bits_bytes;

  if (data.size() < expected_size) {
    return nullptr;
  }

  filter->bitset_ = std::make_unique<uint8_t[]>(bits_bytes);
  std::memcpy(filter->bitset_.get(), p + sizeof(Header), bits_bytes);
  filter->ok_ = true;

  return filter;
}

size_t NGramSSTableFilter::GetFilterSizeBytes() const {
  if (!ok_) {
    return 0;
  }
  size_t bits_bytes = (bitlen_ + 7) / 8;
  return sizeof(Header) + bits_bytes;
}

void NGramSSTableFilterManager::AddFilter(uint64_t file_number,
                                          std::unique_ptr<NGramSSTableFilter> filter) {
  filters_[file_number] = std::move(filter);
}

const NGramSSTableFilter* NGramSSTableFilterManager::GetFilter(
    uint64_t file_number) const {
  auto it = filters_.find(file_number);
  if (it == filters_.end()) {
    return nullptr;
  }
  return it->second.get();
}

void NGramSSTableFilterManager::RemoveFilter(uint64_t file_number) {
  filters_.erase(file_number);
}

bool NGramSSTableFilterManager::MayExist(uint64_t file_number,
                                         const Slice& key) const {
  const auto* filter = GetFilter(file_number);
  if (!filter) {
    // No filter for this file, be conservative
    return true;
  }
  return filter->MayExist(key);
}

size_t NGramSSTableFilterManager::GetTotalMemoryUsed() const {
  size_t total = 0;
  for (const auto& pair : filters_) {
    if (pair.second) {
      total += pair.second->GetFilterSizeBytes();
    }
  }
  return total;
}

}  // namespace ROCKSDB_NAMESPACE
