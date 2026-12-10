/* jacl #161 — dynamic GC heap grows past the old 16 MiB static cap via __vm_map.
 *
 * Keeps a live linked list of 24 MiB (384 * 64 KiB blobs) reachable across collections and
 * verifies every node's payload after a full STW collection. Returns 161 iff all nodes survive
 * intact past 16 MiB. */
#include "jaclrt.h"

#define GROW_NODES 384   /* 384 * 64 KiB = 24 MiB live (> 16 MiB old cap) */
#define NODE_PAYLOAD (64u * 1024u - 16u)

static JaclObj *build_live_heap(void);
static int check_live_heap(JaclObj *head);

int run(int n) {
  (void)n;
  jacl_heap_init();
  JACL_KEEP(keep, 1);
  JaclObj *head = build_live_heap();
  keep[0] = (JaclVal)(uintptr_t)head;
  long before = jacl_live_count();
  jacl_gc_collect();
  long after = jacl_live_count();
  int ok = check_live_heap(head);
  JACL_KEEP_END(keep);
  if (before < GROW_NODES) return -1;
  if (after < GROW_NODES) return -2;
  if (!ok) return -3;
  return 161;
}

__attribute__((noinline)) static JaclObj *build_live_heap(void) {
  JACL_KEEP(keep, 1);
  JaclObj *head = 0;
  for (long i = 0; i < GROW_NODES; i++) {
    keep[0] = (JaclVal)(uintptr_t)head;
    JaclObj *o = (JaclObj *)jacl_alloc(JOBJ_NODE, NODE_PAYLOAD);
    long *p = (long *)jacl_obj_payload(o);
    p[0] = (long)head;
    p[1] = i * 13 + 7;
    p[NODE_PAYLOAD / sizeof(long) - 1] = i * 29 + 3;
    head = o;
  }
  JACL_KEEP_END(keep);
  return head;
}

__attribute__((noinline)) static int check_live_heap(JaclObj *head) {
  long count = 0;
  for (JaclObj *cur = head; cur; cur = (JaclObj *)(uintptr_t)((long *)jacl_obj_payload(cur))[0]) {
    long *p = (long *)jacl_obj_payload(cur);
    long expected_i = (GROW_NODES - 1) - count;
    if (p[1] != expected_i * 13 + 7) return 0;
    if (p[NODE_PAYLOAD / sizeof(long) - 1] != expected_i * 29 + 3) return 0;
    count++;
  }
  return count == GROW_NODES;
}

#include "jaclrt.c"
