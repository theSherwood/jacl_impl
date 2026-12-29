/* irbuilder.c — implementation of the JACL-owned TEMEN-IR builder (P2.1). See irbuilder.h. */
#include "irbuilder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* ---- internal representation (mirrors temen-ir's Inst / Terminator shape) ---- */

typedef enum {
  K_CONST_I32, K_CONST_I64, K_CONST_F32, K_CONST_F64,
  K_INTBIN, K_INTCMP, K_FLOATBIN, K_FLOATUN, K_FLOATCMP,
  K_CAST, K_FTOI, K_ITOF,
  K_LOAD, K_STORE, K_MEM_COPY, K_MEM_FILL,
  K_CALL, K_CALL_IMPORT,
  K_REF_FUNC, K_CONVERT, K_CALL_INDIRECT, K_SUSPEND, K_DATA_SELF
} InstKind;

typedef struct {
  InstKind kind;
  uint8_t  nresults;   /* result count: drives value numbering + the `vN, … =` binding */
  IrType   ty;         /* operand type for intbin/intcmp */
  int      op;         /* IrBinOp / IrCmpOp / IrLoadOp / IrStoreOp */
  int32_t  c32;
  int64_t  c64;
  IrVal    a, x;       /* binary/cmp operands */
  IrVal    addr, value;
  uint64_t offset;
  uint8_t  align;
  uint32_t callee;     /* direct-call function index */
  char    *name;       /* call.import name (owned) */
  IrType  *sig_params; int sig_np;
  IrType  *sig_results; int sig_nr;
  IrVal    handle;
  IrVal   *args; int nargs;
} Inst;

typedef enum { T_NONE, T_BR, T_BRIF, T_RETURN, T_RETURN_CALL } TermKind;

typedef struct {
  TermKind kind;
  IrBlock  target;             /* br */
  IrVal   *args; int nargs;    /* br args */
  IrVal    cond;               /* br_if */
  IrBlock  then_blk; IrVal *then_args; int nthen;
  IrBlock  else_blk; IrVal *else_args; int nelse;
  IrVal   *ret_vals; int nret; /* return */
  uint32_t rc_func;            /* return_call: callee function index */
} Term;

typedef struct {
  IrType  *params; int nparams;
  uint32_t next_val;           /* next value id to assign in this block */
  Inst    *insts; int ninsts, cap_insts;
  Term     term;
} Block;

struct IrFunc {
  IrModule *module;
  IrType   *params; int nparams;
  IrType   *results; int nresults;
  Block    *blocks; int nblocks, cap_blocks;
};

typedef struct { uint64_t off; char *bytes; uint32_t len; } DataSeg;

/* A function the module exports under a name (temen's export section). */
typedef struct { char *name; int func; } IrExport;

struct IrModule {
  IrFunc **funcs; int nfuncs, cap_funcs;
  int      has_memory; uint8_t mem_log2;
  DataSeg *data; int ndata, cap_data; uint64_t data_top;
  IrExport *exports; int nexports, cap_exports;
};

/* ---- small helpers ---- */

static void *xmalloc(size_t n) {
  void *p = malloc(n ? n : 1);
  if (!p) { fprintf(stderr, "irbuilder: out of memory\n"); abort(); }
  return p;
}

static IrType *dup_types(const IrType *src, int n) {
  IrType *d = xmalloc((size_t)n * sizeof(IrType));
  if (n) memcpy(d, src, (size_t)n * sizeof(IrType));
  return d;
}
static IrVal *dup_vals(const IrVal *src, int n) {
  IrVal *d = xmalloc((size_t)n * sizeof(IrVal));
  if (n) memcpy(d, src, (size_t)n * sizeof(IrVal));
  return d;
}

static Block *block_at(IrFunc *f, IrBlock b) {
  if (b < 0 || b >= f->nblocks) { fprintf(stderr, "irbuilder: bad block %d\n", b); abort(); }
  return &f->blocks[b];
}

/* Append an instruction to a block; returns a pointer to fill in. */
static Inst *push_inst(Block *blk) {
  if (blk->ninsts == blk->cap_insts) {
    blk->cap_insts = blk->cap_insts ? blk->cap_insts * 2 : 8;
    blk->insts = realloc(blk->insts, (size_t)blk->cap_insts * sizeof(Inst));
    if (!blk->insts) { fprintf(stderr, "irbuilder: out of memory\n"); abort(); }
  }
  Inst *in = &blk->insts[blk->ninsts++];
  memset(in, 0, sizeof(*in));
  return in;
}

/* Reserve a result value id for a 1-result instruction. */
static IrVal take_val(Block *blk) { return blk->next_val++; }

/* Reserve `n` consecutive result value ids and return the first (0 when n == 0). A
 * multi-result instruction binds `v{first} … v{first+n-1}` in one go, so the ids have to be
 * taken together — this is the whole of "value numbering" for the multi-result case. */
static IrVal take_vals(Block *blk, int n) {
  if (n <= 0) return 0;
  IrVal first = blk->next_val;
  blk->next_val += (uint32_t)n;
  return first;
}

/* A call site that produces more results than the caller asked for would silently drop them,
 * which is exactly the failure mode that hid `irb_call`'s old `nresults == 1 ? 1 : 0` clamp.
 * Refuse loudly instead. */
static void require_single_result(const char *what, int nresults) {
  if (nresults > 1) {
    fprintf(stderr, "irbuilder: %s has %d results; use the multi-result entry point\n",
            what, nresults);
    abort();
  }
}

/* ---- module / function / block ---- */

IrModule *irb_module_new(void) {
  IrModule *m = xmalloc(sizeof(*m));
  /* Zero the WHOLE struct: irb_module_free / irb_add_data also touch data/ndata/
   * cap_data, which a field-by-field init could miss — leaving heap garbage that
   * free()/realloc() blew up on whenever the allocator handed back a dirty chunk. */
  memset(m, 0, sizeof(*m));
  return m;
}

void irb_set_memory(IrModule *m, uint8_t size_log2) {
  m->has_memory = 1; m->mem_log2 = size_log2;
}

uint64_t irb_add_data(IrModule *m, const char *bytes, uint32_t len) {
  uint64_t off = (m->data_top + 7) & ~(uint64_t)7; /* 8-byte align */
  if (m->ndata == m->cap_data) {
    m->cap_data = m->cap_data ? m->cap_data * 2 : 8;
    m->data = realloc(m->data, (size_t)m->cap_data * sizeof(DataSeg));
    if (!m->data) { fprintf(stderr, "irbuilder: out of memory\n"); abort(); }
  }
  char *copy = xmalloc(len ? len : 1);
  if (len) memcpy(copy, bytes, len);
  m->data[m->ndata++] = (DataSeg){off, copy, len};
  m->data_top = off + len;
  return off;
}

uint64_t irb_next_data_off(const IrModule *m) {
  return (m->data_top + 7) & ~(uint64_t)7;
}

IrVal irb_data_addr(IrFunc *f, IrBlock b, uint64_t local_off) {
  /* Link-form own-data address (v9 `data.self`): the object dialect carries the offset in
   * the instruction itself; `link` rewrites it to `i64.const (dbase + local_off)`. Replaces
   * the v8 `i64.const` + out-of-band SelfData relocation. */
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_DATA_SELF; in->nresults = 1; in->offset = local_off;
  return take_val(blk);
}

IrFunc *irb_func_new(IrModule *m, const IrType *params, int nparams,
                     const IrType *results, int nresults) {
  IrFunc *f = xmalloc(sizeof(*f));
  f->module = m;
  f->params = dup_types(params, nparams);   f->nparams = nparams;
  f->results = dup_types(results, nresults); f->nresults = nresults;
  f->blocks = NULL; f->nblocks = 0; f->cap_blocks = 0;
  if (m->nfuncs == m->cap_funcs) {
    m->cap_funcs = m->cap_funcs ? m->cap_funcs * 2 : 4;
    m->funcs = realloc(m->funcs, (size_t)m->cap_funcs * sizeof(IrFunc *));
    if (!m->funcs) { fprintf(stderr, "irbuilder: out of memory\n"); abort(); }
  }
  m->funcs[m->nfuncs++] = f;
  return f;
}

int irb_func_index(const IrModule *m, const IrFunc *f) {
  for (int i = 0; i < m->nfuncs; i++) if (m->funcs[i] == f) return i;
  return -1;
}

void irb_export(IrModule *m, const char *name, const IrFunc *f) {
  int idx = irb_func_index(m, f);
  if (idx < 0) { fprintf(stderr, "irbuilder: export of an unknown function\n"); abort(); }
  if (m->nexports == m->cap_exports) {
    m->cap_exports = m->cap_exports ? m->cap_exports * 2 : 2;
    m->exports = realloc(m->exports, (size_t)m->cap_exports * sizeof(IrExport));
    if (!m->exports) { fprintf(stderr, "irbuilder: out of memory\n"); abort(); }
  }
  size_t n = strlen(name);
  char *copy = xmalloc(n + 1);
  memcpy(copy, name, n + 1);
  m->exports[m->nexports++] = (IrExport){copy, idx};
}

IrBlock irb_block(IrFunc *f, const IrType *params, int nparams) {
  if (f->nblocks == f->cap_blocks) {
    f->cap_blocks = f->cap_blocks ? f->cap_blocks * 2 : 4;
    f->blocks = realloc(f->blocks, (size_t)f->cap_blocks * sizeof(Block));
    if (!f->blocks) { fprintf(stderr, "irbuilder: out of memory\n"); abort(); }
  }
  Block *blk = &f->blocks[f->nblocks];
  memset(blk, 0, sizeof(*blk));
  blk->params = dup_types(params, nparams);
  blk->nparams = nparams;
  blk->next_val = (uint32_t)nparams;   /* params occupy v0..v{nparams-1} */
  blk->term.kind = T_NONE;
  return f->nblocks++;
}

/* ---- value-producing instructions ---- */

IrVal irb_const_i32(IrFunc *f, IrBlock b, int32_t c) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_CONST_I32; in->nresults = 1; in->c32 = c;
  return take_val(blk);
}
IrVal irb_const_i64(IrFunc *f, IrBlock b, int64_t c) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_CONST_I64; in->nresults = 1; in->c64 = c;
  return take_val(blk);
}
IrVal irb_const_f32(IrFunc *f, IrBlock b, uint32_t bits) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_CONST_F32; in->nresults = 1; in->c32 = (int32_t)bits;
  return take_val(blk);
}
IrVal irb_const_f64(IrFunc *f, IrBlock b, uint64_t bits) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_CONST_F64; in->nresults = 1; in->c64 = (int64_t)bits;
  return take_val(blk);
}
IrVal irb_intbin(IrFunc *f, IrBlock b, IrType ty, IrBinOp op, IrVal a, IrVal x) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_INTBIN; in->nresults = 1; in->ty = ty; in->op = (int)op; in->a = a; in->x = x;
  return take_val(blk);
}
IrVal irb_intcmp(IrFunc *f, IrBlock b, IrType ty, IrCmpOp op, IrVal a, IrVal x) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_INTCMP; in->nresults = 1; in->ty = ty; in->op = (int)op; in->a = a; in->x = x;
  return take_val(blk);
}
IrVal irb_floatbin(IrFunc *f, IrBlock b, IrType ty, IrFloatBinOp op, IrVal a, IrVal x) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_FLOATBIN; in->nresults = 1; in->ty = ty; in->op = (int)op; in->a = a; in->x = x;
  return take_val(blk);
}
IrVal irb_floatun(IrFunc *f, IrBlock b, IrType ty, IrFloatUnOp op, IrVal a) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_FLOATUN; in->nresults = 1; in->ty = ty; in->op = (int)op; in->a = a;
  return take_val(blk);
}
IrVal irb_floatcmp(IrFunc *f, IrBlock b, IrType ty, IrFloatCmpOp op, IrVal a, IrVal x) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_FLOATCMP; in->nresults = 1; in->ty = ty; in->op = (int)op; in->a = a; in->x = x;
  return take_val(blk);
}
IrVal irb_cast(IrFunc *f, IrBlock b, IrCastOp op, IrVal a) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_CAST; in->nresults = 1; in->op = (int)op; in->a = a;
  return take_val(blk);
}
IrVal irb_ftoi_sat(IrFunc *f, IrBlock b, IrFToIOp op, IrVal a) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_FTOI; in->nresults = 1; in->op = (int)op; in->a = a;
  return take_val(blk);
}
IrVal irb_itof(IrFunc *f, IrBlock b, IrIToFOp op, IrVal a) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_ITOF; in->nresults = 1; in->op = (int)op; in->a = a;
  return take_val(blk);
}
IrVal irb_load(IrFunc *f, IrBlock b, IrLoadOp op, IrVal addr, uint64_t offset, uint8_t align) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_LOAD; in->nresults = 1; in->op = (int)op;
  in->addr = addr; in->offset = offset; in->align = align;
  return take_val(blk);
}
void irb_store(IrFunc *f, IrBlock b, IrStoreOp op, IrVal addr, IrVal value,
               uint64_t offset, uint8_t align) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_STORE; in->nresults = 0; in->op = (int)op;
  in->addr = addr; in->value = value; in->offset = offset; in->align = align;
}
void irb_mem_copy(IrFunc *f, IrBlock b, IrVal dst, IrVal src, IrVal len) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_MEM_COPY; in->nresults = 0;
  in->addr = dst; in->a = src; in->x = len;
}
void irb_mem_fill(IrFunc *f, IrBlock b, IrVal dst, IrVal val, IrVal len) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_MEM_FILL; in->nresults = 0;
  in->addr = dst; in->value = val; in->x = len;
}
IrVal irb_call(IrFunc *f, IrBlock b, const IrFunc *callee, const IrVal *args, int nargs) {
  Block *blk = block_at(f, b);
  int idx = irb_func_index(f->module, callee);
  if (idx < 0) { fprintf(stderr, "irbuilder: call to unknown function\n"); abort(); }
  Inst *in = push_inst(blk);
  in->kind = K_CALL; in->callee = (uint32_t)idx;
  in->args = dup_vals(args, nargs); in->nargs = nargs;
  require_single_result("irb_call callee", callee->nresults);
  in->nresults = (uint8_t)callee->nresults;
  return in->nresults ? take_val(blk) : 0;
}
IrVal irb_call_multi(IrFunc *f, IrBlock b, const IrFunc *callee,
                     const IrVal *args, int nargs, IrVal *results) {
  Block *blk = block_at(f, b);
  int idx = irb_func_index(f->module, callee);
  if (idx < 0) { fprintf(stderr, "irbuilder: call to unknown function\n"); abort(); }
  if (callee->nresults > 255) {
    fprintf(stderr, "irbuilder: callee has %d results (max 255)\n", callee->nresults); abort();
  }
  Inst *in = push_inst(blk);
  in->kind = K_CALL; in->callee = (uint32_t)idx;
  in->args = dup_vals(args, nargs); in->nargs = nargs;
  in->nresults = (uint8_t)callee->nresults;
  IrVal first = take_vals(blk, callee->nresults);
  for (int i = 0; i < callee->nresults; i++) results[i] = first + (IrVal)i;
  return first;
}
IrVal irb_ref_func(IrFunc *f, IrBlock b, const IrFunc *callee) {
  Block *blk = block_at(f, b);
  int idx = irb_func_index(f->module, callee);
  if (idx < 0) { fprintf(stderr, "irbuilder: ref.func to unknown function\n"); abort(); }
  Inst *in = push_inst(blk);
  in->kind = K_REF_FUNC; in->nresults = 1; in->callee = (uint32_t)idx;
  return take_val(blk);
}
IrVal irb_convert(IrFunc *f, IrBlock b, IrConvOp op, IrVal a) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_CONVERT; in->nresults = 1; in->op = (int)op; in->a = a;
  return take_val(blk);
}
IrVal irb_suspend(IrFunc *f, IrBlock b, IrVal value) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_SUSPEND; in->nresults = 1; in->a = value;
  return take_val(blk);
}
IrVal irb_call_indirect(IrFunc *f, IrBlock b,
                        const IrType *params, int nparams,
                        const IrType *results, int nresults,
                        IrVal idx, const IrVal *args, int nargs) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_CALL_INDIRECT;
  in->sig_params = dup_types(params, nparams); in->sig_np = nparams;
  in->sig_results = dup_types(results, nresults); in->sig_nr = nresults;
  in->addr = idx; /* reuse `addr` slot for the index operand */
  in->args = dup_vals(args, nargs); in->nargs = nargs;
  require_single_result("irb_call_indirect signature", nresults);
  in->nresults = (uint8_t)nresults;
  return in->nresults ? take_val(blk) : 0;
}
IrVal irb_call_import(IrFunc *f, IrBlock b, const char *name,
                      const IrType *params, int nparams,
                      const IrType *results, int nresults,
                      IrVal handle, const IrVal *args, int nargs) {
  Block *blk = block_at(f, b);
  Inst *in = push_inst(blk);
  in->kind = K_CALL_IMPORT;
  in->name = xmalloc(strlen(name) + 1); strcpy(in->name, name);
  in->sig_params = dup_types(params, nparams); in->sig_np = nparams;
  in->sig_results = dup_types(results, nresults); in->sig_nr = nresults;
  in->handle = handle;
  in->args = dup_vals(args, nargs); in->nargs = nargs;
  require_single_result("irb_call_import signature", nresults);
  in->nresults = (uint8_t)nresults;
  return in->nresults ? take_val(blk) : 0;
}

/* ---- terminators ---- */

void irb_br(IrFunc *f, IrBlock b, IrBlock target, const IrVal *args, int nargs) {
  Block *blk = block_at(f, b);
  blk->term.kind = T_BR; blk->term.target = target;
  blk->term.args = dup_vals(args, nargs); blk->term.nargs = nargs;
}
void irb_br_if(IrFunc *f, IrBlock b, IrVal cond,
               IrBlock then_blk, const IrVal *then_args, int nthen,
               IrBlock else_blk, const IrVal *else_args, int nelse) {
  Block *blk = block_at(f, b);
  blk->term.kind = T_BRIF; blk->term.cond = cond;
  blk->term.then_blk = then_blk; blk->term.then_args = dup_vals(then_args, nthen); blk->term.nthen = nthen;
  blk->term.else_blk = else_blk; blk->term.else_args = dup_vals(else_args, nelse); blk->term.nelse = nelse;
}
void irb_return(IrFunc *f, IrBlock b, const IrVal *vals, int nvals) {
  Block *blk = block_at(f, b);
  blk->term.kind = T_RETURN;
  blk->term.ret_vals = dup_vals(vals, nvals); blk->term.nret = nvals;
}
void irb_return_call(IrFunc *f, IrBlock b, const IrFunc *callee, const IrVal *args, int nargs) {
  int idx = irb_func_index(f->module, callee);
  if (idx < 0) { fprintf(stderr, "irbuilder: return_call to unknown function\n"); abort(); }
  Block *blk = block_at(f, b);
  blk->term.kind = T_RETURN_CALL;
  blk->term.rc_func = (uint32_t)idx;
  blk->term.args = dup_vals(args, nargs); blk->term.nargs = nargs;
}

/* ---- text serialization ---- */

/* A growable string buffer. */
typedef struct { char *buf; size_t len, cap; } Out;

/* Cold grow path — a separate (non-inlined) function so the common `out_str` append emits as a
 * self-contained leaf. On the TEMEN tier-up path a `Call` to an interpreter-resident helper on the
 * hot path bounces cross-tier on *every* append (out_str is ~96% of the compiler's bounces, one per
 * IR token); keeping only this rare realloc off the hot path collapses that. */
static void out_grow(Out *o, size_t need) {
  while (need > o->cap) o->cap = o->cap ? o->cap * 2 : 256;
  o->buf = realloc(o->buf, o->cap);
  if (!o->buf) { fprintf(stderr, "irbuilder: out of memory\n"); abort(); }
}
static void out_reserve(Out *o, size_t extra) {
  size_t need = o->len + extra + 1;
  if (need > o->cap) out_grow(o, need);
}
static void out_str(Out *o, const char *s) {
  /* Inline `strlen` + the capacity check so the no-grow hot path calls nothing (memcpy lowers to an
   * inline op): only an actual realloc (`out_grow`) leaves the emitted tier. */
  size_t n = 0; while (s[n]) n++;
  size_t need = o->len + n + 1;
  if (need > o->cap) out_grow(o, need);
  memcpy(o->buf + o->len, s, n);
  o->len += n;
  o->buf[o->len] = '\0';
}
static void out_fmt(Out *o, const char *fmt, ...) {
  char tmp[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  if (n < 0) { fprintf(stderr, "irbuilder: format error\n"); abort(); }
  if ((size_t)n < sizeof(tmp)) { out_str(o, tmp); return; }
  /* rare: longer than the stack buffer */
  char *big = xmalloc((size_t)n + 1);
  va_start(ap, fmt);
  vsnprintf(big, (size_t)n + 1, fmt, ap);
  va_end(ap);
  out_str(o, big);
  free(big);
}

static const char *type_name(IrType t) {
  switch (t) {
    case IRB_I32: return "i32";
    case IRB_I64: return "i64";
    case IRB_F32: return "f32";
    case IRB_F64: return "f64";
    case IRB_V128: return "v128";
    case IRB_REF: return "ref";
  }
  return "?";
}
static const char *binop_name(int op) {
  static const char *n[] = {"add","sub","mul","div_s","div_u","rem_s","rem_u",
                            "and","or","xor","shl","shr_s","shr_u","rotl","rotr"};
  return n[op];
}
static const char *cmpop_name(int op) {
  static const char *n[] = {"eq","ne","lt_s","lt_u","le_s","le_u","gt_s","gt_u","ge_s","ge_u"};
  return n[op];
}
static const char *loadop_name(int op) {
  static const char *n[] = {"i32.load","i64.load","f32.load","f64.load",
                            "i32.load8_s","i32.load8_u","i32.load16_s","i32.load16_u",
                            "i64.load8_s","i64.load8_u","i64.load16_s","i64.load16_u",
                            "i64.load32_s","i64.load32_u"};
  return n[op];
}
static const char *storeop_name(int op) {
  static const char *n[] = {"i32.store","i64.store","f32.store","f64.store",
                            "i32.store8","i32.store16","i64.store8","i64.store16","i64.store32"};
  return n[op];
}

/* `(v0, v1, ...)` — matches temen-text's arglist (function-flat SSA indices, temen#3496). */
static void out_arglist(Out *o, uint32_t base, const IrVal *args, int n) {
  out_str(o, "(");
  for (int i = 0; i < n; i++) out_fmt(o, "%sv%u", i ? ", " : "", base + args[i]);
  out_str(o, ")");
}
static void out_typelist(Out *o, const IrType *ts, int n) {
  for (int i = 0; i < n; i++) out_fmt(o, "%s%s", i ? ", " : "", type_name(ts[i]));
}
/* ` offset=N` (omitted when zero) — matches temen-text's memarg. */
static void out_memarg(Out *o, uint64_t offset, uint8_t align) {
  (void)align;
  if (offset != 0) out_fmt(o, " offset=%llu", (unsigned long long)offset);
}

static void out_f32_const(Out *o, uint32_t bits) {
  uint32_t exp = (bits >> 23) & 0xFFu;
  uint32_t frac = bits & 0x7FFFFFu;
  if (exp == 0xFFu) {
    if (frac != 0) { out_fmt(o, "nan:%u", bits); return; }
    out_str(o, (bits >> 31) ? "-inf" : "inf");
    return;
  }
  float v = 0.0f;
  memcpy(&v, &bits, sizeof(v));
  char buf[64];
  snprintf(buf, sizeof(buf), "%.9g", (double)v);
  if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E')) {
    size_t n = strlen(buf);
    if (n + 2 < sizeof(buf)) { buf[n] = '.'; buf[n + 1] = '0'; buf[n + 2] = '\0'; }
  }
  out_str(o, buf);
}

static void out_f64_const(Out *o, uint64_t bits) {
  uint64_t exp = (bits >> 52) & 0x7FFULL;
  uint64_t frac = bits & 0xFFFFFFFFFFFFFULL;
  if (exp == 0x7FFULL) {
    if (frac != 0) { out_fmt(o, "nan:%llu", (unsigned long long)bits); return; }
    out_str(o, (bits >> 63) ? "-inf" : "inf");
    return;
  }
  double v = 0.0;
  memcpy(&v, &bits, sizeof(v));
  char buf[64];
  snprintf(buf, sizeof(buf), "%.17g", v);
  if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E')) {
    size_t n = strlen(buf);
    if (n + 2 < sizeof(buf)) { buf[n] = '.'; buf[n + 1] = '0'; buf[n + 2] = '\0'; }
  }
  out_str(o, buf);
}

static void out_inst(Out *o, uint32_t base, const Inst *in) {
  switch (in->kind) {
    case K_CONST_I32: out_fmt(o, "i32.const %d", in->c32); break;
    case K_CONST_I64: out_fmt(o, "i64.const %lld", (long long)in->c64); break;
    case K_CONST_F32: out_str(o, "f32.const "); out_f32_const(o, (uint32_t)in->c32); break;
    case K_CONST_F64: out_str(o, "f64.const "); out_f64_const(o, (uint64_t)in->c64); break;
    case K_INTBIN:
      out_fmt(o, "%s.%s v%u v%u", type_name(in->ty), binop_name(in->op), base + in->a, base + in->x); break;
    case K_INTCMP:
      out_fmt(o, "%s.%s v%u v%u", type_name(in->ty), cmpop_name(in->op), base + in->a, base + in->x); break;
    case K_FLOATBIN: {
      static const char *fb[] = {"add", "sub", "mul", "div", "min", "max", "copysign"};
      out_fmt(o, "%s.%s v%u v%u", type_name(in->ty), fb[in->op], base + in->a, base + in->x); break;
    }
    case K_FLOATUN: {
      static const char *fu[] = {"abs", "neg", "sqrt", "ceil", "floor", "trunc", "nearest"};
      out_fmt(o, "%s.%s v%u", type_name(in->ty), fu[in->op], base + in->a); break;
    }
    case K_FLOATCMP: {
      static const char *fc[] = {"eq", "ne", "lt", "le", "gt", "ge"};
      out_fmt(o, "%s.%s v%u v%u", type_name(in->ty), fc[in->op], base + in->a, base + in->x); break;
    }
    case K_CAST: {
      static const char *cs[] = {
        "f32.demote_f64", "f64.promote_f32",
        "f32.reinterpret_i32", "i32.reinterpret_f32",
        "f64.reinterpret_i64", "i64.reinterpret_f64"
      };
      out_fmt(o, "%s v%u", cs[in->op], base + in->a); break;
    }
    case K_FTOI: {
      static const char *ft[] = {
        "i32.trunc_sat_f32_s", "i32.trunc_sat_f32_u", "i64.trunc_sat_f32_s", "i64.trunc_sat_f32_u",
        "i32.trunc_sat_f64_s", "i32.trunc_sat_f64_u", "i64.trunc_sat_f64_s", "i64.trunc_sat_f64_u"
      };
      out_fmt(o, "%s v%u", ft[in->op], base + in->a); break;
    }
    case K_ITOF: {
      static const char *it[] = {
        "f32.convert_i32_s", "f32.convert_i32_u", "f32.convert_i64_s", "f32.convert_i64_u",
        "f64.convert_i32_s", "f64.convert_i32_u", "f64.convert_i64_s", "f64.convert_i64_u"
      };
      out_fmt(o, "%s v%u", it[in->op], base + in->a); break;
    }
    case K_LOAD:
      out_fmt(o, "%s v%u", loadop_name(in->op), base + in->addr); out_memarg(o, in->offset, in->align); break;
    case K_STORE:
      out_fmt(o, "%s v%u v%u", storeop_name(in->op), base + in->addr, base + in->value);
      out_memarg(o, in->offset, in->align); break;
    case K_MEM_COPY:
      out_fmt(o, "mem.copy v%u v%u v%u", base + in->addr, base + in->a, base + in->x); break;
    case K_MEM_FILL:
      out_fmt(o, "mem.fill v%u v%u v%u", base + in->addr, base + in->value, base + in->x); break;
    case K_CALL:
      out_fmt(o, "call %u", in->callee); out_arglist(o, base, in->args, in->nargs); break;
    case K_CALL_IMPORT:
      /* Name-inline link-form symbolic call: `call.sym "name" (sig) v<h> (args)` — the
       * linker (`link_with_manifest`) resolves the name against the runtime's exports.
       * (`call.import <idx>` is now the manifest capability form, emitted by temen-llvm for
       * the runtime's own `write`/`exit`; the program only makes symbolic runtime calls.) */
      out_fmt(o, "call.sym \"%s\" (", in->name);
      out_typelist(o, in->sig_params, in->sig_np);
      out_str(o, ") -> (");
      out_typelist(o, in->sig_results, in->sig_nr);
      out_fmt(o, ") v%u", base + in->handle);
      out_arglist(o, base, in->args, in->nargs);
      break;
    case K_REF_FUNC:
      out_fmt(o, "ref.func %u", in->callee); break;
    case K_DATA_SELF:
      out_fmt(o, "data.self %llu", (unsigned long long)in->offset); break;
    case K_SUSPEND:
      out_fmt(o, "suspend v%u", base + in->a); break;
    case K_CONVERT: {
      static const char *cn[] = {"i64.extend_i32_s", "i64.extend_i32_u", "i32.wrap_i64"};
      out_fmt(o, "%s v%u", cn[in->op], base + in->a); break;
    }
    case K_CALL_INDIRECT:
      out_str(o, "call.dyn (");  /* #900: the indirect-call mnemonic is `call.dyn` */
      out_typelist(o, in->sig_params, in->sig_np);
      out_str(o, ") -> (");
      out_typelist(o, in->sig_results, in->sig_nr);
      out_fmt(o, ") v%u", base + in->addr);
      out_arglist(o, base, in->args, in->nargs);
      break;
  }
}

static void out_term(Out *o, uint32_t base, const Term *t) {
  switch (t->kind) {
    case T_BR:
      out_fmt(o, "br %d", t->target); out_arglist(o, base, t->args, t->nargs); break;
    case T_BRIF:
      out_fmt(o, "br_if v%u %d", base + t->cond, t->then_blk);
      out_arglist(o, base, t->then_args, t->nthen);
      out_fmt(o, " %d", t->else_blk);
      out_arglist(o, base, t->else_args, t->nelse);
      break;
    case T_RETURN:
      if (t->nret == 0) { out_str(o, "return"); }
      else {
        out_str(o, "return ");
        for (int i = 0; i < t->nret; i++) out_fmt(o, "%sv%u", i ? ", " : "", base + t->ret_vals[i]);
      }
      break;
    case T_RETURN_CALL:
      out_fmt(o, "return_call %u", t->rc_func);
      out_arglist(o, base, t->args, t->nargs);
      break;
    case T_NONE:
    default:
      /* No terminator set — emit `unreachable` so the text still parses (a missing
       * terminator is a codegen bug the verifier would otherwise flag downstream). */
      out_str(o, "unreachable");
      break;
  }
}

static void out_func(Out *o, const IrFunc *f, int idx) {
  /* §3.5 settled surface (matches temen-text's canonical printer): every definition carries
   * its positional label and one brace construct nests everything —
   * `func N (…) -> (…) { block N (…) { … } }`. Blocks indent 2 spaces, their bodies 4; a
   * branch names its target block by bare index (`br <n>(args)` / `br_if v<c> <then>(args)
   * <else>(args)`). Values use function-flat SSA numbering (temen#3496). */
  out_fmt(o, "func %d (", idx);
  out_typelist(o, f->params, f->nparams);
  out_str(o, ") -> (");
  out_typelist(o, f->results, f->nresults);
  out_str(o, ") {\n");
  uint32_t next = 0;
  for (int bi = 0; bi < f->nblocks; bi++) {
    const Block *blk = &f->blocks[bi];
    uint32_t base = next;
    out_fmt(o, "  block %d (", bi);
    for (int i = 0; i < blk->nparams; i++)
      out_fmt(o, "%sv%u: %s", i ? ", " : "", base + (uint32_t)i, type_name(blk->params[i]));
    out_str(o, ") {\n");
    next += (uint32_t)blk->nparams;
    for (int ii = 0; ii < blk->ninsts; ii++) {
      const Inst *in = &blk->insts[ii];
      if (in->nresults == 0) { out_str(o, "    "); out_inst(o, base, in); out_str(o, "\n"); }
      else {
        /* A multi-result instruction binds every id it took: `v2, v3 = call 0(v0, v1)`. */
        out_str(o, "    ");
        for (int k = 0; k < in->nresults; k++) out_fmt(o, "%sv%u", k ? ", " : "", next + (uint32_t)k);
        out_str(o, " = ");
        out_inst(o, base, in);
        out_str(o, "\n");
        next += in->nresults;
      }
    }
    out_str(o, "    ");
    out_term(o, base, &blk->term);
    out_str(o, "\n  }\n");
  }
  out_str(o, "}\n");
}

/* Escape data bytes for temen-text: printable ASCII verbatim (except \ and "), else \xHH. */
static void out_data_bytes(Out *o, const char *b, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)b[i];
    if (c == '\\') out_str(o, "\\\\");
    else if (c == '"') out_str(o, "\\\"");
    else if (c >= 0x20 && c <= 0x7e) { char s[2] = {(char)c, 0}; out_str(o, s); }
    else out_fmt(o, "\\x%02x", c);
  }
}

char *irb_to_text(const IrModule *m) {
  Out o = {0};
  for (int i = 0; i < m->ndata; i++) {
    out_fmt(&o, "data ro %llu \"", (unsigned long long)m->data[i].off);
    out_data_bytes(&o, m->data[i].bytes, m->data[i].len);
    out_str(&o, "\"\n");
  }
  if (m->has_memory) out_fmt(&o, "memory %u\n\n", (unsigned)m->mem_log2);
  /* temen-text's function exports, `export <idx> func "<name>" <funcidx>`. The names are the
   * codegen's own identifiers, so they need no escaping. */
  for (int i = 0; i < m->nexports; i++)
    out_fmt(&o, "export %d func \"%s\" %d\n%s", i, m->exports[i].name, m->exports[i].func,
            i + 1 == m->nexports ? "\n" : "");
  for (int i = 0; i < m->nfuncs; i++) {
    if (i > 0) out_str(&o, "\n");
    out_func(&o, m->funcs[i], i);
  }
  if (!o.buf) { o.buf = xmalloc(1); o.buf[0] = '\0'; }
  return o.buf;
}

/* ---- binary (temen-encode) serialization ---- */

/* Byte-oriented writers over the same growable buffer as the text path. Unlike
 * out_str these are NUL-safe (length-tracked), mirroring temen-encode's write_* helpers
 * (crates/temen-encode/src/lib.rs). The `\0` sentinel out_reserve keeps past `len` is
 * inert here — binary content is delimited by `len`, never by a terminator. */
/* The byte and varint writers are the encoder's innermost operations — `out_uleb` alone was
 * 14,055 calls (20.7% of all calls) in a tour compile, one per integer field written, and clang
 * would not inline them on its own. Forced inline: ~15,550 calls per compile removed, which matters
 * in the guest where a call is an interpreter dispatch rather than a few cycles (#97). */
static void out_u8(Out *o, uint8_t b) {
  out_reserve(o, 1);
  o->buf[o->len++] = (char)b;
  o->buf[o->len] = '\0';
}
static void out_raw(Out *o, const void *p, size_t n) {
  out_reserve(o, n);
  memcpy(o->buf + o->len, p, n);
  o->len += n;
  o->buf[o->len] = '\0';
}
/* Unsigned LEB128 (temen-encode `write_uleb`). */
static void out_uleb(Out *o, uint64_t v) {
  for (;;) {
    uint8_t byte = (uint8_t)(v & 0x7f);
    v >>= 7;
    if (v) out_u8(o, byte | 0x80);
    else { out_u8(o, byte); break; }
  }
}
/* Signed LEB128 (temen-encode `write_sleb`): arithmetic shift, sign-terminated. */
static void out_sleb(Out *o, int64_t v) {
  for (;;) {
    uint8_t byte = (uint8_t)(v & 0x7f);
    v >>= 7; /* arithmetic (sign-extending) shift */
    int sign = (byte & 0x40) != 0;
    if ((v == 0 && !sign) || (v == -1 && sign)) { out_u8(o, byte); break; }
    out_u8(o, byte | 0x80);
  }
}
/* Type list: count, then one tag per type. IrType's ordinal is the temen ValType tag
 * (I32=0,I64=1,F32=2,F64=3,V128=4,REF=5 — verified against temen-ir::ValType). */
static void out_types_bin(Out *o, const IrType *ts, int n) {
  out_uleb(o, (uint64_t)n);
  for (int i = 0; i < n; i++) out_u8(o, (uint8_t)ts[i]);
}
/* Wire v22 (temen#3496): delta-encoded function-flat SSA value index (`cur_val - 1 - flat_v`). */
static void out_val(Out *o, uint32_t cur_val, uint32_t blk_base, IrVal v) {
  out_uleb(o, (uint64_t)(cur_val - 1u - (blk_base + v)));
}
/* Value-index list: count, then one delta-encoded uleb per index (temen-encode `write_vals`). */
static void out_vals(Out *o, uint32_t cur_val, uint32_t blk_base, const IrVal *idxs, int n) {
  out_uleb(o, (uint64_t)n);
  for (int i = 0; i < n; i++) out_val(o, cur_val, blk_base, idxs[i]);
}

/* The import + type sections `temen_text::parse_module` interns from name-inline
 * `call.sym "name" (sig) v<h> (args)` — reconstructed here so the binary references the
 * same indices the text path would (round-trip equality). A `call.sym` first interns its
 * signature as a `TypeEntry::Func` (dedup by structural equality), then an import keyed by
 * (name, that type index); both in first-encounter order over funcs→blocks→insts, exactly
 * the source order irb_to_text emits and parse_module walks. */
typedef struct { IrType *params; int np; IrType *results; int nr; } SigEntry;
typedef struct { const char *name; uint32_t type_idx; } ImpEntry;
/* Both tables are interned **per call-site instruction** over the whole module, so their linear
 * scans dominated a compile: 1,640 `intern_type` calls produced 6,562 `bcmp` (sig_eq's elementwise
 * compares, which clang lowers to bcmp) and 1,608 `intern_import` calls produced 10,339 `strcmp` —
 * together ~30% of every call the compiler made (#97). Each table now carries an open-addressed
 * index keyed by a hash of its entry, holding `slot = index + 1` (0 = empty).
 *
 * Index assignment is unchanged: a hit returns the existing index, a miss appends at the end, so
 * entries still land in first-encounter order — which the wire format REQUIRES, because these
 * indices must match the ones `temen_text::parse_module` derives from the text form (the round-trip
 * equality this encoder is gated on). */
#define IRB_INTERN_CAP 1024u /* power of two; tables hold a handful of entries in practice */
typedef struct {
  SigEntry *types; int ntypes, cap_types;
  ImpEntry *imports; int nimports, cap_imports;
  uint32_t type_ix[IRB_INTERN_CAP];   /* hash -> type index + 1 */
  uint32_t imp_ix[IRB_INTERN_CAP];    /* hash -> import index + 1 */
} ImportTable;

/* FNV-1a over the bytes of a signature / a name; any stable hash works, collisions just fall
 * through to the next slot and are resolved by the exact comparison the scan used before. */
static uint32_t irb_hash_bytes(uint32_t h, const void *p, size_t n) {
  const unsigned char *b = (const unsigned char *)p;
  for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
  return h;
}
static uint32_t sig_hash(const IrType *p, int np, const IrType *r, int nr) {
  uint32_t h = 2166136261u;
  h = irb_hash_bytes(h, &np, sizeof np);
  h = irb_hash_bytes(h, &nr, sizeof nr);
  h = irb_hash_bytes(h, p, (size_t)np * sizeof *p);
  h = irb_hash_bytes(h, r, (size_t)nr * sizeof *r);
  return h;
}
static uint32_t imp_hash(const char *name, uint32_t type_idx) {
  uint32_t h = 2166136261u;
  h = irb_hash_bytes(h, &type_idx, sizeof type_idx);
  return irb_hash_bytes(h, name, strlen(name));
}

static int sig_eq(const SigEntry *e, const IrType *p, int np, const IrType *r, int nr) {
  if (e->np != np || e->nr != nr) return 0;
  for (int i = 0; i < np; i++) if (e->params[i] != p[i]) return 0;
  for (int i = 0; i < nr; i++) if (e->results[i] != r[i]) return 0;
  return 1;
}
static uint32_t intern_type(ImportTable *t, const IrType *p, int np, const IrType *r, int nr) {
  /* Use the hash index while the table has slack; past 3/4 full fall back to the original linear
   * scan so probing can never run out of free slots (and so an unbounded entry count stays
   * correct, just slower). `ntypes` only grows, so this switch is one-way. */
  uint32_t mask = IRB_INTERN_CAP - 1, h = 0;
  int hashed = (uint32_t)t->ntypes * 4u < IRB_INTERN_CAP * 3u;
  if (hashed) {
    for (h = sig_hash(p, np, r, nr) & mask;; h = (h + 1) & mask) {
      uint32_t slot = t->type_ix[h];
      if (!slot) break; /* free slot: absent — `h` is where the new index gets recorded below */
      if (sig_eq(&t->types[slot - 1], p, np, r, nr)) return slot - 1;
    }
  } else {
    for (int i = 0; i < t->ntypes; i++) if (sig_eq(&t->types[i], p, np, r, nr)) return (uint32_t)i;
  }
  if (t->ntypes == t->cap_types) {
    t->cap_types = t->cap_types ? t->cap_types * 2 : 4;
    t->types = realloc(t->types, (size_t)t->cap_types * sizeof(SigEntry));
    if (!t->types) { fprintf(stderr, "irbuilder: out of memory\n"); abort(); }
  }
  SigEntry *e = &t->types[t->ntypes];
  e->params = dup_types(p, np); e->np = np;
  e->results = dup_types(r, nr); e->nr = nr;
  if (hashed) t->type_ix[h] = (uint32_t)t->ntypes + 1;
  return (uint32_t)t->ntypes++;
}
static uint32_t intern_import(ImportTable *t, const char *name, uint32_t type_idx) {
  /* Same shape as `intern_type`: hashed while there is slack, linear past 3/4 full. */
  uint32_t mask = IRB_INTERN_CAP - 1, h = 0;
  int hashed = (uint32_t)t->nimports * 4u < IRB_INTERN_CAP * 3u;
  if (hashed) {
    for (h = imp_hash(name, type_idx) & mask;; h = (h + 1) & mask) {
      uint32_t slot = t->imp_ix[h];
      if (!slot) break;
      const ImpEntry *e = &t->imports[slot - 1];
      if (e->type_idx == type_idx && !strcmp(e->name, name)) return slot - 1;
    }
  } else {
    for (int i = 0; i < t->nimports; i++)
      if (t->imports[i].type_idx == type_idx && !strcmp(t->imports[i].name, name)) return (uint32_t)i;
  }
  if (t->nimports == t->cap_imports) {
    t->cap_imports = t->cap_imports ? t->cap_imports * 2 : 4;
    t->imports = realloc(t->imports, (size_t)t->cap_imports * sizeof(ImpEntry));
    if (!t->imports) { fprintf(stderr, "irbuilder: out of memory\n"); abort(); }
  }
  t->imports[t->nimports] = (ImpEntry){name, type_idx};
  if (hashed) t->imp_ix[h] = (uint32_t)t->nimports + 1;
  return (uint32_t)t->nimports++;
}

static void enc_inst(Out *o, uint32_t cur_val, uint32_t blk_base, const Inst *in, ImportTable *tab) {
  switch (in->kind) {
    case K_CONST_I32: out_u8(o, 0x10); out_sleb(o, (int64_t)in->c32); break;
    case K_CONST_I64: out_u8(o, 0x11); out_sleb(o, in->c64); break;
    case K_CONST_F32: {
      uint32_t b = (uint32_t)in->c32;
      uint8_t le[4] = { (uint8_t)b, (uint8_t)(b >> 8), (uint8_t)(b >> 16), (uint8_t)(b >> 24) };
      out_u8(o, 0x12); out_raw(o, le, 4); break;
    }
    case K_CONST_F64: {
      uint64_t b = (uint64_t)in->c64;
      uint8_t le[8] = {
        (uint8_t)b, (uint8_t)(b >> 8), (uint8_t)(b >> 16), (uint8_t)(b >> 24),
        (uint8_t)(b >> 32), (uint8_t)(b >> 40), (uint8_t)(b >> 48), (uint8_t)(b >> 56)
      };
      out_u8(o, 0x13); out_raw(o, le, 8); break;
    }
    /* Wire v16 (temen#2585): an integer binary or compare op of two values is its family's
     * register opcode, then the op's BinOp or CmpOp index. The one-byte opcodes are the immediate
     * forms, which irb never emits: temen folds constants itself. */
    case K_INTBIN:
      out_u8(o, (uint8_t)(in->ty == IRB_I32 ? 0x2F : 0x4F)); out_u8(o, (uint8_t)in->op);
      out_val(o, cur_val, blk_base, in->a); out_val(o, cur_val, blk_base, in->x); break;
    case K_INTCMP:
      out_u8(o, (uint8_t)(in->ty == IRB_I32 ? 0x3B : 0x5B)); out_u8(o, (uint8_t)in->op);
      out_val(o, cur_val, blk_base, in->a); out_val(o, cur_val, blk_base, in->x); break;
    case K_FLOATBIN:
      out_u8(o, (uint8_t)((in->ty == IRB_F32 ? 0x90 : 0xA0) + in->op));
      out_val(o, cur_val, blk_base, in->a); out_val(o, cur_val, blk_base, in->x); break;
    case K_FLOATUN:
      out_u8(o, (uint8_t)((in->ty == IRB_F32 ? 0x98 : 0xA8) + in->op));
      out_val(o, cur_val, blk_base, in->a); break;
    case K_FLOATCMP:
      out_u8(o, (uint8_t)((in->ty == IRB_F32 ? 0xB0 : 0xB8) + in->op));
      out_val(o, cur_val, blk_base, in->a); out_val(o, cur_val, blk_base, in->x); break;
    case K_CAST:
      out_u8(o, (uint8_t)(0xC0 + in->op)); out_val(o, cur_val, blk_base, in->a); break;
    case K_FTOI:
      out_u8(o, (uint8_t)(0xD0 + in->op)); out_val(o, cur_val, blk_base, in->a); break;
    case K_ITOF:
      out_u8(o, (uint8_t)(0xE0 + in->op)); out_val(o, cur_val, blk_base, in->a); break;
    case K_LOAD:
      /* LOAD = opcode, addr, offset (no align byte — the align field was removed from the wire). */
      out_u8(o, (uint8_t)(0xF0 + in->op));
      out_val(o, cur_val, blk_base, in->addr); out_uleb(o, in->offset); break;
    case K_STORE:
      /* STORE = opcode, addr, value, offset (no align byte). */
      out_u8(o, (uint8_t)(0x84 + in->op));
      out_val(o, cur_val, blk_base, in->addr); out_val(o, cur_val, blk_base, in->value);
      out_uleb(o, in->offset); break;
    case K_MEM_COPY:
      out_u8(o, 0x8D);
      out_val(o, cur_val, blk_base, in->addr); out_val(o, cur_val, blk_base, in->a);
      out_val(o, cur_val, blk_base, in->x); break;
    case K_MEM_FILL:
      out_u8(o, 0x8F);
      out_val(o, cur_val, blk_base, in->addr); out_val(o, cur_val, blk_base, in->value);
      out_val(o, cur_val, blk_base, in->x); break;
    case K_CALL:
      out_u8(o, 0x73); out_uleb(o, in->callee);
      out_vals(o, cur_val, blk_base, in->args, in->nargs); break;
    case K_CALL_IMPORT: {
      /* Name-inline `call.sym` -> CALL_SYM (0x7B in the #900 consolidated call band) by
       * interned import index. Wire v21 (temen#3492) dropped the redundant `.sig` index:
       * CALL_SYM = import idx, handle, arg idx-list. */
      uint32_t ti = intern_type(tab, in->sig_params, in->sig_np, in->sig_results, in->sig_nr);
      uint32_t idx = intern_import(tab, in->name, ti);
      out_u8(o, 0x7B);
      out_uleb(o, idx);
      out_val(o, cur_val, blk_base, in->handle);
      out_vals(o, cur_val, blk_base, in->args, in->nargs);
      break;
    }
    case K_REF_FUNC: out_u8(o, 0x75); out_uleb(o, in->callee); break;
    /* object-dialect own-data addr; the trailing byte is v12's `tls` flag (0: the data image, not a
     * thread-local template — JACL declares no `_Thread_local`s). */
    case K_DATA_SELF: out_u8(o, 0x07); out_uleb(o, in->offset); out_u8(o, 0); break;
    case K_CONVERT:
      out_u8(o, in->op == IRB_EXTEND_I32S ? 0x60 : in->op == IRB_EXTEND_I32U ? 0x61 : 0x62);
      out_val(o, cur_val, blk_base, in->a); break;
    case K_CALL_INDIRECT: {
      /* #922: CALL_INDIRECT = sig type-idx (interned), idx, arg idx-list. */
      uint32_t ti = intern_type(tab, in->sig_params, in->sig_np, in->sig_results, in->sig_nr);
      out_u8(o, 0x74);
      out_uleb(o, ti);
      out_val(o, cur_val, blk_base, in->addr); /* the index operand reuses the `addr` slot */
      out_vals(o, cur_val, blk_base, in->args, in->nargs); break;
    }
    case K_SUSPEND: out_u8(o, 0xCC); out_val(o, cur_val, blk_base, in->a); break;
  }
}

static void enc_term(Out *o, uint32_t cur_val, uint32_t blk_base, const Term *t) {
  switch (t->kind) {
    case T_BR:
      out_u8(o, 0x80); out_uleb(o, (uint32_t)t->target);
      out_vals(o, cur_val, blk_base, t->args, t->nargs); break;
    case T_BRIF:
      out_u8(o, 0x81); out_val(o, cur_val, blk_base, t->cond);
      out_uleb(o, (uint32_t)t->then_blk); out_vals(o, cur_val, blk_base, t->then_args, t->nthen);
      out_uleb(o, (uint32_t)t->else_blk); out_vals(o, cur_val, blk_base, t->else_args, t->nelse); break;
    case T_RETURN:
      out_u8(o, 0x83); out_vals(o, cur_val, blk_base, t->ret_vals, t->nret); break;
    case T_RETURN_CALL:
      out_u8(o, 0x85); out_uleb(o, t->rc_func);
      out_vals(o, cur_val, blk_base, t->args, t->nargs); break;
    case T_NONE:
    default:
      out_u8(o, 0x8F); break; /* UNREACHABLE — matches irb_to_text's missing-terminator fallback */
  }
}

static void enc_func(Out *o, const IrFunc *f, ImportTable *tab) {
  /* Wire v21 (temen#3493): function signature lives in the module-level `func_sig_pool` +
   * `func_sigs` table and `blocks[0].params` is omitted (it always equals `f.params`).
   * Wire v22 (temen#3496): per-block captures table removed; SSA operands are function-flat and
   * delta-encoded from `cur_val`. */
  out_uleb(o, (uint64_t)f->nblocks);
  uint32_t cur_val = 0;
  for (int bi = 0; bi < f->nblocks; bi++) {
    const Block *blk = &f->blocks[bi];
    uint32_t blk_base = cur_val;
    /* v14: the block's parent as a distance back from it (entry = 0). */
    out_uleb(o, (uint64_t)bi);
    if (bi > 0) out_types_bin(o, blk->params, blk->nparams);
    cur_val += (uint32_t)blk->nparams;
    out_uleb(o, (uint64_t)blk->ninsts);
    for (int ii = 0; ii < blk->ninsts; ii++) {
      enc_inst(o, cur_val, blk_base, &blk->insts[ii], tab);
      cur_val += (uint32_t)blk->insts[ii].nresults;
    }
    enc_term(o, cur_val, blk_base, &blk->term);
  }
}

/* Wire v20 (temen#3472): interned module symbol table (imports + exports), written once after
 * the memory descriptor so section headers reference compact SymId ulebs. */
typedef struct {
  const char **names;
  size_t *lens;
  int n, cap;
  size_t total_bytes;
  uint32_t ix[IRB_INTERN_CAP]; /* hash -> sym index + 1 */
} SymTab;

static uint32_t sym_intern(SymTab *s, const char *name) {
  size_t len = strlen(name);
  uint32_t mask = IRB_INTERN_CAP - 1, h = 0;
  int hashed = (uint32_t)s->n * 4u < IRB_INTERN_CAP * 3u;
  if (hashed) {
    for (h = irb_hash_bytes(2166136261u, name, len) & mask;; h = (h + 1) & mask) {
      uint32_t slot = s->ix[h];
      if (!slot) break;
      if (s->lens[slot - 1] == len && !memcmp(s->names[slot - 1], name, len)) return slot - 1;
    }
  } else {
    for (int i = 0; i < s->n; i++)
      if (s->lens[i] == len && !memcmp(s->names[i], name, len)) return (uint32_t)i;
  }
  if (s->n == s->cap) {
    s->cap = s->cap ? s->cap * 2 : 8;
    s->names = realloc(s->names, (size_t)s->cap * sizeof(const char *));
    s->lens = realloc(s->lens, (size_t)s->cap * sizeof(size_t));
    if (!s->names || !s->lens) { fprintf(stderr, "irbuilder: out of memory\n"); abort(); }
  }
  s->names[s->n] = name;
  s->lens[s->n] = len;
  s->total_bytes += len;
  if (hashed) s->ix[h] = (uint32_t)s->n + 1;
  return (uint32_t)s->n++;
}

uint8_t *irb_to_encoded(const IrModule *m, size_t *out_len) {
  /* Pre-pass: build the import/type tables (first-encounter order) and track object-dialect
   * HeaderPicFacts flags (`temen_ir::pic_flag`: bit 0 = USES_REF_FUNC, bit 2 = USES_FIBERS,
   * bit 4 = USES_DATA_SELF) before writing sections. */
  ImportTable tab; memset(&tab, 0, sizeof tab);
  int has_data_self = 0;
  uint8_t pic_flags = 0;
  for (int fi = 0; fi < m->nfuncs; fi++) {
    IrFunc *f = m->funcs[fi];
    for (int bi = 0; bi < f->nblocks; bi++) {
      Block *blk = &f->blocks[bi];
      for (int ii = 0; ii < blk->ninsts; ii++) {
        const Inst *in = &blk->insts[ii];
        if (in->kind == K_CALL_IMPORT) {
          uint32_t ti = intern_type(&tab, in->sig_params, in->sig_np, in->sig_results, in->sig_nr);
          intern_import(&tab, in->name, ti);
        } else if (in->kind == K_CALL_INDIRECT) {
          /* #922: call.indirect now references an interned type-section index, not an inline sig —
           * intern it here (source order) so the type section matches what parse_module builds. */
          intern_type(&tab, in->sig_params, in->sig_np, in->sig_results, in->sig_nr);
        } else if (in->kind == K_DATA_SELF) {
          has_data_self = 1;
          pic_flags |= (uint8_t)(1u << 4); /* temen_ir::pic_flag::USES_DATA_SELF */
        } else if (in->kind == K_REF_FUNC) {
          pic_flags |= (uint8_t)(1u << 0); /* temen_ir::pic_flag::USES_REF_FUNC */
        } else if (in->kind == K_SUSPEND) {
          pic_flags |= (uint8_t)(1u << 2); /* temen_ir::pic_flag::USES_FIBERS */
        }
      }
    }
  }

  /* v20 (temen#3472): intern all import and export names into the module symbol table. */
  SymTab stab; memset(&stab, 0, sizeof stab);
  for (int i = 0; i < tab.nimports; i++) sym_intern(&stab, tab.imports[i].name);
  for (int i = 0; i < m->nexports; i++) sym_intern(&stab, m->exports[i].name);

  Out o = {0};
  /* Unified TEMEN container header (WIRE.md), 16 bytes little-endian:
   *   [0..8)  MAGIC   = "TEMEN\0\0\0"
   *   [8..10) kind    : u16   — 0 = KIND_MODULE (runnable), 1 = KIND_OBJECT (pre-link unit)
   *   [10..12) version: u16   = 22 (v21 temen#3501: func_sig_pool + omitted blocks[0].params +
   *                              dropped CALL_SYM sig; v22 temen#3502: function-flat delta SSA).
   *   [12..16) flags  : u32   = 0 (reserved; a set bit fails closed on decode) */
  static const uint8_t magic[8] = {'T', 'E', 'M', 'E', 'N', 0, 0, 0};
  out_raw(&o, magic, 8);
  out_u8(&o, has_data_self ? 0x01 : 0x00); out_u8(&o, 0x00); /* kind:u16 LE (0=module, 1=object) */
  out_u8(&o, 22); out_u8(&o, 0x00);                          /* version:u16 LE = 22 */
  out_u8(&o, 0x00); out_u8(&o, 0x00); out_u8(&o, 0x00); out_u8(&o, 0x00); /* flags:u32 LE = 0 */
  /* Memory descriptor: presence flag, then size_log2, then reserved 0 byte (shadow-arena retired
   * in temen#3319). */
  if (m->has_memory) { out_u8(&o, 1); out_u8(&o, m->mem_log2); out_u8(&o, 0); }
  else out_u8(&o, 0);
  /* v20 SymTable: nsyms, total_bytes, lens[0..nsyms], contiguous symbol bytes. */
  out_uleb(&o, (uint64_t)stab.n);
  out_uleb(&o, (uint64_t)stab.total_bytes);
  for (int i = 0; i < stab.n; i++) out_uleb(&o, (uint64_t)stab.lens[i]);
  for (int i = 0; i < stab.n; i++) out_raw(&o, stab.names[i], stab.lens[i]);
  /* Data segments: count, then each `readonly` flag (irb data is always `ro`), offset,
   * length-prefixed bytes. */
  out_uleb(&o, (uint64_t)m->ndata);
  for (int i = 0; i < m->ndata; i++) {
    out_u8(&o, 1);
    out_uleb(&o, m->data[i].off);
    out_uleb(&o, m->data[i].len);
    out_raw(&o, m->data[i].bytes, m->data[i].len);
  }
  /* Data-image funcref slots (v13), in both dialects: none — irb never bakes a function index into
   * the data image. */
  out_uleb(&o, 0);
  /* Object-only `data.ptr` relocation section (v9), written only in the object dialect: none. */
  if (has_data_self) out_uleb(&o, 0);
  /* Object-only `data.funcref` relocation section (v9), written next to `data.ptr`. */
  if (has_data_self) out_uleb(&o, 0);
  /* Object-only thread-local template section (v12), after `data.funcref`: none. */
  if (has_data_self) out_uleb(&o, 0);
  /* Import section (v20): SymId, shape tag (0=func) + type index, mode byte (0=required). */
  out_uleb(&o, (uint64_t)tab.nimports);
  for (int i = 0; i < tab.nimports; i++) {
    out_uleb(&o, sym_intern(&stab, tab.imports[i].name));
    out_u8(&o, 0);
    out_uleb(&o, tab.imports[i].type_idx);
    out_u8(&o, 0);
  }
  /* Export section (v20): SymId and function index (a program's `__jacl_entry`). */
  out_uleb(&o, (uint64_t)m->nexports);
  for (int i = 0; i < m->nexports; i++) {
    out_uleb(&o, sym_intern(&stab, m->exports[i].name));
    out_uleb(&o, (uint64_t)m->exports[i].func);
  }
  /* Object-only data-export section (v9), written only in the object dialect: none. */
  if (has_data_self) out_uleb(&o, 0);
  /* Type section: each entry tagged (0=func), then param + result type lists. */
  out_uleb(&o, (uint64_t)tab.ntypes);
  for (int i = 0; i < tab.ntypes; i++) {
    out_u8(&o, 0);
    out_types_bin(&o, tab.types[i].params, tab.types[i].np);
    out_types_bin(&o, tab.types[i].results, tab.types[i].nr);
  }
  /* Impl-export section: none. */
  out_uleb(&o, 0);
  /* v20 (temen#3472): object-only `HeaderPicFacts` right before function bodies. `irb` emits no
   * `data.sym`, `ref.sym`, or `data.top`, and `intern_import` discovers `call.sym` indices
   * sequentially 0..tab.nimports in first-encounter order. */
  if (has_data_self) {
    out_u8(&o, pic_flags);
    out_u8(&o, 0); /* uses_data_top = false */
    out_uleb(&o, 0); /* data_syms = [] */
    out_uleb(&o, 0); /* ref_syms = [] */
    out_uleb(&o, (uint64_t)tab.nimports);
    for (int i = 0; i < tab.nimports; i++) out_uleb(&o, (uint64_t)i);
  }
  /* v21 (temen#3493): module-level interned function signature pool + per-function signature index
   * table right before function bodies. */
  ImportTable fsig; memset(&fsig, 0, sizeof fsig);
  uint32_t *func_sigs = m->nfuncs ? xmalloc((size_t)m->nfuncs * sizeof(uint32_t)) : NULL;
  for (int i = 0; i < m->nfuncs; i++) {
    const IrFunc *f = m->funcs[i];
    func_sigs[i] = intern_type(&fsig, f->params, f->nparams, f->results, f->nresults);
  }
  out_uleb(&o, (uint64_t)fsig.ntypes);
  for (int i = 0; i < fsig.ntypes; i++) {
    out_types_bin(&o, fsig.types[i].params, fsig.types[i].np);
    out_types_bin(&o, fsig.types[i].results, fsig.types[i].nr);
  }
  /* Functions. v17 (temen#2596): each body after its length in bytes, preceded in v21 by the
   * per-function signature index array. */
  out_uleb(&o, (uint64_t)m->nfuncs);
  for (int i = 0; i < m->nfuncs; i++) out_uleb(&o, func_sigs[i]);
  for (int i = 0; i < m->nfuncs; i++) {
    size_t at = o.len;
    out_raw(&o, "\x80\x80\x80\x00", 4);
    enc_func(&o, m->funcs[i], &tab);
    uint64_t n = (uint64_t)(o.len - at - 4);
    if (n >= (1u << 28)) { fprintf(stderr, "irbuilder: a function of 256 MiB or more\n"); abort(); }
    for (int k = 0; k < 4; k++) o.buf[at + k] = (char)(((n >> (7 * k)) & 0x7f) | (k < 3 ? 0x80 : 0));
  }
  /* No debug section: decode treats "no bytes after funcs" as no debug info. */

  free(func_sigs);
  for (int i = 0; i < fsig.ntypes; i++) { free(fsig.types[i].params); free(fsig.types[i].results); }
  free(fsig.types);
  for (int i = 0; i < tab.ntypes; i++) { free(tab.types[i].params); free(tab.types[i].results); }
  free(tab.types);
  free(tab.imports);
  free(stab.names);
  free(stab.lens);

  if (!o.buf) { o.buf = xmalloc(1); }
  *out_len = o.len;
  return (uint8_t *)o.buf;
}

/* ---- GC shadow-root instrumentation (jacl_impl#304) ----
 *
 * Replaces retired temen `gc.roots` with an explicit in-window linked `JaclRootFrame` chain on
 * each function's data stack (`v0 = sp`). Because `irbuilder` IR is strictly block-local SSA,
 * liveness across calls/suspends is a single linear scan per block: any i64 value `v >= 1`
 * defined before a call/suspend `i` and used after `i` (within the same block or its terminator)
 * is spilled into `[sp + 16 + slot*8]` right before `i`, and `[sp + 8]` (`frame->count`) is
 * updated to the live count. Leaf functions (max_live == 0) are untouched. */

static int irb_is_safepoint_inst(const Inst *in) {
  return in->kind == K_CALL || in->kind == K_CALL_IMPORT ||
         in->kind == K_CALL_INDIRECT || in->kind == K_SUSPEND;
}

static IrType irb_inst_res_type(const IrModule *m, const Inst *in, int r) {
  switch (in->kind) {
    case K_CONST_I32: case K_INTCMP: case K_FLOATCMP: case K_REF_FUNC: return IRB_I32;
    case K_CONST_I64: case K_DATA_SELF: case K_SUSPEND: return IRB_I64;
    case K_CONST_F32: return IRB_F32;
    case K_CONST_F64: return IRB_F64;
    case K_INTBIN: case K_FLOATBIN: case K_FLOATUN: return in->ty;
    case K_CAST:
      switch (in->op) {
        case IRB_DEMOTE: case IRB_REINTERP_I32_F32: return IRB_F32;
        case IRB_PROMOTE: case IRB_REINTERP_I64_F64: return IRB_F64;
        case IRB_REINTERP_F32_I32: return IRB_I32;
        case IRB_REINTERP_F64_I64: return IRB_I64;
        default: return IRB_I64;
      }
    case K_FTOI:
      return (in->op == IRB_FTOI_F32_I64S || in->op == IRB_FTOI_F32_I64U ||
              in->op == IRB_FTOI_F64_I64S || in->op == IRB_FTOI_F64_I64U) ? IRB_I64 : IRB_I32;
    case K_ITOF:
      return (in->op >= IRB_ITOF_I32_F64S) ? IRB_F64 : IRB_F32;
    case K_LOAD:
      if (in->op == IRB_LOAD_F32) return IRB_F32;
      if (in->op == IRB_LOAD_F64) return IRB_F64;
      if (in->op == IRB_LOAD_I64 || in->op >= IRB_LOAD_I64_8S) return IRB_I64;
      return IRB_I32;
    case K_CONVERT: return in->op == IRB_WRAP_I64 ? IRB_I32 : IRB_I64;
    case K_CALL: return m->funcs[in->callee]->results[r];
    case K_CALL_IMPORT: case K_CALL_INDIRECT: return in->sig_results[r];
    default: return IRB_I32;
  }
}

static void irb_mark_use(IrVal v, int at, int *last_use, uint32_t nvals) {
  if (v < nvals && at > last_use[v]) last_use[v] = at;
}

static void irb_scan_block_liveness(const IrModule *m, const Block *blk,
                                    IrType *vtype, int *def_at, int *last_use) {
  uint32_t nvals = blk->next_val;
  for (uint32_t v = 0; v < nvals; v++) { vtype[v] = IRB_I32; def_at[v] = -2; last_use[v] = -2; }
  for (int p = 0; p < blk->nparams; p++) { vtype[p] = blk->params[p]; def_at[p] = -1; }
  uint32_t next = (uint32_t)blk->nparams;
  for (int i = 0; i < blk->ninsts; i++) {
    const Inst *in = &blk->insts[i];
    switch (in->kind) {
      case K_INTBIN: case K_INTCMP: case K_FLOATBIN: case K_FLOATCMP:
        irb_mark_use(in->a, i, last_use, nvals);
        irb_mark_use(in->x, i, last_use, nvals);
        break;
      case K_LOAD:
        irb_mark_use(in->addr, i, last_use, nvals);
        break;
      case K_STORE:
        irb_mark_use(in->addr, i, last_use, nvals);
        irb_mark_use(in->value, i, last_use, nvals);
        break;
      case K_MEM_COPY:
        irb_mark_use(in->addr, i, last_use, nvals);
        irb_mark_use(in->a, i, last_use, nvals);
        irb_mark_use(in->x, i, last_use, nvals);
        break;
      case K_MEM_FILL:
        irb_mark_use(in->addr, i, last_use, nvals);
        irb_mark_use(in->value, i, last_use, nvals);
        irb_mark_use(in->x, i, last_use, nvals);
        break;
      case K_CALL:
        for (int k = 0; k < in->nargs; k++) irb_mark_use(in->args[k], i, last_use, nvals);
        break;
      case K_CALL_IMPORT:
        irb_mark_use(in->handle, i, last_use, nvals);
        for (int k = 0; k < in->nargs; k++) irb_mark_use(in->args[k], i, last_use, nvals);
        break;
      case K_CALL_INDIRECT:
        irb_mark_use(in->addr, i, last_use, nvals);
        for (int k = 0; k < in->nargs; k++) irb_mark_use(in->args[k], i, last_use, nvals);
        break;
      case K_CONVERT: case K_SUSPEND: case K_FLOATUN: case K_CAST: case K_FTOI: case K_ITOF:
        irb_mark_use(in->a, i, last_use, nvals);
        break;
      default: break;
    }
    for (int r = 0; r < in->nresults; r++) {
      vtype[next] = irb_inst_res_type(m, in, r);
      def_at[next] = i;
      next++;
    }
  }
  const Term *t = &blk->term;
  int tat = blk->ninsts;
  switch (t->kind) {
    case T_BR:
      for (int k = 0; k < t->nargs; k++) irb_mark_use(t->args[k], tat, last_use, nvals);
      break;
    case T_BRIF:
      irb_mark_use(t->cond, tat, last_use, nvals);
      for (int k = 0; k < t->nthen; k++) irb_mark_use(t->then_args[k], tat, last_use, nvals);
      for (int k = 0; k < t->nelse; k++) irb_mark_use(t->else_args[k], tat, last_use, nvals);
      break;
    case T_RETURN:
      for (int k = 0; k < t->nret; k++) irb_mark_use(t->ret_vals[k], tat, last_use, nvals);
      break;
    case T_RETURN_CALL:
      for (int k = 0; k < t->nargs; k++) irb_mark_use(t->args[k], tat, last_use, nvals);
      break;
    default: break;
  }
}

static void irb_emit_root_call(Block *dst, const char *fn, IrVal callee_sp, IrVal frame_ptr) {
  Inst *ih = push_inst(dst);
  ih->kind = K_CONST_I32; ih->nresults = 1; ih->c32 = 0;
  IrVal vh = take_val(dst);
  IrType sig[2] = {IRB_I64, IRB_I64};
  IrVal args[2] = {callee_sp, frame_ptr};
  Inst *ic = push_inst(dst);
  ic->kind = K_CALL_IMPORT; ic->nresults = 0;
  ic->name = xmalloc(strlen(fn) + 1); strcpy(ic->name, fn);
  ic->sig_params = dup_types(sig, 2); ic->sig_np = 2;
  ic->sig_results = dup_types(NULL, 0); ic->sig_nr = 0;
  ic->handle = vh;
  ic->args = dup_vals(args, 2); ic->nargs = 2;
}

static void irb_remap_inst(Inst *in, const IrVal *map) {
  switch (in->kind) {
    case K_INTBIN: case K_INTCMP: case K_FLOATBIN: case K_FLOATCMP:
      in->a = map[in->a]; in->x = map[in->x]; break;
    case K_LOAD: in->addr = map[in->addr]; break;
    case K_STORE: in->addr = map[in->addr]; in->value = map[in->value]; break;
    case K_MEM_COPY:
      in->addr = map[in->addr]; in->a = map[in->a]; in->x = map[in->x]; break;
    case K_MEM_FILL:
      in->addr = map[in->addr]; in->value = map[in->value]; in->x = map[in->x]; break;
    case K_CALL:
      for (int k = 0; k < in->nargs; k++) in->args[k] = map[in->args[k]];
      break;
    case K_CALL_IMPORT:
      in->handle = map[in->handle];
      for (int k = 0; k < in->nargs; k++) in->args[k] = map[in->args[k]];
      break;
    case K_CALL_INDIRECT:
      in->addr = map[in->addr];
      for (int k = 0; k < in->nargs; k++) in->args[k] = map[in->args[k]];
      break;
    case K_CONVERT: case K_SUSPEND: case K_FLOATUN: case K_CAST: case K_FTOI: case K_ITOF:
      in->a = map[in->a]; break;
    default: break;
  }
}

static void irb_instrument_func(IrModule *m, IrFunc *f) {
  if (f->nblocks == 0 || f->nparams == 0 || f->params[0] != IRB_I64) return;
  /* Guard: block 0 must be a pure entry (no branch back to block 0) and every block must carry
   * the data stack pointer as param 0. */
  for (int bi = 0; bi < f->nblocks; bi++) {
    if (f->blocks[bi].nparams == 0 || f->blocks[bi].params[0] != IRB_I64) return;
    const Term *t = &f->blocks[bi].term;
    if (t->kind == T_BR && t->target == 0) return;
    if (t->kind == T_BRIF && (t->then_blk == 0 || t->else_blk == 0)) return;
  }
  /* Pass 1: find maximum live i64 count across any call/suspend in any block. */
  int max_live = 0;
  for (int bi = 0; bi < f->nblocks; bi++) {
    const Block *blk = &f->blocks[bi];
    uint32_t nv = blk->next_val;
    if (nv <= 1) continue;
    IrType *vt = xmalloc(nv * sizeof(*vt));
    int *def = xmalloc(nv * sizeof(*def));
    int *use = xmalloc(nv * sizeof(*use));
    irb_scan_block_liveness(m, blk, vt, def, use);
    for (int i = 0; i < blk->ninsts; i++) {
      if (!irb_is_safepoint_inst(&blk->insts[i])) continue;
      int live = 0;
      for (uint32_t v = 1; v < nv; v++)
        if (vt[v] == IRB_I64 && def[v] < i && use[v] > i) live++;
      if (live > max_live) max_live = live;
    }
    free(vt); free(def); free(use);
  }
  if (max_live == 0) return;

  uint64_t frame_bytes = (uint64_t)((16 + max_live * 8 + 15) & ~15);
  /* Pass 2: temen-llvm grows the data stack UPWARD (`[sp, sp + frame_bytes)` is this function's
   * shadow-root frame, and callees receive `callee_sp = sp + frame_bytes` so their frames sit
   * strictly above ours). Block 0 links `frame_ptr = v0` and threads `callee_sp = v0 + frame_bytes`
   * into `v0` of all successor blocks; non-entry blocks recover `frame_ptr = v0 - frame_bytes`
   * when they spill or unlink. */
  for (int bi = 0; bi < f->nblocks; bi++) {
    Block *old = &f->blocks[bi];
    uint32_t nv = old->next_val;
    IrType *vt = xmalloc((nv ? nv : 1) * sizeof(*vt));
    int *def = xmalloc((nv ? nv : 1) * sizeof(*def));
    int *use = xmalloc((nv ? nv : 1) * sizeof(*use));
    irb_scan_block_liveness(m, old, vt, def, use);

    IrVal *map = xmalloc((nv ? nv : 1) * sizeof(*map));
    for (uint32_t v = 0; v < nv; v++) map[v] = v;

    Block nb;
    memset(&nb, 0, sizeof(nb));
    nb.params = old->params;
    nb.nparams = old->nparams;
    nb.next_val = (uint32_t)old->nparams;
    nb.term = old->term;

    int needs_frame = (bi == 0) || old->term.kind == T_RETURN || old->term.kind == T_RETURN_CALL;
    if (!needs_frame) {
      for (int i = 0; i < old->ninsts; i++) {
        if (irb_is_safepoint_inst(&old->insts[i])) { needs_frame = 1; break; }
      }
    }

    IrVal frame_ptr = 0;
    IrVal callee_sp = 0;
    if (bi == 0) {
      frame_ptr = 0;
      Inst *isz = push_inst(&nb);
      isz->kind = K_CONST_I64; isz->nresults = 1; isz->c64 = (int64_t)frame_bytes;
      IrVal vsz = take_val(&nb);
      Inst *iadd = push_inst(&nb);
      iadd->kind = K_INTBIN; iadd->nresults = 1; iadd->ty = IRB_I64;
      iadd->op = (int)IRB_ADD; iadd->a = 0; iadd->x = vsz;
      callee_sp = take_val(&nb);
      map[0] = callee_sp;
      irb_emit_root_call(&nb, "jacl_root_enter", callee_sp, frame_ptr);
    } else if (needs_frame) {
      callee_sp = 0;
      Inst *isz = push_inst(&nb);
      isz->kind = K_CONST_I64; isz->nresults = 1; isz->c64 = (int64_t)frame_bytes;
      IrVal vsz = take_val(&nb);
      Inst *isub = push_inst(&nb);
      isub->kind = K_INTBIN; isub->nresults = 1; isub->ty = IRB_I64;
      isub->op = (int)IRB_SUB; isub->a = 0; isub->x = vsz;
      frame_ptr = take_val(&nb);
    }

    uint32_t orig_next = (uint32_t)old->nparams;
    for (int i = 0; i < old->ninsts; i++) {
      Inst in = old->insts[i];
      if (irb_is_safepoint_inst(&in)) {
        int slot = 0;
        for (uint32_t v = 1; v < nv; v++) {
          if (vt[v] == IRB_I64 && def[v] < i && use[v] > i) {
            Inst *st = push_inst(&nb);
            st->kind = K_STORE; st->nresults = 0; st->op = (int)IRB_STORE_I64;
            st->addr = frame_ptr; st->value = map[v];
            st->offset = (uint64_t)(16 + slot * 8); st->align = 3;
            slot++;
          }
        }
        Inst *icnt = push_inst(&nb);
        icnt->kind = K_CONST_I64; icnt->nresults = 1; icnt->c64 = (int64_t)slot;
        IrVal vcnt = take_val(&nb);
        Inst *scnt = push_inst(&nb);
        scnt->kind = K_STORE; scnt->nresults = 0; scnt->op = (int)IRB_STORE_I64;
        scnt->addr = frame_ptr; scnt->value = vcnt; scnt->offset = 8; scnt->align = 3;
      }
      irb_remap_inst(&in, map);
      *push_inst(&nb) = in;
      for (int r = 0; r < in.nresults; r++) {
        map[orig_next++] = take_val(&nb);
      }
    }

    Term *t = &nb.term;
    switch (t->kind) {
      case T_BR:
        for (int k = 0; k < t->nargs; k++) t->args[k] = map[t->args[k]];
        break;
      case T_BRIF:
        t->cond = map[t->cond];
        for (int k = 0; k < t->nthen; k++) t->then_args[k] = map[t->then_args[k]];
        for (int k = 0; k < t->nelse; k++) t->else_args[k] = map[t->else_args[k]];
        break;
      case T_RETURN:
        irb_emit_root_call(&nb, "jacl_root_leave", callee_sp, frame_ptr);
        for (int k = 0; k < t->nret; k++) t->ret_vals[k] = map[t->ret_vals[k]];
        break;
      case T_RETURN_CALL: {
        irb_emit_root_call(&nb, "jacl_root_leave", callee_sp, frame_ptr);
        for (int k = 0; k < t->nargs; k++) t->args[k] = map[t->args[k]];
        if (t->nargs > 0 && t->args[0] == callee_sp) t->args[0] = frame_ptr;
        break;
      }
      default: break;
    }

    free(old->insts);
    *old = nb;
    free(vt); free(def); free(use); free(map);
  }
}

void irb_instrument_roots(IrModule *m) {
  for (int i = 0; i < m->nfuncs; i++) irb_instrument_func(m, m->funcs[i]);
}

/* ---- teardown ---- */

static void free_inst(Inst *in) {
  free(in->name);
  free(in->sig_params);
  free(in->sig_results);
  free(in->args);
}
static void free_block(Block *blk) {
  for (int i = 0; i < blk->ninsts; i++) free_inst(&blk->insts[i]);
  free(blk->insts);
  free(blk->params);
  free(blk->term.args);
  free(blk->term.then_args);
  free(blk->term.else_args);
  free(blk->term.ret_vals);
}
int irb_module_is_leaf(const IrModule *m) {
  for (int k = 0; k < m->nfuncs; k++) {
    const IrFunc *f = m->funcs[k];
    for (int b = 0; b < f->nblocks; b++)
      for (int i = 0; i < f->blocks[b].ninsts; i++)
        if (f->blocks[b].insts[i].kind == K_REF_FUNC) return 0;
  }
  return 1;
}
int irb_module_nfuncs(const IrModule *m) { return m->nfuncs; }
IrFunc *irb_module_func(const IrModule *m, int i) { return m->funcs[i]; }
void irb_module_free(IrModule *m) {
  if (!m) return;
  for (int i = 0; i < m->nfuncs; i++) {
    IrFunc *f = m->funcs[i];
    for (int b = 0; b < f->nblocks; b++) free_block(&f->blocks[b]);
    free(f->blocks);
    free(f->params);
    free(f->results);
    free(f);
  }
  for (int i = 0; i < m->ndata; i++) free(m->data[i].bytes);
  free(m->data);
  for (int i = 0; i < m->nexports; i++) free(m->exports[i].name);
  free(m->exports);
  free(m->funcs);
  free(m);
}
