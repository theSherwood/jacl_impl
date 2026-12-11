/* mux_host.c — minimal root vat for jacl_impl#308 bidirectional MuxCore tests.
 * Creates one bidirectional ring pair (8 x 4096) and two notifications, spawns `bin.server`
 * and `bin.client` with `svc.requests`, `svc.replies`, `svc.post`, `n`, and `stdout`, and
 * joins both children. Exits 0 iff both vats exit 0. */
#include <stdint.h>
#include "unir/unir.h"

#define MUX_FRAMES 8u
#define MUX_SLOT   4096u

static uint8_t host_pool[256u << 10] __attribute__((aligned(16)));
static uint32_t host_pool_used;

void *unir_host_alloc(uint64_t size, uint64_t align) {
  uint32_t a = align > 16 ? (uint32_t)align : 16u;
  uint32_t off = (host_pool_used + (a - 1u)) & ~(a - 1u);
  if (off + size > sizeof host_pool) return 0;
  host_pool_used = off + (uint32_t)size;
  return host_pool + off;
}

void unir_host_free(void *ptr, uint64_t size, uint64_t align) {
  (void)ptr; (void)size; (void)align;
}

extern int64_t __vm_post(int32_t region, int64_t off, int64_t badge);

int64_t mux_host_main(void) {
  unir_vat *vat = unir_vat_root(16ull << 20, 20ull << 20);
  if (!vat) return 10;

  int64_t srv_mod = unir_endowed(vat, "bin.server", 10);
  int64_t cli_mod = unir_endowed(vat, "bin.client", 10);
  if (srv_mod < 0 || cli_mod < 0) return 11;

  int64_t ring_len = unir_edge_len(MUX_FRAMES, MUX_SLOT);
  if (ring_len <= 0) return 12;
  int64_t req_cap = unir_region_create(vat, (uint64_t)ring_len);
  int64_t rep_cap = unir_region_create(vat, (uint64_t)ring_len);
  if (req_cap < 0 || rep_cap < 0) return 13;

  unir_ns *srv_ns = unir_ns_new(vat, -1);
  unir_ns *cli_ns = unir_ns_new(vat, -1);
  if (!srv_ns || !cli_ns) return 14;
  int64_t srv_note = unir_ns_note(srv_ns);
  int64_t cli_note = unir_ns_note(cli_ns);
  if (srv_note < 0 || cli_note < 0) return 15;
  int64_t srv_post = __vm_post((int32_t)srv_note, 0, 1);
  int64_t cli_post = __vm_post((int32_t)cli_note, 0, 1);
  if (srv_post < 0 || cli_post < 0) return 18;

  int64_t out_cap = unir_endowed(vat, "stdout", 6);
  unir_grant sg[5];
  uint32_t sgn = 0;
  sg[sgn++] = (unir_grant){"svc.requests", 12, req_cap};
  sg[sgn++] = (unir_grant){"svc.replies", 11, rep_cap};
  sg[sgn++] = (unir_grant){"svc.post", 8, cli_post};
  sg[sgn++] = (unir_grant){"n", 1, srv_note};
  if (out_cap >= 0) sg[sgn++] = (unir_grant){"stdout", 6, out_cap};

  unir_grant cg[5];
  uint32_t cgn = 0;
  cg[cgn++] = (unir_grant){"svc.requests", 12, req_cap};
  cg[cgn++] = (unir_grant){"svc.replies", 11, rep_cap};
  cg[cgn++] = (unir_grant){"svc.post", 8, srv_post};
  cg[cgn++] = (unir_grant){"n", 1, cli_note};
  if (out_cap >= 0) cg[cgn++] = (unir_grant){"stdout", 6, out_cap};

  uint64_t fuel = 500000000ull;
  int64_t srv = unir_spawn(vat, srv_mod, 0, 0, sg, sgn, fuel);
  if (srv < 0) return 16;
  int64_t cli = unir_spawn(vat, cli_mod, 0, 0, cg, cgn, fuel);
  if (cli < 0) return 17;

  int64_t rs = unir_join(vat, srv);
  int64_t rc = unir_join(vat, cli);
  unir_ns_free(srv_ns);
  unir_ns_free(cli_ns);
  /* Non-stage JACL vats return NaN-boxed JACL values: i32(0) == 0x0200000000000000. */
  if ((uint64_t)rs != 0x0200000000000000ull && rs != 0) return 101;
  if ((uint64_t)rc != 0x0200000000000000ull && rc != 0) return 102;
  return 0;
}
