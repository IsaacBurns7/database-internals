# Leaf binary search over tombstoned slots

Applies to `BPlusTree::findRecord()`'s leaf-level search (`index/b_plus_tree.cpp`).

Unlike the internal-node search, leaf slots CAN be tombstoned: `remove()` calls
`deleteRecord()`, which zeroes `Slot.offset` without shifting the array (delete
stays tombstone-based). A tombstoned slot has no recoverable key, so a textbook
binary search can't compare against it directly.

When the probed slot is dead, scan forward for the nearest live slot to stand
in for it:

- If one exists inside the current `[lo, hi)` bracket, use its position/key to
  decide the branch exactly as the vanilla binary search would.
- If the whole remaining bracket is dead, shrink `hi` to `mid` (the answer must
  be to the left).

This stays close to O(log n) in the common case, degrading toward O(n) only
near long tombstone runs.
