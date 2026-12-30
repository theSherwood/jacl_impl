/* transcript_unir.c — the transcript (theSherwood/unir decisions 100, 107 and 117; #204). Included
 * by chan.c with the unir backend, after value.c and service_unir.c.
 *
 * A shell writes what its jobs show into a transcript: a store document of blocks, each headed by
 * its command and job, which every renderer reads and draws by type (unir spec §15). The writer
 * is unir's, behind its C ABI, so nothing here encodes a record:
 *
 *   [transcript NAME T L]            a writer of the transcript at ref T, its typed line at ref
 *                                    L, over a session with the store granted as NAME; an integer
 *                                    handle, or an error
 *   [transcript-line T TEXT]         sets the typed line, committed at once
 *   [transcript-block T CMD JOB S]   opens a block for job JOB, which CMD started, of values of
 *                                    schema S (from [schema DESC]), or of this runtime's own
 *                                    values when S is nil; its index
 *   [transcript-output T CMD JOB]    opens a block for a job's output, text; its index
 *   [transcript-push T B V]          adds V to block B, converted by structure to its schema (a
 *                                    live block's replaces the last)
 *   [transcript-write T B TEXT]      appends TEXT to output block B
 *   [transcript-end T B]             ends block B, complete
 *   [transcript-flush T]             commits what was queued as one version
 *   [transcript-job T CMD JOB]       a place in the transcript for job JOB, which CMD started:
 *                                    a task whose `$ctx.out` is it writes its output there (see
 *                                    "A job's output" below); an integer handle, or an error
 *   [transcript-job-end S COMPLETE]  ends job S's place, its last block complete (COMPLETE true)
 *                                    or cancelled; how many blocks the job opened
 *   [transcript-pick T B V]          the name of reference V of block B, a block of references;
 *                                    nil if there is none (see "References" below)
 *   [schema DESC]                    the schema DESC describes: a connection schema, written as
 *                                    unir's meta-schema has it (`types`, each "text", "u64",
 *                                    [map "struct" [map "name" N "fields" [vec [map "name" F
 *                                    "type" I] …]]] …, and `substreams`, each [map "name" N
 *                                    "type" I "profile" P]); an integer handle, or an error. A
 *                                    block's values are messages of its entry 0, and a profile of
 *                                    3 (latest-wins) makes the block live. [schema "link"] is
 *                                    unir's link document, whose values are references: a
 *                                    renderer draws each as its name, underlined, and a person
 *                                    can activate it (unir decision 106).
 *
 * Each call that fails returns an error value and leaves the transcript as it was. A call that
 * waits for the store parks its fiber, so a transcript is one call at a time: another fiber's call
 * meanwhile waits its turn, since a shell's jobs write while the shell reads keys and flushes. A
 * job's output is committed whenever 32 KiB of it is waiting, so the writer never holds more. */

#define JACL_TRANSCRIPTS 2u
#define JACL_SCHEMAS 64u
/* The transcript's session, as unir's root wires it (decision 107): requests in 64 KB frames, so a
 * commit carries as much of a job's output; replies as the store vat's other sessions'. */
#define JACL_TRANSCRIPT_FRAMES 4u
#define JACL_TRANSCRIPT_SLOT 65536u
/* The largest value a block takes, as a message of its schema. */
#define JACL_TRANSCRIPT_VALUE 16384u
/* Output written and not yet committed, at most. */
#define JACL_TRANSCRIPT_PENDING 32768u

/* A reference a block holds (see "References" below): its block, and its name. */
typedef struct {
  uint32_t block, len;
  char *name;
} JaclRef;

typedef struct {
  unir_transcript *t;
  int32_t busy;       /* 1 while a call is in flight (cas32) */
  uint32_t pending;   /* output bytes written since the last flush */
  /* Each block's schema: an index into jacl_schemas, or -1 for this runtime's own values. */
  int8_t *schema;
  uint32_t blocks, cap;
  /* The references written, in order. */
  JaclRef *refs;
  uint32_t nrefs, refcap;
} JaclTranscript;

static JaclTranscript jacl_transcripts[JACL_TRANSCRIPTS];
static unir_schema *jacl_schemas[JACL_SCHEMAS];
/* [schema "link"]'s slot in jacl_schemas, once made. */
static int32_t jacl_link_slot = -1;

static JaclTranscript *transcript_of(JaclVal t) {
  int32_t i = jacl_cap_slot(t, JACL_CAP_TRANSCRIPT);
  return i >= 0 && (uint32_t)i < JACL_TRANSCRIPTS && jacl_transcripts[i].t ? &jacl_transcripts[i] : 0;
}

/* Takes `x` for one call (transcript_done releases it), parking while another fiber's call holds
 * it, until the release wakes it: a call holds it only while the store answers. */
static void transcript_wait(JaclTranscript *x) {
  while (__vm_atomic_cas32(&x->busy, 0, 1) != 0) {
    jacl_ctl_point();                              /* a waiting job can be cancelled or suspended */
    jacl_sched_wait_word(&x->busy, 1, 1);
  }
}

/* The open transcript `t`, taken for one call (transcript_done releases it); 0 with `*err` set
 * if it is not one. */
static JaclTranscript *transcript_take(JaclVal t, const char *what, JaclVal *err) {
  JaclTranscript *x = transcript_of(t);
  if (x) {
    transcript_wait(x);
    return x;
  }
  static char msg[64];
  uint32_t n = 0;
  for (const char *p = what; *p && n < 32; p++) msg[n++] = *p;
  for (const char *p = ": not an open transcript"; *p && n < sizeof msg - 1; p++) msg[n++] = *p;
  msg[n] = 0;
  *err = chan_err(msg);
  return 0;
}

/* Gives `x` back after a call, waking a fiber that waits its turn. */
static JaclVal transcript_give(JaclTranscript *x, JaclVal r) {
  __vm_atomic_store32(&x->busy, 0);
  jacl_sched_wake_word(&x->busy, 0);
  return r;
}

/* Gives `x` back after a call that wrote to it, waking also a fiber waiting for a service's next
 * event (vat_stir): a shell commits what a job wrote (#219). */
static JaclVal transcript_done(JaclTranscript *x, JaclVal r) {
  (void)transcript_give(x, r);
  vat_stir();
  return r;
}

/* The string `v` copied into `buf` (NUL-terminated); its length, or -1 if it is not a string or
 * does not fit. */
static int64_t transcript_str(JaclVal v, char *buf, uint32_t cap) {
  if (!jaclrt_is_string(v)) return -1;
  uint32_t n = jacl_str_len(v);
  if (n >= cap) return -1;
  jacl_str_bytes(v, buf, cap);
  return n;
}

static JaclVal transcript_err(const char *what, int64_t r) {
  static char msg[112];
  const char *why = r == UNIR_EMISMATCH ? ": the value does not fit the block's schema"
                  : r == UNIR_EINVALID ? ": refused"
                  : r == UNIR_EENDED ? ": the store is gone"
                  : ": the store failed";
  uint32_t n = 0;
  for (const char *p = what; *p && n < 48; p++) msg[n++] = *p;
  for (const char *p = why; *p && n < sizeof msg - 1; p++) msg[n++] = *p;
  msg[n] = 0;
  return chan_err(msg);
}

/* [schema DESC] */
JaclVal jacl_schema(JaclVal desc) {
  int32_t slot = -1;
  for (uint32_t i = 0; i < JACL_SCHEMAS && slot < 0; i++)
    if (!jacl_schemas[i]) slot = (int32_t)i;
  /* A name: unir's own schema by that name, one slot however often it is asked for. */
  if (jaclrt_is_string(desc)) {
    char nb[8];
    if (transcript_str(desc, nb, sizeof nb) != 4 || nb[0] != 'l' || nb[1] != 'i' || nb[2] != 'n' ||
        nb[3] != 'k')
      return chan_err("schema: no schema by that name");
    if (jacl_link_slot >= 0) return jacl_cap_new(JACL_CAP_SCHEMA, jacl_link_slot, "link", 4);
    if (slot < 0) return chan_err("schema: too many");
    unir_schema *s = unir_schema_link();
    if (!s) return chan_err("schema: unavailable");
    jacl_schemas[slot] = s;
    jacl_link_slot = slot;
    return jacl_cap_new(JACL_CAP_SCHEMA, slot, "link", 4);
  }
  if (jaclrt_type_index(desc) == 0x1E && fb_ndims(desc) == 1 && fb_esize(fb_code(desc)) == 1) {
    if (slot < 0) return chan_err("schema: too many");
    unir_schema *s = unir_schema_new((const uint8_t *)fb_data(desc), (uint64_t)fb_outer(desc));
    if (!s) return chan_err("schema: not a valid canonical connection schema");
    jacl_schemas[slot] = s;
    return jaclrt_i32(slot);
  }
  static uint8_t buf[JACL_TRANSCRIPT_VALUE];
  JaclVal err = JACL_NIL;
  uint64_t n = jv_encode_into(desc, buf, sizeof buf, &err);
  if (!n) return err;
  if (slot < 0) return chan_err("schema: too many");
  unir_schema *s = unir_schema_from_value(jv_schema(), buf, n);
  if (!s) return chan_err("schema: not a valid connection schema");
  jacl_schemas[slot] = s;
  /* Extract root struct/sum name for a friendly label (#<schema Foo>), falling back to "". */
  char lbl[64];
  uint32_t llen = 0;
  if (jaclrt_type_index(desc) == 0x07) {
    JaclVal types = jacl_map_get(desc, jacl_str_new("types", 5));
    if (jaclrt_type_index(types) == 0x06 && jacl_vec_count(types) > 0) {
      JaclVal t0 = jacl_vec_get(types, 0);
      if (jaclrt_type_index(t0) == 0x07) {
        JaclVal def = jacl_map_get(t0, jacl_str_new("Struct", 6));
        if (jaclrt_is_error(def) || jaclrt_is_nil(def))
          def = jacl_map_get(t0, jacl_str_new("Sum", 3));
        if (jaclrt_type_index(def) == 0x07) {
          JaclVal nm = jacl_map_get(def, jacl_str_new("name", 4));
          if (jaclrt_is_string(nm)) {
            uint32_t nl = jacl_str_len(nm);
            if (nl < sizeof lbl) {
              jacl_str_bytes(nm, lbl, sizeof lbl);
              llen = nl;
            }
          }
        }
      }
    }
  }
  return jacl_cap_new(JACL_CAP_SCHEMA, slot, lbl, llen);
}

/* [service-schema S NAME]: the schema of open service S's catalog entry NAME alone, the service's
 * types with that entry as entry 0, so a block can show what the entry carries typed as the service
 * sent it, as a shell shows a subscription's events (theSherwood/unir decision #282.5). */
JaclVal jacl_service_schema(JaclVal svc, JaclVal name) {
  unir_service *s = service_of(svc);
  if (!s) return chan_err("service-schema: not an open service");
  char nb[128];
  int64_t nl = transcript_str(name, nb, sizeof nb);
  if (nl < 0) return chan_err("service-schema: the entry's name is not a string");
  int32_t slot = -1;
  for (uint32_t i = 0; i < JACL_SCHEMAS && slot < 0; i++)
    if (!jacl_schemas[i]) slot = (int32_t)i;
  if (slot < 0) return chan_err("service-schema: too many");
  unir_vat *vat = vat_take();
  unir_schema *sch = unir_service_schema(s, (const uint8_t *)nb, (uint64_t)nl);
  vat_give();
  if (!sch) return chan_err("service-schema: the service has no entry by that name");
  jacl_schemas[slot] = sch;
  return jacl_cap_new(JACL_CAP_SCHEMA, slot, nb, (uint32_t)nl);
}

/* [schema-info H]: reflects the ConnectionSchema of an open service or schema capability
 * as a plain JACL map (`[map "types" ... "substreams" ...]`) using unir_service_describe /
 * unir_schema_describe (unir#798, jacl_impl#370). */
JaclVal jacl_schema_info(JaclVal handle) {
  int32_t kind = jacl_cap_kind(handle);
  int64_t r = UNIR_EINVALID;
  unir_service *svc = 0;
  const unir_schema *sch = 0;
  if (kind == JACL_CAP_SERVICE) {
    svc = service_of(handle);
    if (!svc) return chan_err("schema-info: not an open service");
    r = unir_service_describe(svc, 0, 0);
  } else if (kind == JACL_CAP_SCHEMA) {
    int32_t k = jacl_cap_slot(handle, JACL_CAP_SCHEMA);
    if (k < 0 || (uint32_t)k >= JACL_SCHEMAS || !jacl_schemas[k])
      return chan_err("schema-info: not an open schema");
    sch = jacl_schemas[k];
    r = unir_schema_describe(jv_schema(), sch, 0, 0);
  } else {
    return chan_err("schema-info: expected an open service or schema capability");
  }
  if (r <= 0) return chan_err("schema-info: failed to describe schema");
  int32_t cap = (int32_t)r;
  JACL_KEEP(keep, 1);
  keep[0] = fb_alloc_nd(1, 1, &cap);
  uint8_t *b = (uint8_t *)fb_data(keep[0]);
  int64_t r2 = svc ? unir_service_describe(svc, b, (uint64_t)r)
                   : unir_schema_describe(jv_schema(), sch, b, (uint64_t)r);
  if (r2 != r) JACL_KEEP_RETURN(keep, chan_err("schema-info: describe size mismatch"));
  JACL_KEEP_RETURN(keep, jv_decode(b, (uint64_t)r));
}

/* [transcript NAME T L] */
JaclVal jacl_transcript(JaclVal name, JaclVal transcript, JaclVal line) {
  char nb[128], tb[256], lb[256];
  int64_t nl = transcript_str(name, nb, sizeof nb), tl = transcript_str(transcript, tb, sizeof tb),
          ll = transcript_str(line, lb, sizeof lb);
  if (nl < 0 || tl < 0 || ll < 0) return chan_err("transcript: the names are not strings");
  int64_t st = UNIR_EINVALID;
  int32_t slot = -1;
  /* As a service's session is opened: the store is running, so its offer comes at once. */
  unir_vat *vat = vat_take();
  for (uint32_t i = 0; i < JACL_TRANSCRIPTS && slot < 0; i++)
    if (!jacl_transcripts[i].t) slot = (int32_t)i;
  unir_transcript *t = vat && slot >= 0
      ? unir_transcript_open(vat, (const uint8_t *)nb, (uint64_t)nl, JACL_TRANSCRIPT_FRAMES,
                             JACL_TRANSCRIPT_SLOT, JACL_SERVICE_FRAMES, JACL_SERVICE_SLOT,
                             (const uint8_t *)tb, (uint64_t)tl, (const uint8_t *)lb, (uint64_t)ll,
                             &st)
      : 0;
  if (t) jacl_transcripts[slot] = (JaclTranscript){.t = t};
  vat_give();
  if (t) return jacl_cap_new(JACL_CAP_TRANSCRIPT, slot, nb, (uint32_t)nl);
  if (slot < 0) return chan_err("transcript: too many open");
  return chan_err(st == UNIR_ENOCAP ? "transcript: no store granted by that name"
                                    : "transcript: the store did not connect");
}

/* [transcript-line T TEXT] */
JaclVal jacl_transcript_line(JaclVal t, JaclVal text) {
  if (!jaclrt_is_string(text)) return chan_err("transcript-line: the line is not a string");
  uint32_t n = jacl_str_len(text);
  int32_t cap = (int32_t)n + 1;
  JACL_KEEP(keep, 2);
  keep[1] = text;
  keep[0] = fb_alloc_nd(1, 1, &cap);
  char *b = (char *)fb_data(keep[0]);
  jacl_str_bytes(keep[1], b, (uint32_t)cap);
  JaclVal err = JACL_NIL;
  JaclTranscript *x = transcript_take(t, "transcript-line", &err);
  if (!x) JACL_KEEP_RETURN(keep, err);
  unir_vat *vat = vat_take();
  int64_t r = unir_transcript_line(vat, x->t, (const uint8_t *)b, n);
  vat_give();
  JACL_KEEP_RETURN(keep, transcript_done(x, r < 0 ? transcript_err("transcript-line", r) : JACL_NIL));
}

/* [transcript-line-full T TEXT CURSOR STYLES HINT]
 * Sets the typed line with cursor byte offset (#250), syntax highlight spans (#231: flat vec of
 * 5 ints [start, len, fg, bg, style] per span, or nil), and optional completion hint (#239: map
 * {"start", "len", "selected", "candidates": vec<string>}, or nil). */
static JaclVal transcript_line_full_impl(JaclVal t, JaclVal text, JaclVal cursor, JaclVal styles,
                                         JaclVal hint, JaclVal overlay) {
  int64_t cur = 0;
  if (!jaclrt_is_string(text)) return chan_err("transcript-line-full: the line is not a string");
  if (!jacl_int_val_checked(cursor, &cur) || cur < 0)
    return chan_err("transcript-line-full: cursor must be a non-negative integer");
  JACL_KEEP(keep, 6);
  keep[0] = text;
  keep[1] = styles;
  keep[2] = hint;
  keep[4] = JACL_NIL;
  keep[5] = overlay;
  uint32_t n = jacl_str_len(keep[0]);
  int32_t cap = (int32_t)n + 1;
  keep[3] = fb_alloc_nd(1, 1, &cap);
  char *b = (char *)fb_data(keep[3]);
  jacl_str_bytes(keep[0], b, (uint32_t)cap);

  unir_line_style sbuf[256];
  uint64_t sn = 0;
  if (!jaclrt_is_nil(keep[1]) && jaclrt_type_index(keep[1]) == 0x06) {
    int32_t vlen = jaclrt_as_i32(jacl_len(keep[1]));
    for (int32_t i = 0; i + 4 < vlen && sn < 256; i += 5) {
      int64_t st = 0, ln = 0, fg = 0, bg = 0, sty = 0;
      if (jacl_int_val_checked(jacl_vec_get_at(keep[1], jaclrt_i32(i)), &st) &&
          jacl_int_val_checked(jacl_vec_get_at(keep[1], jaclrt_i32(i + 1)), &ln) &&
          jacl_int_val_checked(jacl_vec_get_at(keep[1], jaclrt_i32(i + 2)), &fg) &&
          jacl_int_val_checked(jacl_vec_get_at(keep[1], jaclrt_i32(i + 3)), &bg) &&
          jacl_int_val_checked(jacl_vec_get_at(keep[1], jaclrt_i32(i + 4)), &sty) &&
          st >= 0 && ln > 0) {
        sbuf[sn++] = (unir_line_style){
            .start = (uint32_t)st,
            .len = (uint32_t)ln,
            .fg = (uint32_t)fg,
            .bg = (uint32_t)bg,
            .style = (uint32_t)sty,
        };
      }
    }
  }

  uint64_t h_start = 0, h_len = 0, h_sel = 0;
  static char cbuf[8192];
  uint64_t clen = 0;
  if (!jaclrt_is_nil(keep[2]) && jaclrt_type_index(keep[2]) == 0x07) {
    int64_t iv = 0;
    if (jacl_int_val_checked(jacl_map_get(keep[2], jacl_str_new("start", 5)), &iv) && iv >= 0)
      h_start = (uint64_t)iv;
    if (jacl_int_val_checked(jacl_map_get(keep[2], jacl_str_new("len", 3)), &iv) && iv >= 0)
      h_len = (uint64_t)iv;
    if (jacl_int_val_checked(jacl_map_get(keep[2], jacl_str_new("selected", 8)), &iv) && iv >= 0)
      h_sel = (uint64_t)iv;
    keep[4] = jacl_map_get(keep[2], jacl_str_new("candidates", 10));
    if (jaclrt_type_index(keep[4]) == 0x06) {
      int32_t nc = jaclrt_as_i32(jacl_len(keep[4]));
      for (int32_t i = 0; i < nc; i++) {
        JaclVal item = jacl_vec_get_at(keep[4], jaclrt_i32(i));
        if (!jaclrt_is_string(item)) continue;
        uint32_t ilen = jacl_str_len(item);
        if (ilen == 0) continue;
        if (clen + (clen ? 1 : 0) + ilen + 1 > sizeof cbuf) break;
        if (clen) cbuf[clen++] = '\n';
        jacl_str_bytes(item, cbuf + clen, ilen + 1);
        clen += ilen;
      }
    }
  }

  /* Optional right-aligned diagnostic/status overlay (#372, unir#798): string or
   * [map "text" <str> "fg" <u32> "bg" <u32> "style" <u32>]. */
  char ov_buf[256];
  uint64_t ov_len = 0;
  uint32_t ov_fg = UNIR_COLOR_SLOT(1);
  uint32_t ov_bg = 0;
  uint32_t ov_sty = UNIR_STYLE_FAINT;
  if (jaclrt_is_string(keep[5])) {
    int64_t tl = transcript_str(keep[5], ov_buf, sizeof ov_buf);
    if (tl > 0) ov_len = (uint64_t)tl;
  } else if (jaclrt_type_index(keep[5]) == 0x07) {
    JaclVal tv = jacl_map_get(keep[5], jacl_str_new("text", 4));
    if (jaclrt_is_string(tv)) {
      int64_t tl = transcript_str(tv, ov_buf, sizeof ov_buf);
      if (tl > 0) ov_len = (uint64_t)tl;
    }
    int64_t iv = 0;
    if (jacl_int_val_checked(jacl_map_get(keep[5], jacl_str_new("fg", 2)), &iv) && iv >= 0)
      ov_fg = (uint32_t)iv;
    if (jacl_int_val_checked(jacl_map_get(keep[5], jacl_str_new("bg", 2)), &iv) && iv >= 0)
      ov_bg = (uint32_t)iv;
    if (jacl_int_val_checked(jacl_map_get(keep[5], jacl_str_new("style", 5)), &iv) && iv >= 0)
      ov_sty = (uint32_t)iv;
  }

  JaclVal err = JACL_NIL;
  JaclTranscript *x = transcript_take(t, "transcript-line-full", &err);
  if (!x) JACL_KEEP_RETURN(keep, err);
  unir_line_overlay ov = {
      .text = (const uint8_t *)ov_buf,
      .len = ov_len,
      .fg = ov_fg,
      .bg = ov_bg,
      .style = ov_sty,
  };
  unir_vat *vat = vat_take();
  int64_t r = unir_transcript_line_full_overlay(
      vat, x->t, (const uint8_t *)b, n, (uint64_t)cur, sbuf, sn, h_start, h_len, h_sel,
      (const uint8_t *)cbuf, clen, ov_len > 0 ? &ov : 0);
  vat_give();
  JACL_KEEP_RETURN(keep,
                   transcript_done(x, r < 0 ? transcript_err("transcript-line-full", r) : JACL_NIL));
}

JaclVal jacl_transcript_line_full(JaclVal t, JaclVal text, JaclVal cursor, JaclVal styles,
                                  JaclVal hint) {
  return transcript_line_full_impl(t, text, cursor, styles, hint, JACL_NIL);
}

JaclVal jacl_transcript_line_full_overlay(JaclVal t, JaclVal text, JaclVal cursor, JaclVal styles,
                                          JaclVal hint, JaclVal overlay) {
  return transcript_line_full_impl(t, text, cursor, styles, hint, overlay);
}

/* [transcript-overlay T BLOCK TEXT FG BG STYLE] (#240) */
JaclVal jacl_transcript_overlay(JaclVal t, JaclVal block, JaclVal text, JaclVal fg, JaclVal bg,
                                JaclVal style) {
  int64_t blk = -1, fgc = 0, bgc = 0, sty = 0;
  if (!jacl_int_val_checked(block, &blk) || blk < 0 || !jaclrt_is_string(text) ||
      !jacl_int_val_checked(fg, &fgc) || !jacl_int_val_checked(bg, &bgc) ||
      !jacl_int_val_checked(style, &sty))
    return chan_err("transcript-overlay: invalid arguments");
  char tb[256];
  int64_t tl = transcript_str(text, tb, sizeof tb);
  if (tl < 0) return chan_err("transcript-overlay: overlay text too long");
  JaclVal err = JACL_NIL;
  JaclTranscript *x = transcript_take(t, "transcript-overlay", &err);
  if (!x) return err;
  int64_t r = unir_transcript_overlay(x->t, (uint64_t)blk, (const uint8_t *)tb, (uint64_t)tl,
                                      (uint32_t)fgc, (uint32_t)bgc, (uint32_t)sty);
  return transcript_done(x, r < 0 ? transcript_err("transcript-overlay", r) : JACL_NIL);
}

/* Records block `b`'s schema, growing the table as blocks come. */
static int transcript_note(JaclTranscript *x, int64_t b, int8_t schema) {
  if ((uint64_t)b != x->blocks) return 0;
  if (x->blocks == x->cap) {
    uint32_t cap = x->cap ? x->cap * 2 : 64;
    int8_t *s = (int8_t *)unir_host_alloc(cap, 1);
    if (!s) return 0;
    for (uint32_t i = 0; i < x->blocks; i++) s[i] = x->schema[i];
    if (x->schema) unir_host_free(x->schema, x->cap, 1);
    x->schema = s;
    x->cap = cap;
  }
  x->schema[x->blocks++] = schema;
  return 1;
}

/* ---- References (unir decision 106) ----
 * A value of the link document's is a reference: a name a job's output gives what the shell
 * granted it. The writer keeps no values, so the transcript keeps each reference's name as it is
 * written, for the shell to resolve an activation (`pane.usc`'s Pick: a block's place among the
 * transcript's, and the value's within it) to the name it designates. A pipeline's references,
 * forwarded without decoding, are not kept. */

/* Keeps `v`'s name as block `b`'s next reference: a map's "name", or a list's first value. A
 * value with no name, or no memory for it, is not kept. Under the transcript's turn. */
static void transcript_ref(JaclTranscript *x, int64_t b, JaclVal v) {
  JaclVal name = jaclrt_type_index(v) == 0x07 ? jacl_map_get(v, jacl_str_new("name", 4))
               : jaclrt_type_index(v) == 0x06 && jacl_vec_count(v) > 0 ? jacl_vec_get(v, 0)
               : JACL_NIL;
  char nb[1024];
  int64_t n = transcript_str(name, nb, sizeof nb);
  if (n < 0) return;
  if (x->nrefs == x->refcap) {
    uint32_t cap = x->refcap ? x->refcap * 2 : 16;
    JaclRef *r = (JaclRef *)unir_host_alloc((uint64_t)cap * sizeof *r, 8);
    if (!r) return;
    for (uint32_t i = 0; i < x->nrefs; i++) r[i] = x->refs[i];
    if (x->refs) unir_host_free(x->refs, (uint64_t)x->refcap * sizeof *r, 8);
    x->refs = r;
    x->refcap = cap;
  }
  char *copy = n ? (char *)unir_host_alloc((uint64_t)n, 1) : 0;
  if (n && !copy) return;
  for (int64_t i = 0; i < n; i++) copy[i] = nb[i];
  x->refs[x->nrefs++] = (JaclRef){(uint32_t)b, (uint32_t)n, copy};
}

/* [transcript-pick T B V] */
JaclVal jacl_transcript_pick(JaclVal t, JaclVal block, JaclVal value) {
  int64_t b, v;
  if (!jacl_int_val_checked(block, &b) || !jacl_int_val_checked(value, &v))
    return chan_err("transcript-pick: a block and a value, each a number");
  JaclVal err = JACL_NIL;
  JaclTranscript *x = transcript_take(t, "transcript-pick", &err);
  if (!x) return err;
  char nb[1024];
  int64_t n = -1;
  for (uint32_t i = 0, seen = 0; i < x->nrefs && n < 0; i++) {
    if ((int64_t)x->refs[i].block != b || (int64_t)seen++ != v) continue;
    n = x->refs[i].len;
    for (int64_t k = 0; k < n; k++) nb[k] = x->refs[i].name[k];
  }
  /* The string is made once the turn is given back: it may collect. */
  (void)transcript_done(x, JACL_NIL);
  return n < 0 ? JACL_NIL : jacl_str_new(nb, (uint32_t)n);
}

/* [transcript-block T CMD JOB S] */
JaclVal jacl_transcript_block(JaclVal t, JaclVal command, JaclVal job, JaclVal schema) {
  char cb[1024];
  int64_t cl = transcript_str(command, cb, sizeof cb);
  if (cl < 0 || !jaclrt_is_i32(job) || jaclrt_as_i32(job) < 0)
    return chan_err("transcript-block: a command and a job number");
  int8_t k = -1;
  const unir_schema *s = jv_schema();
  if (!jaclrt_is_nil(schema)) {
    int32_t i = jacl_cap_slot(schema, JACL_CAP_SCHEMA);
    if (i < 0 || (uint32_t)i >= JACL_SCHEMAS || !jacl_schemas[i])
      return chan_err("transcript-block: not a schema");
    k = (int8_t)i;
    s = jacl_schemas[i];
  }
  JaclVal err = JACL_NIL;
  JaclTranscript *x = transcript_take(t, "transcript-block", &err);
  if (!x) return err;
  int64_t b = unir_transcript_begin(x->t, (const uint8_t *)cb, (uint64_t)cl,
                                    (uint64_t)jaclrt_as_i32(job), s, 0);
  if (b < 0) return transcript_done(x, transcript_err("transcript-block", b));
  if (!transcript_note(x, b, k)) return transcript_done(x, chan_err("transcript-block: out of memory"));
  return transcript_done(x, jaclrt_i32((int32_t)b));
}

/* [transcript-output T CMD JOB] */
JaclVal jacl_transcript_output(JaclVal t, JaclVal command, JaclVal job) {
  char cb[1024];
  int64_t cl = transcript_str(command, cb, sizeof cb);
  if (cl < 0 || !jaclrt_is_i32(job) || jaclrt_as_i32(job) < 0)
    return chan_err("transcript-output: a command and a job number");
  JaclVal err = JACL_NIL;
  JaclTranscript *x = transcript_take(t, "transcript-output", &err);
  if (!x) return err;
  int64_t b = unir_transcript_begin_output(x->t, (const uint8_t *)cb, (uint64_t)cl,
                                           (uint64_t)jaclrt_as_i32(job));
  if (b < 0) return transcript_done(x, transcript_err("transcript-output", b));
  if (!transcript_note(x, b, -1)) return transcript_done(x, chan_err("transcript-output: out of memory"));
  return transcript_done(x, jaclrt_i32((int32_t)b));
}

static int64_t transcript_block_of(JaclTranscript *x, JaclVal b) {
  if (!jaclrt_is_i32(b)) return -1;
  int32_t i = jaclrt_as_i32(b);
  return i >= 0 && (uint32_t)i < x->blocks ? i : -1;
}

/* [transcript-push T B V] */
JaclVal jacl_transcript_push(JaclVal t, JaclVal block, JaclVal v) {
  JaclVal err = JACL_NIL;
  JaclTranscript *x = transcript_take(t, "transcript-push", &err);
  if (!x) return err;
  int64_t b = transcript_block_of(x, block);
  if (b < 0) return transcript_done(x, chan_err("transcript-push: not a block"));
  /* Under the busy flag, which keeps these buffers to one call at a time. */
  static uint8_t value[JACL_TRANSCRIPT_VALUE], msg[JACL_TRANSCRIPT_VALUE];
  uint64_t n = jv_encode_into(v, value, sizeof value, &err);
  if (!n) return transcript_done(x, err);
  const uint8_t *frame = value;
  int8_t k = x->schema[b];
  if (k >= 0) {
    int64_t m = unir_value_message(jv_schema(), value, n, jacl_schemas[k], 0, msg, sizeof msg);
    if (m < 0) return transcript_done(x, transcript_err("transcript-push", m));
    if ((uint64_t)m > sizeof msg)
      return transcript_done(x, chan_err("transcript-push: the value is too large"));
    frame = msg;
    n = (uint64_t)m;
  }
  int64_t r = unir_transcript_push(x->t, (uint64_t)b, frame, n);
  if (r >= 0 && k >= 0 && k == jacl_link_slot) transcript_ref(x, b, v);
  return transcript_done(x, r < 0 ? transcript_err("transcript-push", r) : JACL_NIL);
}

/* Commits what is queued; 0 or an error. */
static int64_t transcript_commit(JaclTranscript *x) {
  unir_vat *vat = vat_take();
  int64_t r = unir_transcript_flush(vat, x->t);
  vat_give();
  if (r >= 0) x->pending = 0;
  return r;
}

/* [transcript-write T B TEXT] */
JaclVal jacl_transcript_write(JaclVal t, JaclVal block, JaclVal text) {
  if (!jaclrt_is_string(text)) return chan_err("transcript-write: the output is not a string");
  uint32_t n = jacl_str_len(text);
  int32_t cap = (int32_t)n + 1;
  JACL_KEEP(keep, 2);
  keep[1] = text;
  keep[0] = fb_alloc_nd(1, 1, &cap);
  char *buf = (char *)fb_data(keep[0]);
  jacl_str_bytes(keep[1], buf, (uint32_t)cap);
  JaclVal err = JACL_NIL;
  JaclTranscript *x = transcript_take(t, "transcript-write", &err);
  if (!x) JACL_KEEP_RETURN(keep, err);
  int64_t b = transcript_block_of(x, block);
  if (b < 0) JACL_KEEP_RETURN(keep, transcript_done(x, chan_err("transcript-write: not a block")));
  /* A part at a time, committing whenever a part's worth waits. */
  int64_t r = 0;
  for (uint32_t done = 0; r >= 0 && done < n;) {
    uint32_t part = n - done;
    if (part > JACL_TRANSCRIPT_PENDING - x->pending) part = JACL_TRANSCRIPT_PENDING - x->pending;
    r = unir_transcript_write(x->t, (uint64_t)b, (const uint8_t *)buf + done, part);
    if (r < 0) break;
    done += part;
    x->pending += part;
    if (x->pending >= JACL_TRANSCRIPT_PENDING) r = transcript_commit(x);
  }
  JACL_KEEP_RETURN(keep, transcript_done(x, r < 0 ? transcript_err("transcript-write", r) : JACL_NIL));
}

/* [transcript-end T B] */
JaclVal jacl_transcript_end(JaclVal t, JaclVal block) {
  JaclVal err = JACL_NIL;
  JaclTranscript *x = transcript_take(t, "transcript-end", &err);
  if (!x) return err;
  int64_t b = transcript_block_of(x, block);
  if (b < 0) return transcript_done(x, chan_err("transcript-end: not a block"));
  int64_t r = unir_transcript_end(x->t, (uint64_t)b, UNIR_ENDED_COMPLETE);
  return transcript_done(x, r < 0 ? transcript_err("transcript-end", r) : JACL_NIL);
}

/* [transcript-flush T] */
JaclVal jacl_transcript_flush(JaclVal t) {
  JaclVal err = JACL_NIL;
  JaclTranscript *x = transcript_take(t, "transcript-flush", &err);
  if (!x) return err;
  int64_t r = transcript_commit(x);
  /* A commit is no write: nothing waits for one, so it stirs nothing. */
  return transcript_give(x, r < 0 ? transcript_err("transcript-flush", r) : JACL_NIL);
}

/* ---- A job's output (#204) ----
 * A shell runs each line as a job, a task whose `$ctx.out` is the job's place in the transcript
 * (`transcript-job`), and what the task outputs goes there rather than to the host stream
 * (pipe_unir.c): into blocks headed by the job's command and number, each opened as output of its
 * kind comes. `print`'s text goes to an output block (decision 107); `emit`'s values to a block of
 * this runtime's values; and a pipeline's output to an output block if it is bytes, else to a
 * block of the schema its last program offered, adopted and forwarded without decoding (decision
 * 117). Output of another kind than the open block's, or a later pipeline's typed output, ends
 * that block and opens the next. A write looks its job up by handle under the transcript's turn,
 * so a task that outlives its job (one its line spawned) writes nowhere once the job has ended. */
#define JACL_JOBS 64u
enum { JOB_TEXT = 1, JOB_VALUES = 2, JOB_ADOPTED = 3 };

typedef struct {
  int32_t used;            /* cas32 */
  uint32_t gen;            /* bumped as the slot is freed, so a stale handle names nothing */
  JaclVal t;               /* the transcript: an integer handle */
  uint32_t job;
  int64_t block;           /* the open block, or -1 */
  int64_t last_block;      /* the most recently opened block, or -1 */
  uint32_t kind;           /* the open block's JOB_* */
  const void *agree;       /* an adopted block's agreement, while its pipeline runs */
  uint32_t entry;          /* an adopted block's catalog entry */
  uint32_t blocks;         /* how many blocks the job opened */
  uint32_t cmd_len;
  char cmd[1024];
} JaclJob;

static JaclJob jacl_jobs[JACL_JOBS];

/* A job's handle: its slot, and the slot's generation above it. */
static JaclJob *job_of_handle(JaclVal s) {
  if (!jaclrt_is_i32(s) || jaclrt_as_i32(s) < 0) return 0;
  uint32_t h = (uint32_t)jaclrt_as_i32(s), i = h % JACL_JOBS;
  JaclJob *j = &jacl_jobs[i];
  return __vm_atomic_load32(&j->used) && j->gen == h / JACL_JOBS ? j : 0;
}

/* Whether the running task's output goes to a job: `$ctx.out` is set, `*s`, the job's handle. */
static int job_named(JaclVal *s) {
  if (jaclrt_is_nil(jacl_ctx_cur)) return 0;
  *s = jacl_map_get(jacl_ctx_cur, jacl_str_new("out", 3));
  return !jaclrt_is_nil(*s);
}

/* Job `s` with its transcript's turn taken (transcript_done releases it); 0 if `s` names no job,
 * as when the job ended while this waited for the turn. */
static JaclJob *job_take(JaclVal s, JaclTranscript **xp) {
  JaclJob *j = job_of_handle(s);
  JaclTranscript *x = j ? transcript_of(j->t) : 0;
  if (!x) return 0;
  transcript_wait(x);
  if (job_of_handle(s) != j) {
    (void)transcript_done(x, JACL_NIL);
    return 0;
  }
  *xp = x;
  return j;
}

/* Job j's block for output of `kind`: the open one if it is of that kind (and, adopted, of that
 * agreement and entry), else the next, which ends the open one. The next is an output block for
 * text, else a block of `schema`'s `entry` (an adopted block's: the agreement's schema). The
 * block, or a UNIR_E* code. Under the transcript's turn. */
static int64_t job_block(JaclTranscript *x, JaclJob *j, uint32_t kind, const unir_schema *schema,
                         const void *agree, uint32_t entry) {
  if (j->block >= 0 && j->kind == kind && j->agree == agree && j->entry == entry) return j->block;
  if (j->block >= 0) (void)unir_transcript_end(x->t, (uint64_t)j->block, UNIR_ENDED_COMPLETE);
  j->block = -1;
  int64_t b;
  if (kind == JOB_TEXT) {
    b = unir_transcript_begin_output(x->t, (const uint8_t *)j->cmd, j->cmd_len, j->job);
  } else if (kind == JOB_ADOPTED) {
    unir_schema *own = unir_agreement_schema((const unir_agreement *)agree);
    b = own ? unir_transcript_begin(x->t, (const uint8_t *)j->cmd, j->cmd_len, j->job, own, entry)
            : UNIR_EINVALID;
    if (own) unir_schema_free(own);
  } else {
    b = unir_transcript_begin(x->t, (const uint8_t *)j->cmd, j->cmd_len, j->job, schema, entry);
  }
  if (b < 0) return b;
  /* Keeps the transcript's count of blocks; the shell names none of a job's to push into. */
  if (!transcript_note(x, b, -1)) return UNIR_EINVALID;
  j->block = b;
  j->last_block = b;
  j->kind = kind;
  j->agree = agree;
  j->entry = entry;
  j->blocks++;
  return b;
}

/* Text `b[0..n)` to job `s`'s output. Like `print`'s, it has no failure to report. */
static void job_write(JaclVal s, const uint8_t *b, uint64_t n) {
  JaclTranscript *x;
  JaclJob *j = job_take(s, &x);
  if (!j) return;
  int64_t r = job_block(x, j, JOB_TEXT, 0, 0, 0);
  /* A part at a time, committing whenever a part's worth waits, as transcript-write does. */
  for (uint64_t done = 0; r >= 0 && done < n;) {
    uint64_t part = n - done;
    if (part > JACL_TRANSCRIPT_PENDING - x->pending) part = JACL_TRANSCRIPT_PENDING - x->pending;
    r = unir_transcript_write(x->t, (uint64_t)j->block, b + done, part);
    if (r < 0) break;
    done += part;
    x->pending += (uint32_t)part;
    if (x->pending >= JACL_TRANSCRIPT_PENDING) r = transcript_commit(x);
  }
  (void)transcript_done(x, JACL_NIL);
}

/* A message of entry `entry` of the schema `agree` adopted, `frame[0..n)`, to job `s`'s output. */
static void job_forward(JaclVal s, const void *agree, uint32_t entry, const uint8_t *frame,
                        uint64_t n) {
  JaclTranscript *x;
  JaclJob *j = job_take(s, &x);
  if (!j) return;
  if (job_block(x, j, JOB_ADOPTED, 0, agree, entry) >= 0)
    (void)unir_transcript_push(x->t, (uint64_t)j->block, frame, n);
  (void)transcript_done(x, JACL_NIL);
}

/* `[emit V]` to job `s`, or `[emit V S]` with S's slot `k` (-1 without): V joins a block of
 * this runtime's values, or of S's entry 0, a live block when that is latest-wins. Values of
 * another schema than the open block's open the next. nil, or an error value. */
static JaclVal job_emit(JaclVal s, JaclVal v, int32_t k) {
  JaclTranscript *x;
  JaclJob *j = job_take(s, &x);
  if (!j) return chan_err("emit: the job has ended");
  static uint8_t value[JACL_TRANSCRIPT_VALUE], msg[JACL_TRANSCRIPT_VALUE];  /* under the turn */
  JaclVal err = JACL_NIL;
  uint64_t n = jv_encode_into(v, value, sizeof value, &err);
  if (!n) return transcript_done(x, err);
  const unir_schema *schema = k >= 0 ? jacl_schemas[k] : jv_schema();
  const uint8_t *frame = value;
  if (k >= 0) {
    int64_t m = unir_value_message(jv_schema(), value, n, schema, 0, msg, sizeof msg);
    if (m < 0) return transcript_done(x, transcript_err("emit", m));
    if ((uint64_t)m > sizeof msg) return transcript_done(x, chan_err("emit: the value is too large"));
    frame = msg;
    n = (uint64_t)m;
  }
  /* The schema is the block's agreement, so values of one schema share a block. */
  int64_t r = job_block(x, j, JOB_VALUES, schema, schema, 0);
  if (r >= 0) r = unir_transcript_push(x->t, (uint64_t)j->block, frame, n);
  if (r >= 0 && k >= 0 && k == jacl_link_slot) transcript_ref(x, j->block, v);
  return transcript_done(x, r < 0 ? transcript_err("emit", r) : JACL_NIL);
}

/* [emit V S]: in a job, V as a value of schema S (see job_emit); elsewhere, an error. */
JaclVal jacl_emit_as(JaclVal v, JaclVal schema) {
  int32_t k = jacl_cap_slot(schema, JACL_CAP_SCHEMA);
  if (k < 0 || (uint32_t)k >= JACL_SCHEMAS || !jacl_schemas[k]) return chan_err("emit: not a schema");
  JaclVal job;
  if (!job_named(&job)) return chan_err("emit: a value of a schema goes only to a job's output");
  return job_emit(job, v, k);
}

/* Ends job `s`'s adopted block, as the pipeline whose output it holds ends: the next pipeline's
 * output, even of the same schema, is a block of its own. */
static void job_pipeline_done(JaclVal s) {
  JaclTranscript *x;
  JaclJob *j = job_take(s, &x);
  if (!j) return;
  if (j->block >= 0 && j->kind == JOB_ADOPTED) {
    (void)unir_transcript_end(x->t, (uint64_t)j->block, UNIR_ENDED_COMPLETE);
    j->block = -1;
    j->agree = 0;
  }
  (void)transcript_done(x, JACL_NIL);
}

/* [transcript-job T CMD JOB] */
JaclVal jacl_transcript_job(JaclVal t, JaclVal command, JaclVal job) {
  if (!transcript_of(t)) return chan_err("transcript-job: not an open transcript");
  if (!jaclrt_is_string(command) || jacl_str_len(command) >= sizeof jacl_jobs[0].cmd ||
      !jaclrt_is_i32(job) || jaclrt_as_i32(job) < 0)
    return chan_err("transcript-job: a command and a job number");
  for (uint32_t i = 0; i < JACL_JOBS; i++) {
    JaclJob *j = &jacl_jobs[i];
    if (__vm_atomic_cas32(&j->used, 0, 1) != 0) continue;
    j->t = t;
    j->job = (uint32_t)jaclrt_as_i32(job);
    j->block = -1;
    j->last_block = -1;
    j->kind = 0;
    j->agree = 0;
    j->entry = 0;
    j->blocks = 0;
    j->cmd_len = (uint32_t)transcript_str(command, j->cmd, sizeof j->cmd);
    return jaclrt_i32((int32_t)(j->gen * JACL_JOBS + i));
  }
  return chan_err("transcript-job: too many jobs");
}

/* [transcript-job-block S]: the last block index opened by job S, or -1 if none yet. */
JaclVal jacl_transcript_job_block(JaclVal s) {
  JaclTranscript *x;
  JaclJob *j = job_take(s, &x);
  if (!j) return chan_err("transcript-job-block: not a job");
  int64_t b = j->last_block;
  return transcript_give(x, jaclrt_i32((int32_t)b));
}

/* [transcript-job-end S COMPLETE] */
JaclVal jacl_transcript_job_end(JaclVal s, JaclVal complete) {
  JaclTranscript *x;
  JaclJob *j = job_take(s, &x);
  if (!j) return chan_err("transcript-job-end: not a job");
  int64_t r = 0;
  if (j->block >= 0)
    r = unir_transcript_end(x->t, (uint64_t)j->block,
                            complete == JACL_FALSE || jaclrt_is_nil(complete) ? UNIR_ENDED_CANCELLED
                                                                             : UNIR_ENDED_COMPLETE);
  uint32_t n = j->blocks;
  j->block = -1;
  j->last_block = -1;
  /* Past 2^31 / JACL_JOBS generations a handle would wrap; a slot is freed far less often. */
  j->gen = (j->gen + 1) % (0x7fffffffu / JACL_JOBS);
  __vm_atomic_store32(&j->used, 0);
  return transcript_done(x, r < 0 ? transcript_err("transcript-job-end", r) : jaclrt_i32((int32_t)n));
}

/* ---- Handlers and full-screen jobs (unir decisions 105, 106, #236.5, #236.7, #236.9) ----
 * What a shell starts beside its transcript, each a child vat from an image it was granted (by
 * the capability's name), with a window of the image's declared memory and FUEL and MEMORY of
 * this vat's budget:
 *
 *   [handler-open IMAGE ARGS TEXT FUEL MEMORY]
 *       a handler for a file: IMAGE run with ARGS (a string's bytes), granted the surface the
 *       session set aside for handlers and sent TEXT as the file, which it shows until a person
 *       closes it. Its child, or an error. The program ends after its handlers.
 *   [legacy-job IMAGE ARGS FUEL MEMORY]
 *       in a job: the legacy adapter, IMAGE run with ARGS, running a POSIX program as the job's
 *       full-screen job, in a region the shell's jobs session gives it (theSherwood/unir#369).
 *       The terminal shows the region over the whole display while the program runs, and the
 *       keys typed go to it, not to the shell. Each screen the adapter reports replaces the last
 *       in the job's live grid block. The adapter's exit status, or an error. Cancelled, it kills
 *       the adapter first.
 *   [full-screen IMAGE ARGS FUEL MEMORY]
 *       in a job: IMAGE run with ARGS as the job's full-screen job, as `legacy-job` runs the
 *       adapter, drawing its own region ([region], job_unir.c; jacl_impl#295). It is given the
 *       clock if the shell holds one, and a session with the store as `store` if the shell holds
 *       a desk for them, `store-jobs` (theSherwood/unir#374, unir#624). Its exit status, or an
 *       error. */
#define JACL_HANDLERS 16u
#define JACL_SCREEN (128u << 10)   /* the largest screen, a message of the grid's */
static int64_t jacl_handlers[JACL_HANDLERS];
static int32_t jacl_nhandlers;   /* slots claimed (cas32) */

/* The capability `name` names, taking the vat (vat_give gives it back); with `*module` set,
 * the vat, or 0 if it holds none by that name (and it is given back). */
static unir_vat *granted(JaclVal name, int64_t *module) {
  char nb[128];
  int64_t n = transcript_str(name, nb, sizeof nb);
  unir_vat *vat = vat_take();
  *module = vat && n >= 0 ? unir_endowed(vat, nb, (uint64_t)n) : UNIR_ENOCAP;
  if (*module >= 0) return vat;
  vat_give();
  return 0;
}

/* [handler-open IMAGE ARGS TEXT FUEL MEMORY] */
JaclVal jacl_handler_open(JaclVal image, JaclVal args, JaclVal text, JaclVal fuel, JaclVal memory) {
  int64_t f, m;
  if (!jaclrt_is_string(args) || !jaclrt_is_string(text) || !jacl_int_val_checked(fuel, &f) ||
      !jacl_int_val_checked(memory, &m) || f < 0 || m < 0)
    return chan_err("handler-open: an image, its arguments and the file as strings, and a budget");
  int32_t slot = -1;
  for (int32_t n = __vm_atomic_load32(&jacl_nhandlers); slot < 0 && n < (int32_t)JACL_HANDLERS;
       n = __vm_atomic_load32(&jacl_nhandlers))
    if (__vm_atomic_cas32(&jacl_nhandlers, n, n + 1) == n) slot = n;
  if (slot < 0) return chan_err("handler-open: too many handlers");
  jacl_handlers[slot] = -1;
  uint32_t al = jacl_str_len(args), tl = jacl_str_len(text);
  int32_t cap = (int32_t)(al + tl + 2);
  JACL_KEEP(keep, 3);
  keep[1] = args;
  keep[2] = text;
  keep[0] = fb_alloc_nd(1, 1, &cap);
  uint8_t *b = (uint8_t *)fb_data(keep[0]);
  jacl_str_bytes(keep[1], (char *)b, al + 1);
  jacl_str_bytes(keep[2], (char *)b + al + 1, tl + 1);
  int64_t module;
  unir_vat *vat = granted(image, &module);
  if (!vat) JACL_KEEP_RETURN(keep, chan_err("handler-open: no image granted by that name"));
  /* It holds the vat until the file is sent: the handler reads it as it starts. */
  int64_t h = unir_handler_open(vat, module, b, al, b + al + 1, tl, JACL_SERVICE_FRAMES,
                                JACL_SERVICE_SLOT, (uint64_t)f, (uint64_t)m);
  vat_give();
  if (h < 0) JACL_KEEP_RETURN(keep, chan_err("handler-open: the handler did not start"));
  jacl_handlers[slot] = h;
  JACL_KEEP_RETURN(keep, jacl_int_result(h));
}

/* The shell's jobs session (unir decision #236.5), opened on first use, under the vat's lock. */
static unir_jobs *jacl_unir_jobs;
/* How long the activator has to answer for a job's region, and how often a runtime that opened
 * no notification looks at a job again: nothing else can wake it. */
#define JACL_JOB_ANSWER_NS 10000000000L
#define JACL_JOB_POLL_NS 50000000L

/* Adds the vat's capability `name`, if it holds one, to `g`, `*n` of them. */
static void job_pass(unir_vat *vat, const char *name, uint32_t len, unir_grant *g, uint64_t *n) {
  int64_t cap = unir_endowed(vat, name, len);
  if (cap >= 0) g[(*n)++] = (unir_grant){name, len, cap};
}

/* A screen, `frame[0..n)`, to job `s`'s live grid block, committed as it comes, so each is a
 * version a renderer draws. 0, or a UNIR_E* code. */
static int64_t job_screen(JaclVal s, const unir_schema *grid, const uint8_t *frame, uint64_t n) {
  JaclTranscript *x;
  JaclJob *j = job_take(s, &x);
  if (!j) return UNIR_EENDED;
  int64_t r = job_block(x, j, JOB_VALUES, grid, grid, 0);
  if (r >= 0) r = unir_transcript_push(x->t, (uint64_t)j->block, frame, n);
  if (r >= 0) r = transcript_commit(x);
  (void)transcript_done(x, JACL_NIL);
  return r < 0 ? r : 0;
}

/* Job `s`'s live grid block, opened once its region is named on the terminal's door, and the
 * shell's typed line cleared then: what the person sees from here on was drawn after that, so
 * what they type is the job's (unir decision #236.10). 0, or a UNIR_E* code. */
static int64_t job_region_named(JaclVal s, const unir_schema *grid) {
  JaclTranscript *x;
  JaclJob *j = job_take(s, &x);
  if (!j) return UNIR_EENDED;
  int64_t r = job_block(x, j, JOB_VALUES, grid, grid, 0);
  if (r >= 0) {
    unir_vat *vat = vat_take();
    r = unir_transcript_line(vat, x->t, (const uint8_t *)"", 0);
    vat_give();
  }
  if (r >= 0) r = transcript_commit(x);
  (void)transcript_done(x, JACL_NIL);
  return r < 0 ? r : 0;
}

/* The shell's desks for its jobs' sessions with the store and mount (theSherwood/unir#374,
 * unir#624), opened on first use if the shell holds them, under the vat's lock. */
static unir_jobs *jacl_unir_store_jobs;
static unir_jobs *jacl_unir_mount_jobs;

/* The line's full-screen job (theSherwood/unir#369): IMAGE run with ARGS in a region the shell's
 * jobs session gives it, granted FUEL and MEMORY. The terminal shows the region over the whole
 * display while it runs, the keys typed go to it, and each screen it reports replaces the last in
 * the job's live grid block. The legacy adapter (`adapter`) is passed the program's terminal; a
 * job that draws its own region, the clock, entropy, optional libc/clipboard caps if the shell
 * holds them, and sessions with the store (`store`) and mount (`mount`) if the shell holds desks
 * for them (`store-jobs`, `mount-jobs`). Both are passed this vat's output. Its exit status, or an
 * error naming `what`. Cancelled, it kills the job first. */
static JaclVal full_screen_job(const char *what, JaclVal image, JaclVal args, JaclVal fuel,
                               JaclVal memory, int adapter) {
  int64_t f, m;
  if (!jaclrt_is_string(args) || !jacl_int_val_checked(fuel, &f) ||
      !jacl_int_val_checked(memory, &m) || f < 0 || m < 0)
    return end_err(what, "an image, its arguments and a budget");
  JaclVal s;
  JaclJob *named;
  if (!job_named(&s) || !(named = job_of_handle(s))) return end_err(what, "only in a job");
  uint32_t id = named->job;   /* the region's id: the job's number */
  static unir_schema *grid;
  if (!grid) grid = unir_schema_grid();
  char ab[1024];
  int64_t al = transcript_str(args, ab, sizeof ab), module;
  int32_t cap = (int32_t)JACL_SCREEN;
  JACL_KEEP(keep, 3);
  keep[1] = image;
  keep[2] = s;
  keep[0] = fb_alloc_nd(1, 1, &cap);
  uint8_t *screen = (uint8_t *)fb_data(keep[0]);
  unir_vat *vat = al >= 0 && grid ? granted(keep[1], &module) : 0;
  if (!vat) JACL_KEEP_RETURN(keep, end_err(what, "no image granted by that name"));
  int64_t st = 0;
  if (!jacl_unir_jobs) jacl_unir_jobs = unir_jobs_open(vat, "jobs", 4, &st);
  unir_jobs *jobs = jacl_unir_jobs;
  unir_grant g[7];
  uint64_t gn = 0;
  unir_job_session session[2];
  uint64_t sn = 0;
  if (jobs) {
    job_pass(vat, "stdout", 6, g, &gn);
    if (adapter) {
      job_pass(vat, "pty", 3, g, &gn);
      job_pass(vat, "pty.bell", 8, g, &gn);
    } else {
      job_pass(vat, "clock", 5, g, &gn);
      job_pass(vat, "entropy", 7, g, &gn);
      job_pass(vat, "stdin", 5, g, &gn);
      job_pass(vat, "stderr", 6, g, &gn);
      job_pass(vat, "exit", 4, g, &gn);
      job_pass(vat, "clipboard", 9, g, &gn);
      if (!jacl_unir_store_jobs) jacl_unir_store_jobs = unir_jobs_open(vat, "store-jobs", 10, &st);
      if (jacl_unir_store_jobs)
        session[sn++] = (unir_job_session){jacl_unir_store_jobs, "store", 5, 0, 0};
      if (!jacl_unir_mount_jobs) jacl_unir_mount_jobs = unir_jobs_open(vat, "mount-jobs", 10, &st);
      if (jacl_unir_mount_jobs)
        session[sn++] = (unir_job_session){jacl_unir_mount_jobs, "mount", 5, 0, 0};
    }
  }
  /* It holds the vat until the activator has answered and the job is spawned. */
  unir_job *job = jobs ? unir_job_open(vat, jobs, id, module, (const uint8_t *)ab, (uint64_t)al, g,
                                       gn, session, sn, (uint64_t)f, (uint64_t)m,
                                       JACL_JOB_ANSWER_NS, &st)
                       : 0;
  vat_give();
  if (!jobs) JACL_KEEP_RETURN(keep, end_err(what, "no jobs session granted as `jobs`"));
  if (!job) JACL_KEEP_RETURN(keep, end_err(what, "the job's region did not open"));
  int64_t failed = job_region_named(keep[2], grid);
  int woken = jacl_unir_note != 0;
  while (!failed) {
    int ctl = jacl_ctl_pending();
    if (ctl & JACL_CTL_CANCEL) {
      vat = vat_take();
      (void)unir_job_kill(vat, job);
      (void)unir_job_close(vat, jobs, job);
      vat_give();
      JACL_KEEP_END(keep);
      jacl_ctl_point();   /* does not return */
    }
    if (ctl) jacl_ctl_point();   /* stopped, until resumed */
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    vat = vat_take();
    int64_t n = unir_job_next(vat, jobs, job, 0);
    int64_t armed = n == 0 && woken ? unir_job_arm(vat, jobs, job) : 0;
    vat_give();
    if (n == UNIR_EENDED) break;
    if (n > 0) {
      n = unir_job_screen(job, screen, JACL_SCREEN);
      if (n > 0) n = job_screen(keep[2], grid, screen, (uint64_t)n);
      if (n < 0) failed = n;
      continue;
    }
    if (n < 0 || armed < 0) {
      failed = n < 0 ? n : armed;
      break;
    }
    /* Armed, it waits as long as it takes on the vat's notification, holding no vat (#242): the
     * job's report, the jobs session and the job's end signal it, the end whether the job
     * reported or not (unir#432). Without the notification it polls every JACL_JOB_POLL_NS. */
    if (armed > 0 || !woken)
      (void)vat_await(seen, woken ? -1 : JACL_JOB_POLL_NS);
    if (armed > 0) {
      vat = vat_take();
      (void)unir_job_disarm(vat, jobs, job);
      vat_give();
    }
  }
  vat = vat_take();
  st = unir_job_close(vat, jobs, job);
  vat_give();
  if (failed) JACL_KEEP_RETURN(keep, end_err(what, "the job failed"));
  JACL_KEEP_RETURN(keep, jacl_int_result(st));
}

/* [legacy-job IMAGE ARGS FUEL MEMORY] */
JaclVal jacl_legacy_job(JaclVal image, JaclVal args, JaclVal fuel, JaclVal memory) {
  return full_screen_job("legacy-job", image, args, fuel, memory, 1);
}

/* [full-screen IMAGE ARGS FUEL MEMORY] */
JaclVal jacl_full_screen(JaclVal image, JaclVal args, JaclVal fuel, JaclVal memory) {
  return full_screen_job("full-screen", image, args, fuel, memory, 0);
}

/* At exit, once the pane is closed: a handler ends when a person closes it, and this vat after
 * its handlers. */
static void jacl_handlers_join(void) {
  int32_t n = __vm_atomic_load32(&jacl_nhandlers);
  for (int32_t i = 0; i < n && i < (int32_t)JACL_HANDLERS; i++) {
    if (jacl_handlers[i] < 0) continue;
    unir_vat *vat = vat_take();
    (void)unir_join(vat, jacl_handlers[i]);
    vat_give();
  }
  __vm_atomic_store32(&jacl_nhandlers, 0);
}

/* At exit: close the transcripts still open. What was not flushed is lost, as a program's
 * unflushed output is. */
static void jacl_transcripts_close(void) {
  for (uint32_t i = 0; i < JACL_TRANSCRIPTS; i++) {
    JaclTranscript *x = &jacl_transcripts[i];
    if (!x->t) continue;
    unir_vat *vat = vat_take();
    unir_transcript_close(vat, x->t);
    vat_give();
    if (x->schema) unir_host_free(x->schema, x->cap, 1);
    for (uint32_t r = 0; r < x->nrefs; r++)
      if (x->refs[r].len) unir_host_free(x->refs[r].name, x->refs[r].len, 1);
    if (x->refs) unir_host_free(x->refs, (uint64_t)x->refcap * sizeof *x->refs, 8);
    *x = (JaclTranscript){0};
  }
}

/* =========================================================================
 * Typed bidirectional unir_conn builtins (jacl_impl#378, unir#650)
 * ========================================================================= */

#define JACL_CONNS_MAX 32u

static unir_conn *jacl_conns[JACL_CONNS_MAX];
static uint8_t jacl_conn_woken[JACL_CONNS_MAX];
static int32_t jacl_conn_stirs[JACL_CONNS_MAX];

static int32_t conn_slot_of(JaclVal v) {
  if (!jaclrt_is_i32(v)) return -1;
  int32_t i = jaclrt_as_i32(v);
  return i >= 0 && (uint32_t)i < JACL_CONNS_MAX && jacl_conns[i] ? i : -1;
}

static unir_schema *conn_resolve_schema(JaclVal sv, unir_schema **owned) {
  *owned = 0;
  int32_t cap_i = jacl_cap_slot(sv, JACL_CAP_SCHEMA);
  if (cap_i >= 0 && (uint32_t)cap_i < JACL_SCHEMAS) {
    return jacl_schemas[cap_i];
  }
  if (jaclrt_type_index(sv) == 0x1E && fb_ndims(sv) == 1 && fb_esize(fb_code(sv)) == 1) {
    unir_schema *s = unir_schema_new((const uint8_t *)fb_data(sv), (uint64_t)fb_outer(sv));
    *owned = s;
    return s;
  }
  if (jaclrt_type_index(sv) == 0x07) {
    JaclVal slot = jacl_schema(sv);
    int32_t i = jacl_cap_slot(slot, JACL_CAP_SCHEMA);
    if (i >= 0 && (uint32_t)i < JACL_SCHEMAS) {
      return jacl_schemas[i];
    }
  }
  return 0;
}

static int conn_slot_matches(const uint8_t *slot, uint64_t slen, const char *base, uint32_t blen,
                             const char *suf, uint32_t suflen) {
  if (slen != (uint64_t)blen + suflen) return 0;
  for (uint32_t i = 0; i < blen; i++)
    if (slot[i] != (uint8_t)base[i]) return 0;
  for (uint32_t i = 0; i < suflen; i++)
    if (slot[blen + i] != (uint8_t)suf[i]) return 0;
  return 1;
}

static JaclVal conn_open_impl(const char *what, JaclVal name, JaclVal schemav, JaclVal note,
                              int serve) {
  if (!jaclrt_is_string(name)) return mux_err(what, "name is not a string");
  char nb[128], nn[64];
  uint32_t len = jacl_str_len(name), nlen = 0;
  if (len == 0 || len >= sizeof nb) return mux_err(what, "name length invalid");
  jacl_str_bytes(name, nb, sizeof nb);
  if (!jaclrt_is_nil(note)) {
    if (!jaclrt_is_string(note)) return mux_err(what, "notification name is not a string");
    nlen = jacl_str_len(note);
    if (nlen == 0 || nlen >= sizeof nn) return mux_err(what, "notification name length invalid");
    jacl_str_bytes(note, nn, sizeof nn);
  }
  unir_schema *owned = 0;
  unir_schema *sch = conn_resolve_schema(schemav, &owned);
  if (!sch) return mux_err(what, "invalid schema (pass [schema-of ...], [schema ...], or schema bytes)");

  int32_t slot = -1;
  int64_t st = UNIR_EINVALID;
  unir_vat *vat = vat_take();
  for (uint32_t i = 0; i < JACL_CONNS_MAX && slot < 0; i++)
    if (!jacl_conns[i]) slot = (int32_t)i;
  const char *why = !jaclrt_is_nil(note) ? vat_note_open(vat, nn, nlen) : 0;
  unir_conn *c = 0;
  if (!why && vat && slot >= 0) {
    int64_t req_cap = -1, rep_cap = -1, post_cap = -1;
    uint32_t req_frames = JACL_SERVICE_FRAMES, req_slot = JACL_SERVICE_SLOT;
    uint32_t rep_frames = JACL_SERVICE_FRAMES, rep_slot = JACL_SERVICE_SLOT;
    int64_t settled = unir_ns_settle(vat, 5000000000LL);
    if (settled == 0) {
      unir_offer off;
      uint8_t sbuf[256], pbuf[256];
      int64_t caps[8];
      while (unir_ns_next_offer(vat, &off, sbuf, sizeof sbuf, pbuf, sizeof pbuf, caps, 8) > 0) {
        if (off.kind != UNIR_OFFER_ATTACH) continue;
        if (conn_slot_matches(sbuf, off.slot_len, nb, len, ".requests", 9)) {
          req_cap = off.ring; req_frames = off.capacity; req_slot = off.slot_size;
          if (off.post >= 0) post_cap = off.post;
        } else if (conn_slot_matches(sbuf, off.slot_len, nb, len, ".replies", 8)) {
          rep_cap = off.ring; rep_frames = off.capacity; rep_slot = off.slot_size;
          if (post_cap < 0 && off.post >= 0) post_cap = off.post;
        }
      }
    }
    if (req_cap < 0) req_cap = mux_endowed_suffix(vat, nb, len, ".requests", 9);
    if (rep_cap < 0) rep_cap = mux_endowed_suffix(vat, nb, len, ".replies", 8);
    if (post_cap < 0) post_cap = mux_endowed_suffix(vat, nb, len, ".post", 5);
    if (req_cap < 0 || rep_cap < 0) {
      st = UNIR_ENOCAP;
    } else if (serve) {
      c = unir_conn_serve(vat, sch, req_cap, req_frames, req_slot, rep_cap, rep_frames, rep_slot,
                          post_cap, -1, &st);
    } else {
      c = unir_conn_connect(vat, sch, req_cap, req_frames, req_slot, rep_cap, rep_frames, rep_slot,
                            post_cap, -1, &st);
    }
    if (c) {
      jacl_conns[slot] = c;
      jacl_conn_woken[slot] = !jaclrt_is_nil(note);
      jacl_conn_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
    }
  }
  vat_give();
  if (owned) unir_schema_free(owned);
  if (why) return mux_err(what, why);
  if (slot < 0) return mux_err(what, "too many open connections");
  if (!c) return mux_code_err(what, st);
  return jaclrt_i32(slot);
}

JaclVal jacl_conn_connect(JaclVal name, JaclVal schema) {
  return conn_open_impl("conn-connect", name, schema, JACL_NIL, 0);
}
JaclVal jacl_conn_connect_n(JaclVal name, JaclVal schema, JaclVal note) {
  return conn_open_impl("conn-connect", name, schema, note, 0);
}
JaclVal jacl_conn_serve(JaclVal name, JaclVal schema) {
  return conn_open_impl("conn-serve", name, schema, JACL_NIL, 1);
}
JaclVal jacl_conn_serve_n(JaclVal name, JaclVal schema, JaclVal note) {
  return conn_open_impl("conn-serve", name, schema, note, 1);
}

JaclVal jacl_conn_send(JaclVal cv, JaclVal entryv, JaclVal framev) {
  int32_t slot = conn_slot_of(cv);
  if (slot < 0) return mux_err("conn-send", "not an open connection");
  int64_t entry = -1;
  if (!jacl_int_val_checked(entryv, &entry) || entry < 0 || entry > 0xFFFFFFFFll)
    return mux_err("conn-send", "entry must be a non-negative integer");
  JACL_KEEP(keep, 2);
  keep[0] = framev;
  keep[1] = JACL_NIL;
  const uint8_t *fp = 0;
  uint64_t fn = 0;
  if (jaclrt_type_index(keep[0]) == 0x13) {
    keep[1] = jacl_fstruct_to_bytes(keep[0]);
    fp = (const uint8_t *)fb_data(keep[1]);
    fn = (uint64_t)fb_outer(keep[1]) * (uint64_t)fb_esize(fb_code(keep[1]));
  } else if (!sfs_extract_bytes(keep[0], &keep[1], &fp, &fn)) {
    JACL_KEEP_RETURN(keep, mux_err("conn-send", "frame must be a string, bytes Buf, or flat struct"));
  }
  fp = (const uint8_t *)fb_data(keep[1]);
  unir_vat *vat = vat_take();
  unir_conn *c = jacl_conns[slot];
  int64_t r = c ? unir_conn_send(vat, c, (uint32_t)entry, fp, fn, -1) : UNIR_EENDED;
  vat_give();
  if (r < 0) JACL_KEEP_RETURN(keep, mux_code_err("conn-send", r));
  JACL_KEEP_RETURN(keep, JACL_NIL);
}

JaclVal jacl_conn_recv_w(JaclVal cv, JaclVal waitv) {
  int32_t slot = conn_slot_of(cv);
  if (slot < 0) return mux_err("conn-recv", "not an open connection");
  long left = -1;
  int stirred = 0;
  JaclVal werr = JACL_NIL;
  if (!jaclrt_is_nil(waitv) && !mux_parse_wait(waitv, "conn-recv", &left, &stirred, &werr))
    return werr;
  int woken = jacl_conn_woken[slot];
  int32_t start = jacl_conn_stirs[slot];
  JACL_KEEP(keep, 4);
  int32_t cap = JACL_MUX_INIT_BUF;
  keep[0] = fb_alloc_nd(1, 1, &cap);
  keep[1] = JACL_NIL;
  keep[2] = JACL_NIL;
  keep[3] = JACL_NIL;
  uint32_t entry = 0;
  int64_t n = 0;
  JaclWaitBudget bud = vat_budget_begin(left);
  for (long idle = 50000;; idle = idle < 1000000 ? idle * 2 : 1000000) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    if (stirred && __vm_atomic_load32(&jacl_unir_stirs) != start) {
      jacl_conn_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
      JACL_KEEP_RETURN(keep, JACL_NIL);
    }
    long rem = vat_budget_rem(&bud);
    unir_vat *vat = vat_take();
    unir_conn *c = jacl_conns[slot];
    n = c ? unir_conn_recv(vat, c, 0, &entry, (uint8_t *)fb_data(keep[0]), (uint64_t)cap)
          : UNIR_EENDED;
    int64_t armed = (c && n == UNIR_ESTALLED && rem && woken) ? unir_conn_arm(vat, c) : 0;
    vat_give();
    if (n == UNIR_ETOO_SMALL) {
      if (cap >= JACL_MUX_MAX_BUF) JACL_KEEP_RETURN(keep, mux_code_err("conn-recv", n));
      cap = cap <= JACL_MUX_MAX_BUF / 2 ? cap * 2 : JACL_MUX_MAX_BUF;
      keep[0] = fb_alloc_nd(1, 1, &cap);
      continue;
    }
    if (n != UNIR_ESTALLED) break;
    if (!rem) {
      jacl_conn_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
      JACL_KEEP_RETURN(keep, JACL_NIL);
    }
    if (armed > 0 || !woken) {
      long ns = !woken ? (rem > 0 && rem < idle ? rem : idle)
              : rem < 0 ? -1
              : (!bud.has_clock && rem > JACL_UNIR_SLICE_NS) ? JACL_UNIR_SLICE_NS : rem;
      int w = vat_await(seen, ns);
      vat_budget_after(&bud, w, ns);
    }
    if (armed > 0) {
      vat = vat_take();
      if (jacl_conns[slot]) (void)unir_conn_disarm(vat, jacl_conns[slot]);
      vat_give();
    }
    jacl_ctl_point();
    if (!vat_budget_rem(&bud)) {
      jacl_conn_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
      JACL_KEEP_RETURN(keep, JACL_NIL);
    }
  }
  jacl_conn_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
  if (n < 0) JACL_KEEP_RETURN(keep, mux_code_err("conn-recv", n));
  int32_t blen = (int32_t)n;
  keep[1] = fb_alloc_nd(1, 1, &blen);
  if (blen > 0) memcpy(fb_data(keep[1]), fb_data(keep[0]), (size_t)blen);
  keep[2] = jacl_map_empty();
  keep[3] = jacl_str_new("entry", 5);
  keep[2] = jacl_map_set(keep[2], keep[3], jacl_int_result((int64_t)entry));
  keep[3] = jacl_str_new("bytes", 5);
  keep[2] = jacl_map_set(keep[2], keep[3], keep[1]);
  JACL_KEEP_RETURN(keep, keep[2]);
}

JaclVal jacl_conn_recv(JaclVal cv) { return jacl_conn_recv_w(cv, JACL_NIL); }

JaclVal jacl_conn_close(JaclVal cv) {
  int32_t slot = conn_slot_of(cv);
  if (slot < 0) return mux_err("conn-close", "not an open connection");
  unir_vat *vat = vat_take();
  unir_conn *c = jacl_conns[slot];
  jacl_conns[slot] = 0;
  jacl_conn_woken[slot] = 0;
  if (c) unir_conn_free(vat, c);
  vat_give();
  vat_events();
  return JACL_NIL;
}

static void jacl_conns_close_all(void) {
  for (uint32_t i = 0; i < JACL_CONNS_MAX; i++) {
    if (!jacl_conns[i]) continue;
    unir_vat *vat = vat_take();
    unir_conn *c = jacl_conns[i];
    jacl_conns[i] = 0;
    jacl_conn_woken[i] = 0;
    if (c) unir_conn_free(vat, c);
    vat_give();
  }
}

/* =========================================================================
 * Typed request/reply + event-queue unir_rpc builtins (jacl_impl#378, unir#803)
 * ========================================================================= */

#define JACL_RPCS_MAX 32u

static unir_rpc *jacl_rpcs[JACL_RPCS_MAX];
static uint8_t jacl_rpc_woken[JACL_RPCS_MAX];
static int32_t jacl_rpc_stirs[JACL_RPCS_MAX];

static int32_t rpc_slot_of(JaclVal v) {
  if (!jaclrt_is_i32(v)) return -1;
  int32_t i = jaclrt_as_i32(v);
  return i >= 0 && (uint32_t)i < JACL_RPCS_MAX && jacl_rpcs[i] ? i : -1;
}

static JaclVal rpc_open_impl(const char *what, JaclVal name, JaclVal schemav, JaclVal note,
                             int serve) {
  if (!jaclrt_is_string(name)) return mux_err(what, "name is not a string");
  char nb[128], nn[64];
  uint32_t len = jacl_str_len(name), nlen = 0;
  if (len == 0 || len >= sizeof nb) return mux_err(what, "name length invalid");
  jacl_str_bytes(name, nb, sizeof nb);
  if (!jaclrt_is_nil(note)) {
    if (!jaclrt_is_string(note)) return mux_err(what, "notification name is not a string");
    nlen = jacl_str_len(note);
    if (nlen == 0 || nlen >= sizeof nn) return mux_err(what, "notification name length invalid");
    jacl_str_bytes(note, nn, sizeof nn);
  }
  unir_schema *owned = 0;
  unir_schema *sch = conn_resolve_schema(schemav, &owned);
  if (!sch) return mux_err(what, "invalid schema (pass [schema-of ...], [schema ...], or schema bytes)");

  int32_t slot = -1;
  int64_t st = UNIR_EINVALID;
  unir_vat *vat = vat_take();
  for (uint32_t i = 0; i < JACL_RPCS_MAX && slot < 0; i++)
    if (!jacl_rpcs[i]) slot = (int32_t)i;
  const char *why = !jaclrt_is_nil(note) ? vat_note_open(vat, nn, nlen) : 0;
  unir_rpc *r = 0;
  if (!why && vat && slot >= 0) {
    int64_t req_cap = -1, rep_cap = -1, post_cap = -1;
    uint32_t req_frames = JACL_SERVICE_FRAMES, req_slot = JACL_SERVICE_SLOT;
    uint32_t rep_frames = JACL_SERVICE_FRAMES, rep_slot = JACL_SERVICE_SLOT;
    int64_t settled = unir_ns_settle(vat, 5000000000LL);
    if (settled == 0) {
      unir_offer off;
      uint8_t sbuf[256], pbuf[256];
      int64_t caps[8];
      while (unir_ns_next_offer(vat, &off, sbuf, sizeof sbuf, pbuf, sizeof pbuf, caps, 8) > 0) {
        if (off.kind != UNIR_OFFER_ATTACH) continue;
        if (conn_slot_matches(sbuf, off.slot_len, nb, len, ".requests", 9)) {
          req_cap = off.ring; req_frames = off.capacity; req_slot = off.slot_size;
          if (off.post >= 0) post_cap = off.post;
        } else if (conn_slot_matches(sbuf, off.slot_len, nb, len, ".replies", 8)) {
          rep_cap = off.ring; rep_frames = off.capacity; rep_slot = off.slot_size;
          if (post_cap < 0 && off.post >= 0) post_cap = off.post;
        }
      }
    }
    if (req_cap < 0) req_cap = mux_endowed_suffix(vat, nb, len, ".requests", 9);
    if (rep_cap < 0) rep_cap = mux_endowed_suffix(vat, nb, len, ".replies", 8);
    if (post_cap < 0) post_cap = mux_endowed_suffix(vat, nb, len, ".post", 5);
    if (req_cap < 0 || rep_cap < 0) {
      st = UNIR_ENOCAP;
    } else if (serve) {
      r = unir_rpc_serve(vat, sch, req_cap, req_frames, req_slot, rep_cap, rep_frames, rep_slot,
                         post_cap, -1, &st);
    } else {
      r = unir_rpc_connect(vat, sch, req_cap, req_frames, req_slot, rep_cap, rep_frames, rep_slot,
                           post_cap, -1, &st);
    }
    if (r) {
      jacl_rpcs[slot] = r;
      jacl_rpc_woken[slot] = !jaclrt_is_nil(note);
      jacl_rpc_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
    }
  }
  vat_give();
  if (owned) unir_schema_free(owned);
  if (why) return mux_err(what, why);
  if (slot < 0) return mux_err(what, "too many open rpc sessions");
  if (!r) return mux_code_err(what, st);
  return jaclrt_i32(slot);
}

JaclVal jacl_rpc_connect(JaclVal name, JaclVal schema) {
  return rpc_open_impl("rpc-connect", name, schema, JACL_NIL, 0);
}
JaclVal jacl_rpc_connect_n(JaclVal name, JaclVal schema, JaclVal note) {
  return rpc_open_impl("rpc-connect", name, schema, note, 0);
}
JaclVal jacl_rpc_serve(JaclVal name, JaclVal schema) {
  return rpc_open_impl("rpc-serve", name, schema, JACL_NIL, 1);
}
JaclVal jacl_rpc_serve_n(JaclVal name, JaclVal schema, JaclVal note) {
  return rpc_open_impl("rpc-serve", name, schema, note, 1);
}

static int rpc_extract_frame(JaclVal framev, JaclVal *keep_buf, const uint8_t **out_p,
                             uint64_t *out_n) {
  if (jaclrt_type_index(framev) == 0x13) {
    *keep_buf = jacl_fstruct_to_bytes(framev);
    *out_p = (const uint8_t *)fb_data(*keep_buf);
    *out_n = (uint64_t)fb_outer(*keep_buf) * (uint64_t)fb_esize(fb_code(*keep_buf));
    return 1;
  }
  return sfs_extract_bytes(framev, keep_buf, out_p, out_n);
}

JaclVal jacl_rpc_send(JaclVal rv, JaclVal entryv, JaclVal framev) {
  int32_t slot = rpc_slot_of(rv);
  if (slot < 0) return mux_err("rpc-send", "not an open rpc session");
  int64_t entry = -1;
  if (!jacl_int_val_checked(entryv, &entry) || entry < 0 || entry > 0xFFFFFFFFll)
    return mux_err("rpc-send", "entry must be a non-negative integer");
  JACL_KEEP(keep, 2);
  keep[0] = framev;
  keep[1] = JACL_NIL;
  const uint8_t *fp = 0;
  uint64_t fn = 0;
  if (!rpc_extract_frame(keep[0], &keep[1], &fp, &fn))
    JACL_KEEP_RETURN(keep, mux_err("rpc-send", "frame must be a string, bytes Buf, or flat struct"));
  fp = (const uint8_t *)fb_data(keep[1]);
  unir_vat *vat = vat_take();
  unir_rpc *r = jacl_rpcs[slot];
  int64_t st = r ? unir_rpc_send(vat, r, (uint32_t)entry, fp, fn, -1) : UNIR_EENDED;
  vat_give();
  if (st < 0) JACL_KEEP_RETURN(keep, mux_code_err("rpc-send", st));
  JACL_KEEP_RETURN(keep, JACL_NIL);
}

JaclVal jacl_rpc_recv_w(JaclVal rv, JaclVal waitv) {
  int32_t slot = rpc_slot_of(rv);
  if (slot < 0) return mux_err("rpc-recv", "not an open rpc session");
  long left = -1;
  int stirred = 0;
  JaclVal werr = JACL_NIL;
  if (!jaclrt_is_nil(waitv) && !mux_parse_wait(waitv, "rpc-recv", &left, &stirred, &werr))
    return werr;
  int woken = jacl_rpc_woken[slot];
  int32_t start = jacl_rpc_stirs[slot];
  JACL_KEEP(keep, 4);
  int32_t cap = JACL_MUX_INIT_BUF;
  keep[0] = fb_alloc_nd(1, 1, &cap);
  keep[1] = JACL_NIL;
  keep[2] = JACL_NIL;
  keep[3] = JACL_NIL;
  uint32_t entry = 0;
  int64_t n = 0;
  JaclWaitBudget bud = vat_budget_begin(left);
  for (long idle = 50000;; idle = idle < 1000000 ? idle * 2 : 1000000) {
    int32_t seen = __vm_atomic_load32(&jacl_unir_events);
    if (stirred && __vm_atomic_load32(&jacl_unir_stirs) != start) {
      jacl_rpc_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
      JACL_KEEP_RETURN(keep, JACL_NIL);
    }
    long rem = vat_budget_rem(&bud);
    unir_vat *vat = vat_take();
    unir_rpc *r = jacl_rpcs[slot];
    n = r ? unir_rpc_recv(vat, r, 0, &entry, (uint8_t *)fb_data(keep[0]), (uint64_t)cap)
          : UNIR_EENDED;
    int64_t armed = (r && n == UNIR_ESTALLED && rem && woken) ? unir_rpc_arm(vat, r) : 0;
    vat_give();
    if (n == UNIR_ETOO_SMALL) {
      if (cap >= JACL_MUX_MAX_BUF) JACL_KEEP_RETURN(keep, mux_code_err("rpc-recv", n));
      cap = cap <= JACL_MUX_MAX_BUF / 2 ? cap * 2 : JACL_MUX_MAX_BUF;
      keep[0] = fb_alloc_nd(1, 1, &cap);
      continue;
    }
    if (n != UNIR_ESTALLED) break;
    if (!rem) {
      jacl_rpc_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
      JACL_KEEP_RETURN(keep, JACL_NIL);
    }
    if (armed > 0 || !woken) {
      long ns = !woken ? (rem > 0 && rem < idle ? rem : idle)
              : rem < 0 ? -1
              : (!bud.has_clock && rem > JACL_UNIR_SLICE_NS) ? JACL_UNIR_SLICE_NS : rem;
      int w = vat_await(seen, ns);
      vat_budget_after(&bud, w, ns);
    }
    if (armed > 0) {
      vat = vat_take();
      if (jacl_rpcs[slot]) (void)unir_rpc_disarm(vat, jacl_rpcs[slot]);
      vat_give();
    }
    jacl_ctl_point();
    if (!vat_budget_rem(&bud)) {
      jacl_rpc_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
      JACL_KEEP_RETURN(keep, JACL_NIL);
    }
  }
  jacl_rpc_stirs[slot] = __vm_atomic_load32(&jacl_unir_stirs);
  if (n < 0) JACL_KEEP_RETURN(keep, mux_code_err("rpc-recv", n));
  int32_t blen = (int32_t)n;
  keep[1] = fb_alloc_nd(1, 1, &blen);
  if (blen > 0) memcpy(fb_data(keep[1]), fb_data(keep[0]), (size_t)blen);
  keep[2] = jacl_map_empty();
  keep[3] = jacl_str_new("entry", 5);
  keep[2] = jacl_map_set(keep[2], keep[3], jacl_int_result((int64_t)entry));
  keep[3] = jacl_str_new("bytes", 5);
  keep[2] = jacl_map_set(keep[2], keep[3], keep[1]);
  JACL_KEEP_RETURN(keep, keep[2]);
}

JaclVal jacl_rpc_recv(JaclVal rv) { return jacl_rpc_recv_w(rv, JACL_NIL); }

JaclVal jacl_rpc_call_w(JaclVal rv, JaclVal req_entryv, JaclVal req_framev, JaclVal rep_entryv,
                        JaclVal waitv) {
  int32_t slot = rpc_slot_of(rv);
  if (slot < 0) return mux_err("rpc-call", "not an open rpc session");
  int64_t req_entry = -1, rep_entry = -1;
  if (!jacl_int_val_checked(req_entryv, &req_entry) || req_entry < 0 || req_entry > 0xFFFFFFFFll)
    return mux_err("rpc-call", "req_entry must be a non-negative integer");
  if (!jacl_int_val_checked(rep_entryv, &rep_entry) || rep_entry < 0 || rep_entry > 0xFFFFFFFFll)
    return mux_err("rpc-call", "rep_entry must be a non-negative integer");
  long left = -1;
  int stirred = 0;
  JaclVal werr = JACL_NIL;
  if (!jaclrt_is_nil(waitv) && !mux_parse_wait(waitv, "rpc-call", &left, &stirred, &werr))
    return werr;
  JACL_KEEP(keep, 4);
  keep[0] = req_framev;
  keep[1] = JACL_NIL;
  int32_t cap = JACL_MUX_INIT_BUF;
  keep[2] = fb_alloc_nd(1, 1, &cap);
  keep[3] = JACL_NIL;
  const uint8_t *fp = 0;
  uint64_t fn = 0;
  if (!rpc_extract_frame(keep[0], &keep[1], &fp, &fn))
    JACL_KEEP_RETURN(keep, mux_err("rpc-call", "frame must be a string, bytes Buf, or flat struct"));
  fp = (const uint8_t *)fb_data(keep[1]);
  unir_vat *vat = vat_take();
  unir_rpc *r = jacl_rpcs[slot];
  int64_t n = r ? unir_rpc_call(vat, r, (uint32_t)req_entry, fp, fn, (uint32_t)rep_entry,
                                (int64_t)left, (uint8_t *)fb_data(keep[2]), (uint64_t)cap)
                : UNIR_EENDED;
  vat_give();
  while (n == UNIR_ETOO_SMALL) {
    if (cap >= JACL_MUX_MAX_BUF) JACL_KEEP_RETURN(keep, mux_code_err("rpc-call", n));
    cap = cap <= JACL_MUX_MAX_BUF / 2 ? cap * 2 : JACL_MUX_MAX_BUF;
    keep[2] = fb_alloc_nd(1, 1, &cap);
    uint32_t got_entry = 0;
    vat = vat_take();
    r = jacl_rpcs[slot];
    n = r ? unir_rpc_recv(vat, r, 0, &got_entry, (uint8_t *)fb_data(keep[2]), (uint64_t)cap)
          : UNIR_EENDED;
    vat_give();
  }
  if (n == UNIR_ESTALLED) JACL_KEEP_RETURN(keep, JACL_NIL);
  if (n < 0) JACL_KEEP_RETURN(keep, mux_code_err("rpc-call", n));
  int32_t blen = (int32_t)n;
  keep[3] = fb_alloc_nd(1, 1, &blen);
  if (blen > 0) memcpy(fb_data(keep[3]), fb_data(keep[2]), (size_t)blen);
  JACL_KEEP_RETURN(keep, keep[3]);
}

JaclVal jacl_rpc_call(JaclVal rv, JaclVal req_entryv, JaclVal req_framev, JaclVal rep_entryv) {
  return jacl_rpc_call_w(rv, req_entryv, req_framev, rep_entryv, JACL_NIL);
}

JaclVal jacl_rpc_queued(JaclVal rv) {
  int32_t slot = rpc_slot_of(rv);
  if (slot < 0) return mux_err("rpc-queued", "not an open rpc session");
  unir_vat *vat = vat_take();
  unir_rpc *r = jacl_rpcs[slot];
  uint64_t q = r ? unir_rpc_queued(r) : 0;
  vat_give();
  return jacl_int_result((int64_t)q);
}

JaclVal jacl_rpc_close(JaclVal rv) {
  int32_t slot = rpc_slot_of(rv);
  if (slot < 0) return mux_err("rpc-close", "not an open rpc session");
  unir_vat *vat = vat_take();
  unir_rpc *r = jacl_rpcs[slot];
  jacl_rpcs[slot] = 0;
  jacl_rpc_woken[slot] = 0;
  if (r) unir_rpc_free(vat, r);
  vat_give();
  vat_events();
  return JACL_NIL;
}

static void jacl_rpcs_close_all(void) {
  for (uint32_t i = 0; i < JACL_RPCS_MAX; i++) {
    if (!jacl_rpcs[i]) continue;
    unir_vat *vat = vat_take();
    unir_rpc *r = jacl_rpcs[i];
    jacl_rpcs[i] = 0;
    jacl_rpc_woken[i] = 0;
    if (r) unir_rpc_free(vat, r);
    vat_give();
  }
}
