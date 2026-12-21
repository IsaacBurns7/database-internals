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
 *   │  PageHeader (fixed size, at offset 0)                    │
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
 *
 * Design decisions made during implementation:
 *   - PageHeader layout
 *   - Slot width: 4 bytes (uint16 offset + uint16 length) 
 *     for future reference: records > 64KB, use uint32
 * TODO UNIMPLEMENTED: 
 * - Overflow pages: records larger than PAGE_SIZE/2 need a separate
 *     overflow chain. 
 *
 */

void SlottedPage::init(page_id_t assigned_id, SlottedPageType type) {
	// 1. Create the header with 'zeroed' or 'initial' metadata
	SlottedPageHeader header;
	header.page_id = assigned_id;
	header.page_type = type;
	header.max_slot_id = 0;
	header.lsn = 0;        // Initial state
	header.check_sum = 0;  // Will be computed on Disk Write
	header.free_space_ptr = PAGE_SIZE; //right wall (heap) for records
    header.left_sibling = INVALID_PAGE_ID; 
    header.right_sibling = INVALID_PAGE_ID;
	//header goes into data_
	std::memcpy(this->mutableData(), &header, sizeof(SlottedPageHeader)); 
	//rest of data_ zeroed out
	std::memset(this->mutableData() + sizeof(SlottedPageHeader), 0, PAGE_SIZE - sizeof(SlottedPageHeader));
}

/*
 * Returns std::nullopt if:
 *   - There is not enough free space even after compactify() 
 *   - `length` == 0, because zero-length records are tombstones 
 */
std::optional<slot_id_t> SlottedPage::insertRecord(const char* record, uint16_t length){
	if(length == 0) return std::nullopt; 
	//check there is enough space
	SlottedPageHeader* header = GetMutableHeader();
	uint16_t first_free_slot_id = find_first_free_slot_id();
	bool needs_new_slot = (first_free_slot_id == header->max_slot_id);
	uint16_t space_needed = length + (needs_new_slot ? sizeof(Slot) : 0);
	if(space_needed > getTotalFreeSpace()) return std::nullopt; 
	//if need to compact, compact 
	if(!canInsertContigious(length, needs_new_slot)){
		compactify();
	}
	//insert record 
	header->free_space_ptr -= length; 
	uint16_t new_offset = header->free_space_ptr; 
	std::memcpy(this->mutableData() + new_offset, record, length); 
	//modify slot in-place
	if(needs_new_slot) header->max_slot_id++; 
	bool written = SetSlot(first_free_slot_id, Slot{new_offset, length});
	assert(written); //in range: either reused an existing slot or max_slot_id just grew past it
	(void)written;
	return first_free_slot_id; 
}

/*
 * Inserts a record at an explicit logical slot position, shifting the
 * Slot[] array to open a gap — unlike insertRecord(), which always
 * appends (or reuses the first tombstoned slot) regardless of key order.
 * The caller (BPlusTree) is responsible for computing `logical_pos` via
 * a key-ordered search; SlottedPage still never inspects the record's
 * contents, only where it's told to place it.
 *
 * Always grows the slot array by one — never reuses a tombstoned slot,
 * since reuse would require the tombstone to already sit at exactly
 * logical_pos, which generally isn't true. Every existing entry at
 * index >= logical_pos has its slot_id shifted up by one: slot rank is
 * NOT stable across this call (see analysis.md Appendix 1 — "(1a)
 * ordered insert"). deleteRecord() is untouched by this change and still
 * tombstones without shifting.
 *
 * Returns std::nullopt if length == 0, logical_pos is out of range
 * (> current slot count), or there isn't enough space even after
 * compactify().
 *
 * NOTE on compactify() interaction: compactify() now also drops dead
 * (tombstoned) entries from the Slot[] array (see compactify()), which
 * would silently invalidate logical_pos — it was computed by the caller
 * against the pre-compaction layout. Before compacting, this counts how
 * many of the entries strictly before logical_pos are live; that count
 * is exactly logical_pos's new position once the dead ones ahead of it
 * are gone, since compaction only ever removes entries and never
 * reorders the live ones.
 */
std::optional<slot_id_t> SlottedPage::insertRecordAt(slot_id_t logical_pos, const char* record, uint16_t length){
	if(length == 0) return std::nullopt;
	SlottedPageHeader* header = GetMutableHeader();
	if(logical_pos > header->max_slot_id) return std::nullopt;

	uint16_t space_needed = length + sizeof(Slot); //always a brand-new slot, never reused
	if(space_needed > getTotalFreeSpace()) return std::nullopt;

	if(!canInsertContigious(length, /*needs_new_slot=*/true)){
		slot_id_t live_before = 0;
		for(slot_id_t i = 0; i < logical_pos; i++){
			std::optional<Slot> s = GetSlot(i);
			if(s && s->offset != 0) live_before++;
		}
		compactify();
		logical_pos = live_before;
	}

	//insert record into the heap (identical to insertRecord)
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
 */
 bool SlottedPage::deleteRecord(slot_id_t slot_id){
	std::optional<Slot> slot = GetSlot(slot_id);
	if(!slot.has_value() || slot->offset == 0) return false; //no record exists here 
	slot->offset = 0; //tombstone; size is kept so getTotalFreeSpace() can count the reclaimable bytes
	return SetSlot(slot_id, *slot);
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

//Returns getFreeSpace() + bytes recoverable from tombstoned slots 
uint16_t SlottedPageView::getTotalFreeSpace() const {
	const SlottedPageHeader* header = GetHeader();
	//start with gap in the middle
	int32_t space = header->free_space_ptr - (sizeof(SlottedPageHeader) + sizeof(Slot) * header->max_slot_id);
	//add back space from tombstones
	for(uint16_t i = 0;i < header->max_slot_id;i++){
		auto slot = GetSlot(i);
		if(slot && slot->offset == 0){
			space += slot->size;
			space += sizeof(Slot);
		}
	}
	return (space < 0) ? 0 : static_cast<uint16_t>(space);
};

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
	return header->page_type;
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
