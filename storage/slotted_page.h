#pragma once
#include "common/types.h"
#include "common/config.h"
#include "storage/page_header.h"
#include <cstdint>
#include <optional>
#include <utility>
#include <cstring>
#include <iostream>
#include <cassert>
#include <vector>
#include <algorithm>

using std::cout;

using SlottedPageType = PageType;

//TODO: slot bookkeeping and B+ tree sibling links are two different layers, but both live in
//this header. The sibling links could move to a B+ tree page header on top of this one.
struct SlottedPageHeader {
    PageHeader base;          //  0  must stay first
    uint16_t   max_slot_id;   // 24  slot bookkeeping
    uint16_t   free_space_ptr;// 26  start of the record heap, which grows down
    page_id_t  left_sibling;  // 28  B+ tree leaves
    page_id_t  right_sibling; // 32
    uint8_t    reserved[4];   // 36
};                            // 40

static_assert(sizeof(SlottedPageHeader) == 40);
static_assert(offsetof(SlottedPageHeader, base) == 0);
static_assert(std::is_standard_layout_v<SlottedPageHeader>);
static_assert(std::has_unique_object_representations_v<SlottedPageHeader>); // no padding

//need size for variable-length records (strings!!!)
struct Slot{
	uint16_t offset;
	uint16_t size; 
};

class SlottedPageView{ 
public:
    explicit SlottedPageView(const char* data_): data_(data_) {};
    std::pair<const char*, uint16_t> getRecord(slot_id_t slot_id) const;
    uint16_t getFreeSpace() const;
    uint16_t getTotalFreeSpace() const;
    // whether num_records new records totalling record_bytes fit, each with a new slot
    // (compactify() may be needed first)
    bool canFit(uint32_t record_bytes, uint16_t num_records = 1) const;
    uint16_t getSlotCount() const;
    SlottedPageType getPageType() const;
    page_id_t getRightSibling() const; 
    page_id_t getLeftSibling() const;
protected:
	const char* data() const { return data_; }
	// Internal helper to get a pointer to the header bytes
    inline const SlottedPageHeader* GetHeader() const { 
    	return reinterpret_cast<const SlottedPageHeader*>(data_);
    }
	// Returns a COPY of the slot, never a pointer: insertRecordAt() and
	// compactify() memmove the Slot[] array, so a Slot* held across either
	// would silently point at a different slot. To write a slot, use
	// SlottedPage::SetSlot().
	inline std::optional<Slot> GetSlot(slot_id_t slot_id) const {
		const SlottedPageHeader* header = GetHeader(); 
		if(slot_id >= header->max_slot_id) return std::nullopt; 
		uint16_t slot_offset = sizeof(SlottedPageHeader) + sizeof(Slot) * slot_id; 
		Slot slot;
		std::memcpy(&slot, data_ + slot_offset, sizeof(Slot));
		// cout << "Fetched slot with attributes... (offset=" << slot.offset << ",size=" << slot.size << '\n';
		return slot; 
	}
	
	bool canInsertContigious(uint16_t length, bool needs_new_slot) const; 
	uint16_t find_first_free_slot_id() const{
		const SlottedPageHeader* header = GetHeader(); 
		for(uint16_t i = 0;i < header->max_slot_id; i++){
			std::optional<Slot> slot = GetSlot(i);
			assert(slot != std::nullopt); 
			if(slot.value().offset == 0) return i; 
		}
		return header->max_slot_id;
	}
private:
    const char* data_;  // points into Page::data_[] — not owned here
};


class SlottedPage: public SlottedPageView {
public:
	explicit SlottedPage(char* data): SlottedPageView(data) {};
    void init(page_id_t page_id, SlottedPageType page_type);
    std::optional<slot_id_t> insertRecord(const char* record, uint16_t length);
    std::optional<slot_id_t> insertRecordAt(slot_id_t logical_pos, const char* record, uint16_t length);
    bool deleteRecord(slot_id_t slot_id);
	// Internal pages only: tombstones key slot 2j and child slot 2j+1.
	// Caller must compactify() before the page is visible to readers.
	bool deletePair(slot_id_t pair_idx);
	// TODO: deletePairs(first, last) — tombstone pairs [first, last) in one
	// call, for bulk removal like splitInternal's right half.
	bool updateRecord(slot_id_t slot_id, const char* record, uint16_t length);
    void compactify();
	void setLeftSibling(page_id_t left_sibling);
    void setRightSibling(page_id_t right_sibling);
private:
	// Internal helper to get a pointer to the header bytes
	char* mutableData(){ return const_cast<char*>(data()); }
	inline SlottedPageHeader* GetMutableHeader() {
        return reinterpret_cast<SlottedPageHeader*>(mutableData());
    }
	// Overwrites slot `slot_id` with `new_slot`. Counterpart to GetSlot():
	// read a copy, modify it, write it back. Returns false if out of range.
	inline bool SetSlot(slot_id_t slot_id, Slot new_slot){ 
		SlottedPageHeader* header = GetMutableHeader(); 
		if(slot_id >= header->max_slot_id) return false; 
		uint16_t slot_offset = sizeof(SlottedPageHeader) + sizeof(Slot) * slot_id; 
		std::memcpy(mutableData() + slot_offset, &new_slot, sizeof(Slot));
		return true;
	}
};

/*
 * ============================================================================
 * REFACTORING DIRECTIONS — how to make slot order match key order
 * ============================================================================
 * Problem: insertRecord() places records in insertion order (first free
 * slot), but BPlusTree's binary search and iterator need key order.
 *
 * (1) In-place sorted shift: caller passes the sorted position; the Slot[]
 *     array shifts to open a gap there.
 *     Why: smallest change that makes slot order == key order.
 * (2) Indirection array: Slot[] stays stable; a second, sorted array of
 *     slot indices carries the order.
 *     Why: slot_ids become permanent handles that outside structures can keep.
 * (3) Redirect on demand: shift like (1), but pin a slot behind a redirect
 *     stub once something outside needs a durable handle to it.
 *     Why: stable handles only for the records that need them.
 * (4) Two page contracts: HeapPage (stable slot_ids, no order) and
 *     IndexPage (sorted), sharing one slot-array primitive.
 *     Why: each page type gets an honest contract instead of one class doing both.
 * (5) Bulk sorted fill: a bulk insert for filling an empty page with
 *     records already in key order (e.g. the right half of a split).
 *     Why: avoids per-record shifting cost where it would add up.
 *
 * ----------------------------------------------------------------------------
 * TAKEN: (1), as insertRecordAt().
 * ----------------------------------------------------------------------------
 * BPlusTree computes the lower-bound position for the key; insertRecordAt()
 * either reuses the tombstone just before that position or shifts
 * Slot[pos..] up by one. Delete still tombstones rather than shifting.
 *
 * Solves: slot order == key order (ignoring tombstones), which makes
 * leafLowerBound()'s binary search valid and lets BPlusTreeIterator::Next()
 * walk a leaf in ascending order. Matches how Postgres nbtree pages behave.
 *
 * Cost: slot_id is NOT stable. An insert before an entry changes that
 * entry's slot_id, and compactify() renumbers slots too. Nothing outside the
 * page may hold a slot_id across a mutation of that page.
 *
 * ----------------------------------------------------------------------------
 * NOT TAKEN
 * ----------------------------------------------------------------------------
 *
 * (2) LOGICAL-ORDER INDIRECTION ARRAY
 *     Change: physical Slot[] stays append-only and stable (the old
 *       behavior). A second small array of slot indices, kept sorted by key,
 *       sits alongside it; binary search walks the order array instead of
 *       the physical one. Insert/delete only memmove entries within that
 *       order array.
 *     Invariant: a physical slot_id is a permanent handle for the lifetime
 *       of the page. Order comes from the second structure, not position.
 *     When it matters: only if something outside the page will store
 *       (page_id, slot_id) as a durable pointer, e.g. a secondary index
 *       pointing into these pages the way Postgres TIDs point into heap
 *       pages. No secondary indexes exist here, so today it's extra
 *       bookkeeping (another array, another indirection on every lookup)
 *       for an invariant nothing relies on.
 *
 * (3) REDIRECT-ON-DEMAND (hybrid of 1 and 2, modeled on Postgres HOT /
 *     LP_REDIRECT line pointers)
 *     Change: default to (1), with slots shifting freely. When an external
 *       structure needs a durable handle to a specific record, that slot
 *       becomes a permanent redirect stub (never moves, never reused) whose
 *       payload says "the record now lives at slot X", updated whenever the
 *       real entry moves.
 *     Invariant: slot stability is opt-in, paid for only by the records
 *       that need it.
 *     When it matters: gives (2)'s durable external pointers without (2)'s
 *       blanket overhead, but is more complex to implement and test than
 *       either. Only worth it if most records never need a durable handle
 *       and a few do.
 *
 * (4) SPLIT INTO TWO PAGE CONTRACTS — HeapPage vs IndexPage
 *     Change: factor SlottedPage into a shared "slot array + record heap"
 *       primitive with two policies on top: Heap (append / reuse first free,
 *       slot_id stable forever, no order) and Index (sorted insert via (1),
 *       slot_id not stable). Choose per page from SlottedPageType.
 *     Invariant: each page type has one distinct, honest contract.
 *     When it matters: ch1/ already has heap_organized_table.cpp and
 *       index_organized_table.cpp, so heap tables are a planned direction.
 *       The original bug was a heap policy (find_first_free_slot_id) applied
 *       to a page playing an index role; splitting the contract keeps that
 *       from recurring when a real heap table is built. insertRecord() and
 *       insertRecordAt() living side by side is the first step toward this.
 *
 * (5) BULK / APPEND-SORTED FAST PATH for BPlusTree::splitLeaf() / splitInternal()
 *     Change: an insertSortedRange()-style bulk op for filling a freshly
 *       initialized (empty) page with records already in ascending key
 *       order. On an empty page, appending in order and inserting in sorted
 *       position are the same thing, so no per-record shifting is needed.
 *     Invariant: none new. It's a fast path for a case (1) already handles.
 *     When it matters: performance only. If a split filled the new
 *       page with insertRecordAt() one record at a time, each insert could
 *       shift, making a split O(n^2). Today splitLeaf()/splitInternal() use insertRecord()
 *       (append) on the empty page, which is already O(n) per split, so this
 *       is only needed if that path changes. The per-record deleteRecord()
 *       on the old page leaves tombstones that a bulk op could also avoid.
 */
