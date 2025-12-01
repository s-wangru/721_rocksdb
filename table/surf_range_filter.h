// surf_range_filter.h
#pragma once
#include <memory>
#include <string>
#include <vector>
#include "rocksdb/slice.h"

// SuRF (vendor the repo and include its headers)
#include "SuRF/include/surf.hpp"  // adjust include path

namespace ROCKSDB_NAMESPACE {

class SuRFRangeFilter {
 public:
  SuRFRangeFilter() = default;

  // Build from sorted user keys
  static std::unique_ptr<SuRFRangeFilter> Build(
      const std::vector<std::string>& sorted_user_keys,
      /* tuning: */ uint32_t real_suffix_len,
      uint32_t hash_suffix_len,
      bool use_fp);

  // Deserialize from bytes
  static std::unique_ptr<SuRFRangeFilter> Deserialize(const char* p, size_t n);

  // Range predicate (closed/open bounds as needed)
  bool MayOverlap(const Slice& lo, bool lo_inc, const Slice& hi, bool hi_inc) const;

  // Serialize to bytes
  void Serialize(std::string* out) const;

 private:
  std::unique_ptr<surf::SuRF> surf_; // owns SuRF index
};

}  // namespace ROCKSDB_NAMESPACE
