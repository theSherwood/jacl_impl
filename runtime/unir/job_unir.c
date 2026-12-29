/* job_unir.c — what a full-screen job's loop holds: a replica's home, its frames carried for a
 * sync held elsewhere; its region; and its one wait (jacl_impl#295; theSherwood/unir#619,
 * docs/UNIR_SERVICES.md). Included by chan.c with the unir backend, after service_unir.c.
 *
 * A program whose replica's syncs are held outside JACL, as an editor's core holds them
 * (theSherwood/nisaba#48), carries their frames over the store session it was granted, unchanged:
 * - [home NAME N] opens the session granted as NAME (NAME.requests, NAME.replies, NAME.post) as a
 *   replica's home, and the vat's notification N with it, which its messages signal: a handle.
 * - [home-limits H] is what the held sync is made with to speak the session,
 *   [vec REQUESTS WINDOW REPLIES] (unir_store.h's unir_limits).
 * - [home-put H BUF LEN] sends the session one frame the sync made, the first LEN bytes of the
 *   flat buffer BUF: nil, or an error.
 * - [home-next H BUF] takes one message the home sent, in this program's schema: its frame copied
 *   into BUF, and [vec ENTRY LEN] (unir_store.h's UNIR_STORE_REPLY, CHANGE or FED); nil if none
 *   has come; or an error.
 * - [home-ended H] is how the session's edges ended, unir.h's `*_ended` word (0 while open),
 *   which the program tells its sync once a put or a take fails.
 *
 * A full-screen job draws in the region it was granted (unir_drawer_*), as cells it makes itself,
 * and hears its keys, size and focus. The loop forwards both, unconverted: an editor's Nim draws
 * the cells and reads the events in place (theSherwood/nisaba#48, #52).
 * - [region NAME N] opens the region granted as NAME (a full-screen job's is `region`), and the
 *   vat's notification N with it, which its events signal: a handle.
 * - [region-present R CELLS ROWS COLS CROW CCOL] presents ROWS by COLS cells as the region's next
 *   frame, the cursor at row CROW and column CCOL (hidden if either is outside): CELLS a flat
 *   buffer holding them, each a unir_cell (four u32: the character, its colour, the colour
 *   behind it and its style), row by row. Nil, or an error.
 * - [region-next R BUF] sends what waits to be sent, then takes the next event: the unir_event
 *   copied into the flat buffer BUF, and its kind (UNIR_EVENT_SIZE, KEY, FOCUS, ...); nil if none
 *   has come; or an error.
 * - [region-close R] ends the region: what was presented goes, and the last frame is the job's
 *   report. Nil.
 *
 * [job-wait NS] is a job's one wait over all it listens to: it arms every home and region this vat
 * opened, and every service opened with the vat's notification, then parks the fiber until one of
 * them has something (a region also once a frame waiting to go has room, which region-next
 * sends), one of this program's tasks writes to a transcript or ends, or NS nanoseconds pass
 * (negative: no bound). A task's write or end since the last `job-wait` returned ends the next at
 * once, so none is lost while the program looks at what it holds, as `service-event`'s stirred
 * waits are (jacl_impl#270). It parks as `service-event` does (vat_await): the idle worker waits on
 * the notification meanwhile, so the program's other tasks run. True once something may be ready;
 * false once NS passed. Its bound is relative, as `service-event`'s is, so no clock of the
 * runtime's is read; a program times its own work on the clock it was granted ([clock]).
 * jacl_impl#270's slice 2, the scheduler's own waits, takes it over as it takes over
 * `service-event`'s.
 *
 * A home or a region is used from one fiber. Those a program leaves open close when it exits
 * (jacl_job_ends_close, from jacl_stage_finish). */

#define JACL_HOMES 4u
#define JACL_HOME_FRAMES 8u   /* a job's store session's geometry (unir_roles::geometry) */
#define JACL_HOME_SLOT 4096u
#define JACL_REGIONS 2u

/* Each a unir_home *, and a unir_drawer *: untyped, so one open and one lookup serve both. */
static void *jacl_homes[JACL_HOMES];
static void *jacl_regions[JACL_REGIONS];

/* The end a handle names in `table`, `n` long, or 0. */
static void *end_of(void *const *table, uint32_t n, JaclVal h) {
  if (!jaclrt_is_i32(h)) return 0;
  int32_t i = jaclrt_as_i32(h);
  return i >= 0 && (uint32_t)i < n ? table[i] : 0;
}

/* A one-dimensional flat buffer's bytes and their count, whatever its scalar type: a frame is
 * bytes, a cell four u32. 0 if `b` is no such buffer. */
static uint8_t *end_bytes(JaclVal b, uint32_t *n) {
  if (jaclrt_type_index(b) != 0x1E || fb_ndims(b) != 1) return 0;
  *n = (uint32_t)fb_outer(b) * (uint32_t)fb_esize(fb_code(b));
  return (uint8_t *)fb_data(b);
}

/* An error that names its builtin and why. */
static JaclVal end_err(const char *what, const char *why) {
  static char msg[96];
  uint32_t n = 0;
  for (const char *p = what; *p && n < 40; p++) msg[n++] = *p;
  for (const char *p = ": "; *p; p++) msg[n++] = *p;
  for (const char *p = why; *p && n < sizeof msg - 1; p++) msg[n++] = *p;
  msg[n] = 0;
  return chan_err(msg);
}

/* Opens an end granted as NAME, its messages or events signalling the vat's notification N,
 * which is opened with it, into the first free slot of `table`, `n` long, by `open` (under the
 * vat's lock, given the name): its handle, or an error naming `what`. The open holds the vat
 * while it waits for its peer's offer, as a service's does. */
static JaclVal end_open(const char *what, JaclVal name, JaclVal note, void **table, uint32_t n,
                        void *(*open)(unir_vat *, const char *, uint32_t, int64_t *)) {
  if (!jaclrt_is_string(name)) return end_err(what, "the name is not a string");
  if (!jaclrt_is_string(note)) return end_err(what, "the notification's name is not a string");
  char nb[128], nn[64];
  uint32_t len = jacl_str_len(name), nlen = jacl_str_len(note);
  if (len >= sizeof nb) return end_err(what, "the name is too long");
  if (nlen >= sizeof nn) return end_err(what, "the notification's name is too long");
  jacl_str_bytes(name, nb, sizeof nb);
  jacl_str_bytes(note, nn, sizeof nn);
  int64_t st = UNIR_EINVALID;
  int32_t slot = -1;
  unir_vat *vat = vat_take();
  for (uint32_t i = 0; i < n && slot < 0; i++)
    if (!table[i]) slot = (int32_t)i;
  const char *why = vat ? vat_note_open(vat, nn, nlen) : "no vat";
  void *e = !why && slot >= 0 ? open(vat, nb, len, &st) : 0;
  if (e) table[slot] = e;
  vat_give();
  if (e) return jaclrt_i32(slot);
  if (why) return end_err(what, why);
  if (slot < 0) return end_err(what, "too many open");
  return end_err(what, st == UNIR_ENOCAP ? "none granted by that name" : "its peer did not connect");
}

static void *home_open(unir_vat *vat, const char *name, uint32_t len, int64_t *st) {
  return unir_home_open(vat, (const uint8_t *)name, len, JACL_HOME_FRAMES, JACL_HOME_SLOT, st);
}

static void *region_open(unir_vat *vat, const char *name, uint32_t len, int64_t *st) {
  return unir_drawer_open(vat, name, len, st);
}

/* [home NAME N]: the session granted as NAME, as a replica's home, its messages signalling the
 * vat's notification N, which is opened with it: an integer handle; or an error. */
JaclVal jacl_home(JaclVal name, JaclVal note) {
  return end_open("home", name, note, jacl_homes, JACL_HOMES, home_open);
}

/* [home-limits H]: [vec REQUESTS WINDOW REPLIES], the limits a sync held elsewhere is made with
 * to speak this session (unir_home_limits). */
JaclVal jacl_home_limits(JaclVal hv) {
  unir_home *h = end_of(jacl_homes, JACL_HOMES, hv);
  if (!h) return end_err("home-limits", "not an open home");
  unir_limits l;
  unir_home_limits(h, &l);
  JaclVal v = jacl_vec_push(jacl_vec_empty(), jacl_int_result((int64_t)l.requests));
  v = jacl_vec_push(v, jacl_int_result((int64_t)l.window));
  return jacl_vec_push(v, jacl_int_result((int64_t)l.replies));
}

/* [home-put H BUF LEN]: the first LEN bytes of BUF, a frame a sync made, sent the home: nil, or
 * an error ([home-ended H] says how the session ended). */
JaclVal jacl_home_put(JaclVal hv, JaclVal buf, JaclVal lenv) {
  unir_home *h = end_of(jacl_homes, JACL_HOMES, hv);
  if (!h) return end_err("home-put", "not an open home");
  uint32_t cap = 0;
  uint8_t *p = end_bytes(buf, &cap);
  int64_t len = 0;
  if (!p) return end_err("home-put", "the frame is not a flat buffer");
  if (!jacl_int_val_checked(lenv, &len) || len < 0 || len > (int64_t)cap)
    return end_err("home-put", "the length is not within the buffer");
  unir_vat *vat = vat_take();
  int64_t r = unir_home_put(vat, h, p, (uint64_t)len);
  vat_give();
  return r == 0 ? JACL_NIL : end_err("home-put", r == UNIR_EENDED ? "the session ended"
                                                                 : "the session failed");
}

/* [home-next H BUF]: the next message the home sent, its frame copied into BUF, as
 * [vec ENTRY LEN]; nil if none has come; or an error ([home-ended H] says how the session ended).
 * A message larger than BUF stays for the next take, which a larger buffer can make. */
JaclVal jacl_home_next(JaclVal hv, JaclVal buf) {
  unir_home *h = end_of(jacl_homes, JACL_HOMES, hv);
  if (!h) return end_err("home-next", "not an open home");
  uint32_t cap = 0;
  uint8_t *p = end_bytes(buf, &cap);
  if (!p) return end_err("home-next", "the buffer is not a flat buffer");
  uint32_t entry = 0;
  unir_vat *vat = vat_take();
  int64_t r = unir_home_next(vat, h, &entry, p, cap, 0);
  vat_give();
  if (r > 0)
    return jacl_vec_push(jacl_vec_push(jacl_vec_empty(), jacl_int_result((int64_t)entry)),
                         jacl_int_result(r));
  if (r == 0) return JACL_NIL;
  return end_err("home-next", r == UNIR_ETOO_SMALL ? "the buffer is smaller than the frame"
                            : r == UNIR_EMALFORMED ? "a message this program has no reading of"
                            : r == UNIR_EENDED ? "the session ended"
                            : "the session failed");
}

/* [home-ended H]: unir.h's `*_ended` word for the session's edges, 0 while they are open. */
JaclVal jacl_home_ended(JaclVal hv) {
  unir_home *h = end_of(jacl_homes, JACL_HOMES, hv);
  if (!h) return end_err("home-ended", "not an open home");
  return jacl_int_result((int64_t)unir_home_ended(h));
}

/* [region NAME N]: the region granted as NAME, its events signalling the vat's notification N,
 * which is opened with it: an integer handle; or an error. */
JaclVal jacl_region(JaclVal name, JaclVal note) {
  return end_open("region", name, note, jacl_regions, JACL_REGIONS, region_open);
}

/* [region-present R CELLS ROWS COLS CROW CCOL]: ROWS by COLS cells of CELLS as the region's next
 * frame, the cursor at (CROW, CCOL): nil, or an error. It goes once the frame going has, and never
 * waits (unir_drawer_present). */
JaclVal jacl_region_present(JaclVal rv, JaclVal cells, JaclVal rows, JaclVal cols, JaclVal crow,
                            JaclVal ccol) {
  unir_drawer *d = end_of(jacl_regions, JACL_REGIONS, rv);
  if (!d) return end_err("region-present", "not an open region");
  uint32_t cap = 0;
  uint8_t *p = end_bytes(cells, &cap);
  int64_t r = 0, c = 0, cr = 0, cc = 0;
  if (!p) return end_err("region-present", "the cells are not a flat buffer");
  if (!jacl_int_val_checked(rows, &r) || !jacl_int_val_checked(cols, &c) || r < 0 || c < 0 ||
      r > 512 || c > 1024)
    return end_err("region-present", "the size is not within 512 rows of 1024 cells");
  if ((uint64_t)r * (uint64_t)c * sizeof(unir_cell) > cap)
    return end_err("region-present", "the buffer is smaller than the frame");
  if (!jacl_int_val_checked(crow, &cr) || !jacl_int_val_checked(ccol, &cc) || cr < INT32_MIN ||
      cr > INT32_MAX || cc < INT32_MIN || cc > INT32_MAX)
    return end_err("region-present", "the cursor is not a row and a column");
  unir_vat *vat = vat_take();
  int64_t st = unir_drawer_present(vat, d, (const unir_cell *)p, (uint32_t)r, (uint32_t)c,
                                   (int32_t)cr, (int32_t)cc);
  vat_give();
  return st == 0 ? JACL_NIL : end_err("region-present", st == UNIR_EINVALID ? "a cell is not one"
                                                                            : "the region failed");
}

/* [region-next R BUF]: sends what waits to be sent, then the next event, copied into BUF as a
 * unir_event, and its kind; nil if none has come; or an error. */
JaclVal jacl_region_next(JaclVal rv, JaclVal buf) {
  unir_drawer *d = end_of(jacl_regions, JACL_REGIONS, rv);
  if (!d) return end_err("region-next", "not an open region");
  uint32_t cap = 0;
  uint8_t *p = end_bytes(buf, &cap);
  if (!p || cap < sizeof(unir_event))
    return end_err("region-next", "the buffer is smaller than an event");
  unir_event e;
  unir_vat *vat = vat_take();
  int64_t r = unir_drawer_next(vat, d, &e);
  vat_give();
  if (r == 1) {
    const uint8_t *q = (const uint8_t *)&e;
    for (uint32_t i = 0; i < sizeof e; i++) p[i] = q[i];
    return jacl_int_result((int64_t)e.kind);
  }
  if (r == 0) return JACL_NIL;
  return end_err("region-next", r == UNIR_EENDED ? "the region ended" : "the region failed");
}

/* [region-close R]: ends the region; its last frame is the job's report. Nil, or an error. */
JaclVal jacl_region_close(JaclVal rv) {
  if (!end_of(jacl_regions, JACL_REGIONS, rv))
    return end_err("region-close", "not an open region");
  int32_t i = jaclrt_as_i32(rv);
  unir_drawer *d = jacl_regions[i];
  jacl_regions[i] = 0;
  unir_vat *vat = vat_take();
  unir_drawer_close(vat, d);
  vat_give();
  return JACL_NIL;
}

/* The ends job-wait arms, in one array of marks: the homes, the regions, the services, the
 * multiplexed sessions, then the stream-fs sessions. */
#define JOB_ENDS (JACL_HOMES + JACL_REGIONS + JACL_SERVICES + JACL_MUXES + JACL_STREAM_FS_MAX)

/* Arms every home and region, and every service, mux, and stream-fs opened with the vat's
 * notification, for a wait on it: 1 if all armed, 0 if one has something to take, or failed, so
 * the caller looks now. Each armed end is marked in `armed`. Under the vat's lock. */
static int job_arm(unir_vat *vat, uint8_t *armed) {
  int all = 1;
  for (uint32_t i = 0; i < JOB_ENDS; i++) {
    armed[i] = 0;
    int64_t a;
    if (i < JACL_HOMES) {
      if (!jacl_homes[i]) continue;
      a = unir_home_arm(vat, jacl_homes[i]);
    } else if (i < JACL_HOMES + JACL_REGIONS) {
      unir_drawer *d = jacl_regions[i - JACL_HOMES];
      if (!d) continue;
      a = unir_drawer_arm(vat, d);
    } else if (i < JACL_HOMES + JACL_REGIONS + JACL_SERVICES) {
      uint32_t s = i - JACL_HOMES - JACL_REGIONS;
      if (!jacl_services[s] || !jacl_service_woken[s]) continue;
      a = unir_service_arm(vat, jacl_services[s]);
    } else if (i < JACL_HOMES + JACL_REGIONS + JACL_SERVICES + JACL_MUXES) {
      uint32_t m = i - JACL_HOMES - JACL_REGIONS - JACL_SERVICES;
      if (!jacl_muxes[m] || !jacl_mux_woken[m]) continue;
      a = unir_mux_arm(vat, jacl_muxes[m]);
    } else {
      uint32_t f = i - JACL_HOMES - JACL_REGIONS - JACL_SERVICES - JACL_MUXES;
      if (!jacl_stream_fss[f] || !jacl_stream_fs_woken[f]) continue;
      a = unir_stream_fs_arm(vat, jacl_stream_fss[f]);
    }
    if (a == 1) armed[i] = 1;
    else all = 0;
  }
  return all;
}

/* Disarms the ends `job_arm` armed, whatever the wait returned, and clears their marks. Under the
 * vat's lock. */
static void job_disarm(unir_vat *vat, uint8_t *armed) {
  for (uint32_t i = 0; i < JOB_ENDS; i++) {
    if (armed[i] && vat) {
      if (i < JACL_HOMES) (void)unir_home_disarm(vat, jacl_homes[i]);
      else if (i < JACL_HOMES + JACL_REGIONS)
        (void)unir_drawer_disarm(vat, jacl_regions[i - JACL_HOMES]);
      else if (i < JACL_HOMES + JACL_REGIONS + JACL_SERVICES)
        (void)unir_service_disarm(vat, jacl_services[i - JACL_HOMES - JACL_REGIONS]);
      else if (i < JACL_HOMES + JACL_REGIONS + JACL_SERVICES + JACL_MUXES) {
        uint32_t m = i - JACL_HOMES - JACL_REGIONS - JACL_SERVICES;
        if (jacl_muxes[m]) (void)unir_mux_disarm(vat, jacl_muxes[m]);
      } else {
        uint32_t f = i - JACL_HOMES - JACL_REGIONS - JACL_SERVICES - JACL_MUXES;
        if (jacl_stream_fss[f]) (void)unir_stream_fs_disarm(vat, jacl_stream_fss[f]);
      }
    }
    armed[i] = 0;
  }
}

/* jacl_unir_stirs when the last `job-wait` returned: a task's write or end since then ends the next
 * at once. 0 before the first, so the first sees those since the program began. */
static int32_t jacl_job_stirs;

/* job-wait's wait, `left` ns (negative: no bound): JACL_TRUE once a home, a region or a service
 * has something, or a task wrote or ended; JACL_FALSE once `left` passed. Each wake looks again,
 * so one meant for another fiber (another service's event) waits on. Uses exact host deadlines
 * when "clock" is granted (#270 slice 2, Option A). */
static JaclVal job_wait(int64_t left) {
  uint8_t armed[JOB_ENDS] = {0};
  JaclWaitBudget bud = vat_budget_begin((long)left);
  for (;;) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    if (__vm_atomic_load32(&jacl_unir_stirs) != jacl_job_stirs) return JACL_TRUE;
    long rem = vat_budget_rem(&bud);
    unir_vat *vat = vat_take();
    int all = vat ? job_arm(vat, armed) : 0;
    if (!all || !rem) job_disarm(vat, armed);
    vat_give();
    if (!all) return JACL_TRUE;
    if (!rem) return JACL_FALSE;
    long ns = rem < 0 ? -1
            : (!bud.has_clock && rem > JACL_UNIR_SLICE_NS) ? JACL_UNIR_SLICE_NS : rem;
    int w = vat_await(seen, ns);
    vat_budget_after(&bud, w, ns);
    vat = vat_take();
    job_disarm(vat, armed);
    vat_give();
    jacl_ctl_point();   /* a waiting job can be cancelled or suspended */
  }
}

/* [job-wait NS]: as the header says. */
JaclVal jacl_job_wait(JaclVal nsv) {
  int64_t left = 0;
  if (!jacl_int_val_checked(nsv, &left)) return chan_err("job-wait: NS is not an integer");
  if (!jacl_unir_note_named)
    return chan_err("job-wait: no home, region or service waits on the vat's notification");
  JaclVal r = job_wait(left);
  /* What the program sees next starts here: it looks at what it holds after this returns. */
  jacl_job_stirs = __vm_atomic_load32(&jacl_unir_stirs);
  return r;
}

/* At exit: close the regions and homes still open, so the compositor and the store vat each drop
 * this program's end, and a region's last frame is reported. */
static void jacl_job_ends_close(void) {
  for (uint32_t i = 0; i < JACL_REGIONS; i++) {
    if (!jacl_regions[i]) continue;
    unir_vat *vat = vat_take();
    unir_drawer_close(vat, jacl_regions[i]);
    vat_give();
    jacl_regions[i] = 0;
  }
  for (uint32_t i = 0; i < JACL_HOMES; i++) {
    if (!jacl_homes[i]) continue;
    unir_vat *vat = vat_take();
    unir_home_free(vat, jacl_homes[i]);
    vat_give();
    jacl_homes[i] = 0;
  }
}
