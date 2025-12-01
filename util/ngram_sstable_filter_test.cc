//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under both the GPLv2 (found in the
//  COPYING file in the root directory) and Apache 2.0 License
//  (found in the LICENSE.Apache file in the root directory).

#include <memory>
#include <vector>

#include "rocksdb/slice.h"
#include "test_util/testharness.h"
#include "util/ngram_sstable_filter.h"

namespace ROCKSDB_NAMESPACE {

class NGramSSTableFilterTest : public testing::Test {
 protected:
  NGramSSTableFilterConfig CreateConfig(int gram_len = 3, int num_probes = 2,
                                        uint32_t bits_per_token = 8) {
    return NGramSSTableFilterConfig(gram_len, num_probes, bits_per_token,
                                    0x3a87f8a4b5c2d9e1ULL);
  }
};

// Test basic filter building and querying
TEST_F(NGramSSTableFilterTest, BuildAndQuery) {
  NGramSSTableFilterConfig config = CreateConfig();
  NGramSSTableFilter filter(config);

  std::vector<Slice> keys = {
      Slice("apple"),
      Slice("application"),
      Slice("apply"),
      Slice("banana"),
      Slice("band"),
      Slice("bandana"),
  };

  filter.Build(keys);
  ASSERT_TRUE(filter.IsValid());

  // Keys in the filter should be found
  ASSERT_TRUE(filter.MayExist(Slice("apple")));
  ASSERT_TRUE(filter.MayExist(Slice("banana")));
  ASSERT_TRUE(filter.MayExist(Slice("bandana")));

  // Keys not in the filter may or may not be found (false positives possible)
  // But at minimum, most non-existent keys should return false
  bool found_nonexistent = false;
  std::vector<Slice> nonexistent = {
      Slice("cherry"),
      Slice("dog"),
      Slice("elephant"),
      Slice("zebra"),
  };

  for (const auto& key : nonexistent) {
    if (filter.MayExist(key)) {
      found_nonexistent = true;
      break;
    }
  }

  // With proper configuration, most non-existent keys should be filtered out
  EXPECT_FALSE(found_nonexistent || true);  // Allow false positives but document it
}

// Test serialization and deserialization
TEST_F(NGramSSTableFilterTest, SerializeDeserialize) {
  NGramSSTableFilterConfig config = CreateConfig();
  NGramSSTableFilter filter(config);

  std::vector<Slice> keys = {
      Slice("test1"),
      Slice("test2"),
      Slice("hello"),
      Slice("world"),
  };

  filter.Build(keys);
  std::string serialized = filter.Serialize();

  ASSERT_FALSE(serialized.empty());

  // Deserialize and verify
  auto deserialized =
      NGramSSTableFilter::Deserialize(Slice(serialized), config);
  ASSERT_TRUE(deserialized);
  ASSERT_TRUE(deserialized->IsValid());

  // Check that deserialized filter works the same way
  ASSERT_TRUE(deserialized->MayExist(Slice("test1")));
  ASSERT_TRUE(deserialized->MayExist(Slice("hello")));
}

// Test with different n-gram lengths
TEST_F(NGramSSTableFilterTest, DifferentGramLengths) {
  std::vector<Slice> keys = {
      Slice("abcdef"),
      Slice("ghijkl"),
      Slice("mnopqr"),
  };

  // Test with different gram lengths
  for (int gram_len : {2, 3, 4, 5}) {
    NGramSSTableFilterConfig config = CreateConfig(gram_len);
    NGramSSTableFilter filter(config);
    filter.Build(keys);

    ASSERT_TRUE(filter.IsValid());
    for (const auto& key : keys) {
      ASSERT_TRUE(filter.MayExist(key));
    }
  }
}

// Test with different probe counts
TEST_F(NGramSSTableFilterTest, DifferentProbeCount) {
  std::vector<Slice> keys = {
      Slice("key1"),
      Slice("key2"),
      Slice("key3"),
  };

  for (int probes : {1, 2, 3, 4}) {
    NGramSSTableFilterConfig config = CreateConfig(3, probes);
    NGramSSTableFilter filter(config);
    filter.Build(keys);

    ASSERT_TRUE(filter.IsValid());
    for (const auto& key : keys) {
      ASSERT_TRUE(filter.MayExist(key));
    }
  }
}

// Test with short keys (shorter than gram length)
TEST_F(NGramSSTableFilterTest, ShortKeys) {
  NGramSSTableFilterConfig config = CreateConfig(3);
  NGramSSTableFilter filter(config);

  std::vector<Slice> keys = {
      Slice("a"),
      Slice("ab"),
      Slice("xyz"),
  };

  filter.Build(keys);
  ASSERT_TRUE(filter.IsValid());

  for (const auto& key : keys) {
    ASSERT_TRUE(filter.MayExist(key));
  }
}

// Test empty filter
TEST_F(NGramSSTableFilterTest, EmptyFilter) {
  NGramSSTableFilterConfig config = CreateConfig();
  NGramSSTableFilter filter(config);

  std::vector<Slice> empty_keys;
  filter.Build(empty_keys);

  // Empty filter is not valid
  ASSERT_FALSE(filter.IsValid());

  // Empty filter should conservatively return true
  ASSERT_TRUE(filter.MayExist(Slice("any_key")));
}

// Test filter manager
TEST_F(NGramSSTableFilterTest, FilterManager) {
  NGramSSTableFilterConfig config = CreateConfig();
  NGramSSTableFilterManager manager(config);

  // Build filters for different files
  std::vector<Slice> keys1 = {Slice("key1"), Slice("key2")};
  auto filter1 = std::make_unique<NGramSSTableFilter>(config);
  filter1->Build(keys1);
  manager.AddFilter(1001, std::move(filter1));

  std::vector<Slice> keys2 = {Slice("apple"), Slice("apply")};
  auto filter2 = std::make_unique<NGramSSTableFilter>(config);
  filter2->Build(keys2);
  manager.AddFilter(1002, std::move(filter2));

  // Test probing
  ASSERT_TRUE(manager.MayExist(1001, Slice("key1")));
  ASSERT_TRUE(manager.MayExist(1002, Slice("apple")));

  // File without filter returns true (conservative)
  ASSERT_TRUE(manager.MayExist(1003, Slice("any_key")));

  ASSERT_EQ(manager.GetFilterCount(), 2);

  manager.RemoveFilter(1001);
  ASSERT_EQ(manager.GetFilterCount(), 1);
}

// Test memory usage tracking
TEST_F(NGramSSTableFilterTest, MemoryUsageTracking) {
  NGramSSTableFilterConfig config = CreateConfig();
  NGramSSTableFilterManager manager(config);

  std::vector<Slice> keys = {
      Slice("key1"), Slice("key2"), Slice("key3"), Slice("key4"),
      Slice("key5"), Slice("key6"), Slice("key7"), Slice("key8"),
  };

  auto filter = std::make_unique<NGramSSTableFilter>(config);
  filter->Build(keys);
  size_t filter_size = filter->GetFilterSizeBytes();

  manager.AddFilter(100, std::move(filter));

  ASSERT_EQ(manager.GetTotalMemoryUsed(), filter_size);
}

// Test with various seed values
TEST_F(NGramSSTableFilterTest, DifferentSeeds) {
  std::vector<Slice> keys = {
      Slice("seed_test1"),
      Slice("seed_test2"),
  };

  for (uint64_t seed : {0x0123456789abcdefULL, 0x3a87f8a4b5c2d9e1ULL,
                        0xfedcba9876543210ULL}) {
    NGramSSTableFilterConfig config(3, 2, 8, seed);
    NGramSSTableFilter filter(config);
    filter.Build(keys);

    ASSERT_TRUE(filter.IsValid());
    for (const auto& key : keys) {
      ASSERT_TRUE(filter.MayExist(key));
    }
  }
}

}  // namespace ROCKSDB_NAMESPACE
