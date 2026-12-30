/* cg_arith.c — Typed unboxed arithmetic, inline monomorphic guards, strings & defaults (included by codegen.c). */

/* ---- type-driven (unboxed) i32 arithmetic ----
 *
 * Where the typer proved an arithmetic expression is i32, compute it with native i32
 * ops instead of dynamic `jacl_*` calls. Values still flow as boxed JaclVals across
 * locals/calls/blocks; unboxing happens only *within* a typed arithmetic tree, with a
 * single box at the root — so the env/frame stay all-i64 and no rep tracking leaks out.
 * (Taint/secret never reach the unboxed path: a flagged value cannot become a statically
 * typed one — jacl #95, INVARIANTS.md — so the crossings refuse it rather than dropping it.)
 *
 * Overflow (#102): the dynamic rules cannot apply here. Promotion is out — a declared i32
 * that overflowed into an i64 is no longer an i32, so an `i32`-annotated proc would return
 * something its own signature forbids — and silently wrapping would mean adding an
 * annotation changes a program's answers, which also makes widening the typer's reach
 * (#94 item 3) a semantic change rather than a speed one. So each op carries a sticky
 * "left i32 range" bit, and the tree's root turns it into the error flag: an overflowing
 * typed computation yields a catchable error, exactly like division by zero. `+% -% *%`
 * opt out — they are *defined* to wrap, so they skip the check entirely.
 *
 * The bit rides the frame in a pin, not a native value, so it survives an operand that
 * moves the emission point; the accumulator is pinned the same way (widened to i64 and
 * narrowed back), since the frame is all-i64 and a native i32 cannot ride it directly. */
static IrVal box_i32(Cx *cx, IrVal v) {
  IrVal ext = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, v);
  IrVal tag = irb_const_i64(cx->f, cx->cur, (int64_t)JACL_TAG_I32_SHIFTED);
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, ext, tag);
}
static IrVal unbox_i32(Cx *cx, IrVal boxed) {
  return irb_convert(cx->f, cx->cur, IRB_WRAP_I64, boxed);
}
/* Box a typed i32 result, folding the sticky overflow bit into the error flag. Branchless:
 * an error-flagged i32 is a perfectly good JaclVal (it is what `jacl_div` returns for a zero
 * divisor), so the flag is just another OR. */
static IrVal box_i32_checked(Cx *cx, IrVal v, int ovf_slot) {
  IrVal boxed = box_i32(cx, v);
  IrVal sh = irb_const_i64(cx->f, cx->cur, 61);   /* JACL_FLAG_ERROR */
  IrVal bit = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SHL, pin_get(cx, ovf_slot), sh);
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, boxed, bit);
}
/* Pin a native i32 across something that may move the emission point. */
static int pin_i32_push(Cx *cx, IrVal v) {
  return pin_push(cx, irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, v));
}
static IrVal pin_i32_get(Cx *cx, int slot) {
  return irb_convert(cx->f, cx->cur, IRB_WRAP_I64, pin_get(cx, slot));
}
/* OR a fresh "this op failed" bit (i32 0/1) into the sticky pin. Overflow is the common
 * source; a zero divisor uses the same bit, since both end as the tree's error flag. */
static void ovf_mark(Cx *cx, int ovf_slot, IrVal bad) {
  IrVal wide = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, bad);
  cx->locals[ovf_slot].value =
      irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, pin_get(cx, ovf_slot), wide);
}

/* True when `[op …]` can be lowered to native i32 arithmetic (typer proved i32). */
static int i32_arith(AstNode *node) {
  if (node->type != AST_COMMAND || node->inferred_type != TYPE_I32) return 0;
  uint16_t hid = node->data.command.head_id;
  return hid == HEAD_PLUS || hid == HEAD_MINUS || hid == HEAD_STAR ||
         hid == HEAD_PLUS_PCT || hid == HEAD_MINUS_PCT || hid == HEAD_STAR_PCT ||
         hid == HEAD_SLASH || hid == HEAD_PERCENT;
}
/* Division and remainder need the domain cases handled *before* the native op runs: a zero
 * divisor, and `INT32_MIN / -1` whose true quotient is not an i32. Both would trap the host,
 * so neither can simply be computed and checked afterwards. */
static int i32_divrem(uint16_t hid) { return hid == HEAD_SLASH || hid == HEAD_PERCENT; }
/* Does this typed head wrap by definition (`+% -% *%`)? Then no overflow check. */
static int i32_arith_wraps(uint16_t hid) {
  return hid == HEAD_PLUS_PCT || hid == HEAD_MINUS_PCT || hid == HEAD_STAR_PCT;
}
/* Can lowering `node` leave the current block? Literals and variable reads cannot (a read is
 * a frame value, a global get, or a cell load — no block ever ends), and a typed arithmetic
 * node can only move if one of its operands does. Everything else is assumed to move, so the
 * accumulator gets pinned across it. Keeping the common `[+ $n 1]` shape pin-free is worth
 * the check: a pin costs a widen and a narrow around every operand. */
static int i32_operand_stays_put(AstNode *n) {
  switch (n->type) {
    case AST_LIT_INT: case AST_LIT_FLOAT: case AST_VAR_REF: return 1;
    case AST_COMMAND:
      if (!i32_arith(n)) return 0;
      for (uint32_t i = 0; i < n->data.command.arg_count; i++)
        if (!i32_operand_stays_put(n->data.command.args[i])) return 0;
      return 1;
    default: return 0;
  }
}

/* `a / b` or `a % b` on native i32s, branchless.
 *
 * Two inputs must never reach the machine instruction: a zero divisor (a trap) and
 * `INT32_MIN / -1`, whose true quotient is not an i32 (also a trap). Neither can be computed
 * and checked afterwards, so both are steered around by substituting a divisor of 1.
 *
 * They are then *reported* differently, because only one of them is an overflow:
 *   - a zero divisor is a domain error: the payload is masked to 0 and the sticky bit set, so
 *     `[/ $a 0]` in a typed tree gives the same error-flagged 0 the runtime does.
 *   - `INT32_MIN / -1` is an **overflow** — the answer exists (2^31), it just does not fit the
 *     declared width — so V5's "a declared width errors on overflow" applies and the sticky bit
 *     is set for it too. This used to report nothing and return the substituted `INT32_MIN / 1`,
 *     which made a typed `[/ INT32_MIN -1]` wrap silently while the typed `[* INT32_MIN -1]`
 *     beside it errored (jacl #94 item 1). The old comment justified that by agreement with
 *     `jacl_div` — but `jacl_div` was wrong here too, and is fixed alongside this.
 *   - `INT32_MIN % -1` is exactly 0 and fits, so remainder reports nothing for it, and the
 *     substituted divisor produces that 0 for free.
 *
 * No branch, so it composes with the rest of the tree rather than moving the emission point. */
static IrVal emit_i32_divrem(Cx *cx, IrBinOp op, IrVal a, IrVal b, int ovf_slot) {
  IrVal zero = irb_const_i32(cx->f, cx->cur, 0);
  IrVal one  = irb_const_i32(cx->f, cx->cur, 1);
  IrVal mone = irb_const_i32(cx->f, cx->cur, -1);
  IrVal imin = irb_const_i32(cx->f, cx->cur, INT32_MIN);

  IrVal is_zero = irb_intcmp(cx->f, cx->cur, IRB_I32, IRB_EQ, b, zero);
  IrVal a_min   = irb_intcmp(cx->f, cx->cur, IRB_I32, IRB_EQ, a, imin);
  IrVal b_mone  = irb_intcmp(cx->f, cx->cur, IRB_I32, IRB_EQ, b, mone);
  IrVal is_ovf  = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, a_min, b_mone);
  IrVal bad     = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_OR, is_zero, is_ovf);

  /* bsafe = bad ? 1 : b, as a mask so there is no branch */
  IrVal bmask = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_SUB, zero, bad);   /* 0 or ~0 */
  IrVal keepb = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_XOR, bmask, mone); /* ~bmask */
  IrVal bsafe = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_OR,
                           irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, b, keepb),
                           irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, one, bmask));

  IrVal r = irb_intbin(cx->f, cx->cur, IRB_I32, op, a, bsafe);
  /* a zero divisor yields 0, whatever the substituted divide produced: mask by 0 - (b != 0) */
  IrVal notzero = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_XOR, is_zero, one);
  IrVal zmask   = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_SUB, zero, notzero);  /* 0 or ~0 */
  r = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, r, zmask);
  /* divide reports both steered inputs; remainder only the zero one (see above) */
  ovf_mark(cx, ovf_slot, op == IRB_DIV_S ? bad : is_zero);
  return r;
}

/* Lower `node` to a native i32 value, ORing each op's overflow into `ovf_slot`. Typed
 * `+ - *` (and `+% -% *%`) stay unboxed recursively; literals are i32 constants; anything
 * else is computed boxed then unboxed. */
static IrVal emit_has_any_flag(Cx *cx, IrVal v);                     /* fwd */
static int emit_raw_call(Cx *cx, AstNode *node, Proc *p, IrVal out[2]);  /* fwd */
static Proc *tail_call_proc(Cx *cx, AstNode *node);                      /* fwd */
static int check_buf_arg_sizes(Cx *cx, Proc *p, AstNode *node);          /* fwd */
static IrVal compile_i32(Cx *cx, AstNode *node, int ovf_slot) {
  if (cx->failed) return 0;
  if (node->type == AST_LIT_INT) {
    if (!lit_fits_i32(node)) { cx_fail(cx, "integer literal out of range for i32"); return 0; }
    return irb_const_i32(cx->f, cx->cur, (int32_t)node->data.lit_int.value);
  }
  /* A raw i32 binding is read straight out of its slot. Only REP_I32 takes this path — a
   * tagged binding keeps the fallback below, so nothing changes for it. */
  if (node->type == AST_VAR_REF) {
    Binding *bd = env_lookup_marked(cx, node->data.var_ref.name, node->data.var_ref.length, node->scope_mark);
    if (bd && bd->rep == REP_I32 && !bd->is_cell) return env_raw_i32(cx, bd);
  }
  {
    AstNode *root = NULL; int lsidx = -1, lfi = -1; uint32_t toff = 0;
    if (peel_flat_field_chain(cx, node, &root, &lsidx, &lfi, &toff)) {
      uint16_t tc = cx->sdefs[lsidx].flay[lfi].type_code;
      if (tc <= 4) {
        IrVal sv = compile_expr(cx, root);
        return cx->failed ? 0 : emit_fstruct_load_raw(cx, sv, toff, tc, REP_I32);
      }
    }
  }
  if (i32_arith(node)) {
    uint16_t hid = node->data.command.head_id;
    int wraps = i32_arith_wraps(hid);
    int divrem = i32_divrem(hid);
    IrBinOp op = (hid == HEAD_PLUS || hid == HEAD_PLUS_PCT) ? IRB_ADD
               : (hid == HEAD_MINUS || hid == HEAD_MINUS_PCT) ? IRB_SUB
               : (hid == HEAD_SLASH) ? IRB_DIV_S
               : (hid == HEAD_PERCENT) ? IRB_REM_S : IRB_MUL;
    uint32_t argc = node->data.command.arg_count;
    IrVal acc = compile_i32(cx, node->data.command.args[0], ovf_slot);
    for (uint32_t i = 1; i < argc; i++) {
      AstNode *arg = node->data.command.args[i];
      int pa = i32_operand_stays_put(arg) ? -1 : pin_i32_push(cx, acc);
      IrVal r = compile_i32(cx, arg, ovf_slot);
      if (pa >= 0) { acc = pin_i32_get(cx, pa); pin_drop(cx, pa); }
      if (cx->failed) return 0;
      if (divrem) { acc = emit_i32_divrem(cx, op, acc, r, ovf_slot); continue; }
      if (wraps) {                       /* defined to wrap: the bare i32 op is the answer */
        acc = irb_intbin(cx->f, cx->cur, IRB_I32, op, acc, r);
        continue;
      }
      /* Compute in 64 bits on the sign-extended operands so the i32 overflow is
       * observable, then narrow. Both operands are i32-ranged, so the i64 op cannot
       * itself overflow (|a*b| < 2^62). */
      IrVal ea = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, acc);
      IrVal eb = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, r);
      IrVal r64 = irb_intbin(cx->f, cx->cur, IRB_I64, op, ea, eb);
      IrVal narrow = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, r64);
      IrVal back = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, narrow);
      ovf_mark(cx, ovf_slot, irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, back, r64));
      acc = narrow;
    }
    return acc;
  }
  /* A call to a proc whose return is a raw i32 (#94 slice 2b): take the value word straight
   * into this tree. The callee's error word folds into the sticky overflow bit — the same
   * channel an overflow inside this tree uses — so no box, no unbox, and no new mechanism. */
  {
    Proc *rp = tail_call_proc(cx, node);
    if (rp && rp->rawret == REP_I32) {
      IrVal pr[2];
      if (emit_raw_call(cx, node, rp, pr) == 2) {
        if (cx->failed) return 0;
        IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
        ovf_mark(cx, ovf_slot, irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, pr[1], zero));
        return unbox_i32(cx, pr[0]);   /* the slot is sign-extended; wrap back to i32 */
      }
      if (cx->failed) return 0;
    }
  }
  /* A dyn value crossing into a raw i32. `unbox_i32` is a truncation, so every one of the
   * three flags is about to be thrown away; under jacl #95 a flagged value must not become a
   * static one at all. The i32 tier already has a channel for exactly this — the sticky
   * overflow bit — so the flag test just ORs into it, and the tree root turns it into an
   * error flag (`box_i32_checked`) or a branch (`compile_i32_tree_raw`) like any overflow.
   * Branchless, and no new mechanism. */
  IrVal boxed = compile_expr(cx, node);            /* var-refs, calls, dyn ops, … */
  if (cx->failed) return 0;
  ovf_mark(cx, ovf_slot, emit_has_any_flag(cx, boxed));
  return unbox_i32(cx, boxed);
}
/* ---- typed i64: a raw, untagged 64-bit word (#106) ----
 *
 * Where the typer proved `i64`, the value is a machine word in a frame slot — no tag, and
 * therefore no spare bits to carry an error flag the way an i32 tree's result does. So an
 * overflowing op cannot return an error *value*: it branches out through the enclosing
 * `[try …]` handler or the function's error return, which is the same observable rule
 * ("a declared width errors on overflow, catchably") reached by a different mechanism.
 *
 * The branch is emitted once, at the tree's root, off a sticky bit the ops OR into — so the
 * ops themselves stay straight-line and an operand's block moves cannot strand the
 * accumulator (the sticky bit and the accumulator both ride the frame as pins). */
static void emit_error_branch_if(Cx *cx, IrVal truth, IrVal errv);   /* fwd */
static IrVal emit_is_error_bit(Cx *cx, IrVal v);                     /* fwd */
static int i64_arith(AstNode *node) {
  if (node->type != AST_COMMAND || node->inferred_type != TYPE_I64) return 0;
  uint16_t hid = node->data.command.head_id;
  return hid == HEAD_PLUS || hid == HEAD_MINUS || hid == HEAD_STAR ||
         hid == HEAD_PLUS_PCT || hid == HEAD_MINUS_PCT || hid == HEAD_STAR_PCT ||
         hid == HEAD_SLASH || hid == HEAD_PERCENT;
}
static IrVal compile_raw_i64(Cx *cx, AstNode *node, int ovf_slot);

/* `a op b` on raw words, ORing "this overflowed" into the sticky pin. There is no wider
 * machine type to compute in, so the overflow is derived from the operands and the result:
 *   add  — the operands agreed in sign and the result disagrees with them
 *   sub  — the operands differed in sign and the result disagrees with the left one
 *   mul  — dividing back does not recover the left operand (guarding the zero case) */
/* `a / b` or `a % b` on raw i64 words, branchless — the 64-bit sibling of `emit_i32_divrem`,
 * with the same two steered inputs (a zero divisor; `INT64_MIN / -1`, whose true quotient 2^63
 * is not an i64) and the same split in what they report. It is a *separate* function rather
 * than a width parameter because the constants and the sticky-bit extension differ, and the
 * i32 version computes its mask in i32 where this one cannot.
 *
 * The dynamic tower answers `INT64_MIN / -1` by promoting to bigint (#104) — which is right
 * for `dyn`, and is exactly why the raw tier has to refuse it: the value does not fit the
 * declared width, so it takes the overflow branch. Before this, a typed i64 `/` was not
 * lowered at all and went through `jacl_div`; the promoted bigint then crossed back into the
 * raw slot through `jacl_i64_unbox`, which has no error channel and returned **0**. So the
 * native lowering fixes a wrong answer as well as removing a call (jacl #94 item 1). */
static IrVal emit_i64_divrem(Cx *cx, IrBinOp op, IrVal a, IrVal b, int ovf_slot) {
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  IrVal one  = irb_const_i64(cx->f, cx->cur, 1);
  IrVal mone = irb_const_i64(cx->f, cx->cur, -1);
  IrVal imin = irb_const_i64(cx->f, cx->cur, INT64_MIN);

  IrVal is_zero = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, b, zero);   /* i32 0/1 */
  IrVal a_min   = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, a, imin);
  IrVal b_mone  = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, b, mone);
  IrVal is_ovf  = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, a_min, b_mone);
  IrVal bad     = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_OR, is_zero, is_ovf);
  IrVal bad64   = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, bad);

  /* bsafe = bad ? 1 : b, as a mask so there is no branch */
  IrVal bmask = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SUB, zero, bad64);  /* 0 or ~0 */
  IrVal keepb = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, bmask, mone);  /* ~bmask */
  IrVal bsafe = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR,
                           irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, b, keepb),
                           irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, one, bmask));

  IrVal r = irb_intbin(cx->f, cx->cur, IRB_I64, op, a, bsafe);
  /* a zero divisor yields 0, whatever the substituted divide produced */
  IrVal z64   = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, is_zero);
  IrVal zmask = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SUB, z64, one);    /* 0 -> ~0, 1 -> 0 */
  r = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, r, zmask);
  /* divide reports both steered inputs; `INT64_MIN % -1` is exactly 0 and fits, so remainder
   * reports only the zero divisor. */
  ovf_mark(cx, ovf_slot, op == IRB_DIV_S ? bad : is_zero);
  return r;
}

static IrVal emit_i64_op(Cx *cx, IrBinOp op, IrVal a, IrVal b, int wraps, int ovf_slot) {
  IrVal r = irb_intbin(cx->f, cx->cur, IRB_I64, op, a, b);
  if (wraps) return r;
  IrVal wide;
  if (op == IRB_MUL) {
    /* No sign trick for multiply, and "divide back and compare" traps on INT64_MIN / -1,
     * so the runtime answers this one. Add and subtract stay inline. */
    IrVal ma[] = {cx->sp, a, b};
    wide = emit_rt_call(cx, "jacl_i64_mul_ovf", ma, 3);
  } else {
    IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
    IrVal ab = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, a, b);
    IrVal ar = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, a, r);
    /* add overflows when the operands agreed in sign (a^b >= 0) and the result disagrees
     * with them (a^r < 0); subtract, when they differed (a^b < 0) and a^r < 0 */
    IrVal same_sign = irb_intcmp(cx->f, cx->cur, IRB_I64, op == IRB_ADD ? IRB_GE_S : IRB_LT_S,
                                 ab, zero);
    IrVal flipped = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_LT_S, ar, zero);
    IrVal bad = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, same_sign, flipped);
    wide = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, bad);
  }
  cx->locals[ovf_slot].value =
      irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, pin_get(cx, ovf_slot), wide);
  return r;
}

static IrVal compile_raw_i64(Cx *cx, AstNode *node, int ovf_slot) {
  if (cx->failed) return 0;
  if (node->type == AST_LIT_INT) {
    if (node->data.lit_int.big) { cx_fail(cx, "integer literal out of range for i64"); return 0; }
    return irb_const_i64(cx->f, cx->cur, (int64_t)node->data.lit_int.value);
  }
  if (node->type == AST_VAR_REF) {
    Binding *bd = env_lookup_marked(cx, node->data.var_ref.name, node->data.var_ref.length, node->scope_mark);
    if (bd) return env_raw_i64(cx, bd);
  }
  {
    AstNode *root = NULL; int lsidx = -1, lfi = -1; uint32_t toff = 0;
    if (peel_flat_field_chain(cx, node, &root, &lsidx, &lfi, &toff)) {
      uint16_t tc = cx->sdefs[lsidx].flay[lfi].type_code;
      if (tc == 6) {
        IrVal sv = compile_expr(cx, root);
        return cx->failed ? 0 : emit_fstruct_load_raw(cx, sv, toff, tc, REP_I64);
      }
    }
  }
  if (i64_arith(node)) {
    uint16_t hid = node->data.command.head_id;
    int wraps = i32_arith_wraps(hid);
    int divrem = i32_divrem(hid);
    IrBinOp op = (hid == HEAD_PLUS || hid == HEAD_PLUS_PCT) ? IRB_ADD
               : (hid == HEAD_MINUS || hid == HEAD_MINUS_PCT) ? IRB_SUB
               : (hid == HEAD_SLASH) ? IRB_DIV_S
               : (hid == HEAD_PERCENT) ? IRB_REM_S : IRB_MUL;
    uint32_t argc = node->data.command.arg_count;
    IrVal acc = compile_raw_i64(cx, node->data.command.args[0], ovf_slot);
    for (uint32_t i = 1; i < argc; i++) {
      AstNode *arg = node->data.command.args[i];
      int pa = i32_operand_stays_put(arg) ? -1 : pin_push(cx, acc);   /* raw words ride as is */
      IrVal r = compile_raw_i64(cx, arg, ovf_slot);
      if (pa >= 0) { acc = pin_get(cx, pa); pin_drop(cx, pa); }
      if (cx->failed) return 0;
      acc = divrem ? emit_i64_divrem(cx, op, acc, r, ovf_slot)
                   : emit_i64_op(cx, op, acc, r, wraps, ovf_slot);
    }
    return acc;
  }
  /* A call to a proc whose return is a raw i64 (#94 slice 2b): the value word is already the
   * word this tier wants, and the error word leaves by the branch an overflow takes. */
  {
    Proc *rp = tail_call_proc(cx, node);
    if (rp && rp->rawret == REP_I64) {
      IrVal pr[2];
      if (emit_raw_call(cx, node, rp, pr) == 2) {
        if (cx->failed) return 0;
        int pv = pin_push(cx, pr[0]);
        int pe = pin_push(cx, pr[1]);
        IrVal e = pin_get(cx, pe);
        IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
        IrVal truth = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, e, zero);
        emit_error_branch_if(cx, truth, pin_get(cx, pe));
        IrVal val = pin_get(cx, pv);
        pin_release(cx, pv, 2);
        return val;
      }
      if (cx->failed) return 0;
    }
  }
  { /* A dyn value crossing into the raw world. The word has no spare bits, so *none* of the
     * three flags can survive the crossing — and under jacl #95 a flagged value must not
     * become a static one at all. All three leave by the branch an overflow takes, with the
     * error bit forced on so a merely tainted value arrives as an error rather than as a
     * plain number that quietly lost its flag. (An already-error value is unchanged by the
     * OR, so error propagation keeps its old behaviour exactly.) */
    IrVal v = compile_expr(cx, node);
    if (cx->failed) return 0;
    int pv = pin_push(cx, v);
    IrVal flagged = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, v,
                               irb_const_i64(cx->f, cx->cur, JACLVAL_FLAG_ERROR));
    emit_error_branch_if(cx, emit_has_any_flag(cx, v), flagged);
    v = pin_get(cx, pv);
    pin_drop(cx, pv);
    IrVal a[] = {cx->sp, v};
    return emit_rt_call(cx, "jacl_i64_unbox", a, 2); }
}

/* Finish a raw tree: branch out through the error path when its sticky bit is set. `clear` is
 * the constant the bit started as, in block `start`. A tree none of whose ops could set the bit (a
 * literal, a raw binding read) still holds that constant there, so it gets no branch, since there
 * is nothing to check. A value id names a value only within its block, so the block is compared
 * too: a tree that moved the emission point gets the branch. */
static void emit_sticky_branch(Cx *cx, int ovf, IrBlock start, IrVal clear) {
  IrVal bit = pin_get(cx, ovf);
  if (cx->cur == start && bit == clear) return;
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  IrVal truth = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, bit, zero);
  IrVal errv = irb_const_i64(cx->f, cx->cur, JACLVAL_FLAG_ERROR | (int64_t)JACL_TAG_I32_SHIFTED);
  emit_error_branch_if(cx, truth, errv);
}

/* Compile a typed i64 tree to a raw word, branching out on overflow at the root. */
static IrVal compile_i64_tree(Cx *cx, AstNode *node) {
  IrBlock start = cx->cur;
  IrVal clear = irb_const_i64(cx->f, cx->cur, 0);
  int ovf = pin_push(cx, clear);
  IrVal v = compile_raw_i64(cx, node, ovf);
  if (cx->failed) { pin_release(cx, ovf, 1); return 0; }
  int pv = pin_push(cx, v);
  emit_sticky_branch(cx, ovf, start, clear);
  v = pin_get(cx, pv);
  pin_release(cx, ovf, 2);
  return v;
}

/* ---- typed u32 / u64: raw *unsigned* words (#119) ----
 *
 * `docs/TEMEN_NUMERICS.md` § "The integer model" puts signedness on the **static** side only:
 * `u32`/`u64` are C-like exact-width types, and `dyn` is signed always. Before this the static
 * unsigned types had no lowering at all — every `u32`/`u64` operation went through the dynamic
 * tower on tagged values, which reads every operand as an `int64_t` and uses the *signed* op.
 * For `u32` that happens to give the right answer (every u32 value fits a signed i64, so the
 * promotion makes the signed op exact), so this is a speed change there. For `u64` above
 * `INT64_MAX` it does not: `/`, `%` and every comparison answered wrongly, and the only reason
 * no program saw it is the range caps in `typer__int_range` / `jacl_to_cast` that keep those
 * values unreachable from source.
 *
 * `+ - *` are bit-identical to the signed ops. Everything that differs is here:
 *   - `/` and `%` use `IRB_DIV_U` / `IRB_REM_U`, and have **one** domain case rather than two.
 *     There is no unsigned analogue of `INT_MIN / -1`, so the signed version's substituted-
 *     divisor mask collapses to `b | (b == 0)`.
 *   - comparisons use `IRB_LT_U` / `IRB_LE_U` / `IRB_GT_U` / `IRB_GE_U` (`typed_cmp_op`).
 *   - overflow is a **carry-out**, not a sign flip, so `emit_i64_op`'s operand-sign trick does
 *     not transfer: `a + b` carries exactly when `r <u a`, `a - b` borrows exactly when
 *     `a <u b`, and multiply has no such trick so it asks `jacl_u64_mul_ovf`. At 32 bits the
 *     i32 shape still works, with the operands **zero**-extended instead of sign-extended.
 *
 * One pair of functions covers both widths, since the shapes are identical apart from those
 * three points and the pin: a native i32 cannot ride the all-i64 frame, so a 32-bit
 * accumulator is zero-extended across a move and narrowed back (`pin_i32_push`), while a
 * 64-bit one rides as is. */
static int uint_arith(AstNode *node, int bits) {
  if (node->type != AST_COMMAND) return 0;
  if (node->inferred_type != (bits == 32 ? TYPE_U32 : TYPE_U64)) return 0;
  uint16_t hid = node->data.command.head_id;
  return hid == HEAD_PLUS || hid == HEAD_MINUS || hid == HEAD_STAR ||
         hid == HEAD_PLUS_PCT || hid == HEAD_MINUS_PCT || hid == HEAD_STAR_PCT ||
         hid == HEAD_SLASH || hid == HEAD_PERCENT;
}
/* The unsigned width the typer proved for `node`, or 0. */
static int uint_width(AstNode *n) {
  return n->inferred_type == TYPE_U32 ? 32 : n->inferred_type == TYPE_U64 ? 64 : 0;
}
/* Can lowering `node` leave the current block? Same reasoning as `i32_operand_stays_put`. */
static int uint_operand_stays_put(AstNode *n, int bits) {
  switch (n->type) {
    case AST_LIT_INT: case AST_VAR_REF: return 1;
    case AST_COMMAND:
      if (!uint_arith(n, bits)) return 0;
      for (uint32_t i = 0; i < n->data.command.arg_count; i++)
        if (!uint_operand_stays_put(n->data.command.args[i], bits)) return 0;
      return 1;
    default: return 0;
  }
}

/* `a / b` or `a % b` on raw unsigned words, branchless, matching what the tower *should*
 * answer for these types. Only a zero divisor can reach the machine instruction and trap, and
 * `b | (b == 0)` substitutes a divisor of 1 for it with no mask arithmetic. The payload is
 * then masked to 0 and the sticky error bit set, so `[/ $a 0]` inside a typed tree produces
 * the same error-flagged 0 the runtime does. */
static IrVal emit_uint_divrem(Cx *cx, int bits, IrBinOp op, IrVal a, IrVal b, int ovf_slot) {
  IrType ty = bits == 32 ? IRB_I32 : IRB_I64;
  IrVal zero = bits == 32 ? irb_const_i32(cx->f, cx->cur, 0) : irb_const_i64(cx->f, cx->cur, 0);
  IrVal one  = bits == 32 ? irb_const_i32(cx->f, cx->cur, 1) : irb_const_i64(cx->f, cx->cur, 1);
  IrVal is0  = irb_intcmp(cx->f, cx->cur, ty, IRB_EQ, b, zero);          /* i32 0/1 */
  IrVal is0t = bits == 32 ? is0 : irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, is0);
  IrVal bsafe = irb_intbin(cx->f, cx->cur, ty, IRB_OR, b, is0t);         /* 0 -> 1, else b */
  IrVal r = irb_intbin(cx->f, cx->cur, ty, op, a, bsafe);
  IrVal mask = irb_intbin(cx->f, cx->cur, ty, IRB_SUB, is0t, one);       /* 0 -> ~0, 1 -> 0 */
  r = irb_intbin(cx->f, cx->cur, ty, IRB_AND, r, mask);
  ovf_mark(cx, ovf_slot, is0);
  return r;
}

/* `a op b` on raw unsigned words, ORing the carry-out into the sticky pin. */
static IrVal emit_uint_op(Cx *cx, int bits, IrBinOp op, IrVal a, IrVal b, int wraps, int ovf_slot) {
  if (wraps) return irb_intbin(cx->f, cx->cur, bits == 32 ? IRB_I32 : IRB_I64, op, a, b);
  if (bits == 32) {
    /* Compute in 64 bits on the **zero**-extended operands so the carry out of 32 is
     * observable, then narrow. `(2^32-1)^2` does not fit a *signed* i64, but the comparison
     * below is bitwise (`IRB_NE`), so the product only has to be exact modulo 2^64 — and it
     * is, since the true product is below 2^64. */
    IrVal ea = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, a);
    IrVal eb = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, b);
    IrVal r64 = irb_intbin(cx->f, cx->cur, IRB_I64, op, ea, eb);
    IrVal narrow = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, r64);
    IrVal back = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, narrow);
    ovf_mark(cx, ovf_slot, irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, back, r64));
    return narrow;
  }
  IrVal r = irb_intbin(cx->f, cx->cur, IRB_I64, op, a, b);
  if (op == IRB_MUL) {
    /* No carry trick for multiply, and "divide back and compare" costs a second division, so
     * the runtime answers this one — the unsigned sibling of `jacl_i64_mul_ovf`. */
    IrVal ma[] = {cx->sp, a, b};
    IrVal w = emit_rt_call(cx, "jacl_u64_mul_ovf", ma, 3);
    cx->locals[ovf_slot].value =
        irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, pin_get(cx, ovf_slot), w);
    return r;
  }
  /* add carries exactly when the sum wrapped below the left operand; subtract borrows exactly
   * when the left operand was the smaller one. Two unsigned compares, no sign reasoning. */
  IrVal bad = op == IRB_ADD ? irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_LT_U, r, a)
                            : irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_LT_U, a, b);
  ovf_mark(cx, ovf_slot, bad);
  return r;
}

/* Lower `node` to a raw unsigned word of `bits` width, ORing each op's carry-out into
 * `ovf_slot`. The shape mirrors `compile_i32` / `compile_raw_i64`: typed arithmetic stays
 * unboxed recursively, literals are constants, a raw slot is read straight, a raw-return call
 * hands its pair over, and anything else is computed boxed and then crossed. */
/* A literal past `INT64_MAX` arrives as its **digit span** rather than a value (the lexer's
 * `is_big`). `u64` is the one static width that can hold one, so it is the one width that has
 * to read the digits — the typer checks the same thing with the same shape
 * (`typer__big_lit_u64`); this is the backstop that turns the checked literal into a word. */
static int lit_big_u64(AstNode *n, uint64_t *out) {
  const char *d = n->data.lit_int.big;
  uint32_t len = n->data.lit_int.big_len;
  if (!d || len == 0 || len > 20) return 0;        /* UINT64_MAX is 20 digits */
  uint64_t u = 0;
  for (uint32_t i = 0; i < len; i++) {
    if (d[i] < '0' || d[i] > '9') return 0;
    uint64_t t = u * 10u + (uint64_t)(d[i] - '0');
    if (t / 10u != u) return 0;                    /* overflowed 64 bits */
    u = t;
  }
  *out = u;
  return 1;
}
static IrVal compile_uint(Cx *cx, AstNode *node, int bits, int ovf_slot) {
  if (cx->failed) return 0;
  if (node->type == AST_LIT_INT) {
    /* An out-of-range literal is the typer's to refuse (#112); this is the backstop. */
    if (node->data.lit_int.big) {
      uint64_t u;
      if (bits == 64 && lit_big_u64(node, &u))
        return irb_const_i64(cx->f, cx->cur, (int64_t)u);
      cx_fail(cx, bits == 32 ? "integer literal out of range for u32"
                             : "integer literal out of range for u64");
      return 0;
    }
    int64_t v = node->data.lit_int.value;
    if (v < 0 || (bits == 32 && v > (int64_t)UINT32_MAX)) {
      cx_fail(cx, bits == 32 ? "integer literal out of range for u32"
                             : "integer literal out of range for u64");
      return 0;
    }
    return bits == 32 ? irb_const_i32(cx->f, cx->cur, (int32_t)(uint32_t)v)
                      : irb_const_i64(cx->f, cx->cur, v);
  }
  if (node->type == AST_VAR_REF) {
    Binding *bd = env_lookup_marked(cx, node->data.var_ref.name, node->data.var_ref.length, node->scope_mark);
    if (bd && bd->rep == (bits == 32 ? REP_U32 : REP_U64) && !bd->is_cell)
      return env_raw_uint(cx, bd, bits);
  }
  if (bits == 64 && node->type == AST_COMMAND &&
      (node->data.command.head_id == HEAD_SIZEOF || node->data.command.head_id == HEAD_ALIGNOF)) {
    uint32_t sv = 0;
    if (cg_sizeof_alignof_node(cx, node, &sv))
      return irb_const_i64(cx->f, cx->cur, (int64_t)sv);
  }
  {
    AstNode *root = NULL; int lsidx = -1, lfi = -1; uint32_t toff = 0;
    if (peel_flat_field_chain(cx, node, &root, &lsidx, &lfi, &toff)) {
      uint16_t tc = cx->sdefs[lsidx].flay[lfi].type_code;
      if ((bits == 32 && tc == 5) || (bits == 64 && tc == 7)) {
        IrVal sv = compile_expr(cx, root);
        return cx->failed ? 0 : emit_fstruct_load_raw(cx, sv, toff, tc, bits == 32 ? REP_U32 : REP_U64);
      }
    }
  }
  if (uint_arith(node, bits)) {
    uint16_t hid = node->data.command.head_id;
    int wraps = i32_arith_wraps(hid);
    int divrem = i32_divrem(hid);
    IrBinOp op = (hid == HEAD_PLUS || hid == HEAD_PLUS_PCT) ? IRB_ADD
               : (hid == HEAD_MINUS || hid == HEAD_MINUS_PCT) ? IRB_SUB
               : (hid == HEAD_SLASH) ? IRB_DIV_U
               : (hid == HEAD_PERCENT) ? IRB_REM_U : IRB_MUL;
    uint32_t argc = node->data.command.arg_count;
    IrVal acc = compile_uint(cx, node->data.command.args[0], bits, ovf_slot);
    for (uint32_t i = 1; i < argc; i++) {
      AstNode *arg = node->data.command.args[i];
      int pa = uint_operand_stays_put(arg, bits) ? -1
             : (bits == 32 ? pin_i32_push(cx, acc) : pin_push(cx, acc));
      IrVal r = compile_uint(cx, arg, bits, ovf_slot);
      if (pa >= 0) {
        acc = bits == 32 ? pin_i32_get(cx, pa) : pin_get(cx, pa);
        pin_drop(cx, pa);
      }
      if (cx->failed) return 0;
      acc = divrem ? emit_uint_divrem(cx, bits, op, acc, r, ovf_slot)
                   : emit_uint_op(cx, bits, op, acc, r, wraps, ovf_slot);
    }
    return acc;
  }
  /* A call to a proc whose raw return is this very width (#94 slice 2b): take the value word
   * straight in, and fold the callee's error word into the sticky bit this tree already has
   * for a carry-out. No box, no unbox, no new mechanism. */
  {
    Proc *rp = tail_call_proc(cx, node);
    if (rp && rp->rawret == (bits == 32 ? REP_U32 : REP_U64)) {
      IrVal pr[2];
      if (emit_raw_call(cx, node, rp, pr) == 2) {
        if (cx->failed) return 0;
        IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
        ovf_mark(cx, ovf_slot, irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, pr[1], zero));
        return bits == 32 ? unbox_i32(cx, pr[0]) : pr[0];
      }
      if (cx->failed) return 0;
    }
  }
  /* A tagged value crossing into a raw unsigned word. Under jacl #95 a flagged value must not
   * become a static one at all, and the word has no spare bit to carry the flag, so all three
   * flags OR into the sticky bit — the same channel a carry-out uses. The unbox is a runtime
   * call rather than a narrow because a u32 above `INT32_MAX` is boxed as a wide cell. */
  IrVal boxed = compile_expr(cx, node);
  if (cx->failed) return 0;
  ovf_mark(cx, ovf_slot, emit_has_any_flag(cx, boxed));
  IrVal ua[] = {cx->sp, boxed};
  IrVal w = emit_rt_call(cx, "jacl_u64_unbox", ua, 2);
  return bits == 32 ? unbox_i32(cx, w) : w;
}

/* Box a typed unsigned result, folding the sticky carry-out bit into the error flag — the
 * unsigned `box_i32_checked`. Unlike that one this needs a call: the canonical dynamic form of
 * a value past `INT32_MAX` is a wide cell (and past `INT64_MAX`, a bigint), which is an
 * allocation, not an OR. */
static IrVal box_uint_checked(Cx *cx, int bits, IrVal v, int ovf_slot) {
  IrVal w = bits == 32 ? irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, v) : v;
  IrVal ba[] = {cx->sp, w};
  IrVal boxed = emit_rt_call(cx, rep_box_fn(bits == 32 ? REP_U32 : REP_U64), ba, 2);
  IrVal sh = irb_const_i64(cx->f, cx->cur, 61);   /* JACL_FLAG_ERROR */
  IrVal bit = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SHL, pin_get(cx, ovf_slot), sh);
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, boxed, bit);
}

/* Compile a whole typed unsigned tree to a boxed JaclVal, error-flagged on any carry-out. */
static IrVal compile_uint_tree(Cx *cx, AstNode *node, int bits) {
  int ovf = pin_push(cx, irb_const_i64(cx->f, cx->cur, 0));
  IrVal v = compile_uint(cx, node, bits, ovf);
  IrVal res = cx->failed ? 0 : box_uint_checked(cx, bits, v, ovf);
  pin_release(cx, ovf, 1);
  return res;
}

/* Compile a typed unsigned tree to a raw word for a REP_U32/REP_U64 slot, branching out on a
 * carry-out at the root. Same trade as `compile_i32_tree_raw` and for the same reason: a raw
 * word has no spare bit to hold the error, so the sticky bit becomes control flow. The 32-bit
 * form **zero**-extends, which is that slot's invariant. */
static IrVal compile_uint_tree_raw(Cx *cx, AstNode *node, int bits) {
  IrBlock start = cx->cur;
  IrVal clear = irb_const_i64(cx->f, cx->cur, 0);
  int ovf = pin_push(cx, clear);
  IrVal v = compile_uint(cx, node, bits, ovf);
  if (cx->failed) { pin_release(cx, ovf, 1); return 0; }
  int pv = pin_push(cx, bits == 32 ? irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, v) : v);
  emit_sticky_branch(cx, ovf, start, clear);
  IrVal out = pin_get(cx, pv);
  pin_release(cx, ovf, 2);
  return out;
}

/* Compile a typed i32 tree to a raw, sign-extended word for a REP_I32 slot, branching out on
 * overflow at the root.
 *
 * The boxed sibling below can fold the sticky overflow bit into the result's error flag,
 * because a tagged i32 has a spare bit to put it in. A raw word does not, so the same bit has
 * to become control flow — through the enclosing `[try …]` or the function's error return.
 * Identical trade to `compile_i64_tree`, forced by the same fact about the representation. */
static IrVal compile_i32_tree_raw(Cx *cx, AstNode *node) {
  IrBlock start = cx->cur;
  IrVal clear = irb_const_i64(cx->f, cx->cur, 0);
  int ovf = pin_push(cx, clear);
  IrVal v = compile_i32(cx, node, ovf);
  if (cx->failed) { pin_release(cx, ovf, 1); return 0; }
  int pv = pin_push(cx, irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, v));  /* the invariant */
  emit_sticky_branch(cx, ovf, start, clear);
  IrVal out = pin_get(cx, pv);
  pin_release(cx, ovf, 2);
  return out;
}

/* Emit a direct call through a proc's raw entry, when this call site can prove every raw
 * param — "mostly proved" is not a thing a calling convention can be, so one unproved
 * argument sends the whole call to the boxed entry.
 *
 * Returns 0 when the call is not eligible (the caller falls back to the boxed entry),
 * 1 when it emitted a single *tagged* result into out[0] (raw params, boxed return), and
 * 2 when it emitted the raw `(value, error)` pair into out[0]/out[1] (#94 slice 2b). Kind 2
 * is what lets a typed consumer skip the box entirely: the value word goes straight into the
 * arithmetic and the error word into whatever channel that consumer already has for an
 * overflow. */
static IrVal compile_float_tree_raw(Cx *cx, AstNode *node, int is_f64); /* fwd */
static int emit_raw_call(Cx *cx, AstNode *node, Proc *p, IrVal out[2]) {
  if (!p->rawfunc || p->is_generator || p->variadic) return 0;
  uint32_t argc = node->data.command.arg_count;
  if ((int)argc != p->arity) return 0;
  /* compile_expr checks this before it gets here, but compile_i32 / compile_raw_i64 call in
   * directly — and a proc can have a by-value `[Buf N T]` param (which stays tagged) beside a
   * raw return, so the size check cannot be assumed to have run. */
  if (!check_buf_arg_sizes(cx, p, node)) return 0;
  for (int i = 0; i < (int)argc; i++) {
    if (p->prep[i] == REP_TAGGED) continue;
    if (node->data.command.args[i]->inferred_type != type_for_rep(p->prep[i])) return 0;
  }
  /* Each raw argument is compiled straight to a word, so nothing is boxed here and nothing
   * is unboxed on the other side. The tagged ones go through the usual path. */
  IrVal args[1 + CG_MAX_PARAMS];
  for (int i = 0; i < (int)argc; i++) {
    int pm = pin_mark(cx);
    for (int j = 0; j < i; j++) (void)pin_push(cx, args[1 + j]);
    IrVal v;
    if (p->prep[i] == REP_I32) {
      v = compile_i32_tree_raw(cx, node->data.command.args[i]);  /* sign-extended to 64 bits */
    } else if (p->prep[i] == REP_I64) {
      v = compile_i64_tree(cx, node->data.command.args[i]);
    } else if (p->prep[i] == REP_U32 || p->prep[i] == REP_U64) {
      v = compile_uint_tree_raw(cx, node->data.command.args[i],  /* zero-extended at 32 bits */
                                p->prep[i] == REP_U32 ? 32 : 64);
    } else if (p->prep[i] == REP_F32 || p->prep[i] == REP_F64) {
      v = compile_float_tree_raw(cx, node->data.command.args[i], p->prep[i] == REP_F64);
    } else {
      v = compile_expr(cx, node->data.command.args[i]);
    }
    if (cx->failed) return 0;
    for (int j = 0; j < i; j++) args[1 + j] = pin_get(cx, pm + j);
    pin_release(cx, pm, i);
    args[1 + i] = v;
  }
  args[0] = cx->sp;
  emit_trace_line(cx, node->start.line);
  if (p->rawret == REP_TAGGED) {
    out[0] = irb_call(cx->f, cx->cur, p->rawfunc, args, (int)argc + 1);
    out[1] = 0;
    return 1;
  }
  irb_call_multi(cx->f, cx->cur, p->rawfunc, args, (int)argc + 1, out);
  return 2;
}

/* The proc a direct call names, or NULL. Mirrors compile_expr's head resolution. */
static Proc *tail_call_proc(Cx *cx, AstNode *node) {
  if (node->type != AST_COMMAND) return NULL;
  AstNode *head = node->data.command.head;
  if (!head || head->type != AST_LIT_STRING) return NULL;
  return proc_lookup(cx, head->data.lit_string.value, head->data.lit_string.length);
}

/* ---- typed comparisons (#94) ----
 *
 * The #98 monomorphic guard already lowers a comparison to a native op — but it pays a
 * runtime tag test and a diamond (two blocks joining on the frame) to find out it may. Where
 * the typer *proved* both operands, neither is needed: the comparison is straight-line code
 * with no branch and no block move, which also means it composes inside another expression
 * without the caller having to grant move permission.
 *
 * This is the sieve half of #94's measurement. `fib` gained 3.2x from typing because its hot
 * ops are `+` and `-`; `sieve` gained only 1.6x because its inner loop is `<=`, `%` and `==`.
 *
 * Returns 0 (not a comparison to lower) or the operand width in bits, setting `*uns` when the
 * proved type is one of the unsigned widths — the ordering comparisons are the place where
 * signedness actually changes the answer, so it has to reach the opcode (#119). Mixed widths
 * are a type error (#115), so an unequal pair is left to the dynamic path rather than silently
 * widened. */
static int typed_cmp_width(AstNode *node, int *uns) {
  *uns = 0;
  if (node->type != AST_COMMAND || node->data.command.arg_count != 2) return 0;
  uint16_t hid = node->data.command.head_id;
  if (hid != HEAD_LT && hid != HEAD_LE && hid != HEAD_GT && hid != HEAD_GE &&
      hid != HEAD_EQ_EQ && hid != HEAD_BANG_EQ) return 0;
  uint8_t a = node->data.command.args[0]->inferred_type;
  uint8_t b = node->data.command.args[1]->inferred_type;
  if (a != b) return 0;
  *uns = (a == TYPE_U32 || a == TYPE_U64);
  return (a == TYPE_I32 || a == TYPE_U32) ? 32 : (a == TYPE_I64 || a == TYPE_U64) ? 64 : 0;
}

/* `==` and `!=` are bitwise, so they are the same op either way; only the four orderings
 * split. */
static IrCmpOp typed_cmp_op(uint16_t hid, int uns) {
  switch (hid) {
    case HEAD_LT: return uns ? IRB_LT_U : IRB_LT_S;
    case HEAD_LE: return uns ? IRB_LE_U : IRB_LE_S;
    case HEAD_GT: return uns ? IRB_GT_U : IRB_GT_S;
    case HEAD_GE: return uns ? IRB_GE_U : IRB_GE_S;
    case HEAD_EQ_EQ: return IRB_EQ;
    default: return IRB_NE;                      /* HEAD_BANG_EQ */
  }
}

/* The operands may still fail — an overflowing `[< [* $a $b] $c]` must not compare a wrapped
 * value — so the tree's sticky bit rides along and folds into the bool's error flag at the
 * root, exactly as `box_i32_checked` does for an arithmetic tree. A bool has a spare bit for
 * it; the flag is orthogonal to the tag. */
static IrVal compile_typed_cmp(Cx *cx, AstNode *node, int bits, int uns) {
  AstNode **args = node->data.command.args;
  IrCmpOp cop = typed_cmp_op(node->data.command.head_id, uns);
  int wide = (bits == 64);
  int ovf = pin_push(cx, irb_const_i64(cx->f, cx->cur, 0));

  IrVal a = uns ? compile_uint(cx, args[0], bits, ovf)
          : wide ? compile_raw_i64(cx, args[0], ovf) : compile_i32(cx, args[0], ovf);
  if (cx->failed) { pin_release(cx, ovf, 1); return 0; }
  int pa = (uns ? uint_operand_stays_put(args[1], bits) : i32_operand_stays_put(args[1])) ? -1
         : (wide ? pin_push(cx, a) : pin_i32_push(cx, a));
  IrVal b = uns ? compile_uint(cx, args[1], bits, ovf)
          : wide ? compile_raw_i64(cx, args[1], ovf) : compile_i32(cx, args[1], ovf);
  if (pa >= 0) { a = wide ? pin_get(cx, pa) : pin_i32_get(cx, pa); pin_drop(cx, pa); }
  if (cx->failed) { pin_release(cx, ovf, 1); return 0; }

  IrVal c = irb_intcmp(cx->f, cx->cur, wide ? IRB_I64 : IRB_I32, cop, a, b);
  IrVal cz = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, c);
  IrVal bt = irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE);   /* bool tag; payload 0/1 */
  IrVal res = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, cz, bt);
  IrVal sh = irb_const_i64(cx->f, cx->cur, 61);              /* JACL_FLAG_ERROR */
  IrVal bit = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SHL, pin_get(cx, ovf), sh);
  res = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, res, bit);
  pin_release(cx, ovf, 1);
  return res;
}

/* ---- native unboxed f32 / f64 arithmetic & comparisons (#94) ---- */
static int float_arith(AstNode *node, int *is_f64) {
  if (node->type != AST_COMMAND) return 0;
  uint8_t t = node->inferred_type;
  if (t != TYPE_F32 && t != TYPE_F64) return 0;
  uint16_t hid = node->data.command.head_id;
  if (hid == HEAD_MINUS && node->data.command.arg_count == 1) {
    *is_f64 = (t == TYPE_F64);
    return 1;
  }
  if (hid != HEAD_PLUS && hid != HEAD_MINUS && hid != HEAD_STAR && hid != HEAD_SLASH) return 0;
  if (node->data.command.arg_count < 2) return 0;
  *is_f64 = (t == TYPE_F64);
  return 1;
}

static int float_cmp_width(AstNode *node) {
  if (node->type != AST_COMMAND || node->data.command.arg_count != 2) return 0;
  uint16_t hid = node->data.command.head_id;
  if (hid != HEAD_LT && hid != HEAD_LE && hid != HEAD_GT && hid != HEAD_GE &&
      hid != HEAD_EQ_EQ && hid != HEAD_BANG_EQ) return 0;
  uint8_t a = node->data.command.args[0]->inferred_type;
  uint8_t b = node->data.command.args[1]->inferred_type;
  if (a != b) return 0;
  return a == TYPE_F32 ? 32 : a == TYPE_F64 ? 64 : 0;
}

static IrVal float_to_slot_bits(Cx *cx, IrVal fv, int is_f64) {
  if (is_f64) return irb_cast(cx->f, cx->cur, IRB_REINTERP_F64_I64, fv);
  IrVal i32b = irb_cast(cx->f, cx->cur, IRB_REINTERP_F32_I32, fv);
  return irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, i32b);
}

static IrVal slot_bits_to_float(Cx *cx, IrVal bits, int is_f64) {
  if (is_f64) return irb_cast(cx->f, cx->cur, IRB_REINTERP_I64_F64, bits);
  return irb_cast(cx->f, cx->cur, IRB_REINTERP_I32_F32, unbox_i32(cx, bits));
}

static IrVal compile_float_val(Cx *cx, AstNode *node, int is_f64) {
  IrType fty = is_f64 ? IRB_F64 : IRB_F32;
  if (node->type == AST_LIT_FLOAT) {
    if (is_f64) {
      union { double d; uint64_t u; } u;
      u.d = node->data.lit_float.value;
      return irb_const_f64(cx->f, cx->cur, u.u);
    } else {
      union { float f; uint32_t u; } u;
      u.f = (float)node->data.lit_float.value;
      return irb_const_f32(cx->f, cx->cur, u.u);
    }
  }
  if (node->type == AST_LIT_INT && !node->data.lit_int.big) {
    if (is_f64) {
      union { double d; uint64_t u; } u;
      u.d = (double)node->data.lit_int.value;
      return irb_const_f64(cx->f, cx->cur, u.u);
    } else {
      union { float f; uint32_t u; } u;
      u.f = (float)node->data.lit_int.value;
      return irb_const_f32(cx->f, cx->cur, u.u);
    }
  }
  if (node->type == AST_VAR_REF) {
    Binding *bd = env_lookup_marked(cx, node->data.var_ref.name,
                                    node->data.var_ref.length, node->scope_mark);
    if (bd && !bd->is_cell && bd->rep == (is_f64 ? REP_F64 : REP_F32))
      return is_f64 ? env_raw_f64(cx, bd) : env_raw_f32(cx, bd);
  }
  {
    AstNode *root = NULL; int lsidx = -1, lfi = -1; uint32_t toff = 0;
    if (peel_flat_field_chain(cx, node, &root, &lsidx, &lfi, &toff)) {
      uint16_t tc = cx->sdefs[lsidx].flay[lfi].type_code;
      if ((is_f64 && tc == 9) || (!is_f64 && tc == 8)) {
        IrVal sv = compile_expr(cx, root);
        return cx->failed ? 0 : emit_fstruct_load_raw(cx, sv, toff, tc, is_f64 ? REP_F64 : REP_F32);
      }
    }
  }
  int sub_f64 = 0;
  if (float_arith(node, &sub_f64) && sub_f64 == is_f64) {
    uint16_t hid = node->data.command.head_id;
    uint32_t argc = node->data.command.arg_count;
    AstNode **args = node->data.command.args;
    if (hid == HEAD_MINUS && argc == 1) {
      IrVal x = compile_float_val(cx, args[0], is_f64);
      return cx->failed ? 0 : irb_floatun(cx->f, cx->cur, fty, IRB_FNEG, x);
    }
    IrFloatBinOp fop = hid == HEAD_PLUS ? IRB_FADD : hid == HEAD_MINUS ? IRB_FSUB
                     : hid == HEAD_STAR ? IRB_FMUL : IRB_FDIV;
    IrVal acc = compile_float_val(cx, args[0], is_f64);
    if (cx->failed) return 0;
    for (uint32_t i = 1; i < argc; i++) {
      int pin = pin_push(cx, float_to_slot_bits(cx, acc, is_f64));
      IrVal rhs = compile_float_val(cx, args[i], is_f64);
      if (cx->failed) { pin_drop(cx, pin); return 0; }
      acc = slot_bits_to_float(cx, pin_get(cx, pin), is_f64);
      pin_drop(cx, pin);
      acc = irb_floatbin(cx->f, cx->cur, fty, fop, acc, rhs);
    }
    return acc;
  }
  /* Native typed numeric -> float conversion (`[to f64 $i]`, `[to f32 $d]`, etc.) (#94). */
  if (node->type == AST_COMMAND && node->data.command.head_id == HEAD_TO &&
      node->data.command.arg_count == 2) {
    AstNode *src = node->data.command.args[1];
    uint8_t st = src->inferred_type;
    if (st == TYPE_I32) {
      IrVal iv = compile_i32_tree_raw(cx, src);
      return cx->failed ? 0 : irb_itof(cx->f, cx->cur, is_f64 ? IRB_ITOF_I32_F64S : IRB_ITOF_I32_F32S, unbox_i32(cx, iv));
    }
    if (st == TYPE_I64) {
      IrVal iv = compile_i64_tree(cx, src);
      return cx->failed ? 0 : irb_itof(cx->f, cx->cur, is_f64 ? IRB_ITOF_I64_F64S : IRB_ITOF_I64_F32S, iv);
    }
    if (st == TYPE_U32) {
      IrVal iv = compile_uint_tree_raw(cx, src, 32);
      return cx->failed ? 0 : irb_itof(cx->f, cx->cur, is_f64 ? IRB_ITOF_I32_F64U : IRB_ITOF_I32_F32U, unbox_i32(cx, iv));
    }
    if (st == TYPE_U64) {
      IrVal iv = compile_uint_tree_raw(cx, src, 64);
      return cx->failed ? 0 : irb_itof(cx->f, cx->cur, is_f64 ? IRB_ITOF_I64_F64U : IRB_ITOF_I64_F32U, iv);
    }
    if (st == TYPE_F32) {
      IrVal fv = compile_float_val(cx, src, 0);
      if (cx->failed) return 0;
      return is_f64 ? irb_cast(cx->f, cx->cur, IRB_PROMOTE, fv) : fv;
    }
    if (st == TYPE_F64) {
      IrVal fv = compile_float_val(cx, src, 1);
      if (cx->failed) return 0;
      return is_f64 ? fv : irb_cast(cx->f, cx->cur, IRB_DEMOTE, fv);
    }
  }
  /* Direct call to a proc with a raw f32/f64 return: stay unboxed! */
  Proc *rp = tail_call_proc(cx, node);
  if (rp && rp->rawret == (is_f64 ? REP_F64 : REP_F32)) {
    IrVal pair[2];
    if (emit_raw_call(cx, node, rp, pair) == 2) {
      int p0 = pin_push(cx, pair[0]);
      emit_stmt_error_check(cx, pair[1]);
      IrVal bits = pin_get(cx, p0);
      pin_drop(cx, p0);
      return slot_bits_to_float(cx, bits, is_f64);
    }
  }
  IrVal boxed = compile_expr(cx, node);
  if (cx->failed) return 0;
  IrVal raw = tagged_to_raw(cx, boxed, is_f64 ? REP_F64 : REP_F32);
  return slot_bits_to_float(cx, raw, is_f64);
}

static IrVal compile_float_tree_raw(Cx *cx, AstNode *node, int is_f64) {
  IrVal fv = compile_float_val(cx, node, is_f64);
  if (cx->failed) return 0;
  return float_to_slot_bits(cx, fv, is_f64);
}

static IrVal compile_float_tree(Cx *cx, AstNode *node, int is_f64) {
  IrVal bits = compile_float_tree_raw(cx, node, is_f64);
  if (cx->failed) return 0;
  return raw_to_tagged(cx, bits, is_f64 ? REP_F64 : REP_F32);
}

static IrVal compile_float_cmp(Cx *cx, AstNode *node, int is_f64) {
  AstNode **args = node->data.command.args;
  uint16_t hid = node->data.command.head_id;
  IrFloatCmpOp fop = hid == HEAD_LT ? IRB_FLT : hid == HEAD_LE ? IRB_FLE
                   : hid == HEAD_GT ? IRB_FGT : hid == HEAD_GE ? IRB_FGE
                   : hid == HEAD_EQ_EQ ? IRB_FEQ : IRB_FNE;
  IrVal a = compile_float_val(cx, args[0], is_f64);
  if (cx->failed) return 0;
  int pa = pin_push(cx, float_to_slot_bits(cx, a, is_f64));
  IrVal b = compile_float_val(cx, args[1], is_f64);
  if (cx->failed) { pin_drop(cx, pa); return 0; }
  a = slot_bits_to_float(cx, pin_get(cx, pa), is_f64);
  pin_drop(cx, pa);
  IrVal c = irb_floatcmp(cx->f, cx->cur, is_f64 ? IRB_F64 : IRB_F32, fop, a, b);
  IrVal cz = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, c);
  IrVal bt = irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE);
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, cz, bt);
}

/* Compile a whole typed i32 tree to a boxed JaclVal, error-flagged if any op overflowed. */
static IrVal compile_i32_tree(Cx *cx, AstNode *node) {
  int ovf = pin_push(cx, irb_const_i64(cx->f, cx->cur, 0));
  IrVal v = compile_i32(cx, node, ovf);
  IrVal res = cx->failed ? 0 : box_i32_checked(cx, v, ovf);
  pin_release(cx, ovf, 1);
  return res;
}

/* ---- strings & collections (P2.8) ---- */

/* Build a heap string from a literal: its bytes go in a data segment, and
 * jacl_str_new(ptr, len) copies them. `ptr` is a relocated data address; `len` is i32.
 *
 * In-guest staging (`cx->data_free`, §3b): a `data` segment is forbidden — the §22 `Jit`
 * capability rejects any submitted blob that carries one. So build the string incrementally
 * from **immediate byte constants**: `synrt_str_empty()` then one `synrt_str_push_byte(s, b)`
 * per byte (the glue helpers do the pointer-based construction internally, in the compiler, so
 * the macro object itself has no data). Macro symbol/keyword literals are short, so the O(n)
 * appends are cheap. */
static IrVal compile_string_literal(Cx *cx, const char *s, uint32_t len) {
  if (cx->data_free) {
    IrType i64_1[] = {IRB_I64};
    IrType i64_3[] = {IRB_I64, IRB_I64, IRB_I64};
    IrType r1[] = {IRB_I64};
    IrVal h = irb_const_i32(cx->f, cx->cur, 0);
    IrVal e[] = {cx->sp};
    IrVal str = irb_call_import(cx->f, cx->cur, "synrt_str_empty", i64_1, 1, r1, 1, h, e, 1);
    for (uint32_t i = 0; i < len; i++) {
      IrVal b = irb_const_i64(cx->f, cx->cur, (int64_t)(unsigned char)s[i]);
      IrVal a[] = {cx->sp, str, b};
      IrVal h2 = irb_const_i32(cx->f, cx->cur, 0);
      str = irb_call_import(cx->f, cx->cur, "synrt_str_push_byte", i64_3, 3, r1, 1, h2, a, 3);
    }
    return str;
  }
  uint64_t off = irb_add_data(cx->m, s, len);
  IrVal addr = irb_data_addr(cx->f, cx->cur, off);
  IrVal lv = irb_const_i32(cx->f, cx->cur, (int32_t)len);
  IrType sig[] = {IRB_I64, IRB_I64, IRB_I32};
  IrType r1[] = {IRB_I64};
  IrVal h = irb_const_i32(cx->f, cx->cur, 0);
  IrVal args[] = {cx->sp, addr, lv};
  return irb_call_import(cx->f, cx->cur, "jacl_str_new", sig, 3, r1, 1, h, args, 3);
}

/* ---- struct field defaults ----
 * A struct field left unset by the constructor takes its TYPE's zero: numeric -> 0,
 * bool -> false, str -> "", a struct type -> a recursively zero-initialized struct,
 * everything else -> nil. Mirrors the old VM's `[Type]` (all-defaults) semantics. */
static IrVal emit_struct_zero(Cx *cx, SDef *sd, int depth);
static IrVal emit_field_default(Cx *cx, const char *tn, uint32_t tl, int depth) {
  if (!tn || tl == 0) return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  /* A struct field of type `[Buf N T]` is stored by the parser as "Buf{N,T}"; zero-init
   * it as a fresh N-element buffer (recursively defaulting each element). */
  if (((tl > 4 && memcmp(tn, "Buf{", 4) == 0) ||
       (tl > 6 && memcmp(tn, "array{", 6) == 0)) && depth < 8) {
    int32_t n = 0; uint32_t i = (tn[0] == 'B') ? 4u : 6u;
    while (i < tl && tn[i] >= '0' && tn[i] <= '9') { n = n * 10 + (tn[i] - '0'); i++; }
    if (i < tl && tn[i] == ',') i++;
    const char *et = tn + i; uint32_t etl = 0;
    while (i + etl < tl && tn[i + etl] != '}') etl++;
    IrVal ea[] = {cx->sp};
    IrVal av = emit_rt_call(cx, "jacl_arr_new", ea, 1);
    for (int32_t k = 0; k < n; k++) {
      IrVal e = emit_field_default(cx, et, etl, depth + 1);
      IrVal pa[] = {cx->sp, av, e};
      (void)emit_rt_call(cx, "jacl_arr_push", pa, 3);
    }
    return av;
  }
  if (cg_is_type_kw(tn, tl)) {
    if (tl == 4 && memcmp(tn, "bool", 4) == 0) return irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE);
    if (tl == 3 && memcmp(tn, "str", 3) == 0) return compile_string_literal(cx, "", 0);
    if ((tl == 3 && (memcmp(tn, "vec", 3) == 0 || memcmp(tn, "map", 3) == 0 ||
                     memcmp(tn, "dyn", 3) == 0)) ||
        (tl == 6 && memcmp(tn, "stream", 6) == 0))
      return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    return irb_const_i64(cx->f, cx->cur, jaclval_i32(0));   /* numeric scalar zero */
  }
  SDef *inner = sdef_lookup(cx, tn, tl);
  if (inner && depth < 8) return emit_struct_zero(cx, inner, depth + 1);
  return irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
}
static IrVal emit_struct_zero(Cx *cx, SDef *sd, int depth) {
  int sidx = sdef_index(cx, sd->name, sd->len);
  if (sidx >= 0 && sdef_ensure_flat(cx, sidx)) {
    IrVal dptr = sdef_emit_desc(cx, sidx);
    IrVal na[] = {cx->sp, dptr};
    return emit_rt_call(cx, "jacl_fstruct_new", na, 2);
  }
  IrVal tn = compile_string_literal(cx, sd->name, sd->len);
  IrVal nf = irb_const_i64(cx->f, cx->cur, jaclval_i32(sd->nf));
  IrVal na[] = {cx->sp, tn, nf};
  IrVal sv = emit_rt_call(cx, "jacl_struct_new", na, 3);
  for (int k = 0; k < sd->nf; k++) {
    IrVal fname = compile_string_literal(cx, sd->fn[k], sd->fl[k]);
    IrVal idx = irb_const_i64(cx->f, cx->cur, jaclval_i32(k));
    IrVal dv = emit_field_default(cx, sd->ft[k], sd->ftl[k], depth);
    IrVal ia[] = {cx->sp, sv, idx, fname, dv};
    sv = emit_rt_call(cx, "jacl_struct_init_field", ia, 5);
  }
  return sv;
}

/* One segment of an interpolated string: a literal → a string; an expression →
 * jacl_to_string of its value. */
static IrVal compile_str_segment(Cx *cx, AstNode *seg) {
  if (seg->type == AST_LIT_STRING)
    return compile_string_literal(cx, seg->data.lit_string.value, seg->data.lit_string.length);
  IrVal v = compile_expr(cx, seg);
  IrVal a[] = {cx->sp, v};
  return emit_rt_call(cx, "jacl_to_string", a, 2);
}

/* Reduce a JaclVal condition to an i32 truth (1/0): truthy unless nil or false. */
static IrVal emit_truthy(Cx *cx, IrVal cond) {
  IrVal cfalse = irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE);
  IrVal cnil = irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
  IrVal ne_false = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, cond, cfalse);
  IrVal ne_nil = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, cond, cnil);
  return irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, ne_false, ne_nil);
}

/* The error flag as an i32 0/1: `(v & JACL_FLAG_ERROR) != 0`, emitted inline. The runtime's
 * `jacl_is_error_v` is exactly this one test, so calling it — once per statement, on the
 * hottest path there is — cost a call for two instructions (#98). */
static IrVal emit_is_error_bit(Cx *cx, IrVal v) {
  IrVal bit = irb_const_i64(cx->f, cx->cur, JACLVAL_FLAG_ERROR);
  IrVal masked = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, v, bit);
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  return irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, masked, zero);
}
/* Any of error / taint / secret. Used only where a dyn value crosses into a *static*
 * representation: a raw word has no bits for any of the three, so all three have to leave by
 * the same branch, and the rule that a flagged value cannot become a static one (jacl #95,
 * INVARIANTS.md V3) is what makes dropping them sound rather than a silent hole. Costs
 * exactly what the error-only test cost — a wider mask constant, the same two instructions. */
static IrVal emit_has_any_flag(Cx *cx, IrVal v) {
  IrVal bits = irb_const_i64(cx->f, cx->cur, JACLVAL_FLAGS_ALL);
  IrVal masked = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, v, bits);
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  return irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, masked, zero);
}

/* `sel ? when_nz : when_z`, branchless, on i64s. Used to recombine a raw entry's
 * `(value, error)` pair back into one tagged word (#94 slice 2b): the error case is rare, so
 * a real branch would split the block on every call for nothing. Five instructions, no
 * control flow, and both operands are already computed. */
static IrVal emit_select_nonzero(Cx *cx, IrVal sel, IrVal when_nz, IrVal when_z) {
  IrVal zero = irb_const_i64(cx->f, cx->cur, 0);
  IrVal nz = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U,
                         irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, sel, zero));
  IrVal mask = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SUB, zero, nz);   /* 0 or ~0 */
  IrVal keep = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, mask,
                          irb_const_i64(cx->f, cx->cur, -1));            /* ~mask */
  return irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR,
                    irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, when_nz, mask),
                    irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, when_z, keep));
}

/* Box a raw entry's value word back into a tagged JaclVal, per the return's BindRep. */
static IrVal emit_box_raw(Cx *cx, uint8_t rep, IrVal raw) {
  if (rep == REP_I32) return box_i32(cx, unbox_i32(cx, raw));
  if (rep == REP_F32) return box_f32_bits(cx, raw);
  IrVal ba[] = {cx->sp, raw};
  return emit_rt_call(cx, rep_box_fn(rep), ba, 2);
}
/* The other direction: a tagged value into the raw word a `rep` slot holds. The narrow-then-
 * extend on the 32-bit widths is the slot invariant (sign-extended for i32, zero-extended for
 * u32), not a range check. `sp` is a parameter because the boxed adapter entry runs with its
 * own stack pointer in slot 0 rather than `cx->sp`. */
static IrVal emit_unbox_to_rep(Cx *cx, uint8_t rep, IrVal sp, IrVal v) {
  if (rep == REP_I32) return irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, unbox_i32(cx, v));
  IrVal ua[] = {sp, v};
  if (rep == REP_F32) return emit_rt_call(cx, "jacl_f32_unbox", ua, 2);
  if (rep == REP_F64) return emit_rt_call(cx, "jacl_f64_unbox", ua, 2);
  IrVal w = emit_rt_call(cx, rep_unsigned(rep) ? "jacl_u64_unbox" : "jacl_i64_unbox", ua, 2);
  if (rep == REP_U32) w = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, unbox_i32(cx, w));
  return w;
}

static int frame_guard(Cx *cx) {
  if (frame_width(cx) > IRB_MAX_FRAME) { cx_fail(cx, "too many live locals for control flow"); return 0; }
  return 1;
}

/* ---- inline monomorphic i32 guard (#98) ----
 *
 * A dynamic binop on two plain i32s is a handful of machine instructions, but codegen would
 * emit an unconditional call into the runtime's numeric tower for it. Emit the common case
 * inline instead, with the call as the out-of-line slow path:
 *
 *     tag(a) == I32 && tag(b) == I32  ->  native i32 op, re-tagged
 *     otherwise                       ->  call jacl_<op>
 *
 * The test is on the whole top byte, so a flagged operand (tainted / secret / error) takes the
 * slow path and the runtime keeps owning flag propagation and the error short-circuit. An
 * arithmetic result that left i32 range also falls through to the runtime, which is what
 * promotes it to a heap wide-int; so does a zero or -1 divisor (the domain error and the
 * INT32_MIN special case). This is a static test on the operands at the point of use — not
 * speculation: no profiling, no deopt, no tier-up.
 *
 * Emitting it moves the emission point (a diamond joining on the frame + the result), so it is
 * only reached where the caller allowed that: `cx->move_ok_here`. */
typedef enum { GOP_NONE, GOP_ARITH, GOP_DIVREM, GOP_CMP, GOP_WRAP } GuardKind;

static GuardKind guard_kind_for(const char *fn, IrBinOp *bop, IrCmpOp *cop) {
  if (!strcmp(fn, "jacl_add")) { *bop = IRB_ADD;   return GOP_ARITH;  }
  if (!strcmp(fn, "jacl_sub")) { *bop = IRB_SUB;   return GOP_ARITH;  }
  if (!strcmp(fn, "jacl_mul")) { *bop = IRB_MUL;   return GOP_ARITH;  }
  if (!strcmp(fn, "jacl_div")) { *bop = IRB_DIV_S; return GOP_DIVREM; }
  if (!strcmp(fn, "jacl_mod")) { *bop = IRB_REM_S; return GOP_DIVREM; }
  /* `+% -% *%` are defined to wrap, so the fast path is the bare i32 op — no range check. */
  if (!strcmp(fn, "jacl_wrap_add")) { *bop = IRB_ADD; return GOP_WRAP; }
  if (!strcmp(fn, "jacl_wrap_sub")) { *bop = IRB_SUB; return GOP_WRAP; }
  if (!strcmp(fn, "jacl_wrap_mul")) { *bop = IRB_MUL; return GOP_WRAP; }
  if (!strcmp(fn, "jacl_lt"))  { *cop = IRB_LT_S;  return GOP_CMP;    }
  if (!strcmp(fn, "jacl_le"))  { *cop = IRB_LE_S;  return GOP_CMP;    }
  if (!strcmp(fn, "jacl_gt"))  { *cop = IRB_GT_S;  return GOP_CMP;    }
  if (!strcmp(fn, "jacl_ge"))  { *cop = IRB_GE_S;  return GOP_CMP;    }
  if (!strcmp(fn, "jacl_eq"))  { *cop = IRB_EQ;    return GOP_CMP;    }
  if (!strcmp(fn, "jacl_ne"))  { *cop = IRB_NE;    return GOP_CMP;    }
  return GOP_NONE;
}

/* `lhs`/`rhs` are boxed JaclVals live in the current block. Returns the result, live in the
 * block that is current on return. Falls back to the plain call when the op has no native
 * lowering, when the caller did not allow a block move, or when the frame is already at the
 * width limit. */
static IrVal emit_binop_guarded(Cx *cx, int move_ok, const char *fn, IrVal lhs, IrVal rhs) {
  IrBinOp bop = IRB_ADD; IrCmpOp cop = IRB_EQ;
  GuardKind k = guard_kind_for(fn, &bop, &cop);
  if (cx->failed || !move_ok || k == GOP_NONE || frame_width(cx) > IRB_MAX_FRAME - 1)
    return emit_binop_call(cx, fn, lhs, rhs);

  int w = frame_width(cx);
  IrBlock fast = new_i64_block(cx, w + 2);   /* frame + lhs + rhs */
  IrBlock slow = new_i64_block(cx, w + 2);   /* frame + lhs + rhs */
  IrBlock join = new_i64_block(cx, w + 1);   /* frame + the result */

  /* both operands are exactly tag I32 with no flag bits set */
  IrVal tag = irb_const_i64(cx->f, cx->cur, (int64_t)JACL_TAG_I32_SHIFTED);
  IrVal xa = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, lhs, tag);
  IrVal xb = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_XOR, rhs, tag);
  IrVal both = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, xa, xb);
  IrVal hi = irb_const_i64(cx->f, cx->cur, (int64_t)JACL_TAG_MASK_SHIFTED);
  IrVal hib = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_AND, both, hi);
  IrVal zero64 = irb_const_i64(cx->f, cx->cur, 0);
  IrVal ok = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, hib, zero64);
  if (k == GOP_DIVREM) {
    /* a 0 or -1 divisor stays with the runtime (domain error / INT32_MIN overflow), and the
     * native divide must not be reached for it — so fold the test in here, before the branch.
     * With the tag pinned to plain I32 the divisor's whole word is the comparison. */
    IrVal d0 = irb_const_i64(cx->f, cx->cur, jaclval_i32(0));
    IrVal dm1 = irb_const_i64(cx->f, cx->cur, jaclval_i32(-1));
    IrVal n0 = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, rhs, d0);
    IrVal nm1 = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_NE, rhs, dm1);
    ok = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, ok, n0);
    ok = irb_intbin(cx->f, cx->cur, IRB_I32, IRB_AND, ok, nm1);
  }
  IrVal edge[IRB_MAX_FRAME + 2];
  fill_frame(cx, edge);
  edge[w] = lhs; edge[w + 1] = rhs;
  irb_br_if(cx->f, cx->cur, ok, fast, edge, w + 2, slow, edge, w + 2);

  /* fast: both operands are plain i32 */
  enter_frame_block(cx, fast);
  IrVal fa = (IrVal)w, fb = (IrVal)(w + 1);
  IrVal ia = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, fa);
  IrVal ib = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, fb);
  IrVal fedge[IRB_MAX_FRAME + 2];
  if (k == GOP_CMP) {
    IrVal c = irb_intcmp(cx->f, cx->cur, IRB_I32, cop, ia, ib);
    IrVal cz = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32U, c);
    IrVal bt = irb_const_i64(cx->f, cx->cur, JACLVAL_FALSE);   /* bool tag; payload 0/1 */
    IrVal res = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_OR, cz, bt);
    fill_frame(cx, fedge); fedge[w] = res;
    irb_br(cx->f, cx->cur, join, fedge, w + 1);
  } else if (k == GOP_DIVREM || k == GOP_WRAP) {
    /* The whole answer is the bare i32 op: a divisor of 0 or -1 was excluded by the guard
     * above, and a wrapping op has nothing to exclude. */
    IrVal q = irb_intbin(cx->f, cx->cur, IRB_I32, bop, ia, ib);
    IrVal res = box_i32(cx, q);
    fill_frame(cx, fedge); fedge[w] = res;
    irb_br(cx->f, cx->cur, join, fedge, w + 1);
  } else {
    /* 64-bit op on the sign-extended operands, then back to the runtime if the result left
     * i32 range — `jacl_add` & co. promote an overflowing i32 op to a heap wide int. */
    IrVal ea = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, ia);
    IrVal eb = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, ib);
    IrVal r = irb_intbin(cx->f, cx->cur, IRB_I64, bop, ea, eb);
    IrVal narrow = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, r);
    IrVal wide = irb_convert(cx->f, cx->cur, IRB_EXTEND_I32S, narrow);
    IrVal fits = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, wide, r);
    IrVal res = box_i32(cx, narrow);
    fill_frame(cx, fedge); fedge[w] = res;
    IrVal sedge[IRB_MAX_FRAME + 2];
    fill_frame(cx, sedge); sedge[w] = fa; sedge[w + 1] = fb;
    irb_br_if(cx->f, cx->cur, fits, join, fedge, w + 1, slow, sedge, w + 2);
  }

  /* slow: the runtime call, on the operands threaded in */
  enter_frame_block(cx, slow);
  IrVal sv = emit_binop_call(cx, fn, (IrVal)w, (IrVal)(w + 1));
  IrVal sedge2[IRB_MAX_FRAME + 2];
  fill_frame(cx, sedge2); sedge2[w] = sv;
  irb_br(cx->f, cx->cur, join, sedge2, w + 1);

  enter_frame_block(cx, join);
  return (IrVal)w;                            /* the join's result param */
}

/* Call the closure `cv` with the `argc` values in `av`, all valid in the current block, as the
 * shape it was made with says (jacl_closure_new_shape): one taking exactly argc parameters is
 * called with them; one whose last parameter collects the rest (#280) with them packed in a
 * vector, when argc covers its fixed ones; any other is not called, and the result is the
 * catchable error `proc 'NAME' expects …` (#281: the call trapped the guest). `name` names the
 * callee for that message (NULL: unnamed). Emission continues in a merge block; the result is
 * returned there. The paths are new blocks, so a value the caller needs afterwards must ride the
 * frame: a binding, or a pin. */
static IrVal emit_closure_invoke(Cx *cx, IrVal cv, const IrVal *av, uint32_t argc,
                                 const char *name, uint32_t nlen) {
  if (cx->failed || !frame_guard(cx)) return 0;
  IrVal fa[] = {cx->sp, cv, irb_const_i64(cx->f, cx->cur, (int64_t)argc)};
  IrVal fr = emit_rt_call(cx, "jacl_closure_fn_for", fa, 3);
  IrVal hi = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SHR_U, fr, irb_const_i64(cx->f, cx->cur, 32));
  IrVal direct = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, hi, irb_const_i64(cx->f, cx->cur, 0));
  int w = frame_width(cx);
  int x = w + 2 + (int)argc;                     /* frame, closure, function, arguments */
  IrBlock call_blk = new_i64_block(cx, x), other_blk = new_i64_block(cx, x);
  IrBlock pack_blk = new_i64_block(cx, x), err_blk = new_i64_block(cx, x);
  IrBlock merge = new_i64_block(cx, w + 1);
  IrVal edge[IRB_MAX_FRAME + 2 + CG_MAX_PARAMS + 2];
  fill_frame(cx, edge);
  edge[w] = cv; edge[w + 1] = fr;
  for (uint32_t i = 0; i < argc; i++) edge[w + 2 + i] = av[i];
  irb_br_if(cx->f, cx->cur, direct, call_blk, edge, x, other_blk, edge, x);

  IrType r1[] = {IRB_I64};
  IrVal out[IRB_MAX_FRAME + 2];
  enter_frame_block(cx, call_blk);              /* exactly argc parameters */
  {
    IrVal cargs[2 + CG_MAX_PARAMS]; IrType sig[2 + CG_MAX_PARAMS];
    cargs[0] = cx->sp; cargs[1] = (IrVal)w; sig[0] = sig[1] = IRB_I64;
    for (uint32_t i = 0; i < argc; i++) { cargs[2 + i] = (IrVal)(w + 2 + i); sig[2 + i] = IRB_I64; }
    IrVal fnw = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, (IrVal)(w + 1));
    IrVal r = irb_call_indirect(cx->f, cx->cur, sig, (int)argc + 2, r1, 1, fnw, cargs, (int)argc + 2);
    fill_frame(cx, out); out[w] = r;
    irb_br(cx->f, cx->cur, merge, out, w + 1);
  }
  enter_frame_block(cx, other_blk);             /* packed for a rest parameter, or neither */
  {
    IrVal h = irb_intbin(cx->f, cx->cur, IRB_I64, IRB_SHR_U, (IrVal)(w + 1), irb_const_i64(cx->f, cx->cur, 32));
    IrVal packed = irb_intcmp(cx->f, cx->cur, IRB_I64, IRB_EQ, h, irb_const_i64(cx->f, cx->cur, 1));
    fill_frame(cx, edge);
    for (int k = 0; k < 2 + (int)argc; k++) edge[w + k] = (IrVal)(w + k);
    irb_br_if(cx->f, cx->cur, packed, pack_blk, edge, x, err_blk, edge, x);
  }
  enter_frame_block(cx, pack_blk);
  {
    IrVal ea[] = {cx->sp};
    IrVal vec = emit_rt_call(cx, "jacl_vec_empty", ea, 1);
    for (uint32_t i = 0; i < argc; i++) {
      IrVal pa[] = {cx->sp, vec, (IrVal)(w + 2 + i)};
      vec = emit_rt_call(cx, "jacl_vec_push", pa, 3);
    }
    IrType sig[] = {IRB_I64, IRB_I64, IRB_I64};
    IrVal cargs[] = {cx->sp, (IrVal)w, vec};
    IrVal fnw = irb_convert(cx->f, cx->cur, IRB_WRAP_I64, (IrVal)(w + 1));
    IrVal r = irb_call_indirect(cx->f, cx->cur, sig, 3, r1, 1, fnw, cargs, 3);
    fill_frame(cx, out); out[w] = r;
    irb_br(cx->f, cx->cur, merge, out, w + 1);
  }
  enter_frame_block(cx, err_blk);
  {
    IrVal nm = name ? compile_string_literal(cx, name, nlen) : irb_const_i64(cx->f, cx->cur, JACLVAL_NIL);
    IrVal ea[] = {cx->sp, nm, (IrVal)w, irb_const_i64(cx->f, cx->cur, (int64_t)argc)};
    IrVal r = emit_rt_call(cx, "jacl_closure_arity_error", ea, 4);
    fill_frame(cx, out); out[w] = r;
    irb_br(cx->f, cx->cur, merge, out, w + 1);
  }
  enter_frame_block(cx, merge);
  return (IrVal)w;
}

/* The name a call's head gives its callee, for an arity error: `f` in `[$f …]` and `[f …]`. */
static void call_head_name(AstNode *head, const char **name, uint32_t *nlen) {
  *name = NULL; *nlen = 0;
  if (head && head->type == AST_VAR_REF) { *name = head->data.var_ref.name; *nlen = head->data.var_ref.length; }
  else if (head && head->type == AST_LIT_STRING) { *name = head->data.lit_string.value; *nlen = head->data.lit_string.length; }
}

/* Call `cval` as a closure with `argc` args (compiled inside the call arm), guarding against
 * a non-closure head: `[42 1]` would otherwise read a garbage function index and trap, so
 * branch on is-closure and yield a clean `cannot call` error. The result flows through a
 * merge block (block-local SSA); cval is threaded into the call arm as an extra param. */
static IrVal emit_guarded_closure_call(Cx *cx, IrVal cval, AstNode *head, AstNode **args, uint32_t argc) {
  IrVal isc = emit_rt_call(cx, "jacl_is_closure_v", (IrVal[]){cx->sp, cval}, 2);
  IrVal truth = emit_truthy(cx, isc);
  if (!frame_guard(cx)) return 0;
  int w = frame_width(cx);
  IrBlock call_blk = new_i64_block(cx, w + 1);   /* frame + cval */
  IrBlock err_blk = new_i64_block(cx, w);
  IrBlock merge = new_i64_block(cx, w + 1);      /* frame + result */
  IrVal frame[IRB_MAX_FRAME + 2];
  fill_frame(cx, frame);
  frame[w] = cval;
  irb_br_if(cx->f, cx->cur, truth, call_blk, frame, w + 1, err_blk, frame, w);

  enter_frame_block(cx, call_blk);
  {
    IrVal cv = (IrVal)w;                          /* threaded cval */
    /* `cv` (a param of this block) has to survive the arguments' compilation: an argument may
     * move the emission point, and it does not ride the frame on its own. The callee index is
     * read from it *after* the arguments — a pin rides the frame as an i64 block param, so the
     * i32 `call_indirect` index cannot be pinned (it failed verification, jacl #170). */
    int pm = pin_mark(cx);
    int p_cv = pin_push(cx, cv);
    uint32_t nca = argc < CG_MAX_PARAMS ? argc : CG_MAX_PARAMS;
    IrVal av[CG_MAX_PARAMS];
    if (nca && !compile_operands(cx, args, nca, av)) return 0;
    IrVal c = pin_get(cx, p_cv);
    pin_release(cx, pm, 1);
    const char *name; uint32_t nlen;
    call_head_name(head, &name, &nlen);
    IrVal r = emit_closure_invoke(cx, c, av, nca, name, nlen);
    if (cx->failed) return 0;
    fill_frame(cx, frame);
    frame[w] = r;
    irb_br(cx->f, cx->cur, merge, frame, w + 1);
  }
  enter_frame_block(cx, err_blk);
  {
    IrVal err = emit_rt_call(cx, "jacl_cannot_call", (IrVal[]){cx->sp}, 1);
    fill_frame(cx, frame);
    frame[w] = err;
    irb_br(cx->f, cx->cur, merge, frame, w + 1);
  }
  enter_frame_block(cx, merge);
  return (IrVal)w;                                 /* the merged result */
}

static int kw_is(AstNode *n, const char *kw, uint32_t kl) {
  return n->type == AST_LIT_STRING && n->data.lit_string.length == kl &&
         memcmp(n->data.lit_string.value, kw, kl) == 0;
}

/* The name a pattern's `..name` collects into, when it parsed as a spread of a bare word; else NULL. */
static AstNode *rest_spread_name(AstNode *n) {
  return n->type == AST_SPREAD && n->data.spread.expr->type == AST_LIT_STRING ? n->data.spread.expr : NULL;
}

