/**
 * Novus OS - LZNT1 decoder (M13).
 *
 * LZNT1 is the compression NTFS uses for $DATA (attribute flag 0x0001). It is
 * a byte-oriented LZ77 variant built out of 4 KiB chunks: every chunk starts
 * with a 16-bit header whose low twelve bits are (payload length - 1), whose
 * bit 15 says whether the payload is compressed, and whose bits 12..14 are the
 * signature 0b011. A raw chunk's payload is its output. A compressed chunk's
 * payload is a sequence of groups: one flag byte, then eight tokens, most
 * significant bit last, where a clear bit is a literal byte and a set bit is a
 * two-byte back-reference - length in the low twelve bits (minus 3), distance
 * in the high four bits (minus 1) - into the bytes already produced *in the
 * same chunk*.
 */

#ifndef NOVUS_NTFS_LZNT1_H
#define NOVUS_NTFS_LZNT1_H

#include "kernel.h"

/* One chunk decodes to at most 4 KiB: the window LZNT1's 12-bit length and
 * distance fields are sized around. */
#define LZNT1_CHUNK_BYTES 4096u

/* Decode a whole LZNT1 stream into `dst`.
 *
 * `slen` is how many bytes of the stream are real (the encoder pads the last
 * cluster of a compression unit with whatever the cluster held, so the caller
 * hands over whole clusters). Decoding stops when `dst` is full or when the
 * stream ends in zero padding, and `*out_len` gets the byte count produced.
 *
 * Returns 0 on success, -1 when the bytes are not a well-formed LZNT1 stream:
 * a chunk header without the signature, a payload that runs past `slen`, a
 * back-reference before the chunk's start or past its 4 KiB window. A refusal
 * is the only honest answer there - half a stream would be handed to the
 * caller as file content.
 */
int lznt1_decompress(const UINT8 *src, UINT32 slen, UINT8 *dst, UINT32 dcap,
                     UINT32 *out_len);

#endif /* NOVUS_NTFS_LZNT1_H */
