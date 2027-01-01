#include "log_manager.h"
#include "utils/crc32c.h"
#include <cstring>
#include <mutex>
#include <span>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <cstdio>
#include <cstdlib>

//append records to in-memory log buffer, assign monotonically increasing LSNs
//a full buffer is flushed here, not reported: flushing is the caller's only remedy. 
//if callers had more than one choice, the failure would go in the return type (ex. std::expected)
lsn_t LogManager::append(LogRecordHeader &lrh, std::span<const std::byte> before,
		std::span<const std::byte> after){
	const size_t total = sizeof(lrh) + before.size() + after.size(); 
	if(total > APPEND_BUFFER_SIZE){ //can never fit, even after a flush 
		fprintf(stderr, "Log record of %zu bytes is larger than the append buffer\n", total); 
		std::abort(); 
	}
	lrh.before_len = before.size(); 
	lrh.after_len = after.size(); 
	lrh.size = total; 
	lrh.crc = 0; //must be 0 while computing so the reader can reproduce it
	std::memset(lrh.reserved, 0, sizeof(lrh.reserved));

	std::unique_lock<std::mutex> lck(mtx); 
	while(append_buffer_fill_offset + lrh.size > APPEND_BUFFER_SIZE){ 
		const lsn_t last = currentLSN; 
		lck.unlock(); //flush_to locks mtx 
		flush_to(last); 
		lck.lock(); //another thread may have refilled the buffer, so check again 
	}
	lrh.lsn = ++currentLSN; 

	std::byte* rec = append_buffer + append_buffer_fill_offset; 
	std::memcpy(rec, &lrh, sizeof(lrh)); 
	if(!before.empty()) std::memcpy(rec + sizeof(lrh), before.data(), before.size());
	if(!after.empty()) std::memcpy(rec + sizeof(lrh) + before.size(), after.data(), after.size()); 

	//CRC over the whole record as laid out in the buffer, then patch all 4 bytes into the crc field
	uint32_t crc = crc32c::compute(rec, lrh.size); 
	std::memcpy(rec + offsetof(LogRecordHeader, crc), &crc, sizeof(crc)); 

	append_buffer_fill_offset += lrh.size; 
	return lrh.lsn; 
}

lsn_t LogManager::log_update(txid_t tx_id, LogOp op, page_id_t page_id, 
		table_id_t table_id, uint16_t before_len, uint16_t after_len, lsn_t prev_lsn,
		std::byte* before_img, std::byte* after_img, index_id_t index_id, slot_id_t slot_id){
	LogRecordHeader lrh{}; 
	lrh.type = LogType::UPDATE;
	lrh.op = op;
	lrh.tx_id = tx_id; 
	lrh.prev_lsn = prev_lsn; 
	lrh.undo_next_lsn = INVALID_LSN; //CLR only
	lrh.page_id = page_id; 
	lrh.table_id = table_id; 
	lrh.index_id = index_id; 
	lrh.slot = slot_id;
	lrh.flags = 0; 
	return append(lrh, {before_img, before_len}, {after_img, after_len}); 
}

//BEGIN / COMMIT / ABORT / END are header-only and only differ by type + prev_lsn
lsn_t LogManager::log_txn_record(txid_t tx_id, LogType type, lsn_t prev_lsn){
	LogRecordHeader lrh{}; 
	lrh.type = type; 
	lrh.op = LogOp::NONE; 
	lrh.tx_id = tx_id; 
	lrh.prev_lsn = prev_lsn; 
	lrh.undo_next_lsn = INVALID_LSN; 
	lrh.flags = 0; 
	// Not meaningful for txn records. Explicit INVALID_* sentinels so recovery can't confuse 
	// this with a real target.
	lrh.page_id  = INVALID_PAGE_ID;
	lrh.table_id = INVALID_TABLE_ID;
	lrh.index_id = INVALID_INDEX_ID;
	lrh.slot     = INVALID_SLOT;
	return append(lrh); 
}

lsn_t LogManager::log_txn_begin(txid_t tx_id){
	// BEGIN is the head of the txn's undo chain, so nothing precedes it.
	return log_txn_record(tx_id, LogType::TXN_BEGIN, INVALID_LSN); 
}

lsn_t LogManager::log_txn_commit(txid_t tx_id, lsn_t prev_lsn){
	return log_txn_record(tx_id, LogType::TXN_COMMIT, prev_lsn); 
}
//txn end is omitted when commit(all updates) or abort(all CLRs) is persisted to secondary storage
lsn_t LogManager::log_txn_abort(txid_t tx_id, lsn_t prev_lsn) { 
	return log_txn_record(tx_id, LogType::TXN_ABORT, prev_lsn); 
}
lsn_t LogManager::log_txn_end(txid_t tx_id, lsn_t prev_lsn){
	return log_txn_record(tx_id, LogType::TXN_END, prev_lsn); 
}

lsn_t LogManager::log_checkpoint_begin() {
	//init lrh header 
	LogRecordHeader lrh{};
	lrh.tx_id = NULL; 
	lrh.type = LogType::CHECKPT_BEGIN; 
	lrh.crc = 0; //must be 0 while computing so the reader can reproduce it
	std::memset(lrh.reserved, 0, sizeof(lrh.reserved));
	
	return append(lrh, {}, {}); 
}

/* CHECKPT_END payload: the ATT is the before-image, the DPT is the after-image
 *
 * ┌──────────────────────┬──────────────────────────┬──────────────────────────┐
 * │ LogRecordHeader (64B)│ AttEntry[att_count] (24B)│ DptEntry[dpt_count] (16B)│
 * └──────────────────────┴──────────────────────────┴──────────────────────────┘
 *
 * AttEntry: tx_id u64 | last_lsn u64 | status u8 | reserved[7] (zeroed)
 * DptEntry: page_id u32 | reserved u32 (zeroed) | rec_lsn u64
 *
 * Counts aren't stored: att_count = before_len / 24, dpt_count = after_len / 16
 * Entries may be misaligned in the read buffer => read with memcpy, not reinterpret_cast.
 * Entries are in unordered_map iteration order, not sorted.
 */
//CHECKPT_END payload entries (format documented above log_checkpoint_end in log_manager.cpp)
lsn_t LogManager::log_checkpoint_end(std::unordered_map<txid_t, lsn_t> ATT,
	std::unordered_map<page_id_t, lsn_t> DPT) {
	//init lrh header 
	LogRecordHeader lrh{};
	lrh.tx_id = NULL; 
	lrh.type = LogType::CHECKPT_END; 
	lrh.crc = 0; //must be 0 while computing so the reader can reproduce it
	std::memset(lrh.reserved, 0, sizeof(lrh.reserved));
 	
	//TODO: look into the reserve() problem from the Logan Smith video 
	std::vector<std::byte> before_img_ATT; 
	std::vector<std::byte> after_img_DPT; 
	before_img_ATT.reserve(sizeof(AttEntry) * ATT.size());
	after_img_DPT.reserve(sizeof(DptEntry) * DPT.size());
	for(const auto& [txid, lastLSN] : ATT){ 
		uint8_t status = 0; //default runnning => where to get this from...? maybe I have to modify ATT 
		AttEntry entry{txid, lastLSN, status, }; 
		std::memset(entry.reserved, 0, sizeof(entry.reserved));
		std::span<const std::byte> bytes = std::as_bytes(std::span{&entry, 1}); 
		before_img_ATT.insert(before_img_ATT.end(), bytes.begin(), bytes.end());
	}
	for(const auto& [pageid, recLSN] :  DPT){ 
		DptEntry entry{pageid, 0, recLSN}; 
		std::span<const std::byte> bytes = std::as_bytes(std::span{&entry, 1}); 
		after_img_DPT.insert(after_img_DPT.end(), bytes.begin(), bytes.end()); 
	}
	//before is ATT, after is DPT 
	return append(lrh, before_img_ATT, after_img_DPT); 
}

//make log durable up to requested LSN, signal completion after fsync returns;
//batches concurrent requests
	//committers waiting at the same time can share an fsync
		//first waiter is leader, write everything in buffer so far
		//all other waiters have a condition variable for their requested target (get_flushed_LSN)
		//when leader is done, notify_all() => if target achieved, return, otherwise try to become leader / fall asleep if u fail

//helpers for durable append 
namespace {

struct Fd {
    int fd = -1;
    explicit Fd(int f) : fd(f) {}
    ~Fd() { if (fd >= 0) ::close(fd); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

//log I/O failure is fatal: print what failed + errno, then abort
[[noreturn]] void fail(const char* what) {
    std::perror(what);
    std::abort();
}

// meta: true = also flush metadata (used for directories).
int sync_fd(int fd, bool meta) {
#ifdef MAC
    (void)meta;
    // F_FULLFSYNC flushes the drive's write cache. Some filesystems
    // (network, FAT) don't support it, so fall back to fsync.
    if (::fcntl(fd, F_FULLFSYNC) == 0) return 0;
    if (errno == ENOTSUP || errno == EINVAL) return ::fsync(fd);
    return -1;
#else
    //return meta ? ::fsync(fd) : ::fdatasync(fd);
	return ::fsync(fd); 
#endif
}

//appends buf to path and fsyncs before returning
void append_durable(const std::filesystem::path& path,
                    std::span<const std::byte> buf) {
	int raw = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_CLOEXEC, 0644); 
	bool created = raw >= 0; 
	if(!created){
		if(errno != EEXIST) fail("open"); 
		raw = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC); 
		if(raw < 0) fail("open"); 
	}
	Fd fd(raw);
	const std::byte* p = buf.data(); 
	size_t left = buf.size();; 
	while(left > 0){
		ssize_t n = ::write(fd.fd, p, left); 
		if(n < 0){
			if(errno == EINTR) continue; 
			fail("write"); 
		}
		p += n; 
		left -= static_cast<std::size_t>(n);
	}

	//DO NOT RETRY ON FAILURE! FAILURE IS FATAL! 
	if(sync_fd(fd.fd, false) != 0) fail("fsync"); 

	if(created){
		auto parent = path.parent_path(); 
		if(parent.empty()) parent = "."; 
		Fd dir(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)); 
		if(dir.fd < 0) fail("open dir"); 
		if(sync_fd(dir.fd, true) != 0) fail("fsync dir"); 
	}
}

//reads exactly n bytes at offset; false if the file ends first
bool read_exact(int fd, std::byte* dst, size_t n, uint64_t offset) {
	while(n > 0){
		ssize_t got = ::pread(fd, dst, n, static_cast<off_t>(offset)); 
		if(got < 0){
			if(errno == EINTR) continue; 
			fail("pread log"); 
		}
		if(got == 0) return false; 
		dst += got; 
		n -= static_cast<size_t>(got); 
		offset += static_cast<uint64_t>(got); 
	}
	return true; 
}

} // namespace

//at startup, find end of valid log by scanning until a record fails its checksum, truncating torn tail 
LogManager::LogManager(std::string absolute_log_file_path)
	: absolute_log_file_path(absolute_log_file_path), currentLSN(0), 
	append_buffer_base_offset(0), append_buffer_fill_offset(0), durable_end_offset(0), 
	flushedLSN(0), flushing_(false) {
	int raw = ::open(absolute_log_file_path.c_str(), O_RDWR | O_CLOEXEC); 
	if(raw < 0){
		if(errno == ENOENT) return; //fresh log, append_durable creates the file 
		fail("open log"); 
	}
	Fd fd(raw); 
	struct stat st; 
	if(::fstat(fd.fd, &st) != 0) fail("fstat log"); 
	const uint64_t file_size = static_cast<uint64_t>(st.st_size); 

	uint64_t offset = 0; //end of the last valid record 
	lsn_t last_lsn = 0; 
	std::vector<std::byte> payload; //before + after images 
	while(file_size - offset >= sizeof(LogRecordHeader)){
		LogRecordHeader lrh; 
		if(!read_exact(fd.fd, reinterpret_cast<std::byte*>(&lrh), sizeof(lrh), offset)) break; 

		const uint64_t payload_len = uint64_t{lrh.before_len} + lrh.after_len; 
		if(lrh.size != sizeof(lrh) + payload_len) break; //also catches a zeroed tail (size == 0) 
		if(payload_len > file_size - offset - sizeof(lrh)) break; //torn record 
		if(lrh.lsn != last_lsn + 1) break; 

		payload.resize(payload_len); 
		if(!read_exact(fd.fd, payload.data(), payload_len, offset + sizeof(lrh))) break; 
		const uint32_t stored_crc = lrh.crc; 
		lrh.crc = 0; //was 0 when append computed it 
		uint32_t crc = crc32c::extend(crc32c::kInit, reinterpret_cast<const std::byte*>(&lrh), sizeof(lrh)); 
		crc = crc32c::finalize(crc32c::extend(crc, payload.data(), payload_len)); 
		if(crc != stored_crc) break; 

		last_lsn = lrh.lsn; 
		offset += lrh.size; 
	}

	//TODO: look into partial recovery, mid-log corruption also drops the valid records after it 
	if(offset < file_size){
		if(::ftruncate(fd.fd, static_cast<off_t>(offset)) != 0) fail("ftruncate log"); 
		if(sync_fd(fd.fd, true) != 0) fail("fsync log"); 
	}
	currentLSN = last_lsn; 
	flushedLSN = last_lsn; 
	append_buffer_base_offset = offset; 
	durable_end_offset = offset; 
}

std::pair<lsn_t, uint32_t> LogManager::copy_to_fill_buffer() { //could have them pass in a span + offset 
	std::scoped_lock<std::mutex> lck(mtx); 
	std::memcpy(fill_buffer, append_buffer, append_buffer_fill_offset);
	std::memset(append_buffer, 0, append_buffer_fill_offset); 
	uint32_t fill_buffer_offset = append_buffer_fill_offset; 
	append_buffer_fill_offset = 0; 
	return {currentLSN, fill_buffer_offset}; 
}

void LogManager::flush_to(lsn_t target) {
	{
		std::scoped_lock<std::mutex> lck(mtx); 
		if(target > currentLSN){
			//TODO: return a failure instead 
			printf("Requested a flush to %llu, currentLSN = %llu\n", target, currentLSN);  
			return; 
		}
	}
//for each thread, wait on condition_variable cv (get_flushed_LSN > target) 
//become leader? 
//acquire mutex 
	//find offset in append buffer of target lsn, copy to fill buffer 
	//give up mutex
	//fsync fill buffer 
		//if it fails, panic 
	//notify_all(cv)
	
	//leader, waiter system 
	std::unique_lock lck(flush_mtx_); 
	while(flushedLSN < target){
		if(!flushing_){
			flushing_ = true; 
			lck.unlock(); //don't hold flush state... ? 
			auto [batch_end_LSN, fill_buffer_offset] = copy_to_fill_buffer(); //
			std::filesystem::path path{absolute_log_file_path}; 
			std::span<const std::byte> buf(fill_buffer, fill_buffer_offset); 
			append_durable(path, buf);
			lck.lock(); 
			flushedLSN = batch_end_LSN; 
			flushing_ = false; 
			flush_cv_.notify_all();
		}else{
			flush_cv_.wait(lck, [&]{
					return flushedLSN >= target || !flushing_; 
				});
		}
	}
}
