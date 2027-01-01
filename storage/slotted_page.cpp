#include "slotted_page.h"

using std::cout;

/*
 * SlottedPage — interprets a raw PAGE_SIZE byte buffer as a slotted page.
 *
 * Responsibilities:
 *   - Imposes the physical layout: header | slot array → ... ← record heap.
 *     The slot array grows from the start of the data area forward;
 *     records pack from the end of the page backward. Free space is the
 *     gap between them. This layout supports variable-length records without
 *     fragmentation.
 *   - Exposes stable slot_id handles. A slot_id never changes after insert,
 *     even if compactify() moves the underlying bytes. This is the contract
 *     that B+Tree leaf nodes depend on when storing (key → slot_id) pairs.
 *   - Performs compaction (in-place defragmentation) when free space exists
 *     in total but is fragmented (deleted gaps in the record heap).
 *
 * What SlottedPage deliberately does NOT do:
 *   - It does not own the buffer. It wraps a pointer to Page::data_[].
 *     The Page (and thus BufferPoolManager) owns the memory.
 *   - It does not perform I/O or log modifications.
 *   - It does not interpret record contents — records are opaque byte spans.
 *
 * Physical layout of Page::data_[PAGE_SIZE]:
 *
 *   ┌──────────────────────────────────────────────────────────┐
 *   │  SlottedPageHeader (fixed size, starts with PageHeader)  │
 *   │    page_type, slot_count, free_space_ptr, lsn, ...       │
 *   ├──────────────────────────────────────────────────────────┤
 *   │  Slot[0]  { offset: uint16, length: uint16 }             │
 *   │  Slot[1]  ...                                            │
 *   │  Slot[N-1]                         ↓ grows forward       │
 *   ├────────────────────────  free space  ────────────────────┤
 *   │                                    ↑ grows backward      │
 *   │  record for slot K  (bytes, variable length)             │
 *   │  record for slot 1                                       │
 *   │  record for slot 0                                       │
 *   └──────────────────────────────────────────────────────────┘
 *
 * Deleted slots: set Slot.length = 0 (tombstone). 
 * TODO UNIMPLEMENTED: 
 * - Overflow pages: records larger than PAGE_SIZE/2 need a separate
 *     overflow chain. 
 *
 */

void SlottedPage::init(page_id_t assigned_id, SlottedPageType type) {
	// 1. Create the header with 'zeroed' or 'initial' metadata
	SlottedPageHeader header{};
	header.base.page_id = assigned_id;
	header.base.page_type = type;
	header.max_slot_id = 0;
	header.base.lsn = 0;        // Initial state
	header.base.check_sum = 0;  // Will be computed on Disk Write
	header.free_space_ptr = PAGE_SIZE; //right wall (heap) for records
    header.left_sibling = INVALID_PAGE_ID; 
    header.right_sibling = INVALID_PAGE_ID;
	//header goes into data_
	std::memcpy(this->mutableData(), &header, sizeof(SlottedPageHeader)); 
	//rest of data_ zeroed out
	std::memset(this->mutableData() + sizeof(SlottedPageHeader), 0, PAGE_SIZE - sizeof(SlottedPageHeader));
}

/*
 * Heap-policy insert: reuses the first tombstoned slot if there is one,
 * otherwise appends a new slot. No key order.
 *
 * Returns std::nullopt if:
 *   - There is not enough free space even after compactify()
 *   - `length` == 0, because zero-length records are tombstones
 *
 * NOTE on compactify() interaction: compactify() drops tombstoned slots,
 * including the one this was about to reuse; if compaction is needed, reuse plan is abandoned 
 */
std::optional<slot_id_t> SlottedPage::insertRecord(const char* record, uint16_t length){
	if(length == 0) return std::nullopt;
	SlottedPageHeader* header = GetMutableHeader();
	slot_id_t slot_id = find_first_free_slot_id();
	bool needs_new_slot = (slot_id == header->max_slot_id);

	if(!canInsertContigious(length, needs_new_slot)){
		if(!canFit(length)) return std::nullopt;
		compactify();
		slot_id = header->max_slot_id; //every tombstone is gone, so append
		needs_new_slot = true;
	}

	header->free_space_ptr -= length;
	uint16_t new_offset = header->free_space_ptr;
	std::memcpy(this->mutableData() + new_offset, record, length);
	if(needs_new_slot) header->max_slot_id++;
	bool written = SetSlot(slot_id, Slot{new_offset, length});
	assert(written); //in range: either reused an existing slot or max_slot_id just grew past it
	(void)written;
	return slot_id;
}

/*
 * Ordered insert: places the record at `logical_pos` in the Slot[] array,
 * where the caller (BPlusTree) passes the lower bound for the record's key.
 * SlottedPage never looks at record contents.
 *
 * If slot logical_pos - 1 is a tombstone and the record fits contiguously,
 * the tombstone is reused. Otherwise Slot[logical_pos..] shifts up by one,
 * so the slot_id of every later entry changes.
 *
 * Returns the slot_id the record landed at (may differ from logical_pos),
 * or std::nullopt if length == 0, logical_pos > slot count, or there isn't
 * enough space even after compactify().
 */
std::optional<slot_id_t> SlottedPage::insertRecordAt(slot_id_t logical_pos, const char* record, uint16_t length){
	if(length == 0) return std::nullopt;
	SlottedPageHeader* header = GetMutableHeader();
	if(logical_pos > header->max_slot_id) return std::nullopt;

	// (a) tombstone reuse: a tombstone has no key, so filling the one just before
	// logical_pos keeps order. Skipped if compactify() is needed, since it drops tombstones.
	if(logical_pos > 0 && GetSlot(logical_pos - 1)->offset == 0
	   && canInsertContigious(length, /*needs_new_slot=*/false)){
		header->free_space_ptr -= length;
		uint16_t new_offset = header->free_space_ptr;
		std::memcpy(this->mutableData() + new_offset, record, length);
		slot_id_t reused = logical_pos - 1;
		bool written = SetSlot(reused, Slot{new_offset, length});
		assert(written);
		(void)written;
		return reused;
	}

	// (b) shift
	if(!canFit(length)) return std::nullopt;

	if(!canInsertContigious(length, /*needs_new_slot=*/true)){
		slot_id_t live_before = 0;
		for(slot_id_t i = 0; i < logical_pos; i++){
			std::optional<Slot> s = GetSlot(i);
			if(s && s->offset != 0) live_before++;
		}
		compactify(); //drops tombstones without reordering live slots...
		logical_pos = live_before; //...so logical_pos moves down to the live count before it
	}

	header->free_space_ptr -= length;
	uint16_t new_offset = header->free_space_ptr;
	std::memcpy(this->mutableData() + new_offset, record, length);

	//open a gap at logical_pos by shifting every later slot up by one
	uint16_t num_to_shift = header->max_slot_id - logical_pos;
	char* shift_start = this->mutableData() + sizeof(SlottedPageHeader) + sizeof(Slot) * logical_pos;
	std::memmove(shift_start + sizeof(Slot), shift_start, num_to_shift * sizeof(Slot));
	header->max_slot_id++;

	bool written = SetSlot(logical_pos, Slot{new_offset, length});
	assert(written); //in range: max_slot_id just grew past logical_pos
	(void)written;

	return logical_pos;
}

/*
 * Marks slot `slot_id` as deleted by setting Slot.length = 0 (tombstone).
 * The bytes in the heap are not zeroed. Free space does not increase until
 * compactify() reclaims the gap.
 * Returns false if slot_id is out of range or already deleted.
 * After a successful delete, caller must mark the Page dirty.
 * Internal pages delete through deletePair() instead.
 */
 bool SlottedPage::deleteRecord(slot_id_t slot_id){
	std::optional<Slot> slot = GetSlot(slot_id);
	if(!slot.has_value() || slot->offset == 0) return false; //no record exists here
	slot->offset = 0; //tombstone; offset 0 is never a valid record offset (the header lives there)
	return SetSlot(slot_id, *slot);
 }

/*
 * Tombstones the (key, child) pair at pair_idx on an internal page. Does not
 * compact, so pair indices stay put; call compactify() once afterwards.
 * Returns false (page untouched) if either slot is out of range or dead.
 */
bool SlottedPage::deletePair(slot_id_t pair_idx){
	assert(getPageType() == SlottedPageType::INTERNAL_PAGE);
	const slot_id_t key_slot = static_cast<slot_id_t>(pair_idx * 2);
	const slot_id_t child_slot = static_cast<slot_id_t>(key_slot + 1);
	if(getRecord(key_slot).second == 0 || getRecord(child_slot).second == 0) return false;
	deleteRecord(key_slot);
	deleteRecord(child_slot);
	return true;
}

/*
 * Returns a span (pointer + length) into data[] for the record at `slot_id`.
 * Returns an empty span if slot_id is out of range or deleted.
 */
std::pair<const char*, uint16_t> SlottedPageView::getRecord(slot_id_t slot_id) const{
	std::optional<Slot> slot = GetSlot(slot_id); 
	if(!slot.has_value() || slot->offset == 0) return {nullptr, 0};
	return { this->data() + slot->offset, slot->size };
}

/*
 * Overwrites the record at `slot_id` with `length` bytes from `record`.
 * Returns false if slot_id is invalid, deleted, or lengths differ.
 * After success, caller must mark the Page dirty.
 * For different-size updates, the caller must deleteRecord + insertRecord.
*/
bool SlottedPage::updateRecord(slot_id_t slot_id, const char* record, uint16_t length){
	std::optional<Slot> slot = GetSlot(slot_id);
	if(!slot || slot->offset == 0) return false; 
	if(slot->size != length) return false; 
	memcpy(this->mutableData() + slot->offset, record, length); 
	return true; 
}	

/*
 * Defragments the record heap in-place, updating slot offsets along the way. 
 * Also drops dead (tombstoned) entries from the Slot[] array itself,
 * shrinking max_slot_id to the live count.
 * Invalidates all previous slot ids and offsets.
 */
void SlottedPage::compactify(){
	SlottedPageHeader* header = GetMutableHeader();

	// collapse dead slots in place, preserving key order
	uint16_t live_count = 0;
	// live_count <= i always, so SetSlot(live_count) is in range and never overwrites an unread slot
	for(uint16_t i = 0; i < header->max_slot_id; i++){
		Slot slot = GetSlot(i).value();
		if(slot.offset == 0) continue;
		if(live_count != i) SetSlot(live_count, slot);
		live_count++;
	}
	header->max_slot_id = live_count;

	// pack records toward end of page; descending offset so a move never clobbers an unmoved record.
	// sorts slot ids rather than Slot*, then writes each moved slot back with SetSlot
	std::vector<slot_id_t> order(live_count);
	for(uint16_t i = 0; i < live_count; i++) order[i] = i;
	std::sort(order.begin(), order.end(),
		[this](slot_id_t a, slot_id_t b){ return GetSlot(a)->offset > GetSlot(b)->offset; }
	);

	uint16_t free_ptr = PAGE_SIZE;
	for(slot_id_t id : order){
		Slot slot = GetSlot(id).value();
		free_ptr -= slot.size;
		if(slot.offset != free_ptr){
			memmove(this->mutableData() + free_ptr, this->data() + slot.offset, slot.size);
			slot.offset = free_ptr;
			SetSlot(id, slot);
		}
	}
	header->free_space_ptr = free_ptr;
}

//Returns total free bytes from gap between heap and stack 
uint16_t SlottedPageView::getFreeSpace() const {
	const SlottedPageHeader* header = GetHeader();
	int32_t space = header->free_space_ptr - (sizeof(SlottedPageHeader) + sizeof(Slot) * header->max_slot_id); 
	return space;
}

/*
 * Returns how many bytes would be free after compactify(): the page minus
 * the header, minus a Slot entry and the record bytes for every LIVE slot.
 * Tombstoned slots cost nothing because compactify() drops both their
 * Slot[] entry and their heap bytes.
 *
 * Computed from live records rather than by summing tombstone sizes,
 * because a reused tombstone's size field is overwritten with the new
 * record's size, which would orphan its old heap bytes from the count
 * until the next compaction.
 */
uint16_t SlottedPageView::getTotalFreeSpace() const {
	const SlottedPageHeader* header = GetHeader();
	int32_t used = sizeof(SlottedPageHeader);
	for(uint16_t i = 0; i < header->max_slot_id; i++){
		Slot slot = GetSlot(i).value();
		if(slot.offset != 0) used += sizeof(Slot) + slot.size;
	}
	int32_t space = static_cast<int32_t>(PAGE_SIZE) - used;
	return (space < 0) ? 0 : static_cast<uint16_t>(space);
}

bool SlottedPageView::canFit(uint32_t record_bytes, uint16_t num_records) const {
	return record_bytes + num_records * sizeof(Slot) <= getTotalFreeSpace();
}

bool SlottedPageView::canInsertContigious(uint16_t length, bool needs_new_slot) const {
	uint16_t slot_growth = needs_new_slot ? sizeof(Slot) : 0;
	uint16_t current_gap = getFreeSpace(); 
	return current_gap >= (length + slot_growth);
}

uint16_t SlottedPageView::getSlotCount() const{
	const SlottedPageHeader* header = GetHeader(); 
	return header->max_slot_id;
}

SlottedPageType SlottedPageView::getPageType() const {
	const SlottedPageHeader* header = GetHeader();
	return header->base.page_type;
}

page_id_t SlottedPageView::getRightSibling() const {
    const SlottedPageHeader* header = GetHeader();
	return header->right_sibling;
}

page_id_t SlottedPageView::getLeftSibling() const {
    const SlottedPageHeader* header = GetHeader();
	return header->left_sibling;
}

void SlottedPage::setLeftSibling(page_id_t left_sibling){
    SlottedPageHeader* header = GetMutableHeader();
    header->left_sibling = left_sibling;
}
void SlottedPage::setRightSibling(page_id_t right_sibling){
    SlottedPageHeader* header = GetMutableHeader();
    header->right_sibling = right_sibling;
}
