/* repl_guest.c — the JACL shell's REPL (jacl_impl#204), linked into the shell's image with the
 * frontend and codegen (runtime/harness/src/repl.rs). `[repl-eval SRC]` (runtime/interpcap.c)
 * compiles SRC as one line against what earlier lines defined, has the §22 Jit capability compile
 * the unit into this domain and install it, and calls it on the calling fiber, so a line may await,
 * spawn and park as the shell's own code does. Its value is a live JaclVal: nothing is marshalled.
 *
 * The environment is the runtime's global map (temen_codegen_repl), and what the frontend must know
 * of earlier lines: the names they bound, their structs and their macros, whose AST lives in one
 * arena for the session. */
#include "../../../src/jacl.h"   /* the frontend: lexer, parser, typer, AstNode, arena_t */
#include "../../codegen.h"
#include "../../irbuilder.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* §22 Jit capability (temen-llvm binds these to the capability's ops). */
extern long __vm_jit_compile_linked(void *ir, long ir_len, void *symtab, long symtab_len);
extern long __vm_jit_install(long code);
extern long __vm_jit_release(long code);
extern long __vm_jit_uninstall(long slot);
extern long __vm_jit_compact(void);
extern long __vm_fiber_new(long (*f)(long), void *stack);
extern long __vm_fiber_resume(long k, long arg, int *done);
extern long __vm_fiber_suspend(long v);
extern int __vm_atomic_cas32(int *p, int expected, int desired);
extern void __vm_atomic_store32(int *p, int v);
extern int __vm_atomic_add32(void *p, int v);
extern int __vm_atomic_load32(void *p);

/* jaclrt (runtime/), which the frontend's jacl.h does not declare. */
extern uint32_t jacl_str_len(JaclVal s);
extern void jacl_str_bytes(JaclVal s, char *out, uint32_t cap);
extern JaclVal jacl_str_new(const char *s, uint32_t len);
extern JaclVal jacl_error_new(JaclVal v);
extern long jacl_gc_collect_noting(uint8_t *seen, uint32_t n);
extern JaclVal jacl_proc_sig_forget(JaclVal fnref);
extern JaclVal jacl_ctx_get(void);
extern JaclVal jacl_map_keys_v(JaclVal m);
extern JaclVal jacl_len(JaclVal v);
extern JaclVal jacl_vec_get_at(JaclVal v, JaclVal idx);

/* The frontend's macro expander over the session's table (codegen/tests/emit_jacl.c). */
extern const char *expand_macros_repl(AstNode **nodes, uint32_t count, arena_t *arena);

/* Macro staging on this runtime (#214): the bridge (macro_staging/stage_bridge_guest.c) and the
 * glue (stage_glue_guest.c, in repl_rt.c). */
extern void jacl_install_temen_stage_hook_live(const unsigned char *symtab, size_t len);
extern void synrt_set_window_log2(unsigned char n);

/* Every runtime function a unit may import, by name (the generated repl_symtab.c). */
extern size_t jacl_repl_symtab(unsigned char *out, size_t cap);

static JaclVal repl_error(const char *msg) {
  return jacl_error_new(jacl_str_new(msg, (uint32_t)strlen(msg)));
}

typedef struct {
  const char *name;
  uint32_t name_len;
  const char *kind;   /* "proc", "var", "struct", "field", "macro", "ctx", "schema" */
  const char *detail; /* type/signature summary */
  int16_t min_arity;  /* >= 0 for procs; -1 otherwise */
  int16_t max_arity;  /* >= 0 for fixed-arity procs; -1 for variadic/unknown */
} ReplEnvItem;

static arena_t repl_arena;   /* the names lines define, for the session (each line's own arena is freed) */
/* #260: growable tables (no silent drop past fixed limits) with open-addressing FNV-1a hash
 * indexes so defining thousands of globals and structs stays O(1) per line. */
static const char **repl_globals;
static uint32_t *repl_global_lens;
static uint32_t repl_nglobals, repl_cap_globals;
static uint32_t *repl_global_ht;     /* 1-based index into repl_globals; 0 = empty */
static uint32_t repl_global_ht_cap;  /* power of two */

static AstNode **repl_structs;
static uint32_t repl_nstructs, repl_cap_structs;

/* Persisted `ctx` and `extern` declarations across REPL lines (#335, #291). */
static AstNode **repl_ctx_decls;
static uint32_t repl_nctx_decls, repl_cap_ctx_decls;
static AstNode **repl_externs;
static uint32_t repl_nexterns, repl_cap_externs;

/* Runtime-registered application functions exposed to `repl-eval` lines (#291). */
typedef struct {
  const char *name;
  uint32_t name_len;
  uint64_t slot;
} ReplExtraSym;
static ReplExtraSym *repl_extra_syms;
static uint32_t repl_nextra_syms, repl_cap_extra_syms;
static int repl_symtab_dirty;

static ReplEnvItem *repl_env_items;
static uint32_t repl_nenv, repl_cap_env;
static uint32_t *repl_env_ht;        /* 1-based index into repl_env_items; 0 = empty */
static uint32_t repl_env_ht_cap;     /* power of two */

static unsigned char *repl_symtab;
static size_t repl_symtab_len;
static uint8_t repl_log2;

/* Register an application function so `repl-eval` lines may call it via `extern` (#291).
 * `fn` is passed as a function pointer, which temen-llvm lowers to its table slot (`ref.func`). */
__attribute__((noinline))
void jacl_repl_register(const char *name, void (*fn)(void)) {
  if (!name || !name[0] || !fn) return;
  uint32_t len = (uint32_t)strlen(name);
  uint64_t slot = (uint64_t)(uintptr_t)fn;
  for (uint32_t i = 0; i < repl_nextra_syms; i++) {
    if (repl_extra_syms[i].name_len == len && memcmp(repl_extra_syms[i].name, name, len) == 0) {
      repl_extra_syms[i].slot = slot;
      repl_symtab_dirty = 1;
      return;
    }
  }
  if (repl_nextra_syms == repl_cap_extra_syms) {
    uint32_t ncap = repl_cap_extra_syms ? repl_cap_extra_syms * 2 : 16;
    ReplExtraSym *ne = (ReplExtraSym *)realloc(repl_extra_syms, (size_t)ncap * sizeof *ne);
    if (!ne) return;
    repl_extra_syms = ne;
    repl_cap_extra_syms = ncap;
  }
  char *copy = (char *)arena_alloc(&repl_arena, (size_t)len + 1);
  if (!copy) return;
  memcpy(copy, name, len);
  copy[len] = 0;
  repl_extra_syms[repl_nextra_syms++] = (ReplExtraSym){copy, len, slot};
  repl_symtab_dirty = 1;
}

/* Recompact dead JIT units once this many units have been uninstalled since the last compaction
 * (#260). Keeps JIT code bounded across long-lived sessions (100,000+ lines). */
#define REPL_COMPACT_WATERMARK 64u
static uint32_t repl_uninstalled_since_compact;

static uint32_t repl_fnv1a(const char *s, uint32_t n) {
  uint32_t h = 2166136261u;
  for (uint32_t i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
  return h;
}

/* #215/#260: a unit that names its own functions (not a leaf), and its slots: one for each
 * function, which the unit fills as it compiles (temen §22 unit-own funcrefs) and its entry hands
 * over as it starts (temen_codegen_repl's `reg`), and the one its install takes. They go back to
 * the table once nothing can reach the unit's code: its line has returned, and no closure or
 * generator a collection keeps holds one of its slots. A frame of its code then is not live
 * either: each lies above its line's entry or above one that holds a closure of the unit
 * (codegen.c, emit_keep_self). Records are made and freed only while a line compiles, so one at a
 * time. */
typedef struct {
  long install;      /* its install's slot; 0 for a free record */
  long *slots;       /* its functions' */
  uint32_t nslots, cap;
  int running;       /* 1 until its line returns */
  int partial;       /* a slot went unrecorded: kept for the session */
  int candidate;     /* repl_reclaim: its line had returned before the collection */
} ReplUnit;
static ReplUnit *repl_units;
static uint32_t repl_units_cap;

static long repl_unit_new(long install) {
  for (uint32_t i = 0; i < repl_units_cap; i++)
    if (!repl_units[i].install) {
      ReplUnit *u = &repl_units[i];
      u->install = install;
      u->nslots = 0;
      u->running = 1;
      u->partial = 0;
      return (long)(i + 1);
    }
  uint32_t ncap = repl_units_cap ? repl_units_cap * 2 : 64;
  ReplUnit *nu = (ReplUnit *)realloc(repl_units, (size_t)ncap * sizeof *nu);
  if (!nu) return 0;
  memset(nu + repl_units_cap, 0, (size_t)(ncap - repl_units_cap) * sizeof *nu);
  repl_units = nu;
  uint32_t idx = repl_units_cap;
  repl_units_cap = ncap;
  ReplUnit *u = &repl_units[idx];
  u->install = install;
  u->nslots = 0;
  u->running = 1;
  u->partial = 0;
  return (long)(idx + 1);
}

/* `reg`'s call, from the unit's entry as its line starts: one of the unit's slots. */
JaclVal jacl_repl_unit_slot(long unit, long slot) {
  if (unit <= 0 || (uint32_t)unit > repl_units_cap) return 0;
  ReplUnit *u = &repl_units[unit - 1];
  if (u->nslots == u->cap) {
    uint32_t cap = u->cap ? 2 * u->cap : 8;
    long *s = (long *)realloc(u->slots, cap * sizeof *s);
    if (!s) { u->partial = 1; return 0; }
    u->slots = s;
    u->cap = cap;
  }
  u->slots[u->nslots++] = slot;
  return 0;
}

/* Frees the slots of every unit nothing can reach any more (ReplUnit). Its candidates are the units
 * whose lines had returned before the collection: a closure of one is then a closure the
 * collection keeps, since none of its frames can make one. Returns how many it freed. */
static int repl_reclaim(void) {
  uint32_t n = 0, any = 0;
  for (uint32_t i = 0; i < repl_units_cap; i++) {
    ReplUnit *u = &repl_units[i];
    u->candidate = u->install && !u->partial && !__vm_atomic_load32(&u->running);
    if (!u->candidate) continue;
    any = 1;
    for (uint32_t k = 0; k < u->nslots; k++)
      if ((uint64_t)u->slots[k] >= n) n = (uint32_t)u->slots[k] + 1;
  }
  if (!any) return 0;
  uint8_t *seen = (uint8_t *)calloc((size_t)n + 1, 1);
  if (!seen) return 0;
  (void)jacl_gc_collect_noting(seen, n);
  int freed = 0;
  for (uint32_t i = 0; i < repl_units_cap; i++) {
    ReplUnit *u = &repl_units[i];
    if (!u->candidate) continue;
    uint32_t k = 0;
    while (k < u->nslots && !seen[u->slots[k]]) k++;
    if (k < u->nslots) continue;
    for (k = 0; k < u->nslots; k++) {
      (void)__vm_jit_uninstall(u->slots[k]);
      (void)jacl_proc_sig_forget((JaclVal)u->slots[k]);   /* the slot's next function has its own */
    }
    (void)__vm_jit_uninstall(u->install);
    u->install = 0;
    freed++;
  }
  free(seen);
  if (freed > 0) repl_uninstalled_since_compact += (uint32_t)freed;
  return freed;
}

static char *repl_arena_strdup(const char *s, uint32_t n) {
  char *c = (char *)arena_alloc(&repl_arena, (size_t)n + 1);
  if (!c) return NULL;
  if (n) memcpy(c, s, n);
  c[n] = 0;
  return c;
}

static int repl_env_rehash(uint32_t new_cap) {
  uint32_t *ht = (uint32_t *)calloc(new_cap, sizeof *ht);
  if (!ht) return 0;
  uint32_t mask = new_cap - 1;
  for (uint32_t i = 0; i < repl_nenv; i++) {
    uint32_t idx = repl_fnv1a(repl_env_items[i].name, repl_env_items[i].name_len) & mask;
    while (ht[idx]) idx = (idx + 1) & mask;
    ht[idx] = i + 1;
  }
  free(repl_env_ht);
  repl_env_ht = ht;
  repl_env_ht_cap = new_cap;
  return 1;
}

static int repl_note_env_arity(const char *s, uint32_t n, const char *kind, const char *detail,
                               int16_t min_arity, int16_t max_arity) {
  if (!s || n == 0) return 1;
  if (repl_env_ht_cap > 0) {
    uint32_t mask = repl_env_ht_cap - 1;
    uint32_t idx = repl_fnv1a(s, n) & mask;
    for (;;) {
      uint32_t slot = repl_env_ht[idx];
      if (!slot) break;
      ReplEnvItem *e = &repl_env_items[slot - 1];
      if (e->name_len == n && memcmp(e->name, s, n) == 0 && strcmp(e->kind, kind) == 0) {
        e->detail = detail;
        e->min_arity = min_arity;
        e->max_arity = max_arity;
        return 1;
      }
      idx = (idx + 1) & mask;
    }
  }
  if (repl_nenv == repl_cap_env) {
    uint32_t ncap = repl_cap_env ? repl_cap_env * 2 : 128;
    ReplEnvItem *ni = (ReplEnvItem *)realloc(repl_env_items, (size_t)ncap * sizeof *ni);
    if (!ni) return 0;
    repl_env_items = ni;
    repl_cap_env = ncap;
  }
  if (repl_env_ht_cap == 0 || (repl_nenv + 1) * 2 > repl_env_ht_cap) {
    uint32_t hcap = repl_env_ht_cap ? repl_env_ht_cap * 2 : 256;
    if (!repl_env_rehash(hcap)) return 0;
  }
  char *copy = repl_arena_strdup(s, n);
  if (!copy) return 0;
  uint32_t pos = repl_nenv++;
  repl_env_items[pos] = (ReplEnvItem){copy, n, kind, detail, min_arity, max_arity};
  uint32_t mask = repl_env_ht_cap - 1;
  uint32_t idx = repl_fnv1a(copy, n) & mask;
  while (repl_env_ht[idx]) idx = (idx + 1) & mask;
  repl_env_ht[idx] = pos + 1;
  return 1;
}

static int repl_note_env(const char *s, uint32_t n, const char *kind, const char *detail) {
  return repl_note_env_arity(s, n, kind, detail, -1, -1);
}

static const ReplEnvItem *repl_env_find(const char *s, uint32_t n, const char *kind) {
  if (!repl_env_ht_cap) return NULL;
  uint32_t mask = repl_env_ht_cap - 1;
  uint32_t idx = repl_fnv1a(s, n) & mask;
  for (;;) {
    uint32_t slot = repl_env_ht[idx];
    if (!slot) return NULL;
    ReplEnvItem *e = &repl_env_items[slot - 1];
    if (e->name_len == n && memcmp(e->name, s, n) == 0 &&
        (!kind || strcmp(e->kind, kind) == 0))
      return e;
    idx = (idx + 1) & mask;
  }
}

static int repl_env_known(const char *s, uint32_t n) {
  return repl_env_find(s, n, NULL) != NULL;
}

static int repl_global_known(const char *s, uint32_t n) {
  if (!repl_global_ht_cap) return 0;
  uint32_t mask = repl_global_ht_cap - 1;
  uint32_t idx = repl_fnv1a(s, n) & mask;
  for (;;) {
    uint32_t slot = repl_global_ht[idx];
    if (!slot) return 0;
    uint32_t gi = slot - 1;
    if (repl_global_lens[gi] == n && memcmp(repl_globals[gi], s, n) == 0) return 1;
    idx = (idx + 1) & mask;
  }
}

static int repl_global_rehash(uint32_t new_cap) {
  uint32_t *ht = (uint32_t *)calloc(new_cap, sizeof *ht);
  if (!ht) return 0;
  uint32_t mask = new_cap - 1;
  for (uint32_t i = 0; i < repl_nglobals; i++) {
    uint32_t idx = repl_fnv1a(repl_globals[i], repl_global_lens[i]) & mask;
    while (ht[idx]) idx = (idx + 1) & mask;
    ht[idx] = i + 1;
  }
  free(repl_global_ht);
  repl_global_ht = ht;
  repl_global_ht_cap = new_cap;
  return 1;
}

static int repl_note_global(const char *s, uint32_t n) {
  if (repl_global_ht_cap > 0) {
    uint32_t mask = repl_global_ht_cap - 1;
    uint32_t idx = repl_fnv1a(s, n) & mask;
    for (;;) {
      uint32_t slot = repl_global_ht[idx];
      if (!slot) break;
      uint32_t gi = slot - 1;
      if (repl_global_lens[gi] == n && memcmp(repl_globals[gi], s, n) == 0) return 1;
      idx = (idx + 1) & mask;
    }
  }
  if (repl_nglobals == repl_cap_globals) {
    uint32_t ncap = repl_cap_globals ? repl_cap_globals * 2 : 128;
    const char **ng = (const char **)realloc(repl_globals, (size_t)ncap * sizeof *ng);
    uint32_t *nl = (uint32_t *)realloc(repl_global_lens, (size_t)ncap * sizeof *nl);
    if (!ng || !nl) {
      if (ng) repl_globals = ng;
      if (nl) repl_global_lens = nl;
      return 0;
    }
    repl_globals = ng;
    repl_global_lens = nl;
    repl_cap_globals = ncap;
  }
  if (repl_global_ht_cap == 0 || (repl_nglobals + 1) * 2 > repl_global_ht_cap) {
    uint32_t hcap = repl_global_ht_cap ? repl_global_ht_cap * 2 : 256;
    if (!repl_global_rehash(hcap)) return 0;
  }
  char *c = (char *)arena_alloc(&repl_arena, n ? n : 1);
  if (!c) return 0;
  if (n) memcpy(c, s, n);
  uint32_t pos = repl_nglobals++;
  repl_globals[pos] = c;
  repl_global_lens[pos] = n;
  uint32_t mask = repl_global_ht_cap - 1;
  uint32_t idx = repl_fnv1a(c, n) & mask;
  while (repl_global_ht[idx]) idx = (idx + 1) & mask;
  repl_global_ht[idx] = pos + 1;
  return 1;
}

static int repl_note_struct(AstNode *n) {
  const char *nn = (n->type == AST_DEFSCHEMA) ? n->data.defschema.name : n->data.defstruct.name;
  uint32_t nl = (n->type == AST_DEFSCHEMA) ? n->data.defschema.name_len : n->data.defstruct.name_len;
  for (uint32_t i = 0; i < repl_nstructs; i++) {
    AstNode *cur = repl_structs[i];
    const char *cn = (cur->type == AST_DEFSCHEMA) ? cur->data.defschema.name : cur->data.defstruct.name;
    uint32_t cl = (cur->type == AST_DEFSCHEMA) ? cur->data.defschema.name_len : cur->data.defstruct.name_len;
    if (cl == nl && memcmp(cn, nn, nl) == 0) {
      repl_structs[i] = n;
      return 1;
    }
  }
  if (repl_nstructs == repl_cap_structs) {
    uint32_t ncap = repl_cap_structs ? repl_cap_structs * 2 : 32;
    AstNode **ns = (AstNode **)realloc(repl_structs, (size_t)ncap * sizeof *ns);
    if (!ns) return 0;
    repl_structs = ns;
    repl_cap_structs = ncap;
  }
  repl_structs[repl_nstructs++] = n;
  return 1;
}

static int repl_note_ctx_decl(AstNode *n) {
  for (uint32_t i = 0; i < repl_nctx_decls; i++) {
    AstNode *cur = repl_ctx_decls[i];
    if (cur->data.ctx_decl.field_name_len == n->data.ctx_decl.field_name_len &&
        memcmp(cur->data.ctx_decl.field_name, n->data.ctx_decl.field_name,
               cur->data.ctx_decl.field_name_len) == 0) {
      repl_ctx_decls[i] = n;
      return 1;
    }
  }
  if (repl_nctx_decls == repl_cap_ctx_decls) {
    uint32_t ncap = repl_cap_ctx_decls ? repl_cap_ctx_decls * 2 : 16;
    AstNode **nc = (AstNode **)realloc(repl_ctx_decls, (size_t)ncap * sizeof *nc);
    if (!nc) return 0;
    repl_ctx_decls = nc;
    repl_cap_ctx_decls = ncap;
  }
  repl_ctx_decls[repl_nctx_decls++] = n;
  return 1;
}

static int repl_note_extern(AstNode *n) {
  if (n->data.command.arg_count < 1 || n->data.command.args[0]->type != AST_LIT_STRING) return 1;
  const char *nm = n->data.command.args[0]->data.lit_string.value;
  uint32_t nl = n->data.command.args[0]->data.lit_string.length;
  for (uint32_t i = 0; i < repl_nexterns; i++) {
    AstNode *cur = repl_externs[i];
    if (cur->data.command.args[0]->data.lit_string.length == nl &&
        memcmp(cur->data.command.args[0]->data.lit_string.value, nm, nl) == 0) {
      repl_externs[i] = n;
      return 1;
    }
  }
  if (repl_nexterns == repl_cap_externs) {
    uint32_t ncap = repl_cap_externs ? repl_cap_externs * 2 : 16;
    AstNode **ne = (AstNode **)realloc(repl_externs, (size_t)ncap * sizeof *ne);
    if (!ne) return 0;
    repl_externs = ne;
    repl_cap_externs = ncap;
  }
  repl_externs[repl_nexterns++] = n;
  return 1;
}

static int repl_is_param_type_word(const char *s, uint32_t n) {
  return (n == 3 && (memcmp(s, "i32", 3) == 0 || memcmp(s, "i64", 3) == 0 ||
                     memcmp(s, "u32", 3) == 0 || memcmp(s, "u64", 3) == 0 ||
                     memcmp(s, "f32", 3) == 0 || memcmp(s, "f64", 3) == 0 ||
                     memcmp(s, "str", 3) == 0 || memcmp(s, "dyn", 3) == 0 ||
                     memcmp(s, "mut", 3) == 0 || memcmp(s, "i16", 3) == 0 ||
                     memcmp(s, "u16", 3) == 0 || memcmp(s, "cap", 3) == 0)) ||
         (n == 2 && (memcmp(s, "i8", 2) == 0 || memcmp(s, "u8", 2) == 0)) ||
         (n == 4 && memcmp(s, "bool", 4) == 0) ||
         (n == 6 && memcmp(s, "string", 6) == 0);
}

/* Extracts parameter names and arity from a `proc` param-list node (`AST_COMMAND` or `AST_BLOCK`). */
static uint32_t repl_extract_proc_params(AstNode *pblk, const char **names, uint32_t *lens,
                                         uint32_t max_names, int16_t *min_out, int16_t *max_out) {
  if (min_out) *min_out = 0;
  if (max_out) *max_out = 0;
  if (!pblk) return 0;
  AstNode *parts[64];
  uint32_t nparts = 0;
  if (pblk->type == AST_COMMAND) {
    AstNode *h = pblk->data.command.head;
    if (h && !(h->type == AST_LIT_STRING && h->data.lit_string.length == 0 &&
               pblk->data.command.arg_count == 0)) {
      parts[nparts++] = h;
    }
    for (uint32_t k = 0; k < pblk->data.command.arg_count && nparts < 64; k++)
      parts[nparts++] = pblk->data.command.args[k];
  } else if (pblk->type == AST_BLOCK) {
    for (uint32_t bi = 0; bi < pblk->data.block.count && nparts < 64; bi++) {
      AstNode *item = pblk->data.block.commands[bi];
      if (!item) continue;
      if (item->type == AST_COMMAND) {
        if (item->data.command.head) parts[nparts++] = item->data.command.head;
        for (uint32_t k = 0; k < item->data.command.arg_count && nparts < 64; k++)
          parts[nparts++] = item->data.command.args[k];
      } else {
        parts[nparts++] = item;
      }
    }
  } else {
    return 0;
  }
  uint32_t pc = 0;
  int variadic = 0;
  for (uint32_t i = 0; i < nparts; i++) {
    AstNode *tok = parts[i];
    if (!tok) continue;
    if (tok->type == AST_SPREAD) {
      variadic = 1;
      AstNode *ex = tok->data.spread.expr;
      if (ex && ex->type == AST_LIT_STRING && names && lens && pc < max_names) {
        names[pc] = ex->data.lit_string.value;
        lens[pc] = ex->data.lit_string.length;
      }
      pc++;
      continue;
    }
    if (tok->type == AST_COMMAND && i + 1 < nparts && parts[i + 1]->type == AST_LIT_STRING) {
      i++;
      tok = parts[i];
    } else if (tok->type == AST_LIT_STRING && i + 1 < nparts &&
               parts[i + 1]->type == AST_LIT_STRING &&
               repl_is_param_type_word(tok->data.lit_string.value, tok->data.lit_string.length)) {
      i++;
      tok = parts[i];
    }
    if (tok->type == AST_LIT_STRING) {
      const char *s = tok->data.lit_string.value;
      uint32_t l = tok->data.lit_string.length;
      if (l >= 2 && s[0] == '.' && s[1] == '.') {
        variadic = 1;
        s += 2;
        l -= 2;
      }
      if (names && lens && pc < max_names) {
        names[pc] = s;
        lens[pc] = l;
      }
      pc++;
    }
  }
  int16_t fixed = (int16_t)(variadic && pc > 0 ? pc - 1 : pc);
  if (min_out) *min_out = fixed;
  if (max_out) *max_out = variadic ? (int16_t)-1 : fixed;
  return pc;
}

/* What a line defined, for the lines after it: each top-level `def`/`mut`/`proc` name, its
 * structs (and fields), its `ctx`/`extern` decls, and its macros (#232, #260, #291, #335).
 * Returns 1 on success, 0 on OOM. */
static int repl_note(AstNode **nodes, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    AstNode *n = nodes[i];
    if (n->type == AST_DEFSTRUCT) {
      if (!repl_note_struct(n)) return 0;
      if (!repl_note_env(n->data.defstruct.name, n->data.defstruct.name_len, "struct", "struct"))
        return 0;
      for (uint32_t f = 0; f < n->data.defstruct.field_count; f++) {
        char det[128];
        uint32_t pos = 0;
        uint32_t sn = n->data.defstruct.name_len;
        if (sn > 40) sn = 40;
        memcpy(det + pos, n->data.defstruct.name, sn); pos += sn;
        det[pos++] = '-'; det[pos++] = '>';
        uint32_t fn = n->data.defstruct.field_name_lens[f];
        if (fn > 40) fn = 40;
        memcpy(det + pos, n->data.defstruct.field_names[f], fn); pos += fn;
        if (n->data.defstruct.field_types && n->data.defstruct.field_types[f] &&
            n->data.defstruct.field_type_lens[f] > 0) {
          det[pos++] = ':'; det[pos++] = ' ';
          uint32_t tn = n->data.defstruct.field_type_lens[f];
          if (pos + tn >= sizeof det) tn = (uint32_t)(sizeof det - 1 - pos);
          memcpy(det + pos, n->data.defstruct.field_types[f], tn); pos += tn;
        }
        det[pos] = 0;
        char *dcopy = repl_arena_strdup(det, pos);
        if (!repl_note_env(n->data.defstruct.field_names[f], n->data.defstruct.field_name_lens[f],
                           "field", dcopy ? dcopy : "field"))
          return 0;
      }
      continue;
    }
    if (n->type == AST_DEFSCHEMA) {
      if (!repl_note_struct(n)) return 0;
      if (!repl_note_env(n->data.defschema.name, n->data.defschema.name_len, "schema", "schema"))
        return 0;
      if (n->data.defschema.kind == 0) {
        for (uint32_t f = 0; f < n->data.defschema.entry_count; f++) {
          if (!repl_note_env(n->data.defschema.entry_names[f], n->data.defschema.entry_name_lens[f],
                             "field", "field"))
            return 0;
        }
      }
      continue;
    }
    if (n->type == AST_CTX_DECL) {
      if (!repl_note_ctx_decl(n)) return 0;
      const char *det = "ctx";
      if (n->data.ctx_decl.type_name && n->data.ctx_decl.type_name_len > 0) {
        char *tc = repl_arena_strdup(n->data.ctx_decl.type_name, n->data.ctx_decl.type_name_len);
        if (tc) det = tc;
      }
      if (!repl_note_env(n->data.ctx_decl.field_name, n->data.ctx_decl.field_name_len, "ctx", det))
        return 0;
      continue;
    }
    if (n->type == AST_DEFMACRO) {
      if (!repl_note_env(n->data.defmacro.name, n->data.defmacro.name_len, "macro", "macro"))
        return 0;
      continue;
    }
    if (n->type != AST_COMMAND) continue;
    uint16_t hid = n->data.command.head_id;
    AstNode **a = n->data.command.args;
    uint32_t ac = n->data.command.arg_count;
    if (hid == HEAD_EXTERN && ac >= 1 && a[0]->type == AST_LIT_STRING) {
      if (!repl_note_extern(n)) return 0;
      int16_t mina = -1, maxa = -1;
      if (ac >= 2) repl_extract_proc_params(a[1], NULL, NULL, 0, &mina, &maxa);
      if (!repl_note_env_arity(a[0]->data.lit_string.value, a[0]->data.lit_string.length, "proc",
                               "extern", mina, maxa))
        return 0;
    } else if (hid == HEAD_PROC && ac >= 1 && a[0]->type == AST_LIT_STRING) {
      if (!repl_note_global(a[0]->data.lit_string.value, a[0]->data.lit_string.length)) return 0;
      int16_t mina = -1, maxa = -1;
      if (ac >= 3) repl_extract_proc_params(a[1], NULL, NULL, 0, &mina, &maxa);
      if (!repl_note_env_arity(a[0]->data.lit_string.value, a[0]->data.lit_string.length, "proc",
                               "proc", mina, maxa))
        return 0;
    } else if ((hid == HEAD_DEF || hid == HEAD_MUT) && ac >= 2) {
      /* a leading type annotation (`def i64 x V`) puts the name second */
      int typed = (ac >= 3 && a[0]->type == AST_LIT_STRING && a[1]->type == AST_LIT_STRING);
      AstNode *nm = typed ? a[1] : a[0];
      if (nm->type == AST_LIT_STRING) {
        if (!repl_note_global(nm->data.lit_string.value, nm->data.lit_string.length)) return 0;
        const char *det = (hid == HEAD_MUT) ? "mut" : "def";
        if (typed) {
          char *tc = repl_arena_strdup(a[0]->data.lit_string.value, a[0]->data.lit_string.length);
          if (tc) det = tc;
        }
        if (!repl_note_env(nm->data.lit_string.value, nm->data.lit_string.length, "var", det))
          return 0;
      }
    }
  }
  return 1;
}

/* Writes newline-separated `name\tkind\tdetail` lines for every REPL-defined symbol (#232). */
uint32_t jacl_repl_env_raw(char *buf, uint32_t cap) {
  uint32_t pos = 0;
  for (uint32_t i = 0; i < repl_nenv; i++) {
    ReplEnvItem *e = &repl_env_items[i];
    uint32_t kl = (uint32_t)strlen(e->kind);
    uint32_t dl = (uint32_t)strlen(e->detail);
    uint32_t need = e->name_len + 1 + kl + 1 + dl + 1;
    if (pos + need > cap) break;
    memcpy(buf + pos, e->name, e->name_len); pos += e->name_len;
    buf[pos++] = '\t';
    memcpy(buf + pos, e->kind, kl); pos += kl;
    buf[pos++] = '\t';
    memcpy(buf + pos, e->detail, dl); pos += dl;
    buf[pos++] = '\n';
  }
  return pos;
}

/* Colour & style constants matching unir.h's UNIR_COLOR_SLOT(n) / UNIR_STYLE_*. */
#define REPL_COL_SLOT(n) (0x01000000u | (uint32_t)(n))
#define REPL_STY_BOLD      1u
#define REPL_STY_FAINT     2u
#define REPL_STY_UNDERLINE 4u

static int repl_is_shell_cmd(const char *s, uint32_t n) {
  return (n == 4 && (memcmp(s, "jobs", 4) == 0 || memcmp(s, "kill", 4) == 0 ||
                     memcmp(s, "quit", 4) == 0)) ||
         (n == 2 && (memcmp(s, "fg", 2) == 0 || memcmp(s, "bg", 2) == 0));
}

/* Runs the real JACL lexer over `src[0..slen)` (#231): reports whether a bracket or string is
 * still open (`*is_open`), and emits up to `max_spans` highlight tuples `[start, len, fg, bg,
 * style]` into `spans_out`. Pure C over a scratch arena (zero GC allocations). */
uint32_t jacl_repl_analyze_raw(const char *src, uint32_t slen, uint32_t *spans_out,
                               uint32_t max_spans, int *is_open) {
  *is_open = 0;
  if (!src || slen == 0) return 0;

  arena_t arena = {0};
  char *copy = (char *)arena_alloc(&arena, (size_t)slen + 1);
  if (!copy) return 0;
  memcpy(copy, src, slen);
  copy[slen] = 0;

  LexResult toks = lexer_lex(copy, &arena);
  uint32_t nspans = 0;
  int bracket_depth = 0;
  int string_open = 0;
  int at_head = 1;

  for (uint32_t i = 0; i < toks.count; i++) {
    Token t = toks.tokens[i];
    if (t.type == TOKEN_EOF) break;
    uint32_t off = t.offset <= slen ? t.offset : slen;
    uint32_t len = t.length <= slen - off ? t.length : slen - off;
    uint32_t fg = 0, bg = 0, sty = 0;
    int next_head = 0;

    switch (t.type) {
      case TOKEN_LBRACKET:
      case TOKEN_LBRACE:
      case TOKEN_LPAREN:
      case TOKEN_DOLLAR_BRACKET:
      case TOKEN_DOLLAR_PAREN:
      case TOKEN_INTERP_EXPR_START:
        bracket_depth++;
        next_head = 1;
        break;
      case TOKEN_RBRACKET:
      case TOKEN_RBRACE:
      case TOKEN_RPAREN:
      case TOKEN_INTERP_EXPR_END:
        if (bracket_depth > 0) bracket_depth--;
        break;
      case TOKEN_SEMICOLON:
      case TOKEN_COMMA:
      case TOKEN_NEWLINE:
        next_head = 1;
        break;
      case TOKEN_PIPE:
      case TOKEN_BANG:
        fg = REPL_COL_SLOT(4);
        next_head = 1;
        break;
      case TOKEN_ARROW:
      case TOKEN_BACKSLASH:
      case TOKEN_OPERATOR:
      case TOKEN_AND:
      case TOKEN_OR:
      case TOKEN_NOT:
        fg = REPL_COL_SLOT(4);
        break;
      case TOKEN_DEF:
      case TOKEN_MUT:
      case TOKEN_SET:
      case TOKEN_PROC:
      case TOKEN_DEFMACRO:
      case TOKEN_STRUCT:
      case TOKEN_IF:
      case TOKEN_ELIF:
      case TOKEN_ELSE:
      case TOKEN_WHILE:
      case TOKEN_FOR:
      case TOKEN_MATCH:
      case TOKEN_RETURN:
      case TOKEN_BREAK:
      case TOKEN_CONTINUE:
      case TOKEN_TRY:
      case TOKEN_USE:
      case TOKEN_CTX:
      case TOKEN_EXTERN:
      case TOKEN_QUOTE:
      case TOKEN_SYNTAX_QUOTE:
        fg = REPL_COL_SLOT(5);
        sty = REPL_STY_BOLD;
        break;
      case TOKEN_VAR:
      case TOKEN_INTERP_VAR:
      case TOKEN_CTX_VAR:
      case TOKEN_INTERP_CTX_VAR:
        fg = REPL_COL_SLOT(6);
        break;
      case TOKEN_INT:
      case TOKEN_FLOAT:
        fg = REPL_COL_SLOT(3);
        break;
      case TOKEN_STRING:
      case TOKEN_STRING_PART:
        fg = REPL_COL_SLOT(2);
        break;
      case TOKEN_STRING_BEGIN:
        string_open++;
        fg = REPL_COL_SLOT(2);
        break;
      case TOKEN_STRING_END:
        if (string_open > 0) string_open--;
        fg = REPL_COL_SLOT(2);
        break;
      case TOKEN_ERROR:
        if (t.payload.error_msg && memcmp(t.payload.error_msg, "unterminated", 12) == 0)
          string_open = 1;
        fg = REPL_COL_SLOT(1);
        sty = REPL_STY_UNDERLINE;
        break;
      case TOKEN_WORD:
        if (at_head && len > 0 &&
            (ast_head_id_for(copy + off, len) != HEAD_NONE || repl_env_known(copy + off, len) ||
             repl_is_shell_cmd(copy + off, len))) {
          fg = REPL_COL_SLOT(4);
        }
        break;
      default:
        break;
    }

    if ((fg != 0 || bg != 0 || sty != 0) && len > 0 && nspans < max_spans) {
      spans_out[nspans * 5 + 0] = off;
      spans_out[nspans * 5 + 1] = len;
      spans_out[nspans * 5 + 2] = fg;
      spans_out[nspans * 5 + 3] = bg;
      spans_out[nspans * 5 + 4] = sty;
      nspans++;
    }
    at_head = next_head;
  }

  /* Also highlight `##` comments (skipped by lexer_lex) that do not fall inside a string span. */
  for (uint32_t i = 0; i + 1 < slen && nspans < max_spans; i++) {
    if (copy[i] == '#' && copy[i + 1] == '#') {
      int inside = 0;
      for (uint32_t k = 0; k < nspans; k++) {
        uint32_t s0 = spans_out[k * 5], sl = spans_out[k * 5 + 1];
        if (i >= s0 && i < s0 + sl) { inside = 1; break; }
      }
      if (inside) continue;
      uint32_t end = i;
      while (end < slen && copy[end] != '\n') end++;
      spans_out[nspans * 5 + 0] = i;
      spans_out[nspans * 5 + 1] = end - i;
      spans_out[nspans * 5 + 2] = REPL_COL_SLOT(8);
      spans_out[nspans * 5 + 3] = 0;
      spans_out[nspans * 5 + 4] = REPL_STY_FAINT;
      nspans++;
      i = end;
    }
  }

  *is_open = (bracket_depth > 0 || string_open > 0) ? 1 : 0;
  arena_destroy(&arena);
  return nspans;
}

/* Extracts unique `$$field` capability names referenced on a REPL line (#373) into `out`
 * separated by '\n'. Pure scratch-arena lex; zero GC allocations. */
uint32_t jacl_repl_ctx_refs_raw(const char *src, uint32_t slen, char *out, uint32_t cap) {
  if (!src || slen == 0 || !out || cap == 0) return 0;
  arena_t arena = {0};
  char *copy = (char *)arena_alloc(&arena, (size_t)slen + 1);
  if (!copy) return 0;
  memcpy(copy, src, slen);
  copy[slen] = 0;

  LexResult toks = lexer_lex(copy, &arena);
  uint32_t pos = 0;
  for (uint32_t i = 0; i < toks.count; i++) {
    Token t = toks.tokens[i];
    if (t.type == TOKEN_EOF) break;
    if ((t.type == TOKEN_CTX_VAR || t.type == TOKEN_INTERP_CTX_VAR) &&
        t.payload.text && t.length > 2) {
      const char *nm = t.payload.text;
      uint32_t nl = t.length - 2;
      if (pos + nl + 1 < cap) {
        memcpy(out + pos, nm, nl);
        pos += nl;
        out[pos++] = '\n';
      }
    }
  }
  arena_destroy(&arena);
  return pos;
}

/* Builtin arity bounds for edit-time diagnostics (#372): max == -1 means variadic. */
static int repl_builtin_arity(uint16_t hid, int *min_out, int *max_out) {
  switch (hid) {
    case HEAD_PLUS: case HEAD_STAR: case HEAD_CONCAT:
      *min_out = 2; *max_out = -1; return 1;
    case HEAD_MINUS:
      *min_out = 1; *max_out = -1; return 1;
    case HEAD_SLASH: case HEAD_PERCENT:
    case HEAD_EQ_EQ: case HEAD_BANG_EQ: case HEAD_LT: case HEAD_GT: case HEAD_LE: case HEAD_GE:
    case HEAD_INDEX: case HEAD_VEC_PUSH: case HEAD_MAP_HAS: case HEAD_MAP_REMOVE:
    case HEAD_SERVICE_CALL: case HEAD_SERVICE_SEND: case HEAD_SERVICE_EVENT: case HEAD_SERVICE_SCHEMA:
      *min_out = 2; *max_out = 2; return 1;
    case HEAD_MAP_GET: case HEAD_SLICE: case HEAD_VEC_SLICE:
      *min_out = 2; *max_out = 3; return 1;
    case HEAD_MAP_SET: case HEAD_TRANSCRIPT:
      *min_out = 3; *max_out = 3; return 1;
    case HEAD_LENGTH: case HEAD_TYPEOF: case HEAD_TO_STRING:
    case HEAD_ERROR_Q: case HEAD_ERROR_VAL: case HEAD_DEREF: case HEAD_ATOM:
    case HEAD_SCHEMA_INFO: case HEAD_CAP_P: case HEAD_CAP_LABEL: case HEAD_SECRET_Q:
    case HEAD_MAP_KEYS: case HEAD_MAP_VALS: case HEAD_AWAIT: case HEAD_CANCEL:
    case HEAD_DONE_Q: case HEAD_SLEEP:
      *min_out = 1; *max_out = 1; return 1;
    case HEAD_SERVICE: case HEAD_SCHEMA:
      *min_out = 1; *max_out = 2; return 1;
    case HEAD_PRINT: case HEAD_EMIT:
      *min_out = 1; *max_out = -1; return 1;
    case HEAD_TRANSCRIPT_LINE_FULL:
      *min_out = 5; *max_out = 6; return 1;
    case HEAD_SET:
      *min_out = 2; *max_out = 2; return 1;
    case HEAD_DEF: case HEAD_MUT:
      *min_out = 2; *max_out = 3; return 1;
    case HEAD_WHILE:
      *min_out = 2; *max_out = 2; return 1;
    case HEAD_WITH_CTX:
      *min_out = 2; *max_out = 2; return 1;
    case HEAD_PORTABLE: case HEAD_QUERY_IR:
      *min_out = 2; *max_out = 3; return 1;
    case HEAD_RUN_PORTABLE:
      *min_out = 2; *max_out = 4; return 1;
    case HEAD_RESOLVE_PIN: case HEAD_USE_PIN:
      *min_out = 1; *max_out = 1; return 1;
    case HEAD_ISOLATED:
      *min_out = 1; *max_out = 3; return 1;
    case HEAD_DECIMAL: case HEAD_DECIMAL64: case HEAD_DECIMAL128:
      *min_out = 1; *max_out = 2; return 1;
    case HEAD_DECIMAL_Q: case HEAD_DEC_SCALE: case HEAD_DEC_WIDTH:
    case HEAD_DEC_UNSCALED: case HEAD_DEC_BYTES:
      *min_out = 1; *max_out = 1; return 1;
    case HEAD_DEC_ADD: case HEAD_DEC_SUB: case HEAD_DEC_MUL: case HEAD_DEC_CMP:
      *min_out = 2; *max_out = 2; return 1;
    case HEAD_DEC_DIV:
      *min_out = 2; *max_out = 3; return 1;
    case HEAD_DD_SCOPE:
      *min_out = 0; *max_out = 0; return 1;
    case HEAD_DD_CLOSE: case HEAD_DD_SCHEMA_FIELDS: case HEAD_SOLVE:
      *min_out = 1; *max_out = 1; return 1;
    case HEAD_DD_INPUT:
      *min_out = 1; *max_out = 2; return 1;
    case HEAD_DD_DISTINCT: case HEAD_DD_SINK_MAP: case HEAD_DD_SINK_ANNOTATIONS:
    case HEAD_DD_POLL: case HEAD_DD_CURSOR: case HEAD_DD_ROW_VIEW:
    case HEAD_COMPOSITION: case HEAD_LOGIC: case HEAD_QUERY_AT: case HEAD_COMPILE_DD_NODE:
      *min_out = 2; *max_out = 2; return 1;
    case HEAD_DD_SINK_PINMAP: case HEAD_WHAT_IF:
      *min_out = 2; *max_out = 3; return 1;
    case HEAD_DD_INPUT_SUMMARY:
      *min_out = 2; *max_out = 4; return 1;
    case HEAD_DD_CONCAT: case HEAD_DD_SINK_FORBID: case HEAD_DD_STEP:
    case HEAD_DD_PINMAP_ROW: case HEAD_WHY:
      *min_out = 3; *max_out = 3; return 1;
    case HEAD_DD_PROJECT:
      *min_out = 3; *max_out = 4; return 1;
    case HEAD_DD_PUSH: case HEAD_DD_ARRANGE:
      *min_out = 4; *max_out = 4; return 1;
    case HEAD_DD_JOIN: case HEAD_DD_ITERATE: case HEAD_DD_REDUCE:
      *min_out = 4; *max_out = 5; return 1;
    case HEAD_DD_ANTIJOIN:
      *min_out = 5; *max_out = 5; return 1;
    default:
      return 0;
  }
}

static int repl_is_extra_known_cmd(const char *s, uint32_t n) {
  if (repl_is_shell_cmd(s, n)) return 1;
  static const char *const extras[] = {
      "open", "read-secret", "vault-put", "vault-get", "vault-list", "vault-delete",
      "set-line-fuel", "set-line-mem", "env", "caps", "bins", "help", NULL
  };
  for (int i = 0; extras[i]; i++) {
    uint32_t el = (uint32_t)strlen(extras[i]);
    if (el == n && memcmp(s, extras[i], n) == 0) return 1;
  }
  return 0;
}

typedef struct {
  const char *name;
  uint32_t len;
  int16_t min_arity;
  int16_t max_arity;
} ReplDiagLocal;

typedef struct {
  uint32_t slen;
  char *diag_out;
  uint32_t diag_cap;
  uint32_t *dspan_out;
  uint32_t max_dspans;
  uint32_t ndspans;
  ReplDiagLocal locals[64];
  uint32_t nlocals;
} ReplDiagCtx;

static void repl_diag_add_local(ReplDiagCtx *dc, const char *nm, uint32_t nl,
                                int16_t mina, int16_t maxa) {
  if (!nm || nl == 0 || dc->nlocals >= 64) return;
  dc->locals[dc->nlocals++] = (ReplDiagLocal){nm, nl, mina, maxa};
}

static const ReplDiagLocal *repl_diag_find_local(const ReplDiagCtx *dc, const char *nm,
                                                 uint32_t nl) {
  for (int i = (int)dc->nlocals - 1; i >= 0; i--) {
    if (dc->locals[i].len == nl && memcmp(dc->locals[i].name, nm, nl) == 0)
      return &dc->locals[i];
  }
  return NULL;
}

static void repl_diag_emit(ReplDiagCtx *dc, uint32_t off, uint32_t len, const char *msg) {
  if (dc->diag_out && dc->diag_cap > 0 && dc->diag_out[0] == '\0' && msg) {
    uint32_t ml = (uint32_t)strlen(msg);
    if (ml >= dc->diag_cap) ml = dc->diag_cap - 1;
    memcpy(dc->diag_out, msg, ml);
    dc->diag_out[ml] = '\0';
  }
  if (dc->dspan_out && dc->ndspans < dc->max_dspans && off < dc->slen) {
    if (len == 0) len = 1;
    if (off + len > dc->slen) len = dc->slen - off;
    uint32_t k = dc->ndspans * 5;
    dc->dspan_out[k + 0] = off;
    dc->dspan_out[k + 1] = len;
    dc->dspan_out[k + 2] = REPL_COL_SLOT(1);
    dc->dspan_out[k + 3] = 0;
    dc->dspan_out[k + 4] = REPL_STY_UNDERLINE;
    dc->ndspans++;
  }
}

static void repl_diag_walk(ReplDiagCtx *dc, AstNode *n, int depth) {
  if (!n || depth >= 32) return;
  switch (n->type) {
    case AST_BLOCK: {
      uint32_t saved = dc->nlocals;
      for (uint32_t i = 0; i < n->data.block.count; i++)
        repl_diag_walk(dc, n->data.block.commands[i], depth + 1);
      dc->nlocals = saved;
      break;
    }
    case AST_INTERP_STRING:
      for (uint32_t i = 0; i < n->data.interp_string.count; i++)
        repl_diag_walk(dc, n->data.interp_string.segments[i], depth + 1);
      break;
    case AST_ERROR:
      if (n->start.offset < dc->slen && n->data.error.message) {
        repl_diag_emit(dc, n->start.offset, 1, n->data.error.message);
      }
      break;
    case AST_SPREAD:
      repl_diag_walk(dc, n->data.spread.expr, depth + 1);
      break;
    case AST_RETURN:
      repl_diag_walk(dc, n->data.return_stmt.value, depth + 1);
      break;
    case AST_BREAK:
      repl_diag_walk(dc, n->data.break_stmt.value, depth + 1);
      break;
    case AST_SHELL_CMD:
      repl_diag_walk(dc, n->data.shell_cmd.head, depth + 1);
      for (uint32_t i = 0; i < n->data.shell_cmd.arg_count; i++)
        repl_diag_walk(dc, n->data.shell_cmd.args[i], depth + 1);
      break;
    case AST_DEFSTRUCT:
      repl_diag_add_local(dc, n->data.defstruct.name, n->data.defstruct.name_len, -1, -1);
      break;
    case AST_DEFSCHEMA:
      repl_diag_add_local(dc, n->data.defschema.name, n->data.defschema.name_len, -1, -1);
      break;
    case AST_DEFMACRO:
      repl_diag_add_local(dc, n->data.defmacro.name, n->data.defmacro.name_len, -1, -1);
      break;
    case AST_CTX_DECL:
      repl_diag_add_local(dc, n->data.ctx_decl.field_name, n->data.ctx_decl.field_name_len, -1, -1);
      repl_diag_walk(dc, n->data.ctx_decl.default_expr, depth + 1);
      break;
    case AST_VAR_REF: {
      const char *nm = n->data.var_ref.name;
      uint32_t nl = n->data.var_ref.length;
      if (!nm || nl == 0) break;
      uint32_t tok_end = n->end.offset;
      if (tok_end >= dc->slen) break; /* user is still typing this var at EOF */
      if ((nl == 3 && (memcmp(nm, "nil", 3) == 0 || memcmp(nm, "ctx", 3) == 0 ||
                       memcmp(nm, "env", 3) == 0)) ||
          (nl == 4 && (memcmp(nm, "true", 4) == 0 || memcmp(nm, "argv", 4) == 0)) ||
          (nl == 5 && memcmp(nm, "false", 5) == 0) ||
          (nl == 2 && memcmp(nm, "it", 2) == 0))
        break;
      if (repl_diag_find_local(dc, nm, nl) || repl_global_known(nm, nl)) break;
      char msg[96];
      snprintf(msg, sizeof msg, "unknown var: $%.*s", (int)(nl < 48 ? nl : 48), nm);
      repl_diag_emit(dc, n->start.offset, n->end.offset > n->start.offset ? n->end.offset - n->start.offset : nl + 1, msg);
      break;
    }
    case AST_COMMAND: {
      uint16_t hid = n->data.command.head_id;
      AstNode *h = n->data.command.head;
      AstNode **a = n->data.command.args;
      uint32_t ac = n->data.command.arg_count;
      int incomplete = (n->end.offset > dc->slen);

      /* Special forms whose sub-syntax is not ordinary command calls. */
      if (hid == HEAD_QUOTE || hid == HEAD_SYNTAX_QUOTE) break;
      if (hid == HEAD_PROC) {
        if (ac >= 3 && a[0]->type == AST_LIT_STRING) {
          int16_t mina = -1, maxa = -1;
          const char *pns[32];
          uint32_t pls[32];
          uint32_t pc = repl_extract_proc_params(a[1], pns, pls, 32, &mina, &maxa);
          repl_diag_add_local(dc, a[0]->data.lit_string.value, a[0]->data.lit_string.length, mina, maxa);
          uint32_t saved = dc->nlocals;
          for (uint32_t k = 0; k < pc; k++) repl_diag_add_local(dc, pns[k], pls[k], -1, -1);
          repl_diag_walk(dc, a[ac - 1], depth + 1);
          dc->nlocals = saved;
        }
        break;
      }
      if (hid == HEAD_DEF || hid == HEAD_MUT) {
        int typed = (ac >= 3 && a[0]->type == AST_LIT_STRING && a[1]->type == AST_LIT_STRING);
        uint32_t val_i = typed ? 2 : 1;
        if (val_i < ac) repl_diag_walk(dc, a[val_i], depth + 1);
        AstNode *nm = typed ? a[1] : (ac >= 1 ? a[0] : NULL);
        if (nm && nm->type == AST_LIT_STRING)
          repl_diag_add_local(dc, nm->data.lit_string.value, nm->data.lit_string.length, -1, -1);
        break;
      }
      if (hid == HEAD_SET) {
        if (ac >= 2) repl_diag_walk(dc, a[1], depth + 1);
        break;
      }
      if (hid == HEAD_FOR) {
        if (ac >= 1) repl_diag_walk(dc, a[0], depth + 1);
        uint32_t saved = dc->nlocals;
        if (ac >= 3 && a[1]->type == AST_LIT_STRING) {
          repl_diag_add_local(dc, a[1]->data.lit_string.value, a[1]->data.lit_string.length, -1, -1);
          repl_diag_walk(dc, a[2], depth + 1);
        } else if (ac == 2) {
          repl_diag_walk(dc, a[1], depth + 1);
        }
        dc->nlocals = saved;
        break;
      }
      if (hid == HEAD_MATCH) {
        if (ac >= 1) repl_diag_walk(dc, a[0], depth + 1);
        break;
      }
      if (hid == HEAD_WITH_CTX) {
        /* a[0] is `{key val; ...}` bindings block; walk values & body. */
        if (ac >= 1 && a[0]->type == AST_BLOCK) {
          for (uint32_t k = 0; k < a[0]->data.block.count; k++) {
            AstNode *b = a[0]->data.block.commands[k];
            if (b && b->type == AST_COMMAND) {
              for (uint32_t j = 0; j < b->data.command.arg_count; j++)
                repl_diag_walk(dc, b->data.command.args[j], depth + 1);
            }
          }
        }
        if (ac >= 2) repl_diag_walk(dc, a[1], depth + 1);
        break;
      }
      if (h && h->type == AST_LIT_STRING && h->data.lit_string.length == 1 &&
          h->data.lit_string.value[0] == '\\') {
        for (uint32_t i = 0; i < ac; i++) repl_diag_walk(dc, a[i], depth + 1);
        break;
      }

      /* Count args (skipping spread check complexity if AST_SPREAD is present). */
      int has_spread = 0;
      for (uint32_t i = 0; i < ac; i++) {
        if (a[i] && a[i]->type == AST_SPREAD) has_spread = 1;
      }

      if (hid != HEAD_NONE) {
        int mina = 0, maxa = -1;
        if (!has_spread && repl_builtin_arity(hid, &mina, &maxa)) {
          if (maxa >= 0 && (int)ac > maxa) {
            char msg[96];
            const char *hn = (h && h->type == AST_LIT_STRING) ? h->data.lit_string.value : "cmd";
            uint32_t hl = (h && h->type == AST_LIT_STRING) ? h->data.lit_string.length : 3;
            snprintf(msg, sizeof msg, "%.*s: expected at most %d arg(s), got %u",
                     (int)(hl < 32 ? hl : 32), hn, maxa, ac);
            uint32_t off = h ? h->start.offset : n->start.offset;
            uint32_t len = (h && h->end.offset > h->start.offset) ? (h->end.offset - h->start.offset) : hl;
            repl_diag_emit(dc, off, len, msg);
          } else if (!incomplete && (int)ac < mina) {
            char msg[96];
            const char *hn = (h && h->type == AST_LIT_STRING) ? h->data.lit_string.value : "cmd";
            uint32_t hl = (h && h->type == AST_LIT_STRING) ? h->data.lit_string.length : 3;
            snprintf(msg, sizeof msg, "%.*s: expected at least %d arg(s), got %u",
                     (int)(hl < 32 ? hl : 32), hn, mina, ac);
            uint32_t off = h ? h->start.offset : n->start.offset;
            uint32_t len = (h && h->end.offset > h->start.offset) ? (h->end.offset - h->start.offset) : hl;
            repl_diag_emit(dc, off, len, msg);
          }
        }
      } else if (h && h->type == AST_LIT_STRING && h->data.lit_string.length > 0 &&
                 h->start.offset < dc->slen) {
        const char *hn = h->data.lit_string.value;
        uint32_t hl = h->data.lit_string.length;
        /* Ignore quoted string literals or tokens still being typed right at EOF. */
        int is_quoted = (h->end.offset > h->start.offset && (h->end.offset - h->start.offset) > hl);
        if (!is_quoted && h->end.offset < dc->slen) {
          const ReplDiagLocal *loc = repl_diag_find_local(dc, hn, hl);
          const ReplEnvItem *env = loc ? NULL : repl_env_find(hn, hl, NULL);
          if (loc) {
            if (!has_spread && loc->min_arity >= 0) {
              if (loc->max_arity >= 0 && (int)ac > loc->max_arity) {
                char msg[96];
                snprintf(msg, sizeof msg, "%.*s: expected %d arg(s), got %u",
                         (int)(hl < 32 ? hl : 32), hn, (int)loc->max_arity, ac);
                repl_diag_emit(dc, h->start.offset, hl, msg);
              } else if (!incomplete && (int)ac < loc->min_arity) {
                char msg[96];
                snprintf(msg, sizeof msg, "%.*s: expected at least %d arg(s), got %u",
                         (int)(hl < 32 ? hl : 32), hn, (int)loc->min_arity, ac);
                repl_diag_emit(dc, h->start.offset, hl, msg);
              }
            }
          } else if (env) {
            if (!has_spread && env->min_arity >= 0) {
              if (env->max_arity >= 0 && (int)ac > env->max_arity) {
                char msg[96];
                snprintf(msg, sizeof msg, "%.*s: expected %d arg(s), got %u",
                         (int)(hl < 32 ? hl : 32), hn, (int)env->max_arity, ac);
                repl_diag_emit(dc, h->start.offset, hl, msg);
              } else if (!incomplete && (int)ac < env->min_arity) {
                char msg[96];
                snprintf(msg, sizeof msg, "%.*s: expected at least %d arg(s), got %u",
                         (int)(hl < 32 ? hl : 32), hn, (int)env->min_arity, ac);
                repl_diag_emit(dc, h->start.offset, hl, msg);
              }
            }
          } else if (!repl_is_extra_known_cmd(hn, hl) && !repl_global_known(hn, hl) &&
                     !(hl == 3 && memcmp(hn, "not", 3) == 0)) {
            char msg[96];
            snprintf(msg, sizeof msg, "unknown command: %.*s", (int)(hl < 48 ? hl : 48), hn);
            repl_diag_emit(dc, h->start.offset, hl, msg);
          }
        }
      } else if (h) {
        repl_diag_walk(dc, h, depth + 1);
      }

      /* Walk arguments (skipping keyword tokens like `else` / `elif` in `if`). */
      for (uint32_t i = 0; i < ac; i++) {
        if (hid == HEAD_IF && a[i] && a[i]->type == AST_LIT_STRING) {
          uint32_t al = a[i]->data.lit_string.length;
          if ((al == 4 && memcmp(a[i]->data.lit_string.value, "else", 4) == 0) ||
              (al == 4 && memcmp(a[i]->data.lit_string.value, "elif", 4) == 0))
            continue;
        }
        repl_diag_walk(dc, a[i], depth + 1);
      }
      break;
    }
    default:
      break;
  }
}

/* Macro-free, depth-bounded, error-recovering keystroke analyzer (#372).
 * Auto-closes unclosed strings/delimiters at EOF so half-typed lines produce an AST without
 * contending on `repl_compiling`, running user macros, or overflowing the 64 KiB fiber stack.
 * Writes the first diagnostic message to `diag_out` and up to `max_dspans` underline spans to
 * `dspan_out`; returns the number of diagnostic spans written. */
uint32_t jacl_repl_analyze_diag_raw(const char *src, uint32_t slen, char *diag_out,
                                    uint32_t diag_cap, uint32_t *dspan_out, uint32_t max_dspans) {
  if (diag_out && diag_cap > 0) diag_out[0] = '\0';
  if (!src || slen == 0) return 0;

  arena_t arena = {0};
  char *copy = (char *)arena_alloc(&arena, (size_t)slen + 1);
  if (!copy) return 0;
  memcpy(copy, src, slen);
  copy[slen] = 0;

  LexResult toks = lexer_lex(copy, &arena);
  char dstack[48];
  uint32_t dtop = 0;
  int string_open = 0;
  int depth_overflow = 0;
  for (uint32_t i = 0; i < toks.count; i++) {
    Token t = toks.tokens[i];
    if (t.type == TOKEN_EOF) break;
    switch (t.type) {
      case TOKEN_LBRACKET:
      case TOKEN_DOLLAR_BRACKET:
      case TOKEN_INTERP_EXPR_START:
        if (dtop >= 40) { depth_overflow = 1; break; }
        dstack[dtop++] = ']';
        break;
      case TOKEN_LBRACE:
        if (dtop >= 40) { depth_overflow = 1; break; }
        dstack[dtop++] = '}';
        break;
      case TOKEN_LPAREN:
      case TOKEN_DOLLAR_PAREN:
        if (dtop >= 40) { depth_overflow = 1; break; }
        dstack[dtop++] = ')';
        break;
      case TOKEN_RBRACKET:
      case TOKEN_RBRACE:
      case TOKEN_RPAREN:
      case TOKEN_INTERP_EXPR_END:
        if (dtop > 0) dtop--;
        break;
      case TOKEN_STRING_BEGIN:
        string_open++;
        break;
      case TOKEN_STRING_END:
        if (string_open > 0) string_open--;
        break;
      case TOKEN_ERROR:
        if (t.payload.error_msg && memcmp(t.payload.error_msg, "unterminated", 12) == 0)
          string_open = 1;
        break;
      default:
        break;
    }
    if (depth_overflow) break;
  }
  if (depth_overflow) {
    /* Bounded stack safety: bail cleanly without recursing into deep partial lines. */
    arena_destroy(&arena);
    return 0;
  }

  /* Synthesize an auto-closed buffer so partial lines still parse into an AST. */
  size_t clen = (size_t)slen + (size_t)(string_open > 0 ? 1 : 0) + (size_t)dtop;
  char *closed = (char *)arena_alloc(&arena, clen + 1);
  if (!closed) { arena_destroy(&arena); return 0; }
  memcpy(closed, src, slen);
  size_t pos = slen;
  if (string_open > 0) closed[pos++] = '"';
  while (dtop > 0) closed[pos++] = dstack[--dtop];
  closed[pos] = 0;

  LexResult ctoks = lexer_lex(closed, &arena);
  ParseResult parse = parser_parse(ctoks, &arena);

  ReplDiagCtx *dc = (ReplDiagCtx *)arena_alloc(&arena, sizeof *dc);
  if (!dc) { arena_destroy(&arena); return 0; }
  memset(dc, 0, sizeof *dc);
  dc->slen = slen;
  dc->diag_out = diag_out;
  dc->diag_cap = diag_cap;
  dc->dspan_out = dspan_out;
  dc->max_dspans = max_dspans;

  for (uint32_t i = 0; i < parse.count; i++) {
    repl_diag_walk(dc, parse.nodes[i], 0);
  }

  uint32_t nd = dc->ndspans;
  arena_destroy(&arena);
  return nd;
}

/* Analyze `src[0..slen)` for static capability footprint and fail-closed `# caps:` check (#373).
 * Writes a compact JSON manifest into `out` (returns bytes written >= 0), or writes an error
 * message into `out` and returns -(len + 1) on lex/parse/caps failure. */
int32_t jacl_analyze_caps_raw(const char *src, uint32_t slen, char *out, uint32_t cap) {
  if (!src || !out || cap == 0) return -1;
  arena_t arena = {0};
  char *copy = (char *)arena_alloc(&arena, (size_t)slen + 1);
  if (!copy) return -1;
  memcpy(copy, src, slen);
  copy[slen] = 0;

  LexResult toks = lexer_lex(copy, &arena);
  if (toks.error_count > 0) {
    int n = snprintf(out, cap, "lex error (%u)", toks.error_count);
    arena_destroy(&arena);
    return -(n > 0 ? n + 1 : 1);
  }
  ParseResult parse = parser_parse(toks, &arena);
  if (parse.error_count > 0) {
    int n = snprintf(out, cap, "parse error (%u)", parse.error_count);
    arena_destroy(&arena);
    return -(n > 0 ? n + 1 : 1);
  }

  JaclCapManifest manifest;
  jacl_caps_parse_manifest(copy, &manifest);
  JaclCapFootprint fp;
  jacl_caps_analyze(parse.nodes, parse.count, &fp);

  char err[256] = {0};
  if (!jacl_caps_check(&fp, &manifest, err, sizeof err)) {
    int n = snprintf(out, cap, "%s", err);
    arena_destroy(&arena);
    return -(n > 0 ? n + 1 : 1);
  }

  uint32_t jlen = jacl_caps_format_json(&fp, out, cap);
  arena_destroy(&arena);
  return (int32_t)jlen;
}

/* The unit's window, log2: the Jit capability compiles only a unit that declares this domain's
 * memory, which nothing reports, so the first line finds it with an empty unit. */
static int repl_window_log2(void) {
  if (repl_log2) return repl_log2;
  unsigned char none[1] = {0};   /* an empty symbol table: a count of 0 */
  for (uint8_t l = 16; l <= 40; l++) {
    IrModule *m = irb_module_new();
    IrType p[] = {IRB_I64, IRB_I64};
    IrType r[] = {IRB_I64};
    IrFunc *f = irb_func_new(m, p, 2, r, 1);
    IrBlock b = irb_block(f, p, 2);
    IrVal z = irb_const_i64(f, b, 0);
    irb_return(f, b, &z, 1);
    irb_set_memory(m, l);
    size_t len = 0;
    uint8_t *bytes = irb_to_encoded(m, &len);
    irb_module_free(m);
    if (!bytes) return -1;
    long code = __vm_jit_compile_linked(bytes, (long)len, none, 1);
    free(bytes);
    if (code >= 0) {
      __vm_jit_release(code);
      repl_log2 = l;
      return l;
    }
  }
  return -1;
}

/* A line to compile, and what compiling it gave: the installed unit's slot, or why not; and
 * whether the unit is a leaf (irb_module_is_leaf), whose slot is free again once the line returns. */
typedef struct {
  /* The line's source, tokens and AST. Freed once the line has compiled, unless a later line's
   * compile needs its AST (`keep`): a struct's, ctx's, extern's, or macro's declaration. A session
   * that kept every line's ran out of memory at about 1,350 lines (#215). */
  arena_t arena;
  int keep;
  char *src;
  const char **ctx_keys;
  uint32_t *ctx_key_lens;
  uint32_t nctx_keys;
  long slot;
  int leaf;
  long unit;   /* its ReplUnit, 1-based; 0 for a leaf or none */
  const char *why;
  char err[256];
} ReplLine;

static size_t repl_uleb_write(unsigned char *out, size_t cap, size_t pos, uint64_t v) {
  do {
    unsigned char b = (unsigned char)(v & 0x7fu);
    v >>= 7;
    if (v) b |= 0x80u;
    if (pos < cap) out[pos] = b;
    pos++;
  } while (v);
  return pos;
}

static size_t repl_uleb_read(const unsigned char *in, size_t len, uint64_t *val) {
  uint64_t v = 0;
  unsigned shift = 0;
  size_t i = 0;
  while (i < len && shift < 64) {
    unsigned char b = in[i++];
    v |= (uint64_t)(b & 0x7fu) << shift;
    if (!(b & 0x80u)) break;
    shift += 7;
  }
  *val = v;
  return i;
}

/* Build or refresh `repl_symtab` by combining the link-time table (`jacl_repl_symtab`) with any
 * runtime-registered application functions (`jacl_repl_register`, #291). */
static int repl_ensure_symtab(int window_log2) {
  if (repl_symtab && !repl_symtab_dirty) return 1;
  size_t base_len = jacl_repl_symtab(NULL, 0);
  unsigned char *base = (unsigned char *)malloc(base_len ? base_len : 1);
  if (!base) return 0;
  jacl_repl_symtab(base, base_len);
  if (repl_nextra_syms == 0) {
    free(repl_symtab);
    repl_symtab = base;
    repl_symtab_len = base_len;
    repl_symtab_dirty = 0;
    synrt_set_window_log2((unsigned char)window_log2);
    jacl_install_temen_stage_hook_live(repl_symtab, repl_symtab_len);
    return 1;
  }
  uint64_t base_count = 0;
  size_t hdr_len = repl_uleb_read(base, base_len, &base_count);
  size_t body_len = base_len - hdr_len;
  size_t total = repl_uleb_write(NULL, 0, 0, base_count + repl_nextra_syms) + body_len;
  for (uint32_t i = 0; i < repl_nextra_syms; i++) {
    total = repl_uleb_write(NULL, 0, total, repl_extra_syms[i].name_len);
    total += repl_extra_syms[i].name_len + 1;
    total = repl_uleb_write(NULL, 0, total, repl_extra_syms[i].slot);
  }
  unsigned char *merged = (unsigned char *)malloc(total);
  if (!merged) { free(base); return 0; }
  size_t p = repl_uleb_write(merged, total, 0, base_count + repl_nextra_syms);
  memcpy(merged + p, base + hdr_len, body_len);
  p += body_len;
  for (uint32_t i = 0; i < repl_nextra_syms; i++) {
    p = repl_uleb_write(merged, total, p, repl_extra_syms[i].name_len);
    memcpy(merged + p, repl_extra_syms[i].name, repl_extra_syms[i].name_len);
    p += repl_extra_syms[i].name_len;
    merged[p++] = 0; /* kind 0: table slot */
    p = repl_uleb_write(merged, total, p, repl_extra_syms[i].slot);
  }
  free(base);
  free(repl_symtab);
  repl_symtab = merged;
  repl_symtab_len = p;
  repl_symtab_dirty = 0;
  synrt_set_window_log2((unsigned char)window_log2);
  jacl_install_temen_stage_hook_live(repl_symtab, repl_symtab_len);
  return 1;
}

static int repl_name_in_list(const char *const *names, const uint32_t *lens, uint32_t count,
                             const char *s, uint32_t n) {
  for (uint32_t i = 0; i < count; i++) {
    if (lens[i] == n && memcmp(names[i], s, n) == 0) return 1;
  }
  return 0;
}

/* Run `typer_infer` on a REPL line seeded with prior structs, externs, persisted `ctx` decls,
 * well-known shell/REPL `$ctx` fields, and live `$ctx` keys (#335). Returns 1 if clean, 0 on
 * type error (message written into `ln->err` and `ln->why`). */
static int repl_typecheck_line(ReplLine *ln, AstNode **nodes, uint32_t count) {
  static const char *const builtin_ctx[] = {
    "out", "in", "store", "mount", "vault", "pane", "env",
    "clock", "entropy", "fs", "exec", "bin", "resolver",
    "line_fuel", "line_mem", "fuel", "mem",
  };
  const uint32_t nbuiltin_ctx = (uint32_t)(sizeof builtin_ctx / sizeof builtin_ctx[0]);

  /* Collect names of ctx fields declared in the current line (plus built-in "pwd") so seeded
   * declarations never collide with the current line's own `ctx` declarations. */
  uint32_t max_seen = 1 + count + repl_nctx_decls + nbuiltin_ctx + ln->nctx_keys;
  const char **seen_ctx = (const char **)arena_alloc(&ln->arena, (size_t)max_seen * sizeof *seen_ctx);
  uint32_t *seen_ctx_lens = (uint32_t *)arena_alloc(&ln->arena, (size_t)max_seen * sizeof *seen_ctx_lens);
  if (!seen_ctx || !seen_ctx_lens) { ln->why = "repl-eval: out of memory"; return 0; }
  uint32_t nseen_ctx = 0;
  seen_ctx[nseen_ctx] = "pwd"; seen_ctx_lens[nseen_ctx] = 3; nseen_ctx++;
  for (uint32_t i = 0; i < count; i++) {
    if (nodes[i]->type == AST_CTX_DECL) {
      seen_ctx[nseen_ctx] = nodes[i]->data.ctx_decl.field_name;
      seen_ctx_lens[nseen_ctx] = nodes[i]->data.ctx_decl.field_name_len;
      nseen_ctx++;
    }
  }

  uint32_t max_nodes = repl_nstructs + repl_nexterns + repl_nctx_decls +
                       nbuiltin_ctx + ln->nctx_keys + count;
  AstNode **tn = (AstNode **)arena_alloc(&ln->arena, (size_t)(max_nodes ? max_nodes : 1) * sizeof *tn);
  if (!tn) { ln->why = "repl-eval: out of memory"; return 0; }
  uint32_t tcount = 0;

  /* 1. Prior structs/schemas not redefined on this line. */
  for (uint32_t i = 0; i < repl_nstructs; i++) {
    AstNode *st = repl_structs[i];
    const char *sn = (st->type == AST_DEFSCHEMA) ? st->data.defschema.name : st->data.defstruct.name;
    uint32_t sl = (st->type == AST_DEFSCHEMA) ? st->data.defschema.name_len : st->data.defstruct.name_len;
    int redef = 0;
    for (uint32_t j = 0; j < count; j++) {
      if (nodes[j]->type == AST_DEFSTRUCT || nodes[j]->type == AST_DEFSCHEMA) {
        const char *nn = (nodes[j]->type == AST_DEFSCHEMA) ? nodes[j]->data.defschema.name : nodes[j]->data.defstruct.name;
        uint32_t nl = (nodes[j]->type == AST_DEFSCHEMA) ? nodes[j]->data.defschema.name_len : nodes[j]->data.defstruct.name_len;
        if (nl == sl && memcmp(nn, sn, sl) == 0) {
          redef = 1; break;
        }
      }
    }
    if (!redef) tn[tcount++] = st;
  }

  /* 2. Prior `extern` declarations not redefined on this line. */
  for (uint32_t i = 0; i < repl_nexterns; i++) {
    AstNode *ex = repl_externs[i];
    const char *en = ex->data.command.args[0]->data.lit_string.value;
    uint32_t el = ex->data.command.args[0]->data.lit_string.length;
    int redef = 0;
    for (uint32_t j = 0; j < count; j++) {
      if (nodes[j]->type == AST_COMMAND && nodes[j]->data.command.head_id == HEAD_EXTERN &&
          nodes[j]->data.command.arg_count >= 1 &&
          nodes[j]->data.command.args[0]->type == AST_LIT_STRING &&
          nodes[j]->data.command.args[0]->data.lit_string.length == el &&
          memcmp(nodes[j]->data.command.args[0]->data.lit_string.value, en, el) == 0) {
        redef = 1; break;
      }
    }
    if (!redef) tn[tcount++] = ex;
  }

  /* 3. Prior user `ctx` declarations (synthetic clones with NULL default_expr so we don't
   *    re-typecheck their defaults). */
  for (uint32_t i = 0; i < repl_nctx_decls; i++) {
    AstNode *cd = repl_ctx_decls[i];
    const char *fn = cd->data.ctx_decl.field_name;
    uint32_t fl = cd->data.ctx_decl.field_name_len;
    if (repl_name_in_list(seen_ctx, seen_ctx_lens, nseen_ctx, fn, fl)) continue;
    AstNode *syn = (AstNode *)arena_alloc(&ln->arena, sizeof *syn);
    if (!syn) { ln->why = "repl-eval: out of memory"; return 0; }
    memset(syn, 0, sizeof *syn);
    syn->type = AST_CTX_DECL;
    syn->data.ctx_decl = cd->data.ctx_decl;
    syn->data.ctx_decl.default_expr = NULL;
    tn[tcount++] = syn;
    seen_ctx[nseen_ctx] = fn; seen_ctx_lens[nseen_ctx] = fl; nseen_ctx++;
  }

  /* 4. Built-in shell/REPL `$ctx` fields + live runtime `$ctx` keys as mutable `dyn` fields. */
  for (uint32_t i = 0; i < nbuiltin_ctx + ln->nctx_keys; i++) {
    const char *fn = i < nbuiltin_ctx ? builtin_ctx[i] : ln->ctx_keys[i - nbuiltin_ctx];
    uint32_t fl = i < nbuiltin_ctx ? (uint32_t)strlen(fn) : ln->ctx_key_lens[i - nbuiltin_ctx];
    if (!fn || fl == 0 || repl_name_in_list(seen_ctx, seen_ctx_lens, nseen_ctx, fn, fl)) continue;
    AstNode *syn = (AstNode *)arena_alloc(&ln->arena, sizeof *syn);
    if (!syn) { ln->why = "repl-eval: out of memory"; return 0; }
    memset(syn, 0, sizeof *syn);
    syn->type = AST_CTX_DECL;
    syn->data.ctx_decl.field_name = fn;
    syn->data.ctx_decl.field_name_len = fl;
    syn->data.ctx_decl.type_name = "dyn";
    syn->data.ctx_decl.type_name_len = 3;
    syn->data.ctx_decl.is_mutable = 1;
    syn->data.ctx_decl.default_expr = NULL;
    tn[tcount++] = syn;
    seen_ctx[nseen_ctx] = fn; seen_ctx_lens[nseen_ctx] = fl; nseen_ctx++;
  }

  /* 5. Current line's AST nodes. */
  for (uint32_t i = 0; i < count; i++) tn[tcount++] = nodes[i];

  TyperResult tr;
  memset(&tr, 0, sizeof tr);
  typer_infer(tn, tcount, &tr, NULL, 0, NULL, 0);
  if (tr.error_count > 0) {
    const char *pfx = "type error: ";
    size_t pl = strlen(pfx);
    size_t el = strlen(tr.first_error);
    if (pl + el >= sizeof ln->err) el = sizeof ln->err - 1 - pl;
    memcpy(ln->err, pfx, pl);
    memcpy(ln->err + pl, tr.first_error, el);
    ln->err[pl + el] = 0;
    ln->why = ln->err;
    return 0;
  }
  return 1;
}

/* Compiles a line (a `ReplLine *`) and installs its unit. Runs on a fiber of its own, over
 * `repl_stack`: the compiler's frames would overflow a JACL task's 64 KiB data stack, and a fiber's
 * stack has no bound but the memory after it. */
static long repl_compile(long arg) {
  ReplLine *ln = (ReplLine *)(uintptr_t)arg;
  int l = repl_window_log2();
  if (l < 0) { ln->why = "repl-eval: no Jit capability"; return 0; }
  if (!repl_ensure_symtab(l)) { ln->why = "repl-eval: out of memory"; return 0; }
  LexResult toks = lexer_lex(ln->src, &ln->arena);
  if (toks.error_count) { ln->why = "repl-eval: the line does not lex"; return 0; }
  ParseResult parse = parser_parse(toks, &ln->arena);
  if (parse.error_count) { ln->why = "repl-eval: the line does not parse"; return 0; }
  for (uint32_t i = 0; i < parse.count; i++) {
    AstNode *pn = parse.nodes[i];
    if (pn->type == AST_DEFSTRUCT || pn->type == AST_DEFSCHEMA || pn->type == AST_DEFMACRO || pn->type == AST_CTX_DECL ||
        (pn->type == AST_COMMAND && pn->data.command.head_id == HEAD_EXTERN))
      ln->keep = 1;
  }
  /* A macro whose body does not compile is refused before the session's table holds it, where it
   * would fail each line that uses it, and the lines after compile as before. */
  for (uint32_t i = 0; i < parse.count; i++) {
    AstNode *d = parse.nodes[i];
    if (d->type != AST_DEFMACRO) continue;
    IrModule *body = temen_codegen_staged_macro((const char **)d->data.defmacro.param_names,
                                                d->data.defmacro.param_name_lens,
                                                d->data.defmacro.param_count,
                                                d->data.defmacro.variadic, d->data.defmacro.body,
                                                /*in_guest=*/2, ln->err, sizeof ln->err);
    if (!body) {
      ln->why = ln->err[0] ? ln->err : "repl-eval: the macro's body does not compile";
      return 0;
    }
    irb_module_free(body);
  }
  const char *merr = expand_macros_repl(parse.nodes, parse.count, &ln->arena);
  if (merr) { ln->why = merr; return 0; }
  if (!repl_typecheck_line(ln, parse.nodes, parse.count)) return 0;

  TemenReplEnv env = {
      repl_globals, repl_global_lens, repl_nglobals, repl_structs, repl_nstructs,
      repl_global_ht, repl_global_ht_cap ? repl_global_ht_cap - 1 : 0,
      repl_externs, repl_nexterns,
  };
  IrModule *m = temen_codegen_repl(parse.nodes, parse.count, &env, ln->err, sizeof ln->err);
  if (!m) { ln->why = ln->err[0] ? ln->err : "repl-eval: the line does not compile"; return 0; }
  irb_set_memory(m, (uint8_t)l);
  ln->leaf = irb_module_is_leaf(m);
  size_t len = 0;
  uint8_t *bytes = irb_to_encoded(m, &len);
  irb_module_free(m);
  if (!bytes) { ln->why = "repl-eval: the unit does not encode"; return 0; }

  /* A unit that names its own functions takes a slot for each as it compiles, and its install takes
   * one more: on a full table or code quota, free unreachable units, compact dead JIT code, and
   * retry (#215, #260). */
  long code = __vm_jit_compile_linked(bytes, (long)len, repl_symtab, (long)repl_symtab_len);
  if (code < 0) {
    int freed = repl_reclaim();
    long compacted = (freed > 0 || repl_uninstalled_since_compact > 0) ? __vm_jit_compact() : 0;
    if (compacted > 0) repl_uninstalled_since_compact = 0;
    if (freed > 0 || compacted > 0)
      code = __vm_jit_compile_linked(bytes, (long)len, repl_symtab, (long)repl_symtab_len);
  }
  free(bytes);
  if (code < 0) { ln->why = "repl-eval: the Jit capability refused the unit"; return 0; }
  ln->slot = __vm_jit_install(code);
  if (ln->slot < 0) {
    int freed = repl_reclaim();
    long compacted = (freed > 0 || repl_uninstalled_since_compact > 0) ? __vm_jit_compact() : 0;
    if (compacted > 0) repl_uninstalled_since_compact = 0;
    if (freed > 0 || compacted > 0) ln->slot = __vm_jit_install(code);
  }
  /* The installed unit lives on in its slot. Its handle is a capability, which the line never
   * needs again, and the table holds 256 (temen §22): kept, they would end a session at about
   * that many lines. */
  (void)__vm_jit_release(code);
  if (ln->slot < 0) { ln->why = "repl-eval: no slot to install the unit in"; return 0; }
  if (!repl_note(parse.nodes, parse.count)) {
    (void)__vm_jit_uninstall(ln->slot);
    repl_uninstalled_since_compact++;
    ln->slot = 0;
    ln->why = "repl-eval: out of memory recording definitions";
    return 0;
  }
  if (!ln->leaf) ln->unit = repl_unit_new(ln->slot);
  return 0;
}

static __attribute__((aligned(16))) char repl_stack[2u << 20];
static int repl_compiling;   /* repl_stack's one user: a line compiles at a time */

extern void jacl_task_set_budgets(int64_t fuel, int64_t mem, int64_t *prev_fuel, int64_t *prev_mem);
extern void jacl_task_set_repl_unit(int32_t unit, void (*on_cancel)(int32_t));
extern int  jacl_task_is_ending(void);
extern void jacl_ctl_point(void);

static void repl_unit_release_cb(int32_t unit) {
  if (unit > 0 && (uint32_t)unit <= repl_units_cap)
    (void)__vm_atomic_add32(&repl_units[unit - 1].running, -1);
}

/* `src` is a string (runtime/interpcap.c checks). `fuel` / `mem` <= 0 mean unlimited. */
JaclVal jacl_repl_eval_budget_impl(JaclVal src, int64_t fuel, int64_t mem) {
  uint32_t slen = jacl_str_len(src);
  ReplLine ln = {0};
  ln.src = (char *)arena_alloc(&ln.arena, (size_t)slen + 1);   /* the AST points into it */
  if (!ln.src) return repl_error("repl-eval: out of memory");
  jacl_str_bytes(src, ln.src, slen + 1);
  ln.src[slen] = 0;

  /* Snapshot the live ambient `$ctx` map's string keys so `typer_infer` sees every dynamic field
   * installed by the shell or enclosing `with-ctx` (#335). */
  JaclVal ckeys = jacl_map_keys_v(jacl_ctx_get());
  JaclVal nck_v = jacl_len(ckeys);
  uint32_t nck = (((nck_v >> 56) & 0x1Fu) == 2u) ? (uint32_t)(nck_v & 0xffffffffu) : 0u;
  if (nck > 0) {
    ln.ctx_keys = (const char **)arena_alloc(&ln.arena, (size_t)nck * sizeof *ln.ctx_keys);
    ln.ctx_key_lens = (uint32_t *)arena_alloc(&ln.arena, (size_t)nck * sizeof *ln.ctx_key_lens);
    if (ln.ctx_keys && ln.ctx_key_lens) {
      for (uint32_t i = 0; i < nck; i++) {
        JaclVal k = jacl_vec_get_at(ckeys, ((uint64_t)2u << 56) | (uint64_t)i);
        uint8_t tag = (uint8_t)((k >> 56) & 0x1Fu);
        if (tag != 4 && tag != 5) continue;
        uint32_t kl = jacl_str_len(k);
        char *kb = (char *)arena_alloc(&ln.arena, (size_t)kl + 1);
        if (!kb) break;
        jacl_str_bytes(k, kb, kl + 1);
        kb[kl] = 0;
        ln.ctx_keys[ln.nctx_keys] = kb;
        ln.ctx_key_lens[ln.nctx_keys] = kl;
        ln.nctx_keys++;
      }
    }
  }

  if (__vm_atomic_cas32(&repl_compiling, 0, 1) != 0) {
    arena_destroy(&ln.arena);
    return repl_error("repl-eval: another line is compiling");
  }
  long k = __vm_fiber_new(repl_compile, repl_stack);
  int done = 0;
  long r = __vm_fiber_resume(k, (long)(uintptr_t)&ln, &done);
  /* A macro's body allocates on this heap (#214), so a collection can stop the compile at a
   * safepoint, which suspends its fiber with 0. This task stops there in its stead, so the
   * collection scans both fibers (temen GC.md §3.1), and resumes the compile after. Nothing else
   * is passed on: a macro's body that waits leaves the line unfinished. */
  while (!done && r == 0) r = __vm_fiber_resume(k, __vm_fiber_suspend(0), &done);
  __vm_atomic_store32(&repl_compiling, 0);
  if (jacl_task_is_ending()) {
    if (!ln.keep) arena_destroy(&ln.arena);
    jacl_ctl_point();
  }
  const char *why = ln.why ? ln.why : ln.slot <= 0 ? "repl-eval: the compiler did not finish" : 0;
  JaclVal err = why ? repl_error(why) : 0;   /* `why` may lie in the line's arena */
  if (!ln.keep) arena_destroy(&ln.arena);
  if (why) return err;

  /* The entry has the guest ABI `(sp, unit) -> value`: called through a pointer, it runs on this
   * fiber, over this frame's data stack, so a line may await and park as the shell does.
   * Install the line's fuel/mem budgets and active unit handle so a fuel, call-depth, or OOM
   * abort ends only this task and still decrements repl_units[].running (#216, #217). */
  int64_t prev_fuel = -1, prev_mem = -1;
  if (ln.unit) jacl_task_set_repl_unit((int32_t)ln.unit, repl_unit_release_cb);
  jacl_task_set_budgets(fuel > 0 ? fuel : -1, mem > 0 ? mem : -1, &prev_fuel, &prev_mem);
  long (*line)(long) = (long (*)(long))(uintptr_t)ln.slot;
  JaclVal v = (JaclVal)line(ln.unit);
  jacl_task_set_budgets(prev_fuel, prev_mem, 0, 0);
  if (ln.unit) {
    jacl_task_set_repl_unit(0, 0);
    (void)__vm_atomic_add32(&repl_units[ln.unit - 1].running, -1);
  }
  if (ln.leaf) {
    (void)__vm_jit_uninstall(ln.slot);
    repl_uninstalled_since_compact++;
  }
  if (repl_uninstalled_since_compact >= REPL_COMPACT_WATERMARK) {
    if (__vm_jit_compact() > 0) repl_uninstalled_since_compact = 0;
  }
  return v;
}

JaclVal jacl_repl_eval_impl(JaclVal src) {
  return jacl_repl_eval_budget_impl(src, -1, -1);
}
