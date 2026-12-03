#include "dss.h"
#include "ddm.h"
#include "staticdb2/sdb2.h"

/* ---- Internal helper ---- */

static int dss_begin(buf_t *b, uint8_t dss_type,
                     uint16_t corr_id, int chained, int same_id) {
    uint8_t fmt = dss_type;
    if (chained) {
        fmt |= DSS_CHAIN;
        if (same_id) fmt |= DSS_CHAIN_SAMEID;
    }

    /* Reserve 2 bytes for the DSS length field (backfilled by dss_finalize). */
    int r = buf_mark_len2(b); if (r) return r;

    /* Write magic, format byte, and correlation id. */
    r = buf_put_u8(b, DSS_MAGIC); if (r) return r;
    r = buf_put_u8(b, fmt);       if (r) return r;
    r = buf_put_u16(b, corr_id);  if (r) return r;

    return SDB2_OK;
}

/* ---- Writers ---- */

int dss_begin_rqsdss(buf_t *b, uint16_t corr_id, int chained, int same_id) {
    return dss_begin(b, DSS_FMT_RQSDSS, corr_id, chained, same_id);
}

int dss_begin_objdss(buf_t *b, uint16_t corr_id, int chained, int same_id) {
    return dss_begin(b, DSS_FMT_OBJDSS, corr_id, chained, same_id);
}

int dss_finalize(buf_t *b) {
    return buf_fill_len2(b);
}

/* ---- Readers ---- */

/* Segment markers inside an extended EXTDTA payload sit at these offsets. */
#define EXT_MARK_FIRST 32761u
#define EXT_MARK_STEP  32767u

int dss_ext_payload_len(const uint8_t *payload, size_t avail, size_t *out) {
    if (avail < 4) return SDB2_NEED_MORE;
    uint16_t obj = (uint16_t)((payload[0] << 8) | payload[1]);
    uint16_t cp  = (uint16_t)((payload[2] << 8) | payload[3]);
    if (cp != CP_EXTDTA) return SDB2_ERR_PROTO;

    size_t value, hdr_bytes;
    if (obj & 0x8000) {
        if (avail < 8) return SDB2_NEED_MORE;
        /* 4-byte BE total value size (includes the null byte) follows. */
        uint32_t tot = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                       ((uint32_t)payload[6] << 8)  | (uint32_t)payload[7];
        if (tot == 0 || tot > 0x7FFFFFFFu) return SDB2_ERR_PROTO;
        value = (size_t)tot - 1;
        hdr_bytes = 4 + 4 + 1;   /* DDM hdr + total-size + null byte */
    } else {
        if (obj < 5) return SDB2_ERR_PROTO;
        value = (size_t)obj - 5;   /* DDM hdr + null byte + value */
        hdr_bytes = 4 + 1;
    }

    size_t markers = 0;
    if (hdr_bytes + value > EXT_MARK_FIRST)
        markers = (hdr_bytes + value - EXT_MARK_FIRST + EXT_MARK_STEP - 1)
                  / EXT_MARK_STEP;

    *out = hdr_bytes + value + 2 * markers;
    return SDB2_OK;
}

int dss_read_header(buf_t *b, dss_hdr_t *hdr) {
    uint16_t raw_len, corr_id;
    uint8_t  magic, fmt;
    int r;

    if (buf_remaining(b) < DSS_HDR_LEN) return SDB2_NEED_MORE;

    r = buf_get_u16(b, &raw_len); if (r) return r;
    r = buf_get_u8(b,  &magic);   if (r) return r;
    r = buf_get_u8(b,  &fmt);     if (r) return r;
    r = buf_get_u16(b, &corr_id); if (r) return r;

    if (magic != DSS_MAGIC) return SDB2_ERR_PROTO;

    hdr->fmt     = fmt;
    hdr->corr_id = corr_id;
    hdr->chained = (fmt & DSS_CHAIN)        ? 1 : 0;
    hdr->same_id = (fmt & DSS_CHAIN_SAMEID) ? 1 : 0;

    if (raw_len == 0xFFFF) {
        /*
         * Extended DSS (DB2 LUW oversized EXTDTA).  The whole payload is
         * in the buffer when parsing a received chain; derive the real
         * length from the leading DDM object header.  Fall back to the
         * fixed segment size when not enough bytes are available to peek.
         */
        hdr->continued = 1;
        size_t real;
        int er = dss_ext_payload_len(b->data + b->pos, buf_remaining(b), &real);
        if (er == SDB2_OK) {
            hdr->payload_len = real;
            return SDB2_OK;
        }
        hdr->payload_len = DSS_MAX_LEN - DSS_HDR_LEN;  /* 32761 fallback */
        return SDB2_OK;
    }

    /* Continuation: MSB set means this segment is 32767 bytes and more follow. */
    if (raw_len & 0x8000) {
        hdr->payload_len = DSS_MAX_LEN - DSS_HDR_LEN;  /* 32761 */
        hdr->continued   = 1;
    } else {
        if (raw_len < DSS_HDR_LEN) return SDB2_ERR_PROTO;
        hdr->payload_len = raw_len - DSS_HDR_LEN;
        hdr->continued   = 0;
    }

    return SDB2_OK;
}
