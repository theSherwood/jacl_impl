//! End-to-end integration tests for `theSherwood/jacl_impl#395` (Phase 5 of `unir#860`):
//! - Linking `libunir_dd.temeno` alongside `unir_cabi.temeno` into the JACL Unir runtime
//! - Imperative `dd-*` bindings (`dd-scope`, `dd-input`, `dd-input-summary`, `dd-push`,
//!   `dd-arrange`, `dd-project`, `dd-distinct`, `dd-concat`, `dd-join`, `dd-antijoin`,
//!   `dd-iterate` with cyclic retraction, `dd-reduce`, `dd-cursor`, `dd-sink-map`,
//!   `dd-sink-pinmap`, `dd-sink-annotations`, `dd-sink-forbid`, `dd-step`, `dd-poll`, `dd-close`)
//! - Dynamic schema inspection (`dd-schema-fields`) and typed field views (`dd-row-view` -> `$row->field`)
//! - Declarative `composition`, `logic`, `query-at`, `why`, `what-if`, `solve`, and Tier-2
//!   `compile-dd-node` running on Temen's real JIT (and bytecode) engines!

use jacl_runtime_harness::{default_imports, root_image};
use temen_run::{Backend, HostCap, Outcome, RunConfig};

fn run_jacl_dd(name: &str, src: &str) -> String {
    let dir = std::env::temp_dir().join(format!("jacl_dd_test_{}", std::process::id()));
    std::fs::create_dir_all(&dir).expect("mkdir tmp");
    let path = dir.join(format!("{name}.jacl"));
    std::fs::write(&path, src).expect("write jacl test");
    let (image, log2) = root_image(&path)
        .unwrap_or_else(|e| panic!("root_image({name}) failed: {e}"));
    let _ = std::fs::remove_file(&path);

    let inst = temen_run::instantiate_with_imports(image, default_imports())
        .unwrap_or_else(|e| panic!("instantiate({name}) failed: {e:?}"));
    let config = RunConfig {
        memory_size_log2: Some(log2.max(24)),
        ..RunConfig::default()
    };
    let caps = [("stdout", HostCap::stdout())];

    let mut last_out = String::new();
    for backend in [Backend::Bytecode, Backend::Jit] {
        let res = inst
            .run_with_caps(backend, &config, &caps)
            .unwrap_or_else(|e| panic!("run({name}, {backend:?}) failed: {e:?}"));
        let out = String::from_utf8_lossy(&res.stdout).into_owned();
        let err = String::from_utf8_lossy(&res.stderr).into_owned();
        match res.outcome {
            Outcome::Returned(_) => {}
            Outcome::Exited(0) => {}
            Outcome::Exited(c) => panic!("{name} ({backend:?}) exited({c}): stdout={out:?} stderr={err:?}"),
        }
        last_out = out;
    }
    last_out
}

#[test]
fn imperative_dd_pic_operators_join_iterate_retract_reduce_pinmap_and_forbid() {
    let src = r#"
def sc [dd-scope]
assert [cap? $sc]

# 1. Fixed 16-byte edge rows `[from:u64 LE][to:u64 LE]` built from a flat struct!
struct Edge { u64 src, u64 dst }
def e1 [Edge src 1 dst 2]
def e2 [Edge src 2 dst 3]
def e3 [Edge src 3 dst 1]
def e4 [Edge src 3 dst 4]

def edges [dd-input $sc]
def edge_arr [dd-arrange $sc $edges 0 8]
def reach_spec [map "rec-key-offset" 8 "rec-key-len" 8 "include-key" 0 "left-offset" 0 "left-len" 8 "right-offset" 8 "right-len" 8 "max-iters" 32]
def reach [dd-iterate $sc $edges $edge_arr $reach_spec]
def reach_sink [dd-sink-map $sc $reach]

# Seed graph with cycle 1->2->3->1 plus 3->4.
dd-push $sc $edges $e1 1
dd-push $sc $edges $e2 1
dd-push $sc $edges $e3 1
dd-push $sc $edges $e4 1
dd-step $sc 1 1

def d1 [dd-poll $sc $reach_sink]
assert [> [vec-len $d1] 0]

# Cursor over arranged edges has 4 live entries!
def cur [dd-cursor $sc $edge_arr]
assert [== [vec-len $cur] 4]

# Incremental cycle retraction: remove 2->3; 1->4 must retract cleanly!
dd-push $sc $edges $e2 -1
dd-step $sc 2 1
def d2 [dd-poll $sc $reach_sink]
mut retracts 0
for $d2 ev {
  if [< $ev->diff 0] {
    set retracts [+ $retracts 1]
  }
}
assert [> $retracts 0]

# 2. Reduce monoid (`sum`) over `[key:u64][val:i64]` rows!
struct Kv { u64 k, i64 v }
def kv_in [dd-input $sc]
def kv_arr [dd-arrange $sc $kv_in 0 8]
def kv_sum [dd-reduce $sc $kv_arr "sum" 8]
def kv_sink [dd-sink-map $sc $kv_sum]
dd-push $sc $kv_in [Kv k 7 v 10] 1
dd-push $sc $kv_in [Kv k 7 v 25] 1
dd-step $sc 3 1
def sums [dd-poll $sc $kv_sink]
assert [== [vec-len $sums] 1]
def srow [vec-get $sums 0]
def sum_view [frame-view Kv $srow->row]
assert [== $sum_view->k 7]
assert [== $sum_view->v 35]

# 3. PinMap sink with canonical `dd-pinmap-row` packing & unpacking + `max-entries` check!
def pin_in [dd-input $sc]
def pin_sink [dd-sink-pinmap $sc $pin_in [map "max-entries" 16 "conflict" "error"]]
dd-push $sc $pin_in [dd-pinmap-row "urgent/api" 7 42] 1
dd-step $sc 4 1
def pins [dd-poll $sc $pin_sink]
assert [== [vec-len $pins] 1]
def p0 [vec-get $pins 0]
assert [== $p0->name "urgent/api"]
assert [== $p0->source 7]
assert [== $p0->counter 42]

# 4. Forbid sink + Annotation sink + Summary input stream!
def bad_in [dd-input $sc]
def forbid_sink [dd-sink-forbid $sc $bad_in "no-self-loop"]
dd-push $sc $bad_in [Edge src 9 dst 9] 1
def ann_in [dd-input $sc]
def ann_sink [dd-sink-annotations $sc $ann_in]
dd-push $sc $ann_in "err:line1" 1
def sum_in [dd-input-summary $sc [map "count" 12 "bytes" 4096 "lines" 80 "anns" 3 "w0" 5]]
def sum_sink [dd-sink-map $sc $sum_in]
dd-step $sc 5 1
def fv [dd-poll $sc $forbid_sink]
assert [== $fv->ok $false]
assert [== [vec-len $fv->violations] 1]
def anns [dd-poll $sc $ann_sink]
assert [== [vec-len $anns] 1]
def srows [dd-poll $sc $sum_sink]
assert [== [vec-len $srows] 1]

dd-close $sc
print "IMPERATIVE_DD_OK"
"#;
    let out = run_jacl_dd("imperative_dd", src);
    assert!(out.contains("IMPERATIVE_DD_OK"), "unexpected output: {out}");
}

#[test]
fn schema_fields_and_zero_copy_row_view_over_unir_schema() {
    let src = r#"
schema SummaryRow { u64 id, i64 max_prio, u64 error_anns, bool urgent }
def sch [schema-of SummaryRow]

# 1. Inspect schema metadata via `unir_schema_field_*` (`dd-schema-fields`).
def fields [dd-schema-fields $sch]
assert [== [vec-len $fields] 4]
def f0 [vec-get $fields 0]
def f1 [vec-get $fields 1]
def f2 [vec-get $fields 2]
def f3 [vec-get $fields 3]
assert [== $f0->name "id"]
assert [== $f0->kind "u64"]
assert [== $f1->name "max_prio"]
assert [== $f1->kind "i64"]
assert [== $f2->name "error_anns"]
assert [== $f3->name "urgent"]
assert [== $f3->kind "bool"]

# 2. Construct flat row bytes and read typed fields via `dd-row-view` AND schema-attached `dd-poll`!
struct SummaryFlat { u64 id, i64 max_prio, u64 error_anns, bool urgent }
def flat_row [SummaryFlat id 42 max_prio 5 error_anns 2 urgent $true]
def view [dd-row-view $flat_row $sch]
assert [== $view->id 42]
assert [== $view->max_prio 5]
assert [== $view->error_anns 2]
assert [== $view->urgent $true]

def sc [dd-scope]
def inp [dd-input $sc $sch]
def sink [dd-sink-map $sc $inp]
dd-push $sc $inp $flat_row 1
dd-step $sc 1 1
def out [dd-poll $sc $sink]
assert [== [vec-len $out] 1]
def ev [vec-get $out 0]
assert [== $ev->fields->id 42]
assert [== $ev->fields->max_prio 5]
assert [== $ev->fields->error_anns 2]
assert [== $ev->fields->urgent $true]
dd-close $sc
print "SCHEMA_VIEW_OK"
"#;
    let out = run_jacl_dd("schema_view", src);
    assert!(out.contains("SCHEMA_VIEW_OK"), "unexpected output: {out}");
}

#[test]
fn declarative_composition_logic_query_at_why_what_if_solve_and_compile_dd_node() {
    let src = r#"
# 1. Declarative `composition` with summary-tree predicates (`max_prio >= 3` OR `error_anns > 0`)!
def proj_rows [vec [vec "api" "t/api" "d/api" 7 101] [vec "docs" "t/docs" "d/docs" 7 102] [vec "billing" "t/billing" "d/billing" 7 103]]
def comp_facts [map "projects" $proj_rows]
def comp_sums [map "t/api" [map "max_prio" 4] "d/api" [map "error_anns" 0] "t/docs" [map "max_prio" 1] "d/docs" [map "error_anns" 0] "t/billing" [map "max_prio" 2] "d/billing" [map "error_anns" 3]]
def c_atom [map "kind" "atom" "rel" "projects" "args" [vec "?name" "?tasks" "?doc" "?src" "?ctr"]]
def c_st [map "kind" "summary" "target" "?tasks" "as" "?ts"]
def c_sd [map "kind" "summary" "target" "?doc" "as" "?ds"]
def c_or [map "kind" "or" "branches" [vec [map "op" ">=" "lhs" "?ts->max_prio" "rhs" 3] [map "op" ">" "lhs" "?ds->error_anns" "rhs" 0]]]
def c_rule [map "head" "urgent" "head-args" [vec "?name" "?src" "?ctr"] "body" [vec $c_atom $c_st $c_sd $c_or]]
def comp_spec [map "facts" $comp_facts "summaries" $comp_sums "rules" [vec $c_rule] "emit-pin" [map "rel" "urgent" "max-entries" 16]]

def comp [composition "workspace/urgent" $comp_spec]
assert [== $comp->ok $true]
assert [== [vec-len $comp->pins] 2]

# 2. Declarative `logic` with recursive reachability, negation, `min` aggregation, and `forbid`!
def edge_rows [vec [vec "a" "b"] [vec "b" "c"] [vec "c" "a"] [vec "c" "d"]]
def blk_rows [vec [vec "c"]]
def cost_rows [vec [vec "a" 50] [vec "a" 12] [vec "b" 30]]
def g_facts [map "edge" $edge_rows "blocked" $blk_rows "cost" $cost_rows]

def r1 [map "head" "reach" "head-args" [vec "?x" "?y"] "body" [vec [map "kind" "atom" "rel" "edge" "args" [vec "?x" "?y"]]]]
def r2 [map "head" "reach" "head-args" [vec "?x" "?z"] "body" [vec [map "kind" "atom" "rel" "edge" "args" [vec "?x" "?y"]] [map "kind" "atom" "rel" "reach" "args" [vec "?y" "?z"]]]]
def r3 [map "head" "safe_reach" "head-args" [vec "?x" "?y"] "body" [vec [map "kind" "atom" "rel" "reach" "args" [vec "?x" "?y"]] [map "kind" "not" "rel" "blocked" "args" [vec "?y"]]]]
def r4 [map "head" "self_loop" "head-args" [vec "?x"] "body" [vec [map "kind" "atom" "rel" "reach" "args" [vec "?x" "?x"]]]]
def r5 [map "head" "min_cost" "head-args" [vec "?k"] "agg" "min" "agg-var" "?c" "body" [vec [map "kind" "atom" "rel" "cost" "args" [vec "?k" "?c"]]]]
def graph_spec [map "facts" $g_facts "rules" [vec $r1 $r2 $r3 $r4 $r5] "forbid" [vec [map "name" "dependency-cycle" "rel" "self_loop"]]]

def lres [logic "build/deps" $graph_spec]
assert [== $lres->ok $false]
assert [== [vec-len $lres->violations] 1]

# 3. `query-at` over materialized logic snapshot!
def q_min [query-at $lres [map "select" [vec "?c"] "where" [vec [map "kind" "atom" "rel" "min_cost" "args" [vec "a" "?c"]]]]]
assert [== [vec-len $q_min] 1]
assert [== [vec-get [vec-get $q_min 0] 0] 12]

# 4. Lazy backward `why` over cyclic graph + negation witness!
def proofs [why $lres "safe_reach" [vec "a" "d"]]
assert [> [vec-len $proofs] 0]
def pr0 [vec-get $proofs 0]
assert [== $pr0->kind "derived"]
assert [== $pr0->rel "safe_reach"]
assert [== [vec-len $pr0->premises] 2]
def neg_prem [vec-get $pr0->premises 1]
assert [== $neg_prem->kind "negated"]
assert [== $neg_prem->rel "blocked"]
assert [== [vec-len [why $lres "safe_reach" [vec "a" "c"]]] 0]

# 5. Copy-on-write `what-if` counterfactual retraction without mutating base facts!
def wi [what-if $graph_spec [vec [map "rel" "edge" "tuple" [vec "b" "c"] "diff" -1]] "safe_reach"]
def sr_diffs [map-get $wi "safe_reach"]
assert [> [vec-len $sr_diffs] 0]
def d0 [vec-get $sr_diffs 0]
assert [== $d0->diff -1]

# 6. Tier-3 deterministic fuel-bounded CSP `solve` over `unir_dd_solve_csp`!
def svars [vec [map "name" "x" "domain" [vec 1 2 3]] [map "name" "y" "domain" [vec 1 2 3]] [map "name" "z" "domain" [vec 1 2 3]]]
def scons [vec [map "op" "all-different" "vars" [vec "x" "y" "z"]] [map "op" "lt" "a" "x" "b" "y"]]
def sobj [map "kind" "minimize" "terms" [vec [vec "x" 10] [vec "y" 5] [vec "z" 1]]]
def sbud [map "max-fuel" 10000 "max-solutions" 1 "max-nogoods" 64]
def sol [solve [map "vars" $svars "constraints" $scons "objective" $sobj "budget" $sbud]]
assert [== $sol->status "solved"]
assert [== $sol->best-objective 23]
def s0 [vec-get $sol->solutions 0]
assert [== $s0->x 1]
assert [== $s0->y 2]
assert [== $s0->z 3]

# 7. Tier-2 `compile-dd-node` lowering to standalone portable PIC descriptor!
def compiled [compile-dd-node "workspace/urgent" $comp_spec]
assert [== $compiled->tier "pic-portable"]
assert [== $compiled->kind "composition"]
assert [== [map-get $compiled->portable "__portable"] $true]

print "DECLARATIVE_DD_OK"
"#;
    let out = run_jacl_dd("declarative_dd", src);
    assert!(out.contains("DECLARATIVE_DD_OK"), "unexpected output: {out}");
}
