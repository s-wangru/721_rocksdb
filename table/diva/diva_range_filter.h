#pragma once
#include <memory>
#include <string>
#include <vector>

#include "rocksdb/slice.h"


namespace ROCKSDB_NAMESPACE {

// Wraps a Diva filter dedicated to SST range pruning.
class DivaRangeFilter {
 public:
  struct Config {
    double target_fpr = 0.01;
    uint32_t sample_step = 64;   // T
    double load_factor = 0.9;    // α
    uint32_t infix_len = 16;     // bits (if applicable in API)
  };

  // Build from sorted user keys.
  static std::unique_ptr<DivaRangeFilter>
  BuildFromSortedKeys(const std::vector<std::string>& sorted_user_keys,
                      const Config& cfg);

  // Deserialize from raw bytes we previously serialized.
  static std::unique_ptr<DivaRangeFilter> FromBytes(const char* data, size_t n);

  // Serialize to a byte buffer.
  std::string Serialize() const;

  // Range empty? RocksDB upper bound is exclusive.
  bool RangeMayExist(const Slice& left_key, bool left_inclusive,
                     const Slice& right_key, bool right_inclusive) const;

  bool valid() const { return diva_ready_; }

  static void SetEnabled(bool on);
  static bool IsEnabled();

  ~DivaRangeFilter();

 private:
  DivaRangeFilter() = default;

  // The concrete Diva instance lives here. Replace the type if Diva uses a
  // namespace/type alias; consult examples/example.cpp in the repo.
  // e.g., diva::Diva<std::string> filter_;
  // If Diva is not templated by key, use its provided type.
  // TODO(map to Diva type):
  struct DivaErased;                // opaque pimpl to avoid including big headers here
  std::unique_ptr<DivaErased> p_;   // owns implementation
  bool diva_ready_ = false;
};

}  // namespace ROCKSDB_NAMESPACE
