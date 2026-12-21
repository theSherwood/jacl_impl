/**
 * TEMEN-backend run path for the playground.
 *
 * Runs a JACL program that has been compiled to an encoded TEMEN-IR module (`.temen`:
 * frontend → codegen → link vs the translated runtime → powerbox `_start` → encode; see
 * `runtime/harness/src/bin/emit_temen.rs`) through the **temen-browser cdylib** on `wasm32`.
 * The cdylib decodes the module and runs function 0 on the fail-closed **bytecode
 * interpreter** — the browser's only wasm-safe engine — capturing stdout/stderr.
 *
 * This is the run half of the TEMEN-in-browser migration (docs/TEMEN_BROWSER_PLAN.md), and the
 * playground's sole backend. It exposes a {@link RunResult} shape `playground.ts` consumes
 * directly. The compile half — turning *edited* source into IR in the browser — uses an
 * Emscripten build of the LLVM-free frontend+codegen (`jacl_emit.wasm`, {@link JaclFrontend});
 * unedited examples run **precompiled** `.temen` blobs.
 *
 * The cdylib entry is `temen_run_onramp`, which binds the module's manifest imports **by
 * name** (`write` → the stdout stream, `read`/`exit`/… likewise) — the ABI a
 * `synth_manifest_start` `_start` expects, where `print` reaches the host through
 * `call.import "write"`. (`temen_run_pb`'s arity-slot powerbox leaves that import unbound
 * and the module traps.)
 */

// The vendored engine glue: `engineImports()` supplies the current `temen_host.*` host seam the plain
// cdylib imports (webgpu_op + stdout_chunk + foreign_* stubs; no memory — the plain build owns its own),
// and `runWarmCoop` drives the cooperative tier-up over an open warm session (the fast `tierup` path).
// @ts-ignore — vendored JS engine glue, no bundled type declarations.
import { instantiateEngine } from "../../vendor/temen/browser/engine-imports.mjs";
// @ts-ignore — vendored JS engine glue, no bundled type declarations.
import { runJitModule, runWarmCoop } from "../../vendor/temen/browser/web/wasmjit-module.js";

/** The subset of the temen-browser cdylib exports this runner touches. */
interface TemenBrowserExports {
  memory: WebAssembly.Memory;
  temen_abi_is64(): number;
  temen_alloc(len: number | bigint): number | bigint;
  temen_dealloc(ptr: number | bigint, len: number | bigint): void;
  temen_run_onramp(
    modPtr: number | bigint,
    modLen: number | bigint,
    stdinPtr: number | bigint,
    stdinLen: number | bigint,
  ): bigint;
  temen_link_run(
    progPtr: number | bigint,
    progLen: number | bigint,
    libPtr: number | bigint,
    libLen: number | bigint,
    entryPtr: number | bigint,
    entryLen: number | bigint,
    stdinPtr: number | bigint,
    stdinLen: number | bigint,
  ): bigint;
  // #1373 (temen): resident link libraries — decode a runtime once, link programs against it by handle.
  temen_coop_set_emit_cap(bytes: number | bigint): void;
  temen_link_lib_open(libPtr: number | bigint, libLen: number | bigint): number;
  temen_link_lib_close(handle: number): void;
  temen_link_run_lib(
    handle: number,
    progPtr: number | bigint,
    progLen: number | bigint,
    entryPtr: number | bigint,
    entryLen: number | bigint,
    stdinPtr: number | bigint,
    stdinLen: number | bigint,
  ): bigint;
  // Link only: the linked module's `temen-encode` bytes land in the stdout stash (0, or -STATUS).
  temen_link_encode_libs(
    handlesPtr: number | bigint,
    handlesLen: number | bigint,
    progPtr: number | bigint,
    progLen: number | bigint,
    entryPtr: number | bigint,
    entryLen: number | bigint,
  ): number;
  // Warm-runtime snapshot (TEMEN_WARM_COMPILER.md Slice 3): open a two-phase (`warmup`/`eval_run`)
  // guest once — the host runs `warmup` and snapshots the post-init window — then `eval_run` each
  // input over the restored warm image (skipping the guest init floor). `open` returns `-1` on
  // failure; `eval` reports via `temen_status`/`temen_stdout_*` like `temen_run_onramp`.
  temen_warm_open(modPtr: number | bigint, modLen: number | bigint): bigint;
  temen_warm_eval(stdinPtr: number | bigint, stdinLen: number | bigint): bigint;
  temen_warm_close(): void;
  temen_status(): number;
  temen_exit_code(): number;
  temen_stdout_ptr(): number | bigint;
  temen_stdout_len(): number | bigint;
  temen_stderr_ptr(): number | bigint;
  temen_stderr_len(): number | bigint;
}

/** The run-result shape the playground renders (stdout, optional error, error flag). */
export interface RunResult {
  output: string;
  error: string | null;
  isError: boolean;
}

/** `temen_status` codes (mirror `temen-browser`'s `STATUS_*`). */
const STATUS = {
  OK: 0,
  DECODE_ERR: 1,
  UNSUPPORTED: 2,
  TRAP: 3,
  BAD_RESULT: 4,
} as const;

function statusMessage(status: number): string {
  switch (status) {
    case STATUS.DECODE_ERR:
      return "could not decode the encoded module (.temen)";
    case STATUS.UNSUPPORTED:
      return "a function is outside the bytecode engine's subset (STATUS_UNSUPPORTED)";
    case STATUS.TRAP:
      return "the guest trapped during execution";
    case STATUS.BAD_RESULT:
      return "the entry returned an unexpected result shape";
    default:
      return `temen_status ${status}`;
  }
}

/**
 * The export the JACL frontend names its program entry (`jacl_emit_ir` emits the program body as
 * func 0; the native link path resolves it under this symbol). Passed to the generic `temen_link_run`
 * so nothing about this name lives in the language-agnostic cdylib.
 */
const JACL_ENTRY = "__jacl_entry";

/** temen #1384: estimated-emitted-bytes cap above which a compiler function stays interpreted. */
const JACL_EMIT_CAP_BYTES = 512_000;

export class TemenJaclRunner {
  private readonly ex: TemenBrowserExports;
  private readonly is64: boolean;

  private constructor(ex: TemenBrowserExports) {
    this.ex = ex;
    this.is64 = ex.temen_abi_is64() === 1;
  }

  /**
   * Instantiate the temen-browser cdylib. `wasmUrl` points at `temen_browser.wasm`
   * (built by `demo/temen/build_assets.sh`). The plain (non-threads) build needs only the
   * `temen_host.webgpu_op` import stub — no clock/console host functions.
   */
  static async create(wasmUrl: string): Promise<TemenJaclRunner> {
    const source = await fetch(wasmUrl);
    // `instantiateEngine(module)` (no memory arg) is the plain build: the plain cdylib exports its
    // own memory and imports only the `temen_host.*` host seam (webgpu_op + stdout_chunk +
    // foreign_*), so no memory to adopt. It takes a compiled Module, so compile the stream first.
    const module = await WebAssembly.compileStreaming(source);
    const exports = await instantiateEngine(module);
    return new TemenJaclRunner(exports as unknown as TemenBrowserExports);
  }

  /** usize marshalling: `i32` (Number) on wasm32, `i64` (BigInt) on wasm64. */
  private usize(x: number): number | bigint {
    return this.is64 ? BigInt(x) : x;
  }

  /** Copy `bytes` into guest linear memory via `temen_alloc`; returns the pointer as a Number. */
  private load(bytes: Uint8Array): number {
    const ptr = this.ex.temen_alloc(this.usize(bytes.length));
    // Re-fetch the view: temen_alloc may have grown (and thus detached) the memory buffer.
    new Uint8Array(this.ex.memory.buffer).set(bytes, Number(ptr));
    return Number(ptr);
  }

  private rawCapture(ptr: number | bigint, len: number | bigint): Uint8Array {
    const n = Number(len);
    if (n === 0) return new Uint8Array(0);
    return new Uint8Array(this.ex.memory.buffer, Number(ptr), n).slice();
  }

  /**
   * Read the compiler-guest's stdout: a **binary** TEMEN object (what the emit driver writes now —
   * formatting the IR as text cost ~47% of a compile and the engine only parsed it back), or the
   * `%%ERROR%%…` text a failed compile writes instead. Told apart by the marker.
   */
  private compilerOutput(): EmitResult {
    const bytes = this.rawCapture(this.ex.temen_stdout_ptr(), this.ex.temen_stdout_len());
    const MARK = "%%ERROR%%\n";
    if (bytes.length >= MARK.length - 1) {
      const head = new TextDecoder().decode(bytes.slice(0, MARK.length));
      if (head.startsWith("%%ERROR%%")) {
        return { error: new TextDecoder().decode(bytes).slice(MARK.length) };
      }
    }
    if (bytes.length === 0) return { error: "compiler produced no output" };
    return { ir: bytes };
  }

  private readCapture(ptr: number | bigint, len: number | bigint): string {
    const p = Number(ptr);
    const n = Number(len);
    if (n === 0) return "";
    // `.slice()` copies out before the next call can reuse/detach the buffer.
    return new TextDecoder().decode(new Uint8Array(this.ex.memory.buffer, p, n).slice());
  }

  /**
   * Run a precompiled `.temen` module. `stdin` is optional. Returns the captured stdout, and
   * on a non-OK status an error string — the same {@link RunResult} the old backend produced.
   */
  runTemen(card: Uint8Array, stdin?: Uint8Array): RunResult {
    const ex = this.ex;
    const modPtr = this.load(card);
    const modLen = this.usize(card.length);

    let inPtr: number | bigint = this.usize(0);
    let inLen: number | bigint = this.usize(0);
    if (stdin && stdin.length > 0) {
      inPtr = this.load(stdin);
      inLen = this.usize(stdin.length);
    }

    ex.temen_run_onramp(modPtr, modLen, inPtr, inLen);

    const status = ex.temen_status();
    const stdout = this.readCapture(ex.temen_stdout_ptr(), ex.temen_stdout_len());
    const stderr = this.readCapture(ex.temen_stderr_ptr(), ex.temen_stderr_len());

    if (status !== STATUS.OK) {
      const detail = stderr ? `${statusMessage(status)}: ${stderr}` : statusMessage(status);
      return { output: stdout, error: detail, isError: true };
    }
    return { output: stdout + stderr, error: null, isError: false };
  }

  /**
   * Resident link libraries (temen #1373): each runtime `Uint8Array` the page links against is decoded
   * into the cdylib **once** (`temen_link_lib_open`) and every later link goes through its handle
   * (`temen_link_run_lib`), skipping the per-run runtime decode (~35% of the run floor). Keyed by the
   * byte array's identity — the page holds one array per runtime (jaclrt.temen for programs,
   * jaclrt_staging.temeno for macro bodies) for its lifetime, so both stay resident.
   */
  private readonly libHandles = new Map<Uint8Array, number>();

  private libHandle(runtime: Uint8Array): number {
    const cached = this.libHandles.get(runtime);
    if (cached !== undefined) return cached;
    const ptr = this.load(runtime);
    const h = this.ex.temen_link_lib_open(ptr, this.usize(runtime.length));
    this.ex.temen_dealloc(ptr, this.usize(runtime.length));
    if (h < 0) throw new Error(`temen_link_lib_open: ${statusMessage(this.ex.temen_status())}`);
    this.libHandles.set(runtime, h);
    return h;
  }

  /**
   * The **live-editing** path: link the TEMEN IR the JACL frontend emitted (`jacl_emit_ir`; see
   * {@link JaclFrontend}) against the JACL runtime (`jaclrt.temen` bytes) and run it — no precompiled
   * `.temen` needed. `programIr` is the frontend's raw output: self-contained temen-text (wire v9 —
   * own-data addresses are inline `data.self` instructions the linker resolves, so there is no
   * separate relocation buffer).
   *
   * The generic cdylib entry (`temen_link_run`) is language-agnostic — it takes a program unit, a
   * library unit (each text or a `.temeno` binary object, sniffed by magic), and an entry-export name.
   * The only JACL-frontend specific here is the `__jacl_entry` entry name.
   */
  linkRun(programIr: string | Uint8Array, runtime: Uint8Array, stdin?: Uint8Array): RunResult {
    const ex = this.ex;
    const prog = typeof programIr === "string" ? new TextEncoder().encode(programIr) : programIr;
    const entry = new TextEncoder().encode(JACL_ENTRY);
    let lib: number;
    try {
      lib = this.libHandle(runtime);
    } catch (e) {
      return { output: "", error: String(e instanceof Error ? e.message : e), isError: true };
    }
    const progPtr = this.load(prog);
    const entryPtr = this.load(entry);
    let inPtr: number | bigint = this.usize(0);
    let inLen: number | bigint = this.usize(0);
    if (stdin && stdin.length > 0) {
      inPtr = this.load(stdin);
      inLen = this.usize(stdin.length);
    }
    ex.temen_link_run_lib(
      lib,
      progPtr,
      this.usize(prog.length),
      entryPtr,
      this.usize(entry.length),
      inPtr,
      inLen,
    );

    const status = ex.temen_status();
    const stdout = this.readCapture(ex.temen_stdout_ptr(), ex.temen_stdout_len());
    const stderr = this.readCapture(ex.temen_stderr_ptr(), ex.temen_stderr_len());
    if (status !== STATUS.OK) {
      const detail = stderr ? `${statusMessage(status)}: ${stderr}` : statusMessage(status);
      return { output: stdout, error: detail, isError: true };
    }
    return { output: stdout + stderr, error: null, isError: false };
  }

  /**
   * {@link linkRun} without the run: link the frontend's IR against `runtime` and return the linked
   * module's bytes — a `.temen` like a precompiled card, ready for another driver (the parallel
   * Worker one, {@link WorkerDriver}). Same link pipeline as `linkRun` (`temen_link_encode_lib` and
   * `temen_link_run_lib` share `link_program`), so a module that runs here also links there.
   */
  linkEncode(programIr: string | Uint8Array, runtime: Uint8Array): Uint8Array | { error: string } {
    const ex = this.ex;
    const prog = typeof programIr === "string" ? new TextEncoder().encode(programIr) : programIr;
    let lib: number;
    try {
      lib = this.libHandle(runtime);
    } catch (e) {
      return { error: String(e instanceof Error ? e.message : e) };
    }
    const handles = new Uint8Array(new Int32Array([lib]).buffer);
    const handlesPtr = this.load(handles);
    const progPtr = this.load(prog);
    const entry = new TextEncoder().encode(JACL_ENTRY);
    const entryPtr = this.load(entry);
    const rc = ex.temen_link_encode_libs(
      this.usize(handlesPtr),
      this.usize(1),
      this.usize(progPtr),
      this.usize(prog.length),
      this.usize(entryPtr),
      this.usize(entry.length),
    );
    ex.temen_dealloc(this.usize(handlesPtr), this.usize(handles.length));
    ex.temen_dealloc(this.usize(progPtr), this.usize(prog.length));
    ex.temen_dealloc(this.usize(entryPtr), this.usize(entry.length));
    if (rc !== 0) return { error: statusMessage(ex.temen_status()) };
    const n = Number(ex.temen_stdout_len());
    return new Uint8Array(ex.memory.buffer, Number(ex.temen_stdout_ptr()), n).slice();
  }

  /**
   * Run a **binary program object** against `runtime` with raw byte I/O and return raw stdout — the
   * macro-body staging primitive. The AOT frontend codegens each macro body to an temen-encode object
   * and hands it here (linked at `__jacl_entry` against jaclrt_staging.temeno, arg wire on stdin); the
   * returned bytes are the result wire it decodes back to an AST. `null` on a non-OK run.
   */
  linkRunRaw(programBytes: Uint8Array, runtime: Uint8Array, stdin: Uint8Array): Uint8Array | null {
    const ex = this.ex;
    let lib: number;
    try {
      lib = this.libHandle(runtime);
    } catch {
      return null;
    }
    const progPtr = this.load(programBytes);
    const entry = new TextEncoder().encode(JACL_ENTRY);
    const entryPtr = this.load(entry);
    let inPtr: number | bigint = this.usize(0);
    let inLen: number | bigint = this.usize(0);
    if (stdin.length > 0) {
      inPtr = this.load(stdin);
      inLen = this.usize(stdin.length);
    }
    ex.temen_link_run_lib(
      lib,
      progPtr,
      this.usize(programBytes.length),
      entryPtr,
      this.usize(entry.length),
      inPtr,
      inLen,
    );
    if (ex.temen_status() !== STATUS.OK) return null;
    const n = Number(ex.temen_stdout_len());
    if (n === 0) return new Uint8Array(0);
    return new Uint8Array(this.ex.memory.buffer, Number(ex.temen_stdout_ptr()), n).slice();
  }

  /**
   * The **self-hosted frontend** path: compile JACL `source` to TEMEN IR by running the JACL compiler
   * *as an TEMEN guest* (`jacl_compiler.temen` — the LLVM-free frontend+codegen translated to TEMEN). The
   * compiler reads the source on stdin and writes the IR on stdout; its `_start` is the emit driver.
   *
   * Unlike the Emscripten {@link JaclFrontend} (`jacl_emit.wasm`), this expands `defmacro`s **in-guest**
   * via the §22 `Jit` capability the on-ramp grants a `vm_jit_*`-importing guest (`onramp_exec` runs it
   * on the tree-walker so its import-bound `invoke`/`install` reach the driver) — so macro-bearing tour
   * programs compile instead of trapping. The card emits a **binary** TEMEN object (the same module
   * {@link JaclFrontend}'s text describes — `irb_to_encoded` vs `irb_to_text` over one IrModule), and
   * {@link linkRun} takes either form.
   */
  emitIrViaCompiler(compilerTemen: Uint8Array, source: string): EmitResult {
    const out = this.runTemen(compilerTemen, new TextEncoder().encode(source));
    if (out.isError) return { error: out.error ?? "compiler-guest run failed" };
    return this.compilerOutput();
  }

  private warmOpened = false;

  /**
   * Open a **warm-runtime snapshot** session over the two-phase compiler card
   * (`jacl_compiler_snapshot.temen`): the host runs its `warmup` (the prelude init) once and snapshots
   * the window. Call once, then {@link warmEval} per compile — each restores the warm image and JITs
   * `eval_run`, skipping the ~450 ms/compile init+prelude floor (TEMEN_WARM_COMPILER.md Slice 3; ~2×
   * over `emitIrViaCompiler`). Returns `false` if the engine refuses the card (then fall back).
   */
  warmOpen(snapshotTemen: Uint8Array): boolean {
    // temen #1384: cap the emitted-function size for this session's tier-up emit. Chromium's TurboFan
    // crashes the renderer (`V8 process OOM (Zone)`) optimizing the compiler's three 0.5–0.8 MB
    // `br_table`-dispatch functions once a macro program (the tour) makes them hot; at this cap they
    // stay on the interpreter and the crash is gone (swept: 1 MB crashes, 500 KB and below never;
    // cost ~100 ms on the tour's warm compile, still 3× the plain guest).
    this.ex.temen_coop_set_emit_cap(this.usize(JACL_EMIT_CAP_BYTES));
    const modPtr = this.load(snapshotTemen);
    const opened = this.ex.temen_warm_open(modPtr, this.usize(snapshotTemen.length));
    this.warmOpened = opened !== -1n && this.ex.temen_status() === STATUS.OK;
    return this.warmOpened;
  }

  /**
   * Warm-coop calls are serialized: the driver's pump is async over a SINGLE warm session, so two
   * in-flight evals (a background pre-warm and a Run) would interleave on the same engine state.
   */
  private coopQueue: Promise<unknown> = Promise.resolve();

  /** Whether a warm session is currently open (via {@link warmOpen}). */
  get isWarmOpen(): boolean {
    return this.warmOpened;
  }

  /** Compile `source` over the open warm session — the fast path (see {@link warmOpen}). */
  warmEval(source: string): EmitResult {
    if (!this.warmOpened) return { error: "warm session not open" };
    const inBytes = new TextEncoder().encode(source);
    const inPtr = this.load(inBytes);
    this.ex.temen_warm_eval(inPtr, this.usize(inBytes.length));
    const status = this.ex.temen_status();
    const stderr = this.readCapture(this.ex.temen_stderr_ptr(), this.ex.temen_stderr_len());
    if (status !== STATUS.OK) return { error: stderr ? `${statusMessage(status)}: ${stderr}` : statusMessage(status) };
    return this.compilerOutput();
  }

  /**
   * Compile `source` over the open warm session on the **cooperative tier-up** tier — restore the warm
   * image and drive `eval_run` with its eligible leaves on emitted wasm ({@link runWarmCoop}). This
   * composes the two levers: warm-snapshot removes the init floor and tier-up accelerates the per-source
   * compile, so it is the fastest self-hosted path on non-trivial programs (measured ~3× warm-interp on
   * the tour; below ~2 KB warm-interp still edges it). The stable `cacheKey` compiles the emitted
   * compiler module **once per session** (its ~one-time cold cost); every later compile reuses it. The
   * caller falls back to {@link warmEval} if this declines/traps. Async (the coop pump is).
   */
  warmCoopEval(source: string): Promise<EmitResult> {
    const run = this.coopQueue.then(() => this.warmCoopEvalNow(source));
    this.coopQueue = run.catch(() => undefined);
    return run;
  }

  private async warmCoopEvalNow(source: string): Promise<EmitResult> {
    if (!this.warmOpened) return { error: "warm session not open" };
    const inBytes = new TextEncoder().encode(source);
    try {
      // shared=0: the plain browser cdylib owns a non-shared memory (the threads build passes 1).
      await runWarmCoop(this.ex, this.ex.memory, inBytes, "jacl-compiler-warmcoop", 0);
    } catch (e) {
      return { error: `warm-coop declined: ${e instanceof Error ? e.message : String(e)}` };
    }
    const status = this.ex.temen_status();
    const stderr = this.readCapture(this.ex.temen_stderr_ptr(), this.ex.temen_stderr_len());
    if (status !== STATUS.OK) return { error: stderr ? `${statusMessage(status)}: ${stderr}` : statusMessage(status) };
    return this.compilerOutput();
  }

  /**
   * Run a linked `.temen` module on temen's cooperative **wasm-JIT tier** (`runJitModule`,
   * jacl_impl#354), falling back cleanly to {@link runTemen} if the tier declines. Intended for
   * programs linked against `jaclrt_st.temen` (zero atomics/futexes/fibers → whole-program emit).
   */
  runTemenJit(
    card: Uint8Array,
    stdin?: Uint8Array,
    cacheKey?: string,
  ): Promise<{ result: RunResult; wasmTier: boolean }> {
    const run = this.coopQueue.then(() => this.runTemenJitNow(card, stdin, cacheKey));
    this.coopQueue = run.catch(() => undefined);
    return run;
  }

  private async runTemenJitNow(
    card: Uint8Array,
    stdin?: Uint8Array,
    cacheKey?: string,
  ): Promise<{ result: RunResult; wasmTier: boolean }> {
    const ex = this.ex;
    const inBytes = stdin ?? new Uint8Array(0);
    try {
      await runJitModule(ex, ex.memory, card, inBytes, cacheKey, 0);
    } catch {
      return { result: this.runTemen(card, stdin), wasmTier: false };
    }
    const status = ex.temen_status();
    const stdout = this.readCapture(ex.temen_stdout_ptr(), ex.temen_stdout_len());
    const stderr = this.readCapture(ex.temen_stderr_ptr(), ex.temen_stderr_len());
    if (status !== STATUS.OK) {
      const detail = stderr ? `${statusMessage(status)}: ${stderr}` : statusMessage(status);
      return { result: { output: stdout, error: detail, isError: true }, wasmTier: true };
    }
    return { result: { output: stdout + stderr, error: null, isError: false }, wasmTier: true };
  }

  /** Tear down the warm session and free its owned window. */
  warmClose(): void {
    this.ex.temen_warm_close();
    this.warmOpened = false;
  }
}

/**
 * The in-browser JACL **frontend**: the LLVM-free lexer+parser+codegen (`src/jacl_emit.c` +
 * `codegen/*.c`) compiled to wasm by Emscripten (`demo/temen/build_emit_wasm.sh`), exposing
 * `jacl_emit_ir(source) -> TEMEN IR text`. Loaded via a `<script src="wasm/jacl_emit.js">` tag, which
 * puts `createJaclEmit` on the global.
 */
declare global {
  function createJaclEmit(init?: {
    locateFile?: (path: string) => string;
  }): Promise<JaclEmitModule>;
}
interface JaclEmitModule {
  cwrap(name: string, ret: string, args: string[]): (...a: unknown[]) => number;
  ccall(name: string, ret: string | null, argTypes: string[], args: unknown[]): unknown;
  UTF8ToString(ptr: number): string;
  _malloc(bytes: number): number;
  _free(ptr: number): void;
  _jacl_emit_obj?: (srcPtr: number, outLenPtr: number) => number;
  HEAPU8?: Uint8Array;
  HEAPU32?: Uint32Array;
  /** Set by us: the macro-body staging callback the `jacl_temen_stage` JS-library import calls. */
  temenStageRun?: (moduleBytes: Uint8Array, argWire: Uint8Array) => Uint8Array | null;
}

/** Runs a codegen'd macro-body module on TEMEN and returns the result wire — bytes in, bytes out. */
export type MacroStageRun = (moduleBytes: Uint8Array, argWire: Uint8Array) => Uint8Array | null;

/** Frontend output: either the TEMEN IR text, or a compile diagnostic (syntax/type/codegen error). */
/** A successful compile is a binary TEMEN object from the self-hosted card or `jacl_emit_obj`, or
 *  temen-text from the fallback `jacl_emit_ir`; {@link TemenJaclRunner.linkRun} sniffs by magic. */
export type EmitResult = { ir: string | Uint8Array } | { error: string };

export class JaclFrontend {
  private readonly emitText: (src: string) => number;
  private readonly emitObj: ((src: string, outLenPtr: number) => number) | null;
  private readonly mod: JaclEmitModule;

  private constructor(mod: JaclEmitModule) {
    this.mod = mod;
    this.emitText = (src: string) => mod.cwrap("jacl_emit_ir", "number", ["string"])(src);
    this.emitObj =
      typeof mod._jacl_emit_obj === "function" && mod.HEAPU8 && mod.HEAPU32
        ? (src: string, outLenPtr: number) =>
            mod.cwrap("jacl_emit_obj", "number", ["string", "number"])(src, outLenPtr)
        : null;
  }

  /**
   * Load the AOT-compiled JACL frontend. Pass `stageRun` to make it **macro-capable**: the frontend
   * codegens each macro body to an TEMEN object and hands it to `stageRun` (which runs it on the
   * cdylib against jaclrt_staging.temeno) via the `jacl_temen_stage` bridge — so 99% of compilation runs
   * at native wasm speed and only tiny macro bodies touch TEMEN. Without it, macros error (emit-only).
   */
  static async create(stageRun?: MacroStageRun): Promise<JaclFrontend> {
    const mod = await createJaclEmit();
    if (stageRun) {
      mod.temenStageRun = stageRun;
      mod.ccall("jacl_install_temen_stage_hook", null, [], []); // arm the staging hook
    }
    return new JaclFrontend(mod);
  }

  /** Compile a single JACL source string to a binary TEMEN object (or text fallback), or return its compile diagnostic. */
  emitIr(source: string): EmitResult {
    const MARK = "%%ERROR%%\n";
    if (this.emitObj && this.mod.HEAPU8 && this.mod.HEAPU32) {
      const lenPtr = this.mod._malloc(4);
      const ptr = this.emitObj(source, lenPtr);
      const n = this.mod.HEAPU32[lenPtr >>> 2];
      this.mod._free(lenPtr);
      if (!ptr) return { error: "compiler produced no output" };
      const bytes = this.mod.HEAPU8.slice(ptr, ptr + n);
      this.mod._free(ptr);
      if (bytes.length >= MARK.length - 1) {
        const head = new TextDecoder().decode(bytes.subarray(0, MARK.length));
        if (head.startsWith("%%ERROR%%")) {
          return { error: new TextDecoder().decode(bytes).slice(MARK.length) };
        }
      }
      if (bytes.length === 0) return { error: "compiler produced no output" };
      return { ir: bytes };
    }
    const ptr = this.emitText(source);
    const out = this.mod.UTF8ToString(ptr);
    this.mod._free(ptr);
    if (out.startsWith(MARK)) return { error: out.slice(MARK.length) };
    return { ir: out };
  }
}
