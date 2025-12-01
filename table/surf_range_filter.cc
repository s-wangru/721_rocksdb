// surf_range_filter.cc
#include "table/surf_range_filter.h"
#include <cassert>

namespace ROCKSDB_NAMESPACE {

std::unique_ptr<SuRFRangeFilter> SuRFRangeFilter::Build(
    const std::vector<std::string>& keys,
    uint32_t real_sfx, uint32_t hash_sfx, bool use_fp) {
  surf::SuRFBuilder b(real_sfx, hash_sfx, use_fp);
  std::unique_ptr<surf::SuRF> s(b.build(keys));
  auto rf = std::make_unique<SuRFRangeFilter>();
  rf->surf_ = std::move(s);
  return rf;
}

std::unique_ptr<SuRFRangeFilter> SuRFRangeFilter::Deserialize(const char* p, size_t n) {
  auto rf = std::make_unique<SuRFRangeFilter>();
  rf->surf_ = std::make_unique<surf::SuRF>();
  rf->surf_->deserialize(std::string(p, n));
  return rf;
}

bool SuRFRangeFilter::MayOverlap(const Slice& lo, bool lo_inc,
                                 const Slice& hi, bool hi_inc) const {
  // SuRF provides range query; adapt to the exact SuRF API you vendor.
  // Most implementations expose something like: lookupRange(lo, lo_inc, hi, hi_inc).
  // If your header uses different names, wire them here.
  return surf_->lookupRange(std::string(lo.data(), lo.size()), lo_inc,
                            std::string(hi.data(), hi.size()), hi_inc);
}

void SuRFRangeFilter::Serialize(std::string* out) const {
  surf_->serialize(*out);
}

} // namespace ROCKSDB_NAMESPACE
