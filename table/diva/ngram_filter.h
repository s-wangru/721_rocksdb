#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "rocksdb/slice.h"
#include "rocksdb/status.h"

namespace rocksdb {

struct NGramOptions {
  uint32_t gram_len = 3;   // g
  uint32_t n_hash   = 3;   // n
  uint32_t bits_per_key = 8; // k (if using classic bloom backing)
  // Or allow direct byte budget per table; your choice.
};

class NGramFilterImpl;  // forward declaration

  class NGramFilter {
  public:
    static void SetEnabled(bool on) { is_enabled_.store(on, std::memory_order_relaxed); }
    static bool IsEnabled() { return is_enabled_.load(std::memory_order_relaxed); }

    explicit NGramFilter(const NGramOptions& o);
    ~NGramFilter();  // defined in .cc so we have a complete type for unique_ptr
    static std::unique_ptr<NGramFilter> Build(const NGramOptions& opts);

    void AddKey(Slice user_key);
    void Finalize();

    // Query API: compute grams from pattern and test.
    bool MayContain(Slice pattern) const;

    // Serialization
    std::string Serialize() const;     // to store in meta-block
    static std::unique_ptr<NGramFilter> FromBytes(const char* p, size_t n);

    // Introspection
    size_t ApproximateMemoryUsage() const;
    double EstimatedFPR() const;

  private:
    static std::atomic<bool> is_enabled_;
    NGramOptions opts_;
    std::unique_ptr<NGramFilterImpl> pimpl_;
  };

}  // namespace rocksdb
