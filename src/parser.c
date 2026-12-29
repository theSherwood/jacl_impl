/*
 * JACL Parser
 *
 * Recursive descent parser producing arena-allocated AST from lexer token
 * stream, with panic mode error recovery.
 */

#ifndef PARSER_C
#define PARSER_C

#include <string.h>

/* -------------------------------------------------------------------------
 * Parse Result
 * ------------------------------------------------------------------------- */

typedef struct {
  AstNode** nodes;        /* arena-allocated array of top-level AST nodes */
  uint32_t  count;        /* number of top-level nodes */
  uint32_t  error_count;  /* number of parse errors */
} ParseResult;

/* -------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */

/**
 * Parse a token stream into an AST.
 *
 * All AST nodes are allocated from the provided arena.
 * The returned node array always has count >= 0.
 */
ParseResult parser_parse(LexResult tokens, arena_t* arena);

/* -------------------------------------------------------------------------
 * Internal: Growable node array backed by arena
 * ------------------------------------------------------------------------- */

#define PARSER_INITIAL_CAP 64

typedef struct {
  AstNode** nodes;
  uint32_t  count;
  uint32_t  cap;
  arena_t*  arena;
} NodeArray;

void parser__arr_init(NodeArray* arr, arena_t* arena) {
  arr->cap   = PARSER_INITIAL_CAP;
  arr->count = 0;
  arr->arena = arena;
  arr->nodes = (AstNode**)arena_alloc(arena, sizeof(AstNode*) * arr->cap);
}

void parser__arr_push(NodeArray* arr, AstNode* node) {
  if (arr->count >= arr->cap) {
    uint32_t new_cap = arr->cap * 2;
    AstNode** new_nodes = (AstNode**)arena_alloc(arr->arena,
                                                  sizeof(AstNode*) * new_cap);
    memcpy(new_nodes, arr->nodes, sizeof(AstNode*) * arr->count);
    arr->nodes = new_nodes;
    arr->cap   = new_cap;
  }
  arr->nodes[arr->count++] = node;
}

/* -------------------------------------------------------------------------
 * Internal: Parser state
 * ------------------------------------------------------------------------- */

typedef struct {
  Token*   tokens;
  uint32_t count;
  uint32_t pos;
  arena_t* arena;
  uint32_t error_count;
  uint32_t syntax_quote_depth;  /* nesting depth for syntax-quote */
} Parser;

void parser__init(Parser* p, LexResult tokens, arena_t* arena) {
  p->tokens      = tokens.tokens;
  p->count       = tokens.count;
  p->pos         = 0;
  p->arena       = arena;
  p->error_count = 0;
  p->syntax_quote_depth = 0;
}

Token* parser__peek(Parser* p) {
  return &p->tokens[p->pos];
}

Token* parser__advance(Parser* p) {
  Token* tok = &p->tokens[p->pos];
  if (tok->type != TOKEN_EOF) {
    p->pos++;
  }
  return tok;
}

int parser__at_end(Parser* p) {
  return p->tokens[p->pos].type == TOKEN_EOF;
}

SourcePos parser__token_start(Token* tok) {
  SourcePos pos;
  pos.line   = tok->line;
  pos.column = tok->column;
  pos.offset = tok->offset;
  return pos;
}

SourcePos parser__token_end(Token* tok) {
  SourcePos pos;
  pos.line   = tok->line;
  pos.column = tok->column + tok->length;
  pos.offset = tok->offset + tok->length;
  return pos;
}

/* -------------------------------------------------------------------------
 * Internal: Error node creation
 * ------------------------------------------------------------------------- */

AstNode* parser__error(Parser* p, const char* message, Token* tok) {
  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_ERROR;
  node->start = parser__token_start(tok);
  node->end   = parser__token_end(tok);
  node->data.error.message = message;
  p->error_count++;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Skip newlines
 * ------------------------------------------------------------------------- */

void parser__skip_newlines(Parser* p) {
  while (parser__peek(p)->type == TOKEN_NEWLINE) {
    parser__advance(p);
  }
}

/* -------------------------------------------------------------------------
 * Internal: Panic mode — sync to matching bracket or newline
 *
 * Called after consuming an opening '[' when error recovery is needed.
 * Skips tokens until matching ']' (tracking bracket depth), newline,
 * or EOF. Respects brace depth to avoid consuming an enclosing '}'.
 * ------------------------------------------------------------------------- */

void parser__sync_bracket(Parser* p) {
  int bracket_depth = 1;
  int brace_depth = 0;
  while (!parser__at_end(p)) {
    TokenType t = parser__peek(p)->type;
    if (t == TOKEN_LBRACKET) {
      bracket_depth++;
    } else if (t == TOKEN_RBRACKET) {
      bracket_depth--;
      if (bracket_depth == 0) {
        parser__advance(p); /* consume matching ] */
        return;
      }
    } else if (t == TOKEN_LBRACE) {
      brace_depth++;
    } else if (t == TOKEN_RBRACE) {
      if (brace_depth == 0) {
        return; /* don't consume — belongs to enclosing block */
      }
      brace_depth--;
    } else if (t == TOKEN_NEWLINE) {
      return; /* sync point for top-level recovery */
    }
    parser__advance(p);
  }
}

/* -------------------------------------------------------------------------
 * Internal: Parse a single atom (literal, variable reference, operator)
 *
 * Returns NULL if the current token is not an atom.
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_atom(Parser* p) {
  Token* tok = parser__peek(p);

  switch (tok->type) {
    case TOKEN_INT: {
      parser__advance(p);
      AstNode* node = ast_alloc(p->arena);
      node->type = AST_LIT_INT;
      node->start = parser__token_start(tok);
      node->end   = parser__token_end(tok);
      /* A literal past INT64_MAX carries its digit span instead of a value (jacl #106):
       * the number is built at run time. `value` stays 0, which every width-checking path
       * already refuses via `big`. */
      node->data.lit_int.value   = tok->is_big ? 0 : tok->payload.int_val;
      node->data.lit_int.big     = tok->is_big ? tok->payload.text : NULL;
      node->data.lit_int.big_len = tok->is_big ? tok->length : 0;
      /* Default to TYPE_I32 — matches the compiler's literal default
       * and the typer's default. The typer will overwrite during
       * its walk for narrowed contexts (e.g., declared i64 binding).
       * Important for macro-expanded literals the typer never visits. */
      node->inferred_type = TYPE_I32;
      return node;
    }
    case TOKEN_FLOAT: {
      parser__advance(p);
      AstNode* node = ast_alloc(p->arena);
      node->type = AST_LIT_FLOAT;
      node->start = parser__token_start(tok);
      node->end   = parser__token_end(tok);
      node->data.lit_float.value = tok->payload.float_val;
      node->inferred_type = TYPE_F32;
      return node;
    }
    case TOKEN_WORD: {
      parser__advance(p);
      AstNode* node = ast_alloc(p->arena);
      node->type = AST_LIT_STRING;
      node->start = parser__token_start(tok);
      node->end   = parser__token_end(tok);
      node->data.lit_string.value  = tok->payload.text;
      node->data.lit_string.length = tok->length;
      node->inferred_type = TYPE_STR;
      return node;
    }
    case TOKEN_STRING: {
      parser__advance(p);
      AstNode* node = ast_alloc(p->arena);
      node->type = AST_LIT_STRING;
      node->start = parser__token_start(tok);
      node->end   = parser__token_end(tok);
      node->data.lit_string.value  = tok->payload.text;
      node->data.lit_string.length = (uint32_t)strlen(tok->payload.text);
      return node;
    }
    case TOKEN_OPERATOR:
    /* Operator tokens — usable as command names */
    case TOKEN_PIPE:
    case TOKEN_BACKSLASH:
    case TOKEN_BANG:
    case TOKEN_DOTDOT:
    case TOKEN_AMP:
    case TOKEN_AND:
    case TOKEN_OR:
    case TOKEN_NOT:
    case TOKEN_TILDE_AT: {
      parser__advance(p);
      AstNode* node = ast_alloc(p->arena);
      node->type = AST_LIT_STRING;
      node->start = parser__token_start(tok);
      node->end   = parser__token_end(tok);
      node->data.lit_string.value  = tok->payload.text;
      node->data.lit_string.length = tok->length;
      return node;
    }
    /* Keyword tokens — usable as command names */
    case TOKEN_STRUCT:
    case TOKEN_PROC:
    case TOKEN_DEFMACRO:
    case TOKEN_SYNTAX_QUOTE:
    case TOKEN_IF:
    case TOKEN_ELIF:
    case TOKEN_ELSE:
    case TOKEN_WHILE:
    case TOKEN_FOR:
    case TOKEN_DEF:
    case TOKEN_MUT:
    case TOKEN_SET:
    case TOKEN_MATCH:
    case TOKEN_RETURN:
    case TOKEN_BREAK:
    case TOKEN_CONTINUE:
    case TOKEN_TRY:
    case TOKEN_CTX:
    case TOKEN_EXTERN: {
      parser__advance(p);
      AstNode* node = ast_alloc(p->arena);
      node->type = AST_LIT_STRING;
      node->start = parser__token_start(tok);
      node->end   = parser__token_end(tok);
      node->data.lit_string.value  = tok->payload.text;
      node->data.lit_string.length = tok->length;
      return node;
    }
    case TOKEN_VAR: {
      parser__advance(p);
      AstNode* node = ast_alloc(p->arena);
      node->type = AST_VAR_REF;
      node->start = parser__token_start(tok);
      node->end   = parser__token_end(tok);
      node->data.var_ref.name   = tok->payload.text;
      node->data.var_ref.length = tok->length - 1; /* exclude '$' */
      return node;
    }
    case TOKEN_CTX_VAR: {
      /* $$field → [. $ctx "field"] (#369) */
      parser__advance(p);
      SourcePos s = parser__token_start(tok);
      SourcePos e = parser__token_end(tok);
      AstNode* ctx_ref = ast_alloc(p->arena);
      ctx_ref->type = AST_VAR_REF;
      ctx_ref->start = s;
      ctx_ref->end   = e;
      ctx_ref->data.var_ref.name   = "ctx";
      ctx_ref->data.var_ref.length = 3;

      AstNode* field_lit = ast_alloc(p->arena);
      field_lit->type = AST_LIT_STRING;
      field_lit->start = s;
      field_lit->end   = e;
      field_lit->data.lit_string.value  = tok->payload.text;
      field_lit->data.lit_string.length = tok->length - 2; /* exclude '$$' */

      AstNode* dot_head = ast_alloc(p->arena);
      dot_head->type = AST_LIT_STRING;
      dot_head->start = s;
      dot_head->end   = e;
      dot_head->data.lit_string.value  = ".";
      dot_head->data.lit_string.length = 1;

      AstNode** args = ast_alloc_array(p->arena, 2);
      args[0] = ctx_ref;
      args[1] = field_lit;

      AstNode* node = ast_alloc(p->arena);
      node->type  = AST_COMMAND;
      node->start = s;
      node->end   = e;
      node->data.command.head      = dot_head;
      node->data.command.head_id   = HEAD_DOT;
      node->data.command.args      = args;
      node->data.command.arg_count = 2;
      return node;
    }
    case TOKEN_CARET_WORD: {
      /* ^identifier — only valid inside syntax-quote. Produces a
         var-ref AST node flagged as caret so hygiene stamping skips
         it and the identifier resolves in the caller's scope (mark 0)
         rather than the macro's freshly-minted scope mark. */
      if (p->syntax_quote_depth == 0) {
        parser__advance(p);
        return parser__error(p, "'^' identifier can only be used inside syntax-quote", tok);
      }
      parser__advance(p);
      AstNode* node = ast_alloc(p->arena);
      node->type = AST_VAR_REF;
      node->start = parser__token_start(tok);
      node->end   = parser__token_end(tok);
      node->data.var_ref.name   = tok->payload.text;
      node->data.var_ref.length = tok->length - 1; /* exclude '^' */
      node->is_caret = 1;
      return node;
    }
    default:
      return NULL;
  }
}

/* -------------------------------------------------------------------------
 * Internal: Forward declarations for mutual recursion
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_expr(Parser* p);
AstNode* parser__parse_block(Parser* p);
AstNode* parser__parse_interp_string(Parser* p);
AstNode* parser__parse_proc_form(Parser* p, AstNode* proc_head);
static AstNode* parser__parse_shell_cmd(Parser* p, int in_brackets);
static AstNode* parser__parse_spread(Parser* p, const char* what);
static int parser__dotdot_is_bare(Parser* p);

/* -------------------------------------------------------------------------
 * Internal: Parse bracketed command [cmd arg1 arg2]
 *
 * Called when the current token is TOKEN_LBRACKET.
 * Returns AST_COMMAND on success, AST_ERROR on failure.
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_command(Parser* p) {
  Token* open = parser__advance(p); /* consume '[' */
  SourcePos cmd_start = parser__token_start(open);

  /* Empty brackets [] → empty command node (used for proc param lists) */
  if (parser__peek(p)->type == TOKEN_RBRACKET) {
    Token* close = parser__advance(p);
    AstNode* empty_head = ast_alloc(p->arena);
    empty_head->type = AST_LIT_STRING;
    empty_head->start = parser__token_start(open);
    empty_head->end   = parser__token_start(close);
    empty_head->data.lit_string.value  = "";
    empty_head->data.lit_string.length = 0;

    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_COMMAND;
    node->start = parser__token_start(open);
    node->end   = parser__token_end(close);
    node->data.command.head      = empty_head;
    node->data.command.head_id   = HEAD_NONE;
    node->data.command.args      = NULL;
    node->data.command.arg_count = 0;
    return node;
  }

  /* `[!cmd args...]`: a shell command as a value, the node `!cmd args...` is in command mode. */
  if (parser__peek(p)->type == TOKEN_BANG) {
    AstNode* sh = parser__parse_shell_cmd(p, 1);
    if (sh->type == AST_ERROR) { parser__sync_bracket(p); return sh; }
    if (parser__peek(p)->type != TOKEN_RBRACKET) {
      AstNode* err = parser__error(p, "expected ']' to close [!cmd ...]", open);
      parser__sync_bracket(p);
      return err;
    }
    parser__advance(p); /* consume ']' */
    return sh;
  }

  /* Parse head (command name) */
  TokenType head_token_type = parser__peek(p)->type;
  AstNode* head = parser__parse_expr(p);
  if (head == NULL) {
    AstNode* err = parser__error(p, "expected command name after '['", open);
    err->end = parser__token_end(parser__peek(p));
    parser__sync_bracket(p);
    return err;
  }

  /* Inline anonymous proc literal: [proc {params} {body}] or
   * [proc {params} type {body}]. This is an expression position, so only the
   * ANONYMOUS form is meaningful (a single-use closure value); a named proc is
   * a definition and belongs at statement level. `\` desugars to exactly this
   * shape, so allowing it here makes `\` demonstrably pure sugar (TYPED_CLOSURES_DESIGN.md). */
  if (head_token_type == TOKEN_PROC) {
    if (parser__peek(p)->type != TOKEN_LBRACE) {
      AstNode* err = parser__error(p,
          "inline proc must be anonymous: [proc {params} {body}]", open);
      parser__sync_bracket(p);
      return err;
    }
    AstNode* proc = parser__parse_proc_form(p, head);
    if (proc->type == AST_ERROR) { parser__sync_bracket(p); return proc; }
    if (parser__peek(p)->type != TOKEN_RBRACKET) {
      AstNode* err = parser__error(p, "expected ']' to close inline proc", open);
      parser__sync_bracket(p);
      return err;
    }
    parser__advance(p); /* consume ']' */
    return proc;
  }
  if (head_token_type == TOKEN_EXTERN) {
    AstNode* err = parser__error(p, "extern must be used at top level: extern [type] name {params}", open);
    parser__sync_bracket(p);
    return err;
  }
  if (head_token_type == TOKEN_OPERATOR &&
      head->type == AST_LIT_STRING &&
      head->data.lit_string.length == 1 &&
      head->data.lit_string.value[0] == '.') {
    AstNode* err = parser__error(p, "use $struct->field instead of [. $struct field]", open);
    parser__sync_bracket(p);
    return err;
  }

  /* Parse arguments until ] or EOF */
  NodeArray args;
  parser__arr_init(&args, p->arena);

  while (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACKET) {
    /* On newline: peek ahead for ] to allow trailing newlines before ] */
    if (parser__peek(p)->type == TOKEN_NEWLINE) {
      uint32_t saved_pos = p->pos;
      while (parser__peek(p)->type == TOKEN_NEWLINE) {
        parser__advance(p);
      }
      if (parser__peek(p)->type == TOKEN_RBRACKET) {
        break; /* ] found after newlines */
      }
      /* No ] — unclosed bracket, restore to newline for recovery */
      p->pos = saved_pos;
      break;
    }
    /* Spread expression: ..expr */
    if (parser__peek(p)->type == TOKEN_DOTDOT) {
      AstNode* spread = parser__parse_spread(p, "expected expression after '..' in spread");
      if (spread->type == AST_ERROR) { parser__sync_bracket(p); return spread; }
      parser__arr_push(&args, spread);
      continue;
    }
    AstNode* arg = parser__parse_expr(p);
    if (arg == NULL) {
      break;
    }
    parser__arr_push(&args, arg);
  }

  /* Expect closing bracket */
  if (parser__peek(p)->type != TOKEN_RBRACKET) {
    AstNode* err = parser__error(p, "expected ']' to close command", open);
    if (p->pos > 0) {
      err->end = parser__token_end(&p->tokens[p->pos - 1]);
    }
    parser__sync_bracket(p);
    return err;
  }
  Token* close = parser__advance(p); /* consume ']' */

  /* Build AST_COMMAND node */
  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_COMMAND;
  node->start = cmd_start;
  node->end   = parser__token_end(close);
  node->data.command.head      = head;
  node->data.command.head_id   = ast__compute_head_id(head);
  node->data.command.args      = args.nodes;
  node->data.command.arg_count = args.count;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Check if a token is a symbolic operator
 *
 * Uniform operator set used in {} mode:
 *   TOKEN_OPERATOR: +, -, *, /, %, ==, !=, <, >, <=, >=
 *   TOKEN_AND: &&   TOKEN_OR: ||   TOKEN_PIPE: |
 * ------------------------------------------------------------------------- */

int parser__is_operator(Token* tok) {
  return tok->type == TOKEN_OPERATOR
      || tok->type == TOKEN_AND
      || tok->type == TOKEN_OR
      || tok->type == TOKEN_PIPE
;
}

/* -------------------------------------------------------------------------
 * Internal: Postfix arrow field access ($expr->field)
 *
 * If the next token is TOKEN_ARROW, wraps expr in [. expr field].
 * Loops for chained access: $a->b->c becomes [. [. $a b] c].
 * Returns the original expr unchanged if no arrow follows.
 * ------------------------------------------------------------------------- */

AstNode* parser__maybe_arrow_access(Parser* p, AstNode* expr) {
  while (!parser__at_end(p) &&
         parser__peek(p)->type == TOKEN_ARROW) {
    Token* arrow = parser__advance(p); /* consume '->' */

    Token* rhs_tok = parser__peek(p);
    AstNode* rhs = NULL;
    SourcePos rhs_end;
    if (rhs_tok->type == TOKEN_WORD) {
      /* Classic field access: $x->field — RHS is a string literal. */
      parser__advance(p);
      rhs = ast_alloc(p->arena);
      rhs->type = AST_LIT_STRING;
      rhs->start = parser__token_start(rhs_tok);
      rhs->end   = parser__token_end(rhs_tok);
      rhs->data.lit_string.value  = rhs_tok->payload.text;
      rhs->data.lit_string.length = rhs_tok->length;
      rhs_end = rhs->end;
    } else if (rhs_tok->type == TOKEN_INT) {
      /* Buf element access: $buf->N — RHS is an int literal. The
       * typer/compiler dispatch on the receiver's type (TYPE_BUF →
       * element access; other types → today the typer reports a
       * field-not-found error, which is fine).  See BUFFER_DESIGN.md
       * M3. */
      parser__advance(p);
      rhs = ast_alloc(p->arena);
      rhs->type = AST_LIT_INT;
      rhs->start = parser__token_start(rhs_tok);
      rhs->end   = parser__token_end(rhs_tok);
      rhs->data.lit_int.value   = rhs_tok->is_big ? 0 : rhs_tok->payload.int_val;
      rhs->data.lit_int.big     = rhs_tok->is_big ? rhs_tok->payload.text : NULL;
      rhs->data.lit_int.big_len = rhs_tok->is_big ? rhs_tok->length : 0;
      rhs->inferred_type = TYPE_I32;
      rhs_end = rhs->end;
    } else if (rhs_tok->type == TOKEN_VAR) {
      /* Dynamic buf element access: $buf->$idx — RHS is a var ref.
       * The chain compiler computes a runtime byte offset via
       * OP_PTR_OFFSET steps. The typer requires the var to type as an
       * integer. See docs/TYPE_REGISTRY_REFACTOR.md. */
      parser__advance(p);
      rhs = ast_alloc(p->arena);
      rhs->type = AST_VAR_REF;
      rhs->start = parser__token_start(rhs_tok);
      rhs->end   = parser__token_end(rhs_tok);
      /* TOKEN_VAR's payload.text already skips the leading '$' (set
       * in lexer at the TOKEN_VAR construction). The token length
       * still counts the '$', so subtract 1 for the name length. */
      rhs->data.var_ref.name   = rhs_tok->payload.text;
      rhs->data.var_ref.length = rhs_tok->length - 1;
      rhs_end = rhs->end;
    } else if (rhs_tok->type == TOKEN_CTX_VAR) {
      /* Dynamic access with $ctx field index: $buf->$$idx */
      parser__advance(p);
      SourcePos ts = parser__token_start(rhs_tok);
      SourcePos te = parser__token_end(rhs_tok);
      AstNode* dh = ast_alloc(p->arena);
      dh->type = AST_LIT_STRING;
      dh->start = ts; dh->end = te;
      dh->data.lit_string.value = ".";
      dh->data.lit_string.length = 1;
      AstNode* cv = ast_alloc(p->arena);
      cv->type = AST_VAR_REF;
      cv->start = ts; cv->end = te;
      cv->data.var_ref.name = "ctx";
      cv->data.var_ref.length = 3;
      AstNode* fn = ast_alloc(p->arena);
      fn->type = AST_LIT_STRING;
      fn->start = ts; fn->end = te;
      fn->data.lit_string.value = rhs_tok->payload.text;
      fn->data.lit_string.length = rhs_tok->length - 2;
      AstNode** da = (AstNode**)arena_alloc(p->arena, 2 * sizeof(AstNode*));
      da[0] = cv; da[1] = fn;
      rhs = ast_alloc(p->arena);
      rhs->type = AST_COMMAND;
      rhs->start = ts; rhs->end = te;
      rhs->data.command.head = dh;
      rhs->data.command.args = da;
      rhs->data.command.arg_count = 2;
      rhs->data.command.head_id = HEAD_DOT;
      rhs_end = te;
    } else {
      return parser__error(p, "expected field name, integer index, or "
                              "$var dynamic index after '->'", arrow);
    }

    /* Build "." head */
    AstNode* dot_head = ast_alloc(p->arena);
    dot_head->type = AST_LIT_STRING;
    dot_head->start = parser__token_start(arrow);
    dot_head->end   = parser__token_end(arrow);
    dot_head->data.lit_string.value  = ".";
    dot_head->data.lit_string.length = 1;

    /* Build [. expr rhs] command */
    AstNode** args = ast_alloc_array(p->arena, 2);
    args[0] = expr;
    args[1] = rhs;

    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_COMMAND;
    node->start = expr->start;
    node->end   = rhs_end;
    node->data.command.head      = dot_head;
    node->data.command.head_id   = HEAD_DOT;
    node->data.command.args      = args;
    node->data.command.arg_count = 2;

    expr = node;
  }
  return expr;
}


/* -------------------------------------------------------------------------
 * Internal: Parse a single expression
 *
 * Dispatches based on the current token:
 *   TOKEN_LBRACKET  → parse_command
 *   TOKEN_LPAREN    → parse_infix
 *   atom tokens     → parse_atom
 *   otherwise       → NULL
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_expr(Parser* p) {
  Token* tok = parser__peek(p);
  AstNode* result = NULL;

  switch (tok->type) {
    case TOKEN_LBRACKET:
      result = parser__parse_command(p);
      break;

    case TOKEN_LPAREN: {
      /* §12: `()` infix mode was removed. Consume the `(` so the error
         points at it, then advance past the offending region so the
         parser can keep recovering. */
      Token* lp = parser__advance(p);
      result = parser__error(p,
          "'(' is not valid here — `()` infix mode was removed; use `[]` "
          "for value expressions (e.g. `[+ 1 2]`, `[?. $m field]`, "
          "`[range 1 5]`) or `$[...]` for string interpolation", lp);
      /* Skip past matching ')' or end-of-line to resume parsing. */
      int depth = 1;
      while (!parser__at_end(p)) {
        TokenType t = parser__peek(p)->type;
        if (t == TOKEN_LPAREN) depth++;
        else if (t == TOKEN_RPAREN) { depth--; if (depth == 0) { parser__advance(p); break; } }
        else if (t == TOKEN_NEWLINE) break;
        parser__advance(p);
      }
      break;
    }

    case TOKEN_LBRACE:
      result = parser__parse_block(p);
      break;

    case TOKEN_STRING_BEGIN:
      result = parser__parse_interp_string(p);
      break;

    case TOKEN_QUOTE: {
      Token* kw = parser__advance(p);
      AstNode* child = parser__parse_expr(p);
      if (child == NULL) {
        return parser__error(p, "expected expression after 'quote'", kw);
      }
      AstNode* node = ast_alloc(p->arena);
      node->type  = AST_QUOTE;
      node->start = parser__token_start(kw);
      node->end   = child->end;
      node->data.quote.child = child;
      result = node;
      break;
    }

    case TOKEN_SYNTAX_QUOTE: {
      Token* kw = parser__advance(p);
      p->syntax_quote_depth++;
      AstNode* child = parser__parse_expr(p);
      p->syntax_quote_depth--;
      if (child == NULL) {
        return parser__error(p, "expected expression after 'syntax-quote'", kw);
      }
      AstNode* node = ast_alloc(p->arena);
      node->type  = AST_SYNTAX_QUOTE;
      node->start = parser__token_start(kw);
      node->end   = child->end;
      node->data.syntax_quote.child = child;
      result = node;
      break;
    }

    case TOKEN_NOT: {
      if (p->syntax_quote_depth == 1) {
        Token* op = parser__advance(p);
        p->syntax_quote_depth--;
        AstNode* child = parser__parse_expr(p);
        p->syntax_quote_depth++;
        if (child == NULL) {
          return parser__error(p, "expected expression after '~'", op);
        }
        AstNode* node = ast_alloc(p->arena);
        node->type  = AST_UNQUOTE;
        node->start = parser__token_start(op);
        node->end   = child->end;
        node->data.unquote.child = child;
        result = node;
        break;
      }
      /* depth 0 or > 1: fall through to atom (operator literal) */
      result = parser__parse_atom(p);
      break;
    }

    case TOKEN_TILDE_AT: {
      if (p->syntax_quote_depth == 1) {
        Token* op = parser__advance(p);
        p->syntax_quote_depth--;
        AstNode* child = parser__parse_expr(p);
        p->syntax_quote_depth++;
        if (child == NULL) {
          return parser__error(p, "expected expression after '~@'", op);
        }
        AstNode* node = ast_alloc(p->arena);
        node->type  = AST_UNQUOTE_SPLICING;
        node->start = parser__token_start(op);
        node->end   = child->end;
        node->data.unquote_splicing.child = child;
        result = node;
        break;
      }
      if (p->syntax_quote_depth == 0) {
        parser__advance(p);
        return parser__error(p, "'~@' can only be used inside syntax-quote", tok);
      }
      /* depth > 1: treat as literal */
      result = parser__parse_atom(p);
      break;
    }

    case TOKEN_INT:
    case TOKEN_FLOAT:
    case TOKEN_WORD:
    case TOKEN_STRING:
    case TOKEN_OPERATOR:
    case TOKEN_VAR:
    case TOKEN_CTX_VAR:
    case TOKEN_CARET_WORD:
    /* New operator tokens */
    case TOKEN_PIPE:
    case TOKEN_BACKSLASH:
    case TOKEN_BANG:
    case TOKEN_DOTDOT:
    case TOKEN_AMP:
    case TOKEN_AND:
    case TOKEN_OR:
    /* New keyword tokens */
    case TOKEN_STRUCT:
    case TOKEN_PROC:
    case TOKEN_DEFMACRO:
    case TOKEN_IF:
    case TOKEN_ELIF:
    case TOKEN_ELSE:
    case TOKEN_WHILE:
    case TOKEN_FOR:
    case TOKEN_DEF:
    case TOKEN_MUT:
    case TOKEN_SET:
    case TOKEN_MATCH:
    case TOKEN_RETURN:
    case TOKEN_BREAK:
    case TOKEN_CONTINUE:
    case TOKEN_TRY:
    case TOKEN_CTX:
    case TOKEN_EXTERN:
      result = parser__parse_atom(p);
      break;

    case TOKEN_ERROR: {
      /* Lexer-level error token (e.g. a stray '=' / ':' / '::'). Surface the
       * lexer's message as a parse error so it is always reported. */
      Token* bad = parser__advance(p);
      return parser__error(p,
          bad->payload.error_msg ? bad->payload.error_msg : "invalid token",
          bad);
    }

    default:
      return NULL;
  }

  /* Postfix arrow field access: expr->field */
  if (result != NULL && result->type != AST_ERROR) {
    result = parser__maybe_arrow_access(p, result);
  }
  return result;
}

/* -------------------------------------------------------------------------
 * Internal: Check if current token ends a command
 * ------------------------------------------------------------------------- */

int parser__is_command_end(Parser* p) {
  TokenType t = parser__peek(p)->type;
  return t == TOKEN_NEWLINE || t == TOKEN_SEMICOLON || t == TOKEN_COMMA
      || t == TOKEN_EOF || t == TOKEN_RBRACE;
}

/* Check if current token ends a command operand (command-end OR operator) */
int parser__is_operand_end(Parser* p) {
  if (parser__is_command_end(p)) return 1;
  return parser__is_operator(parser__peek(p));
}

/* Check if current token ends a shell command operand.
 * Shell commands stop at pipe/and/or/amp but NOT at general operators like - */
int parser__is_shell_cmd_end(Parser* p) {
  if (parser__is_command_end(p)) return 1;
  TokenType t = parser__peek(p)->type;
  return t == TOKEN_PIPE || t == TOKEN_AND || t == TOKEN_OR || t == TOKEN_AMP;
}

/* -------------------------------------------------------------------------
 * Internal: Parse use declaration
 *
 * Two forms:
 *   use "./path.jacl" name        — module binding (bind module to name)
 *   use "./path.jacl" {a, b, c}   — destructuring (import specific names)
 *
 * Called when the current token is TOKEN_USE.
 * Returns AST_USE on success, AST_ERROR on failure.
 * ------------------------------------------------------------------------- */

static int parser__is_hex_64(const char* s, uint32_t len) {
  if (len != 64) return 0;
  for (uint32_t i = 0; i < 64; i++) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
      return 0;
  }
  return 1;
}

AstNode* parser__parse_use(Parser* p) {
  Token* use_tok = parser__advance(p); /* consume 'use' */
  SourcePos start = parser__token_start(use_tok);

  /* Expect string literal, or bare `#blake3:<64-hex>` / `@petname/path#blake3:<64-hex>` (#374). */
  Token* path_tok = parser__peek(p);
  const char* path = NULL;
  uint32_t path_len = 0;
  if (path_tok->type == TOKEN_STRING) {
    parser__advance(p);
    path = path_tok->payload.text;
    path_len = (uint32_t)strlen(path);
  } else if (path_tok->type == TOKEN_WORD && path_tok->length > 0 &&
             (path_tok->payload.text[0] == '#' || path_tok->payload.text[0] == '@')) {
    parser__advance(p);
    path_len = path_tok->length;
    char* copy = (char*)arena_alloc(p->arena, (size_t)path_len + 1);
    memcpy(copy, path_tok->payload.text, path_len);
    copy[path_len] = '\0';
    path = copy;
  } else {
    return parser__error(p, "'use' path must be a string literal", path_tok);
  }

  /* Validate content-addressed `#blake3:<64-hex>` and pinned `@petname/path#blake3:<64-hex>`. */
  if (path_len > 0 && path[0] == '#') {
    if (path_len != 8 + 64 || memcmp(path, "#blake3:", 8) != 0 ||
        !parser__is_hex_64(path + 8, path_len - 8)) {
      return parser__error(p, "'use' content pin must be #blake3:<64-hex>", path_tok);
    }
  } else if (path_len > 0 && path[0] == '@') {
    const char* hash = NULL;
    for (uint32_t i = 1; i < path_len; i++) {
      if (path[i] == '#') { hash = path + i; break; }
    }
    if (!hash) {
      return parser__error(
          p, "unpinned @petname 'use' is forbidden; pin with #blake3:<64-hex> or use [resolve-pin]",
          path_tok);
    }
    uint32_t rem = (uint32_t)((path + path_len) - hash);
    if (rem != 8 + 64 || memcmp(hash, "#blake3:", 8) != 0 ||
        !parser__is_hex_64(hash + 8, rem - 8)) {
      return parser__error(p, "'use' petname pin must end with #blake3:<64-hex>", path_tok);
    }
  }

  /* Check what follows the path */
  Token* next_tok = parser__peek(p);

  if (next_tok->type == TOKEN_WORD) {
    /* Module binding form: use "path" name */
    parser__advance(p);
    const char* binding_name = next_tok->payload.text;
    uint32_t binding_name_len = next_tok->length;

    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_USE;
    node->start = start;
    node->end   = parser__token_end(next_tok);
    node->data.use_decl.path             = path;
    node->data.use_decl.path_len         = path_len;
    node->data.use_decl.binding_name     = binding_name;
    node->data.use_decl.binding_name_len = binding_name_len;
    node->data.use_decl.names            = NULL;
    node->data.use_decl.name_lens        = NULL;
    node->data.use_decl.name_count       = 0;
    node->data.use_decl.is_module_binding = 1;
    return node;
  }

  if (next_tok->type == TOKEN_LBRACE) {
    /* Destructuring form: use "path" {name1, name2, ...} */
    Token* brace_tok = parser__advance(p); /* consume '{' */

    /* Check for empty name list */
    if (parser__peek(p)->type == TOKEN_RBRACE) {
      Token* close = parser__advance(p);
      AstNode* err = parser__error(p, "use destructuring must not be empty", close);
      err->start = start;
      return err;
    }

    /* Parse names until '}' */
    NodeArray names;
    parser__arr_init(&names, p->arena);

    while (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACE) {
      Token* name_tok = parser__peek(p);
      if (name_tok->type != TOKEN_WORD) {
        return parser__error(p, "expected name in use destructuring", name_tok);
      }
      parser__advance(p);
      parser__arr_push(&names, (AstNode*)(void*)name_tok); /* temp: store Token* */

      /* Optional comma between names */
      if (parser__peek(p)->type == TOKEN_COMMA) {
        parser__advance(p);
      }
    }

    /* Expect closing '}' */
    if (parser__peek(p)->type != TOKEN_RBRACE) {
      return parser__error(p, "expected '}' to close use destructuring", brace_tok);
    }
    Token* close = parser__advance(p);

    /* Build name arrays */
    const char** name_strs = (const char**)arena_alloc(
        p->arena, sizeof(const char*) * names.count);
    uint32_t* name_lens = (uint32_t*)arena_alloc(
        p->arena, sizeof(uint32_t) * names.count);
    for (uint32_t i = 0; i < names.count; i++) {
      Token* t = (Token*)(void*)names.nodes[i];
      name_strs[i] = t->payload.text;
      name_lens[i] = t->length;
    }

    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_USE;
    node->start = start;
    node->end   = parser__token_end(close);
    node->data.use_decl.path             = path;
    node->data.use_decl.path_len         = path_len;
    node->data.use_decl.binding_name     = NULL;
    node->data.use_decl.binding_name_len = 0;
    node->data.use_decl.names            = name_strs;
    node->data.use_decl.name_lens        = name_lens;
    node->data.use_decl.name_count       = names.count;
    node->data.use_decl.is_module_binding = 0;
    return node;
  }

  /* Neither word nor brace — error */
  return parser__error(p, "expected binding name or {names} after use path", next_tok);
}

/* -------------------------------------------------------------------------
 * Internal: Parse struct declaration: struct Name {type field, ...}
 *
 * Called when the current token is TOKEN_STRUCT.
 * Returns AST_DEFSTRUCT on success, AST_ERROR on failure.
 * ------------------------------------------------------------------------- */

/* -------------------------------------------------------------------------
 * Internal: Parse inline struct type: struct{name:type,...}
 *
 * Called after ':' has been consumed and the current token is TOKEN_WORD
 * "struct" followed by TOKEN_LBRACE. Builds a canonical string like
 * "struct{x:i32,y:i32}" in the arena. Returns NULL on error.
 * ------------------------------------------------------------------------- */

const char* parser__parse_inline_struct_type(Parser* p, uint32_t* out_len) {
  /* Surface form: [struct [type name, type name, …]] — a prefix-mode type,
   * consistent with [Vec T] / [Map K V]. The internal canonical key stays
   * struct{name:type,…} (never re-lexed; consumed by the inline-struct
   * registrar). Caller is positioned at the outer '['. */
  parser__advance(p); /* outer '[' */
  Token* sk = parser__peek(p);
  if (!(sk->type == TOKEN_STRUCT ||
        (sk->type == TOKEN_WORD && sk->length == 6 &&
         memcmp(sk->payload.text, "struct", 6) == 0))) {
    parser__error(p, "expected 'struct' in inline struct type", sk);
    return NULL;
  }
  parser__advance(p); /* 'struct' */
  if (parser__peek(p)->type != TOKEN_LBRACKET) {
    parser__error(p, "expected '[' after 'struct' in inline type", parser__peek(p));
    return NULL;
  }
  parser__advance(p); /* field-list '[' */

  char buf[512];
  uint32_t pos = 0;
  memcpy(buf + pos, "struct{", 7); pos += 7;

  int first = 1;
  while (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACKET) {
    if (!first) {
      if (parser__peek(p)->type != TOKEN_COMMA) {
        parser__error(p, "expected ',' between inline struct fields", parser__peek(p));
        return NULL;
      }
      parser__advance(p); /* consume ',' */
      buf[pos++] = ',';
    }
    first = 0;

    /* Field TYPE first: a type word, or a nested [struct [...]]. */
    Token* tn = parser__peek(p);
    const char* type_str; uint32_t type_len;
    if (tn->type == TOKEN_LBRACKET && p->pos + 1 < p->count &&
        (p->tokens[p->pos + 1].type == TOKEN_STRUCT ||
         (p->tokens[p->pos + 1].type == TOKEN_WORD &&
          p->tokens[p->pos + 1].length == 6 &&
          memcmp(p->tokens[p->pos + 1].payload.text, "struct", 6) == 0))) {
      uint32_t nlen = 0;
      type_str = parser__parse_inline_struct_type(p, &nlen);
      if (!type_str) return NULL;
      type_len = nlen;
    } else if (tn->type == TOKEN_WORD) {
      parser__advance(p);
      type_str = tn->payload.text;
      type_len = tn->length;
    } else {
      parser__error(p, "expected field type in inline struct field", tn);
      return NULL;
    }

    /* Field NAME. */
    Token* fname = parser__peek(p);
    if (fname->type != TOKEN_WORD) {
      parser__error(p, "expected field name after type in inline struct", fname);
      return NULL;
    }
    parser__advance(p);

    /* Canonical: name:type */
    if (pos + fname->length + 1 + type_len >= sizeof(buf)) {
      parser__error(p, "inline struct type too long", fname);
      return NULL;
    }
    memcpy(buf + pos, fname->payload.text, fname->length); pos += fname->length;
    buf[pos++] = ':';
    memcpy(buf + pos, type_str, type_len); pos += type_len;
  }

  /* Expect field-list ']' then outer ']'. */
  if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACKET) {
    parser__error(p, "expected ']' to close inline struct fields", parser__peek(p));
    return NULL;
  }
  parser__advance(p);
  if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACKET) {
    parser__error(p, "expected ']' to close [struct …]", parser__peek(p));
    return NULL;
  }
  parser__advance(p);
  buf[pos++] = '}';

  char* result = (char*)arena_alloc(p->arena, pos + 1);
  memcpy(result, buf, pos);
  result[pos] = '\0';
  *out_len = pos;
  return result;
}

/* Parse a bracketed compound field-type annotation inside a `struct` body:
 *   [Buf N T]          -> "Buf{N,T}"
 *   [Ptr T]            -> "Ptr{T}"
 *   [Slice T]          -> "Slice{T}"
 *   [Arr T]            -> "Arr{T}"
 *   [FnPtr {P...} R]   -> "FnPtr{P1,P2->R}"
 * Consumes through the matching ']'. */
static const char* parser__parse_compound_field_type(Parser* p, uint32_t* out_len) {
  parser__advance(p); /* consume '[' */
  Token* head = parser__peek(p);
  if (head->type != TOKEN_WORD) {
    parser__error(p, "expected compound type name after '[' in field type", head);
    return NULL;
  }
  const char* h = head->payload.text;
  uint32_t hl = head->length;
  parser__advance(p);

  char buf[256];
  int n = -1;

  if (hl == 3 && memcmp(h, "Buf", 3) == 0) {
    Token* n_tok = parser__peek(p);
    if (n_tok->type != TOKEN_INT || n_tok->payload.int_val <= 0) {
      parser__error(p, "[Buf N T] N must be a positive integer literal", n_tok);
      return NULL;
    }
    parser__advance(p);
    const char* inner = NULL;
    uint32_t inner_len = 0;
    Token* t_tok = parser__peek(p);
    if (t_tok->type == TOKEN_WORD) {
      inner = t_tok->payload.text;
      inner_len = t_tok->length;
      parser__advance(p);
    } else if (t_tok->type == TOKEN_LBRACKET) {
      inner = parser__parse_compound_field_type(p, &inner_len);
      if (!inner) return NULL;
    } else {
      parser__error(p, "[Buf N T] T must be a type keyword or struct name", t_tok);
      return NULL;
    }
    if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACKET) {
      parser__error(p, "expected ']' to close [Buf N T]", parser__peek(p));
      return NULL;
    }
    parser__advance(p);
    n = snprintf(buf, sizeof(buf), "Buf{%d,%.*s}",
                 (int)n_tok->payload.int_val, (int)inner_len, inner);
  } else if ((hl == 3 && memcmp(h, "Ptr", 3) == 0) ||
             (hl == 5 && memcmp(h, "Slice", 5) == 0) ||
             (hl == 3 && memcmp(h, "Arr", 3) == 0)) {
    const char* inner = NULL;
    uint32_t inner_len = 0;
    Token* t_tok = parser__peek(p);
    if (t_tok->type == TOKEN_WORD) {
      inner = t_tok->payload.text;
      inner_len = t_tok->length;
      parser__advance(p);
    } else if (t_tok->type == TOKEN_LBRACKET) {
      inner = parser__parse_compound_field_type(p, &inner_len);
      if (!inner) return NULL;
    } else {
      parser__error(p, "expected element type inside compound field type", t_tok);
      return NULL;
    }
    if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACKET) {
      parser__error(p, "expected ']' to close compound field type", parser__peek(p));
      return NULL;
    }
    parser__advance(p);
    n = snprintf(buf, sizeof(buf), "%.*s{%.*s}", (int)hl, h, (int)inner_len, inner);
  } else if (hl == 5 && memcmp(h, "FnPtr", 5) == 0) {
    int pos = snprintf(buf, sizeof(buf), "FnPtr{");
    if (!parser__at_end(p) && parser__peek(p)->type == TOKEN_LBRACE) {
      parser__advance(p);
      int first = 1;
      while (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACE) {
        if (parser__peek(p)->type == TOKEN_COMMA) { parser__advance(p); continue; }
        const char* pt = NULL;
        uint32_t ptl = 0;
        if (parser__peek(p)->type == TOKEN_WORD) {
          pt = parser__peek(p)->payload.text;
          ptl = parser__peek(p)->length;
          parser__advance(p);
        } else if (parser__peek(p)->type == TOKEN_LBRACKET) {
          pt = parser__parse_compound_field_type(p, &ptl);
          if (!pt) return NULL;
        } else {
          parser__error(p, "expected parameter type in [FnPtr {P...} R]", parser__peek(p));
          return NULL;
        }
        pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, "%s%.*s",
                        first ? "" : ",", (int)ptl, pt);
        first = 0;
      }
      if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACE) {
        parser__error(p, "expected '}' in [FnPtr {P...} R]", parser__peek(p));
        return NULL;
      }
      parser__advance(p);
    }
    const char* rt = "nil";
    uint32_t rtl = 3;
    if (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACKET) {
      if (parser__peek(p)->type == TOKEN_WORD) {
        rt = parser__peek(p)->payload.text;
        rtl = parser__peek(p)->length;
        parser__advance(p);
      } else if (parser__peek(p)->type == TOKEN_LBRACKET) {
        rt = parser__parse_compound_field_type(p, &rtl);
        if (!rt) return NULL;
      }
    }
    if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACKET) {
      parser__error(p, "expected ']' to close [FnPtr ...]", parser__peek(p));
      return NULL;
    }
    parser__advance(p);
    n = pos + snprintf(buf + pos, sizeof(buf) - (size_t)pos, "->%.*s}", (int)rtl, rt);
  } else {
    parser__error(p, "unsupported compound type in struct field (expected Buf, Ptr, Slice, Arr, or FnPtr)", head);
    return NULL;
  }

  if (n < 0 || (uint32_t)n >= sizeof(buf)) {
    parser__error(p, "compound field type canonical form too long", head);
    return NULL;
  }
  char* result = (char*)arena_alloc(p->arena, (uint32_t)n + 1);
  memcpy(result, buf, (uint32_t)n);
  result[n] = '\0';
  *out_len = (uint32_t)n;
  return result;
}

AstNode* parser__parse_defstruct(Parser* p) {
  Token* kw_tok = parser__advance(p); /* consume 'struct'/'defstruct' */
  SourcePos start = parser__token_start(kw_tok);

  /* Expect struct name (a word) */
  Token* name_tok = parser__peek(p);
  if (name_tok->type != TOKEN_WORD) {
    return parser__error(p, "expected struct name after 'struct'", name_tok);
  }
  parser__advance(p);
  const char* struct_name = name_tok->payload.text;
  uint32_t struct_name_len = name_tok->length;

  const char** field_names = NULL;
  uint32_t* field_name_lens = NULL;
  const char** field_types = NULL;
  uint32_t* field_type_lens = NULL;
  uint32_t field_count = 0;

  /* Temporary storage */
  #define DEFSTRUCT_MAX_FIELDS 64
  const char* tmp_fnames[DEFSTRUCT_MAX_FIELDS];
  uint32_t tmp_fname_lens[DEFSTRUCT_MAX_FIELDS];
  const char* tmp_ftypes[DEFSTRUCT_MAX_FIELDS];
  uint32_t tmp_ftype_lens[DEFSTRUCT_MAX_FIELDS];
  uint8_t tmp_fmutable[DEFSTRUCT_MAX_FIELDS];

  SourcePos last_end = parser__token_end(name_tok);

  /* ── New syntax: struct Name {type name, type name, ...} ── */
  if (!parser__at_end(p) && parser__peek(p)->type == TOKEN_LBRACE) {
    Token* open = parser__advance(p); /* consume '{' */

    while (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACE) {
      /* Skip commas, newlines, and pragmas between fields */
      while (!parser__at_end(p) &&
             (parser__peek(p)->type == TOKEN_COMMA ||
              parser__peek(p)->type == TOKEN_NEWLINE ||
              parser__peek(p)->type == TOKEN_SEMICOLON)) {
        parser__advance(p);
      }
      if (parser__at_end(p) || parser__peek(p)->type == TOKEN_RBRACE) break;

      /* Optional mut keyword before field type */
      uint8_t field_is_mutable = 0;
      if (!parser__at_end(p) && parser__peek(p)->type == TOKEN_MUT) {
        parser__advance(p);
        field_is_mutable = 1;
      }

      /* Field type — word or keyword token */
      Token* type_tok = parser__peek(p);
      const char* type_str = NULL;
      uint32_t type_len = 0;

      if (type_tok->type == TOKEN_WORD) {
        type_str = type_tok->payload.text;
        type_len = type_tok->length;
        parser__advance(p);
      } else if (type_tok->type == TOKEN_LBRACKET) {
        /* Bracketed compound type: [struct { ... }] inline struct,
         * or [Buf N T] / [Ptr T] / [Slice T] / [Arr T] / [FnPtr {P...} R]. */
        if (p->pos + 1 < p->count &&
            (p->tokens[p->pos + 1].type == TOKEN_STRUCT ||
             (p->tokens[p->pos + 1].type == TOKEN_WORD &&
              p->tokens[p->pos + 1].length == 6 &&
              memcmp(p->tokens[p->pos + 1].payload.text, "struct", 6) == 0))) {
          uint32_t inline_len = 0;
          type_str = parser__parse_inline_struct_type(p, &inline_len);
          if (!type_str) {
            return parser__error(p, "invalid inline struct type", type_tok);
          }
          type_len = inline_len;
        } else {
          uint32_t comp_len = 0;
          type_str = parser__parse_compound_field_type(p, &comp_len);
          if (!type_str) {
            return parser__error(p, "invalid compound field type", type_tok);
          }
          type_len = comp_len;
        }
      } else {
        return parser__error(p, "expected field type", type_tok);
      }

      /* Field name — must be a word */
      Token* fname_tok = parser__peek(p);
      if (fname_tok->type != TOKEN_WORD) {
        return parser__error(p, "expected field name after type", fname_tok);
      }
      parser__advance(p);

      if (field_count >= DEFSTRUCT_MAX_FIELDS) {
        return parser__error(p, "too many fields in struct (max 64)", kw_tok);
      }

      /* Check for duplicate field names */
      for (uint32_t i = 0; i < field_count; i++) {
        if (tmp_fname_lens[i] == fname_tok->length &&
            memcmp(tmp_fnames[i], fname_tok->payload.text, fname_tok->length) == 0) {
          return parser__error(p, "duplicate field name in struct", fname_tok);
        }
      }

      tmp_fnames[field_count] = fname_tok->payload.text;
      tmp_fname_lens[field_count] = fname_tok->length;
      tmp_ftypes[field_count] = type_str;
      tmp_ftype_lens[field_count] = type_len;
      tmp_fmutable[field_count] = field_is_mutable;
      field_count++;
    }

    /* Expect closing brace */
    if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACE) {
      return parser__error(p, "expected '}' to close struct fields", open);
    }
    Token* close = parser__advance(p);
    last_end = parser__token_end(close);

    /* Validate: at least one field */
    if (field_count == 0) {
      return parser__error(p, "struct must have at least one field", name_tok);
    }
  }
  /* Old bracket syntax [field :type] removed — require braces */
  else {
    return parser__error(p, "expected '{' for struct fields (use struct Name {type field, ...})", name_tok);
  }

  /* Copy to arena-allocated arrays */
  field_names = (const char**)arena_alloc(p->arena, sizeof(const char*) * field_count);
  field_name_lens = (uint32_t*)arena_alloc(p->arena, sizeof(uint32_t) * field_count);
  field_types = (const char**)arena_alloc(p->arena, sizeof(const char*) * field_count);
  field_type_lens = (uint32_t*)arena_alloc(p->arena, sizeof(uint32_t) * field_count);
  uint8_t* field_mutable = (uint8_t*)arena_alloc(p->arena, sizeof(uint8_t) * field_count);
  for (uint32_t i = 0; i < field_count; i++) {
    field_names[i] = tmp_fnames[i];
    field_name_lens[i] = tmp_fname_lens[i];
    field_types[i] = tmp_ftypes[i];
    field_type_lens[i] = tmp_ftype_lens[i];
    field_mutable[i] = tmp_fmutable[i];
  }

  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_DEFSTRUCT;
  node->start = start;
  node->end   = last_end;
  node->data.defstruct.name = struct_name;
  node->data.defstruct.name_len = struct_name_len;
  node->data.defstruct.field_names = field_names;
  node->data.defstruct.field_name_lens = field_name_lens;
  node->data.defstruct.field_types = field_types;
  node->data.defstruct.field_type_lens = field_type_lens;
  node->data.defstruct.field_mutable = field_mutable;
  node->data.defstruct.field_count = field_count;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Parse unified `schema` declaration (#371)
 *
 * Forms:
 *   schema Pt    {i32 x, i32 y}
 *   schema File  {text name, i64 size, bool dir}
 *   schema Note  {[optional u64] line, text note}
 *   schema Reply [sum {Ok, Info File, Error text}]
 *   schema Steps [latest-wins text]
 *   schema Texts text
 * ------------------------------------------------------------------------- */

static bool parser__is_op_str(Token* tok, const char* op, uint32_t len) {
  return tok && tok->type == TOKEN_OPERATOR && tok->length == len &&
         memcmp(tok->payload.text, op, len) == 0;
}

static const char* parser__parse_schema_type(Parser* p, uint32_t* out_len) {
  Token* tok = parser__peek(p);
  char buf[256];
  int n = -1;

  if (tok->type == TOKEN_WORD) {
    const char* w = tok->payload.text;
    uint32_t wl = tok->length;
    parser__advance(p);

    /* Angle-bracket generic shorthands: secret<T>, optional<T>, list<T>, array<T, N>. */
    if (!parser__at_end(p) && parser__is_op_str(parser__peek(p), "<", 1) &&
        ((wl == 6 && memcmp(w, "secret", 6) == 0) ||
         (wl == 8 && memcmp(w, "optional", 8) == 0) ||
         (wl == 4 && memcmp(w, "list", 4) == 0) ||
         (wl == 5 && memcmp(w, "array", 5) == 0))) {
      parser__advance(p); /* consume '<' */
      if (wl == 5 && memcmp(w, "array", 5) == 0) {
        /* Support both array<N, T> and array<T, N>. */
        uint32_t arr_n = 0;
        const char* elem = NULL; uint32_t elen = 0;
        if (parser__peek(p)->type == TOKEN_INT) {
          arr_n = (uint32_t)parser__peek(p)->payload.int_val;
          parser__advance(p);
          if (parser__peek(p)->type == TOKEN_COMMA) parser__advance(p);
          elem = parser__parse_schema_type(p, &elen);
          if (!elem) return NULL;
        } else {
          elem = parser__parse_schema_type(p, &elen);
          if (!elem) return NULL;
          if (parser__peek(p)->type == TOKEN_COMMA) parser__advance(p);
          if (parser__peek(p)->type != TOKEN_INT) {
            parser__error(p, "expected integer length in array<T, N>", parser__peek(p));
            return NULL;
          }
          arr_n = (uint32_t)parser__peek(p)->payload.int_val;
          parser__advance(p);
        }
        if (!parser__is_op_str(parser__peek(p), ">", 1)) {
          parser__error(p, "expected '>' to close array<...>", parser__peek(p));
          return NULL;
        }
        parser__advance(p);
        n = snprintf(buf, sizeof(buf), "array{%u,%.*s}", arr_n, (int)elen, elem);
      } else {
        uint32_t ilen = 0;
        const char* inner = parser__parse_schema_type(p, &ilen);
        if (!inner) return NULL;
        if (!parser__is_op_str(parser__peek(p), ">", 1)) {
          parser__error(p, "expected '>' to close generic schema type", parser__peek(p));
          return NULL;
        }
        parser__advance(p);
        n = snprintf(buf, sizeof(buf), "%.*s{%.*s}", (int)wl, w, (int)ilen, inner);
      }
    } else if (!parser__at_end(p) && parser__peek(p)->type == TOKEN_LPAREN &&
               ((wl == 9 && (memcmp(w, "Decimal64", 9) == 0 || memcmp(w, "decimal64", 9) == 0)) ||
                (wl == 10 && (memcmp(w, "Decimal128", 10) == 0 || memcmp(w, "decimal128", 10) == 0)))) {
      /* Decimal64(S) / Decimal128(S) shorthand. */
      parser__advance(p); /* '(' */
      Token* sc = parser__peek(p);
      if (sc->type != TOKEN_INT || sc->payload.int_val < 0) {
        parser__error(p, "expected non-negative integer scale in Decimal(S)", sc);
        return NULL;
      }
      int64_t scale = sc->payload.int_val;
      parser__advance(p);
      if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RPAREN) {
        parser__error(p, "expected ')' to close Decimal(S)", parser__peek(p));
        return NULL;
      }
      parser__advance(p);
      n = snprintf(buf, sizeof(buf), "%s{%lld}",
                   wl == 9 ? "decimal64" : "decimal128", (long long)scale);
    } else {
      *out_len = wl;
      return w;
    }
  } else if (tok->type == TOKEN_LBRACKET) {
    /* Bracketed schema types: [optional T], [list T], [secret T], [array N T],
     * [Decimal64 S], [Decimal128 S], or Type System v2 [Buf N T]/[Ptr T]/[Slice T]/[Arr T]/[FnPtr ...]/[struct ...]. */
    if (p->pos + 1 < p->count && p->tokens[p->pos + 1].type == TOKEN_WORD) {
      const char* h = p->tokens[p->pos + 1].payload.text;
      uint32_t hl = p->tokens[p->pos + 1].length;
      if ((hl == 8 && memcmp(h, "optional", 8) == 0) ||
          (hl == 4 && memcmp(h, "list", 4) == 0) ||
          (hl == 6 && memcmp(h, "secret", 6) == 0)) {
        parser__advance(p); /* '[' */
        parser__advance(p); /* head */
        uint32_t ilen = 0;
        const char* inner = parser__parse_schema_type(p, &ilen);
        if (!inner) return NULL;
        if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACKET) {
          parser__error(p, "expected ']' to close schema type", parser__peek(p));
          return NULL;
        }
        parser__advance(p);
        n = snprintf(buf, sizeof(buf), "%.*s{%.*s}", (int)hl, h, (int)ilen, inner);
      } else if (hl == 5 && memcmp(h, "array", 5) == 0) {
        parser__advance(p); /* '[' */
        parser__advance(p); /* 'array' */
        Token* nt = parser__peek(p);
        if (nt->type != TOKEN_INT || nt->payload.int_val < 0) {
          parser__error(p, "[array N T] N must be a non-negative integer", nt);
          return NULL;
        }
        uint32_t arr_n = (uint32_t)nt->payload.int_val;
        parser__advance(p);
        uint32_t ilen = 0;
        const char* inner = parser__parse_schema_type(p, &ilen);
        if (!inner) return NULL;
        if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACKET) {
          parser__error(p, "expected ']' to close [array N T]", parser__peek(p));
          return NULL;
        }
        parser__advance(p);
        n = snprintf(buf, sizeof(buf), "array{%u,%.*s}", arr_n, (int)ilen, inner);
      } else if ((hl == 9 && (memcmp(h, "Decimal64", 9) == 0 || memcmp(h, "decimal64", 9) == 0)) ||
                 (hl == 10 && (memcmp(h, "Decimal128", 10) == 0 || memcmp(h, "decimal128", 10) == 0))) {
        parser__advance(p); /* '[' */
        parser__advance(p); /* head */
        Token* sc = parser__peek(p);
        if (sc->type != TOKEN_INT || sc->payload.int_val < 0) {
          parser__error(p, "expected non-negative integer scale for Decimal", sc);
          return NULL;
        }
        int64_t scale = sc->payload.int_val;
        parser__advance(p);
        if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACKET) {
          parser__error(p, "expected ']' to close Decimal type", parser__peek(p));
          return NULL;
        }
        parser__advance(p);
        n = snprintf(buf, sizeof(buf), "%s{%lld}",
                     hl == 9 ? "decimal64" : "decimal128", (long long)scale);
      } else if (p->tokens[p->pos + 1].type == TOKEN_STRUCT ||
                 (hl == 6 && memcmp(h, "struct", 6) == 0)) {
        return parser__parse_inline_struct_type(p, out_len);
      } else {
        return parser__parse_compound_field_type(p, out_len);
      }
    } else {
      return parser__parse_compound_field_type(p, out_len);
    }
  } else {
    parser__error(p, "expected schema type expression", tok);
    return NULL;
  }

  if (n < 0 || (uint32_t)n >= sizeof(buf)) {
    parser__error(p, "schema type canonical form too long", tok);
    return NULL;
  }
  char* res = (char*)arena_alloc(p->arena, (uint32_t)n + 1);
  memcpy(res, buf, (uint32_t)n);
  res[n] = '\0';
  *out_len = (uint32_t)n;
  return res;
}

static bool parser__profile_name(const char* s, uint32_t len, uint8_t* out_profile) {
  if (len == 3 && memcmp(s, "raw", 3) == 0) { *out_profile = 0; return true; }
  if (len == 9 && memcmp(s, "sequenced", 9) == 0) { *out_profile = 1; return true; }
  if (len == 15 && memcmp(s, "lossy-sequenced", 15) == 0) { *out_profile = 2; return true; }
  if (len == 11 && memcmp(s, "latest-wins", 11) == 0) { *out_profile = 3; return true; }
  if (len == 11 && memcmp(s, "coordinated", 11) == 0) { *out_profile = 4; return true; }
  if (len == 12 && memcmp(s, "differential", 12) == 0) { *out_profile = 5; return true; }
  return false;
}

static bool parser__is_schema_decl(Parser* p) {
  Token* t0 = parser__peek(p);
  if (t0->type != TOKEN_WORD || t0->length != 6 || memcmp(t0->payload.text, "schema", 6) != 0)
    return false;
  if (p->pos + 2 >= p->count) return false;
  Token* t1 = &p->tokens[p->pos + 1];
  Token* t2 = &p->tokens[p->pos + 2];
  if (t1->type != TOKEN_WORD) return false;
  return t2->type == TOKEN_LBRACE || t2->type == TOKEN_LBRACKET || t2->type == TOKEN_WORD;
}

static AstNode* parser__parse_defschema(Parser* p) {
  Token* kw_tok = parser__advance(p); /* consume 'schema' */
  SourcePos start = parser__token_start(kw_tok);

  Token* name_tok = parser__peek(p);
  if (name_tok->type != TOKEN_WORD) {
    return parser__error(p, "expected schema name after 'schema'", name_tok);
  }
  parser__advance(p);
  const char* sname = name_tok->payload.text;
  uint32_t sname_len = name_tok->length;

  uint8_t profile = 1; /* sequenced default */
  bool wrapped_profile = false;
  Token* profile_open = NULL;

  /* Optional outer profile wrapper: `[latest-wins ...]` / `[sequenced ...]` / etc. */
  if (parser__peek(p)->type == TOKEN_LBRACKET && p->pos + 1 < p->count &&
      p->tokens[p->pos + 1].type == TOKEN_WORD &&
      parser__profile_name(p->tokens[p->pos + 1].payload.text,
                           p->tokens[p->pos + 1].length, &profile)) {
    profile_open = parser__advance(p); /* '[' */
    parser__advance(p);                /* profile name */
    wrapped_profile = true;
  }

  AstNode* node = ast_alloc(p->arena);
  node->type = AST_DEFSCHEMA;
  node->start = start;
  node->data.defschema.name = sname;
  node->data.defschema.name_len = sname_len;
  node->data.defschema.profile = profile;
  node->data.defschema.tag_bytes = 1;

  SourcePos last_end = parser__token_end(name_tok);

  if (!parser__at_end(p) && parser__peek(p)->type == TOKEN_LBRACE) {
    /* Struct schema: `{ [mut] Type name, ... }` */
    Token* open = parser__advance(p);
    const char* tmp_names[DEFSTRUCT_MAX_FIELDS];
    uint32_t tmp_nlens[DEFSTRUCT_MAX_FIELDS];
    const char* tmp_types[DEFSTRUCT_MAX_FIELDS];
    uint32_t tmp_tlens[DEFSTRUCT_MAX_FIELDS];
    uint8_t tmp_mut[DEFSTRUCT_MAX_FIELDS];
    uint32_t fc = 0;

    while (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACE) {
      while (!parser__at_end(p) &&
             (parser__peek(p)->type == TOKEN_COMMA ||
              parser__peek(p)->type == TOKEN_NEWLINE ||
              parser__peek(p)->type == TOKEN_SEMICOLON)) {
        parser__advance(p);
      }
      if (parser__at_end(p) || parser__peek(p)->type == TOKEN_RBRACE) break;

      uint8_t is_mut = 0;
      if (parser__peek(p)->type == TOKEN_MUT) {
        parser__advance(p);
        is_mut = 1;
      }

      uint32_t tlen = 0;
      const char* tstr = parser__parse_schema_type(p, &tlen);
      if (!tstr) return parser__error(p, "invalid field type in schema", parser__peek(p));

      Token* fname = parser__peek(p);
      if (fname->type != TOKEN_WORD) {
        return parser__error(p, "expected field name after type in schema", fname);
      }
      parser__advance(p);

      if (fc >= DEFSTRUCT_MAX_FIELDS) {
        return parser__error(p, "too many fields in schema (max 64)", kw_tok);
      }
      for (uint32_t i = 0; i < fc; i++) {
        if (tmp_nlens[i] == fname->length &&
            memcmp(tmp_names[i], fname->payload.text, fname->length) == 0) {
          return parser__error(p, "duplicate field name in schema", fname);
        }
      }
      tmp_names[fc] = fname->payload.text;
      tmp_nlens[fc] = fname->length;
      tmp_types[fc] = tstr;
      tmp_tlens[fc] = tlen;
      tmp_mut[fc] = is_mut;
      fc++;
    }
    if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACE) {
      return parser__error(p, "expected '}' to close schema fields", open);
    }
    Token* close = parser__advance(p);
    last_end = parser__token_end(close);

    node->data.defschema.kind = 0; /* SCHEMA_KIND_STRUCT */
    node->data.defschema.entry_count = fc;
    if (fc > 0) {
      node->data.defschema.entry_names = (const char**)arena_alloc(p->arena, sizeof(const char*) * fc);
      node->data.defschema.entry_name_lens = (uint32_t*)arena_alloc(p->arena, sizeof(uint32_t) * fc);
      node->data.defschema.entry_types = (const char**)arena_alloc(p->arena, sizeof(const char*) * fc);
      node->data.defschema.entry_type_lens = (uint32_t*)arena_alloc(p->arena, sizeof(uint32_t) * fc);
      node->data.defschema.entry_mutable = (uint8_t*)arena_alloc(p->arena, sizeof(uint8_t) * fc);
      for (uint32_t i = 0; i < fc; i++) {
        node->data.defschema.entry_names[i] = tmp_names[i];
        node->data.defschema.entry_name_lens[i] = tmp_nlens[i];
        node->data.defschema.entry_types[i] = tmp_types[i];
        node->data.defschema.entry_type_lens[i] = tmp_tlens[i];
        node->data.defschema.entry_mutable[i] = tmp_mut[i];
      }
    }
  } else if (parser__peek(p)->type == TOKEN_LBRACKET && p->pos + 1 < p->count &&
             p->tokens[p->pos + 1].type == TOKEN_WORD &&
             p->tokens[p->pos + 1].length == 3 &&
             memcmp(p->tokens[p->pos + 1].payload.text, "sum", 3) == 0) {
    /* Sum schema: `[sum [u8|u16|u32] { Variant [Type], ... }]` */
    Token* sopen = parser__advance(p); /* '[' */
    parser__advance(p);                /* 'sum' */

    uint8_t tag_bytes = 1;
    if (parser__peek(p)->type == TOKEN_WORD) {
      Token* tt = parser__peek(p);
      if (tt->length == 2 && memcmp(tt->payload.text, "u8", 2) == 0) { tag_bytes = 1; parser__advance(p); }
      else if (tt->length == 3 && memcmp(tt->payload.text, "u16", 3) == 0) { tag_bytes = 2; parser__advance(p); }
      else if (tt->length == 3 && memcmp(tt->payload.text, "u32", 3) == 0) { tag_bytes = 4; parser__advance(p); }
    }
    if (parser__at_end(p) || parser__peek(p)->type != TOKEN_LBRACE) {
      return parser__error(p, "expected '{' after 'sum' in schema", parser__peek(p));
    }
    Token* bopen = parser__advance(p); /* '{' */

    const char* tmp_names[DEFSTRUCT_MAX_FIELDS];
    uint32_t tmp_nlens[DEFSTRUCT_MAX_FIELDS];
    const char* tmp_types[DEFSTRUCT_MAX_FIELDS];
    uint32_t tmp_tlens[DEFSTRUCT_MAX_FIELDS];
    uint32_t vc = 0;

    while (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACE) {
      while (!parser__at_end(p) &&
             (parser__peek(p)->type == TOKEN_COMMA ||
              parser__peek(p)->type == TOKEN_NEWLINE ||
              parser__peek(p)->type == TOKEN_SEMICOLON)) {
        parser__advance(p);
      }
      if (parser__at_end(p) || parser__peek(p)->type == TOKEN_RBRACE) break;

      Token* vname = parser__peek(p);
      if (vname->type != TOKEN_WORD) {
        return parser__error(p, "expected variant name in sum schema", vname);
      }
      parser__advance(p);

      /* Optional payload type before ',', ';', '\n', or '}'. */
      const char* vtype = NULL;
      uint32_t vtlen = 0;
      Token* nxt = parser__peek(p);
      if (nxt->type != TOKEN_COMMA && nxt->type != TOKEN_NEWLINE &&
          nxt->type != TOKEN_SEMICOLON && nxt->type != TOKEN_RBRACE &&
          nxt->type != TOKEN_EOF) {
        vtype = parser__parse_schema_type(p, &vtlen);
        if (!vtype) return parser__error(p, "invalid variant payload type in sum schema", nxt);
      }

      if (vc >= DEFSTRUCT_MAX_FIELDS) {
        return parser__error(p, "too many variants in sum schema (max 64)", kw_tok);
      }
      for (uint32_t i = 0; i < vc; i++) {
        if (tmp_nlens[i] == vname->length &&
            memcmp(tmp_names[i], vname->payload.text, vname->length) == 0) {
          return parser__error(p, "duplicate variant name in sum schema", vname);
        }
      }
      tmp_names[vc] = vname->payload.text;
      tmp_nlens[vc] = vname->length;
      tmp_types[vc] = vtype;
      tmp_tlens[vc] = vtlen;
      vc++;
    }
    if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACE) {
      return parser__error(p, "expected '}' to close sum variants", bopen);
    }
    parser__advance(p); /* '}' */
    if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACKET) {
      return parser__error(p, "expected ']' to close [sum {...}]", sopen);
    }
    Token* sclose = parser__advance(p);
    last_end = parser__token_end(sclose);

    if (vc == 0) {
      return parser__error(p, "sum schema must have at least one variant", name_tok);
    }
    node->data.defschema.kind = 1; /* SCHEMA_KIND_SUM */
    node->data.defschema.tag_bytes = tag_bytes;
    node->data.defschema.entry_count = vc;
    node->data.defschema.entry_names = (const char**)arena_alloc(p->arena, sizeof(const char*) * vc);
    node->data.defschema.entry_name_lens = (uint32_t*)arena_alloc(p->arena, sizeof(uint32_t) * vc);
    node->data.defschema.entry_types = (const char**)arena_alloc(p->arena, sizeof(const char*) * vc);
    node->data.defschema.entry_type_lens = (uint32_t*)arena_alloc(p->arena, sizeof(uint32_t) * vc);
    for (uint32_t i = 0; i < vc; i++) {
      node->data.defschema.entry_names[i] = tmp_names[i];
      node->data.defschema.entry_name_lens[i] = tmp_nlens[i];
      node->data.defschema.entry_types[i] = tmp_types[i];
      node->data.defschema.entry_type_lens[i] = tmp_tlens[i];
    }
  } else {
    /* Alias / primitive / compound stream schema: `schema Texts text`, `schema Steps [latest-wins text]` */
    uint32_t tlen = 0;
    const char* tstr = parser__parse_schema_type(p, &tlen);
    if (!tstr) return parser__error(p, "invalid target type in schema", parser__peek(p));
    last_end = parser__token_end(&p->tokens[p->pos > 0 ? p->pos - 1 : 0]);
    node->data.defschema.kind = 2; /* SCHEMA_KIND_ALIAS */
    node->data.defschema.target_type = tstr;
    node->data.defschema.target_type_len = tlen;
  }

  if (wrapped_profile) {
    if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACKET) {
      return parser__error(p, "expected ']' to close profile wrapper in schema", profile_open);
    }
    Token* pclose = parser__advance(p);
    last_end = parser__token_end(pclose);
  }

  node->end = last_end;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Check if an AST node is a compile-time constant expression
 *
 * Compile-time constants: literal int/float/bool/string, or command with
 * only constant args (struct constructors).
 * ------------------------------------------------------------------------- */

static bool parser__is_constant_expr(AstNode* node) {
  if (!node) return false;
  switch (node->type) {
    case AST_LIT_INT:
    case AST_LIT_FLOAT:
    case AST_LIT_STRING:
      return true;
    case AST_VAR_REF: {
      uint32_t len = node->data.var_ref.length;
      const char* s = node->data.var_ref.name;
      if ((len == 3 && memcmp(s, "nil", 3) == 0) ||
          (len == 4 && memcmp(s, "true", 4) == 0) ||
          (len == 5 && memcmp(s, "false", 5) == 0)) {
        return true;
      }
      return false;
    }
    case AST_COMMAND:
      /* Allow struct constructors: [Name lit1 lit2 ...] */
      for (uint32_t i = 0; i < node->data.command.arg_count; i++) {
        if (!parser__is_constant_expr(node->data.command.args[i]))
          return false;
      }
      return true;
    default:
      return false;
  }
}

/* -------------------------------------------------------------------------
 * Internal: Parse ctx field declaration
 *
 * Syntax: ctx [mut] Type name default_expr
 * Called when the current token is TOKEN_CTX.
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_ctx_decl(Parser* p) {
  Token* kw_tok = parser__advance(p); /* consume 'ctx' */
  SourcePos start = parser__token_start(kw_tok);

  /* Optional 'mut' keyword */
  uint8_t is_mutable = 0;
  if (!parser__at_end(p) && parser__peek(p)->type == TOKEN_MUT) {
    parser__advance(p);
    is_mutable = 1;
  }

  /* Expect type name (a word) */
  Token* type_tok = parser__peek(p);
  if (type_tok->type != TOKEN_WORD) {
    return parser__error(p, "expected type name after 'ctx'", type_tok);
  }
  parser__advance(p);
  const char* type_name = type_tok->payload.text;
  uint32_t type_name_len = type_tok->length;

  /* Expect field name (a word) */
  Token* name_tok = parser__peek(p);
  if (name_tok->type != TOKEN_WORD) {
    return parser__error(p, "expected field name after type in ctx declaration", name_tok);
  }
  parser__advance(p);
  const char* field_name = name_tok->payload.text;
  uint32_t field_name_len = name_tok->length;

  /* Expect a default value via juxtaposition: ctx [mut] Type name default */
  Token* default_tok = parser__peek(p);
  if (parser__is_command_end(p)) {
    return parser__error(p, "ctx field must have a default value", default_tok);
  }

  /* Parse default expression */
  AstNode* default_expr = parser__parse_expr(p);
  if (default_expr == NULL) {
    return parser__error(p, "expected default value in ctx declaration", default_tok);
  }
  if (default_expr->type == AST_ERROR) return default_expr;

  /* Validate: default must be a compile-time constant */
  if (!parser__is_constant_expr(default_expr)) {
    return parser__error(p, "ctx field default must be a compile-time constant", default_tok);
  }

  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_CTX_DECL;
  node->start = start;
  node->end   = default_expr->end;
  node->data.ctx_decl.is_mutable     = is_mutable;
  node->data.ctx_decl.type_name      = type_name;
  node->data.ctx_decl.type_name_len  = type_name_len;
  node->data.ctx_decl.field_name     = field_name;
  node->data.ctx_decl.field_name_len = field_name_len;
  node->data.ctx_decl.default_expr   = default_expr;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Parse defmacro declaration
 *
 * Syntax: defmacro name {param1, param2, ...} { body }
 * Called when the current token is TOKEN_DEFMACRO.
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_defmacro(Parser* p) {
  Token* kw_tok = parser__advance(p); /* consume 'defmacro' */
  SourcePos start = parser__token_start(kw_tok);

  /* Expect macro name (a word or operator token) */
  Token* name_tok = parser__peek(p);
  if (name_tok->type != TOKEN_WORD &&
      name_tok->type != TOKEN_OPERATOR &&
      name_tok->type != TOKEN_BACKSLASH &&
      name_tok->type != TOKEN_PIPE &&
      name_tok->type != TOKEN_BANG &&
      name_tok->type != TOKEN_AMP &&
      name_tok->type != TOKEN_DOTDOT &&
      name_tok->type != TOKEN_AND &&
      name_tok->type != TOKEN_OR &&
      name_tok->type != TOKEN_NOT) {
    return parser__error(p, "expected macro name after 'defmacro'", name_tok);
  }
  parser__advance(p);
  const char* macro_name = name_tok->payload.text;
  uint32_t macro_name_len = name_tok->length;

  /* Expect parameter list in braces {param1, param2, ...} */
  if (parser__at_end(p) || parser__peek(p)->type != TOKEN_LBRACE) {
    return parser__error(p, "expected '{' for macro parameters", parser__peek(p));
  }
  Token* open_params = parser__advance(p); /* consume '{' */

  #define DEFMACRO_MAX_PARAMS 32
  const char* tmp_names[DEFMACRO_MAX_PARAMS];
  uint32_t tmp_name_lens[DEFMACRO_MAX_PARAMS];
  uint32_t param_count = 0;
  bool is_variadic = false;

  while (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACE) {
    /* Skip commas and newlines between params */
    while (!parser__at_end(p) &&
           (parser__peek(p)->type == TOKEN_COMMA ||
            parser__peek(p)->type == TOKEN_NEWLINE ||
            parser__peek(p)->type == TOKEN_SEMICOLON)) {
      parser__advance(p);
    }
    if (parser__at_end(p) || parser__peek(p)->type == TOKEN_RBRACE) break;

    /* Check for rest marker '..' */
    if (parser__peek(p)->type == TOKEN_DOTDOT) {
      parser__advance(p); /* consume '..' */
      if (is_variadic) {
        return parser__error(p, "multiple rest parameters not allowed in defmacro", kw_tok);
      }
      is_variadic = true;
      /* Next token must be the rest param name */
      Token* rest_tok = parser__peek(p);
      if (rest_tok->type != TOKEN_WORD) {
        return parser__error(p, "expected parameter name after '..' in defmacro", rest_tok);
      }
      parser__advance(p);
      if (param_count >= DEFMACRO_MAX_PARAMS) {
        return parser__error(p, "too many parameters in defmacro (max 32)", kw_tok);
      }
      tmp_names[param_count] = rest_tok->payload.text;
      tmp_name_lens[param_count] = rest_tok->length;
      param_count++;
      /* Rest param must be last — skip trailing commas/newlines and expect } */
      while (!parser__at_end(p) &&
             (parser__peek(p)->type == TOKEN_COMMA ||
              parser__peek(p)->type == TOKEN_NEWLINE ||
              parser__peek(p)->type == TOKEN_SEMICOLON)) {
        parser__advance(p);
      }
      if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACE) {
        return parser__error(p, "rest parameter must be last in defmacro", kw_tok);
      }
      break;
    }

    /* Param name — must be a word */
    Token* param_tok = parser__peek(p);
    if (param_tok->type != TOKEN_WORD) {
      return parser__error(p, "expected parameter name in macro parameter list", param_tok);
    }
    parser__advance(p);

    if (param_count >= DEFMACRO_MAX_PARAMS) {
      return parser__error(p, "too many parameters in defmacro (max 32)", kw_tok);
    }

    /* Check for duplicate parameter names */
    for (uint32_t i = 0; i < param_count; i++) {
      if (tmp_name_lens[i] == param_tok->length &&
          memcmp(tmp_names[i], param_tok->payload.text, param_tok->length) == 0) {
        return parser__error(p, "duplicate parameter name in defmacro", param_tok);
      }
    }

    tmp_names[param_count] = param_tok->payload.text;
    tmp_name_lens[param_count] = param_tok->length;
    param_count++;
  }

  /* Expect closing brace for params */
  if (parser__at_end(p) || parser__peek(p)->type != TOKEN_RBRACE) {
    return parser__error(p, "expected '}' to close macro parameters", open_params);
  }
  parser__advance(p); /* consume '}' */

  /* Skip optional whitespace/newlines between param list and body */
  while (!parser__at_end(p) && parser__peek(p)->type == TOKEN_NEWLINE) {
    parser__advance(p);
  }

  /* Expect body block { ... } */
  if (parser__at_end(p) || parser__peek(p)->type != TOKEN_LBRACE) {
    return parser__error(p, "expected '{' for macro body", parser__peek(p));
  }
  AstNode* body = parser__parse_block(p);
  if (body->type == AST_ERROR) return body;

  /* Copy param names to arena-allocated arrays */
  const char** param_names = NULL;
  uint32_t* param_name_lens = NULL;
  if (param_count > 0) {
    param_names = (const char**)arena_alloc(p->arena, sizeof(const char*) * param_count);
    param_name_lens = (uint32_t*)arena_alloc(p->arena, sizeof(uint32_t) * param_count);
    for (uint32_t i = 0; i < param_count; i++) {
      param_names[i] = tmp_names[i];
      param_name_lens[i] = tmp_name_lens[i];
    }
  }

  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_DEFMACRO;
  node->start = start;
  node->end   = body->end;
  node->data.defmacro.name = macro_name;
  node->data.defmacro.name_len = macro_name_len;
  node->data.defmacro.param_names = param_names;
  node->data.defmacro.param_name_lens = param_name_lens;
  node->data.defmacro.param_count = param_count;
  node->data.defmacro.variadic = is_variadic;
  node->data.defmacro.body = body;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Parse proc parameter list in braces {type name, type name, ...}
 *
 * Called when the current token is TOKEN_LBRACE and we're parsing new-style
 * proc parameters. Returns AST_COMMAND (same shape as [param ...] lists)
 * so the compiler can process them identically.
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_proc_params(Parser* p) {
  Token* open = parser__advance(p); /* consume '{' */
  SourcePos start = parser__token_start(open);

  NodeArray elems;
  parser__arr_init(&elems, p->arena);

  while (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACE) {
    /* Skip commas and newlines between parameters */
    while (parser__peek(p)->type == TOKEN_COMMA ||
           parser__peek(p)->type == TOKEN_NEWLINE ||
           parser__peek(p)->type == TOKEN_SEMICOLON) {
      parser__advance(p);
    }
    if (parser__at_end(p) || parser__peek(p)->type == TOKEN_RBRACE) break;

    /* Collect all words within one parameter slot (up to comma/brace).
       Each slot is "name", "type name", "& name", or "[Vec Type] name". */
    while (!parser__at_end(p) &&
           parser__peek(p)->type != TOKEN_COMMA &&
           parser__peek(p)->type != TOKEN_RBRACE &&
           parser__peek(p)->type != TOKEN_NEWLINE) {
      AstNode* elem;
      if (parser__peek(p)->type == TOKEN_LBRACKET) {
        /* Bracket expression for compound type: [Vec Point], [Map Point] */
        elem = parser__parse_expr(p);
      } else {
        elem = parser__parse_atom(p);
      }
      if (elem == NULL) {
        return parser__error(p, "expected parameter name or type", parser__peek(p));
      }
      parser__arr_push(&elems, elem);
    }
  }

  /* Expect closing brace */
  if (parser__peek(p)->type != TOKEN_RBRACE) {
    return parser__error(p, "expected '}' to close proc parameters", open);
  }
  Token* close = parser__advance(p); /* consume '}' */

  /* Build AST_COMMAND (same shape as [elem0 elem1 ...]) */
  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_COMMAND;
  node->start = start;
  node->end   = parser__token_end(close);

  if (elems.count == 0) {
    /* Empty params {} → equivalent to [] */
    AstNode* empty_head = ast_alloc(p->arena);
    empty_head->type = AST_LIT_STRING;
    empty_head->start = start;
    empty_head->end   = parser__token_end(close);
    empty_head->data.lit_string.value  = "";
    empty_head->data.lit_string.length = 0;

    node->data.command.head      = empty_head;
    node->data.command.head_id   = HEAD_NONE;
    node->data.command.args      = NULL;
    node->data.command.arg_count = 0;
  } else {
    /* head = first element, args = rest */
    node->data.command.head = elems.nodes[0];
    node->data.command.head_id = ast__compute_head_id(elems.nodes[0]);
    if (elems.count > 1) {
      AstNode** args_arr = ast_alloc_array(p->arena, elems.count - 1);
      for (uint32_t i = 1; i < elems.count; i++) {
        args_arr[i - 1] = elems.nodes[i];
      }
      node->data.command.args      = args_arr;
      node->data.command.arg_count = elems.count - 1;
    } else {
      node->data.command.args      = NULL;
      node->data.command.arg_count = 0;
    }
  }

  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Parse extern declaration
 *
 * Mirrors parser__parse_proc_form but without the body block. Handles:
 *   extern [return_type] name {params}
 *   extern              name {params}
 * Used for declaring host-provided native fns with typed signatures so
 * the typer can check call sites without per-site casts. The extern
 * statement itself produces a no-op at runtime; dispatch flows through
 * the existing native-fn registry by name.
 * ------------------------------------------------------------------------- */
AstNode* parser__parse_extern_form(Parser* p, AstNode* extern_head) {
  SourcePos start = extern_head->start;
  NodeArray args;
  parser__arr_init(&args, p->arena);

  /* New syntax (June 2026 redesign §4): return type comes AFTER the
     params block, matching `proc`. Forms:
       extern name {params}              — untyped (2 args)
       extern name {params} type         — typed return (3 args, word)
       extern name {params} [Compound]   — typed return (3 args, bracketed) */

  /* 1) Name. */
  if (parser__peek(p)->type != TOKEN_WORD &&
      parser__peek(p)->type != TOKEN_STRUCT) {
    return parser__error(p, "expected extern name", parser__peek(p));
  }
  AstNode* name = parser__parse_atom(p);
  parser__arr_push(&args, name);

  /* 2) {params} */
  if (parser__peek(p)->type != TOKEN_LBRACE) {
    return parser__error(p, "expected '{' for extern parameters", parser__peek(p));
  }
  AstNode* params = parser__parse_proc_params(p);
  if (params->type == AST_ERROR) return params;
  parser__arr_push(&args, params);

  /* 3) Optional return type. Extern has no body, so the statement just
        ends after the params block — unless the next token starts a
        return-type expression (word, struct, or bracketed compound). */
  SourcePos end = params->end;
  Token* next = parser__peek(p);
  if (next->type == TOKEN_WORD ||
      next->type == TOKEN_STRUCT ||
      next->type == TOKEN_LBRACKET) {
    AstNode* ret_type;
    if (next->type == TOKEN_LBRACKET) {
      ret_type = parser__parse_expr(p);
    } else {
      ret_type = parser__parse_atom(p);
    }
    if (ret_type == NULL || ret_type->type == AST_ERROR) {
      return parser__error(p, "expected return type after extern params",
                           parser__peek(p));
    }
    parser__arr_push(&args, ret_type);
    end = ret_type->end;
  }

  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_COMMAND;
  node->start = start;
  node->end   = end;
  node->data.command.head      = extern_head;
  node->data.command.head_id   = HEAD_EXTERN;
  node->data.command.args      = args.nodes;
  node->data.command.arg_count = args.count;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Parse new-style proc form
 *
 * Called after TOKEN_PROC has been consumed as the head in bare command
 * context. Handles: proc [return_type] name {params} {body}
 * Produces the same AST_COMMAND shape the compiler expects.
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_proc_form(Parser* p, AstNode* proc_head) {
  SourcePos start = proc_head->start;
  NodeArray args;
  parser__arr_init(&args, p->arena);

  /* New syntax (June 2026 redesign §4): return type comes AFTER the
     params block, before the body block.
       proc name {params} {body}              — untyped return
       proc name {params} type {body}         — typed return (word)
       proc name {params} [CompoundType] {body} — typed return (bracketed)
       proc {params} {body}                   — anonymous, untyped
       proc {params} type {body}              — anonymous, typed
     p->pos points to the first token after 'proc'. */

  /* 1) Name (or synthesized empty for anonymous). */
  if (p->tokens[p->pos].type == TOKEN_LBRACE) {
    AstNode* name = ast_alloc(p->arena);
    name->type = AST_LIT_STRING;
    name->start = proc_head->start;
    name->end   = proc_head->end;
    name->data.lit_string.value  = "";
    name->data.lit_string.length = 0;
    parser__arr_push(&args, name);
  } else if (p->tokens[p->pos].type == TOKEN_WORD ||
             p->tokens[p->pos].type == TOKEN_STRUCT) {
    AstNode* name = parser__parse_atom(p);
    parser__arr_push(&args, name);
  } else {
    return parser__error(p, "expected proc name or '{' parameter list",
                         parser__peek(p));
  }

  /* 2) {params} */
  if (parser__peek(p)->type != TOKEN_LBRACE) {
    return parser__error(p, "expected '{' for proc parameters", parser__peek(p));
  }
  AstNode* params = parser__parse_proc_params(p);
  if (params->type == AST_ERROR) return params;
  parser__arr_push(&args, params);

  /* 3) Optional return type, before the body block. Detected by
        whatever follows the params block: another '{' → body
        (no return type); anything else → return type, then body. */
  if (parser__peek(p)->type != TOKEN_LBRACE) {
    AstNode* ret_type;
    if (parser__peek(p)->type == TOKEN_LBRACKET) {
      ret_type = parser__parse_expr(p);
    } else if (parser__peek(p)->type == TOKEN_WORD ||
               parser__peek(p)->type == TOKEN_STRUCT) {
      ret_type = parser__parse_atom(p);
    } else {
      return parser__error(p,
          "expected return type or '{' for proc body", parser__peek(p));
    }
    if (ret_type == NULL || ret_type->type == AST_ERROR) {
      return parser__error(p, "expected return type after proc params",
                           parser__peek(p));
    }
    parser__arr_push(&args, ret_type);
  }

  /* 4) {body} */
  if (parser__peek(p)->type != TOKEN_LBRACE) {
    return parser__error(p, "expected '{' for proc body", parser__peek(p));
  }
  AstNode* body = parser__parse_block(p);
  if (body->type == AST_ERROR) return body;
  parser__arr_push(&args, body);

  /* Build AST_COMMAND: 3 args [name params body] or 4 args
     [name params ret_type body]. */
  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_COMMAND;
  node->start = start;
  node->end   = body->end;
  node->data.command.head      = proc_head;
  node->data.command.head_id   = HEAD_PROC;
  node->data.command.args      = args.nodes;
  node->data.command.arg_count = args.count;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Parse new-syntax if/elif/else form
 *
 * if condition { then_body }
 * if condition { then_body } else { else_body }
 * if condition { then_body } elif condition2 { body2 } else { body3 }
 *
 * elif desugars to nested if/else. Produces AST_COMMAND with head="if",
 * 2 args (no else) or 3 args (with else block).
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_if_form(Parser* p, AstNode* if_head) {
  SourcePos start = if_head->start;

  /* Parse condition expression */
  AstNode* cond = parser__parse_expr(p);
  if (cond == NULL) {
    return parser__error(p, "expected condition after 'if'", parser__peek(p));
  }
  if (cond->type == AST_ERROR) return cond;

  /* Expect { then_body } */
  if (parser__peek(p)->type != TOKEN_LBRACE) {
    return parser__error(p, "expected '{' after if condition", parser__peek(p));
  }
  AstNode* then_block = parser__parse_block(p);
  if (then_block->type == AST_ERROR) return then_block;

  /* Skip newlines to check for elif/else. If neither follows, the newlines end the if
   * statement: put them back, or a next line that starts with an operator (`+ $v 1`) is
   * read as a continuation of the if (#192). */
  uint32_t after_then = p->pos;
  while (parser__peek(p)->type == TOKEN_NEWLINE) {
    parser__advance(p);
  }
  if (parser__peek(p)->type != TOKEN_ELIF && parser__peek(p)->type != TOKEN_ELSE) {
    p->pos = after_then;
  }

  if (parser__peek(p)->type == TOKEN_ELIF) {
    /* elif → desugar to nested if/else */
    Token* elif_tok = parser__advance(p); /* consume 'elif' */

    /* Create "if" literal node for the nested if */
    AstNode* nested_if_head = ast_alloc(p->arena);
    nested_if_head->type = AST_LIT_STRING;
    nested_if_head->start = parser__token_start(elif_tok);
    nested_if_head->end   = parser__token_end(elif_tok);
    nested_if_head->data.lit_string.value  = "if";
    nested_if_head->data.lit_string.length = 2;

    /* Recursively parse the elif as an if form */
    AstNode* nested_if = parser__parse_if_form(p, nested_if_head);
    if (nested_if->type == AST_ERROR) return nested_if;

    /* Wrap nested if in a block for the else branch */
    AstNode* else_block = ast_alloc(p->arena);
    else_block->type  = AST_BLOCK;
    else_block->start = nested_if->start;
    else_block->end   = nested_if->end;
    AstNode** block_cmds = ast_alloc_array(p->arena, 1);
    block_cmds[0] = nested_if;
    else_block->data.block.commands = block_cmds;
    else_block->data.block.count    = 1;

    /* Build 3-arg if: [if cond then_block else_block] */
    AstNode** args = ast_alloc_array(p->arena, 3);
    args[0] = cond;
    args[1] = then_block;
    args[2] = else_block;

    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_COMMAND;
    node->start = start;
    node->end   = else_block->end;
    node->data.command.head      = if_head;
    node->data.command.head_id   = HEAD_IF;
    node->data.command.args      = args;
    node->data.command.arg_count = 3;
    return node;

  } else if (parser__peek(p)->type == TOKEN_ELSE) {
    parser__advance(p); /* consume 'else' */

    /* Skip newlines after else */
    while (parser__peek(p)->type == TOKEN_NEWLINE) {
      parser__advance(p);
    }

    /* Expect { else_body } */
    if (parser__peek(p)->type != TOKEN_LBRACE) {
      return parser__error(p, "expected '{' after 'else'", parser__peek(p));
    }
    AstNode* else_block = parser__parse_block(p);
    if (else_block->type == AST_ERROR) return else_block;

    /* Build 3-arg if: [if cond then_block else_block] */
    AstNode** args = ast_alloc_array(p->arena, 3);
    args[0] = cond;
    args[1] = then_block;
    args[2] = else_block;

    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_COMMAND;
    node->start = start;
    node->end   = else_block->end;
    node->data.command.head      = if_head;
    node->data.command.head_id   = HEAD_IF;
    node->data.command.args      = args;
    node->data.command.arg_count = 3;
    return node;

  } else if (parser__peek(p)->type == TOKEN_LBRACE) {
    /* Trailing block without 'else' keyword — treat as else branch
       so that `if cond {} {}` behaves the same as `[if cond {} {}]`. */
    AstNode* else_block = parser__parse_block(p);
    if (else_block->type == AST_ERROR) return else_block;

    AstNode** args = ast_alloc_array(p->arena, 3);
    args[0] = cond;
    args[1] = then_block;
    args[2] = else_block;

    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_COMMAND;
    node->start = start;
    node->end   = else_block->end;
    node->data.command.head      = if_head;
    node->data.command.head_id   = HEAD_IF;
    node->data.command.args      = args;
    node->data.command.arg_count = 3;
    return node;

  } else {
    /* No else clause — 2-arg if */
    AstNode** args = ast_alloc_array(p->arena, 2);
    args[0] = cond;
    args[1] = then_block;

    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_COMMAND;
    node->start = start;
    node->end   = then_block->end;
    node->data.command.head      = if_head;
    node->data.command.head_id   = HEAD_IF;
    node->data.command.args      = args;
    node->data.command.arg_count = 2;
    return node;
  }
}

/* -------------------------------------------------------------------------
 * Internal: Parse new-syntax while form
 *
 * while condition { body }
 *
 * Produces AST_COMMAND with head="while", 2 args (condition + body block).
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_while_form(Parser* p, AstNode* while_head) {
  SourcePos start = while_head->start;

  /* Parse condition expression */
  AstNode* cond = parser__parse_expr(p);
  if (cond == NULL) {
    return parser__error(p, "expected condition after 'while'", parser__peek(p));
  }
  if (cond->type == AST_ERROR) return cond;

  /* Expect { body } */
  if (parser__peek(p)->type != TOKEN_LBRACE) {
    return parser__error(p, "expected '{' after while condition", parser__peek(p));
  }
  AstNode* body = parser__parse_block(p);
  if (body->type == AST_ERROR) return body;

  /* Build 2-arg while: [while cond body_block] */
  AstNode** args = ast_alloc_array(p->arena, 2);
  args[0] = cond;
  args[1] = body;

  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_COMMAND;
  node->start = start;
  node->end   = body->end;
  node->data.command.head      = while_head;
  node->data.command.head_id   = HEAD_WHILE;
  node->data.command.args      = args;
  node->data.command.arg_count = 2;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Parse a command-mode operand (head + args until operator or end)
 *
 * In {} mode, an operand is a command: head followed by arguments.
 * Stops at any operator token or command delimiter.
 * Bare words are wrapped as zero-arg commands (they are calls).
 * Non-word atoms ($var, literals, [], (), {}) are returned bare.
 * ------------------------------------------------------------------------- */

/* `..expr`, a spread: consumes the `..` and the expression after it. When none follows, an error
 * node saying `what`. */
static AstNode* parser__parse_spread(Parser* p, const char* what) {
  Token* dotdot = parser__advance(p); /* consume '..' */
  AstNode* inner = parser__parse_expr(p);
  if (inner == NULL) return parser__error(p, what, dotdot);
  AstNode* spread = ast_alloc(p->arena);
  spread->type  = AST_SPREAD;
  spread->start = parser__token_start(dotdot);
  spread->end   = inner->end;
  spread->data.spread.expr = inner;
  return spread;
}

/* Is the `..` at the cursor bare, with no operand after it to spread? */
static int parser__dotdot_is_bare(Parser* p) {
  if (p->pos + 1 >= p->count) return 1;
  Token* next = &p->tokens[p->pos + 1];
  TokenType t = next->type;
  return t == TOKEN_NEWLINE || t == TOKEN_SEMICOLON || t == TOKEN_COMMA || t == TOKEN_EOF ||
         t == TOKEN_RBRACE || t == TOKEN_RBRACKET || parser__is_operator(next);
}

/* `!cmd args...` → AST_SHELL_CMD (external shell command). The arguments run to the end of the
 * command or a pipe/&&/||/& — or, `in_brackets` (`[!ls -la]`), to the closing bracket. */
static AstNode* parser__parse_shell_cmd(Parser* p, int in_brackets) {
  Token* bang = parser__advance(p); /* consume '!' */
  SourcePos start = parser__token_start(bang);

  /* Parse command name: a shell word (which may interpolate, as `$dir/run.sh` does), a
   * variable, or a `$[...]` expression */
  Token* cmd_tok = parser__peek(p);
  if (cmd_tok->type != TOKEN_WORD && cmd_tok->type != TOKEN_STRING &&
      cmd_tok->type != TOKEN_STRING_BEGIN && cmd_tok->type != TOKEN_VAR &&
      cmd_tok->type != TOKEN_CTX_VAR && cmd_tok->type != TOKEN_DOLLAR_BRACKET) {
    return parser__error(p, "expected command name after '!'", cmd_tok);
  }

  AstNode* head = parser__parse_expr(p);
  if (head == NULL) {
    return parser__error(p, "expected command name after '!'", bang);
  }

  /* Collect arguments until pipe/and/or/amp or command-end.
   * Unlike regular commands, shell commands don't stop at operators like -
   * since "-la" is a valid shell argument. */
  NodeArray args;
  parser__arr_init(&args, p->arena);

  while (!parser__is_shell_cmd_end(p) &&
         !(in_brackets && parser__peek(p)->type == TOKEN_RBRACKET)) {
    /* Spread expression: ..expr */
    if (parser__peek(p)->type == TOKEN_DOTDOT) {
      AstNode* spread = parser__parse_spread(p, "expected expression after '..' in shell command");
      if (spread->type == AST_ERROR) return spread;
      parser__arr_push(&args, spread);
      continue;
    }

    AstNode* arg = parser__parse_expr(p);
    if (arg == NULL) break;
    parser__arr_push(&args, arg);
  }

  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_SHELL_CMD;
  node->start = start;
  node->end   = args.count > 0 ? args.nodes[args.count - 1]->end : head->end;
  node->data.shell_cmd.head      = head;
  node->data.shell_cmd.args      = args.nodes;
  node->data.shell_cmd.arg_count = args.count;

  /* Check for background execution: !cmd & */
  node->data.shell_cmd.background = 0;
  node->data.shell_cmd.stream = 0;
  if (parser__peek(p)->type == TOKEN_AMP) {
    parser__advance(p); /* consume '&' */
    node->data.shell_cmd.background = 1;
    node->end = parser__token_end(&p->tokens[p->pos - 1]);
  }
  return node;
}

AstNode* parser__parse_cmd_operand(Parser* p) {
  /* ctx inside a block/proc — reject (must be at module top level) */
  Token* peek = parser__peek(p);
  if (peek->type == TOKEN_CTX) {
    Token* kw = parser__advance(p);
    return parser__error(p, "ctx declarations must be at module top level", kw);
  }

  /* break [value] → AST_BREAK */
  if (peek->type == TOKEN_BREAK ||
      (peek->type == TOKEN_WORD && peek->length == 5 &&
       memcmp(peek->payload.text, "break", 5) == 0)) {
    Token* kw = parser__advance(p);
    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_BREAK;
    node->start = parser__token_start(kw);
    node->end   = parser__token_end(kw);
    node->data.break_stmt.value = NULL;
    /* Optional value argument */
    if (!parser__is_operand_end(p)) {
      AstNode* val = parser__parse_expr(p);
      if (val != NULL) {
        node->data.break_stmt.value = val;
        node->end = val->end;
      }
    }
    return node;
  }

  /* continue → AST_CONTINUE */
  if (peek->type == TOKEN_CONTINUE ||
      (peek->type == TOKEN_WORD && peek->length == 8 &&
       memcmp(peek->payload.text, "continue", 8) == 0)) {
    Token* kw = parser__advance(p);
    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_CONTINUE;
    node->start = parser__token_start(kw);
    node->end   = parser__token_end(kw);
    return node;
  }

  /* return [value] → AST_RETURN */
  if (peek->type == TOKEN_RETURN ||
      (peek->type == TOKEN_WORD && peek->length == 6 &&
       memcmp(peek->payload.text, "return", 6) == 0)) {
    Token* kw = parser__advance(p);
    AstNode* node = ast_alloc(p->arena);
    node->type  = AST_RETURN;
    node->start = parser__token_start(kw);
    node->end   = parser__token_end(kw);
    node->data.return_stmt.value = NULL;
    /* Optional value argument */
    if (!parser__is_operand_end(p)) {
      AstNode* val = parser__parse_expr(p);
      if (val != NULL) {
        node->data.return_stmt.value = val;
        node->end = val->end;
      }
    }
    return node;
  }

  if (peek->type == TOKEN_BANG) return parser__parse_shell_cmd(p, 0);

  TokenType head_token_type = parser__peek(p)->type;
  AstNode* head = parser__parse_expr(p);
  if (head == NULL) return NULL;

  /* Error from sub-expression (e.g. unclosed bracket): propagate immediately */
  if (head->type == AST_ERROR) return head;

  /* proc syntax: proc [type] name {params} {body} — always requires two {} blocks.
   * Compound returns ([Vec T], [Future T], [Stream T], ...) introduce a
   * leading TOKEN_LBRACKET; the proc-form parser handles both cases. */
  if (head_token_type == TOKEN_PROC && !parser__is_operand_end(p) &&
      (parser__peek(p)->type == TOKEN_WORD ||
       parser__peek(p)->type == TOKEN_LBRACKET)) {
    return parser__parse_proc_form(p, head);
  }

  /* Anonymous proc: proc {params} {body} — no name, next token is { */
  if (head_token_type == TOKEN_PROC && !parser__is_operand_end(p) &&
      parser__peek(p)->type == TOKEN_LBRACE) {
    return parser__parse_proc_form(p, head);
  }

  /* extern declaration: extern [type] name {params} — no body. */
  if (head_token_type == TOKEN_EXTERN && !parser__is_operand_end(p) &&
      (parser__peek(p)->type == TOKEN_WORD ||
       parser__peek(p)->type == TOKEN_STRUCT ||
       parser__peek(p)->type == TOKEN_LBRACKET)) {
    return parser__parse_extern_form(p, head);
  }

  /* New if syntax: if condition { body } [elif condition { body }]* [else { body }] */
  if (head_token_type == TOKEN_IF && !parser__is_operand_end(p)) {
    return parser__parse_if_form(p, head);
  }

  /* New while syntax: while condition { body } */
  if (head_token_type == TOKEN_WHILE && !parser__is_operand_end(p)) {
    return parser__parse_while_form(p, head);
  }

  /* Reject removed 'defstruct' keyword — use 'struct' instead */
  if (head_token_type == TOKEN_WORD && head->type == AST_LIT_STRING &&
      head->data.lit_string.length == 9 &&
      memcmp(head->data.lit_string.value, "defstruct", 9) == 0) {
    return parser__error(p, "'defstruct' is removed — use 'struct Name {type field, ...}'",
                         &p->tokens[p->pos > 0 ? p->pos - 1 : 0]);
  }

  /* Collect arguments until operator or command-end */
  NodeArray args;
  parser__arr_init(&args, p->arena);

  while (!parser__is_operand_end(p)) {
    /* `..expr` spreads, as in `[...]`. A bare `..` (`{x ..}`, the rest marker) stays a word. */
    if (parser__peek(p)->type == TOKEN_DOTDOT && !parser__dotdot_is_bare(p)) {
      AstNode* spread = parser__parse_spread(p, "expected expression after '..' in spread");
      if (spread->type == AST_ERROR) return spread;
      parser__arr_push(&args, spread);
      continue;
    }
    AstNode* arg = parser__parse_expr(p);
    if (arg == NULL) break;
    parser__arr_push(&args, arg);
  }

  /* Single expression with no trailing args */
  if (args.count == 0) {
    /* Bare word → zero-arg command call (e.g. 'exit' → '[exit]') */
    if (head_token_type == TOKEN_WORD) {
      AstNode* node = ast_alloc(p->arena);
      node->type  = AST_COMMAND;
      node->start = head->start;
      node->end   = head->end;
      node->data.command.head      = head;
      node->data.command.head_id   = ast__compute_head_id(head);
      node->data.command.args      = NULL;
      node->data.command.arg_count = 0;
      return node;
    }
    return head;
  }

  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_COMMAND;
  node->start = head->start;
  node->end   = args.nodes[args.count - 1]->end;
  node->data.command.head      = head;
  node->data.command.head_id   = ast__compute_head_id(head);
  node->data.command.args      = args.nodes;
  node->data.command.arg_count = args.count;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Parse command-mode expression with uniform operator loop
 *
 * Parses: operand [op operand]* left-to-right, no precedence.
 * Each operator becomes [op left right] in the AST.
 * In {} mode, operands are commands (head + args).
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_cmd_expr(Parser* p) {
  AstNode* left = parser__parse_cmd_operand(p);
  if (left == NULL || left->type == AST_ERROR) return left;

  while (!parser__at_end(p) && parser__is_operator(parser__peek(p))) {
    Token* op_tok = parser__advance(p); /* consume operator */

    AstNode* right = parser__parse_cmd_operand(p);
    if (right == NULL || right->type == AST_ERROR) return right;

    /* Build AST_COMMAND: [op left right] */
    AstNode* op_head = ast_alloc(p->arena);
    op_head->type = AST_LIT_STRING;
    op_head->start = parser__token_start(op_tok);
    op_head->end   = parser__token_end(op_tok);
    op_head->data.lit_string.value  = op_tok->payload.text;
    op_head->data.lit_string.length = op_tok->length;

    AstNode** args = ast_alloc_array(p->arena, 2);
    args[0] = left;
    args[1] = right;

    AstNode* cmd = ast_alloc(p->arena);
    cmd->type  = AST_COMMAND;
    cmd->start = left->start;
    cmd->end   = right->end;
    cmd->data.command.head      = op_head;
    cmd->data.command.head_id   = ast__compute_head_id(op_head);
    cmd->data.command.args      = args;
    cmd->data.command.arg_count = 2;

    left = cmd;
  }

  return left;
}

/* -------------------------------------------------------------------------
 * Internal: Parse code block { cmd1; cmd2; ... }
 *
 * Called when the current token is TOKEN_LBRACE.
 * Returns AST_BLOCK on success, AST_ERROR on failure.
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_block(Parser* p) {
  Token* open = parser__advance(p); /* consume '{' */
  SourcePos block_start = parser__token_start(open);

  NodeArray commands;
  parser__arr_init(&commands, p->arena);

  bool trailing_semi = false;
  while (!parser__at_end(p) && parser__peek(p)->type != TOKEN_RBRACE) {
    /* Skip newlines, semicolons, commas, and pragmas between commands */
    bool saw_semi = false;
    while (parser__peek(p)->type == TOKEN_NEWLINE ||
           parser__peek(p)->type == TOKEN_SEMICOLON ||
           parser__peek(p)->type == TOKEN_COMMA) {
      if (parser__peek(p)->type == TOKEN_SEMICOLON)
        saw_semi = true;
      parser__advance(p);
    }
    if (parser__at_end(p) || parser__peek(p)->type == TOKEN_RBRACE) {
      trailing_semi = saw_semi;
      break;
    }

    AstNode* cmd;
    if (parser__peek(p)->type == TOKEN_USE) {
      cmd = parser__parse_use(p);
      if (cmd->type == AST_USE &&
          !(cmd->data.use_decl.path_len > 0 &&
            (cmd->data.use_decl.path[0] == '#' || cmd->data.use_decl.path[0] == '@'))) {
        AstNode* err = ast_alloc(p->arena);
        err->type  = AST_ERROR;
        err->start = cmd->start;
        err->end   = cmd->end;
        err->data.error.message = "'use' declarations must appear at top level";
        p->error_count++;
        cmd = err;
      }
    } else {
      cmd = parser__parse_cmd_expr(p);
    }
    if (cmd != NULL) {
      parser__arr_push(&commands, cmd);
    } else {
      /* Skip unrecognized token to avoid infinite loop */
      parser__advance(p);
    }
  }

  /* Expect closing brace */
  if (parser__peek(p)->type != TOKEN_RBRACE) {
    AstNode* err = parser__error(p, "expected '}' to close block", open);
    err->end = parser__token_end(parser__peek(p));
    return err;
  }
  Token* close = parser__advance(p); /* consume '}' */

  /* Build AST_BLOCK node */
  AstNode* node = ast_alloc(p->arena);
  node->type  = AST_BLOCK;
  node->start = block_start;
  node->end   = parser__token_end(close);
  node->data.block.commands      = commands.nodes;
  node->data.block.count         = commands.count;
  node->data.block.trailing_semi = trailing_semi;
  return node;
}

/* -------------------------------------------------------------------------
 * Internal: Parse interpolated string "text $var text $[expr] text"
 *
 * Called when the current token is TOKEN_STRING_BEGIN.
 * Collects segments (string literals, var refs, commands) into
 * AST_INTERP_STRING. Empty text segments are skipped.
 * ------------------------------------------------------------------------- */

AstNode* parser__parse_interp_string(Parser* p) {
  Token* begin = parser__advance(p); /* consume TOKEN_STRING_BEGIN */
  SourcePos str_start = parser__token_start(begin);

  NodeArray segments;
  parser__arr_init(&segments, p->arena);

  /* Add initial text segment from STRING_BEGIN if non-empty */
  if (begin->payload.text[0] != '\0') {
    AstNode* seg = ast_alloc(p->arena);
    seg->type = AST_LIT_STRING;
    seg->start = parser__token_start(begin);
    seg->end = parser__token_end(begin);
    seg->data.lit_string.value = begin->payload.text;
    seg->data.lit_string.length = (uint32_t)strlen(begin->payload.text);
    parser__arr_push(&segments, seg);
  }

  SourcePos str_end = parser__token_end(begin);

  for (;;) {
    Token* tok = parser__peek(p);

    if (tok->type == TOKEN_INTERP_VAR) {
      parser__advance(p);
      AstNode* var = ast_alloc(p->arena);
      var->type = AST_VAR_REF;
      var->start = parser__token_start(tok);
      var->end = parser__token_end(tok);
      var->data.var_ref.name = tok->payload.text;
      var->data.var_ref.length = tok->length - 1; /* exclude $ */
      parser__arr_push(&segments, var);
    }
    else if (tok->type == TOKEN_INTERP_CTX_VAR) {
      parser__advance(p);
      SourcePos s = parser__token_start(tok);
      SourcePos e = parser__token_end(tok);
      AstNode* ctx_ref = ast_alloc(p->arena);
      ctx_ref->type = AST_VAR_REF;
      ctx_ref->start = s;
      ctx_ref->end = e;
      ctx_ref->data.var_ref.name = "ctx";
      ctx_ref->data.var_ref.length = 3;

      AstNode* field_lit = ast_alloc(p->arena);
      field_lit->type = AST_LIT_STRING;
      field_lit->start = s;
      field_lit->end = e;
      field_lit->data.lit_string.value = tok->payload.text;
      field_lit->data.lit_string.length = tok->length - 2; /* exclude $$ */

      AstNode* dot_head = ast_alloc(p->arena);
      dot_head->type = AST_LIT_STRING;
      dot_head->start = s;
      dot_head->end = e;
      dot_head->data.lit_string.value = ".";
      dot_head->data.lit_string.length = 1;

      AstNode** args = ast_alloc_array(p->arena, 2);
      args[0] = ctx_ref;
      args[1] = field_lit;

      AstNode* node = ast_alloc(p->arena);
      node->type = AST_COMMAND;
      node->start = s;
      node->end = e;
      node->data.command.head = dot_head;
      node->data.command.head_id = HEAD_DOT;
      node->data.command.args = args;
      node->data.command.arg_count = 2;
      parser__arr_push(&segments, node);
    }
    else if (tok->type == TOKEN_INTERP_EXPR_START) {
      SourcePos cmd_start = parser__token_start(tok);
      parser__advance(p); /* consume INTERP_EXPR_START */

      /* Parse head expression */
      AstNode* head = parser__parse_expr(p);
      if (head == NULL) {
        AstNode* err = parser__error(p, "expected expression after $[", tok);
        parser__arr_push(&segments, err);
        /* Skip to INTERP_EXPR_END */
        while (!parser__at_end(p) &&
               parser__peek(p)->type != TOKEN_INTERP_EXPR_END) {
          parser__advance(p);
        }
        if (parser__peek(p)->type == TOKEN_INTERP_EXPR_END) {
          parser__advance(p);
        }
        continue;
      }

      /* Parse args until INTERP_EXPR_END */
      NodeArray args;
      parser__arr_init(&args, p->arena);
      while (!parser__at_end(p) &&
             parser__peek(p)->type != TOKEN_INTERP_EXPR_END) {
        if (parser__peek(p)->type == TOKEN_NEWLINE) {
          parser__advance(p);
          continue;
        }
        AstNode* arg = parser__parse_expr(p);
        if (arg == NULL) break;
        parser__arr_push(&args, arg);
      }

      SourcePos cmd_end;
      if (parser__peek(p)->type == TOKEN_INTERP_EXPR_END) {
        Token* end_tok = parser__advance(p);
        cmd_end = parser__token_end(end_tok);
      } else {
        cmd_end = parser__token_end(parser__peek(p));
      }

      AstNode* cmd = ast_alloc(p->arena);
      cmd->type = AST_COMMAND;
      cmd->start = cmd_start;
      cmd->end = cmd_end;
      cmd->data.command.head = head;
      cmd->data.command.head_id = ast__compute_head_id(head);
      cmd->data.command.args = args.nodes;
      cmd->data.command.arg_count = args.count;
      parser__arr_push(&segments, cmd);
    }
    else if (tok->type == TOKEN_DOLLAR_PAREN) {
      /* §12: `$(...)` infix interpolation was removed alongside `()`.
         Consume tokens up through the matching `)` so parsing can
         continue, and emit a helpful error pointing at the offending
         `$(`. */
      Token* dp_tok = parser__advance(p);
      AstNode* err = parser__error(p,
          "`$(...)` infix interpolation was removed; use `$[...]` "
          "(e.g. `\"sum=$[+ 1 2]\"`)", dp_tok);
      parser__arr_push(&segments, err);
      int depth = 1;
      while (!parser__at_end(p)) {
        TokenType t = parser__peek(p)->type;
        if (t == TOKEN_LPAREN) depth++;
        else if (t == TOKEN_RPAREN) { depth--; parser__advance(p); if (depth == 0) break; continue; }
        parser__advance(p);
      }
    }
    else if (tok->type == TOKEN_STRING_PART) {
      parser__advance(p);
      if (tok->payload.text[0] != '\0') {
        AstNode* seg = ast_alloc(p->arena);
        seg->type = AST_LIT_STRING;
        seg->start = parser__token_start(tok);
        seg->end = parser__token_end(tok);
        seg->data.lit_string.value = tok->payload.text;
        seg->data.lit_string.length = (uint32_t)strlen(tok->payload.text);
        parser__arr_push(&segments, seg);
      }
    }
    else if (tok->type == TOKEN_STRING_END) {
      parser__advance(p);
      if (tok->payload.text[0] != '\0') {
        AstNode* seg = ast_alloc(p->arena);
        seg->type = AST_LIT_STRING;
        seg->start = parser__token_start(tok);
        seg->end = parser__token_end(tok);
        seg->data.lit_string.value = tok->payload.text;
        seg->data.lit_string.length = (uint32_t)strlen(tok->payload.text);
        parser__arr_push(&segments, seg);
      }
      str_end = parser__token_end(tok);
      break;
    }
    else {
      /* EOF or unexpected token */
      str_end = parser__token_end(tok);
      break;
    }
  }

  AstNode* node = ast_alloc(p->arena);
  node->type = AST_INTERP_STRING;
  node->start = str_start;
  node->end = str_end;
  node->data.interp_string.segments = segments.nodes;
  node->data.interp_string.count = segments.count;
  return node;
}

/* -------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */

ParseResult parser_parse(LexResult tokens, arena_t* arena) {
  Parser p;
  parser__init(&p, tokens, arena);

  NodeArray top_level;
  parser__arr_init(&top_level, arena);

  while (!parser__at_end(&p)) {
    /* Skip newlines, semicolons, commas, and pragmas between commands */
    while (parser__peek(&p)->type == TOKEN_NEWLINE ||
           parser__peek(&p)->type == TOKEN_SEMICOLON ||
           parser__peek(&p)->type == TOKEN_COMMA) {
      parser__advance(&p);
    }
    if (parser__at_end(&p)) break;

    AstNode* cmd;
    if (parser__peek(&p)->type == TOKEN_USE) {
      cmd = parser__parse_use(&p);
    } else if (parser__peek(&p)->type == TOKEN_STRUCT) {
      cmd = parser__parse_defstruct(&p);
    } else if (parser__is_schema_decl(&p)) {
      cmd = parser__parse_defschema(&p);
    } else if (parser__peek(&p)->type == TOKEN_DEFMACRO) {
      cmd = parser__parse_defmacro(&p);
    } else if (parser__peek(&p)->type == TOKEN_CTX) {
      cmd = parser__parse_ctx_decl(&p);
    } else {
      cmd = parser__parse_cmd_expr(&p);
    }
    if (cmd != NULL) {
      parser__arr_push(&top_level, cmd);
    } else {
      /* Unexpected token at top level — create error node and skip */
      Token* bad = parser__peek(&p);
      AstNode* err = parser__error(&p, "unexpected token", bad);
      parser__advance(&p);
      parser__arr_push(&top_level, err);
    }
  }

  /* --- Post-parse validation for use declarations --- */

  /* Check: file-path `use` declarations must appear before any other statements;
   * runtime content-addressed `#blake3:` / `@petname/path#blake3:` pins may appear anywhere (#374). */
  int seen_non_use = 0;
  for (uint32_t i = 0; i < top_level.count; i++) {
    AstNode* node = top_level.nodes[i];
    if (node->type == AST_ERROR) continue;
    if (node->type == AST_USE) {
      int is_pinned = node->data.use_decl.path_len > 0 &&
                      (node->data.use_decl.path[0] == '#' || node->data.use_decl.path[0] == '@');
      if (seen_non_use && !is_pinned) {
        /* Replace this node with an error */
        AstNode* err = ast_alloc(arena);
        err->type  = AST_ERROR;
        err->start = node->start;
        err->end   = node->end;
        err->data.error.message = "'use' declarations must appear before all other statements";
        p.error_count++;
        top_level.nodes[i] = err;
      }
    } else {
      seen_non_use = 1;
    }
  }

  /* Check: duplicate use paths */
  for (uint32_t i = 0; i < top_level.count; i++) {
    if (top_level.nodes[i]->type != AST_USE) continue;
    for (uint32_t j = i + 1; j < top_level.count; j++) {
      if (top_level.nodes[j]->type != AST_USE) continue;
      if (top_level.nodes[i]->data.use_decl.path_len ==
              top_level.nodes[j]->data.use_decl.path_len &&
          memcmp(top_level.nodes[i]->data.use_decl.path,
                 top_level.nodes[j]->data.use_decl.path,
                 top_level.nodes[i]->data.use_decl.path_len) == 0) {
        AstNode* err = ast_alloc(arena);
        err->type  = AST_ERROR;
        err->start = top_level.nodes[j]->start;
        err->end   = top_level.nodes[j]->end;
        err->data.error.message = "duplicate use of the same module path";
        p.error_count++;
        top_level.nodes[j] = err;
      }
    }
  }

  /* Private names (underscore-prefixed) are now checked at compile time,
     not parse time, since we need module exports to validate. */

  /* Check: duplicate imported names across use declarations (destructuring form only) */
  for (uint32_t i = 0; i < top_level.count; i++) {
    if (top_level.nodes[i]->type != AST_USE) continue;
    AstNode* use_i = top_level.nodes[i];
    if (use_i->data.use_decl.is_module_binding) continue; /* skip module binding form */
    for (uint32_t ni = 0; ni < use_i->data.use_decl.name_count; ni++) {
      for (uint32_t j = i + 1; j < top_level.count; j++) {
        if (top_level.nodes[j]->type != AST_USE) continue;
        AstNode* use_j = top_level.nodes[j];
        if (use_j->data.use_decl.is_module_binding) continue; /* skip module binding form */
        for (uint32_t nj = 0; nj < use_j->data.use_decl.name_count; nj++) {
          if (use_i->data.use_decl.name_lens[ni] ==
                  use_j->data.use_decl.name_lens[nj] &&
              memcmp(use_i->data.use_decl.names[ni],
                     use_j->data.use_decl.names[nj],
                     use_i->data.use_decl.name_lens[ni]) == 0) {
            AstNode* err = ast_alloc(arena);
            err->type  = AST_ERROR;
            err->start = top_level.nodes[j]->start;
            err->end   = top_level.nodes[j]->end;
            err->data.error.message = "duplicate imported name across use declarations";
            p.error_count++;
            top_level.nodes[j] = err;
            goto next_use_j; /* skip remaining names in this use */
          }
        }
        next_use_j:;
      }
    }
  }

  ParseResult result;
  result.nodes       = top_level.nodes;
  result.count       = top_level.count;
  result.error_count = p.error_count;
  return result;
}

#endif /* PARSER_C */
