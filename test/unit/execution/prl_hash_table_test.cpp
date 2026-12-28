//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// prl_hash_table_test.cpp
//
// Identification: test/unit/execution/prl_hash_table_test.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/prl_hash_table.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>  // NOLINT
#include <tuple>
#include <utility>
#include <vector>

#include "common/hash.h"
#include "common/helper.h"
#include "gtest/gtest.h"
#include "storage/row/row_layout.h"
#include "storage/row/row_operations.h"
#include "type/value.h"
#include "type/vector/data_chunk.h"
#include "type/vector/vector.h"

namespace bumblebee {

using OptInt = std::optional<int32_t>;
using OptStr = std::optional<std::string>;

static void SetIntCol(DataChunk &chunk, idx_t col, const std::vector<OptInt> &values) {
  for (idx_t i = 0; i < values.size(); i++) {
    chunk.SetValue(col, i, values[i].has_value() ? Value(*values[i]) : Value::Null(LogicalTypeId::INTEGER));
  }
}

static void SetStrCol(DataChunk &chunk, idx_t col, const std::vector<OptStr> &values) {
  for (idx_t i = 0; i < values.size(); i++) {
    chunk.SetValue(col, i, values[i].has_value() ? Value(*values[i]) : Value::Null(LogicalTypeId::STRING));
  }
}

static auto HashOf(DataChunk &keys) -> Vector {
  Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, keys.GetSize()};
  keys.Hash(hashes);
  return hashes;
}

/** The (probe row -> matched key col-0 values) view of a probe result, for order-free comparison. */
static auto PairsOf(const PRLHashTable &ht, const std::vector<data_ptr_t> &addrs, const std::vector<sel_t> &rows,
                    idx_t payload_col) -> std::multiset<std::pair<sel_t, int32_t>> {
  std::multiset<std::pair<sel_t, int32_t>> out;
  SelectionVector identity;
  for (idx_t i = 0; i < addrs.size(); i++) {
    Vector row_vec{LogicalType{LogicalTypeId::UBIGINT},
                   reinterpret_cast<data_ptr_t>(const_cast<data_ptr_t *>(&addrs[i]))};
    Vector col{LogicalType{LogicalTypeId::INTEGER}, 1};
    RowOperations::Gather(ht.GetLayout(), row_vec, identity, col, identity, 1, payload_col);
    out.emplace(rows[i], col.GetValue(0).GetAs<int32_t>());
  }
  return out;
}

// ---------------------------------------------------------------------------------------------------
// RowOperations::Gather / Match kernels
// ---------------------------------------------------------------------------------------------------

// Gather reads rows through row_sel, writes through col_sel, and NULL-pads a null row pointer — the
// exact contract the LEFT join's mixed matched/unmatched emission batches rely on.
TEST(RowOperationsGatherTest, SelectionsAndNullRowPointers) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::STRING};
  DataChunk in;
  in.Initialize(types);
  SetIntCol(in, 0, {1, 2});
  SetStrCol(in, 1, {std::string("short"), std::string("a long string that does not fit inline anywhere")});
  in.SetCardinality(2);

  RowLayout layout;
  layout.Initialize(types);
  std::vector<std::vector<char>> storage(2);
  storage[0].assign(layout.GetFixedRowWidth() + 5, 0);
  storage[1].assign(layout.GetFixedRowWidth() + 48, 0);
  Vector rows{LogicalType{LogicalTypeId::UBIGINT}};
  auto ptrs = FlatVector::GetData<data_ptr_t>(rows);
  ptrs[0] = reinterpret_cast<data_ptr_t>(storage[0].data());
  ptrs[1] = reinterpret_cast<data_ptr_t>(storage[1].data());
  SelectionVector identity;
  RowOperations::Scatter(in, layout, rows, identity, 2);

  // Gather (row 1, null, row 0) into output positions (0, 1, 2).
  Vector gather_rows{LogicalType{LogicalTypeId::UBIGINT}};
  auto gptrs = FlatVector::GetData<data_ptr_t>(gather_rows);
  gptrs[0] = ptrs[1];
  gptrs[1] = nullptr;
  gptrs[2] = ptrs[0];

  for (idx_t c = 0; c < types.size(); c++) {
    Vector col{types[c], 3};
    RowOperations::Gather(layout, gather_rows, identity, col, identity, 3, c);
    EXPECT_EQ(col.GetValue(0), in.GetValue(c, 1));
    EXPECT_TRUE(col.GetValue(1).IsNull());
    EXPECT_EQ(col.GetValue(2), in.GetValue(c, 0));
  }
}

// Match filters candidates column by column over the key prefix, with both NULL semantics: SQL '='
// (a NULL key never matches — joins) and IS NOT DISTINCT FROM (NULL == NULL — GROUP BY).
TEST(RowOperationsMatchTest, MultiColumnAndNullSemantics) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::STRING};
  DataChunk stored;
  stored.Initialize(types);
  SetIntCol(stored, 0, {1, 1, OptInt{}});
  SetStrCol(stored, 1, {std::string("aaaaaaaaaaaaaaaaX"), std::string("aaaaaaaaaaaaaaaaY"), OptStr{}});
  stored.SetCardinality(3);

  RowLayout layout;
  layout.Initialize(types);
  std::vector<std::vector<char>> storage(3);
  for (idx_t i = 0; i < 3; i++) {
    const idx_t len = stored.GetValue(1, i).IsNull() ? 0 : stored.GetValue(1, i).GetString().size();
    storage[i].assign(layout.GetFixedRowWidth() + len, 0);
  }
  Vector rows{LogicalType{LogicalTypeId::UBIGINT}};
  auto ptrs = FlatVector::GetData<data_ptr_t>(rows);
  for (idx_t i = 0; i < 3; i++) {
    ptrs[i] = reinterpret_cast<data_ptr_t>(storage[i].data());
  }
  SelectionVector identity;
  RowOperations::Scatter(stored, layout, rows, identity, 3);

  // Probe rows: (1, ...X) matches row 0 only (same 16-byte prefix as row 1 — the tail decides);
  // (NULL, NULL) matches row 2 only under IS NOT DISTINCT FROM.
  DataChunk probe;
  probe.Initialize(types);
  SetIntCol(probe, 0, {1, OptInt{}});
  SetStrCol(probe, 1, {std::string("aaaaaaaaaaaaaaaaX"), OptStr{}});
  probe.SetCardinality(2);
  auto col_data = probe.Orrify();

  // Candidates: every (probe row, stored row) combination.
  Vector cand_rows{LogicalType{LogicalTypeId::UBIGINT}};
  auto cptrs = FlatVector::GetData<data_ptr_t>(cand_rows);
  SelectionVector col_sel(6);
  for (idx_t p = 0; p < 2; p++) {
    for (idx_t s = 0; s < 3; s++) {
      cptrs[p * 3 + s] = ptrs[s];
      col_sel.SetIndex(p * 3 + s, p);
    }
  }

  SelectionVector match_sel(6);
  SelectionVector no_match_sel(6);
  idx_t no_match_count = 0;

  // Join semantics: only (probe 0, stored 0) survives; every NULL comparison fails.
  idx_t n = RowOperations::Match(probe, col_data.get(), layout, 2, cand_rows, identity, col_sel, 6, match_sel,
                                 no_match_sel, no_match_count, /*null_equal=*/false);
  ASSERT_EQ(n, 1U);
  EXPECT_EQ(match_sel.GetIndex(0), 0U);
  EXPECT_EQ(no_match_count, 5U);

  // GROUP BY semantics: (probe 1 = all-NULL) additionally matches the all-NULL stored row 2.
  no_match_count = 0;
  n = RowOperations::Match(probe, col_data.get(), layout, 2, cand_rows, identity, col_sel, 6, match_sel, no_match_sel,
                           no_match_count, /*null_equal=*/true);
  ASSERT_EQ(n, 2U);
  EXPECT_EQ(match_sel.GetIndex(0), 0U);
  EXPECT_EQ(match_sel.GetIndex(1), 5U);  // probe 1 x stored 2
}

// ---------------------------------------------------------------------------------------------------
// PRLHashTable — group mode (GROUP BY / DISTINCT semantics)
// ---------------------------------------------------------------------------------------------------

// Group mode dedups on the key prefix: re-adding the same keys finds the existing rows (same
// addresses), NULL keys collapse into one group, and new_group_sel reports creations in order.
TEST(PRLHashTableTest, GroupModeDedupsAndGroupsNulls) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER};
  PRLHashTable ht(types, 1, /*null_equal_keys=*/true);

  DataChunk groups;
  groups.Initialize(types);
  SetIntCol(groups, 0, {1, 2, 1, OptInt{}, OptInt{}, 2});
  groups.SetCardinality(6);

  auto hashes = HashOf(groups);
  Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, 6};
  SelectionVector new_sel(6);
  idx_t new_count = 0;
  ht.FindOrCreateGroups(hashes, groups, addresses, &new_sel, &new_count);

  // 1, 2, NULL -> three groups; duplicates and the second NULL matched existing rows.
  EXPECT_EQ(ht.Count(), 3U);
  EXPECT_EQ(new_count, 3U);
  EXPECT_EQ(new_sel.GetIndex(0), 0U);  // 1
  EXPECT_EQ(new_sel.GetIndex(1), 1U);  // 2
  EXPECT_EQ(new_sel.GetIndex(2), 3U);  // NULL
  auto addr = FlatVector::GetData<data_ptr_t>(addresses);
  EXPECT_EQ(addr[0], addr[2]);  // both 1s
  EXPECT_EQ(addr[1], addr[5]);  // both 2s
  EXPECT_EQ(addr[3], addr[4]);  // both NULLs
  EXPECT_NE(addr[0], addr[1]);

  // A second chunk with the same keys creates nothing.
  auto hashes2 = HashOf(groups);
  new_count = 99;
  ht.FindOrCreateGroups(hashes2, groups, addresses, &new_sel, &new_count);
  EXPECT_EQ(ht.Count(), 3U);
  EXPECT_EQ(new_count, 0U);
}

// String keys: two long strings sharing a 16-byte prefix stay distinct groups (the byte compare runs
// to the end), and the rows scan back intact — both with in-place and copied strings.
TEST(PRLHashTableTest, GroupModeStringKeysBeyondInlinePrefix) {
  std::vector<LogicalType> types{LogicalTypeId::STRING};
  PRLHashTable ht(types, 1, /*null_equal_keys=*/true);

  const std::string a = "aaaaaaaaaaaaaaaa-first";
  const std::string b = "aaaaaaaaaaaaaaaa-second";
  DataChunk groups;
  groups.Initialize(types);
  SetStrCol(groups, 0, {a, b, a, std::string("x"), OptStr{}});
  groups.SetCardinality(5);

  auto hashes = HashOf(groups);
  Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, 5};
  ht.FindOrCreateGroups(hashes, groups, addresses);
  EXPECT_EQ(ht.Count(), 4U);  // a, b, "x", NULL

  DataChunk out;
  out.Initialize(types);
  ASSERT_EQ(ht.Scan(0, out, /*copy_strings=*/true), 4U);
  std::multiset<std::string> got;
  idx_t nulls = 0;
  for (idx_t i = 0; i < 4; i++) {
    auto v = out.GetValue(0, i);
    if (v.IsNull()) {
      nulls++;
    } else {
      got.insert(v.GetString());
    }
  }
  EXPECT_EQ(nulls, 1U);
  EXPECT_EQ(got, (std::multiset<std::string>{a, b, "x"}));
}

// Growing far past the initial directory capacity forces multiple resizes; every group must survive
// the rehash and stay findable, and Scan must return them all exactly once, in insertion order.
TEST(PRLHashTableTest, GroupModeResizeKeepsEveryGroup) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::BIGINT};  // key + payload
  PRLHashTable ht(types, 1, /*null_equal_keys=*/true);

  constexpr idx_t kGroups = 5000;
  for (idx_t base = 0; base < kGroups; base += STANDARD_VECTOR_SIZE) {
    const idx_t n = std::min<idx_t>(STANDARD_VECTOR_SIZE, kGroups - base);
    DataChunk groups;
    groups.Initialize(types);
    for (idx_t i = 0; i < n; i++) {
      groups.SetValue(0, i, Value(static_cast<int32_t>(base + i)));
      groups.SetValue(1, i, Value(static_cast<int64_t>(base + i) * 10));
    }
    groups.SetCardinality(n);
    DataChunk keys;
    keys.InitializeEmpty({types[0]});
    keys.data_[0].Reference(groups.data_[0]);
    keys.SetCardinality(n);
    auto hashes = HashOf(keys);
    Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, n};
    ht.FindOrCreateGroups(hashes, groups, addresses);
  }
  ASSERT_EQ(ht.Count(), kGroups);

  // Scan back in insertion order, key i at position i with its payload.
  DataChunk out;
  out.Initialize(types);
  idx_t offset = 0;
  while (idx_t n = ht.Scan(offset, out)) {
    for (idx_t i = 0; i < n; i++) {
      ASSERT_EQ(out.GetValue(0, i).GetAs<int32_t>(), static_cast<int32_t>(offset + i));
      ASSERT_EQ(out.GetValue(1, i).GetAs<int64_t>(), static_cast<int64_t>(offset + i) * 10);
    }
    offset += n;
    out.Reset();
  }
  EXPECT_EQ(offset, kGroups);
}

/** @brief Insert keys `[base, base + n)` (INTEGER key + BIGINT payload key*10) in group mode. */
static void InsertIntGroups(PRLHashTable &ht, const std::vector<LogicalType> &types, idx_t base, idx_t n) {
  DataChunk groups;
  groups.Initialize(types);
  for (idx_t i = 0; i < n; i++) {
    groups.SetValue(0, i, Value(static_cast<int32_t>(base + i)));
    groups.SetValue(1, i, Value(static_cast<int64_t>(base + i) * 10));
  }
  groups.SetCardinality(n);
  DataChunk keys;
  keys.InitializeEmpty({types[0]});
  keys.data_[0].Reference(groups.data_[0]);
  keys.SetCardinality(n);
  auto hashes = HashOf(keys);
  Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, n};
  ht.FindOrCreateGroups(hashes, groups, addresses);
}

// Partitioned rows: every row lands in exactly one partition list, the one its hash selects, and
// the rows of one partition are written into that partition's blocks (in insertion order).
TEST(PRLHashTableTest, PartitionRowsListsEveryRowUnderItsHashPartition) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::BIGINT};
  PRLHashTable ht(types, 1, /*null_equal_keys=*/true);
  constexpr idx_t kParts = 8;
  constexpr idx_t kShift = 61;  // top 3 bits
  ht.PartitionRows(kParts, kShift);
  ASSERT_TRUE(ht.IsRowPartitioned());

  constexpr idx_t kGroups = 5000;
  for (idx_t base = 0; base < kGroups; base += STANDARD_VECTOR_SIZE) {
    InsertIntGroups(ht, types, base, std::min<idx_t>(STANDARD_VECTOR_SIZE, kGroups - base));
  }
  ASSERT_EQ(ht.Count(), kGroups);

  std::vector<int> seen(kGroups, 0);
  for (idx_t p = 0; p < kParts; p++) {
    const auto &rows = ht.PartitionRowsOf(p);
    for (idx_t k = 0; k < rows.size(); k++) {
      const auto key = Load<int32_t>(rows[k].row_ + ht.GetLayout().GetOffsets()[0]);
      ASSERT_GE(key, 0);
      ASSERT_LT(key, static_cast<int32_t>(kGroups));
      seen[key]++;
      EXPECT_EQ((rows[k].hash_ >> kShift) & (kParts - 1), p) << "row filed under the wrong partition";
      if (k > 0) {
        EXPECT_LT(Load<int32_t>(rows[k - 1].row_ + ht.GetLayout().GetOffsets()[0]), key)
            << "a partition's rows are listed in insertion order";
      }
    }
  }
  for (idx_t r = 0; r < kGroups; r++) {
    ASSERT_EQ(seen[r], 1) << "key " << r << " must be listed exactly once";
  }
  // Lookups are unaffected: re-inserting every key creates nothing.
  for (idx_t base = 0; base < kGroups; base += STANDARD_VECTOR_SIZE) {
    InsertIntGroups(ht, types, base, std::min<idx_t>(STANDARD_VECTOR_SIZE, kGroups - base));
  }
  EXPECT_EQ(ht.Count(), kGroups);
}

// A capped directory never grows past its cap: once full it is cleared, so a key seen again after a
// clear creates a second row (the caller merges duplicates). Every row stays scannable and listed.
TEST(PRLHashTableTest, CapDirectoryClearsInsteadOfGrowing) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::BIGINT};
  PRLHashTable ht(types, 1, /*null_equal_keys=*/true);
  ht.PartitionRows(4, 62);
  ht.CapDirectory(PRLHashTable::INITIAL_CAPACITY);  // 1024 slots: ~768 groups before a clear

  constexpr idx_t kKeys = 3000;
  for (int pass = 0; pass < 2; pass++) {
    for (idx_t base = 0; base < kKeys; base += 256) {
      InsertIntGroups(ht, types, base, std::min<idx_t>(256, kKeys - base));
      EXPECT_LE(ht.Capacity(), PRLHashTable::INITIAL_CAPACITY) << "the directory grew past its cap";
    }
  }
  // Far more rows than keys: the second pass re-created keys whose directory entries were cleared.
  EXPECT_GT(ht.Count(), kKeys);
  // Every row is listed once; every key is present at least once and every row carries its payload.
  idx_t listed = 0;
  std::vector<int> per_key(kKeys, 0);
  const auto &offsets = ht.GetLayout().GetOffsets();
  for (idx_t p = 0; p < 4; p++) {
    for (const auto &[hash, row] : ht.PartitionRowsOf(p)) {
      const auto k = Load<int32_t>(row + offsets[0]);
      ASSERT_EQ(Load<int64_t>(row + offsets[1]), static_cast<int64_t>(k) * 10);
      per_key[k]++;
      listed++;
    }
  }
  EXPECT_EQ(listed, ht.Count());
  for (idx_t k = 0; k < kKeys; k++) {
    ASSERT_GE(per_key[k], 1) << "key " << k << " lost";
  }
}

// ---------------------------------------------------------------------------------------------------
// PRLHashTable — join mode (Append + Probe, bag semantics)
// ---------------------------------------------------------------------------------------------------

// Append keeps duplicate keys as separate rows; Probe returns the full cross product per key, in
// probe-row order, and reports per-row matched flags (the LEFT join's NULL-padding signal).
TEST(PRLHashTableTest, AppendKeepsDuplicatesAndProbeCrossProduct) {
  // Layout: key INTEGER + payload INTEGER (the "build column").
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::INTEGER};
  PRLHashTable ht(types, 1, /*null_equal_keys=*/false);

  DataChunk build;
  build.Initialize(types);
  SetIntCol(build, 0, {1, 1, 2, 3});      // key 1 twice
  SetIntCol(build, 1, {10, 11, 20, 30});  // payloads
  build.SetCardinality(4);
  DataChunk keys;
  keys.InitializeEmpty({types[0]});
  keys.data_[0].Reference(build.data_[0]);
  keys.SetCardinality(4);
  auto hashes = HashOf(keys);
  SelectionVector identity;
  ht.Append(hashes, build, identity, 4);
  EXPECT_EQ(ht.Count(), 4U);  // no dedup

  // Probe: key 1 (2 matches), key 4 (none), key 2 (1 match).
  DataChunk probe;
  probe.Initialize({types[0]});
  SetIntCol(probe, 0, {1, 4, 2});
  probe.SetCardinality(3);
  auto probe_hashes = HashOf(probe);

  std::vector<data_ptr_t> addrs;
  std::vector<sel_t> rows;
  std::vector<uint8_t> matched(3, 0);
  ht.Probe(probe_hashes, probe, identity, 3, addrs, rows, &matched);

  ASSERT_EQ(rows.size(), 3U);
  EXPECT_EQ(PairsOf(ht, addrs, rows, 1), (std::multiset<std::pair<sel_t, int32_t>>{{0, 10}, {0, 11}, {2, 20}}));
  EXPECT_EQ(matched, (std::vector<uint8_t>{1, 0, 1}));
}

// Join semantics never match NULL keys: a NULL-keyed build row is unreachable even by a NULL-keyed
// probe row (their hashes collide — the Match kernel must reject the pair).
TEST(PRLHashTableTest, ProbeNullKeysNeverJoin) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::INTEGER};
  PRLHashTable ht(types, 1, /*null_equal_keys=*/false);

  DataChunk build;
  build.Initialize(types);
  SetIntCol(build, 0, {OptInt{}, 7});
  SetIntCol(build, 1, {100, 700});
  build.SetCardinality(2);
  DataChunk keys;
  keys.InitializeEmpty({types[0]});
  keys.data_[0].Reference(build.data_[0]);
  keys.SetCardinality(2);
  auto hashes = HashOf(keys);
  SelectionVector identity;
  ht.Append(hashes, build, identity, 2);

  DataChunk probe;
  probe.Initialize({types[0]});
  SetIntCol(probe, 0, {OptInt{}, 7});
  probe.SetCardinality(2);
  auto probe_hashes = HashOf(probe);

  std::vector<data_ptr_t> addrs;
  std::vector<sel_t> rows;
  ht.Probe(probe_hashes, probe, identity, 2, addrs, rows);
  ASSERT_EQ(rows.size(), 1U);  // only 7 = 7
  EXPECT_EQ(rows[0], 1U);
}

// Multi-column keys filter progressively: rows equal on the first key column but different on the
// second must not match, including when the difference is a NULL.
TEST(PRLHashTableTest, MultiColumnKeysPartialEquality) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::STRING, LogicalTypeId::INTEGER};
  PRLHashTable ht(types, 2, /*null_equal_keys=*/false);

  DataChunk build;
  build.Initialize(types);
  SetIntCol(build, 0, {1, 1, 1});
  SetStrCol(build, 1, {std::string("x"), std::string("y"), OptStr{}});
  SetIntCol(build, 2, {10, 11, 12});
  build.SetCardinality(3);
  DataChunk keys;
  keys.InitializeEmpty({types[0], types[1]});
  keys.data_[0].Reference(build.data_[0]);
  keys.data_[1].Reference(build.data_[1]);
  keys.SetCardinality(3);
  auto hashes = HashOf(keys);
  SelectionVector identity;
  ht.Append(hashes, build, identity, 3);

  DataChunk probe;
  probe.Initialize({types[0], types[1]});
  SetIntCol(probe, 0, {1, 1});
  SetStrCol(probe, 1, {std::string("y"), OptStr{}});
  probe.SetCardinality(2);
  auto probe_hashes = HashOf(probe);

  std::vector<data_ptr_t> addrs;
  std::vector<sel_t> rows;
  ht.Probe(probe_hashes, probe, identity, 2, addrs, rows);
  ASSERT_EQ(rows.size(), 1U);  // only (1, "y"); (1, NULL) matches nothing
  EXPECT_EQ(rows[0], 0U);
  EXPECT_EQ(PairsOf(ht, addrs, rows, 2), (std::multiset<std::pair<sel_t, int32_t>>{{0, 11}}));
}

// The parallel-build path: rows scattered into separate "thread-local" tables with AppendUnbuilt,
// spliced together with Merge (blocks move, rows don't), then one BuildDirectory pass. A probe must
// find every row — including a key whose duplicates were split across the local tables — and the
// merged table must keep accepting new rows (the bump allocator must not clobber a stolen block).
TEST(PRLHashTableTest, AppendUnbuiltMergeBuildDirectory) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::INTEGER};
  PRLHashTable global(types, 1, /*null_equal_keys=*/false);
  SelectionVector identity;

  // Two "sink tasks": key 7 gets one duplicate in each local table.
  for (int task = 0; task < 2; task++) {
    PRLHashTable local(types, 1, /*null_equal_keys=*/false);
    DataChunk build;
    build.Initialize(types);
    SetIntCol(build, 0, {7, 100 + task});
    SetIntCol(build, 1, {task, 100 + task});
    build.SetCardinality(2);
    DataChunk keys;
    keys.InitializeEmpty({types[0]});
    keys.data_[0].Reference(build.data_[0]);
    keys.SetCardinality(2);
    auto hashes = HashOf(keys);
    local.AppendUnbuilt(hashes, build, identity, 2);
    global.Merge(local);
    EXPECT_EQ(local.Count(), 0U);  // spliced away
  }
  ASSERT_EQ(global.Count(), 4U);
  global.BuildDirectory();

  DataChunk probe;
  probe.Initialize({types[0]});
  SetIntCol(probe, 0, {7, 100, 101, 9});
  probe.SetCardinality(4);
  auto probe_hashes = HashOf(probe);
  std::vector<data_ptr_t> addrs;
  std::vector<sel_t> rows;
  global.Probe(probe_hashes, probe, identity, 4, addrs, rows);
  EXPECT_EQ(PairsOf(global, addrs, rows, 1),
            (std::multiset<std::pair<sel_t, int32_t>>{{0, 0}, {0, 1}, {1, 100}, {2, 101}}));

  // Post-merge growth: append more rows (fresh block) and rebuild — everything stays findable.
  DataChunk more;
  more.Initialize(types);
  SetIntCol(more, 0, {7});
  SetIntCol(more, 1, {2});
  more.SetCardinality(1);
  DataChunk more_keys;
  more_keys.InitializeEmpty({types[0]});
  more_keys.data_[0].Reference(more.data_[0]);
  more_keys.SetCardinality(1);
  auto more_hashes = HashOf(more_keys);
  global.AppendUnbuilt(more_hashes, more, identity, 1);
  global.BuildDirectory();

  addrs.clear();
  rows.clear();
  auto probe_hashes2 = HashOf(probe);
  global.Probe(probe_hashes2, probe, identity, 4, addrs, rows);
  EXPECT_EQ(PairsOf(global, addrs, rows, 1),
            (std::multiset<std::pair<sel_t, int32_t>>{{0, 0}, {0, 1}, {0, 2}, {1, 100}, {2, 101}}));
}

// A build far larger than the initial directory forces resizes mid-append; a full probe of every key
// must still find every duplicate (the candidate walk spans rehashed clusters).
TEST(PRLHashTableTest, AppendResizeThenProbeFindsEverything) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::INTEGER};
  PRLHashTable ht(types, 1, /*null_equal_keys=*/false);

  constexpr idx_t kKeys = 3000;  // x2 duplicates = 6000 rows over several chunks
  SelectionVector identity;
  for (int round = 0; round < 2; round++) {
    for (idx_t base = 0; base < kKeys; base += STANDARD_VECTOR_SIZE) {
      const idx_t n = std::min<idx_t>(STANDARD_VECTOR_SIZE, kKeys - base);
      DataChunk build;
      build.Initialize(types);
      for (idx_t i = 0; i < n; i++) {
        build.SetValue(0, i, Value(static_cast<int32_t>(base + i)));
        build.SetValue(1, i, Value(static_cast<int32_t>(round)));
      }
      build.SetCardinality(n);
      DataChunk keys;
      keys.InitializeEmpty({types[0]});
      keys.data_[0].Reference(build.data_[0]);
      keys.SetCardinality(n);
      auto hashes = HashOf(keys);
      ht.Append(hashes, build, identity, n);
    }
  }
  ASSERT_EQ(ht.Count(), 2 * kKeys);

  idx_t total_matches = 0;
  for (idx_t base = 0; base < kKeys; base += STANDARD_VECTOR_SIZE) {
    const idx_t n = std::min<idx_t>(STANDARD_VECTOR_SIZE, kKeys - base);
    DataChunk probe;
    probe.Initialize({types[0]});
    for (idx_t i = 0; i < n; i++) {
      probe.SetValue(0, i, Value(static_cast<int32_t>(base + i)));
    }
    probe.SetCardinality(n);
    auto probe_hashes = HashOf(probe);
    std::vector<data_ptr_t> addrs;
    std::vector<sel_t> rows;
    ht.Probe(probe_hashes, probe, identity, n, addrs, rows);
    ASSERT_EQ(rows.size(), 2 * n);  // every key has exactly its two duplicates
    total_matches += rows.size();
  }
  EXPECT_EQ(total_matches, 2 * kKeys);
}

/** @brief Append rows (key(i), i) for i in [0, n) without building the directory. */
static void AppendNumbered(PRLHashTable &ht, idx_t n, const std::function<int32_t(idx_t)> &key) {
  SelectionVector identity;
  for (idx_t base = 0; base < n; base += STANDARD_VECTOR_SIZE) {
    const idx_t count = std::min<idx_t>(STANDARD_VECTOR_SIZE, n - base);
    DataChunk rows;
    rows.Initialize(ht.GetTypes());
    auto *k = FlatVector::GetData<int32_t>(rows.data_[0]);
    auto *v = FlatVector::GetData<int32_t>(rows.data_[1]);
    for (idx_t i = 0; i < count; i++) {
      k[i] = key(base + i);
      v[i] = static_cast<int32_t>(base + i);
    }
    rows.SetCardinality(count);
    DataChunk keys;
    keys.InitializeEmpty({ht.GetTypes()[0]});
    keys.data_[0].Reference(rows.data_[0]);
    keys.SetCardinality(count);
    auto hashes = HashOf(keys);
    ht.AppendUnbuilt(hashes, rows, identity, count);
  }
}

/** @brief The payloads matching each key of [0, keys), found by probing them a vector at a time. */
static auto MatchesPerKey(PRLHashTable &ht, idx_t keys) -> std::vector<std::multiset<int32_t>> {
  std::vector<std::multiset<int32_t>> found(keys);
  SelectionVector identity;
  for (idx_t base = 0; base < keys; base += STANDARD_VECTOR_SIZE) {
    const idx_t count = std::min<idx_t>(STANDARD_VECTOR_SIZE, keys - base);
    DataChunk probe;
    probe.Initialize({ht.GetTypes()[0]});
    auto *k = FlatVector::GetData<int32_t>(probe.data_[0]);
    for (idx_t i = 0; i < count; i++) {
      k[i] = static_cast<int32_t>(base + i);
    }
    probe.SetCardinality(count);
    auto hashes = HashOf(probe);
    std::vector<data_ptr_t> addrs;
    std::vector<sel_t> rows;
    ht.Probe(hashes, probe, identity, count, addrs, rows);
    for (const auto &[row, payload] : PairsOf(ht, addrs, rows, 1)) {
      found[base + row].insert(payload);
    }
  }
  return found;
}

// The tasks of a directory build run on threads of their own and give the table a serial build gives.
// The ranges of a directory this small are full enough for some rows to run over the end of theirs.
TEST(PRLHashTableTest, ParallelDirectoryBuildMatchesSerial) {
  const std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::INTEGER};
  constexpr idx_t ROWS = 30000;
  for (const idx_t keys : {idx_t{3}, idx_t{6000}, ROWS}) {
    const auto key = [keys](idx_t i) { return static_cast<int32_t>(i % keys); };
    PRLHashTable serial(types, 1, /*null_equal_keys=*/false);
    AppendNumbered(serial, ROWS, key);
    serial.BuildDirectory();
    const auto expected = MatchesPerKey(serial, keys + 5);
    EXPECT_EQ(expected[1].size(), ROWS / keys);
    EXPECT_TRUE(expected[keys + 1].empty());

    PRLHashTable parallel(types, 1, /*null_equal_keys=*/false);
    AppendNumbered(parallel, ROWS, key);
    // Twice: the second build must not trip over the lists the first one linked.
    for (const idx_t parts : {idx_t{4}, idx_t{12}}) {
      parallel.BeginDirectoryBuild();
      std::vector<std::thread> threads;
      for (idx_t p = 0; p < parts; p++) {
        threads.emplace_back([&parallel] { parallel.BuildDirectoryPartitions(); });
      }
      for (auto &thread : threads) {
        thread.join();
      }
      EXPECT_FALSE(parallel.IsBuildingDirectory());
      EXPECT_EQ(MatchesPerKey(parallel, keys + 5), expected) << keys << " keys, " << parts << " tasks";
    }
  }
}

// However many rows share a key, a probe hands out at most a vector of pairs at a time, and each once.
TEST(PRLHashTableTest, NextMatchesIsBoundedAndResumes) {
  const std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::INTEGER};
  constexpr idx_t ROWS = 5000;
  PRLHashTable ht(types, 1, /*null_equal_keys=*/false);
  AppendNumbered(ht, ROWS, [](idx_t i) { return i < 4000 ? 0 : static_cast<int32_t>(i); });
  ht.BuildDirectory();

  DataChunk probe;
  probe.Initialize({types[0]});
  SetIntCol(probe, 0, {0, 4500, -1, 0});
  probe.SetCardinality(4);
  auto hashes = HashOf(probe);
  SelectionVector identity;
  PRLHashTable::ProbeState state;
  std::vector<data_ptr_t> addrs(STANDARD_VECTOR_SIZE);
  std::vector<sel_t> rows(STANDARD_VECTOR_SIZE);
  std::set<std::pair<sel_t, data_ptr_t>> pairs;
  ht.BeginProbe(state, hashes, probe, identity, 4);
  idx_t total = 0;
  while (const idx_t n = ht.NextMatches(state, probe, addrs.data(), rows.data())) {
    ASSERT_LE(n, static_cast<idx_t>(STANDARD_VECTOR_SIZE));
    for (idx_t i = 0; i < n; i++) {
      pairs.emplace(rows[i], addrs[i]);
    }
    total += n;
  }
  EXPECT_EQ(total, 8001U);
  EXPECT_EQ(pairs.size(), total);
  EXPECT_EQ(ht.NextMatches(state, probe, addrs.data(), rows.data()), 0U);

  std::vector<uint8_t> matched(4, 0);
  ht.BeginProbe(state, hashes, probe, identity, 4);
  ht.MarkMatched(state, probe, matched);
  EXPECT_EQ(matched, (std::vector<uint8_t>{1, 1, 0, 1}));
}

// Rows of different keys can share a hash, and then a list: the keys still tell them apart.
TEST(PRLHashTableTest, CollidingHashesShareAListButNotMatches) {
  const std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::INTEGER};
  PRLHashTable ht(types, 1, /*null_equal_keys=*/false);
  SelectionVector identity;
  DataChunk build;
  build.Initialize(types);
  SetIntCol(build, 0, {1, 2, 1, 3});
  SetIntCol(build, 1, {10, 20, 11, 30});
  build.SetCardinality(4);
  Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, 4};
  std::fill_n(FlatVector::GetData<hash_t>(hashes), 4, hash_t{42});
  ht.AppendUnbuilt(hashes, build, identity, 4);
  ht.BuildDirectory();

  DataChunk probe;
  probe.Initialize({types[0]});
  SetIntCol(probe, 0, {1, 2, 9, 3});
  probe.SetCardinality(4);
  std::vector<data_ptr_t> addrs;
  std::vector<sel_t> rows;
  ht.Probe(hashes, probe, identity, 4, addrs, rows);
  EXPECT_EQ(PairsOf(ht, addrs, rows, 1),
            (std::multiset<std::pair<sel_t, int32_t>>{{0, 10}, {0, 11}, {1, 20}, {3, 30}}));
  PRLHashTable::ProbeState state;
  std::vector<uint8_t> matched(4, 0);
  ht.BeginProbe(state, hashes, probe, identity, 4);
  ht.MarkMatched(state, probe, matched);
  EXPECT_EQ(matched, (std::vector<uint8_t>{1, 1, 0, 1}));
}

// Keys that follow a pattern must still spread over the partitions of the directory: one that gets more than
// its share overflows, and placing the overflow is quadratic. TPC-H's order keys are the first pattern.
TEST(PRLHashTableTest, PatternedKeysSpreadOverThePartitions) {
  constexpr int64_t KEYS = 64000;
  const std::vector<std::pair<std::string, std::function<int64_t(int64_t)>>> patterns{
      {"8 of every 32", [](int64_t i) { return i / 8 * 32 + i % 8; }},
      {"dense", [](int64_t i) { return i; }},
      {"multiples of 64", [](int64_t i) { return i * 64; }},
      {"multiples of 2^32", [](int64_t i) { return i << 32; }},
      {"days in microseconds", [](int64_t i) { return i * 86400000000; }}};
  for (const auto &[name, key] : patterns) {
    std::vector<idx_t> rows(64, 0);
    for (int64_t i = 0; i < KEYS; i++) {
      rows[PRLHashTable::JoinPartition(Hash<int64_t>(key(i)))]++;
    }
    EXPECT_LT(*std::max_element(rows.begin(), rows.end()), 1500U) << name << ": 1000 each would be even";
  }
}

// While nearly every row is new, a capped table appends rows without looking them up. It checks again from time to
// time, so once keys repeat they are grouped again.
TEST(PRLHashTableTest, CapDirectoryAppendsWhileRowsAreNew) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::BIGINT};
  PRLHashTable ht(types, 1, /*null_equal_keys=*/true);
  ht.PartitionRows(4, 62);
  ht.CapDirectory(PRLHashTable::INITIAL_CAPACITY);
  constexpr idx_t kUnique = 20000;
  for (idx_t base = 0; base < kUnique; base += 200) {
    InsertIntGroups(ht, types, base, 200);
  }
  EXPECT_EQ(ht.Count(), kUnique);
  // One batch in 8 is looked up even now, so the repeating keys are noticed after two of those: at most 16
  // batches of these 100000 rows are appended, and the others find their group.
  for (int round = 0; round < 500; round++) {
    InsertIntGroups(ht, types, 0, 200);
  }
  EXPECT_LE(ht.Count(), kUnique + 18 * 200);

  std::vector<int> seen(kUnique, 0);
  const auto &offsets = ht.GetLayout().GetOffsets();
  idx_t listed = 0;
  for (idx_t p = 0; p < 4; p++) {
    for (const auto &[hash, row] : ht.PartitionRowsOf(p)) {
      const auto key = Load<int32_t>(row + offsets[0]);
      ASSERT_EQ(Load<int64_t>(row + offsets[1]), static_cast<int64_t>(key) * 10);
      ASSERT_EQ((hash >> 62) & 3, p);
      seen[key]++;
      listed++;
    }
  }
  EXPECT_EQ(listed, ht.Count());
  EXPECT_GE(*std::min_element(seen.begin(), seen.end()), 1);
}

/** Rows (key columns, then a BIGINT payload) of 3 key columns with NULLs, floats' NaN and long strings. */
static void FillMixedKeys(DataChunk &rows, idx_t base) {
  for (idx_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
    const idx_t key = (base + i) % 700;
    rows.SetValue(0, i, key % 7 == 0 ? Value::Null(LogicalTypeId::INTEGER) : Value(static_cast<int32_t>(key)));
    rows.SetValue(
        1, i, key % 5 == 0 ? Value::Null(LogicalTypeId::STRING) : Value("a rather long key " + std::to_string(key)));
    rows.SetValue(2, i, key % 3 == 0 ? Value(std::nan("")) : Value(static_cast<double>(key)));
    rows.SetValue(3, i, Value(static_cast<int64_t>(key)));
  }
  rows.SetCardinality(STANDARD_VECTOR_SIZE);
}

static void InsertGroups(PRLHashTable &ht, DataChunk &rows, idx_t key_count) {
  DataChunk keys;
  std::vector<LogicalType> key_types = rows.GetTypes();
  key_types.resize(key_count);
  keys.InitializeEmpty(key_types);
  for (idx_t c = 0; c < key_count; c++) {
    keys.data_[c].Reference(rows.data_[c]);
  }
  keys.SetCardinality(rows.GetSize());
  auto hashes = HashOf(keys);
  Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, rows.GetSize()};
  ht.FindOrCreateGroups(hashes, rows, addresses);
}

// Adopting the rows of two tables with overlapping keys: the first row of a key becomes the group, in place, and
// every other one is reported with it.
TEST(PRLHashTableTest, AdoptRowsReportsDuplicatesInPlace) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::STRING, LogicalTypeId::DOUBLE,
                                 LogicalTypeId::BIGINT};
  PRLHashTable first(types, 3, /*null_equal_keys=*/true);
  PRLHashTable second(types, 3, /*null_equal_keys=*/true);
  for (auto *ht : {&first, &second}) {
    ht->PartitionRows(4, 62);
    DataChunk rows;
    rows.Initialize(types);
    FillMixedKeys(rows, 0);
    InsertGroups(*ht, rows, 3);
  }
  const idx_t distinct = first.Count();
  ASSERT_EQ(second.Count(), distinct);
  ASSERT_LE(distinct, 700U);
  ASSERT_GT(distinct, 500U);

  PRLHashTable merged(types, 3, /*null_equal_keys=*/true);
  std::vector<data_ptr_t> duplicates(STANDARD_VECTOR_SIZE);
  std::vector<data_ptr_t> groups(STANDARD_VECTOR_SIZE);
  std::set<data_ptr_t> adopted;
  const auto payload = merged.GetLayout().GetOffsets()[3];
  for (auto *ht : {&first, &second}) {
    idx_t reported = 0;
    for (idx_t p = 0; p < 4; p++) {
      const auto &rows = ht->PartitionRowsOf(p);
      ASSERT_LE(rows.size(), STANDARD_VECTOR_SIZE);
      const idx_t count = merged.AdoptRows(rows.data(), rows.size(), duplicates.data(), groups.data());
      for (idx_t i = 0; i < count; i++) {
        EXPECT_EQ(Load<int64_t>(duplicates[i] + payload), Load<int64_t>(groups[i] + payload));
        EXPECT_TRUE(adopted.contains(groups[i])) << "a group's row is the first table's own";
      }
      reported += count;
      if (ht == &first) {
        for (const auto &entry : rows) {
          adopted.insert(entry.row_);
        }
      }
    }
    EXPECT_EQ(reported, ht == &first ? 0 : distinct);
  }
  EXPECT_EQ(merged.Count(), distinct);

  DataChunk out;
  out.Initialize(types);
  idx_t scanned = 0;
  while (true) {
    out.Reset();
    const idx_t n = merged.Scan(scanned, out);
    if (n == 0) {
      break;
    }
    scanned += n;
  }
  EXPECT_EQ(scanned, distinct);
}

// Keys of integers only take their own path: NULL is a value of its own, distinct from 0, in each key column, and
// the payload that shares a word with the key does not count.
TEST(PRLHashTableTest, IntegerKeyGroupsWithNulls) {
  std::vector<LogicalType> types{LogicalTypeId::INTEGER, LogicalTypeId::SMALLINT, LogicalTypeId::BIGINT,
                                 LogicalTypeId::INTEGER};
  PRLHashTable ht(types, 3, /*null_equal_keys=*/true);
  std::set<std::tuple<OptInt, OptInt, OptInt>> expected;
  std::mt19937 gen(3);
  for (int round = 0; round < 5; round++) {
    DataChunk rows;
    rows.Initialize(types);
    for (idx_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
      const auto pick = [&](uint32_t range) {
        return gen() % 4 == 0 ? OptInt{} : OptInt{static_cast<int32_t>(gen() % range) - 2};
      };
      const auto a = pick(20);
      const auto b = pick(5);
      const auto c = pick(6);
      expected.emplace(a, b, c);
      rows.SetValue(0, i, a.has_value() ? Value(*a) : Value::Null(LogicalTypeId::INTEGER));
      rows.SetValue(1, i, b.has_value() ? Value(static_cast<int16_t>(*b)) : Value::Null(LogicalTypeId::SMALLINT));
      rows.SetValue(2, i, c.has_value() ? Value(static_cast<int64_t>(*c)) : Value::Null(LogicalTypeId::BIGINT));
      rows.SetValue(3, i, Value(static_cast<int32_t>(gen())));
    }
    rows.SetCardinality(STANDARD_VECTOR_SIZE);
    InsertGroups(ht, rows, 3);
    ASSERT_EQ(ht.Count(), expected.size());
  }
  DataChunk out;
  out.Initialize(types);
  std::set<std::tuple<OptInt, OptInt, OptInt>> found;
  for (idx_t offset = 0;;) {
    out.Reset();
    const idx_t n = ht.Scan(offset, out);
    if (n == 0) {
      break;
    }
    for (idx_t i = 0; i < n; i++) {
      const auto a = out.GetValue(0, i);
      const auto b = out.GetValue(1, i);
      const auto c = out.GetValue(2, i);
      found.emplace(a.IsNull() ? OptInt{} : OptInt{a.GetAs<int32_t>()},
                    b.IsNull() ? OptInt{} : OptInt{b.GetAs<int16_t>()},
                    c.IsNull() ? OptInt{} : OptInt{static_cast<int32_t>(c.GetAs<int64_t>())});
    }
    offset += n;
  }
  EXPECT_EQ(found, expected);
}

}  // namespace bumblebee
