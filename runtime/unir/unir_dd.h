/* Unir Stage 4 PIC Differential Dataflow runtime C ABI (issue #863).
 *
 * Links `libunir_dd.temeno` alongside `unir_cabi.temeno` (compiled once per host, shared across
 * all DD vats via per-domain GOTs). Operates directly on canonical flat `unir-schema` row bytes:
 * zero-closure operators (`project`, `filter_query`, `distinct`, `concat`, `join_offsets`,
 * `leapfrog`, `antijoin`, `reduce_monoid`, `iterate_join`) plus in-vat UDF callbacks (`map_fn`,
 * `flat_map_fn`, `reduce_fn`, `iterate`), direct `Cut(Diff)` ingestion, callback/collect sinks,
 * and sorted arrangement cursors. */
#ifndef UNIR_DD_H
#define UNIR_DD_H

#include <stdint.h>

typedef struct unir_dd_scope unir_dd_scope;
typedef struct unir_dd_emitter unir_dd_emitter;
typedef struct unir_dd_cursor unir_dd_cursor;

/* Status / error codes returned by `unir_dd_*`. */
#define UNIR_DD_OK 0
#define UNIR_DD_EINVALID (-1)
#define UNIR_DD_ETOO_SMALL (-2)
#define UNIR_DD_ELIMIT (-3)
#define UNIR_DD_ENOT_FOUND (-4)
#define UNIR_DD_EEMPTY (-5)

/* Built-in fixed-width scalar monoid kinds for `unir_dd_reduce_monoid`. */
#define UNIR_DD_MONOID_SUM_I64 1u
#define UNIR_DD_MONOID_COUNT 2u
#define UNIR_DD_MONOID_MIN_I64 3u
#define UNIR_DD_MONOID_MAX_I64 4u
#define UNIR_DD_MONOID_BITOR_U64 5u
#define UNIR_DD_MONOID_BITAND_U64 6u
#define UNIR_DD_MONOID_MIN_U64 7u
#define UNIR_DD_MONOID_MAX_U64 8u

/* Byte-slice descriptor `(offset, len)` for `unir_dd_project`. */
typedef struct unir_dd_slice {
  uint32_t offset;
  uint32_t len;
} unir_dd_slice;

/* Zero-closure join assembly descriptor for `unir_dd_join_offsets`.
 * Emits `[key?][left_slice][right_slice]`. `include_key` is 0 or 1; `reserved` must be 0. */
typedef struct unir_dd_join_spec {
  uint32_t include_key;
  uint32_t left_offset;
  uint32_t left_len;
  uint32_t right_offset;
  uint32_t right_len;
  uint32_t reserved;
} unir_dd_join_spec;

/* Zero-closure bilinear recursive join descriptor for `unir_dd_iterate_join`.
 * Computes `X = seed U (X |><| edge_arr)` under `(cut, iter)` timestamps with exact retraction
 * of cycles and atomic rollback if `max_iters` is exceeded. */
typedef struct unir_dd_iterate_join_spec {
  uint32_t rec_key_offset;
  uint32_t rec_key_len;
  uint32_t include_key;
  uint32_t left_offset;
  uint32_t left_len;
  uint32_t right_offset;
  uint32_t right_len;
  uint32_t max_iters;
} unir_dd_iterate_join_spec;

/* In-vat UDF callback types. */
typedef void (*unir_dd_map_cb)(void *ctx, const uint8_t *row, uint64_t row_len, int64_t diff,
                               unir_dd_emitter *out);
typedef void (*unir_dd_reduce_cb)(void *ctx, const uint8_t *key, uint64_t key_len,
                                  const uint8_t *const *vals, const uint64_t *val_lens,
                                  const int64_t *weights, uint64_t count, unir_dd_emitter *out);
typedef void (*unir_dd_sink_cb)(void *ctx, uint64_t epoch, uint64_t seq, const uint8_t *row,
                                uint64_t row_len, int64_t diff);

/* Scope lifecycle & topological cut execution. */
unir_dd_scope *unir_dd_scope_new(void);
void unir_dd_scope_free(unir_dd_scope *scope);
int64_t unir_dd_step(unir_dd_scope *scope, uint64_t epoch, uint64_t seq);
int64_t unir_dd_stream_schema(const unir_dd_scope *scope, uint32_t stream_id, uint8_t *out_fp32);

/* Inputs (manual delta push or direct `stream_proto` `CutEdit` ingestion). */
int64_t unir_dd_input_new(unir_dd_scope *scope, const uint8_t *schema_fp32);
int64_t unir_dd_input_push(unir_dd_scope *scope, uint32_t input_id, const uint8_t *row,
                           uint64_t row_len, int64_t diff);
int64_t unir_dd_input_push_cut_diff(unir_dd_scope *scope, uint32_t input_id,
                                    const uint8_t *removed, uint64_t removed_len,
                                    const uint8_t *inserted, uint64_t inserted_len);

/* Zero-closure data-driven operators. */
int64_t unir_dd_arrange(unir_dd_scope *scope, uint32_t stream_id, uint32_t key_offset,
                        uint32_t key_len);
int64_t unir_dd_project(unir_dd_scope *scope, uint32_t stream_id, const unir_dd_slice *fields,
                        uint32_t field_count, const uint8_t *out_schema_fp32);
int64_t unir_dd_filter_query(unir_dd_scope *scope, uint32_t stream_id, const uint8_t *schema_doc,
                             uint64_t schema_len, const uint8_t *query_frame, uint64_t query_len);
int64_t unir_dd_distinct(unir_dd_scope *scope, uint32_t stream_id);
int64_t unir_dd_concat(unir_dd_scope *scope, uint32_t a, uint32_t b);
int64_t unir_dd_join_offsets(unir_dd_scope *scope, uint32_t arr_a, uint32_t arr_b,
                             const unir_dd_join_spec *spec, const uint8_t *out_schema_fp32);
int64_t unir_dd_leapfrog(unir_dd_scope *scope, const uint32_t *arr_ids, uint32_t arr_count,
                         const uint8_t *out_schema_fp32);
int64_t unir_dd_antijoin(unir_dd_scope *scope, uint32_t left_stream, uint32_t left_key_offset,
                         uint32_t left_key_len, uint32_t exclude_arr);
int64_t unir_dd_reduce_monoid(unir_dd_scope *scope, uint32_t arr_id, uint32_t monoid_kind,
                              uint32_t val_offset, const uint8_t *out_schema_fp32);

/* Imperative in-vat UDF & fixed-point iteration operators. */
void unir_dd_emit_row(unir_dd_emitter *out, const uint8_t *row, uint64_t row_len, int64_t diff);
int64_t unir_dd_map_fn(unir_dd_scope *scope, uint32_t stream_id, const uint8_t *out_schema_fp32,
                       unir_dd_map_cb cb, void *ctx);
int64_t unir_dd_flat_map_fn(unir_dd_scope *scope, uint32_t stream_id,
                            const uint8_t *out_schema_fp32, unir_dd_map_cb cb, void *ctx);
int64_t unir_dd_reduce_fn(unir_dd_scope *scope, uint32_t arr_id, const uint8_t *out_schema_fp32,
                          unir_dd_reduce_cb cb, void *ctx);
int64_t unir_dd_iterate(unir_dd_scope *scope, uint32_t seed_stream, uint32_t max_iters,
                        const uint8_t *out_schema_fp32, unir_dd_map_cb cb, void *ctx);
int64_t unir_dd_iterate_join(unir_dd_scope *scope, uint32_t seed_stream, uint32_t edge_arr,
                             const unir_dd_iterate_join_spec *spec,
                             const uint8_t *out_schema_fp32);

/* Output sinks (push callback or pull queue). */
int64_t unir_dd_sink_callback(unir_dd_scope *scope, uint32_t stream_id, unir_dd_sink_cb cb,
                              void *ctx);
int64_t unir_dd_sink_collect(unir_dd_scope *scope, uint32_t stream_id);
int64_t unir_dd_sink_poll(unir_dd_scope *scope, uint32_t stream_id, uint8_t *out_row,
                          uint64_t row_cap, int64_t *out_diff);

/* Sorted arrangement cursors. */
unir_dd_cursor *unir_dd_cursor_open(const unir_dd_scope *scope, uint32_t arr_id);
int64_t unir_dd_cursor_valid(const unir_dd_cursor *cur);
int64_t unir_dd_cursor_key(const unir_dd_cursor *cur, uint8_t *out_buf, uint64_t cap);
int64_t unir_dd_cursor_val(const unir_dd_cursor *cur, uint8_t *out_buf, uint64_t cap);
int64_t unir_dd_cursor_weight(const unir_dd_cursor *cur);
int64_t unir_dd_cursor_step(unir_dd_cursor *cur);
int64_t unir_dd_cursor_seek(unir_dd_cursor *cur, const uint8_t *key, uint64_t key_len);
void unir_dd_cursor_free(unir_dd_cursor *cur);

/* Canonical PinMap (`DIR_MAP_SCHEMA`) row pack/unpack helpers (#864). */
int64_t unir_dd_pinmap_row_pack(const uint8_t *name, uint64_t name_len, uint64_t target_src,
                                uint64_t target_ctr, uint8_t *out_buf, uint64_t cap);
int64_t unir_dd_pinmap_row_unpack(const uint8_t *row, uint64_t row_len, uint8_t *out_name,
                                  uint64_t name_cap, uint64_t *out_src, uint64_t *out_ctr);

/* Tier-3 deterministic, fuel-bounded finite-domain CSP/logic solver (#868). */
int64_t unir_dd_solve_csp(const uint8_t *problem, uint64_t problem_len, uint8_t *out_buf,
                          uint64_t out_cap);

#endif
