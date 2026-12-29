/* stream_fs_host.c — root vat for unir#218 / unir#768 JACL stream-fs integration test.
 * Creates one bidirectional ring pair (8 x 4096), spawns `bin.client` (a JACL vat) with
 * `store.requests`, `store.replies`, `store.post`, `n`, and `stdout`, and serves
 * `unir_stream_server` over the rings until the client closes cleanly. */
#include <stdint.h>
#include "unir/unir.h"

#define SFS_FRAMES 8u
#define SFS_SLOT   4096u

static uint8_t host_pool[1u << 20] __attribute__((aligned(16)));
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

static uint8_t sfs_io_buf[4096];

int64_t stream_fs_host_main(void) {
  unir_vat *vat = unir_vat_root(0, 0);
  if (!vat) return 10;

  int64_t cli_mod = unir_endowed(vat, "bin.client", 10);
  if (cli_mod < 0) return 11;

  int64_t ring_len = unir_edge_len(SFS_FRAMES, SFS_SLOT);
  if (ring_len <= 0) return 12;
  int64_t req_cap = unir_region_create(vat, (uint64_t)ring_len);
  int64_t rep_cap = unir_region_create(vat, (uint64_t)ring_len);
  if (req_cap < 0 || rep_cap < 0) return 13;

  unir_ns *host_ns = unir_ns_new(vat, -1);
  unir_ns *cli_ns = unir_ns_new(vat, -1);
  if (!host_ns || !cli_ns) return 14;
  int64_t host_note = unir_ns_note(host_ns);
  int64_t cli_note = unir_ns_note(cli_ns);
  if (host_note < 0 || cli_note < 0) return 15;
  int64_t host_post = __vm_post((int32_t)host_note, 0, 1);
  int64_t cli_post = __vm_post((int32_t)cli_note, 0, 1);
  if (host_post < 0 || cli_post < 0) return 16;

  unir_consumer *rx = unir_consumer_open(vat, req_cap, SFS_FRAMES, SFS_SLOT);
  unir_producer *tx = unir_producer_open(vat, rep_cap, SFS_FRAMES, SFS_SLOT);
  if (!rx || !tx) return 17;
  if (unir_producer_wake_via(tx, cli_post) != 0) return 18;

  unir_stream_server *srv = unir_stream_server_open(7);
  if (!srv) return 19;

  int64_t out_cap = unir_endowed(vat, "stdout", 6);
  unir_grant cg[5];
  uint32_t cgn = 0;
  cg[cgn++] = (unir_grant){"store.requests", 14, req_cap};
  cg[cgn++] = (unir_grant){"store.replies", 13, rep_cap};
  cg[cgn++] = (unir_grant){"store.post", 10, host_post};
  cg[cgn++] = (unir_grant){"n", 1, cli_note};
  if (out_cap >= 0) cg[cgn++] = (unir_grant){"stdout", 6, out_cap};

  uint64_t fuel = 500000000ull;
  int64_t cli = unir_spawn(vat, cli_mod, 0, 0, cg, cgn, fuel);
  if (cli < 0) return 20;

  uint64_t stamp = 1;
  for (;;) {
    uint16_t sub = 0;
    int64_t n = unir_consumer_read(rx, sfs_io_buf, sizeof sfs_io_buf, -1, &sub);
    if (n == UNIR_EENDED) break;
    if (n < 0) return 30;
    if (unir_stream_server_push(srv, sfs_io_buf, (uint64_t)n) < 0) return 31;
    if (unir_stream_server_step(srv, stamp++) < 0) return 32;
    for (;;) {
      int64_t out_n = unir_stream_server_pull(srv, sfs_io_buf, sizeof sfs_io_buf);
      if (out_n == 0) break;
      if (out_n < 0) return 33;
      if (unir_producer_write(tx, 1, sfs_io_buf, (uint64_t)out_n, -1) < 0) return 34;
    }
  }

  (void)unir_producer_complete(tx);
  int64_t rc = unir_join(vat, cli);
  unir_stream_server_free(srv);
  unir_consumer_free(rx);
  unir_producer_free(tx);
  unir_ns_free(host_ns);
  unir_ns_free(cli_ns);
  if ((uint64_t)rc != 0x0200000000000000ull && rc != 0) return 102;
  return 0;
}
