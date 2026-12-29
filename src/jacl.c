/* JACL — Unity build for the pure arena-allocated compiler frontend.
 *
 * The sole execution backend is TEMEN (codegen/*.c + runtime/); this unity
 * contains only the compiler frontend (lexer → parser → typer → shapes →
 * TEMEN macro-staging expander) with zero GC and zero host-side runtime
 * value/string/collection machinery (jacl_impl#338). */
#ifndef JACL_C
#define JACL_C

#ifndef JACL_EMIT_ONLY
#define JACL_EMIT_ONLY 1
#endif

/* --- System headers --- */
#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* --- Infrastructure (single-header libraries) --- */
#define ARENA_IMPLEMENTATION
#include "../lib/arena/arena.h"

/* platform.h is header-only, no IMPLEMENTATION define needed */
#include "../lib/platform/platform.h"

/* --- JACL compiler frontend pipeline (order matters) --- */
#include "lexer.c"
#include "ast.c"
#include "type_error.c"
#include "parser.c"
#include "shapes.c"
#include "schema.c"
#include "typer_layout.c"
#include "typer.c"
#include "caps.c"
#include "syntax.c"

#endif /* JACL_C */
