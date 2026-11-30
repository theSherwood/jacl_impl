/* home_unir.c — a replica's home, its frames carried for a sync held elsewhere, and a job's one
 * wait (jacl_impl#295; theSherwood/unir#619, docs/UNIR_SERVICES.md). Included by chan.c with the
 * unir backend, after service_unir.c.
 *
 * A program whose replica's syncs are held outside JACL, as an editor's core holds them
 * (theSherwood/nisaba#48), carries their frames over the store session it was granted, unchanged:
 * - [home NAME N] opens the session granted as NAME (NAME.requests, NAME.replies, NAME.post) as a
 *   replica's home, and the vat's notification N with it, which its messages signal: a handle.
 * - [home-limits H] is what the held sync is made with to speak the session,
 *   [vec REQUESTS WINDOW REPLIES] (unir_store.h's unir_limits).
 * - [home-put H BUF LEN] sends the session one frame the sync made, LEN bytes of the u8 buffer
 *   BUF: nil, or an error.
 * - [home-next H BUF] takes one message the home sent, in this program's schema: its frame copied
 *   into BUF, and [vec ENTRY LEN] (unir_store.h's UNIR_STORE_REPLY, CHANGE or FED); nil if none
 *   has come; or an error.
 * - [home-ended H] is how the session's edges ended, unir.h's `*_ended` word (0 while open),
 *   which the program tells its sync once a put or a take fails.
 *
 * [job-wait NS] is a job's one wait over all it listens to: it arms every home this vat opened,
 * and every service opened with the vat's notification, then parks the fiber until one of them
 * has something, one of this program's tasks writes to a transcript or ends, or NS nanoseconds
 * pass (negative: no bound). A task's write or end since the last `job-wait` returned ends the
 * next at once, so none is lost while the program looks at what it holds, as `service-event`'s
 * stirred waits are (jacl_impl#270). It parks as `service-event` does (vat_await): the idle worker
 * waits on the notification meanwhile, so the program's other tasks run. True once something may
 * be ready; false once NS passed. Its bound is relative, as `service-event`'s is, so no clock of
 * the runtime's is read; a program times its own work on the clock it was granted ([clock]).
 * jacl_impl#270's slice 2, the scheduler's own waits, takes it over as it takes over
 * `service-event`'s.
 *
 * A home is one sync at a time, from one fiber. Homes a program leaves open close when it exits
 * (jacl_homes_close, from jacl_stage_finish). */

#define JACL_HOMES 4u
#define JACL_HOME_FRAMES 8u   /* a job's store session's geometry (unir_roles::geometry) */
#define JACL_HOME_SLOT 4096u

static unir_home *jacl_homes[JACL_HOMES];

static unir_home *home_of(JaclVal h) {
  if (!jaclrt_is_i32(h)) return 0;
  int32_t i = jaclrt_as_i32(h);
  return i >= 0 && (uint32_t)i < JACL_HOMES ? jacl_homes[i] : 0;
}

/* A u8 buffer's bytes and length, or 0 if `b` is no [Buf n u8]. */
static uint8_t *home_bytes(JaclVal b, uint32_t *n) {
  if (jaclrt_type_index(b) != 0x1E || fb_ndims(b) != 1 || fb_code(b) > 1) return 0;
  *n = (uint32_t)fb_outer(b);
  return (uint8_t *)fb_data(b);
}

/* An error that names its builtin and why. */
static JaclVal home_err(const char *what, const char *why) {
  static char msg[96];
  uint32_t n = 0;
  for (const char *p = what; *p && n < 40; p++) msg[n++] = *p;
  for (const char *p = ": "; *p; p++) msg[n++] = *p;
  for (const char *p = why; *p && n < sizeof msg - 1; p++) msg[n++] = *p;
  msg[n] = 0;
  return chan_err(msg);
}

/* [home NAME N]: the session granted as NAME, as a replica's home, its messages signalling the
 * vat's notification N, which is opened with it: an integer handle; or an error. */
JaclVal jacl_home(JaclVal name, JaclVal note) {
  if (!jaclrt_is_string(name)) return home_err("home", "the name is not a string");
  if (!jaclrt_is_string(note)) return home_err("home", "the notification's name is not a string");
  char nb[128], nn[64];
  uint32_t len = jacl_str_len(name), nlen = jacl_str_len(note);
  if (len >= sizeof nb) return home_err("home", "the name is too long");
  if (nlen >= sizeof nn) return home_err("home", "the notification's name is too long");
  jacl_str_bytes(name, nb, sizeof nb);
  jacl_str_bytes(note, nn, sizeof nn);
  int64_t st = UNIR_EINVALID;
  int32_t slot = -1;
  /* The connect holds the vat while it waits for the store vat's offer, as a service's does. */
  unir_vat *vat = vat_take();
  for (uint32_t i = 0; i < JACL_HOMES && slot < 0; i++)
    if (!jacl_homes[i]) slot = (int32_t)i;
  const char *why = vat ? vat_note_open(vat, nn, nlen) : "no vat";
  unir_home *h = !why && slot >= 0
      ? unir_home_open(vat, (const uint8_t *)nb, len, JACL_HOME_FRAMES, JACL_HOME_SLOT, &st)
      : 0;
  if (h) jacl_homes[slot] = h;
  vat_give();
  if (h) return jaclrt_i32(slot);
  if (why) return home_err("home", why);
  if (slot < 0) return home_err("home", "too many open");
  return home_err("home", st == UNIR_ENOCAP ? "none granted by that name"
                                            : "the store vat did not connect");
}

/* [home-limits H]: [vec REQUESTS WINDOW REPLIES], the limits a sync held elsewhere is made with
 * to speak this session (unir_home_limits). */
JaclVal jacl_home_limits(JaclVal hv) {
  unir_home *h = home_of(hv);
  if (!h) return home_err("home-limits", "not an open home");
  unir_limits l;
  unir_home_limits(h, &l);
  JaclVal v = jacl_vec_push(jacl_vec_empty(), jacl_int_result((int64_t)l.requests));
  v = jacl_vec_push(v, jacl_int_result((int64_t)l.window));
  return jacl_vec_push(v, jacl_int_result((int64_t)l.replies));
}

/* [home-put H BUF LEN]: the first LEN bytes of BUF, a frame a sync made, sent the home: nil, or
 * an error ([home-ended H] says how the session ended). */
JaclVal jacl_home_put(JaclVal hv, JaclVal buf, JaclVal lenv) {
  unir_home *h = home_of(hv);
  if (!h) return home_err("home-put", "not an open home");
  uint32_t cap = 0;
  uint8_t *p = home_bytes(buf, &cap);
  int64_t len = 0;
  if (!p) return home_err("home-put", "the frame is not a [Buf n u8]");
  if (!jacl_int_val_checked(lenv, &len) || len < 0 || len > (int64_t)cap)
    return home_err("home-put", "the length is not within the buffer");
  unir_vat *vat = vat_take();
  int64_t r = unir_home_put(vat, h, p, (uint64_t)len);
  vat_give();
  return r == 0 ? JACL_NIL : home_err("home-put", r == UNIR_EENDED ? "the session ended"
                                                                  : "the session failed");
}

/* [home-next H BUF]: the next message the home sent, its frame copied into BUF, as
 * [vec ENTRY LEN]; nil if none has come; or an error ([home-ended H] says how the session ended).
 * A message larger than BUF stays for the next take, which a larger buffer can make. */
JaclVal jacl_home_next(JaclVal hv, JaclVal buf) {
  unir_home *h = home_of(hv);
  if (!h) return home_err("home-next", "not an open home");
  uint32_t cap = 0;
  uint8_t *p = home_bytes(buf, &cap);
  if (!p) return home_err("home-next", "the buffer is not a [Buf n u8]");
  uint32_t entry = 0;
  unir_vat *vat = vat_take();
  int64_t r = unir_home_next(vat, h, &entry, p, cap, 0);
  vat_give();
  if (r > 0)
    return jacl_vec_push(jacl_vec_push(jacl_vec_empty(), jacl_int_result((int64_t)entry)),
                         jacl_int_result(r));
  if (r == 0) return JACL_NIL;
  return home_err("home-next", r == UNIR_ETOO_SMALL ? "the buffer is smaller than the frame"
                             : r == UNIR_EMALFORMED ? "a message this program has no reading of"
                             : r == UNIR_EENDED ? "the session ended"
                             : "the session failed");
}

/* [home-ended H]: unir.h's `*_ended` word for the session's edges, 0 while they are open. */
JaclVal jacl_home_ended(JaclVal hv) {
  unir_home *h = home_of(hv);
  if (!h) return home_err("home-ended", "not an open home");
  return jacl_int_result((int64_t)unir_home_ended(h));
}

/* Arms every home, and every service opened with the vat's notification, for a wait on it: 1 if
 * all armed, 0 if one has something to take, or failed, so the caller looks now. Each armed end
 * is marked in `armed`. Under the vat's lock. */
static int job_arm(unir_vat *vat, uint8_t *armed) {
  int all = 1;
  for (uint32_t i = 0; i < JACL_HOMES; i++) {
    armed[i] = 0;
    if (!jacl_homes[i]) continue;
    int64_t a = unir_home_arm(vat, jacl_homes[i]);
    if (a == 1) armed[i] = 1;
    else all = 0;
  }
  for (uint32_t i = 0; i < JACL_SERVICES; i++) {
    armed[JACL_HOMES + i] = 0;
    if (!jacl_services[i] || !jacl_service_woken[i]) continue;
    int64_t a = unir_service_arm(vat, jacl_services[i]);
    if (a == 1) armed[JACL_HOMES + i] = 1;
    else all = 0;
  }
  return all;
}

/* Disarms the ends `job_arm` armed, whatever the wait returned, and clears their marks. Under the
 * vat's lock. */
static void job_disarm(unir_vat *vat, uint8_t *armed) {
  for (uint32_t i = 0; i < JACL_HOMES; i++)
    if (armed[i] && vat) (void)unir_home_disarm(vat, jacl_homes[i]);
  for (uint32_t i = 0; i < JACL_SERVICES; i++)
    if (armed[JACL_HOMES + i] && vat) (void)unir_service_disarm(vat, jacl_services[i]);
  for (uint32_t i = 0; i < JACL_HOMES + JACL_SERVICES; i++) armed[i] = 0;
}

/* jacl_unir_stirs when the last `job-wait` returned: a task's write or end since then ends the next
 * at once. 0 before the first, so the first sees those since the program began. */
static int32_t jacl_job_stirs;

/* job-wait's wait, `left` ns (negative: no bound): JACL_TRUE once a home or a service has
 * something, or a task wrote or ended; JACL_FALSE once `left` passed. Each wake looks again, so
 * one meant for another fiber (another service's event) waits on. A bounded park is at most a
 * slice (JACL_UNIR_SLICE_NS), as `service-event`'s is. */
static JaclVal job_wait(int64_t left) {
  uint8_t armed[JACL_HOMES + JACL_SERVICES] = {0};
  for (;;) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    if (__vm_atomic_load32(&jacl_unir_stirs) != jacl_job_stirs) return JACL_TRUE;
    unir_vat *vat = vat_take();
    int all = vat ? job_arm(vat, armed) : 0;
    if (!all || !left) job_disarm(vat, armed);
    vat_give();
    if (!all) return JACL_TRUE;
    if (!left) return JACL_FALSE;
    long ns = left < 0 ? -1 : left > JACL_UNIR_SLICE_NS ? JACL_UNIR_SLICE_NS : (long)left;
    int w = vat_await(seen, ns, ns < 0 ? -1 : (int32_t)(ns / 1000 + 1));
    vat = vat_take();
    job_disarm(vat, armed);
    vat_give();
    jacl_ctl_point();   /* a waiting job can be cancelled or suspended */
    if (w == 2 && left > 0) left = left > ns ? left - ns : 0;
  }
}

/* [job-wait NS]: as the header says. */
JaclVal jacl_job_wait(JaclVal nsv) {
  int64_t left = 0;
  if (!jacl_int_val_checked(nsv, &left)) return chan_err("job-wait: NS is not an integer");
  if (!jacl_unir_note) return chan_err("job-wait: no home or service waits on the vat's notification");
  JaclVal r = job_wait(left);
  /* What the program sees next starts here: it looks at what it holds after this returns. */
  jacl_job_stirs = __vm_atomic_load32(&jacl_unir_stirs);
  return r;
}

/* At exit: close the homes still open, so the store vat drops this client. */
static void jacl_homes_close(void) {
  for (uint32_t i = 0; i < JACL_HOMES; i++) {
    if (!jacl_homes[i]) continue;
    unir_vat *vat = vat_take();
    unir_home_free(vat, jacl_homes[i]);
    vat_give();
    jacl_homes[i] = 0;
  }
}
