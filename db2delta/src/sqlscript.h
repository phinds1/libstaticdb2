#ifndef SQLSCRIPT_H
#define SQLSCRIPT_H

/* Parser for the exec-script subcommand: plain ';'-separated SQL files.
 *
 * Format rules:
 *   - statements are separated by ';' (the final statement may omit it)
 *   - blank lines (and whitespace-only lines) are ignored
 *   - lines whose first non-blank characters are '#' or '--' are comments
 *     and are ignored — a ';' inside a comment line does not split
 *   - statements are trimmed; empty statements (e.g. from ';;') are dropped
 */

#define SQLSCRIPT_FILE_MAX (1024 * 1024)  /* 1 MB script limit, same as delta */

typedef struct {
    char **stmts;   /* array of SQL statement strings */
    int    count;
} sqlscript_t;

/* Parse a SQL script from an in-memory string.
 * Returns 0 on success, non-zero on error. */
int sqlscript_parse_string(const char *text, sqlscript_t *out);

/* Parse a SQL script file by path.
 * Returns 0 on success (file readable), non-zero on error. */
int sqlscript_parse_file(const char *path, sqlscript_t *out);

/* Free all memory owned by *s. */
void sqlscript_free(sqlscript_t *s);

#endif /* SQLSCRIPT_H */
