#include "b_plus_tree_test_util.h"

// Tests for BPlusTree::remove(): tombstones in one leaf, and across split leaves.

class BPlusTreeRemoveTest : public BPlusTreeTest {
protected:
    void SetUp() override {
        BPlusTreeTest::SetUp();
        // big enough that nothing is evicted (see the open BPM pin-count bug)
        bpm_ = std::make_shared<BufferPoolManager>(kBigPoolFrames, dm_);
    }

    static auto Insert(BPlusTree& tree, int64_t id) -> bool {
        auto rec = MakeRecord(id, id * 10);
        return tree.insert(rec.data(), static_cast<uint16_t>(rec.size()));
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
