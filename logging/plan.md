# Friday, October 16, 6pm 

LogManager, and the accompanying LogRecordHeader are both completed. 
LogRecordHeader currently has two enums over the LogType and LogOperation. LogOperation is only relevant to UPDATE logs, which update records. Otherwise it has standard ARIES information.
    The before image of a checkpoint end log is the ATT, whereas the after image is the DPT. 
LogManager currently batches flushes with a leader that syncs the entire append buffer to the fill buffer, with all other threads waiting on the lock being dropped. Upon wakeup, they check if their targetLSN has been satisfied before they try to acquire the lock. 

# Friday, January 1

The B+ Tree now goes through the BPM, so logging can be wired into both.

Decision: **single writer first**. Only one writing transaction runs at a time until abort and recovery are correct, then add exclusive key locks held until the transaction ends. Latches alone aren't enough: if T1 deletes key 5, T2 inserts key 5 and commits, then T1 aborts, T1's undo can't put key 5 back.

TransactionManager sits beside the B+ Tree, not between it and the query executor. The executor calls begin / commit / abort, then passes the transaction into the tree (`tree.insert(txn, record, len)`), which needs its tx_id and prev_lsn to log.

## Order

1. **BPM flush rule.** A dirty page's LSN must be durable before the page is written; ARIES relies on this invariant.
    - Dirty pages are written from 4 places: `FlushPageUnsafe`, `FlushAllPagesUnsafe`, and `Flush()` on both page guards. Route them through one function that calls `flush_to` first.
    - Track recLSN (first LSN to dirty the page) per frame, for the DPT.
2. **Transaction + TransactionManager, begin / commit only.**
    - begin: assign an id, log BEGIN, add to the ATT.
    - commit: log COMMIT, `flush_to(commit_lsn)`, log END, remove from the ATT.
3. **B+ Tree logging for simple inserts and deletes.** Append the record and set the page header's lsn while still holding the write latch.
4. **Split logging and a persisted root.**
    - One redo-only record per split, holding the after-image of every page it touched, so the CRC makes it all-or-nothing.
    - Keep all of those pages latched until the record is logged. `POOL_SIZE` = 5 is too small for this.
    - Persist `root_page_id`, otherwise a root split is lost on restart.
5. **Abort with CLRs.**
    - log ABORT, undo newest first with one CLR per undo, log END. No flush needed.
    - Undo from an in-memory list on the transaction: LSNs are counters, not file offsets, so prev_lsn can't be followed on disk yet.
    - Undo searches by key, not slot: slots shift, and a split may have moved the row.
    - LogManager needs a way to log a CLR.
6. **RecoveryManager**: Analysis, Redo and Undo, including splits. Test thoroughly, then continue with the rest of components.md.
    - Needs LogManager to read records back, and an LSN => file offset map built during the scan.
    - New transaction ids must start above the highest one in the log.
    - Before checkpoints: the ATT snapshot needs each transaction's real status (always 0 right now).
    - Before checkpoints: fsync the database file once per checkpoint, before the master record points to it. `DiskManager::writePage` only does a pwrite, so a page can be marked clean, and left out of the DPT, while a power failure could still lose it. Also cover pages whose writes are still in progress: they're marked clean before the write finishes.

Later: key locks for concurrent writers.
