# Engineering Assignment: Inconclusive IPC Handling in `stratum-locald`

**Target Repository:** `/home/mutatrum/workspace-mut/stratum-local`  
**Focus Area:** Bitcoin Core IPC Consensus Verification & Solution Submission  
**Priority:** High (Consensus Critical)  

---

## 1. Problem Statement

When `stratum-locald` communicates with Bitcoin Core over Cap'n Proto UNIX socket IPC (`interfaces::Mining`), calls to `checkBlock()` or `submitSolution()` can return `inconclusive` (e.g., `inconclusive-not-best-prevblk`, disk flush stalls, concurrent block arrival, or temporary socket timeouts).

### Current Defects in `stratum-locald`:
1. **Validation Cache Poisoning:**  
   In `src/main.cpp`, on the first share of a new template, `templateClient.checkBlock()` is called. If Bitcoin Core returns `inconclusive`, the daemon currently treats this as a fatal consensus failure:
   * It caches the template script validation key as `INVALID`.
   * It rejects the miner's share with `invalidCoinbase`.
   * Every subsequent share from that miner for this template is immediately rejected from the poisoned cache.
2. **Propagating Node Latency/State to Miners:**  
   If an IPC call is inconclusive, propagating errors to downstream miners degrades miner accounting, increments their rejected share counters, and prevents miners from celebrating winning blocks.
3. **Dropping Solutions on Inconclusive Submission:**  
   If `submitSolution()` returns `false` or encounters a temporary node stall, the solved block is dropped rather than retried.

---

## 2. Core Architectural Principles

1. **`inconclusive` is an Internal Node State, NOT a Share Rejection:**  
   An inconclusive result from `bitcoind` means the node cannot definitively establish the tip status at that exact millisecond. The miner's submitted share has valid Proof of Work and valid local structure.
2. **Never Propagate `inconclusive` to Downstream Miners:**  
   Hardware miners (`esp-miner`, Bitaxe, etc.) have no mechanism to handle or retry an inconclusive status. Any status other than `accepted` increments the miner's rejected shares counter and degrades worker efficiency metrics.
3. **Decouple Node Inconclusiveness from Client Accounting:**  
   Miners MUST receive `ShareResponse(status = accepted)` for valid work. All inconclusive states and retries must remain internal to the daemon.

---

## 3. Required Changes

### Component A: `checkBlock()` Inconclusive Handling & Cache Resilience
* **Files:** `src/main.cpp`, `include/stratum-local/common.h`

#### 1. Error Code Classification
Classify `CheckBlockResult` into three categories:
* **Definitive Consensus Valid (`result == true`):**  
  Mark cache entry as `VALID`.
* **Definitive Consensus Rejection (`result == false` with deterministic error):**  
  Errors such as `bad-cb-amount`, `bad-cb-height`, `bad-witness-nonce`, `bad-txnmrklroot`.  
  * Action: Cache entry as `INVALID`.  
  * Action: Reject share with `ShareStatus.invalidCoinbase`.
* **Transient / Inconclusive (`result == false` with transient error):**  
  Errors including `"inconclusive"`, `"inconclusive-not-best-prevblk"`, `"time-too-new"`, `"ipc-exception"`, `"not-connected"`.  
  * Action: **MUST NOT** cache as `INVALID`.
  * Action: Fall back to local structural checks (BIP §5.1 step 5.4).

#### 2. Local Structural Fallback & Provisional Caching
When a transient/inconclusive response occurs:
1. Verify candidate coinbase locally:
   * Total payout satoshis $\le$ `block_reward_remaining` (no inflation).
   * ScriptSig length within consensus limits ($\le 100$ bytes).
   * Valid CompactSize demarcations.
2. If local checks pass:
   * Mark cache entry as `PROVISIONALLY_VALID` (or do not cache, prompting re-check on next share).
   * Return `ShareStatus.accepted` to the miner.
   * Log warning:  
     `[CONSENSUS] Node checkBlock returned inconclusive (%s); accepted share provisionally on local structural checks.`

---

### Component B: `submitSolution()` Inconclusive & Timeout Handling
* **Files:** `src/main.cpp`, `src/ipc/mining_client.cpp`

#### 1. Immediate Non-Blocking Client ACK
When a share satisfies the network target ($\text{hash} \le \text{nbits}$):
* Immediately return `ShareResponse(status = accepted, blockFound = true)` to the miner.
* Do not block `process_share()` waiting synchronously on Bitcoin Core.

#### 2. Asynchronous Retry on Inconclusive Solution
When submitting a winning block to `submitSolution()`:
* If `submitSolution()` returns `true`:
  * Log `🏆 [WINNING BLOCK] Solution accepted by Bitcoin Core and relayed to P2P network!`
* If `submitSolution()` returns `false` or throws an IPC exception (due to tip contention or transient node lockup):
  * **Do NOT discard the block.**
  * Keep the solution task in memory and retry every 150 ms with backoff for up to **15 seconds** (or until the chain tip advances past this block height by $\ge 2$ blocks).
  * Log:  
    `[SOLUTION QUEUE] Upstream submitSolution inconclusive/pending. Retrying (attempt N)...`

---

## 4. Acceptance Criteria & Test Cases

1. **No Cache Poisoning on Inconclusive:**  
   Unit test: Mock `checkBlock()` to return `{valid: false, reason: "inconclusive"}`. Submit a valid share.
   * Assert: Share is accepted (`ShareStatus.accepted`).
   * Assert: Cache entry is NOT `INVALID`.
   * Assert: Subsequent shares for the same template are not blocked with `invalidCoinbase`.
2. **Definitive Error Rejection:**  
   Unit test: Mock `checkBlock()` to return `{valid: false, reason: "bad-cb-amount"}`. Submit a share.
   * Assert: Share is rejected with `ShareStatus.invalidCoinbase`.
   * Assert: Cache entry is recorded as `INVALID`.
3. **No Inconclusive Propagation to Miners:**  
   Inspect all paths generating `ShareResponse`. Confirm that string `"inconclusive"` or status `otherError` is never sent downstream for shares with valid PoW.
4. **Solution Retry on Transient Failure:**  
   Simulate a temporary IPC disconnection when a network-target share arrives. Confirm the miner gets `blockFound = true` immediately, and the daemon retries submission until the node reconnects.
