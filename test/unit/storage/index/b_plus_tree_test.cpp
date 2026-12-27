//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// b_plus_tree_test.cpp
//
// Identification: test/unit/storage/index/b_plus_tree_test.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/index/b_plus_tree.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numeric>
#include <random>
#include <utility>
#include <vector>

#include "catalog/column.h"
#include "catalog/schema.h"
#include "gtest/gtest.h"
#include "storage/buffer/buffer_pool_manager.h"
#include "storage/disk/memory_disk_manager.h"
#include "storage/index/generic_key.h"
#include "storage/table/rid.h"

namespace bumblebee {

using Key = GenericKey<8>;
using Cmp = GenericComparator<8>;
using Tree = BPlusTree<Key, RID, Cmp>;

static auto MakeKey(int64_t k) -> Key {
  Key key;
  key.SetFromInteger(k);
  return key;
}

struct TreeFixture {
  MemoryDiskManager dm;
  BufferPoolManager bpm;
  Schema key_schema;
  Cmp cmp;
  page_id_t header_page_id;
  std::unique_ptr<Tree> tree;

  explicit TreeFixture(int leaf_max = 4, int internal_max = 4)
      : dm(4096),
        bpm(64, &dm),
        key_schema(std::vector<Column>{Column("k", LogicalType(LogicalTypeId::BIGINT))}),
        cmp(&key_schema),
        header_page_id(bpm.NewPage()) {
    tree = std::make_unique<Tree>("idx", header_page_id, &bpm, cmp, leaf_max, internal_max);
  }
};

TEST(BPlusTreeTest, InsertLookupAndDuplicate) {
  TreeFixture f;
  EXPECT_TRUE(f.tree->IsEmpty());
  for (int i = 0; i < 20; i++) {
    EXPECT_TRUE(f.tree->Insert(MakeKey(i), RID(i, i)));
  }
  EXPECT_FALSE(f.tree->IsEmpty());
  EXPECT_FALSE(f.tree->Insert(MakeKey(5), RID(99, 99)));  // duplicate

  for (int i = 0; i < 20; i++) {
    std::vector<RID> res;
    ASSERT_TRUE(f.tree->GetValue(MakeKey(i), &res));
    ASSERT_EQ(res.size(), 1U);
    EXPECT_EQ(res[0].Get(), RID(i, i).Get());
  }
  std::vector<RID> miss;
  EXPECT_FALSE(f.tree->GetValue(MakeKey(1000), &miss));
}

// Forces multiple leaf and internal splits (small node sizes, ascending keys).
TEST(BPlusTreeTest, ForceSplitsKeepsAllKeys) {
  TreeFixture f(/*leaf_max=*/4, /*internal_max=*/4);
  const int n = 200;
  for (int i = 0; i < n; i++) {
    ASSERT_TRUE(f.tree->Insert(MakeKey(i), RID(i, i)));
  }
  for (int i = 0; i < n; i++) {
    std::vector<RID> res;
    ASSERT_TRUE(f.tree->GetValue(MakeKey(i), &res)) << "missing key " << i;
    EXPECT_EQ(res[0].Get(), RID(i, i).Get());
  }
}

using Entries = std::vector<std::pair<Key, RID>>;

// Sorted batches of every size, over a tree of tiny pages: batches that end inside a leaf, cross
// leaves, split them, and fall between existing keys must build the same tree as single inserts.
TEST(BPlusTreeTest, InsertSortedMatchesSingleInserts) {
  for (const int leaf_max : {2, 3, 4, 7}) {
    TreeFixture f(leaf_max, 4);
    std::vector<int64_t> keys(600);
    std::iota(keys.begin(), keys.end(), 0);
    std::mt19937 rng(leaf_max);
    std::shuffle(keys.begin(), keys.end(), rng);
    for (size_t at = 0; at < keys.size();) {
      const auto n = std::min<size_t>(1 + rng() % 90, keys.size() - at);
      std::sort(keys.begin() + at, keys.begin() + at + n);
      Entries batch;
      for (size_t i = at; i < at + n; i++) {
        batch.emplace_back(MakeKey(keys[i]), RID(static_cast<page_id_t>(keys[i]), 1));
      }
      ASSERT_TRUE(f.tree->InsertSorted(batch));
      at += n;
    }

    int64_t expected = 0;
    for (auto it = f.tree->Begin(); !it.IsEnd(); ++it) {
      EXPECT_EQ((*it).first.GetAsInteger(), expected);
      EXPECT_EQ((*it).second.GetPageId(), expected);
      expected++;
    }
    EXPECT_EQ(expected, 600);

    // Every key is found from the root too, each at its own position; keys outside are left alone.
    std::vector<std::pair<Key, idx_t>> wanted;
    for (int64_t k = -5; k < 605; k++) {
      wanted.emplace_back(MakeKey(k), static_cast<idx_t>(604 - k));
    }
    std::vector<RID> found(wanted.size());
    f.tree->FindSorted(wanted, found);
    for (int64_t k = -5; k < 605; k++) {
      EXPECT_EQ(found[604 - k], (k >= 0 && k < 600) ? RID(static_cast<page_id_t>(k), 1) : RID{}) << k;
    }
  }
}

TEST(BPlusTreeTest, InsertSortedStopsAtADuplicate) {
  TreeFixture f;
  EXPECT_TRUE(f.tree->InsertSorted(Entries{}));
  EXPECT_TRUE(f.tree->IsEmpty());
  std::vector<RID> none(1);
  f.tree->FindSorted(std::vector<std::pair<Key, idx_t>>{{MakeKey(1), 0}}, none);
  EXPECT_EQ(none[0], RID{});

  // The same key twice in one batch, first against an empty tree and then against a filled one.
  EXPECT_FALSE(f.tree->InsertSorted(Entries{{MakeKey(1), RID(1, 0)}, {MakeKey(1), RID(2, 0)}}));
  EXPECT_FALSE(f.tree->InsertSorted(Entries{{MakeKey(5), RID(5, 0)}, {MakeKey(5), RID(6, 0)}}));
  // A key already in the tree, including one whose leaf is full by then.
  for (int64_t k = 10; k < 40; k++) {
    ASSERT_TRUE(f.tree->Insert(MakeKey(k), RID(static_cast<page_id_t>(k), 0)));
  }
  for (int64_t k = 10; k < 40; k++) {
    EXPECT_FALSE(f.tree->InsertSorted(Entries{{MakeKey(k), RID(99, 0)}}));
  }
  for (const int64_t k : {1, 5, 10, 39}) {
    std::vector<RID> res;
    ASSERT_TRUE(f.tree->GetValue(MakeKey(k), &res));
    EXPECT_EQ(res[0].GetPageId(), k) << "the first entry of a key wins";
  }
}

TEST(BPlusTreeTest, IteratorVisitsKeysInOrder) {
  TreeFixture f;
  std::vector<int> keys;
  for (int i = 0; i < 50; i++) {
    keys.push_back(i);
  }
  std::mt19937 rng(42);
  auto shuffled = keys;
  std::shuffle(shuffled.begin(), shuffled.end(), rng);
  for (auto k : shuffled) {
    ASSERT_TRUE(f.tree->Insert(MakeKey(k), RID(k, k)));
  }

  std::vector<int64_t> seen;
  for (auto it = f.tree->Begin(); !it.IsEnd(); ++it) {
    seen.push_back((*it).first.GetAsInteger());
  }
  ASSERT_EQ(seen.size(), keys.size());
  for (size_t i = 0; i < keys.size(); i++) {
    EXPECT_EQ(seen[i], keys[i]);
  }

  // Range scan from a key.
  std::vector<int64_t> from20;
  for (auto it = f.tree->Begin(MakeKey(20)); !it.IsEnd(); ++it) {
    from20.push_back((*it).first.GetAsInteger());
  }
  ASSERT_FALSE(from20.empty());
  EXPECT_EQ(from20.front(), 20);
  EXPECT_EQ(from20.size(), 30U);
}

// Deletes with redistribute/merge; then delete everything and confirm the tree collapses to empty.
TEST(BPlusTreeTest, DeleteRedistributeMergeAndCollapse) {
  TreeFixture f(/*leaf_max=*/4, /*internal_max=*/4);
  const int n = 100;
  for (int i = 0; i < n; i++) {
    ASSERT_TRUE(f.tree->Insert(MakeKey(i), RID(i, i)));
  }
  // Remove the even keys; the odd keys must all still be found.
  for (int i = 0; i < n; i += 2) {
    f.tree->Remove(MakeKey(i));
  }
  for (int i = 0; i < n; i++) {
    std::vector<RID> res;
    if (i % 2 == 0) {
      EXPECT_FALSE(f.tree->GetValue(MakeKey(i), &res)) << "deleted key " << i << " still present";
    } else {
      ASSERT_TRUE(f.tree->GetValue(MakeKey(i), &res)) << "surviving key " << i << " missing";
      EXPECT_EQ(res[0].Get(), RID(i, i).Get());
    }
  }
  // Remove the rest → empty tree, root collapsed to INVALID.
  for (int i = 1; i < n; i += 2) {
    f.tree->Remove(MakeKey(i));
  }
  EXPECT_TRUE(f.tree->IsEmpty());
  EXPECT_EQ(f.tree->GetRootPageId(), INVALID_PAGE_ID);
  std::vector<RID> res;
  EXPECT_FALSE(f.tree->GetValue(MakeKey(3), &res));
}

// The optimistic-delete root-collapse fix: a single leaf-root (no splits) drained to empty must
// reset the root to INVALID_PAGE_ID (the emptying delete bails to the pessimistic collapse path),
// never leaving a dangling empty leaf as the root.
TEST(BPlusTreeTest, OptimisticDeleteCollapsesLeafRoot) {
  TreeFixture f(/*leaf_max=*/10, /*internal_max=*/10);  // large enough that 3 keys stay one leaf
  for (int i = 1; i <= 3; i++) {
    ASSERT_TRUE(f.tree->Insert(MakeKey(i), RID(i, i)));
  }
  EXPECT_NE(f.tree->GetRootPageId(), INVALID_PAGE_ID);
  for (int i = 1; i <= 3; i++) {
    f.tree->Remove(MakeKey(i));  // the 3rd (last) delete drives the leaf-root to empty
  }
  EXPECT_TRUE(f.tree->IsEmpty());
  EXPECT_EQ(f.tree->GetRootPageId(), INVALID_PAGE_ID) << "emptied leaf-root must collapse to INVALID";

  // The tree is reusable: inserting again rebuilds a root.
  ASSERT_TRUE(f.tree->Insert(MakeKey(42), RID(42, 42)));
  std::vector<RID> res;
  ASSERT_TRUE(f.tree->GetValue(MakeKey(42), &res));
  EXPECT_EQ(res[0].Get(), RID(42, 42).Get());
}

TEST(BPlusTreeTest, RandomizedInsertDelete) {
  TreeFixture f(/*leaf_max=*/5, /*internal_max=*/5);
  std::mt19937 rng(7);
  const int n = 300;
  std::vector<int> keys(n);
  for (int i = 0; i < n; i++) {
    keys[i] = i;
  }
  std::shuffle(keys.begin(), keys.end(), rng);
  for (auto k : keys) {
    ASSERT_TRUE(f.tree->Insert(MakeKey(k), RID(k, k)));
  }
  // Delete a random half.
  std::shuffle(keys.begin(), keys.end(), rng);
  std::vector<bool> deleted(n, false);
  for (int i = 0; i < n / 2; i++) {
    f.tree->Remove(MakeKey(keys[i]));
    deleted[keys[i]] = true;
  }
  for (int k = 0; k < n; k++) {
    std::vector<RID> res;
    EXPECT_EQ(f.tree->GetValue(MakeKey(k), &res), !deleted[k]) << "key " << k;
  }
}

// Entries that share a prefix fill several leaves and start in the middle of one, right where a separator
// equals the prefix: the descent must not begin after the first of them.
TEST(BPlusTreeTest, FindPrefixesMatchesBruteForce) {
  using WideKey = GenericKey<16>;
  using WideCmp = GenericComparator<16>;
  MemoryDiskManager dm(4096);
  BufferPoolManager bpm(64, &dm);
  const Schema schema(std::vector<Column>{Column("a", LogicalType(LogicalTypeId::BIGINT)),
                                          Column("b", LogicalType(LogicalTypeId::BIGINT))});
  const WideCmp cmp(&schema);
  const WideCmp by_a(&schema, 1);
  BPlusTree<WideKey, RID, WideCmp> tree("idx", bpm.NewPage(), &bpm, cmp, 4, 4);
  const auto make_key = [&](int64_t a, int64_t b) {
    data_t bytes[16];
    std::memcpy(bytes + schema.GetColumn(0).GetOffset(), &a, sizeof(a));
    std::memcpy(bytes + schema.GetColumn(1).GetOffset(), &b, sizeof(b));
    WideKey key;
    key.SetFromKey(bytes, 16);
    return key;
  };

  std::vector<RID> found;
  EXPECT_TRUE(tree.FindPrefixes(std::vector<WideKey>{make_key(1, 0)}, by_a, 10, &found));  // an empty tree
  EXPECT_TRUE(found.empty());

  // The even keys -20 to 118; key a has a % 14 entries (its absolute value), so some have none.
  std::vector<std::pair<int64_t, int64_t>> entries;
  for (int64_t a = -20; a < 120; a += 2) {
    for (int64_t b = 0; b < std::abs(a % 14); b++) {
      entries.emplace_back(a, b);
    }
  }
  std::mt19937 rng(7);
  std::shuffle(entries.begin(), entries.end(), rng);
  for (const auto &[a, b] : entries) {
    ASSERT_TRUE(tree.Insert(make_key(a, b), RID(static_cast<page_id_t>(a + 100), static_cast<uint32_t>(b))));
  }

  std::uniform_int_distribution<int64_t> any_key(-25, 125);
  for (int round = 0; round < 300; round++) {
    std::vector<int64_t> wanted(round % 12);
    std::generate(wanted.begin(), wanted.end(), [&] { return any_key(rng); });
    std::sort(wanted.begin(), wanted.end());  // repeats stay in
    std::vector<WideKey> prefixes;
    for (const auto a : wanted) {
      prefixes.push_back(make_key(a, 12345));  // the second column must not matter
    }
    std::vector<int64_t> expected;
    for (const auto &[a, b] : entries) {
      if (std::binary_search(wanted.begin(), wanted.end(), a)) {
        expected.push_back(RID(static_cast<page_id_t>(a + 100), static_cast<uint32_t>(b)).Get());
      }
    }
    std::sort(expected.begin(), expected.end());

    std::vector<RID> result;
    ASSERT_TRUE(tree.FindPrefixes(prefixes, by_a, expected.size(), &result));
    std::vector<int64_t> actual;
    for (const auto &rid : result) {
      actual.push_back(rid.Get());
    }
    std::sort(actual.begin(), actual.end());
    ASSERT_EQ(actual, expected);
    if (!expected.empty()) {
      result.clear();
      ASSERT_FALSE(tree.FindPrefixes(prefixes, by_a, expected.size() - 1, &result));
    }

    // Only the first entries of each prefix. Repeated prefixes are not allowed here.
    prefixes.erase(std::unique(prefixes.begin(), prefixes.end(),
                               [&](const WideKey &x, const WideKey &y) { return by_a(x, y) == 0; }),
                   prefixes.end());
    wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
    const int64_t per_prefix = 1 + round % 5;
    std::vector<std::pair<int64_t, idx_t>> first;
    for (idx_t i = 0; i < wanted.size(); i++) {
      const int64_t count = wanted[i] >= -20 && wanted[i] < 120 && wanted[i] % 2 == 0 ? std::abs(wanted[i] % 14) : 0;
      for (int64_t b = 0; b < std::min(count, per_prefix); b++) {
        first.emplace_back(RID(static_cast<page_id_t>(wanted[i] + 100), static_cast<uint32_t>(b)).Get(), i);
      }
    }
    result.clear();
    std::vector<idx_t> owners;
    ASSERT_TRUE(tree.FindPrefixes(prefixes, by_a, first.size(), &result, per_prefix, &owners));
    std::vector<std::pair<int64_t, idx_t>> actual_first;
    ASSERT_EQ(result.size(), owners.size());
    for (idx_t i = 0; i < result.size(); i++) {
      actual_first.emplace_back(result[i].Get(), owners[i]);
    }
    ASSERT_EQ(actual_first, first);
  }
}

TEST(BPlusTreeTest, InsertSortedCanSkipExistingKeys) {
  TreeFixture f;
  for (int i = 0; i < 50; i += 3) {
    ASSERT_TRUE(f.tree->Insert(MakeKey(i), RID(1, i)));
  }
  std::vector<std::pair<Key, RID>> entries;
  for (int i = 0; i < 60; i++) {
    entries.emplace_back(MakeKey(i), RID(2, i));
  }
  EXPECT_FALSE(f.tree->InsertSorted(entries));
  f.tree->InsertSorted(entries, /*skip_existing=*/true);
  for (int i = 0; i < 60; i++) {
    std::vector<RID> result;
    ASSERT_TRUE(f.tree->GetValue(MakeKey(i), &result)) << i;
    EXPECT_EQ(result[0], RID(i < 50 && i % 3 == 0 ? 1 : 2, i));
  }
}

}  // namespace bumblebee
