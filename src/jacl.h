/*
 * JACL — Public header for libjacl.a
 *
 * Include this file in test and application code that links against libjacl.a.
 * All types and function declarations mirror the unity build (jacl.c).
 *
 * This file is hand-maintained. When adding new types or functions to the
 * source files, add corresponding declarations here.
 */
#ifndef JACL_H
#define JACL_H

/* ========================================================================
 * System headers
 * ======================================================================== */

#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================
 * Infrastructure (single-header libraries, header-only mode)
 * ======================================================================== */

#define ARENA_IMPLEMENTATION
#include "../lib/arena/arena.h"
#include "../lib/platform/platform.h"

/* Runtime tagged value word (used by guest REPL / codegen bridges). */
#ifndef JACL_VAL_TYPEDEF
#define JACL_VAL_TYPEDEF
typedef uint64_t JaclVal;
#endif

/* ========================================================================
 * Types — lexer.c
 * ======================================================================== */

#define LEXER_INITIAL_CAP 256

typedef enum {
  TOKEN_LBRACKET,
  TOKEN_RBRACKET,
  TOKEN_LBRACE,
  TOKEN_RBRACE,
  TOKEN_LPAREN,
  TOKEN_RPAREN,
  TOKEN_SEMICOLON,
  TOKEN_COMMA,
  TOKEN_WORD,
  TOKEN_OPERATOR,
  TOKEN_INT,
  TOKEN_FLOAT,
  TOKEN_STRING,
  TOKEN_STRING_BEGIN,
  TOKEN_STRING_PART,
  TOKEN_STRING_END,
  TOKEN_INTERP_VAR,
  TOKEN_INTERP_EXPR_START,
  TOKEN_INTERP_EXPR_END,
  TOKEN_VAR,
  TOKEN_DOLLAR_BRACKET,
  TOKEN_DOLLAR_PAREN,
  TOKEN_USE,
  TOKEN_STRUCT,
  TOKEN_PIPE,
  TOKEN_ARROW,
  TOKEN_BACKSLASH,
  TOKEN_BANG,
  TOKEN_DOTDOT,
  TOKEN_AMP,
  TOKEN_AND,
  TOKEN_OR,
  TOKEN_NOT,
  TOKEN_TILDE_AT,
  TOKEN_PROC,
  TOKEN_DEFMACRO,
  TOKEN_QUOTE,
  TOKEN_SYNTAX_QUOTE,
  TOKEN_IF,
  TOKEN_ELIF,
  TOKEN_ELSE,
  TOKEN_WHILE,
  TOKEN_FOR,
  TOKEN_DEF,
  TOKEN_MUT,
  TOKEN_SET,
  TOKEN_MATCH,
  TOKEN_RETURN,
  TOKEN_BREAK,
  TOKEN_CONTINUE,
  TOKEN_TRY,
  TOKEN_CTX,
  TOKEN_EXTERN,
  TOKEN_CARET_WORD,
  TOKEN_CTX_VAR,
  TOKEN_INTERP_CTX_VAR,
  TOKEN_NEWLINE,
  TOKEN_ERROR,
  TOKEN_EOF
} TokenType;

typedef struct {
  TokenType type;
  uint32_t  line;
  uint32_t  column;
  uint32_t  offset;
  uint32_t  length;
  union {
    const char* text;
    int64_t     int_val;   /* TOKEN_INT (i32 when it fits; i64 literals reach INT64_MAX) */
    float       float_val;
    const char* error_msg;
  } payload;
  /* TOKEN_INT only: the literal is too large for an i64, so `payload.text` (with `length`)
   * is its digit span instead of a value — a bigint literal (jacl #106). Decimal only; a hex
   * or binary literal that wide is refused, since it is far likelier a typo than an intent. */
  uint8_t   is_big;
} Token;

typedef struct {
  Token*   tokens;
  uint32_t count;
  uint32_t error_count;
} LexResult;

typedef struct {
  Token*   tokens;
  uint32_t count;
  uint32_t cap;
  arena_t* arena;
} TokenArray;

typedef struct {
  const char* source;
  uint32_t    pos;
  uint32_t    line;
  uint32_t    col;
  arena_t*    arena;
} Lexer;

typedef struct {
  char*    data;
  uint32_t len;
  uint32_t cap;
  arena_t* arena;
} StringBuf;

/* ========================================================================
 * Types — ast.c
 * ======================================================================== */

#define AST__PP_INITIAL_CAP 256

typedef enum {
  AST_COMMAND,
  AST_LIT_INT,
  AST_LIT_FLOAT,
  AST_LIT_STRING,
  AST_VAR_REF,
  AST_BLOCK,
  AST_INTERP_STRING,
  AST_USE,
  AST_DEFSTRUCT,
  AST_DEFMACRO,
  AST_QUOTE,
  AST_SYNTAX_QUOTE,
  AST_UNQUOTE,
  AST_UNQUOTE_SPLICING,
  AST_BREAK,
  AST_CONTINUE,
  AST_RETURN,
  AST_DESTRUCTURE_VEC,
  AST_DESTRUCTURE_NAMED,
  AST_SPREAD,
  AST_SHELL_CMD,
  AST_CTX_DECL,
  AST_ERROR,
  AST_DEFSCHEMA
} AstNodeType;

/* HeadId — interned identifier for well-known command head names.
 * See src/ast.c for the canonical definition; this header mirrors it for
 * external consumers. Keep these enums in sync. */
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

extern HeadId ast_head_id_for(const char* s, uint32_t len);

typedef struct {
  uint32_t line;
  uint32_t column;
  uint32_t offset;
} SourcePos;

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
             const char* binding_name; uint32_t binding_name_len;
             const char** names; uint32_t* name_lens;
             uint32_t name_count;
             uint8_t is_module_binding; }                         use_decl;
    struct { const char* name; uint32_t name_len;
             const char** field_names; uint32_t* field_name_lens;
             const char** field_types; uint32_t* field_type_lens;
             uint8_t* field_mutable;
             uint32_t field_count; }                              defstruct;
    struct { const char* name; uint32_t name_len;
             uint8_t kind;
             uint8_t profile;
             uint8_t tag_bytes;
             uint8_t is_flat;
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
    struct { AstNode* value; }              break_stmt;
    struct { AstNode* value; }              return_stmt;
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

typedef struct {
  char*    buf;
  uint32_t len;
  uint32_t cap;
  arena_t* arena;
} AstStrBuf;

/* ========================================================================
 * Types — parser.c
 * ======================================================================== */

#define PARSER_INITIAL_CAP 64

typedef struct {
  AstNode** nodes;
  uint32_t  count;
  uint32_t  error_count;
} ParseResult;

typedef struct {
  AstNode** nodes;
  uint32_t  count;
  uint32_t  cap;
  arena_t*  arena;
} NodeArray;

typedef struct {
  Token*   tokens;
  uint32_t count;
  uint32_t pos;
  arena_t* arena;
  uint32_t error_count;
} Parser;

/* ========================================================================
 * Types — type-shape registry (shapes.c) + macro table (syntax.c)
 * ======================================================================== */

#define STRUCT_REGISTRY_INIT_CAP 32
#define COMPILER_MAX_PROC_PARAMS 16
#define MODULE_CACHE_MAX 64
#define MODULE_EXPORTS_MAX 64
#define COMPILER_LOCALS_MAX 256
#define COMPILER_UPVALUES_MAX 256
#define COMPILER_TRY_PATCHES_MAX 128
#define COMPILER_GLOBAL_ARITIES_MAX 64
#define MODULE_IMPORT_STACK_MAX 32
#define SUSPENSION_MAP_MAX 256
#define SUSPENSION_CALLEES_MAX 64
#define SM_MAX_SUSPENSION_POINTS 256
#define SM_MAX_STATE_FIELDS     256
#define MAX_PROC_INFOS 256
#define COMPILER_LOOP_DEPTH_MAX 16
#define COMPILER_BREAK_PATCHES_MAX 32
#define COMPILER_CONTINUE_PATCHES_MAX 32

typedef struct StructTypeRegistry StructTypeRegistry;

/* --- Macro table --- */

#define MACRO_TABLE_MAX 64

typedef struct {
  const char*   name;
  uint32_t      name_len;
  uint32_t      param_count;
  bool          variadic;    /* last param is rest-param (receives vec of remaining args) */
  bool          is_builtin;  /* true if registered in Phase 0 (can be overridden by user) */
  const char**  param_names;
  uint32_t*     param_name_lens;
  AstNode*      body;        /* original body AST for macro body compilation */
  /* #271 item 5: compile-once staging cache owned by the installed stage bridge */
  uint8_t*      staged_bytes;
  size_t        staged_len;
  int64_t       staged_handle; /* -1 = uncompiled; guest code or live installed slot */
  uint8_t       staged_leaf;   /* 1 if guest staged unit is leaf (safe to uninstall) */
} MacroEntry;

typedef struct MacroTable MacroTable;
struct MacroTable {
  MacroEntry entries[MACRO_TABLE_MAX];
  uint32_t   count;
};

/* --- ExpandFrame: tracks nested macro expansion for error reporting --- */

typedef struct {
    const char *name;
    uint32_t    name_len;
    uint32_t    line;
    uint32_t    col;
} ExpandFrame;

#define EXPAND_FRAME_MAX 256

/* --- ExpandState: per-compilation macro expansion state --- */

typedef struct {
    const char  *error_msg;
    uint32_t     error_line;
    uint32_t     error_col;
    ExpandFrame  frames[EXPAND_FRAME_MAX];
    uint32_t     frame_top;
} ExpandState;

/* --- The JaclType enum + type-shape registry types (shapes.c / typer.c) --- */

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

#define JACL_SCALAR_VEC_BASE         0xFF00u
#define JACL_IS_SCALAR_TYPE_IDX(idx) ((idx) >= JACL_SCALAR_VEC_BASE && (idx) < 0x10000u)
#define JACL_SCALAR_TYPE_IDX(t)      (JACL_SCALAR_VEC_BASE + (uint32_t)(t))
#define JACL_TYPE_IDX_TO_SCALAR(idx) ((JaclType)((idx) - JACL_SCALAR_VEC_BASE))

typedef struct {
  const char* name;
  uint32_t    name_len;
  JaclType    type;
  uint32_t    struct_type_idx;
  uint32_t    offset;
  uint32_t    size;
  uint32_t    alignment;
  bool        is_mutable;
  uint32_t    buf_len;
} StructTypeField;

typedef struct {
  const char*     name;
  uint32_t        name_len;
  uint32_t        field_count;
  uint32_t        total_size;
  uint32_t        alignment;
  StructTypeField fields[];
} StructTypeDef;

typedef enum {
  TYPE_SHAPE_NONE = 0,
  TYPE_SHAPE_STRUCT,
  TYPE_SHAPE_CTX,
  TYPE_SHAPE_BUF,
  TYPE_SHAPE_PTR,
  TYPE_SHAPE_SLICE,
  TYPE_SHAPE_TYPED_ARR,
  TYPE_SHAPE_FNPTR
} TypeShapeKind;

typedef struct {
  TypeShapeKind kind;
  union {
    StructTypeDef* struct_def;
    struct { uint32_t len; uint32_t elem_idx; } buf;
    struct { uint32_t pointee_idx; } ptr;
    struct { uint32_t elem_idx; } slice;
    struct { uint32_t elem_idx; } tarr;
    struct { uint32_t params_off; uint16_t param_count; uint32_t return_idx; } fnptr;
  } u;
} TypeShape;

struct StructTypeRegistry {
  StructTypeDef** defs;
  TypeShape*      shapes;
  uint32_t        count;
  uint32_t        capacity;
  arena_t*        arena;
  uint32_t        ctx_type_idx;
  uint32_t*       fnptr_param_pool;
  uint32_t        fnptr_param_count;
  uint32_t        fnptr_param_cap;
};








/* Arena-backed growable table of GlobalArity entries. Embedders that
 * call jacl_eval more than once stash one of these on their JaclVM so
 * proc declarations accumulate across calls; grown lazily by
 * compiler_compile when the per-compile table outpaces capacity. */














#define COMPILER_MODULE_BINDINGS_MAX 64



/* Bitmap helpers for inline struct slot tracking */
#define BITMAP_SET(bm, idx) ((bm)[(idx) / 8] |=  (uint8_t)(1u << ((idx) % 8)))
#define BITMAP_CLR(bm, idx) ((bm)[(idx) / 8] &= (uint8_t)~(1u << ((idx) % 8)))
#define BITMAP_GET(bm, idx) (((bm)[(idx) / 8] >> ((idx) % 8)) & 1u)





typedef enum {
    STREAM_PULL_VALUE,
    STREAM_PULL_EXHAUSTED,
    STREAM_PULL_ERROR
} StreamPullResult;

/* ========================================================================
 * Function declarations
 *
 * Generated from: gcc -aux-info on src/jacl.c
 * Grouped by source file in unity build order.
 * ======================================================================== */
/* --- syntax.c --- */
extern void macro_table_init (MacroTable *t);
extern MacroEntry *macro_table_lookup (MacroTable *t, const char *name, uint32_t name_len);
extern void macro_table_release (MacroTable *t);
extern bool macro__is_special_form (const char *name, uint32_t len);
extern const char *(*jacl_macro_stage_hook)(MacroEntry *entry, AstNode *call, arena_t *arena,
                                            AstNode **out, SourcePos *err_at);
extern void (*jacl_macro_stage_release_hook)(MacroEntry *entry);
extern JaclVal (*jacl_interpret_hook)(JaclVal src);
extern void jacl_install_temen_interpret_hook(void);
extern const char *ast_expand_macros(AstNode **program, uint32_t count,
                                     MacroTable *macros, arena_t *arena,
                                     ExpandState *es,
                                     uint32_t *out_error_line,
                                     uint32_t *out_error_col);

/* --- lexer.c --- */
extern void lexer__arr_init (TokenArray *arr, arena_t *arena);
extern void lexer__arr_push (TokenArray *arr, Token tok);
extern void lexer__init (Lexer *lex, const char *source, arena_t *arena);
extern char lexer__peek (Lexer *lex);
extern char lexer__advance (Lexer *lex);
extern Token lexer__make_token (Lexer *lex, TokenType type, uint32_t start_offset, uint32_t start_line, uint32_t start_col);
extern void strbuf_init (StringBuf *sb, arena_t *arena);
extern void strbuf_push (StringBuf *sb, char c);
extern uint32_t lexer__encode_utf8 (uint32_t cp, char *out);
extern int lexer__hex_digit (char c);
extern int lexer__is_word_start (char c);
extern int lexer__is_word_char (char c);
extern int lexer__is_word_char_no_arrow (Lexer *lex);
extern int lexer__is_operator_char (char c);
extern const char *lexer__unexpected_char_msg (Lexer *lex, char c);
extern const char *lexer__handle_escape (Lexer *lex, StringBuf *sb);
extern void lexer__skip_to_string_end (Lexer *lex);
extern void lexer__lex_number (Lexer *lex, TokenArray *arr, uint32_t *error_count);
extern int lexer__maybe_lex_neg_number (Lexer *lex, TokenArray *arr, uint32_t *error_count);
extern void lexer__lex_string_body (Lexer *lex, TokenArray *arr, uint32_t *error_count, uint32_t str_start, uint32_t str_line, uint32_t str_col, int mode);
extern void lexer__lex_interp_expr (Lexer *lex, TokenArray *arr, uint32_t *error_count);
extern void lexer__lex_interp_infix (Lexer *lex, TokenArray *arr, uint32_t *error_count);
extern LexResult lexer_lex (const char *source, arena_t *arena);

/* --- ast.c --- */
extern AstNode *ast_alloc (arena_t *arena);
extern AstNode **ast_alloc_array (arena_t *arena, uint32_t count);
extern void ast__buf_init (AstStrBuf *b, arena_t *arena);
extern void ast__buf_ensure (AstStrBuf *b, uint32_t extra);
extern void ast__buf_char (AstStrBuf *b, char c);
extern void ast__buf_str (AstStrBuf *b, const char *s, uint32_t len);
extern void ast__buf_cstr (AstStrBuf *b, const char *s);
extern const char *ast__buf_finish (AstStrBuf *b);
extern void ast__buf_escaped_char (AstStrBuf *b, char c);
extern int ast__needs_quoting (const char *s, uint32_t len);
extern void ast__pp_node (AstStrBuf *b, AstNode *node);
extern const char *ast_pretty_print (AstNode *node, arena_t *arena);
extern const char *ast_pretty_print_program (AstNode **nodes, uint32_t count, arena_t *arena);

/* --- parser.c --- */
extern void parser__arr_init (NodeArray *arr, arena_t *arena);
extern void parser__arr_push (NodeArray *arr, AstNode *node);
extern void parser__init (Parser *p, LexResult tokens, arena_t *arena);
extern Token *parser__peek (Parser *p);
extern Token *parser__advance (Parser *p);
extern int parser__at_end (Parser *p);
extern SourcePos parser__token_start (Token *tok);
extern SourcePos parser__token_end (Token *tok);
extern AstNode *parser__error (Parser *p, const char *message, Token *tok);
extern void parser__skip_newlines (Parser *p);
extern void parser__sync_bracket (Parser *p);
extern AstNode *parser__parse_atom (Parser *p);
extern AstNode *parser__parse_command (Parser *p);
extern int parser__is_operator (Token *tok);
extern AstNode *parser__maybe_arrow_access (Parser *p, AstNode *expr);
extern AstNode *parser__parse_expr (Parser *p);
extern int parser__is_command_end (Parser *p);
extern int parser__is_operand_end (Parser *p);
extern AstNode *parser__parse_use (Parser *p);
extern const char *parser__parse_inline_struct_type (Parser *p, uint32_t *out_len);
extern AstNode *parser__parse_defstruct (Parser *p);
extern AstNode *parser__parse_proc_params (Parser *p);
extern AstNode *parser__parse_proc_form (Parser *p, AstNode *proc_head);
extern AstNode *parser__parse_if_form (Parser *p, AstNode *if_head);
extern AstNode *parser__parse_while_form (Parser *p, AstNode *while_head);
extern AstNode *parser__parse_cmd_operand (Parser *p);
extern AstNode *parser__parse_cmd_expr (Parser *p);
extern AstNode *parser__parse_block (Parser *p);
extern AstNode *parser__parse_interp_string (Parser *p);
extern ParseResult parser_parse (LexResult tokens, arena_t *arena);

/* --- typer.c --- */

/* The typer's error channel — the captured first error from a pass, plus a count.
 * No longer opaque: a caller has to be able to read it, and every `typer_infer` call site in
 * the tree currently passes NULL (jacl #117). Mirrors the definition in typer.c; the unity
 * build parallels this header rather than including it, so keep the two in sync. */
typedef struct TyperResult {
  uint32_t error_count;
  uint32_t first_error_line;
  uint32_t first_error_col;
  char     first_error[256];   /* "" when error_count == 0 */
} TyperResult;
/* Imported proc signature passed to the typer so cross-module calls
 * narrow to the declared return type instead of dyn. The compiler
 * builds an array of these (one per imported proc name from a
 * `use "path" {names}` destructuring import) by walking AST_USE
 * nodes and reading each dependency module's exports. The typer
 * registers them in its internal proc table during its pre-pass.
 *
 * Definition lives in typer.c so it can be used at typer-internal
 * registration sites without an extra header pull-through. External
 * consumers (this header's clients) only need the opaque pointer. */
struct TyperImportProc;
typedef struct TyperImportProc TyperImportProc;

/* imports/import_count are NULL/0 when there is no module context
 * (single-file compile, macro pre-typing, typer-only test harness).
 * seed_registry is NULL for first-compile / single-shot use; pass a
 * persistent StructTypeRegistry to surface prior compiles' struct +
 * ctx-field declarations to the typer (required for multi-eval
 * embedders so cross-call struct/ctx use type-checks). */
extern void typer_infer (AstNode **nodes, uint32_t count,
                         TyperResult *result_or_null,
                         TyperImportProc *imports, uint32_t import_count,
                         StructTypeRegistry *seed_registry,
                         uint32_t seed_struct_count);

/* --- type_error.c — shared formatters used by both compiler and typer.
 * Each writes to a caller buffer in snprintf style; the reporting
 * machinery is per-pass (compiler__error / typer__error). See
 * TYPE_SYSTEM.md "Type errors — shared formatters, per-pass reporting". */
extern int jacl_format_assign_mismatch (char *buf, size_t bufsz,
                                        JaclType target, JaclType actual,
                                        const char *name, uint32_t name_len);
extern int jacl_format_assign_dyn_named (char *buf, size_t bufsz,
                                         JaclType target,
                                         const char *name, uint32_t name_len);
extern int jacl_format_assign_dyn_unnamed (char *buf, size_t bufsz,
                                           JaclType target);
extern int jacl_format_assign_struct_to_dyn (char *buf, size_t bufsz,
                                             const char *name, uint32_t name_len);
extern int jacl_format_field_mismatch (char *buf, size_t bufsz,
                                       const char *struct_name, uint32_t struct_name_len,
                                       const char *field_name, uint32_t field_name_len,
                                       JaclType expected, JaclType actual);
extern int jacl_format_field_dyn_assign (char *buf, size_t bufsz,
                                         const char *struct_name, uint32_t struct_name_len,
                                         const char *field_name, uint32_t field_name_len,
                                         JaclType expected);
extern int jacl_format_proc_return_mismatch (char *buf, size_t bufsz,
                                             const char *proc_name, uint32_t proc_name_len,
                                             JaclType declared, JaclType actual);
extern int jacl_format_ptr_assign_pointee_mismatch (char *buf, size_t bufsz,
                                                    const char *name, uint32_t name_len);
extern int jacl_format_ptr_arithmetic (char *buf, size_t bufsz);
extern int jacl_format_ptr_compare_pointee_mismatch (char *buf, size_t bufsz);
extern int jacl_format_ptr_cast_bad_first_arg (char *buf, size_t bufsz);
extern int jacl_format_ptr_cast_value_not_u64 (char *buf, size_t bufsz, JaclType actual);
extern int jacl_format_ptr_op_expects_ptr (char *buf, size_t bufsz,
                                           const char *op_name, JaclType actual);
extern int jacl_format_ptr_offset_non_numeric (char *buf, size_t bufsz, JaclType actual);
extern int jacl_format_ptr_diff_expects_two (char *buf, size_t bufsz,
                                             JaclType a, JaclType b);
extern int jacl_format_ptr_diff_pointee_mismatch (char *buf, size_t bufsz);
extern int jacl_format_ptr_deref_struct (char *buf, size_t bufsz);
extern int jacl_format_ptr_null_bad_arg (char *buf, size_t bufsz);

/* --- type keyword / struct-layout helpers (ast.c, shapes.c) --- */
extern bool is_type_keyword (const char *word, size_t len);
extern JaclType type_from_keyword (const char *word, size_t len);
extern const char *type_name (JaclType t);
extern bool is_int_type (JaclType t);
extern bool is_float_type (JaclType t);
extern bool is_numeric_type (JaclType t);
extern bool is_scalar_static_type (JaclType t);
extern bool is_static_type (JaclType t);
extern bool is_unboxed_type (JaclType t);
extern uint32_t struct__type_size (JaclType t, StructTypeRegistry *reg, uint32_t struct_idx);
extern uint32_t struct__type_align (JaclType t, StructTypeRegistry *reg, uint32_t struct_idx);
extern uint64_t compiler__encoding_byte_size (StructTypeRegistry *reg, uint32_t encoded);
extern uint32_t compiler__encoding_align (StructTypeRegistry *reg, uint32_t encoded);
/* persistent_arities is NULL when there is no persistent embedder
 * context. When non-NULL, compiler_compile reads its (entries, count)
 * on entry to seed the per-compile table, and on a successful commit
 * grows the persistent buffer (allocating from persistent_arena) if
 * the compiler accumulated more entries than the persistent capacity
 * holds. Typed proc signatures declared in earlier jacl_eval calls
 * stay visible to later compiles via this mechanism. */


/* --- static capability footprint & `# caps:` manifest (caps.c, #373) --- */
#define JACL_CAPS_MAX_ITEMS 64
#define JACL_CAPS_MAX_NAME  64

typedef struct {
  char     ctx_reads[JACL_CAPS_MAX_ITEMS][JACL_CAPS_MAX_NAME];
  uint32_t ctx_read_count;
  char     ctx_writes[JACL_CAPS_MAX_ITEMS][JACL_CAPS_MAX_NAME];
  uint32_t ctx_write_count;
  char     bins[JACL_CAPS_MAX_ITEMS][JACL_CAPS_MAX_NAME];
  uint32_t bin_count;
  bool     uses_interpret;
  bool     uses_ptr;
  bool     uses_mut_state;
  bool     dynamic_caps;
  bool     pure;
  bool     overflow;
} JaclCapFootprint;

typedef struct {
  bool     has_manifest;
  char     declared[JACL_CAPS_MAX_ITEMS][JACL_CAPS_MAX_NAME];
  uint32_t declared_count;
  bool     parse_error;
  char     error[256];
} JaclCapManifest;

extern void     jacl_caps_analyze(AstNode **nodes, uint32_t count, JaclCapFootprint *out);
extern void     jacl_caps_parse_manifest(const char *src, JaclCapManifest *out);
extern bool     jacl_caps_check(const JaclCapFootprint *fp, const JaclCapManifest *m,
                                char *err_out, uint32_t err_cap);
extern uint32_t jacl_caps_format_json(const JaclCapFootprint *fp, char *buf, uint32_t cap);

/* --- unified schema declarations & pre-order Unir table builder (schema.c, #371) --- */
#define SCHEMA_MAX_DECLS    128
#define SCHEMA_MAX_TYPES    256
#define SCHEMA_MAX_MEMBERS  64
#define SCHEMA_KEY_MAX      192

typedef enum {
  SCHEMA_KIND_STRUCT = 0,
  SCHEMA_KIND_SUM    = 1,
  SCHEMA_KIND_ALIAS  = 2
} SchemaKind;

typedef enum {
  STYPE_PRIM = 0,
  STYPE_STRUCT,
  STYPE_SUM,
  STYPE_LIST,
  STYPE_ARRAY,
  STYPE_OPTIONAL,
  STYPE_SECRET,
  STYPE_DECIMAL64,
  STYPE_DECIMAL128
} SchemaTypeTag;

typedef struct {
  SchemaTypeTag tag;
  const char*   name;
  uint32_t      name_len;
  uint32_t      elem_idx;
  uint32_t      array_len;
  uint8_t       tag_bytes;
  uint32_t      member_count;
  const char*   member_names[SCHEMA_MAX_MEMBERS];
  uint32_t      member_name_lens[SCHEMA_MAX_MEMBERS];
  uint8_t       member_has_type[SCHEMA_MAX_MEMBERS];
  uint32_t      member_type_idxs[SCHEMA_MAX_MEMBERS];
} SchemaTypeEntry;

typedef struct {
  SchemaTypeEntry entries[SCHEMA_MAX_TYPES];
  char            keys[SCHEMA_MAX_TYPES][SCHEMA_KEY_MAX];
  uint32_t        key_lens[SCHEMA_MAX_TYPES];
  uint32_t        count;
  uint8_t         profile;
  uint32_t        root_idx;
} SchemaTable;

typedef struct {
  const char* name;
  uint32_t    name_len;
  AstNode*    node;
} SchemaDeclRef;

typedef struct {
  SchemaDeclRef decls[SCHEMA_MAX_DECLS];
  uint32_t      count;
} SchemaRegistry;

extern void     schema_reg_init(SchemaRegistry* reg);
extern void     schema_reg_add(SchemaRegistry* reg, AstNode* node);
extern void     schema_reg_collect(SchemaRegistry* reg, AstNode** nodes, uint32_t count);
extern AstNode* schema_reg_find(const SchemaRegistry* reg, const char* name, uint32_t len);
extern bool     schema_is_flat_struct(const SchemaRegistry* reg, AstNode* node);
extern bool     schema_build_table(const SchemaRegistry* reg, const char* name, uint32_t name_len,
                                   SchemaTable* out, char* err, size_t err_cap);

#endif /* JACL_H */
