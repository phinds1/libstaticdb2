#include "sqlscript.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ── string helpers (same conventions as delta.c) ────────────────────────── */

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    if (!*s) return s;
    char *e = s + strlen(s) - 1;
    while (e > s && isspace((unsigned char)*e)) *e-- = '\0';
    return s;
}

static char *strdup_n(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* ── main parser ─────────────────────────────────────────────────────────── */

int sqlscript_parse_string(const char *text, sqlscript_t *out) {
    memset(out, 0, sizeof(*out));
    if (!text) return -1;

    /* Writable copy to iterate line by line */
    char *buf = strdup_n(text);
    if (!buf) return -1;

    /* Body accumulator: comment and blank lines removed.
     * Kept NUL-terminated at all times. */
    size_t text_len = strlen(text);
    char *body = malloc(text_len + 2);
    if (!body) { free(buf); return -1; }
    size_t body_len = 0;
    body[0] = '\0';

    char *line = buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';

        char *line_copy = trim(line);
        const char *l = line_copy;

        /* Skip blank lines */
        if (!*l) { line = nl ? nl + 1 : NULL; continue; }

        /* Skip comment lines: '#' or '--' (leading whitespace trimmed) */
        if (l[0] == '#' || (l[0] == '-' && l[1] == '-')) {
            line = nl ? nl + 1 : NULL;
            continue;
        }

        /* Append surviving line to body, joined with '\n' */
        size_t ll = strlen(l);
        if (body_len > 0) body[body_len++] = '\n';
        memcpy(body + body_len, l, ll + 1);   /* include NUL */
        body_len += ll;

        line = nl ? nl + 1 : NULL;
    }
    free(buf);

    /* Split body on ';' into trimmed statements */
    int cap = 16;
    out->stmts = malloc((size_t)cap * sizeof(char *));
    if (!out->stmts) { free(body); return -1; }
    out->count = 0;

    char *p = body;
    while (*p) {
        char *end = strchr(p, ';');
        if (!end) end = p + strlen(p);   /* last chunk — no trailing ';' */

        size_t len = (size_t)(end - p);
        char *stmt = malloc(len + 1);
        if (!stmt) { sqlscript_free(out); free(body); return -1; }
        memcpy(stmt, p, len);
        stmt[len] = '\0';

        char *trimmed_stmt = trim(stmt);
        const char *t = trimmed_stmt;
        if (*t) {
            char *stored = strdup_n(t);
            free(stmt);
            if (!stored) { sqlscript_free(out); free(body); return -1; }

            if (out->count >= cap) {
                cap *= 2;
                char **tmp = realloc(out->stmts, (size_t)cap * sizeof(char *));
                if (!tmp) {
                    free(stored);
                    sqlscript_free(out);
                    free(body);
                    return -1;
                }
                out->stmts = tmp;
            }
            out->stmts[out->count++] = stored;
        } else {
            free(stmt);   /* empty statement — drop */
        }

        if (*end == '\0') break;
        p = end + 1;   /* skip ';' */
    }
    free(body);
    return 0;
}

/* ── file wrapper ─────────────────────────────────────────────────────────── */

int sqlscript_parse_file(const char *path, sqlscript_t *out) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    if (sz < 0 || sz > SQLSCRIPT_FILE_MAX) { fclose(f); return -1; }

    char *text = malloc((size_t)sz + 1);
    if (!text) { fclose(f); return -1; }
    size_t nr = fread(text, 1, (size_t)sz, f);
    text[nr] = '\0';
    fclose(f);

    int r = sqlscript_parse_string(text, out);
    free(text);
    return r;
}

/* ── free ────────────────────────────────────────────────────────────────── */

void sqlscript_free(sqlscript_t *s) {
    if (!s) return;
    for (int i = 0; i < s->count; i++) free(s->stmts[i]);
    free(s->stmts);
    s->stmts = NULL;
    s->count = 0;
}
