/* service_unir.c — services (theSherwood/unir#50, docs/UNIR_SERVICES.md). Included by chan.c
 * with the unir backend, after value.c.
 *
 * A service is a vat that serves its typed endpoint to its clients: unir's store vat is the
 * first. A program granted one as NAME (three capabilities: NAME.requests, NAME.replies,
 * NAME.post) opens it with [service NAME]. The service offers its schema at connect and this
 * runtime adopts it, so a program needs nothing generated to use a service: [service-call S REQ] sends a
 * value, converted to the service's request type by structure (unir's `Dynamic`: a map for a
 * struct by field name, `[map Variant payload]` or the variant's name for a sum, a string for
 * text or bytes), and returns its reply, converted back; [service-event S WAIT] returns the next
 * event the service sent, as `[map name value]`, or nil if none came within WAIT.
 * [service NAME N] opens a service whose events signal the notification the vat was endowed with
 * as N (unir decision #208.1): a wait for its events then waits on that notification, as an idle
 * worker does, rather than polling (#219).
 * A connection that is not request and reply, such as a pane (theSherwood/unir#102), is the same
 * session: [service-send S [map NAME V]] writes V on the entry named NAME and waits for nothing,
 * and every entry the other end writes comes as an event.
 * A value that does not fit the service's type is an error value, and nothing is sent.
 *
 * A session is one request at a time from one fiber. Services a program leaves open close when
 * it exits (jacl_services_close, from jacl_stage_finish and the root's exit). */

#define JACL_SERVICES 64u
#define JACL_SERVICE_FRAMES 8u      /* the service's edges' geometry: unir's store vat's */
#define JACL_SERVICE_SLOT 4096u

static unir_service *jacl_services[JACL_SERVICES];
/* Whether each was opened with the vat's notification, which its events signal while it is armed. */
static uint8_t jacl_service_woken[JACL_SERVICES];
/* jacl_unir_stirs when each session's last `service-event` returned (or it opened): a task's write
 * or end since then ends its next stirred wait at once, so none is lost between a program's look
 * at its tasks and its next wait. */
static int32_t jacl_service_stirs[JACL_SERVICES];

static unir_service *service_of(JaclVal s) {
  int32_t i = jacl_cap_slot(s, JACL_CAP_SERVICE);
  return i >= 0 && (uint32_t)i < JACL_SERVICES ? jacl_services[i] : 0;
}

/* A session with the service granted as NAME, a first-class cap handle; or an error. With `note` a
 * string, the service's events signal the vat's notification granted as `note`, which is opened
 * with it. */
static JaclVal service_open(JaclVal name, JaclVal note) {
  if (!jaclrt_is_string(name)) return chan_err("service: the name is not a string");
  char nb[128], nn[64];
  uint32_t len = jacl_str_len(name), nlen = 0;
  if (len >= sizeof nb) return chan_err("service: the name is too long");
  jacl_str_bytes(name, nb, sizeof nb);
  if (!jaclrt_is_nil(note)) {
    if (!jaclrt_is_string(note)) return chan_err("service: the notification's name is not a string");
    nlen = jacl_str_len(note);
    if (nlen >= sizeof nn) return chan_err("service: the notification's name is too long");
    jacl_str_bytes(note, nn, sizeof nn);
  }
  int64_t st = UNIR_EINVALID;
  int32_t slot = -1;
  /* The connect holds the vat while it waits for the service's offer: the service is running
   * (it spawned this vat), so the wait is short. */
  unir_vat *vat = vat_take();
  for (uint32_t i = 0; i < JACL_SERVICES && slot < 0; i++)
    if (!jacl_services[i]) slot = (int32_t)i;
  const char *why = !jaclrt_is_nil(note) ? vat_note_open(vat, nn, nlen) : 0;
  unir_service *s = !why && vat && slot >= 0
      ? unir_service_open(vat, (const uint8_t *)nb, len, JACL_SERVICE_FRAMES, JACL_SERVICE_SLOT,
                          jv_values_schema, sizeof jv_values_schema, &st)
      : 0;
  if (s) {
    jacl_services[slot] = s;
    jacl_service_woken[slot] = !jaclrt_is_nil(note);
    jacl_service_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
  }
  vat_give();
  if (s) return jacl_cap_new(JACL_CAP_SERVICE, slot, nb, len);
  if (why) {
    static char msg[64];
    uint32_t n = 0;
    for (const char *p = "service: "; *p; p++) msg[n++] = *p;
    for (const char *p = why; *p && n < sizeof msg - 1; p++) msg[n++] = *p;
    msg[n] = 0;
    return chan_err(msg);
  }
  if (slot < 0) return chan_err("service: too many open");
  return chan_err(st == UNIR_ENOCAP ? "service: none granted by that name"
                                    : "service: the service did not connect");
}

/* [service NAME]: a session with the service granted as NAME, a cap handle; or an error. */
JaclVal jacl_service(JaclVal name) { return service_open(name, JACL_NIL); }

/* [service NAME N]: as [service NAME], for a service whose events signal the notification the vat
 * was endowed with as N (a shell's pane signals `n`, its vat's, in unir's session). A vat has one
 * notification: an N other than the first one opened is an error. */
JaclVal jacl_service_n(JaclVal name, JaclVal note) {
  if (jaclrt_is_nil(note)) return chan_err("service: the notification's name is not a string");
  return service_open(name, note);
}

/* The result `r` of a service call or event: its value, nil for none, or an error. */
static JaclVal service_result(unir_service *s, int64_t r, const char *what) {
  if (r == 0) return JACL_NIL;
  if (r < 0) {
    static char msg[96];
    const char *why = r == UNIR_EMISMATCH ? ": the value does not fit the service's type"
                    : r == UNIR_EENDED ? ": the service is gone"
                    : ": the service failed";
    uint32_t n = 0;
    for (const char *p = what; *p && n < 40; p++) msg[n++] = *p;
    for (const char *p = why; *p && n < sizeof msg - 1; p++) msg[n++] = *p;
    msg[n] = 0;
    return chan_err(msg);
  }
  int32_t cap = (int32_t)r;
  JACL_KEEP(keep, 1);
  keep[0] = fb_alloc_nd(1, 1, &cap);
  uint8_t *b = (uint8_t *)fb_data(keep[0]);
  if (unir_service_result(s, b, (uint64_t)r) != r)
    JACL_KEEP_RETURN(keep, chan_err("service: the result was lost"));
  JACL_KEEP_RETURN(keep, jv_decode(b, (uint64_t)r));
}

/* [service-call S REQ]: REQ as the service's request; its reply. Also dispatches JACL mock
 * closures directly (`with-ctx {store [\ req -> ...]} { service-call $$store ... }`, #370). */
JaclVal jacl_service_call(JaclVal svc, JaclVal req) {
  if (jaclrt_type_index(svc) == 0x08) return jacl_closure_invoke(svc, 1, &req);
  unir_service *s = service_of(svc);
  if (!s) return chan_err("service-call: not an open service");
  uint8_t buf[JACL_SERVICE_SLOT];
  JaclVal err = JACL_NIL;
  uint64_t n = jv_encode_into_service(req, buf, sizeof buf, &err);
  if (!n) return err;
  unir_vat *vat = vat_take();
  int64_t r = unir_service_call(vat, s, buf, n);
  vat_give();
  return service_result(s, r, "service-call");
}

/* The service's next event, waiting as jacl_service_event says: `left` ns (-1: as long as it
 * takes), ended early by a task's write or end since `start` if `stirred`. */
static JaclVal service_event_wait(unir_service *s, int woken, long left, int stirred, int32_t start) {
  JaclWaitBudget bud = vat_budget_begin(left);
  for (long idle = 50000;; idle = idle < 1000000 ? idle * 2 : 1000000) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    if (stirred && __vm_atomic_load32(&jacl_unir_stirs) != start) return JACL_NIL;   /* a task wrote or ended */
    long rem = vat_budget_rem(&bud);
    unir_vat *vat = vat_take();
    int64_t r = unir_service_event(vat, s, 0);
    int64_t armed = r == 0 && rem && woken ? unir_service_arm(vat, s) : 0;
    vat_give();
    if (r != 0 || !rem) return service_result(s, r, "service-event");
    /* Armed, or polling: sleep on the scheduler until an event, stir, cancel, or deadline.
     * With a host clock granted, bounded waits run as one wait with zero 1 s slicing (#270). */
    if (armed > 0 || !woken) {
      long ns = !woken ? (rem > 0 && rem < idle ? rem : idle)
              : rem < 0 ? -1
              : (!bud.has_clock && rem > JACL_UNIR_SLICE_NS) ? JACL_UNIR_SLICE_NS : rem;
      int w = vat_await(seen, ns);
      vat_budget_after(&bud, w, ns);
    }
    if (armed > 0) {
      vat = vat_take();
      (void)unir_service_disarm(vat, s);
      vat_give();
    }
    jacl_ctl_point();   /* a waiting job can be cancelled or suspended */
    if (!vat_budget_rem(&bud)) return JACL_NIL;
  }
}

/* [service-event S WAIT]: the service's next event as [map name value], or nil if none came: at
 * once if WAIT is false or nil; when one comes if WAIT is true; and if WAIT is a number of
 * seconds, within that long, or sooner once one of this program's tasks has written to a
 * transcript or ended (vat_stir) since the last `service-event` on S returned, so a shell waiting
 * for its pane notices its jobs (#219) and misses none that ended while it looked at the others
 * (jacl_impl#270). A negative number has no bound: when one comes, or a task writes or ends.
 * Waiting for a service opened with the vat's notification, it arms the service, whose next event
 * signals the notification, and parks until the notification's waiter, a task's write or end, or a
 * request to stop the task moves jacl_unir_events; only a task's write or end moves
 * jacl_unir_stirs. Any other service it polls, giving the vat back between polls, from 50
 * microseconds apart to a millisecond. */
JaclVal jacl_service_event(JaclVal svc, JaclVal wait) {
  unir_service *s = service_of(svc);
  if (!s) return chan_err("service-event: not an open service");
  /* How long it may wait: not at all (0), as long as it takes (-1), or WAIT seconds; and whether
   * a task's write or end ends the wait (`stirred`), as it does a number's. */
  long left = jaclrt_is_bool(wait) && jaclrt_as_bool(wait) ? -1 : 0;
  int stirred = 0;
  if (!jaclrt_is_nil(wait) && !jaclrt_is_bool(wait)) {
    double secs = jacl_secs(wait);
    if ((!jacl_is_num(wait) && !jacl_is_f64(wait)) || secs != secs)
      return chan_err("service-event: WAIT is not a boolean or a number of seconds");
    left = secs < 0 ? -1 : secs < 1e9 ? (long)(secs * 1e9) : (long)1e18;
    stirred = 1;
  }
  int32_t i = jacl_cap_slot(svc, JACL_CAP_SERVICE);
  JaclVal v = service_event_wait(s, jacl_service_woken[i], left, stirred, jacl_service_stirs[i]);
  /* What the program sees next starts here: it looks at its tasks after this returns. */
  jacl_service_stirs[i] = __vm_atomic_load32(&jacl_unir_stirs);
  return v;
}

/* [service-send S [map NAME V]]: V as a message of the entry named NAME; nil, or an error.
 * Also dispatches JACL mock closures directly (#370). */
JaclVal jacl_service_send(JaclVal svc, JaclVal msg) {
  if (jaclrt_type_index(svc) == 0x08) return jacl_closure_invoke(svc, 1, &msg);
  unir_service *s = service_of(svc);
  if (!s) return chan_err("service-send: not an open service");
  uint8_t buf[JACL_SERVICE_SLOT];
  JaclVal err = JACL_NIL;
  uint64_t n = jv_encode_into_service(msg, buf, sizeof buf, &err);
  if (!n) return err;
  unir_vat *vat = vat_take();
  int64_t r = unir_service_send(vat, s, buf, n);
  vat_give();
  return service_result(s, r, "service-send");
}

/* At exit: close the sessions still open, so each service drops this client. */
static void jacl_services_close(void) {
  for (uint32_t i = 0; i < JACL_SERVICES; i++) {
    if (!jacl_services[i]) continue;
    unir_vat *vat = vat_take();
    unir_service_close(vat, jacl_services[i]);
    vat_give();
    jacl_services[i] = 0;
    jacl_service_woken[i] = 0;
  }
}

/* ---- multiplexed streams (unir-stream::MuxCore, theSherwood/jacl_impl#308) ----
 *
 * A multiplexed session carries independent logical substreams over one bidirectional Unir ring
 * pair (`NAME.requests`, `NAME.replies`, and optional `NAME.post`), supporting full-duplex RPC
 * and server-initiated callbacks or event streams on a single connection. Multiple fibers in the
 * same vat may wait concurrently on different substreams of one mux: whenever `unir_mux_pump`
 * moves frames it advances `jacl_unir_events`, waking sibling fibers whose substream received
 * data while another fiber pumped the ring. When opened with the vat's notification (`[mux NAME
 * N]`), waits arm `unir_mux_arm` and park cooperatively on the notification without polling. */

#define JACL_MUXES 32u
#define JACL_MUX_INIT_BUF 4096
#define JACL_MUX_MAX_BUF (1 << 20)

static unir_mux *jacl_muxes[JACL_MUXES];
static uint8_t jacl_mux_woken[JACL_MUXES];
static uint8_t jacl_mux_raw[JACL_MUXES];
static int32_t jacl_mux_stirs[JACL_MUXES];

static int32_t mux_slot_of(JaclVal mv) {
  int32_t i = jacl_cap_slot(mv, JACL_CAP_MUX);
  return i >= 0 && (uint32_t)i < JACL_MUXES && jacl_muxes[i] ? i : -1;
}

static JaclVal mux_err(const char *what, const char *why) {
  static char msg[128];
  uint32_t n = 0;
  for (const char *p = what; *p && n < 40; p++) msg[n++] = *p;
  for (const char *p = ": "; *p && n < sizeof msg - 1; p++) msg[n++] = *p;
  for (const char *p = why; *p && n < sizeof msg - 1; p++) msg[n++] = *p;
  msg[n] = 0;
  return chan_err(msg);
}

static JaclVal mux_code_err(const char *what, int64_t code) {
  const char *why = code == UNIR_ENOCAP ? "none granted by that name"
                  : code == UNIR_EENDED ? "the mux ended"
                  : code == UNIR_EGEOMETRY ? "invalid ring geometry"
                  : code == UNIR_EINVALID ? "invalid mux argument"
                  : code == UNIR_ETOO_LARGE ? "the mux message is too large"
                  : code == UNIR_ETOO_SMALL ? "the mux buffer is too small"
                  : code == UNIR_EMALFORMED ? "malformed mux frame"
                  : "the mux failed";
  return mux_err(what, why);
}

static int mux_str_eq(JaclVal v, const char *lit) {
  if (!jaclrt_is_string(v)) return 0;
  uint32_t n = 0;
  while (lit[n]) n++;
  if (jacl_str_len(v) != n) return 0;
  char b[32];
  if (n >= sizeof b) return 0;
  jacl_str_bytes(v, b, sizeof b);
  for (uint32_t i = 0; i < n; i++)
    if (b[i] != lit[i]) return 0;
  return 1;
}

static int mux_cap_val(JaclVal v, int64_t *out) {
  if (jacl_int_val_checked(v, out)) return 1;
  if (jaclrt_type_index(v) == 0x07) {
    JaclVal is_cap = jacl_map_get(v, jacl_str_new("__cap", 5));
    if (jaclrt_is_bool(is_cap) && jaclrt_as_bool(is_cap)) {
      JaclVal hv = jacl_map_get(v, jacl_str_new("handle", 6));
      return jacl_int_val_checked(hv, out);
    }
  }
  return 0;
}

static int64_t mux_endowed_suffix(unir_vat *vat, const char *base, uint32_t base_len,
                                  const char *suf, uint32_t suf_len) {
  char buf[160];
  if (base_len + suf_len >= sizeof buf) return UNIR_EINVALID;
  for (uint32_t i = 0; i < base_len; i++) buf[i] = base[i];
  for (uint32_t i = 0; i < suf_len; i++) buf[base_len + i] = suf[i];
  return unir_endowed(vat, buf, base_len + suf_len);
}

static int mux_parse_wait(JaclVal wait, const char *what, long *left, int *stirred, JaclVal *err) {
  *left = jaclrt_is_bool(wait) && jaclrt_as_bool(wait) ? -1 : 0;
  *stirred = 0;
  if (!jaclrt_is_nil(wait) && !jaclrt_is_bool(wait)) {
    double secs = jacl_secs(wait);
    if ((!jacl_is_num(wait) && !jacl_is_f64(wait)) || secs != secs) {
      *err = mux_err(what, "WAIT is not a boolean or a number of seconds");
      return 0;
    }
    *left = secs < 0 ? -1 : secs < 1e9 ? (long)(secs * 1e9) : (long)1e18;
    *stirred = 1;
  }
  return 1;
}

static int mux_parse_profile(JaclVal p, uint32_t *out) {
  if (jaclrt_is_nil(p) || mux_str_eq(p, "ordered")) { *out = UNIR_PROFILE_ORDERED; return 1; }
  if (mux_str_eq(p, "latest-wins")) { *out = UNIR_PROFILE_LATEST_WINS; return 1; }
  if (mux_str_eq(p, "coordinated")) { *out = UNIR_PROFILE_COORDINATED; return 1; }
  if (mux_str_eq(p, "datagram")) { *out = UNIR_PROFILE_DATAGRAM; return 1; }
  int64_t n = -1;
  if (jacl_int_val_checked(p, &n) && n >= 0 && n <= 3) { *out = (uint32_t)n; return 1; }
  return 0;
}

static JaclVal mux_profile_str(uint32_t p) {
  switch (p) {
    case UNIR_PROFILE_ORDERED: return jacl_str_new("ordered", 7);
    case UNIR_PROFILE_LATEST_WINS: return jacl_str_new("latest-wins", 11);
    case UNIR_PROFILE_COORDINATED: return jacl_str_new("coordinated", 11);
    case UNIR_PROFILE_DATAGRAM: return jacl_str_new("datagram", 8);
    default: return jacl_str_new("unknown", 7);
  }
}

/* [mux NAME], [mux NAME N], [mux NAME N OPTS]: opens a multiplexed session over NAME.requests,
 * NAME.replies, and optional NAME.post (or explicit cap handles in OPTS). OPTS may specify
 * `role` ("initiator" | "responder"), `frames`, `slot`, `raw` (bool), and `tx`/`rx`/`post`. */
static JaclVal mux_open_impl(JaclVal name, JaclVal note, JaclVal opts) {
  char nb[128], nn[64];
  uint32_t len = 0, nlen = 0;
  if (!jaclrt_is_nil(name)) {
    if (!jaclrt_is_string(name)) return mux_err("mux", "the name is not a string");
    len = jacl_str_len(name);
    if (len >= sizeof nb) return mux_err("mux", "the name is too long");
    jacl_str_bytes(name, nb, sizeof nb);
  }
  if (!jaclrt_is_nil(note)) {
    if (!jaclrt_is_string(note)) return mux_err("mux", "the notification's name is not a string");
    nlen = jacl_str_len(note);
    if (nlen >= sizeof nn) return mux_err("mux", "the notification's name is too long");
    jacl_str_bytes(note, nn, sizeof nn);
  }
  uint32_t role = UNIR_MUX_INITIATOR;
  uint32_t frames = JACL_SERVICE_FRAMES;
  uint32_t slot_sz = JACL_SERVICE_SLOT;
  uint8_t raw = 0;
  int has_tx = 0, has_rx = 0, has_post = 0;
  int64_t opt_tx = -1, opt_rx = -1, opt_post = -1;
  if (!jaclrt_is_nil(opts)) {
    if (jaclrt_type_index(opts) != 0x07) return mux_err("mux", "OPTS is not a map");
    JACL_KEEP(ko, 1);
    ko[0] = opts;
    JaclVal rv = jacl_map_get(ko[0], jacl_str_new("role", 4));
    if (!jaclrt_is_nil(rv)) {
      if (mux_str_eq(rv, "initiator") || mux_str_eq(rv, "client")) role = UNIR_MUX_INITIATOR;
      else if (mux_str_eq(rv, "responder") || mux_str_eq(rv, "server")) role = UNIR_MUX_RESPONDER;
      else JACL_KEEP_RETURN(ko, mux_err("mux", "role must be \"initiator\" or \"responder\""));
    }
    JaclVal fv = jacl_map_get(ko[0], jacl_str_new("frames", 6));
    if (!jaclrt_is_nil(fv)) {
      int64_t x = 0;
      if (!jacl_int_val_checked(fv, &x) || x <= 0 || x > 0xFFFF)
        JACL_KEEP_RETURN(ko, mux_err("mux", "frames must be a positive integer"));
      frames = (uint32_t)x;
    }
    JaclVal sv = jacl_map_get(ko[0], jacl_str_new("slot", 4));
    if (!jaclrt_is_nil(sv)) {
      int64_t x = 0;
      if (!jacl_int_val_checked(sv, &x) || x <= 0 || x > (16 << 20))
        JACL_KEEP_RETURN(ko, mux_err("mux", "slot must be a positive integer"));
      slot_sz = (uint32_t)x;
    }
    JaclVal rawv = jacl_map_get(ko[0], jacl_str_new("raw", 3));
    if (!jaclrt_is_nil(rawv)) {
      if (!jaclrt_is_bool(rawv)) JACL_KEEP_RETURN(ko, mux_err("mux", "raw must be a boolean"));
      raw = jaclrt_as_bool(rawv) ? 1 : 0;
    }
    JaclVal txv = jacl_map_get(ko[0], jacl_str_new("tx", 2));
    if (!jaclrt_is_nil(txv)) {
      if (!mux_cap_val(txv, &opt_tx)) JACL_KEEP_RETURN(ko, mux_err("mux", "tx is not a capability"));
      has_tx = 1;
    }
    JaclVal rxv = jacl_map_get(ko[0], jacl_str_new("rx", 2));
    if (!jaclrt_is_nil(rxv)) {
      if (!mux_cap_val(rxv, &opt_rx)) JACL_KEEP_RETURN(ko, mux_err("mux", "rx is not a capability"));
      has_rx = 1;
    }
    JaclVal pv = jacl_map_get(ko[0], jacl_str_new("post", 4));
    if (!jaclrt_is_nil(pv)) {
      if (!mux_cap_val(pv, &opt_post)) JACL_KEEP_RETURN(ko, mux_err("mux", "post is not a capability"));
      has_post = 1;
    }
    JACL_KEEP_END(ko);
  }
  int64_t st = UNIR_EINVALID;
  int32_t slot = -1;
  unir_vat *vat = vat_take();
  for (uint32_t i = 0; i < JACL_MUXES && slot < 0; i++)
    if (!jacl_muxes[i]) slot = (int32_t)i;
  const char *why = !jaclrt_is_nil(note) ? vat_note_open(vat, nn, nlen) : 0;
  unir_mux *m = 0;
  if (!why && vat && slot >= 0) {
    int64_t tx_cap = has_tx ? opt_tx : -1;
    int64_t rx_cap = has_rx ? opt_rx : -1;
    int64_t post_cap = has_post ? opt_post : -1;
    if (!has_tx || !has_rx) {
      if (len == 0) {
        st = UNIR_ENOCAP;
      } else {
        int64_t req_cap = mux_endowed_suffix(vat, nb, len, ".requests", 9);
        int64_t rep_cap = mux_endowed_suffix(vat, nb, len, ".replies", 8);
        if (!has_tx) tx_cap = role == UNIR_MUX_INITIATOR ? req_cap : rep_cap;
        if (!has_rx) rx_cap = role == UNIR_MUX_INITIATOR ? rep_cap : req_cap;
        if (!has_post) post_cap = mux_endowed_suffix(vat, nb, len, ".post", 5);
        if (tx_cap < 0 || rx_cap < 0) st = UNIR_ENOCAP;
      }
    }
    if (tx_cap >= 0 && rx_cap >= 0)
      m = unir_mux_open(vat, role, tx_cap, frames, slot_sz, rx_cap, frames, slot_sz, post_cap, &st);
  }
  if (m) {
    jacl_muxes[slot] = m;
    jacl_mux_woken[slot] = !jaclrt_is_nil(note);
    jacl_mux_raw[slot] = raw;
    jacl_mux_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
  }
  vat_give();
  if (m) return jacl_cap_new(JACL_CAP_MUX, slot, nb, len);
  if (why) return mux_err("mux", why);
  if (slot < 0) return mux_err("mux", "too many open");
  return mux_code_err("mux", st);
}

JaclVal jacl_mux(JaclVal name) { return mux_open_impl(name, JACL_NIL, JACL_NIL); }
JaclVal jacl_mux_n(JaclVal name, JaclVal note) {
  if (jaclrt_is_nil(note)) return mux_err("mux", "the notification's name is not a string");
  return mux_open_impl(name, note, JACL_NIL);
}
JaclVal jacl_mux_opts(JaclVal name, JaclVal note, JaclVal opts) {
  return mux_open_impl(name, note, opts);
}

JaclVal jacl_mux_stream_p(JaclVal mv, JaclVal pv) {
  int32_t slot = mux_slot_of(mv);
  if (slot < 0) return mux_err("mux-stream", "not an open mux");
  uint32_t profile = UNIR_PROFILE_ORDERED;
  if (!mux_parse_profile(pv, &profile))
    return mux_err("mux-stream", "profile must be ordered, latest-wins, coordinated, or datagram");
  unir_vat *vat = vat_take();
  unir_mux *m = jacl_muxes[slot];
  int64_t sid = m ? unir_mux_open_stream(m, profile, 0) : UNIR_EENDED;
  vat_give();
  if (sid <= 0) return mux_code_err("mux-stream", sid < 0 ? sid : UNIR_EINVALID);
  return jacl_int_result(sid);
}

JaclVal jacl_mux_stream(JaclVal mv) { return jacl_mux_stream_p(mv, JACL_NIL); }

JaclVal jacl_mux_accept(JaclVal mv, JaclVal wait) {
  int32_t slot = mux_slot_of(mv);
  if (slot < 0) return mux_err("mux-accept", "not an open mux");
  long left = 0;
  int stirred = 0;
  JaclVal werr = JACL_NIL;
  if (!mux_parse_wait(wait, "mux-accept", &left, &stirred, &werr)) return werr;
  int woken = jacl_mux_woken[slot];
  int32_t start = jacl_mux_stirs[slot];
  int64_t sid = 0;
  uint32_t profile = 0;
  int64_t fail = 0;
  JaclWaitBudget bud = vat_budget_begin(left);
  for (long idle = 50000;; idle = idle < 1000000 ? idle * 2 : 1000000) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    if (stirred && __vm_atomic_load32(&jacl_unir_stirs) != start) break;
    long rem = vat_budget_rem(&bud);
    unir_vat *vat = vat_take();
    unir_mux *m = jacl_muxes[slot];
    int64_t pumped = m ? unir_mux_pump(vat, m) : UNIR_EENDED;
    sid = (m && (pumped >= 0 || pumped == UNIR_EENDED)) ? unir_mux_accept_stream(m, &profile) : 0;
    int64_t armed = (m && pumped >= 0 && sid == 0 && rem && woken) ? unir_mux_arm(vat, m) : 0;
    vat_give();
    if (pumped > 0) vat_events();
    if (sid != 0) break;
    if (!rem) {
      if (pumped < 0 && pumped != UNIR_EENDED) fail = pumped;
      break;
    }
    if (pumped < 0) { fail = pumped; break; }
    if (armed > 0 || !woken) {
      long ns = !woken ? (rem > 0 && rem < idle ? rem : idle)
              : rem < 0 ? -1
              : (!bud.has_clock && rem > JACL_UNIR_SLICE_NS) ? JACL_UNIR_SLICE_NS : rem;
      int w = vat_await(seen, ns);
      vat_budget_after(&bud, w, ns);
    }
    if (armed > 0) {
      vat = vat_take();
      if (jacl_muxes[slot]) (void)unir_mux_disarm(vat, jacl_muxes[slot]);
      vat_give();
    }
    jacl_ctl_point();
    if (!vat_budget_rem(&bud)) break;
  }
  jacl_mux_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
  if (fail < 0) return mux_code_err("mux-accept", fail);
  if (sid < 0) return mux_code_err("mux-accept", sid);
  if (sid == 0) return JACL_NIL;
  JACL_KEEP(keep, 3);
  keep[0] = jacl_map_empty();
  keep[1] = jacl_str_new("stream", 6);
  keep[2] = jacl_int_result(sid);
  keep[0] = jacl_map_set(keep[0], keep[1], keep[2]);
  keep[1] = jacl_str_new("profile", 7);
  keep[2] = mux_profile_str(profile);
  keep[0] = jacl_map_set(keep[0], keep[1], keep[2]);
  JACL_KEEP_RETURN(keep, keep[0]);
}

JaclVal jacl_mux_send_entry(JaclVal mv, JaclVal sidv, JaclVal entryv, JaclVal val) {
  int32_t slot = mux_slot_of(mv);
  if (slot < 0) return mux_err("mux-send", "not an open mux");
  int64_t sid = 0, entry = 0;
  if (!jacl_int_val_checked(sidv, &sid) || sid <= 0 || sid > 0xFFFFFFFFll)
    return mux_err("mux-send", "stream id must be a positive integer");
  if (!jacl_int_val_checked(entryv, &entry) || entry < 0 || entry > 0xFFFFll)
    return mux_err("mux-send", "entry must be a u16 integer");
  uint8_t raw = jacl_mux_raw[slot];
  JACL_KEEP(keep, 2);
  keep[0] = val;
  keep[1] = JACL_NIL;
  const uint8_t *data = 0;
  uint64_t len = 0;
  if (raw) {
    if (jaclrt_is_string(keep[0])) {
      uint32_t slen = jacl_str_len(keep[0]);
      int32_t cap = (int32_t)(slen + 1);
      keep[1] = fb_alloc_nd(1, 1, &cap);
      jacl_str_bytes(keep[0], (char *)fb_data(keep[1]), slen + 1);
      data = (const uint8_t *)fb_data(keep[1]);
      len = slen;
    } else if (jaclrt_type_index(keep[0]) == 0x1E && fb_ndims(keep[0]) == 1) {
      data = (const uint8_t *)fb_data(keep[0]);
      len = (uint64_t)fb_outer(keep[0]) * (uint64_t)fb_esize(fb_code(keep[0]));
    } else {
      JACL_KEEP_RETURN(keep, mux_err("mux-send", "raw payload must be a string or byte buffer"));
    }
  } else {
    JaclVal err = JACL_NIL;
    uint64_t n = jv_size(keep[0], &err);
    if (!n) JACL_KEEP_RETURN(keep, err);
    if (n > (uint64_t)JACL_MUX_MAX_BUF)
      JACL_KEEP_RETURN(keep, mux_err("mux-send", "value exceeds maximum mux frame size"));
    int32_t cap = (int32_t)n;
    keep[1] = fb_alloc_nd(1, 1, &cap);
    uint8_t *b = (uint8_t *)fb_data(keep[1]);
    memset(b, 0, (size_t)n);
    jv_write(keep[0], b);
    data = b;
    len = n;
  }
  unir_vat *vat = vat_take();
  unir_mux *m = jacl_muxes[slot];
  int64_t r = m ? unir_mux_send(m, (uint32_t)sid, (uint32_t)entry, data, len) : UNIR_EENDED;
  int64_t pumped = (r == 0 && m) ? unir_mux_pump(vat, m) : 0;
  vat_give();
  if (pumped > 0) vat_events();
  JACL_KEEP_END(keep);
  if (r < 0) return mux_code_err("mux-send", r);
  if (pumped < 0) return mux_code_err("mux-send", pumped);
  return JACL_NIL;
}

JaclVal jacl_mux_send(JaclVal mv, JaclVal sidv, JaclVal val) {
  return jacl_mux_send_entry(mv, sidv, jaclrt_i32(0), val);
}

JaclVal jacl_mux_recv(JaclVal mv, JaclVal sidv, JaclVal wait) {
  int32_t slot = mux_slot_of(mv);
  if (slot < 0) return mux_err("mux-recv", "not an open mux");
  int64_t sid = 0;
  if (!jaclrt_is_nil(sidv)) {
    if (!jacl_int_val_checked(sidv, &sid) || sid < 0 || sid > 0xFFFFFFFFll)
      return mux_err("mux-recv", "stream id must be a non-negative integer or nil");
  }
  long left = 0;
  int stirred = 0;
  JaclVal werr = JACL_NIL;
  if (!mux_parse_wait(wait, "mux-recv", &left, &stirred, &werr)) return werr;
  int woken = jacl_mux_woken[slot];
  uint8_t raw = jacl_mux_raw[slot];
  int32_t start = jacl_mux_stirs[slot];
  int32_t cap = JACL_MUX_INIT_BUF;
  JACL_KEEP(keep, 4);
  keep[0] = fb_alloc_nd(1, 1, &cap);
  keep[1] = JACL_NIL;
  keep[2] = JACL_NIL;
  keep[3] = JACL_NIL;
  unir_mux_msg msg;
  memset(&msg, 0, sizeof msg);
  int64_t got = 0;
  int64_t fail = 0;
  JaclWaitBudget bud = vat_budget_begin(left);
  for (long idle = 50000;; idle = idle < 1000000 ? idle * 2 : 1000000) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    if (stirred && __vm_atomic_load32(&jacl_unir_stirs) != start) break;
    long rem = vat_budget_rem(&bud);
    uint8_t *buf = (uint8_t *)fb_data(keep[0]);
    unir_vat *vat = vat_take();
    unir_mux *m = jacl_muxes[slot];
    int64_t pumped = m ? unir_mux_pump(vat, m) : UNIR_EENDED;
    got = (m && (pumped >= 0 || pumped == UNIR_EENDED))
        ? unir_mux_recv(m, (uint32_t)sid, &msg, buf, (uint64_t)cap)
        : 0;
    int64_t armed = (m && pumped >= 0 && got == 0 && rem && woken) ? unir_mux_arm(vat, m) : 0;
    vat_give();
    if (pumped > 0) vat_events();
    if (got == UNIR_ETOO_SMALL) {
      if (cap >= JACL_MUX_MAX_BUF) { fail = UNIR_ETOO_SMALL; break; }
      cap = cap <= JACL_MUX_MAX_BUF / 2 ? cap * 2 : JACL_MUX_MAX_BUF;
      keep[0] = fb_alloc_nd(1, 1, &cap);
      continue;
    }
    if (got != 0) break;
    if (pumped < 0) { fail = pumped; break; }
    if (!rem) break;
    if (armed > 0 || !woken) {
      long ns = !woken ? (rem > 0 && rem < idle ? rem : idle)
              : rem < 0 ? -1
              : (!bud.has_clock && rem > JACL_UNIR_SLICE_NS) ? JACL_UNIR_SLICE_NS : rem;
      int w = vat_await(seen, ns);
      vat_budget_after(&bud, w, ns);
    }
    if (armed > 0) {
      vat = vat_take();
      if (jacl_muxes[slot]) (void)unir_mux_disarm(vat, jacl_muxes[slot]);
      vat_give();
    }
    jacl_ctl_point();
    if (!vat_budget_rem(&bud)) break;
  }
  jacl_mux_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
  if (fail < 0) JACL_KEEP_RETURN(keep, mux_code_err("mux-recv", fail));
  if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("mux-recv", got));
  if (got == 0) JACL_KEEP_RETURN(keep, JACL_NIL);

  keep[1] = jacl_map_empty();
  keep[2] = jacl_str_new("stream", 6);
  keep[3] = jacl_int_result((int64_t)msg.stream_id);
  keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);

  switch (msg.kind) {
    case UNIR_MUX_DATA: {
      if (raw) {
        int32_t n = (int32_t)msg.len;
        keep[3] = fb_alloc_nd(1, 1, &n);
        if (n > 0) memcpy(fb_data(keep[3]), fb_data(keep[0]), (size_t)n);
      } else {
        keep[3] = jv_decode((const uint8_t *)fb_data(keep[0]), msg.len);
        if (jaclrt_is_error(keep[3])) JACL_KEEP_RETURN(keep, keep[3]);
      }
      keep[2] = jacl_str_new("value", 5);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      keep[2] = jacl_str_new("entry", 5);
      keep[3] = jacl_int_result((int64_t)msg.entry);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      keep[2] = jacl_str_new("kind", 4);
      keep[3] = jacl_str_new("data", 4);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      break;
    }
    case UNIR_MUX_FIN:
      keep[2] = jacl_str_new("kind", 4);
      keep[3] = jacl_str_new("fin", 3);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      break;
    case UNIR_MUX_FRONTIER:
      keep[2] = jacl_str_new("kind", 4);
      keep[3] = jacl_str_new("frontier", 8);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      keep[2] = jacl_str_new("epoch", 5);
      keep[3] = jacl_int_result((int64_t)msg.epoch);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      keep[2] = jacl_str_new("seq", 3);
      keep[3] = jacl_int_result((int64_t)msg.seq);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      break;
    case UNIR_MUX_RESET:
      keep[2] = jacl_str_new("kind", 4);
      keep[3] = jacl_str_new("reset", 5);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      keep[2] = jacl_str_new("cause", 5);
      keep[3] = jacl_int_result((int64_t)msg.cause);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      break;
    case UNIR_MUX_MARK:
      keep[2] = jacl_str_new("kind", 4);
      keep[3] = jacl_str_new("mark", 4);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      keep[2] = jacl_str_new("predicate", 9);
      keep[3] = jacl_int_result((int64_t)msg.cause);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      keep[2] = jacl_str_new("mark", 4);
      keep[3] = jacl_int_result((int64_t)msg.seq);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      break;
    default:
      keep[2] = jacl_str_new("kind", 4);
      keep[3] = jacl_str_new("unknown", 7);
      keep[1] = jacl_map_set(keep[1], keep[2], keep[3]);
      break;
  }
  JACL_KEEP_RETURN(keep, keep[1]);
}

JaclVal jacl_mux_finish(JaclVal mv, JaclVal sidv) {
  int32_t slot = mux_slot_of(mv);
  if (slot < 0) return mux_err("mux-finish", "not an open mux");
  int64_t sid = 0;
  if (!jacl_int_val_checked(sidv, &sid) || sid <= 0 || sid > 0xFFFFFFFFll)
    return mux_err("mux-finish", "stream id must be a positive integer");
  unir_vat *vat = vat_take();
  unir_mux *m = jacl_muxes[slot];
  int64_t r = m ? unir_mux_finish(m, (uint32_t)sid) : UNIR_EENDED;
  int64_t pumped = (r == 0 && m) ? unir_mux_pump(vat, m) : 0;
  vat_give();
  if (pumped > 0) vat_events();
  if (r < 0) return mux_code_err("mux-finish", r);
  if (pumped < 0) return mux_code_err("mux-finish", pumped);
  return JACL_NIL;
}

JaclVal jacl_mux_reset_c(JaclVal mv, JaclVal sidv, JaclVal causev) {
  int32_t slot = mux_slot_of(mv);
  if (slot < 0) return mux_err("mux-reset", "not an open mux");
  int64_t sid = 0, cause = 0;
  if (!jacl_int_val_checked(sidv, &sid) || sid <= 0 || sid > 0xFFFFFFFFll)
    return mux_err("mux-reset", "stream id must be a positive integer");
  if (!jacl_int_val_checked(causev, &cause) || cause < 0 || cause > 0xFFFFFFFFll)
    return mux_err("mux-reset", "cause must be a non-negative integer");
  unir_vat *vat = vat_take();
  unir_mux *m = jacl_muxes[slot];
  int64_t r = m ? unir_mux_reset(m, (uint32_t)sid, (uint32_t)cause) : UNIR_EENDED;
  int64_t pumped = (r == 0 && m) ? unir_mux_pump(vat, m) : 0;
  vat_give();
  if (pumped > 0) vat_events();
  if (r < 0) return mux_code_err("mux-reset", r);
  if (pumped < 0) return mux_code_err("mux-reset", pumped);
  return JACL_NIL;
}

JaclVal jacl_mux_reset(JaclVal mv, JaclVal sidv) {
  return jacl_mux_reset_c(mv, sidv, jaclrt_i32(0));
}

JaclVal jacl_mux_close(JaclVal mv) {
  int32_t slot = mux_slot_of(mv);
  if (slot < 0) return mux_err("mux-close", "not an open mux");
  unir_vat *vat = vat_take();
  unir_mux *m = jacl_muxes[slot];
  jacl_muxes[slot] = 0;
  jacl_mux_woken[slot] = 0;
  jacl_mux_raw[slot] = 0;
  if (m) unir_mux_free(vat, m);
  vat_give();
  vat_events();
  return JACL_NIL;
}

static void jacl_muxes_close(void) {
  for (uint32_t i = 0; i < JACL_MUXES; i++) {
    if (!jacl_muxes[i]) continue;
    unir_vat *vat = vat_take();
    unir_mux *m = jacl_muxes[i];
    jacl_muxes[i] = 0;
    jacl_mux_woken[i] = 0;
    jacl_mux_raw[i] = 0;
    if (m) unir_mux_free(vat, m);
    vat_give();
  }
}

/* ============================================================================
 * Stream-FS store protocol (unir_stream_fs, unir#218, unir#768):
 *   [stream-fs NAME [NOTE [OPTS]]] -> handle
 *   [stream-fs-call S OP [ARG]]    -> result map / vec / buf / nil / error
 * ============================================================================ */

#define JACL_STREAM_FS_MAX 16u

static unir_stream_fs *jacl_stream_fss[JACL_STREAM_FS_MAX];
static uint8_t jacl_stream_fs_woken[JACL_STREAM_FS_MAX];
static uint32_t jacl_stream_fs_txn_sid[JACL_STREAM_FS_MAX];
static uint32_t jacl_stream_fs_read_sid[JACL_STREAM_FS_MAX];
static uint64_t jacl_stream_fs_next_id[JACL_STREAM_FS_MAX];

static int32_t sfs_slot_of(JaclVal sv) {
  int32_t i = jacl_cap_slot(sv, JACL_CAP_STREAM_FS);
  return i >= 0 && (uint32_t)i < JACL_STREAM_FS_MAX && jacl_stream_fss[i] ? i : -1;
}

static uint32_t sfs_u32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t sfs_u64_le(const uint8_t *p) {
  return (uint64_t)sfs_u32_le(p) | ((uint64_t)sfs_u32_le(p + 4) << 32);
}

static JaclVal sfs_err_code(const char *what, uint32_t code) {
  const char *why = code == 1 ? "not found"
                  : code == 2 ? "bad pin"
                  : code == 3 ? "out of range"
                  : code == 5 ? "cas mismatch"
                  : code == 7 ? "denied"
                  : code == 8 ? "stale basis"
                  : code == 9 ? "budget exceeded"
                  : code == 10 ? "not utf-8"
                  : code == 11 ? "invalid request"
                  : code == 12 ? "out of key order"
                  : code == 13 ? "malformed element"
                  : "store error";
  return mux_err(what, why);
}

static int sfs_extract_bytes(JaclVal v, JaclVal *tmp_slot, const uint8_t **out_p, uint64_t *out_n) {
  if (jaclrt_is_string(v)) {
    uint32_t slen = jacl_str_len(v);
    int32_t cap = (int32_t)(slen + 1);
    *tmp_slot = fb_alloc_nd(1, 1, &cap);
    jacl_str_bytes(v, (char *)fb_data(*tmp_slot), slen + 1);
    *out_p = (const uint8_t *)fb_data(*tmp_slot);
    *out_n = slen;
    return 1;
  }
  if (jaclrt_type_index(v) == 0x1E && fb_ndims(v) == 1) {
    *tmp_slot = v;
    *out_p = (const uint8_t *)fb_data(*tmp_slot);
    *out_n = (uint64_t)fb_outer(*tmp_slot) * (uint64_t)fb_esize(fb_code(*tmp_slot));
    return 1;
  }
  return 0;
}

static int sfs_parse_key_type(JaclVal v, uint8_t *out) {
  int64_t n = -1;
  if (jacl_int_val_checked(v, &n) && n >= 0 && n <= 11) { *out = (uint8_t)n; return 1; }
  if (mux_str_eq(v, "bool")) { *out = 0; return 1; }
  if (mux_str_eq(v, "u8")) { *out = 1; return 1; }
  if (mux_str_eq(v, "i8")) { *out = 2; return 1; }
  if (mux_str_eq(v, "u16")) { *out = 3; return 1; }
  if (mux_str_eq(v, "i16")) { *out = 4; return 1; }
  if (mux_str_eq(v, "u32")) { *out = 5; return 1; }
  if (mux_str_eq(v, "i32")) { *out = 6; return 1; }
  if (mux_str_eq(v, "u64")) { *out = 7; return 1; }
  if (mux_str_eq(v, "i64")) { *out = 8; return 1; }
  if (mux_str_eq(v, "f32")) { *out = 9; return 1; }
  if (mux_str_eq(v, "f64")) { *out = 10; return 1; }
  if (mux_str_eq(v, "bytes") || mux_str_eq(v, "text") || mux_str_eq(v, "utf8")) {
    *out = 11;
    return 1;
  }
  return 0;
}

static JaclVal sfs_ver_map(uint64_t src, uint64_t ctr, uint64_t ep, uint64_t sq) {
  JACL_KEEP(k, 3);
  k[0] = jacl_map_empty();
  k[1] = jacl_str_new("source", 6);
  k[2] = jacl_int_result((int64_t)src);
  k[0] = jacl_map_set(k[0], k[1], k[2]);
  k[1] = jacl_str_new("counter", 7);
  k[2] = jacl_int_result((int64_t)ctr);
  k[0] = jacl_map_set(k[0], k[1], k[2]);
  k[1] = jacl_str_new("epoch", 5);
  k[2] = jacl_int_result((int64_t)ep);
  k[0] = jacl_map_set(k[0], k[1], k[2]);
  k[1] = jacl_str_new("seq", 3);
  k[2] = jacl_int_result((int64_t)sq);
  k[0] = jacl_map_set(k[0], k[1], k[2]);
  JACL_KEEP_RETURN(k, k[0]);
}

static int sfs_extract_ver(JaclVal v, uint64_t *src, uint64_t *ctr) {
  if (jaclrt_type_index(v) != 0x07) return 0;
  JACL_KEEP(k, 1);
  k[0] = v;
  int64_t s = 0, c = 0;
  int ok = jacl_int_val_checked(jacl_map_get(k[0], jacl_str_new("source", 6)), &s) &&
           jacl_int_val_checked(jacl_map_get(k[0], jacl_str_new("counter", 7)), &c);
  JACL_KEEP_END(k);
  if (!ok) return 0;
  *src = (uint64_t)s;
  *ctr = (uint64_t)c;
  return 1;
}

static int64_t sfs_wait_read(int32_t slot, unir_read_reply *rep, JaclVal *buf_slot) {
  int woken = jacl_stream_fs_woken[slot];
  uint32_t rsid = jacl_stream_fs_read_sid[slot];
  int32_t cap = JACL_MUX_INIT_BUF;
  *buf_slot = fb_alloc_nd(1, 1, &cap);
  for (long idle = 50000;; idle = idle < 1000000 ? idle * 2 : 1000000) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    uint8_t *buf = (uint8_t *)fb_data(*buf_slot);
    unir_vat *vat = vat_take();
    unir_stream_fs *f = jacl_stream_fss[slot];
    int64_t pumped = f ? unir_stream_fs_pump(vat, f) : UNIR_EENDED;
    int64_t got = (f && (pumped >= 0 || pumped == UNIR_EENDED))
        ? unir_stream_fs_recv_read(f, rsid, rep, buf, (uint64_t)cap)
        : 0;
    int64_t armed = (f && pumped >= 0 && got == 0 && woken) ? unir_stream_fs_arm(vat, f) : 0;
    vat_give();
    if (pumped > 0) vat_events();
    if (got == UNIR_ETOO_SMALL) {
      if (cap >= JACL_MUX_MAX_BUF) return UNIR_ETOO_SMALL;
      cap = cap <= JACL_MUX_MAX_BUF / 2 ? cap * 2 : JACL_MUX_MAX_BUF;
      *buf_slot = fb_alloc_nd(1, 1, &cap);
      continue;
    }
    if (got != 0) return got;
    if (pumped < 0) return pumped;
    if (armed > 0 || !woken) (void)vat_await(seen, woken ? -1 : idle);
    if (armed > 0) {
      vat = vat_take();
      if (jacl_stream_fss[slot]) (void)unir_stream_fs_disarm(vat, jacl_stream_fss[slot]);
      vat_give();
    }
    jacl_ctl_point();
  }
}

static int64_t sfs_wait_txn(int32_t slot, unir_txn_reply *rep) {
  int woken = jacl_stream_fs_woken[slot];
  uint32_t tsid = jacl_stream_fs_txn_sid[slot];
  for (long idle = 50000;; idle = idle < 1000000 ? idle * 2 : 1000000) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    unir_vat *vat = vat_take();
    unir_stream_fs *f = jacl_stream_fss[slot];
    int64_t pumped = f ? unir_stream_fs_pump(vat, f) : UNIR_EENDED;
    int64_t got = (f && (pumped >= 0 || pumped == UNIR_EENDED))
        ? unir_stream_fs_recv_txn(f, tsid, rep)
        : 0;
    int64_t armed = (f && pumped >= 0 && got == 0 && woken) ? unir_stream_fs_arm(vat, f) : 0;
    vat_give();
    if (pumped > 0) vat_events();
    if (got != 0) return got;
    if (pumped < 0) return pumped;
    if (armed > 0 || !woken) (void)vat_await(seen, woken ? -1 : idle);
    if (armed > 0) {
      vat = vat_take();
      if (jacl_stream_fss[slot]) (void)unir_stream_fs_disarm(vat, jacl_stream_fss[slot]);
      vat_give();
    }
    jacl_ctl_point();
  }
}

static JaclVal sfs_open_impl(JaclVal name, JaclVal note, JaclVal opts) {
  if (!jaclrt_is_string(name)) return mux_err("stream-fs", "name is not a string");
  char nb[128], nn[64];
  uint32_t len = jacl_str_len(name), nlen = 0;
  if (len == 0 || len >= sizeof nb) return mux_err("stream-fs", "name length invalid");
  jacl_str_bytes(name, nb, sizeof nb);
  if (!jaclrt_is_nil(note)) {
    if (!jaclrt_is_string(note)) return mux_err("stream-fs", "notification name is not a string");
    nlen = jacl_str_len(note);
    if (nlen == 0 || nlen >= sizeof nn) return mux_err("stream-fs", "notification name too long");
    jacl_str_bytes(note, nn, sizeof nn);
  }
  uint32_t frames = 0, slot_sz = 0;
  if (!jaclrt_is_nil(opts)) {
    if (jaclrt_type_index(opts) != 0x07) return mux_err("stream-fs", "opts is not a map");
    JACL_KEEP(ko, 1);
    ko[0] = opts;
    int64_t x = 0;
    JaclVal fv = jacl_map_get(ko[0], jacl_str_new("frames", 6));
    if (!jaclrt_is_nil(fv)) {
      if (!jacl_int_val_checked(fv, &x) || x <= 0 || x > 65536)
        JACL_KEEP_RETURN(ko, mux_err("stream-fs", "frames must be a positive integer"));
      frames = (uint32_t)x;
    }
    JaclVal sv = jacl_map_get(ko[0], jacl_str_new("slot", 4));
    if (!jaclrt_is_nil(sv)) {
      if (!jacl_int_val_checked(sv, &x) || x <= 0 || x > (16 << 20))
        JACL_KEEP_RETURN(ko, mux_err("stream-fs", "slot must be a positive integer"));
      slot_sz = (uint32_t)x;
    }
    JACL_KEEP_END(ko);
  }
  int64_t st = UNIR_EINVALID;
  int32_t slot = -1;
  unir_vat *vat = vat_take();
  for (uint32_t i = 0; i < JACL_STREAM_FS_MAX && slot < 0; i++)
    if (!jacl_stream_fss[i]) slot = (int32_t)i;
  const char *why = !jaclrt_is_nil(note) ? vat_note_open(vat, nn, nlen) : 0;
  unir_stream_fs *f = 0;
  int64_t tsid = 0, rsid = 0;
  if (!why && vat && slot >= 0) {
    f = unir_stream_fs_open_named(vat, (const uint8_t *)nb, len, frames, slot_sz, &st);
    if (!f && frames == 0 && slot_sz == 0 && st == UNIR_EGEOMETRY) {
      f = unir_stream_fs_open_named(vat, (const uint8_t *)nb, len, 8, 4096, &st);
    }
    if (f) {
      tsid = unir_stream_fs_open_txn(f);
      rsid = unir_stream_fs_open_read(f);
      if (tsid <= 0 || rsid <= 0) {
        unir_stream_fs_free(vat, f);
        f = 0;
        st = UNIR_EINVALID;
      } else {
        (void)unir_stream_fs_pump(vat, f);
      }
    }
  }
  if (f) {
    jacl_stream_fss[slot] = f;
    jacl_stream_fs_woken[slot] = !jaclrt_is_nil(note);
    jacl_stream_fs_txn_sid[slot] = (uint32_t)tsid;
    jacl_stream_fs_read_sid[slot] = (uint32_t)rsid;
    jacl_stream_fs_next_id[slot] = 1;
  }
  vat_give();
  if (f) return jacl_cap_new(JACL_CAP_STREAM_FS, slot, nb, len);
  if (why) return mux_err("stream-fs", why);
  if (slot < 0) return mux_err("stream-fs", "too many open");
  return mux_code_err("stream-fs", st);
}

JaclVal jacl_stream_fs(JaclVal name) { return sfs_open_impl(name, JACL_NIL, JACL_NIL); }
JaclVal jacl_stream_fs_n(JaclVal name, JaclVal note) {
  if (jaclrt_is_nil(note)) return mux_err("stream-fs", "notification name is not a string");
  return sfs_open_impl(name, note, JACL_NIL);
}
JaclVal jacl_stream_fs_opts(JaclVal name, JaclVal note, JaclVal opts) {
  return sfs_open_impl(name, note, opts);
}

static JaclVal sfs_txn_reply_val(const char *what, const unir_txn_reply *rep) {
  if (rep->kind == UNIR_TXN_COMMITTED) {
    JACL_KEEP(k, 3);
    k[0] = sfs_ver_map(rep->version_source, rep->version_counter, rep->epoch, rep->seq);
    k[1] = jacl_str_new("durable", 7);
    k[2] = jaclrt_bool(rep->durable != 0);
    k[0] = jacl_map_set(k[0], k[1], k[2]);
    JACL_KEEP_RETURN(k, k[0]);
  }
  if (rep->kind == UNIR_TXN_CONFLICT) return mux_err(what, "conflict");
  if (rep->kind == UNIR_TXN_ERROR) return sfs_err_code(what, rep->err_code);
  return mux_err(what, "transaction failed");
}

JaclVal jacl_stream_fs_call_arg(JaclVal sv, JaclVal opv, JaclVal argv) {
  int32_t slot = sfs_slot_of(sv);
  if (slot < 0) return mux_err("stream-fs-call", "not an open stream-fs");
  if (!jaclrt_is_string(opv)) return mux_err("stream-fs-call", "op is not a string");

  if (mux_str_eq(opv, "close")) {
    unir_vat *vat = vat_take();
    unir_stream_fs *f = jacl_stream_fss[slot];
    jacl_stream_fss[slot] = 0;
    jacl_stream_fs_woken[slot] = 0;
    if (f) unir_stream_fs_free(vat, f);
    vat_give();
    vat_events();
    return JACL_NIL;
  }

  JACL_KEEP(keep, 6);
  keep[0] = opv;
  keep[1] = argv;
  keep[2] = JACL_NIL;
  keep[3] = JACL_NIL;
  keep[4] = JACL_NIL;
  keep[5] = JACL_NIL;

  uint32_t rsid = jacl_stream_fs_read_sid[slot];
  uint32_t tsid = jacl_stream_fs_txn_sid[slot];
  uint64_t id = jacl_stream_fs_next_id[slot]++;

  if (mux_str_eq(keep[0], "head")) {
    const uint8_t *rp = 0;
    uint64_t rn = 0;
    JaclVal refv = jaclrt_type_index(keep[1]) == 0x07
        ? jacl_map_get(keep[1], jacl_str_new("ref", 3))
        : keep[1];
    if (!sfs_extract_bytes(refv, &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("stream-fs-call", "head: ref must be a string"));
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_read_ref(jacl_stream_fss[slot], rsid, id, rp, rn)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("stream-fs-call", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("stream-fs-call", got));
    if (rep.kind == UNIR_READ_REF_HEAD)
      JACL_KEEP_RETURN(keep, sfs_ver_map(rep.version_source, rep.version_counter, rep.epoch, rep.seq));
    if (rep.kind == UNIR_READ_ERROR && rep.err_code == 1) JACL_KEEP_RETURN(keep, JACL_NIL);
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("head", rep.err_code));
    JACL_KEEP_RETURN(keep, mux_err("head", "unexpected reply"));
  }

  if (mux_str_eq(keep[0], "create")) {
    if (jaclrt_type_index(keep[1]) != 0x07)
      JACL_KEEP_RETURN(keep, mux_err("stream-fs-call", "create: arg must be a map"));
    const uint8_t *rp = 0;
    uint64_t rn = 0;
    if (!sfs_extract_bytes(jacl_map_get(keep[1], jacl_str_new("ref", 3)), &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("create", "ref must be a string"));
    JaclVal kv = jacl_map_get(keep[1], jacl_str_new("kind", 4));
    uint32_t kind = UNIR_CREATE_SEQ;
    if (mux_str_eq(kv, "bytes") || mux_str_eq(kv, "seq")) kind = UNIR_CREATE_SEQ;
    else if (mux_str_eq(kv, "map")) kind = UNIR_CREATE_MAP;
    else if (mux_str_eq(kv, "dir") || mux_str_eq(kv, "pinmap")) kind = UNIR_CREATE_PIN_MAP;
    else if (mux_str_eq(kv, "text")) kind = UNIR_CREATE_TEXT_DOC;
    else JACL_KEEP_RETURN(keep, mux_err("create", "kind must be bytes, text, dir, or map"));

    uint32_t width = 0, flags = 0, durable = 0;
    int64_t x = 0;
    JaclVal wv = jacl_map_get(keep[1], jacl_str_new("width", 5));
    if (!jaclrt_is_nil(wv)) {
      if (!jacl_int_val_checked(wv, &x) || x < 0 || x > 0xFFFFFFFFll)
        JACL_KEEP_RETURN(keep, mux_err("create", "width must be a u32"));
      width = (uint32_t)x;
    }
    JaclVal flv = jacl_map_get(keep[1], jacl_str_new("flags", 5));
    if (!jaclrt_is_nil(flv) && jacl_int_val_checked(flv, &x) && x >= 0) flags = (uint32_t)x;
    JaclVal dv = jacl_map_get(keep[1], jacl_str_new("durable", 7));
    if (jaclrt_is_bool(dv) && jaclrt_as_bool(dv)) durable = 1;

    uint8_t schema[32];
    memset(schema, 0, sizeof schema);
    schema[0] = 1;
    JaclVal schv = jacl_map_get(keep[1], jacl_str_new("schema", 6));
    if (!jaclrt_is_nil(schv)) {
      const uint8_t *sp = 0;
      uint64_t sn = 0;
      if (!sfs_extract_bytes(schv, &keep[3], &sp, &sn) || sn != 32)
        JACL_KEEP_RETURN(keep, mux_err("create", "schema must be 32 bytes"));
      memcpy(schema, sp, 32);
    }

    unir_key_field kfs[16];
    uint32_t kfn = 0;
    JaclVal keysv = jacl_map_get(keep[1], jacl_str_new("keys", 4));
    if (!jaclrt_is_nil(keysv)) {
      if (jaclrt_type_index(keysv) != 0x06)
        JACL_KEEP_RETURN(keep, mux_err("create", "keys must be a vector"));
      keep[4] = keysv;
      uint32_t cnt = jacl_vec_count(keep[4]);
      if (cnt > 16) JACL_KEEP_RETURN(keep, mux_err("create", "too many key fields"));
      for (uint32_t i = 0; i < cnt; i++) {
        keep[5] = jacl_vec_get(keep[4], i);
        if (jaclrt_type_index(keep[5]) != 0x07)
          JACL_KEEP_RETURN(keep, mux_err("create", "key field must be a map"));
        int64_t off = -1;
        uint8_t ty = 0;
        if (!jacl_int_val_checked(jacl_map_get(keep[5], jacl_str_new("offset", 6)), &off) ||
            off < 0 || off > 0xFFFFFFFFll ||
            !sfs_parse_key_type(jacl_map_get(keep[5], jacl_str_new("type", 4)), &ty))
          JACL_KEEP_RETURN(keep, mux_err("create", "invalid key field offset/type"));
        kfs[kfn++] = (unir_key_field){(uint32_t)off, ty, 0, 0, 0};
      }
    }

    rp = (const uint8_t *)fb_data(keep[2]);
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_create(jacl_stream_fss[slot], rsid, id, rp, rn, kind, schema, width,
                                flags, kfs, kfn, durable)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("create", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("create", got));
    if (rep.kind == UNIR_READ_REF_HEAD)
      JACL_KEEP_RETURN(keep, sfs_ver_map(rep.version_source, rep.version_counter, rep.epoch, rep.seq));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("create", rep.err_code));
    JACL_KEEP_RETURN(keep, mux_err("create", "unexpected reply"));
  }

  if (mux_str_eq(keep[0], "upsert") || mux_str_eq(keep[0], "remove")) {
    int is_upsert = mux_str_eq(keep[0], "upsert");
    if (jaclrt_type_index(keep[1]) != 0x07)
      JACL_KEEP_RETURN(keep, mux_err("stream-fs-call", "upsert/remove: arg must be a map"));
    const uint8_t *rp = 0, *bp = 0;
    uint64_t rn = 0, bn = 0;
    if (!sfs_extract_bytes(jacl_map_get(keep[1], jacl_str_new("ref", 3)), &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("stream-fs-call", "ref must be a string"));
    JaclVal bv = jacl_map_get(keep[1], is_upsert ? jacl_str_new("row", 3) : jacl_str_new("key", 3));
    if (!sfs_extract_bytes(bv, &keep[3], &bp, &bn))
      JACL_KEEP_RETURN(keep, mux_err("stream-fs-call", "row/key must be a string or byte buffer"));
    int64_t pin = 0;
    JaclVal pv = jacl_map_get(keep[1], jacl_str_new("pin", 3));
    if (!jaclrt_is_nil(pv) && (!jacl_int_val_checked(pv, &pin) || pin < 0))
      JACL_KEEP_RETURN(keep, mux_err("stream-fs-call", "pin must be non-negative"));
    uint32_t durable = jaclrt_is_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) &&
                       jaclrt_as_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) ? 1u : 0u;
    rp = (const uint8_t *)fb_data(keep[2]);
    bp = (const uint8_t *)fb_data(keep[3]);
    unir_vat *vat = vat_take();
    int64_t r = !jacl_stream_fss[slot] ? UNIR_EENDED
        : is_upsert
            ? unir_stream_fs_txn_upsert(jacl_stream_fss[slot], tsid, id, rp, rn, (uint32_t)pin, bp, bn, durable)
            : unir_stream_fs_txn_remove(jacl_stream_fss[slot], tsid, id, rp, rn, (uint32_t)pin, bp, bn, durable);
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("stream-fs-call", r));
    unir_txn_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_txn(slot, &rep);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("stream-fs-call", got));
    JACL_KEEP_RETURN(keep, sfs_txn_reply_val(is_upsert ? "upsert" : "remove", &rep));
  }

  if (mux_str_eq(keep[0], "splice")) {
    if (jaclrt_type_index(keep[1]) != 0x07)
      JACL_KEEP_RETURN(keep, mux_err("splice", "arg must be a map"));
    const uint8_t *rp = 0, *ip = 0;
    uint64_t rn = 0, in = 0;
    if (!sfs_extract_bytes(jacl_map_get(keep[1], jacl_str_new("ref", 3)), &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("splice", "ref must be a string"));
    JaclVal insv = jacl_map_get(keep[1], jacl_str_new("insert", 6));
    if (!jaclrt_is_nil(insv) && !sfs_extract_bytes(insv, &keep[3], &ip, &in))
      JACL_KEEP_RETURN(keep, mux_err("splice", "insert must be a string or byte buffer"));
    int64_t at = 0, del = 0, pin = 0;
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("at", 2)), &at);
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("delete", 6)), &del);
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("pin", 3)), &pin);
    int utf8 = jaclrt_is_bool(jacl_map_get(keep[1], jacl_str_new("utf8", 4))) &&
               jaclrt_as_bool(jacl_map_get(keep[1], jacl_str_new("utf8", 4)));
    uint32_t durable = jaclrt_is_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) &&
                       jaclrt_as_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) ? 1u : 0u;
    uint32_t basis_kind = 0u;
    uint64_t bsrc = 0, bctr = 0;
    JaclVal basev = jacl_map_get(keep[1], jacl_str_new("base", 4));
    JaclVal createv = jacl_map_get(keep[1], jacl_str_new("create", 6));
    if (!jaclrt_is_nil(basev)) {
      if (!sfs_extract_ver(basev, &bsrc, &bctr))
        JACL_KEEP_RETURN(keep, mux_err("splice", "base must be a version map"));
      basis_kind = 1u;
    } else if (jaclrt_is_bool(createv) && jaclrt_as_bool(createv)) {
      basis_kind = 2u;
    }
    rp = (const uint8_t *)fb_data(keep[2]);
    if (!jaclrt_is_nil(keep[3])) ip = (const uint8_t *)fb_data(keep[3]);
    unir_vat *vat = vat_take();
    int64_t r = !jacl_stream_fss[slot] ? UNIR_EENDED
        : basis_kind != 0u
            ? unir_stream_fs_txn_splice_base(jacl_stream_fss[slot], tsid, id, rp, rn, basis_kind,
                                             bsrc, bctr, (uint32_t)pin, (uint64_t)at, (uint64_t)del,
                                             ip, in, durable)
        : utf8
            ? unir_stream_fs_txn_splice_utf8(jacl_stream_fss[slot], tsid, id, rp, rn, (uint32_t)pin,
                                             (uint64_t)at, (uint64_t)del, ip, in, durable)
            : unir_stream_fs_txn_splice(jacl_stream_fss[slot], tsid, id, rp, rn, (uint32_t)pin,
                                        (uint64_t)at, (uint64_t)del, ip, in, durable);
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("splice", r));
    unir_txn_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_txn(slot, &rep);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("splice", got));
    JACL_KEEP_RETURN(keep, sfs_txn_reply_val("splice", &rep));
  }

  if (mux_str_eq(keep[0], "read") || mux_str_eq(keep[0], "scan")) {
    int is_scan = mux_str_eq(keep[0], "scan");
    if (jaclrt_type_index(keep[1]) != 0x07)
      JACL_KEEP_RETURN(keep, mux_err("stream-fs-call", "read/scan: arg must be a map"));
    uint64_t vsrc = 0, vctr = 0;
    if (!sfs_extract_ver(jacl_map_get(keep[1], jacl_str_new("version", 7)), &vsrc, &vctr))
      JACL_KEEP_RETURN(keep, mux_err("stream-fs-call", "version must be a map with source/counter"));
    int64_t pin = 0;
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("pin", 3)), &pin);
    if (!is_scan) {
      int64_t at = 0, rlen = 4096;
      (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("at", 2)), &at);
      (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("len", 3)), &rlen);
      int utf8 = jaclrt_is_bool(jacl_map_get(keep[1], jacl_str_new("utf8", 4))) &&
                 jaclrt_as_bool(jacl_map_get(keep[1], jacl_str_new("utf8", 4)));
      unir_vat *vat = vat_take();
      int64_t r = !jacl_stream_fss[slot] ? UNIR_EENDED
          : utf8
              ? unir_stream_fs_read_text(jacl_stream_fss[slot], rsid, id, vsrc, vctr, (uint32_t)pin, (uint64_t)at, (uint64_t)rlen)
              : unir_stream_fs_read_range(jacl_stream_fss[slot], rsid, id, vsrc, vctr, (uint32_t)pin, (uint64_t)at, (uint64_t)rlen);
      vat_give();
      if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("read", r));
      unir_read_reply rep;
      memset(&rep, 0, sizeof rep);
      int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
      if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("read", got));
      if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("read", rep.err_code));
      if (rep.kind != UNIR_READ_BYTES) JACL_KEEP_RETURN(keep, mux_err("read", "unexpected reply"));
      int32_t n = (int32_t)rep.len;
      if (utf8) JACL_KEEP_RETURN(keep, jacl_str_new((const char *)fb_data(keep[3]), (uint32_t)n));
      keep[4] = fb_alloc_nd(1, 1, &n);
      if (n > 0) memcpy(fb_data(keep[4]), fb_data(keep[3]), (size_t)n);
      JACL_KEEP_RETURN(keep, keep[4]);
    } else {
      const uint8_t *kp = 0;
      uint64_t kn = 0;
      JaclVal skv = jacl_map_get(keep[1], jacl_str_new("start", 5));
      if (!jaclrt_is_nil(skv) && !sfs_extract_bytes(skv, &keep[2], &kp, &kn))
        JACL_KEEP_RETURN(keep, mux_err("scan", "start must be a string or byte buffer"));
      int64_t count = 64;
      (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("count", 5)), &count);
      if (count < 0) count = 0;
      if (!jaclrt_is_nil(keep[2])) kp = (const uint8_t *)fb_data(keep[2]);
      unir_vat *vat = vat_take();
      int64_t r = jacl_stream_fss[slot]
          ? unir_stream_fs_scan_page(jacl_stream_fss[slot], rsid, id, vsrc, vctr, (uint32_t)pin,
                                     kp, kn, (uint32_t)count)
          : UNIR_EENDED;
      vat_give();
      if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("scan", r));
      unir_read_reply rep;
      memset(&rep, 0, sizeof rep);
      int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
      if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("scan", got));
      if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("scan", rep.err_code));
      if (rep.kind != UNIR_READ_PAGE || rep.len < 9)
        JACL_KEEP_RETURN(keep, mux_err("scan", "unexpected reply"));
      const uint8_t *p = (const uint8_t *)fb_data(keep[3]);
      uint64_t plen = rep.len;
      uint32_t rcount = sfs_u32_le(p);
      uint32_t next_len = sfs_u32_le(p + 5);
      uint64_t off = 9 + (uint64_t)next_len;
      if (off > plen) JACL_KEEP_RETURN(keep, mux_err("scan", "malformed page"));
      keep[4] = jacl_vec_empty();
      for (uint32_t i = 0; i < rcount; i++) {
        if (off + 4 > plen) JACL_KEEP_RETURN(keep, mux_err("scan", "truncated row"));
        uint32_t rlen = sfs_u32_le(p + off);
        off += 4;
        if (off + rlen > plen) JACL_KEEP_RETURN(keep, mux_err("scan", "truncated row body"));
        int32_t rn = (int32_t)rlen;
        keep[5] = fb_alloc_nd(1, 1, &rn);
        if (rn > 0) memcpy(fb_data(keep[5]), (const uint8_t *)fb_data(keep[3]) + off, (size_t)rn);
        keep[4] = jacl_vec_push(keep[4], keep[5]);
        p = (const uint8_t *)fb_data(keep[3]);
        off += rlen;
      }
      JACL_KEEP_RETURN(keep, keep[4]);
    }
  }

  if (mux_str_eq(keep[0], "refs")) {
    const uint8_t *pp = 0;
    uint64_t pn = 0;
    if (!jaclrt_is_nil(keep[1]) && !sfs_extract_bytes(keep[1], &keep[2], &pp, &pn))
      JACL_KEEP_RETURN(keep, mux_err("refs", "prefix must be a string"));
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_refs(jacl_stream_fss[slot], rsid, id, pp, pn)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("refs", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("refs", got));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("refs", rep.err_code));
    if (rep.kind != UNIR_READ_REF_LIST || rep.len < 4)
      JACL_KEEP_RETURN(keep, mux_err("refs", "unexpected reply"));
    const uint8_t *p = (const uint8_t *)fb_data(keep[3]);
    uint32_t cnt = sfs_u32_le(p);
    uint64_t off = 4;
    keep[4] = jacl_map_empty();
    for (uint32_t i = 0; i < cnt; i++) {
      if (off + 4 > rep.len) break;
      uint32_t nlen = sfs_u32_le(p + off);
      off += 4;
      if (off + nlen + 32 > rep.len) break;
      uint64_t vsrc = sfs_u64_le(p + off + nlen);
      uint64_t vctr = sfs_u64_le(p + off + nlen + 8);
      uint64_t ep = sfs_u64_le(p + off + nlen + 16);
      uint64_t sq = sfs_u64_le(p + off + nlen + 24);
      keep[5] = jacl_str_new((const char *)p + off, nlen);
      keep[2] = sfs_ver_map(vsrc, vctr, ep, sq);
      keep[4] = jacl_map_set(keep[4], keep[5], keep[2]);
      p = (const uint8_t *)fb_data(keep[3]);
      off += (uint64_t)nlen + 32;
    }
    JACL_KEEP_RETURN(keep, keep[4]);
  }

  if (mux_str_eq(keep[0], "cut-open")) {
    if (jaclrt_type_index(keep[1]) != 0x07)
      JACL_KEEP_RETURN(keep, mux_err("cut-open", "arg must be a map"));
    const uint8_t *rp = 0;
    uint64_t rn = 0;
    if (!sfs_extract_bytes(jacl_map_get(keep[1], jacl_str_new("ref", 3)), &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("cut-open", "ref must be a string"));
    uint32_t mode = 1u; /* 0 = Coalesce, 1 = Every */
    JaclVal mv = jacl_map_get(keep[1], jacl_str_new("mode", 4));
    if (mux_str_eq(mv, "coalesce")) mode = 0u;
    else if (!jaclrt_is_nil(mv) && !mux_str_eq(mv, "every"))
      JACL_KEEP_RETURN(keep, mux_err("cut-open", "mode must be every or coalesce"));
    uint32_t payload = 1u; /* 0 = HeadOnly, 1 = Diff, 2 = Bundle */
    JaclVal pv = jacl_map_get(keep[1], jacl_str_new("payload", 7));
    if (mux_str_eq(pv, "head") || mux_str_eq(pv, "head-only")) payload = 0u;
    else if (mux_str_eq(pv, "bundle")) payload = 2u;
    else if (!jaclrt_is_nil(pv) && !mux_str_eq(pv, "diff"))
      JACL_KEEP_RETURN(keep, mux_err("cut-open", "payload must be head, diff, or bundle"));
    int64_t pin = 0;
    JaclVal pinv = jacl_map_get(keep[1], jacl_str_new("pin", 3));
    if (!jaclrt_is_nil(pinv) && (!jacl_int_val_checked(pinv, &pin) || pin < 0))
      JACL_KEEP_RETURN(keep, mux_err("cut-open", "pin must be a non-negative int"));
    rp = (const uint8_t *)fb_data(keep[2]);
    unir_vat *vat = vat_take();
    int64_t csid = jacl_stream_fss[slot]
        ? unir_stream_fs_open_cut(jacl_stream_fss[slot], rp, rn, mode, payload, (uint32_t)pin)
        : UNIR_EENDED;
    if (csid >= 0 && jacl_stream_fss[slot]) (void)unir_stream_fs_pump(vat, jacl_stream_fss[slot]);
    vat_give();
    if (csid < 0) JACL_KEEP_RETURN(keep, mux_code_err("cut-open", csid));
    JACL_KEEP_RETURN(keep, jacl_int_result(csid));
  }

  if (mux_str_eq(keep[0], "cut-recv")) {
    int64_t csid = -1;
    long left = -1;
    int stirred = 0;
    JaclVal werr = JACL_NIL;
    if (jaclrt_type_index(keep[1]) == 0x07) {
      if (!jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("sid", 3)), &csid) || csid < 0)
        JACL_KEEP_RETURN(keep, mux_err("cut-recv", "sid must be a non-negative int"));
      JaclVal wv = jacl_map_get(keep[1], jacl_str_new("wait", 4));
      if (!jaclrt_is_nil(wv) && !mux_parse_wait(wv, "cut-recv", &left, &stirred, &werr))
        JACL_KEEP_RETURN(keep, werr);
    } else if (!jacl_int_val_checked(keep[1], &csid) || csid < 0) {
      JACL_KEEP_RETURN(keep, mux_err("cut-recv", "arg must be a cut stream id or map"));
    }
    int woken = jacl_stream_fs_woken[slot];
    int32_t cap = JACL_MUX_INIT_BUF;
    keep[3] = fb_alloc_nd(1, 1, &cap);
    unir_cut_event ev;
    memset(&ev, 0, sizeof ev);
    int64_t got = 0;
    JaclWaitBudget bud = vat_budget_begin(left);
    for (long idle = 50000;; idle = idle < 1000000 ? idle * 2 : 1000000) {
      int32_t seen = __vm_atomic_load32(&jacl_unir_events);
      long rem = vat_budget_rem(&bud);
      uint8_t *buf = (uint8_t *)fb_data(keep[3]);
      unir_vat *vat = vat_take();
      unir_stream_fs *f = jacl_stream_fss[slot];
      int64_t pumped = f ? unir_stream_fs_pump(vat, f) : UNIR_EENDED;
      got = (f && (pumped >= 0 || pumped == UNIR_EENDED))
          ? unir_stream_fs_recv_cut(f, (uint32_t)csid, &ev, buf, (uint64_t)cap)
          : 0;
      int64_t armed = (f && pumped >= 0 && got == 0 && rem && woken)
          ? unir_stream_fs_arm(vat, f)
          : 0;
      vat_give();
      if (pumped > 0) vat_events();
      if (got == UNIR_ETOO_SMALL) {
        if (cap >= JACL_MUX_MAX_BUF) JACL_KEEP_RETURN(keep, mux_code_err("cut-recv", got));
        cap = cap <= JACL_MUX_MAX_BUF / 2 ? cap * 2 : JACL_MUX_MAX_BUF;
        keep[3] = fb_alloc_nd(1, 1, &cap);
        continue;
      }
      if (got != 0) break;
      if (!rem) JACL_KEEP_RETURN(keep, JACL_NIL);
      if (pumped < 0) JACL_KEEP_RETURN(keep, mux_code_err("cut-recv", pumped));
      if (armed > 0 || !woken) {
        long ns = !woken ? (rem > 0 && rem < idle ? rem : idle)
                : rem < 0 ? -1
                : (!bud.has_clock && rem > JACL_UNIR_SLICE_NS) ? JACL_UNIR_SLICE_NS : rem;
        int w = vat_await(seen, ns);
        vat_budget_after(&bud, w, ns);
      }
      if (armed > 0) {
        vat = vat_take();
        if (jacl_stream_fss[slot]) (void)unir_stream_fs_disarm(vat, jacl_stream_fss[slot]);
        vat_give();
      }
      jacl_ctl_point();
      if (!vat_budget_rem(&bud)) JACL_KEEP_RETURN(keep, JACL_NIL);
    }
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("cut-recv", got));
    keep[4] = sfs_ver_map(ev.version_source, ev.version_counter, ev.epoch, ev.seq);
    keep[5] = jacl_str_new("kind", 4);
    keep[2] = ev.kind == UNIR_CUT_FRONTIER
        ? jacl_str_new("frontier", 8)
        : (ev.kind == UNIR_CUT_DIFF ? jacl_str_new("diff", 4)
        : (ev.kind == UNIR_CUT_BUNDLE ? jacl_str_new("bundle", 6)
                                      : jacl_str_new("head", 4)));
    keep[4] = jacl_map_set(keep[4], keep[5], keep[2]);
    if (ev.len > 0) {
      int32_t blen = (int32_t)ev.len;
      keep[5] = fb_alloc_nd(1, 1, &blen);
      memcpy(fb_data(keep[5]), fb_data(keep[3]), (size_t)blen);
      keep[2] = jacl_str_new("bytes", 5);
      keep[4] = jacl_map_set(keep[4], keep[2], keep[5]);
    }
    JACL_KEEP_RETURN(keep, keep[4]);
  }

  if (mux_str_eq(keep[0], "history")) {
    const uint8_t *rp = 0;
    uint64_t rn = 0;
    int64_t limit = 64;
    JaclVal refv = keep[1];
    if (jaclrt_type_index(keep[1]) == 0x07) {
      refv = jacl_map_get(keep[1], jacl_str_new("ref", 3));
      JaclVal lv = jacl_map_get(keep[1], jacl_str_new("limit", 5));
      if (!jaclrt_is_nil(lv) && (!jacl_int_val_checked(lv, &limit) || limit < 0 || limit > 0xFFFFFFFFll))
        JACL_KEEP_RETURN(keep, mux_err("history", "limit must be a u32"));
    }
    if (!sfs_extract_bytes(refv, &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("history", "ref must be a string"));
    rp = (const uint8_t *)fb_data(keep[2]);
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_history(jacl_stream_fss[slot], rsid, id, rp, rn, (uint32_t)limit)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("history", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("history", got));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("history", rep.err_code));
    if (rep.kind != UNIR_READ_VERSIONS || rep.len < 4)
      JACL_KEEP_RETURN(keep, mux_err("history", "unexpected reply"));
    uint32_t cnt = sfs_u32_le((const uint8_t *)fb_data(keep[3]));
    uint64_t off = 4;
    keep[4] = jacl_vec_empty();
    for (uint32_t i = 0; i < cnt && off + 16 <= rep.len; i++) {
      const uint8_t *p = (const uint8_t *)fb_data(keep[3]) + off;
      uint64_t vsrc = sfs_u64_le(p);
      uint64_t vctr = sfs_u64_le(p + 8);
      keep[5] = sfs_ver_map(vsrc, vctr, 0, 0);
      keep[4] = jacl_vec_push(keep[4], keep[5]);
      off += 16;
    }
    JACL_KEEP_RETURN(keep, keep[4]);
  }

  if (mux_str_eq(keep[0], "move-ref")) {
    if (jaclrt_type_index(keep[1]) != 0x07)
      JACL_KEEP_RETURN(keep, mux_err("move-ref", "arg must be a map"));
    const uint8_t *rp = 0;
    uint64_t rn = 0;
    if (!sfs_extract_bytes(jacl_map_get(keep[1], jacl_str_new("ref", 3)), &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("move-ref", "ref must be a string"));
    uint64_t to_src = 0, to_ctr = 0;
    if (!sfs_extract_ver(jacl_map_get(keep[1], jacl_str_new("to", 2)), &to_src, &to_ctr))
      JACL_KEEP_RETURN(keep, mux_err("move-ref", "to must be a version map"));
    uint32_t has_exp = 0;
    uint64_t exp_src = 0, exp_ctr = 0;
    JaclVal expv = jacl_map_get(keep[1], jacl_str_new("expected", 8));
    if (!jaclrt_is_nil(expv)) {
      if (!sfs_extract_ver(expv, &exp_src, &exp_ctr))
        JACL_KEEP_RETURN(keep, mux_err("move-ref", "expected must be a version map"));
      has_exp = 1;
    }
    uint32_t durable = jaclrt_is_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) &&
                       jaclrt_as_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) ? 1u : 0u;
    rp = (const uint8_t *)fb_data(keep[2]);
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_move_ref(jacl_stream_fss[slot], rsid, id, rp, rn, has_exp, exp_src,
                                  exp_ctr, to_src, to_ctr, durable)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("move-ref", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("move-ref", got));
    if (rep.kind == UNIR_READ_REF_HEAD)
      JACL_KEEP_RETURN(keep, sfs_ver_map(rep.version_source, rep.version_counter, rep.epoch, rep.seq));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("move-ref", rep.err_code));
    JACL_KEEP_RETURN(keep, mux_err("move-ref", "unexpected reply"));
  }

  if (mux_str_eq(keep[0], "move-log")) {
    const uint8_t *rp = 0;
    uint64_t rn = 0;
    int64_t limit = 64;
    JaclVal refv = keep[1];
    if (jaclrt_type_index(keep[1]) == 0x07) {
      refv = jacl_map_get(keep[1], jacl_str_new("ref", 3));
      JaclVal lv = jacl_map_get(keep[1], jacl_str_new("limit", 5));
      if (!jaclrt_is_nil(lv) && (!jacl_int_val_checked(lv, &limit) || limit < 0 || limit > 0xFFFFFFFFll))
        JACL_KEEP_RETURN(keep, mux_err("move-log", "limit must be a u32"));
    }
    if (!sfs_extract_bytes(refv, &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("move-log", "ref must be a string"));
    rp = (const uint8_t *)fb_data(keep[2]);
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_move_log(jacl_stream_fss[slot], rsid, id, rp, rn, (uint32_t)limit)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("move-log", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("move-log", got));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("move-log", rep.err_code));
    if (rep.kind != UNIR_READ_MOVE_LOG || rep.len < 4)
      JACL_KEEP_RETURN(keep, mux_err("move-log", "unexpected reply"));
    uint32_t cnt = sfs_u32_le((const uint8_t *)fb_data(keep[3]));
    uint64_t off = 4;
    keep[4] = jacl_vec_empty();
    for (uint32_t i = 0; i < cnt && off + 57 <= rep.len; i++) {
      const uint8_t *p = (const uint8_t *)fb_data(keep[3]) + off;
      uint64_t mv_src = sfs_u64_le(p);
      uint64_t mv_ctr = sfs_u64_le(p + 8);
      uint64_t stamp = sfs_u64_le(p + 16);
      uint8_t has_from = p[24];
      uint64_t fr_src = sfs_u64_le(p + 25);
      uint64_t fr_ctr = sfs_u64_le(p + 33);
      uint64_t to_src = sfs_u64_le(p + 41);
      uint64_t to_ctr = sfs_u64_le(p + 49);
      keep[5] = jacl_map_empty();
      keep[2] = sfs_ver_map(mv_src, mv_ctr, 0, 0);
      keep[5] = jacl_map_set(keep[5], jacl_str_new("version", 7), keep[2]);
      keep[5] = jacl_map_set(keep[5], jacl_str_new("stamp", 5), jacl_int_result((int64_t)stamp));
      if (has_from) {
        keep[2] = sfs_ver_map(fr_src, fr_ctr, 0, 0);
        keep[5] = jacl_map_set(keep[5], jacl_str_new("from", 4), keep[2]);
      } else {
        keep[5] = jacl_map_set(keep[5], jacl_str_new("from", 4), JACL_NIL);
      }
      keep[2] = sfs_ver_map(to_src, to_ctr, 0, 0);
      keep[5] = jacl_map_set(keep[5], jacl_str_new("to", 2), keep[2]);
      keep[4] = jacl_vec_push(keep[4], keep[5]);
      off += 57;
    }
    JACL_KEEP_RETURN(keep, keep[4]);
  }

  if (mux_str_eq(keep[0], "create-view")) {
    if (jaclrt_type_index(keep[1]) != 0x07)
      JACL_KEEP_RETURN(keep, mux_err("create-view", "arg must be a map"));
    JACL_KEEP(vk, 5);
    vk[0] = JACL_NIL; /* name bytes */
    vk[1] = JACL_NIL; /* sources NUL-joined bytes */
    vk[2] = JACL_NIL; /* definition bytes */
    vk[3] = JACL_NIL; /* elem_schema bytes */
    vk[4] = JACL_NIL; /* target_rel bytes */
    const uint8_t *np = 0, *dp = 0, *sp = 0, *tp = 0;
    uint64_t nn = 0, srcn = 0, dn = 0, sn = 0, tn = 0;
    if (!sfs_extract_bytes(jacl_map_get(keep[1], jacl_str_new("name", 4)), &vk[0], &np, &nn) || nn == 0) {
      JACL_KEEP_END(vk);
      JACL_KEEP_RETURN(keep, mux_err("create-view", "name must be a non-empty string"));
    }
    JaclVal kv = jacl_map_get(keep[1], jacl_str_new("kind", 4));
    uint32_t kind = 0;
    if (mux_str_eq(kv, "query")) kind = UNIR_VIEW_QUERY;
    else if (mux_str_eq(kv, "datalog")) kind = UNIR_VIEW_DATALOG;
    else {
      JACL_KEEP_END(vk);
      JACL_KEEP_RETURN(keep, mux_err("create-view", "kind must be query or datalog"));
    }
    JaclVal srcsv = jacl_map_get(keep[1], jacl_str_new("sources", 7));
    if (jaclrt_is_string(srcsv)) {
      const uint8_t *tmp = 0;
      if (!sfs_extract_bytes(srcsv, &vk[1], &tmp, &srcn) || srcn == 0) {
        JACL_KEEP_END(vk);
        JACL_KEEP_RETURN(keep, mux_err("create-view", "sources must be non-empty"));
      }
    } else if (jaclrt_type_index(srcsv) == 0x06) {
      keep[2] = srcsv;
      uint32_t cnt = jacl_vec_count(keep[2]);
      if (cnt == 0) {
        JACL_KEEP_END(vk);
        JACL_KEEP_RETURN(keep, mux_err("create-view", "sources vector must be non-empty"));
      }
      int32_t total = 0;
      for (uint32_t i = 0; i < cnt; i++) {
        JaclVal it = jacl_vec_get(keep[2], i);
        if (!jaclrt_is_string(it)) {
          JACL_KEEP_END(vk);
          JACL_KEEP_RETURN(keep, mux_err("create-view", "each source must be a string"));
        }
        uint32_t ilen = jacl_str_len(it);
        if (ilen == 0) {
          JACL_KEEP_END(vk);
          JACL_KEEP_RETURN(keep, mux_err("create-view", "source ref name cannot be empty"));
        }
        total += (int32_t)ilen + (i + 1 < cnt ? 1 : 0);
      }
      int32_t alloc_len = total + 1;
      vk[1] = fb_alloc_nd(1, 1, &alloc_len);
      uint8_t *dst = (uint8_t *)fb_data(vk[1]);
      int32_t pos = 0;
      for (uint32_t i = 0; i < cnt; i++) {
        JaclVal it = jacl_vec_get(keep[2], i);
        uint32_t ilen = jacl_str_len(it);
        jacl_str_bytes(it, (char *)dst + pos, ilen + 1);
        pos += (int32_t)ilen;
        if (i + 1 < cnt) dst[pos++] = 0;
      }
      srcn = (uint64_t)total;
    } else {
      JACL_KEEP_END(vk);
      JACL_KEEP_RETURN(keep, mux_err("create-view", "sources must be a string or vector of strings"));
    }
    if (!sfs_extract_bytes(jacl_map_get(keep[1], jacl_str_new("definition", 10)), &vk[2], &dp, &dn)) {
      JACL_KEEP_END(vk);
      JACL_KEEP_RETURN(keep, mux_err("create-view", "definition must be a string or byte buffer"));
    }
    JaclVal schv = jacl_map_get(keep[1], jacl_str_new("schema", 6));
    if (!jaclrt_is_nil(schv) && !sfs_extract_bytes(schv, &vk[3], &sp, &sn)) {
      JACL_KEEP_END(vk);
      JACL_KEEP_RETURN(keep, mux_err("create-view", "schema must be a byte buffer or string"));
    }
    JaclVal trv = jacl_map_get(keep[1], jacl_str_new("target", 6));
    if (!jaclrt_is_nil(trv) && !sfs_extract_bytes(trv, &vk[4], &tp, &tn)) {
      JACL_KEEP_END(vk);
      JACL_KEEP_RETURN(keep, mux_err("create-view", "target must be a string"));
    }
    np = (const uint8_t *)fb_data(vk[0]);
    const uint8_t *srcp = (const uint8_t *)fb_data(vk[1]);
    dp = (const uint8_t *)fb_data(vk[2]);
    sp = jaclrt_is_nil(vk[3]) ? 0 : (const uint8_t *)fb_data(vk[3]);
    tp = jaclrt_is_nil(vk[4]) ? 0 : (const uint8_t *)fb_data(vk[4]);
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_create_view(jacl_stream_fss[slot], rsid, id, np, nn, kind, srcp, srcn,
                                     dp, dn, sp, sn, tp, tn)
        : UNIR_EENDED;
    vat_give();
    JACL_KEEP_END(vk);
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("create-view", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("create-view", got));
    if (rep.kind == UNIR_READ_REF_HEAD)
      JACL_KEEP_RETURN(keep, sfs_ver_map(rep.version_source, rep.version_counter, rep.epoch, rep.seq));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("create-view", rep.err_code));
    JACL_KEEP_RETURN(keep, mux_err("create-view", "unexpected reply"));
  }

  if (mux_str_eq(keep[0], "drop-view")) {
    const uint8_t *np = 0;
    uint64_t nn = 0;
    JaclVal nv = jaclrt_type_index(keep[1]) == 0x07
        ? jacl_map_get(keep[1], jacl_str_new("name", 4))
        : keep[1];
    if (!sfs_extract_bytes(nv, &keep[2], &np, &nn) || nn == 0)
      JACL_KEEP_RETURN(keep, mux_err("drop-view", "name must be a non-empty string"));
    np = (const uint8_t *)fb_data(keep[2]);
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_drop_view(jacl_stream_fss[slot], rsid, id, np, nn)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("drop-view", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("drop-view", got));
    if (rep.kind == UNIR_READ_OK) JACL_KEEP_RETURN(keep, JACL_NIL);
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("drop-view", rep.err_code));
    JACL_KEEP_RETURN(keep, mux_err("drop-view", "unexpected reply"));
  }

  if (mux_str_eq(keep[0], "list-views")) {
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_list_views(jacl_stream_fss[slot], rsid, id)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("list-views", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("list-views", got));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("list-views", rep.err_code));
    if (rep.kind != UNIR_READ_VIEWS || rep.len < 4)
      JACL_KEEP_RETURN(keep, mux_err("list-views", "unexpected reply"));
    uint32_t cnt = sfs_u32_le((const uint8_t *)fb_data(keep[3]));
    uint64_t off = 4;
    keep[4] = jacl_vec_empty();
    for (uint32_t i = 0; i < cnt; i++) {
      const uint8_t *base = (const uint8_t *)fb_data(keep[3]);
      if (off + 4 > rep.len) break;
      uint32_t nlen = sfs_u32_le(base + off); off += 4;
      if (off + nlen + 5 > rep.len) break;
      uint64_t name_off = off; off += nlen;
      uint8_t kind = base[off++];
      uint32_t vlen = sfs_u32_le(base + off); off += 4;
      if (off + vlen + 4 > rep.len) break;
      uint64_t vref_off = off; off += vlen;
      uint32_t scnt = sfs_u32_le(base + off); off += 4;
      keep[5] = jacl_map_empty();
      keep[2] = jacl_str_new((const char *)fb_data(keep[3]) + name_off, nlen);
      keep[5] = jacl_map_set(keep[5], jacl_str_new("name", 4), keep[2]);
      keep[2] = kind == UNIR_VIEW_DATALOG ? jacl_str_new("datalog", 7) : jacl_str_new("query", 5);
      keep[5] = jacl_map_set(keep[5], jacl_str_new("kind", 4), keep[2]);
      keep[2] = jacl_str_new((const char *)fb_data(keep[3]) + vref_off, vlen);
      keep[5] = jacl_map_set(keep[5], jacl_str_new("ref", 3), keep[2]);
      keep[2] = jacl_vec_empty();
      for (uint32_t j = 0; j < scnt; j++) {
        base = (const uint8_t *)fb_data(keep[3]);
        if (off + 4 > rep.len) break;
        uint32_t slen = sfs_u32_le(base + off); off += 4;
        if (off + slen > rep.len) break;
        JaclVal sv_item = jacl_str_new((const char *)base + off, slen);
        keep[2] = jacl_vec_push(keep[2], sv_item);
        off += slen;
      }
      keep[5] = jacl_map_set(keep[5], jacl_str_new("sources", 7), keep[2]);
      base = (const uint8_t *)fb_data(keep[3]);
      if (off + 17 <= rep.len) {
        uint8_t has_head = base[off];
        uint64_t hsrc = sfs_u64_le(base + off + 1);
        uint64_t hctr = sfs_u64_le(base + off + 9);
        off += 17;
        if (has_head) {
          keep[2] = sfs_ver_map(hsrc, hctr, 0, 0);
          keep[5] = jacl_map_set(keep[5], jacl_str_new("head", 4), keep[2]);
        } else {
          keep[5] = jacl_map_set(keep[5], jacl_str_new("head", 4), JACL_NIL);
        }
      }
      keep[4] = jacl_vec_push(keep[4], keep[5]);
    }
    JACL_KEEP_RETURN(keep, keep[4]);
  }

  if (mux_str_eq(keep[0], "shed-derived")) {
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_shed_derived(jacl_stream_fss[slot], rsid, id)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("shed-derived", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("shed-derived", got));
    if (rep.kind == UNIR_READ_OK) JACL_KEEP_RETURN(keep, JACL_NIL);
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("shed-derived", rep.err_code));
    JACL_KEEP_RETURN(keep, mux_err("shed-derived", "unexpected reply"));
  }

  if (mux_str_eq(keep[0], "info")) {
    uint64_t vsrc = 0, vctr = 0;
    JaclVal vv = jaclrt_type_index(keep[1]) == 0x07 &&
                         !jaclrt_is_nil(jacl_map_get(keep[1], jacl_str_new("version", 7)))
                     ? jacl_map_get(keep[1], jacl_str_new("version", 7))
                     : keep[1];
    if (!sfs_extract_ver(vv, &vsrc, &vctr))
      JACL_KEEP_RETURN(keep, mux_err("info", "version must be a map with source/counter"));
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_version_info(jacl_stream_fss[slot], rsid, id, vsrc, vctr)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("info", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("info", got));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("info", rep.err_code));
    if (rep.kind != UNIR_READ_INFO || rep.len < 41)
      JACL_KEEP_RETURN(keep, mux_err("info", "unexpected reply"));
    const uint8_t *p = (const uint8_t *)fb_data(keep[3]);
    uint64_t blen = sfs_u64_le(p);
    uint64_t lines = sfs_u64_le(p + 8);
    uint64_t stamp = sfs_u64_le(p + 16);
    uint64_t generation = sfs_u64_le(p + 24);
    uint8_t utf8 = p[32];
    uint32_t pin_count = sfs_u32_le(p + 33);
    uint32_t pcnt = sfs_u32_le(p + 37);
    if (41 + (uint64_t)pcnt * 16 > rep.len)
      JACL_KEEP_RETURN(keep, mux_err("info", "malformed info payload"));
    keep[4] = jacl_vec_empty();
    for (uint32_t i = 0; i < pcnt; i++) {
      p = (const uint8_t *)fb_data(keep[3]);
      uint64_t ps = sfs_u64_le(p + 41 + (uint64_t)i * 16);
      uint64_t pc = sfs_u64_le(p + 41 + (uint64_t)i * 16 + 8);
      keep[5] = sfs_ver_map(ps, pc, 0, 0);
      keep[4] = jacl_vec_push(keep[4], keep[5]);
    }
    uint64_t pin_off = 41 + (uint64_t)pcnt * 16;
    keep[2] = jacl_map_empty();
    keep[5] = jacl_str_new("len", 3);
    keep[2] = jacl_map_set(keep[2], keep[5], jacl_int_result((int64_t)blen));
    keep[5] = jacl_str_new("lines", 5);
    keep[2] = jacl_map_set(keep[2], keep[5], jacl_int_result((int64_t)lines));
    keep[5] = jacl_str_new("stamp", 5);
    keep[2] = jacl_map_set(keep[2], keep[5], jacl_int_result((int64_t)stamp));
    keep[5] = jacl_str_new("generation", 10);
    keep[2] = jacl_map_set(keep[2], keep[5], jacl_int_result((int64_t)generation));
    keep[5] = jacl_str_new("utf8", 4);
    keep[2] = jacl_map_set(keep[2], keep[5], jaclrt_bool(utf8 != 0));
    keep[5] = jacl_str_new("pin-count", 9);
    keep[2] = jacl_map_set(keep[2], keep[5], jacl_int_result((int64_t)pin_count));
    keep[5] = jacl_str_new("parents", 7);
    keep[2] = jacl_map_set(keep[2], keep[5], keep[4]);
    keep[4] = jacl_vec_empty();
    if (pin_off + 4 <= rep.len) {
      p = (const uint8_t *)fb_data(keep[3]);
      uint32_t npinned = sfs_u32_le(p + pin_off);
      pin_off += 4;
      for (uint32_t i = 0; i < npinned && pin_off + 16 <= rep.len; i++) {
        p = (const uint8_t *)fb_data(keep[3]);
        uint64_t ps = sfs_u64_le(p + pin_off);
        uint64_t pc = sfs_u64_le(p + pin_off + 8);
        pin_off += 16;
        keep[5] = sfs_ver_map(ps, pc, 0, 0);
        keep[4] = jacl_vec_push(keep[4], keep[5]);
      }
    }
    keep[5] = jacl_str_new("pins", 4);
    keep[2] = jacl_map_set(keep[2], keep[5], keep[4]);
    JACL_KEEP_RETURN(keep, keep[2]);
  }

  if (mux_str_eq(keep[0], "annotations")) {
    uint64_t vsrc = 0, vctr = 0;
    int64_t pin = 1;
    JaclVal vv = keep[1];
    if (jaclrt_type_index(keep[1]) == 0x07 &&
        !jaclrt_is_nil(jacl_map_get(keep[1], jacl_str_new("version", 7)))) {
      vv = jacl_map_get(keep[1], jacl_str_new("version", 7));
      (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("pin", 3)), &pin);
    }
    if (!sfs_extract_ver(vv, &vsrc, &vctr))
      JACL_KEEP_RETURN(keep, mux_err("annotations", "version must be a map with source/counter"));
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_annotations(jacl_stream_fss[slot], rsid, id, vsrc, vctr, (uint32_t)pin)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("annotations", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("annotations", got));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("annotations", rep.err_code));
    if (rep.kind != UNIR_READ_ANNOTATIONS || rep.len < 4)
      JACL_KEEP_RETURN(keep, mux_err("annotations", "unexpected reply"));
    const uint8_t *p = (const uint8_t *)fb_data(keep[3]);
    uint32_t cnt = sfs_u32_le(p);
    uint64_t off = 4;
    keep[4] = jacl_vec_empty();
    for (uint32_t i = 0; i < cnt; i++) {
      p = (const uint8_t *)fb_data(keep[3]);
      if (off + 29 > rep.len) JACL_KEEP_RETURN(keep, mux_err("annotations", "truncated annotation"));
      uint64_t aid = sfs_u64_le(p + off);
      uint64_t start = sfs_u64_le(p + off + 8);
      uint64_t alen = sfs_u64_le(p + off + 16);
      uint8_t assoc = p[off + 24];
      uint32_t plen = sfs_u32_le(p + off + 25);
      off += 29;
      if (off + plen > rep.len) JACL_KEEP_RETURN(keep, mux_err("annotations", "truncated payload"));
      int32_t pn = (int32_t)plen;
      keep[5] = fb_alloc_nd(1, 1, &pn);
      if (pn > 0) memcpy(fb_data(keep[5]), (const uint8_t *)fb_data(keep[3]) + off, (size_t)pn);
      off += plen;
      JACL_KEEP(ak, 3);
      ak[0] = jacl_map_empty();
      ak[1] = jacl_str_new("id", 2);
      ak[2] = jacl_int_result((int64_t)aid);
      ak[0] = jacl_map_set(ak[0], ak[1], ak[2]);
      ak[1] = jacl_str_new("start", 5);
      ak[2] = jacl_int_result((int64_t)start);
      ak[0] = jacl_map_set(ak[0], ak[1], ak[2]);
      ak[1] = jacl_str_new("len", 3);
      ak[2] = jacl_int_result((int64_t)alen);
      ak[0] = jacl_map_set(ak[0], ak[1], ak[2]);
      ak[1] = jacl_str_new("assoc", 5);
      ak[2] = jacl_int_result((int64_t)assoc);
      ak[0] = jacl_map_set(ak[0], ak[1], ak[2]);
      ak[1] = jacl_str_new("payload", 7);
      ak[0] = jacl_map_set(ak[0], ak[1], keep[5]);
      keep[2] = ak[0];
      JACL_KEEP_END(ak);
      keep[4] = jacl_vec_push(keep[4], keep[2]);
    }
    JACL_KEEP_RETURN(keep, keep[4]);
  }

  if (mux_str_eq(keep[0], "annotate")) {
    if (jaclrt_type_index(keep[1]) != 0x07)
      JACL_KEEP_RETURN(keep, mux_err("annotate", "arg must be a map"));
    const uint8_t *rp = 0, *pp = 0;
    uint64_t rn = 0, pn = 0;
    if (!sfs_extract_bytes(jacl_map_get(keep[1], jacl_str_new("ref", 3)), &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("annotate", "ref must be a string"));
    JaclVal pv = jacl_map_get(keep[1], jacl_str_new("payload", 7));
    if (!jaclrt_is_nil(pv) && !sfs_extract_bytes(pv, &keep[3], &pp, &pn))
      JACL_KEEP_RETURN(keep, mux_err("annotate", "payload must be a string or byte buffer"));
    int64_t start = 0, alen = 0, assoc = 0, aid = 0, pin = 1, stamp = 0;
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("start", 5)), &start);
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("len", 3)), &alen);
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("assoc", 5)), &assoc);
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("id", 2)), &aid);
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("pin", 3)), &pin);
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("stamp", 5)), &stamp);
    uint32_t durable = jaclrt_is_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) &&
                       jaclrt_as_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) ? 1u : 0u;
    rp = (const uint8_t *)fb_data(keep[2]);
    if (!jaclrt_is_nil(keep[3])) pp = (const uint8_t *)fb_data(keep[3]);
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_txn_annotate(jacl_stream_fss[slot], tsid, id, rp, rn, (uint32_t)pin,
                                      (uint64_t)start, (uint64_t)alen, (uint8_t)assoc,
                                      (uint64_t)aid, pp, pn, (uint64_t)stamp, durable)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("annotate", r));
    unir_txn_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_txn(slot, &rep);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("annotate", got));
    JACL_KEEP_RETURN(keep, sfs_txn_reply_val("annotate", &rep));
  }

  if (mux_str_eq(keep[0], "flush")) {
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_flush(jacl_stream_fss[slot], rsid, id)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("flush", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("flush", got));
    if (rep.kind == UNIR_READ_OK) JACL_KEEP_RETURN(keep, JACL_NIL);
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("flush", rep.err_code));
    JACL_KEEP_RETURN(keep, mux_err("flush", "unexpected reply"));
  }

  if (mux_str_eq(keep[0], "pin-puts")) {
    if (jaclrt_type_index(keep[1]) != 0x07)
      JACL_KEEP_RETURN(keep, mux_err("pin-puts", "arg must be a map"));
    const uint8_t *rp = 0;
    uint64_t rn = 0;
    if (!sfs_extract_bytes(jacl_map_get(keep[1], jacl_str_new("ref", 3)), &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("pin-puts", "ref must be a string"));
    int64_t pin = 0;
    (void)jacl_int_val_checked(jacl_map_get(keep[1], jacl_str_new("pin", 3)), &pin);
    uint32_t durable = jaclrt_is_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) &&
                       jaclrt_as_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) ? 1u : 0u;
    JaclVal ev = jacl_map_get(keep[1], jacl_str_new("entries", 7));
    if (jaclrt_type_index(ev) != 0x06)
      JACL_KEEP_RETURN(keep, mux_err("pin-puts", "entries must be a vector"));
    keep[4] = ev;
    uint32_t cnt = jacl_vec_count(keep[4]);
    uint64_t total = 4;
    for (uint32_t i = 0; i < cnt; i++) {
      keep[5] = jacl_vec_get(keep[4], i);
      if (jaclrt_type_index(keep[5]) != 0x07)
        JACL_KEEP_RETURN(keep, mux_err("pin-puts", "entry must be a map"));
      JaclVal pv = jacl_map_get(keep[5], jacl_str_new("path", 4));
      if (!jaclrt_is_string(pv))
        JACL_KEEP_RETURN(keep, mux_err("pin-puts", "entry path must be a string"));
      uint64_t tsrc = 0, tctr = 0;
      if (!sfs_extract_ver(jacl_map_get(keep[5], jacl_str_new("version", 7)), &tsrc, &tctr))
        JACL_KEEP_RETURN(keep, mux_err("pin-puts", "entry version must be a version map"));
      total += 4 + (uint64_t)jacl_str_len(pv) + 16;
    }
    int32_t alloc_len = (int32_t)total;
    keep[3] = fb_alloc_nd(1, 1, &alloc_len);
    uint8_t *dst = (uint8_t *)fb_data(keep[3]);
    dst[0] = (uint8_t)(cnt & 0xffu);
    dst[1] = (uint8_t)((cnt >> 8) & 0xffu);
    dst[2] = (uint8_t)((cnt >> 16) & 0xffu);
    dst[3] = (uint8_t)((cnt >> 24) & 0xffu);
    uint64_t off = 4;
    for (uint32_t i = 0; i < cnt; i++) {
      keep[5] = jacl_vec_get(keep[4], i);
      JaclVal pv = jacl_map_get(keep[5], jacl_str_new("path", 4));
      uint32_t plen = jacl_str_len(pv);
      uint64_t tsrc = 0, tctr = 0;
      (void)sfs_extract_ver(jacl_map_get(keep[5], jacl_str_new("version", 7)), &tsrc, &tctr);
      dst = (uint8_t *)fb_data(keep[3]);
      dst[off] = (uint8_t)(plen & 0xffu);
      dst[off + 1] = (uint8_t)((plen >> 8) & 0xffu);
      dst[off + 2] = (uint8_t)((plen >> 16) & 0xffu);
      dst[off + 3] = (uint8_t)((plen >> 24) & 0xffu);
      off += 4;
      if (plen > 0) {
        jacl_str_bytes(pv, (char *)dst + off, plen + 1);
        off += plen;
      }
      for (int b = 0; b < 8; b++) dst[off + (uint64_t)b] = (uint8_t)((tsrc >> (b * 8)) & 0xffu);
      off += 8;
      for (int b = 0; b < 8; b++) dst[off + (uint64_t)b] = (uint8_t)((tctr >> (b * 8)) & 0xffu);
      off += 8;
    }
    rp = (const uint8_t *)fb_data(keep[2]);
    const uint8_t *ep = (const uint8_t *)fb_data(keep[3]);
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_txn_pin_puts(jacl_stream_fss[slot], tsid, id, rp, rn, (uint32_t)pin, ep,
                                      total, durable)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("pin-puts", r));
    unir_txn_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_txn(slot, &rep);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("pin-puts", got));
    JACL_KEEP_RETURN(keep, sfs_txn_reply_val("pin-puts", &rep));
  }

  if (mux_str_eq(keep[0], "dir-entries")) {
    uint64_t vsrc = 0, vctr = 0;
    JaclVal vv = jaclrt_type_index(keep[1]) == 0x07 &&
                         !jaclrt_is_nil(jacl_map_get(keep[1], jacl_str_new("version", 7)))
                     ? jacl_map_get(keep[1], jacl_str_new("version", 7))
                     : keep[1];
    if (!sfs_extract_ver(vv, &vsrc, &vctr))
      JACL_KEEP_RETURN(keep, mux_err("dir-entries", "version must be a map with source/counter"));
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_dir_entries(jacl_stream_fss[slot], rsid, id, vsrc, vctr)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("dir-entries", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("dir-entries", got));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("dir-entries", rep.err_code));
    if (rep.kind != UNIR_READ_DIR_ENTRIES || rep.len < 4)
      JACL_KEEP_RETURN(keep, mux_err("dir-entries", "unexpected reply"));
    uint32_t cnt = sfs_u32_le((const uint8_t *)fb_data(keep[3]));
    uint64_t off = 4;
    keep[4] = jacl_vec_empty();
    for (uint32_t i = 0; i < cnt; i++) {
      const uint8_t *p = (const uint8_t *)fb_data(keep[3]);
      if (off + 4 > rep.len) break;
      uint32_t nlen = sfs_u32_le(p + off);
      off += 4;
      if (off + nlen + 16 > rep.len) break;
      uint64_t name_off = off;
      uint64_t tsrc = sfs_u64_le(p + off + nlen);
      uint64_t tctr = sfs_u64_le(p + off + nlen + 8);
      off += (uint64_t)nlen + 16;
      keep[5] = jacl_map_empty();
      keep[2] = jacl_str_new((const char *)fb_data(keep[3]) + name_off, nlen);
      keep[5] = jacl_map_set(keep[5], jacl_str_new("path", 4), keep[2]);
      keep[2] = sfs_ver_map(tsrc, tctr, 0, 0);
      keep[5] = jacl_map_set(keep[5], jacl_str_new("version", 7), keep[2]);
      keep[4] = jacl_vec_push(keep[4], keep[5]);
    }
    JACL_KEEP_RETURN(keep, keep[4]);
  }

  if (mux_str_eq(keep[0], "digest")) {
    uint64_t vsrc = 0, vctr = 0;
    JaclVal vv = jaclrt_type_index(keep[1]) == 0x07 &&
                         !jaclrt_is_nil(jacl_map_get(keep[1], jacl_str_new("version", 7)))
                     ? jacl_map_get(keep[1], jacl_str_new("version", 7))
                     : keep[1];
    if (!sfs_extract_ver(vv, &vsrc, &vctr))
      JACL_KEEP_RETURN(keep, mux_err("digest", "version must be a map with source/counter"));
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_digest(jacl_stream_fss[slot], rsid, id, vsrc, vctr)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("digest", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("digest", got));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("digest", rep.err_code));
    if (rep.kind != UNIR_READ_DIGEST || rep.len != 32)
      JACL_KEEP_RETURN(keep, mux_err("digest", "unexpected reply"));
    int32_t dlen = 32;
    keep[4] = fb_alloc_nd(1, 1, &dlen);
    memcpy(fb_data(keep[4]), fb_data(keep[3]), 32);
    JACL_KEEP_RETURN(keep, keep[4]);
  }

  if (mux_str_eq(keep[0], "merge")) {
    if (jaclrt_type_index(keep[1]) != 0x07)
      JACL_KEEP_RETURN(keep, mux_err("merge", "arg must be a map"));
    const uint8_t *rp = 0;
    uint64_t rn = 0;
    if (!sfs_extract_bytes(jacl_map_get(keep[1], jacl_str_new("ref", 3)), &keep[2], &rp, &rn))
      JACL_KEEP_RETURN(keep, mux_err("merge", "ref must be a string"));
    uint64_t tsrc = 0, tctr = 0;
    if (!sfs_extract_ver(jacl_map_get(keep[1], jacl_str_new("theirs", 6)), &tsrc, &tctr))
      JACL_KEEP_RETURN(keep, mux_err("merge", "theirs must be a version map"));
    uint32_t has_exp = 0;
    uint64_t exp_src = 0, exp_ctr = 0;
    JaclVal expv = jacl_map_get(keep[1], jacl_str_new("expected", 8));
    if (!jaclrt_is_nil(expv)) {
      if (!sfs_extract_ver(expv, &exp_src, &exp_ctr))
        JACL_KEEP_RETURN(keep, mux_err("merge", "expected must be a version map"));
      has_exp = 1;
    }
    uint32_t durable = jaclrt_is_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) &&
                       jaclrt_as_bool(jacl_map_get(keep[1], jacl_str_new("durable", 7))) ? 1u : 0u;
    rp = (const uint8_t *)fb_data(keep[2]);
    unir_vat *vat = vat_take();
    int64_t r = jacl_stream_fss[slot]
        ? unir_stream_fs_merge(jacl_stream_fss[slot], rsid, id, rp, rn, tsrc, tctr, has_exp,
                               exp_src, exp_ctr, durable)
        : UNIR_EENDED;
    vat_give();
    if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("merge", r));
    unir_read_reply rep;
    memset(&rep, 0, sizeof rep);
    int64_t got = sfs_wait_read(slot, &rep, &keep[3]);
    if (got < 0) JACL_KEEP_RETURN(keep, mux_code_err("merge", got));
    if (rep.kind == UNIR_READ_REF_HEAD)
      JACL_KEEP_RETURN(keep, sfs_ver_map(rep.version_source, rep.version_counter, rep.epoch, rep.seq));
    if (rep.kind == UNIR_READ_ERROR) JACL_KEEP_RETURN(keep, sfs_err_code("merge", rep.err_code));
    JACL_KEEP_RETURN(keep, mux_err("merge", "unexpected reply"));
  }

  JACL_KEEP_RETURN(keep, mux_err("stream-fs-call", "unknown op"));
}

JaclVal jacl_stream_fs_call(JaclVal sv, JaclVal opv) {
  return jacl_stream_fs_call_arg(sv, opv, JACL_NIL);
}

static void jacl_stream_fs_close_all(void) {
  for (uint32_t i = 0; i < JACL_STREAM_FS_MAX; i++) {
    if (!jacl_stream_fss[i]) continue;
    unir_vat *vat = vat_take();
    unir_stream_fs *f = jacl_stream_fss[i];
    jacl_stream_fss[i] = 0;
    jacl_stream_fs_woken[i] = 0;
    if (f) unir_stream_fs_free(vat, f);
    vat_give();
  }
}

/* =========================================================================
 * Endowed host directory builtins (`unir_mount_{stat,list,read}`, unir#769, jacl_impl#378)
 * ========================================================================= */

static int64_t mount_resolve_dir(JaclVal capv, const char *what, JaclVal *err) {
  int64_t h = -1;
  if (mux_cap_val(capv, &h)) {
    if (h < 0) { *err = mux_err(what, "invalid capability handle"); return -1; }
    return h;
  }
  if (!jaclrt_is_string(capv)) {
    *err = mux_err(what, "capability must be a name string or cap handle");
    return -1;
  }
  char nb[128];
  uint32_t nlen = jacl_str_len(capv);
  if (nlen == 0 || nlen >= sizeof nb) {
    *err = mux_err(what, "capability name length invalid");
    return -1;
  }
  jacl_str_bytes(capv, nb, sizeof nb);
  unir_vat *vat = vat_take();
  h = vat ? unir_endowed(vat, nb, nlen) : UNIR_ENOCAP;
  vat_give();
  if (h < 0) { *err = mux_code_err(what, h); return -1; }
  return h;
}

JaclVal jacl_mount_stat(JaclVal capv, JaclVal pathv) {
  JACL_KEEP(keep, 4);
  keep[0] = capv;
  keep[1] = pathv;
  keep[2] = JACL_NIL;
  keep[3] = JACL_NIL;
  JaclVal err = JACL_NIL;
  int64_t dir = mount_resolve_dir(keep[0], "mount-stat", &err);
  if (dir < 0) JACL_KEEP_RETURN(keep, err);
  const uint8_t *pp = 0;
  uint64_t pn = 0;
  if (!jaclrt_is_nil(keep[1]) && !sfs_extract_bytes(keep[1], &keep[2], &pp, &pn))
    JACL_KEEP_RETURN(keep, mux_err("mount-stat", "path must be a string"));
  uint32_t kind = 0;
  uint64_t size = 0;
  int64_t r = unir_mount_stat(dir, pp ? (const uint8_t *)fb_data(keep[2]) : (const uint8_t *)"",
                              pn, &kind, &size);
  if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("mount-stat", r));
  if (r == 0) JACL_KEEP_RETURN(keep, JACL_NIL);
  keep[3] = jacl_map_empty();
  const char *ks = kind == UNIR_MOUNT_FILE ? "file" : (kind == UNIR_MOUNT_DIR ? "dir" : "other");
  keep[2] = jacl_str_new("kind", 4);
  keep[0] = jacl_str_new(ks, (uint32_t)strlen(ks));
  keep[3] = jacl_map_set(keep[3], keep[2], keep[0]);
  keep[2] = jacl_str_new("size", 4);
  keep[0] = jacl_int_result((int64_t)size);
  keep[3] = jacl_map_set(keep[3], keep[2], keep[0]);
  JACL_KEEP_RETURN(keep, keep[3]);
}

JaclVal jacl_mount_stat_def(JaclVal pathv) {
  JACL_KEEP(k, 2);
  k[0] = pathv;
  k[1] = jacl_str_new("mnt", 3);
  JaclVal r = jacl_mount_stat(k[1], k[0]);
  JACL_KEEP_RETURN(k, r);
}

JaclVal jacl_mount_list(JaclVal capv, JaclVal pathv) {
  JACL_KEEP(keep, 5);
  keep[0] = capv;
  keep[1] = pathv;
  keep[2] = JACL_NIL;
  keep[3] = JACL_NIL;
  keep[4] = JACL_NIL;
  JaclVal err = JACL_NIL;
  int64_t dir = mount_resolve_dir(keep[0], "mount-list", &err);
  if (dir < 0) JACL_KEEP_RETURN(keep, err);
  const uint8_t *pp = 0;
  uint64_t pn = 0;
  if (!jaclrt_is_nil(keep[1]) && !sfs_extract_bytes(keep[1], &keep[2], &pp, &pn))
    JACL_KEEP_RETURN(keep, mux_err("mount-list", "path must be a string"));
  int32_t cap = 4096;
  int64_t n = UNIR_ETOO_SMALL;
  for (;;) {
    keep[3] = fb_alloc_nd(1, 1, &cap);
    const uint8_t *pbytes = pp ? (const uint8_t *)fb_data(keep[2]) : (const uint8_t *)"";
    n = unir_mount_list(dir, pbytes, pn, (uint8_t *)fb_data(keep[3]), (uint64_t)cap);
    if (n != UNIR_ETOO_SMALL) break;
    if (cap >= JACL_MUX_MAX_BUF) JACL_KEEP_RETURN(keep, mux_code_err("mount-list", n));
    cap = cap <= JACL_MUX_MAX_BUF / 2 ? cap * 2 : JACL_MUX_MAX_BUF;
  }
  if (n < 0) JACL_KEEP_RETURN(keep, mux_code_err("mount-list", n));
  keep[4] = jacl_vec_empty();
  int64_t i = 0;
  while (i < n) {
    const uint8_t *b = (const uint8_t *)fb_data(keep[3]);
    int64_t start = i;
    while (i < n && b[i] != 0) i++;
    if (i > start) {
      keep[0] = jacl_str_new((const char *)b + start, (uint32_t)(i - start));
      keep[4] = jacl_vec_push(keep[4], keep[0]);
    }
    i++;
  }
  JACL_KEEP_RETURN(keep, keep[4]);
}

JaclVal jacl_mount_list_def(JaclVal pathv) {
  JACL_KEEP(k, 2);
  k[0] = pathv;
  k[1] = jacl_str_new("mnt", 3);
  JaclVal r = jacl_mount_list(k[1], k[0]);
  JACL_KEEP_RETURN(k, r);
}

JaclVal jacl_mount_list_root(void) {
  JACL_KEEP(k, 2);
  k[0] = jacl_str_new("mnt", 3);
  k[1] = jacl_str_new("", 0);
  JaclVal r = jacl_mount_list(k[0], k[1]);
  JACL_KEEP_RETURN(k, r);
}

JaclVal jacl_mount_read(JaclVal capv, JaclVal pathv) {
  JACL_KEEP(keep, 4);
  keep[0] = capv;
  keep[1] = pathv;
  keep[2] = JACL_NIL;
  keep[3] = JACL_NIL;
  JaclVal err = JACL_NIL;
  int64_t dir = mount_resolve_dir(keep[0], "mount-read", &err);
  if (dir < 0) JACL_KEEP_RETURN(keep, err);
  const uint8_t *pp = 0;
  uint64_t pn = 0;
  if (!sfs_extract_bytes(keep[1], &keep[2], &pp, &pn))
    JACL_KEEP_RETURN(keep, mux_err("mount-read", "path must be a string"));
  uint32_t kind = 0;
  uint64_t sz = 0;
  int64_t st = unir_mount_stat(dir, (const uint8_t *)fb_data(keep[2]), pn, &kind, &sz);
  if (st < 0) JACL_KEEP_RETURN(keep, mux_code_err("mount-read", st));
  if (st == 0) JACL_KEEP_RETURN(keep, mux_code_err("mount-read", UNIR_ENOCAP));
  if (sz > (uint64_t)JACL_MUX_MAX_BUF) JACL_KEEP_RETURN(keep, mux_code_err("mount-read", UNIR_ETOO_LARGE));
  int32_t cap = sz < 64 ? 64 : (int32_t)sz;
  int64_t n = UNIR_ETOO_SMALL;
  for (;;) {
    keep[3] = fb_alloc_nd(1, 1, &cap);
    n = unir_mount_read(dir, (const uint8_t *)fb_data(keep[2]), pn,
                        (uint8_t *)fb_data(keep[3]), (uint64_t)cap);
    if (n != UNIR_ETOO_SMALL) break;
    if (cap >= JACL_MUX_MAX_BUF) JACL_KEEP_RETURN(keep, mux_code_err("mount-read", n));
    cap = cap <= JACL_MUX_MAX_BUF / 2 ? cap * 2 : JACL_MUX_MAX_BUF;
  }
  if (n < 0) JACL_KEEP_RETURN(keep, mux_code_err("mount-read", n));
  JaclVal out = jacl_str_new((const char *)fb_data(keep[3]), (uint32_t)n);
  JACL_KEEP_RETURN(keep, out);
}

JaclVal jacl_mount_read_def(JaclVal pathv) {
  JACL_KEEP(k, 2);
  k[0] = pathv;
  k[1] = jacl_str_new("mnt", 3);
  JaclVal r = jacl_mount_read(k[1], k[0]);
  JACL_KEEP_RETURN(k, r);
}
