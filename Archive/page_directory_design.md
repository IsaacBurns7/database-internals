# VPID/PPID page directory (shelved 2026-12-20)

## Why it was shelved

The directory maps page identity to physical location. It only pays off when
pages physically move (file compaction/relocation, shadow paging / copy-on-write,
Bw-tree-style mapping tables), none of which this engine does.

It does NOT fix the problems it was originally meant for:

- **Splits/merges changing a page's key range.** A split doesn't move the page,
  so VPID x still maps to PPID x and a stale thread lands on the same page.
  Fix: latch crabbing (hold the parent latch until the child is latched);
  later, B-link trees (high key + right_sibling) or Bw-tree-style latch-free trees.
- **Stale page ids held across a gap (BPlusTreeIterator between Next() calls).**
  Fix: crab across siblings, or record the page LSN and re-seek from the last
  returned key when it changes. No indirection needed.

Costs it would have added: fixed max DB size, a header scan of every page on
every open, and a translation step on every read/write.

Below are the notes and code removed from the tree, verbatim.

## From `storage/disk_manager.h`

```
     *
     * PENDING (VPID/PPID directory): PageDirectory is NOT persisted to disk —
     * it's rebuilt here, in-memory, on every open, by scanning the file:
     *   1. Walk the on-disk freelist chain (global_metadata_.freelist_head ->
     *      Freelist_Page chain) to collect the set of currently-free PPIDs.
     *      This is the existing, already-persisted mechanism — no new format.
     *   2. For every PPID in [1, next_page_id) NOT in that free set, it's a
     *      live page: pread just sizeof(SlottedPageHeader) bytes at its
     *      offset (not the full 4KB), pull (page_id, generation) out of the
     *      header (see slotted_page.h — page_id there becomes the VPID this
     *      page is bound to), and insert directory_[vpid] = {ppid, generation}.
     * No directory pages ever touch disk. Cost is one sequential header-only
     * scan of live pages per process start (boot-time rebuild, not unlike
     * fsck) — acceptable since it happens once, not per-transaction.
     * Deliberately different from the free_pages_ in-memory-only tradeoff
     * described below: losing free_pages_ on crash just leaks disk pages
     * (low stakes). Losing the directory without this rebuild path would
     * make root_page_id (a VPID) point at nothing — total tree loss, not a
     * leak — which is why this needs the self-describing-header mechanism
     * rather than being casually "in-memory only, and that's fine."
```

## From `storage/disk_manager.h`

```
     *
     * PENDING (VPID/PPID directory, see design notes at bottom of this file):
     * once PageDirectory exists, `page_id` here becomes a VPID and this
     * function translates it to a PPID via directory_.Translate() before
     * computing the offset. Signature/caller contract is unchanged — every
     * caller above DiskManager keeps passing page_id_t exactly as today.
```

## From `storage/disk_manager.h`

```
     *
     * PENDING: same VPID->PPID translation note as writePage() above.
```

## From `storage/disk_manager.h`

```
     *
     * PENDING: once PageDirectory exists, this becomes two steps — get a PPID
     * from the physical freelist (unchanged logic above), then
     * directory_.Allocate(ppid) to bind it to a fresh VPID slot and return
     * the VPID instead of the PPID.
```

## From `storage/disk_manager.h`

```
     *
     * PENDING: once PageDirectory exists, `page_id` here is a VPID —
     * directory_.Translate() it to a PPID first, directory_.Deallocate(vpid)
     * to free the VPID slot and bump its generation, then push the PPID onto
     * the existing physical freelist exactly as today.
```

## From `storage/disk_manager.h`

```
    //directory pages... 
        //fixed number of directory pages... dependent on RAM limits
        //1GB ram to allocate -> 2^30 bytes, ram 
        //page_size = 4096 -> 2^12 bytes per page, page_size
            //2^30 / 2^12 = 2^18 pages can be allocated
            //sizeof(page_id_t) = 2^2
            //directory page is VPID/PPID = 2 * sizeof(page_id_t) per allocated physical page = 2^3
            //2^21 bytes needed for ids of allocated pages for 1GB ram, 4KB page
            //2^21 / 2^12 = 2^9 directory pages needed = 
                // (2 * size_of(page_id_t) * ram) / page_size^2 = 2rs / p^2 
    //when a page is deallocated, DELETE its VPID entry, add to freelist
    //when a page is allocated, ADD VPID entry, return VPID not PPID
    //
    // DESIGN NOTES (resolved during design review, not yet implemented):
    //
    // 1. Indirection alone does NOT fix stale references — recycling a VPID slot
    //    the moment its PPID is freed just moves the ABA bug up one layer. Fix:
    //    tag each directory slot with a generation counter, bumped on every
    //    recycle. Callers that need staleness DETECTION (not just translation)
    //    capture (vpid, generation) and check it later; everyone else keeps
    //    passing bare page_id_t exactly as today (see b_plus_tree.h note near
    //    BPlusTreeIterator — that's the one live case of a cached-across-a-gap
    //    reference in this codebase right now).
    //
    // 2. Fixed directory size == fixed max DB size (2rs/p^2 above assumes a 1GB
    //    cap). Accept that cap explicitly for v1, or design for directory growth
    //    (indirect-block style) later — don't silently paper over it.
    //
    // 3. REVISED — no on-disk directory pages at all, and no chicken-and-egg
    //    fixed-physical-address problem to solve. The directory is entirely
    //    in-memory (std::vector<DirEntry>, sized per the 2rs/p^2 math above)
    //    and is thrown away and REBUILT on every open (see the constructor's
    //    doc comment above for the exact algorithm: walk the persisted
    //    freelist chain to get free PPIDs, then pread just the header of
    //    every other PPID to recover its (vpid, generation)). This only works
    //    because SlottedPageHeader::page_id (slotted_page.h) already makes
    //    every live page self-describing — see the note there. Freelist_Page
    //    deliberately does NOT need the same treatment (see freelist_page.h)
    //    since the chain walk in step 1 already accounts for every free PPID.
    //
    // 4. Because of (3), directory writes cost nothing extra on the hot path:
    //    a page's own (vpid, generation) rides along inside the write you're
    //    already doing when you write that page's header (SlottedPage::init()
    //    et al.) — no separate directory I/O, no extra fsync, unlike what an
    //    on-disk directory would have required.
    //
    // 5. VPID recycling needs its own free-slot tracker, separate from the
    //    existing PPID freelist (freelist_head/Freelist_Page above). Since
    //    directory slots are a fixed-size array, an in-memory free-index stack
    //    is a better fit than reusing the chained Freelist_Page format.
    //
    // 6. New class, not bolted directly into DiskManager: PageDirectory, owned
    //    by DiskManager (member, like global_metadata_). allocatePage()/
    //    deallocatePage()/readPage()/writePage() keep their current signatures
    //    (still page_id_t in/out) — internally they translate VPID->PPID via
    //    the directory before touching pread/pwrite. Nothing above DiskManager
    //    (BufferPoolManager, BPlusTree) needs to change.
```

## From `storage/disk_manager.cpp`

```
	// PENDING (VPID/PPID directory — see disk_manager.h): the directory rebuild
	// scan goes here, after global_metadata_ is known-good (need next_page_id
	// and freelist_head to walk the file). Algorithm: walk the freelist chain
	// rooted at global_metadata_.freelist_head to collect free PPIDs, then for
	// every PPID in [1, next_page_id) not in that set, pread its
	// SlottedPageHeader-sized prefix and populate directory_[header.page_id]
	// = {ppid, header.generation}. Skipped entirely on brand-new files (st_size
	// == 0 branch above) since there's nothing to scan yet.
```

## From `storage/disk_manager.cpp`

```
// PENDING (VPID/PPID directory): everything below allocates/returns a PPID
// directly. Once PageDirectory exists, wrap this whole function's result:
// `page_id_t ppid = /* this function's current body, unchanged */;
//  return directory_.Allocate(ppid);` — directory_.Allocate() binds ppid to
// a fresh (or recycled) VPID, bumps that slot's generation, and it's the
// VPID that gets returned to the caller instead of ppid.
```

## From `storage/disk_manager.cpp`

```
// PENDING (VPID/PPID directory): `page_id` here will be a VPID, not a PPID.
// Add at the top: `page_id_t page_id = directory_.Translate(vpid);
// directory_.Deallocate(vpid);` (translate first, then free the VPID slot —
// deallocating bumps its generation, which is what makes a stale cached vpid
// detectable later) — then the rest of this function's body runs unchanged,
// pushing the PPID onto the physical freelist exactly as today.
```

## From `storage/freelist_page.h`

```
// PENDING (VPID/PPID directory, see storage/disk_manager.h design notes):
// unlike SlottedPageHeader, this struct deliberately does NOT get a VPID/
// generation field. The directory rebuild-on-startup scan needs to tell
// "free PPID" apart from "live PPID with a VPID bound to it" — it does that
// by walking THIS chain first (rooted at global_metadata_.freelist_head,
// already persisted) to collect the full set of free PPIDs, then treating
// every PPID not in that set as live. So a free page's own bytes never need
// to self-describe; membership in this chain already is the free/live signal.
```

## From `storage/slotted_page.h`

```
	// PENDING (VPID/PPID directory, see storage/disk_manager.h design notes):
	// this is what makes a page "self-describing" and is the whole reason
	// DiskManager can rebuild its VPID->PPID directory by scanning the file
	// on startup instead of persisting the directory itself — page_id here
	// is what gets read back out during that scan. Under the directory
	// design, page_id semantically becomes the page's VPID (stable identity)
	// rather than tracking its physical offset. Also needs a `uint32_t
	// generation` field added alongside it (bumped whenever this page's VPID
	// slot gets recycled) so the rebuilt directory can detect stale cached
	// references — see BPlusTreeIterator's note in b_plus_tree.h for the one
	// place in this codebase that would consume it. No spare bytes left in
	// `padding` for it (need 4, have 3) — this grows the struct.
```

## From `index/b_plus_tree.h`

```
// PENDING (VPID/PPID directory, see storage/disk_manager.h design notes):
// Breadcrumb::page_id does NOT need to become (page_id, generation). It's
// only ever held from findRecord() down through the same synchronous
// call that consumes bt_stack (insert/remove/splitChild/insertIntoParent) —
// never cached across a gap where something else could deallocate the page
// out from under it. Contrast with BPlusTreeIterator::page_id_ below, which
// IS held across caller-controlled gaps (separate Next() calls) and is the
// one place in this file the generation-check machinery would actually apply.
	//I WONDER HOW THIS IS SOLVED BY POSTGRES?
```

## From `index/b_plus_tree.h`

```
	// PENDING (VPID/PPID directory): stays a bare page_id_t (VPID once the
	// directory lands) — same reasoning as Breadcrumb above. root_page_id is
	// re-read fresh at the top of every findRecord() walk, never trusted
	// across a gap, so no generation tag needed here either.
```

## From `index/b_plus_tree.h`

```
            // NOTE: `right` is a page_id read out of an on-disk sibling pointer and
            // dereferenced below with no check that it's still the same logical page —
            // e.g. a remove()-triggered merge running while this iterator is alive
            // could deallocate `right` and have it recycled for something else before
            // we get here. This is the concrete stale-physical-page-id case behind the
            // VPID/PPID directory design in disk_manager.h. Once DiskManager exposes
            // getGeneration()/isStillValid(), this iterator should capture a generation
            // per page (see page_id_ below) and validate `right` against it here rather
            // than trusting it blindly. Not yet implemented — today's single-threaded,
            // non-interleaved usage happens to avoid triggering it.
```

## From `index/b_plus_tree.cpp`

```
// PENDING (VPID/PPID directory, see storage/disk_manager.h design notes):
// every page_id_t in this file (root_page_id, child_page_id, bt_stack
// entries, disk_manager_->readPage/writePage calls throughout this whole
// file) is unaffected by that design and needs NO changes here. They all
// stay opaque page_id_t handles passed straight through to disk_manager_;
// once DiskManager starts treating them as VPIDs and translating to PPIDs
// internally, this file doesn't need to know or care. The one exception is
// BPlusTreeIterator (b_plus_tree.h), which caches a page_id_ ACROSS separate
// Next() calls rather than within one synchronous walk like everything here —
// see its note for why that's the one place generation-checking would apply.
    //why would this walk be synchronous?
    //why couldnt it be the case that you read page_id, then a merge + split (deallocate->reallocate) happens, within the same actual VPID
        //now your reference to the VPID is still stale... 
        //it seems like the only way to fix this is to tell the disk manager that you have a reference to a certain page, 
            //and to only allow pages to be deallocated once all references (through a semaphore) have been closed
            //perhaps schedule deallocation... ? 
            //if this was the case, could we skip the page dir and just use physical page ids again, and keep 
            //write and read guards over the page ??
                //how does mvcc allow 1 writer, many readers to access the same page while allowing something like findRecord 
                //to actually work...?
    //more than anything, im just confused why the pages that this function is walking through are expected to not
    //be shifting sands in a multithreaded system... ?
    //
    // ANSWERING THE ABOVE:
    //
    // "synchronous" above meant "single-threaded, no yield point" — nothing
    // else gets to run between reading child_page_id and dereferencing it,
    // because nothing else is running at all. That claim is TRUE today and
    // FALSE the instant a second thread exists. You're right to push on it:
    // it was never a property of findRecord()'s logic, just a property of
    // this codebase not having concurrency yet (see the "will implement
    // latch crabbing for concurrency" note on the BPlusTree class above).
    //
    // Your race is real: thread A reads child_page_id=X from the parent,
    // thread B's remove()-triggered merge deallocates X and its VPID gets
    // recycled for an unrelated page, thread A then calls
    // disk_manager_->readPage(X, ...) and silently gets the wrong subtree.
    // Generation tags (as sketched in disk_manager.h) do NOT fix this case,
    // and it's worth being precise about why: a generation check only works
    // if you capture "the generation at the moment this pointer was
    // published" and compare it right before dereferencing. But
    // child_page_id here is a raw 4-byte page_id_t sitting in the parent's
    // on-disk slot — there's no generation stored alongside it to capture in
    // the first place, and by the time findRecord() gets around to checking
    // one, thread B's race may have already resolved. Generation tags are an
    // optimistic, AFTER-THE-FACT detector for references held across a gap
    // where the holder is willing to retry (BPlusTreeIterator's Next() can
    // re-seek — see its note). They were never meant to protect an in-flight
    // dereference like this one.
    //
    // What actually fixes this race is what you already landed on:
    // pin/refcount the page for the duration anything might dereference it,
    // and don't let DiskManager free a page while its pin count is nonzero
    // ("scheduled deallocation" is exactly right — defer the free until the
    // last pin drops). This isn't hypothetical machinery to invent from
    // scratch: FrameHeader::pin_count_ (buffer/buffer_pool_manager.h) already
    // exists for exactly this purpose in the buffer pool. What's missing is
    // wiring it so DiskManager::deallocatePage()/the merge path refuses (or
    // defers) freeing a page whose pin count is still nonzero, and so
    // findRecord() pins child_page_id BEFORE releasing its pin on the parent
    // (hand-over-hand / "latch crabbing" — pin the child, then unpin the
    // parent, never the reverse order) instead of pinning nothing at all
    // during the walk, as it does today.
    //
    // And yes — for THIS specific bug, pinning makes the VPID/PPID directory
    // unnecessary: if a page can never be deallocated while anyone holds a
    // pin on it, raw PPIDs are just as safe as VPIDs, pinned or not. The
    // directory earns its keep for a DIFFERENT, adjacent problem: references
    // that are deliberately held ACROSS a gap where continuously holding a
    // pin would be impractical (BPlusTreeIterator sitting idle between
    // Next() calls — pinning a frame across arbitrary caller-controlled
    // pauses risks starving the buffer pool) — there, generation-tag-and-
    // retry is the fallback precisely because pinning isn't an option. Pin
    // ing and generation-tagging are complementary, not competing, fixes:
    // pin for synchronous in-flight dereferences (this function), generation
    // for asynchronous cross-gap references (the iterator). The directory
    // also incidentally buys page relocation/compaction, which pinning alone
    // never would.
    //
    // On MVCC specifically: it's a third, different strategy from both of
    // the above — not "block recycling while referenced" (pinning) and not
    // "detect recycling after the fact" (generation tags), but "never
    // recycle a version any active reader's snapshot could still need."
    // Writers create new physical copies instead of mutating in place;
    // readers keep walking the version that was current as of their
    // snapshot; old versions only get reclaimed once no live snapshot could
    // possibly still reach them (Postgres ties this to the oldest active
    // transaction's xmin horizon and reclaims via VACUUM; LMDB tracks the
    // oldest open reader transaction the same way). That sidesteps needing
    // latch crabbing for readers entirely, at the cost of real machinery
    // this codebase doesn't have yet (transaction IDs, snapshots, deferred
    // GC). Given latch crabbing is already the stated direction here, that's
    // the (a)-pin/refcount path, not the (c)-MVCC path — worth knowing MVCC
    // exists as an alternative, not necessarily worth building instead.
```

## From `storage/page_directory.h (whole file, deleted)`

```
// storage/page_directory.h
struct DirectoryEntry {
    page_id_t physical_id;   // PPID this VPID currently maps to; INVALID_PAGE_ID if slot is free
    uint32_t  generation;    // bumped every time this slot is recycled
};

class PageDirectory {
public:
    explicit PageDirectory(size_t num_slots);

    page_id_t Allocate(page_id_t physical_id);   // pop a free slot (or bump high-water mark), bind it, bump generation, return VPID
    void Deallocate(page_id_t vpid);             // clear mapping, bump generation, push vpid onto free_slots_
    page_id_t Translate(page_id_t vpid) const;   // VPID -> PPID; throws if vpid is unbound

    uint32_t GetGeneration(page_id_t vpid) const;
    bool IsValid(page_id_t vpid, uint32_t expected_generation) const;

private:
    std::vector<DirectoryEntry> entries_;   // in-memory, sized to num_slots — same reasoning as your 2rs/p^2 math
    std::vector<page_id_t> free_slots_;     // in-memory stack of recyclable VPIDs
    page_id_t next_vpid_ = 0;               // high-water mark, mirrors GlobalMetadata::next_page_id
};
```
