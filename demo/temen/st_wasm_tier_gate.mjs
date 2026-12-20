// Regression gate for the browser single-threaded wasm-tier run path (jacl_impl#354 / #345).
//
// Compiles a pure compute JACL program via jacl_compiler.temen, links it against the single-threaded
// runtime (`jaclrt_st.temen`, zero atomics/futexes/fibers), and executes it through `runJitModule`
// (cooperative wasm-tier JIT) on the wasm32 cdylib, asserting exact output parity.
//
//   node st_wasm_tier_gate.mjs <temen_browser.wasm> <jacl_compiler.temen> <jaclrt_st.temen>
import { readFileSync } from 'node:fs';
import { instantiateEngine } from '../../vendor/temen/browser/engine-imports.mjs';
import { runJitModule } from '../../vendor/temen/browser/web/wasmjit-module.js';

const [wasmPath, compPath, rtStPath] = process.argv.slice(2);
if (!wasmPath || !compPath || !rtStPath) {
  console.error('usage: node st_wasm_tier_gate.mjs <temen_browser.wasm> <jacl_compiler.temen> <jaclrt_st.temen>');
  process.exit(2);
}

const SRC =
  'proc fib {i64 n} i64 {\n' +
  '  if [<= $n 1] { $n } else { [+ [fib [- $n 1]] [fib [- $n 2]]] }\n' +
  '}\n' +
  'print [fib 20]\n';

const ex = await instantiateEngine(readFileSync(wasmPath));
const is64 = ex.temen_abi_is64() === 1;
const U = (x) => (is64 ? BigInt(x) : x);
const load = (bytes) => {
  const ptr = ex.temen_alloc(U(bytes.length));
  new Uint8Array(ex.memory.buffer).set(bytes, Number(ptr));
  return Number(ptr);
};
const cap = (pf, lf) => {
  const n = Number(lf());
  return n === 0 ? '' : new TextDecoder().decode(new Uint8Array(ex.memory.buffer, Number(pf()), n).slice());
};
const capRaw = (pf, lf) => {
  const n = Number(lf());
  return n === 0 ? new Uint8Array(0) : new Uint8Array(ex.memory.buffer, Number(pf()), n).slice();
};

const card = readFileSync(compPath);
const rtSt = readFileSync(rtStPath);
const src = new TextEncoder().encode(SRC);

// 1. Compile source via compiler-guest -> binary TEMEN object.
ex.temen_run_onramp(load(card), U(card.length), load(src), U(src.length));
let status = ex.temen_status();
const prog = capRaw(ex.temen_stdout_ptr, ex.temen_stdout_len);
if ((status !== 0 && status !== 5) || prog.length === 0) {
  console.error(`st_wasm_tier_gate: COMPILE FAILED status=${status}`);
  process.exit(1);
}

// 2. Link against jaclrt_st.temen -> encoded .temen bytes.
const libH = ex.temen_link_lib_open(load(rtSt), U(rtSt.length));
if (libH < 0) {
  console.error(`st_wasm_tier_gate: temen_link_lib_open failed status=${ex.temen_status()}`);
  process.exit(1);
}
const handles = new Uint8Array(new Int32Array([libH]).buffer);
const entry = new TextEncoder().encode('__jacl_entry');
const rc = ex.temen_link_encode_libs(
  U(load(handles)),
  U(1),
  U(load(prog)),
  U(prog.length),
  U(load(entry)),
  U(entry.length),
);
if (rc !== 0) {
  console.error(`st_wasm_tier_gate: temen_link_encode_libs failed rc=${rc} status=${ex.temen_status()}`);
  process.exit(1);
}
const linked = capRaw(ex.temen_stdout_ptr, ex.temen_stdout_len);

// 3. Execute on the cooperative wasm-tier JIT (shared=0 for plain cdylib).
const jitRes = await runJitModule(ex, ex.memory, linked, new Uint8Array(0), 'jacl-st-gate-fib20', 0);
status = ex.temen_status();
const out = cap(ex.temen_stdout_ptr, ex.temen_stdout_len);
const err = cap(ex.temen_stderr_ptr, ex.temen_stderr_len);
console.log(`st_wasm_tier_gate: status=${status} jit=${JSON.stringify(jitRes)} stdout=${JSON.stringify(out.trim())}${err ? ` stderr=${JSON.stringify(err)}` : ''}`);

if ((status !== 0 && status !== 5) || out.trim() !== '6765') {
  console.error(`FAIL: expected 6765 from single-threaded wasm-tier run, got ${JSON.stringify(out)}`);
  process.exit(1);
}
console.log('PASS');
