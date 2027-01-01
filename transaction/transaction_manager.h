#pragma once
#include "common/types.h"
#include "logging/log_manager.h"
#include "transaction/transaction.h"
#include <memory>
#include <mutex>
#include <semaphore>
#include <unordered_map>

/*
 * Starts and ends transactions, and owns the ATT. Sits beside the B+ tree: callers begin()
 * here, then pass the Transaction into the tree, which logs its changes under it.
 *
 * Isolation: one ReadWrite transaction at a time. ReadOnly ones never wait, but can see
 * changes that aren't committed yet.
 * TODO(key locks): exclusive key locks, held until the transaction ends, allow concurrent writers.
 * TODO(MVCC): reading from a snapshot hides uncommitted changes without making readers wait.
 *
 * CHOICES TO CHECK before writing transaction_manager.cpp:
 * 1. The manager owns every Transaction; begin() returns a reference that dies at commit().
 *    A unique_ptr is harder to misuse, but dropping one uncommitted breaks the ATT.
 * 2. The writer lock is a binary_semaphore: a mutex must be unlocked by the thread that locked it.
 * 3. A thread that begins a second writer before ending its first waits forever.
 * 4. Ids start at 1 (checkpoint records use 0). RecoveryManager passes in highest id in the log + 1.
 * Gap until abort() exists: a writer that hits an error can only commit its partial changes, or
 * block every later writer.
 */
class TransactionManager{
public:
	//next_txid: after recovery, must be above the highest id in the log. 0 is used by checkpoint records.
	//log must outlive this
	explicit TransactionManager(LogManager& log, txid_t next_txid = 1); 
	TransactionManager(const TransactionManager&) = delete; 
	TransactionManager& operator=(const TransactionManager&) = delete; 

	//ReadWrite: waits until no other writer is active, then logs BEGIN. A thread that calls this
	//again before ending its first writer waits forever. ReadOnly: never waits, logs nothing. 
	//The reference is valid until commit().
	[[nodiscard]] Transaction& begin(TxnMode mode = TxnMode::ReadWrite); 

	//Returns once the transaction is durable: logs COMMIT, flushes up to it, lets the next writer
	//in, logs END. ReadOnly: logs nothing. Destroys txn. 
	void commit(Transaction& txn); 

	//TODO(abort): log ABORT, undo newest first with a CLR each, log END, then let the next writer in
	//void abort(Transaction& txn); 

private: 
	LogManager& log_; 
	//held by the active writer. Not a mutex: begin() and commit() may run on different threads
	std::binary_semaphore writer_slot_{1}; 

	std::mutex mtx_; //guards next_txid_ and att_, never held while flushing the log 
	txid_t next_txid_; 
	//active transactions; checkpoints must skip ReadOnly ones, which have nothing to recover 
	std::unordered_map<txid_t, std::unique_ptr<Transaction>> att_; 
};
