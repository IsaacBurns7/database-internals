ArcReplacer has a latch to synchronize its own structures, but it does not use it

BPM NewPage() was fixed: it called future.get() twice (always returned INVALID_PAGE_ID), and now zero-fills the new page on disk so the first Read/WritePage miss doesn't hit "Read past EOF". Zero-fill costs one extra write per allocation; revisit if NewPage should instead claim a frame directly without a disk read.
