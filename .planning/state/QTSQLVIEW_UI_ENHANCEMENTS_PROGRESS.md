# QtSqlView UI enhancements — Progress

| Phase | Description | Status |
|-------|-------------|--------|
| 1 | Dark mode + connection fixes | complete |
| 2 | Multi SQL query tabs | complete |
| 3 | Multi table data tabs | complete |
| 4 | Data filter and row limit bar | complete |
| 5 | Cell viewer + INSERT export | complete |
| 6 | DB2 catalog + REORG/RUNSTATS | complete |
| 7 | SQL scripts | complete |
| 8 | Deb packaging | complete |

## Review notes

### Phase 1 — Dark mode + connection fixes

⚠ Dark palette is unconditional (no light-mode toggle) per requirement

⚠ Connections flush to QSettings on every add/edit/remove (saveAll after each mutation); closeEvent call kept as belt-and-braces

⚠ Dark mode + duplicate-connection verified by code inspection and offscreen smoke (no interactive GUI this session); crash-safety probe-verified via test/crashpersistprobe

Files for review:
- `/java/tools/libstaticdb2/main.cpp`
- `/java/tools/libstaticdb2/ConnectionDlg.cpp`
- `/java/tools/libstaticdb2/ConnectionDlg.h`
- `/java/tools/libstaticdb2/MainWindow.cpp`
- `/java/tools/libstaticdb2/common/dbconnection/dblistmodel.cpp`

### Phase 2 — Multi SQL query tabs

⚠ Connection combo is model-driven (QComboBox::setModel on DbListModel); no manual sync code

⚠ Simple Report now binds to the ACTIVE QueryTab's model via indexOf(), not the old fixed enum

⚠ Closing a SQL tab discards its editor content (no prompt yet)

⚠ Phase 2 verified programmatically via test/uitabprobe (48 offscreen checks: tabs, combo sync, retitling, bold, per-tab models, close); bind flow / CSV / file dialogs remain interactive-only regressions

Files for review:
- `/java/tools/libstaticdb2/querytab.cpp`
- `/java/tools/libstaticdb2/querytab.h`
- `/java/tools/libstaticdb2/MainWindow.cpp`
- `/java/tools/libstaticdb2/common/dbconnection/dblistmodel.cpp`

### Phase 3 — Multi table data tabs

⚠ Closing a data tab discards unsubmitted edits (OnManualSubmit model dies with the tab)

⚠ Data tabs survive tree collapse/disconnect of their connection (models hold stale QSqlDatabase like the old shared model did); user closes tabs manually

⚠ Phase 3 verified programmatically via test/uitabprobe (75 offscreen checks: per-table tabs, no duplicates, Schema-tab follow, bold, add/del/save/copy flows, close); DB2 SCHEMA.TABLE titles verified by code inspection only (live DB2 GUI flow not scriptable); blank-row INSERT rejected by Qt ('No Fields to update') — same behavior as the old Data tab, user types values first

Files for review:
- `/java/tools/libstaticdb2/tabledatatab.cpp`
- `/java/tools/libstaticdb2/tabledatatab.h`
- `/java/tools/libstaticdb2/MainWindow.cpp`

### Phase 4 — Data filter and row limit bar

⚠ Limit dialect unknown for some drivers (QODBC, QIBASE, QTDS, QMDBTOOLS): no limit applied + qWarning

⚠ ORDER BY text uses unquoted identifiers; case-sensitive names need manual quoting in the field

⚠ Row limit default 1000 also protects the DB2 driver's fully-cached result sets from huge fetches

⚠ Phase 4 verified programmatically: selectStatement unit checks (LIMIT/FETCH FIRST/no-clause/0=unlimited/WHERE/single ORDER BY) + tab-level probe (limit caps + QSettings persistence, filter, order, header-click ASC/DESC, invalid-filter error path, edit-with-limit); DB2 live-server FETCH FIRST not probed (GUI-only); invalid-filter error DIALOG is modal — covered by code inspection + select() failure path

Files for review:
- `/java/tools/libstaticdb2/common/dbconnection/limitedsqltablemodel.cpp`
- `/java/tools/libstaticdb2/tabledatatab.cpp`

### Phase 5 — Cell viewer + INSERT export

⚠ INSERT literals for ByteArray use X'hex' — verify the target dialect for binary columns

⚠ JSON is shown unhighlighted (only XmlHighlighter exists)

⚠ Cell detection uses EditRole text; very large LOBs (DB2 64 KB cap) may render truncated

⚠ Phase 5 verified programmatically: JSON/XML predicates, CellTextDlg content + highlighter wiring, INSERT export with NULL + quote escaping, full round-trip through the query tab; modal viewer exec and empty-selection info box covered by code inspection

Files for review:
- `/java/tools/libstaticdb2/tabledatatab.cpp`
- `/java/tools/libstaticdb2/celltextdlg.cpp`

### Phase 6 — DB2 catalog + REORG/RUNSTATS

⚠ REORG/RUNSTATS need table authority (DBADM); authorization errors are surfaced, not suppressed

⚠ Catalog views are read-only; only the 7 required SYSCAT objects are listed (full SYSCAT contents stay behind show-systables via the skipped generic path)

⚠ runDb2Admin shows the statement before running — no automatic refresh of stats views afterwards

⚠ Phase 6 verified against the live DB2 container (PDDB): SYSCAT section (7 views, once, last), refresh no-duplication, catalog tab read-only with filter bar, RUNSTATS/REORG via ADMIN_CMD succeed, invalid-table error surfaces; context-menu wiring + confirm dialog are code-inspection only (modal)

⚠ FIXED a real crash found by the probe: TableDataTab kept raw DbTable* that dangle after Refresh Table List (tablelist_clear deletes them) — crash on next tab switch. Tabs now capture connection/sqlName/driver/catalogFlag at construction; reuse check is connection+sqlName

Files for review:
- `/java/tools/libstaticdb2/common/db2/db2tables.cpp`
- `/java/tools/libstaticdb2/common/db2/db2admin.cpp`
- `/java/tools/libstaticdb2/tabledatatab.cpp`
- `/java/tools/libstaticdb2/MainWindow.cpp`

### Phase 7 — SQL scripts

⚠ Scripts are global (not per-connection), stored as files under AppDataLocation/scripts

⚠ Combo refresh happens on tab switch; a script created in another app instance mid-session is not hot-reloaded

⚠ Phase 7 verified programmatically: ScriptStore save/load/remove/sanitize/sort, folder creation, combo sentinel+names+refresh, fresh-tab pickup, editor-never-clobbered on refresh/switch, sentinel loadScript noop; the modal dialogs (save-as, overwrite, replace, delete confirms) are code-inspection only

Files for review:
- `/java/tools/libstaticdb2/scriptstore.cpp`
- `/java/tools/libstaticdb2/querytab.cpp`

### Phase 8 — Deb packaging

⚠ Depends verified on Ubuntu 24.04 (t64-suffixed Qt5 package names)

⚠ dpkg-deb --root-owner-group means build-deb.sh needs no root; binary stays named QtSqlView at /usr/bin

⚠ Interactive apt install not run (no root in session) — verified via dpkg-deb -x extraction + extracted binary runs offscreen

⚠ lintian: single remaining warning no-manual-page (no manpage shipped)

⚠ Packaging extras beyond plan: changelog.gz + copyright file added to satisfy lintian errors; binary stripped in build-deb.sh

Files for review:
- `/java/tools/libstaticdb2/deploy/build-deb.sh`
- `/java/tools/libstaticdb2/README.md`
- `/java/tools/libstaticdb2/deploy/src/usr/share/applications/qtsqlview.desktop`
