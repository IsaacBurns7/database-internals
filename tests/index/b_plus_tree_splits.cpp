#include "b_plus_tree_test_util.h"

// Tests for BPlusTree's split machinery: splitRoot directly, and leaf/internal
// splits end to end through insert(). Private members are reached only through
// BPlusTreeTestAccess (see b_plus_tree_test_util.h).

#include <algorithm>
#include <atomic>
#include <climits>
#include <numeric>
#include <random>
#include <thread>

class BPlusTreeSplitTest : public BPlusTreeTest {};

// ============================================================================
// splitRoot
// ============================================================================

TEST_F(BPlusTreeSplitTest, SplitRootBuildsTwoChildInternalRootOverLeafLeftChild) {
    page_id_t left_leaf = BuildLeafPage({{10, 100}, {20, 200}, {30, 300}});
    page_id_t right_leaf = BuildLeafPage({{100, 1000}});
    BPlusTree tree = MakeTree(left_leaf);

    page_id_t new_root_id = BPlusTreeTestAccess::SplitRoot(tree, left_leaf, MakeKey(100), right_leaf);

    EXPECT_EQ(BPlusTreeTestAccess::GetRootPageId(tree), new_root_id);

    auto buf = ReadPage(new_root_id);
    SlottedPage root(buf.data());
    EXPECT_EQ(root.getPageType(), SlottedPageType::INTERNAL_PAGE);
    ASSERT_EQ(root.getSlotCount(), 4);
    EXPECT_EQ(ReadInternalKey(root, 0), 100);  // -inf placeholder: copy of the separator
    EXPECT_EQ(ReadChildPageId(root, 1), left_leaf);
    EXPECT_EQ(ReadInternalKey(root, 2), 100);
    EXPECT_EQ(ReadChildPageId(root, 3), right_leaf);
}

TEST_F(BPlusTreeSplitTest, SplitRootOverInternalLeftChildStoresSeparatorAsKeyZeroPlaceholder) {
    page_id_t left_internal = BuildInternalPage({{5, 900}, {50, 901}});
    page_id_t right_internal = BuildInternalPage({{200, 902}});
    BPlusTree tree = MakeTree(left_internal);

    page_id_t new_root_id = BPlusTreeTestAccess::SplitRoot(tree, left_internal, MakeKey(100), right_internal);

    auto buf = ReadPage(new_root_id);
    SlottedPage root(buf.data());
    ASSERT_EQ(root.getSlotCount(), 4);
    // key 0 is -inf, so splitRoot never reads left_internal (whose slot-0 key is 5)
    EXPECT_EQ(ReadInternalKey(root, 0), 100);
    EXPECT_EQ(ReadChildPageId(root, 1), left_internal);
    EXPECT_EQ(ReadInternalKey(root, 2), 100);
    EXPECT_EQ(ReadChildPageId(root, 3), right_internal);
}

// ============================================================================
// insert — end to end, forcing leaf and internal splits
// ============================================================================

class BPlusTreeInsertTest : public BPlusTreeTest {
protected:
    void SetUp() override {
        BPlusTreeTest::SetUp();
        // Big enough that nothing is evicted, so these exercise the tree alone.
        bpm_ = std::make_shared<BufferPoolManager>(kBigPoolFrames, dm_);
    }

    auto MakeEmptyTree() -> BPlusTree { return MakeTree(BuildLeafPage({})); }

    static void InsertKey(BPlusTree& tree, int64_t id) {
        auto rec = MakeRecord(id, id * 10);
        ASSERT_EQ(tree.insert(rec.data(), static_cast<uint16_t>(rec.size())), InsertResult::Ok) << "id " << id;
    }

    // every key is found by get() with its own value
    static void ExpectAllFound(BPlusTree& tree, const std::vector<int64_t>& ids) {
        for (int64_t id : ids) {
            auto [bytes, len] = tree.get(MakeKey(id));
            ASSERT_NE(bytes, nullptr) << "id " << id;
            ASSERT_EQ(len, 16);
            int64_t got_id = 0, got_value = 0;
            std::memcpy(&got_id, bytes, 8);
            std::memcpy(&got_value, bytes + 8, 8);
            delete[] bytes;
            EXPECT_EQ(got_id, id);
            EXPECT_EQ(got_value, id * 10);
        }
    }

    // a full scan walks the sibling-linked leaves in ascending key order
    static void ExpectScanAscending(BPlusTree& tree, std::vector<int64_t> ids) {
        std::sort(ids.begin(), ids.end());
        const int64_t lo = LLONG_MIN, hi = LLONG_MAX;  // MakeKey keeps a pointer: must outlive the scan
        auto it = tree.scan(MakeKey(lo), MakeKey(hi));
        size_t i = 0;
        while (auto rec = it.Next()) {
            ASSERT_LT(i, ids.size());
            int64_t got_id = 0;
            std::memcpy(&got_id, rec->first, 8);
            EXPECT_EQ(got_id, ids[i]);
            ++i;
        }
        EXPECT_EQ(i, ids.size());
    }

    static constexpr size_t kBigPoolFrames = 2048;
};

TEST_F(BPlusTreeInsertTest, InsertIntoEmptyLeafRootWithoutSplitting) {
    BPlusTree tree = MakeEmptyTree();
    page_id_t root = BPlusTreeTestAccess::GetRootPageId(tree);
    std::vector<int64_t> ids{30, 10, 20};
    for (int64_t id : ids) InsertKey(tree, id);

    EXPECT_EQ(BPlusTreeTestAccess::GetRootPageId(tree), root);
    EXPECT_EQ(BPlusTreeTestAccess::GetHeight(tree), 0u);
    ExpectAllFound(tree, ids);
    ExpectScanAscending(tree, ids);
}

TEST_F(BPlusTreeInsertTest, RejectsRecordLargerThanMaxRecordSize) {
    BPlusTree tree = MakeEmptyTree();
    std::vector<uint8_t> rec(PAGE_SIZE / 2, 0);  // well over a quarter page
    EXPECT_EQ(tree.insert(rec.data(), static_cast<uint16_t>(rec.size())), InsertResult::TooLarge);
}

TEST_F(BPlusTreeInsertTest, FillingRootLeafSplitsItIntoNewInternalRoot) {
    BPlusTree tree = MakeEmptyTree();
    page_id_t old_root = BPlusTreeTestAccess::GetRootPageId(tree);
    std::vector<int64_t> ids;
    for (int64_t id = 0; BPlusTreeTestAccess::GetHeight(tree) == 0; ++id) {
        ASSERT_LT(id, 10000) << "root leaf never split";
        InsertKey(tree, id);
        ids.push_back(id);
    }

    EXPECT_EQ(BPlusTreeTestAccess::GetHeight(tree), 1u);
    page_id_t new_root = BPlusTreeTestAccess::GetRootPageId(tree);
    EXPECT_NE(new_root, old_root);
    auto buf = ReadPage(new_root);
    SlottedPage root(buf.data());
    EXPECT_EQ(root.getPageType(), SlottedPageType::INTERNAL_PAGE);
    ASSERT_EQ(root.getSlotCount(), 4);
    EXPECT_EQ(ReadChildPageId(root, 1), old_root);  // old root stays as the left leaf
    ExpectAllFound(tree, ids);
    ExpectScanAscending(tree, ids);
}

// ascending inserts always split the rightmost leaf
TEST_F(BPlusTreeInsertTest, AscendingInsertsSplitManyLeaves) {
    BPlusTree tree = MakeEmptyTree();
    std::vector<int64_t> ids(3000);
    std::iota(ids.begin(), ids.end(), 0);
    for (int64_t id : ids) InsertKey(tree, id);

    EXPECT_EQ(BPlusTreeTestAccess::GetHeight(tree), 1u);
    ExpectAllFound(tree, ids);
    ExpectScanAscending(tree, ids);
}

// descending inserts always split the leftmost leaf, routed through key 0 = -inf
TEST_F(BPlusTreeInsertTest, DescendingInsertsSplitManyLeaves) {
    BPlusTree tree = MakeEmptyTree();
    std::vector<int64_t> ids(3000);
    std::iota(ids.rbegin(), ids.rend(), 0);
    for (int64_t id : ids) InsertKey(tree, id);

    EXPECT_EQ(BPlusTreeTestAccess::GetHeight(tree), 1u);
    ExpectAllFound(tree, ids);
    ExpectScanAscending(tree, ids);
}

// shuffled inserts split leaves in the middle of the key range
TEST_F(BPlusTreeInsertTest, ShuffledInsertsSplitManyLeaves) {
    BPlusTree tree = MakeEmptyTree();
    std::vector<int64_t> ids(3000);
    std::iota(ids.begin(), ids.end(), 0);
    std::shuffle(ids.begin(), ids.end(), std::mt19937(42));
    for (int64_t id : ids) InsertKey(tree, id);

    EXPECT_EQ(BPlusTreeTestAccess::GetHeight(tree), 1u);
    ExpectAllFound(tree, ids);
    ExpectScanAscending(tree, ids);
}

// enough leaves that the internal root itself fills and splits
TEST_F(BPlusTreeInsertTest, FillingInternalRootSplitsItIntoNewRoot) {
    BPlusTree tree = MakeEmptyTree();
    std::vector<int64_t> ids;
    for (int64_t id = 0; BPlusTreeTestAccess::GetHeight(tree) < 2; ++id) {
        ASSERT_LT(id, 200000) << "internal root never split";
        InsertKey(tree, id);
        ids.push_back(id);
    }
    // keep going so both halves of the split internal node take inserts and split leaves:
    // negative ids land under the left half, ids past the last one under the right half
    std::vector<int64_t> more;
    int64_t next = ids.back() + 1;
    for (int64_t i = 1; i <= 2000; ++i) {
        more.push_back(-i);
        more.push_back(next++);
    }
    for (int64_t id : more) InsertKey(tree, id);
    ids.insert(ids.end(), more.begin(), more.end());

    EXPECT_EQ(BPlusTreeTestAccess::GetHeight(tree), 2u);
    ExpectAllFound(tree, ids);
    ExpectScanAscending(tree, ids);
}

// one thread inserts odd ids, shifting and splitting leaves, while others get() the
// even ids, which are in the tree throughout
TEST_F(BPlusTreeInsertTest, GetDuringInsertsNeverMissesExistingKeys) {
    constexpr int64_t kNumIds = 20000;
    constexpr int kNumReaders = 3;
    BPlusTree tree = MakeEmptyTree();
    for (int64_t id = 0; id < kNumIds; id += 2) InsertKey(tree, id);

    std::atomic<bool> done{false};
    std::atomic<int64_t> missed{0}, wrong{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < kNumReaders; ++r) {
        readers.emplace_back([&, r] {
            // an even stride hops between leaves but stays on even ids
            for (int64_t id = 2 * r; !done; id = (id + 2 * 7919) % kNumIds) {
                auto [bytes, len] = tree.get(MakeKey(id));
                if (bytes == nullptr) {
                    ++missed;
                    continue;
                }
                int64_t value = 0;
                std::memcpy(&value, bytes + 8, 8);
                delete[] bytes;
                if (value != id * 10) ++wrong;
            }
        });
    }
    for (int64_t id = 1; id < kNumIds; id += 2) InsertKey(tree, id);
    done = true;
    for (auto& reader : readers) reader.join();

    EXPECT_EQ(missed, 0);
    EXPECT_EQ(wrong, 0);
    std::vector<int64_t> ids(kNumIds);
    std::iota(ids.begin(), ids.end(), 0);
    ExpectAllFound(tree, ids);
}

// threads insert interleaved ids, so they split the same leaves and race to split the root
TEST_F(BPlusTreeInsertTest, ConcurrentInsertsKeepEveryKey) {
    constexpr int64_t kNumIds = 20000;
    constexpr int kNumWriters = 4;
    BPlusTree tree = MakeEmptyTree();

    std::atomic<int64_t> failed{0};
    std::vector<std::thread> writers;
    for (int w = 0; w < kNumWriters; ++w) {
        writers.emplace_back([&, w] {
            std::vector<int64_t> mine;
            for (int64_t id = w; id < kNumIds; id += kNumWriters) mine.push_back(id);
            std::shuffle(mine.begin(), mine.end(), std::mt19937(w));
            for (int64_t id : mine) {
                auto rec = MakeRecord(id, id * 10);
                if (tree.insert(rec.data(), static_cast<uint16_t>(rec.size())) != InsertResult::Ok) ++failed;
            }
        });
    }
    for (auto& writer : writers) writer.join();

    EXPECT_EQ(failed, 0);
    std::vector<int64_t> ids(kNumIds);
    std::iota(ids.begin(), ids.end(), 0);
    ExpectAllFound(tree, ids);
    ExpectScanAscending(tree, ids);  // also proves the sibling links survived the races
}

TEST_F(BPlusTreeInsertTest, DuplicateIsRejectedAndKeepsOriginalRecord) {
    BPlusTree tree = MakeEmptyTree();
    std::vector<int64_t> ids{10, 20, 30};
    for (int64_t id : ids) InsertKey(tree, id);

    for (int64_t id : ids) {
        auto rec = MakeRecord(id, /*value=*/-1);
        EXPECT_EQ(tree.insert(rec.data(), static_cast<uint16_t>(rec.size())), InsertResult::Duplicate);
    }
    ExpectAllFound(tree, ids);  // original values
    ExpectScanAscending(tree, ids);
}

TEST_F(BPlusTreeInsertTest, DuplicateInFullLeafDoesNotSplit) {
    BPlusTree tree = MakeEmptyTree();
    page_id_t leaf = BPlusTreeTestAccess::GetRootPageId(tree);
    std::vector<int64_t> ids;
    auto is_full = [&] {
        auto buf = ReadPage(leaf);
        return !SlottedPageView(buf.data()).canFit(16);
    };
    for (int64_t id = 0; !is_full(); ++id) {
        InsertKey(tree, id);
        ids.push_back(id);
    }

    for (int64_t id : ids) {
        auto rec = MakeRecord(id, /*value=*/-1);
        ASSERT_EQ(tree.insert(rec.data(), static_cast<uint16_t>(rec.size())), InsertResult::Duplicate);
    }
    EXPECT_EQ(BPlusTreeTestAccess::GetHeight(tree), 0u);
    ExpectAllFound(tree, ids);

    InsertKey(tree, static_cast<int64_t>(ids.size()));  // the leaf really was full
    EXPECT_EQ(BPlusTreeTestAccess::GetHeight(tree), 1u);
}

// every thread inserts every id: exactly one Ok per id, across splits
TEST_F(BPlusTreeInsertTest, ConcurrentInsertsOfSameKeysSucceedOnce) {
    constexpr int64_t kNumIds = 5000;
    constexpr int kNumWriters = 4;
    BPlusTree tree = MakeEmptyTree();

    std::vector<std::atomic<int>> oks(kNumIds);
    std::atomic<int64_t> duplicates{0};
    std::vector<std::thread> writers;
    for (int w = 0; w < kNumWriters; ++w) {
        writers.emplace_back([&] {
            for (int64_t id = 0; id < kNumIds; ++id) {
                auto rec = MakeRecord(id, id * 10);
                InsertResult result = tree.insert(rec.data(), static_cast<uint16_t>(rec.size()));
                if (result == InsertResult::Ok) ++oks[id];
                if (result == InsertResult::Duplicate) ++duplicates;
            }
        });
    }
    for (auto& writer : writers) writer.join();

    for (int64_t id = 0; id < kNumIds; ++id) ASSERT_EQ(oks[id], 1) << "id " << id;
    EXPECT_EQ(duplicates, kNumIds * (kNumWriters - 1));
    std::vector<int64_t> ids(kNumIds);
    std::iota(ids.begin(), ids.end(), 0);
    ExpectAllFound(tree, ids);
    ExpectScanAscending(tree, ids);
}
