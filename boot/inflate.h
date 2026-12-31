/*******************************************************************************
 * Minimal raw DEFLATE (RFC 1951) decoder for the IAP bootloader.
 *
 * Bit-by-bit Huffman decoding (puff-style), 32K sliding window, output via a
 * byte callback so the caller can stream into flash pages and CRC32 without a
 * full-size output buffer.  No zlib/gzip wrapper: the stream is a bare DEFLATE
 * bitstream produced by zlib.compressobj(level, wbits=-15).
 ******************************************************************************/
#ifndef INFLATE_H
#define INFLATE_H

#include <stdint.h>

/* Called once per decoded byte.  Return 0 to continue, non-zero to abort. */
typedef int (*inflate_emit_fn)(void *ctx, uint8_t byte);

/* Decompress in[0..in_len) expecting exactly expected_out bytes.
 * Returns 0 on success, negative on error:
 *   -1 input exhausted        -2 bad huffman code
 *   -3 bad stored block       -4 caller aborted
 *   -5 output size mismatch   -6 trailing input / bad block
 */
int inflate_raw(const uint8_t *in, uint32_t in_len, uint32_t expected_out,
                inflate_emit_fn emit, void *ctx);

#endif /* INFLATE_H */
