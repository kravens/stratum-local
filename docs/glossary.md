# Stratum Local: Protocol Glossary (Informative)

This glossary collects protocol-specific terms and field definitions introduced in [BIP Stratum Local](../spec/bip-stratum-local.md).

---

* **`blockreservedweightmax`:** Server configuration ceiling for the coinbase weight reservation in WU (default: 8000). The reservation is the largest absolute `coinbaseWeightNeed` reported by a live downstream session plus the 332 WU block-header and transaction-count envelope, clamped to `[2000, blockreservedweightmax]`, and holds 8000 WU when no session has reported a need.
* **`coinbaseWeightBudget`:** The remaining BIP 141 Weight Units (WU) allocated by the server for miner-supplied coinbase additions (the rolling `minerExtranonce`, `minerGraffiti`, and optional `minerVouts`), computed as the coinbase ceiling minus the base coinbase weight consumed by the server. The ceiling is the node reservation minus the block header and transaction-count weight (332 WU worst case).
* **`coinbaseWeightNeed`:** Absolute BIP 141 coinbase weight in WU that a submitter needs to fit its full intended payout set, including the received base coinbase and every output added downstream or by itself. Restated on every `SubmitShare` and always positive; a share reporting 0 is dropped. Intermediaries add the weight of the payout outputs they folded; servers size the node reservation from the largest live report.
* **Consensus Pre-Validation:** Validating candidate block consensus integrity (via Bitcoin Core's `checkBlock(checkPow = false)` interface) on the first share introducing a new coinbase shape before a block is solved.
* **`merklePath`:** Contiguous byte buffer of 32-byte intermediate SHA256d branch hashes in `MiningJob`, folded with candidate coinbase hash `hash_0` to derive the block header's `merkleRoot`.
* **Miner-Allocated Payouts:** Configuration where `unallocatedSats > 0`, permitting the downstream miner to construct custom coinbase payout outputs in `SubmitShare.minerVouts` (also described as autonomous or solo payout construction).
* **`minerExtranonce`:** Miner's complete extranonce submission (`session.sessionExtranonce || asic_counter`) submitted in `SubmitShare.minerExtranonce`.
* **`minerGraffiti`:** Optional miner-supplied vanity or identification byte slice submitted in `SubmitShare.minerGraffiti`, inserted between `templateGraffiti` and `scriptSigTail` in the candidate coinbase `scriptSig`.
* **`minerVouts`:** Contiguous byte buffer of serialized Bitcoin `TxOut`s constructed by the miner in `SubmitShare` paying custom miner payout addresses from the `unallocatedSats` allocation.
* **`PrefixSlicer`:** The self-describing, prefix-free High-Bit extranonce partitioner allocating disjoint `sessionExtranonce` prefixes to downstream workers and proxies.
* **`scriptSig`:** The candidate coinbase transaction input script, assembled strictly by deterministic concatenation: `scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail`. Total length MUST NOT exceed 100 bytes (BIP 34).
* **`scriptSigHead`:** Server-controlled leading bytes of the candidate coinbase input `scriptSig`, containing the mandatory BIP 34 block height push and optional server/fleet banner or upstream extranonce prefix.
* **`scriptSigLen`:** Required total scriptSig byte length (0 for dynamic Open Mode 2..100 bytes; >0 for exact Closed Mode).
* **`scriptSigTail`:** Optional trailing bytes of the candidate coinbase input `scriptSig` following graffiti (empty when omitted).
* **Server-Allocated Payouts:** Configuration where `unallocatedSats == 0`, meaning the server pre-allocates all candidate block outputs in `MiningJob.templateVouts` and `SubmitShare.minerVouts` MUST be empty (typical of pooled mining).
* **`sessionExtranonce`:** Opaque, unique extranonce prefix assigned to the worker in `RegisterResponse.sessionExtranonce`, prepended to the ASIC rolling counter in `SubmitShare.minerExtranonce`.
* **`templateGraffiti`:** Upstream or pool graffiti tag provided in `MiningJob.templateGraffiti` (e.g. `"/Ocean/"`).
* **`templateVouts`:** Contiguous byte buffer of serialized Bitcoin `TxOut`s provided by the server in `MiningJob` representing mandatory candidate block outputs (such as the BIP 141 SegWit commitment, pool fees, and server payouts).
* **`totalSats`:** Total candidate block reward in satoshis (subsidy + transaction fees = `coinbasevalue`).
* **`unallocatedSats`:** The remaining satoshis allocated by the server in `MiningJob` available for custom miner payout outputs in `SubmitShare.minerVouts`.
* **`versionRollingMask`:** 32-bit mask in `MiningJob` designating which block header version bits the miner is permitted to roll in `SubmitShare.version` (BIP 323 extra-nonce bits and optional soft-fork voting).

