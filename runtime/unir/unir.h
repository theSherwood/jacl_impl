/* Unir vats and edges behind a C ABI (issues #18, #19). A C program llvm-links the
 * `unir-cabi` unit (unir_cabi.ll) before translation.
 *
 * Returns: a non-negative value on success, else one of UNIR_E*. After UNIR_EENDED, the
 * end's `*_ended` says how it ended. */
#ifndef UNIR_H
#define UNIR_H

#include <stdint.h>

/* A store in this vat, and its syncs with a home (issue #395): the unit holds unir_store.h's
 * functions too, the native static library's, and below are the edges its syncs travel over
 * here (`unir_home_*`). */
#include "unir_store.h"
#include "unir_dd.h"

typedef struct unir_vat unir_vat;
typedef struct unir_producer unir_producer;
typedef struct unir_consumer unir_consumer;
typedef struct unir_agreement unir_agreement;
typedef struct unir_service unir_service;
typedef struct unir_transcript unir_transcript;
typedef struct unir_jobs unir_jobs;
typedef struct unir_job unir_job;
typedef struct unir_notification unir_notification;
typedef struct unir_drawer unir_drawer;
typedef struct unir_surface unir_surface;
typedef struct unir_tui unir_tui;
typedef struct unir_home unir_home;
typedef struct unir_ns unir_ns;
typedef struct unir_conn unir_conn;
typedef struct unir_rpc unir_rpc;
typedef struct unir_mux unir_mux;
typedef struct unir_stream_fs unir_stream_fs;
typedef struct unir_mount_session unir_mount_session;

/* One named capability in a child's endowment. */
typedef struct unir_grant {
  const char *name;
  uint64_t name_len;
  int64_t cap;
} unir_grant;

/* The errors, UNIR_E*, are unir_store.h's (#579): its codec returns them too. */

/* `*_ended`: 0 while open; else bits 0-1 kind (1 complete, 2 cancelled, 3 severed), for a
 * sever bits 2-5 the cause (unir-wire Cause) and bit 6 the side (1 = consumer). */
#define UNIR_ENDED_COMPLETE 1u
#define UNIR_ENDED_CANCELLED 2u

/* The unit's heap, `unir_host_alloc` and `unir_host_free`, which the embedder defines, is
 * declared in `unir_store.h`: its handles, the vat's bookkeeping and the store all use it. */

/* The root vat. `map_base` and `map_end` are ignored (decision #736.1: regions are placed by
 * temen's kernel VA broker via `__vm_region_map_any`); callers may pass 0, 0. */
unir_vat *unir_vat_root(uint64_t map_base, uint64_t map_end);

/* A spawned child's vat, holding the arguments its parent passed (NULL if they are
 * malformed). Only a child may call it: a root's argument area holds the host's argv.
 * `map_base` and `map_end` are ignored (decision #736.1); callers may pass 0, 0. */
unir_vat *unir_vat_child(uint64_t map_base, uint64_t map_end);

/* Copies the vat's arguments into `buf`; returns their length, or UNIR_ETOO_SMALL. */
int64_t unir_vat_args(const unir_vat *vat, uint8_t *buf, uint64_t cap);

/* The capability the vat was endowed with under `name`, or UNIR_ENOCAP. */
int64_t unir_endowed(const unir_vat *vat, const char *name, uint64_t name_len);

/* Nanoseconds since the host's epoch on `clock`, the clock the vat was endowed with (as
 * `clock`: unir_endowed): monotonic, what a program times with and its timers and syncs run
 * on. UNIR_EINVALID if `clock` is no capability's. */
int64_t unir_clock_now(int64_t clock);

/* Fills `buf` with `len` random bytes from `entropy`, the entropy the vat was endowed with (as
 * `entropy`: unir_endowed): what a program draws its store's source (§9.3) and its own ids
 * from, since temen has no randomness of its own. 0, or UNIR_EINVALID if `entropy` is no
 * capability's. */
int64_t unir_entropy_fill(int64_t entropy, void *buf, uint64_t len);

/* Copies `len` UTF-8 bytes of plain text into the host clipboard via the write-only `clipboard`
 * capability (endowed as `clipboard`: unir_endowed; #360, decision #360.1). Paste is never a read
 * call — the host delivers pasted text per-act as `UNIR_EVENT_TEXT` to the focused surface alone.
 * Returns 0, UNIR_EINVALID, or UNIR_ESUBSTRATE. */
int64_t unir_clipboard_copy(int64_t clipboard, const uint8_t *text, uint64_t len);

/* Copies up to `cap` UTF-8 bytes of the machine's stable name into `buf` via the read-only
 * `machine` capability (endowed as `machine`: unir_endowed; #630, decision #630.1). Returns the
 * full byte length of the name (if greater than `cap`, only `cap` bytes were written),
 * UNIR_EINVALID, or UNIR_ESUBSTRATE. */
int64_t unir_machine_name(int64_t machine, uint8_t *buf, uint64_t cap);

/* Host subprocess execution via the allowlisted `exec` capability (endowed as `exec`:
 * unir_endowed; #376, #700). `argv` is `argv_len` bytes of NUL-separated UTF-8 tokens (`argv[0]`
 * the program); `stdin` is `stdin_len` input bytes. `unir_exec_start` returns a non-negative job
 * handle, UNIR_EREFUSED if `argv[0]` is outside the allowlist, UNIR_ENOCAP if not found on the
 * host, UNIR_ETOO_SMALL on memory cap, UNIR_EINVALID, or UNIR_ESUBSTRATE. */
int64_t unir_exec_start(int64_t exec, const uint8_t *argv, uint64_t argv_len, const uint8_t *stdin,
                        uint64_t stdin_len);
int64_t unir_exec_read_out(int64_t exec, int64_t job, uint8_t *buf, uint64_t cap);
int64_t unir_exec_read_err(int64_t exec, int64_t job, uint8_t *buf, uint64_t cap);
int64_t unir_exec_status(int64_t exec, int64_t job);
int64_t unir_exec_close(int64_t exec, int64_t job);

/* Endowed host directory capability (from unir_endowed; #769): relative paths only (empty means
 * the mount root; `..` and absolute paths are refused by the host). unir_mount_stat returns 1 if
 * present (writing UNIR_MOUNT_* into `*kind` and byte size into `*size` when non-NULL), 0 if
 * absent, or a negative UNIR_E*. unir_mount_list writes NUL-terminated UTF-8 entry names in byte
 * order into `buf` and returns their total byte count, UNIR_ENOCAP if absent/not a directory, or
 * UNIR_ETOO_SMALL. unir_mount_read reads a file whole into `buf` and returns its byte count,
 * UNIR_ENOCAP if absent, or UNIR_ETOO_SMALL. */
#define UNIR_MOUNT_FILE 0u
#define UNIR_MOUNT_DIR 1u
#define UNIR_MOUNT_OTHER 2u
int64_t unir_mount_stat(int64_t dir, const uint8_t *path, uint64_t path_len, uint32_t *kind,
                        uint64_t *size);
int64_t unir_mount_list(int64_t dir, const uint8_t *path, uint64_t path_len, uint8_t *buf,
                        uint64_t cap);
int64_t unir_mount_read(int64_t dir, const uint8_t *path, uint64_t path_len, uint8_t *buf,
                        uint64_t cap);

/* A fresh zeroed region of `len` bytes; returns its capability. */
int64_t unir_region_create(unir_vat *vat, uint64_t len);

/* Spawns a child running `module` (a module capability whose export 0 is a child entry) in
 * its declared window (paid from the vat's Budget, decision #505.1). It starts with `args` (at
 * most 16,208 bytes; see unir_vat_args), exactly `grants`, and `fuel`. Returns the child's
 * capability. */
int64_t unir_spawn(unir_vat *vat, int64_t module, const uint8_t *args, uint64_t args_len,
                   const unir_grant *grants, uint32_t grants_n, uint64_t fuel);

/* Like `unir_spawn`, and when `end_post >= 0` attaches that notification post capability (for
 * example `adm.end` from `unir_ns_admit`) so temen signals it when the child exits or traps
 * (#704). */
int64_t unir_spawn_watched(unir_vat *vat, int64_t module, const uint8_t *args, uint64_t args_len,
                           const unir_grant *grants, uint32_t grants_n, uint64_t fuel,
                           int64_t end_post);

/* Non-blocking probe of whether `child` has ended (returned, trapped, or been killed): returns
 * 0 while running, 1 once ended, or a negative UNIR_E* error code (#704). */
int64_t unir_poll(unir_vat *vat, int64_t child);

/* Waits for a child and returns its status; a negative status reads as an error code. A child
 * that ran out of fuel, trapped or was killed joins as UNIR_ESUBSTRATE. */
int64_t unir_join(unir_vat *vat, int64_t child);

/* Ends a child and every vat it spawned, running or blocked; one that has ended is unaffected.
 * Sever its edges with `cancelled` first, since peers learn only through their edges (unir §10),
 * then join it. Returns 0. */
int64_t unir_kill(unir_vat *vat, int64_t child);

/* The region length an edge of this geometry needs; UNIR_EGEOMETRY if invalid. */
int64_t unir_edge_len(uint32_t capacity, uint32_t slot_size);

/* The largest payload a frame of this geometry carries. */
int64_t unir_edge_max_payload(uint32_t capacity, uint32_t slot_size);

/* Maps the edge region `cap` and attaches as its producer (NULL on failure). */
unir_producer *unir_producer_open(unir_vat *vat, int64_t cap, uint32_t capacity,
                                  uint32_t slot_size);

/* End operations take no vat: they wait on and notify only their own edge's words, so
 * different ends may be used concurrently, e.g. by fibers parked in them. One end, one
 * operation at a time. A call that takes the vat reads and grows its tables, so a vat is one
 * such call at a time: a runtime whose fibers run on several threads serializes them. */

/* Writes one frame, parking while there is no credit; a negative timeout never stalls. */
int64_t unir_producer_write(unir_producer *p, uint16_t substream, const uint8_t *buf,
                            uint64_t len, int64_t timeout_ns);
int64_t unir_producer_complete(unir_producer *p);
int64_t unir_producer_sever(unir_producer *p, uint32_t cause);
uint32_t unir_producer_ended(const unir_producer *p);
/* Observes the consumer without writing and returns `unir_producer_ended`: how a producer with
 * nothing to write learns that its reader cancelled or severed (job control). */
uint32_t unir_producer_poll(unir_producer *p);
/* Arms `p` for a wait on a notification (§16, #740): 1 if it armed, 0 if credit/space or end is
 * already ready (do not wait), or an edge error. unir_producer_disarm before its next use. */
int64_t unir_producer_arm(unir_producer *p);
int64_t unir_producer_disarm(unir_producer *p);
/* Wires `p` to signal `post` (a post-only notification badge capability) when waking its consumer. */
int64_t unir_producer_wake_via(unir_producer *p, int64_t post);
void unir_producer_free(unir_producer *p);

/* Maps the edge region `cap`, attaches as its consumer, and grants the first credit. */
unir_consumer *unir_consumer_open(unir_vat *vat, int64_t cap, uint32_t capacity,
                                  uint32_t slot_size);
/* Reads the next frame into `buf`, parking while there is none; returns its length and,
 * if `substream` is not NULL, stores its substream. */
int64_t unir_consumer_read(unir_consumer *c, uint8_t *buf, uint64_t cap, int64_t timeout_ns,
                           uint16_t *substream);
/* Waits for the next frame and returns its substream without consuming it (a typed edge's
 * offer is on substream 0; see unir_consumer_accept). */
int64_t unir_consumer_next_substream(unir_consumer *c, int64_t timeout_ns);
int64_t unir_consumer_cancel(unir_consumer *c);
/* Grants no credit past what this end has read, so the producer parks once the ring is
 * full (job control's suspend, by backpressure); resume lifts that. */
int64_t unir_consumer_suspend(unir_consumer *c);
int64_t unir_consumer_resume(unir_consumer *c);
int64_t unir_consumer_sever(unir_consumer *c, uint32_t cause);
uint32_t unir_consumer_ended(const unir_consumer *c);
/* Arms `c` for a wait on a notification (§16, #740): 1 if it armed, 0 if a frame or end is
 * already ready (do not wait), or an edge error. unir_consumer_disarm before its next use. */
int64_t unir_consumer_arm(unir_consumer *c);
int64_t unir_consumer_disarm(unir_consumer *c);
/* Wires `c` to signal `post` (a post-only notification badge capability) when waking its producer. */
int64_t unir_consumer_wake_via(unir_consumer *c, int64_t post);
void unir_consumer_free(unir_consumer *c);

/* Typed edges (unir spec §3, issues #41, #43), over a schema: unir_store.h's `unir_schema`. */

/* Offers `s` as the edge's first traffic (a Hello, then the schema) and waits for the
 * consumer's answer: 0 once accepted, then entry i's messages go on substream i + 1;
 * UNIR_EREFUSED; or an edge error. */
int64_t unir_producer_offer(unir_producer *p, const unir_schema *s, int64_t timeout_ns);

/* Reads the producer's offer and answers it: accepts a writer schema that `reader` succeeds
 * or equals, else refuses (and cancels). Stores 0 or an error in `*status`. UNIR_EUNTYPED:
 * the edge carries no offer (a bytes edge), and its first frame stays unread. A malformed
 * offer severs the edge with malformed-frame (UNIR_EENDED). */
unir_agreement *unir_consumer_accept(unir_consumer *c, const unir_schema *reader,
                                     int64_t timeout_ns, int64_t *status);
/* Receives the next message on `c`: copied into the agreement's private 8-aligned buffer,
 * verified, and materialized into the reader's shape under version skew. Returns its length,
 * with its catalog entry in `*entry` and the frame in `*frame` (valid until the next call on
 * `a`). A frame that does not verify severs the edge with malformed-frame (UNIR_EENDED). */
int64_t unir_agreement_recv(unir_agreement *a, unir_consumer *c, int64_t timeout_ns,
                            uint32_t *entry, const uint8_t **frame);
void unir_agreement_free(unir_agreement *a);
/* Reads the producer's offer and agrees to it whatever its schema (issue #160): a reader that
 * knows none in advance, such as a shell forwarding a job's output. As unir_consumer_accept
 * otherwise. */
unir_agreement *unir_consumer_adopt(unir_consumer *c, int64_t timeout_ns, int64_t *status);
/* A copy of the schema `a` reads messages as (the writer's, once adopted); unir_schema_free it. */
unir_schema *unir_agreement_schema(const unir_agreement *a);
/* Marks `a` as wired from an ancestor of this vat, permitting capability fields in messages
 * received on it (decision 99; #417). Returns 0, or -1 if `a` is NULL. */
int64_t unir_agreement_from_ancestor(unir_agreement *a);

/* Notifications (unir spec §16, decision 56; issue #208, #740).
 * Reserved badges signalled by unir itself (mirroring `unir-ns`): callers minting their own
 * internal wake badges should choose bits disjoint from these. */
#define UNIR_EDGE_BADGE 0x0000000000000001ULL
#define UNIR_END_BADGE  0x4000000000000000ULL
#define UNIR_NS_BADGE   0x8000000000000000ULL

/* unir_notification_open: the notification the vat was endowed with under `name`, mapped, for the
 * vat's life; NULL if there is none. unir_notification_create: creates and maps a fresh
 * notification owned by `vat` (for vats without an endowed `n`). unir_notification_cap: `n`'s
 * capability index. unir_notification_badge: mints a post-only capability signalling `badge`
 * (nonzero) on `n`. unir_notification_wait takes the badges signalled since the last wait into
 * `*badges` (if not NULL), waiting up to `timeout_ns` (negative: as long as it takes) while there
 * are none: 0 only once the timeout has passed (unir decision #432.2). It returns 0 or
 * UNIR_ESUBSTRATE. A wait takes every badge, so a notification has one waiter at a time.
 * unir_notification_signal signals `badge` (nonzero, else UNIR_EINVALID), waking the waiter: how a
 * vat's own tasks wake the one waiting. Wait and signal take no vat, as an end's operations do
 * not: a runtime waits while its tasks use it. */
unir_notification *unir_notification_open(unir_vat *vat, const char *name, uint64_t name_len);
unir_notification *unir_notification_create(unir_vat *vat);
int64_t unir_notification_cap(const unir_notification *n);
int64_t unir_notification_badge(unir_vat *vat, const unir_notification *n, uint64_t badge);
int64_t unir_notification_wait(unir_notification *n, int64_t timeout_ns, uint64_t *badges);
int64_t unir_notification_signal(unir_notification *n, uint64_t badge);

/* Services (unir spec §13, issue #50): a session with a service vat granted as `name`, i.e.
 * `name.requests`, `name.replies` and `name.post`; granted without `name.requests`, a
 * subscription, which hears what the service writes and sends nothing (decision #282.5). The
 * service offers its schema first; this end adopts it. Values cross as the runtime's value
 * frames, `values` being the runtime's value schema (a connection schema whose entry 0 is its
 * value type), converted to and from the service's messages by structure. Stores 0 or an error
 * in `*status`. */
unir_service *unir_service_open(unir_vat *vat, const uint8_t *name, uint64_t name_len,
                                uint32_t capacity, uint32_t slot_size, const uint8_t *values,
                                uint64_t values_len, int64_t *status);
/* Sends `request` (a value frame) and waits for its reply: returns the reply's length as a
 * value frame, which unir_service_result copies out. UNIR_EMISMATCH: the request does not fit
 * the service's request type (nothing was sent); UNIR_EINVALID from a subscription. Events
 * that arrive meanwhile are kept. */
int64_t unir_service_call(unir_vat *vat, unir_service *s, const uint8_t *request, uint64_t len);
/* Sends `message`, a value frame `{name: value}`, on the catalog entry named `name`, waiting
 * for nothing: a connection that is not request and reply (a pane's `show`). 0, or
 * UNIR_EMISMATCH if it is not one entry's name and a value of its type (nothing was sent), or
 * UNIR_EINVALID from a subscription. */
int64_t unir_service_send(unir_vat *vat, unir_service *s, const uint8_t *message, uint64_t len);
/* The next event, `{name: value}`: kept, or the next to arrive, waiting for it when `wait`;
 * its length as a value frame, 0 if there is none, or an error. A session that never called
 * hears entry 1 as an event too. */
int64_t unir_service_event(unir_vat *vat, unir_service *s, uint32_t wait);
/* Arms `s` for a wait on a notification: unless an event is kept or has arrived, the service's
 * end signals the notification it was wired to on its next event. 1 if it armed, 0 if an event is
 * ready (then do not wait), or an error. unir_service_disarm it before its next use, whatever the
 * wait returned. */
int64_t unir_service_arm(unir_vat *vat, unir_service *s);
int64_t unir_service_disarm(unir_vat *vat, unir_service *s);
/* Copies the last result out; its length, or UNIR_ETOO_SMALL. */
int64_t unir_service_result(const unir_service *s, uint8_t *out, uint64_t cap);
void unir_service_close(unir_vat *vat, unir_service *s);
/* The schema of the service's entry named `name` alone: the service's types, with that entry as
 * entry 0, so a shell can show what the entry carries as a transcript block typed as the service
 * sent it (decision #282.5). NULL if there is no such entry; else unir_schema_free it. */
unir_schema *unir_service_schema(const unir_service *s, const uint8_t *name, uint64_t len);
/* Read-only reflection (#798): encodes `s`'s agreed ConnectionSchema (`types` and `substreams`)
 * as a runtime value frame of `s`'s value schema, copied into `out` if it fits `cap`. Returns
 * its length either way so callers can size a buffer and retry; negative error on failure. */
int64_t unir_service_describe(const unir_service *s, uint8_t *out, uint64_t cap);

/* A runtime's values as schemas and messages (issue #160), converted by structure as a
 * service's are; `values` is the runtime's value schema. unir_schema_from_value: the
 * connection schema the value frame `frame` describes, as the meta-schema's ConnectionSchema
 * (`types`, each a Type variant such as "text" or {"struct": {name, fields}}, and `substreams`,
 * each {name, type, profile, class}); NULL if it is not a valid one. unir_schema_describe
 * (#798): the symmetric inverse, encoding `schema`'s ConnectionSchema as a runtime value frame
 * of `values` into `out` if it fits `cap` (returns length either way). unir_value_message: the
 * value as a message of `schema`'s entry `entry`, copied to `out` if it fits `cap`; returns its
 * length either way, UNIR_EMISMATCH if it does not fit the type, or UNIR_EINVALID. */
unir_schema *unir_schema_from_value(const unir_schema *values, const uint8_t *frame,
                                    uint64_t len);
int64_t unir_schema_describe(const unir_schema *values, const unir_schema *schema, uint8_t *out,
                             uint64_t cap);
int64_t unir_value_message(const unir_schema *values, const uint8_t *frame, uint64_t len,
                           const unir_schema *schema, uint32_t entry, uint8_t *out,
                           uint64_t cap);

/* The transcript (unir spec §15, decisions 100 and 107; issue #160): a writer of the
 * transcript at ref `transcript`, with its typed line at ref `line`, committing through a
 * session with the store vat granted as `name` (its requests' ring, then its replies'). Stores
 * 0 or an error in `*status`. Blocks are named by their index, which unir_transcript_begin
 * and unir_transcript_begin_output return; changes are queued until unir_transcript_flush
 * commits them as one version, but the line is committed at once. */
unir_transcript *unir_transcript_open(unir_vat *vat, const uint8_t *name, uint64_t name_len,
                                      uint32_t requests_capacity, uint32_t requests_slot_size,
                                      uint32_t replies_capacity, uint32_t replies_slot_size,
                                      const uint8_t *transcript, uint64_t transcript_len,
                                      const uint8_t *line, uint64_t line_len, int64_t *status);
/* A syntax-highlight span for unir_transcript_line_full (#231): fg/bg are UNIR_COLOR_* and
 * style is UNIR_STYLE_* bits (same encoding as unir_cell). */
typedef struct unir_line_style {
  uint32_t start;
  uint32_t len;
  uint32_t fg;
  uint32_t bg;
  uint32_t style;
} unir_line_style;

int64_t unir_transcript_line(unir_vat *vat, unir_transcript *t, const uint8_t *text,
                             uint64_t len);
int64_t unir_transcript_line_cursor(unir_vat *vat, unir_transcript *t, const uint8_t *text,
                                    uint64_t len, uint64_t cursor);
int64_t unir_transcript_line_full(unir_vat *vat, unir_transcript *t, const uint8_t *text,
                                  uint64_t len, uint64_t cursor, const unir_line_style *styles,
                                  uint64_t styles_n, uint64_t hint_start, uint64_t hint_len,
                                  uint64_t hint_selected, const uint8_t *candidates,
                                  uint64_t candidates_len);
/* Optional right-aligned diagnostic/status overlay for unir_transcript_line_full_overlay (#798). */
typedef struct {
  const uint8_t *text;
  uint64_t len;
  uint32_t fg;
  uint32_t bg;
  uint32_t style;
} unir_line_overlay;

/* unir_transcript_line_full plus an optional right-aligned diagnostic/status overlay (#798),
 * committed atomically in the same version of the line document. Pass overlay == NULL or
 * overlay->len == 0 for none. */
int64_t unir_transcript_line_full_overlay(unir_vat *vat, unir_transcript *t, const uint8_t *text,
                                          uint64_t len, uint64_t cursor,
                                          const unir_line_style *styles, uint64_t styles_n,
                                          uint64_t hint_start, uint64_t hint_len,
                                          uint64_t hint_selected, const uint8_t *candidates,
                                          uint64_t candidates_len,
                                          const unir_line_overlay *overlay);
/* A block of job `job`'s values, messages of `schema`'s entry `entry`; live (each value
 * replacing the last) if the entry is latest-wins. */
int64_t unir_transcript_begin(unir_transcript *t, const uint8_t *command, uint64_t len,
                              uint64_t job, const unir_schema *schema, uint32_t entry);
/* A block of job `job`'s output: text in a document of its own (decision 107). */
int64_t unir_transcript_begin_output(unir_transcript *t, const uint8_t *command, uint64_t len,
                                     uint64_t job);
/* A message of the block's schema (verified; UNIR_EINVALID if it is not one). */
int64_t unir_transcript_push(unir_transcript *t, uint64_t block, const uint8_t *frame,
                             uint64_t len);
int64_t unir_transcript_write(unir_transcript *t, uint64_t block, const uint8_t *bytes,
                              uint64_t len);
/* Ends the block as its job's output edge ended: `ended` is that edge's `*_ended` word. */
int64_t unir_transcript_end(unir_transcript *t, uint64_t block, uint32_t ended);
/* Queues a right-aligned header overlay for `block` (#240), or clears it when `len == 0`.
 * `fg`/`bg` are UNIR_COLOR_* and `style` is UNIR_STYLE_* bits. */
int64_t unir_transcript_overlay(unir_transcript *t, uint64_t block, const uint8_t *text,
                                uint64_t len, uint32_t fg, uint32_t bg, uint32_t style);
int64_t unir_transcript_flush(unir_vat *vat, unir_transcript *t);
void unir_transcript_close(unir_vat *vat, unir_transcript *t);

/* A shell's session beside its transcript (issue #172; decisions 105, 106). Each spawns the image
 * granted as `module` (from unir_endowed), in its declared window (decision #505.1), with `args`,
 * and `fuel` and `memory`; an edge to it has `capacity` slots of `slot_size` bytes.
 * unir_handler_open: a handler for a file, granted the file's edge as `file` and passed the
 * surface the session set aside for handlers (`handler.show`, `handler.draw`, `handler.post`)
 * with `stdout`, and sent `text` (UTF-8) as the file; returns the handler, or an error. */
int64_t unir_handler_open(unir_vat *vat, int64_t module, const uint8_t *args, uint64_t args_len,
                          const uint8_t *text, uint64_t text_len, uint32_t capacity,
                          uint32_t slot_size, uint64_t fuel, uint64_t memory);
/* The connections a renderer knows: references (`link.usc`; a block of them is drawn
 * underlined) and a full-screen job's screen (`screen.usc`; latest-wins, so the block is live).
 * Free with unir_schema_free. */
unir_schema *unir_schema_link(void);
unir_schema *unir_schema_grid(void);

/* Full-screen jobs (unir spec §12.3, §15; decisions #236.5, #236.7, #236.9). A shell asks its
 * activator for a job's region on the jobs session its System grants it: unir_jobs_open opens
 * the one its door names `name` (`name.requests`, `name.replies`); NULL with `*status` set,
 * UNIR_ENOCAP if there is none.
 *
 * unir_job_open asks for job `id`'s region, waiting up to `timeout_ns` for the answer
 * (UNIR_EREFUSED: an id already open, or a peer that does not run; UNIR_ESTALLED: no answer),
 * then spawns the image granted as `module`, in its declared window (decision #505.1), with
 * `args`, `fuel` and `memory`, granted the region as `region` (what unir_drawer_open opens:
 * `region.lines`, `region.input`, `region.post`, and the job's notification `n`, decision
 * #505.2), the edge it reports its last screen on (`region.screen`, `region.wake`), and `grants`
 * besides; the shell keeps none of the region. The compositor shows the region over its surface
 * while the job draws, and sends it the keys typed. The legacy adapter is such a job, granted
 * the program's terminal (`pty`, and `pty.bell`, issue #259) and `stdout`.
 *
 * unir_job_next takes what came, waiting up to `timeout_ns` (negative: as long as it takes) when
 * nothing did: the length of the screen the job reported, kept for unir_job_screen (a message of
 * unir_schema_grid's entry 0, the job's block's value); 0 if none came; UNIR_EENDED once the job
 * is done; UNIR_ELOST if its region was lost, or another error, the job killed either way.
 * unir_job_arm arms the job's report and the jobs session for a wait on the shell's
 * notification (unir_notification_wait, which takes no vat, issue #208): 1 if both armed, 0 if
 * something is there to take (then do not wait); unir_job_disarm them after the wait. The job's
 * end signals the notification too, reported or not (#432), so a wait needs no timeout.
 * unir_job_kill kills it, as
 * when the pane closes under it. unir_job_close closes its region and its sessions with their
 * activators and joins it: its exit status, or UNIR_ESUBSTRATE if it was killed.
 *
 * A job is given sessions beside its region, each a unir_job_session (#374): rings asked of
 * `desk`, another jobs session its System grants the shell, whose peer is a store vat or a
 * mount, for the same id, under `scope` if it is not empty, and granted to the job as `name`:
 * `name.requests`, `name.replies` and `name.post`, what unir_service_open opens, and `name.n`,
 * the job's notification, its region's. A desk lives until its jobs close. unir_job_rescope
 * names the job's scope on a desk again, which its peer gates the session's next request by.
 * unir_scope_store_directory and unir_scope_mount_directory write the scopes a shell grants an
 * editor over a directory (decision #374.6): the store's over the refs under `prefix`
 * ("mnt/src/"), the mount's over directory `dir` ("src") and the paths under it. Each returns
 * the scope's length, or UNIR_ETOO_SMALL if `cap` is less. */
typedef struct unir_job_session {
  unir_jobs *desk;
  const char *name;
  uint64_t name_len;
  const uint8_t *scope;
  uint64_t scope_len;
} unir_job_session;
unir_jobs *unir_jobs_open(unir_vat *vat, const char *name, uint64_t name_len, int64_t *status);
void unir_jobs_close(unir_vat *vat, unir_jobs *jobs);
unir_job *unir_job_open(unir_vat *vat, unir_jobs *jobs, uint32_t id, int64_t module,
                        const uint8_t *args, uint64_t args_len, const unir_grant *grants,
                        uint64_t grants_n, const unir_job_session *sessions, uint64_t sessions_n,
                        uint64_t fuel, uint64_t memory, int64_t timeout_ns, int64_t *status);
int64_t unir_job_rescope(unir_vat *vat, unir_jobs *desk, unir_job *job, const uint8_t *scope,
                         uint64_t scope_len);
int64_t unir_scope_store_directory(const char *prefix, uint64_t len, uint8_t *out, uint64_t cap);
int64_t unir_scope_mount_directory(const char *dir, uint64_t len, uint8_t *out, uint64_t cap);
int64_t unir_job_next(unir_vat *vat, unir_jobs *jobs, unir_job *job, int64_t timeout_ns);
int64_t unir_job_arm(unir_vat *vat, unir_jobs *jobs, unir_job *job);
int64_t unir_job_disarm(unir_vat *vat, unir_jobs *jobs, unir_job *job);
int64_t unir_job_screen(const unir_job *job, uint8_t *out, uint64_t cap);
int64_t unir_job_kill(unir_vat *vat, unir_job *job);
int64_t unir_job_close(unir_vat *vat, unir_jobs *jobs, unir_job *job);

/* Regions (unir spec §15; decisions #236.1 to #236.3; issue #236): a rectangle of a screen a
 * program draws in, which a compositor composes. A program draws a frame as an array of cells in
 * its own memory, row by row, and presents it; only the lines that changed go, and the
 * compositor shows a frame once all of it has come.
 *
 * A cell: a character, its colours and its style. A zeroed cell is blank: a space, plain, in the
 * theme's colours. A control character shows as U+FFFD; a cell whose character is not a Unicode
 * scalar, whose style has another bit, or whose colour is not one, is UNIR_EINVALID. */
typedef struct unir_cell {
  uint32_t c;     /* a Unicode scalar; 0 is a space */
  uint32_t fg;    /* its colour: UNIR_COLOR_* */
  uint32_t bg;    /* the colour behind it */
  uint32_t style; /* UNIR_STYLE_* bits */
} unir_cell;

#define UNIR_COLOR_DEFAULT 0u                   /* the theme's text, or its background */
#define UNIR_COLOR_SLOT(n) (0x01000000u | (n))  /* a theme slot, n < 256; 0-15 the ANSI colours */
#define UNIR_COLOR_RGB(r, g, b) \
  (0x02000000u | (uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))
#define UNIR_STYLE_BOLD 1u
#define UNIR_STYLE_FAINT 2u
#define UNIR_STYLE_UNDERLINE 4u
#define UNIR_STYLE_REVERSE 8u

/* What a program hears: the region's size (rows, cols); a key (key, mods) while the region has
 * the focus; the focus gained (focus 1) or lost; a pointer over the region (issue #231); the
 * wheel or a trackpad scrolling over it; or a pointer leaving it. A key is a character, with
 * Ctrl (the lower-case byte) or Alt (a character) in `mods`; or a named key from UNIR_KEY_ENTER
 * on, with any of the modifier keys held in `mods` (issue #483).
 *
 * A pointer is one of several at once (`pointer`: 0 the mouse, a finger or a pen its own while
 * it touches) of a device (UNIR_DEVICE_*), at a cell (row, col) from the region's top left, with
 * the buttons it holds (UNIR_BUTTON_*: a finger's touch and a pen's tip are the primary; a long
 * press, as the host reports it, the secondary) and the modifier keys held (`mods`, UNIR_MOD_*).
 * From a press until its buttons all let go, it goes to the region the press began in: its cell
 * is outside the region once it leaves it. A scroll is at the mouse's cell, how far `down` and
 * `right` in 120ths of a notch (UNIR_NOTCH; a trackpad's come smaller), and `mods`. A pointer
 * leaving (`pointer`) went off the region, or the host took its press back, as it does a touch
 * it makes a gesture of: a press it ends lets go of nothing. */
typedef struct unir_event {
  uint32_t kind; /* UNIR_EVENT_* */
  uint32_t rows, cols;
  uint32_t key, mods;
  uint32_t focus;
  int32_t row, col;
  uint32_t buttons;
  uint32_t pointer, device;
  int32_t down, right;
  /* A surface's alone (#356, #357; unir_surface_next); zero for a region's. */
  uint32_t scale;      /* a size's: the display's, a whole number */
  uint32_t pixels;     /* a scroll's: 1 if `down` and `right` are 64ths of a pixel */
  uint32_t code;       /* a stroke's: its USB HID usage on the keyboard page, 0 if unknown */
  uint32_t state;      /* a stroke's: UNIR_STROKE_DOWN, UNIR_STROKE_REPEAT or UNIR_STROKE_UP */
  uint32_t caret;      /* a composition's: its caret's byte offset in `text` */
  const uint8_t *text; /* a stroke's, committed text's or a composition's: UTF-8, until the next call */
  uint64_t text_len;
  /* A composed event's (#573): the newest frame of the surface's, by unir_surface_frames' count,
   * that a display the compositor handed the GPU holds; when the compositor took it, and when it
   * handed the GPU that display, in nanoseconds on the clock unir_clock_now reads. */
  uint64_t frame;
  uint64_t took;
  uint64_t submitted;
} unir_event;

#define UNIR_EVENT_SIZE 1u
#define UNIR_EVENT_KEY 2u
#define UNIR_EVENT_FOCUS 3u
#define UNIR_EVENT_POINTER 4u
#define UNIR_EVENT_SCROLL 5u
#define UNIR_EVENT_LEAVE 6u
#define UNIR_EVENT_STROKE 7u  /* a surface's: a key went down, repeated or came up */
#define UNIR_EVENT_TEXT 8u    /* a surface's: text an input method committed */
#define UNIR_EVENT_COMPOSE 9u /* a surface's: text an input method is composing */
#define UNIR_EVENT_COMPOSED 10u /* a surface's: a display holding its frame went to the GPU */
#define UNIR_EVENT_EDGE_NAV 11u /* a nested child yielded focus at its edge: key=UNIR_EDGE_*, col=goal_x, mods=extend (#654) */
#define UNIR_EDGE_UP 0u
#define UNIR_EDGE_DOWN 1u
#define UNIR_EDGE_LEFT 2u
#define UNIR_EDGE_RIGHT 3u
#define UNIR_STROKE_DOWN 0u
#define UNIR_STROKE_REPEAT 1u
#define UNIR_STROKE_UP 2u
#define UNIR_DEVICE_MOUSE 0u
#define UNIR_DEVICE_TOUCH 1u
#define UNIR_DEVICE_PEN 2u
#define UNIR_BUTTON_PRIMARY 1u
#define UNIR_BUTTON_MIDDLE 2u
#define UNIR_BUTTON_SECONDARY 4u
#define UNIR_BUTTON_BACK 8u
#define UNIR_BUTTON_FORWARD 16u
#define UNIR_NOTCH 120
#define UNIR_KEY_ENTER 0x110000u
#define UNIR_KEY_TAB 0x110001u
#define UNIR_KEY_BACKSPACE 0x110002u
#define UNIR_KEY_DELETE 0x110003u
#define UNIR_KEY_ESCAPE 0x110004u
#define UNIR_KEY_UP 0x110005u
#define UNIR_KEY_DOWN 0x110006u
#define UNIR_KEY_RIGHT 0x110007u
#define UNIR_KEY_LEFT 0x110008u
#define UNIR_KEY_HOME 0x110009u
#define UNIR_KEY_END 0x11000au
#define UNIR_KEY_PAGE_UP 0x11000bu
#define UNIR_KEY_PAGE_DOWN 0x11000cu
#define UNIR_KEY_INSERT 0x11000du
#define UNIR_KEY_F1 0x11000eu /* F2 to F12 follow it */
#define UNIR_MOD_CTRL 1u
#define UNIR_MOD_ALT 2u
#define UNIR_MOD_SHIFT 4u /* named keys', pointers' and scrolls'; a character's is its case */
#define UNIR_MOD_META 8u

/* The program's end of the region it was endowed with as `name`: `name.lines` and `name.input`,
 * its edges, and `name.post`, which they signal the compositor through; and, a shell's job,
 * `name.screen`, which it reports its last frame on as it closes, and `name.wake`, which that
 * signals the shell through (decision #236.7). It offers the region's schema and accepts it
 * back. NULL with `*status` set if it could not connect. */
unir_drawer *unir_drawer_open(unir_vat *vat, const char *name, uint64_t name_len, int64_t *status);
/* Presents `rows` by `cols` cells as the region's next frame (at most 512 by 1024: the rest is
 * cut), the cursor at (cursor_row, cursor_col), hidden if either is negative or outside. It goes
 * once the frame going has, replacing any presented since; this sends what the ring has room
 * for and never waits. 0, UNIR_EINVALID for a cell that is not one (nothing is presented), or an
 * edge error. */
int64_t unir_drawer_present(unir_vat *vat, unir_drawer *d, const unir_cell *cells, uint32_t rows,
                            uint32_t cols, int32_t cursor_row, int32_t cursor_col);
/* Sends what waits to be sent, then takes the next event into `*e`: 1, 0 if none has come, or an
 * error (UNIR_EENDED once the compositor ended the region). */
int64_t unir_drawer_next(unir_vat *vat, unir_drawer *d, unir_event *e);
/* Arms the region for a wait on the program's notification (unir_notification_wait), which the
 * compositor's ends signal: 1 if it armed, 0 if an event, or room for a frame waiting to go, is
 * there (then do not wait). unir_drawer_disarm it after the wait, whatever the wait returned. */
int64_t unir_drawer_arm(unir_vat *vat, unir_drawer *d);
int64_t unir_drawer_disarm(unir_vat *vat, unir_drawer *d);
/* Ends the region: what was presented goes, waiting for room as it must, then the compositor
 * hears the end, keeping the last frame; and that frame is reported, if the region has a
 * report. */
void unir_drawer_close(unir_vat *vat, unir_drawer *d);
/* Writes UTF-8 `text` into row `row` of `cells`, `cols` a row, from column `col`, as a grid
 * writes text: a character a cell in `style` and colours `fg` on `bg`, a tab as spaces to the next
 * multiple of 8, any other control character in caret notation, cut at `cols`. Returns the column
 * after the last cell written, or UNIR_EINVALID if `text` is not UTF-8 or the style or a colour
 * is not one. */
int64_t unir_cells_write(unir_cell *cells, uint32_t cols, uint32_t row, uint32_t col,
                         const uint8_t *text, uint64_t len, uint32_t style, uint32_t fg,
                         uint32_t bg);

/* Surfaces (spec #355.4, #355.5; decisions #355.3, #355.4; issue #355): a rectangle of the display
 * a program draws in pixels, which the compositor composes on the GPU. A program builds each
 * frame, rectangles of RGBA and a display list painted over them, and presents it. It goes once
 * the frame going has, replacing any presented since that has not begun to go, so the program
 * never waits on the compositor. Its events are a region's (unir_event), in the surface's pixels:
 * a size's `cols` and `rows` are its width and height, and a pointer's or a scroll's `col` and
 * `row` its place. A new size starts the surface anew: what was drawn for the old, and a frame
 * presented for it that has not begun to go, go nowhere; draw it whole. A size's `scale` is the
 * display's (#357): how many of its own pixels each of the surface's is. A change of it comes as a
 * size, even at the same width and height.
 *
 * A surface hears keys as strokes (#356), UNIR_EVENT_STROKE: `key` is what the key means with no
 * modifier held (a character, a letter in lower case; a named key from UNIR_KEY_ENTER on; or 0, as
 * a modifier key's own), `code` its place (its USB HID usage), `state` what it did, `mods` the
 * modifier keys held, and `text` what it typed, if anything. An input method's text comes as it
 * composes (UNIR_EVENT_COMPOSE, its caret at byte `caret`; empty text ends the composition with
 * nothing committed) and as it commits (UNIR_EVENT_TEXT). A scroll with `pixels` is a trackpad's,
 * in 64ths of the surface's pixels; without, a wheel's, in 120ths of a notch.
 *
 * A display list paints in order, each command over what is before it, within the surface. Its
 * places and lengths are 26.6 fixed point, 64ths of a pixel, across and down from the surface's
 * top left. A colour is UNIR_RGBA's: red, green, blue and alpha, 8 bits each; alpha does not
 * multiply the others. A field its kind does not read is zero, or the command is UNIR_EINVALID.
 *   UNIR_FILL      the area (x, y, w, h), its corners rounded by `radius` (0 is square), in `rgba`;
 *   UNIR_SHADOW    that rounded area's shadow, blurred by `blur`, its standard deviation, in `rgba`;
 *   UNIR_GRADIENT  that rounded area, `rgba` at (from_x, from_y) and `end_rgba` at (to_x, to_y),
 *                  mixed in proportion between and each held beyond its end;
 *   UNIR_GLYPHS    a run: the `count` glyphs of the list's `glyphs` from `first`, of font `font`
 *                  with an em of `size`, in `rgba`, placed from (x, y), a point on their baseline;
 *   UNIR_CLIP      what follows draws within that rounded area, until the UNIR_UNCLIP closing it;
 *   UNIR_UNCLIP    closes the newest clip.
 * The compositor cuts off a surface whose list names a font not sent, has a run with no size, an
 * unclip with no clip open, a clip left open, or more than 64 clips open, 65,536 commands or 2^20
 * glyphs in a frame: unir_surface_next is UNIR_EENDED from then on. */
typedef struct unir_command {
  uint32_t kind; /* UNIR_FILL ... UNIR_UNCLIP */
  int32_t x, y, w, h;
  int32_t radius;
  int32_t blur;
  uint32_t rgba;
  uint32_t end_rgba;
  int32_t from_x, from_y;
  int32_t to_x, to_y;
  uint32_t font; /* < 65,536 */
  int32_t size;
  uint32_t first, count;
} unir_command;

/* A glyph of a run: its id in the run's font (< 65,536), and its place from the run's origin. */
typedef struct unir_glyph {
  uint32_t id;
  int32_t x, y;
} unir_glyph;

#define UNIR_RGBA(r, g, b, a) \
  ((uint32_t)(r) << 24 | (uint32_t)(g) << 16 | (uint32_t)(b) << 8 | (uint32_t)(a))
#define UNIR_FILL 0u
#define UNIR_SHADOW 1u
#define UNIR_GRADIENT 2u
#define UNIR_GLYPHS 3u
#define UNIR_CLIP 4u
#define UNIR_UNCLIP 5u
#define UNIR_IMAGE 6u /* at=(x,y,w,h), radius, src=(from_x,from_y,to_x,to_y), id=font (#655) */

/* The program's end of the surface it was endowed with as `name`: `name.draw` and `name.show`,
 * its edges, and `name.post`, which they signal the compositor through. It offers the surface's
 * schema and accepts it back. NULL with `*status` set if it could not connect. */
unir_surface *unir_surface_open(unir_vat *vat, const char *name, uint64_t name_len,
                                int64_t *status);
/* Sends what the ring has room for of what was presented, then takes the next event into `*e`:
 * 1, 0 if none has come, or an error (UNIR_EENDED once the compositor ended the surface). */
int64_t unir_surface_next(unir_vat *vat, unir_surface *s, unir_event *e);
/* Draws `w` by `h` pixels at (x, y) into the frame being built, cut to the surface: `rgba` is its
 * rows top to bottom, each `w` pixels of red, green, blue and alpha. 0, or UNIR_EINVALID for a
 * place or a size past 65,535. */
int64_t unir_surface_draw(unir_surface *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          const uint8_t *rgba);
/* A TrueType or OpenType font, which runs name by `id` from the next frame presented on: it goes
 * before that frame. Another under the same `id` replaces it. 0, UNIR_EINVALID for an id past
 * 65,535, or UNIR_EMALFORMED for a font past 32 MiB (the compositor cuts off a surface whose
 * fonts are not fonts, or come to more than 64 MiB). */
int64_t unir_surface_font(unir_surface *s, uint32_t id, const uint8_t *bytes, uint64_t len);
/* Registers an RGBA8 image under `id` for UNIR_IMAGE commands from the next frame presented on
 * (#655). Passing `w == 0 && h == 0 && len == 0` evicts `id` (`rgba` may be NULL). */
int64_t unir_surface_image(unir_surface *s, uint32_t id, uint32_t w, uint32_t h,
                           const uint8_t *rgba, uint64_t len);
/* Cooperatively yields focus from a nested child surface back to its parent at an edge (#654):
 * `dir` is UNIR_EDGE_UP..UNIR_EDGE_RIGHT; `extend` is 0 or 1. */
int64_t unir_surface_edge_nav(unir_vat *vat, unir_surface *s, uint32_t dir, int32_t goal_x,
                              uint32_t extend);
/* Adds `n` commands to the display list of the frame being built, which paints over its pixels
 * once presented; their runs' glyphs are from the `n_glyphs` of `glyphs`. Either array may be
 * NULL when its count is 0, as a list with no runs has no glyphs. 0, or UNIR_EINVALID for a
 * command that is not one (nothing is added). */
int64_t unir_surface_list(unir_surface *s, const unir_command *commands, uint64_t n,
                          const unir_glyph *glyphs, uint64_t n_glyphs);
/* The frame built since the last is whole: it goes once the frame going has, replacing any
 * presented since that has not begun to go. This sends what the ring has room for and never
 * waits. 0, or an edge error. */
int64_t unir_surface_present(unir_vat *vat, unir_surface *s);
/* How many frames the surface has presented: the newest one's number, which a composed event
 * (UNIR_EVENT_COMPOSED) names it by once a display holding it went to the GPU (#573). A frame
 * replaced before it went is never composed. */
uint64_t unir_surface_frames(const unir_surface *s);
/* Whether the surface hears, for each frame it presents from now on, when a display holding it
 * went to the GPU: UNIR_EVENT_COMPOSED (#573). Nonzero `on` asks; a surface hears none until it
 * does. */
void unir_surface_hear_composed(unir_surface *s, uint32_t on);
/* Arms the surface for a wait on the program's notification (unir_notification_wait), which the
 * compositor's ends signal: 1 if it armed, 0 if an event, or room for a frame waiting to go, is
 * there (then do not wait). unir_surface_disarm it after the wait, whatever the wait returned. */
int64_t unir_surface_arm(unir_vat *vat, unir_surface *s);
int64_t unir_surface_disarm(unir_vat *vat, unir_surface *s);
/* Ends the surface: what was presented goes, waiting for room as it must, then the compositor
 * hears the end, and the surface's place goes to the others. */
void unir_surface_close(unir_vat *vat, unir_surface *s);

/* The TUI library (#237): a program's frames in immediate mode, presented on the region it holds
 * as a drawer (unir_drawer_open). Each round the program gives it what the drawer heard
 * (unir_drawer_next, then unir_tui_event), begins a frame (unir_tui_begin), fills it with cells,
 * text and widgets in rectangles it cuts (unir_tui_split), and presents it on the drawer
 * (unir_tui_present), which sends only the lines that changed. A widget's data stays the
 * program's (a list's items and selection, an input's bytes); the library keeps only what is
 * transient under the widget's id: a list's scroll, an input's cursor, and which widget has the
 * focus. Tab moves the focus to the next widget in the order the frame drew them, as the next
 * frame begins; the focused widget takes the keys it knows, and the rest are the program's
 * (unir_tui_key). A click is a pointer's primary button going down and coming up on the same
 * rectangle, as a touch lets go, each of several pointers its own press; a button takes it as it
 * takes Enter, a list's item and an input's character take it too, and a click on a list or an
 * input gives it the focus (#231). The wheel and a finger scroll a list. A frame takes the keys
 * and the pointers' moves up to the next Tab, or up to a pointer's next release, which ends the
 * frame's one click; what comes after waits for the next frame (unir_tui_pending). Once running,
 * a frame allocates nothing. */
typedef struct unir_rect {
  uint32_t x, y; /* its top left: column x of row y */
  uint32_t w, h;
} unir_rect;

/* A part of a cut: `n` cells (UNIR_PART_FIXED), `n / d` of the whole (UNIR_PART_RATIO), or at
 * least `n` cells and a share of what the others leave (UNIR_PART_MIN). */
typedef struct unir_part {
  uint32_t kind;
  uint32_t n, d;
} unir_part;

#define UNIR_PART_FIXED 0u
#define UNIR_PART_RATIO 1u
#define UNIR_PART_MIN 2u

/* A program's frames, before its region has told it a size. Never NULL; unir_tui_free it. */
unir_tui *unir_tui_new(void);
void unir_tui_free(unir_tui *t);
/* Takes `*e`, an event the program's drawer heard: the region's size, which the next frame is
 * drawn at, or a key, a pointer's move, a scroll or a pointer leaving, which waits for a frame.
 * 0, or UNIR_EINVALID for an event that is not one. */
int64_t unir_tui_event(unir_tui *t, const unir_event *e);
/* 1 if keys or the pointers' moves wait for a frame, or a click moved the focus: draw one,
 * whether or not anything else came. Else 0. */
int64_t unir_tui_pending(const unir_tui *t);
/* Begins a frame at the region's size, every cell blank; its area, the whole region, in
 * `*area`. */
void unir_tui_begin(unir_tui *t, unir_rect *area);
/* Cuts `*r` into `n` rows, top to bottom (`across` 0), or columns, left to right (`across` 1), by
 * `parts`, into `out`. 0, or UNIR_EINVALID for a part that is not one or more than 16. */
int64_t unir_tui_split(const unir_rect *r, uint32_t across, const unir_part *parts, uint32_t n,
                       unir_rect *out);
/* Sets cell `col` of row `row` to `*c`, or every cell of `*r`: nothing outside the frame. 0, or
 * UNIR_EINVALID for a cell that is not one. */
int64_t unir_tui_put(unir_tui *t, uint32_t row, uint32_t col, const unir_cell *c);
int64_t unir_tui_fill(unir_tui *t, const unir_rect *r, const unir_cell *c);
/* Writes UTF-8 `text` into `*r`, a line of it a row, each cut at the rectangle's width, as
 * unir_cells_write writes text. Returns the rows written, or UNIR_EINVALID if `text` is not
 * UTF-8 or the style or a colour is not one. */
int64_t unir_tui_text(unir_tui *t, const unir_rect *r, const uint8_t *text, uint64_t len,
                      uint32_t style, uint32_t fg, uint32_t bg);
/* A list of `n` items in `*r`, a row each, item `i` the UTF-8 `items[i]` of `lens[i]` bytes,
 * item `*selected` reversed with the focus and bold without it. With the focus it takes Up, Down,
 * Page Up, Page Down, Home and End, which move `*selected`, scrolling to keep it shown. Returns 1
 * if the selection moved, 0 if not, or UNIR_EINVALID if an item is not UTF-8. */
int64_t unir_tui_list(unir_tui *t, uint32_t id, const unir_rect *r, const uint8_t *const *items,
                      const uint64_t *lens, uint32_t n, uint32_t *selected);
/* A line of text in `*r`'s first row, underlined across it: the UTF-8 `buf[..*len]`, never past
 * `cap` bytes, edited in place. With the focus it takes printable characters, inserted at its
 * cursor while they fit, and Backspace, Delete, Left, Right, Home and End, and shows the cursor.
 * What is not UTF-8 is cut. Returns 1 if the text changed, else 0. */
int64_t unir_tui_input(unir_tui *t, uint32_t id, const unir_rect *r, uint8_t *buf, uint64_t cap,
                       uint64_t *len);
/* Masked password input (#315): edits `buf[..*len]` in place, rendering every character as `•`. */
int64_t unir_tui_password(unir_tui *t, uint32_t id, const unir_rect *r, uint8_t *buf, uint64_t cap,
                          uint64_t *len);
/* A button, `[label]` in `*r`'s first row, reversed with the focus or while the pointer holds it
 * down. With the focus it takes Enter and Space, and it takes a click on it. Returns 1 if it was
 * pressed, 0 if not, or UNIR_EINVALID if `label` is not UTF-8. */
int64_t unir_tui_button(unir_tui *t, uint32_t id, const unir_rect *r, const uint8_t *label,
                        uint64_t len);
/* The frame's next key no widget took, now the program's, into `*e`: 1, or 0 once none is left.
 * Ask after the widgets that may take keys. */
int64_t unir_tui_key(unir_tui *t, unir_event *e);
/* Ends the frame and presents it on the drawer `d`, as unir_drawer_present presents cells. 0, or
 * an edge error. */
int64_t unir_tui_present(unir_vat *vat, unir_tui *t, unir_drawer *d);

/* A replica's home (issue #395): a store's syncs (unir_store.h) carry their frames over a
 * session with a store vat, which a vat opens here. unir_home_open opens the session with the
 * store vat granted to `vat` as `name` (`name.requests`, `name.replies`, `name.post`; or the one
 * its door names `name`), each ring of `capacity` slots of `slot_size` bytes: NULL with
 * `*status` set. unir_home_pull and unir_home_forward make a sync of `store` with the home, as
 * unir_sync_pull and unir_sync_forward do, over the session as it connected (a store vat grown
 * past this end is spoken to as this end knows it); one sync on a home at a time.
 * unir_home_send sends the home every frame the sync made, in order: 0, or an edge error, which
 * the sync is told (unir_sync_ended). unir_home_take gives the sync every message the home sent,
 * waiting up to `timeout_ns` (negative: as long as it takes) for the first when none has come:
 * how many, 0 if none came; or an edge error, which the sync is told. unir_home_free ends the
 * session. */
unir_home *unir_home_open(unir_vat *vat, const uint8_t *name, uint64_t name_len,
                          uint32_t capacity, uint32_t slot_size, int64_t *status);
unir_sync *unir_home_pull(unir_home *h, unir_store *store, const char *name, const char *me,
                          const char *peer, int32_t moves, uint64_t lease);
unir_sync *unir_home_forward(unir_home *h, unir_store *store, const char *name, const char *peer,
                             const char *writer, uint64_t wait);
int64_t unir_home_send(unir_vat *vat, unir_home *h, unir_sync *sync);
int64_t unir_home_take(unir_vat *vat, unir_home *h, unir_sync *sync, int64_t timeout_ns);
/* A home also carries the frames of a sync held where the session is not (#619), as a
 * deterministic core holds its replica's syncs and hands its loop their frames. The holder makes
 * the sync with the limits unir_home_limits gives (unir_sync_pull, unir_sync_forward), and the
 * loop carries its frames: unir_home_put sends one frame the sync made (unir_sync_sent): 0, or
 * an edge error. unir_home_next takes one message the home sent, for the sync (unir_sync_took),
 * waiting up to `timeout_ns` (negative: as long as it takes) when none has come: its entry
 * (UNIR_STORE_REPLY, CHANGE or FED) to `*entry` and its frame to `out`, in this end's schema
 * however far the vat's has grown, as such a sync reads only its own; its length, 0 if none
 * came, UNIR_ETOO_SMALL if `cap` is less (the message is held for the next call),
 * UNIR_EMALFORMED for one this end has no reading of (which ends the sync it was for), or an
 * edge error. Once either fails with an edge error, the holder tells the sync how the session
 * ended: unir_home_ended's word (unir_sync_ended), 0 while it is open. */
void unir_home_limits(const unir_home *h, unir_limits *limits);
int64_t unir_home_put(unir_vat *vat, unir_home *h, const uint8_t *frame, uint64_t len);
int64_t unir_home_next(unir_vat *vat, unir_home *h, uint32_t *entry, uint8_t *out, uint64_t cap,
                       int64_t timeout_ns);
uint32_t unir_home_ended(unir_home *h);
/* unir_home_arm arms the home for a wait on the program's notification, among its other ends:
 * 1 if it armed, 0 if a message the home sent is there to take (then do not wait); or an edge
 * error. unir_home_disarm it after the wait, whatever the wait returned, and take what came. */
int64_t unir_home_arm(unir_vat *vat, unir_home *h);
int64_t unir_home_disarm(unir_vat *vat, unir_home *h);
void unir_home_free(unir_vat *vat, unir_home *h);

/* Unified parent-child namespace protocol (`unir-ns`, #650): child-side `open` / downward `offer`
 * polling on `vat`'s namespace, plus parent-side `unir_ns` serving children's `open` requests and
 * pushing downward offers. */
#define UNIR_OFFER_ATTACH 1u
#define UNIR_OFFER_DETACH 2u
#define UNIR_OFFER_SETTLED 3u
#define UNIR_OFFER_SCOPE 4u
#define UNIR_OFFER_BOUND 5u
#define UNIR_OFFER_LOST 6u
#define UNIR_OFFER_CUSTOM 7u

#define UNIR_NS_DENIED 1u
#define UNIR_NS_UNKNOWN 2u
#define UNIR_NS_BUSY 3u
#define UNIR_NS_MALFORMED 4u
#define UNIR_NS_FAILED 5u

typedef struct unir_offer {
  uint32_t kind;
  uint32_t capacity;
  uint32_t slot_size;
  uint32_t job_id;
  int64_t ring;
  int64_t post;
  uint64_t slot_len;
  uint64_t payload_len;
  uint64_t caps_n;
} unir_offer;

typedef struct unir_admission {
  uint64_t kid;
  int64_t mail;
  int64_t post;
  int64_t end;
} unir_admission;

typedef struct unir_ns_req {
  uint64_t kid;
  uint32_t seq;
  uint32_t pad;
  uint64_t name_len;
  uint64_t arg_len;
} unir_ns_req;

int64_t unir_ns_open(unir_vat *vat, const uint8_t *name, uint64_t name_len, const uint8_t *arg,
                     uint64_t arg_len, int64_t *caps, uint64_t caps_cap, uint64_t *caps_n,
                     uint8_t *body, uint64_t body_cap);
int64_t unir_ns_next_offer(unir_vat *vat, unir_offer *offer, uint8_t *slot_buf, uint64_t slot_cap,
                           uint8_t *payload_buf, uint64_t payload_cap, int64_t *caps,
                           uint64_t caps_cap);
int64_t unir_ns_settle(unir_vat *vat, int64_t timeout_ns);
int64_t unir_ns_release_end(unir_vat *vat, const uint8_t *slot, uint64_t slot_len);
int64_t unir_ns_arm(unir_vat *vat);
unir_ns *unir_ns_new(unir_vat *vat, int64_t note_cap);
int64_t unir_ns_note(const unir_ns *ns);
int64_t unir_ns_admit(unir_vat *vat, unir_ns *ns, unir_admission *out);
int64_t unir_ns_register(unir_ns *ns, uint64_t kid, int64_t child_cap, int64_t wake_cap);
int64_t unir_ns_offer_attach(unir_vat *vat, unir_ns *ns, uint64_t kid, const uint8_t *slot,
                             uint64_t slot_len, int64_t ring_cap, int64_t post_cap,
                             uint32_t capacity, uint32_t slot_size, const uint8_t *tail,
                             uint64_t tail_len);
int64_t unir_ns_offer_detach(unir_vat *vat, unir_ns *ns, uint64_t kid, const uint8_t *slot,
                             uint64_t slot_len);
int64_t unir_ns_offer_settled(unir_vat *vat, unir_ns *ns, uint64_t kid);
int64_t unir_ns_offer_custom(unir_vat *vat, unir_ns *ns, uint64_t kid, const int64_t *caps,
                             uint64_t caps_n, const uint8_t *body, uint64_t body_len);
int64_t unir_ns_take_request(unir_vat *vat, unir_ns *ns, unir_ns_req *req, uint8_t *name_buf,
                             uint64_t name_cap, uint8_t *arg_buf, uint64_t arg_cap);
int64_t unir_ns_reply_grant(unir_vat *vat, unir_ns *ns, uint64_t kid, uint32_t seq,
                            const int64_t *caps, uint64_t caps_n, const uint8_t *body,
                            uint64_t body_len);
int64_t unir_ns_reply_refuse(unir_vat *vat, unir_ns *ns, uint64_t kid, uint32_t seq,
                             uint32_t status_code);
int64_t unir_ns_close_kid(unir_vat *vat, unir_ns *ns, uint64_t kid);
void unir_ns_remove_kid(unir_vat *vat, unir_ns *ns, uint64_t kid);
void unir_ns_free(unir_ns *ns);

/* Server-side and client-side typed bidirectional connections over a ring pair (#650). */
unir_conn *unir_conn_serve(unir_vat *vat, const unir_schema *schema, int64_t req_cap,
                           uint32_t req_capacity, uint32_t req_slot_size, int64_t rep_cap,
                           uint32_t rep_capacity, uint32_t rep_slot_size, int64_t post_cap,
                           int64_t timeout_ns, int64_t *status);
unir_conn *unir_conn_connect(unir_vat *vat, const unir_schema *schema, int64_t req_cap,
                             uint32_t req_capacity, uint32_t req_slot_size, int64_t rep_cap,
                             uint32_t rep_capacity, uint32_t rep_slot_size, int64_t post_cap,
                             int64_t timeout_ns, int64_t *status);
int64_t unir_conn_send(unir_vat *vat, unir_conn *c, uint32_t entry, const uint8_t *frame,
                       uint64_t len, int64_t timeout_ns);
int64_t unir_conn_recv(unir_vat *vat, unir_conn *c, int64_t timeout_ns, uint32_t *entry,
                       uint8_t *out, uint64_t cap);
int64_t unir_conn_arm(unir_vat *vat, unir_conn *c);
int64_t unir_conn_disarm(unir_vat *vat, unir_conn *c);
uint32_t unir_conn_ended(unir_conn *c);
void unir_conn_free(unir_vat *vat, unir_conn *c);

/* Typed request/reply + event-queue RPC helpers over unir_conn (#803). */
unir_rpc *unir_rpc_serve(unir_vat *vat, const unir_schema *schema, int64_t req_cap,
                         uint32_t req_capacity, uint32_t req_slot_size, int64_t rep_cap,
                         uint32_t rep_capacity, uint32_t rep_slot_size, int64_t post_cap,
                         int64_t timeout_ns, int64_t *status);
unir_rpc *unir_rpc_connect(unir_vat *vat, const unir_schema *schema, int64_t req_cap,
                           uint32_t req_capacity, uint32_t req_slot_size, int64_t rep_cap,
                           uint32_t rep_capacity, uint32_t rep_slot_size, int64_t post_cap,
                           int64_t timeout_ns, int64_t *status);
unir_rpc *unir_rpc_serve_named(unir_vat *vat, const unir_schema *schema, const uint8_t *name,
                               uint64_t name_len, uint32_t capacity, uint32_t slot_size,
                               int64_t timeout_ns, int64_t *status);
unir_rpc *unir_rpc_connect_named(unir_vat *vat, const unir_schema *schema, const uint8_t *name,
                                 uint64_t name_len, uint32_t capacity, uint32_t slot_size,
                                 int64_t timeout_ns, int64_t *status);
int64_t unir_rpc_send(unir_vat *vat, unir_rpc *r, uint32_t entry, const uint8_t *frame,
                      uint64_t len, int64_t timeout_ns);
int64_t unir_rpc_recv(unir_vat *vat, unir_rpc *r, int64_t timeout_ns, uint32_t *entry,
                      uint8_t *out, uint64_t cap);
int64_t unir_rpc_call(unir_vat *vat, unir_rpc *r, uint32_t req_entry, const uint8_t *req_frame,
                      uint64_t req_len, uint32_t rep_entry, int64_t timeout_ns, uint8_t *out,
                      uint64_t cap);
uint64_t unir_rpc_queued(const unir_rpc *r);
int64_t unir_rpc_arm(unir_vat *vat, unir_rpc *r);
int64_t unir_rpc_disarm(unir_vat *vat, unir_rpc *r);
uint32_t unir_rpc_ended(unir_rpc *r);
void unir_rpc_free(unir_vat *vat, unir_rpc *r);

/* Multiplexed streams (`MuxCore` / `MuxSession`, #651) and stream-native store sessions
 * (`stream_proto`, #651) over a single bidirectional ring pair. */
#define UNIR_MUX_INITIATOR 0u
#define UNIR_MUX_RESPONDER 1u

#define UNIR_PROFILE_ORDERED 0u
#define UNIR_PROFILE_LATEST_WINS 1u
#define UNIR_PROFILE_COORDINATED 2u
#define UNIR_PROFILE_DATAGRAM 3u

#define UNIR_MUX_DATA 1u
#define UNIR_MUX_FIN 2u
#define UNIR_MUX_FRONTIER 3u
#define UNIR_MUX_RESET 4u
#define UNIR_MUX_MARK 5u

/* UNIR_TXN_*, UNIR_READ_*, UNIR_CUT_*, unir_key_field, unir_txn_reply, unir_read_reply, and
 * unir_cut_event are declared in unir_store.h (#768). */

typedef struct unir_mux_msg {
  uint32_t kind;
  uint32_t stream_id;
  uint32_t entry;
  uint32_t cause;
  uint64_t epoch;
  uint64_t seq;
  uint64_t len;
} unir_mux_msg;

unir_mux *unir_mux_open(unir_vat *vat, uint32_t role, int64_t tx_cap, uint32_t tx_capacity,
                        uint32_t tx_slot_size, int64_t rx_cap, uint32_t rx_capacity,
                        uint32_t rx_slot_size, int64_t post_cap, int64_t *status);
int64_t unir_mux_open_stream(unir_mux *m, uint32_t profile, uint64_t recv_window);
int64_t unir_mux_accept_stream(unir_mux *m, uint32_t *profile);
int64_t unir_mux_send(unir_mux *m, uint32_t stream_id, uint32_t entry, const uint8_t *buf,
                      uint64_t len);
int64_t unir_mux_send_frontier(unir_mux *m, uint32_t stream_id, uint64_t epoch, uint64_t seq);
int64_t unir_mux_finish(unir_mux *m, uint32_t stream_id);
int64_t unir_mux_reset(unir_mux *m, uint32_t stream_id, uint32_t cause_code);
int64_t unir_mux_pump(unir_vat *vat, unir_mux *m);
int64_t unir_mux_recv(unir_mux *m, uint32_t stream_id, unir_mux_msg *msg, uint8_t *out,
                      uint64_t cap);
int64_t unir_mux_arm(unir_vat *vat, unir_mux *m);
int64_t unir_mux_disarm(unir_vat *vat, unir_mux *m);
void unir_mux_free(unir_vat *vat, unir_mux *m);

unir_stream_fs *unir_stream_fs_open(unir_vat *vat, int64_t tx_cap, uint32_t tx_capacity,
                                    uint32_t tx_slot_size, int64_t rx_cap, uint32_t rx_capacity,
                                    uint32_t rx_slot_size, int64_t post_cap, int64_t *status);
unir_stream_fs *unir_stream_fs_open_named(unir_vat *vat, const uint8_t *name, uint64_t name_len,
                                          uint32_t capacity, uint32_t slot_size, int64_t *status);
int64_t unir_stream_fs_open_txn(unir_stream_fs *f);
int64_t unir_stream_fs_open_read(unir_stream_fs *f);
int64_t unir_stream_fs_open_cut(unir_stream_fs *f, const uint8_t *ref_name, uint64_t ref_len,
                                uint32_t mode, uint32_t payload, uint32_t pin);
int64_t unir_stream_fs_create(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                              const uint8_t *ref_name, uint64_t ref_len, uint32_t kind,
                              const uint8_t *schema32, uint32_t elem_width, uint32_t flags,
                              const unir_key_field *key_fields, uint32_t key_fields_n,
                              uint32_t durable);
int64_t unir_stream_fs_txn_splice(unir_stream_fs *f, uint32_t sid, uint64_t req_id,
                                  const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                  uint64_t at, uint64_t delete_len, const uint8_t *insert,
                                  uint64_t insert_len, uint32_t durable);
int64_t unir_stream_fs_txn_splice_utf8(unir_stream_fs *f, uint32_t sid, uint64_t req_id,
                                       const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                       uint64_t at, uint64_t delete_len, const uint8_t *insert,
                                       uint64_t insert_len, uint32_t durable);
int64_t unir_stream_fs_txn_upsert(unir_stream_fs *f, uint32_t sid, uint64_t req_id,
                                  const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                  const uint8_t *row, uint64_t row_len, uint32_t durable);
int64_t unir_stream_fs_txn_remove(unir_stream_fs *f, uint32_t sid, uint64_t req_id,
                                  const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                  const uint8_t *key, uint64_t key_len, uint32_t durable);
int64_t unir_stream_fs_txn_pin_put(unir_stream_fs *f, uint32_t sid, uint64_t req_id,
                                   const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                   const uint8_t *entry_name, uint64_t entry_len,
                                   uint64_t target_source, uint64_t target_counter,
                                   uint32_t durable);
int64_t unir_stream_fs_txn_pin_puts(unir_stream_fs *f, uint32_t sid, uint64_t req_id,
                                    const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                    const uint8_t *entries, uint64_t entries_len,
                                    uint32_t durable);
int64_t unir_stream_fs_txn_splice_base(unir_stream_fs *f, uint32_t sid, uint64_t req_id,
                                       const uint8_t *ref_name, uint64_t ref_len,
                                       uint32_t basis_kind, uint64_t base_source,
                                       uint64_t base_counter, uint32_t pin, uint64_t at,
                                       uint64_t delete_len, const uint8_t *insert,
                                       uint64_t insert_len, uint32_t durable);
int64_t unir_stream_fs_txn_pin_remove(unir_stream_fs *f, uint32_t sid, uint64_t req_id,
                                      const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                      const uint8_t *entry_name, uint64_t entry_len,
                                      uint32_t durable);
int64_t unir_stream_fs_read_ref(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                const uint8_t *ref_name, uint64_t ref_len);
int64_t unir_stream_fs_read_range(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                  uint64_t version_source, uint64_t version_counter, uint32_t pin,
                                  uint64_t at, uint64_t len);
int64_t unir_stream_fs_read_text(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                 uint64_t version_source, uint64_t version_counter, uint32_t pin,
                                 uint64_t at, uint64_t len);
int64_t unir_stream_fs_scan_page(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                 uint64_t version_source, uint64_t version_counter, uint32_t pin,
                                 const uint8_t *start_key, uint64_t start_key_len, uint32_t count);
int64_t unir_stream_fs_dir_entry(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                 uint64_t version_source, uint64_t version_counter,
                                 const uint8_t *entry_name, uint64_t entry_len);
int64_t unir_stream_fs_dir_entries(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                   uint64_t version_source, uint64_t version_counter);
int64_t unir_stream_fs_refs(unir_stream_fs *f, uint32_t sid, uint64_t tag, const uint8_t *prefix,
                            uint64_t prefix_len);
int64_t unir_stream_fs_digest(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                              uint64_t version_source, uint64_t version_counter);
int64_t unir_stream_fs_version_info(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                    uint64_t version_source, uint64_t version_counter);
int64_t unir_stream_fs_annotations(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                   uint64_t version_source, uint64_t version_counter, uint32_t pin);
int64_t unir_stream_fs_txn_annotate(unir_stream_fs *f, uint32_t sid, uint64_t req_id,
                                    const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                    uint64_t start, uint64_t len, uint8_t assoc, uint64_t id,
                                    const uint8_t *payload, uint64_t payload_len, uint64_t stamp,
                                    uint32_t durable);
int64_t unir_stream_fs_flush(unir_stream_fs *f, uint32_t sid, uint64_t tag);
int64_t unir_stream_fs_history(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                               const uint8_t *ref_name, uint64_t ref_len, uint32_t limit);
int64_t unir_stream_fs_move_ref(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                const uint8_t *ref_name, uint64_t ref_len, uint32_t has_expected,
                                uint64_t expected_source, uint64_t expected_counter,
                                uint64_t to_source, uint64_t to_counter, uint32_t durable);
int64_t unir_stream_fs_merge(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                             const uint8_t *ref_name, uint64_t ref_len, uint64_t theirs_source,
                             uint64_t theirs_counter, uint32_t has_expected,
                             uint64_t expected_source, uint64_t expected_counter, uint32_t durable);
int64_t unir_stream_fs_move_log(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                const uint8_t *ref_name, uint64_t ref_len, uint32_t limit);
int64_t unir_stream_fs_create_view(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                   const uint8_t *name, uint64_t name_len, uint32_t kind,
                                   const uint8_t *sources_nul, uint64_t sources_len,
                                   const uint8_t *def, uint64_t def_len,
                                   const uint8_t *elem_schema, uint64_t elem_schema_len,
                                   const uint8_t *target_rel, uint64_t target_len);
int64_t unir_stream_fs_drop_view(unir_stream_fs *f, uint32_t sid, uint64_t tag,
                                 const uint8_t *name, uint64_t name_len);
int64_t unir_stream_fs_list_views(unir_stream_fs *f, uint32_t sid, uint64_t tag);
int64_t unir_stream_fs_shed_derived(unir_stream_fs *f, uint32_t sid, uint64_t tag);
int64_t unir_stream_fs_pump(unir_vat *vat, unir_stream_fs *f);
int64_t unir_stream_fs_recv_txn(unir_stream_fs *f, uint32_t sid, unir_txn_reply *reply);
int64_t unir_stream_fs_recv_read(unir_stream_fs *f, uint32_t sid, unir_read_reply *reply,
                                 uint8_t *out, uint64_t cap);
int64_t unir_stream_fs_recv_cut(unir_stream_fs *f, uint32_t sid, unir_cut_event *ev, uint8_t *out,
                                uint64_t cap);
int64_t unir_stream_fs_arm(unir_vat *vat, unir_stream_fs *f);
int64_t unir_stream_fs_disarm(unir_vat *vat, unir_stream_fs *f);
void unir_stream_fs_free(unir_vat *vat, unir_stream_fs *f);

/* Non-blocking host-directory mount controller client (`host_mount::Client`, #836). */
#define UNIR_MOUNT_REP_OPENED 0u
#define UNIR_MOUNT_REP_FLUSHED 1u
#define UNIR_MOUNT_REP_FAIL 2u
#define UNIR_MOUNT_FAIL_NONE 0xffu

unir_mount_session *unir_mount_session_open(unir_vat *vat, const uint8_t *name, uint64_t name_len,
                                            uint32_t capacity, uint32_t slot_size,
                                            int64_t *status);
int64_t unir_mount_session_send_open(unir_vat *vat, unir_mount_session *m, const uint8_t *path,
                                     uint64_t path_len, int64_t timeout_ns);
int64_t unir_mount_session_send_flush(unir_vat *vat, unir_mount_session *m, const uint8_t *path,
                                      uint64_t path_len, int64_t timeout_ns);
int64_t unir_mount_session_recv(unir_vat *vat, unir_mount_session *m, int64_t timeout_ns,
                                uint32_t *kind, uint32_t *fail_code);
int64_t unir_mount_session_arm(unir_vat *vat, unir_mount_session *m);
int64_t unir_mount_session_disarm(unir_vat *vat, unir_mount_session *m);
void unir_mount_session_free(unir_vat *vat, unir_mount_session *m);

#endif
