# Latch crabbing: problems outside `insert`

Latch crabbing for insert is implemented (`concurrentInsert`: `insertOptimistic`,
then `insertPessimistic`) but not yet tested. These problems remain outside it. All of them are to
be done later.

- **`get` and `remove` have the same race.** They call `findRecord`, which
  releases everything, then re-latch the leaf by page id; the leaf may have
  split in between. They should use `insertOptimistic`'s descent (read-crab
  down, then a read or write latch on the leaf) and keep that guard instead of
  looking the leaf up again.
- **Pin budget.** With h = `height_` (a path is h + 1 pages), one pessimistic
  insert that splits every level peaks at h + 3 pins, during `splitLeaf`: the
  whole held path, the fresh right leaf, and the old right sibling.
  `insertIntoParent` pops (unpins) each split child before moving up, so higher
  levels peak at h + 2: the path down to the parent, one fresh page per level
  below it, and its own fresh page. A root split holds the h + 1 fresh pages
  plus the new root, also h + 2. `POOL_SIZE` = 5 runs out once `height_`
  reaches 3, for a single thread; concurrent threads share the same frames.
- **Open BPM pin-count bug.** On a cache miss, `CheckedReadPage` /
  `CheckedWritePage` never set `pin_count_` to 1, so pages loaded from disk
  never become evictable. Any multi-page run dies at `num_frames` pages,
  whichever latching scheme is used.
- **`root_page_id` and `height_` aren't persisted.** That was already true of
  `root_page_id`; this adds `height_`.
