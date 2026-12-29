#include "b_plus_tree_test_util.h"

// Tests for BPlusTree::scan() / BPlusTreeIterator while the tree changes underneath it.

#include <atomic>
#include <random>
#include <thread>

class BPlusTreeScanTest : public BPlusTreeTest {
protected:
    void SetUp() override {
        BPlusTreeTest::SetUp();
        bpm_ = std::make_shared<BufferPoolManager>(2048, dm_);  // no eviction
    }

    static void Insert(BPlusTree& tree, int64_t id) {
        auto rec = MakeRecord(id, id * 10);
        EXPECT_EQ(tree.insert(rec.data(), static_cast<uint16_t>(rec.size())), InsertResult::Ok) << "id " << id;
    }

    // ids [0, num_ids) in steps of `step`
    auto MakeFilledTree(int64_t num_ids, int64_t step) -> BPlusTree {
        BPlusTree tree = MakeTree(BuildLeafPage({}));
        for (int64_t id = 0; id < num_ids; id += step) Insert(tree, id);
        return tree;
    }

    // ids returned by scanning [lo, hi]
    static auto Scan(BPlusTree& tree, int64_t lo, int64_t hi) -> std::vector<int64_t> {
        std::vector<int64_t> ids;
        auto it = tree.scan(MakeKey(lo), MakeKey(hi));
        while (auto rec = it.Next()) ids.push_back(IdOf(*rec));
        return ids;
    }

    static auto IdOf(const std::pair<uint8_t*, uint16_t>& rec) -> int64_t {
        int64_t id = 0;
        std::memcpy(&id, rec.first, sizeof(id));
        return id;
    }
};

TEST_F(BPlusTreeScanTest, SkipsLeavesEmptiedByRemove) {
    BPlusTree tree = MakeFilledTree(4000, 1);
    for (int64_t id = 500; id < 3500; ++id) ASSERT_TRUE(tree.remove(MakeKey(id)));  // many whole leaves

    std::vector<int64_t> ids = Scan(tree, 490, 3509);
    ASSERT_EQ(ids.size(), 20u);
    for (int64_t i = 0; i < 10; ++i) {
        EXPECT_EQ(ids[i], 490 + i);
        EXPECT_EQ(ids[10 + i], 3500 + i);
    }
    EXPECT_TRUE(Scan(tree, 1000, 2000).empty());
    EXPECT_TRUE(Scan(tree, 5000, 6000).empty());
}

// the iterator holds no latch between Next() calls, so its own thread may write
TEST_F(BPlusTreeScanTest, CallerCanWriteDuringItsOwnScan) {
    constexpr int64_t kNumIds = 4000;
    BPlusTree tree = MakeFilledTree(kNumIds, 2);
    const int64_t lo = 0, hi = kNumIds;
    auto it = tree.scan(MakeKey(lo), MakeKey(hi));
    int64_t expected = 0;
    while (auto rec = it.Next()) {
        int64_t id = IdOf(*rec);
        ASSERT_EQ(id, expected);
        Insert(tree, id - 1);  // behind the scan: splits its leaf but is never returned
        ASSERT_TRUE(tree.remove(MakeKey(id)));
        expected += 2;
    }
    EXPECT_EQ(expected, kNumIds);
}

// Scans must return every even id in range (always present) exactly once and in order,
// while a writer inserts odd ids and splits the leaves being scanned.
TEST_F(BPlusTreeScanTest, ScansDuringInsertsReturnExistingKeysInOrder) {
    constexpr int64_t kNumIds = 20000;
    constexpr int64_t kSpan = 1000;
    BPlusTree tree = MakeFilledTree(kNumIds, 2);

    std::atomic<bool> done{false};
    std::atomic<int64_t> bad_scans{0};
    std::vector<std::thread> scanners;
    for (int s = 0; s < 3; ++s) {
        scanners.emplace_back([&, s] {
            std::mt19937 rng(s);
            while (!done) {
                const int64_t lo = 2 * static_cast<int64_t>(rng() % ((kNumIds - kSpan) / 2));
                std::vector<int64_t> ids = Scan(tree, lo, lo + kSpan);
                int64_t next_even = lo, prev = lo - 1;
                bool ok = true;
                for (int64_t id : ids) {
                    ok = ok && id > prev && id <= lo + kSpan;
                    prev = id;
                    if (id % 2 == 0) {
                        ok = ok && id == next_even;
                        next_even += 2;
                    }
                }
                if (!ok || next_even != lo + kSpan + 2) ++bad_scans;
            }
        });
    }
    for (int64_t id = 1; id < kNumIds; id += 2) Insert(tree, id);
    done = true;
    for (auto& scanner : scanners) scanner.join();

    EXPECT_EQ(bad_scans, 0);
    EXPECT_EQ(Scan(tree, 0, kNumIds).size(), static_cast<size_t>(kNumIds));
}
