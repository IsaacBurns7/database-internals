# B+ tree: BPM migration and concurrency

*Written 2026-12-29. Covers 2026-12-20 to 2026-12-29 (`aa54626`..`c7aa4c7`).*

## What changed

**Dec 20-21: moving onto the buffer pool.** `BPlusTree` stopped calling
`disk_manager_` directly and now goes through `bpm_` and page guards. Slot
access was cleaned up (`GetSlot` returns a copy, `insertRecordAt` reuses
tombstones), and `NewPage` was fixed and now zero-fills pages.

**Dec 23: latch-crabbing insert.** `insertOptimistic` read-crabs down and
write-latches only the leaf. If the leaf is full, `insertPessimistic` restarts
from the root with write latches, releasing ancestors once a child is safe.

**Dec 29: everything else made concurrent.**

- `remove`: optimistic only; it leaves tombstones and never merges.
- `get`: searches and copies under one leaf latch.
- `scan`: copies one leaf at a time, holds no latch between `Next()` calls, and
  crabs right through sibling pointers.
- `insert`: returns `InsertResult { Ok, Duplicate, TooLarge }`.
- `findRecord` became `readLatchLeaf` / `writeLatchLeaf`; space checks became
  `SlottedPageView::canFit`.

## Bugs worth remembering

| Bug | Symptom | Fix |
|---|---|---|
| BPM touched `page_table_` and `ArcReplacer` without `bpm_latch_` | concurrent removes crashed | hold the latch across lookup, pin and replacer calls (`a7e63fc`) |
| Pages loaded from disk had pin count 0, not 1 | never evictable; small pools ran out of frames | pin on load, unpin under `bpm_latch_` (`1f232a9`) |
| Aged-out ghosts stayed in `ghost_map_` | reloading an evicted page aborted; hidden by the pin bug | erase them too (`eef64d5`) |
| `get` latched the leaf twice | an insert in between made it miss existing keys | one latch for search and copy (`d8d95c2`) |
| `scan` had the same gap at its start | wrong first records after a split | copy the leaf under the descent's latch (`a5b859b`) |

## Rules to keep

- Latch top-down, then left to right among siblings. Anything else can deadlock.
- Never wait on a page latch while holding `bpm_latch_`: `Drop()` needs it.
- A slot or page id found under a latch may be wrong once the latch is released.
- `getRecord()` points into the frame: copy before dropping the guard.

## Still open

- Merges (`removePessimistic`) and a vacuum pass for sparse leaves. `scan` must
  then detect that its saved page changed, probably by LSN.
- Scans aren't snapshots: needs key-range locks or MVCC.
- `update()` and `upsert()`.
- `root_page_id` and `height_` aren't persisted.
- `POOL_SIZE` = 5 is too small once `height_` reaches 3 (see `latch_crabbing.md`).
- `bpm_latch_` is held during disk reads, so page misses are serialized.
- Splitting `BPlusTree` into several classes (on hold).

## Relevant to ARIES

- The page header has an `lsn` field, but it's only ever set to 0. Redo needs
  every page write to set it; `scan` could then use it too.
- The BPM flushes dirty pages on eviction without checking the log, so it
  doesn't yet enforce write-ahead logging.
- A split changes several pages (leaf, new leaf, old right sibling, parent,
  maybe the root), so recovery must handle a crash partway through.
