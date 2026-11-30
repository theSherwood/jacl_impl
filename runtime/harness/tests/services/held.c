/* held.c — the core `held.jacl` links beside it (jacl_impl#295): a store of its own and one sync
 * of it with the home at a time, held where the session is not, as an editor's deterministic
 * core holds its replica's (theSherwood/nisaba#48, theSherwood/unir#619). It reads no clock and
 * touches no edge: the program's loop steps the sync at the time it reads, carries its frames to
 * the home and back (`home-put`, `home-next`) and waits in `job-wait`. Each function is one of the
 * program's `extern`s. */
#include <stddef.h>
#include <stdint.h>

#include "unir/unir.h"

/* The ref the program edits, and the syncs' waits in ns: a forwarder waits up to WAIT for each
 * commit, and a puller keeps a lease of LEASE at the home, as unir's own replica clients do. */
#define DOC "doc"
#define WAIT 500000u
#define LEASE 1000000u

static unir_store *store;
static unir_sync *held;
static unir_limits limits;
/* When the sync's last step asked to be stepped again, on the program's clock. */
static uint64_t until = UNIR_STORE_NONE;
/* This store's name at the home, and its writer's: "held-" and its source in hex. */
static char me[24];

/* Opens the store, minting from `source` (one no other store has used, §9.3), and the limits its
 * syncs are made with, the home's (`home-limits`): 0, or -1. */
int32_t held_open(uint64_t source, uint64_t requests, uint64_t window, uint64_t replies) {
  if (store || !source) return -1;
  store = unir_store_open(source, 0, 0);
  if (!store) return -1;
  limits.requests = requests;
  limits.window = window;
  limits.replies = replies;
  const char *pre = "held-", *hex = "0123456789abcdef";
  uint32_t n = 0;
  while (pre[n]) {
    me[n] = pre[n];
    n++;
  }
  for (int s = 60; s >= 0; s -= 4) me[n++] = hex[(source >> s) & 15];
  me[n] = 0;
  return 0;
}

/* Starts a pull of DOC that ends once this store holds what the home's ref held, at once if the
 * home has none (UNIR_SYNC_ONCE), as an editor opening a document pulls it: 0, or -1. */
int32_t held_pull(void) {
  if (!store || held) return -1;
  held = unir_sync_pull(store, DOC, me, "home", UNIR_SYNC_REBASE | UNIR_SYNC_ONCE, LEASE, &limits);
  return held ? 0 : -1;
}

/* Inserts the `len` bytes at `text` at offset `at` of DOC's head here, as a commit, then starts
 * a forwarder of it to the home (#187): 0, or -1. */
int32_t held_write(uint64_t at, const uint8_t *text, uint64_t len) {
  if (!store || held) return -1;
  uint64_t head = UNIR_STORE_NONE, v;
  (void)unir_store_head(store, DOC, &head);
  const unir_edit e = {.at = at, .del = 0, .ins = text, .len = len};
  const unir_changes c = {.edits = &e, .n_edits = 1};
  if (unir_store_commit(store, DOC, head, &c, &v) != 0) return -1;
  held = unir_sync_forward(store, DOC, "home", me, WAIT, &limits);
  return held ? 0 : -1;
}

/* Steps the sync at `now`, telling it to stop if `stop`: UNIR_SYNC_DONE once it ended, HOME or
 * HERE while it waits; -1 if it failed, or there is none. */
int32_t held_step(uint64_t now, int32_t stop) {
  if (!held) return -1;
  return unir_sync_step(store, held, now, stop, &until);
}

/* When the sync asked to be stepped again: a time on the program's clock, or -1 for none. */
int64_t held_until(void) { return until == UNIR_STORE_NONE ? -1 : (int64_t)until; }

/* The next frame the sync made for the home, copied into `buf`: its length; 0 if there is none;
 * -1 if `cap` is less, which a buffer of the session's slot never is. */
int64_t held_sent(uint8_t *buf, uint64_t cap) {
  const uint8_t *f;
  size_t n;
  if (!held || unir_sync_sent(held, &f, &n) != 1) return 0;
  if (n > cap) return -1;
  for (size_t i = 0; i < n; i++) buf[i] = f[i];
  return (int64_t)n;
}

/* Gives the sync a message the home sent: its entry, and its `len` bytes at `frame`. */
int32_t held_took(int32_t entry, const uint8_t *frame, uint64_t len) {
  if (!held) return -1;
  unir_sync_took(held, (uint32_t)entry, frame, len);
  return 0;
}

/* Tells the sync how its session with the home ended (`home-ended`). */
int32_t held_ended(int32_t ended) {
  if (!held) return -1;
  unir_sync_ended(held, (uint32_t)ended);
  return 0;
}

/* Frees the sync, once it ended. */
int32_t held_free(void) {
  if (!held) return -1;
  unir_sync_free(store, held);
  held = 0;
  until = UNIR_STORE_NONE;
  return 0;
}

/* DOC's text here, up to `cap` bytes of it copied into `buf`: its length, 0 if there is none. */
int64_t held_read(uint8_t *buf, uint64_t cap) {
  uint64_t v;
  if (!store || unir_store_head(store, DOC, &v) != 1) return 0;
  return unir_store_read(store, v, 0, buf, cap);
}
