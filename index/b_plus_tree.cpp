#include "index/b_plus_tree.h"
#include "storage/slotted_page.h"
#include "type/schema.h"

#include <cassert>
#include <cstdlib>
#include <cstring>

/*
Extracts the key from the record by utilizing internal schema_, key_type_id_, key_col_idx_, and key_width_  
Reads the key bytes directly at schema_->GetColumn(key_col_idx_).GetOffset()
inside the raw serialized tuple — no full Tuple::Deserialize, no heap allocations.
Caveat: Column::GetOffset() only matches the serialized layout when no
variable-length column precedes key_col_idx_ (Tuple::Serialize writes columns
sequentially with no fixed/variable split yet, and no null bitmap prefix).
*/
Key BPlusTree::extractKey(const uint8_t *record, uint16_t len) const {
	if (record == nullptr || len == 0) {
		return Key::FromBytes(key_type_id_, key_width_, reinterpret_cast<const uint8_t *>(""), 0);
	}

	// TODO: Tuple::Serialize() must write columns with a fixed/variable split,
	// and a null bitmap. Until then GetOffset() is wrong whenever a
	// variable-length column precedes the key column, so refuse that layout.
	for (uint32_t i = 0; i < key_col_idx_; ++i) {
		if (schema_->GetColumn(i).IsVariableLength()) assert(false);
	}

	const uint32_t key_offset = schema_->GetColumn(key_col_idx_).GetOffset();
	const uint16_t offset = key_offset <= len ? static_cast<uint16_t>(key_offset) : len;
	const uint8_t *key_start = record + offset;
	const uint16_t remaining = static_cast<uint16_t>(len - offset);

    //test this later, for now just dont fucking use varchar as a key...
	if (key_type_id_ == TypeId::VARCHAR) {
		if (remaining < sizeof(uint16_t)) {
			return Key::FromBytes(key_type_id_, key_width_, key_start, remaining);
		}
		uint16_t varchar_len = 0;
		std::memcpy(&varchar_len, key_start, sizeof(uint16_t));
		const uint16_t key_len = static_cast<uint16_t>(sizeof(uint16_t) + varchar_len);
		const uint16_t clamped_len = key_len <= remaining ? key_len : remaining;
		return Key::FromBytes(key_type_id_, key_width_, key_start, clamped_len);
	}

	const uint16_t key_len = key_width_ <= remaining ? key_width_ : remaining;
	return Key::FromBytes(key_type_id_, key_width_, key_start, key_len);
}

//internal nodes never hold dead slots: deletion is deletePair() + compactify()
//oh shoot i forgot about the btstack...

// internal-node search: keys [1, n), key 0 = -inf
//   slot 2*j holds key j, slot 2*j+1 holds child page_id, where all keys in child >= key j
BPlusTree::ChildRef BPlusTree::childFor(const SlottedPageView& node, const Key& key) const {
	// lo = first key index > key; floor child = lo - 1
	slot_id_t n = node.getSlotCount();
	slot_id_t num_keys = static_cast<slot_id_t>(n / 2);
	slot_id_t lo = 1, hi = num_keys;
	while (lo < hi) {
		slot_id_t mid = static_cast<slot_id_t>(lo + (hi - lo) / 2);
		auto [bytes, len] = node.getRecord(static_cast<slot_id_t>(mid * 2));
		assert(len != 0 && "dead key slot in internal node");
		Key mid_key = extractKey(reinterpret_cast<const uint8_t*>(bytes), len);
		if (mid_key.Compare(key) <= 0) lo = static_cast<slot_id_t>(mid + 1);
		else hi = mid;
	}

	slot_id_t floor_idx = static_cast<slot_id_t>(lo - 1);  // lo >= 1
	slot_id_t page_slot = static_cast<slot_id_t>(floor_idx * 2 + 1);

	auto [page_bytes, page_len] = node.getRecord(page_slot);
	assert(page_len != 0 && "dead child slot in internal node");
	page_id_t child_page_id;
	std::memcpy(&child_page_id, page_bytes, sizeof(page_id_t));
	return {page_slot, child_page_id};
}

// first live leaf slot where key >= target (or n if none).
// Leaf slots can be tombstoned (see index/leaf_search_tombstones.md).
slot_id_t BPlusTree::leafLowerBound(const SlottedPageView& leaf, const Key& key) const {
	slot_id_t n = leaf.getSlotCount();
	slot_id_t lo = 0, hi = n;
	slot_id_t best = n;  // n means "no live match found yet"
	while (lo < hi) {
		slot_id_t mid = static_cast<slot_id_t>(lo + (hi - lo) / 2);
		// probing for first live slot at or after mid. A long run of
		// tombstones makes this linear, so worst case degrades to O(n).
		slot_id_t probe = mid;
		auto rec = leaf.getRecord(probe);
		while (rec.second == 0 && probe + 1 < hi) {
			probe = static_cast<slot_id_t>(probe + 1);
			rec = leaf.getRecord(probe);
		}
		if (rec.second == 0) {
			hi = mid;  // [mid, hi) is entirely dead — answer lies left of mid
			continue;
		}
		Key probe_key = extractKey(reinterpret_cast<const uint8_t*>(rec.first), rec.second);
		if (probe_key.Compare(key) < 0) {
			lo = static_cast<slot_id_t>(probe + 1);
		} else {
			best = probe;
			hi = mid;
		}
	}
	return (best < n) ? best : lo;
}

//returns first leaf slot where key >= target
FindRecordMetadata BPlusTree::findRecord(Key target){
    FindRecordMetadata ret{};
    BTStack bt_stack{};
	// TODO(root latch): read root_page_id under shared root_latch_, drop it once the root page is latched
	page_id_t current_page_id = root_page_id;
	// current_page_data is a view into guard's frame: re-point it whenever guard moves
	ReadPageGuard guard = bpm_->ReadPage(current_page_id, AccessType::Lookup);
	SlottedPageView current_page_data(guard.GetData());
	while (current_page_data.getPageType() != SlottedPageType::LEAF_PAGE) {
		ChildRef next = childFor(current_page_data, target);
        bt_stack.push_back({current_page_id, next.child_slot_in_parent});

		// Latch the child before releasing the parent: the move-assign below
		// constructs the child's guard first, then drops the parent's.
		guard = bpm_->ReadPage(next.child, AccessType::Lookup);
		current_page_data = SlottedPageView(guard.GetData());
        current_page_id = next.child;
    }

    ret.leaf_page = current_page_id;
    ret.leaf_slot = leafLowerBound(current_page_data, target);
    ret.bt_stack = std::move(bt_stack);
    return ret;
}

// Largest record insert() accepts: a quarter of a page's usable space, so a
// full leaf always holds >= 4 records and a split always frees enough room.
static constexpr uint16_t kMaxRecordSize =
    static_cast<uint16_t>((PAGE_SIZE - sizeof(SlottedPageHeader)) / 4 - sizeof(Slot));

//returns false if the record is larger than kMaxRecordSize
bool BPlusTree::insert(uint8_t* record, uint16_t len){
    if(len > kMaxRecordSize) return false;
	Key key = extractKey(record, len);
    // Each failed attempt splits the target leaf, which strictly shrinks the
    // leaf the key routes to, so this terminates.
    while(true){
        FindRecordMetadata find_record_metadata = findRecord(key);
        std::optional<slot_id_t> first_available_slot;
        {
            WritePageGuard guard = bpm_->WritePage(find_record_metadata.leaf_page, AccessType::Index);
            SlottedPage leaf(guard.GetDataMut());
            
            // insertRecordAt() tries compaction internally, keeping track of leaf_slot's new pos
            // A nullopt back from insertRecordAt() is the split case.
            first_available_slot =
                leaf.insertRecordAt(find_record_metadata.leaf_slot, (const char*)record, len);
        }
        if(first_available_slot.has_value()) return true;
        // guard released above: splitChild() re-latches this leaf via findRecord().
        // Then retry from the root: the key may now belong in the new right leaf.
        splitChild(find_record_metadata.bt_stack, key);
    }
}

//returns false if the record is larger than kMaxRecordSize
bool BPlusTree::concurrentInsert(uint8_t* record, uint16_t len){
    if(len > kMaxRecordSize) return false;
    Key key = extractKey(record, len);
    if(insertOptimistic(key, record, len)) return true;  // common case: no split
    insertPessimistic(key, record, len);                  // rare: hold unsafe ancestors
    return true;
}

// false = leaf full, page left unmodified (insertRecordAt checks space before writing)
bool BPlusTree::tryInsertIntoLeaf(WritePageGuard& leaf, const Key& key, const uint8_t* rec, uint16_t len){
    slot_id_t pos = leafLowerBound(SlottedPageView(leaf.GetData()), key);
    return SlottedPage(leaf.GetDataMut())
        .insertRecordAt(pos, reinterpret_cast<const char*>(rec), len).has_value();
}

// read-crab down, write-latch only the leaf (latch_crabbing.md Step 3)
bool BPlusTree::insertOptimistic(const Key& key, const uint8_t* rec, uint16_t len){
    std::shared_lock root_lock(*root_latch_);
    page_id_t pid = root_page_id;
    uint32_t levels = height_;

    // guard ctors latch the page, so the root is latched before root_lock drops
    if(levels == 0){  // root is the leaf
        WritePageGuard leaf = bpm_->WritePage(pid, AccessType::Index);
        root_lock.unlock();
        return tryInsertIntoLeaf(leaf, key, rec, len);
    }

    ReadPageGuard node = bpm_->ReadPage(pid, AccessType::Lookup);
    root_lock.unlock();
    for(uint32_t level = levels; level > 1; --level){
        page_id_t child = childFor(SlottedPageView(node.GetData()), key).child;
        node = bpm_->ReadPage(child, AccessType::Lookup);  // child latched before parent drops
    }
    page_id_t leaf_id = childFor(SlottedPageView(node.GetData()), key).child;
    WritePageGuard leaf = bpm_->WritePage(leaf_id, AccessType::Index);
    node.Drop();
    return tryInsertIntoLeaf(leaf, key, rec, len);
}

// Use the largest possible key, not this insert's: the separator coming up from a split
// below isn't known yet. VARCHAR keys are bounded only by the record size.
uint16_t BPlusTree::maxPairSize() const {
    uint16_t max_key = key_type_id_ == TypeId::VARCHAR ? kMaxRecordSize : key_width_;
    return static_cast<uint16_t>(max_key + sizeof(page_id_t) + 2 * sizeof(Slot));
}

// write-crab down, release ancestors when a child is safe (latch_crabbing.md Step 4)
// TODO: "safe" checks (leaf: len + sizeof(Slot), internal: maxPairSize()) duplicate
//   insertRecordAt's space check; expose a SlottedPage::canFit(len) and use it for both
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
    // the leaf may have gained room since the optimistic pass
    if(tryInsertIntoLeaf(leaf, key, rec, len)) return;

    SplitResult s = splitLeaf(leaf);  // fresh right leaf, latched; separator copied out
    WritePageGuard& target = key.Compare(s.separator) >= 0 ? s.right : leaf;
    bool inserted = tryInsertIntoLeaf(target, key, rec, len);
    assert(inserted);  // kMaxRecordSize guarantees room after one split
    (void)inserted;

    insertIntoParent(path, s.separator, s.right_id);
}

//returns whether or not it successfully deleted
// TODO(root latch): findRecord+re-latch race; switch to Step 3 descent under shared root_latch_
bool BPlusTree::remove(Key key){
//this can be a function (internal)
	FindRecordMetadata find_record_metadata = findRecord(key);
    WritePageGuard guard = bpm_->WritePage(find_record_metadata.leaf_page, AccessType::Index);

//this can be a function (internal)
    // read through a view first so a miss doesn't mark the page dirty
    SlottedPageView view(guard.GetData());
    auto [bytes,len] = view.getRecord(find_record_metadata.leaf_slot);
    Key found_key = extractKey((const uint8_t*)bytes, len);
    if(key.Compare(found_key)){ //if keys are equal, returns 1, -1 -> coalesces to true
        return false;
    }
    SlottedPage leaf(guard.GetDataMut());
    bool ret = leaf.deleteRecord(find_record_metadata.leaf_slot);
    //LATER
        //if this + right sibling (via sibling pointer) can fit in one page, merge
            //not so sure if this is a good idea??
            //PLUS!!!! merge updates ancestral keys via BTStack
	return ret;
}

//returns record that matches target. Caller owns the returned buffer and
//must delete[] it — the page guard is released before this function returns,
//so the record can't be handed back as a pointer into the frame (unlike the
//iterator, which keeps its own page copy alive for its whole lifetime).
// TODO(root latch): findRecord+re-latch race; switch to Step 3 descent under shared root_latch_
std::pair<uint8_t*, uint16_t> BPlusTree::get(Key target){
 //this can be a function (internal)
	FindRecordMetadata find_record_metadata = findRecord(target);
    ReadPageGuard guard = bpm_->ReadPage(find_record_metadata.leaf_page, AccessType::Lookup);
    SlottedPageView leaf(guard.GetData());

//this can be a function (internal)
    auto [bytes,len] = leaf.getRecord(find_record_metadata.leaf_slot);
    Key found_key = extractKey((const uint8_t*)bytes, len);
    if(target.Compare(found_key)){ //if keys are equal, returns 1, -1 -> coalesces to true
        return {nullptr, 0};
    }

    uint8_t* record_copy = new uint8_t[len];
    std::memcpy(record_copy, bytes, len);
    return {record_copy, len};
}

//returns iterator that goes from start to end via Next() 
// TODO(root latch): starting descent goes through findRecord; needs shared root_latch_
BPlusTreeIterator BPlusTree::scan(Key start, Key end){
    FindRecordMetadata start_data = findRecord(start);
    BPlusTreeIterator iterator{this, start_data.leaf_page, start_data.leaf_slot, end};
	return iterator; 
}

// Key doesn't own its bytes. Copies them into `storage` so the key outlives
// the page guard it was read through.
static Key ownedKey(const Key& key, std::vector<uint8_t>& storage, TypeId type_id, uint8_t width){
    storage.assign(key.GetData(), key.GetData() + key.GetSize());
    return Key::FromBytes(type_id, width, storage.data(), key.GetSize());
}


//take child, split into two.
//remember to add/update key stuff to parent node (strict min-key) via BTStack
//by god does this need to be simpler...
//
// KEY PROMOTION vs KEY COPY-UP, and WHY they differ between leaf and internal splits:
//   - Leaf split: the pivot's key is COPIED up into the parent as the new separator.
//     The leaf keeps its own copy too, because leaf slots are real data (this is an
//     IOT — the leaf IS the row), and that row still needs to exist and be found by
//     its own key after the split. Nothing is "spent" by using it as a separator.
//   - Internal split: the middle key is PROMOTED, not copied — it moves up into the
//     grandparent and does NOT remain in either resulting internal node. Internal
//     keys aren't data, they're pure routing information: under strict min-key, a
//     key at slot i asserts "everything reachable through the following child
//     pointer has key >= this value." If that key were left behind in a child after
//     also being promoted, both the parent and the child would claim to be the
//     authoritative min-key for the same subtree pointer — and after the split, the
//     child pointer that key used to gate no longer even lives in that node. So for
//     internal nodes the key has to be moved, not duplicated, to keep the invariant
//     single-sourced. (This is also why splitChild probably wants to become
//     splitLeaf/splitInternal rather than one function branching on page type.)
page_id_t BPlusTree::splitChild(BTStack bt_stack, Key child){
    FindRecordMetadata child_metadata = findRecord(child);
    page_id_t fresh_page_id = bpm_->NewPage();
    WritePageGuard child_guard = bpm_->WritePage(child_metadata.leaf_page, AccessType::Index);
    WritePageGuard new_guard = bpm_->WritePage(fresh_page_id, AccessType::Index);
	//pick a pivot record in the child - the midpoint is a good heuristic
        //options: 
            //pick midpoint and walk forward till you hit a live slot
            //any others?
    SlottedPage child_page(child_guard.GetDataMut());
    slot_id_t slot_count = child_page.getSlotCount();
    slot_id_t pivot = slot_count / 2;
    auto rec = child_page.getRecord(pivot);
    while(rec.second == 0){ //rec.second is len
        pivot++; 
        rec = child_page.getRecord(pivot);
    }
	//make right sibling of child newly allocated page
    page_id_t right_sibling_id = child_page.getRightSibling();
    child_page.setRightSibling(fresh_page_id);

    //move [pivot, end] into new right sibling
        //TODO: Modify SlottedPage to allow bulk-move
    SlottedPage new_page(new_guard.GetDataMut());
    new_page.init(fresh_page_id, SlottedPageType::LEAF_PAGE);
    new_page.setLeftSibling(child_metadata.leaf_page);
    new_page.setRightSibling(right_sibling_id);
    for(slot_id_t slot = pivot; slot < slot_count; ++slot){
        auto [bytes, len] = child_page.getRecord(slot);
        if(len == 0) continue;
        new_page.insertRecord(bytes, len);
        child_page.deleteRecord(slot);
    }
    child_page.compactify();

    // Deriving the new separator: the pivot's key was COPIED into new_page
    // (see the KEY PROMOTION vs KEY COPY-UP comment above), so a stable copy
    // of it lives at new_page slot 0. Copied out of the frame because
    // new_guard is dropped before the key is used.
    auto [pivot_bytes, pivot_len] = new_page.getRecord(0);
    std::vector<uint8_t> pivot_storage;
    Key pivot_key = ownedKey(extractKey(reinterpret_cast<const uint8_t*>(pivot_bytes), pivot_len),
                             pivot_storage, key_type_id_, key_width_);

    // The old right sibling (if any) now has fresh_page_id as its left
    // neighbor instead of child_metadata.leaf_page.
    if(right_sibling_id != INVALID_PAGE_ID){
        WritePageGuard right_guard = bpm_->WritePage(right_sibling_id, AccessType::Index);
        SlottedPage right_sibling(right_guard.GetDataMut());
        right_sibling.setLeftSibling(fresh_page_id);
    }

    // Release both before splitRoot()/insertIntoParent(): splitRoot()
    // re-latches child_metadata.leaf_page (as left_child_id).
    child_guard.Drop();
    new_guard.Drop();

    if(bt_stack.empty()){
        // child_metadata.leaf_page had no parent — it WAS the root. Build a
        // fresh internal root over {it, fresh_page_id} instead of inserting
        // a separator into a parent that doesn't exist. See splitRoot().
        splitRoot(child_metadata.leaf_page, pivot_key, fresh_page_id);
    } else {
        insertIntoParent(bt_stack, pivot_key, fresh_page_id);
    }

    return fresh_page_id;
}



// Splits an internal node, mirroring splitChild()'s shape:
//   - splitChild locates its leaf via findRecord(child) because findRecord()
//     naturally walks down TO a leaf. That trick doesn't work here — findRecord()
//     always descends past internal nodes, it can never stop at one. The node
//     being split is already known without it: it's the one the caller is
//     splitting because inserting into it failed, i.e. bt_stack.back().page_id.
//     So `internal` goes unused, same as `child` in splitChild is only ever
//     used for that same lookup and nothing else.
//   - Layout is uniform (key, child) pairs (slot 2j/2j+1). Key 0 is stored
//     but treated as -inf for routing (see findRecord()). That means, unlike the leaf-split
//     comment above about promotion vs copy-up: under THIS layout the pivot
//     pair's key is copied up to the parent as the new separator (once the
//     ancestor-update loop below is filled in) but ALSO travels with its
//     child into the new right node, exactly like splitChild's leaf pivot.
//     Nothing is "spent" — the redundancy is the whole point of this layout.
//   - pivot is chosen key-index-first (num_keys/2) then doubled to land on a
//     slot boundary, so it always lands exactly on a (key, child) pair —
//     never splits one down the middle. No tombstone-walk like splitChild's
//     leaf pivot needs: internal pages delete only via deletePair() followed
//     by compactify(), so no dead slots outlive a mutation.
//   - internal nodes don't participate in sibling-linked range scans (only
//     leaves do), so no left/right sibling bookkeeping — SlottedPage::init()
//     already defaults both to INVALID_PAGE_ID.
page_id_t BPlusTree::splitInternal(BTStack bt_stack, Key internal){
    page_id_t node_page_id = bt_stack.back().page_id;
    page_id_t fresh_page_id = bpm_->NewPage();
    WritePageGuard node_guard = bpm_->WritePage(node_page_id, AccessType::Index);
    WritePageGuard new_guard = bpm_->WritePage(fresh_page_id, AccessType::Index);

    SlottedPage node_page(node_guard.GetDataMut());
    slot_id_t slot_count = node_page.getSlotCount();       // n = 2 * num_keys
    slot_id_t num_keys = static_cast<slot_id_t>(slot_count / 2);
    slot_id_t pivot_key = static_cast<slot_id_t>(num_keys / 2);
    slot_id_t pivot = static_cast<slot_id_t>(pivot_key * 2); // always pair-aligned

    SlottedPage new_page(new_guard.GetDataMut());
    new_page.init(fresh_page_id, SlottedPageType::INTERNAL_PAGE);

    //move [pivot, end] into new right node — same loop shape as splitChild,
    //just without sibling-pointer bookkeeping
    for(slot_id_t slot = pivot; slot < slot_count; ++slot){
        auto [bytes, len] = node_page.getRecord(slot);
        new_page.insertRecord(bytes, len);
    }
    for(slot_id_t j = pivot_key; j < num_keys; ++j){
        bool deleted = node_page.deletePair(j);
        assert(deleted);
        (void)deleted;
    }
    node_page.compactify();

    // Pivot pair is copied up, not promoted (see the comment above this
    // function) — it also travels with its child into new_page, landing at
    // new_page's own slot 0. Copied out of the frame: new_guard drops below.
    auto [separator_bytes, separator_len] = new_page.getRecord(0);
    std::vector<uint8_t> separator_storage;
    Key separator_key = ownedKey(extractKey(reinterpret_cast<const uint8_t*>(separator_bytes), separator_len),
                                 separator_storage, key_type_id_, key_width_);

    // Release before splitRoot()/insertIntoParent() — splitRoot() re-latches
    // node_page_id (as left_child_id) to derive the left subtree's min-key.
    node_guard.Drop();
    new_guard.Drop();

    BTStack parent_stack = bt_stack;
    parent_stack.pop_back(); // node_page_id's own parent, one level up from node_page_id itself
    if(parent_stack.empty()){
        // node_page_id had no parent — it WAS the root.
        splitRoot(node_page_id, separator_key, fresh_page_id);
    } else {
        insertIntoParent(parent_stack, separator_key, fresh_page_id);
    }

    return fresh_page_id;
}

// Called once the node that just split (leaf or internal) turns out to have
// had no parent — bt_stack was empty, meaning that node WAS root_page_id.
// Builds a fresh two-child internal root over {left_child_id, right_child_id}
// and repoints the tree at it.
//
// The new root's key 0 is -inf for routing, so its value doesn't matter;
// left_child_id's slot-0 key is stored there as a placeholder.
page_id_t BPlusTree::splitRoot(page_id_t left_child_id, Key separator_key, page_id_t right_child_id){
    // left_guard stays held until new_root is written: left_min_key points into it
    ReadPageGuard left_guard = bpm_->ReadPage(left_child_id, AccessType::Index);
    SlottedPageView left_page(left_guard.GetData());
    auto [min_bytes, min_len] = left_page.getRecord(0);
    Key left_min_key = extractKey(reinterpret_cast<const uint8_t*>(min_bytes), min_len);

    page_id_t new_root_id = bpm_->NewPage();
    WritePageGuard new_root_guard = bpm_->WritePage(new_root_id, AccessType::Index);
    SlottedPage new_root(new_root_guard.GetDataMut());
    new_root.init(new_root_id, SlottedPageType::INTERNAL_PAGE);

    // Fresh empty page, records inserted in already-ascending order — append
    // is equivalent to a sorted insert here, no Slot[] shifting needed (see
    // SlottedPage's BULK/APPEND-SORTED FAST PATH note).
    new_root.insertRecord(reinterpret_cast<const char*>(left_min_key.GetData()), left_min_key.GetSize());
    new_root.insertRecord(reinterpret_cast<const char*>(&left_child_id), sizeof(left_child_id));
    new_root.insertRecord(reinterpret_cast<const char*>(separator_key.GetData()), separator_key.GetSize());
    new_root.insertRecord(reinterpret_cast<const char*>(&right_child_id), sizeof(right_child_id));

    // TODO(root latch): caller must hold exclusive root_latch_
    root_page_id = new_root_id;
    ++height_;
    //root_page_id itself isn't persisted anywhere on disk yet (DiskManager's
    //GlobalMetadata has a root_page_id field but no setter) — a process
    //restart still loses the root pointer. Out of scope here.

    return new_root_id;
}
// Inserts a new (separator_key, new_right_page_id) separator pair into the
// correct ancestor, recursively splitting that ancestor first if it's full.
// Shared by splitChild() and splitInternal() — both arrive here having
// already built their new right sibling and just need it wired into the
// tree above. bt_stack.back().page_id must be the DIRECT parent to insert
// into (same contract splitInternal() itself expects of its own bt_stack).
void BPlusTree::insertIntoParent(BTStack bt_stack, Key separator_key, page_id_t new_right_page_id){
    page_id_t parent_page_id = bt_stack.back().page_id;
    uint16_t needed_space = separator_key.GetSize() + sizeof(page_id_t) + sizeof(Slot) * 2; //[key, page_id] slot pair

    bool fits;
    {
        WritePageGuard parent_guard = bpm_->WritePage(parent_page_id, AccessType::Index);
        SlottedPage parent_page(parent_guard.GetDataMut());
        if(parent_page.getFreeSpace() < needed_space){
            // Internal pages hold no dead slots (see splitInternal()), so this
            // only defragments the heap — slot positions are unaffected.
            parent_page.compactify();
        }
        fits = parent_page.getFreeSpace() >= needed_space;
    }
    if(!fits){
        // Still doesn't fit — parent_page itself must split first. Guard is
        // released above since splitInternal() latches parent_page_id itself.
        // bt_stack.back().page_id already IS parent_page_id, which is
        // exactly what splitInternal expects (see its doc comment), so it's
        // passed through unmodified rather than trimmed.
        page_id_t new_candidate_parent = splitInternal(bt_stack, separator_key);

        ReadPageGuard new_parent_guard = bpm_->ReadPage(new_candidate_parent, AccessType::Index);
        SlottedPageView new_parent_page(new_parent_guard.GetData());

        // First slot should always exist — splitInternal never returns an
        // empty right node. Keys can't tie (would imply a duplicate key),
        // so this comparison always picks a side.
        auto [first_key_bytes, first_key_len] = new_parent_page.getRecord(0);
        Key first_key = extractKey(reinterpret_cast<const uint8_t*>(first_key_bytes), first_key_len);
        if(first_key.Compare(separator_key) < 0){
            // new node's smallest key is still <= separator_key —
            // separator_key belongs in the new right node, not the original.
            parent_page_id = new_candidate_parent;
        }
    }

    // parent_page_id is now the correct direct parent; latch it fresh so the
    // page reflects any split above.
    WritePageGuard parent_guard = bpm_->WritePage(parent_page_id, AccessType::Index);
    SlottedPage parent_page(parent_guard.GetDataMut());

    // Binary search for separator_key among its (key, child) slot pairs —
    // same shape as findRecord()'s internal-node search — to find where the
    // new separator pair belongs. Key 0 is -inf, so the new pair lands at >= 1.
    slot_id_t n = parent_page.getSlotCount();
    slot_id_t num_keys = static_cast<slot_id_t>(n / 2);
    slot_id_t lo = 1, hi = num_keys;
    while(lo < hi){
        slot_id_t mid = static_cast<slot_id_t>(lo + (hi - lo) / 2);
        auto [bytes, len] = parent_page.getRecord(static_cast<slot_id_t>(mid * 2));
        Key key = extractKey(reinterpret_cast<const uint8_t*>(bytes), len);
        if(key.Compare(separator_key) < 0) lo = static_cast<slot_id_t>(mid + 1);
        else hi = mid;
    }
    slot_id_t logical_pos = static_cast<slot_id_t>(lo * 2);
    parent_page.insertRecordAt(logical_pos, reinterpret_cast<const char*>(separator_key.GetData()), separator_key.GetSize());
    parent_page.insertRecordAt(static_cast<slot_id_t>(logical_pos + 1),
                                reinterpret_cast<const char*>(&new_right_page_id), sizeof(new_right_page_id));
}

// ============================================================================
// Splits under already-held latches (latch_crabbing.md Step 5)
// ============================================================================

// space one (key, child) pair needs; see the canFit TODO on insertPessimistic
uint16_t BPlusTree::pairSize(const Key& sep) const {
    return static_cast<uint16_t>(sep.GetSize() + sizeof(page_id_t) + 2 * sizeof(Slot));
}

// key at key_slot, child at key_slot + 1; caller checked the room
void BPlusTree::insertPair(WritePageGuard& node, slot_id_t key_slot, const Key& sep, page_id_t child){
    SlottedPage page(node.GetDataMut());
    auto key_at = page.insertRecordAt(key_slot, reinterpret_cast<const char*>(sep.GetData()), sep.GetSize());
    assert(key_at.has_value() && "insertPair: key didn't fit");
    auto child_at = page.insertRecordAt(static_cast<slot_id_t>(key_slot + 1),
                                        reinterpret_cast<const char*>(&child), sizeof(child));
    assert(child_at.has_value() && "insertPair: child didn't fit");
    (void)key_at; (void)child_at;
}

// splitChild's body minus findRecord and parent wiring. Separator is copied up.
SplitResult BPlusTree::splitLeaf(WritePageGuard& leaf){
    page_id_t leaf_id = leaf.GetPageId();
    page_id_t fresh_id = bpm_->NewPage();
    WritePageGuard fresh = bpm_->WritePage(fresh_id, AccessType::Index);  // unreachable, can't deadlock

    SlottedPage leaf_page(leaf.GetDataMut());
    slot_id_t slot_count = leaf_page.getSlotCount();
    slot_id_t pivot = slot_count / 2;
    while(pivot < slot_count && leaf_page.getRecord(pivot).second == 0) pivot++;  // skip tombstones
    assert(pivot < slot_count && "splitLeaf: no live record at or after midpoint");

    page_id_t old_right_id = leaf_page.getRightSibling();
    leaf_page.setRightSibling(fresh_id);

    SlottedPage fresh_page(fresh.GetDataMut());
    fresh_page.init(fresh_id, SlottedPageType::LEAF_PAGE);
    fresh_page.setLeftSibling(leaf_id);
    fresh_page.setRightSibling(old_right_id);
    for(slot_id_t slot = pivot; slot < slot_count; ++slot){
        auto [bytes, len] = leaf_page.getRecord(slot);
        if(len == 0) continue;
        fresh_page.insertRecord(bytes, len);
        leaf_page.deleteRecord(slot);
    }
    leaf_page.compactify();

    // left-to-right latch order (leaf, then its old right sibling) can't deadlock
    if(old_right_id != INVALID_PAGE_ID){
        WritePageGuard old_right = bpm_->WritePage(old_right_id, AccessType::Index);
        SlottedPage(old_right.GetDataMut()).setLeftSibling(fresh_id);
    }

    auto [sep_bytes, sep_len] = fresh_page.getRecord(0);
    std::vector<uint8_t> storage;
    Key sep = ownedKey(extractKey(reinterpret_cast<const uint8_t*>(sep_bytes), sep_len),
                       storage, key_type_id_, key_width_);
    // moving storage keeps its heap buffer, so sep stays valid
    return SplitResult{fresh_id, std::move(fresh), std::move(storage), sep, 0};
}

// splitInternal's body minus parent wiring. Pivot pair moves right; its key is copied up.
SplitResult BPlusTree::splitInternal(WritePageGuard& node){
    page_id_t fresh_id = bpm_->NewPage();
    WritePageGuard fresh = bpm_->WritePage(fresh_id, AccessType::Index);

    SlottedPage node_page(node.GetDataMut());
    slot_id_t slot_count = node_page.getSlotCount();
    slot_id_t num_keys = static_cast<slot_id_t>(slot_count / 2);
    slot_id_t pivot_pair = static_cast<slot_id_t>(num_keys / 2);
    slot_id_t pivot = static_cast<slot_id_t>(pivot_pair * 2);

    SlottedPage fresh_page(fresh.GetDataMut());
    fresh_page.init(fresh_id, SlottedPageType::INTERNAL_PAGE);
    for(slot_id_t slot = pivot; slot < slot_count; ++slot){
        auto [bytes, len] = node_page.getRecord(slot);
        fresh_page.insertRecord(bytes, len);
    }
    for(slot_id_t j = pivot_pair; j < num_keys; ++j){
        bool deleted = node_page.deletePair(j);
        assert(deleted);
        (void)deleted;
    }
    node_page.compactify();

    auto [sep_bytes, sep_len] = fresh_page.getRecord(0);
    std::vector<uint8_t> storage;
    Key sep = ownedKey(extractKey(reinterpret_cast<const uint8_t*>(sep_bytes), sep_len),
                       storage, key_type_id_, key_width_);
    return SplitResult{fresh_id, std::move(fresh), std::move(storage), sep, pivot_pair};
}

// Wires (sep, right_id) into the parent of path.crumbs.back(), splitting upward as needed.
// Every page touched is already latched in path, so nothing is looked up again.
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
    slot_id_t key_slot = static_cast<slot_id_t>(parent.child_slot_in_parent + 1);
    if(SlottedPageView(parent.guard.GetData()).getTotalFreeSpace() >= pairSize(sep)){
        insertPair(parent.guard, key_slot, sep, right_id);
        return;
    }

    SplitResult ps = splitInternal(parent.guard);
    slot_id_t pivot_slot = static_cast<slot_id_t>(2 * ps.pivot_pair);
    // key_slot == pivot_slot appends to the left node: sep < everything in the right node
    if(key_slot <= pivot_slot) insertPair(parent.guard, key_slot, sep, right_id);
    else insertPair(ps.right, static_cast<slot_id_t>(key_slot - pivot_slot), sep, right_id);
    insertIntoParent(path, ps.separator, ps.right_id);  // parent is now path.crumbs.back()
}

//take nodes left_child and left_child+1=right_child, and put keys into left_child. destroy right_child
//remember to delete right_child key, shouldn't affect left_child key(strict min-key) 
// TODO(root latch): collapsing a single-child root changes root_page_id/height_ (exclusive root_latch_)
void BPlusTree::merge(page_id_t parent_node, BTStack bt_stack, Key left_child){ 
	(void)parent_node;
	(void)left_child;
	//find right child via sibling pointer 
	//delete right child and separator key from parent 
	//move all of right child's live slots into left child 
}

    void BPlusTree::redistribute(page_id_t parent_node, BTStack bt_stack, Key child){
        (void)parent_node;
        (void)child;
    }
	//not doing for now 
	// void redistribute(page_id_t parent_node, Key child);  
		//take stuff in child, give to siblings (sibling pointers!)
		//remember to update parent keys (strict min-key)
/*
	DiskManager* disk_manager_;
	uint32_t root_page_id; 
    pagewriter
    pagereader
*/
