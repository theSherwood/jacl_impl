/* tui_unir.c — JACL bindings for unir's immediate-mode TUI library (jacl_impl#233,
 * theSherwood/unir#237, #284). Included by chan.c ONLY under `#ifdef JACL_UNIR`; a runtime built
 * without unir has none of these builtins (#241).
 *
 * Values are typed: JACL structs mirror unir.h's C layouts (`Rect`, `Part`, `Cell`, `Style`,
 * `Event`, `Key`), alongside typed vectors/arrays and flat buffers (`[Buf N u8]` for `tui-input`),
 * never `dyn` maps.
 *
 * - [tui-new]                                        -> handle (int)
 * - [tui-free T]                                     -> nil
 * - [tui-event T EV]                                 -> nil (EV: flat unir_event buf or Event struct)
 * - [tui-pending T]                                  -> bool
 * - [tui-begin T]                                    -> Rect { x y w h }
 * - [tui-split RECT ACROSS PARTS]                    -> vec of Rect (ACROSS: bool/int; PARTS: vec of Part)
 * - [tui-put T ROW COL CELL]                         -> nil (CELL: Cell { ch fg bg style })
 * - [tui-fill T RECT CELL]                           -> nil
 * - [tui-text T RECT TEXT STYLE]                     -> int rows written (STYLE: Style { style fg bg })
 * - [tui-list T ID RECT ITEMS STATE]                 -> bool changed (STATE: struct { selected } mutated in place)
 * - [tui-table T ID RECT HEADERS WIDTHS ROWS STATE]  -> bool changed (HEADERS: vec str, WIDTHS: vec Part,
 *                                                       ROWS: vec of vec str, STATE: struct { selected })
 * - [tui-input T ID RECT BUF STATE]                  -> bool changed (BUF: [Buf N u8], STATE: struct { len })
 * - [tui-button T ID RECT LABEL]                     -> bool pressed
 * - [tui-key T]                                      -> Key { key mods } or nil
 * - [tui-present T REGION]                           -> nil (presents frame onto open region handle) */

#define JACL_TUIS 4u

static unir_tui *jacl_tuis[JACL_TUIS];

static unir_tui *tui_of(JaclVal h) {
  if (!jaclrt_is_i32(h)) return 0;
  int32_t i = jaclrt_as_i32(h);
  return i >= 0 && (uint32_t)i < JACL_TUIS ? jacl_tuis[i] : 0;
}

static void jacl_tui_close_all(void) {
  for (uint32_t i = 0; i < JACL_TUIS; i++) {
    if (!jacl_tuis[i]) continue;
    unir_tui_free(jacl_tuis[i]);
    jacl_tuis[i] = 0;
  }
}

static uint32_t tui_fnv1a(const char *s, uint32_t n) {
  uint32_t h = 2166136261u;
  for (uint32_t i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
  return h ? h : 1u;
}

static int tui_widget_id(JaclVal v, uint32_t *out) {
  int64_t n = 0;
  if (jacl_int_val_checked(v, &n)) {
    if (n < 0 || n > (int64_t)UINT32_MAX) return 0;
    *out = (uint32_t)n;
    return 1;
  }
  if (jaclrt_is_string(v)) {
    uint32_t len = jacl_str_len(v);
    char buf[129];
    uint32_t take = len < 128 ? len : 128;
    if (take) jacl_str_bytes(v, buf, take + 1);
    *out = tui_fnv1a(buf, take);
    return 1;
  }
  return 0;
}

/* Looks up field `name` in a JACL struct (`0x12` or flat `0x13`), never accepts `dyn` maps. */
static int tui_struct_get_val(JaclVal s, const char *name, JaclVal *out) {
  if (jaclrt_type_index(s) == 0x0B) s = jacl_box_get(s);
  uint32_t t = jaclrt_type_index(s);
  if (t == 0x13) {
    JACL_ROOTS_1(s);
    JaclVal fn = jacl_str_new(name, (uint32_t)strlen(name));
    JaclVal v = jacl_fstruct_get(s, fn);
    JACL_ROOTS_END();
    if (jaclrt_is_error(v)) return 0;
    *out = v;
    return 1;
  }
  if (t != 0x12) return 0;
  uint32_t nl = (uint32_t)strlen(name);
  JaclVal *p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(s));
  int32_t n = jaclrt_as_i32(p[1]);
  char kb[32];
  if (nl >= sizeof kb) return 0;
  for (int32_t k = 0; k < n; k++) {
    JaclVal fk = p[2 + 2 * k];
    if (!jaclrt_is_string(fk) || jacl_str_len(fk) != nl) continue;
    jacl_str_bytes(fk, kb, sizeof kb);
    if (memcmp(kb, name, nl) == 0) { *out = p[3 + 2 * k]; return 1; }
  }
  return 0;
}

static void tui_struct_set_val(JaclVal s, const char *name, JaclVal val) {
  if (jaclrt_type_index(s) == 0x0B) s = jacl_box_get(s);
  uint32_t t = jaclrt_type_index(s);
  if (t == 0x13) {
    JACL_ROOTS_2(s, val);
    JaclVal fn = jacl_str_new(name, (uint32_t)strlen(name));
    (void)jacl_fstruct_put(s, fn, val);
    JACL_ROOTS_END();
    return;
  }
  if (t != 0x12) return;
  uint32_t nl = (uint32_t)strlen(name);
  JaclVal *p = (JaclVal *)jacl_obj_payload((JaclObj *)jaclrt_as_ptr(s));
  int32_t n = jaclrt_as_i32(p[1]);
  char kb[32];
  if (nl >= sizeof kb) return;
  for (int32_t k = 0; k < n; k++) {
    JaclVal fk = p[2 + 2 * k];
    if (!jaclrt_is_string(fk) || jacl_str_len(fk) != nl) continue;
    jacl_str_bytes(fk, kb, sizeof kb);
    if (memcmp(kb, name, nl) == 0) { p[3 + 2 * k] = val; return; }
  }
}

static int tui_struct_u32(JaclVal s, const char *name, uint32_t *out) {
  JaclVal v = JACL_NIL;
  if (!tui_struct_get_val(s, name, &v)) return 0;
  int64_t n = 0;
  if (!jacl_int_val_checked(v, &n) || n < 0 || n > (int64_t)UINT32_MAX) return 0;
  *out = (uint32_t)n;
  return 1;
}

static int tui_struct_u32_opt(JaclVal s, const char *name, uint32_t *out) {
  JaclVal v = JACL_NIL;
  if (!tui_struct_get_val(s, name, &v)) { *out = 0; return 1; }
  int64_t n = 0;
  if (!jacl_int_val_checked(v, &n) || n < 0 || n > (int64_t)UINT32_MAX) return 0;
  *out = (uint32_t)n;
  return 1;
}

static int tui_struct_i32_opt(JaclVal s, const char *name, int32_t *out) {
  JaclVal v = JACL_NIL;
  if (!tui_struct_get_val(s, name, &v)) { *out = 0; return 1; }
  int64_t n = 0;
  if (!jacl_int_val_checked(v, &n) || n < INT32_MIN || n > INT32_MAX) return 0;
  *out = (int32_t)n;
  return 1;
}

static int tui_read_rect(JaclVal v, unir_rect *r) {
  return tui_struct_u32(v, "x", &r->x) && tui_struct_u32(v, "y", &r->y) &&
         tui_struct_u32(v, "w", &r->w) && tui_struct_u32(v, "h", &r->h);
}

static int tui_read_part(JaclVal v, unir_part *p) {
  return tui_struct_u32(v, "kind", &p->kind) && tui_struct_u32(v, "n", &p->n) &&
         tui_struct_u32_opt(v, "d", &p->d);
}

static int tui_read_cell(JaclVal v, unir_cell *c) {
  return (tui_struct_u32(v, "c", &c->c) || tui_struct_u32(v, "ch", &c->c)) &&
         tui_struct_u32(v, "fg", &c->fg) && tui_struct_u32(v, "bg", &c->bg) &&
         tui_struct_u32(v, "style", &c->style);
}

static int tui_read_style(JaclVal v, uint32_t *style, uint32_t *fg, uint32_t *bg) {
  return tui_struct_u32(v, "style", style) && tui_struct_u32(v, "fg", fg) &&
         tui_struct_u32(v, "bg", bg);
}

/* Sequence accessor accepting JACL vectors (0x06), typed vectors (0x1B), and arrays (0x1A), never dyn maps. */
static int tui_seq_len(JaclVal v, uint32_t *out) {
  uint32_t t = jaclrt_type_index(v);
  if (t != 0x06 && t != 0x1B && t != 0x1A) return 0;
  JaclVal lv = jacl_len(v);
  if (!jaclrt_is_i32(lv)) return 0;
  int32_t n = jaclrt_as_i32(lv);
  if (n < 0) return 0;
  *out = (uint32_t)n;
  return 1;
}

static JaclVal tui_seq_get(JaclVal v, uint32_t i) {
  uint32_t t = jaclrt_type_index(v);
  if (t == 0x06 || t == 0x1B) return jacl_vec_get_at(v, jaclrt_i32((int32_t)i));
  return jacl_arr_get(v, jaclrt_i32((int32_t)i));
}

static JaclVal tui_make_rect(unir_rect r) {
  JaclVal s = JACL_NIL, fn = JACL_NIL, fv = JACL_NIL;
  JACL_ROOTS_3(s, fn, fv);
  fn = jacl_str_new("Rect", 4);
  s = jacl_struct_new(fn, jaclrt_i32(4));
  fn = jacl_str_new("x", 1); fv = jacl_int_result((int64_t)r.x); s = jacl_struct_init_field(s, jaclrt_i32(0), fn, fv);
  fn = jacl_str_new("y", 1); fv = jacl_int_result((int64_t)r.y); s = jacl_struct_init_field(s, jaclrt_i32(1), fn, fv);
  fn = jacl_str_new("w", 1); fv = jacl_int_result((int64_t)r.w); s = jacl_struct_init_field(s, jaclrt_i32(2), fn, fv);
  fn = jacl_str_new("h", 1); fv = jacl_int_result((int64_t)r.h); s = jacl_struct_init_field(s, jaclrt_i32(3), fn, fv);
  JACL_ROOTS_END();
  return s;
}

static JaclVal tui_make_key(uint32_t key, uint32_t mods) {
  JaclVal s = JACL_NIL, fn = JACL_NIL, fv = JACL_NIL;
  JACL_ROOTS_3(s, fn, fv);
  fn = jacl_str_new("Key", 3);
  s = jacl_struct_new(fn, jaclrt_i32(2));
  fn = jacl_str_new("key", 3); fv = jacl_int_result((int64_t)key); s = jacl_struct_init_field(s, jaclrt_i32(0), fn, fv);
  fn = jacl_str_new("mods", 4); fv = jacl_int_result((int64_t)mods); s = jacl_struct_init_field(s, jaclrt_i32(1), fn, fv);
  JACL_ROOTS_END();
  return s;
}

/* [tui-new]: allocates a TUI state and returns its handle. */
JaclVal jacl_tui_new(void) {
  int32_t slot = -1;
  for (uint32_t i = 0; i < JACL_TUIS; i++)
    if (!jacl_tuis[i]) { slot = (int32_t)i; break; }
  if (slot < 0) return end_err("tui-new", "too many open");
  unir_tui *t = unir_tui_new();
  if (!t) return end_err("tui-new", "out of memory");
  jacl_tuis[slot] = t;
  return jaclrt_i32(slot);
}

/* [tui-free T]: frees TUI handle T. */
JaclVal jacl_tui_free(JaclVal tv) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-free", "not an open tui");
  jacl_tuis[jaclrt_as_i32(tv)] = 0;
  unir_tui_free(t);
  return JACL_NIL;
}

/* [tui-event T EV]: feeds a unir_event (flat buffer from region-next, or typed Event struct) to T. */
JaclVal jacl_tui_event(JaclVal tv, JaclVal ev) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-event", "not an open tui");
  unir_event e;
  memset(&e, 0, sizeof e);
  uint32_t cap = 0;
  uint8_t *p = end_bytes(ev, &cap);
  if (p) {
    if (cap < sizeof(unir_event)) return end_err("tui-event", "buffer smaller than unir_event");
    memcpy(&e, p, sizeof e);
  } else if (jaclrt_type_index(ev) == 0x12 || jaclrt_type_index(ev) == 0x13) {
    if (!tui_struct_u32(ev, "kind", &e.kind) ||
        !tui_struct_u32_opt(ev, "rows", &e.rows) ||
        !tui_struct_u32_opt(ev, "cols", &e.cols) ||
        !tui_struct_u32_opt(ev, "key", &e.key) ||
        !tui_struct_u32_opt(ev, "mods", &e.mods) ||
        !tui_struct_u32_opt(ev, "focus", &e.focus) ||
        !tui_struct_i32_opt(ev, "row", &e.row) ||
        !tui_struct_i32_opt(ev, "col", &e.col) ||
        !tui_struct_u32_opt(ev, "buttons", &e.buttons) ||
        !tui_struct_u32_opt(ev, "pointer", &e.pointer) ||
        !tui_struct_u32_opt(ev, "device", &e.device) ||
        !tui_struct_i32_opt(ev, "down", &e.down) ||
        !tui_struct_i32_opt(ev, "right", &e.right))
      return end_err("tui-event", "invalid Event struct");
  } else {
    return end_err("tui-event", "expected a flat event buffer or Event struct");
  }
  int64_t r = unir_tui_event(t, &e);
  return r == 0 ? JACL_NIL : end_err("tui-event", "invalid event");
}

/* [tui-pending T]: true if input waits for another frame. */
JaclVal jacl_tui_pending(JaclVal tv) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-pending", "not an open tui");
  return jaclrt_bool(unir_tui_pending(t) != 0);
}

/* [tui-begin T]: begins a frame and returns its full Rect { x y w h }. */
JaclVal jacl_tui_begin(JaclVal tv) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-begin", "not an open tui");
  unir_rect area = {0, 0, 0, 0};
  unir_tui_begin(t, &area);
  return tui_make_rect(area);
}

/* [tui-split RECT ACROSS PARTS]: splits RECT into rows (across=false/0) or cols (across=true/1)
 * by PARTS (vec of Part { kind n d }), returning a vec of Rect. */
JaclVal jacl_tui_split(JaclVal rv, JaclVal acrossv, JaclVal partsv) {
  unir_rect r;
  if (!tui_read_rect(rv, &r)) return end_err("tui-split", "expected Rect struct");
  uint32_t across = 0;
  if (jaclrt_is_bool(acrossv)) {
    across = jaclrt_as_bool(acrossv) ? 1u : 0u;
  } else {
    int64_t av = 0;
    if (!jacl_int_val_checked(acrossv, &av) || (av != 0 && av != 1))
      return end_err("tui-split", "across must be bool or 0/1");
    across = (uint32_t)av;
  }
  uint32_t n = 0;
  if (!tui_seq_len(partsv, &n) || n > 16)
    return end_err("tui-split", "parts must be a vector of up to 16 Part structs");
  unir_part parts[16];
  for (uint32_t i = 0; i < n; i++) {
    if (!tui_read_part(tui_seq_get(partsv, i), &parts[i]))
      return end_err("tui-split", "each part must be a Part struct { kind n d }");
  }
  unir_rect out[16];
  int64_t rc = unir_tui_split(&r, across, parts, n, out);
  if (rc != 0) return end_err("tui-split", "invalid split specification");
  JaclVal vec = JACL_NIL, elem = JACL_NIL;
  JACL_ROOTS_2(vec, elem);
  vec = jacl_vec_empty();
  for (uint32_t i = 0; i < n; i++) {
    elem = tui_make_rect(out[i]);
    vec = jacl_vec_push(vec, elem);
  }
  JACL_ROOTS_END();
  return vec;
}

/* [tui-put T ROW COL CELL]: sets one cell. */
JaclVal jacl_tui_put(JaclVal tv, JaclVal rowv, JaclVal colv, JaclVal cellv) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-put", "not an open tui");
  int64_t row = 0, col = 0;
  if (!jacl_int_val_checked(rowv, &row) || !jacl_int_val_checked(colv, &col) ||
      row < 0 || col < 0 || row > (int64_t)UINT32_MAX || col > (int64_t)UINT32_MAX)
    return end_err("tui-put", "row/col out of range");
  unir_cell c;
  if (!tui_read_cell(cellv, &c)) return end_err("tui-put", "expected Cell struct { ch fg bg style }");
  int64_t rc = unir_tui_put(t, (uint32_t)row, (uint32_t)col, &c);
  return rc == 0 ? JACL_NIL : end_err("tui-put", "invalid cell");
}

/* [tui-fill T RECT CELL]: fills RECT with CELL. */
JaclVal jacl_tui_fill(JaclVal tv, JaclVal rv, JaclVal cellv) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-fill", "not an open tui");
  unir_rect r;
  unir_cell c;
  if (!tui_read_rect(rv, &r)) return end_err("tui-fill", "expected Rect struct");
  if (!tui_read_cell(cellv, &c)) return end_err("tui-fill", "expected Cell struct");
  int64_t rc = unir_tui_fill(t, &r, &c);
  return rc == 0 ? JACL_NIL : end_err("tui-fill", "invalid cell");
}

static void *tui_alloc(uint64_t size) {
  return size ? unir_host_alloc(size, 8) : 0;
}

static void tui_dealloc(void *ptr, uint64_t size) {
  if (ptr && size) unir_host_free(ptr, size, 8);
}

/* [tui-text T RECT TEXT STYLE]: draws UTF-8 text into RECT with Style { style fg bg }. */
JaclVal jacl_tui_text(JaclVal tv, JaclVal rv, JaclVal textv, JaclVal stylev) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-text", "not an open tui");
  unir_rect r;
  uint32_t style = 0, fg = 0, bg = 0;
  if (!tui_read_rect(rv, &r)) return end_err("tui-text", "expected Rect struct");
  if (!jaclrt_is_string(textv)) return end_err("tui-text", "expected string");
  if (!tui_read_style(stylev, &style, &fg, &bg))
    return end_err("tui-text", "expected Style struct { style fg bg }");
  uint32_t len = jacl_str_len(textv);
  uint8_t stack[257];
  uint64_t alloc_len = len > 256 ? (uint64_t)len + 1 : 0;
  uint8_t *buf = alloc_len ? (uint8_t *)tui_alloc(alloc_len) : stack;
  if (!buf) return end_err("tui-text", "out of memory");
  if (len) jacl_str_bytes(textv, (char *)buf, len + 1);
  int64_t rc = unir_tui_text(t, &r, buf, len, style, fg, bg);
  tui_dealloc(alloc_len ? buf : 0, alloc_len);
  return rc >= 0 ? jacl_int_result(rc) : end_err("tui-text", "invalid text or style");
}

/* [tui-list T ID RECT ITEMS STATE]: draws selectable list; updates STATE->selected in place;
 * returns true if selection moved. */
JaclVal jacl_tui_list(JaclVal tv, JaclVal idv, JaclVal rv, JaclVal itemsv, JaclVal statev) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-list", "not an open tui");
  uint32_t wid = 0, n = 0, sel = 0;
  unir_rect r;
  if (!tui_widget_id(idv, &wid)) return end_err("tui-list", "invalid widget id");
  if (!tui_read_rect(rv, &r)) return end_err("tui-list", "expected Rect struct");
  if (!tui_seq_len(itemsv, &n)) return end_err("tui-list", "items must be a vector of strings");
  if (!tui_struct_u32(statev, "selected", &sel))
    return end_err("tui-list", "state must be a struct with integer field 'selected'");

  uint64_t total = 0;
  for (uint32_t i = 0; i < n; i++) {
    JaclVal it = tui_seq_get(itemsv, i);
    if (!jaclrt_is_string(it)) return end_err("tui-list", "every item must be a string");
    total += (uint64_t)jacl_str_len(it) + 1;
  }
  uint64_t ptrs_sz = (uint64_t)n * sizeof(const uint8_t *);
  uint64_t lens_sz = (uint64_t)n * sizeof(uint64_t);
  const uint8_t **ptrs = (const uint8_t **)tui_alloc(ptrs_sz);
  uint64_t *lens = (uint64_t *)tui_alloc(lens_sz);
  uint8_t *flat = (uint8_t *)tui_alloc(total);
  if ((n && (!ptrs || !lens)) || (total && !flat)) {
    tui_dealloc(ptrs, ptrs_sz); tui_dealloc(lens, lens_sz); tui_dealloc(flat, total);
    return end_err("tui-list", "out of memory");
  }
  uint64_t off = 0;
  for (uint32_t i = 0; i < n; i++) {
    JaclVal it = tui_seq_get(itemsv, i);
    uint32_t il = jacl_str_len(it);
    if (il) jacl_str_bytes(it, (char *)(flat + off), il + 1);
    ptrs[i] = il ? (flat + off) : (const uint8_t *)"";
    lens[i] = il;
    off += (uint64_t)il + 1;
  }
  int64_t rc = unir_tui_list(t, wid, &r, ptrs, lens, n, &sel);
  tui_dealloc(ptrs, ptrs_sz); tui_dealloc(lens, lens_sz); tui_dealloc(flat, total);
  if (rc < 0) return end_err("tui-list", "invalid list item");
  tui_struct_set_val(statev, "selected", jacl_int_result((int64_t)sel));
  return jaclrt_bool(rc == 1);
}

/* [tui-table T ID RECT HEADERS WIDTHS ROWS STATE]: draws a column-aligned table over
 * unir_tui_split + unir_tui_text (bold/underlined header) + unir_tui_list (scrollable, focusable,
 * selectable rows). Updates STATE->selected in place; returns true if selection moved. */
JaclVal jacl_tui_table(JaclVal tv, JaclVal idv, JaclVal rv, JaclVal headersv, JaclVal widthsv,
                       JaclVal rowsv, JaclVal statev) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-table", "not an open tui");
  uint32_t wid = 0, ncols = 0, nwidths = 0, nrows = 0, sel = 0;
  unir_rect r;
  if (!tui_widget_id(idv, &wid)) return end_err("tui-table", "invalid widget id");
  if (!tui_read_rect(rv, &r)) return end_err("tui-table", "expected Rect struct");
  if (!tui_seq_len(headersv, &ncols) || ncols == 0 || ncols > 16)
    return end_err("tui-table", "headers must be a vector of 1..16 strings");
  if (!tui_seq_len(widthsv, &nwidths) || nwidths != ncols)
    return end_err("tui-table", "widths must match headers length");
  if (!tui_seq_len(rowsv, &nrows))
    return end_err("tui-table", "rows must be a vector of row vectors");
  if (!tui_struct_u32(statev, "selected", &sel))
    return end_err("tui-table", "state must be a struct with integer field 'selected'");

  unir_part parts[16];
  for (uint32_t c = 0; c < ncols; c++) {
    if (!tui_read_part(tui_seq_get(widthsv, c), &parts[c]))
      return end_err("tui-table", "each width must be a Part struct");
  }
  if (r.w == 0 || r.h == 0) return jaclrt_bool(0);

  unir_rect hdr_rect = {r.x, r.y, r.w, 1};
  unir_rect cols[16];
  if (unir_tui_split(&hdr_rect, 1, parts, ncols, cols) != 0)
    return end_err("tui-table", "invalid column widths");

  for (uint32_t c = 0; c < ncols; c++) {
    JaclVal h = tui_seq_get(headersv, c);
    if (!jaclrt_is_string(h)) return end_err("tui-table", "every header must be a string");
    uint32_t hl = jacl_str_len(h);
    uint8_t stack[129];
    uint64_t halloc = hl > 128 ? (uint64_t)hl + 1 : 0;
    uint8_t *hb = halloc ? (uint8_t *)tui_alloc(halloc) : stack;
    if (!hb) return end_err("tui-table", "out of memory");
    if (hl) jacl_str_bytes(h, (char *)hb, hl + 1);
    int64_t rc = unir_tui_text(t, &cols[c], hb, hl, UNIR_STYLE_BOLD | UNIR_STYLE_UNDERLINE,
                               UNIR_COLOR_DEFAULT, UNIR_COLOR_DEFAULT);
    tui_dealloc(halloc ? hb : 0, halloc);
    if (rc < 0) return end_err("tui-table", "invalid header text");
  }

  if (r.h <= 1) return jaclrt_bool(0);

  /* Format each data row aligned to the split column widths, then delegate focus/scroll/selection
   * to unir_tui_list on the body rectangle below the header. */
  uint32_t line_cap = r.w * 4 + 16;   /* up to 4 UTF-8 bytes per cell */
  uint64_t ptrs_sz = (uint64_t)nrows * sizeof(const uint8_t *);
  uint64_t lens_sz = (uint64_t)nrows * sizeof(uint64_t);
  uint64_t buf_sz = (uint64_t)nrows * (uint64_t)line_cap;
  const uint8_t **ptrs = (const uint8_t **)tui_alloc(ptrs_sz);
  uint64_t *lens = (uint64_t *)tui_alloc(lens_sz);
  uint8_t *buf = (uint8_t *)tui_alloc(buf_sz);
  if (nrows && (!ptrs || !lens || !buf)) {
    tui_dealloc(ptrs, ptrs_sz); tui_dealloc(lens, lens_sz); tui_dealloc(buf, buf_sz);
    return end_err("tui-table", "out of memory");
  }
  for (uint32_t i = 0; i < nrows; i++) {
    JaclVal row = tui_seq_get(rowsv, i);
    uint32_t rlen = 0;
    if (!tui_seq_len(row, &rlen)) {
      tui_dealloc(ptrs, ptrs_sz); tui_dealloc(lens, lens_sz); tui_dealloc(buf, buf_sz);
      return end_err("tui-table", "every row must be a vector of strings");
    }
    uint8_t *dst = buf + (size_t)i * line_cap;
    uint32_t pos = 0;
    for (uint32_t c = 0; c < ncols; c++) {
      uint32_t cw = cols[c].w;
      if (cw == 0) continue;
      uint32_t pad_w = (c + 1 < ncols && cw > 1) ? cw - 1 : cw;
      uint32_t written_cells = 0;
      if (c < rlen) {
        JaclVal cell = tui_seq_get(row, c);
        if (!jaclrt_is_string(cell)) {
          tui_dealloc(ptrs, ptrs_sz); tui_dealloc(lens, lens_sz); tui_dealloc(buf, buf_sz);
          return end_err("tui-table", "every table cell must be a string");
        }
        uint32_t cl = jacl_str_len(cell);
        uint8_t cstack[257];
        uint64_t calloc_sz = cl > 256 ? (uint64_t)cl + 1 : 0;
        uint8_t *cb = calloc_sz ? (uint8_t *)tui_alloc(calloc_sz) : cstack;
        if (!cb) {
          tui_dealloc(ptrs, ptrs_sz); tui_dealloc(lens, lens_sz); tui_dealloc(buf, buf_sz);
          return end_err("tui-table", "out of memory");
        }
        if (cl) jacl_str_bytes(cell, (char *)cb, cl + 1);
        /* Copy whole UTF-8 code points up to `pad_w` cells. */
        uint32_t bi = 0;
        while (bi < cl && written_cells < pad_w) {
          uint8_t b0 = cb[bi];
          uint32_t step = (b0 < 0x80) ? 1 : ((b0 & 0xE0) == 0xC0) ? 2 :
                          ((b0 & 0xF0) == 0xE0) ? 3 : ((b0 & 0xF8) == 0xF0) ? 4 : 1;
          if (bi + step > cl) break;
          if (pos + step > line_cap) break;
          memcpy(dst + pos, cb + bi, step);
          pos += step;
          bi += step;
          written_cells++;
        }
        tui_dealloc(calloc_sz ? cb : 0, calloc_sz);
      }
      while (written_cells < cw && pos < line_cap) {
        dst[pos++] = ' ';
        written_cells++;
      }
    }
    ptrs[i] = dst;
    lens[i] = pos;
  }

  unir_rect body = {r.x, r.y + 1, r.w, r.h - 1};
  int64_t rc = unir_tui_list(t, wid, &body, ptrs, lens, nrows, &sel);
  tui_dealloc(ptrs, ptrs_sz); tui_dealloc(lens, lens_sz); tui_dealloc(buf, buf_sz);
  if (rc < 0) return end_err("tui-table", "invalid table cell");
  tui_struct_set_val(statev, "selected", jacl_int_result((int64_t)sel));
  return jaclrt_bool(rc == 1);
}

/* [tui-input T ID RECT BUF STATE]: edits UTF-8 bytes in flat u8 buffer BUF in place, updating
 * STATE->len; returns true if text changed. */
JaclVal jacl_tui_input(JaclVal tv, JaclVal idv, JaclVal rv, JaclVal bufv, JaclVal statev) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-input", "not an open tui");
  uint32_t wid = 0, len32 = 0, cap = 0;
  unir_rect r;
  if (!tui_widget_id(idv, &wid)) return end_err("tui-input", "invalid widget id");
  if (!tui_read_rect(rv, &r)) return end_err("tui-input", "expected Rect struct");
  if (jaclrt_type_index(bufv) != 0x1E || fb_ndims(bufv) != 1 || fb_esize(fb_code(bufv)) != 1)
    return end_err("tui-input", "expected a flat byte buffer ([Buf N u8])");
  uint8_t *p = end_bytes(bufv, &cap);
  if (!p) return end_err("tui-input", "expected a flat byte buffer");
  if (!tui_struct_u32(statev, "len", &len32) || len32 > cap)
    return end_err("tui-input", "state must be a struct with field 'len' within buffer");
  uint64_t len = len32;
  int64_t rc = unir_tui_input(t, wid, &r, p, cap, &len);
  if (rc < 0) return end_err("tui-input", "input failed");
  tui_struct_set_val(statev, "len", jacl_int_result((int64_t)len));
  return jaclrt_bool(rc == 1);
}

/* [tui-password T ID RECT BUF STATE]: masked password input (#124, unir#315); edits UTF-8
 * bytes in flat u8 buffer BUF in place while rendering every character as a bullet, updating
 * STATE->len; returns true if text changed. */
JaclVal jacl_tui_password(JaclVal tv, JaclVal idv, JaclVal rv, JaclVal bufv, JaclVal statev) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-password", "not an open tui");
  uint32_t wid = 0, len32 = 0, cap = 0;
  unir_rect r;
  if (!tui_widget_id(idv, &wid)) return end_err("tui-password", "invalid widget id");
  if (!tui_read_rect(rv, &r)) return end_err("tui-password", "expected Rect struct");
  if (jaclrt_type_index(bufv) != 0x1E || fb_ndims(bufv) != 1 || fb_esize(fb_code(bufv)) != 1)
    return end_err("tui-password", "expected a flat byte buffer ([Buf N u8])");
  uint8_t *p = end_bytes(bufv, &cap);
  if (!p) return end_err("tui-password", "expected a flat byte buffer");
  if (!tui_struct_u32(statev, "len", &len32) || len32 > cap)
    return end_err("tui-password", "state must be a struct with field 'len' within buffer");
  uint64_t len = len32;
  int64_t rc = unir_tui_password(t, wid, &r, p, cap, &len);
  if (rc < 0) return end_err("tui-password", "password input failed");
  tui_struct_set_val(statev, "len", jacl_int_result((int64_t)len));
  return jaclrt_bool(rc == 1);
}

/* [tui-button T ID RECT LABEL]: draws a button; returns true if pressed. */
JaclVal jacl_tui_button(JaclVal tv, JaclVal idv, JaclVal rv, JaclVal labelv) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-button", "not an open tui");
  uint32_t wid = 0;
  unir_rect r;
  if (!tui_widget_id(idv, &wid)) return end_err("tui-button", "invalid widget id");
  if (!tui_read_rect(rv, &r)) return end_err("tui-button", "expected Rect struct");
  if (!jaclrt_is_string(labelv)) return end_err("tui-button", "label must be a string");
  uint32_t len = jacl_str_len(labelv);
  uint8_t stack[129];
  uint64_t alloc_len = len > 128 ? (uint64_t)len + 1 : 0;
  uint8_t *buf = alloc_len ? (uint8_t *)tui_alloc(alloc_len) : stack;
  if (!buf) return end_err("tui-button", "out of memory");
  if (len) jacl_str_bytes(labelv, (char *)buf, len + 1);
  int64_t rc = unir_tui_button(t, wid, &r, buf, len);
  tui_dealloc(alloc_len ? buf : 0, alloc_len);
  if (rc < 0) return end_err("tui-button", "invalid label");
  return jaclrt_bool(rc == 1);
}

/* [tui-key T]: next unhandled key as Key { key mods }, or nil when none remain. */
JaclVal jacl_tui_key(JaclVal tv) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-key", "not an open tui");
  unir_event e;
  memset(&e, 0, sizeof e);
  int64_t rc = unir_tui_key(t, &e);
  if (rc == 1) return tui_make_key(e.key, e.mods);
  return JACL_NIL;
}

/* [tui-present T REGION]: ends the frame and presents it on open region handle REGION. */
JaclVal jacl_tui_present(JaclVal tv, JaclVal rv) {
  unir_tui *t = tui_of(tv);
  if (!t) return end_err("tui-present", "not an open tui");
  unir_drawer *d = end_of(jacl_regions, JACL_REGIONS, rv);
  if (!d) return end_err("tui-present", "not an open region");
  unir_vat *vat = vat_take();
  int64_t rc = unir_tui_present(vat, t, d);
  vat_give();
  return rc == 0 ? JACL_NIL : end_err("tui-present", "present failed");
}
