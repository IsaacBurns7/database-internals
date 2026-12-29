#include "b_plus_tree_test_util.h"

// Tests for BPlusTree::remove(): tombstones in one leaf, across split leaves,
// and from several threads at once.

#include <atomic>
#include <thread>

class BPlusTreeRemoveTest : public BPlusTreeTest {
protected:
    void SetUp() override {
        BPlusTreeTest::SetUp();
        // big enough that nothing is evicted; SmallPool tests use fewer frames
        bpm_ = std::make_shared<BufferPoolManager>(kBigPoolFrames, dm_);
    }

    static auto Insert(BPlusTree& tree, int64_t id) -> bool {
        auto rec = MakeRecord(id, id * 10);
        return tree.insert(rec.data(), static_cast<uint16_t>(rec.size())) == InsertResult::Ok;
    }

    static auto Contains(BPlusTree& tree, int64_t id) -> bool {
        auto [bytes, len] = tree.get(MakeKey(id));
        bool found = bytes != nullptr;
        delete[] bytes;
        return found;
    }

    // ids [0, kNumKeys), enough to split into many leaves
    auto MakeFilledTree() -> BPlusTree {
        BPlusTree tree = MakeTree(BuildLeafPage({}));
        for (int64_t id = 0; id < kNumKeys; ++id) EXPECT_TRUE(Insert(tree, id)) << "id " << id;
        EXPECT_GE(BPlusTreeTestAccess::GetHeight(tree), 1u);
        return tree;
    }

    // runs body(thread index) on kNumThreads threads and waits for all of them
    template <typename Body>
    static void RunThreads(Body body) {
        std::vector<std::thread> threads;
        for (int t = 0; t < kNumThreads; ++t) threads.emplace_back(body, t);
        for (auto& thread : threads) thread.join();
    }

    static constexpr int kNumThreads = 4;
    static constexpr size_t kBigPoolFrames = 2048;
    static constexpr int64_t kNumKeys = 4000;
};

TEST_F(BPlusTreeRemoveTest, MissingKeyReturnsFalse) {
    BPlusTree tree = MakeTree(BuildLeafPage({{10, 100}, {20, 200}, {30, 300}}));
    EXPECT_FALSE(tree.remove(MakeKey(5)));   // before the first key
    EXPECT_FALSE(tree.remove(MakeKey(15)));  // between keys
    EXPECT_FALSE(tree.remove(MakeKey(99)));  // past the last key
    for (int64_t id : {10, 20, 30}) EXPECT_TRUE(Contains(tree, id)) << "id " << id;
}

TEST_F(BPlusTreeRemoveTest, SecondRemoveOfSameKeyReturnsFalse) {
    BPlusTree tree = MakeTree(BuildLeafPage({{10, 100}, {20, 200}, {30, 300}}));
    EXPECT_TRUE(tree.remove(MakeKey(20)));
    EXPECT_FALSE(tree.remove(MakeKey(20)));
    EXPECT_TRUE(tree.remove(MakeKey(30)));  // last slot: only tombstones follow the search
    EXPECT_FALSE(tree.remove(MakeKey(30)));
    EXPECT_TRUE(Contains(tree, 10));
}

TEST_F(BPlusTreeRemoveTest, EmptiedLeafAcceptsInsertsAgain) {
    BPlusTree tree = MakeTree(BuildLeafPage({{10, 100}, {20, 200}}));
    EXPECT_TRUE(tree.remove(MakeKey(10)));
    EXPECT_TRUE(tree.remove(MakeKey(20)));
    EXPECT_FALSE(tree.remove(MakeKey(10)));
    EXPECT_TRUE(Insert(tree, 20));
    EXPECT_FALSE(Insert(tree, 20));  // live again, so now a duplicate
    EXPECT_TRUE(Contains(tree, 20));
}

TEST_F(BPlusTreeRemoveTest, RemoveAndReinsertAcrossManyLeaves) {
    BPlusTree tree = MakeFilledTree();
    for (int64_t id = 0; id < kNumKeys; id += 2) ASSERT_TRUE(tree.remove(MakeKey(id))) << "id " << id;
    for (int64_t id = 0; id < kNumKeys; id += 2) ASSERT_FALSE(tree.remove(MakeKey(id))) << "id " << id;
    for (int64_t id = 1; id < kNumKeys; id += 2) ASSERT_TRUE(Contains(tree, id)) << "id " << id;

    for (int64_t id = 1; id < kNumKeys; id += 2) ASSERT_TRUE(tree.remove(MakeKey(id))) << "id " << id;
    for (int64_t id = 0; id < kNumKeys; ++id) ASSERT_TRUE(Insert(tree, id)) << "id " << id;
    for (int64_t id = 0; id < kNumKeys; ++id) ASSERT_TRUE(Contains(tree, id)) << "id " << id;
}

// every thread tries every key: exactly one of them may win each
TEST_F(BPlusTreeRemoveTest, ConcurrentRemovesOfSameKeysSucceedOnce) {
    BPlusTree tree = MakeFilledTree();
    std::atomic<int64_t> removed{0};
    RunThreads([&](int) {
        for (int64_t id = 0; id < kNumKeys; ++id) {
            if (tree.remove(MakeKey(id))) ++removed;
        }
    });

    EXPECT_EQ(removed, kNumKeys);
    for (int64_t id = 0; id < kNumKeys; ++id) ASSERT_FALSE(Contains(tree, id)) << "id " << id;
}

// threads remove interleaved keys, so they share leaves; every 5th key is left alone
TEST_F(BPlusTreeRemoveTest, ConcurrentRemovesOfDisjointKeysKeepTheRest) {
    BPlusTree tree = MakeFilledTree();
    std::atomic<int64_t> missed{0};
    RunThreads([&](int t) {
        for (int64_t id = t; id < kNumKeys; id += kNumThreads + 1) {
            if (!tree.remove(MakeKey(id))) ++missed;
        }
    });

    EXPECT_EQ(missed, 0);
    for (int64_t id = 0; id < kNumKeys; ++id) {
        ASSERT_EQ(Contains(tree, id), id % (kNumThreads + 1) == kNumThreads) << "id " << id;
    }
}

// far fewer frames than leaves, so pages are evicted and reloaded throughout
TEST_F(BPlusTreeRemoveTest, SmallPoolConcurrentRemovesSucceedOnce) {
    bpm_ = std::make_shared<BufferPoolManager>(16, dm_);
    BPlusTree tree = MakeFilledTree();
    std::atomic<int64_t> removed{0};
    RunThreads([&](int) {
        for (int64_t id = 0; id < kNumKeys; ++id) {
            if (tree.remove(MakeKey(id))) ++removed;
        }
    });

    EXPECT_EQ(removed, kNumKeys);
    for (int64_t id = 0; id < kNumKeys; ++id) ASSERT_FALSE(Contains(tree, id)) << "id " << id;
}
