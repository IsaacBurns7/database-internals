# Plan: latch crabbing for `BPlusTree::insert` (optimistic, then pessimistic)

## Why

`insert` calls `findRecord`, which releases every latch on the way back, and
then re-latches the leaf by page id. Under concurrency the `BTStack` can go
stale in that gap:

- **Leaf split:** another thread splits the leaf, and the key now belongs in
  the new right sibling.
- **Parent split:** the breadcrumb's page still exists, but the child now hangs
  off the new right internal node, so `insertIntoParent` wires the separator
  into the wrong parent.
- **Merge or free (once merge exists):** the page id is recycled through the
  freelist, so the breadcrumb points at an unrelated page.
- **Slot drift:** any insert into the parent shifts its slots, so a stored
  `child_slot` drifts even without a split.

## Approach

Most inserts don't split (about 1 in 100+ leaf inserts with 4 KB pages and
16-byte records), so:

1. **Optimistic pass:** read-crab down and write-latch only the leaf. If the
   insert fits, done.
2. **Pessimistic pass (fallback):** write-crab down, releasing ancestors
   whenever a child is safe. Whatever is still held is exactly the set of pages
   a split can touch, so the split and the insert happen in one pass with no
   stale breadcrumbs.

Treating the slot-0 key as −∞ is what makes this work: a non-splitting insert
never rewrites an ancestor, so the fast path only needs a write latch on the
leaf.

The current "insert, split, retry from root" loop goes away:

```cpp
bool BPlusTree::insert(uint8_t* record, uint16_t len){
    if(len > kMaxRecordSize) return false;
    Key key = extractKey(record, len);
    if(insertOptimistic(key, record, len)) return true;  // common case: no split
    insertPessimistic(key, record, len);                   // rare: hold unsafe ancestors
    return true;
}
```

The optimistic pass relies on one property: `insertRecordAt` doesn't modify the
page when it returns `nullopt`. It checks space before compacting or writing.

---

## Step 1: New state on `BPlusTree`

```cpp
// guards root_page_id and height_; heap-held so BPlusTree stays movable (MakeTree returns by value)
std::unique_ptr<std::shared_mutex> root_latch_ = std::make_unique<std::shared_mutex>();
uint32_t height_ = 0;  // 0 = root is a leaf; bumped by splitRoot under exclusive root_latch_
```

The optimistic pass must write-latch the leaf *instead of* read-latching it,
since read latches can't be upgraded. So it has to know a page is a leaf before
latching it. `height_` provides that. Postgres stores a level number in each
page header instead; either works, and a member variable is less code. Taken
while holding the shared root latch, `height_` always matches the
`root_page_id` read alongside it.

## Step 2: Factor two helpers out of `findRecord`

```cpp
struct ChildRef {
    slot_id_t child_slot_in_parent;  // 2j+1; the key for this child is at 2j
    page_id_t child;                 // the page id stored in that slot
};

// internal-node search from findRecord (keys [1, n), key 0 = -inf)
ChildRef childFor(const SlottedPageView& node, const Key& key) const;

// tombstone-aware lower_bound from findRecord's leaf search
slot_id_t leafLowerBound(const SlottedPageView& leaf, const Key& key) const;

bool tryInsertIntoLeaf(WritePageGuard& leaf, const Key& key, const uint8_t* rec, uint16_t len){
    slot_id_t pos = leafLowerBound(SlottedPageView(leaf.GetData()), key);
    return SlottedPage(leaf.GetDataMut()).insertRecordAt(pos, (const char*)rec, len).has_value();
}
```

`findRecord` becomes a thin wrapper over these two, with no behavior change.

## Step 3: Optimistic pass (read-crab, write-latch only the leaf)

```cpp
bool BPlusTree::insertOptimistic(const Key& key, const uint8_t* rec, uint16_t len){
    std::shared_lock root_lock(*root_latch_);
    page_id_t pid = root_page_id;
    uint32_t levels = height_;

    if(levels == 0){  // root is the leaf
        WritePageGuard leaf = bpm_->WritePage(pid, AccessType::Index);
        root_lock.unlock();
        return tryInsertIntoLeaf(leaf, key, rec, len);
    }

    ReadPageGuard node = bpm_->ReadPage(pid, AccessType::Lookup);
    root_lock.unlock();  // root page is latched; a root split now has to wait for us
    for(uint32_t level = levels; level > 1; --level){
        page_id_t child = childFor(SlottedPageView(node.GetData()), key).child;
        node = bpm_->ReadPage(child, AccessType::Lookup);  // child latched before parent drops
    }
    page_id_t leaf_id = childFor(SlottedPageView(node.GetData()), key).child;
    WritePageGuard leaf = bpm_->WritePage(leaf_id, AccessType::Index);
    node.Drop();
    return tryInsertIntoLeaf(leaf, key, rec, len);  // false = leaf full, nothing modified
}
```

There's no "safe" pre-check; it just tries the insert. A failed insert leaves
the page untouched, so returning `false` and falling through to the
pessimistic pass is safe.

## Step 4: Pessimistic pass (write-crab, release ancestors when a child is safe)

```cpp
struct LatchedCrumb { WritePageGuard guard; slot_id_t child_slot_in_parent; };  // unused for the leaf

struct LatchedPath {
    std::unique_lock<std::shared_mutex> root_lock;   // held until the root is known safe
    std::vector<LatchedCrumb> crumbs;                 // top..bottom, unsafe suffix only
    void releaseAncestors(){                          // keep only crumbs.back()
        if(root_lock.owns_lock()) root_lock.unlock();
        for(size_t i = 0; i + 1 < crumbs.size(); ++i) crumbs[i].guard.Drop();  // top-down
        crumbs.erase(crumbs.begin(), crumbs.end() - 1);
    }
};

void BPlusTree::insertPessimistic(const Key& key, const uint8_t* rec, uint16_t len){
    LatchedPath path;
    path.root_lock = std::unique_lock(*root_latch_);
    page_id_t pid = root_page_id;
    while(true){
        WritePageGuard g = bpm_->WritePage(pid, AccessType::Index);
        SlottedPageView v(g.GetData());
        bool is_leaf = v.getPageType() == SlottedPageType::LEAF_PAGE;
        bool safe = is_leaf ? v.getTotalFreeSpace() >= len + sizeof(Slot)
                            : v.getTotalFreeSpace() >= maxPairSize();
        ChildRef next = is_leaf ? ChildRef{} : childFor(v, key);
        path.crumbs.push_back({std::move(g), next.child_slot_in_parent});
        if(safe) path.releaseAncestors();
        if(is_leaf) break;
        pid = next.child;
    }

    WritePageGuard& leaf = path.crumbs.back().guard;
    // someone may have split this leaf between our two passes
    if(tryInsertIntoLeaf(leaf, key, rec, len)) return;

    SplitResult s = splitLeaf(leaf);  // fresh right leaf, latched; separator copied out
    WritePageGuard& target = key.Compare(s.separator) >= 0 ? s.right : leaf;
    bool inserted = tryInsertIntoLeaf(target, key, rec, len);
    assert(inserted);  // kMaxRecordSize guarantees room after one split
    (void)inserted;

    insertIntoParent(path, s.separator, s.right_id);
}
```

- `maxPairSize()` is `max_key_size + sizeof(page_id_t) + 2*sizeof(Slot)`. Use
  the largest possible key size (`key_width_` for fixed-width types), not the
  current key's size, because the separator coming up from a split below isn't
  known yet.
- The leaf's "safe" check is the same space check `insertRecordAt` does, so a
  leaf judged safe always accepts the insert.

## Step 5: Splitting with latches already held

```cpp
struct SplitResult {
    page_id_t right_id;
    WritePageGuard right;               // fresh page; nobody else can reach it yet
    std::vector<uint8_t> separator_storage;
    Key separator;                      // owned copy, points into separator_storage
    slot_id_t pivot_pair;               // internal splits only
};

SplitResult splitLeaf(WritePageGuard& leaf);      // today's splitChild body, minus findRecord/parent wiring
SplitResult splitInternal(WritePageGuard& node);  // today's splitInternal body, minus parent wiring
```

Both only split one page and return. Moving the separator up to the parent is
entirely `insertIntoParent`'s job, and neither function looks anything up again.

```cpp
void BPlusTree::insertIntoParent(LatchedPath& path, const Key& sep, page_id_t right_id){
    page_id_t left_id = path.crumbs.back().guard.GetPageId();
    path.crumbs.pop_back();  // the child that just split

    if(path.crumbs.empty()){
        assert(path.root_lock.owns_lock());  // root was unsafe, so we never released it
        splitRoot(left_id, sep, right_id);   // sets root_page_id, ++height_
        return;
    }

    LatchedCrumb& parent = path.crumbs.back();
    // new pair goes right after the child that split: no key search
    slot_id_t key_slot = parent.child_slot_in_parent + 1;
    if(SlottedPageView(parent.guard.GetData()).getTotalFreeSpace() >= pairSize(sep)){
        insertPair(parent.guard, key_slot, sep, right_id);
        return;
    }

    SplitResult ps = splitInternal(parent.guard);
    slot_id_t pivot_slot = static_cast<slot_id_t>(2 * ps.pivot_pair);
    if(key_slot <= pivot_slot) insertPair(parent.guard, key_slot, sep, right_id);
    else insertPair(ps.right, key_slot - pivot_slot, sep, right_id);
    insertIntoParent(path, ps.separator, ps.right_id);  // parent is now path.back(); recurse up
}
```

- `insertPair(guard, key_slot, sep, child)` is the two `insertRecordAt` calls
  already at the end of today's `insertIntoParent`: key at `key_slot`, child at
  `key_slot + 1`.
- If the split child was the last pair in the left half
  (`key_slot == pivot_slot`), the new pair goes at the end of the left
  node. That's correct, because the separator is smaller than everything in
  the right node.

## Step 6: Knock-on changes

- **`splitRoot` must stop reading the left child.** It currently calls
  `ReadPage(left_child_id)` for a min-key, but the pessimistic path still holds
  that page's write latch, so this would self-deadlock. Since key 0 is −∞, write
  any placeholder (for example a copy of `sep`) and drop the read.
- **Sibling latches stay left to right.** `splitLeaf` latches the old right
  sibling while holding the leaf, to update its left pointer. That's safe as
  long as no code ever latches right-to-left. Nothing does today.
- **Fresh pages can't deadlock.** `NewPage()` followed by `WritePage` on a page
  id no other thread knows about can't conflict with anything.
- **Test accessors change.** `BPlusTreeTestAccess::SplitChild`,
  `SplitInternal` and `InsertIntoParent` take a `BTStack` today. The split
  tests would need to build a `LatchedPath` or call the new single-page
  `splitLeaf` / `splitInternal` directly.

---

## Problems outside `insert`

- **`get` and `remove` have the same race.** They call `findRecord`, which
  releases everything, then re-latch the leaf by page id; the leaf may have
  split in between. They should use the Step 3 descent (read-crab down, then a
  read or write latch on the leaf) and keep that guard instead of looking the
  leaf up again.
- **Pin budget.** The pessimistic pass can pin about 2h + 1 pages: the held
  path, a fresh page per split level, and a new root. `POOL_SIZE` = 5 runs out
  once the tree is about 2 levels tall.
- **Open BPM pin-count bug.** On a cache miss, `CheckedReadPage` /
  `CheckedWritePage` never set `pin_count_` to 1, so pages loaded from disk
  never become evictable. Any multi-page run dies at `num_frames` pages,
  whichever latching scheme is used.
- **`root_page_id` and `height_` aren't persisted.** That was already true of
  `root_page_id`; this adds `height_`.
