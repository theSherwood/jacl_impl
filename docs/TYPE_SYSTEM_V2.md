# JACL Type System v2 & Unir Schema Interop

**Status:** Approved design specification (covers `jacl_impl#337`, `jacl_impl#210`, implemented in `jacl_impl#340` / `jacl_impl#94`).

## 1. Design Goals

JACL has static types for one concrete reason: **working directly with raw LP64 C-ABI data, native arithmetic, and Unir wire schemas with zero hidden boxing or GC allocation.**

Type System v1 accumulated ~8.6k LOC of erased generic collections (`[Vec str]`, `[Map str str]`, nested erased shapes) and erased `[Proc ...]` closure types that carried boxed `JaclVal` words at runtime while pretending to be static types, plus implicit boxing across the `dyn` ↔ static border. Type System v2 replaces it with a strict, orthogonal **two-world model**:

1. **Dynamic (`dyn`) GC world (`JaclVal`)** — default for shell scripts, REPL lines, untyped bindings, and dynamic collections (`vec`, `map`, `string`, closures, boxes, atoms, streams).
2. **Static C-ABI flat world** — unboxed LP64 little-endian values matching C and Unir wire layout (Unir Invariant 6: C layout, LP64, little-endian, deterministic alignment, zeroed padding).
3. **Explicit border** — zero implicit boxing or unboxing. Crossing between the static flat world and `dyn` requires an explicit `[box]`, `[unbox]`, or `[to]` conversion.
4. **Zero erased types** — every static type has a real, distinct, unboxed machine/memory representation.

---

## 2. Type Grammar & Algebra

### 2.1 Dynamic World (`dyn`)

```
DynType := "dyn" | (omitted annotation)
```

- Representation: 64-bit tagged `JaclVal` (top 8 bits = flags + 5-bit type index; low 56 bits = inline scalar / inline string / GC heap pointer).
- Carries runtime taint (`JACL_FLAG_TAINTED`), secret (`JACL_FLAG_SECRET`), and error (`JACL_FLAG_ERROR`) flags.
- Dynamic collections (`[vec ...]`, `[map ...]`, strings, closures) hold `dyn` elements and are always GC-managed via `libtemen_gc`.

### 2.2 Static C-ABI Flat World

```
StaticType := ScalarType
            | StructName
            | "[" "Buf" Nat StaticType "]"
            | "[" "Ptr" StaticType "]"
            | "[" "Slice" StaticType "]"
            | "[" "Arr" StaticType "]"
            | "[" "FnPtr" "{" StaticType* "}" StaticType? "]"
            | "[" "Stream" (StaticType | "dyn") "]"

ScalarType := "i8" | "i16" | "i32" | "i64"
            | "u8" | "u16" | "u32" | "u64"
            | "f32" | "f64" | "bool"
```

| Type | Size (LP64 LE) | Alignment | Representation |
|---|---:|---:|---|
| `bool`, `i8`, `u8` | 1 B | 1 B | Raw byte (`bool` canonical `0`/`1`); widened to `i32` in TEMEN registers |
| `i16`, `u16` | 2 B | 2 B | Raw 16-bit LE integer; widened to `i32` in TEMEN registers |
| `i32`, `u32` | 4 B | 4 B | Raw 32-bit LE integer (`i32` register) |
| `i64`, `u64` | 8 B | 8 B | Raw 64-bit LE integer (`i64` register) |
| `f32` | 4 B | 4 B | Raw IEEE-754 binary32 (`f32` register) |
| `f64` | 8 B | 8 B | Raw IEEE-754 binary64 (`f64` register) |
| `struct S { ... }` | `sizeof(S)` | `alignof(S)` | Contiguous LP64 C-ABI bytes, zeroed padding, **zero GC header** |
| `[Buf N T]` | `N * sizeof(T)` | `alignof(T)` | `N` contiguous inline unboxed `T` elements |
| `[Ptr T]` | 8 B | 8 B | Raw 64-bit linear-memory address (`i64` register) |
| `[Slice T]` | 16 B | 8 B | Fat view `{ ptr: u64, len: u64 }` (LP64 LE; bounds-checked on index) |
| `[Arr T]` | 24 B header | 8 B | Contiguous growable flat buffer `{ data: *T, len: u64, cap: u64 }` of unboxed `T` |
| `[FnPtr {P...} R]` | 8 B | 8 B | Non-capturing direct TEMEN/C function pointer (table/code index, zero closure env) |

### 2.3 Struct Validity Rule (No Hidden GC References)

Every field of a `struct` MUST be a valid `StaticType` (scalar, another flat `struct`, `[Buf N T]`, `[Ptr T]`, `[Slice T]`, `[Arr T]`, or `[FnPtr ...]`).

- Declaring a `struct` field with `dyn`, `str`, `vec`, `map`, or closure type is a **compile-time error**:
  `"struct field '<name>' cannot have dynamic/GC type; use a flat static type (or store a dyn map instead)"`.
- Recursive self-containing structs without indirection (`struct Node { next: Node }`) are a **compile-time error** (use `[Ptr Node]`).
- `[Buf N T]`, `[Ptr T]`, `[Slice T]`, `[Arr T]` all require `T` to be a valid `StaticType` (no `[Buf N dyn]`, no `[Arr str]`, no `[Slice dyn]`).

### 2.4 Retired Erased Types (Compile-Time Errors)

Type System v2 permanently retires erased generic container and closure annotations:

- `[Vec T]` — **removed**. Use untyped `[vec ...]` (`dyn`) for dynamic persistent vectors, or `[Arr T]` / `[Buf N T]` / `[Slice T]` for unboxed contiguous static data.
- `[Map K V]` / `[Map V]` — **removed**. Use untyped `[map ...]` (`dyn`) for dynamic persistent maps, or flat `struct`s for fixed-schema records.
- `[Proc {P...} R]` — **removed**. Use untyped closures (`dyn`) for capturing higher-order functions, or `[FnPtr {P...} R]` for non-capturing C-ABI function pointers.
- `[Box T]` / `[Future T]` — **removed as erased static wrappers** (`box` and `spawn`/`await` operate on `dyn` values).

Using any retired type form produces an explicit compile-time diagnostic guiding the user to the v2 replacement.

---

## 3. Exact LP64 Little-Endian Layout & ABI Rules

### 3.1 Struct Layout (`sizeof`, `alignof`, `offsetof`, Padding)

Identical to C11 LP64 little-endian and Unir Invariant 6:

1. Start with `offset = 0`, `max_align = 1`.
2. For each field `f` in declaration order with `(f_size, f_align)`:
   - `f_offset = align_up(offset, f_align)`
   - `offset = f_offset + f_size`
   - `max_align = max(max_align, f_align)`
3. `total_size = align_up(offset, max_align)` (at least 1 byte; empty structs are rejected at parse time).
4. **Zeroed padding invariant:** Every struct constructor and `[Buf N T]` initializer zeroes the entire `total_size` byte range before writing fields, guaranteeing all inter-field and trailing padding bytes are `0x00`. This makes every flat struct directly hashable and Unir wire-valid with zero re-encoding.
5. Compile-time introspection builtins `[sizeof T]` and `[alignof T]` evaluate to `i64` constants matching C `sizeof(T)` and `_Alignof(T)`.

### 3.2 Calling Convention (Typed Procs & C FFI)

- **Static scalar params/returns (`i8..u64`, `f32`, `f64`, `bool`, `[Ptr T]`, `[FnPtr ...]`):** passed and returned **unboxed in TEMEN SSA registers** (`i32`/`i64`/`f32`/`f64`). No `JaclVal` tagging or untagging across typed proc calls.
- **Flat `struct` / `[Buf N T]` / `[Slice T]` params & returns:**
  - Passed/returned via stack-allocated flat LP64 LE buffers (pointer in TEMEN register to caller-allocated `alloca` slot on the guest data stack — zero GC allocation, zero `jacl_struct_new`).
  - Structs are **value types**: passing a struct copies its `total_size` flat bytes (or passes a `const` stack pointer for non-mutated reads); mutating a copy never aliases the original unless `[addr $s]` (`[Ptr S]`) is explicitly taken.
- **Native arithmetic & comparisons (`#94`):**
  - Every arithmetic and comparison operator (`+`, `-`, `*`, `/`, `%`, `<`, `<=`, `>`, `>=`, `==`, `!=`, unary `-`) on proved-typed operands (`i32`, `i64`, `u32`, `u64`, `f32`, `f64`) lowers directly to native TEMEN IR instructions (`i32.add`, `i32.sub`, `i32.mul`, `i32.div_s`, `i32.rem_s`, `i32.lt_s`, ..., `i64.*`, `f32.*`, `f64.*`).
  - Values remain unboxed in registers across `def`, `mut`, `set`, `if`/`else`, `while` loop-carried headers/back-edges, and typed `proc` calls/returns.
  - Division/modulo by zero checks emit a lightweight inline branch before trapping/returning an error without falling back to `jacl_div`/`jacl_mod`.

---

## 4. Explicit Border: `dyn` ↔ Static Flat World

**Rule:** There is **zero implicit boxing** and **zero implicit unboxing**.

### 4.1 Static → `dyn` (Explicit Boxing)

- `[box $x]` (or `[to dyn $x]`): converts a static scalar (`i8..f64`, `bool`) or flat value into a tagged `JaclVal` (`dyn`).
- Passing a static value directly where `dyn` is expected (e.g., `[vec-push $v $typed_i64]` or calling an untyped `proc f {x}` with a static `struct`, or binding `def x $typed_struct` into a `dyn` collection) — wait:
  - **Scalars to polymorphic shell builtins (`print`, `assert`, string interpolation `"$x"`):** `print` and interpolation accept static scalars directly by formatting them (zero semantic confusion), whereas storing a static `struct` / `[Buf N T]` / `[Ptr T]` / `[Slice T]` into a `dyn` binding/collection or passing a `dyn` value into a static-typed param/field/binding is a **compile-time type error** unless explicitly converted!
  - Passing a `dyn` value where a `StaticType` is required (e.g. `def i64 x $dyn_val`, typed proc arg, struct field, `set` of typed `mut`) is ALWAYS a **compile-time error**:
    `"cannot implicitly unbox 'dyn' to '<T>'; use [unbox <T> $val] or [to <T> $val]"`.
  - Passing a static `struct` / `[Buf N T]` / `[Ptr T]` / `[Slice T]` / `[Arr T]` into a `dyn`-typed param or `dyn` collection (`vec`, `map`) without `[box $x]` is a **compile-time error**:
    `"cannot implicitly box static '<T>' to 'dyn'; use [box $val]"`.

### 4.2 `dyn` → Static (Explicit Unboxing / Narrowing)

- `[unbox T $v]` or `[to T $v]`: checks the runtime `JaclVal` tag and taint/secret flags:
  - Rejects `JACL_FLAG_TAINTED` or `JACL_FLAG_SECRET` values (static values have no flag bits, so unboxing a flagged value returns an error preserving the flag — never launders taint/secret, `#95`).
  - Checks range/type match; returns the unboxed static `T` (or raises a catchable runtime error on mismatch).

### 4.3 Numeric Literal Inference

- An integer literal (`42`, `0`, `-1`) adopts the contextual static integer type (`i8..u64`) when bound to a typed `def`/`mut`, passed to a typed param, stored in a typed field, or combined with a statically typed operand (`+ $n 1` where `$n: i64` types `1` as `i64`).
- A float literal (`3.14`) adopts contextual `f32` or `f64` similarly.
- With no static context, bare literals in untyped code default to `dyn` (`i32` / `f32` boxed `JaclVal`) so untyped scripts stay ergonomic.

### 4.4 Bidirectional Inference Scope (`#94`)

Type inference propagates static types automatically through:
1. Annotated `def T x expr` and `mut T x expr` bindings.
2. `set x expr` (verifying `expr` matches `x`'s declared static type, never silently widening a static `mut` back to `dyn`).
3. `while` / `for` loop-carried variables (a typed `mut` updated by native ops stays unboxed across loop back-edges).
4. Typed `proc` return types (calls `[f ...]` inherit `f`'s declared return type).
5. Struct field accesses (`$p->x`), `[Buf N T]` / `[Slice T]` / `[Arr T]` indexing (`$b->i`), `[addr $x]` (`[Ptr T]`), `[slice $b $start $len]` (`[Slice T]`).

---

## 5. Ownership & Lifetime Rules (`[Ptr T]`, `[Slice T]`, `[Arr T]`)

| Type | Allocation | Lifetime / Safety |
|---|---|---|
| `struct S`, `[Buf N T]` | Guest data stack (`alloca`) | Lexical value lifetime; copied by value on return or assignment. |
| `[Ptr T]` | Borrowed address (`[addr $x]`, extern FFI, or Unir frame) | Non-owning raw pointer; valid while referent (stack frame, `[Arr T]` backing buffer, or Unir frame) is live. All accesses stay memory-confined inside the TEMEN guest window. |
| `[Slice T]` | Borrowed `{ ptr, len }` view (`[slice $buf $lo $hi]`, `[as-slice $arr]`, or Unir frame view) | Non-owning fat pointer; every index `$s->i` performs an inline unsigned bounds check (`i < len`). |
| `[Arr T]` | Flat `libtemen_gc` `JOBJ_BLOB` (pointer-free raw byte slab) behind a 24-byte header | GC-managed backing buffer of contiguous unboxed `T` elements (zero per-element GC headers or tracing!). Reallocating on `push` grows geometrically; `[slice]` views must not outlive a `push` that reallocates. |

Because `[Arr T]` stores its flat `T` elements inside a `TEMEN_GC_FLAG_LEAF` (`JOBJ_BLOB`) cell in `libtemen_gc`, the GC never traces element bytes and reclaims the whole slab in O(1) when unreachable.

---

## 6. Direct Alignment with Unir Schemas (`jacl_impl#210`)

Every message crossing a Unir edge carries a schema (Unir `docs/spec.md` §3). Type System v2 aligns JACL's static types directly with Unir's wire representation (Unir Invariant 6: LP64 LE C layout, zeroed padding, fail-closed reserved bits).

### 6.1 Three Stream Tiers & Gradual Typing

| Stream tier | Wire schema | Checked when | Failure semantics |
|---|---|---|---|
| **Bytes** | None (raw bytes: `print`, `write`, POSIX stdout) | Framing only | Must be explicitly parsed (`lines`, decoder) before entering static types; never implicit. |
| **Dynamic (`Value`)** | `runtime/unir/value.usc` (`Value` sum; default for unannotated `emit`) | Frame verified as `Value`; shape checked **per value** on entry to typed code | Catchable error value carrying **blame** naming the producer's edge (`"edge '<name>': expected <Schema>, got <actual>"`). |
| **Precisely typed** | Declared Unir schema (services, typed documents, declared `emit` output) | **Wiring time** when both ends declare types; **connect time** when one end adopts (`§3` resolution) | Refused before spawning (wiring time) or before any data frame (connect time), naming both schemas. |

### 6.2 Struct ↔ Unir Schema Mapping (1:1 Zero-Marshal)

A flat JACL `struct` maps field-by-field to a Unir schema record:

| JACL Type System v2 | Unir Schema (`docs/spec.md` §3) | Wire layout |
|---|---|---|
| `i8`..`i64`, `u8`..`u64`, `f32`, `f64`, `bool` | Matching scalar primitive | Identical LP64 LE bytes |
| `struct S { f1: T1, ... }` | `record S { f1: T1, ... }` | Identical LP64 LE `offsetof` / `sizeof`, **zeroed padding** |
| `[Buf N T]` | `array<T, N>` | `N * sizeof(T)` contiguous inline bytes |
| `[Slice T]` (frame view) | Fixed-width repeated / trailing frame slice | `{ ptr, len }` view directly over verified frame bytes |

- Because JACL zeroes all struct padding bytes at construction (§3.1), a flat `struct` frame header is already canonical Unir wire bytes — no field-by-field serialization or `value.c` dynamic codec is needed.
- Declared output types on a stage/program (`# output: File` or `output File`) cause `emit` to offer the precise `File` schema on the edge instead of `Value`, eliminating per-value checks for downstream typed consumers.
- Typed documents (`unir#218`): unannotated JACL adopts the document's offered element type `T` as `dyn` values; annotated JACL verifies `T` against its declared `struct` at session open and reads elements through zero-copy frame views.

### 6.3 Schema Staging & Frame Views

- **Staging (REPL / Guest JIT):** When a REPL line or pipeline stage is compiled via TEMEN's guest JIT (§22), the upstream binding's or edge's schema is known at JIT time. Field accesses (`$row->size`) compile directly to constant byte-offset loads (`i64.load ptr offset=K`) into the frame instead of dynamic map lookups.
- **Frame views & Unir Invariant 5:**
  - On an **untrusted edge**, the receiver copies the frame out of shared memory, verifies it (bounds, reserved bits, zeroed padding), and then exposes a `[Ptr S]` / `[Slice S]` view over the verified copy.
  - On a **trusted edge** (Unir §1a.7), the receiver may bind a read-only frame view directly in place with zero copy and zero `JaclVal` materialization.
  - Frame views borrow the frame buffer and cannot escape past the receive/handler scope without copying out a value-type `struct` (or explicitly `[box]`ing fields).

---

## 7. Corpus Migration & Implementation Plan (`#340` / `#94`)

1. **Modular Type System v2 frontend (`src/shapes.c`, `src/typer.c` ~2–2.5k LOC):**
   - Replace the 8.6k LOC `src/typer.c` with a clean, flat, arena-free/minimal-state Type System v2 typer.
   - Clean up `src/shapes.c` to hold `TYPE_SHAPE_STRUCT`, `TYPE_SHAPE_CTX`, `TYPE_SHAPE_BUF`, `TYPE_SHAPE_PTR`, `TYPE_SHAPE_SLICE`, `TYPE_SHAPE_ARR`, `TYPE_SHAPE_FNPTR`, computing exact LP64 LE `sizeof`/`alignof`/field offsets.
   - Emit crisp compile-time errors for retired erased types (`[Vec T]`, `[Map K V]`, `[Proc ...]`) and implicit `dyn` ↔ static crossings.
2. **Codegen monolith split & real unboxed lowering (`codegen/`):**
   - Split `codegen/codegen.c` (~7.5k LOC) into focused compilation units (`cg_types.c`, `cg_arith.c`, `cg_control.c`, `cg_builtins.c`, `codegen.c`) and compile `codegen/` in `build.sh`.
   - Lower flat `struct`s, `[Buf N T]`, `[Slice T]`, `[Arr T]`, `[Ptr T]`, `[FnPtr]` directly to unboxed LP64 LE stack/flat memory with zeroed padding and zero hidden GC `jacl_struct_new`.
   - Lower ALL scalar arithmetic and comparisons (`+ - * / % < <= > >= == !=`) on proved-typed scalars (`i32`, `i64`, `u32`, `u64`, `f32`, `f64`) to native TEMEN ops kept unboxed across locals, `mut`/`set`, loops, and typed proc calls (`#94`).
3. **Test corpus migration:**
   - Remove obsolete erased-type tests (`[Vec T]`, `[Map K V]`, `[Proc ...]`) from `test/jacl/` and `test/test_typer.c`.
   - Add targeted tests for: LP64 LE `sizeof`/`alignof`/`offsetof` parity with C, zeroed struct padding, explicit `[box]`/`[unbox]`/`[to]` errors & conversions, `[Slice T]` bounds checks, `[FnPtr]` direct calls, `#94` unboxed loops (`fib`/`sieve`), and `#210` flat struct Unir wire round-trips.
