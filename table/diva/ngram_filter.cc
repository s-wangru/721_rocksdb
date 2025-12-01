// table/ngram/ngram_filter.cc
#include "table/diva/ngram_filter.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <cmath>

#include "rocksdb/slice.h"

namespace rocksdb {

// ---- static toggle ---------------------------------------------------------

std::atomic<bool> NGramFilter::is_enabled_{true};

// ---- small hashing helpers (no external deps) ------------------------------

// SplitMix64: simple, fast 64-bit mixer.
static inline uint64_t SplitMix64(uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  x = x ^ (x >> 31);
  return x;
}

// Hash a byte span into 64 bits. We fold the bytes into a running state and then
// finalize with SplitMix64. This is *not* cryptographic—just stable + fast.
static inline uint64_t HashBytes(const char* p, size_t n) {
  // A tiny streaming-style mix; good enough for gram hashing.
  uint64_t h = 0xcbf29ce484222325ULL;  // FNV-ish seed
  for (size_t i = 0; i < n; ++i) {
    h ^= static_cast<unsigned char>(p[i]);
    h *= 0x100000001b3ULL;  // FNV prime
  }
  // Strengthen distribution
  return SplitMix64(h ^ (n * 0x9e3779b97f4a7c15ULL));
}

// ---- bitset helpers --------------------------------------------------------

namespace {
struct Bitset {
  uint64_t num_bits = 0;         // total bit capacity
  std::vector<uint64_t> words;   // 64-bit words

  void Init(uint64_t nbits) {
    num_bits = (nbits == 0) ? 64 : nbits;
    const uint64_t nwords = (num_bits + 63) / 64;
    words.assign(nwords, 0);
  }

  inline void Set(uint64_t bit) {
    uint64_t i = bit >> 6;
    uint64_t m = 1ULL << (bit & 63);
    words[i] |= m;
  }
  inline bool Test(uint64_t bit) const {
    uint64_t i = bit >> 6;
    uint64_t m = 1ULL << (bit & 63);
    return (words[i] & m) != 0;
  }

  size_t Bytes() const { return words.size() * sizeof(uint64_t); }
};
}  // namespace

// ---- NGramFilter impl ------------------------------------------------------

class NGramFilterImpl {
 public:
  explicit NGramFilterImpl(const NGramOptions& o)
      : opts(o), gram_len(o.gram_len), n_hash(o.n_hash), bits_per_key(o.bits_per_key) {}

  // Streaming build phase: collect hashes until Finalize().
  void AddKey(Slice user_key) {
    const char* data = user_key.data();
    size_t len = user_key.size();
    if (len < gram_len) return;

    // Push all g-gram hashes for this key. We allow duplicates here and
    // deduplicate globally in Finalize() to size the bitset accurately.
    for (size_t i = 0; i + gram_len <= len; ++i) {
      tmp_hashes.push_back(HashBytes(data + i, gram_len));
    }
  }

  void Finalize() {
    // Deduplicate grams to estimate n (unique grams).
    std::sort(tmp_hashes.begin(), tmp_hashes.end());
    auto it = std::unique(tmp_hashes.begin(), tmp_hashes.end());
    tmp_hashes.erase(it, tmp_hashes.end());
    est_n = static_cast<uint64_t>(tmp_hashes.size());

    // Size the bitset: m = max(64, est_n * bits_per_key)
    uint64_t m = est_n > 0 ? est_n * static_cast<uint64_t>(bits_per_key) : 0ULL;
    if (m < 64) m = 64;
    // Round up to multiple of 64 for clean word storage
    if (m & 63ULL) m = (m + 63ULL) & ~63ULL;
    bits.Init(m);

    // Populate bits using classic double hashing:
    // index_i = (h1 + i * h2) % m
    for (uint64_t h : tmp_hashes) {
      uint64_t h1 = h;
      uint64_t h2 = SplitMix64(h ^ 0x9e3779b97f4a7c15ULL);
      // enforce h2 odd to better cover space when m is power-of-two aligned
      h2 |= 1ULL;

      for (uint32_t i = 0; i < n_hash; ++i) {
        uint64_t idx = (h1 + i * h2) % bits.num_bits;
        bits.Set(idx);
      }
    }

    // Free build buffer to reduce memory
    tmp_hashes.clear();
    tmp_hashes.shrink_to_fit();
    finalized = true;
  }

  bool MayContain(Slice pattern) const {
    if (!finalized) {
      // Unfinalized means empty filter → cannot safely prune.
      return true;
    }
    if (pattern.size() < gram_len) {
      // Filter is g-gram based; cannot reason about shorter-than-g substrings.
      return true;
    }
    const char* data = pattern.data();
    size_t len = pattern.size();

    // Every gram of the pattern must be present (conjunctive test).
    for (size_t i = 0; i + gram_len <= len; ++i) {
      uint64_t h = HashBytes(data + i, gram_len);
      uint64_t h1 = h;
      uint64_t h2 = SplitMix64(h ^ 0x9e3779b97f4a7c15ULL);
      h2 |= 1ULL;

      for (uint32_t k = 0; k < n_hash; ++k) {
        uint64_t idx = (h1 + k * h2) % bits.num_bits;
        if (!bits.Test(idx)) {
          return false;  // one gram definitely absent
        }
      }
    }
    return true; // all grams passed: maybe present
  }

  size_t ApproximateMemoryUsage() const {
    // bitmap + a small header (~constant in practice)
    return bits.Bytes() + sizeof(*this);
  }

  double EstimatedFPR() const {
    if (bits.num_bits == 0 || est_n == 0) return 0.0;
    double m = static_cast<double>(bits.num_bits);
    double k = static_cast<double>(n_hash);
    double n = static_cast<double>(est_n);
    // Standard Bloom false positive rate: (1 - e^{-k n / m})^k
    double p = std::pow(1.0 - std::exp(-k * n / m), k);
    if (p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;
    return p;
  }

  // ---- serialization -------------------------------------------------------
  // Layout (little-endian):
  // magic[4] = 'N','G','R','M'
  // version   : u8 (1)
  // gram_len  : u8
  // n_hash    : u8
  // reserved  : u8 (0)
  // bits_per_key : u32
  // num_bits     : u64
  // est_n        : u64
  // payload bits : ceil(num_bits/8) bytes (packed from words)

  std::string Serialize() const {
    if (!finalized) {
      // Avoid writing an unfinalized/empty structure
      // but still serialize a tiny header so readers can "not present" gracefully.
    }

    const uint32_t version = 1;
    const uint32_t header_bytes = 4 + 1 + 1 + 1 + 1 + 4 + 8 + 8; // 28 bytes
    const size_t payload_bytes = (bits.num_bits + 7) / 8;

    std::string out;
    out.resize(header_bytes + payload_bytes);

    // Write header
    size_t o = 0;
    out[o++] = 'N';
    out[o++] = 'G';
    out[o++] = 'R';
    out[o++] = 'M';

    out[o++] = static_cast<char>(version & 0xFF);
    out[o++] = static_cast<char>(gram_len & 0xFF);
    out[o++] = static_cast<char>(n_hash & 0xFF);
    out[o++] = 0; // reserved

    auto put32 = [&](uint32_t v) {
      out[o++] = static_cast<char>(v & 0xFF);
      out[o++] = static_cast<char>((v >> 8) & 0xFF);
      out[o++] = static_cast<char>((v >> 16) & 0xFF);
      out[o++] = static_cast<char>((v >> 24) & 0xFF);
    };
    auto put64 = [&](uint64_t v) {
      for (int i = 0; i < 8; ++i) {
        out[o++] = static_cast<char>((v >> (8 * i)) & 0xFF);
      }
    };

    put32(bits_per_key);
    put64(bits.num_bits);
    put64(est_n);

    // Write payload (bitset) in little-endian word order.
    // We'll pack words directly; the header consumer must accept this layout.
    // (RocksDB meta-block is a byte blob; endianness is controlled here.)
    // Note: words.size()*8 may exceed payload_bytes by up to 7 bits; that’s OK.
    char* payload = out.data() + header_bytes;
    // Copy as bytes
    std::memset(payload, 0, payload_bytes);
    if (!bits.words.empty()) {
      std::memcpy(payload, bits.words.data(),
                  std::min(payload_bytes, bits.words.size() * sizeof(uint64_t)));
    }
    return out;
  }

  static std::unique_ptr<NGramFilterImpl> FromBytesImpl(const char* p, size_t n) {
    if (n < 28) return nullptr;
    size_t o = 0;
    if (p[o++] != 'N' || p[o++] != 'G' || p[o++] != 'R' || p[o++] != 'M') {
      return nullptr;
    }
    uint8_t version = static_cast<uint8_t>(p[o++]);
    if (version != 1) return nullptr;

    uint8_t g = static_cast<uint8_t>(p[o++]);
    uint8_t nh = static_cast<uint8_t>(p[o++]);
    /*reserved*/ (void)p[o++];

    auto get32 = [&](uint32_t& v) {
      if (o + 4 > n) return false;
      v = static_cast<uint32_t>(static_cast<unsigned char>(p[o])) |
          (static_cast<uint32_t>(static_cast<unsigned char>(p[o + 1])) << 8) |
          (static_cast<uint32_t>(static_cast<unsigned char>(p[o + 2])) << 16) |
          (static_cast<uint32_t>(static_cast<unsigned char>(p[o + 3])) << 24);
      o += 4;
      return true;
    };
    auto get64 = [&](uint64_t& v) {
      if (o + 8 > n) return false;
      v = 0;
      for (int i = 0; i < 8; ++i) {
        v |= (static_cast<uint64_t>(static_cast<unsigned char>(p[o + i])) << (8 * i));
      }
      o += 8;
      return true;
    };

    uint32_t bpk = 0;
    uint64_t num_bits = 0, est_n = 0;
    if (!get32(bpk)) return nullptr;
    if (!get64(num_bits)) return nullptr;
    if (!get64(est_n)) return nullptr;

    const size_t header_bytes = o;
    const size_t payload_bytes = (num_bits + 7) / 8;
    if (n < header_bytes + payload_bytes) return nullptr;

    NGramOptions opts;
    opts.gram_len = g ? g : 3;
    opts.n_hash = nh ? nh : 3;
    opts.bits_per_key = bpk ? bpk : 8;

    std::unique_ptr<NGramFilterImpl> impl(new NGramFilterImpl(opts));
    impl->est_n = est_n;
    impl->bits.Init(num_bits);

    const char* payload = p + header_bytes;
    if (payload_bytes > 0 && !impl->bits.words.empty()) {
      // Copy as many full bytes as we have
      std::memcpy(impl->bits.words.data(),
                  payload,
                  std::min(payload_bytes, impl->bits.words.size() * sizeof(uint64_t)));
    }
    impl->finalized = true;
    return impl;
  }

  // Public fields surfaced via NGramFilter wrapper
  NGramOptions opts;
  uint32_t gram_len;
  uint32_t n_hash;
  uint32_t bits_per_key;

  bool finalized = false;
  Bitset bits;
  uint64_t est_n = 0;

  // Build buffer: hashed grams before finalize (dedup + sizing)
  std::vector<uint64_t> tmp_hashes;
};

// ---- NGramFilter wrapper (public API) --------------------------------------

NGramFilter::NGramFilter(const NGramOptions& o)
    : opts_(o), pimpl_(new NGramFilterImpl(o)) {}

NGramFilter::~NGramFilter() = default;

std::unique_ptr<NGramFilter> NGramFilter::Build(const NGramOptions& opts) {
  return std::unique_ptr<NGramFilter>(new NGramFilter(opts));
}

void NGramFilter::AddKey(Slice user_key) {
  pimpl_->AddKey(user_key);
}

void NGramFilter::Finalize() {
  pimpl_->Finalize();
}

bool NGramFilter::MayContain(Slice pattern) const {
  return pimpl_->MayContain(pattern);
}

std::string NGramFilter::Serialize() const {
  return pimpl_->Serialize();
}

std::unique_ptr<NGramFilter> NGramFilter::FromBytes(const char* p, size_t n) {
  auto impl = NGramFilterImpl::FromBytesImpl(p, n);
  if (!impl) return nullptr;
  std::unique_ptr<NGramFilter> out(new NGramFilter(impl->opts));
  out->pimpl_.swap(impl);
  return out;
}

size_t NGramFilter::ApproximateMemoryUsage() const {
  return pimpl_->ApproximateMemoryUsage();
}

double NGramFilter::EstimatedFPR() const {
  return pimpl_->EstimatedFPR();
}

}  // namespace rocksdb
