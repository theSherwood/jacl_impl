/* chan_unir.c — the channel backend over Unir edges (docs/UNIR_CHANNELS.md). Included by
 * chan.c when the runtime is built with JACL_UNIR, which also requires linking unir's C ABI, the
 * vendored unit runtime/unir/unir_cabi.temeno (runtime/harness/src/lib.rs, `link`).
 *
 * A channel is one edge whose region this vat maps twice, once per end. Edge writes and reads
 * run with no timeout: a wait inside them parks the calling fiber (TEMEN §3.6 5a), and
 * worker_loop's repoll_blocked resumes it. End operations take no vat, so fibers may park in
 * different ends at once; chan.c's busy flag keeps each end to one operation. */
#include "unir.h"

/* Bytes per ring slot (frame header included): frames carry up to 1016 bytes. */
#define JACL_UNIR_SLOT 1024u

static void unir_lock(int32_t *l) {
  while (__vm_atomic_cas32(l, 0, 1) != 0) {}
}
static void unir_unlock(int32_t *l) { __vm_atomic_store32(l, 0); }

/* The unit's heap: unir_host_alloc/free over a static pool outside the GC heap. Size classes
 * of 16 << k bytes (k < 15, so up to 256 KiB: a legacy job's screen, which the adapter sends as
 * one frame of up to 100 KiB, is read into one buffer, as a service's schema is, which passes
 * 4 KiB), each with a free list, carved from a bump arena. A request the pool cannot serve fails
 * the unit's allocation, which traps.
 * Its lock is held only inside these two functions, which never park or call out.
 *
 * An application that serves the unit's heap itself, as one keeping a store in the unit must, has
 * the runtime built with JACL_UNIR_APP_HEAP (`jacl_units --app-heap`, #301): the pool and the two
 * functions are left out, and the runtime's own allocations through them go to the application's.
 * A program links the unit once, so one of its units defines the heap. */
#ifndef JACL_UNIR_APP_HEAP
#ifndef JACL_UNIR_POOL_BYTES
#define JACL_UNIR_POOL_BYTES (512u << 10)
#endif
#define JACL_UNIR_POOL_MAX_BYTES (16u << 20)
#define JACL_UNIR_POOL_SLAB      (1u << 20)
#define JACL_UNIR_CLASSES 15
static uint8_t  jacl_unir_pool_static[JACL_UNIR_POOL_BYTES] __attribute__((aligned(16)));
static uint8_t *jacl_unir_pool_base;
static uint32_t jacl_unir_pool_cap;
static uint32_t jacl_unir_pool_used;
static int      jacl_unir_pool_dyn;
static void *jacl_unir_free[JACL_UNIR_CLASSES];
static int32_t jacl_unir_pool_lock;   /* the pool's free lists and bump pointer */

static int unir_class(uint64_t size) {
  for (int k = 0; k < JACL_UNIR_CLASSES; k++)
    if (size <= (16u << k)) return k;
  return -1;
}

static int unir_pool_ensure(uint32_t need) {
  if (!jacl_unir_pool_base) {
    void *p = jacl_dyn_enabled ? jacl_dyn_reserve(JACL_UNIR_POOL_MAX_BYTES, 65536) : 0;
    if (p && jacl_dyn_commit(p, JACL_UNIR_POOL_SLAB)) {
      jacl_unir_pool_base = (uint8_t *)p;
      jacl_unir_pool_cap = JACL_UNIR_POOL_SLAB;
      jacl_unir_pool_dyn = 1;
    } else {
      if (p) jacl_dyn_free(p, JACL_UNIR_POOL_MAX_BYTES);
      jacl_unir_pool_base = jacl_unir_pool_static;
      jacl_unir_pool_cap = JACL_UNIR_POOL_BYTES;
      jacl_unir_pool_dyn = 0;
    }
  }
  while (jacl_unir_pool_used + need > jacl_unir_pool_cap) {
    if (!jacl_unir_pool_dyn || jacl_unir_pool_cap >= JACL_UNIR_POOL_MAX_BYTES) return 0;
    if (!jacl_dyn_commit(jacl_unir_pool_base + jacl_unir_pool_cap, JACL_UNIR_POOL_SLAB)) return 0;
    jacl_unir_pool_cap += JACL_UNIR_POOL_SLAB;
  }
  return 1;
}

void *unir_host_alloc(uint64_t size, uint64_t align) {
  int k = unir_class(size);
  if (k < 0 || align > 16) return 0;
  uint32_t sz = 16u << k;
  unir_lock(&jacl_unir_pool_lock);
  void *p = jacl_unir_free[k];
  if (p) {
    jacl_unir_free[k] = *(void **)p;
  } else if (unir_pool_ensure(sz)) {
    p = jacl_unir_pool_base + jacl_unir_pool_used;
    jacl_unir_pool_used += sz;
  }
  unir_unlock(&jacl_unir_pool_lock);
  return p;
}

void unir_host_free(void *ptr, uint64_t size, uint64_t align) {
  (void)align;
  int k = unir_class(size);
  if (!ptr || k < 0) return;
  unir_lock(&jacl_unir_pool_lock);
  *(void **)ptr = jacl_unir_free[k];
  jacl_unir_free[k] = ptr;
  unir_unlock(&jacl_unir_pool_lock);
}
#endif

static unir_vat *jacl_unir_vat;
static int jacl_stage(void);
static unir_vat *unir_vat_get(void);

/* The vat, one call at a time: of unir.h's calls only an edge's end operations and a
 * notification's take no vat, and this runtime's fibers run on several workers. A call waits its
 * turn parked, never spinning against a fiber parked inside one, until vat_give wakes it. A call
 * that waits for a peer (a service's reply, a child that starts or ends) holds the vat meanwhile; a
 * wait that may be long (a service's next event, a legacy job's next screen) does not: it waits on
 * the vat's notification, or polls, giving the vat back between polls. The vat, or 0. */
static int32_t jacl_unir_vat_lock;
static unir_vat *vat_take(void) {
  while (__vm_atomic_cas32(&jacl_unir_vat_lock, 0, 1) != 0)
    jacl_sched_wait_word(&jacl_unir_vat_lock, 1, 0);
  return unir_vat_get();
}
static void vat_give(void) {
  __vm_atomic_store32(&jacl_unir_vat_lock, 0);
  jacl_sched_wake_word(&jacl_unir_vat_lock, 0);
}

/* The vat's notification (unir decision #208.1, #270 slice 2): opened explicitly when a service,
 * home, region, or mux names it ([service NAME N]), or lazily ensured by vat_note_ensure for
 * edges and pipelines (opening endowed "n" if present, else creating a private notification).
 * The scheduler is the sole waiter on this notification (vat_wait_idle_ex). */
static unir_notification *jacl_unir_note;
static char jacl_unir_note_name[64];
static int  jacl_unir_note_named;     /* 1 once explicitly opened via vat_note_open */
static int  jacl_unir_note_is_n;      /* 1 if vat_note_ensure opened endowed "n" */
static int64_t jacl_unir_edge_post = -1;
static int64_t jacl_unir_end_post  = -1;
static int32_t jacl_unir_note_waiting;
/* Internal wake badge disjoint from unir's reserved badges (UNIR_EDGE_BADGE = 1,
 * UNIR_END_BADGE = 1<<62, UNIR_NS_BADGE = 1<<63; jacl_impl#270 constraint 2). */
#define JACL_UNIR_OWN (1ull << 61)
_Static_assert((JACL_UNIR_OWN & (UNIR_EDGE_BADGE | UNIR_END_BADGE | UNIR_NS_BADGE)) == 0,
               "JACL_UNIR_OWN must be disjoint from Unir's reserved notification badges");
/* Fallback slice bound ONLY when a bounded wait runs in a domain with no "clock" capability. */
#define JACL_UNIR_SLICE_NS 1000000000L

/* Moves whenever an armed end/service signals the notification, a task wrote to a transcript or
 * ended, or a task was asked to stop: what event-waiting fibers compare against. */
static int32_t jacl_unir_events;
/* Moves when a task writes to a transcript or ends (vat_stir): what ends a stirred wait early. */
static int32_t jacl_unir_stirs;

/* Whether a vat notification is open (queried by sched.c for unendowed-clock timers). */
static int vat_has_note(void) { return jacl_unir_note != 0; }

/* Wakes the worker waiting on the notification, if one is open. */
static void vat_wake(void) {
  if (jacl_unir_note) (void)unir_notification_signal(jacl_unir_note, JACL_UNIR_OWN);
}

/* Moves jacl_unir_events, moving all JACL_WAIT_EVENT fibers onto their ready queues. */
static void vat_events(void) {
  (void)__vm_atomic_add32(&jacl_unir_events, 1);
  jacl_sched_wake_events();
  (void)__vm_notify(&jacl_unir_events, 1 << 30);
}

/* Called under sched.c's slock (complete_job): records a stir and wakes event waiters without
 * re-entering slock. Caller invokes pool_wake() right after sunlock(). */
static void vat_stir_locked(void) {
  (void)__vm_atomic_add32(&jacl_unir_stirs, 1);
  (void)__vm_atomic_add32(&jacl_unir_events, 1);
  (void)sched_wake_events_locked();
  (void)__vm_notify(&jacl_unir_events, 1 << 30);
}

/* What a fiber waiting for a service's next event wants to see: a task wrote to a transcript, or
 * ended. Wakes event waiters and every idle worker. */
static void vat_stir(void) {
  (void)__vm_atomic_add32(&jacl_unir_stirs, 1);
  vat_events();
  pool_wake();
}

/* The scheduler's sole wait on the vat's notification, up to `ns` (<0: unbounded; 0: poll).
 * Returns:
 *   0 — did not wait (no notification open, or another worker already holds the wait)
 *   1 — waited and observed at least one badge (or ns < 0)
 *   2 — waited with ns >= 0 and timed out (badges == 0; unir decision #432.2) */
static int vat_wait_idle_ex(long ns) {
  if (!jacl_unir_note || __vm_atomic_cas32(&jacl_unir_note_waiting, 0, 1) != 0) return 0;
  uint64_t badges = 0;
  (void)unir_notification_wait(jacl_unir_note, ns, &badges);
  __vm_atomic_store32(&jacl_unir_note_waiting, 0);
  int outside = (badges & ~JACL_UNIR_OWN) != 0;
  if (outside) vat_events();
  if (jacl_pool_nthreads && (outside || ns)) pool_nudge();
  return (badges == 0 && ns >= 0) ? 2 : 1;
}

/* Parks the calling fiber on the scheduler until jacl_unir_events moves from `seen`, a job-control
 * request arrives, or `ns` passes (<0: unbounded). Returns 2 on timeout, 0 on wake. */
static int vat_await(int32_t seen, long ns) {
  int w = jacl_sched_wait_event(seen, ns);
  if (w >= 0) return w;
  return __vm_wait32(&jacl_unir_events, seen, ns);
}

/* Bounded-wait deadline tracking (#270 slice 2, Option A): uses exact monotonic jacl_clock_now_ns()
 * when the "clock" capability is granted (zero slicing), falling back to relative remaining ns
 * otherwise. */
typedef struct {
  int64_t deadline;
  int     has_clock;
} JaclWaitBudget;

static JaclWaitBudget vat_budget_begin(long left) {
  JaclWaitBudget b = { (int64_t)left, 0 };
  if (left > 0) {
    int64_t now = jacl_clock_now_ns();
    if (now >= 0) { b.has_clock = 1; b.deadline = sched_add_ns(now, left); }
  }
  return b;
}

static long vat_budget_rem(const JaclWaitBudget *b) {
  if (b->deadline < 0) return -1;
  if (b->deadline == 0) return 0;
  if (b->has_clock) {
    int64_t now = jacl_clock_now_ns();
    if (now < 0) return 0;
    int64_t r = b->deadline - now;
    return r <= 0 ? 0 : (long)r;
  }
  return (long)b->deadline;
}

static void vat_budget_after(JaclWaitBudget *b, int w, long ns) {
  if (!b->has_clock && w == 2 && b->deadline > 0 && ns > 0)
    b->deadline = b->deadline > ns ? b->deadline - ns : 0;
}

/* Opens the vat's notification, the one it was endowed with under `name`, unless it is open:
 * under the vat's lock. 0, or why not. A vat has one: another name is refused. */
static const char *vat_note_open(unir_vat *vat, const char *name, uint32_t len) {
  if (jacl_unir_note_named) {
    uint32_t k = 0;
    while (k < len && jacl_unir_note_name[k] == name[k]) k++;
    return k == len && !jacl_unir_note_name[k] ? 0 : "the vat has one notification";
  }
  if (len >= sizeof jacl_unir_note_name) return "the notification's name is too long";
  if (jacl_unir_note && jacl_unir_note_is_n && len == 1 && name[0] == 'n') {
    jacl_unir_note_name[0] = 'n';
    jacl_unir_note_name[1] = 0;
    jacl_unir_note_named = 1;
    return 0;
  }
  unir_notification *n = vat ? unir_notification_open(vat, name, len) : 0;
  if (!n) return "no notification granted by that name";
  for (uint32_t k = 0; k < len; k++) jacl_unir_note_name[k] = name[k];
  jacl_unir_note_name[len] = 0;
  jacl_unir_note = n;
  jacl_unir_note_named = 1;
  jacl_unir_note_is_n = (len == 1 && name[0] == 'n');
  jacl_unir_edge_post = -1;
  jacl_unir_end_post = -1;
  return 0;
}

/* Ensures `jacl_unir_note` exists so local channels and pipelines can wire `wake_via` posts to
 * the scheduler's one notification (#270 slice 2). Prefers endowed "n" when present so services
 * and edges share one notification; otherwise creates a private vat-owned notification.
 * Under the vat's lock. */
static unir_notification *vat_note_ensure(unir_vat *vat) {
  if (jacl_unir_note) return jacl_unir_note;
  if (!vat) return 0;
  if (unir_endowed(vat, "n", 1) >= 0) {
    unir_notification *n = unir_notification_open(vat, "n", 1);
    if (n) {
      jacl_unir_note = n;
      jacl_unir_note_is_n = 1;
      return n;
    }
  }
  jacl_unir_note = unir_notification_create(vat);
  return jacl_unir_note;
}

/* Cached post-only capability signalling UNIR_EDGE_BADGE on this vat's notification. Under vat_take. */
static int64_t vat_edge_post(unir_vat *vat) {
  if (jacl_unir_edge_post >= 0) return jacl_unir_edge_post;
  unir_notification *n = vat_note_ensure(vat);
  if (!n) return -1;
  jacl_unir_edge_post = unir_notification_badge(vat, n, UNIR_EDGE_BADGE);
  return jacl_unir_edge_post;
}

/* Cached post-only capability signalling UNIR_END_BADGE on this vat's notification. Under vat_take. */
static int64_t vat_end_post(unir_vat *vat) {
  if (jacl_unir_end_post >= 0) return jacl_unir_end_post;
  unir_notification *n = vat_note_ensure(vat);
  if (!n) return -1;
  jacl_unir_end_post = unir_notification_badge(vat, n, UNIR_END_BADGE);
  return jacl_unir_end_post;
}

/* The vat, created on first use: a spawned one's (a pipeline stage's, pipe_unir.c, or a
 * service's client's, service_unir.c) holds the arguments and capabilities its parent passed,
 * which unir_vat_child reads; a root's is unir_vat_root. Since unir#736 (decision #736.1),
 * unir-temen places shared regions via temen's kernel VA broker (`__vm_region_map_any`) and
 * ignores `map_base`/`map_end`, so no VA reservation is needed. Under the vat's lock. */
static unir_vat *unir_vat_get(void) {
  if (!jacl_unir_vat) {
    jacl_unir_vat = unir_vat_child(0, 0);
    if (!jacl_unir_vat) jacl_unir_vat = unir_vat_root(0, 0);
  }
  return jacl_unir_vat;
}

static int chan_be_open(uint32_t cap, void **w, void **r, uint32_t *max, uint32_t *armable) {
  int64_t len = unir_edge_len(cap, JACL_UNIR_SLOT);
  int64_t mp = unir_edge_max_payload(cap, JACL_UNIR_SLOT);
  if (len < 0 || mp <= 0) return 0;
  unir_vat *vat = vat_take();
  int64_t edge = vat ? unir_region_create(vat, (uint64_t)len) : -1;
  unir_producer *p = edge >= 0 ? unir_producer_open(vat, edge, cap, JACL_UNIR_SLOT) : 0;
  unir_consumer *c = p ? unir_consumer_open(vat, edge, cap, JACL_UNIR_SLOT) : 0;
  int64_t post = (p && c) ? vat_edge_post(vat) : -1;
  if (p && c && post >= 0) {
    (void)unir_producer_wake_via(p, post);
    (void)unir_consumer_wake_via(c, post);
  }
  vat_give();
  if (!c) {
    if (p) unir_producer_free(p);
    return 0;
  }
  *w = p;
  *r = c;
  *max = (uint32_t)mp;
  *armable = post >= 0 ? 1u : 0u;
  return 1;
}

/* An ended edge: a clean end (complete, or the reader's cancel) or a sever. */
static int64_t chan_unir_ended(uint32_t ended) {
  return (ended & 3) == 3 ? CHAN_BE_SEVERED : CHAN_BE_END;
}

static int64_t chan_be_write(JaclChan *c, const uint8_t *p, uint32_t n) {
  unir_producer *pr = (unir_producer *)c->handle;
  if (!c->armable || !jacl_unir_note || !ctl_job()) {
    int64_t s = unir_producer_write(pr, 1, p, n, -1);
    if (s == UNIR_EENDED) return chan_unir_ended(unir_producer_ended(pr));
    return s < 0 ? CHAN_BE_FAILED : 0;
  }
  for (;;) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    int64_t s = unir_producer_write(pr, 1, p, n, 0);
    if (s != UNIR_ESTALLED) {
      if (s == UNIR_EENDED) return chan_unir_ended(unir_producer_ended(pr));
      return s < 0 ? CHAN_BE_FAILED : 0;
    }
    int64_t armed = unir_producer_arm(pr);
    if (armed < 0) {
      if (armed == UNIR_EENDED) return chan_unir_ended(unir_producer_ended(pr));
      return CHAN_BE_FAILED;
    }
    if (armed > 0) {
      (void)vat_await(seen, -1);
      (void)unir_producer_disarm(pr);
    }
    if (jacl_ctl_pending()) {
      chan_release(c);
      jacl_ctl_point();
      while (__vm_atomic_cas32(&c->busy, 0, 1) != 0)
        jacl_sched_wait_word(&c->busy, 1, 0);
      if (c->closed) return CHAN_BE_END;
    }
  }
}

static unir_schema *jv_schema(void);

/* One attempt, waiting up to `timeout_ns`, at read end `c`'s next frame on its edge `h`: its
 * length, with the frame in `c->tail`, or a UNIR_E* code. A CHAN_UNKNOWN end first learns what
 * the edge carries (unir spec §3): an offer on substream 0 is accepted as the value schema, and
 * the end then reads verified messages; any other first frame means bytes, read as they are. A
 * writer offering another schema is refused (UNIR_EREFUSED). A CHAN_ADOPT end adopts whatever
 * schema is offered instead, and keeps each message's catalog entry in `c->entry`. */
static int64_t chan_unir_next(JaclChan *c, unir_consumer *h, int64_t timeout_ns) {
  if (c->typed == CHAN_UNKNOWN || c->typed == CHAN_ADOPT) {
    int64_t sub = unir_consumer_next_substream(h, timeout_ns);
    if (sub < 0) return sub;
    if (sub == 0) {
      /* The writer sends its whole offer at once, so the accept waits no longer than it takes. */
      int64_t st = UNIR_EINVALID;
      if (c->typed == CHAN_ADOPT) {
        c->agree = unir_consumer_adopt(h, -1, &st);
        if (!c->agree) return st < 0 ? st : UNIR_EINVALID;
        c->typed = CHAN_ADOPTED;
      } else {
        unir_schema *s = jv_schema();
        c->agree = s ? unir_consumer_accept(h, s, -1, &st) : 0;
        if (!c->agree) return st < 0 ? st : UNIR_EINVALID;
        c->typed = CHAN_VALUES;
      }
    } else {
      c->typed = CHAN_BYTES;
    }
  }
  if (c->typed == CHAN_BYTES) return unir_consumer_read(h, c->tail, c->max, timeout_ns, 0);
  uint32_t entry = 0;
  const uint8_t *frame = 0;
  int64_t n = unir_agreement_recv((unir_agreement *)c->agree, h, timeout_ns, &entry, &frame);
  if (n < 0) return n;
  if ((uint64_t)n > c->max) {   /* a materialized message past a frame; none with one schema */
    unir_consumer_sever(h, 3 /* malformed-frame */);
    return UNIR_EENDED;
  }
  memcpy(c->tail, frame, (size_t)n);   /* the verified message, private to this vat */
  c->entry = entry;
  return n;
}

/* Frees a read end's agreement, once nothing reads it. */
static void chan_unir_forget(JaclChan *c) {
  if (c->agree) unir_agreement_free((unir_agreement *)c->agree);
  c->agree = 0;
}

static int64_t chan_be_read(JaclChan *c) {
  unir_consumer *r = (unir_consumer *)c->handle;
  if (!c->armable || !jacl_unir_note || !ctl_job()) {
    int64_t s = chan_unir_next(c, r, -1);
    if (s == UNIR_EENDED) return chan_unir_ended(unir_consumer_ended(r));
    return s < 0 ? CHAN_BE_FAILED : s;
  }
  for (;;) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    int64_t s = chan_unir_next(c, r, 0);
    if (s != UNIR_ESTALLED) {
      if (s == UNIR_EENDED) return chan_unir_ended(unir_consumer_ended(r));
      return s < 0 ? CHAN_BE_FAILED : s;
    }
    int64_t armed = unir_consumer_arm(r);
    if (armed < 0) {
      if (armed == UNIR_EENDED) return chan_unir_ended(unir_consumer_ended(r));
      return CHAN_BE_FAILED;
    }
    if (armed > 0) {
      (void)vat_await(seen, -1);
      (void)unir_consumer_disarm(r);
    }
    if (jacl_ctl_pending()) {
      chan_release(c);
      jacl_ctl_point();
      while (__vm_atomic_cas32(&c->busy, 0, 1) != 0)
        jacl_sched_wait_word(&c->busy, 1, 0);
      if (c->closed) return CHAN_BE_END;
    }
  }
}

static void chan_be_close(void *h, uint32_t end) {
  if (end == CHAN_W) unir_producer_complete((unir_producer *)h);
  else unir_consumer_cancel((unir_consumer *)h);
}

/* The cause of a sever (unir-wire Cause), or -1. */
static int chan_be_cause(void *h, uint32_t end) {
  uint32_t e = end == CHAN_W ? unir_producer_ended((unir_producer *)h)
                             : unir_consumer_ended((unir_consumer *)h);
  return (e & 3) == 3 ? (int)((e >> 2) & 0xF) : -1;
}
