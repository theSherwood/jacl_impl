/*
 * JACL AST Node Types
 *
 * Defines the Abstract Syntax Tree node types produced by the parser.
 * All AstNode structs are arena-allocated — no individual free required.
 */

#ifndef AST_C
#define AST_C

#include <stdio.h>
#include <string.h>

/* -------------------------------------------------------------------------
 * AST Node Types
 * ------------------------------------------------------------------------- */

typedef enum {
  AST_COMMAND,       /* [cmd arg1 arg2] or bare command */
  AST_LIT_INT,       /* integer literal: 42, 0xFF, 0b1010 */
  AST_LIT_FLOAT,     /* float literal: 3.14 */
  AST_LIT_STRING,    /* string literal: "hello" or bare word */
  AST_VAR_REF,       /* variable reference: $name */
  AST_BLOCK,         /* code block: { cmd1; cmd2 } */
  AST_INTERP_STRING, /* interpolated string: "hello $name" */
  AST_USE,           /* use "path" binding OR use "path" {name1, name2} */
  AST_DEFSTRUCT,     /* defstruct Name [field :type] ... */
  AST_DEFMACRO,      /* defmacro name {params} {body} */
  AST_QUOTE,         /* quote <expr> — unevaluated syntax */
  AST_SYNTAX_QUOTE,  /* syntax-quote <expr> — template with unquote holes */
  AST_UNQUOTE,       /* ~<expr> inside syntax-quote */
  AST_UNQUOTE_SPLICING, /* ~@<expr> inside syntax-quote */
  AST_BREAK,         /* break or break $value */
  AST_CONTINUE,      /* continue */
  AST_RETURN,        /* return or return $value */
  AST_DESTRUCTURE_VEC, /* [a b c] positional destructuring pattern */
  AST_DESTRUCTURE_NAMED, /* {x, y} named struct/map destructuring pattern */
  AST_SPREAD,        /* ..expr spread in command args */
  AST_SHELL_CMD,     /* !cmd args... external shell command */
  AST_CTX_DECL,      /* ctx [mut] Type name = default_expr */
  AST_ERROR,         /* parse error with recovery */
  AST_DEFSCHEMA      /* schema Name {fields} / [sum {variants}] / Type (#371) */
} AstNodeType;

/* -------------------------------------------------------------------------
 * HeadId — interned identifier for well-known command head names.
 *
 * Most AST_COMMAND nodes have a head whose value is a fixed bare word
 * ("yield", "def", "+", "vec-get", ...). The compiler and several AST
 * walkers dispatch on those names via repeated `memcmp` chains. Stamping
 * `head_id` once at construction lets every consumer dispatch by integer
 * compare instead.
 *
 * HEAD_NONE is the catch-all: head is not AST_LIT_STRING (e.g. AST_VAR_REF
 * for `[$f x]`), or is a string outside this table (a user-defined call).
 * Any caller still needing the exact string can read it from the head node.
 * ------------------------------------------------------------------------- */

typedef enum {
  HEAD_NONE = 0,

  /* Operators */
  HEAD_PLUS, HEAD_MINUS, HEAD_STAR, HEAD_SLASH, HEAD_PERCENT,
  /* Wrapping arithmetic: `+%` `-%` `*%` wrap modulo the operand width instead of
   * promoting (dynamic) or erroring (typed) on overflow. See docs/TEMEN_NUMERICS.md. */
  HEAD_PLUS_PCT, HEAD_MINUS_PCT, HEAD_STAR_PCT,
  HEAD_LT, HEAD_GT, HEAD_LE, HEAD_GE, HEAD_EQ_EQ, HEAD_BANG_EQ,
  HEAD_PIPE, HEAD_PIPE_PIPE, HEAD_AMP_AMP, HEAD_TILDE,
  HEAD_RANGE, HEAD_RANGE_INCLUSIVE,
  HEAD_DOT, HEAD_QDOT,

  /* Bindings & defs */
  HEAD_DEF, HEAD_MUT, HEAD_SET, HEAD_PROC,
  HEAD_DEFSTRUCT, HEAD_DEFMACRO,

  /* Control flow */
  HEAD_IF, HEAD_WHILE, HEAD_FOR,
  HEAD_BREAK, HEAD_CONTINUE, HEAD_RETURN,
  HEAD_TRY, HEAD_WITH_CTX, HEAD_MATCH,

  /* Concurrency / suspension */
  HEAD_YIELD, HEAD_AWAIT, HEAD_SPAWN, HEAD_PARALLEL, HEAD_RACE, HEAD_SLEEP,

  /* Vec ops */
  HEAD_VEC,
  HEAD_VEC_GET, HEAD_VEC_LEN, HEAD_VEC_PUSH, HEAD_VEC_SET,
  HEAD_VEC_CONCAT, HEAD_VEC_SLICE,

  /* Arr ops (mutable [Arr T]; see ARR_DESIGN.md) */
  HEAD_ARR,
  HEAD_ARR_GET, HEAD_ARR_SET, HEAD_ARR_PUSH, HEAD_ARR_POP, HEAD_ARR_LEN,

  /* Map ops */
  HEAD_MAP,
  HEAD_MAP_GET, HEAD_MAP_HAS, HEAD_MAP_LEN, HEAD_MAP_SET,
  HEAD_MAP_REMOVE, HEAD_MAP_KEYS, HEAD_MAP_VALS,

  /* Builtins */
  HEAD_PRINT, HEAD_LENGTH, HEAD_BYTE_LENGTH,
  HEAD_INDEX, HEAD_SLICE, HEAD_CONCAT,
  HEAD_HASH, HEAD_TO_STRING, HEAD_TRANSFORM, HEAD_FILTER,

  /* Errors */
  HEAD_ERROR, HEAD_ERROR_Q, HEAD_ERROR_VAL, HEAD_STACK_TRACE, HEAD_PANIC,
  HEAD_ASSERT_TYPE,  /* compile-time static type check; emits no runtime code */

  /* Boxes / atoms / coercion */
  HEAD_BOX, HEAD_BOX_Q, HEAD_ATOM, HEAD_ATOM_Q, HEAD_FUTURE_Q,
  HEAD_DEREF, HEAD_UNBOX, HEAD_RESET, HEAD_SWAP, HEAD_TO,
  HEAD_WATCH, HEAD_UNWATCH,

  /* Typed pointers (Stage 5a/5b/5c) */
  HEAD_PTR_CAST, HEAD_PTR_ADDR, HEAD_PTR_DEREF,
  HEAD_PTR_OFFSET, HEAD_PTR_DIFF,
  HEAD_ADDR,  /* [addr $p->field->...] — takes the address of a chain leaf */
  HEAD_PTR_NULL,  /* [ptr-null [Ptr T]] — typed null pointer literal */

  /* Buffer ops (Stage 6 — see BUFFER_DESIGN.md) */
  HEAD_BUF_LEN,
  HEAD_BUF_GET,
  HEAD_BUF_SET,
  HEAD_BUF_UGET,  /* buf-unchecked-get — bounds-check-elided escape hatch */
  HEAD_BUF_USET,  /* buf-unchecked-set — bounds-check-elided escape hatch */

  /* Native fn declaration with typed signature (Stage 5a) */
  HEAD_EXTERN,

  /* Streams / async / shell */
  HEAD_STREAM_NEXT, HEAD_COLLECT, HEAD_COUNT, HEAD_TAKE,
  HEAD_FIRST, HEAD_LINES, HEAD_EXEC, HEAD_SIGNAL, HEAD_CANCEL,
  HEAD_READ_FILE, HEAD_WRITE_FILE, HEAD_APPEND_FILE,

  /* Quote / syntax / macros */
  HEAD_QUOTE, HEAD_SYNTAX_QUOTE, HEAD_INTERPRET, HEAD_INTERPRET_PRELUDE,
  HEAD_SYNTAX_KIND, HEAD_SYNTAX_DATUM, HEAD_SYNTAX_HEAD,
  HEAD_SYNTAX_ARGS, HEAD_SYNTAX_COMMANDS, HEAD_SYNTAX_POS,
  HEAD_SYNTAX_STR, HEAD_MAKE_SYNTAX, HEAD_SYNTAX_ERROR,

  /* File-system surface growth (docs/TEMEN_FS_DESIGN.md phase 4) */
  HEAD_DELETE_FILE, HEAD_FILE_EXISTS, HEAD_LIST_DIR,

  /* Byte channels (docs/UNIR_CHANNELS.md) */
  HEAD_CHANNEL, HEAD_READ, HEAD_WRITE, HEAD_CLOSE,

  /* Pipeline stages (docs/UNIR_PIPELINES.md) */
  HEAD_STDIN, HEAD_STDOUT, HEAD_STDERR, HEAD_ARGS, HEAD_EMIT,

  /* Job control on Futures (docs/UNIR_PIPELINES.md); `cancel` is HEAD_CANCEL */
  HEAD_SUSPEND, HEAD_RESUME, HEAD_DONE_Q, HEAD_CLOCK, HEAD_ENTROPY,

  /* The environment a vat's children are spawned with (docs/CTX_ENV.md) */
  HEAD_WITH_ENV,

  /* Services (docs/UNIR_SERVICES.md) */
  HEAD_SERVICE, HEAD_SERVICE_CALL, HEAD_SERVICE_EVENT, HEAD_SERVICE_SEND,

  /* The transcript (runtime/transcript_unir.c; theSherwood/unir decision 117) */
  HEAD_SCHEMA, HEAD_TRANSCRIPT, HEAD_TRANSCRIPT_LINE, HEAD_TRANSCRIPT_BLOCK,
  HEAD_TRANSCRIPT_OUTPUT, HEAD_TRANSCRIPT_PUSH, HEAD_TRANSCRIPT_WRITE, HEAD_TRANSCRIPT_END,
  HEAD_TRANSCRIPT_FLUSH, HEAD_TRANSCRIPT_JOB, HEAD_TRANSCRIPT_JOB_END, HEAD_TRANSCRIPT_PICK,

  /* What a shell starts beside its transcript (runtime/transcript_unir.c; theSherwood/unir#172) */
  HEAD_HANDLER_OPEN, HEAD_LEGACY_JOB,

  /* A REPL line, compiled and run in the shell's own domain (runtime/interpcap.c; jacl_impl#204) */
  HEAD_REPL_EVAL,

  /* A byte buffer as a string */
  HEAD_BUF_STRING,

  /* A line of the host's stdin */
  HEAD_READ_LINE,
  HEAD_TRY_READ_LINE,

  /* A file's size and kind (docs/TEMEN_FS_DESIGN.md; jacl_impl#244) */
  HEAD_FILE_INFO,

  /* One entry of a service's schema, for a transcript block (theSherwood/unir decision #282.5) */
  HEAD_SERVICE_SCHEMA,

  /* A replica's home, carried for a sync held elsewhere, and a job's one wait
   * (runtime/job_unir.c; jacl_impl#295) */
  HEAD_HOME, HEAD_HOME_LIMITS, HEAD_HOME_PUT, HEAD_HOME_NEXT, HEAD_HOME_ENDED, HEAD_JOB_WAIT,
  /* A full-screen job's region, and the shell's job that draws its own (jacl_impl#295) */
  HEAD_REGION, HEAD_REGION_PRESENT, HEAD_REGION_NEXT, HEAD_REGION_CLOSE, HEAD_FULL_SCREEN,

  /* Capability namespace reflection via Temen CAP_SELF LIST/LABEL (jacl_impl#304) */
  HEAD_CAPS, HEAD_BINS, HEAD_CAP_LABEL,

  /* Host-embedded JACL engine builtins (runtime/embedcap.c; jacl_impl#309) */
  HEAD_EMBED_REQ, HEAD_EMBED_REPLY, HEAD_HOST_CALL,

  /* Multiplexed streams (unir-stream::MuxCore, jacl_impl#308) */
  HEAD_MUX, HEAD_MUX_STREAM, HEAD_MUX_ACCEPT, HEAD_MUX_SEND,
  HEAD_MUX_RECV, HEAD_MUX_FINISH, HEAD_MUX_RESET, HEAD_MUX_CLOSE,
  /* Stream-FS store protocol (unir#218, unir#768) */
  HEAD_STREAM_FS, HEAD_STREAM_FS_CALL,
  /* Endowed host directory & typed unir_conn / unir_rpc builtins (jacl_impl#378, unir#769, unir#803) */
  HEAD_MOUNT_STAT, HEAD_MOUNT_LIST, HEAD_MOUNT_READ,
  HEAD_CONN_CONNECT, HEAD_CONN_SERVE, HEAD_CONN_SEND, HEAD_CONN_RECV, HEAD_CONN_CLOSE,
  HEAD_RPC_CONNECT, HEAD_RPC_SERVE, HEAD_RPC_SEND, HEAD_RPC_RECV, HEAD_RPC_CALL,
  HEAD_RPC_QUEUED, HEAD_RPC_CLOSE,

  /* Shell line editor, completion, and overlays (jacl_impl#231, #232) */
  HEAD_TYPEOF,
  HEAD_TRANSCRIPT_LINE_FULL, HEAD_TRANSCRIPT_OVERLAY, HEAD_TRANSCRIPT_JOB_BLOCK,
  HEAD_REPL_ANALYZE, HEAD_REPL_ENV, HEAD_ANALYZE_CAPS,

  /* Unir immediate-mode TUI builtins (runtime/tui_unir.c; jacl_impl#233) */
  HEAD_TUI_NEW, HEAD_TUI_FREE, HEAD_TUI_EVENT, HEAD_TUI_PENDING,
  HEAD_TUI_BEGIN, HEAD_TUI_SPLIT, HEAD_TUI_PUT, HEAD_TUI_FILL,
  HEAD_TUI_TEXT, HEAD_TUI_LIST, HEAD_TUI_TABLE, HEAD_TUI_INPUT,
  HEAD_TUI_PASSWORD, HEAD_TUI_BUTTON, HEAD_TUI_KEY, HEAD_TUI_PRESENT,

  /* Taint and secret flag producers, predicates, and declassifiers (jacl_impl#124) */
  HEAD_SET_TAINT, HEAD_CLEAR_TAINT, HEAD_TAINTED_Q, HEAD_TAINT_ORIGIN,
  HEAD_SET_SECRET, HEAD_CLEAR_SECRET, HEAD_SECRET_Q, HEAD_SECRET_ORIGIN,

  /* String search, split, replace, and prefix/suffix predicates (jacl_impl#261) */
  HEAD_STR_FIND, HEAD_SPLIT, HEAD_REPLACE, HEAD_STARTS_WITH, HEAD_ENDS_WITH,

  /* Type System v2 C-ABI layout, slices, and Unir schema interop (#337, #340, #210, #371) */
  HEAD_SIZEOF, HEAD_ALIGNOF,
  HEAD_AS_SLICE, HEAD_SLICE_LEN, HEAD_SLICE_GET, HEAD_SLICE_SET,
  HEAD_OUTPUT, HEAD_FRAME_VIEW,
  HEAD_SCHEMA_OF, HEAD_SCHEMA_DESC,
  HEAD_SCHEMA_INFO, HEAD_CAP_P,

  /* Portable closures, pinned module resolver, query pushdown, and isolated eval (#374, #375, #386) */
  HEAD_PORTABLE, HEAD_RUN_PORTABLE, HEAD_QUERY_IR,
  HEAD_RESOLVE_PIN, HEAD_USE_PIN, HEAD_ISOLATED,

  /* Exact fixed-point Decimal64(S) and Decimal128(S) (#387) */
  HEAD_DECIMAL, HEAD_DECIMAL64, HEAD_DECIMAL128, HEAD_DECIMAL_Q,
  HEAD_DEC_SCALE, HEAD_DEC_WIDTH, HEAD_DEC_UNSCALED, HEAD_DEC_BYTES,
  HEAD_DEC_ADD, HEAD_DEC_SUB, HEAD_DEC_MUL, HEAD_DEC_DIV, HEAD_DEC_CMP,

  /* Differential Dataflow PIC runtime & declarative compositions/logic/solve (#395) */
  HEAD_DD_SCOPE, HEAD_DD_CLOSE, HEAD_DD_INPUT, HEAD_DD_INPUT_SUMMARY,
  HEAD_DD_PUSH, HEAD_DD_ARRANGE, HEAD_DD_PROJECT, HEAD_DD_DISTINCT,
  HEAD_DD_CONCAT, HEAD_DD_JOIN, HEAD_DD_ANTIJOIN, HEAD_DD_ITERATE,
  HEAD_DD_REDUCE, HEAD_DD_SINK_MAP, HEAD_DD_SINK_PINMAP,
  HEAD_DD_SINK_ANNOTATIONS, HEAD_DD_SINK_FORBID, HEAD_DD_STEP,
  HEAD_DD_POLL, HEAD_DD_CURSOR, HEAD_DD_PINMAP_ROW,
  HEAD_DD_ROW_VIEW, HEAD_DD_SCHEMA_FIELDS,
  HEAD_COMPOSITION, HEAD_LOGIC, HEAD_QUERY_AT, HEAD_WHY, HEAD_WHAT_IF,
  HEAD_SOLVE, HEAD_COMPILE_DD_NODE,

  HEAD_ID_COUNT  /* sentinel; must fit in uint16_t */
} HeadId;

/* Map a bare-word head string to its HeadId, or HEAD_NONE if not in the
 * well-known set. Dispatched by length to keep the hot path branch-light. */
static HeadId ast__head_id_for(const char* s, uint32_t len) {
  if (!s || len == 0 || len > 20) return HEAD_NONE;
  switch (len) {
    case 1:
      switch (s[0]) {
        case '+': return HEAD_PLUS;
        case '-': return HEAD_MINUS;
        case '*': return HEAD_STAR;
        case '/': return HEAD_SLASH;
        case '%': return HEAD_PERCENT;
        case '<': return HEAD_LT;
        case '>': return HEAD_GT;
        case '|': return HEAD_PIPE;
        case '~': return HEAD_TILDE;
        case '.': return HEAD_DOT;
      }
      return HEAD_NONE;
    case 2:
      if (s[0] == '=' && s[1] == '=') return HEAD_EQ_EQ;
      if (s[0] == '!' && s[1] == '=') return HEAD_BANG_EQ;
      if (s[0] == '<' && s[1] == '=') return HEAD_LE;
      if (s[0] == '>' && s[1] == '=') return HEAD_GE;
      if (s[0] == '|' && s[1] == '|') return HEAD_PIPE_PIPE;
      if (s[0] == '&' && s[1] == '&') return HEAD_AMP_AMP;
      if (s[0] == '?' && s[1] == '.') return HEAD_QDOT;
      if (s[1] == '%') {                      /* wrapping arithmetic */
        if (s[0] == '+') return HEAD_PLUS_PCT;
        if (s[0] == '-') return HEAD_MINUS_PCT;
        if (s[0] == '*') return HEAD_STAR_PCT;
      }
      if (s[0] == 'i' && s[1] == 'f') return HEAD_IF;
      if (s[0] == 't' && s[1] == 'o') return HEAD_TO;
      return HEAD_NONE;
    case 3:
      if (memcmp(s, "def", 3) == 0) return HEAD_DEF;
      if (memcmp(s, "mut", 3) == 0) return HEAD_MUT;
      if (memcmp(s, "set", 3) == 0) return HEAD_SET;
      if (memcmp(s, "for", 3) == 0) return HEAD_FOR;
      if (memcmp(s, "try", 3) == 0) return HEAD_TRY;
      if (memcmp(s, "vec", 3) == 0) return HEAD_VEC;
      if (memcmp(s, "arr", 3) == 0) return HEAD_ARR;
      if (memcmp(s, "map", 3) == 0) return HEAD_MAP;
      if (memcmp(s, "box", 3) == 0) return HEAD_BOX;
      if (memcmp(s, "mux", 3) == 0) return HEAD_MUX;
      if (memcmp(s, "why", 3) == 0) return HEAD_WHY;
      return HEAD_NONE;
    case 4:
      if (memcmp(s, "proc", 4) == 0) return HEAD_PROC;
      if (memcmp(s, "atom", 4) == 0) return HEAD_ATOM;
      if (memcmp(s, "box?", 4) == 0) return HEAD_BOX_Q;
      if (memcmp(s, "race", 4) == 0) return HEAD_RACE;
      if (memcmp(s, "exec", 4) == 0) return HEAD_EXEC;
      if (memcmp(s, "take", 4) == 0) return HEAD_TAKE;
      if (memcmp(s, "hash", 4) == 0) return HEAD_HASH;
      if (memcmp(s, "swap", 4) == 0) return HEAD_SWAP;
      if (memcmp(s, "addr", 4) == 0) return HEAD_ADDR;
      if (memcmp(s, "read", 4) == 0) return HEAD_READ;
      if (memcmp(s, "args", 4) == 0) return HEAD_ARGS;
      if (memcmp(s, "emit", 4) == 0) return HEAD_EMIT;
      if (memcmp(s, "home", 4) == 0) return HEAD_HOME;
      if (memcmp(s, "caps", 4) == 0) return HEAD_CAPS;
      if (memcmp(s, "bins", 4) == 0) return HEAD_BINS;
      if (memcmp(s, "find", 4) == 0) return HEAD_STR_FIND;
      if (memcmp(s, "cap?", 4) == 0) return HEAD_CAP_P;
      return HEAD_NONE;
    case 5:
      if (memcmp(s, "while", 5) == 0) return HEAD_WHILE;
      if (memcmp(s, "yield", 5) == 0) return HEAD_YIELD;
      if (memcmp(s, "await", 5) == 0) return HEAD_AWAIT;
      if (memcmp(s, "spawn", 5) == 0) return HEAD_SPAWN;
      if (memcmp(s, "sleep", 5) == 0) return HEAD_SLEEP;
      if (memcmp(s, "match", 5) == 0) return HEAD_MATCH;
      if (memcmp(s, "break", 5) == 0) return HEAD_BREAK;
      if (memcmp(s, "print", 5) == 0) return HEAD_PRINT;
      if (memcmp(s, "slice", 5) == 0) return HEAD_SLICE;
      if (memcmp(s, "index", 5) == 0) return HEAD_INDEX;
      if (memcmp(s, "split", 5) == 0) return HEAD_SPLIT;
      if (memcmp(s, "error", 5) == 0) return HEAD_ERROR;
      if (memcmp(s, "atom?", 5) == 0) return HEAD_ATOM_Q;
      if (memcmp(s, "done?", 5) == 0) return HEAD_DONE_Q;
      if (memcmp(s, "clock", 5) == 0) return HEAD_CLOCK;
      if (memcmp(s, "watch", 5) == 0) return HEAD_WATCH;
      if (memcmp(s, "deref", 5) == 0) return HEAD_DEREF;
      if (memcmp(s, "write", 5) == 0) return HEAD_WRITE;
      if (memcmp(s, "close", 5) == 0) return HEAD_CLOSE;
      if (memcmp(s, "stdin", 5) == 0) return HEAD_STDIN;
      if (memcmp(s, "unbox", 5) == 0) return HEAD_UNBOX;
      if (memcmp(s, "reset", 5) == 0) return HEAD_RESET;
      if (memcmp(s, "first", 5) == 0) return HEAD_FIRST;
      if (memcmp(s, "lines", 5) == 0) return HEAD_LINES;
      if (memcmp(s, "count", 5) == 0) return HEAD_COUNT;
      if (memcmp(s, "quote", 5) == 0) return HEAD_QUOTE;
      if (memcmp(s, "panic", 5) == 0) return HEAD_PANIC;
      if (memcmp(s, "range", 5) == 0) return HEAD_RANGE;
      if (memcmp(s, "logic", 5) == 0) return HEAD_LOGIC;
      if (memcmp(s, "solve", 5) == 0) return HEAD_SOLVE;
      return HEAD_NONE;
    case 6:
      if (memcmp(s, "schema", 6) == 0) return HEAD_SCHEMA;
      if (memcmp(s, "stdout", 6) == 0) return HEAD_STDOUT;
      if (memcmp(s, "stderr", 6) == 0) return HEAD_STDERR;
      if (memcmp(s, "return", 6) == 0) return HEAD_RETURN;
      if (memcmp(s, "filter", 6) == 0) return HEAD_FILTER;
      if (memcmp(s, "concat", 6) == 0) return HEAD_CONCAT;
      if (memcmp(s, "length", 6) == 0) return HEAD_LENGTH;
      if (memcmp(s, "error?", 6) == 0) return HEAD_ERROR_Q;
      if (memcmp(s, "signal", 6) == 0) return HEAD_SIGNAL;
      if (memcmp(s, "cancel", 6) == 0) return HEAD_CANCEL;
      if (memcmp(s, "resume", 6) == 0) return HEAD_RESUME;
      if (memcmp(s, "extern", 6) == 0) return HEAD_EXTERN;
      if (memcmp(s, "region", 6) == 0) return HEAD_REGION;
      if (memcmp(s, "typeof", 6) == 0) return HEAD_TYPEOF;
      if (memcmp(s, "sizeof", 6) == 0) return HEAD_SIZEOF;
      if (memcmp(s, "output", 6) == 0) return HEAD_OUTPUT;
      return HEAD_NONE;
    case 7:
      if (memcmp(s, "unwatch", 7) == 0) return HEAD_UNWATCH;
      if (memcmp(s, "suspend", 7) == 0) return HEAD_SUSPEND;
      if (memcmp(s, "channel", 7) == 0) return HEAD_CHANNEL;
      if (memcmp(s, "entropy", 7) == 0) return HEAD_ENTROPY;
      if (memcmp(s, "service", 7) == 0) return HEAD_SERVICE;
      if (memcmp(s, "vec-get", 7) == 0) return HEAD_VEC_GET;
      if (memcmp(s, "vec-len", 7) == 0) return HEAD_VEC_LEN;
      if (memcmp(s, "arr-get", 7) == 0) return HEAD_ARR_GET;
      if (memcmp(s, "arr-set", 7) == 0) return HEAD_ARR_SET;
      if (memcmp(s, "arr-pop", 7) == 0) return HEAD_ARR_POP;
      if (memcmp(s, "arr-len", 7) == 0) return HEAD_ARR_LEN;
      if (memcmp(s, "buf-len", 7) == 0) return HEAD_BUF_LEN;
      if (memcmp(s, "buf-get", 7) == 0) return HEAD_BUF_GET;
      if (memcmp(s, "buf-set", 7) == 0) return HEAD_BUF_SET;
      if (memcmp(s, "vec-set", 7) == 0) return HEAD_VEC_SET;
      if (memcmp(s, "map-get", 7) == 0) return HEAD_MAP_GET;
      if (memcmp(s, "map-has", 7) == 0) return HEAD_MAP_HAS;
      if (memcmp(s, "map-len", 7) == 0) return HEAD_MAP_LEN;
      if (memcmp(s, "map-set", 7) == 0) return HEAD_MAP_SET;
      if (memcmp(s, "future?", 7) == 0) return HEAD_FUTURE_Q;
      if (memcmp(s, "collect", 7) == 0) return HEAD_COLLECT;
      if (memcmp(s, "replace", 7) == 0) return HEAD_REPLACE;
      if (memcmp(s, "tui-new", 7) == 0) return HEAD_TUI_NEW;
      if (memcmp(s, "tui-put", 7) == 0) return HEAD_TUI_PUT;
      if (memcmp(s, "tui-key", 7) == 0) return HEAD_TUI_KEY;
      if (memcmp(s, "secret?", 7) == 0) return HEAD_SECRET_Q;
      if (memcmp(s, "alignof", 7) == 0) return HEAD_ALIGNOF;
      if (memcmp(s, "use-pin", 7) == 0) return HEAD_USE_PIN;
      if (memcmp(s, "decimal", 7) == 0) return HEAD_DECIMAL;
      if (memcmp(s, "dec-add", 7) == 0) return HEAD_DEC_ADD;
      if (memcmp(s, "dec-sub", 7) == 0) return HEAD_DEC_SUB;
      if (memcmp(s, "dec-mul", 7) == 0) return HEAD_DEC_MUL;
      if (memcmp(s, "dec-div", 7) == 0) return HEAD_DEC_DIV;
      if (memcmp(s, "dec-cmp", 7) == 0) return HEAD_DEC_CMP;
      if (memcmp(s, "dd-push", 7) == 0) return HEAD_DD_PUSH;
      if (memcmp(s, "dd-join", 7) == 0) return HEAD_DD_JOIN;
      if (memcmp(s, "dd-step", 7) == 0) return HEAD_DD_STEP;
      if (memcmp(s, "dd-poll", 7) == 0) return HEAD_DD_POLL;
      if (memcmp(s, "what-if", 7) == 0) return HEAD_WHAT_IF;
      return HEAD_NONE;
    case 8:
      if (memcmp(s, "continue", 8) == 0) return HEAD_CONTINUE;
      if (memcmp(s, "with-ctx", 8) == 0) return HEAD_WITH_CTX;
      if (memcmp(s, "with-env", 8) == 0) return HEAD_WITH_ENV;
      if (memcmp(s, "parallel", 8) == 0) return HEAD_PARALLEL;
      if (memcmp(s, "vec-push", 8) == 0) return HEAD_VEC_PUSH;
      if (memcmp(s, "arr-push", 8) == 0) return HEAD_ARR_PUSH;
      if (memcmp(s, "map-keys", 8) == 0) return HEAD_MAP_KEYS;
      if (memcmp(s, "map-vals", 8) == 0) return HEAD_MAP_VALS;
      if (memcmp(s, "defmacro", 8) == 0) return HEAD_DEFMACRO;
      if (memcmp(s, "ptr-cast", 8) == 0) return HEAD_PTR_CAST;
      if (memcmp(s, "ptr-addr", 8) == 0) return HEAD_PTR_ADDR;
      if (memcmp(s, "ptr-diff", 8) == 0) return HEAD_PTR_DIFF;
      if (memcmp(s, "ptr-null", 8) == 0) return HEAD_PTR_NULL;
      if (memcmp(s, "list-dir", 8) == 0) return HEAD_LIST_DIR;
      if (memcmp(s, "home-put", 8) == 0) return HEAD_HOME_PUT;
      if (memcmp(s, "job-wait", 8) == 0) return HEAD_JOB_WAIT;
      if (memcmp(s, "mux-send", 8) == 0) return HEAD_MUX_SEND;
      if (memcmp(s, "mux-recv", 8) == 0) return HEAD_MUX_RECV;
      if (memcmp(s, "repl-env", 8) == 0) return HEAD_REPL_ENV;
      if (memcmp(s, "tui-free", 8) == 0) return HEAD_TUI_FREE;
      if (memcmp(s, "tui-fill", 8) == 0) return HEAD_TUI_FILL;
      if (memcmp(s, "tui-text", 8) == 0) return HEAD_TUI_TEXT;
      if (memcmp(s, "tui-list", 8) == 0) return HEAD_TUI_LIST;
      if (memcmp(s, "tainted?", 8) == 0) return HEAD_TAINTED_Q;
      if (memcmp(s, "as-slice", 8) == 0) return HEAD_AS_SLICE;
      if (memcmp(s, "portable", 8) == 0) return HEAD_PORTABLE;
      if (memcmp(s, "query-ir", 8) == 0) return HEAD_QUERY_IR;
      if (memcmp(s, "isolated", 8) == 0) return HEAD_ISOLATED;
      if (memcmp(s, "decimal?", 8) == 0) return HEAD_DECIMAL_Q;
      if (memcmp(s, "rpc-send", 8) == 0) return HEAD_RPC_SEND;
      if (memcmp(s, "rpc-recv", 8) == 0) return HEAD_RPC_RECV;
      if (memcmp(s, "rpc-call", 8) == 0) return HEAD_RPC_CALL;
      if (memcmp(s, "dd-scope", 8) == 0) return HEAD_DD_SCOPE;
      if (memcmp(s, "dd-close", 8) == 0) return HEAD_DD_CLOSE;
      if (memcmp(s, "dd-input", 8) == 0) return HEAD_DD_INPUT;
      if (memcmp(s, "query-at", 8) == 0) return HEAD_QUERY_AT;
      return HEAD_NONE;
    case 9:
      if (memcmp(s, "transform", 9) == 0) return HEAD_TRANSFORM;
      if (memcmp(s, "to-string", 9) == 0) return HEAD_TO_STRING;
      if (memcmp(s, "vec-slice", 9) == 0) return HEAD_VEC_SLICE;
      if (memcmp(s, "error-val", 9) == 0) return HEAD_ERROR_VAL;
      if (memcmp(s, "interpret", 9) == 0) return HEAD_INTERPRET;
      if (memcmp(s, "repl-eval", 9) == 0) return HEAD_REPL_EVAL;
      if (memcmp(s, "defstruct", 9) == 0) return HEAD_DEFSTRUCT;
      if (memcmp(s, "ptr-deref", 9) == 0) return HEAD_PTR_DEREF;
      if (memcmp(s, "read-file", 9) == 0) return HEAD_READ_FILE;
      if (memcmp(s, "read-line", 9) == 0) return HEAD_READ_LINE;
      if (memcmp(s, "file-info", 9) == 0) return HEAD_FILE_INFO;
      if (memcmp(s, "home-next", 9) == 0) return HEAD_HOME_NEXT;
      if (memcmp(s, "cap-label", 9) == 0) return HEAD_CAP_LABEL;
      if (memcmp(s, "embed-req", 9) == 0) return HEAD_EMBED_REQ;
      if (memcmp(s, "host-call", 9) == 0) return HEAD_HOST_CALL;
      if (memcmp(s, "mux-reset", 9) == 0) return HEAD_MUX_RESET;
      if (memcmp(s, "mux-close", 9) == 0) return HEAD_MUX_CLOSE;
      if (memcmp(s, "stream-fs", 9) == 0) return HEAD_STREAM_FS;
      if (memcmp(s, "tui-event", 9) == 0) return HEAD_TUI_EVENT;
      if (memcmp(s, "tui-begin", 9) == 0) return HEAD_TUI_BEGIN;
      if (memcmp(s, "tui-split", 9) == 0) return HEAD_TUI_SPLIT;
      if (memcmp(s, "tui-table", 9) == 0) return HEAD_TUI_TABLE;
      if (memcmp(s, "tui-input", 9) == 0) return HEAD_TUI_INPUT;
      if (memcmp(s, "set-taint", 9) == 0) return HEAD_SET_TAINT;
      if (memcmp(s, "slice-len", 9) == 0) return HEAD_SLICE_LEN;
      if (memcmp(s, "slice-get", 9) == 0) return HEAD_SLICE_GET;
      if (memcmp(s, "slice-set", 9) == 0) return HEAD_SLICE_SET;
      if (memcmp(s, "schema-of", 9) == 0) return HEAD_SCHEMA_OF;
      if (memcmp(s, "conn-send", 9) == 0) return HEAD_CONN_SEND;
      if (memcmp(s, "conn-recv", 9) == 0) return HEAD_CONN_RECV;
      if (memcmp(s, "rpc-serve", 9) == 0) return HEAD_RPC_SERVE;
      if (memcmp(s, "rpc-close", 9) == 0) return HEAD_RPC_CLOSE;
      if (memcmp(s, "decimal64", 9) == 0) return HEAD_DECIMAL64;
      if (memcmp(s, "dec-scale", 9) == 0) return HEAD_DEC_SCALE;
      if (memcmp(s, "dec-width", 9) == 0) return HEAD_DEC_WIDTH;
      if (memcmp(s, "dec-bytes", 9) == 0) return HEAD_DEC_BYTES;
      if (memcmp(s, "dd-concat", 9) == 0) return HEAD_DD_CONCAT;
      if (memcmp(s, "dd-reduce", 9) == 0) return HEAD_DD_REDUCE;
      if (memcmp(s, "dd-cursor", 9) == 0) return HEAD_DD_CURSOR;
      return HEAD_NONE;
    case 10:
      if (memcmp(s, "transcript", 10) == 0) return HEAD_TRANSCRIPT;
      if (memcmp(s, "vec-concat", 10) == 0) return HEAD_VEC_CONCAT;
      if (memcmp(s, "map-remove", 10) == 0) return HEAD_MAP_REMOVE;
      if (memcmp(s, "syntax-pos", 10) == 0) return HEAD_SYNTAX_POS;
      if (memcmp(s, "syntax-str", 10) == 0) return HEAD_SYNTAX_STR;
      if (memcmp(s, "ptr-offset", 10) == 0) return HEAD_PTR_OFFSET;
      if (memcmp(s, "write-file", 10) == 0) return HEAD_WRITE_FILE;
      if (memcmp(s, "buf-string", 10) == 0) return HEAD_BUF_STRING;
      if (memcmp(s, "legacy-job", 10) == 0) return HEAD_LEGACY_JOB;
      if (memcmp(s, "home-ended", 10) == 0) return HEAD_HOME_ENDED;
      if (memcmp(s, "mux-stream", 10) == 0) return HEAD_MUX_STREAM;
      if (memcmp(s, "mux-accept", 10) == 0) return HEAD_MUX_ACCEPT;
      if (memcmp(s, "mux-finish", 10) == 0) return HEAD_MUX_FINISH;
      if (memcmp(s, "tui-button", 10) == 0) return HEAD_TUI_BUTTON;
      if (memcmp(s, "set-secret", 10) == 0) return HEAD_SET_SECRET;
      if (memcmp(s, "ends-with?", 10) == 0) return HEAD_ENDS_WITH;
      if (memcmp(s, "frame-view", 10) == 0) return HEAD_FRAME_VIEW;
      if (memcmp(s, "mount-stat", 10) == 0) return HEAD_MOUNT_STAT;
      if (memcmp(s, "mount-list", 10) == 0) return HEAD_MOUNT_LIST;
      if (memcmp(s, "mount-read", 10) == 0) return HEAD_MOUNT_READ;
      if (memcmp(s, "conn-serve", 10) == 0) return HEAD_CONN_SERVE;
      if (memcmp(s, "conn-close", 10) == 0) return HEAD_CONN_CLOSE;
      if (memcmp(s, "rpc-queued", 10) == 0) return HEAD_RPC_QUEUED;
      if (memcmp(s, "decimal128", 10) == 0) return HEAD_DECIMAL128;
      if (memcmp(s, "dd-arrange", 10) == 0) return HEAD_DD_ARRANGE;
      if (memcmp(s, "dd-project", 10) == 0) return HEAD_DD_PROJECT;
      if (memcmp(s, "dd-iterate", 10) == 0) return HEAD_DD_ITERATE;
      return HEAD_NONE;
    case 11:
      if (memcmp(s, "byte-length", 11) == 0) return HEAD_BYTE_LENGTH;
      if (memcmp(s, "stack-trace", 11) == 0) return HEAD_STACK_TRACE;
      if (memcmp(s, "stream_next", 11) == 0) return HEAD_STREAM_NEXT;
      if (memcmp(s, "syntax-kind", 11) == 0) return HEAD_SYNTAX_KIND;
      if (memcmp(s, "syntax-head", 11) == 0) return HEAD_SYNTAX_HEAD;
      if (memcmp(s, "syntax-args", 11) == 0) return HEAD_SYNTAX_ARGS;
      if (memcmp(s, "make-syntax", 11) == 0) return HEAD_MAKE_SYNTAX;
      if (memcmp(s, "append-file", 11) == 0) return HEAD_APPEND_FILE;
      if (memcmp(s, "assert-type", 11) == 0) return HEAD_ASSERT_TYPE;
      if (memcmp(s, "delete-file", 11) == 0) return HEAD_DELETE_FILE;
      if (memcmp(s, "home-limits", 11) == 0) return HEAD_HOME_LIMITS;
      if (memcmp(s, "region-next", 11) == 0) return HEAD_REGION_NEXT;
      if (memcmp(s, "full-screen", 11) == 0) return HEAD_FULL_SCREEN;
      if (memcmp(s, "embed-reply", 11) == 0) return HEAD_EMBED_REPLY;
      if (memcmp(s, "tui-pending", 11) == 0) return HEAD_TUI_PENDING;
      if (memcmp(s, "tui-present", 11) == 0) return HEAD_TUI_PRESENT;
      if (memcmp(s, "clear-taint", 11) == 0) return HEAD_CLEAR_TAINT;
      if (memcmp(s, "schema-desc", 11) == 0) return HEAD_SCHEMA_DESC;
      if (memcmp(s, "schema-info", 11) == 0) return HEAD_SCHEMA_INFO;
      if (memcmp(s, "resolve-pin", 11) == 0) return HEAD_RESOLVE_PIN;
      if (memcmp(s, "rpc-connect", 11) == 0) return HEAD_RPC_CONNECT;
      if (memcmp(s, "dd-distinct", 11) == 0) return HEAD_DD_DISTINCT;
      if (memcmp(s, "dd-antijoin", 11) == 0) return HEAD_DD_ANTIJOIN;
      if (memcmp(s, "dd-sink-map", 11) == 0) return HEAD_DD_SINK_MAP;
      if (memcmp(s, "dd-row-view", 11) == 0) return HEAD_DD_ROW_VIEW;
      if (memcmp(s, "composition", 11) == 0) return HEAD_COMPOSITION;
      return HEAD_NONE;
    case 12:
      if (memcmp(s, "syntax-quote", 12) == 0) return HEAD_SYNTAX_QUOTE;
      if (memcmp(s, "syntax-datum", 12) == 0) return HEAD_SYNTAX_DATUM;
      if (memcmp(s, "syntax-error", 12) == 0) return HEAD_SYNTAX_ERROR;
      if (memcmp(s, "file-exists?", 12) == 0) return HEAD_FILE_EXISTS;
      if (memcmp(s, "service-call", 12) == 0) return HEAD_SERVICE_CALL;
      if (memcmp(s, "handler-open", 12) == 0) return HEAD_HANDLER_OPEN;
      if (memcmp(s, "service-send", 12) == 0) return HEAD_SERVICE_SEND;
      if (memcmp(s, "region-close", 12) == 0) return HEAD_REGION_CLOSE;
      if (memcmp(s, "starts-with?", 12) == 0) return HEAD_STARTS_WITH;
      if (memcmp(s, "repl-analyze", 12) == 0) return HEAD_REPL_ANALYZE;
      if (memcmp(s, "analyze-caps", 12) == 0) return HEAD_ANALYZE_CAPS;
      if (memcmp(s, "conn-connect", 12) == 0) return HEAD_CONN_CONNECT;
      if (memcmp(s, "clear-secret", 12) == 0) return HEAD_CLEAR_SECRET;
      if (memcmp(s, "tui-password", 12) == 0) return HEAD_TUI_PASSWORD;
      if (memcmp(s, "taint-origin", 12) == 0) return HEAD_TAINT_ORIGIN;
      if (memcmp(s, "run-portable", 12) == 0) return HEAD_RUN_PORTABLE;
      if (memcmp(s, "dec-unscaled", 12) == 0) return HEAD_DEC_UNSCALED;
      return HEAD_NONE;
    case 13:
      if (memcmp(s, "service-event", 13) == 0) return HEAD_SERVICE_EVENT;
      if (memcmp(s, "try-read-line", 13) == 0) return HEAD_TRY_READ_LINE;
      if (memcmp(s, "secret-origin", 13) == 0) return HEAD_SECRET_ORIGIN;
      if (memcmp(s, "dd-pinmap-row", 13) == 0) return HEAD_DD_PINMAP_ROW;
      return HEAD_NONE;
    case 14:
      if (memcmp(s, "service-schema", 14) == 0) return HEAD_SERVICE_SCHEMA;
      if (memcmp(s, "stream-fs-call", 14) == 0) return HEAD_STREAM_FS_CALL;
      if (memcmp(s, "transcript-end", 14) == 0) return HEAD_TRANSCRIPT_END;
      if (memcmp(s, "transcript-job", 14) == 0) return HEAD_TRANSCRIPT_JOB;
      if (memcmp(s, "region-present", 14) == 0) return HEAD_REGION_PRESENT;
      if (memcmp(s, "dd-sink-pinmap", 14) == 0) return HEAD_DD_SINK_PINMAP;
      if (memcmp(s, "dd-sink-forbid", 14) == 0) return HEAD_DD_SINK_FORBID;
      return HEAD_NONE;
    case 15:
      if (memcmp(s, "transcript-line", 15) == 0) return HEAD_TRANSCRIPT_LINE;
      if (memcmp(s, "transcript-pick", 15) == 0) return HEAD_TRANSCRIPT_PICK;
      if (memcmp(s, "transcript-push", 15) == 0) return HEAD_TRANSCRIPT_PUSH;
      if (memcmp(s, "syntax-commands", 15) == 0) return HEAD_SYNTAX_COMMANDS;
      if (memcmp(s, "range-inclusive", 15) == 0) return HEAD_RANGE_INCLUSIVE;
      if (memcmp(s, "compile-dd-node", 15) == 0) return HEAD_COMPILE_DD_NODE;
      return HEAD_NONE;
    case 16:
      if (memcmp(s, "transcript-block", 16) == 0) return HEAD_TRANSCRIPT_BLOCK;
      if (memcmp(s, "transcript-write", 16) == 0) return HEAD_TRANSCRIPT_WRITE;
      if (memcmp(s, "transcript-flush", 16) == 0) return HEAD_TRANSCRIPT_FLUSH;
      if (memcmp(s, "dd-input-summary", 16) == 0) return HEAD_DD_INPUT_SUMMARY;
      if (memcmp(s, "dd-schema-fields", 16) == 0) return HEAD_DD_SCHEMA_FIELDS;
      return HEAD_NONE;
    case 17:
      if (memcmp(s, "transcript-output", 17) == 0) return HEAD_TRANSCRIPT_OUTPUT;
      if (memcmp(s, "interpret-prelude", 17) == 0) return HEAD_INTERPRET_PRELUDE;
      if (memcmp(s, "buf-unchecked-get", 17) == 0) return HEAD_BUF_UGET;
      if (memcmp(s, "buf-unchecked-set", 17) == 0) return HEAD_BUF_USET;
      return HEAD_NONE;
    case 18:
      if (memcmp(s, "transcript-job-end", 18) == 0) return HEAD_TRANSCRIPT_JOB_END;
      if (memcmp(s, "transcript-overlay", 18) == 0) return HEAD_TRANSCRIPT_OVERLAY;
      return HEAD_NONE;
    case 19:
      if (memcmp(s, "dd-sink-annotations", 19) == 0) return HEAD_DD_SINK_ANNOTATIONS;
      return HEAD_NONE;
    case 20:
      if (memcmp(s, "transcript-line-full", 20) == 0) return HEAD_TRANSCRIPT_LINE_FULL;
      if (memcmp(s, "transcript-job-block", 20) == 0) return HEAD_TRANSCRIPT_JOB_BLOCK;
      return HEAD_NONE;
  }
  return HEAD_NONE;
}

HeadId ast_head_id_for(const char* s, uint32_t len) {
  return ast__head_id_for(s, len);
}

/* ast__compute_head_id is defined further down, after struct AstNode. */

/* -------------------------------------------------------------------------
 * Static type system enum + helpers
 *
 * Defined here (rather than in compiler.c) so the typer pass — included
 * before compiler.c in the unity build — can populate `node->inferred_type`
 * and use the keyword table without a forward declaration.
 * ------------------------------------------------------------------------- */

typedef enum {
  TYPE_DYN = 0,
  TYPE_BOOL,
  TYPE_NIL,
  TYPE_I32,
  TYPE_I64,
  TYPE_U32,
  TYPE_U64,
  TYPE_F32,
  TYPE_F64,
  TYPE_STR,
  TYPE_VEC,
  TYPE_MAP,
  TYPE_CLOSURE,
  TYPE_STRUCT,    /* flat C-ABI LP64 LE struct; registry idx in inferred_struct_idx */
  TYPE_STREAM,    /* generator / stream; element idx in inferred_struct_idx */
  TYPE_PTR,       /* raw 64-bit typed pointer [Ptr T]; pointee idx in inferred_struct_idx */
  TYPE_BUF,       /* fixed-size inline C-ABI array [Buf N T]; elem idx in inferred_struct_idx, N in inferred_buf_len */
  TYPE_I8,
  TYPE_U8,
  TYPE_I16,
  TYPE_U16,
  TYPE_ARR,       /* untyped dynamic mutable array */
  TYPE_TYPED_ARR, /* flat contiguous growable unboxed array [Arr T]; elem idx in inferred_struct_idx */
  TYPE_SLICE,     /* flat fat pointer [Slice T] { ptr: u64, len: u64 }; elem idx in inferred_struct_idx */
  TYPE_FNPTR      /* non-capturing direct C/TEMEN function pointer [FnPtr {P...} R]; shape idx in inferred_struct_idx */
} JaclType;

/* Element encoding for struct_idx: real struct registry indices live below
 * 0xFF00; values in [0xFF00, 0x10000) encode a scalar JaclType. */
#define JACL_SCALAR_VEC_BASE         0xFF00u
#define JACL_IS_SCALAR_TYPE_IDX(idx) ((idx) >= JACL_SCALAR_VEC_BASE && (idx) < 0x10000u)
#define JACL_SCALAR_TYPE_IDX(t)      (JACL_SCALAR_VEC_BASE + (uint32_t)(t))
#define JACL_TYPE_IDX_TO_SCALAR(idx) ((JaclType)((idx) - JACL_SCALAR_VEC_BASE))

/* Single table for type keyword recognition — keeps is_type_keyword and
   type_from_keyword in sync automatically. */
static const struct { const char* name; uint32_t len; JaclType type; } type_keyword_table[] = {
  { "i8",     2, TYPE_I8 },
  { "u8",     2, TYPE_U8 },
  { "i16",    3, TYPE_I16 },
  { "u16",    3, TYPE_U16 },
  { "i32",    3, TYPE_I32 },
  { "i64",    3, TYPE_I64 },
  { "u32",    3, TYPE_U32 },
  { "u64",    3, TYPE_U64 },
  { "f32",    3, TYPE_F32 },
  { "f64",    3, TYPE_F64 },
  { "str",    3, TYPE_STR },
  { "vec",    3, TYPE_VEC },
  { "map",    3, TYPE_MAP },
  { "dyn",    3, TYPE_DYN },
  { "bool",   4, TYPE_BOOL },
  { "stream", 6, TYPE_STREAM },
};
#define TYPE_KEYWORD_COUNT (sizeof(type_keyword_table) / sizeof(type_keyword_table[0]))

bool is_type_keyword(const char* word, size_t len) {
  for (uint32_t i = 0; i < TYPE_KEYWORD_COUNT; i++) {
    if (type_keyword_table[i].len == (uint32_t)len &&
        memcmp(word, type_keyword_table[i].name, len) == 0)
      return true;
  }
  return false;
}

JaclType type_from_keyword(const char* word, size_t len) {
  for (uint32_t i = 0; i < TYPE_KEYWORD_COUNT; i++) {
    if (type_keyword_table[i].len == (uint32_t)len &&
        memcmp(word, type_keyword_table[i].name, len) == 0)
      return type_keyword_table[i].type;
  }
  return TYPE_DYN;
}

const char* type_name(JaclType t) {
  switch (t) {
    case TYPE_DYN:       return "dyn";
    case TYPE_BOOL:      return "bool";
    case TYPE_NIL:       return "nil";
    case TYPE_I8:        return "i8";
    case TYPE_U8:        return "u8";
    case TYPE_I16:       return "i16";
    case TYPE_U16:       return "u16";
    case TYPE_I32:       return "i32";
    case TYPE_I64:       return "i64";
    case TYPE_U32:       return "u32";
    case TYPE_U64:       return "u64";
    case TYPE_F32:       return "f32";
    case TYPE_F64:       return "f64";
    case TYPE_STR:       return "str";
    case TYPE_VEC:       return "vec";
    case TYPE_MAP:       return "map";
    case TYPE_CLOSURE:   return "closure";
    case TYPE_STRUCT:    return "struct";
    case TYPE_STREAM:    return "stream";
    case TYPE_PTR:       return "ptr";
    case TYPE_BUF:       return "buf";
    case TYPE_ARR:       return "arr";
    case TYPE_TYPED_ARR: return "typed-arr";
    case TYPE_SLICE:     return "slice";
    case TYPE_FNPTR:     return "fnptr";
  }
  return "unknown";
}

bool is_int_type(JaclType t) {
  return t == TYPE_I8 || t == TYPE_U8 || t == TYPE_I16 || t == TYPE_U16 ||
         t == TYPE_I32 || t == TYPE_U32 || t == TYPE_I64 || t == TYPE_U64;
}

bool is_float_type(JaclType t) {
  return t == TYPE_F32 || t == TYPE_F64;
}

bool is_numeric_type(JaclType t) {
  return is_int_type(t) || is_float_type(t);
}

bool is_scalar_static_type(JaclType t) {
  return t == TYPE_BOOL || is_numeric_type(t);
}

bool is_static_type(JaclType t) {
  return is_scalar_static_type(t) ||
         t == TYPE_STRUCT || t == TYPE_BUF || t == TYPE_PTR ||
         t == TYPE_SLICE || t == TYPE_TYPED_ARR || t == TYPE_FNPTR;
}

bool is_unboxed_type(JaclType t) {
  return t == TYPE_I64 || t == TYPE_U64 || t == TYPE_F64;
}

/* -------------------------------------------------------------------------
 * Source Position
 * ------------------------------------------------------------------------- */

typedef struct {
  uint32_t line;    /* 1-based line number */
  uint32_t column;  /* 1-based column number */
  uint32_t offset;  /* byte offset from start of source */
} SourcePos;

/* -------------------------------------------------------------------------
 * AST Node — tagged union
 * ------------------------------------------------------------------------- */

typedef struct AstNode AstNode;

struct AstNode {
  AstNodeType type;
  SourcePos   start;
  SourcePos   end;
  uint32_t    scope_mark;  /* hygiene: 0 = no macro context, >0 = macro expansion */
  uint8_t     is_caret;    /* US-013: ^name in syntax-quote — force scope mark 0 */
  uint8_t     is_gensym;   /* US-014: var-ref produced by gensym — accepted as binding name */
  uint8_t     inferred_type; /* JaclType (TYPE_DYN default), populated by typer pass */
  uint32_t    inferred_struct_idx; /* struct / elem / pointee / fnptr registry idx, UINT32_MAX otherwise */
  uint32_t    inferred_buf_len;    /* N for TYPE_BUF, or compile-time byte size/align for sizeof/alignof; 0 otherwise */
  uint32_t    inferred_buf_inner_len; /* M for nested [Buf N [Buf M T]]; 0 otherwise */
  union {
    struct { AstNode*  head; AstNode** args; uint32_t arg_count;
             uint16_t  head_id; /* HeadId, stamped at construction; HEAD_NONE if unknown */
    } command;
    struct { int64_t   value; const char* big; uint32_t big_len; }                                    lit_int;
    struct { float     value; }                                    lit_float;
    struct { const char* value;   uint32_t length; }               lit_string;
    struct { const char* name;    uint32_t length; }               var_ref;
    struct { AstNode**   commands; uint32_t count; bool trailing_semi; } block;
    struct { AstNode**   segments; uint32_t count; }               interp_string;
    struct { const char* path; uint32_t path_len;
             const char* binding_name; uint32_t binding_name_len; /* module binding form */
             const char** names; uint32_t* name_lens;
             uint32_t name_count;
             uint8_t is_module_binding; }                         use_decl;
    struct { const char* name; uint32_t name_len;
             const char** field_names; uint32_t* field_name_lens;
             const char** field_types; uint32_t* field_type_lens;
             uint8_t* field_mutable;
             uint32_t field_count; }                              defstruct;
    struct { const char* name; uint32_t name_len;
             uint8_t kind;        /* 0=struct, 1=sum, 2=alias */
             uint8_t profile;     /* 0..5, default 1 (sequenced) */
             uint8_t tag_bytes;   /* 1, 2, or 4 for sum */
             uint8_t is_flat;     /* 1 if registered as Type System v2 flat struct */
             const char** entry_names; uint32_t* entry_name_lens;
             const char** entry_types; uint32_t* entry_type_lens;
             uint8_t* entry_mutable;
             uint32_t entry_count;
             const char* target_type; uint32_t target_type_len; } defschema;
    struct { const char* name; uint32_t name_len;
             const char** param_names; uint32_t* param_name_lens;
             uint32_t param_count; bool variadic;
             AstNode* body; }                                     defmacro;
    struct { AstNode* child; }                                     quote;
    struct { AstNode* child; }                                     syntax_quote;
    struct { AstNode* child; }                                     unquote;
    struct { AstNode* child; }                                     unquote_splicing;
    struct { AstNode* value; /* NULL if no value */ }              break_stmt;
    struct { AstNode* value; /* NULL if no value */ }              return_stmt;
    struct { const char** names; uint32_t* name_lens;
             const char** types; uint32_t* type_lens;
             uint32_t count;
             const char* rest_name; uint32_t rest_name_len; } destructure_vec;
    struct { const char** names; uint32_t* name_lens;
             const char** types; uint32_t* type_lens;
             uint32_t count;
             const char* rest_name; uint32_t rest_name_len;
             int spread_all; } destructure_named;
    struct { AstNode* expr; }                                      spread;
    struct { AstNode* head; AstNode** args; uint32_t arg_count;
             uint8_t background;
             uint8_t stream;  /* codegen: its chain's output feeds a JACL stage, as a channel */
             uint16_t head_id; /* HeadId for shell heads (rarely well-known) */
    }  shell_cmd;
    struct { uint8_t is_mutable;
             const char* type_name; uint32_t type_name_len;
             const char* field_name; uint32_t field_name_len;
             AstNode* default_expr; }                             ctx_decl;
    struct { const char* message; }                                error;
  } data;
};

/* -------------------------------------------------------------------------
 * Arena helper for allocating AST nodes
 * ------------------------------------------------------------------------- */

AstNode* ast_alloc(arena_t* arena) {
  AstNode* node = (AstNode*)arena_alloc(arena, sizeof(AstNode));
  node->inferred_struct_idx = UINT32_MAX;
  return node;
}

/* Compute head_id from a head AstNode. Returns HEAD_NONE for non-string
 * heads (var-ref, spread, etc). Used at command-construction sites. */
static HeadId ast__compute_head_id(AstNode* head) {
  if (!head || head->type != AST_LIT_STRING) return HEAD_NONE;
  return ast__head_id_for(head->data.lit_string.value,
                          head->data.lit_string.length);
}

AstNode** ast_alloc_array(arena_t* arena, uint32_t count) {
  return (AstNode**)arena_alloc(arena, sizeof(AstNode*) * count);
}

/**
 * Pretty-print a single AST node to an arena-allocated string.
 */
const char* ast_pretty_print(AstNode* node, arena_t* arena);

/**
 * Pretty-print a program (array of top-level AST nodes).
 * Returns an arena-allocated string with newline-separated commands.
 */
const char* ast_pretty_print_program(AstNode** nodes, uint32_t count,
                                     arena_t* arena);

/* -------------------------------------------------------------------------
 * Internal: Growable string buffer for pretty-printing
 * ------------------------------------------------------------------------- */

#define AST__PP_INITIAL_CAP 256

typedef struct {
  char*    buf;
  uint32_t len;
  uint32_t cap;
  arena_t* arena;
} AstStrBuf;

void ast__buf_init(AstStrBuf* b, arena_t* arena) {
  b->cap   = AST__PP_INITIAL_CAP;
  b->len   = 0;
  b->arena = arena;
  b->buf   = (char*)arena_alloc(arena, b->cap);
}

void ast__buf_ensure(AstStrBuf* b, uint32_t extra) {
  if (b->len + extra >= b->cap) {
    uint32_t new_cap = b->cap;
    while (new_cap <= b->len + extra) {
      new_cap *= 2;
    }
    char* new_buf = (char*)arena_alloc(b->arena, new_cap);
    memcpy(new_buf, b->buf, b->len);
    b->buf = new_buf;
    b->cap = new_cap;
  }
}

void ast__buf_char(AstStrBuf* b, char c) {
  ast__buf_ensure(b, 1);
  b->buf[b->len++] = c;
}

void ast__buf_str(AstStrBuf* b, const char* s, uint32_t len) {
  ast__buf_ensure(b, len);
  memcpy(b->buf + b->len, s, len);
  b->len += len;
}

void ast__buf_cstr(AstStrBuf* b, const char* s) {
  ast__buf_str(b, s, (uint32_t)strlen(s));
}

const char* ast__buf_finish(AstStrBuf* b) {
  ast__buf_char(b, '\0');
  return b->buf;
}

/* -------------------------------------------------------------------------
 * Internal: Escape a character inside a quoted string
 * ------------------------------------------------------------------------- */

void ast__buf_escaped_char(AstStrBuf* b, char c) {
  switch (c) {
    case '"':  ast__buf_char(b, '\\'); ast__buf_char(b, '"');  break;
    case '\\': ast__buf_char(b, '\\'); ast__buf_char(b, '\\'); break;
    case '\n': ast__buf_char(b, '\\'); ast__buf_char(b, 'n');  break;
    case '\t': ast__buf_char(b, '\\'); ast__buf_char(b, 't');  break;
    case '\r': ast__buf_char(b, '\\'); ast__buf_char(b, 'r');  break;
    case '$':  ast__buf_char(b, '\\'); ast__buf_char(b, '$');  break;
    default:   ast__buf_char(b, c);                            break;
  }
}

/* -------------------------------------------------------------------------
 * Internal: Check whether an AST_LIT_STRING needs quoting
 *
 * Returns 1 if the string must be quoted to round-trip correctly.
 * Bare words and operators can be printed unquoted.
 * ------------------------------------------------------------------------- */

int ast__needs_quoting(const char* s, uint32_t len) {
  if (len == 0) return 1;
  /* Starts with digit → would lex as int/float */
  if (s[0] >= '0' && s[0] <= '9') return 1;
  for (uint32_t i = 0; i < len; i++) {
    char c = s[i];
    if (c == ' '  || c == '\t' || c == '\n' || c == '\r' ||
        c == '"'  || c == '$'  || c == '['  || c == ']'  ||
        c == '{'  || c == '}'  || c == '('  || c == ')'  ||
        c == '#'  || c == ';'  || c == '\\' || c < 32) {
      return 1;
    }
  }
  return 0;
}

/* -------------------------------------------------------------------------
 * Internal: Pretty-print a single AST node into a string buffer
 * ------------------------------------------------------------------------- */

/* A command's head or argument, or a shell command's: a shell command there is written
 * `[!cmd ...]`, since a shell command's words run on to the next `]` (#277). Mirrored by
 * syn_rt's pp_head_args. */
void ast__pp_node(AstStrBuf* b, AstNode* node);
static void ast__pp_operand(AstStrBuf* b, AstNode* node) {
  if (node->type != AST_SHELL_CMD) { ast__pp_node(b, node); return; }
  ast__buf_char(b, '[');
  ast__pp_node(b, node);
  ast__buf_char(b, ']');
}

void ast__pp_node(AstStrBuf* b, AstNode* node) {
  switch (node->type) {
    case AST_LIT_INT: {
      char tmp[32];
      if (node->data.lit_int.big) {   /* too large for an i64: print its own digits */
        ast__buf_str(b, node->data.lit_int.big, node->data.lit_int.big_len);
        break;
      }
      int n = snprintf(tmp, sizeof(tmp), "%lld", (long long)node->data.lit_int.value);
      ast__buf_str(b, tmp, (uint32_t)n);
      break;
    }
    case AST_LIT_FLOAT: {
      char tmp[64];
      int n = snprintf(tmp, sizeof(tmp), "%g",
                       (double)node->data.lit_float.value);
      /* Ensure decimal point so it re-parses as float, not int */
      int has_dot = 0;
      for (int i = 0; i < n; i++) {
        if (tmp[i] == '.' || tmp[i] == 'e' || tmp[i] == 'E') {
          has_dot = 1;
          break;
        }
      }
      ast__buf_str(b, tmp, (uint32_t)n);
      if (!has_dot) {
        ast__buf_cstr(b, ".0");
      }
      break;
    }
    case AST_LIT_STRING: {
      if (ast__needs_quoting(node->data.lit_string.value,
                             node->data.lit_string.length)) {
        ast__buf_char(b, '"');
        for (uint32_t i = 0; i < node->data.lit_string.length; i++) {
          ast__buf_escaped_char(b, node->data.lit_string.value[i]);
        }
        ast__buf_char(b, '"');
      } else {
        ast__buf_str(b, node->data.lit_string.value,
                     node->data.lit_string.length);
      }
      break;
    }
    case AST_VAR_REF: {
      /* US-013: print caret-prefixed references as ^name (they appear only
         inside syntax-quote bodies, never in regular code). */
      if (node->is_caret) {
        ast__buf_char(b, '^');
      } else {
        ast__buf_char(b, '$');
      }
      ast__buf_str(b, node->data.var_ref.name, node->data.var_ref.length);
      break;
    }
    case AST_COMMAND: {
      /* Detect [. $var field] → print as $var->field to avoid rejected [. ...] */
      AstNode* head = node->data.command.head;
      if (head->type == AST_LIT_STRING &&
          head->data.lit_string.length == 1 &&
          head->data.lit_string.value[0] == '.' &&
          node->data.command.arg_count == 2) {
        ast__pp_node(b, node->data.command.args[0]);
        ast__buf_cstr(b, "->");
        ast__buf_str(b, node->data.command.args[1]->data.lit_string.value,
                     node->data.command.args[1]->data.lit_string.length);
        break;
      }
      /* Detect proc commands: print as bare command with {params} to avoid
         [proc ...] rejection. Format: proc [type] name {params} {body} */
      if (head->type == AST_LIT_STRING &&
          head->data.lit_string.length == 4 &&
          memcmp(head->data.lit_string.value, "proc", 4) == 0 &&
          node->data.command.arg_count >= 2) {
        /* Lambda (anonymous proc): name is "" → print as [\\ body...] */
        AstNode* name_node = node->data.command.args[0];
        if (name_node->type == AST_LIT_STRING &&
            name_node->data.lit_string.length == 0 &&
            node->data.command.arg_count == 3) {
          /* args: [0]=name(""), [1]=params, [2]=body_block */
          AstNode* body_block = node->data.command.args[2];
          ast__buf_cstr(b, "[\\ ");
          if (body_block->type == AST_BLOCK && body_block->data.block.count == 1) {
            /* Single-command body: unwrap the block and print command directly */
            AstNode* cmd = body_block->data.block.commands[0];
            if (cmd->type == AST_COMMAND) {
              ast__pp_operand(b, cmd->data.command.head);
              for (uint32_t i = 0; i < cmd->data.command.arg_count; i++) {
                ast__buf_char(b, ' ');
                ast__pp_operand(b, cmd->data.command.args[i]);
              }
            } else {
              ast__pp_node(b, cmd);
            }
          } else {
            ast__pp_node(b, body_block);
          }
          ast__buf_char(b, ']');
          break;
        }
        ast__buf_cstr(b, "proc");
        /* The last arg is the body block, the second-to-last is params.
           Everything before params is name (and optional return type). */
        uint32_t params_idx = node->data.command.arg_count - 2;
        uint32_t body_idx   = node->data.command.arg_count - 1;
        /* Print name (and optional return type) */
        for (uint32_t i = 0; i < params_idx; i++) {
          ast__buf_char(b, ' ');
          ast__pp_node(b, node->data.command.args[i]);
        }
        /* Print params as {head arg1 arg2 ...} */
        AstNode* params = node->data.command.args[params_idx];
        ast__buf_cstr(b, " {");
        if (params->type == AST_COMMAND &&
            params->data.command.head->data.lit_string.length > 0) {
          ast__pp_operand(b, params->data.command.head);
          for (uint32_t i = 0; i < params->data.command.arg_count; i++) {
            ast__buf_char(b, ' ');
            ast__pp_operand(b, params->data.command.args[i]);
          }
        }
        ast__buf_char(b, '}');
        /* Print body block */
        ast__buf_char(b, ' ');
        ast__pp_node(b, node->data.command.args[body_idx]);
        break;
      }
      ast__buf_char(b, '[');
      ast__pp_operand(b, head);
      for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
        ast__buf_char(b, ' ');
        ast__pp_operand(b, node->data.command.args[i]);
      }
      ast__buf_char(b, ']');
      break;
    }
    case AST_BLOCK: {
      ast__buf_char(b, '{');
      if (node->data.block.count > 0) {
        ast__buf_char(b, ' ');
        for (uint32_t i = 0; i < node->data.block.count; i++) {
          if (i > 0) {
            ast__buf_cstr(b, "; ");
          }
          ast__pp_node(b, node->data.block.commands[i]);
        }
        ast__buf_char(b, ' ');
      }
      ast__buf_char(b, '}');
      break;
    }
    case AST_INTERP_STRING: {
      ast__buf_char(b, '"');
      for (uint32_t i = 0; i < node->data.interp_string.count; i++) {
        AstNode* seg = node->data.interp_string.segments[i];
        switch (seg->type) {
          case AST_LIT_STRING:
            for (uint32_t j = 0; j < seg->data.lit_string.length; j++) {
              ast__buf_escaped_char(b, seg->data.lit_string.value[j]);
            }
            break;
          case AST_VAR_REF:
            ast__buf_char(b, '$');
            ast__buf_str(b, seg->data.var_ref.name, seg->data.var_ref.length);
            break;
          case AST_COMMAND:
            ast__buf_cstr(b, "$[");
            ast__pp_operand(b, seg->data.command.head);
            for (uint32_t j = 0; j < seg->data.command.arg_count; j++) {
              ast__buf_char(b, ' ');
              ast__pp_operand(b, seg->data.command.args[j]);
            }
            ast__buf_char(b, ']');
            break;
          default:
            break;
        }
      }
      ast__buf_char(b, '"');
      break;
    }
    case AST_USE: {
      ast__buf_cstr(b, "use \"");
      ast__buf_str(b, node->data.use_decl.path, node->data.use_decl.path_len);
      ast__buf_cstr(b, "\" ");
      if (node->data.use_decl.is_module_binding) {
        /* Module binding form: use "path" name */
        ast__buf_str(b, node->data.use_decl.binding_name,
                     node->data.use_decl.binding_name_len);
      } else {
        /* Destructuring form: use "path" {name1, name2} */
        ast__buf_char(b, '{');
        for (uint32_t i = 0; i < node->data.use_decl.name_count; i++) {
          if (i > 0) ast__buf_cstr(b, ", ");
          ast__buf_str(b, node->data.use_decl.names[i],
                       node->data.use_decl.name_lens[i]);
        }
        ast__buf_char(b, '}');
      }
      break;
    }
    case AST_DEFSTRUCT: {
      ast__buf_cstr(b, "struct ");
      ast__buf_str(b, node->data.defstruct.name, node->data.defstruct.name_len);
      ast__buf_cstr(b, " {");
      for (uint32_t i = 0; i < node->data.defstruct.field_count; i++) {
        if (i > 0) ast__buf_char(b, ',');
        ast__buf_char(b, ' ');
        ast__buf_str(b, node->data.defstruct.field_types[i],
                     node->data.defstruct.field_type_lens[i]);
        ast__buf_char(b, ' ');
        ast__buf_str(b, node->data.defstruct.field_names[i],
                     node->data.defstruct.field_name_lens[i]);
      }
      ast__buf_char(b, '}');
      break;
    }
    case AST_DEFSCHEMA: {
      ast__buf_cstr(b, "schema ");
      ast__buf_str(b, node->data.defschema.name, node->data.defschema.name_len);
      if (node->data.defschema.kind == 0) {
        ast__buf_cstr(b, " {");
        for (uint32_t i = 0; i < node->data.defschema.entry_count; i++) {
          if (i > 0) ast__buf_char(b, ',');
          ast__buf_char(b, ' ');
          ast__buf_str(b, node->data.defschema.entry_types[i],
                       node->data.defschema.entry_type_lens[i]);
          ast__buf_char(b, ' ');
          ast__buf_str(b, node->data.defschema.entry_names[i],
                       node->data.defschema.entry_name_lens[i]);
        }
        ast__buf_char(b, '}');
      } else if (node->data.defschema.kind == 1) {
        ast__buf_cstr(b, " [sum {");
        for (uint32_t i = 0; i < node->data.defschema.entry_count; i++) {
          if (i > 0) ast__buf_char(b, ',');
          ast__buf_char(b, ' ');
          ast__buf_str(b, node->data.defschema.entry_names[i],
                       node->data.defschema.entry_name_lens[i]);
          if (node->data.defschema.entry_type_lens[i] > 0) {
            ast__buf_char(b, ' ');
            ast__buf_str(b, node->data.defschema.entry_types[i],
                         node->data.defschema.entry_type_lens[i]);
          }
        }
        ast__buf_cstr(b, "}]");
      } else {
        ast__buf_char(b, ' ');
        ast__buf_str(b, node->data.defschema.target_type,
                     node->data.defschema.target_type_len);
      }
      break;
    }
    case AST_DEFMACRO: {
      ast__buf_cstr(b, "defmacro ");
      ast__buf_str(b, node->data.defmacro.name, node->data.defmacro.name_len);
      ast__buf_cstr(b, " {");
      for (uint32_t i = 0; i < node->data.defmacro.param_count; i++) {
        if (i > 0) ast__buf_char(b, ',');
        ast__buf_char(b, ' ');
        ast__buf_str(b, node->data.defmacro.param_names[i],
                     node->data.defmacro.param_name_lens[i]);
      }
      ast__buf_cstr(b, "} ");
      ast__pp_node(b, node->data.defmacro.body);
      break;
    }
    case AST_QUOTE: {
      ast__buf_cstr(b, "quote ");
      ast__pp_node(b, node->data.quote.child);
      break;
    }
    case AST_SYNTAX_QUOTE: {
      ast__buf_cstr(b, "syntax-quote ");
      ast__pp_node(b, node->data.syntax_quote.child);
      break;
    }
    case AST_UNQUOTE: {
      ast__buf_char(b, '~');
      ast__pp_node(b, node->data.unquote.child);
      break;
    }
    case AST_UNQUOTE_SPLICING: {
      ast__buf_cstr(b, "~@");
      ast__pp_node(b, node->data.unquote_splicing.child);
      break;
    }
    case AST_BREAK: {
      ast__buf_cstr(b, "break");
      if (node->data.break_stmt.value) {
        ast__buf_char(b, ' ');
        ast__pp_node(b, node->data.break_stmt.value);
      }
      break;
    }
    case AST_CONTINUE: {
      ast__buf_cstr(b, "continue");
      break;
    }
    case AST_RETURN: {
      ast__buf_cstr(b, "return");
      if (node->data.return_stmt.value) {
        ast__buf_char(b, ' ');
        ast__pp_node(b, node->data.return_stmt.value);
      }
      break;
    }
    case AST_DESTRUCTURE_VEC: {
      ast__buf_char(b, '[');
      for (uint32_t i = 0; i < node->data.destructure_vec.count; i++) {
        if (i > 0) ast__buf_char(b, ' ');
        if (node->data.destructure_vec.types &&
            node->data.destructure_vec.types[i]) {
          ast__buf_str(b, node->data.destructure_vec.types[i],
                       node->data.destructure_vec.type_lens[i]);
          ast__buf_char(b, ' ');
        }
        ast__buf_str(b, node->data.destructure_vec.names[i],
                     node->data.destructure_vec.name_lens[i]);
      }
      if (node->data.destructure_vec.rest_name) {
        if (node->data.destructure_vec.count > 0) ast__buf_char(b, ' ');
        ast__buf_cstr(b, "..");
        ast__buf_str(b, node->data.destructure_vec.rest_name,
                     node->data.destructure_vec.rest_name_len);
      }
      ast__buf_char(b, ']');
      break;
    }
    case AST_DESTRUCTURE_NAMED: {
      ast__buf_char(b, '{');
      for (uint32_t i = 0; i < node->data.destructure_named.count; i++) {
        if (i > 0) ast__buf_cstr(b, ", ");
        if (node->data.destructure_named.types &&
            node->data.destructure_named.types[i]) {
          ast__buf_str(b, node->data.destructure_named.types[i],
                       node->data.destructure_named.type_lens[i]);
          ast__buf_char(b, ' ');
        }
        ast__buf_str(b, node->data.destructure_named.names[i],
                     node->data.destructure_named.name_lens[i]);
      }
      if (node->data.destructure_named.rest_name) {
        if (node->data.destructure_named.count > 0) ast__buf_cstr(b, ", ");
        ast__buf_cstr(b, "..");
        ast__buf_str(b, node->data.destructure_named.rest_name,
                     node->data.destructure_named.rest_name_len);
      } else if (node->data.destructure_named.spread_all) {
        if (node->data.destructure_named.count > 0) ast__buf_cstr(b, ", ");
        ast__buf_cstr(b, "..");
      }
      ast__buf_char(b, '}');
      break;
    }
    case AST_SPREAD: {
      ast__buf_cstr(b, "..");
      ast__pp_node(b, node->data.spread.expr);
      break;
    }
    case AST_SHELL_CMD: {
      ast__buf_char(b, '!');
      ast__pp_operand(b, node->data.shell_cmd.head);
      for (uint32_t i = 0; i < node->data.shell_cmd.arg_count; i++) {
        ast__buf_char(b, ' ');
        ast__pp_operand(b, node->data.shell_cmd.args[i]);
      }
      break;
    }
    case AST_CTX_DECL: {
      ast__buf_cstr(b, "ctx ");
      if (node->data.ctx_decl.is_mutable) ast__buf_cstr(b, "mut ");
      ast__buf_str(b, node->data.ctx_decl.type_name, node->data.ctx_decl.type_name_len);
      ast__buf_char(b, ' ');
      ast__buf_str(b, node->data.ctx_decl.field_name, node->data.ctx_decl.field_name_len);
      ast__buf_cstr(b, " = ");
      ast__pp_node(b, node->data.ctx_decl.default_expr);
      break;
    }
    case AST_ERROR: {
      ast__buf_cstr(b, "<error>");
      break;
    }
  }
}

/* -------------------------------------------------------------------------
 * Public API: Pretty-print functions
 * ------------------------------------------------------------------------- */

const char* ast_pretty_print(AstNode* node, arena_t* arena) {
  AstStrBuf buf;
  ast__buf_init(&buf, arena);
  ast__pp_node(&buf, node);
  return ast__buf_finish(&buf);
}

const char* ast_pretty_print_program(AstNode** nodes, uint32_t count,
                                     arena_t* arena) {
  AstStrBuf buf;
  ast__buf_init(&buf, arena);
  for (uint32_t i = 0; i < count; i++) {
    if (i > 0) {
      ast__buf_char(&buf, '\n');
    }
    ast__pp_node(&buf, nodes[i]);
  }
  return ast__buf_finish(&buf);
}

#endif /* AST_C */
