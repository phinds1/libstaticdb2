-- QA maintenance script — run via: db2delta exec-script
# Safe to run any number of times: exec-script does not record
# anything in the changelog.

-- purge rows older than 30 days
DELETE FROM myapp.audit_log
WHERE created_at < CURRENT TIMESTAMP - 30 DAYS;

-- reorg the table after the purge
CALL SYSPROC.ADMIN_CMD('REORG TABLE myapp.audit_log');

# refresh statistics after the reorg
CALL SYSPROC.ADMIN_CMD('RUNSTATS ON TABLE myapp.audit_log WITH DISTRIBUTION');

-- a final sanity check with no trailing semicolon
VALUES 1
