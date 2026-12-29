# ARCHIVED — `BPlusTree::findRecordLinear()`

The pre-binary-search implementation of `findRecord()`, kept only for
reference. Superseded by a binary-search `findRecord()` (itself since replaced
by `readLatchLeaf()` / `writeLatchLeaf()` plus `leafLowerBound()`) once `SlottedPage::insertRecordAt()` made physical
slot order == key order, which is what a real binary search requires.

Moved here verbatim from a comment block in `index/b_plus_tree.cpp`. It
predates the BPM migration (reads pages via `disk_manager_`) and was never
compiled.

```cpp
FindRecordMetadata BPlusTree::findRecordLinear(Key target){
    FindRecordMetadata ret{};
    BTStack bt_stack{};
	char* current_page_data = new char[PAGE_SIZE];
	disk_manager_->readPage(root_page_id, current_page_data);
	page_id_t current_page_id = root_page_id;

    // --- Path back to binary search (not implemented yet — linear scan below instead) ---
    // 1. HOW: binary search over a page needs slot POSITION to equal KEY order at all
    //    times. You can't get that by physically reordering the Slot[] array on insert,
    //    because that renumbers other entries' slot_ids — which SlottedPage promises
    //    never to do, for internal AND leaf pages alike (BTStack breadcrumbs and
    //    slot_id-as-row-handle both depend on that promise). Instead: maintain a
    //    SEPARATE small array of slot_ids in sorted-by-key order (a "logical order"
    //    index) distinct from physical slot identity. Binary search walks THIS array;
    //    each step still says "look at slot_id X," and X's physical position/identity
    //    never changes. Only the logical-order array gets reordered on insert — that's
    //    search metadata, not the records or their slot_ids.
    // 2. WHAT NEEDS TO CHANGE IN SlottedPage, AND WHY: insertRecord() would need a
    //    variant that takes a comparator (or a target sorted position) and inserts the
    //    new slot_id into that logical-order array at the right spot — a memmove of
    //    slot_id-sized entries only, not the record heap or the Slot[] array itself, so
    //    still cheap. deleteRecord() would need to remove the tombstoned slot_id from
    //    that same logical-order array (the Slot[] entry stays a tombstone, per the
    //    existing invariant — only its entry in the order array goes away). Without
    //    this, there's no sorted structure to binary search over, which is exactly why
    //    the walk below is a linear scan instead.
	while (true) {
		SlottedPage current_page(current_page_data);
		if (current_page.getPageType() == SlottedPageType::LEAF_PAGE) break;

		// BE AWARE OF SHIFTS: this used to be a binary search assuming slot order ==
		// key order. SlottedPage::insertRecord() always appends at slot_count and
		// never reorders existing slots (see insert()'s call to leaf.insertRecord,
		// which is the root cause — it appends in insertion order, not key order).
		// So slot position here was never actually guaranteed sorted by key, for
		// either page type. Linear scan for now — see the binary-search plan above.
		slot_id_t n = current_page.getSlotCount();
		slot_id_t best_slot = n;  // slot of the smallest key >= target seen so far
		slot_id_t max_slot = n;   // slot of the largest key seen so far (fallback)
		bool has_best = false, has_max = false;
		Key best_key = target;
		Key max_key = target;

		for (slot_id_t slot = 0; slot < n; slot = static_cast<slot_id_t>(slot + 2)) {
			auto [bytes, len] = current_page.getRecord(slot);
			if (len == 0) continue;  // tombstoned key slot (shouldn't happen in internal nodes, but be safe)
			Key key = extractKey(reinterpret_cast<const uint8_t*>(bytes), len);

			if (key.Compare(target) >= 0 && (!has_best || key.Compare(best_key) < 0)) {
				best_key = key;
				best_slot = slot;
				has_best = true;
			}
			if (!has_max || key.Compare(max_key) > 0) {
				max_key = key;
				max_slot = slot;
				has_max = true;
			}
		}

		// page_id follows the chosen key slot at +1.
		// If all keys < target, descend into the child with the largest key present
		// (the old "rightmost slot" fallback assumed sorted position == largest key;
		// under unsorted order we have to find that child by value instead).
		slot_id_t page_slot = has_best ? static_cast<slot_id_t>(best_slot + 1)
		                                : static_cast<slot_id_t>(max_slot + 1);
		auto [page_bytes, page_len] = current_page.getRecord(page_slot);
		page_id_t child_page_id;
		std::memcpy(&child_page_id, page_bytes, sizeof(page_id_t));
        bt_stack.push_back({current_page_id, page_slot});

		disk_manager_->readPage(child_page_id, current_page_data);
        current_page_id = child_page_id;

    }

	// Leaf binary search: every slot is a raw serialized tuple. extractKey()
	// reads the key bytes directly at schema_->GetColumn(key_col_idx_).GetOffset()
	// inside the record — no full Tuple::Deserialize, no heap allocations.
	// Caveat: Column::GetOffset() only matches the serialized layout when no
	// variable-length column precedes key_col_idx_ (Tuple::Serialize writes columns
	// sequentially with no fixed/variable split yet, and no null bitmap prefix).

    // BE AWARE OF SHIFTS: same reasoning as the internal-node walk above — leaf.
    // insertRecord() (called unconditionally in insert()) also only appends at
    // slot_count, in insertion order, so slot position here was never guaranteed to
    // track key order either. Linear scan for now — see the binary-search plan above.
	SlottedPage leaf(current_page_data);
	slot_id_t n = leaf.getSlotCount();
	slot_id_t best_slot = n;  // n means "no live slot with key >= target"
	bool has_best = false;
	Key best_key = target;

	for (slot_id_t slot = 0; slot < n; ++slot) {
		auto [bytes, len] = leaf.getRecord(slot);
		if (len == 0) continue;  // tombstoned slot
		Key key = extractKey(reinterpret_cast<const uint8_t*>(bytes), len);
		if (key.Compare(target) >= 0 && (!has_best || key.Compare(best_key) < 0)) {
			best_key = key;
			best_slot = slot;
			has_best = true;
		}
	}

	// l is the first leaf slot where key >= target (or n if none is live and in range).
	slot_id_t l = best_slot;
    ret.leaf_page = current_page_id;
    ret.leaf_slot = l;
    ret.bt_stack = std::move(bt_stack);
    delete[] current_page_data;
    return ret;
}
```
