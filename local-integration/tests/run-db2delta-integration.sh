#!/bin/bash
# Run db2delta integration tests against a local DB2 container.
# Usage:
#   ./run-db2delta-integration.sh           # use local.env defaults
#   DB2_TEST_HOST=x ./run-db2delta-integration.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
# shellcheck source=../local.env
source "${SCRIPT_DIR}/../local.env"

DB2_TEST_HOST="${DB2_TEST_HOST:-${DB2_HOST}}"
DB2_TEST_PORT="${DB2_TEST_PORT:-${DB2_PORT}}"
DB2_TEST_DB="${DB2_TEST_DB:-${DB2_DB}}"
DB2_TEST_USER="${DB2_TEST_USER:-${DB2_USERNAME}}"
DB2_TEST_PASS="${DB2_TEST_PASS:-${DB2_PASSWORD}}"
export DB2_TEST_HOST DB2_TEST_PORT DB2_TEST_DB DB2_TEST_USER DB2_TEST_PASS

# ── Ensure db2delta is built ───────────────────────────────────────────────
echo "=== Building db2delta ==="
cd "${REPO_ROOT}"
make db2delta -s

# ── Run snip integration test ──────────────────────────────────────────────
echo ""
echo "=== Running db2delta integration tests against ${DB2_TEST_HOST}:${DB2_TEST_PORT}/${DB2_TEST_DB} ==="
./snip/sniprun db2delta/test/d_integration.c.snip
RC=$?

# ── End-to-end binary smoke tests ─────────────────────────────────────────
DB2DLT="${REPO_ROOT}/db2delta/target/db2delta"
if [[ -x "$DB2DLT" ]]; then
    echo ""
    echo "=== E2E smoke tests with binary ==="

    CS="-d ${DB2_TEST_HOST}:${DB2_TEST_PORT}/${DB2_TEST_DB} -u ${DB2_TEST_USER} -p ${DB2_TEST_PASS}"

    echo "  version subcommand"
    ${DB2DLT} version ${CS} && echo "  ✅ version OK"

    echo "  exec SELECT 1"
    ${DB2DLT} exec ${CS} "SELECT 1 FROM SYSIBM.SYSDUMMY1" && echo "  ✅ exec OK"

    echo "  apply fixtures/sample.delta (first run)"
    ${DB2DLT} apply -x ${CS} "${REPO_ROOT}/db2delta/test/fixtures/sample.delta" && echo "  ✅ apply OK"

    echo "  apply fixtures/sample.delta (second run — idempotent skip)"
    ${DB2DLT} apply -x ${CS} "${REPO_ROOT}/db2delta/test/fixtures/sample.delta" && echo "  ✅ idempotent OK"

    echo "  apply-hash — record changelog rows without running SQL"
    # users table exists from the apply test above. Remove the changelog row
    # to simulate a delta that was applied manually during development.
    ${DB2DLT} exec ${CS} "DELETE FROM DBDELTA_CHANGELOG WHERE CHANGESET='create_users_table'" >/dev/null
    # record-only must succeed even though the changeset's CREATE TABLE would
    # fail if it were actually executed (the table already exists)
    ${DB2DLT} apply-hash -x ${CS} "${REPO_ROOT}/db2delta/test/fixtures/sample.delta" \
        && echo "  ✅ apply-hash OK"
    # a later apply skips the recorded changeset instead of re-running it
    ${DB2DLT} apply -x ${CS} "${REPO_ROOT}/db2delta/test/fixtures/sample.delta" \
        && echo "  ✅ apply skips after apply-hash OK"
    # apply-hash is idempotent
    ${DB2DLT} apply-hash -x ${CS} "${REPO_ROOT}/db2delta/test/fixtures/sample.delta" \
        && echo "  ✅ apply-hash idempotent OK"
    # exactly one .delta file per invocation
    if ${DB2DLT} apply-hash -x ${CS} \
         "${REPO_ROOT}/db2delta/test/fixtures/sample.delta" \
         "${REPO_ROOT}/db2delta/test/fixtures/create_greeting_proc.delta" \
         >/dev/null 2>&1; then
        echo "  ❌ apply-hash should reject two files"
        RC=1
    else
        echo "  ✅ apply-hash two-file rejection OK"
    fi
    # directories are rejected
    if ${DB2DLT} apply-hash -x ${CS} "${REPO_ROOT}/db2delta/test/fixtures" >/dev/null 2>&1; then
        echo "  ❌ apply-hash should reject a directory"
        RC=1
    else
        echo "  ✅ apply-hash directory rejection OK"
    fi

    echo "  exec-script qa script (run 1 — no changelog state)"
    QA_SQL="$(mktemp /tmp/db2delta-qa-XXXXXX.sql)"
    cat > "$QA_SQL" <<'EOF'
# QA maintenance script — safe to run any number of times
-- the users table exists at this point (created by the apply test above)

-- purge: DELETE matching 0 rows is a warning (SQLCODE +100), not a failure
DELETE FROM users WHERE name IS NULL;

CALL SYSPROC.ADMIN_CMD('RUNSTATS ON TABLE users WITH DISTRIBUTION');

-- no trailing semicolon on the last statement
SELECT COUNT(*) FROM users
EOF
    ${DB2DLT} exec-script ${CS} "$QA_SQL" && echo "  ✅ exec-script OK"

    echo "  exec-script run 2 — repeatable, nothing recorded"
    ${DB2DLT} exec-script ${CS} "$QA_SQL" && echo "  ✅ exec-script repeatable OK"

    echo "  exec-script with a failing statement → exit 1"
    BAD_SQL="$(mktemp /tmp/db2delta-bad-XXXXXX.sql)"
    printf 'SELECT 1 FROM SYSIBM.SYSDUMMY1;\nSELECT * FROM DB2DELTA_TEST.QA_NO_SUCH_TABLE;\n' > "$BAD_SQL"
    if ${DB2DLT} exec-script ${CS} "$BAD_SQL" >/dev/null 2>&1; then
        echo "  ❌ exec-script should exit non-zero on SQL error"
        RC=1
    else
        echo "  ✅ exec-script exit code OK"
    fi

    echo "  exec-script on a .delta file (terminator=@ stored procedure)"
    ${DB2DLT} exec ${CS} "DROP PROCEDURE greeting" >/dev/null 2>&1 || true
    ${DB2DLT} exec-script ${CS} "${REPO_ROOT}/db2delta/test/fixtures/create_greeting_proc.delta" \
        && echo "  ✅ exec-script .delta OK"

    echo "  exec-script .delta with -- terminator=@ pragma (repeatable reload)"
    RELOAD_DELTA="$(mktemp /tmp/db2delta-reload-XXXXXX.delta)"
    cat > "$RELOAD_DELTA" <<'EOF'
-- terminator=@
[changeset:reload_greeting_proc]
CREATE OR REPLACE PROCEDURE greeting(IN p_name VARCHAR(50), OUT p_msg VARCHAR(100))
LANGUAGE SQL
BEGIN
  DECLARE v_msg VARCHAR(100);
  SET v_msg = 'Hello, ' || p_name || '!';
  SET p_msg = v_msg;
END@

[validation:greeting_proc_exists]
-- skipped by exec-script: result sets are not checked here
SELECT 1 FROM syscat.routines WHERE routinename = 'GREETING'@
EOF
    ${DB2DLT} exec-script ${CS} "$RELOAD_DELTA" && echo "  ✅ exec-script .delta reload 1 OK"
    ${DB2DLT} exec-script ${CS} "$RELOAD_DELTA" && echo "  ✅ exec-script .delta reload 2 OK (repeatable)"
    rm -f "$RELOAD_DELTA"

    rm -f "$QA_SQL" "$BAD_SQL"

    # Clean up test objects
    ${DB2DLT} exec ${CS} "DROP PROCEDURE greeting" 2>/dev/null || true
    ${DB2DLT} exec ${CS} "DROP TABLE users" 2>/dev/null || true
    ${DB2DLT} exec ${CS} "DELETE FROM DBDELTA_CHANGELOG WHERE CHANGESET='create_users_table'" 2>/dev/null || true
fi

if [[ $RC -eq 0 ]]; then
    echo ""
    echo "✅ All db2delta integration tests passed."
else
    echo ""
    echo "❌ db2delta integration tests FAILED (exit code ${RC})."
fi
exit $RC
