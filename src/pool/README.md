# Stratum Pool (`stratum-pool`)

> **Accountless On-Chain PPLNS Micro-Pool Coordinator for Stratum Local**

`stratum-pool` is a standalone, non-custodial PPLNS (Pay-Per-Last-$N$-Shares) micro-pool coordinator that sits between an upstream Stratum Local template provider (`stratum-locald` or another intermediary) and downstream Stratum Local miners or proxies.

Unlike traditional mining pools that maintain custodial balances and require miners to register Bitcoin addresses inside their username (`userIdentity`), `stratum-pool` operates **100% accountlessly** using native Stratum Local primitives (`MiningJob.unallocatedSats` and `SubmitShare.minerVouts`) and settles all contributor payouts directly in the candidate block's coinbase transaction (`MiningJob.templateVouts`).

---

## Core Architecture: Accountless PPLNS via `unallocatedSats`

A naive on-chain pool design might set `MiningJob.unallocatedSats = 0` so the pool controls 100% of the coinbase outputs in `templateVouts`. However, under Stratum Local rules, `unallocatedSats == 0` instructs downstream miners to submit empty `SubmitShare.minerVouts`—forcing the pool to fall back to Stratum V1-style account registration (`userIdentity = "bc1q....worker"`) just to learn each miner's payout address.

`stratum-pool` eliminates account registration entirely by **always leaving a non-zero finder/active-share reservation in `MiningJob.unallocatedSats` at or above the dust threshold (default `546` sats)**:

1. **Byte-Identical `MiningJob` Broadcasts Preserved**:
   - Every worker connected to `stratum-pool` receives the exact same serialized `MiningJob` frame (`templateVouts = V_pool || T_up`, `unallocatedSats = 546`), preserving zero-copy TCP fan-out and UDP multicast compatibility.
   - Upstream path differentiation uses `MiningJob.jobPrefix = Combine(in_job.jobPrefix, pool_upstream_workerPrefix)` while downstream miners receive session-local LEB4 `workerPrefix` assignments.

2. **PoW-Committed `scriptPubKey` Discovery from Share #1**:
   - Because `MiningJob.unallocatedSats >= 546` on every job, standard autonomous Stratum Local miners automatically construct `SubmitShare.minerVouts` claiming `unallocatedSats` to their configured `scriptPubKey`(s) on **every single share**.
   - Even when a new miner joins the pool and its accumulated PPLNS weight is still well below the `546`-sat dust threshold, its very first `SubmitShare` carries its PoW-committed `scriptPubKey` inside `minerVouts`.
   - `PplnsLedger::recordShareFromVouts` extracts the raw `scriptPubKey`(s) directly from `SubmitShare.minerVouts` and accumulates difficulty in the sliding window from share #1. The moment a contributor's proportional slice crosses `546` sats, their `scriptPubKey` is automatically included in `MiningJob.templateVouts` for all miners.
   - If a miner splits its own `SubmitShare.minerVouts` across multiple outputs (e.g., 70% cold storage, 30% hosting), `PplnsLedger` credits 70% and 30% of that share's difficulty to the respective `scriptPubKey`s automatically.

3. **Cold-Start Safety (Zero Unclaimed Funds)**:
   - When the PPLNS sliding window is empty (cold start) and no `fallback_address` is configured, `stratum-pool` places only the configured pool fee output (if any) into `V_pool` and leaves the **entire remaining block reward** (e.g., 99% of `available_sats`) in `MiningJob.unallocatedSats`.
   - If the very first share submitted to the pool happens to solve a block on cold start, the miner who found it claims the full distributable block reward directly via its own `SubmitShare.minerVouts`.

4. **Associative Coinbase Output Composition ($V_{\text{miner}} \;\|\; V_{\text{pool}} \;\|\; T_{\text{up}}$)**:
   - In Stratum Local, candidate coinbase outputs are assembled in deterministic order:
     $$\text{TxOut}_{\text{total}} = \text{minerVouts} \;\|\; \text{templateVouts}$$
   - When `stratum-pool` synthesizes a downstream job from an upstream job with outputs $T_{\text{up}}$ (which may contain an upstream server fee output followed by the mandatory 0-value BIP 141 SegWit witness commitment `OP_RETURN 0xaa21a9ed...`), `stratum-pool` **prepends** its PPLNS contributor and pool-fee outputs $V_{\text{pool}}$ ahead of $T_{\text{up}}$:
     $$T_{\text{down}} = V_{\text{pool}} \;\|\; T_{\text{up}}$$
   - Downstream miners hash the candidate coinbase with outputs:
     $$V_{\text{miner}} \;\|\; T_{\text{down}} = V_{\text{miner}} \;\|\; (V_{\text{pool}} \;\|\; T_{\text{up}})$$
   - When a downstream share meets the upstream target, `stratum-pool` forwards `SubmitShare` upstream with:
     $$\text{minerVouts}_{\text{up}} = V_{\text{miner}} \;\|\; V_{\text{pool}}$$
   - By associativity of concatenation, $(V_{\text{miner}} \;\|\; V_{\text{pool}}) \;\|\; T_{\text{up}} \equiv V_{\text{miner}} \;\|\; (V_{\text{pool}} \;\|\; T_{\text{up}})$, allowing the upstream `stratum-locald` daemon to reconstruct the exact coinbase transaction hashed by the leaf ASIC without post-PoW mutation.

---

## Reward Division & Accounting Rules

Given an upstream `MiningJob` with `available_sats = base_job.unallocatedSats`:

1. **Upstream Fee Preservation & Sanity Check**:
   - Upstream value outputs in $T_{\text{up}}$ (such as an upstream node operator fee) are preserved intact, and `stratum-pool` only divides `base_job.unallocatedSats`.
   - If the upstream server allocated 100% of the block reward (`unallocatedSats == 0` or `< dust_threshold_sats`), `stratum-pool` rejects the upstream template and logs an error rather than broadcasting an unpayable job.
2. **Finder Reservation**:
   - Reserves `finder_reward_sats` (default `546` sats) in downstream `MiningJob.unallocatedSats`, leaving `pool_budget_sats = available_sats - finder_reward_sats` for the PPLNS ledger (`V_pool`).
3. **Pool Fee & Proportional PPLNS Split**:
   - If `pool_fee_percent > 0` and a valid `pool_fee_address` is configured, deducts `pool_fee_sats = floor(pool_budget_sats * pool_fee_percent / 100.0)`.
   - Divides `distributable_sats = pool_budget_sats - pool_fee_sats` across active `scriptPubKey` contributors in the sliding window ($W$) proportionally to their accumulated difficulty:
     $$\text{share\_sats}_i = \left\lfloor \text{distributable\_sats} \times \frac{D_i}{\sum_j D_j} \right\rfloor$$
4. **Dust Pruning & Exact Remainder Conservation**:
   - Any contributor output below `dust_threshold_sats` (`546` sats) is suppressed from `V_pool` (while their shares remain in the sliding window until they either cross the dust threshold or age out of $W$).
   - Integer truncation remainders and suppressed sub-dust amounts (`rem_sats`) are folded into the pool fee output if a valid pool fee output is emitted, or awarded to the **top contributor** (`payouts[0]`) when `pool_fee_percent == 0`, guaranteeing `sum(V_pool) + out_unallocated_sats == available_sats` to the exact satoshi.
5. **Deterministic Output Ordering**:
   - Contributor outputs in $V_{\text{pool}}$ are sorted descending by `amount_sats` (tie-broken lexicographically by `scriptPubKey`), followed by the pool fee output, followed by $T_{\text{up}}$ (keeping the BIP 141 witness commitment at the highest output index).

---

## CLI Usage

```bash
stratum-pool \
  --upstream tcp://127.0.0.1:3332 \
  --listen tcp://0.0.0.0:3333 \
  --fee 1.0 \
  --fee-address bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4 \
  --window-diff 100000.0
```

| Option | Default | Description |
| :--- | :--- | :--- |
| `-u, --upstream <uri>` | `tcp://127.0.0.1:3332` | Upstream `stratum-locald` or proxy endpoint (`tcp://` or `unix://`). |
| `-l, --listen <uri>` | `tcp://0.0.0.0:3333` | Downstream listen endpoint for miners and proxies. |
| `--fee <percent>` | `0.0` | Pool fee percentage deducted from `available_sats`. |
| `--fee-address <addr>` | *(none)* | Bitcoin address (Bech32/Bech32m/Base58) for pool fee output. |
| `--fallback-address <addr>` | *(none)* | Optional fallback address when the PPLNS window is empty. |
| `--window-diff <diff>` | `10000.0` | Sliding window cumulative difficulty capacity ($N$). |
| `--log-level <level>` | `INFO` | Log verbosity (`DEBUG`, `INFO`, `WARN`, `ERROR`). |
