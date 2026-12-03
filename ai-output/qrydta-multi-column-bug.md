# libstaticdb2 — QRYDTA multi-column row decode bug (+2 related fixes, all validated)

Found while integrating QtSqlView with libstaticdb2 (2026-11-26).
This file was written by the QtSqlView DB2-support plan; the plan's ground
rules forbid modifying this repo's source, so the fixes are attached as
patches below. **All three are byte-level validated against both TESTDB and
PDDB on DB2 11.5.9.0** (see "Validation").

## Symptom

`SQLFetch` succeeds but every `SQLGetData` on a **multi-column** result
returns `SQL_ERROR` (or silently wrong values); `SQLRowCount`-style iteration
ends after one row. Single-column queries (e.g. `SELECT COUNT(*)`) work
fine — which is why db2delta's changelog COUNT/lookup queries never hit it.

Reproduction (plain C, against either container):

```sh
gcc -Iinclude test.c libstaticdb2.a -lm && ./a.out
/* SELECT TABSCHEMA, TABNAME, TYPE FROM SYSCAT.TABLES ... → SQLGetData rc=-1 */
/* SELECT IBMREQD, 7, 'txt' FROM SYSIBM.SYSDUMMY1        → SQLGetData rc=-1 */
/* SELECT TABSCHEMA FROM SYSCAT.TABLES                    → works (coincidence) */
```

## Root cause (three related defects in src/drda.c)

DB2 LUW 11.5 QRYDTA rows are laid out as:

    [ SQLCAGRP null indicator 0xFF ]
    [ ONE row-group null indicator byte, observed 0x00 ]     ← not consumed
    [ per-column: (null indicator ONLY if column is nullable) + value ]

1. `drda_fetch()` only skips the SQLCAGRP indicator (skip=1); the row-group
   indicator byte is left in the stream, so the first column's decode reads
   it as its own null indicator.

2. The QRYDSC handler force-sets `nullable = 1` on **all** columns (comment:
   "DB2 LUW always sends a null indicator byte for every column") — this is
   false. Only genuinely-nullable columns carry an indicator; NOT NULL
   columns and literals do not. The forced flag makes
   `compute_row_wire_size`/`fdoca_decode_col` consume phantom indicator
   bytes and desync the walk (often producing `row_bytes == 0` →
   `cur_row_len == 0` → every `SQLGetData` fails with NEED_MORE).

3. The authoritative per-column nullability is available in the SQLDARD
   `SQLTYPE` (bit 0: odd = nullable) that the lib already requests (TYPSQLDA)
   and parses for column names — but it skipped `SQLTYPE+SQLLEN+SQLRES`
   without reading SQLTYPE.

Single-column queries worked by coincidence: the row-group byte masquerades
as the one assumed per-column indicator and the alignment happens to work out.

Byte-level evidence (raw row buffers via a diagnostic probe):

    SELECT 7, 8:      ff | 00 | 07 00 00 00 | 08 00 00 00      (lib read 7, then 0)
    SELECT IBMREQD,7,'txt':
                      ff | 00 | 59 | 07 00 00 00 | 00 03 74 78 74
    CAST(NULL AS INT), 7:
                      ff | 00 | ff | 07 00 00 00   (lib returned 2047/25600 by
                                                     eating into the EOF SQLCA)

(The trailing `00 64 00 00 00 30 32 30 30 30 ...` in the dumps is the inline
EOF SQLCA: SQLCODE +100 LE, SQLSTATE "02000" — the lib's +100 handling itself
is correct.)

## Fix 2: column-name text extraction mangles quoted identifiers

`drda_prepare()` extracts column names from the SQL text (as a substitute
for the QRYDSC names). Its "skip trailing quoted identifiers" logic
consumes a bare quoted name entirely, so a select list like

    SELECT "ID", "TXT" FROM "T"

produces EMPTY column names. Any client that quotes identifiers
(e.g. Qt's QSqlTableModel generates exactly that) then builds broken
statements (`SET "" = ?`, primary keys that match no record fields).

```diff
--- src/drda.c  (drda_prepare, "Find the last identifier token" block)
-                const char *tok_end = item_end;
-                /* Skip trailing quoted identifiers */
-                while (tok_end > item && tok_end[-1] == '"') {
-                    tok_end--;
-                    while (tok_end > item && tok_end[-1] != '"') tok_end--;
-                    if (tok_end > item) tok_end--; /* skip opening quote */
-                    break;
-                }
-                /* Walk backwards to find start of last word */
-                const char *tok_start = tok_end;
-                while (tok_start > item &&
-                       (isalnum((unsigned char)tok_start[-1]) || tok_start[-1] == '_'))
-                    tok_start--;
+                const char *tok_end = item_end;
+                const char *tok_start;
+                if (tok_end > item && tok_end[-1] == '"') {
+                    /* the item ends with a quoted identifier — use the
+                     * quoted content as the column name (a bare quoted
+                     * name like "ID" must not be consumed away to nothing) */
+                    tok_end--;
+                    tok_start = tok_end;
+                    while (tok_start > item && tok_start[-1] != '"')
+                        tok_start--;
+                } else {
+                    /* Walk backwards to find start of last word */
+                    tok_start = tok_end;
+                    while (tok_start > item &&
+                           (isalnum((unsigned char)tok_start[-1]) || tok_start[-1] == '_'))
+                        tok_start--;
+                }
```

## Fix (patch)

```diff
--- src/drda.c
+++ src/drda.c
@@ -1065,13 +1065,12 @@
             } else if (parse_cols && hdr.cp == CP_QRYDSC) {
                 r = fdoca_parse_qrydsc(rb, hdr.len - 4, &stmt->cols);
                 if (r) return r;
-                /* DB2 LUW always sends a null indicator byte for every column
-                 * in QRYDTA, even for columns declared NOT NULL.  Force all
-                 * column descriptors to nullable so that the row-walk functions
-                 * (compute_row_wire_size, fdoca_decode_col) consume those bytes
-                 * correctly. */
-                { int _i; for (_i = 0; _i < stmt->cols.ncols; _i++)
-                    stmt->cols.cols[_i].nullable = 1; }
+                /* The per-column nullability derived from the QRYDSC type bit
+                 * is NOT reliable (DB2 LUW sends QRYDSC types with the low bit
+                 * clear even for nullable result columns, e.g. the view
+                 * SYSIBM.SYSDUMMY1's IBMREQD).  The authoritative nullability
+                 * is in the SQLDARD SQLTYPE (bit 0), applied below when the
+                 * SQLDARD arrives in the same reply chain. */
             } else if (parse_cols && hdr.cp == CP_SQLDARD && stmt) {
@@ -1089,7 +1088,14 @@
                     if (ncols > FDOCA_MAX_COLS) ncols = FDOCA_MAX_COLS;
                     for (int _ci = 0; _ci < ncols; _ci++) {
                         if (buf_remaining(rb) < 12) break;
-                        rb->pos += 12; /* skip SQLTYPE+SQLLEN+SQLRES */
+                        /* SQLTYPE(2) bit 0 is the authoritative nullability
+                         * flag (odd = nullable).  The QRYDSC type bit does
+                         * not match the wire (see QRYDSC handler above). */
+                        uint16_t sqltype = 0;
+                        buf_get_u16(rb, &sqltype);
+                        rb->pos += 10; /* skip SQLLEN(2)+SQLRES(8) */
+                        if (_ci < stmt->cols.ncols)
+                            stmt->cols.cols[_ci].nullable = sqltype & 1u;
                         if (buf_remaining(rb) < 2) break;
                         uint16_t nlen = 0;
                         buf_get_u16(rb, &nlen);
@@ -1455,8 +1461,12 @@
                 }
             } /* end inline SQLCA handling */

-            /* Column data follows directly after the SQLCAGRP indicator.
-             * DB2 LUW QRYDTA rows have no separate "DA" indicator byte. */
+            /* Column data follows after the SQLCAGRP indicator (and any
+             * inline SQLCA), then ONE row-group null indicator byte (SQLDTAGRP
+             * "row present" byte, observed 0x00 on DB2 LUW 11.5).  Individual
+             * per-column null indicators follow only for columns that are
+             * actually nullable (see the SQLDARD fix below). */
+            skip += 1; /* row-group null indicator */
             const uint8_t *col_start = p + skip;
             size_t         col_avail = remaining - skip;
             size_t         row_bytes = compute_row_wire_size(&stmt->cols,
```

Apply with `patch -p0` from the repo root (paths relative to `src/drda.c`),
then `make lib` to rebuild `target/libstaticdb2.a`.

## Validation

Patched copy built in a scratch dir and exercised against both
`db2server-libstaticdb2` (TESTDB, port 50001) and `db2server-pddb`
(PDDB, port 50000), DB2 11.5.9.0:

- `SELECT TABSCHEMA, TABNAME, TYPE FROM SYSCAT.TABLES ...` → correct
  multi-row, multi-column decode (was: SQL_ERROR on every column).
- `SELECT IBMREQD, 7, 'txt' FROM SYSIBM.SYSDUMMY1` → `Y`, `7`, `txt`
  (was: SQL_ERROR).
- `SELECT 7, 8` → `7`, `8` (was: `7`, `0`).
- `SELECT CAST(NULL AS INT), 7` → NULL + `7` (was: `2047`, `25600` —
  walk desynced into the EOF SQLCA).
- `SELECT TABSCHEMA, TABNAME FROM SYSCAT.TABLES` → `GIS`, `DBLOG` ...
  multi-row iteration correct.
- All previously-working single-column cases still pass (`COUNT(*)`,
  `CURRENT SERVER`, literals, CASTs, SYSDUMMY1).
- A full Qt QSqlResult read-path probe (prepare/exec/fetch/record/NULL/
  DML row counts/error mapping) passes against the patched lib.
- Fix 2 validated with Qt's QSqlTableModel end-to-end: `SELECT "ID", "TXT"
  FROM "T"` yields proper column names, and the model's generated
  UPDATE/INSERT/DELETE (submitAll) all execute and persist correctly
  (edit probe, 27 checks).

## Notes

- The QRYDSC `dtype & 1` bit in `parse_cols_from_triplet` was left as-is:
  it is now harmless because SQLDARD overrides `nullable` per column when
  names are requested. If a code path ever parses QRYDSC without a
  SQLDARD (TYPSQLDA not requested), the QRYDSC bit remains an imperfect
  fallback — same as before this patch.
- The inline-SQLCA warning-row path also receives the `skip += 1` because
  the increment happens before `col_start` is computed for both paths; the
  layout assumption there is untested (no warning row was observed), but
  that path was already approximate before the patch.
- CHAR-type results arrive padded with spaces (e.g. `GIS     `); unrelated
  to this bug, consumers can TRIM.
- `SYSIBM.SYSDUMMY1.IBMREQD` contains `'Y'` on DB2 11.5 (not `'1'`).
