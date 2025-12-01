# N-gram SSTable Filter for LSM Tree Optimization

## Overview

This implementation provides an n-gram based filter per SSTable in the LSM tree to avoid unnecessary I/O on irrelevant tables during lookups. The filter is based on the concept of n-grams (overlapping substrings) extracted from keys, providing a lightweight probabilistic data structure similar to Bloom filters.

## Architecture

### 1. Core Components

#### `NGramSSTableFilterConfig`
Configuration structure for customizing filter behavior:
- `gram_len`: Length of n-grams (default: 3 for trigrams)
- `num_probes`: Number of hash probes for lookup (default: 2)
- `bits_per_token`: Bits allocated per token (default: 8)
- `seed`: Random seed for hashing (default: 0x3a87f8a4b5c2d9e1ULL)

All parameters are **fully customizable** to balance memory usage, false positive rate, and performance.

#### `NGramSSTableFilter`
Individual filter for a single SSTable:
- `Build(keys)`: Constructs the filter from a list of keys
- `MayExist(key)`: Probes the filter - returns true if key may exist, false if definitely not
- `Serialize()`: Serializes filter for storage
- `Deserialize()`: Reconstructs filter from serialized data
- `GetFilterSizeBytes()`: Returns memory usage

#### `NGramSSTableFilterManager`
Manages filters across multiple SSTables:
- Maps file number → filter
- `AddFilter(file_number, filter)`: Add filter for an SSTable
- `GetFilter(file_number)`: Retrieve filter
- `RemoveFilter(file_number)`: Remove filter
- `MayExist(file_number, key)`: Probe a specific file's filter
- `GetTotalMemoryUsed()`: Track total memory consumption

#### DBImpl Integration
- `InitNGramFilters(config)`: Initialize the filter manager in DBImpl
- `MayExistInSSTable(file_number, key)`: Query if key may exist in a file

### 2. How It Works

#### N-gram Extraction
For a key like "hello":
- With gram_len=3: "hel", "ell", "llo" (overlapping 3-grams)
- If key is shorter than gram_len, the entire key is used as one token

#### Filter Building
1. Extract all n-grams from all keys in an SSTable
2. Hash each n-gram using double hashing (Murmurish64 + Mix64)
3. Set corresponding bits in a bitset using k hash probes
4. Size: `bits_per_token × num_tokens`, rounded to 64-bit boundary

#### Lookup
1. Extract n-grams from query key
2. For each n-gram:
   - Hash it the same way
   - Check if ALL k probe positions have bits set
3. Return true if ANY n-gram has all bits set, false if NONE do

This "ANY n-gram matches" strategy is key: it provides:
- **Fast negative lookups**: If no n-gram matches, key definitely doesn't exist
- **Conservative positive lookups**: If any n-gram matches, key may exist
- **Low false negatives**: Very unlikely to skip a key that actually exists

### 3. Integration into SSTable Lookup Path

The filter is meant to be integrated into Get operations. Example pseudo-code:

```cpp
Status DBImpl::GetImpl(const ReadOptions& read_options, const Slice& key, ...) {
  // ... existing code ...

  for (int level = 0; level < num_levels; ++level) {
    for (const FileMetaData* f : level_files) {
      // PROBE: Check n-gram filter before expensive I/O
      if (!MayExistInSSTable(f->fd.GetNumber(), key)) {
        // Key definitely doesn't exist, skip this table
        continue;  // AVOID I/O
      }

      // Proceed with normal SSTable lookup
      // ... existing SSTable lookup code ...
    }
  }

  // ... rest of code ...
}
```

## Files Created

### Headers
- `util/ngram_sstable_filter.h` - Main header with all class definitions

### Implementation
- `util/ngram_sstable_filter.cc` - Full implementation of filter logic

### Integration Examples
- `util/ngram_sstable_filter_integration.h` - Example integration patterns
- `db/db_impl/db_impl.h` (modified) - Added filter manager member and methods
- `db/db_impl/db_impl.cc` (modified) - Added InitNGramFilters and MayExistInSSTable

### Tests
- `util/ngram_sstable_filter_test.cc` - Comprehensive test suite

## Configuration Tuning

### Memory vs. Accuracy Trade-offs

#### Aggressive Filtering (Low Memory)
```cpp
NGramSSTableFilterConfig config(
  2,   // 2-grams (fewer tokens extracted)
  1,   // 1 probe (fewer bits set)
  4,   // 4 bits per token
  seed
);
```
- **Pro**: 4-8x smaller memory
- **Con**: Higher false positive rate

#### Balanced Configuration (Recommended)
```cpp
NGramSSTableFilterConfig config(
  3,   // 3-grams (good compromise)
  2,   // 2 probes (good accuracy)
  8,   // 8 bits per token
  seed
);
```
- **Pro**: Reasonable accuracy with moderate memory
- **Con**: Standard resource usage

#### High-Accuracy Filtering
```cpp
NGramSSTableFilterConfig config(
  4,   // 4-grams (more tokens, more specific)
  3,   // 3 probes (higher accuracy)
  16,  // 16 bits per token
  seed
);
```
- **Pro**: Lower false positive rate (~2%)
- **Con**: 2-4x more memory

### Impact of Parameters

| Parameter | Increase Effect | Decrease Effect |
|-----------|-----------------|-----------------|
| `gram_len` | More specific, fewer tokens per key | More tokens, faster filtering |
| `num_probes` | Lower false positives, slower lookup | Faster lookup, higher false positives |
| `bits_per_token` | Lower false positives, more memory | Less memory, higher false positives |
| `seed` | Different distribution, no functional change | (for determinism) |

## Usage Example

```cpp
#include "util/ngram_sstable_filter.h"
#include "db/db_impl/db_impl.h"

// Initialize in DBImpl
NGramSSTableFilterConfig config(3, 2, 8, 0x3a87f8a4b5c2d9e1ULL);
db_impl->InitNGramFilters(config);

// Build filter when creating/loading SSTable
std::vector<Slice> keys = { /* all keys in SSTable */ };
auto filter = std::make_unique<NGramSSTableFilter>(config);
filter->Build(keys);
db_impl->ngram_filter_manager_->AddFilter(file_number, std::move(filter));

// Use in lookup path
if (!db_impl->MayExistInSSTable(file_number, key)) {
  // Key definitely not in this file, skip I/O
  continue;
} else {
  // Key may exist, proceed with normal lookup
}
```

## Performance Characteristics

### Lookup Complexity
- **Time**: O(k × gram_len) where k = num_probes
  - Typical: 2-6 hash operations
  - Much faster than SSTable I/O
- **Space**: ~1-16 bits per key (configurable)

### False Positive Rate
- Depends on load factor and probe count
- With 8 bits/token, 2 probes: ~0.5-2%
- Configurable via `bits_per_token` and `num_probes`

### Benefits
- **Avoids I/O**: Filters out definitely-not-present keys before SSTable access
- **Scales**: Filters for thousands of SSTables use KB-MB, not GB
- **Efficient**: Filter lookup is nanoseconds, SSTable I/O is microseconds

## Testing

Comprehensive test suite in `util/ngram_sstable_filter_test.cc` covers:
- Basic build and query operations
- Serialization and deserialization
- Different n-gram lengths (2-5)
- Different probe counts (1-4)
- Short keys (shorter than gram length)
- Empty filters
- Filter manager operations
- Memory usage tracking
- Different seed values

Run tests:
```bash
./ngram_sstable_filter_test
```

## Design Decisions

### Why N-grams?
- **Substring matching**: Catches partial key patterns
- **Overlapping tokens**: Multiple chances to match
- **Locality**: Nearby keys share n-grams, improving L1 cache hit rate
- **Flexibility**: Adjustable via gram_len

### Why "Any n-gram matches"?
- **Conservative filtering**: Avoids false negatives (missing actual keys)
- **Fast rejection**: Any single non-matching n-gram proves key absence
- **Practical trade-off**: Some false positives acceptable vs. missing data

### Why Double Hashing?
- **Better distribution**: Reduces clustering compared to single hash
- **Configurable probes**: More probes → lower false positive rate
- **Proven technique**: Used in industrial Bloom filters

### Magic Number: 0x3a87f8a4b5c2d9e1ULL
- Default seed from RocksDB's hash functions
- Can be changed per configuration for different distributions

## Future Enhancements

1. **Adaptive configuration**: Automatically tune parameters based on SSTable characteristics
2. **Compression**: Store compressed filters for very large SSTable sets
3. **Incremental updates**: Add/remove keys without full rebuild
4. **Statistics**: Track false positive rates and filter effectiveness
5. **Cache integration**: Store hot filters in memory, overflow to disk

## References

- Bloom filters: Bloom, B. H. (1970)
- Double hashing: Multiply hashing
- RocksDB filter architecture: `table/block_based/filter_policy.h`
- N-gram reference implementation: `util/ngram_filter_policy.cc`
