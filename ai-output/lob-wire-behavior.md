# LOB + multi-block QRYDTA wire behavior — DB2 LUW 11.5.9 (Phase 1 findings)

Date: 2026-12-02. All facts below are byte-verified against live traces
(`SDB2_TRACE` raw captures) of **PDDB** (`GIS.DGGAME`, real data) and
**TESTDB** (fixtures `SDB2P20_LOBROWS`, `SDB2P20_LOB2`, `SDB2P20_FAT`,
`SDB2P20_FAT2` with `SDB2_QRYBLKSZ=512`). Probe sources: `/tmp/qsvprobe/`
(recreate per plan appendix; do not trust /tmp persistence).

This document answers plan questions Q1–Q7 and is the contract for the
Phase 2 block reader. Companion doc: `ai-output/qrydta-multi-column-bug.md`.

---

## Q1 — Reply shape / server push behaviour

**Non-LOB query** (e.g. `GIS.DGGAME`): the OPNQRY reply chain is
`OPNQRYRM (fmt=0x52, chained) → QRYDSC (fmt=0x53, chained) → QRYDTA
(fmt=0x03, UNchained)` — the FIRST block (up to 32767-byte DSS) is pushed
proactively with the open reply. Blocks 2+ arrive one per CNTQRY. The last
QRYDTA payload ends with an inline SQLCA (SQLCODE +100, SQLSTATE 02000)
marking EOF; a final SQLCARD follows. One CNTQRY reply may contain TWO
chained QRYDTA DSSes (fmt=0x53 + 0x03 pair, observed at QRYBLKSZ=512) —
the reader must treat all QRYDTA payloads as one continuous byte stream.

**LOB query**: the OPNQRY reply carries ONLY `OPNQRYRM + QRYDSC` (both
unchained at the end — `recv_dss_chain` stops after QRYDSC). Nothing else
is pushed at open. Then:
- CNTQRY #1 → the QRYDTA block (row skeletons; LOB columns carry only a
  4-byte length field, no data),
- CNTQRY #2..N → ONE `EXTDTA` DSS per reply (one LOB value), each followed
  by a small SQLCARD in the same reply (the reader must drain the pending
  SQLCARD before/at the next CNTQRY),
- after the block's last LOB value, the next CNTQRY yields the next QRYDTA
  block (or the EOF QRYDTA + SQLCARD at the end).

PEEK evidence: `PEEK none` immediately after every CNTQRY send — the server
never pushes EXTDTA unprompted.

## Q2 — EXTDTA framing for values > 32K (the big one)

Each LOB value = exactly ONE EXTDTA DSS, even at 1 MB. When the value
does not fit a normal DSS the length field is **0xFFFF** and the real size
is derived from the leading DDM object header inside the payload:

- **obj high bit clear** (observed `0x7FFD`): value fits one max-DSS;
  `value_bytes = obj − 5` (obj covers [DDM hdr 4][null byte 1][data]);
  payload = `obj + 2` (the value + ONE 2-byte segment marker).
- **obj = 0x8008** (high bit set): the next 4 bytes are a **BE total value
  size T counting the null byte** (observed 0x8001=32769 for 32768 J's,
  0x9C41=40001, 0x186A1=100001, 0x100001=1048577). value = T − 1.
  The payload = `[DDM hdr 4][total 4][null 1][value + markers]`.

Inside the payload the value is chunked: **2-byte BE segment markers sit at
fixed payload offsets 32761 + k·32767** (k = 0, 1, 2, …). Each marker
`[N]` = 2 + bytes-in-following-chunk; full chunks use `[FF FF]`
(following chunk = 32765 bytes), the last marker carries the exact tail
(observed `[1C 52]`→7248 bytes, `[06 B8]`→1718). Verified:
- 32760 bytes: marker `[00 06]` at payload offset 32761 (data 32756+4).
- 32768: `[00 12]` at 32761 (data 32752+16).
- 40000: `[1C 52]` at 32761 (32752+7248).
- 100000: `[FF FF]`@32761, `[FF FF]`@65528, `[06 B8]`@98295
  (32752+32765+32765+1718).
- 1048576: 32 markers, DSS total 6+8+1+1048576+64 = 1048655 (trace-verified
  end-to-end: the following SQLCARD begins exactly at +1048655).

Marker count formula: `markers = ceil((H + V − 32761) / 32767)` for
H+V > 32761, else 0 — where H = 9 (with total) or 5 (without), V = value
bytes. This formula reproduced every observed DSS span exactly.

## Q3 — NULL vs empty LOB (row skeleton bytes)

For a nullable LOB column the row carries a 1-byte per-column null
indicator: `0xFF`-style (high bit set) = NULL — **no length field, no
EXTDTA**. Empty string = indicator 0x00 + 4-byte length `00 00 00 00`,
also **no EXTDTA**. Non-empty = indicator 0x00 + 4-byte BE length + data in
EXTDTA.

## Q4 — The 4-byte LOB field is a PLAIN BE BYTE LENGTH

Row skeleton for `SELECT ID INT NOT NULL, DOC CLOB NULL`:
`[ID 4 LE][ind 1][len 4 BE]` — the length is the exact value byte count:
0x0FFF=4095, 0x1000=4096, 0x1001=4097, 0x7FF8=32760, 0x8000=32768,
0x9C40=40000, 0x186A0=100000, 0x100000=1048576 all verified. High bit of
the 32-bit field is only set for values ≥ 2^31 (never in our range) — the
old "high bit = externalized, &0x7F extra length bytes" decode is WRONG.
`fdoca_col_wire_size()` must return exactly **4** for LOB columns; the data
is ALWAYS externalized (EXTDTA), never inlined.

## Q5 — QRYDSC / SQLDescribeCol for LOBs

CLOB(1M) reports ODBC type SQL_LONGVARCHAR (−1), colsize 32772 —
keep as-is (display-only; QRYDSC triplet analysis not needed for the fix).

## Q6 — Multiple LOBs / LOB-first order

`SDB2P20_LOB2 (A CLOB, ID INT, B CLOB)` — EXTDTA DSSes arrive in
row-major field order (A of row 1, B of row 1, A of row 2, …). Two LOBs
in one row and LOB-first columns walk identically to the single-LOB case
(same 4-byte fields). `lob_row_start` pairing by row-major counting is
correct once `count_lobs_in_row` counts every non-null LOB field.

## Q7 — Row / block boundary framing (non-LOB; **new finding, root cause
of the GIS.DGGAME 12-of-28 bug**)

DB2 LUW **splits rows mid-value across QRYDTA blocks**. Verified on
`GIS.DGGAME` (32767-byte blocks) and on FAT/FAT2 fixtures with
`SDB2_QRYBLKSZ=512`:

- The QRYDTA payload is ONE continuous byte stream across blocks
  (blocks concatenate; a value cut at a block boundary continues at byte 0
  of the next block's payload with NO prefix).
- **Every row starts with a 2-byte prefix `[FF][00]`** (SQLCAGRP null
  indicator = "no inline SQLCA" + row-group indicator = "data follows"),
  including rows that start mid-block. A split row consumes its prefix in
  the block where it STARTS; its continuation bytes in the next block are
  bare data. The next complete row after a carried split row starts with a
  fresh `[FF][00]`.
- Block 1 of `GIS.DGGAME` (32757-byte payload) = `[FF][00]` + 12 complete
  rows (each `[FF][00]`-prefixed) + the first 1323 bytes of row 13
  (ID 555) — verified by a full programmatic walk decoding valid
  (ID, NAME) pairs; physical row order is heap order (scrambled IDs), NOT
  primary-key order.
- EOF: the LAST QRYDTA payload ends with an inline SQLCA (SQLCODE +100,
  SQLSTATE 02000 — bytes `00 64 00 00 00 30 32 30 30 30 53 51 4C…`),
  followed by a SQLCARD DSS. `drda_fetch`'s existing +100 handling is
  correct.
- `FF 00` ALSO occurs inside rows as per-column NULL indicators
  (nullable col = `FF` + next col indicator `00` + value bytes) — the
  walker must NEVER pattern-match `FF 00` for group detection; it must
  walk columns deterministically (the current per-row `skip = 1 + 1`
  prefix handling in `drda_fetch` is already correct).

**Consequences for the walker (Phase 2 contract):**
1. When `compute_row_wire_size` returns 0 for a row that has ≥2 bytes
   available, the row is TRUNCATED at the block boundary — it must be
   carried into the next block, NOT returned as an empty row (the current
   phantom-row behaviour).
2. `send_cntqry_and_recv` must NOT reset `row_buf`; it must carry
   `row_buf[row_pos..row_buf_used]` to the front and append the new block.
3. After a carried split row completes, the next `[FF][00]` prefix is
   consumed by the normal per-row prefix logic (no special casing).

---

## Reader contract for Phase 2 (what may block, what may not)

- After a **non-LOB** query's open reply, the first block is already in
  the socket (pushed). The reader may read it without sending anything.
- After a **LOB** query's QRYDTA block, the reader must CNTQRY once per
  expected LOB value; each reply = `[EXTDTA][SQLCARD]`. The reader must
  count expected values from the row skeletons (4-byte length fields,
  non-null only) and stop CNTQRYing when they are collected — then the
  next CNTQRY fetches the next QRYDTA. A miscount must end the block with
  a diagnostic, never deadlock on an unprompted read.
- EXTDTA DSS reads with length 0xFFFF must derive the true payload from the
  DDM object header (+ total-size field when 0x8008) and the marker
  formula; the markers at payload offsets 32761+k·32767 are STRIPPED from
  the reassembled value.
- Normal-DSS EXTDTA (small LOBs): value = payload after the 1-byte null
  indicator, size = obj − 5. Extended: size = total − 1.

## Reproduction fixtures (TESTDB, recreated 2026-12-02)

- `SDB2P20_LOBROWS (ID INT NOT NULL, NAME VARCHAR(64), DOC CLOB(1048576))`
  — 300 rows cycling sizes: 0(empty), NULL, 1, 100, 4095, 4096, 4097,
  32760, 32768, 40000, 100000, 1048576; fill char = `'A'+(id%20)` so every
  value is self-describing.
- `SDB2P20_LOB2 (A CLOB(1048576), ID INT, B CLOB(1048576))` — 72 rows,
  cycling A-NULL/B-NULL/both/both-large (i*4000, i*100).
- `SDB2P20_FAT (ID INT NOT NULL, PAD VARCHAR(4000))` — 8×300B + 4×900B
  rows; `SDB2P20_FAT2` — 12×497B rows (exactly one row per 512-byte block).
  Both for QRYBLKSZ=512 block-boundary experiments (no nullable columns —
  zero `FF 00` false-positive noise).
