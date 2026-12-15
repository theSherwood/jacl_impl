/* =========================================================================
 * syntax.c — Pure-arena macro table and TEMEN macro-staging expander.
 *
 * User `defmacro`s expand exclusively through the TEMEN macro-staging hook
 * (`jacl_macro_stage_hook`, installed by the codegen/REPL driver), keeping
 * `src/` free of both the deleted legacy bytecode VM and any direct TEMEN
 * runtime dependency (jacl_impl#271, #338).
 * ========================================================================= */

#ifndef JACL_SYNTAX_C
#define JACL_SYNTAX_C

/* --- Macro table --- */

#define MACRO_TABLE_MAX 64

typedef struct {
    const char  *name;
    uint32_t     name_len;
    uint32_t     param_count;
    bool         variadic;      /* last param is rest-param (receives vec of remaining args) */
    bool         is_builtin;    /* true if registered as an overridable builtin */
    const char **param_names;
    uint32_t    *param_name_lens;
    AstNode     *body;          /* original body AST for staged macro compilation */
    /* #271 item 5: compile-once staging cache owned by the installed stage bridge */
    uint8_t     *staged_bytes;
    size_t       staged_len;
    int64_t      staged_handle; /* -1 = uncompiled; guest code or live installed slot */
    uint8_t      staged_leaf;   /* 1 if guest staged unit is leaf (safe to uninstall) */
} MacroEntry;

typedef struct MacroTable MacroTable;
struct MacroTable {
    MacroEntry entries[MACRO_TABLE_MAX];
    uint32_t   count;
};

/* --- ExpandFrame & ExpandState: per-compilation macro expansion state --- */

typedef struct {
    const char *name;
    uint32_t    name_len;
    uint32_t    line;
    uint32_t    col;
} ExpandFrame;

#define EXPAND_FRAME_MAX 256

typedef struct {
    const char  *error_msg;
    uint32_t     error_line;
    uint32_t     error_col;
    ExpandFrame  frames[EXPAND_FRAME_MAX];
    uint32_t     frame_top;
} ExpandState;

/* --- Macro-table helpers --- */

void macro_table_init(MacroTable *t) {
    t->count = 0;
}

MacroEntry *macro_table_lookup(MacroTable *t, const char *name, uint32_t name_len) {
    for (uint32_t i = 0; i < t->count; i++) {
        if (t->entries[i].name_len == name_len &&
            memcmp(t->entries[i].name, name, name_len) == 0) {
            return &t->entries[i];
        }
    }
    return NULL;
}

bool macro__is_special_form(const char *name, uint32_t len) {
    switch (ast__head_id_for(name, len)) {
        case HEAD_IF:           case HEAD_TO:
        case HEAD_DEF:          case HEAD_MUT:
        case HEAD_SET:          case HEAD_FOR:
        case HEAD_TRY:          case HEAD_PROC:
        case HEAD_WHILE:        case HEAD_BREAK:
        case HEAD_MATCH:        case HEAD_QUOTE:
        case HEAD_SPAWN:        case HEAD_YIELD:
        case HEAD_AWAIT:        case HEAD_RETURN:
        case HEAD_SLEEP:
        case HEAD_DEFMACRO:     case HEAD_CONTINUE:
        case HEAD_PARALLEL:     case HEAD_DEFSTRUCT:
        case HEAD_SYNTAX_QUOTE: return true;
        default:                return false;
    }
}

/* --- Macro-staging hooks (installed by the codegen/REPL driver) --- */

const char *(*jacl_macro_stage_hook)(MacroEntry *entry, AstNode *call, arena_t *arena,
                                     AstNode **out, SourcePos *err_at) = NULL;
void (*jacl_macro_stage_release_hook)(MacroEntry *entry) = NULL;

static void macro_entry_reset_stage(MacroEntry *e) {
    if (jacl_macro_stage_release_hook) jacl_macro_stage_release_hook(e);
    e->staged_bytes  = NULL;
    e->staged_len    = 0;
    e->staged_handle = -1;
    e->staged_leaf   = 0;
}

void macro_table_release(MacroTable *t) {
    if (!t) return;
    for (uint32_t i = 0; i < t->count; i++) {
        macro_entry_reset_stage(&t->entries[i]);
    }
}

/* --- Expansion stack & error formatting --- */

static bool expand__push_frame(ExpandState *es, const char *name,
                               uint32_t name_len,
                               uint32_t line, uint32_t col) {
    if (es->frame_top >= EXPAND_FRAME_MAX) return false;
    es->frames[es->frame_top].name     = name;
    es->frames[es->frame_top].name_len = name_len;
    es->frames[es->frame_top].line     = line;
    es->frames[es->frame_top].col      = col;
    es->frame_top++;
    return true;
}

static void expand__pop_frame(ExpandState *es) {
    if (es->frame_top > 0) es->frame_top--;
}

static const char *expand__build_error_with_chain(ExpandState *es,
                                                  const char *base_msg,
                                                  arena_t *arena) {
    size_t base_len = strlen(base_msg);
    if (es->frame_top == 0) {
        char *buf = (char *)arena_alloc(arena, (uint32_t)(base_len + 1));
        memcpy(buf, base_msg, base_len);
        buf[base_len] = '\0';
        return buf;
    }

    const uint32_t DISPLAY_MAX = 8;
    bool truncated = es->frame_top > DISPLAY_MAX;

    size_t cap = base_len + 64;
    for (uint32_t i = 0; i < es->frame_top; i++)
        cap += es->frames[i].name_len + 80;
    cap += 96;

    char *buf = (char *)arena_alloc(arena, (uint32_t)cap);
    size_t n = 0;
    memcpy(buf + n, base_msg, base_len);
    n += base_len;

    if (!truncated) {
        for (uint32_t i = 0; i < es->frame_top; i++) {
            int w = snprintf(buf + n, cap - n,
                "\n  in expansion of macro `%.*s` at line %u, col %u",
                (int)es->frames[i].name_len, es->frames[i].name,
                es->frames[i].line, es->frames[i].col);
            if (w > 0) n += (size_t)w;
        }
    } else {
        for (uint32_t i = 0; i < 4; i++) {
            int w = snprintf(buf + n, cap - n,
                "\n  in expansion of macro `%.*s` at line %u, col %u",
                (int)es->frames[i].name_len, es->frames[i].name,
                es->frames[i].line, es->frames[i].col);
            if (w > 0) n += (size_t)w;
        }
        {
            int w = snprintf(buf + n, cap - n,
                "\n  ... %u more expansion frames ...",
                es->frame_top - DISPLAY_MAX);
            if (w > 0) n += (size_t)w;
        }
        for (uint32_t i = es->frame_top - 4; i < es->frame_top; i++) {
            int w = snprintf(buf + n, cap - n,
                "\n  in expansion of macro `%.*s` at line %u, col %u",
                (int)es->frames[i].name_len, es->frames[i].name,
                es->frames[i].line, es->frames[i].col);
            if (w > 0) n += (size_t)w;
        }
    }
    buf[n] = '\0';
    return buf;
}

static void expand__set_error(ExpandState *es, const char *msg,
                              uint32_t line, uint32_t col,
                              arena_t *arena) {
    char located[512];
    if (line > 0) {
        snprintf(located, sizeof located, "%u:%u: %s", line, col, msg);
        msg = located;
    }
    es->error_msg  = expand__build_error_with_chain(es, msg, arena);
    es->error_line = line;
    es->error_col  = col;
}

static bool expand__head_is_name(AstNode *node, const char **out_name,
                                 uint32_t *out_len) {
    if (node->type != AST_COMMAND) return false;
    AstNode *head = node->data.command.head;
    if (!head || head->type != AST_LIT_STRING) return false;
    *out_name = head->data.lit_string.value;
    *out_len  = head->data.lit_string.length;
    return true;
}

/* --- Recursive AST expansion --- */

static bool expand__node(AstNode **node_ptr, MacroTable *macros,
                         arena_t *arena, ExpandState *es, uint32_t depth);

static bool expand__block(AstNode *block, MacroTable *macros,
                          arena_t *arena, ExpandState *es, uint32_t depth) {
    if (!block || block->type != AST_BLOCK) return true;
    for (uint32_t i = 0; i < block->data.block.count; i++) {
        if (!expand__node(&block->data.block.commands[i], macros, arena, es, depth))
            return false;
    }
    return true;
}

static bool expand__node(AstNode **node_ptr, MacroTable *macros,
                         arena_t *arena, ExpandState *es, uint32_t depth) {
    AstNode *node = *node_ptr;
    if (!node) return true;

    if (depth > 256) {
        expand__set_error(es, "macro expansion depth limit exceeded",
                          node->start.line, node->start.column, arena);
        return false;
    }

    switch (node->type) {
    case AST_COMMAND: {
        const char *name;
        uint32_t name_len;
        if (expand__head_is_name(node, &name, &name_len)) {
            MacroEntry *entry = macro_table_lookup(macros, name, name_len);
            if (entry) {
                uint32_t argc = node->data.command.arg_count;
                uint32_t min_args = entry->variadic
                    ? (entry->param_count > 0 ? entry->param_count - 1 : 0)
                    : entry->param_count;
                if (entry->variadic ? (argc < min_args) : (argc != entry->param_count)) {
                    char err[256];
                    if (entry->variadic) {
                        snprintf(err, sizeof(err),
                                 "macro '%.*s' expects at least %u arguments but got %u",
                                 (int)name_len, name, min_args, argc);
                    } else {
                        snprintf(err, sizeof(err),
                                 "macro '%.*s' expects %u arguments but got %u",
                                 (int)name_len, name, entry->param_count, argc);
                    }
                    expand__set_error(es, err, node->start.line, node->start.column, arena);
                    return false;
                }

                if (!jacl_macro_stage_hook) {
                    char err[256];
                    snprintf(err, sizeof(err),
                             "macro '%.*s': TEMEN staging hook not installed",
                             (int)name_len, name);
                    expand__set_error(es, err, node->start.line, node->start.column, arena);
                    return false;
                }

                AstNode *expanded = NULL;
                SourcePos err_at = {0};
                const char *serr = jacl_macro_stage_hook(entry, node, arena, &expanded, &err_at);
                if (serr) {
                    char err[256];
                    snprintf(err, sizeof(err), "macro '%.*s': %s", (int)name_len, name, serr);
                    uint32_t at_line = err_at.line ? err_at.line : node->start.line;
                    uint32_t at_col  = err_at.line ? err_at.column : node->start.column;
                    expand__set_error(es, err, at_line, at_col, arena);
                    return false;
                }
                if (!expanded) {
                    expand__set_error(es, "staged macro produced invalid syntax",
                                      node->start.line, node->start.column, arena);
                    return false;
                }

                uint32_t orig_line = node->start.line;
                uint32_t orig_col  = node->start.column;
                *node_ptr = expanded;
                expand__push_frame(es, name, name_len, orig_line, orig_col);
                bool ok = expand__node(node_ptr, macros, arena, es, depth + 1);
                expand__pop_frame(es);
                return ok;
            }
        }

        if (!expand__node(&node->data.command.head, macros, arena, es, depth))
            return false;
        for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
            if (!expand__node(&node->data.command.args[i], macros, arena, es, depth))
                return false;
        }
        return true;
    }

    case AST_BLOCK:
        return expand__block(node, macros, arena, es, depth);

    case AST_QUOTE:
    case AST_SYNTAX_QUOTE:
        return true;

    default:
        return true;
    }
}

/* Kept for callers that previously toggled prelude skipping (now always skipped — codegen
 * lowers prelude forms directly). */
int jacl_expand_skip_prelude = 1;

const char *ast_expand_macros(AstNode **program, uint32_t count,
                              MacroTable *macros, arena_t *arena,
                              ExpandState *es,
                              uint32_t *out_error_line, uint32_t *out_error_col) {
    ExpandState local_es;
    if (!es) {
        memset(&local_es, 0, sizeof(local_es));
        es = &local_es;
    } else {
        es->error_msg  = NULL;
        es->error_line = 0;
        es->error_col  = 0;
        es->frame_top  = 0;
    }

    /* Phase 1: Register all user defmacros (forward references allowed). */
    for (uint32_t i = 0; i < count; i++) {
        AstNode *node = program[i];
        if (!node || node->type != AST_DEFMACRO) continue;

        const char *mname     = node->data.defmacro.name;
        uint32_t    mname_len = node->data.defmacro.name_len;

        if (macro__is_special_form(mname, mname_len)) {
            char err[128];
            snprintf(err, sizeof(err), "defmacro: '%.*s' shadows a special form",
                     (int)mname_len, mname);
            char *msg = (char *)arena_alloc(arena, strlen(err) + 1);
            memcpy(msg, err, strlen(err) + 1);
            *out_error_line = node->start.line;
            *out_error_col  = node->start.column;
            return msg;
        }

        MacroEntry *existing = macro_table_lookup(macros, mname, mname_len);
        if (existing) {
            if (existing->is_builtin) {
                macro_entry_reset_stage(existing);
                existing->param_count     = node->data.defmacro.param_count;
                existing->variadic        = node->data.defmacro.variadic;
                existing->param_names     = node->data.defmacro.param_names;
                existing->param_name_lens = node->data.defmacro.param_name_lens;
                existing->body            = node->data.defmacro.body;
                existing->is_builtin      = false;
                continue;
            }
            char err[128];
            snprintf(err, sizeof(err), "defmacro: '%.*s' already defined",
                     (int)mname_len, mname);
            char *msg = (char *)arena_alloc(arena, strlen(err) + 1);
            memcpy(msg, err, strlen(err) + 1);
            *out_error_line = node->start.line;
            *out_error_col  = node->start.column;
            return msg;
        }

        if (macros->count >= MACRO_TABLE_MAX) {
            *out_error_line = node->start.line;
            *out_error_col  = node->start.column;
            return "too many macro definitions";
        }

        char *name_copy = (char *)arena_alloc(arena, mname_len + 1);
        memcpy(name_copy, mname, mname_len);
        name_copy[mname_len] = '\0';

        MacroEntry *entry = &macros->entries[macros->count++];
        entry->name            = name_copy;
        entry->name_len        = mname_len;
        entry->param_count     = node->data.defmacro.param_count;
        entry->variadic        = node->data.defmacro.variadic;
        entry->param_names     = node->data.defmacro.param_names;
        entry->param_name_lens = node->data.defmacro.param_name_lens;
        entry->body            = node->data.defmacro.body;
        entry->is_builtin      = false;
        entry->staged_bytes    = NULL;
        entry->staged_len      = 0;
        entry->staged_handle   = -1;
        entry->staged_leaf     = 0;
    }

    /* Phase 2: Expand macro calls in non-defmacro statements. */
    for (uint32_t i = 0; i < count; i++) {
        if (!program[i] || program[i]->type == AST_DEFMACRO) continue;
        if (!expand__node(&program[i], macros, arena, es, 0)) {
            *out_error_line = es->error_line;
            *out_error_col  = es->error_col;
            return es->error_msg ? es->error_msg : "macro expansion error";
        }
    }

    return NULL;
}

#endif /* JACL_SYNTAX_C */
