#pragma once
#include "common/types.h"
#include <atomic>
#include <cstdint>

enum class TxnMode : uint8_t{ ReadWrite, ReadOnly }; 

//goes in AttEntry.status at a checkpoint
enum class TxnState : uint8_t{
	RUNNING = 0, 
	COMMITTING, 	//COMMIT logged, END not yet
	ABORTING 
};

//One transaction's state. Created and owned by TransactionManager, used by one thread at a time.
struct Transaction{
	Transaction(txid_t id, TxnMode mode): id(id), mode(mode) {}
	Transaction(const Transaction&) = delete; 
	Transaction& operator=(const Transaction&) = delete; 

	bool isReadOnly() const { return mode == TxnMode::ReadOnly; }

	const txid_t id; 
	const TxnMode mode; 
	//atomic: a checkpoint reads these while the transaction is running
	std::atomic<TxnState> state{TxnState::RUNNING}; 
	//prev_lsn of this transaction's next record; whoever logs for it must update this 
	std::atomic<lsn_t> last_lsn{INVALID_LSN}; 

	//TODO(abort): in-memory undo list, newest last
	//TODO(key locks): keys locked by this transaction, released when it ends
	//TODO(MVCC): read timestamp / snapshot
};
