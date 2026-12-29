#ifndef INDEX_TREE

#define INDEX_TREE

#include "buffer/buffer_pool_manager.h"
#include "storage/disk_manager.h"
#include "storage/slotted_page.h"
#include "common/config.h"
#include "index/key.h"
#include "type/schema.h"

//do I need schema poitner? perhaps I can just have a pagewriter/pagereader for writing onto disk later... 
//god jesus this is a complicated class
    //decompose into more classes later...

#include <optional>
#include <tuple>
#include <vector>
#include <cstring>
#include <variant> 
#include <string>
#include <concepts> 
#include <memory>
#include <shared_mutex>
#include <mutex>

/*
has access to:
    Key — compare, copy, free, serialize, deserialize. That's its entire interface with the type system.
	Schema - WHAT DO I NEED SCHEMA FOR? 
	- Schema.write(page_id_t node, uint16_t record_id, uint8_t* record);
	- Schema.read(page_id_t node, uint16_t record_id) -> uint8_t*;
	SlottedPage
	- read the pageheader 
		- if internal, 	
			- 0 -> Key(uint8_t*),
			- 1 -> page_id_t (child)
			- 2 -> page_id_t (sibling pointer)
		- if leaf, 
			- 0 -> Key(uint8_t*),
			- 1 -> uint8_t* (record)
			- 2 -> page_id_t (sibling pointer)
    DiskManager - read, write
    - uint8_t* buf = disk.read(node.page_id);  // borrow for this scope
      // ... do work ... through slotted page
      disk.write(node.page_id, buf);           // or however your disk manager works
      // buf is dead after this point (because it will be evicted by the buffer pool manager)
*/


struct Breadcrumb {
    page_id_t page_id;
    slot_id_t child_slot;
};
using BTStack = std::vector<Breadcrumb>;

// a write-latched page on the pessimistic insert path
struct LatchedCrumb {
    WritePageGuard guard;
    slot_id_t child_slot_in_parent;  // slot in this page we descended through; unused for the leaf
};

struct LatchedPath {
    std::unique_lock<std::shared_mutex> root_lock;  // held until the root is known safe
    std::vector<LatchedCrumb> crumbs;               // top..bottom, unsafe suffix only

    // Keep only crumbs.back(), the safe node. Splits only propagate upward and stop at the
    // first safe node, so nothing above it is touched; we keep its latch, so no other
    // thread can use up its free space. Changes to the released ancestors can't affect us.
    void releaseAncestors(){
        if(root_lock.owns_lock()) root_lock.unlock();
        for(size_t i = 0; i + 1 < crumbs.size(); ++i) crumbs[i].guard.Drop();  // top-down
        crumbs.erase(crumbs.begin(), crumbs.end() - 1);
    }
};

// one page split under already-held latches
struct SplitResult {
    page_id_t right_id;
    WritePageGuard right;                // fresh page; nobody else can reach it yet
    std::vector<uint8_t> separator_storage;
    Key separator;                       // owned copy, points into separator_storage
    slot_id_t pivot_pair;                // internal splits only
};

class BPlusTreeIterator;

// TooLarge: the record is over kMaxRecordSize. Nothing is written unless Ok.
enum class [[nodiscard]] InsertResult { Ok, Duplicate, TooLarge };

class BPlusTree {
    //records are raw uint8_t* and interpreted via "Schema" interface
	//uses sibling pointers + strict min-key
		//will implement latch crabbing for concurrency
	//database overall is IoT (Index Organized Tables)

    //constructor needs:
        //schema_page_id for Schema*, b/c pagewriter and pagereader need it...
            //or it's given pagewriter and pagereader
        //root_page_id so it can walk for queries
        //disk manager class...
public:
	BPlusTree(page_id_t root_page_id, const Schema* schema,
	          uint32_t key_col_idx, TypeId key_type_id = TypeId::NUMERIC, uint8_t key_width = 8)
	    : root_page_id(root_page_id), key_type_id_(key_type_id),
	      key_width_(key_width), schema_(schema), key_col_idx_(key_col_idx) {}
	    // TODO: height_ starts at 0 (root is a leaf); wrong when opening an existing tree whose
	    // root is internal. Derive it by walking down from the root until height_ is persisted.
	void init(std::shared_ptr<BufferPoolManager> bpm){ this->bpm_ = bpm; }
	InsertResult insert(uint8_t* record, uint16_t len); //latch crabbing: optimistic, then pessimistic
		// TODO: add update() (replace an existing key's record) and upsert() (insert or
		// replace). A larger replacement may split the leaf, so both need a pessimistic path.
	bool remove(Key key); //latch crabbing: optimistic only for now
		// TODO(vacuum): remove() never merges, so leaves can end up sparse or empty. Add a
		// vacuum pass that merges/rebalances underfull nodes and frees the emptied pages.
	std::pair<uint8_t*, uint16_t> get(Key target);
    BPlusTreeIterator scan(Key start, Key end);
		// TODO(isolation): scans aren't snapshots: keys written during a scan may or may not
		// show up. Fix with either key-range locks or MVCC.
		// range scan — returns a cursor over [start, end], not a materialized list.
		// see BPlusTreeIterator: touching every leaf in the range up front would
		// require pinning them all simultaneously, which doesn't fit a bounded
		// buffer pool (POOL_SIZE in common/config.h).
private:
	friend class BPlusTreeIterator;
	// TEST_F generates a fresh subclass per test case, and friendship isn't
	// inherited — a single dedicated accessor struct (defined in
	// tests/index/b_plus_tree.cpp) lets every test reach extractKey/readLatchLeaf
	// through one friend declaration instead of one FRIEND_TEST per test case.
	friend struct BPlusTreeTestAccess;

	Key extractKey(const uint8_t *record, uint16_t len) const;

	struct ChildRef {
	    slot_id_t child_slot_in_parent;  // 2j+1; the key for this child is at 2j
	    page_id_t child;                 // the page id stored in that slot
	};
	ChildRef childFor(const SlottedPageView& node, const Key& key) const;  // keys [1, n), key 0 = -inf
	slot_id_t leafLowerBound(const SlottedPageView& leaf, const Key& key) const;  // tombstone-aware

	ReadPageGuard readLatchLeaf(const Key& key);  // descent used by get() and scan()
	WritePageGuard writeLatchLeaf(const Key& key);  // shared descent of the optimistic paths
	// nullopt = leaf full, nothing modified
	std::optional<InsertResult> tryInsertIntoLeaf(WritePageGuard& leaf, const Key& key, const uint8_t* rec, uint16_t len);
	std::optional<InsertResult> insertOptimistic(const Key& key, const uint8_t* rec, uint16_t len); //nullopt = leaf full
	InsertResult insertPessimistic(const Key& key, const uint8_t* rec, uint16_t len);
	bool removeOptimistic(const Key& key); //false = key not found
	uint16_t maxPairSize() const;  // record bytes of the largest (key, child) pair; canFit() adds the slots
	// split one already-latched page; parent wiring is insertIntoParent's job
	SplitResult splitLeaf(WritePageGuard& leaf);
	SplitResult splitInternal(WritePageGuard& node);
	void insertIntoParent(LatchedPath& path, const Key& sep, page_id_t right_id);
	void insertPair(WritePageGuard& node, slot_id_t key_slot, const Key& sep, page_id_t child);  // asserts both inserts fit
	uint16_t pairSize(const Key& sep) const;
    page_id_t splitRoot(page_id_t left_child_id, Key separator_key, page_id_t right_child_id);
        //called when the node that split was the root: builds a fresh 2-child
        //internal root and repoints root_page_id at it
	void merge(page_id_t parent_node, BTStack bt_stack, Key left_child); //could also input right child
		//take nodes left_child and left_child+1=right_child, and put keys into left_child. destroy right_child
		//remember to delete right_child key, shouldn't affect left_child key(strict min-key)
	void redistribute(page_id_t parent_node, BTStack bt_stack, Key child);
		//take stuff in child, give to siblings (sibling pointers!)
		//remember to update parent keys (strict min-key)
	uint32_t root_page_id;
	// guards root_page_id and height_; heap-held so BPlusTree stays movable (MakeTree returns by value)
	std::unique_ptr<std::shared_mutex> root_latch_ = std::make_unique<std::shared_mutex>();
	uint32_t height_ = 0;  // 0 = root is a leaf; bumped by splitRoot under exclusive root_latch_
	TypeId key_type_id_ = TypeId::NUMERIC;
	uint8_t key_width_ = 8;
	const Schema* schema_;
	uint32_t key_col_idx_;
    //pagewriter
    //pagereader
	std::shared_ptr<BufferPoolManager> bpm_; 
};

/*
 * Lazily walks leaf slots in key order across sibling-linked leaf pages,
 * within [start_, end_]. Fetches/pins one leaf page at a time instead of
 * materializing the whole range up front (see BPlusTree::scan()).
 * Mirrors BPlusTree::get()'s per-slot decode via extractKey(), just repeated
 * slot-by-slot and across sibling pointers instead of a single lookup.
 */

/*
 * ============================================================================
 * ITERATOR DESIGN — Next() and the slot_id-shifts-under-mutation problem
 * ============================================================================
 * SlottedPage::insertRecordAt() makes physical slot
 * order == key order WITHIN a page, but slot_id itself is not a stable
 * handle across mutations: an insert anywhere before a cached slot_id shifts
 * it forward, and compactify() (which now also drops tombstoned entries from
 * Slot[], see slotted_page.cpp) can shift it backward or invalidate it
 * outright. Next() below no longer caches slot_id_ across calls — see
 * DIRECTION (A), implemented below. (B) was rejected; (C) waits for MVCC.
 *
 * (A) RE-SEEK BY KEY — IMPLEMENTED
 *     Next() keeps the last key emitted (cursor_), a private copy of one leaf, and
 *     that leaf's page id; no slot_id or latch is held between calls. When the copy
 *     runs out, loadNextLeaf() re-latches the leaf and crabs right from there. Safe
 *     because splits only move keys right and leaves are never freed (yet).
 *
 * (B) LATCH THE PAGE FOR THE ITERATOR'S LIFETIME ON IT — REJECTED
 *     Saves the copy and the descent, but a caller that inserts or removes inside
 *     its own scan loop would deadlock on the leaf, and a slow caller blocks writers.
 *
 * (C) MATERIALIZE THE PAGE ONCE PER CROSSING — FUTURE, needs MVCC. Once
 *     multi-version reads exist, the iterator could copy every version-
 *     visible live slot's (key, record) into a local buffer once per sibling
 *     crossing and walk that local copy instead of re-deriving position from
 *     the live page on every Next() call. This is the natural home for
 *     snapshot isolation: "what this iterator sees" would already need to be
 *     pinned to a read timestamp/snapshot, so materializing at that
 *     snapshot once per page is a natural side effect of MVCC rather than an
 *     ad hoc, undocumented staleness window the way it would be without
 *     version tracking. Revisit once MVCC scoping starts.
 * ============================================================================
 */
class BPlusTreeIterator {
public:
    // Safe alongside concurrent writers; a single iterator is for one thread only.
    // `end` is a view: its bytes must outlive the iterator.
    BPlusTreeIterator(BPlusTree *tree, const Key& start, Key end):
        tree_(tree), end_(end){
            data_ = new char[PAGE_SIZE]();  // zeroed = no slots, so Next() is safe if nothing loads
            setCursor(start);
            loadNextLeaf(tree_->readLatchLeaf(*cursor_));
        }
    ~BPlusTreeIterator(){ delete[] data_; }

    // Returns the next record in [start, end], or std::nullopt when there are none left.
    // The pointer is into the iterator's own copy: valid until the following Next().
    std::optional<std::pair<uint8_t*, uint16_t>> Next(){
        SlottedPageView page(data_);
        slot_id_t pos = seek(page);
        if(pos == page.getSlotCount()){
            if(!loadNextLeaf(tree_->bpm_->ReadPage(page_id_, AccessType::Scan))) return std::nullopt;
            pos = seek(page);  // data_ now holds the new leaf
        }

        auto [bytes, len] = page.getRecord(pos);
        Key key = tree_->extractKey(reinterpret_cast<const uint8_t*>(bytes), len);
        if(key.Compare(end_) > 0) return std::nullopt; //past the range
        setCursor(key);
        emitted_ = true;
        return std::pair<uint8_t*, uint16_t>{(uint8_t*)bytes, len};
    }

private:
    // Copies the first leaf that still has a record for us into data_, looking from `guard`
    // rightward; false if none does. Keys split off since the last call are to the right.
    // TODO(merge/vacuum): once leaves can be merged or freed, page_id_ may go stale between
    // Next() calls. Detect it (e.g. the page's LSN changed since we copied it; nothing sets
    // LSNs yet) and re-descend with readLatchLeaf(*cursor_).
    bool loadNextLeaf(ReadPageGuard guard){
        page_id_ = guard.GetPageId();
        while(true){
            SlottedPageView leaf(guard.GetData());
            if(seek(leaf) < leaf.getSlotCount()) break;
            page_id_t right = leaf.getRightSibling();
            if(right == INVALID_PAGE_ID) return false;
            guard = tree_->bpm_->ReadPage(right, AccessType::Scan);  // right latched before this leaf drops
        }
        page_id_ = guard.GetPageId();
        std::memcpy(data_, guard.GetData(), PAGE_SIZE);
        return true;
    }

    // cursor_ must own its bytes: they outlive the page they were read from
    void setCursor(const Key& key){
        cursor_bytes_.assign(key.GetData(), key.GetData() + key.GetSize());
        cursor_ = Key::FromBytes(key.GetTypeId(), key.GetWidth(), cursor_bytes_.data(), key.GetSize());
    }

    // first live slot after cursor_ (or at it, before anything is emitted); slot count if none
    slot_id_t seek(const SlottedPageView& page) const {
        slot_id_t pos = emitted_ ? seekFirstAfter(page, *cursor_) : tree_->leafLowerBound(page, *cursor_);
        while(pos < page.getSlotCount() && page.getRecord(pos).second == 0) pos++; //skip tombstones
        return pos;
    }

    // Tombstone-aware strict upper_bound: like leafLowerBound(), but > instead of >=.
    slot_id_t seekFirstAfter(const SlottedPageView& page, const Key& key) const {
        slot_id_t lo = 0, hi = page.getSlotCount();
        while(lo < hi){
            slot_id_t mid = static_cast<slot_id_t>(lo + (hi - lo) / 2);
            slot_id_t probe = mid;
            auto rec = page.getRecord(probe);
            while(rec.second == 0 && probe < hi){
                probe = static_cast<slot_id_t>(probe + 1);
                rec = page.getRecord(probe);
            }
            if(probe >= hi){ hi = mid; continue; } //[mid, hi) entirely dead — answer lies left
            Key probe_key = tree_->extractKey(reinterpret_cast<const uint8_t*>(rec.first), rec.second);
            if(probe_key.Compare(key) <= 0) lo = static_cast<slot_id_t>(probe + 1);
            else hi = probe;
        }
        return lo;
    }

	BPlusTree *tree_;
	std::vector<uint8_t> cursor_bytes_;
	std::optional<Key> cursor_;     // start key, then the last key emitted; points into cursor_bytes_
	bool emitted_ = false;          // cursor_ was already returned, so resume strictly after it
	Key end_;

	page_id_t page_id_;             // the leaf data_ was copied from; where loadNextLeaf() resumes
	char *data_;                    // private copy of one leaf
};

#endif
