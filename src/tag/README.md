# `sl-tag` — Coinbase `OP_RETURN` Injector

`sl-tag` is a lightweight, demonstration Stratum Local intermediary that injects one or more 0-satoshi `OP_RETURN` outputs into candidate block coinbases using Stratum Local's associative output composition (`V_miner || V_tag || T_up`) with zero Merkle tree or witness recalculation.

## How It Works

1. **Downstream Jobs:** On each upstream `MiningJob` (Open Mode, `scriptSigLen == 0`), `sl-tag` prepends its serialized 0-satoshi `OP_RETURN` `TxOut`s (`V_tag`) ahead of upstream `templateVouts` (`T_up`), increments `templateVoutCount`, and deducts the added weight from `coinbaseWeightBudget`. The BIP 141 SegWit witness commitment in `T_up` remains last, and `unallocatedSats` is unchanged.
2. **Upstream Shares:** When forwarding shares upstream, `sl-tag` appends `V_tag` after downstream `minerVouts` (`V_miner || V_tag`). Because `(V_miner || V_tag) || T_up == V_miner || (V_tag || T_up)`, the upstream server reconstructs the exact coinbase hashed by the miner.
3. **Dynamic Payloads:** When `--file` / `file=` is configured, `sl-tag` polls the file for changes and immediately re-synthesizes and broadcasts a new downstream `MiningJob` with a fresh `jobId` while retaining prior jobs in its cache so in-flight shares still resolve with their original `OP_RETURN` outputs.

## Quickstart

```bash
# Static UTF-8 text and raw hex OP_RETURN outputs
./build/sl-tag \
  --upstream tcp://127.0.0.1:3332 \
  --listen tcp://0.0.0.0:3334 \
  --text "Mined with Stratum Local" \
  --hex 0xdeadbeef

# Dynamic file-backed payloads (atomic rename to update live jobs)
./build/sl-tag \
  --upstream unix:///run/sl/sl.sock \
  --listen tcp://0.0.0.0:3334 \
  --file /run/sl/tags.txt
```

### Dynamic File Format (`--file`)

Each non-empty, non-`#` line produces one 0-satoshi `OP_RETURN` output:

```text
# Plain UTF-8 text
Mined at home

# Binary commitment (prefix with hex:, optional 0x)
hex:52534b424c4f434b3a01020304
```

An empty or absent file passes jobs through cleanly with no `OP_RETURN` outputs added.
