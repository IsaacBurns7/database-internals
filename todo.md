ArcReplacer has a latch to synchronize its own structures, but it does not use it

BPM NewPage() was fixed: it called future.get() twice (always returned INVALID_PAGE_ID), and now zero-fills the new page on disk so the first Read/WritePage miss doesn't hit "Read past EOF". Zero-fill costs one extra write per allocation; revisit if NewPage should instead claim a frame directly without a disk read.
BPlusTree test fixture (tests/index/b_plus_tree_test_util.h) is NOT updated for the bpm_ migration: still uses the old BPlusTree(dm_, ...) constructor, so index_tests doesn't compile. It also reads/writes pages via dm_ directly; once on BPM it must read through the BPM or flush first, since dirty pages may only live in frames.
