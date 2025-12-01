#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "rocksdb/filter_policy.h"
#include "rocksdb/slice.h"
#include "rocksdb/status.h"
#include "table/block_based/filter_policy_internal.h"
#include "util/coding.h"
#include "util/hash.h"

#ifndef ROCKSDB_NAMESPACE
#define ROCKSDB_NAMESPACE rocksdb
#endif

namespace ROCKSDB_NAMESPACE {

namespace {  // ============ file-local helpers ============

struct NGramFilterHeader {
  uint32_t magic = 0x3146474E; // 'NGF1'
  uint8_t  gram_len = 0;
  uint8_t  num_probes = 0;
  uint16_t reserved = 0;
  uint32_t bits_per_token_x10 = 0;  // scaled to avoid float
  uint64_t seed = 0;
  uint64_t bitlen = 0;              // number of bits in bitset
};

inline uint64_t LoadLE64(const void* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
inline uint32_t LoadLE32(const void* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline void StoreLE64(void* p, uint64_t v) { std::memcpy(p, &v, 8); }
inline void StoreLE32(void* p, uint32_t v) { std::memcpy(p, &v, 4); }

inline size_t   BytesForBits(uint64_t bits){ return static_cast<size_t>((bits + 7) / 8); }
inline void     SetBit(uint8_t* base, uint64_t bitpos){ base[bitpos >> 3] |= uint8_t(1u << (bitpos & 7)); }
inline bool     TestBit(const uint8_t* base, uint64_t bitpos){ return (base[bitpos >> 3] >> (bitpos & 7)) & 1u; }

inline uint64_t Murmurish64(const char* data, size_t n, uint64_t seed) {
  uint32_t h1 = Hash(data, static_cast<int>(n), static_cast<uint32_t>(seed));
  uint32_t h2 = Hash(data, static_cast<int>(n), static_cast<uint32_t>(seed >> 32));
  return (uint64_t(h1) << 32) | h2;
}

inline uint64_t Mix64(uint64_t h) {  // strong 64-bit mixer
  h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL;
  h ^= h >> 33; return h;
}

// Generate overlapping n-grams. If key.size()<n, emit one token = whole key.
inline void ForEachToken(const Slice& key, int n, const std::function<void(const char*, size_t)>& fn) {
  const char* p = key.data();
  const size_t len = key.size();
  if (n <= 0 || len == 0) return;
  if (size_t(n) > len) { fn(p, len); return; }
  for (size_t i = 0; i + size_t(n) <= len; ++i) fn(p + i, size_t(n));
}

} // namespace

// ======================== Builder ========================

class NGramFilterBitsBuilder final : public FilterBitsBuilder {
 public:
  NGramFilterBitsBuilder(int bits_per_token, int gram_len, int num_probes, uint64_t seed)
      : bpt_(std::max(1, bits_per_token)),
        gram_(std::max(1, gram_len)),
        probes_(std::max(1, num_probes)),
        seed_(seed) {}

  // Bring any base overloads into scope (defensive with -Woverloaded-virtual).
  using FilterBitsBuilder::Finish;

  Slice Finish(std::unique_ptr<const char[]>* buf) override {
    Status s;
    return Finish(buf, &s);  // delegate to the Status* version below
  }

  void AddKey(const Slice& key) override {
    ++keys_added_;
    ForEachToken(key, gram_, [this](const char* t, size_t n) {
      token_hashes_.push_back(Murmurish64(t, n, seed_));
      ++tokens_added_;
    });
  }

  // Some RocksDB internals provide both key and an alternate (e.g., prefix).
  void AddKeyAndAlt(const Slice& key, const Slice& alt) override {
    AddKey(key);
    if (alt.size() && alt.data() != key.data()) {
      ForEachToken(alt, gram_, [this](const char* t, size_t n) {
        token_hashes_.push_back(Murmurish64(t, n, seed_));
        ++tokens_added_;
      });
    }
  }

  // Number of *keys* (rough estimate) added so far.
  size_t EstimateEntriesAdded() override { return keys_added_; }

  // Given a byte budget, return approx entries we can support.
  size_t ApproximateNumEntries(size_t bytes) override {
    const double avg_tokens_per_key =
        keys_added_ ? static_cast<double>(tokens_added_) / static_cast<double>(keys_added_) : 8.0; // heuristic
    const double bits_per_key = std::max(1, bpt_) * std::max(1.0, avg_tokens_per_key);
    const double capacity_keys = (static_cast<double>(bytes) * 8.0) / bits_per_key;
    if (capacity_keys < 1.0) return 1;
    if (capacity_keys > static_cast<double>(SIZE_MAX)) return SIZE_MAX;
    return static_cast<size_t>(capacity_keys);
  }

  Slice Finish(std::unique_ptr<const char[]>* buf, Status* status) override {
    const uint64_t tokens = static_cast<uint64_t>(token_hashes_.size());
    const uint64_t raw_bits = std::max<uint64_t>(64, uint64_t(bpt_) * tokens);
    const uint64_t bitlen = (raw_bits + 63) & ~63ULL;

    const size_t hdr_bytes  = sizeof(NGramFilterHeader);
    const size_t bits_bytes = BytesForBits(bitlen);
    const size_t total      = hdr_bytes + bits_bytes;

    std::unique_ptr<char[]> out(new char[total]);
    std::memset(out.get(), 0, total);

    // Header
    NGramFilterHeader h;
    h.gram_len = static_cast<uint8_t>(gram_);
    h.num_probes = static_cast<uint8_t>(probes_);
    h.bits_per_token_x10 = static_cast<uint32_t>(bpt_ * 10);
    h.seed = seed_;
    h.bitlen = bitlen;

    char* wp = out.get();
    StoreLE32(wp + 0, h.magic);
    *(wp + 4) = h.gram_len;
    *(wp + 5) = h.num_probes;
    *(wp + 6) = 0; *(wp + 7) = 0;
    StoreLE32(wp + 8, h.bits_per_token_x10);
    StoreLE64(wp + 12, h.seed);
    StoreLE64(wp + 20, h.bitlen);

    uint8_t* bits = reinterpret_cast<uint8_t*>(out.get() + hdr_bytes);

    // Set bits using double hashing
    const uint64_t m = bitlen;
    const int k = probes_;
    for (uint64_t hv : token_hashes_) {
      uint64_t h1 = Mix64(hv);
      uint64_t h2 = Mix64(hv ^ (seed_ + 0x5851f42d4c957f2dULL)) | 1ULL; // odd
      for (int i = 0; i < k; ++i) {
        uint64_t pos = (h1 + uint64_t(i) * h2) % m;
        SetBit(bits, pos);
      }
    }

    *buf = std::unique_ptr<const char[]>(out.release());
    if (status) *status = Status::OK();
    return Slice((*buf).get(), total);
  }

 private:
  const int bpt_, gram_, probes_;
  const uint64_t seed_;
  std::vector<uint64_t> token_hashes_;
  size_t keys_added_ = 0;
  size_t tokens_added_ = 0;
};

// ======================== Reader ========================

class NGramFilterBitsReader final : public FilterBitsReader {
 public:
  explicit NGramFilterBitsReader(const Slice& contents) {
    ok_ = ParseHeader(contents);
  }

  // Bring any base overloads into scope (defensive).
  using FilterBitsReader::MayMatch;

  bool MayMatch(const Slice& key) override {
    if (!ok_ || hdr_.bitlen == 0) return true;  // conservative
    bool any = false;
    bool all = true;
    ForEachToken(key, hdr_.gram_len, [this, &any, &all](const char* t, size_t n) {
      any = true;
      uint64_t hv = Murmurish64(t, n, hdr_.seed);
      uint64_t h1 = Mix64(hv);
      uint64_t h2 = Mix64(hv ^ (hdr_.seed + 0x5851f42d4c957f2dULL)) | 1ULL;
      const uint64_t m = hdr_.bitlen;
      for (int i = 0; i < hdr_.num_probes; ++i) {
        uint64_t pos = (h1 + uint64_t(i) * h2) % m;
        if (!TestBit(bits_, pos)) { all = false; break; }
      }
    });
    if (!any) return true;  // empty key => conservative
    return all;
  }

  // Batched version required by newer interface.
  void MayMatch(int num_keys, Slice** keys, bool* may_match) override {
    for (int i = 0; i < num_keys; ++i) {
      may_match[i] = MayMatch(*keys[i]);
    }
  }

 private:
  bool ParseHeader(const Slice& s) {
    if (s.size() < sizeof(NGramFilterHeader)) return false;
    const char* p = s.data();
    if (LoadLE32(p + 0) != 0x3146474E) return false;

    hdr_.magic = 0x3146474E;
    hdr_.gram_len = static_cast<uint8_t>(*(p + 4));
    hdr_.num_probes = static_cast<uint8_t>(*(p + 5));
    hdr_.bits_per_token_x10 = LoadLE32(p + 8);
    hdr_.seed = LoadLE64(p + 12);
    hdr_.bitlen = LoadLE64(p + 20);

    const size_t need = sizeof(NGramFilterHeader) + BytesForBits(hdr_.bitlen);
    if (s.size() < need || hdr_.gram_len == 0 || hdr_.num_probes == 0) return false;

    bits_ = reinterpret_cast<const uint8_t*>(p + sizeof(NGramFilterHeader));
    return true;
  }

  NGramFilterHeader hdr_{};
  const uint8_t* bits_ = nullptr;
  bool ok_ = false;
};



class NGramFilterPolicy final : public FilterPolicy {
 public:
  NGramFilterPolicy(int bits_per_token, int gram_len, int num_probes, uint64_t seed)
      : bpt_(bits_per_token), gram_(gram_len), probes_(num_probes), seed_(seed) {}

  const char* Name() const override { return "NGramFilterPolicy"; }
  const char* CompatibilityName() const override { return "rocksdb.NGramFilterPolicy"; }

  FilterBitsBuilder* GetBuilderWithContext(const FilterBuildingContext&) const override {
    return new NGramFilterBitsBuilder(bpt_, gram_, probes_, seed_);
  }

  FilterBitsReader* GetFilterBitsReader(const Slice& contents) const override {
    return new NGramFilterBitsReader(contents);
  }

 private:
  const int bpt_, gram_, probes_;
  const uint64_t seed_;
};

// ======================== Factory ========================

const FilterPolicy* NewNGramFilterPolicy(int bits_per_token,
                                         int gram_len,
                                         int num_probes,
                                         uint64_t seed) {
  return new NGramFilterPolicy(bits_per_token, gram_len, num_probes, seed);
}

} // namespace ROCKSDB_NAMESPACE
