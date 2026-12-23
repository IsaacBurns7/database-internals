#include "b_plus_tree_test_util.h"

// Tests for BPlusTree's split machinery. Only splitRoot is covered for now; the
// old BTStack-based split tests were removed with those functions. These are
// all private — reached only through BPlusTreeTestAccess (see b_plus_tree_test_util.h).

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
