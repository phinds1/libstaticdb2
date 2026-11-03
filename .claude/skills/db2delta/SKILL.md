---
name: db2delta
description: create .delta migration files for use with db2delta
allowed-tools: bash
---

Create `.delta` files for `db2delta apply`.

- Name files with a zero-padded/date prefix; they apply in ASCII order, e.g. `2024-01-01_create_schema.delta`.
- Optional header (`key=value` lines) before the first section: `terminator` (default `;`, use `@` for procedures or SQL with `;` in literals), `continue-on-error`, `author`, `logging`.
- `[changeset:NAME]` holds the SQL to apply. NAME must be unique across all files (it is the changelog primary key).
- `[validation:NAME]` holds read-only SQL that checks the changeset worked.
- Never edit an applied changeset; add a new one. There is no rollback.

```ini
author=Alice

[changeset:create_users_table]
CREATE TABLE users (
    id   INTEGER NOT NULL,
    name VARCHAR(64)
);

[validation:users_table_exists]
SELECT COUNT(*) FROM syscat.tables WHERE tabname='USERS';
```

Apply: `db2delta apply -d host[:port]/DB -u user -p pass ./deltas/` (or use `database.env`).
