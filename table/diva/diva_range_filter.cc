#include "table/diva/diva_range_filter.h"

// Only the .cc includes Diva headers; also silence their warnings locally
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wreorder"
#endif
#include "diva.hpp"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif


#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <atomic>

namespace ROCKSDB_NAMESPACE {

// ---- small helpers ---------------------------------------------------------

namespace {

inline int BytewiseCompare(std::string_view a, std::string_view b) {
  const size_t n = std::min(a.size(), b.size());
  const int cmp = std::memcmp(a.data(), b.data(), n);
  if (cmp != 0) return cmp;
  if (a.size() < b.size()) return -1;
  if (a.size() > b.size()) return 1;
  return 0;
}

// successor: smallest string strictly greater than s (lexicographically)
inline std::string LexSuccessor(std::string_view s) {
  std::string t;
  t.reserve(s.size() + 1);
  t.append(s.data(), s.size());
  t.push_back(static_cast<char>(0x00));
  return t;
}

// predecessor: greatest string strictly less than s (lexicographically)
// returns false if no predecessor exists (i.e., s is empty or all zeros)
inline bool LexPredecessor(std::string_view s, std::string* out) {
  if (s.empty()) return false;
  std::string t(s);
  // Find last non-zero byte to decrement
  for (int i = static_cast<int>(t.size()) - 1; i >= 0; --i) {
    unsigned char c = static_cast<unsigned char>(t[static_cast<size_t>(i)]);
    if (c != 0x00) {
      t[static_cast<size_t>(i)] = static_cast<char>(c - 1);
      // Truncate to i+1 and append some 0xFFs to make it a clear predecessor
      t.resize(static_cast<size_t>(i + 1));
      t.append(8, static_cast<char>(0xFF));  // 8 bytes is plenty for tight predecessor
      *out = std::move(t);
      return true;
    }
  }
  return false;  // all zeros, no predecessor
}
}  // namespace

namespace {
std::atomic<bool> isEnabled{true};
}  // namespace

// Define the private PIMPL here (type is complete in this TU)
struct DivaRangeFilter::DivaErased {
  // We support both Diva variants; only one will be non-null at a time.
  std::unique_ptr<::Diva</*int_optimized=*/false>> d0;
  std::unique_ptr<::Diva</*int_optimized=*/true>>  d1;

  // If constructed from bytes, we keep an owning copy of the blob because
  // the deserializer maps internal pointers into this buffer.
  std::string snapshot;

  bool is_int_opt{false};

  bool Ready() const { return static_cast<bool>(d0) || static_cast<bool>(d1); }

  bool Range(const uint8_t* l, uint32_t l_len,
             const uint8_t* r, uint32_t r_len) const {
    return d1 ? d1->RangeQuery(l, l_len, r, r_len)
              : d0->RangeQuery(l, l_len, r, r_len);
  }

  uint32_t SerializedSize() const {
    return d1 ? d1->Size() : d0->Size();
  }

  uint32_t SerializeTo(char* out) const {
    return d1 ? d1->Serialize(out) : d0->Serialize(out);
  }
};

DivaRangeFilter::~DivaRangeFilter() = default;



std::unique_ptr<DivaRangeFilter>
DivaRangeFilter::BuildFromSortedKeys(const std::vector<std::string>& keys,
                                     const Config& /*cfg*/) {
  auto out = std::unique_ptr<DivaRangeFilter>(new DivaRangeFilter());
  out->p_ = std::unique_ptr<DivaErased>(new DivaErased{});

  // If we weren't given any keys, keep the filter conservative.
  if (keys.empty()) {
    out->diva_ready_ = false;
    return out;
  }

  // Defaults; tune if your Config exposes knobs.
  constexpr uint32_t kDefaultInfixBits = 12;     // number of explicit bits per stored infix
  constexpr uint32_t kDefaultRngSeed    = 0xC0FFEEu;
  constexpr float    kDefaultLoadFactor = 0.95f;

  // Use non-int-optimized path by default for portability
  out->p_->d0 = std::make_unique<::Diva</*int_optimized=*/false>>(
      kDefaultInfixBits,
      keys.begin(), keys.end(),
      kDefaultRngSeed, kDefaultLoadFactor);

  out->p_->is_int_opt = false;
  out->diva_ready_ = true;
  return out;
}

std::unique_ptr<DivaRangeFilter>
DivaRangeFilter::FromBytes(const char* data, size_t n) {
  auto out = std::unique_ptr<DivaRangeFilter>(new DivaRangeFilter());
  out->p_ = std::unique_ptr<DivaErased>(new DivaErased{});

  if (data == nullptr || n == 0) {
    // Conservative
    out->diva_ready_ = false;
    return out;
  }

  // Copy the blob; Diva maps pointers into it during deserialization.
  out->p_->snapshot.assign(data, data + n);
  char* mutable_buf = const_cast<char*>(out->p_->snapshot.data());

  // First byte of the serialized image is the int_optimized flag
  const bool is_int = static_cast<bool>(out->p_->snapshot[0]);
  out->p_->is_int_opt = is_int;

  if (is_int) {
    out->p_->d1 = std::make_unique<::Diva</*int_optimized=*/true>>(mutable_buf);
  } else {
    out->p_->d0 = std::make_unique<::Diva</*int_optimized=*/false>>(mutable_buf);
  }

  out->diva_ready_ = true;
  return out;
}

std::string DivaRangeFilter::Serialize() const {
  if (!p_ || !p_->Ready()) return {};
  const uint32_t bytes = p_->SerializedSize();
  std::string blob;
  blob.resize(bytes);
  (void)p_->SerializeTo(blob.data());
  return blob;
}

bool DivaRangeFilter::RangeMayExist(const Slice& l, bool l_inc,
                                    const Slice& r, bool r_inc) const {
  // If not ready, be conservative (may exist)
  if (!IsEnabled() || !p_ || !p_->Ready() || !diva_ready_) return true;

  // Handle open-ended cases conservatively.
  // (You can tighten this if your higher layer always provides both ends.)
  const bool l_unbounded = (l.size() == 0);
  const bool r_unbounded = (r.size() == 0);
  if (l_unbounded || r_unbounded) {
    return true;  // may exist
  }

  std::string_view l_sv{l.data(), l.size()};
  std::string_view r_sv{r.data(), r.size()};

  // Adjust for exclusive/inclusive bounds
  std::string l_adj_store, r_adj_store;
  if (!l_inc) {
    l_adj_store = LexSuccessor(l_sv);
    l_sv = l_adj_store;
  }
  if (!r_inc) {
    if (!LexPredecessor(r_sv, &r_adj_store)) {
      // No predecessor -> empty range
      return false;
    }
    r_sv = r_adj_store;
  }

  // If the interval is inverted after adjustments, it's empty.
  if (BytewiseCompare(l_sv, r_sv) > 0) {
    return false;
  }

  return p_->Range(reinterpret_cast<const uint8_t*>(l_sv.data()),
                   static_cast<uint32_t>(l_sv.size()),
                   reinterpret_cast<const uint8_t*>(r_sv.data()),
                   static_cast<uint32_t>(r_sv.size()));
}


void DivaRangeFilter::SetEnabled(bool on) {
  isEnabled.store(on, std::memory_order_relaxed);
}

bool DivaRangeFilter::IsEnabled() {
  return isEnabled.load(std::memory_order_relaxed);
}

} // namespace ROCKSDB_NAMESPACE
