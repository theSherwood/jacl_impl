/* cg_types.c — Type System v2 flat structs, slices, fnptrs, border ops & builtins (included by codegen.c). */

static uint32_t cg_align_up(uint32_t v, uint32_t a) {
  if (a <= 1) return v;
  return (v + a - 1u) & ~(a - 1u);
}

static int cg_scalar_type_code(const char *s, uint32_t l, uint32_t *sz, uint32_t *al) {
  if (!s || l == 0) return -1;
  if (l == 2) {
    if (memcmp(s, "i8", 2) == 0) { if (sz) *sz = 1; if (al) *al = 1; return 0; }
    if (memcmp(s, "u8", 2) == 0) { if (sz) *sz = 1; if (al) *al = 1; return 1; }
  } else if (l == 3) {
    if (memcmp(s, "i16", 3) == 0) { if (sz) *sz = 2; if (al) *al = 2; return 2; }
    if (memcmp(s, "u16", 3) == 0) { if (sz) *sz = 2; if (al) *al = 2; return 3; }
    if (memcmp(s, "i32", 3) == 0) { if (sz) *sz = 4; if (al) *al = 4; return 4; }
    if (memcmp(s, "u32", 3) == 0) { if (sz) *sz = 4; if (al) *al = 4; return 5; }
    if (memcmp(s, "i64", 3) == 0) { if (sz) *sz = 8; if (al) *al = 8; return 6; }
    if (memcmp(s, "u64", 3) == 0) { if (sz) *sz = 8; if (al) *al = 8; return 7; }
    if (memcmp(s, "f32", 3) == 0) { if (sz) *sz = 4; if (al) *al = 4; return 8; }
    if (memcmp(s, "f64", 3) == 0) { if (sz) *sz = 8; if (al) *al = 8; return 9; }
  } else if (l == 4 && memcmp(s, "bool", 4) == 0) {
    if (sz) *sz = 1; if (al) *al = 1; return 10;
  }
  return -1;
}

static int sdef_find_field(const SDef *sd, const char *name, uint32_t len) {
  for (int i = 0; i < sd->nf; i++)
    if (sd->fl[i] == len && memcmp(sd->fn[i], name, len) == 0) return i;
  return -1;
}

/* Parse a flat `Buf{N,T}` or `array{N,T}` (possibly nested) field string. */
static int cg_parse_flat_buf_str(const char *s, uint32_t l, uint32_t *out_total_count,
                                 int *out_ec, uint32_t *out_esz, uint32_t *out_eal) {
  uint32_t i = 0;
  if (!s || s[l - 1] != '}') return 0;
  if (l > 5 && memcmp(s, "Buf{", 4) == 0) i = 4;
  else if (l > 7 && memcmp(s, "array{", 6) == 0) i = 6;
  else return 0;
  uint32_t n = 0;
  while (i < l - 1 && s[i] >= '0' && s[i] <= '9') { n = n * 10u + (uint32_t)(s[i] - '0'); i++; }
  if (n == 0 || i >= l - 1 || s[i] != ',') return 0;
  const char *el = s + i + 1;
  uint32_t ell = (l - 1) - (i + 1);
  uint32_t esz = 0, eal = 0;
  int ec = cg_scalar_type_code(el, ell, &esz, &eal);
  if (ec >= 0 && ec <= 9) {
    *out_total_count = n; *out_ec = ec; *out_esz = esz; *out_eal = eal;
    return 1;
  }
  uint32_t inner_cnt = 0;
  if (cg_parse_flat_buf_str(el, ell, &inner_cnt, out_ec, out_esz, out_eal)) {
    *out_total_count = n * inner_cnt;
    return 1;
  }
  return 0;
}

/* Compute exact C11 LP64 LE layout for cx->sdefs[sidx]. Returns 1 if flat, 0 if dynamic fallback. */
static int sdef_ensure_flat(Cx *cx, int sidx) {
  if (sidx < 0 || sidx >= cx->nsdefs) return 0;
  if (cx->data_free) return 0; /* in-guest macro staging forbids data segments */
  SDef *sd = &cx->sdefs[sidx];
  if (sd->layout_ready == 2) return sd->is_flat;
  if (sd->layout_ready == 1) return 0; /* recursive by-value cycle */
  sd->layout_ready = 1;
  sd->is_flat = 0;

  uint32_t off = 0, max_al = 1;
  int all_flat = 1;
  for (int k = 0; k < sd->nf; k++) {
    const char *ft = cx->sdefs[sidx].ft[k];
    uint32_t ftl = cx->sdefs[sidx].ftl[k];
    uint32_t fsz = 0, fal = 1;
    uint16_t tc = 0;
    uint64_t aux = 0;
    int child_idx = -1;

    int sc = cg_scalar_type_code(ft, ftl, &fsz, &fal);
    if (sc >= 0) {
      tc = (uint16_t)sc;
    } else if (ft && ftl > 5 && memcmp(ft, "Ptr{", 4) == 0 && ft[ftl - 1] == '}') {
      tc = 11; fsz = 8; fal = 8;
    } else if (ft && ftl > 7 && memcmp(ft, "Slice{", 6) == 0 && ft[ftl - 1] == '}') {
      uint32_t esz = 0, eal = 0;
      int ec = cg_scalar_type_code(ft + 6, ftl - 7, &esz, &eal);
      if (ec < 0) { all_flat = 0; break; }
      tc = 12; fsz = 16; fal = 8; aux = (uint64_t)(uint32_t)ec;
    } else if (ft && ftl > 7 && memcmp(ft, "FnPtr{", 6) == 0 && ft[ftl - 1] == '}') {
      tc = 13; fsz = 8; fal = 8;
    } else if (ft && ft[ftl - 1] == '}' &&
               ((ftl > 5 && memcmp(ft, "Buf{", 4) == 0) ||
                (ftl > 7 && memcmp(ft, "array{", 6) == 0))) {
      uint32_t cnt = 0, esz = 0, eal = 0; int ec = -1;
      if (!cg_parse_flat_buf_str(ft, ftl, &cnt, &ec, &esz, &eal)) { all_flat = 0; break; }
      tc = 15; fsz = cnt * esz; fal = eal;
      aux = ((uint64_t)(uint32_t)ec << 32) | (uint64_t)cnt;
    } else if (ft && ftl > 0) {
      int cidx = sdef_index(cx, ft, ftl);
      if (cidx < 0 || !sdef_ensure_flat(cx, cidx)) { all_flat = 0; break; }
      tc = 14;
      fsz = cx->sdefs[cidx].byte_size;
      fal = cx->sdefs[cidx].byte_align;
      child_idx = cidx;
    } else {
      all_flat = 0; break;
    }

    off = cg_align_up(off, fal);
    cx->sdefs[sidx].flay[k].offset = off;
    cx->sdefs[sidx].flay[k].size = fsz;
    cx->sdefs[sidx].flay[k].align = fal;
    cx->sdefs[sidx].flay[k].type_code = tc;
    cx->sdefs[sidx].flay[k].aux = aux;
    cx->sdefs[sidx].flay[k].child_sdef_idx = child_idx;
    off += fsz;
    if (fal > max_al) max_al = fal;
  }

  sd = &cx->sdefs[sidx];
  sd->layout_ready = 2;
  if (!all_flat) { sd->is_flat = 0; return 0; }
  sd->byte_align = max_al;
  sd->byte_size = off == 0 ? 1u : cg_align_up(off, max_al);
  /* Deterministic FNV-1a type_id over name + field layout. */
  uint32_t h = cg_fnv1a(sd->name, sd->len);
  h = (h ^ sd->byte_size) * 16777619u;
  for (int k = 0; k < sd->nf; k++) {
    for (uint32_t i = 0; i < sd->fl[k]; i++) { h ^= (uint8_t)sd->fn[k][i]; h *= 16777619u; }
    h = (h ^ sd->flay[k].offset) * 16777619u;
    h = (h ^ sd->flay[k].type_code) * 16777619u;
  }
  sd->type_id = h ? h : 1u;
  sd->is_flat = 1;
  return 1;
}

static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put_le64(uint8_t *p, uint64_t v) {
  put_le32(p, (uint32_t)v); put_le32(p + 4, (uint32_t)(v >> 32));
}

/* Emit read-only JaclFlatDesc (+ field table + names) into cx->m data and return its IrVal address. */
static IrVal sdef_emit_desc(Cx *cx, int sidx) {
  if (!sdef_ensure_flat(cx, sidx)) return irb_const_i64(cx->f, cx->cur, 0);
  if (cx->sdefs[sidx].desc_emitted)
    return irb_data_addr(cx->f, cx->cur, cx->sdefs[sidx].desc_data_off);

  /* Emit nested child descriptors first so their desc_data_off values are fixed. */
  for (int k = 0; k < cx->sdefs[sidx].nf; k++) {
    int cidx = cx->sdefs[sidx].flay[k].child_sdef_idx;
    if (cidx >= 0 && !cx->sdefs[cidx].desc_emitted) (void)sdef_emit_desc(cx, cidx);
  }

  SDef *sd = &cx->sdefs[sidx];
  uint32_t hdr_sz = 16u; /* JaclFlatDesc: 4 * uint32_t */
  uint32_t fld_sz = 24u; /* JaclFlatFieldDesc: off(4)+sz(4)+tc(2)+nlen(2)+noff(4)+aux(8) */
  uint32_t str_base = hdr_sz + (uint32_t)sd->nf * fld_sz;
  uint32_t total = str_base + sd->len + 1u;
  for (int k = 0; k < sd->nf; k++) total += sd->fl[k] + 1u;

  uint8_t *buf = (uint8_t *)calloc(total, 1);
  if (!buf) { cx_fail(cx, "out of memory"); return 0; }

  uint64_t my_off = irb_next_data_off(cx->m);
  put_le32(buf + 0, sd->type_id);
  put_le32(buf + 4, sd->byte_size);
  put_le32(buf + 8, sd->len);
  put_le32(buf + 12, (uint32_t)sd->nf);

  uint32_t cur_str = str_base;
  memcpy(buf + cur_str, sd->name, sd->len);
  cur_str += sd->len + 1u;

  for (int k = 0; k < sd->nf; k++) {
    uint8_t *fp = buf + hdr_sz + (uint32_t)k * fld_sz;
    uint64_t aux = sd->flay[k].aux;
    if (sd->flay[k].type_code == 14 && sd->flay[k].child_sdef_idx >= 0) {
      uint64_t coff = cx->sdefs[sd->flay[k].child_sdef_idx].desc_data_off;
      aux = (uint64_t)((int64_t)coff - (int64_t)my_off);
    }
    put_le32(fp + 0, sd->flay[k].offset);
    put_le32(fp + 4, sd->flay[k].size);
    put_le16(fp + 8, sd->flay[k].type_code);
    put_le16(fp + 10, (uint16_t)sd->fl[k]);
    put_le32(fp + 12, cur_str);
    put_le64(fp + 16, aux);
    memcpy(buf + cur_str, sd->fn[k], sd->fl[k]);
    cur_str += sd->fl[k] + 1u;
  }

  sd->desc_data_off = irb_add_data(cx->m, (const char *)buf, total);
  sd->desc_emitted = 1;
  free(buf);
  return irb_data_addr(cx->f, cx->cur, sd->desc_data_off);
}

/* Statically identify the flat SDef index of an expression, or -1 if unknown / non-flat. */
static int expr_flat_sdef(Cx *cx, AstNode *n) {
  if (!n) return -1;
  int sidx = -1;
  if (n->type == AST_VAR_REF) {
    Binding *bd = env_lookup_marked(cx, n->data.var_ref.name, n->data.var_ref.length, n->scope_mark);
    if (bd && bd->struct_sdef_idx >= 0) sidx = bd->struct_sdef_idx;
  }
  if (sidx < 0 && n->inferred_type == TYPE_STRUCT && n->inferred_struct_idx != UINT32_MAX) {
    for (int i = 0; i < cx->nsdefs; i++)
      if (cx->sdefs[i].tidx == n->inferred_struct_idx) { sidx = i; break; }
  }
  if (sidx < 0 && n->type == AST_COMMAND) {
    uint16_t hid = n->data.command.head_id;
    AstNode *hd = n->data.command.head;
    if ((hid == HEAD_UNBOX || hid == HEAD_FRAME_VIEW) && n->data.command.arg_count == 2 &&
        n->data.command.args[0]->type == AST_LIT_STRING) {
      sidx = sdef_index(cx, n->data.command.args[0]->data.lit_string.value,
                        n->data.command.args[0]->data.lit_string.length);
    } else if (hid == HEAD_DOT && n->data.command.arg_count == 2 &&
               n->data.command.args[1]->type == AST_LIT_STRING) {
      int psidx = expr_flat_sdef(cx, n->data.command.args[0]);
      if (psidx >= 0) {
        int fi = sdef_find_field(&cx->sdefs[psidx],
                                 n->data.command.args[1]->data.lit_string.value,
                                 n->data.command.args[1]->data.lit_string.length);
        if (fi >= 0 && cx->sdefs[psidx].flay[fi].type_code == 14)
          sidx = cx->sdefs[psidx].flay[fi].child_sdef_idx;
      }
    } else if (hd && hd->type == AST_LIT_STRING) {
      sidx = sdef_index(cx, hd->data.lit_string.value, hd->data.lit_string.length);
    }
  }
  if (sidx >= 0 && sdef_ensure_flat(cx, sidx)) return sidx;
  return -1;
}

/* Peel a static chain `$root->f1->f2->...->fn` on a flat struct to `(root, leaf_sidx, leaf_fi, total_byte_off)`. */
static int peel_flat_field_chain(Cx *cx, AstNode *dot, AstNode **out_root,
                                 int *out_leaf_sidx, int *out_leaf_fi, uint32_t *out_total_off) {
  if (!dot || dot->type != AST_COMMAND || dot->data.command.head_id != HEAD_DOT ||
      dot->data.command.arg_count != 2 || dot->data.command.args[1]->type != AST_LIT_STRING)
    return 0;
  AstNode *recv = dot->data.command.args[0];
  /* Try peeling a deeper nested flat struct chain first (`$o->inner->x`). */
  AstNode *sub_root = NULL; int sub_sidx = -1, sub_fi = -1; uint32_t sub_off = 0;
  if (peel_flat_field_chain(cx, recv, &sub_root, &sub_sidx, &sub_fi, &sub_off)) {
    if (cx->sdefs[sub_sidx].flay[sub_fi].type_code == 14) {
      int csidx = cx->sdefs[sub_sidx].flay[sub_fi].child_sdef_idx;
      if (csidx >= 0 && sdef_ensure_flat(cx, csidx)) {
        int fi = sdef_find_field(&cx->sdefs[csidx],
                                 dot->data.command.args[1]->data.lit_string.value,
                                 dot->data.command.args[1]->data.lit_string.length);
        if (fi >= 0) {
          *out_root = sub_root;
          *out_leaf_sidx = csidx;
          *out_leaf_fi = fi;
          *out_total_off = sub_off + cx->sdefs[csidx].flay[fi].offset;
          return 1;
        }
      }
    }
    return 0;
  }
  int sidx = expr_flat_sdef(cx, recv);
  if (sidx < 0) return 0;
  int fi = sdef_find_field(&cx->sdefs[sidx],
                           dot->data.command.args[1]->data.lit_string.value,
                           dot->data.command.args[1]->data.lit_string.length);
  if (fi < 0) return 0;
  *out_root = recv;
  *out_leaf_sidx = sidx;
  *out_leaf_fi = fi;
  *out_total_off = cx->sdefs[sidx].flay[fi].offset;
  return 1;
}

static IrVal emit_fstruct_base_ptr(Cx *cx, IrVal sv) {
  IrVal mask = irb_const_i64(cx->f, cx->cur, (int64_t)0x00FFFFFFFFFFFFFFLL);
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, sv, mask);
}

/* Load a scalar field from a flat struct directly into its raw machine register (IRB_I32/I64/F32/F64). */
static IrVal emit_fstruct_load_raw(Cx *cx, IrVal sv, uint32_t byte_off, uint16_t type_code, int want_raw_rep) {
  (void)want_raw_rep;
  IrVal base = emit_fstruct_base_ptr(cx, sv);
  uint64_t off = 16u + (uint64_t)byte_off;
  switch (type_code) {
    case 0: return irb_load(cx->f, cx->cur, IRB_LOAD_I32_8S,  base, off, 0);
    case 1: return irb_load(cx->f, cx->cur, IRB_LOAD_I32_8U,  base, off, 0);
    case 2: return irb_load(cx->f, cx->cur, IRB_LOAD_I32_16S, base, off, 0);
    case 3: return irb_load(cx->f, cx->cur, IRB_LOAD_I32_16U, base, off, 0);
    case 4: return irb_load(cx->f, cx->cur, IRB_LOAD_I32,     base, off, 0);
    case 5: return irb_load(cx->f, cx->cur, IRB_LOAD_I32,     base, off, 0);
    case 6: return irb_load(cx->f, cx->cur, IRB_LOAD_I64,     base, off, 0);
    case 7: return irb_load(cx->f, cx->cur, IRB_LOAD_I64,     base, off, 0);
    case 8: return irb_load(cx->f, cx->cur, IRB_LOAD_F32,     base, off, 0);
    case 9: return irb_load(cx->f, cx->cur, IRB_LOAD_F64,     base, off, 0);
    default: return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  }
}

/* Load a field from a flat struct at cumulative byte offset `total_off`, returning a tagged JaclVal. */
static IrVal emit_fstruct_load_field_at(Cx *cx, IrVal sv, int sidx, int fi, uint32_t total_off) {
  uint16_t tc = cx->sdefs[sidx].flay[fi].type_code;
  uint32_t fsz = cx->sdefs[sidx].flay[fi].size;
  uint64_t aux = cx->sdefs[sidx].flay[fi].aux;
  int child_sidx = cx->sdefs[sidx].flay[fi].child_sdef_idx;
  uint64_t off = 16u + (uint64_t)total_off;

  if (tc <= 4) {
    IrVal w = emit_fstruct_load_raw(cx, sv, total_off, tc, REP_I32);
    return box_i32(cx, w);
  }
  if (tc == 5) {
    IrVal base = emit_fstruct_base_ptr(cx, sv);
    IrVal w32 = irb_load(cx->f, cx->cur, IRB_LOAD_I32, base, off, 0);
    IrVal w64 = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, w32);
    IrVal a[] = {cx->sp, w64};
    return emit_rt_call(cx, "jacl_i64_box", a, 2);
  }
  if (tc == 6 || tc == 7) {
    IrVal base = emit_fstruct_base_ptr(cx, sv);
    IrVal w = irb_load(cx->f, cx->cur, IRB_LOAD_I64, base, off, 0);
    IrVal a[] = {cx->sp, w};
    return emit_rt_call(cx, tc == 7 ? "jacl_u64_box" : "jacl_i64_box", a, 2);
  }
  if (tc == 8) {
    IrVal base = emit_fstruct_base_ptr(cx, sv);
    IrVal bits32 = irb_load(cx->f, cx->cur, IRB_LOAD_I32, base, off, 0);
    IrVal bits64 = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, bits32);
    return box_f32_bits(cx, bits64);
  }
  if (tc == 9) {
    IrVal base = emit_fstruct_base_ptr(cx, sv);
    IrVal bits = irb_load(cx->f, cx->cur, IRB_LOAD_I64, base, off, 0);
    IrVal a[] = {cx->sp, bits};
    return emit_rt_call(cx, "jacl_f64_box", a, 2);
  }
  if (tc == 10) {
    IrVal base = emit_fstruct_base_ptr(cx, sv);
    IrVal b = irb_load(cx->f, cx->cur, IRB_LOAD_I32_8U, base, off, 0);
    IrVal nz = irb_intcmp(cx->f, cx->cur, IRB_I32, IRB_NE, b, irb_const_i32(cx->f, cx->cur, 0));
    IrVal bz = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, nz);
    return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, bz, irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE));
  }
  if (tc == 13) {
    IrVal base = emit_fstruct_base_ptr(cx, sv);
    IrVal fn = irb_load(cx->f, cx->cur, IRB_LOAD_I64, base, off, 0);
    IrVal tag = irb_const_i64(cx->f, cx->cur, (int64_t)((uint64_t)0x17 << 56));
    return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, fn, tag);
  }
  if (tc == 15) {
    /* Zero-copy aliasing JACL_TAG_FBUF view over the flat struct's inline bytes! */
    int32_t ec = (int32_t)(aux >> 32);
    int32_t cnt = (int32_t)(aux & 0xFFFFFFFFu);
    IrVal a[] = {
      cx->sp, sv,
      irb_const_i64(cx->f, cx->cur, (int64_t)(8u + total_off)),
      irb_const_i64(cx->f, cx->cur, (int64_t)cnt),
      irb_const_i64(cx->f, cx->cur, (int64_t)ec)
    };
    return emit_rt_call(cx, "jacl_fbuf_subview_blob", a, 5);
  }
  if (tc == 14 && child_sidx >= 0) {
    int psv = pin_push(cx, sv);
    IrVal dptr = sdef_emit_desc(cx, child_sidx);
    IrVal na[] = {cx->sp, dptr};
    IrVal dst = emit_rt_call(cx, "jacl_fstruct_new", na, 2);
    sv = pin_get(cx, psv);
    pin_drop(cx, psv);
    if (fsz > 0) {
      IrVal dbase = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_ADD, emit_fstruct_base_ptr(cx, dst),
                               irb_const_i64(cx->f, cx->cur, 16));
      IrVal sbase = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_ADD, emit_fstruct_base_ptr(cx, sv),
                               irb_const_i64(cx->f, cx->cur, (int64_t)off));
      irb_mem_copy(cx->f, cx->cur, dbase, sbase, irb_const_i64(cx->f, cx->cur, (int64_t)fsz));
    }
    return dst;
  }
  if (tc == 11) {
    IrVal base = emit_fstruct_base_ptr(cx, sv);
    IrVal addr = irb_load(cx->f, cx->cur, IRB_LOAD_I64, base, off, 0);
    IrVal ba[] = {cx->sp, addr};
    IrVal boxed = emit_rt_call(cx, "jacl_u64_box", ba, 2);
    int pb = pin_push(cx, boxed);
    IrVal tn = compile_string_literal(cx, "void", 4);
    boxed = pin_get(cx, pb);
    pin_drop(cx, pb);
    IrVal ca[] = {cx->sp, boxed, tn};
    return emit_rt_call(cx, "jacl_ptr_cast", ca, 3);
  }
  if (tc == 12) {
    int32_t ec = (int32_t)(aux & 0xFFFFFFFFu);
    static const int esz_tbl[11] = {1, 1, 2, 2, 4, 4, 8, 8, 4, 8, 1};
    int esz = (ec >= 0 && ec <= 10) ? esz_tbl[ec] : 8;
    IrVal base = emit_fstruct_base_ptr(cx, sv);
    IrVal ptr = irb_load(cx->f, cx->cur, IRB_LOAD_I64, base, off, 0);
    IrVal len = irb_load(cx->f, cx->cur, IRB_LOAD_I64, base, off + 8u, 0);
    IrVal a[] = {
      cx->sp, ptr, len, sv,
      irb_const_i64(cx->f, cx->cur, (int64_t)esz),
      irb_const_i64(cx->f, cx->cur, (int64_t)ec)
    };
    return emit_rt_call(cx, "jacl_slice_new", a, 6);
  }
  /* Fallback to runtime descriptor get. */
  int psv = pin_push(cx, sv);
  IrVal fname = compile_string_literal(cx, cx->sdefs[sidx].fn[fi], cx->sdefs[sidx].fl[fi]);
  sv = pin_get(cx, psv);
  pin_drop(cx, psv);
  IrVal a[] = {cx->sp, sv, fname};
  return emit_rt_call(cx, "jacl_fstruct_get", a, 3);
}

/* Store `val_node` into a flat struct field at cumulative byte offset `total_off`. */
static IrVal emit_fstruct_store_field_at(Cx *cx, IrVal sv, int sidx, int fi, uint32_t total_off, AstNode *val_node) {
  uint16_t tc = cx->sdefs[sidx].flay[fi].type_code;
  uint32_t fsz = cx->sdefs[sidx].flay[fi].size;
  uint64_t off = 16u + (uint64_t)total_off;
  int psv = pin_push(cx, sv);

  /* Fast raw-typed scalar stores: zero boxing / unboxing overhead! */
  if (tc <= 4 && (val_node->inferred_type == TYPE_I32 ||
                  (val_node->type == AST_LIT_INT && lit_fits_i32(val_node)))) {
    IrVal raw64 = compile_i32_tree_raw(cx, val_node);
    sv = pin_get(cx, psv);
    pin_drop(cx, psv);
    if (cx->failed) return 0;
    IrVal w32 = unbox_i32(cx, raw64);
    IrVal base = emit_fstruct_base_ptr(cx, sv);
    IrStoreOp sop = (tc <= 1) ? IRB_STORE_I32_8 : (tc <= 3) ? IRB_STORE_I32_16 : IRB_STORE_I32;
    irb_store(cx->f, cx->cur, sop, base, w32, off, 0);
    return box_i32(cx, w32);
  }
  if (tc == 5 && val_node->inferred_type == TYPE_U32) {
    IrVal raw64 = compile_uint_tree_raw(cx, val_node, 32);
    sv = pin_get(cx, psv);
    pin_drop(cx, psv);
    if (cx->failed) return 0;
    IrVal w32 = unbox_i32(cx, raw64);
    irb_store(cx->f, cx->cur, IRB_STORE_I32, emit_fstruct_base_ptr(cx, sv), w32, off, 0);
    return raw_to_tagged(cx, raw64, REP_U32);
  }
  if (tc == 6 && val_node->inferred_type == TYPE_I64) {
    IrVal raw64 = compile_i64_tree(cx, val_node);
    sv = pin_get(cx, psv);
    pin_drop(cx, psv);
    if (cx->failed) return 0;
    irb_store(cx->f, cx->cur, IRB_STORE_I64, emit_fstruct_base_ptr(cx, sv), raw64, off, 0);
    return raw_to_tagged(cx, raw64, REP_I64);
  }
  if (tc == 7 && val_node->inferred_type == TYPE_U64) {
    IrVal raw64 = compile_uint_tree_raw(cx, val_node, 64);
    sv = pin_get(cx, psv);
    pin_drop(cx, psv);
    if (cx->failed) return 0;
    irb_store(cx->f, cx->cur, IRB_STORE_I64, emit_fstruct_base_ptr(cx, sv), raw64, off, 0);
    return raw_to_tagged(cx, raw64, REP_U64);
  }
  if (tc == 8 && (val_node->inferred_type == TYPE_F32 || val_node->type == AST_LIT_FLOAT)) {
    IrVal bits64 = compile_float_tree_raw(cx, val_node, 0);
    sv = pin_get(cx, psv);
    pin_drop(cx, psv);
    if (cx->failed) return 0;
    IrVal bits32 = unbox_i32(cx, bits64);
    irb_store(cx->f, cx->cur, IRB_STORE_I32, emit_fstruct_base_ptr(cx, sv), bits32, off, 0);
    return box_f32_bits(cx, bits64);
  }
  if (tc == 9 && (val_node->inferred_type == TYPE_F64 || val_node->type == AST_LIT_FLOAT)) {
    IrVal bits64 = compile_float_tree_raw(cx, val_node, 1);
    sv = pin_get(cx, psv);
    pin_drop(cx, psv);
    if (cx->failed) return 0;
    irb_store(cx->f, cx->cur, IRB_STORE_I64, emit_fstruct_base_ptr(cx, sv), bits64, off, 0);
    return raw_to_tagged(cx, bits64, REP_F64);
  }

  /* General path: compile val as JaclVal, then store into flat bytes. */
  IrVal val = compile_expr(cx, val_node);
  sv = pin_get(cx, psv);
  pin_drop(cx, psv);
  if (cx->failed) return 0;

  if (tc <= 5) {
    int pv = pin_push(cx, val);
    int ps = pin_push(cx, sv);
    IrVal ua[] = {cx->sp, val};
    IrVal raw64 = emit_rt_call(cx, tc == 5 ? "jacl_u64_unbox" : "jacl_i64_unbox", ua, 2);
    sv = pin_get(cx, ps); val = pin_get(cx, pv);
    pin_release(cx, pv, 2);
    IrVal w32 = unbox_i32(cx, raw64);
    IrStoreOp sop = (tc <= 1) ? IRB_STORE_I32_8 : (tc <= 3) ? IRB_STORE_I32_16 : IRB_STORE_I32;
    irb_store(cx->f, cx->cur, sop, emit_fstruct_base_ptr(cx, sv), w32, off, 0);
    return val;
  }
  if (tc == 6 || tc == 7) {
    int pv = pin_push(cx, val);
    int ps = pin_push(cx, sv);
    IrVal ua[] = {cx->sp, val};
    IrVal raw64 = emit_rt_call(cx, tc == 7 ? "jacl_u64_unbox" : "jacl_i64_unbox", ua, 2);
    sv = pin_get(cx, ps); val = pin_get(cx, pv);
    pin_release(cx, pv, 2);
    irb_store(cx->f, cx->cur, IRB_STORE_I64, emit_fstruct_base_ptr(cx, sv), raw64, off, 0);
    return val;
  }
  if (tc == 8 || tc == 9) {
    int pv = pin_push(cx, val);
    int ps = pin_push(cx, sv);
    IrVal ua[] = {cx->sp, val};
    IrVal raw64 = emit_rt_call(cx, tc == 9 ? "jacl_f64_unbox" : "jacl_f32_unbox", ua, 2);
    sv = pin_get(cx, ps); val = pin_get(cx, pv);
    pin_release(cx, pv, 2);
    if (tc == 8) irb_store(cx->f, cx->cur, IRB_STORE_I32, emit_fstruct_base_ptr(cx, sv), unbox_i32(cx, raw64), off, 0);
    else         irb_store(cx->f, cx->cur, IRB_STORE_I64, emit_fstruct_base_ptr(cx, sv), raw64, off, 0);
    return val;
  }
  if (tc == 10) {
    IrVal b = emit_truthy(cx, val);
    irb_store(cx->f, cx->cur, IRB_STORE_I32_8, emit_fstruct_base_ptr(cx, sv), b, off, 0);
    return val;
  }
  if (tc == 14) {
    if (fsz > 0) {
      IrVal dbase = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_ADD, emit_fstruct_base_ptr(cx, sv),
                               irb_const_i64(cx->f, cx->cur, (int64_t)off));
      IrVal sbase = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_ADD, emit_fstruct_base_ptr(cx, val),
                               irb_const_i64(cx->f, cx->cur, 16));
      irb_mem_copy(cx->f, cx->cur, dbase, sbase, irb_const_i64(cx->f, cx->cur, (int64_t)fsz));
    }
    return val;
  }
  if (tc == 11) {
    int pv = pin_push(cx, val);
    int ps = pin_push(cx, sv);
    IrVal pa[] = {cx->sp, val};
    IrVal addr = emit_rt_call(cx, "jacl_raw_ptr", pa, 2);
    sv = pin_get(cx, ps); val = pin_get(cx, pv);
    pin_release(cx, pv, 2);
    irb_store(cx->f, cx->cur, IRB_STORE_I64, emit_fstruct_base_ptr(cx, sv), addr, off, 0);
    return val;
  }
  if (tc == 12) {
    int pv = pin_push(cx, val);
    int ps = pin_push(cx, sv);
    IrVal pa[] = {cx->sp, val};
    IrVal ptr = emit_rt_call(cx, "jacl_slice_ptr_raw", pa, 2);
    int pp = pin_push(cx, ptr);
    IrVal la[] = {cx->sp, pin_get(cx, pv)};
    IrVal len = emit_rt_call(cx, "jacl_slice_len_raw", la, 2);
    ptr = pin_get(cx, pp); sv = pin_get(cx, ps); val = pin_get(cx, pv);
    pin_release(cx, pv, 3);
    IrVal base = emit_fstruct_base_ptr(cx, sv);
    irb_store(cx->f, cx->cur, IRB_STORE_I64, base, ptr, off, 0);
    irb_store(cx->f, cx->cur, IRB_STORE_I64, base, len, off + 8u, 0);
    return val;
  }
  if (tc == 13) {
    int pv = pin_push(cx, val);
    int ps = pin_push(cx, sv);
    IrVal fa[] = {cx->sp, val};
    IrVal fn = emit_rt_call(cx, "jacl_closure_fn", fa, 2);
    sv = pin_get(cx, ps); val = pin_get(cx, pv);
    pin_release(cx, pv, 2);
    irb_store(cx->f, cx->cur, IRB_STORE_I64, emit_fstruct_base_ptr(cx, sv), fn, off, 0);
    return val;
  }
  if (tc == 15) {
    int pv = pin_push(cx, val);
    int ps = pin_push(cx, sv);
    IrVal pa[] = {cx->sp, val};
    IrVal src = emit_rt_call(cx, "jacl_raw_ptr", pa, 2);
    sv = pin_get(cx, ps); val = pin_get(cx, pv);
    pin_release(cx, pv, 2);
    if (fsz > 0) {
      IrVal dbase = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_ADD, emit_fstruct_base_ptr(cx, sv),
                               irb_const_i64(cx->f, cx->cur, (int64_t)off));
      irb_mem_copy(cx->f, cx->cur, dbase, src, irb_const_i64(cx->f, cx->cur, (int64_t)fsz));
    }
    return val;
  }
  /* Final fallback to jacl_fstruct_put. */
  int pv = pin_push(cx, val);
  int ps = pin_push(cx, sv);
  IrVal fname = compile_string_literal(cx, cx->sdefs[sidx].fn[fi], cx->sdefs[sidx].fl[fi]);
  sv = pin_get(cx, ps); val = pin_get(cx, pv);
  pin_release(cx, pv, 2);
  IrVal a[] = {cx->sp, sv, fname, val};
  return emit_rt_call(cx, "jacl_fstruct_put", a, 4);
}

/* Compute LP64 LE sizeof/alignof for a type AST node (fallback when typer did not stamp inferred_buf_len). */
static int cg_type_node_layout(Cx *cx, AstNode *tn, uint32_t *out_sz, uint32_t *out_al) {
  if (!tn) return 0;
  if (tn->type == AST_LIT_STRING) {
    const char *s = tn->data.lit_string.value;
    uint32_t l = tn->data.lit_string.length;
    if (cg_scalar_type_code(s, l, out_sz, out_al) >= 0) return 1;
    int sidx = sdef_index(cx, s, l);
    if (sidx >= 0 && sdef_ensure_flat(cx, sidx)) {
      *out_sz = cx->sdefs[sidx].byte_size;
      *out_al = cx->sdefs[sidx].byte_align;
      return 1;
    }
    return 0;
  }
  if (tn->type == AST_COMMAND && tn->data.command.head && tn->data.command.head->type == AST_LIT_STRING) {
    const char *h = tn->data.command.head->data.lit_string.value;
    uint32_t hl = tn->data.command.head->data.lit_string.length;
    if (hl == 3 && memcmp(h, "Ptr", 3) == 0)   { *out_sz = 8;  *out_al = 8; return 1; }
    if (hl == 5 && memcmp(h, "Slice", 5) == 0) { *out_sz = 16; *out_al = 8; return 1; }
    if (hl == 5 && memcmp(h, "FnPtr", 5) == 0) { *out_sz = 8;  *out_al = 8; return 1; }
    if (hl == 3 && memcmp(h, "Arr", 3) == 0)   { *out_sz = 24; *out_al = 8; return 1; }
    if (hl == 3 && memcmp(h, "Buf", 3) == 0 && tn->data.command.arg_count == 2 &&
        tn->data.command.args[0]->type == AST_LIT_INT) {
      uint32_t esz = 0, eal = 0;
      if (cg_type_node_layout(cx, tn->data.command.args[1], &esz, &eal)) {
        *out_sz = (uint32_t)tn->data.command.args[0]->data.lit_int.value * esz;
        *out_al = eal;
        return 1;
      }
    }
  }
  return 0;
}

static int cg_sizeof_alignof_node(Cx *cx, AstNode *node, uint32_t *out_val) {
  if (!node || node->type != AST_COMMAND || node->data.command.arg_count != 1) return 0;
  if (node->inferred_buf_len > 0) { *out_val = node->inferred_buf_len; return 1; }
  uint32_t sz = 0, al = 0;
  if (!cg_type_node_layout(cx, node->data.command.args[0], &sz, &al)) return 0;
  *out_val = (node->data.command.head_id == HEAD_ALIGNOF) ? al : sz;
  return 1;
}

/* `noinline`: these exist ONLY to keep each emitted function under the host optimizer's limit,
 * and each is called exactly once — at -O2 clang would inline it straight back and undo the
 * split (measured: without this the caller's estimated emitted size barely moves). */
__attribute__((noinline))
static IrVal compile_cmd_struct_forms(Cx *cx, AstNode *node, uint16_t hid, int *handled) {
  *handled = 1;
  /* Struct constructor `[Point x 1 y 2]` — named (field value) pairs; declared
   * fields not given stay zero-initialized. */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING) {
    int sidx = sdef_index(cx, node->data.command.head->data.lit_string.value,
                          node->data.command.head->data.lit_string.length);
    if (sidx >= 0) {
      SDef *sd = &cx->sdefs[sidx];
      int is_flat = sdef_ensure_flat(cx, sidx);
      /* Base: every field at its type's zero default (structs zero recursively). */
      IrVal sv = emit_struct_zero(cx, sd, 0);
      uint32_t argc2 = node->data.command.arg_count;
      for (uint32_t i = 0; i + 1 < argc2; i += 2) {
        if (node->data.command.args[i]->type != AST_LIT_STRING) {
          cx_fail(cx, "struct constructor expects `field value` pairs"); return 0;
        }
        const char *fn = node->data.command.args[i]->data.lit_string.value;
        uint32_t fl = node->data.command.args[i]->data.lit_string.length;
        if (is_flat) {
          int fi = sdef_find_field(&cx->sdefs[sidx], fn, fl);
          if (fi < 0) { cx_failf(cx, "codegen: unknown field '%.*s' in struct constructor", fn, fl); return 0; }
          int psv = pin_push(cx, sv);
          (void)emit_fstruct_store_field_at(cx, sv, sidx, fi, cx->sdefs[sidx].flay[fi].offset,
                                            node->data.command.args[i + 1]);
          sv = pin_get(cx, psv);
          pin_drop(cx, psv);
          if (cx->failed) return 0;
        } else {
          int spm = pin_mark(cx);
          (void)pin_push(cx, sv);
          (void)pin_push(cx, compile_string_literal(cx, fn, fl));
          IrVal val = compile_expr(cx, node->data.command.args[i + 1]);
          if (cx->failed) return 0;
          sv = pin_get(cx, spm);
          IrVal fname = pin_get(cx, spm + 1);
          pin_release(cx, spm, 2);
          IrVal pa[] = {cx->sp, sv, fname, val};
          (void)emit_rt_call(cx, "jacl_struct_put", pa, 4);
        }
      }
      return sv;
    }
  }

  /* `[sizeof T]` / `[alignof T]` — compile-time LP64 LE layout constants (#337, #340). */
  if ((hid == HEAD_SIZEOF || hid == HEAD_ALIGNOF) && node->data.command.arg_count == 1) {
    uint32_t val = 0;
    if (!cg_sizeof_alignof_node(cx, node, &val)) {
      cx_fail(cx, "sizeof/alignof expects a static C-ABI type"); return 0;
    }
    IrVal a[] = {cx->sp, irb_const_i64(cx->f, cx->cur, (int64_t)val)};
    return emit_rt_call(cx, "jacl_u64_box", a, 2);
  }

  /* `output S` — compile-time Unir stream output schema declaration (#210): no-op at runtime. */
  if (hid == HEAD_OUTPUT) {
    return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  }

  /* `[schema-desc Name]` / `[schema-of Name]` / `[emit $v Name]` (#371):
   * lower a declared `schema` (or flat `struct`) into its canonical pre-order
   * Unir ConnectionSchema map (matching unir-schemac's type order & fingerprint). */
  if (((hid == HEAD_SCHEMA_DESC || hid == HEAD_SCHEMA_OF) && node->data.command.arg_count == 1 &&
       node->data.command.args[0]->type == AST_LIT_STRING) ||
      (hid == HEAD_EMIT && node->data.command.arg_count == 2 &&
       node->data.command.args[1]->type == AST_LIT_STRING &&
       schema_reg_find(&cx->schema_reg, node->data.command.args[1]->data.lit_string.value,
                       node->data.command.args[1]->data.lit_string.length) != NULL)) {
    AstNode *sn = (hid == HEAD_EMIT) ? node->data.command.args[1] : node->data.command.args[0];
    SchemaTable tbl;
    char serr[192];
    serr[0] = '\0';
    if (!schema_build_table(&cx->schema_reg, sn->data.lit_string.value,
                            sn->data.lit_string.length, &tbl, serr, sizeof(serr))) {
      cx_fail(cx, serr[0] ? serr : "unknown schema");
      return 0;
    }

    int pv = -1;
    IrVal emit_val = 0;
    if (hid == HEAD_EMIT) {
      emit_val = compile_expr(cx, node->data.command.args[0]);
      if (cx->failed) return 0;
      pv = pin_push(cx, emit_val);
    }

    /* Build `types` vec in exact pre-order. */
    IrVal va[] = {cx->sp};
    IrVal types_v = emit_rt_call(cx, "jacl_vec_empty", va, 1);
    int pt = pin_push(cx, types_v);

    for (uint32_t ti = 0; ti < tbl.count; ti++) {
      const SchemaTypeEntry *ent = &tbl.entries[ti];
      IrVal entry_v = 0;
      if (ent->tag == STYPE_PRIM) {
        entry_v = compile_string_literal(cx, ent->name, ent->name_len);
      } else if (ent->tag == STYPE_LIST || ent->tag == STYPE_OPTIONAL ||
                 ent->tag == STYPE_SECRET || ent->tag == STYPE_DECIMAL64 ||
                 ent->tag == STYPE_DECIMAL128) {
        const char *kname = (ent->tag == STYPE_LIST)       ? "list"
                          : (ent->tag == STYPE_OPTIONAL)   ? "optional"
                          : (ent->tag == STYPE_SECRET)     ? "secret"
                          : (ent->tag == STYPE_DECIMAL64)  ? "decimal64"
                                                           : "decimal128";
        int32_t kval = (ent->tag == STYPE_DECIMAL64 || ent->tag == STYPE_DECIMAL128)
                         ? (int32_t)ent->array_len : (int32_t)ent->elem_idx;
        IrVal ma[] = {cx->sp};
        IrVal m = emit_rt_call(cx, "jacl_map_empty", ma, 1);
        int pm = pin_push(cx, m);
        IrVal ks = compile_string_literal(cx, kname, (uint32_t)strlen(kname));
        m = pin_get(cx, pm); pin_drop(cx, pm);
        IrVal sa[] = {cx->sp, m, ks, irb_const_i64(cx->f, cx->cur, jaclval_i32(kval))};
        entry_v = emit_rt_call(cx, "jacl_map_set", sa, 4);
      } else if (ent->tag == STYPE_ARRAY) {
        IrVal ma[] = {cx->sp};
        IrVal am = emit_rt_call(cx, "jacl_map_empty", ma, 1);
        int pam = pin_push(cx, am);
        IrVal ke = compile_string_literal(cx, "elem", 4);
        am = pin_get(cx, pam); pin_drop(cx, pam);
        IrVal s1[] = {cx->sp, am, ke, irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)ent->elem_idx))};
        am = emit_rt_call(cx, "jacl_map_set", s1, 4);
        pam = pin_push(cx, am);
        IrVal kl = compile_string_literal(cx, "len", 3);
        am = pin_get(cx, pam); pin_drop(cx, pam);
        IrVal s2[] = {cx->sp, am, kl, irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)ent->array_len))};
        am = emit_rt_call(cx, "jacl_map_set", s2, 4);
        pam = pin_push(cx, am);
        IrVal ow = emit_rt_call(cx, "jacl_map_empty", ma, 1);
        int pow = pin_push(cx, ow);
        IrVal ka = compile_string_literal(cx, "array", 5);
        ow = pin_get(cx, pow); pin_drop(cx, pow);
        am = pin_get(cx, pam); pin_drop(cx, pam);
        IrVal s3[] = {cx->sp, ow, ka, am};
        entry_v = emit_rt_call(cx, "jacl_map_set", s3, 4);
      } else if (ent->tag == STYPE_STRUCT) {
        IrVal ma[] = {cx->sp};
        IrVal fvec = emit_rt_call(cx, "jacl_vec_empty", ma, 1);
        int pfv = pin_push(cx, fvec);
        for (uint32_t fi = 0; fi < ent->member_count; fi++) {
          IrVal fm = emit_rt_call(cx, "jacl_map_empty", ma, 1);
          int pfm = pin_push(cx, fm);
          IrVal kn = compile_string_literal(cx, "name", 4);
          int pkn = pin_push(cx, kn);
          IrVal vn = compile_string_literal(cx, ent->member_names[fi], ent->member_name_lens[fi]);
          kn = pin_get(cx, pkn); pin_drop(cx, pkn);
          fm = pin_get(cx, pfm); pin_drop(cx, pfm);
          IrVal s1[] = {cx->sp, fm, kn, vn};
          fm = emit_rt_call(cx, "jacl_map_set", s1, 4);
          pfm = pin_push(cx, fm);
          IrVal kt = compile_string_literal(cx, "type", 4);
          fm = pin_get(cx, pfm); pin_drop(cx, pfm);
          IrVal s2[] = {cx->sp, fm, kt, irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)ent->member_type_idxs[fi]))};
          fm = emit_rt_call(cx, "jacl_map_set", s2, 4);
          fvec = pin_get(cx, pfv);
          IrVal vp[] = {cx->sp, fvec, fm};
          fvec = emit_rt_call(cx, "jacl_vec_push", vp, 3);
          pin_drop(cx, pfv);
          pfv = pin_push(cx, fvec);
        }
        IrVal sm = emit_rt_call(cx, "jacl_map_empty", ma, 1);
        int psm = pin_push(cx, sm);
        IrVal kn = compile_string_literal(cx, "name", 4);
        int pkn = pin_push(cx, kn);
        IrVal vn = compile_string_literal(cx, ent->name, ent->name_len);
        kn = pin_get(cx, pkn); pin_drop(cx, pkn);
        sm = pin_get(cx, psm); pin_drop(cx, psm);
        IrVal s1[] = {cx->sp, sm, kn, vn};
        sm = emit_rt_call(cx, "jacl_map_set", s1, 4);
        psm = pin_push(cx, sm);
        IrVal kf = compile_string_literal(cx, "fields", 6);
        sm = pin_get(cx, psm); pin_drop(cx, psm);
        fvec = pin_get(cx, pfv); pin_drop(cx, pfv);
        IrVal s2[] = {cx->sp, sm, kf, fvec};
        sm = emit_rt_call(cx, "jacl_map_set", s2, 4);
        psm = pin_push(cx, sm);
        IrVal ow = emit_rt_call(cx, "jacl_map_empty", ma, 1);
        int pow = pin_push(cx, ow);
        IrVal ks = compile_string_literal(cx, "struct", 6);
        ow = pin_get(cx, pow); pin_drop(cx, pow);
        sm = pin_get(cx, psm); pin_drop(cx, psm);
        IrVal s3[] = {cx->sp, ow, ks, sm};
        entry_v = emit_rt_call(cx, "jacl_map_set", s3, 4);
      } else if (ent->tag == STYPE_SUM) {
        IrVal ma[] = {cx->sp};
        IrVal vvec = emit_rt_call(cx, "jacl_vec_empty", ma, 1);
        int pvv = pin_push(cx, vvec);
        for (uint32_t vi = 0; vi < ent->member_count; vi++) {
          IrVal vm = emit_rt_call(cx, "jacl_map_empty", ma, 1);
          int pvm = pin_push(cx, vm);
          IrVal kn = compile_string_literal(cx, "name", 4);
          int pkn = pin_push(cx, kn);
          IrVal vn = compile_string_literal(cx, ent->member_names[vi], ent->member_name_lens[vi]);
          kn = pin_get(cx, pkn); pin_drop(cx, pkn);
          vm = pin_get(cx, pvm); pin_drop(cx, pvm);
          IrVal s1[] = {cx->sp, vm, kn, vn};
          vm = emit_rt_call(cx, "jacl_map_set", s1, 4);
          if (ent->member_has_type[vi]) {
            pvm = pin_push(cx, vm);
            IrVal kt = compile_string_literal(cx, "type", 4);
            vm = pin_get(cx, pvm); pin_drop(cx, pvm);
            IrVal s2[] = {cx->sp, vm, kt, irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)ent->member_type_idxs[vi]))};
            vm = emit_rt_call(cx, "jacl_map_set", s2, 4);
          }
          vvec = pin_get(cx, pvv);
          IrVal vp[] = {cx->sp, vvec, vm};
          vvec = emit_rt_call(cx, "jacl_vec_push", vp, 3);
          pin_drop(cx, pvv);
          pvv = pin_push(cx, vvec);
        }
        IrVal sm = emit_rt_call(cx, "jacl_map_empty", ma, 1);
        int psm = pin_push(cx, sm);
        IrVal kn = compile_string_literal(cx, "name", 4);
        int pkn = pin_push(cx, kn);
        IrVal vn = compile_string_literal(cx, ent->name, ent->name_len);
        kn = pin_get(cx, pkn); pin_drop(cx, pkn);
        sm = pin_get(cx, psm); pin_drop(cx, psm);
        IrVal s1[] = {cx->sp, sm, kn, vn};
        sm = emit_rt_call(cx, "jacl_map_set", s1, 4);
        psm = pin_push(cx, sm);
        IrVal kt = compile_string_literal(cx, "tag", 3);
        sm = pin_get(cx, psm); pin_drop(cx, psm);
        IrVal s2[] = {cx->sp, sm, kt, irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)ent->tag_bytes))};
        sm = emit_rt_call(cx, "jacl_map_set", s2, 4);
        psm = pin_push(cx, sm);
        IrVal kv = compile_string_literal(cx, "variants", 8);
        sm = pin_get(cx, psm); pin_drop(cx, psm);
        vvec = pin_get(cx, pvv); pin_drop(cx, pvv);
        IrVal s3[] = {cx->sp, sm, kv, vvec};
        sm = emit_rt_call(cx, "jacl_map_set", s3, 4);
        psm = pin_push(cx, sm);
        IrVal ow = emit_rt_call(cx, "jacl_map_empty", ma, 1);
        int pow = pin_push(cx, ow);
        IrVal ks = compile_string_literal(cx, "sum", 3);
        ow = pin_get(cx, pow); pin_drop(cx, pow);
        sm = pin_get(cx, psm); pin_drop(cx, psm);
        IrVal s4[] = {cx->sp, ow, ks, sm};
        entry_v = emit_rt_call(cx, "jacl_map_set", s4, 4);
      }
      types_v = pin_get(cx, pt);
      IrVal vp[] = {cx->sp, types_v, entry_v};
      types_v = emit_rt_call(cx, "jacl_vec_push", vp, 3);
      pin_drop(cx, pt);
      pt = pin_push(cx, types_v);
    }

    /* Build `substreams: [{ "name": "values", "type": root_idx, "profile": profile }]`. */
    IrVal ma[] = {cx->sp};
    IrVal sub = emit_rt_call(cx, "jacl_map_empty", ma, 1);
    int psub = pin_push(cx, sub);
    IrVal kn = compile_string_literal(cx, "name", 4);
    int pkn = pin_push(cx, kn);
    IrVal vn = compile_string_literal(cx, "values", 6);
    kn = pin_get(cx, pkn); pin_drop(cx, pkn);
    sub = pin_get(cx, psub); pin_drop(cx, psub);
    IrVal ss1[] = {cx->sp, sub, kn, vn};
    sub = emit_rt_call(cx, "jacl_map_set", ss1, 4);
    psub = pin_push(cx, sub);
    IrVal kt = compile_string_literal(cx, "type", 4);
    sub = pin_get(cx, psub); pin_drop(cx, psub);
    IrVal ss2[] = {cx->sp, sub, kt, irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)tbl.root_idx))};
    sub = emit_rt_call(cx, "jacl_map_set", ss2, 4);
    psub = pin_push(cx, sub);
    IrVal kp = compile_string_literal(cx, "profile", 7);
    sub = pin_get(cx, psub); pin_drop(cx, psub);
    IrVal ss3[] = {cx->sp, sub, kp, irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)tbl.profile))};
    sub = emit_rt_call(cx, "jacl_map_set", ss3, 4);
    psub = pin_push(cx, sub);
    IrVal svec = emit_rt_call(cx, "jacl_vec_empty", ma, 1);
    sub = pin_get(cx, psub); pin_drop(cx, psub);
    IrVal svp[] = {cx->sp, svec, sub};
    svec = emit_rt_call(cx, "jacl_vec_push", svp, 3);
    int psv = pin_push(cx, svec);

    IrVal desc = emit_rt_call(cx, "jacl_map_empty", ma, 1);
    int pd = pin_push(cx, desc);
    IrVal kty = compile_string_literal(cx, "types", 5);
    desc = pin_get(cx, pd); pin_drop(cx, pd);
    types_v = pin_get(cx, pt); pin_drop(cx, pt);
    IrVal ds1[] = {cx->sp, desc, kty, types_v};
    desc = emit_rt_call(cx, "jacl_map_set", ds1, 4);
    pd = pin_push(cx, desc);
    IrVal kss = compile_string_literal(cx, "substreams", 10);
    desc = pin_get(cx, pd); pin_drop(cx, pd);
    svec = pin_get(cx, psv); pin_drop(cx, psv);
    IrVal ds2[] = {cx->sp, desc, kss, svec};
    desc = emit_rt_call(cx, "jacl_map_set", ds2, 4);

    if (hid == HEAD_SCHEMA_DESC) return desc;
    IrVal sca[] = {cx->sp, desc};
    IrVal sch = emit_rt_call(cx, "jacl_schema", sca, 2);
    if (hid == HEAD_SCHEMA_OF) return sch;
    emit_val = pin_get(cx, pv); pin_drop(cx, pv);
    IrVal ea[] = {cx->sp, emit_val, sch};
    return emit_rt_call(cx, "jacl_emit_as", ea, 3);
  }

  /* `[frame-view S $bytes]` — validate byte length and decode Unir flat frame into struct S (#210). */
  if (hid == HEAD_FRAME_VIEW && node->data.command.arg_count == 2 &&
      node->data.command.args[0]->type == AST_LIT_STRING) {
    int sidx = sdef_index(cx, node->data.command.args[0]->data.lit_string.value,
                          node->data.command.args[0]->data.lit_string.length);
    if (sidx < 0 || !sdef_ensure_flat(cx, sidx)) {
      cx_fail(cx, "frame-view expects a flat static struct type"); return 0;
    }
    IrVal bytes = compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) return 0;
    int pb = pin_push(cx, bytes);
    IrVal dptr = sdef_emit_desc(cx, sidx);
    bytes = pin_get(cx, pb);
    pin_drop(cx, pb);
    IrVal a[] = {cx->sp, bytes, dptr};
    return emit_rt_call(cx, "jacl_frame_view", a, 3);
  }

  /* `[fstruct-to-bytes $s]` — serialize a flat struct's LP64 LE bytes into `[Buf N u8]` (#210). */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING &&
      node->data.command.head->data.lit_string.length == 16 &&
      memcmp(node->data.command.head->data.lit_string.value, "fstruct-to-bytes", 16) == 0 &&
      node->data.command.arg_count == 1) {
    IrVal sv = compile_expr(cx, node->data.command.args[0]);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, sv};
    return emit_rt_call(cx, "jacl_fstruct_to_bytes", a, 2);
  }

  /* `[unbox T $v]` — explicit dyn->static border crossing with #95 taint/secret refusal (#337).
   * (1-arg `[unbox $b]` falls through to BI[] -> jacl_box_get for box cells.) */
  if (hid == HEAD_UNBOX && node->data.command.arg_count == 2 &&
      node->data.command.args[0]->type == AST_LIT_STRING) {
    const char *tn = node->data.command.args[0]->data.lit_string.value;
    uint32_t tl = node->data.command.args[0]->data.lit_string.length;
    IrVal v = compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) return 0;
    int sidx = sdef_index(cx, tn, tl);
    if (sidx >= 0 && sdef_ensure_flat(cx, sidx)) {
      int pv = pin_push(cx, v);
      IrVal dptr = sdef_emit_desc(cx, sidx);
      v = pin_get(cx, pv);
      pin_drop(cx, pv);
      IrVal a[] = {cx->sp, v, dptr};
      return emit_rt_call(cx, "jacl_unbox_fstruct", a, 3);
    }
    int sc = cg_scalar_type_code(tn, tl, NULL, NULL);
    if (sc >= 0) {
      IrVal a[] = {cx->sp, v, irb_const_i64(cx->f, cx->cur, (int64_t)sc)};
      return emit_rt_call(cx, "jacl_unbox_scalar", a, 3);
    }
    cx_failf(cx, "unbox: unsupported static target type '%.*s'", tn, tl);
    return 0;
  }

  /* `[to TYPE V]` — cast (the TYPE word compiles as a string). */
  if (hid == HEAD_TO && node->data.command.arg_count == 2 &&
      node->data.command.args[0]->type == AST_LIT_STRING) {
    int tpm = pin_push(cx, compile_string_literal(cx, node->data.command.args[0]->data.lit_string.value,
                                                  node->data.command.args[0]->data.lit_string.length));
    IrVal v = compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) return 0;
    IrVal tn = pin_get(cx, tpm);
    pin_drop(cx, tpm);
    IrVal a[] = {cx->sp, v, tn};
    return emit_rt_call(cx, "jacl_to_cast", a, 3);
  }
  /* `[swap $ref $f]` — apply the closure to the deref'd value, store it back, and yield the new
   * value (box or atom). Atomic (jacl #152): the store is a compare-and-swap against the value `f`
   * was applied to (`jacl_box_cas`), and a lost race — another worker committed in between — reads
   * and applies again. A frame-threaded loop like emit_fire_watchers', since SSA values do not
   * cross blocks. `f` may therefore run more than once, as a retrying swap's does. */
  if (hid == HEAD_SWAP && node->data.command.arg_count == 2) {
    IrVal rc[2];
    if (!compile_operands(cx, node->data.command.args, 2, rc)) return 0;
    IrVal nil = irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    scope_enter(cx);
    env_define(cx, SW_REF, 7, rc[0], 0, 0);
    env_define(cx, SW_CLO, 7, rc[1], 0, 0);
    env_define(cx, SW_CUR, 7, nil, /*is_mut=*/1, 0);
    env_define(cx, SW_NEW, 7, nil, /*is_mut=*/1, 0);
    if (cx->failed || !frame_guard(cx)) { scope_exit(cx); return 0; }
    int wd = frame_width(cx);
    IrBlock attempt = new_i64_block(cx, wd);
    IrBlock done = new_i64_block(cx, wd);
    IrVal frame[IRB_MAX_FRAME + 2];
    fill_frame(cx, frame);
    irb_br(cx->f, cx->cur, attempt, frame, wd);

    enter_frame_block(cx, attempt);
    {
      IrVal ref = env_lookup(cx, SW_REF, 7)->value, clo = env_lookup(cx, SW_CLO, 7)->value;
      IrVal da[] = {cx->sp, ref};
      IrVal cur = emit_rt_call(cx, "jacl_box_get", da, 2);
      int pc = pin_push(cx, cur);                   /* the CAS compares with it */
      IrVal nv = emit_closure_invoke(cx, clo, &cur, 1, NULL, 0);
      cur = pin_get(cx, pc);
      pin_drop(cx, pc);
      ref = env_lookup(cx, SW_REF, 7)->value;
      IrVal ca[] = {cx->sp, ref, cur, nv};
      IrVal committed = emit_rt_call(cx, "jacl_box_cas", ca, 4);
      env_lookup(cx, SW_CUR, 7)->value = cur;
      env_lookup(cx, SW_NEW, 7)->value = nv;
      IrVal ctrue = irb_const_i64(cx->f, cx->cur, JACLVAL_TRUE);
      IrVal ok = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, committed, ctrue);
      fill_frame(cx, frame);
      irb_br_if(cx->f, cx->cur, ok, done, frame, wd, attempt, frame, wd);
    }
    enter_frame_block(cx, done);
    IrVal ref = env_lookup(cx, SW_REF, 7)->value;
    IrVal cur = env_lookup(cx, SW_CUR, 7)->value;
    IrVal nv = env_lookup(cx, SW_NEW, 7)->value;
    scope_exit(cx);
    IrVal r = emit_fire_watchers(cx, ref, cur, nv, nv);   /* atoms notify watchers (old, new) */
    if (cx->failed) return 0;
    return r;
  }

  /* `[reset $ref V]` — set the value and, for an atom, notify watchers (old, new). */
  if (hid == HEAD_RESET && node->data.command.arg_count == 2) {
    IrVal rv2[2];
    if (!compile_operands(cx, node->data.command.args, 2, rv2)) return 0;
    IrVal ref = rv2[0], v = rv2[1];
    IrVal da[] = {cx->sp, ref};
    IrVal old = emit_rt_call(cx, "jacl_box_get", da, 2);
    IrVal sa[] = {cx->sp, ref, v};
    (void)emit_rt_call(cx, "jacl_box_set", sa, 3);
    IrVal r = emit_fire_watchers(cx, ref, old, v, v);
    if (cx->failed) return 0;
    return r;
  }

  /* `[stack-trace]` — the trace captured at the most recent `error` (empty string if
   * none). Frames are recorded by the call-stack instrumentation (gated on wants_trace). */
  if (hid == HEAD_STACK_TRACE && node->data.command.arg_count == 0) {
    IrVal a[] = {cx->sp};
    return emit_rt_call(cx, "jacl_stack_trace", a, 1);
  }

  /* `[timeout D { body }]` — bound the body's sleep time to D. Opens a deadline, runs the
   * body inline, and closes it: an error value if the deadline fired, else the body value.
   * Cooperative (single-threaded), so only the body's sleeping is bounded, not CPU work. */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING &&
      node->data.command.head->data.lit_string.length == 7 &&
      memcmp(node->data.command.head->data.lit_string.value, "timeout", 7) == 0 &&
      node->data.command.arg_count == 2 && node->data.command.args[1]->type == AST_BLOCK) {
    IrVal d = compile_expr(cx, node->data.command.args[0]);
    if (cx->failed) return 0;
    IrVal ba[] = {cx->sp, d};
    (void)emit_rt_call(cx, "jacl_timeout_begin", ba, 2);
    /* the body is a block: it can move the emission point, but nothing from before it is
     * used afterwards (the timeout handle lives in the runtime), so no pin is needed */
    IrVal bv = compile_expr(cx, node->data.command.args[1]);
    if (cx->failed) return 0;
    IrVal ea[] = {cx->sp, bv};
    return emit_rt_call(cx, "jacl_timeout_end", ea, 2);
  }

  /* `[not COND]` — by name (no interned head id): boolean negation via jacl_not. */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING &&
      node->data.command.head->data.lit_string.length == 3 &&
      memcmp(node->data.command.head->data.lit_string.value, "not", 3) == 0 &&
      node->data.command.arg_count == 1) {
    IrVal v = compile_expr(cx, node->data.command.args[0]);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, v};
    return emit_rt_call(cx, "jacl_not", a, 2);
  }

  /* `[incr NAME]` / `[incr NAME AMOUNT]` — the prelude's counted-loop step sugar, by name:
   * increment the mutable binding NAME in place (`set NAME [+ $NAME amount]`, amount = 1). */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING &&
      node->data.command.head->data.lit_string.length == 4 &&
      memcmp(node->data.command.head->data.lit_string.value, "incr", 4) == 0 &&
      node->data.command.arg_count >= 1 &&
      node->data.command.args[0]->type == AST_LIT_STRING) {
    AstNode *namew = node->data.command.args[0];
    AstNode *vref = synth_varref(namew->data.lit_string.value, namew->data.lit_string.length);
    AstNode *amount = (node->data.command.arg_count >= 2) ? node->data.command.args[1] : synth_int(1);
    AstNode **plusargs = (AstNode **)calloc(2, sizeof(AstNode *));
    plusargs[0] = vref; plusargs[1] = amount;
    AstNode *plus = synth_command(synth_word("+", 1), plusargs, 2);
    AstNode **setargs = (AstNode **)calloc(2, sizeof(AstNode *));
    setargs[0] = namew; setargs[1] = plus;
    return compile_expr(cx, synth_command(synth_word("set", 3), setargs, 2));
  }

  /* `[assert COND]` — by name (no interned head id): nil or an error (which the
   * statement-position auto-return then propagates). */
  if (node->data.command.head && node->data.command.head->type == AST_LIT_STRING &&
      node->data.command.head->data.lit_string.length == 6 &&
      memcmp(node->data.command.head->data.lit_string.value, "assert", 6) == 0 &&
      node->data.command.arg_count >= 1) {
    /* Two forms: `[assert EXPR]` (single truthy check) and the predicate form
     * `[assert OP a b …]`, which evaluates `[OP a b …]` and asserts its truth. */
    AstNode *pred = node->data.command.arg_count == 1
                        ? node->data.command.args[0]
                        : synth_command(node->data.command.args[0], node->data.command.args + 1,
                                        node->data.command.arg_count - 1);
    return compile_assert(cx, pred);
  }

  /* `[panic]` / `[panic MSG]` — halt with a message (surfaced as a propagating error).
   * With no arg the message defaults to "panic". The prelude's `assert` macro expands
   * to `[if PRED {} { panic … }]`, so this is the failure sink for user macros. */
  if (hid == HEAD_PANIC) {
    IrVal msg = node->data.command.arg_count >= 1
                    ? compile_expr(cx, node->data.command.args[0])
                    : compile_string_literal(cx, "panic", 5);
    if (cx->failed) return 0;
    IrVal a[] = {cx->sp, msg};
    return emit_rt_call(cx, "jacl_panic", a, 2);
  }

  /* `[interpret SRC]` / `[interpret PRELUDE SRC]` — metacircular eval. There is no JACL
   * compiler in the AOT guest, so this resolves the "interp" host capability and ships the
   * source (and, for the 2-arg form, the allowed-name set) to the embedder. */
  if (hid == HEAD_INTERPRET) {
    if (node->data.command.arg_count == 1) {
      IrVal src = compile_expr(cx, node->data.command.args[0]);
      if (cx->failed) return 0;
      IrVal a[] = {cx->sp, src};
      return emit_rt_call(cx, "jacl_interpret1", a, 2);
    }
    if (node->data.command.arg_count == 2) {
      IrVal ps[2];
      if (!compile_operands(cx, node->data.command.args, 2, ps)) return 0;
      IrVal a[] = {cx->sp, ps[0], ps[1]};
      return emit_rt_call(cx, "jacl_interpret2", a, 3);
    }
    cx_fail(cx, "interpret expects 1 or 2 arguments");
    return 0;
  }

  /* The syntax builtins, in a staged macro body only: they read and build the plain-data syntax
   * values of codegen/selfhost/macro_staging/syn_rt.h, which exist only while a macro runs, and
   * the staging runtime (not the program's) defines them. [head a…] → synrt_*(sp, a…). A bare
   * `[gensym]` / `[gensym PREFIX]` here mints a name as one inside a syntax-quote does. */
  if (cx->staged_macro) {
    static const struct { HeadId hid; const char *fn; uint32_t arity; } SB[] = {
      {HEAD_SYNTAX_KIND,     "synrt_syntax_kind",     1},
      {HEAD_SYNTAX_DATUM,    "synrt_syntax_datum",    1},
      {HEAD_SYNTAX_HEAD,     "synrt_syntax_head",     1},
      {HEAD_SYNTAX_ARGS,     "synrt_syntax_args",     1},
      {HEAD_SYNTAX_COMMANDS, "synrt_syntax_commands", 1},
      {HEAD_SYNTAX_POS,      "synrt_syntax_pos",      1},
      {HEAD_SYNTAX_STR,      "synrt_syntax_str",      1},
      {HEAD_MAKE_SYNTAX,     "synrt_make_syntax2",    2},
      {HEAD_MAKE_SYNTAX,     "synrt_make_syntax3",    3},
      {HEAD_SYNTAX_ERROR,    "synrt_syntax_error1",   1},
      {HEAD_SYNTAX_ERROR,    "synrt_syntax_error2",   2},
    };
    AstNode *hd = node->data.command.head;
    uint32_t argc = node->data.command.arg_count;
    if (hd && hd->type == AST_LIT_STRING && hd->data.lit_string.length == 6 &&
        memcmp(hd->data.lit_string.value, "gensym", 6) == 0 && argc <= 1) {
      IrVal prefix = argc == 1 ? compile_expr(cx, node->data.command.args[0])
                               : irb_const_i64(cx->f, cx->cur, 0 /* JACL_NIL -> "g" */);
      if (cx->failed) return 0;
      IrVal ga[] = {cx->sp, prefix};
      return emit_rt_call(cx, "synrt_gensym", ga, 2);
    }
    int known = 0;
    for (size_t i = 0; i < sizeof SB / sizeof SB[0]; i++) {
      if (SB[i].hid != (HeadId)hid) continue;
      known = 1;
      if (SB[i].arity != argc) continue;
      IrVal ops[3];
      if (!compile_operands(cx, node->data.command.args, argc, ops)) return 0;
      IrVal a[4] = {cx->sp, ops[0], ops[1], ops[2]};
      return emit_rt_call(cx, SB[i].fn, a, (int)argc + 1);
    }
    if (known) {
      cx_failf(cx, "codegen: builtin '%.*s' got the wrong number of arguments",
               hd->data.lit_string.value, hd->data.lit_string.length);
      return 0;
    }
  }

  /* Fixed-arity builtins with JaclVal-uniform runtime entry points: [head a…] →
   * jacl_*(sp, a…). Checked after user procs, so a same-named proc wins. */
  {
    static const struct { HeadId hid; const char *fn; uint32_t arity; } BI[] = {
      {HEAD_TO_STRING,  "jacl_to_string",  1},
      {HEAD_VEC_GET,    "jacl_vec_get_at", 2},
      {HEAD_VEC_PUSH,   "jacl_vec_push_v", 2},
      {HEAD_VEC_SET,    "jacl_vec_set_at", 3},
      {HEAD_VEC_LEN,    "jacl_len",        1},
      {HEAD_VEC_SLICE,  "jacl_vec_slice",  3},
      {HEAD_RANGE_INCLUSIVE, "jacl_range_inclusive", 2},
      {HEAD_TILDE,      "jacl_not",        1},
      {HEAD_PTR_DEREF,  "jacl_ptr_deref",  1},
      {HEAD_PTR_OFFSET, "jacl_ptr_offset", 2},
      {HEAD_INDEX,      "jacl_index_op",   2},
      {HEAD_SLICE,      "jacl_slice_op",   3},
      {HEAD_MAP_GET,    "jacl_map_get",    2},
      {HEAD_MAP_SET,    "jacl_map_set",    3},
      {HEAD_MAP_HAS,    "jacl_map_has_v",  2},
      {HEAD_MAP_LEN,    "jacl_len",        1},
      {HEAD_MAP_REMOVE, "jacl_map_remove", 2},
      {HEAD_MAP_KEYS,   "jacl_map_keys_v", 1},
      {HEAD_MAP_VALS,   "jacl_map_vals_v", 1},
      {HEAD_ERROR_Q,    "jacl_is_error_v", 1},
      {HEAD_ERROR,      "jacl_error_new",  1},
      {HEAD_ERROR_VAL,  "jacl_error_val",  1},
      {HEAD_BOX,        "jacl_box_new",    1},
      {HEAD_DEREF,      "jacl_box_get",    1},
      {HEAD_UNBOX,      "jacl_box_get",    1},
      {HEAD_RESET,      "jacl_box_set",    2},
      {HEAD_BOX_Q,      "jacl_is_box_v",   1},
      {HEAD_ARR_GET,    "jacl_arr_get_at", 2},
      {HEAD_ARR_SET,    "jacl_arr_set_at", 3},
      {HEAD_ARR_PUSH,   "jacl_arr_push_v", 2},
      {HEAD_ARR_POP,    "jacl_arr_pop",    1},
      {HEAD_ARR_LEN,    "jacl_len",        1},
      {HEAD_BUF_GET,    "jacl_arr_get_at", 2},
      {HEAD_BUF_UGET,   "jacl_arr_get_at", 2},
      {HEAD_BUF_SET,    "jacl_arr_set_at", 3},
      {HEAD_BUF_USET,   "jacl_arr_set_at", 3},
      {HEAD_BUF_LEN,    "jacl_len",        1},
      {HEAD_BUF_STRING, "jacl_fbuf_string", 1},
      {HEAD_AS_SLICE,   "jacl_slice_from", 1},
      {HEAD_SLICE_LEN,  "jacl_slice_len_v", 1},
      {HEAD_SLICE_GET,  "jacl_slice_get",  2},
      {HEAD_SLICE_SET,  "jacl_slice_set",  3},
      {HEAD_BYTE_LENGTH, "jacl_byte_len",  1},
      {HEAD_STR_FIND,    "jacl_str_find",        2},
      {HEAD_STR_FIND,    "jacl_str_find_from",   3},
      {HEAD_SPLIT,       "jacl_str_split",       2},
      {HEAD_REPLACE,     "jacl_str_replace",     3},
      {HEAD_STARTS_WITH, "jacl_str_starts_with", 2},
      {HEAD_ENDS_WITH,   "jacl_str_ends_with",   2},
      {HEAD_READ_LINE,  "jacl_read_line",  0},
      {HEAD_TRY_READ_LINE, "jacl_try_read_line", 0},
      {HEAD_SLEEP,      "jacl_sleep",      1},
      {HEAD_ATOM,       "jacl_atom_new",   1},
      {HEAD_ATOM_Q,     "jacl_is_atom_v",  1},
      {HEAD_WATCH,      "jacl_watch",      3},
      {HEAD_UNWATCH,    "jacl_unwatch",    2},
      {HEAD_FUTURE_Q,   "jacl_is_future_v", 1},
      {HEAD_READ_FILE,   "jacl_read_file",   1},
      {HEAD_WRITE_FILE,  "jacl_write_file",  2},
      {HEAD_DELETE_FILE, "jacl_delete_file", 1},
      {HEAD_FILE_EXISTS, "jacl_file_exists", 1},
      {HEAD_LIST_DIR,    "jacl_list_dir",    1},
      {HEAD_FILE_INFO,   "jacl_file_info",   1},
      {HEAD_APPEND_FILE, "jacl_append_file", 2},
      {HEAD_RANGE,      "jacl_range_vec",  2},
      {HEAD_ASSERT_TYPE,"jacl_assert_type", 2},
      {HEAD_VEC_CONCAT, "jacl_vec_concat", 2},
      {HEAD_LINES,      "jacl_lines",      1},
      {HEAD_INTERPRET_PRELUDE, "jacl_interpret_prelude", 0},
      {HEAD_CHANNEL,    "jacl_channel",    0},
      {HEAD_CHANNEL,    "jacl_channel_n",  1},
      {HEAD_READ,       "jacl_chan_read",  2},
      {HEAD_WRITE,      "jacl_chan_write", 2},
      {HEAD_CLOSE,      "jacl_chan_close", 1},
      {HEAD_STDIN,      "jacl_stdin",      0},
      {HEAD_STDOUT,     "jacl_stdout",     0},
      {HEAD_STDERR,     "jacl_stderr",     0},
      {HEAD_ARGS,       "jacl_args",       0},
      {HEAD_EMIT,       "jacl_emit",       1},
      {HEAD_EMIT,       "jacl_emit_as",    2},
      {HEAD_SERVICE,    "jacl_service",    1},
      {HEAD_SERVICE,    "jacl_service_n",  2},
      {HEAD_SERVICE_CALL, "jacl_service_call", 2},
      {HEAD_SERVICE_EVENT, "jacl_service_event", 2},
      {HEAD_SERVICE_SEND, "jacl_service_send", 2},
      {HEAD_SERVICE_SCHEMA, "jacl_service_schema", 2},
      {HEAD_SCHEMA_INFO, "jacl_schema_info", 1},
      {HEAD_CAP_P,      "jacl_cap_p",      1},
      {HEAD_MUX,        "jacl_mux",        1},
      {HEAD_MUX,        "jacl_mux_n",      2},
      {HEAD_MUX,        "jacl_mux_opts",   3},
      {HEAD_MUX_STREAM, "jacl_mux_stream", 1},
      {HEAD_MUX_STREAM, "jacl_mux_stream_p", 2},
      {HEAD_MUX_ACCEPT, "jacl_mux_accept", 2},
      {HEAD_MUX_SEND,   "jacl_mux_send",   3},
      {HEAD_MUX_SEND,   "jacl_mux_send_entry", 4},
      {HEAD_MUX_RECV,   "jacl_mux_recv",   3},
      {HEAD_MUX_FINISH, "jacl_mux_finish", 2},
      {HEAD_MUX_RESET,  "jacl_mux_reset",  2},
      {HEAD_MUX_RESET,  "jacl_mux_reset_c", 3},
      {HEAD_MUX_CLOSE,  "jacl_mux_close",  1},
      {HEAD_STREAM_FS,  "jacl_stream_fs",  1},
      {HEAD_STREAM_FS,  "jacl_stream_fs_n", 2},
      {HEAD_STREAM_FS,  "jacl_stream_fs_opts", 3},
      {HEAD_STREAM_FS_CALL, "jacl_stream_fs_call", 2},
      {HEAD_STREAM_FS_CALL, "jacl_stream_fs_call_arg", 3},
      {HEAD_MOUNT_STAT, "jacl_mount_stat_def", 1},
      {HEAD_MOUNT_STAT, "jacl_mount_stat", 2},
      {HEAD_MOUNT_LIST, "jacl_mount_list_root", 0},
      {HEAD_MOUNT_LIST, "jacl_mount_list_def", 1},
      {HEAD_MOUNT_LIST, "jacl_mount_list", 2},
      {HEAD_MOUNT_READ, "jacl_mount_read_def", 1},
      {HEAD_MOUNT_READ, "jacl_mount_read", 2},
      {HEAD_CONN_CONNECT, "jacl_conn_connect", 2},
      {HEAD_CONN_CONNECT, "jacl_conn_connect_n", 3},
      {HEAD_CONN_SERVE,   "jacl_conn_serve",   2},
      {HEAD_CONN_SERVE,   "jacl_conn_serve_n", 3},
      {HEAD_CONN_SEND,    "jacl_conn_send",    3},
      {HEAD_CONN_RECV,    "jacl_conn_recv",    1},
      {HEAD_CONN_RECV,    "jacl_conn_recv_w",  2},
      {HEAD_CONN_CLOSE,   "jacl_conn_close",   1},
      {HEAD_RPC_CONNECT,  "jacl_rpc_connect",   2},
      {HEAD_RPC_CONNECT,  "jacl_rpc_connect_n", 3},
      {HEAD_RPC_SERVE,    "jacl_rpc_serve",     2},
      {HEAD_RPC_SERVE,    "jacl_rpc_serve_n",   3},
      {HEAD_RPC_SEND,     "jacl_rpc_send",      3},
      {HEAD_RPC_RECV,     "jacl_rpc_recv",      1},
      {HEAD_RPC_RECV,     "jacl_rpc_recv_w",    2},
      {HEAD_RPC_CALL,     "jacl_rpc_call",      4},
      {HEAD_RPC_CALL,     "jacl_rpc_call_w",    5},
      {HEAD_RPC_QUEUED,   "jacl_rpc_queued",    1},
      {HEAD_RPC_CLOSE,    "jacl_rpc_close",     1},
      {HEAD_CAPS,       "jacl_caps",       0},
      {HEAD_BINS,       "jacl_bins",       0},
      {HEAD_CAP_LABEL,  "jacl_cap_label",  1},
      {HEAD_HOME,       "jacl_home",       2},
      {HEAD_HOME_LIMITS, "jacl_home_limits", 1},
      {HEAD_HOME_PUT,   "jacl_home_put",   3},
      {HEAD_HOME_NEXT,  "jacl_home_next",  2},
      {HEAD_HOME_ENDED, "jacl_home_ended", 1},
      {HEAD_JOB_WAIT,   "jacl_job_wait",   1},
      {HEAD_REGION,     "jacl_region",     2},
      {HEAD_REGION_PRESENT, "jacl_region_present", 6},
      {HEAD_REGION_NEXT, "jacl_region_next", 2},
      {HEAD_REGION_CLOSE, "jacl_region_close", 1},
      {HEAD_FULL_SCREEN, "jacl_full_screen", 4},
      {HEAD_SCHEMA,     "jacl_schema",     1},
      {HEAD_TRANSCRIPT, "jacl_transcript", 3},
      {HEAD_TRANSCRIPT_LINE, "jacl_transcript_line", 2},
      {HEAD_TRANSCRIPT_LINE_FULL, "jacl_transcript_line_full", 5},
      {HEAD_TRANSCRIPT_LINE_FULL, "jacl_transcript_line_full_overlay", 6},
      {HEAD_TRANSCRIPT_OVERLAY, "jacl_transcript_overlay", 6},
      {HEAD_TRANSCRIPT_JOB_BLOCK, "jacl_transcript_job_block", 1},
      {HEAD_TRANSCRIPT_BLOCK, "jacl_transcript_block", 4},
      {HEAD_TRANSCRIPT_OUTPUT, "jacl_transcript_output", 3},
      {HEAD_TRANSCRIPT_PUSH, "jacl_transcript_push", 3},
      {HEAD_TRANSCRIPT_WRITE, "jacl_transcript_write", 3},
      {HEAD_TRANSCRIPT_END, "jacl_transcript_end", 2},
      {HEAD_TRANSCRIPT_FLUSH, "jacl_transcript_flush", 1},
      {HEAD_TRANSCRIPT_JOB, "jacl_transcript_job", 3},
      {HEAD_TRANSCRIPT_JOB_END, "jacl_transcript_job_end", 2},
      {HEAD_TRANSCRIPT_PICK, "jacl_transcript_pick", 3},
      {HEAD_HANDLER_OPEN, "jacl_handler_open", 5},
      {HEAD_LEGACY_JOB, "jacl_legacy_job", 4},
      {HEAD_REPL_EVAL,  "jacl_repl_eval",  1},
      {HEAD_REPL_EVAL,  "jacl_repl_eval_fuel", 2},
      {HEAD_REPL_EVAL,  "jacl_repl_eval_budget", 3},
      {HEAD_REPL_ANALYZE, "jacl_repl_analyze", 1},
      {HEAD_REPL_ENV,   "jacl_repl_env",   0},
      {HEAD_DD_SCOPE,            "jacl_dd_scope",            0},
      {HEAD_DD_CLOSE,            "jacl_dd_close",            1},
      {HEAD_DD_INPUT,            "jacl_dd_input",            1},
      {HEAD_DD_INPUT,            "jacl_dd_input_schema",     2},
      {HEAD_DD_INPUT_SUMMARY,    "jacl_dd_input_summary",    2},
      {HEAD_DD_INPUT_SUMMARY,    "jacl_dd_input_summary_ref",3},
      {HEAD_DD_INPUT_SUMMARY,    "jacl_dd_input_summary_pin",4},
      {HEAD_DD_PUSH,             "jacl_dd_push",             4},
      {HEAD_DD_ARRANGE,          "jacl_dd_arrange",          4},
      {HEAD_DD_PROJECT,          "jacl_dd_project",          3},
      {HEAD_DD_PROJECT,          "jacl_dd_project_schema",   4},
      {HEAD_DD_DISTINCT,         "jacl_dd_distinct",         2},
      {HEAD_DD_CONCAT,           "jacl_dd_concat",           3},
      {HEAD_DD_JOIN,             "jacl_dd_join",             4},
      {HEAD_DD_JOIN,             "jacl_dd_join_schema",      5},
      {HEAD_DD_ANTIJOIN,         "jacl_dd_antijoin",         5},
      {HEAD_DD_ITERATE,          "jacl_dd_iterate",          4},
      {HEAD_DD_ITERATE,          "jacl_dd_iterate_schema",   5},
      {HEAD_DD_REDUCE,           "jacl_dd_reduce",           4},
      {HEAD_DD_REDUCE,           "jacl_dd_reduce_schema",    5},
      {HEAD_DD_SINK_MAP,         "jacl_dd_sink_map",         2},
      {HEAD_DD_SINK_PINMAP,      "jacl_dd_sink_pinmap",      2},
      {HEAD_DD_SINK_PINMAP,      "jacl_dd_sink_pinmap_opts", 3},
      {HEAD_DD_SINK_ANNOTATIONS, "jacl_dd_sink_annotations", 2},
      {HEAD_DD_SINK_FORBID,      "jacl_dd_sink_forbid",      3},
      {HEAD_DD_STEP,             "jacl_dd_step",             3},
      {HEAD_DD_POLL,             "jacl_dd_poll",             2},
      {HEAD_DD_CURSOR,           "jacl_dd_cursor",           2},
      {HEAD_DD_PINMAP_ROW,       "jacl_dd_pinmap_row",       3},
      {HEAD_DD_ROW_VIEW,         "jacl_dd_row_view",         2},
      {HEAD_DD_SCHEMA_FIELDS,    "jacl_dd_schema_fields",    1},
      {HEAD_COMPOSITION,         "jacl_dd_composition",      2},
      {HEAD_LOGIC,               "jacl_dd_logic",            2},
      {HEAD_QUERY_AT,            "jacl_dd_query_at",         2},
      {HEAD_WHY,                 "jacl_dd_why",              3},
      {HEAD_WHAT_IF,             "jacl_dd_what_if",          2},
      {HEAD_WHAT_IF,             "jacl_dd_what_if_rel",      3},
      {HEAD_SOLVE,               "jacl_dd_solve",            1},
      {HEAD_COMPILE_DD_NODE,     "jacl_dd_compile_node",     2},
      {HEAD_ANALYZE_CAPS, "jacl_analyze_caps", 1},
      {HEAD_TYPEOF,     "jacl_typeof",     1},
      {HEAD_CANCEL,     "jacl_cancel",     1},
      {HEAD_SUSPEND,    "jacl_suspend",    1},
      {HEAD_RESUME,     "jacl_resume",     1},
      {HEAD_DONE_Q,     "jacl_done",       1},
      {HEAD_CLOCK,      "jacl_clock",      0},
      {HEAD_ENTROPY,    "jacl_entropy",    0},
      {HEAD_EMBED_REQ,  "jacl_embed_req",  0},
      {HEAD_EMBED_REPLY,"jacl_embed_reply",1},
      {HEAD_HOST_CALL,  "jacl_host_call",  2},
      {HEAD_TUI_NEW,    "jacl_tui_new",    0},
      {HEAD_TUI_FREE,   "jacl_tui_free",   1},
      {HEAD_TUI_EVENT,  "jacl_tui_event",  2},
      {HEAD_TUI_PENDING,"jacl_tui_pending",1},
      {HEAD_TUI_BEGIN,  "jacl_tui_begin",  1},
      {HEAD_TUI_SPLIT,  "jacl_tui_split",  3},
      {HEAD_TUI_PUT,    "jacl_tui_put",    4},
      {HEAD_TUI_FILL,   "jacl_tui_fill",   3},
      {HEAD_TUI_TEXT,   "jacl_tui_text",   4},
      {HEAD_TUI_LIST,   "jacl_tui_list",   5},
      {HEAD_TUI_TABLE,  "jacl_tui_table",  7},
      {HEAD_TUI_INPUT,  "jacl_tui_input",  5},
      {HEAD_TUI_PASSWORD,"jacl_tui_password",5},
      {HEAD_TUI_BUTTON, "jacl_tui_button", 4},
      {HEAD_TUI_KEY,    "jacl_tui_key",    1},
      {HEAD_TUI_PRESENT,"jacl_tui_present",2},
      {HEAD_SET_TAINT,  "jacl_set_taint_v",1},
      {HEAD_SET_TAINT,  "jacl_set_taint_v2",2},
      {HEAD_CLEAR_TAINT,"jacl_clear_taint_v",1},
      {HEAD_CLEAR_TAINT,"jacl_clear_taint_v2",2},
      {HEAD_TAINTED_Q,  "jacl_is_tainted_v",1},
      {HEAD_TAINT_ORIGIN,"jacl_taint_origin_v",1},
      {HEAD_SET_SECRET, "jacl_set_secret_v",1},
      {HEAD_SET_SECRET, "jacl_set_secret_v2",2},
      {HEAD_CLEAR_SECRET,"jacl_clear_secret_v",1},
      {HEAD_CLEAR_SECRET,"jacl_clear_secret_v2",2},
      {HEAD_SECRET_Q,   "jacl_is_secret_v",1},
      {HEAD_SECRET_ORIGIN,"jacl_secret_origin_v",1},
      {HEAD_DECIMAL,      "jacl_decimal1",     1},
      {HEAD_DECIMAL,      "jacl_decimal",      2},
      {HEAD_DECIMAL64,    "jacl_decimal64_1",  1},
      {HEAD_DECIMAL64,    "jacl_decimal64",    2},
      {HEAD_DECIMAL128,   "jacl_decimal128_1", 1},
      {HEAD_DECIMAL128,   "jacl_decimal128",   2},
      {HEAD_DECIMAL_Q,    "jacl_is_decimal",   1},
      {HEAD_DEC_SCALE,    "jacl_dec_scale",    1},
      {HEAD_DEC_WIDTH,    "jacl_dec_width",    1},
      {HEAD_DEC_UNSCALED, "jacl_dec_unscaled", 1},
      {HEAD_DEC_BYTES,    "jacl_dec_bytes",    1},
      {HEAD_DEC_ADD,      "jacl_dec_add",      2},
      {HEAD_DEC_SUB,      "jacl_dec_sub",      2},
      {HEAD_DEC_MUL,      "jacl_dec_mul",      2},
      {HEAD_DEC_DIV,      "jacl_dec_div2",     2},
      {HEAD_DEC_DIV,      "jacl_dec_div",      3},
      {HEAD_DEC_CMP,      "jacl_dec_cmp",      2},
    };
    /* Stamped-element static check: [arr-push $a LIT] against a typed binding. */
    if ((HeadId)hid == HEAD_ARR_PUSH && node->data.command.arg_count == 2 &&
        node->data.command.args[0]->type == AST_VAR_REF) {
      Binding *ab = env_lookup_marked(cx, node->data.command.args[0]->data.var_ref.name,
                                      node->data.command.args[0]->data.var_ref.length,
                                      node->data.command.args[0]->scope_mark);
      int ann_dyn = ab && ab->elem_type && ab->elem_type_len == 3 &&
                    memcmp(ab->elem_type, "dyn", 3) == 0;
      if (ab && ab->elem_type && !ann_dyn && cg_is_type_kw(ab->elem_type, ab->elem_type_len)) {
        AstNode *e = node->data.command.args[1];
        int decl_str = (ab->elem_type_len == 3 && memcmp(ab->elem_type, "str", 3) == 0);
        if (e->type == AST_LIT_INT && decl_str) {
          char msg[160];
          snprintf(msg, sizeof msg,
                   "arr-push: element type i32 does not match the declared %.*s element",
                   (int)ab->elem_type_len, ab->elem_type);
          cx_fail(cx, msg);
          return 0;
        }
        if (e->type == AST_LIT_STRING && !decl_str) {
          char msg[160];
          snprintf(msg, sizeof msg,
                   "arr-push: element type str does not match the declared %.*s element",
                   (int)ab->elem_type_len, ab->elem_type);
          cx_fail(cx, msg);
          return 0;
        }
      }
    }
    /* `arr-set` into a typed integer-scalar array: an OOB set grows with 0 (the typed
     * default) rather than nil, so a later in-bounds read returns 0. */
    if ((HeadId)hid == HEAD_ARR_SET && node->data.command.arg_count == 3 &&
        node->data.command.args[0]->type == AST_VAR_REF) {
      Binding *ab = env_lookup_marked(cx, node->data.command.args[0]->data.var_ref.name,
                                      node->data.command.args[0]->data.var_ref.length,
                                      node->data.command.args[0]->scope_mark);
      if (ab && ab->elem_type && cg_is_int_scalar(ab->elem_type, ab->elem_type_len)) {
        IrVal aiv[3];
        if (!compile_operands(cx, node->data.command.args, 3, aiv)) return 0;
        IrVal a[] = {cx->sp, aiv[0], aiv[1], aiv[2]};
        return emit_rt_call(cx, "jacl_arr_set_at_zero", a, 4);
      }
    }
    /* `buf-get $b $i` on a typed fixed buffer: bounds-check against the declared length
     * at runtime, erroring `index N out of bounds for [Buf N T]`. (Literal-index arrow
     * access is checked at compile time; `buf-unchecked-get` skips the check entirely.) */
    if ((HeadId)hid == HEAD_BUF_GET && node->data.command.arg_count == 2 &&
        node->data.command.args[0]->type == AST_VAR_REF) {
      Binding *bb = env_lookup_marked(cx, node->data.command.args[0]->data.var_ref.name,
                                      node->data.command.args[0]->data.var_ref.length,
                                      node->data.command.args[0]->scope_mark);
      if (bb && bb->buf_size >= 0 && bb->elem_type) {
        char ts[96];
        int tn = snprintf(ts, sizeof ts, " out of bounds for [Buf %d %.*s]",
                          bb->buf_size, (int)bb->elem_type_len, bb->elem_type);
        IrVal bi2[2];
        if (!compile_operands(cx, node->data.command.args, 2, bi2)) return 0;
        IrVal bv = bi2[0], iv = bi2[1];
        IrVal sz = irb_const_i64(cx->f, cx->cur, jaclval_i32(bb->buf_size));
        IrVal tsv = compile_string_literal(cx, ts, (uint32_t)tn);
        IrVal a[] = {cx->sp, bv, iv, sz, tsv};
        return emit_rt_call(cx, "jacl_buf_get_checked", a, 5);
      }
    }
    /* `buf-get EXPR $i` where EXPR is a typed buffer with a static length carried on the
     * node (a struct field, `[buf-get $h->magic $i]`): dimension-checked at runtime. */
    if ((HeadId)hid == HEAD_BUF_GET && node->data.command.arg_count == 2 &&
        node->data.command.args[0]->type != AST_VAR_REF &&
        node->data.command.args[0]->inferred_buf_len > 0) {
      uint32_t dim = node->data.command.args[0]->inferred_buf_len;
      IrVal bi3[2];
      if (!compile_operands(cx, node->data.command.args, 2, bi3)) return 0;
      IrVal bv = bi3[0], iv = bi3[1];
      IrVal dv = irb_const_i64(cx->f, cx->cur, jaclval_i32((int32_t)dim));
      IrVal a[] = {cx->sp, bv, iv, dv};
      return emit_rt_call(cx, "jacl_buf_offset_checked", a, 4);
    }
    /* One-arg `[slice s N]` — slice from N to the end. The BI table only carries the
     * fixed-arity 3-arg `[slice s a b]` form; here the end index is synthesized as the
     * source's own length ([length s]), then the same jacl_slice_op is emitted. */
    if ((HeadId)hid == HEAD_SLICE && node->data.command.arg_count == 2) {
      IrVal ss[2];
      if (!compile_operands(cx, node->data.command.args, 2, ss)) return 0;
      IrVal s = ss[0], start = ss[1];
      IrVal la[] = {cx->sp, s};
      IrVal len = emit_rt_call(cx, "jacl_len", la, 2);
      if (cx->failed) return 0;
      IrVal a[] = {cx->sp, s, start, len};
      return emit_rt_call(cx, "jacl_slice_op", a, 4);
    }
    /* `error V` while tracing: stamp the error line on the top frame and snapshot the
     * call stack, so a later `[stack-trace]` in the handler shows where it was raised.
     * Falls through to the BI table, which emits the actual jacl_error_new. */
    if (cx->wants_trace && (HeadId)hid == HEAD_ERROR && node->data.command.arg_count == 1) {
      emit_trace_line(cx, node->start.line);
      IrVal sa[] = {cx->sp};
      (void)emit_rt_call(cx, "jacl_trace_snapshot", sa, 1);
    }
    for (size_t bi = 0; bi < sizeof(BI) / sizeof(BI[0]); bi++) {
      if (BI[bi].hid != (HeadId)hid) continue;
      /* A head may have several arities (`[channel]`, `[channel CAP]`): take the entry whose
       * arity matches, and report the first one's if none does. */
      for (size_t bj = bi + 1; node->data.command.arg_count != BI[bi].arity &&
                               bj < sizeof(BI) / sizeof(BI[0]); bj++)
        if (BI[bj].hid == (HeadId)hid && BI[bj].arity == node->data.command.arg_count) bi = bj;
      if (node->data.command.arg_count != BI[bi].arity) {
        char msg[160];
        snprintf(msg, sizeof msg, "builtin '%.*s' expects %u argument%s but got %u",
                 (int)node->data.command.head->data.lit_string.length,
                 node->data.command.head->data.lit_string.value,
                 BI[bi].arity, BI[bi].arity == 1 ? "" : "s", node->data.command.arg_count);
        cx_fail(cx, msg);
        return 0;
      }
      IrVal a[1 + 8];
      int bpm = pin_mark(cx);
      for (uint32_t i = 0; i < BI[bi].arity; i++) {
        AstNode *an = node->data.command.args[i];
        /* assert-type's TYPE argument is a bare word: pass it as a string. */
        IrVal v = ((HeadId)hid == HEAD_ASSERT_TYPE && i == 1 && an->type == AST_LIT_STRING)
                      ? compile_string_literal(cx, an->data.lit_string.value,
                                               an->data.lit_string.length)
                      : compile_expr(cx, an);
        (void)pin_push(cx, v);
        if (cx->failed) { pin_release(cx, bpm, (int)i + 1); return 0; }
      }
      for (uint32_t i = 0; i < BI[bi].arity; i++) a[1 + i] = pin_get(cx, bpm + (int)i);
      pin_release(cx, bpm, (int)BI[bi].arity);
      a[0] = cx->sp;
      return emit_rt_call(cx, BI[bi].fn, a, (int)BI[bi].arity + 1);
    }
  }
  /* #374 / #375 / #386: `[portable ...]`, `[run-portable ...]`, `[query-ir ...]`,
   * `[resolve-pin ...]`, `[use-pin ...]`, `[isolated ...]` — dispatched by HeadId. */
  if (hid == HEAD_PORTABLE || hid == HEAD_RUN_PORTABLE || hid == HEAD_RESOLVE_PIN ||
      hid == HEAD_USE_PIN || hid == HEAD_ISOLATED || hid == HEAD_QUERY_IR) {
    uint32_t argc = node->data.command.arg_count;
    AstNode **args = node->data.command.args;

    if (hid == HEAD_PORTABLE && argc >= 2 && argc <= 3) {
      /* Extract capture names from args[0] and build captures map [map "x" $x ...]. */
      const char *cnames[64];
      uint32_t clens[64];
      uint32_t ncaps = 0;
      AstNode *cl = args[0];
      if (cl->type == AST_COMMAND) {
        AstNode *ch = cl->data.command.head;
        if (ch && ch->type == AST_LIT_STRING && ch->data.lit_string.length > 0 && ncaps < 64) {
          cnames[ncaps] = ch->data.lit_string.value;
          clens[ncaps++] = ch->data.lit_string.length;
        }
        for (uint32_t k = 0; k < cl->data.command.arg_count && ncaps < 64; k++) {
          AstNode *ca = cl->data.command.args[k];
          if (ca && ca->type == AST_LIT_STRING && ca->data.lit_string.length > 0) {
            cnames[ncaps] = ca->data.lit_string.value;
            clens[ncaps++] = ca->data.lit_string.length;
          }
        }
      } else if (cl->type == AST_BLOCK) {
        for (uint32_t bi = 0; bi < cl->data.block.count && ncaps < 64; bi++) {
          AstNode *item = cl->data.block.commands[bi];
          if (!item) continue;
          if (item->type == AST_COMMAND) {
            AstNode *ch = item->data.command.head;
            if (ch && ch->type == AST_LIT_STRING && ch->data.lit_string.length > 0 && ncaps < 64) {
              cnames[ncaps] = ch->data.lit_string.value;
              clens[ncaps++] = ch->data.lit_string.length;
            }
            for (uint32_t k = 0; k < item->data.command.arg_count && ncaps < 64; k++) {
              AstNode *ca = item->data.command.args[k];
              if (ca && ca->type == AST_LIT_STRING && ca->data.lit_string.length > 0 && ncaps < 64) {
                cnames[ncaps] = ca->data.lit_string.value;
                clens[ncaps++] = ca->data.lit_string.length;
              }
            }
          } else if (item->type == AST_LIT_STRING && item->data.lit_string.length > 0) {
            cnames[ncaps] = item->data.lit_string.value;
            clens[ncaps++] = item->data.lit_string.length;
          }
        }
      }
      IrVal ea[] = {cx->sp};
      IrVal cmap = emit_rt_call(cx, "jacl_map_empty", ea, 1);
      int pin_m = pin_push(cx, cmap);
      for (uint32_t ci = 0; ci < ncaps; ci++) {
        AstNode vref;
        memset(&vref, 0, sizeof vref);
        vref.type = AST_VAR_REF;
        vref.start = node->start;
        vref.end = node->end;
        vref.scope_mark = node->scope_mark;
        vref.data.var_ref.name = cnames[ci];
        vref.data.var_ref.length = clens[ci];
        IrVal kv = compile_string_literal(cx, cnames[ci], clens[ci]);
        int pin_k = pin_push(cx, kv);
        IrVal vv = compile_expr(cx, &vref);
        if (cx->failed) { pin_drop(cx, pin_k); pin_drop(cx, pin_m); return 0; }
        kv = pin_get(cx, pin_k);
        pin_drop(cx, pin_k);
        cmap = pin_get(cx, pin_m);
        IrVal sa[] = {cx->sp, cmap, kv, vv};
        cmap = emit_rt_call(cx, "jacl_map_set", sa, 4);
        pin_drop(cx, pin_m);
        pin_m = pin_push(cx, cmap);
      }
      /* Pretty-print body AST into canonical JACL source. */
      arena_t pa = {0};
      const char *bsrc = ast_pretty_print(args[argc - 1], &pa);
      IrVal bstr = compile_string_literal(cx, bsrc ? bsrc : "{}", bsrc ? (uint32_t)strlen(bsrc) : 2);
      arena_destroy(&pa);
      int pin_b = pin_push(cx, bstr);

      /* Optional allowed caps vector (3-arg form). */
      IrVal cvec = emit_rt_call(cx, "jacl_vec_empty", ea, 1);
      if (argc == 3 && args[1]->type == AST_COMMAND) {
        int pin_cv = pin_push(cx, cvec);
        AstNode *ah = args[1]->data.command.head;
        if (ah && ah->type == AST_LIT_STRING && ah->data.lit_string.length > 0) {
          IrVal s = compile_string_literal(cx, ah->data.lit_string.value, ah->data.lit_string.length);
          cvec = pin_get(cx, pin_cv);
          IrVal pa2[] = {cx->sp, cvec, s};
          cvec = emit_rt_call(cx, "jacl_vec_push", pa2, 3);
          pin_drop(cx, pin_cv);
          pin_cv = pin_push(cx, cvec);
        }
        for (uint32_t k = 0; k < args[1]->data.command.arg_count; k++) {
          AstNode *aa = args[1]->data.command.args[k];
          if (aa && aa->type == AST_LIT_STRING && aa->data.lit_string.length > 0) {
            IrVal s = compile_string_literal(cx, aa->data.lit_string.value, aa->data.lit_string.length);
            cvec = pin_get(cx, pin_cv);
            IrVal pa2[] = {cx->sp, cvec, s};
            cvec = emit_rt_call(cx, "jacl_vec_push", pa2, 3);
            pin_drop(cx, pin_cv);
            pin_cv = pin_push(cx, cvec);
          }
        }
        cvec = pin_get(cx, pin_cv);
        pin_drop(cx, pin_cv);
      }
      bstr = pin_get(cx, pin_b);
      pin_drop(cx, pin_b);
      cmap = pin_get(cx, pin_m);
      pin_drop(cx, pin_m);
      IrVal a[] = {cx->sp, cmap, bstr, cvec};
      return emit_rt_call(cx, "jacl_portable_new", a, 4);
    }

    if (hid == HEAD_RUN_PORTABLE && argc >= 2 && argc <= 4) {
      int pm = pin_mark(cx);
      for (uint32_t i = 0; i < argc; i++) {
        IrVal v = compile_expr(cx, args[i]);
        (void)pin_push(cx, v);
        if (cx->failed) { pin_release(cx, pm, (int)i + 1); return 0; }
      }
      IrVal a[5];
      a[0] = cx->sp;
      a[1] = pin_get(cx, pm + 0);
      a[2] = pin_get(cx, pm + 1);
      a[3] = argc >= 3 ? pin_get(cx, pm + 2) : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
      a[4] = argc >= 4 ? pin_get(cx, pm + 3) : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
      pin_release(cx, pm, (int)argc);
      return emit_rt_call(cx, "jacl_run_portable", a, 5);
    }

    if (hid == HEAD_RESOLVE_PIN && argc == 1) {
      IrVal s = compile_expr(cx, args[0]);
      if (cx->failed) return 0;
      IrVal a[] = {cx->sp, s};
      return emit_rt_call(cx, "jacl_resolve_pin", a, 2);
    }

    if (hid == HEAD_USE_PIN && argc == 1) {
      IrVal s = compile_expr(cx, args[0]);
      if (cx->failed) return 0;
      IrVal a[] = {cx->sp, s};
      return emit_rt_call(cx, "jacl_use_pin", a, 2);
    }

    if (hid == HEAD_ISOLATED && argc >= 1 && argc <= 3) {
      /* #375: `[isolated {expr} [fuel [mem]]]` evaluates expr inside a one-shot budgeted child
       * vat (or isolated child task outside vats), returning its value or catchable trap error. */
      IrVal src_v;
      if (args[0]->type == AST_BLOCK) {
        arena_t pa = {0};
        const char *bsrc = ast_pretty_print(args[0], &pa);
        src_v = compile_string_literal(cx, bsrc ? bsrc : "{}", bsrc ? (uint32_t)strlen(bsrc) : 2);
        arena_destroy(&pa);
      } else {
        src_v = compile_expr(cx, args[0]);
        if (cx->failed) return 0;
      }
      int pin_s = pin_push(cx, src_v);
      IrVal fuel_v = argc >= 2 ? compile_expr(cx, args[1]) : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
      if (cx->failed) { pin_drop(cx, pin_s); return 0; }
      int pin_f = pin_push(cx, fuel_v);
      IrVal mem_v = argc >= 3 ? compile_expr(cx, args[2]) : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
      if (cx->failed) { pin_drop(cx, pin_f); pin_drop(cx, pin_s); return 0; }
      fuel_v = pin_get(cx, pin_f);
      pin_drop(cx, pin_f);
      src_v = pin_get(cx, pin_s);
      pin_drop(cx, pin_s);
      IrVal ia[] = {cx->sp, src_v, fuel_v, mem_v};
      return emit_rt_call(cx, "jacl_isolated_eval", ia, 4);
    }

    if (hid == HEAD_QUERY_IR && argc >= 2 && argc <= 3) {
      /* Lower `[query-ir $fields { pred } [limit]]` to a canonical unir-fs-vat/query.usc map. */
      IrVal fields_v = compile_expr(cx, args[0]);
      if (cx->failed) return 0;
      int pin_f = pin_push(cx, fields_v);
      IrVal lim_v = argc == 3 ? compile_expr(cx, args[2]) : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
      if (cx->failed) { pin_drop(cx, pin_f); return 0; }
      int pin_l = pin_push(cx, lim_v);

      AstNode *pred = args[1];
      if (pred->type == AST_BLOCK && pred->data.block.count == 1) pred = pred->data.block.commands[0];

      /* Iterative post-order DAG emitter (max 64 nodes, strictly acyclic). */
      typedef struct { AstNode *n; int visited; int32_t out_idx; int32_t lhs_idx; int32_t rhs_idx; } QFrame;
      QFrame st[64];
      int sp_q = 0;
      int32_t next_idx = 0;
      IrVal ea[] = {cx->sp};
      IrVal exprs_v = emit_rt_call(cx, "jacl_vec_empty", ea, 1);
      int pin_e = pin_push(cx, exprs_v);

      st[sp_q++] = (QFrame){pred, 0, -1, -1, -1};
      int32_t root_idx = -1;
      while (sp_q > 0 && !cx->failed) {
        QFrame *f = &st[sp_q - 1];
        AstNode *cur = f->n;
        if (cur->type == AST_BLOCK && cur->data.block.count == 1) cur = cur->data.block.commands[0];

        /* Check for `$it->field` (`HEAD_DOT` with target `$it` and string field name). */
        if (cur->type == AST_COMMAND && cur->data.command.head_id == HEAD_DOT &&
            cur->data.command.arg_count == 2 &&
            cur->data.command.args[0]->type == AST_VAR_REF &&
            cur->data.command.args[0]->data.var_ref.length == 2 &&
            memcmp(cur->data.command.args[0]->data.var_ref.name, "it", 2) == 0 &&
            cur->data.command.args[1]->type == AST_LIT_STRING) {
          AstNode *fn = cur->data.command.args[1];
          IrVal nm = compile_string_literal(cx, fn->data.lit_string.value, fn->data.lit_string.length);
          fields_v = pin_get(cx, pin_f);
          IrVal fa[] = {cx->sp, fields_v, nm};
          IrVal node_v = emit_rt_call(cx, "jacl_query_field", fa, 3);
          exprs_v = pin_get(cx, pin_e);
          IrVal pa[] = {cx->sp, exprs_v, node_v};
          exprs_v = emit_rt_call(cx, "jacl_vec_push", pa, 3);
          pin_drop(cx, pin_e);
          pin_e = pin_push(cx, exprs_v);
          int32_t my_idx = next_idx++;
          sp_q--;
          if (sp_q == 0) root_idx = my_idx;
          else if (st[sp_q - 1].lhs_idx < 0) st[sp_q - 1].lhs_idx = my_idx;
          else st[sp_q - 1].rhs_idx = my_idx;
          continue;
        }

        /* Check unary / binary query.usc operators. */
        int unary_op = -1, bin_op = -1;
        if (cur->type == AST_COMMAND) {
          uint16_t chid = cur->data.command.head_id;
          AstNode *ch = cur->data.command.head;
          const char *cn = (ch && ch->type == AST_LIT_STRING) ? ch->data.lit_string.value : NULL;
          uint32_t cl2 = (ch && ch->type == AST_LIT_STRING) ? ch->data.lit_string.length : 0;
          uint32_t cac = cur->data.command.arg_count;
          if (cac == 1) {
            if ((cn && cl2 == 3 && memcmp(cn, "not", 3) == 0)) unary_op = 0;
            else if (cn && ((cl2 == 4 && memcmp(cn, "nil?", 4) == 0) ||
                            (cl2 == 7 && memcmp(cn, "is-null", 7) == 0))) unary_op = 1;
            else if (chid == HEAD_MINUS) unary_op = 2;
            else if (cn && cl2 == 4 && memcmp(cn, "sqrt", 4) == 0) unary_op = 3;
          } else if (cac == 2) {
            if (chid == HEAD_AMP_AMP || (cn && cl2 == 3 && memcmp(cn, "and", 3) == 0)) bin_op = 0;
            else if (chid == HEAD_PIPE_PIPE || (cn && cl2 == 2 && memcmp(cn, "or", 2) == 0)) bin_op = 1;
            else if (chid == HEAD_EQ_EQ) bin_op = 2;
            else if (chid == HEAD_BANG_EQ) bin_op = 3;
            else if (chid == HEAD_LT) bin_op = 4;
            else if (chid == HEAD_LE) bin_op = 5;
            else if (chid == HEAD_GT) bin_op = 6;
            else if (chid == HEAD_GE) bin_op = 7;
            else if (chid == HEAD_PLUS) bin_op = 8;
            else if (chid == HEAD_MINUS) bin_op = 9;
            else if (chid == HEAD_STAR) bin_op = 10;
            else if (chid == HEAD_SLASH) bin_op = 11;
            else if (chid == HEAD_PERCENT) bin_op = 12;
            else if (cn && ((cl2 == 9 && memcmp(cn, "contains?", 9) == 0) ||
                            (cl2 == 8 && memcmp(cn, "contains", 8) == 0))) bin_op = 13;
            else if (cn && ((cl2 == 12 && memcmp(cn, "starts-with?", 12) == 0) ||
                            (cl2 == 11 && memcmp(cn, "starts-with", 11) == 0))) bin_op = 14;
            else if (cn && ((cl2 == 10 && memcmp(cn, "ends-with?", 10) == 0) ||
                            (cl2 == 9 && memcmp(cn, "ends-with", 9) == 0))) bin_op = 15;
          }
        }

        if (unary_op >= 0) {
          if (!f->visited) {
            f->visited = 1;
            if (sp_q >= 64) { cx_fail(cx, "query-ir: expression too deep"); break; }
            st[sp_q++] = (QFrame){cur->data.command.args[0], 0, -1, -1, -1};
            continue;
          }
          IrVal ua[] = {cx->sp, irb_const_i64(cx->f, cx->cur, jaclval_i32(unary_op)),
                        irb_const_i64(cx->f, cx->cur, jaclval_i32(f->lhs_idx))};
          IrVal node_v = emit_rt_call(cx, "jacl_query_unary", ua, 3);
          exprs_v = pin_get(cx, pin_e);
          IrVal pa[] = {cx->sp, exprs_v, node_v};
          exprs_v = emit_rt_call(cx, "jacl_vec_push", pa, 3);
          pin_drop(cx, pin_e);
          pin_e = pin_push(cx, exprs_v);
          int32_t my_idx = next_idx++;
          sp_q--;
          if (sp_q == 0) root_idx = my_idx;
          else if (st[sp_q - 1].lhs_idx < 0) st[sp_q - 1].lhs_idx = my_idx;
          else st[sp_q - 1].rhs_idx = my_idx;
          continue;
        }
        if (bin_op >= 0) {
          if (!f->visited) {
            f->visited = 1;
            if (sp_q + 2 > 64) { cx_fail(cx, "query-ir: expression too deep"); break; }
            /* Push rhs first so lhs pops and evaluates first. */
            st[sp_q++] = (QFrame){cur->data.command.args[1], 0, -1, -1, -1};
            st[sp_q++] = (QFrame){cur->data.command.args[0], 0, -1, -1, -1};
            continue;
          }
          IrVal ba[] = {cx->sp, irb_const_i64(cx->f, cx->cur, jaclval_i32(bin_op)),
                        irb_const_i64(cx->f, cx->cur, jaclval_i32(f->lhs_idx)),
                        irb_const_i64(cx->f, cx->cur, jaclval_i32(f->rhs_idx))};
          IrVal node_v = emit_rt_call(cx, "jacl_query_binary", ba, 4);
          exprs_v = pin_get(cx, pin_e);
          IrVal pa[] = {cx->sp, exprs_v, node_v};
          exprs_v = emit_rt_call(cx, "jacl_vec_push", pa, 3);
          pin_drop(cx, pin_e);
          pin_e = pin_push(cx, exprs_v);
          int32_t my_idx = next_idx++;
          sp_q--;
          if (sp_q == 0) root_idx = my_idx;
          else if (st[sp_q - 1].lhs_idx < 0) st[sp_q - 1].lhs_idx = my_idx;
          else st[sp_q - 1].rhs_idx = my_idx;
          continue;
        }

        /* Leaf literal or runtime captured variable expression -> jacl_query_lit(val). */
        IrVal lv = compile_expr(cx, cur);
        if (cx->failed) break;
        IrVal la[] = {cx->sp, lv};
        IrVal node_v = emit_rt_call(cx, "jacl_query_lit", la, 2);
        exprs_v = pin_get(cx, pin_e);
        IrVal pa[] = {cx->sp, exprs_v, node_v};
        exprs_v = emit_rt_call(cx, "jacl_vec_push", pa, 3);
        pin_drop(cx, pin_e);
        pin_e = pin_push(cx, exprs_v);
        int32_t my_idx = next_idx++;
        sp_q--;
        if (sp_q == 0) root_idx = my_idx;
        else if (st[sp_q - 1].lhs_idx < 0) st[sp_q - 1].lhs_idx = my_idx;
        else st[sp_q - 1].rhs_idx = my_idx;
      }

      exprs_v = pin_get(cx, pin_e);
      pin_drop(cx, pin_e);
      lim_v = pin_get(cx, pin_l);
      pin_drop(cx, pin_l);
      pin_drop(cx, pin_f);
      if (cx->failed) return 0;
      IrVal fa2[] = {cx->sp, exprs_v, irb_const_i64(cx->f, cx->cur, jaclval_i32(root_idx)), lim_v};
      return emit_rt_call(cx, "jacl_query_finish", fa2, 4);
    }
  }
  *handled = 0;
  return 0;
}

