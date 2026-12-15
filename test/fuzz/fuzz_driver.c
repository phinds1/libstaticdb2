/*
 * fuzz_driver: throw broken data at libstaticdb2 without a database and see if it crashes, hangs or leaks.
 *
 * Build and run through test/fuzz/run-fuzz.sh (AddressSanitizer + UndefinedBehaviorSanitizer + leak check).
 *
 * Every iteration has its own seed, so any failure can be replayed exactly:  fuzz_driver --one SEED
 *
 * Targets
 *   parsers   random and half-valid bytes into fdoca_parse_qrydsc, sqlca_parse, dss_read_header, dss_ext_payload_len,
 *             ccsid conversion, fdoca_decode_col, fdoca_col_wire_size (buffers are exact-size heap blocks, so
 *             reading one byte too far is reported)
 *   server    a scripted "DB2": a valid reply stream (prepare, open query, QRYDSC, rows, EXTDTA LOBs, end of query,
 *             errors) is damaged (bit flips, bad lengths, truncation, duplicated and deleted pieces, random bytes) and
 *             delivered in random sized pieces; the application side then runs random ODBC calls against it
 *   api       the ODBC calls with NULL pointers, bad handles, bad column numbers, odd buffer sizes, bad types, odd SQL
 *             text, parameters of every kind and length
 * Exit code: 0 clean; a sanitizer report aborts with its own exit code; 3 an iteration hung (more than 5 s).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "buf.h"
#include "ccsid.h"
#include "ddm.h"
#include "drda.h"
#include "dss.h"
#include "fdoca.h"
#include "handles.h"
#include "sqlca.h"
#include "staticdb2/sdb2.h"
#include "staticdb2/sql.h"

/* ------------------------------------------------------------------ random numbers, replay bookkeeping */

static uint64_t rng_s;
static uint64_t cur_seed;
static int last_fd = -1;

static uint64_t rnd(void)
{
    rng_s ^= rng_s << 13;
    rng_s ^= rng_s >> 7;
    rng_s ^= rng_s << 17;
    return rng_s;
}

static uint32_t rn(uint32_t n) { return n ? (uint32_t)(rnd() % n) : 0; }
static int chance(int pct) { return (int)rn(100) < pct; }

static void seed_with(uint64_t s)
{
    cur_seed = s;
    rng_s = s * 0x9E3779B97F4A7C15ull + 0x1234567ull;
    if (rng_s == 0) {
        rng_s = 88172645463325252ull;
    }
    for (int i = 0; i < 4; i++) {
        (void)rnd();
    }
}

static void note_seed(void)
{
    char t[40];
    int n = snprintf(t, sizeof(t), "%llu\n", (unsigned long long)cur_seed);

    if (last_fd >= 0 && n > 0 && pwrite(last_fd, t, (size_t)n, 0) < 0) {
        /* best effort */
    }
}

static void on_alarm(int sig)
{
    char t[80];
    int n = snprintf(t, sizeof(t), "\nHANG: iteration with seed %llu ran for more than 5 s\n", (unsigned long long)cur_seed);

    (void)sig;
    if (write(2, t, (size_t)n) < 0) {
        /* nothing to do */
    }
    _exit(3);
}

/* ------------------------------------------------------------------ byte string helpers */

struct bytes {
    uint8_t *p;
    size_t n, cap;
};

#define SCRIPT_CAP (1u << 20)

static void b_init(struct bytes *b)
{
    b->cap = SCRIPT_CAP;
    b->p = malloc(b->cap);
    b->n = 0;
}

static void b_free(struct bytes *b) { free(b->p); }

static void b_put(struct bytes *b, const void *d, size_t n)
{
    if (b->n + n > b->cap) {
        n = b->cap - b->n;
    }
    if (n) {
        memcpy(b->p + b->n, d, n);
    }
    b->n += n;
}

static void b_u8(struct bytes *b, unsigned v) { uint8_t c = (uint8_t)v; b_put(b, &c, 1); }
static void b_u16(struct bytes *b, unsigned v) { b_u8(b, v >> 8); b_u8(b, v); }
static void b_u32(struct bytes *b, uint32_t v) { b_u16(b, v >> 16); b_u16(b, v & 0xFFFF); }

static void b_rand(struct bytes *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        b_u8(b, (unsigned)rnd());
    }
}

/* DDM object: [len][cp][payload] */
static void ddm(struct bytes *b, unsigned cp, const struct bytes *payload)
{
    b_u16(b, (unsigned)(4 + (payload ? payload->n : 0)));
    b_u16(b, cp);
    if (payload) {
        b_put(b, payload->p, payload->n);
    }
}

/* one DSS: [len][D0][fmt][corr] + payload */
static void dss(struct bytes *b, int fmt, int chained, const struct bytes *payload)
{
    size_t total = 6 + payload->n;

    b_u16(b, (unsigned)(total > 0x7FFF ? 0x7FFF : total));
    b_u8(b, 0xD0);
    b_u8(b, (unsigned)(fmt | (chained ? 0x40 : 0)));
    b_u16(b, 1 + rn(20));
    b_put(b, payload->p, payload->n);
}

/* ------------------------------------------------------------------ valid reply pieces */

static void sqlcard(struct bytes *out, int chained, int err)
{
    struct bytes p;

    b_init(&p);
    p.cap = 256;
    if (!err) {
        b_u8(&p, 0xFF);
    } else {
        static const char *st[] = {"42704", "23505", "08001", "42601", "57033", "40001", "22001"};

        b_u8(&p, 0x00);
        b_u32(&p, (uint32_t)(chance(50) ? -204 : -(int)rn(1000)));
        b_put(&p, st[rn(7)], 5);
        b_put(&p, "SQLERR  ", 8);
        b_u8(&p, chance(70) ? 0xFF : 0x00);
        if (p.p[p.n - 1] == 0x00) {
            for (int i = 0; i < 6; i++) {
                b_u32(&p, rnd());
            }
            b_rand(&p, 11);
            b_u16(&p, rn(3));
            b_rand(&p, 8);
            b_u16(&p, rn(30));
            b_rand(&p, 30);
            b_u16(&p, rn(30));
            b_rand(&p, 30);
        }
        b_u8(&p, 0xFF);
    }
    struct bytes o;

    b_init(&o);
    o.cap = 512;
    ddm(&o, 0x2408, &p);
    dss(out, 2, chained, &o);
    b_free(&o);
    b_free(&p);
}

static void sqlerrrm(struct bytes *out, int chained)
{
    struct bytes p, o;

    b_init(&p);
    b_init(&o);
    b_u16(&p, 6);
    b_u16(&p, 0x1149);
    b_u16(&p, 8);
    ddm(&o, 0x2213, &p);
    dss(out, 2, chained, &o);
    b_free(&p);
    b_free(&o);
}

#define NTYPES 17
static const struct { uint8_t t; int fixed; } types[NTYPES] = {
    {0x02, 4}, {0x04, 2}, {0x16, 8}, {0x0C, 4}, {0x0A, 8}, {0x0E, -1}, {0x20, 10}, {0x22, 8}, {0x24, 26},
    {0x30, -2}, {0x32, -3}, {0x34, -3}, {0x26, -2}, {0x28, -3}, {0xC8, -4}, {0xCA, -4}, {0xBE, 1},
};

struct col {
    uint8_t type;
    uint16_t len;
};

static int gen_cols(struct col *c)
{
    int n = 1 + (chance(10) ? (int)rn(40) : (int)rn(5));

    for (int i = 0; i < n; i++) {
        int k = (int)rn(NTYPES);

        c[i].type = (uint8_t)(types[k].t | (chance(50) ? 1 : 0));
        if (types[k].fixed == -1) {
            c[i].len = (uint16_t)(((1 + rn(31)) << 8) | rn(10));
        } else if (types[k].fixed >= 0) {
            c[i].len = (uint16_t)types[k].fixed;
        } else {
            c[i].len = (uint16_t)(chance(10) ? rn(70000) : 1 + rn(300));
        }
    }
    return n;
}

static void qrydsc(struct bytes *out, const struct col *c, int n)
{
    struct bytes p, o;

    b_init(&p);
    b_init(&o);
    b_put(&p, "\x07\x78\x00\x05\x02\x01\xD0", 7);
    b_u8(&p, (unsigned)(3 + n * 3));
    b_u8(&p, 0x76);
    b_u8(&p, 0xD0);
    for (int i = 0; i < n; i++) {
        b_u8(&p, c[i].type);
        b_u16(&p, c[i].len);
    }
    b_put(&p, "\x06\x71\xF0\xE0\x00\x00", 6);
    ddm(&o, 0x241A, &p);
    dss(out, 2, 1, &o);
    b_free(&p);
    b_free(&o);
}

/* rows for qrydta; LOB values are queued into extdta */
static void gen_rows(struct bytes *rows, struct bytes *extdta, const struct col *c, int n, int nrows)
{
    for (int r = 0; r < nrows; r++) {
        b_u8(rows, 0xFF);                       /* no SQLCA */
        b_u8(rows, 0x00);                       /* row group */
        for (int i = 0; i < n; i++) {
            uint8_t base = c[i].type & ~1u;
            int k;

            if (c[i].type & 1u) {
                int is_null = chance(20);

                b_u8(rows, is_null ? 0x80 : 0x00);
                if (is_null) {
                    continue;
                }
            }
            for (k = 0; k < NTYPES && types[k].t != base; k++) {
            }
            if (k == NTYPES) {
                continue;
            }
            if (types[k].fixed >= 0) {
                b_rand(rows, (size_t)types[k].fixed);
            } else if (types[k].fixed == -1) {
                b_rand(rows, (c[i].len >> 8) / 2 + 1);
            } else if (types[k].fixed == -2) {
                b_rand(rows, c[i].len > 300 ? 300 : c[i].len);
            } else if (types[k].fixed == -3) {
                unsigned l = chance(10) ? rn(5000) : rn(60);

                b_u16(rows, l);
                b_rand(rows, l);
            } else {
                uint32_t l = chance(10) ? rn(40000) : rn(100);

                b_u32(rows, l);
                if (l > 0) {
                    struct bytes o;

                    b_init(&o);
                    b_u8(&o, 0x00);
                    b_rand(&o, l);
                    b_u16(extdta, (unsigned)(o.n + 4 > 0xFFFF ? 0xFFFF : o.n + 4));
                    b_u16(extdta, 0x146C);
                    b_put(extdta, o.p, o.n);
                    b_free(&o);
                }
            }
        }
    }
}

static void qrydta(struct bytes *out, const struct bytes *rows, int chained)
{
    struct bytes o;

    b_init(&o);
    ddm(&o, 0x241B, rows);
    dss(out, 2, chained, &o);
    b_free(&o);
}

static void extdta_dss(struct bytes *out, const struct bytes *ext, int chained)
{
    size_t pos = 0;

    while (pos < ext->n) {
        uint16_t l = (uint16_t)((ext->p[pos] << 8) | ext->p[pos + 1]);
        size_t take = (size_t)l + (l >= 4 ? 0 : 0);
        struct bytes pl;

        if (take < 4 || pos + take > ext->n) {
            break;
        }
        b_init(&pl);
        b_put(&pl, ext->p + pos, take);
        dss(out, 3, chained, &pl);
        b_free(&pl);
        pos += take;
    }
}

static void endqryrm(struct bytes *out, int chained)
{
    struct bytes p, o;

    b_init(&p);
    b_init(&o);
    b_u16(&p, 6);
    b_u16(&p, 0x1149);
    b_u16(&p, 4);
    ddm(&o, 0x220B, &p);
    dss(out, 2, chained, &o);
    b_free(&p);
    b_free(&o);
}

static void opnqryrm(struct bytes *out)
{
    struct bytes p, o;

    b_init(&p);
    b_init(&o);
    b_u16(&p, 6);
    b_u16(&p, 0x1149);
    b_u16(&p, 0);
    b_u16(&p, 12);
    b_u16(&p, 0x215B);
    b_u32(&p, 0);
    b_u32(&p, 0);
    ddm(&o, 0x2205, &p);
    dss(out, 2, 1, &o);
    b_free(&p);
    b_free(&o);
}

/* ------------------------------------------------------------------ damage */

static void mutate(struct bytes *s)
{
    int ops = 1 + (int)rn(6);

    while (ops-- > 0 && s->n > 0) {
        size_t at = rn((uint32_t)s->n);

        switch (rn(11)) {
        case 0:
            s->p[at] ^= (uint8_t)(1u << rn(8));
            break;
        case 1:
            s->p[at] = (uint8_t)rnd();
            break;
        case 2: {
            static const uint8_t v[] = {0x00, 0xFF, 0x7F, 0x80, 0x01, 0x40, 0xD0};

            s->p[at] = v[rn(sizeof(v))];
            break;
        }
        case 3:
            if (at + 2 <= s->n) {
                static const uint16_t v[] = {0, 1, 3, 4, 5, 6, 0x7FFF, 0x8000, 0xFFFF, 0x7FFE, 0x8001, 0x0100};
                uint16_t x = v[rn(sizeof(v) / sizeof(v[0]))];

                s->p[at] = (uint8_t)(x >> 8);
                s->p[at + 1] = (uint8_t)x;
            }
            break;
        case 4:
            s->n = at;                                              /* truncate */
            break;
        case 5: {                                                   /* delete a range */
            size_t len = 1 + rn(64);

            if (at + len > s->n) {
                len = s->n - at;
            }
            memmove(s->p + at, s->p + at + len, s->n - at - len);
            s->n -= len;
            break;
        }
        case 6: {                                                   /* insert random bytes */
            size_t len = 1 + rn(32);

            if (s->n + len < s->cap) {
                memmove(s->p + at + len, s->p + at, s->n - at);
                for (size_t i = 0; i < len; i++) {
                    s->p[at + i] = (uint8_t)rnd();
                }
                s->n += len;
            }
            break;
        }
        case 7: {                                                   /* duplicate a range */
            size_t len = 1 + rn(200);

            if (at + len > s->n) {
                len = s->n - at;
            }
            if (s->n + len < s->cap) {
                memmove(s->p + at + len, s->p + at, s->n - at);
                memcpy(s->p + at + len, s->p + at, len > s->n - at ? 0 : len);
                s->n += len;
            }
            break;
        }
        case 8:
            if (at + 4 <= s->n) {                                   /* a 32-bit length gone wild */
                uint32_t v = chance(50) ? 0xFFFFFFFFu : (uint32_t)rnd();

                s->p[at] = (uint8_t)(v >> 24);
                s->p[at + 1] = (uint8_t)(v >> 16);
                s->p[at + 2] = (uint8_t)(v >> 8);
                s->p[at + 3] = (uint8_t)v;
            }
            break;
        case 9:
            s->p[at] = (uint8_t)(s->p[at] + 1);
            break;
        default:
            s->p[at] = (uint8_t)(s->p[at] - 1);
            break;
        }
    }
}

/* ------------------------------------------------------------------ scripted server */

static struct bytes script;
static size_t spos;
static int chunk_max;
static int sent_count;

static int mock_send(void *ctx, const uint8_t *d, size_t n)
{
    (void)ctx;
    (void)d;
    (void)n;
    sent_count++;
    return chance(1) ? SDB2_ERR_NET : SDB2_OK;
}

static int mock_recv(void *ctx, uint8_t *buf, size_t len, size_t *nread)
{
    size_t avail = script.n - spos, n;

    (void)ctx;
    if (avail == 0) {
        return SDB2_ERR_NET;                   /* the server went away */
    }
    n = len < avail ? len : avail;
    if (chunk_max > 0 && n > (size_t)chunk_max) {
        n = 1 + rn((uint32_t)chunk_max);
        if (n > avail) {
            n = avail;
        }
    }
    memcpy(buf, script.p + spos, n);
    spos += n;
    *nread = n;
    return SDB2_OK;
}

static drda_conn_t *make_conn(void)
{
    drda_conn_t *c = calloc(1, sizeof(*c));

    c->fd = -1;
    buf_init(&c->send_buf, 4096);
    buf_init(&c->recv_buf, 4096);
    c->io_send = mock_send;
    c->io_recv = mock_recv;
    c->autocommit = chance(50);
    (void)ccsid_utf8_to_wire(CCSID_EBCDIC, (const uint8_t *)"TESTDB", 6, c->rdbnam_ebcdic, 18);
    return c;
}

static void build_select_script(struct bytes *s)
{
    struct col cols[64];
    int n = gen_cols(cols);
    int blocks = 1 + (int)rn(4), i;
    struct bytes ext;

    b_init(&ext);
    sqlcard(s, 0, chance(5));                                       /* PRPSQLSTT */
    if (chance(30)) {
        sqlcard(s, 0, 0);                                           /* sometimes a DSCSQLSTT-sized extra */
    }
    opnqryrm(s);                                                    /* OPNQRY */
    qrydsc(s, cols, n);
    for (i = 0; i < blocks; i++) {
        struct bytes rows;
        int last = i == blocks - 1;

        b_init(&rows);
        gen_rows(&rows, &ext, cols, n, (int)rn(12));
        qrydta(s, &rows, !last || chance(50));
        b_free(&rows);
        if (ext.n) {
            extdta_dss(s, &ext, !last);
            ext.n = 0;
        }
    }
    if (chance(60)) {
        endqryrm(s, chance(30));
        if (chance(30)) {
            sqlcard(s, 0, 0);
        }
    }
    for (i = 0; i < 4; i++) {                                       /* CLSQRY, commit, etc. */
        sqlcard(s, 0, chance(10));
    }
    b_free(&ext);
}

static void build_exec_script(struct bytes *s)
{
    sqlcard(s, 0, chance(5));
    if (chance(20)) {
        sqlerrrm(s, 1);
        sqlcard(s, 0, 1);
    }
    for (int i = 0; i < 6; i++) {
        if (chance(30)) {
            sqlerrrm(s, chance(50));
        }
        sqlcard(s, chance(10), chance(40));
    }
}

/* ------------------------------------------------------------------ odd values for the API */

static const SQLSMALLINT ctypes[] = {SQL_C_CHAR, SQL_C_LONG, SQL_C_SHORT, SQL_C_SBIGINT, SQL_C_FLOAT, SQL_C_DOUBLE,
                                     SQL_C_BINARY, SQL_C_DEFAULT, SQL_C_BIT, 0, -1, 77, 9999, -9999};
#define NCTYPES ((int)(sizeof(ctypes) / sizeof(ctypes[0])))

static SQLSMALLINT any_ctype(void) { return chance(85) ? ctypes[rn(9)] : (chance(50) ? ctypes[9 + rn(5)] : (SQLSMALLINT)rnd()); }

static SQLLEN odd_len(void)
{
    static const SQLLEN v[] = {0, 1, 2, 3, 7, 8, 15, 16, 63, 64, 100, 255, 256, 511, 512, 513, 4095, 4096, 4097, 5000, 70000};

    return v[rn(sizeof(v) / sizeof(v[0]))];
}

static char *odd_sql(size_t *len)
{
    static const char *tmpl[] = {
        "SELECT a, b FROM t WHERE c = ? AND d = ?", "INSERT INTO t (a, b) VALUES (?, ?)", "UPDATE t SET c = c || ? WHERE id = ?",
        "SELECT ? FROM SYSIBM.SYSDUMMY1", "VALUES (?, ?, ?)", "WITH x AS (SELECT 1 FROM t) SELECT * FROM x", "DELETE FROM t",
        "select 'it''s ?', ? from t", "SELECT \"a\", f(x, (y)) AS z, ',' FROM t", "SELECT", "", "?", "'", "\"", "SELECT ,,,, FROM",
        "SELECT (((((((((( FROM", "SELECT a b c d e f FROM t",
    };
    const char *t = tmpl[rn(sizeof(tmpl) / sizeof(tmpl[0]))];
    size_t n = strlen(t), cap = n + 1 + (chance(5) ? 40000 : 64);
    char *s = malloc(cap);

    memcpy(s, t, n);
    if (cap > n + 64) {
        memset(s + n, '?', cap - n - 1);                            /* long statement full of markers */
        n = cap - 1;
    }
    s[n] = '\0';
    for (int k = (int)rn(4); k > 0 && n > 0; k--) {
        s[rn((uint32_t)n)] = (char)(chance(30) ? '\'' : (chance(50) ? '?' : (int)(rnd() & 0x7F) | 1));
    }
    *len = n;
    return s;
}

struct held {
    void *p[200];
    int n;
};

static void *hold(struct held *h, size_t n)
{
    void *p = malloc(n ? n : 1);

    if (h->n < 200) {
        h->p[h->n++] = p;
    } else {
        free(p);
        return NULL;
    }
    return p;
}

static void bind_random_param(SQLHSTMT st, struct held *h, SQLLEN *inds)
{
    SQLUSMALLINT pn = (SQLUSMALLINT)(chance(90) ? 1 + rn(4) : rn(300));
    SQLSMALLINT ct = any_ctype();
    SQLLEN len = chance(30) ? odd_len() : (SQLLEN)rn(40);
    size_t sz = (size_t)len + 1;
    SQLLEN *ind = hold(h, sizeof(SQLLEN));      /* one indicator per binding: sharing one would give a buffer another's length */
    uint8_t *v;

    (void)inds;
    if (!ind) {
        return;
    }

    if (sz < 16) {
        sz = 16;
    }
    v = hold(h, sz);
    if (!v) {
        return;
    }
    for (size_t i = 0; i < sz; i++) {
        v[i] = chance(60) ? (uint8_t)('a' + rn(26)) : (chance(30) ? '\'' : (uint8_t)rnd());
    }
    if (ct == SQL_C_CHAR) {
        v[len] = '\0';
        if (chance(70)) {
            for (SQLLEN i = 0; i < len; i++) {
                if (v[i] == 0) {
                    v[i] = 'x';
                }
            }
        }
    }
    switch (rn(5)) {
    case 0:
        *ind = SQL_NULL_DATA;
        break;
    case 1:
        *ind = SQL_NTS;
        break;
    case 2:
        *ind = 0;
        break;
    default:
        *ind = len;
        break;
    }
    if (ct != SQL_C_CHAR && ct != SQL_C_BINARY && *ind > 8) {
        *ind = 8;
    }
    if (ct == SQL_C_CHAR && *ind == SQL_NTS) {
        v[sz - 1] = '\0';
        for (size_t i = 0; i + 1 < sz; i++) {
            if (v[i] == 0) {
                v[i] = 'z';
            }
        }
    }
    (void)SQLBindParameter(st, pn, SQL_PARAM_INPUT, ct, (SQLSMALLINT)rnd(), (SQLULEN)rnd(), (SQLSMALLINT)rnd(),
                           chance(5) ? NULL : v, len, chance(5) ? NULL : ind);
}

static void random_calls(SQLHSTMT st, SQLHDBC dbc, struct held *h)
{
    static SQLLEN inds[8];
    SQLLEN ind2 = 0;
    int calls = 5 + (int)rn(40);

    while (calls-- > 0) {
        switch (rn(16)) {
        case 0:
        case 1:
        case 2:
        case 3:
            (void)SQLFetch(st);
            break;
        case 4:
        case 5: {
            SQLUSMALLINT col = (SQLUSMALLINT)(chance(80) ? rn(8) : rnd());
            SQLSMALLINT ct = any_ctype();
            SQLLEN bl = odd_len();
            size_t sz = (size_t)bl;         /* the buffer really is bl bytes: DEFAULT can become text */
            void *buf = chance(5) ? NULL : hold(h, sz < 16 ? 16 : sz);   /* numeric types always write 2..8 bytes */

            if (sz > 70000) {
                break;
            }
            (void)SQLGetData(st, col, ct, buf, (SQLLEN)(buf ? sz : 0), chance(10) ? NULL : &ind2);
            break;
        }
        case 6: {
            SQLCHAR name[64];
            SQLSMALLINT nl, dt, dd, nu;
            SQLULEN cs;

            (void)SQLDescribeCol(st, (SQLUSMALLINT)(chance(80) ? rn(8) : rnd()), chance(10) ? NULL : name,
                                 (SQLSMALLINT)(chance(20) ? 0 : chance(10) ? -5 : 64), chance(10) ? NULL : &nl,
                                 chance(10) ? NULL : &dt, chance(10) ? NULL : &cs, chance(10) ? NULL : &dd, chance(10) ? NULL : &nu);
            break;
        }
        case 7: {
            SQLSMALLINT n;

            (void)SQLNumResultCols(st, chance(10) ? NULL : &n);
            (void)SQLNumParams(st, chance(10) ? NULL : &n);
            break;
        }
        case 8: {
            SQLUSMALLINT col = (SQLUSMALLINT)(chance(80) ? 1 + rn(6) : rnd());
            SQLSMALLINT ct = any_ctype();
            size_t sz = (size_t)odd_len();
            void *buf = chance(10) ? NULL : hold(h, sz < 16 ? 16 : sz);

            (void)SQLBindCol(st, col, ct, buf, (SQLLEN)(buf ? sz : 0), chance(10) ? NULL : (SQLLEN *)hold(h, sizeof(SQLLEN)));
            break;
        }
        case 9:
            bind_random_param(st, h, inds);
            break;
        case 10:
            (void)SQLExecute(st);
            break;
        case 11: {
            SQLCHAR state[8], msg[40];
            SQLINTEGER nat;
            SQLSMALLINT ml;

            int on_dbc = chance(15);        /* the handle type must match the handle: the driver cannot tell otherwise */

            (void)SQLGetDiagRec(on_dbc ? SQL_HANDLE_DBC : SQL_HANDLE_STMT, on_dbc ? (SQLHANDLE)dbc : (SQLHANDLE)st,
                                (SQLSMALLINT)(chance(80) ? 1 : (int)rn(5) - 2), chance(10) ? NULL : state, chance(10) ? NULL : &nat,
                                chance(10) ? NULL : msg, (SQLSMALLINT)(chance(30) ? 0 : chance(10) ? -1 : 40), chance(10) ? NULL : &ml);
            break;
        }
        case 12: {
            char out[64];
            SQLSMALLINT len;

            (void)SQLGetDiagField(SQL_HANDLE_STMT, st, 1, (SQLSMALLINT)(chance(70) ? 6 + (int)rn(6) : (int)rnd()), out,
                                  (SQLSMALLINT)(chance(20) ? 0 : 64), &len);
            break;
        }
        case 13:
            {
                SQLUSMALLINT opt = (SQLUSMALLINT)(chance(85) ? rn(5) : rnd());

                if (opt != SQL_DROP) {      /* using a dropped handle is the caller's bug, not the driver's */
                    (void)SQLFreeStmt(st, opt);
                }
            }
            break;
        case 14: {
            SQLLEN rc;

            (void)SQLRowCount(st, chance(10) ? NULL : &rc);
            (void)SQLEndTran(SQL_HANDLE_DBC, dbc, (SQLSMALLINT)rn(3));
            break;
        }
        default:
            (void)SQLSetConnectAttr(dbc, (SQLINTEGER)(chance(50) ? SQL_ATTR_AUTOCOMMIT : (int)rnd()), (SQLPOINTER)(intptr_t)rn(3), 0);
            break;
        }
    }
}

/* ------------------------------------------------------------------ one iteration of the server / api targets */

static void iter_server(void)
{
    struct held h = {{0}, 0};
    drda_conn_t *conn = make_conn();
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT st;
    size_t sql_len;
    char *sql;
    static SQLLEN prep_inds[8];     /* bound parameters keep pointing at these */

    b_init(&script);
    spos = 0;
    chunk_max = chance(40) ? 0 : 1 + (int)rn(chance(50) ? 8 : 500);
    sent_count = 0;
    if (chance(70)) {
        build_select_script(&script);
    } else {
        build_exec_script(&script);
    }
    if (chance(85)) {
        mutate(&script);
    }
    if (chance(3)) {
        script.n = 0;
        b_rand(&script, rn(2000));                                  /* pure noise */
    }

    SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env);
    SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER)(intptr_t)SQL_OV_ODBC3, 0);
    SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc);
    ((sdb2_dbc_t *)dbc)->conn = conn;
    ((sdb2_dbc_t *)dbc)->autocommit = conn->autocommit;
    SQLAllocHandle(SQL_HANDLE_STMT, dbc, &st);

    sql = odd_sql(&sql_len);
    switch (rn(3)) {
    case 0:
        (void)SQLExecDirect(st, (SQLCHAR *)sql, SQL_NTS);
        break;
    case 1:
        (void)SQLPrepare(st, (SQLCHAR *)sql, SQL_NTS);
        for (int i = (int)rn(4); i > 0; i--) {
            bind_random_param(st, &h, prep_inds);
        }
        (void)SQLExecute(st);
        break;
    default:
        (void)SQLExecDirect(st, (SQLCHAR *)sql, (SQLINTEGER)(chance(50) ? (int)sql_len : (int)rn((uint32_t)sql_len + 1)));
        break;
    }
    random_calls(st, dbc, &h);
    free(sql);

    SQLFreeHandle(SQL_HANDLE_STMT, st);
    ((sdb2_dbc_t *)dbc)->conn = NULL;
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
    for (int i = 0; i < h.n; i++) {
        free(h.p[i]);
    }
    buf_free(&conn->send_buf);
    buf_free(&conn->recv_buf);
    free(conn);
    b_free(&script);
}

/* the same calls on handles that are not set up properly */
static void iter_api(void)
{
    struct held h = {{0}, 0};
    SQLHENV env = NULL;
    SQLHDBC dbc = NULL;
    SQLHSTMT st = NULL;
    SQLCHAR text[] = "SELECT 1 FROM T";

    {
        SQLHANDLE junk = NULL;
        SQLSMALLINT ht = (SQLSMALLINT)(chance(70) ? rn(4) : rnd());

        /* bad handle types and bad parents: whatever it hands back, give it back */
        if (SQLAllocHandle(ht, chance(30) ? NULL : (SQLHANDLE)&h, chance(10) ? NULL : &junk) == SQL_SUCCESS && junk) {
            (void)SQLFreeHandle(ht, junk);
        }
    }
    (void)SQLFreeHandle((SQLSMALLINT)rn(6), NULL);
    SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env);
    (void)SQLSetEnvAttr(env, (SQLINTEGER)rnd(), (SQLPOINTER)(intptr_t)rnd(), 0);
    SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc);
    SQLAllocHandle(SQL_HANDLE_STMT, dbc, &st);                      /* not connected */
    if (st) {
        (void)SQLExecDirect(st, chance(30) ? NULL : text, SQL_NTS);
        (void)SQLPrepare(st, text, chance(50) ? SQL_NTS : (SQLINTEGER)rn((uint32_t)sizeof(text)));
        (void)SQLExecute(st);
        random_calls(st, dbc, &h);
        SQLFreeHandle(SQL_HANDLE_STMT, st);
    }
    {
        static const char *conns[] = {"", ";;;;", "HOSTNAME=", "PORT=99999999999;DATABASE=x", "HOSTNAME=127.0.0.1;PORT=1;DATABASE=x;UID=a;PWD=b",
                                      "UID=;PWD=;HOSTNAME=;PORT=-1", "=====;;;", "HOSTNAME=a;HOSTNAME=b;PORT=abc"};
        char big[600];

        memset(big, 'A', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';
        if (chance(10)) {
            (void)SQLDriverConnect(dbc, NULL, (SQLCHAR *)big, SQL_NTS, NULL, 0, NULL, SQL_DRIVER_NOPROMPT);
        } else if (chance(50)) {
            (void)SQLDriverConnect(dbc, NULL, (SQLCHAR *)conns[rn(8)], SQL_NTS, NULL, 0, NULL, SQL_DRIVER_NOPROMPT);
        } else {
            {
                const char *cn = conns[rn(8)];

                /* a length must not be longer than the text: that would be the caller's bug */
                (void)SQLConnect(dbc, (SQLCHAR *)cn, (SQLSMALLINT)(chance(50) ? SQL_NTS : (int)rn((uint32_t)strlen(cn) + 1)), (SQLCHAR *)"u", SQL_NTS,
                                 (SQLCHAR *)"p", SQL_NTS);
            }
        }
    }
    (void)SQLDisconnect(dbc);
    (void)SQLDisconnect(NULL);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
    for (int i = 0; i < h.n; i++) {
        free(h.p[i]);
    }
}

/* ------------------------------------------------------------------ parsers on their own */

static uint8_t *exact(const uint8_t *src, size_t n)
{
    uint8_t *p = malloc(n ? n : 1);

    if (n) {
        memcpy(p, src, n);
    }
    return p;
}

static void iter_parsers(void)
{
    struct bytes s;
    struct col cols[64];
    int n = gen_cols(cols);

    b_init(&s);
    switch (rn(6)) {
    case 0: {                                                       /* QRYDSC triplets */
        struct bytes full;
        buf_t b;
        fdoca_result_t r = {0};

        b_init(&full);
        qrydsc(&full, cols, n);
        s.n = 0;
        b_put(&s, full.p + 10, full.n > 10 ? full.n - 10 : 0);       /* skip DSS+DDM headers */
        b_free(&full);
        if (chance(80)) {
            mutate(&s);
        }
        buf_init(&b, s.n + 1);
        buf_put_bytes(&b, s.p, s.n);
        buf_flip(&b);
        int rc = fdoca_parse_qrydsc(&b, chance(70) ? s.n : (size_t)rnd() % 100000, &r);

        if (rc == SDB2_OK) {
            fdoca_result_free(&r);
        }
        buf_free(&b);
        break;
    }
    case 1: {                                                       /* SQLCA */
        struct bytes full, pay;
        buf_t b;
        sdb2_sqlca_t ca;

        b_init(&full);
        sqlcard(&full, 0, chance(80));
        pay.p = full.p + 10;
        pay.n = full.n > 10 ? full.n - 10 : 0;
        s.n = 0;
        b_put(&s, pay.p, pay.n);
        b_free(&full);
        if (chance(80)) {
            mutate(&s);
        }
        buf_init(&b, s.n + 1);
        buf_put_bytes(&b, s.p, s.n);
        buf_flip(&b);
        (void)sqlca_parse(&b, &ca);
        buf_free(&b);
        break;
    }
    case 2: {                                                       /* DSS header and extended length */
        buf_t b;
        dss_hdr_t hd;
        size_t out;
        size_t len = rn(40);

        b_rand(&s, len);
        if (len > 2 && chance(50)) {
            s.p[2] = 0xD0;
        }
        if (len > 1 && chance(30)) {
            s.p[0] = s.p[1] = 0xFF;
        }
        buf_init(&b, s.n + 1);
        buf_put_bytes(&b, s.p, s.n);
        buf_flip(&b);
        (void)dss_read_header(&b, &hd);
        buf_free(&b);
        uint8_t *e = exact(s.p, s.n);

        (void)dss_ext_payload_len(e, s.n, &out);
        free(e);
        break;
    }
    case 3: {                                                       /* character conversion */
        static const int ccs[] = {CCSID_UTF8, CCSID_ASCII, CCSID_EBCDIC, CCSID_EBCDIC_US, 0, -1, 1200, 65535, 500};
        size_t len = rn(300), cap = rn(400);

        b_rand(&s, len);
        uint8_t *in = exact(s.p, len), *out = malloc(cap ? cap : 1);

        (void)ccsid_wire_to_utf8(ccs[rn(9)], in, len, out, cap);
        (void)ccsid_utf8_to_wire(ccs[rn(9)], in, len, out, cap);
        free(in);
        free(out);
        break;
    }
    default: {                                                      /* column decode */
        fdoca_col_t c;
        sdb2_value_t v;
        size_t len = chance(30) ? rn(5000) : rn(40);

        memset(&c, 0, sizeof(c));
        c.drda_type = (uint8_t)(chance(80) ? types[rn(NTYPES)].t | rn(2) : rnd());
        c.nullable = c.drda_type & 1u;
        c.sdb2_type = fdoca_drda_to_sdb2(c.drda_type);
        c.length = (uint16_t)(chance(70) ? rn(300) : rnd());
        c.ccsid = (uint16_t)(chance(60) ? 1208 : chance(50) ? 500 : rnd() & 0xFFFF);
        c.precision = (uint8_t)rn(40);
        c.scale = (uint8_t)rn(40);
        b_rand(&s, len);
        if (len > 1 && chance(50)) {
            s.p[c.nullable ? 1 : 0] = (uint8_t)(chance(50) ? 0xFF : 0);
        }
        uint8_t *d = exact(s.p, len);

        (void)fdoca_col_wire_size(&c, d, len);
        memset(&v, 0, sizeof(v));
        (void)fdoca_decode_col(&c, d, len, &v);
        free(d);
        break;
    }
    }
    b_free(&s);
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    uint64_t first = 1, count = 20000, only = 0;
    int have_only = 0, targets = 7;           /* bit 1 parsers, 2 server, 4 api */
    char *last_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seed") && i + 1 < argc) {
            first = strtoull(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--iters") && i + 1 < argc) {
            count = strtoull(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--one") && i + 1 < argc) {
            only = strtoull(argv[++i], NULL, 10);
            have_only = 1;
        } else if (!strcmp(argv[i], "--target") && i + 1 < argc) {
            const char *t = argv[++i];

            targets = !strcmp(t, "parsers") ? 1 : !strcmp(t, "server") ? 2 : !strcmp(t, "api") ? 4 : 7;
        } else if (!strcmp(argv[i], "--last-file") && i + 1 < argc) {
            last_path = argv[++i];
        } else {
            fprintf(stderr, "usage: fuzz_driver [--seed N] [--iters N] [--target parsers|server|api|all] [--one SEED] [--last-file F]\n");
            return 64;
        }
    }
    if (last_path) {
        last_fd = open(last_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }
    signal(SIGALRM, on_alarm);
    signal(SIGPIPE, SIG_IGN);

    if (have_only) {
        first = only;
        count = 1;
    }
    for (uint64_t k = 0; k < count; k++) {
        int pick;

        seed_with(first + k);
        note_seed();
        alarm(5);
        do {
            pick = (int)rn(8);
        } while (!((pick < 2 && (targets & 1)) || (pick >= 2 && pick < 7 && (targets & 2)) || (pick == 7 && (targets & 4))));
        if (pick < 2) {
            iter_parsers();
        } else if (pick < 7) {
            iter_server();
        } else {
            iter_api();
        }
        alarm(0);
        if (!have_only && (k + 1) % 20000 == 0) {
            fprintf(stderr, "fuzz: %llu iterations, no failure\n", (unsigned long long)(k + 1));
        }
    }
    printf("fuzz: %llu iterations from seed %llu, no crash, no hang, no sanitizer report\n", (unsigned long long)count,
           (unsigned long long)first);
    return 0;
}
