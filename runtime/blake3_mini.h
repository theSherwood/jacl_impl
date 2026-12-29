/* blake3_mini.h — minimal, zero-dependency C BLAKE3-256 implementation (#374).
 *
 * Implements the official BLAKE3 specification (single-block, multi-block chunk, and
 * multi-chunk Merkle tree) in ~150 lines of freestanding C with zero heap allocation so
 * JACL can independently verify `use #blake3:<hex>` / `FetchPin` bytes fail-closed. */
#ifndef JACL_BLAKE3_MINI_H
#define JACL_BLAKE3_MINI_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define JACL_B3_OUT_LEN    32u
#define JACL_B3_BLOCK_LEN  64u
#define JACL_B3_CHUNK_LEN  1024u

#define JACL_B3_CHUNK_START (1u << 0)
#define JACL_B3_CHUNK_END   (1u << 1)
#define JACL_B3_PARENT      (1u << 2)
#define JACL_B3_ROOT        (1u << 3)

static const uint32_t jacl_b3_iv[8] = {
  0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
  0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u,
};

static const uint8_t jacl_b3_perm[16] = {
  2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8
};

static inline uint32_t jacl_b3_rotr32(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32u - n));
}

static inline uint32_t jacl_b3_load32(const uint8_t *p) {
  return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void jacl_b3_store32(uint8_t *p, uint32_t w) {
  p[0] = (uint8_t)(w & 0xFFu);
  p[1] = (uint8_t)((w >> 8) & 0xFFu);
  p[2] = (uint8_t)((w >> 16) & 0xFFu);
  p[3] = (uint8_t)((w >> 24) & 0xFFu);
}

static inline void jacl_b3_g(uint32_t s[16], size_t a, size_t b, size_t c, size_t d,
                             uint32_t mx, uint32_t my) {
  s[a] = s[a] + s[b] + mx;
  s[d] = jacl_b3_rotr32(s[d] ^ s[a], 16);
  s[c] = s[c] + s[d];
  s[b] = jacl_b3_rotr32(s[b] ^ s[c], 12);
  s[a] = s[a] + s[b] + my;
  s[d] = jacl_b3_rotr32(s[d] ^ s[a], 8);
  s[c] = s[c] + s[d];
  s[b] = jacl_b3_rotr32(s[b] ^ s[c], 7);
}

static void jacl_b3_compress(const uint32_t cv[8], const uint8_t block[64],
                             uint32_t block_len, uint64_t counter, uint32_t flags,
                             uint32_t out[16]) {
  uint32_t m[16];
  for (size_t i = 0; i < 16; i++) m[i] = jacl_b3_load32(block + i * 4);
  uint32_t s[16] = {
    cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],
    jacl_b3_iv[0], jacl_b3_iv[1], jacl_b3_iv[2], jacl_b3_iv[3],
    (uint32_t)counter, (uint32_t)(counter >> 32), block_len, flags
  };
  for (int r = 0; r < 7; r++) {
    jacl_b3_g(s, 0, 4,  8, 12, m[0],  m[1]);
    jacl_b3_g(s, 1, 5,  9, 13, m[2],  m[3]);
    jacl_b3_g(s, 2, 6, 10, 14, m[4],  m[5]);
    jacl_b3_g(s, 3, 7, 11, 15, m[6],  m[7]);
    jacl_b3_g(s, 0, 5, 10, 15, m[8],  m[9]);
    jacl_b3_g(s, 1, 6, 11, 12, m[10], m[11]);
    jacl_b3_g(s, 2, 7,  8, 13, m[12], m[13]);
    jacl_b3_g(s, 3, 4,  9, 14, m[14], m[15]);
    if (r < 6) {
      uint32_t p[16];
      for (size_t i = 0; i < 16; i++) p[i] = m[jacl_b3_perm[i]];
      memcpy(m, p, sizeof m);
    }
  }
  for (size_t i = 0; i < 8; i++) {
    s[i] ^= s[i + 8];
    s[i + 8] ^= cv[i];
  }
  memcpy(out, s, sizeof s);
}

static void jacl_b3_parent_cv(const uint32_t left[8], const uint32_t right[8],
                              uint32_t extra_flags, uint32_t out_cv[8]) {
  uint8_t block[64];
  for (size_t i = 0; i < 8; i++) {
    jacl_b3_store32(block + i * 4, left[i]);
    jacl_b3_store32(block + 32 + i * 4, right[i]);
  }
  uint32_t words[16];
  jacl_b3_compress(jacl_b3_iv, block, JACL_B3_BLOCK_LEN, 0, JACL_B3_PARENT | extra_flags, words);
  memcpy(out_cv, words, 8 * sizeof(uint32_t));
}

static void jacl_b3_hash_chunk(const uint8_t *chunk, size_t len, uint64_t chunk_counter,
                               uint32_t final_root_flag, uint32_t out_cv[8]) {
  uint32_t cv[8];
  memcpy(cv, jacl_b3_iv, sizeof cv);
  size_t off = 0;
  int block_idx = 0;
  do {
    uint8_t blk[64];
    memset(blk, 0, sizeof blk);
    size_t take = (len - off > JACL_B3_BLOCK_LEN) ? JACL_B3_BLOCK_LEN : (len - off);
    if (take > 0) memcpy(blk, chunk + off, take);
    uint32_t fl = 0;
    if (block_idx == 0) fl |= JACL_B3_CHUNK_START;
    int is_last = (off + take >= len);
    if (is_last) fl |= JACL_B3_CHUNK_END | final_root_flag;
    uint32_t words[16];
    jacl_b3_compress(cv, blk, (uint32_t)take, chunk_counter, fl, words);
    memcpy(cv, words, 8 * sizeof(uint32_t));
    off += take;
    block_idx++;
  } while (off < len);
  memcpy(out_cv, cv, 8 * sizeof(uint32_t));
}

static inline void jacl_blake3_256(const uint8_t *input, size_t len, uint8_t out[32]) {
  if (len <= JACL_B3_CHUNK_LEN) {
    uint32_t root[8];
    jacl_b3_hash_chunk(input, len, 0, JACL_B3_ROOT, root);
    for (size_t i = 0; i < 8; i++) jacl_b3_store32(out + i * 4, root[i]);
    return;
  }
  /* Merkle tree stack for arbitrary-length inputs (up to 2^54 chunks). */
  uint32_t stack[54][8];
  size_t stack_len = 0;
  uint64_t chunk_idx = 0;
  size_t off = 0;
  while (off < len) {
    size_t rem = len - off;
    size_t clen = rem > JACL_B3_CHUNK_LEN ? JACL_B3_CHUNK_LEN : rem;
    uint32_t cv[8];
    jacl_b3_hash_chunk(input + off, clen, chunk_idx, 0, cv);
    off += clen;
    chunk_idx++;
    /* Merge completed binary subtrees unless this is the final chunk. */
    if (off < len) {
      uint64_t total = chunk_idx;
      while ((total & 1u) == 0 && stack_len > 0) {
        jacl_b3_parent_cv(stack[--stack_len], cv, 0, cv);
        total >>= 1;
      }
      memcpy(stack[stack_len++], cv, sizeof cv);
    } else {
      /* Final chunk: fold remaining stack entries; the last merge sets JACL_B3_ROOT. */
      while (stack_len > 1) {
        jacl_b3_parent_cv(stack[--stack_len], cv, 0, cv);
      }
      jacl_b3_parent_cv(stack[0], cv, JACL_B3_ROOT, cv);
      for (size_t i = 0; i < 8; i++) jacl_b3_store32(out + i * 4, cv[i]);
      return;
    }
  }
}

/* Parse 64 lowercase/uppercase hex chars into 32 bytes. Returns 1 on success, 0 on invalid hex. */
static inline int jacl_hex_to_32(const char *hex, size_t len, uint8_t out[32]) {
  if (!hex || len != 64) return 0;
  for (size_t i = 0; i < 32; i++) {
    uint8_t hi, lo;
    char c0 = hex[i * 2], c1 = hex[i * 2 + 1];
    if (c0 >= '0' && c0 <= '9') hi = (uint8_t)(c0 - '0');
    else if (c0 >= 'a' && c0 <= 'f') hi = (uint8_t)(c0 - 'a' + 10);
    else if (c0 >= 'A' && c0 <= 'F') hi = (uint8_t)(c0 - 'A' + 10);
    else return 0;
    if (c1 >= '0' && c1 <= '9') lo = (uint8_t)(c1 - '0');
    else if (c1 >= 'a' && c1 <= 'f') lo = (uint8_t)(c1 - 'a' + 10);
    else if (c1 >= 'A' && c1 <= 'F') lo = (uint8_t)(c1 - 'A' + 10);
    else return 0;
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return 1;
}

static inline void jacl_32_to_hex(const uint8_t in[32], char out[65]) {
  static const char hx[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) {
    out[i * 2] = hx[in[i] >> 4];
    out[i * 2 + 1] = hx[in[i] & 0x0Fu];
  }
  out[64] = '\0';
}

#endif /* JACL_BLAKE3_MINI_H */
