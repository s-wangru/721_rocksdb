#pragma once
#include "rocksdb/filter_policy.h"

#ifndef ROCKSDB_NAMESPACE
#define ROCKSDB_NAMESPACE rocksdb
#endif

namespace ROCKSDB_NAMESPACE {

// Do NOT redeclare here if you've already added the declaration to
// include/rocksdb/filter_policy.h. If you prefer to keep it here instead,
// use this exact prototype *without* default args:
//
//   const FilterPolicy* NewNGramFilterPolicy(int bits_per_token,
//                                            int gram_len,
//                                            int num_probes,
//                                            uint64_t seed);
//
// Otherwise, keep this header empty of declarations and only include it
// from your .cc so clients include the public rocksdb/filter_policy.h API.

} // namespace ROCKSDB_NAMESPACE
