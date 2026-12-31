/*******************************************************************************
 * Minimal raw DEFLATE (RFC 1951) decoder for the IAP bootloader.
 ******************************************************************************/
#include <string.h>
#include "inflate.h"

#define MAXBITS      15
#define MAXLCODES    288
#define MAXDCODES    32
#define MAXSYMBOLS   (MAXLCODES + MAXDCODES)
#define WINDOW_SIZE  32768u
#define WINDOW_MASK  (WINDOW_SIZE - 1u)

typedef struct {
    uint16_t count[MAXBITS + 1];
    uint16_t symbol[MAXSYMBOLS];
} huff_t;

typedef struct {
    const uint8_t *in;
    uint32_t in_len;
    uint32_t in_pos;
    uint32_t bitbuf;
    uint8_t  bitcnt;
    uint32_t wpos;
    uint32_t out_total;
    uint32_t expected;
    inflate_emit_fn emit;
    void *ctx;
    huff_t lencode;
    huff_t distcode;
    huff_t lenode;
    uint8_t window[WINDOW_SIZE];
} inf_t;

static const uint16_t len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const uint8_t len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const uint16_t dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
static const uint8_t dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
static const uint8_t cl_order[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static int getbit(inf_t *s)
{
    int b;

    if (s->bitcnt == 0u)
    {
        if (s->in_pos >= s->in_len)
            return -1;
        s->bitbuf = s->in[s->in_pos++];
        s->bitcnt = 8u;
    }
    b = (int)(s->bitbuf & 1u);
    s->bitbuf >>= 1;
    s->bitcnt--;
    return b;
}

static int getbits(inf_t *s, uint8_t n, uint32_t *out)
{
    uint32_t v = 0;
    uint8_t i;
    int b;

    for (i = 0; i < n; i++)
    {
        b = getbit(s);
        if (b < 0)
            return -1;
        v |= (uint32_t)b << i;
    }
    *out = v;
    return 0;
}

/* Build canonical Huffman decode tables from code lengths.
 * Returns 0 when complete, 1 when incomplete (allowed for single-code / empty
 * distance tables), -1 when over-subscribed. */
static int huff_build(huff_t *h, const uint8_t *lengths, int n)
{
    uint16_t offs[MAXBITS + 1];
    int len, i, left;

    memset(h->count, 0, sizeof(h->count));
    for (i = 0; i < n; i++)
    {
        if (lengths[i] > MAXBITS)
            return -1;
        h->count[lengths[i]]++;
    }

    left = 1;
    for (len = 1; len <= MAXBITS; len++)
    {
        left <<= 1;
        left -= h->count[len];
        if (left < 0)
            return -1;
    }

    offs[1] = 0;
    for (len = 1; len < MAXBITS; len++)
        offs[len + 1] = (uint16_t)(offs[len] + h->count[len]);
    for (i = 0; i < n; i++)
        if (lengths[i] != 0u)
            h->symbol[offs[lengths[i]]++] = (uint16_t)i;

    return (left > 0) ? 1 : 0;
}

static int huff_decode(inf_t *s, const huff_t *h)
{
    int code = 0, first = 0, index = 0, len, b, count;

    for (len = 1; len <= MAXBITS; len++)
    {
        b = getbit(s);
        if (b < 0)
            return -1;
        code |= b;
        count = h->count[len];
        if (code - count < first)
            return (int)h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -2;
}

static int emit_byte(inf_t *s, uint8_t b)
{
    if (s->out_total >= s->expected)
        return -5;
    s->window[s->wpos] = b;
    s->wpos = (s->wpos + 1u) & WINDOW_MASK;
    s->out_total++;
    if (s->emit(s->ctx, b) != 0)
        return -4;
    return 0;
}

static int inflate_block(inf_t *s)
{
    uint32_t v;
    int sym, err, dsym;
    uint32_t len, dist, i;
    uint8_t b;

    sym = huff_decode(s, &s->lencode);
    if (sym < 0)
        return sym;

    if (sym < 256)
        return emit_byte(s, (uint8_t)sym);
    if (sym == 256)
        return 1; /* end of block */
    if (sym > 285)
        return -2;
    sym -= 257;
    if (getbits(s, len_extra[sym], &v) != 0)
        return -1;
    len = len_base[sym] + v;

    dsym = huff_decode(s, &s->distcode);
    if (dsym < 0)
        return dsym;
    if (dsym >= 30)
        return -2;
    if (getbits(s, dist_extra[dsym], &v) != 0)
        return -1;
    dist = dist_base[dsym] + v;
    if (dist > s->out_total)
        return -3;

    for (i = 0; i < len; i++)
    {
        b = s->window[(s->wpos - dist) & WINDOW_MASK];
        err = emit_byte(s, b);
        if (err != 0)
            return err;
    }
    return 0;
}

static int inflate_codes(inf_t *s)
{
    int err;

    for (;;)
    {
        err = inflate_block(s);
        if (err == 1)
            return 0; /* end of block */
        if (err < 0)
            return err;
    }
}

static int inflate_stored(inf_t *s)
{
    uint32_t len, nlen;

    /* discard bits up to the byte boundary */
    s->bitbuf = 0;
    s->bitcnt = 0;

    if (getbits(s, 16, &len) != 0)
        return -1;
    if (getbits(s, 16, &nlen) != 0)
        return -1;
    if ((len ^ 0xFFFFu) != nlen)
        return -3;
    while (len--)
    {
        uint32_t v;
        if (getbits(s, 8, &v) != 0)
            return -1;
        if (emit_byte(s, (uint8_t)v) != 0)
            return -4;
    }
    return 0;
}

static int inflate_fixed(inf_t *s)
{
    uint8_t lengths[MAXLCODES + MAXDCODES];
    int i;

    for (i = 0; i < 144; i++) lengths[i] = 8;
    for (; i < 256; i++)      lengths[i] = 9;
    for (; i < 280; i++)      lengths[i] = 7;
    for (; i < 288; i++)      lengths[i] = 8;
    if (huff_build(&s->lencode, lengths, 288) < 0)
        return -2;
    for (i = 0; i < 32; i++)  lengths[i] = 5;
    if (huff_build(&s->distcode, lengths, 32) < 0)
        return -2;
    return inflate_codes(s);
}

static int inflate_dynamic(inf_t *s)
{
    uint8_t lengths[MAXLCODES + MAXDCODES];
    uint8_t cl_lens[19];
    uint32_t v, hlit, hdist, hclen;
    int i, nlen, err, sym;
    uint32_t repeat;
    uint8_t prev;

    if (getbits(s, 5, &v) != 0) return -1;
    hlit = v + 257u;
    if (getbits(s, 5, &v) != 0) return -1;
    hdist = v + 1u;
    if (getbits(s, 4, &v) != 0) return -1;
    hclen = v + 4u;

    if (hlit > MAXLCODES || hdist > MAXDCODES)
        return -6;

    memset(cl_lens, 0, sizeof(cl_lens));
    for (i = 0; i < (int)hclen; i++)
    {
        if (getbits(s, 3, &v) != 0) return -1;
        cl_lens[cl_order[i]] = (uint8_t)v;
    }
    if (huff_build(&s->lenode, cl_lens, 19) < 0)
        return -2;

    nlen = (int)(hlit + hdist);
    i = 0;
    while (i < nlen)
    {
        sym = huff_decode(s, &s->lenode);
        if (sym < 0)
            return sym;
        if (sym < 16)
        {
            lengths[i++] = (uint8_t)sym;
        }
        else if (sym == 16)
        {
            if (i == 0) return -6;
            if (getbits(s, 2, &v) != 0) return -1;
            repeat = 3u + v;
            prev = lengths[i - 1];
            if (i + (int)repeat > nlen) return -6;
            while (repeat--)
                lengths[i++] = prev;
        }
        else if (sym == 17)
        {
            if (getbits(s, 3, &v) != 0) return -1;
            repeat = 3u + v;
            if (i + (int)repeat > nlen) return -6;
            while (repeat--)
                lengths[i++] = 0;
        }
        else if (sym == 18)
        {
            if (getbits(s, 7, &v) != 0) return -1;
            repeat = 11u + v;
            if (i + (int)repeat > nlen) return -6;
            while (repeat--)
                lengths[i++] = 0;
        }
        else
        {
            return -2;
        }
    }

    if (lengths[256] == 0u)
        return -6; /* no end-of-block code */

    err = huff_build(&s->lencode, lengths, (int)hlit);
    if (err < 0) return -2;
    if (err > 0 && hlit > 1u) return -6;
    err = huff_build(&s->distcode, lengths + hlit, (int)hdist);
    if (err < 0) return -2;
    /* an empty or single-code distance table is fine for literal-only blocks */

    return inflate_codes(s);
}

int inflate_raw(const uint8_t *in, uint32_t in_len, uint32_t expected_out,
                inflate_emit_fn emit, void *ctx)
{
    inf_t s;
    int last, err;

    memset(&s, 0, sizeof(s));
    s.in = in;
    s.in_len = in_len;
    s.expected = expected_out;
    s.emit = emit;
    s.ctx = ctx;

    do
    {
        uint32_t type;

        last = getbit(&s);
        if (last < 0)
            return -1;
        if (getbits(&s, 2, &type) != 0)
            return -1;

        switch (type)
        {
        case 0u: err = inflate_stored(&s); break;
        case 1u: err = inflate_fixed(&s); break;
        case 2u: err = inflate_dynamic(&s); break;
        default: return -6;
        }
        if (err != 0)
            return err;
    } while (last == 0);

    if (s.out_total != s.expected)
        return -5;
    if (s.in_pos != s.in_len)
        return -6;
    return 0;
}
