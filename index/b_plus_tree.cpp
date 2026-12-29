#include "index/b_plus_tree.h"
#include "storage/slotted_page.h"
#include "type/schema.h"

#include <cassert>
#include <cstring>

// ============================================================================
// Helpers
// ============================================================================

// Largest record insert() accepts: a quarter of a page's usable space, so a
// full leaf always holds >= 4 records and a split always frees enough room.
static constexpr uint16_t kMaxRecordSize =
    static_cast<uint16_t>((PAGE_SIZE - sizeof(SlottedPageHeader)) / 4 - sizeof(Slot));

// Key doesn't own its bytes. Copies them into `storage` so the key outlives
// the page guard it was read through.
static Key ownedKey(const Key& key, std::vector<uint8_t>& storage, TypeId type_id, uint8_t width){
    storage.assign(key.GetData(), key.GetData() + key.GetSize());
    return Key::FromBytes(type_id, width, storage.data(), key.GetSize());
}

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

// false = leaf full, page left unmodified (insertRecordAt checks space before writing)
bool BPlusTree::tryInsertIntoLeaf(WritePageGuard& leaf, const Key& key, const uint8_t* rec, uint16_t len){
    slot_id_t pos = leafLowerBound(SlottedPageView(leaf.GetData()), key);
    return SlottedPage(leaf.GetDataMut())
        .insertRecordAt(pos, reinterpret_cast<const char*>(rec), len).has_value();
}

// Use the largest possible key, not this insert's: the separator coming up from a split
// below isn't known yet. VARCHAR keys are bounded only by the record size.
uint16_t BPlusTree::maxPairSize() const {
    uint16_t max_key = key_type_id_ == TypeId::VARCHAR ? kMaxRecordSize : key_width_;
    return static_cast<uint16_t>(max_key + sizeof(page_id_t) + 2 * sizeof(Slot));
}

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

// ============================================================================
// Public operations
// ============================================================================

//returns false if the record is larger than kMaxRecordSize
bool BPlusTree::insert(uint8_t* record, uint16_t len){
    if(len > kMaxRecordSize) return false;
    Key key = extractKey(record, len);
    if(insertOptimistic(key, record, len)) return true;  // common case: no split
    insertPessimistic(key, record, len);                  // rare: hold unsafe ancestors
    return true;
}

// returns whether a record with this key was found and deleted
// TODO(merge): add removePessimistic. removeOptimistic should bail out before deleting if the
//   leaf would underflow; removePessimistic then write-crabs down, releasing ancestors once a
//   child is safe (stays above min fill after losing one entry), and merges or redistributes.
//   Latch siblings left to right, like splitLeaf, or the two can deadlock.
bool BPlusTree::remove(Key key){
    return removeOptimistic(key);
}

//returns record that matches target. Caller owns the returned buffer and
//must delete[] it — the page guard is released before this function returns,
//so the record can't be handed back as a pointer into the frame (unlike the
//iterator, which keeps its own page copy alive for its whole lifetime).
std::pair<uint8_t*, uint16_t> BPlusTree::get(Key target){
    // search and copy under one guard: bytes and found_key point into the frame
    ReadPageGuard guard = readLatchLeaf(target);
    SlottedPageView leaf(guard.GetData());
    auto [bytes,len] = leaf.getRecord(leafLowerBound(leaf, target));
    if(len == 0) return {nullptr, 0};  // no live key >= target in this leaf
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

// ============================================================================
// Internals
// ============================================================================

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

// read-crab down to the leaf, which stays latched
ReadPageGuard BPlusTree::readLatchLeaf(const Key& key){
    std::shared_lock root_lock(*root_latch_);
    uint32_t levels = height_;
    ReadPageGuard node = bpm_->ReadPage(root_page_id, AccessType::Lookup);
    root_lock.unlock();
    for(uint32_t level = levels; level > 0; --level){
        page_id_t child = childFor(SlottedPageView(node.GetData()), key).child;
        node = bpm_->ReadPage(child, AccessType::Lookup);  // child latched before parent drops
    }
    return node;
}

// read-crab down, write-latch only the leaf
WritePageGuard BPlusTree::writeLatchLeaf(const Key& key){
    std::shared_lock root_lock(*root_latch_);
    page_id_t pid = root_page_id;
    uint32_t levels = height_;

    // guard ctors latch the page, so the root is latched before root_lock drops
    if(levels == 0) return bpm_->WritePage(pid, AccessType::Index);  // root is the leaf

    ReadPageGuard node = bpm_->ReadPage(pid, AccessType::Lookup);
    root_lock.unlock();
    for(uint32_t level = levels; level > 1; --level){
        page_id_t child = childFor(SlottedPageView(node.GetData()), key).child;
        node = bpm_->ReadPage(child, AccessType::Lookup);  // child latched before parent drops
    }
    page_id_t leaf_id = childFor(SlottedPageView(node.GetData()), key).child;
    return bpm_->WritePage(leaf_id, AccessType::Index);  // leaf latched before node drops
}

bool BPlusTree::insertOptimistic(const Key& key, const uint8_t* rec, uint16_t len){
    WritePageGuard leaf = writeLatchLeaf(key);
    return tryInsertIntoLeaf(leaf, key, rec, len);
}

// Never merges, so only the leaf changes: separators stay valid lower bounds.
bool BPlusTree::removeOptimistic(const Key& key){
    WritePageGuard guard = writeLatchLeaf(key);

    // search through a view so a miss doesn't mark the page dirty
    SlottedPageView view(guard.GetData());
    slot_id_t slot = leafLowerBound(view, key);
    auto [bytes, len] = view.getRecord(slot);
    if(len == 0) return false;  // no live key >= target in this leaf
    if(key.Compare(extractKey(reinterpret_cast<const uint8_t*>(bytes), len)) != 0) return false;

    return SlottedPage(guard.GetDataMut()).deleteRecord(slot);
}

// write-crab down, release ancestors when a child is safe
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

// Splits a latched leaf; parent wiring is insertIntoParent's job. Separator is copied up.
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

// Splits a latched internal node; parent wiring is insertIntoParent's job.
// Pivot pair moves right; its key is copied up.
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

// Called by insertIntoParent when the node that split was the root.
// Builds a fresh two-child internal root over {left_child_id, right_child_id}
// and repoints the tree at it.
//
// The new root's key 0 is -inf for routing, so separator_key is stored there as a
// placeholder. Doesn't read left_child_id: the pessimistic insert may still hold it.
page_id_t BPlusTree::splitRoot(page_id_t left_child_id, Key separator_key, page_id_t right_child_id){
    page_id_t new_root_id = bpm_->NewPage();
    WritePageGuard new_root_guard = bpm_->WritePage(new_root_id, AccessType::Index);
    SlottedPage new_root(new_root_guard.GetDataMut());
    new_root.init(new_root_id, SlottedPageType::INTERNAL_PAGE);

    // Fresh empty page, records inserted in already-ascending order — append
    // is equivalent to a sorted insert here, no Slot[] shifting needed (see
    // SlottedPage's BULK/APPEND-SORTED FAST PATH note).
    new_root.insertRecord(reinterpret_cast<const char*>(separator_key.GetData()), separator_key.GetSize());  // key 0 placeholder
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
