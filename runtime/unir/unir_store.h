/* The store vat's request handling, in a program's own memory (issues #375, #395): a program
 * runs the real store a frame at a time, as unir's store vat answers them over its edges; or
 * holds it as a replica of what it edits, read in place and kept in step with its home by syncs
 * whose frames the program carries. One implementation (`unir-store-cabi`), built natively as
 * `unir-store-c`'s static library, and on temen into the guest unit beside `unir.h`, which adds
 * the edges a guest's syncs travel over (`unir_home_*`). No clock, no entropy and no threads: a
 * simulation drives it deterministically, and a crash is reopening from what was flushed.
 *
 * Frames are `vat.usc`'s (unir-store-vat/vat.usc), or a typed session's: the bytes an edge
 * carries for one message, without the edge's own header. A frame given out stays valid until
 * the next call on the same store. */
#ifndef UNIR_STORE_H
#define UNIR_STORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct unir_store unir_store;

/* On temen the program defines these: the unit's heap. A translated library has no allocator of
 * its own (#445). unir_host_alloc returns NULL on failure. The unit asks for at most 16-byte
 * alignment; it serves a larger one itself, from a larger allocation. Natively, `unir-store-c`
 * brings Rust's allocator, and nothing calls them. */
void *unir_host_alloc(uint64_t size, uint64_t align);
void unir_host_free(void *ptr, uint64_t size, uint64_t align);

/* What a call that fails returns: here, and in unir.h, which includes this header. */
#define UNIR_EENDED (-1)        /* the edge has ended; nothing more moves */
#define UNIR_ESTALLED (-2)      /* the peer rang nothing within the timeout; still open */
#define UNIR_ETOO_LARGE (-3)    /* payload over the geometry's maximum; edge unaffected */
#define UNIR_ETOO_SMALL (-4)    /* the next frame does not fit the buffer; it stays unread */
#define UNIR_EGEOMETRY (-5)     /* invalid geometry, or a region too small for it */
#define UNIR_ESUBSTRATE (-6)    /* a vat operation failed */
#define UNIR_EINVALID (-7)      /* a malformed argument */
#define UNIR_ENOCAP (-8)        /* the vat was endowed with nothing under that name */
#define UNIR_EREFUSED (-9)      /* the consumer refused the offer; it cancels the edge */
#define UNIR_EUNTYPED (-10)     /* no offer: the edge's first frame is not on substream 0 */
#define UNIR_EMALFORMED (-11)   /* not a canonical message of that type */
#define UNIR_EMISMATCH (-12)    /* a value that does not fit the type it is sent as */
#define UNIR_ELOST (-13)        /* a job's region was lost with its compositor: it was killed */
#define UNIR_ENOMEM (-14)       /* caller-owned arena has insufficient remaining capacity */
#define UNIR_ECONFLICT (-15)    /* optimistic transaction conflict; staged edits preserved */
#define UNIR_EWAIT (-16)        /* read/edit waits on unfetched objects of a partial version */

/* Catalog entries: what a frame is. Requests are entry 0; a sync takes the rest from its home
 * (`unir_sync_took`), and `unir_store_owed` gives changes and fed parts. */
#define UNIR_STORE_REPLY 1
#define UNIR_STORE_CHANGE 2
#define UNIR_STORE_FED 3

/* No version, no head, or no deadline: UINT64_MAX. */
#define UNIR_STORE_NONE 0xffffffffffffffffull

/* A store whose log is in memory: empty when `len` is 0, else reopened from `log`, the bytes
 * an earlier store flushed (`unir_store_flushed`), so that a crash keeps only those. `source`
 * names the chunks this session makes, as a store vat's session does; a source the log has
 * seen is refused. NULL if the log does not open. */
unir_store *unir_store_open(uint64_t source, const uint8_t *log, size_t len);

/* Frees the store and its clients' sessions. */
void unir_store_free(unir_store *store);

/* What the store has flushed: its log up to the durable ack mark, the bytes a crash keeps.
 * Its length; `*log` points at it. Nothing once it keeps no log (`unir_store_drop_log`). */
size_t unir_store_flushed(unir_store *store, const uint8_t **log);

/* Lets go of the store's log and keeps none from now on (#577): for a replica whose home holds
 * what it writes durably (§9.13), which has nothing to reopen from, so its log would cost as
 * much memory again as the document it holds. It flushes as before, durable in memory, and
 * holds all it reads. */
void unir_store_drop_log(unir_store *store);

/* Opens a client's session: `vat.usc` when `doc` is NULL, else the typed session of the
 * document the ref named `doc` names. Its replies are at most `frame` bytes, its edge's
 * largest payload. The client's number, which a detached client's may be again; -1 if `doc`
 * names no document a typed session can serve. */
int64_t unir_store_attach(unir_store *store, const char *doc, size_t frame);

/* Ends a client's session, releasing what its feeds held. */
void unir_store_detach(unir_store *store, int64_t client);

/* Answers a client's request frame with its reply frame: 0, with `*reply` and `*len` the
 * reply's; -1 if the frame is not a request its session takes, a client bug for which the
 * vat severs its edges. */
int32_t unir_store_request(unir_store *store, int64_t client, const uint8_t *frame,
                           size_t frame_len, const uint8_t **reply, size_t *len);

/* Hands each ref the requests moved since the last call to every client that follows it, as
 * the vat does once it has gone round its clients. */
void unir_store_settle(unir_store *store);

/* The next message a client is owed: its entry (UNIR_STORE_CHANGE, a change to a ref it
 * follows; UNIR_STORE_FED, a part of a bundle it is fed), with `*frame` and `*len` the
 * message's; 0 when it is owed nothing; -1 when what its feed sends could not be read back,
 * for which the vat severs its edges. */
int32_t unir_store_owed(unir_store *store, int64_t client, const uint8_t **frame, size_t *len);

/* ---- The store's own documents, as its application edits and reads them ---- */

/* An edit of a text document, as its `kind` says (#525):
 * - UNIR_EDIT_REPLACE: `del` bytes at `at` replaced by the `len` bytes at `ins`;
 * - UNIR_EDIT_MOVE: a move (§9.3). The `del` bytes at `from` go so that they start at `at`,
 *   carrying the annotations they hold (§9.8). It inserts nothing, so `len` is 0.
 * A `kind` of 0 is a replace, so an initializer that names neither `kind` nor `from` makes one. */
typedef struct unir_edit {
  uint64_t at;
  uint64_t del;
  const uint8_t *ins;
  uint64_t len;
  uint8_t kind;
  uint64_t from;
} unir_edit;

#define UNIR_EDIT_REPLACE 0
#define UNIR_EDIT_MOVE 1

/* An annotation of a text document (§9.8): `[start, start + len)` of its text, a point if `len`
 * is 0; an id unique in the document, which a merge matches it by; what it says, `payload_len`
 * bytes at `payload`; and its edge policy, `assoc`: 0 before, 1 after, 2 grow, 3 shrink. */
typedef struct unir_annotation {
  uint64_t start;
  uint64_t len;
  uint64_t id;
  const uint8_t *payload;
  uint64_t payload_len;
  uint8_t assoc;
} unir_annotation;

/* What a commit makes of its base, in order: the `n_edits` edits at `edits`, each applying to
 * the text the ones before it left; then the annotations whose ids the `n_remove` at `remove`
 * are removed, each starting where the same place of `starts` says once the edits are applied,
 * if `starts` is not NULL (#455); then the `n_add` annotations at `add` added (#358). `stamp`
 * is the client's clock, recorded in the version as data (§1a.0). A count of 0 may come with
 * NULL. */
typedef struct unir_changes {
  const unir_edit *edits;
  uint64_t n_edits;
  const unir_annotation *add;
  uint64_t n_add;
  const uint64_t *remove;
  const uint64_t *starts;
  uint64_t n_remove;
  uint64_t stamp;
} unir_changes;

/* Failure codes written to `*version` when a write returns -1 (`unir_store_vat::fail`, #590). */
#define UNIR_STORE_FAIL_KIND 5
#define UNIR_STORE_FAIL_NOT_UTF8 9

/* What kind of document a version holds (`unir_store_kind`, #590). */
#define UNIR_STORE_KIND_BYTES 0
#define UNIR_STORE_KIND_TEXT 1
#define UNIR_STORE_KIND_TYPED 2
#define UNIR_STORE_KIND_DIRECTORY 3
#define UNIR_STORE_KIND_COMPOSITION 4

/* Commits `changes` to ref `name` as one version, from version `base` (UNIR_STORE_NONE to make
 * a bytes document). 0, with `*version` the ref's new head; 1 if the ref was not at `base`, with
 * `*version` its head (UNIR_STORE_NONE if none); -1 if the store refused it, with `*version`
 * its failure code (`unir_store_vat::fail`), or UNIR_STORE_NONE for an edge policy or an edit
 * kind that is no code. Followers hear of it at once. */
int32_t unir_store_commit(unir_store *store, const char *name, uint64_t base,
                          const unir_changes *changes, uint64_t *version);

/* As unir_store_commit, for a UTF-8 text document (#590): makes a text document when `base` is
 * UNIR_STORE_NONE, and requires `base` to be a text document otherwise. Refuses any edit that
 * would leave invalid UTF-8 with -1 and `*version` = UNIR_STORE_FAIL_NOT_UTF8, or a non-text
 * base with -1 and `*version` = UNIR_STORE_FAIL_KIND. */
int32_t unir_store_commit_text(unir_store *store, const char *name, uint64_t base,
                               const unir_changes *changes, uint64_t *version);

/* Converts document `base` on ref `name` to UTF-8 text (`utf8` == 1) or plain bytes (`utf8` == 0)
 * as a new version (#590), sharing its pieces and keeping its annotations. Returns as
 * unir_store_commit does: 0 with `*version` the new head, 1 on conflict, -1 if refused (with
 * `*version` = UNIR_STORE_FAIL_NOT_UTF8 when converting non-UTF-8 bytes to text, or
 * UNIR_STORE_NONE if `utf8` is neither 0 nor 1). */
int32_t unir_store_convert(unir_store *store, const char *name, uint64_t base, uint8_t utf8,
                           uint64_t stamp, uint64_t *version);

/* The kind of version `version` (UNIR_STORE_KIND_*, #590), or -1 if the store holds no such
 * version with its body. */
int32_t unir_store_kind(unir_store *store, uint64_t version);

/* Moves ref `name` from version `expected` (UNIR_STORE_NONE: it must not exist) to version `to`,
 * an earlier version or a later one: undo and redo (§9.5). The move is logged in the ref's move
 * log, `<name>@moves`, and a forwarder of the ref sends it to the home before the commits made
 * after it (#559): there it moves the home's ref to the same version, unless another writer has
 * written there since. Returns as unir_store_commit does: 0 with `*version` the ref's new head, 1
 * if the ref was not at `expected`, -1 if refused. */
int32_t unir_store_advance(unir_store *store, const char *name, uint64_t expected, uint64_t to,
                           uint64_t *version);

/* The head of ref `name`: 1 with `*version` set, 0 if it has none. */
int32_t unir_store_head(unir_store *store, const char *name, uint64_t *version);

/* Version `version`'s id (#604): its source then its counter, each little-endian, given where it
 * was minted and the same in every store that holds it. It names the version and proves nothing
 * of its content. 0 with `id` set; -1 if the store holds no such version. */
int32_t unir_store_id(unir_store *store, uint64_t version, uint8_t id[16]);

/* The version whose id is `id` (#593, #604), found without reading any other: 1 with `*version`
 * set, 0 if the store holds none. */
int32_t unir_store_find(unir_store *store, const uint8_t id[16], uint64_t *version);

/* Version `version`'s digest (#604): what commits to its content, as its id does not. Two
 * versions with one digest hold the same content. 0 with `digest` set; -1 if the store holds no
 * such version with its body. */
int32_t unir_store_digest(unir_store *store, uint64_t version, uint8_t digest[32]);

/* Version `version`'s parents, in order (#559): how many there are, of which up to `cap` are
 * copied to `out` (may be NULL when `cap` is 0); -1 if the store holds no such version. */
int64_t unir_store_parents(unir_store *store, uint64_t version, uint64_t *out, size_t cap);

/* Up to `cap` bytes of text document `version` from offset `at`, read in place: how many; -1
 * if `version` is no text document here, or `at` is past its end. */
int64_t unir_store_read(unir_store *store, uint64_t version, uint64_t at, uint8_t *buf,
                        size_t cap);

/* The annotations of text document `version` whose range meets `[from, to]`, in the document's
 * order, read in place: how many there are, of which up to `cap` are copied to `out`, their
 * payloads valid until the next call on the store; -1 if `version` is no text document here.
 * O(log m + k) of the document's m. */
int64_t unir_store_annotations(unir_store *store, uint64_t version, uint64_t from, uint64_t to,
                               unir_annotation *out, size_t cap);

/* What turns text document `from` (UNIR_STORE_NONE: an empty one) into text document `to`, read
 * in place (#359): the changes a commit on `from` would make to give it `to`'s text and
 * annotations, as unir_store_commit takes them, into `*changes`. Its edits each apply to the
 * text the ones before it left: replaces, with the bytes they insert, and UNIR_EDIT_MOVE moves
 * for relocated spans (#595). Then the ids of
 * `from`'s annotations that `to` holds otherwise or not at all, each with where it starts once
 * the edits are applied, in `from`'s order; then the annotations of `to` that the edits do not
 * carry there, in `to`'s order. An annotation the edits carry to where `to` holds it is in
 * neither, so a reader that applies the edits to what it holds of `from`, moving its annotations
 * over each as the store does (§9.8), needs only the rest: an undo, a redo or a pull applied in
 * place. `stamp` is `to`'s. The arrays and what they point at are the store's, valid until the
 * next call on the store; one with no items is NULL. 0; -1 if either is no text document here.
 * Between versions a few edits apart it costs about what the edits touched, not the document. */
int32_t unir_store_changes(unir_store *store, uint64_t from, uint64_t to, unir_changes *changes);

/* How many bytes text document `version` holds; -1 if it is no text document. */
int64_t unir_store_len(unir_store *store, uint64_t version);

/* Whether document versions `a` and `b` pin the same buffers, each by its table hash (#557,
 * decision #557.1): 1 if they do, so they hold the same content; 0 if not; -1 if either is no
 * document version this store holds. A text's hash commits to where its bytes were placed, so
 * two texts that read alike but were written apart are not the same. A carried commit keeps its
 * placement, so a forwarder that rebases its writer's ref onto the home's version of the commit
 * moves it to the same buffers, and a reader mirroring its content has nothing to reload. It
 * costs the hashing of what was not yet hashed, as a digest does. */
int32_t unir_store_same(unir_store *store, uint64_t a, uint64_t b);

/* Where line `line` (from 0) of text document `version` starts, found through the store's
 * line summary: 0 with `*offset` set; -1 if it has fewer lines, or is no text document. */
int32_t unir_store_line(unir_store *store, uint64_t version, uint64_t line, uint64_t *offset);

/* The line (from 0) offset `offset` of text document `version` lies on: how many line breaks
 * come before it, found through the store's line summary. 0 with `*line` set; -1 if `offset` is
 * past its end, or it is no text document. */
int32_t unir_store_line_of(unir_store *store, uint64_t version, uint64_t offset, uint64_t *line);

/* ---- Syncs with the store's home, their frames carried by the caller ---- */

/* A sync of the store with its home (decision #395.4): a puller or a forwarder, run a step at a
 * time. Its asks of the store are answered in place; its asks of the home are frames the
 * caller carries to the home and back, however it reaches it. It reads no clock: each step is
 * given the time. Between steps it is data: `unir_sync_print` shows all of it. */
typedef struct unir_sync unir_sync;

/* The limits of a sync's session with the home: its request edge's largest payload and
 * capacity, and its reply edge's largest payload. */
typedef struct unir_limits {
  uint64_t requests;
  uint64_t window;
  uint64_t replies;
} unir_limits;

/* How a puller moves its ref to what the home feeds it: merging it in, as one of two peers
 * does; rebasing this store's own commits onto it, as a writer does, which a forwarder sends
 * the home (#187); or along with the home, as a reader of a ref it never writes does. Or'ed in,
 * UNIR_SYNC_ONCE: it asks the home to flush, so that what it pulls is durable there, then ends
 * once it holds what the home's ref held, at once if that had no head, as an editor opening a
 * document pulls it (#442). It flushes this store before it ends, so that what it pulled is
 * durable here too, and the editor's first commit flushes only itself (#575). */
#define UNIR_SYNC_MERGE 0
#define UNIR_SYNC_REBASE 1
#define UNIR_SYNC_WITH_HOME 2
#define UNIR_SYNC_ONCE 4

/* A puller of ref `name` from the home: fed it as it moves, and moving the ref here to it as
 * `moves` says. `me` and `peer` name this store and the home, the same two on both sides; it
 * keeps a lease at the home of `lease` ns, renewed at half that. NULL if a name is not UTF-8,
 * or `moves` is neither. */
unir_sync *unir_sync_pull(unir_store *store, const char *name, const char *me,
                          const char *peer, int32_t moves, uint64_t lease,
                          const unir_limits *limits);

/* A forwarder of ref `name`'s own commits to the home, named `peer` (#187): each goes as
 * `writer`'s transaction, one at a time and in order, once its puller (UNIR_SYNC_REBASE) has
 * landed the home's version holding the one before; it waits at most `wait` ns for each commit.
 * The home replies once its outcome is durable there, and one sent again gets the outcome it
 * had. `writer` names one monotone sequence of its store's version numbers: a store opened
 * without a log starts numbering from 0 again and must use a fresh `writer` name on each open,
 * or the home refuses a mismatched request under a kept seq (#563). A ref the home has no head
 * of it makes this store's head, durably (#442). NULL if a name is not UTF-8. A puller
 * (UNIR_SYNC_REBASE) or a forwarder whose store's own commits share nothing with the home's ref
 * stops: UNIR_SYNC_APART (#552). */
unir_sync *unir_sync_forward(unir_store *store, const char *name, const char *peer,
                             const char *writer, uint64_t wait, const unir_limits *limits);

/* What a step left a sync doing. */
#define UNIR_SYNC_DONE 0 /* it ended */
#define UNIR_SYNC_HOME 1 /* it waits for a message from the home */
#define UNIR_SYNC_HERE 2 /* it waits for an edit to the store */
/* It stopped, carrying nothing: the home's ref holds a history this store's own commits share
 * nothing with, as when another made the ref there while this store made its own (#552). It
 * stopped as one told to stop does, so another sync may take its session. The home's head is
 * landed here as ref `name@peer`. Which document to keep is the caller's: to take the home's,
 * move `name` to that head (unir_store_advance) and sync again. */
#define UNIR_SYNC_APART 3

/* Steps a sync of `store` at time `now`, in ns on the caller's clock, telling it to stop if
 * `stop`: until it ends or waits. Then send the home every frame it made (`unir_sync_sent`),
 * and step it again once a message comes from the home (`unir_sync_took`), once the store is
 * edited, or once the clock reaches `*until` (UNIR_STORE_NONE: it waits for good). Returns
 * UNIR_SYNC_*; -1 if it failed, which `unir_sync_print` says. */
int32_t unir_sync_step(unir_store *store, unir_sync *sync, uint64_t now, int32_t stop,
                       uint64_t *until);

/* The next frame to send the home, in the order made: 1 with `*frame` and `*len` set, valid
 * until the next call on the sync; 0 when there is none. */
int32_t unir_sync_sent(unir_sync *sync, const uint8_t **frame, size_t *len);

/* Gives a sync a message from the home, in the order the home sent it: its catalog entry
 * (UNIR_STORE_REPLY, UNIR_STORE_CHANGE or UNIR_STORE_FED) and frame. */
void unir_sync_took(unir_sync *sync, uint32_t entry, const uint8_t *frame, size_t len);

/* Tells a sync its edges with the home ended: `ended` is unir.h's `*_ended` word (bits 0-1
 * the kind, 1 complete, 2 cancelled, 3 severed; for a sever, bits 2-5 the cause and bit 6 the
 * side, 1 the consumer). Once the messages that came are taken, its session with the home
 * fails with it, as one over those edges would. */
#define UNIR_SYNC_ENDED_COMPLETE 1u
void unir_sync_ended(unir_sync *sync, uint32_t ended);

/* What a forwarder has made durable at its home: 1 with `*version` the version here it last made
 * the home's ref hold, the home's version holding its last transaction committed, the version its
 * last move moved the ref to, or this store's own head where it made the ref there: what survives
 * a crash of this store, with the versions before it; 0 if it has made none durable; -1 for a
 * puller. */
int32_t unir_sync_published(const unir_sync *sync, uint64_t *version);

/* The sync as text, all of its state: its length, of which up to `cap` bytes are copied to
 * `buf`. Two syncs with the same text are the same. */
size_t unir_sync_print(const unir_sync *sync, char *buf, size_t cap);

/* Frees a sync of `store`: its session there ends. */
void unir_sync_free(unir_store *store, unir_sync *sync);

/* Messages (unir spec §3, #579): a connection schema and its codec, which verifies a message and
 * writes one. The codec is the store's own, natively and on temen. A schema is a connection
 * schema's canonical encoding, as unir-schemac emits it (`<name>_schema`). */
typedef struct unir_schema unir_schema;

/* `len` bytes at `at`: a tail of a message a program lays out for unir_schema_encode, which the
 * message's slots name by its number. `at` may be NULL when `len` is 0. */
typedef struct unir_piece {
  const void *at;
  uint64_t len;
} unir_piece;

/* NULL if `bytes` is malformed, or no valid schema. */
unir_schema *unir_schema_new(const uint8_t *bytes, uint64_t len);

/* A single-entry schema (entry 0) wrapping the element type `SchemaDocument` `t` describes
 * (unir spec §9.7, #768), by which a client encodes and verifies canonical element frames for
 * `stream_proto` typed `Seq` and `Map` operations. `t` is a root type's schema document, as
 * unir-schemac emits it without `--connection`. NULL if `t` is no schema document, or a type no
 * typed document can carry. */
unir_schema *unir_schema_doc(const uint8_t *t, uint64_t len);

void unir_schema_free(unir_schema *s);

/* 0 if `frame` is the canonical encoding of a message of catalog entry `entry`, else
 * UNIR_EMALFORMED (UNIR_EINVALID: no such entry). Verify only memory no peer can write. */
int64_t unir_schema_verify(const unir_schema *s, uint32_t entry, const uint8_t *frame,
                           uint64_t len);

/* Encodes the message of catalog entry `entry` that the program lays out in its own memory.
 * Returns its canonical frame's length, and copies the frame to `out` when it fits `cap` bytes:
 * a program with too little room calls again with as much as it returned.
 * - `head` is the message's head, `head_len` bytes, as its struct in the generated header.
 * - Each slot (`unir_slot`) holds a piece's number in `off` and its count in `len`: `len`
 *   bytes, or elements back to back at their head's size, in `pieces[off]`. An element's own
 *   slots name pieces in turn, and each piece is one slot's. A slot of count 0 is empty.
 * - Padding is never read, so it may hold anything, and a head need hold only what its value's
 *   fields occupy: a sum's struct generated for another element type serves.
 * UNIR_EMALFORMED if they lay out no such message: a slot naming no piece, a piece of the
 * wrong length or named twice, a bool, tag or presence byte out of range, text that is not
 * UTF-8, or nesting too deep. UNIR_ETOO_LARGE past 4 GiB; UNIR_EINVALID: no such entry. */
int64_t unir_schema_encode(const unir_schema *s, uint32_t entry, const void *head,
                           uint64_t head_len, const unir_piece *pieces, uint64_t n,
                           uint8_t *out, uint64_t cap);

/* Dynamic schema field inspection and zero-copy canonical frame field access (#865). */
typedef struct unir_schema_field_info {
  uint32_t field_idx;
  uint32_t type_idx;
  uint32_t byte_offset;
  uint32_t byte_len;
  uint8_t kind_tag;
  uint8_t is_slot;
  uint8_t pad0;
  uint8_t pad1;
  uint32_t name_len;
} unir_schema_field_info;

typedef struct unir_field_slice {
  uint32_t offset;
  uint32_t len;
  uint8_t kind_tag;
  uint8_t is_slot;
  uint8_t pad0;
  uint8_t pad1;
} unir_field_slice;

int64_t unir_schema_field_count(const unir_schema *s, uint32_t entry);
int64_t unir_schema_field_info_at(const unir_schema *s, uint32_t entry, uint32_t field_idx,
                                  unir_schema_field_info *out, uint8_t *name_out,
                                  uint64_t name_cap);
int64_t unir_schema_field_find(const unir_schema *s, uint32_t entry, const uint8_t *name,
                               uint64_t name_len, unir_schema_field_info *out);
int64_t unir_schema_field_slice(const unir_schema *s, uint32_t entry, uint32_t field_idx,
                                const uint8_t *frame, uint64_t frame_len,
                                unir_field_slice *out);
int64_t unir_schema_field_u64(const unir_schema *s, uint32_t entry, uint32_t field_idx,
                              const uint8_t *frame, uint64_t frame_len, uint64_t *out);
int64_t unir_schema_field_i64(const unir_schema *s, uint32_t entry, uint32_t field_idx,
                              const uint8_t *frame, uint64_t frame_len, int64_t *out);

/* ---- Strided batch & caller-owned output arena C99 ABI (#634) ----
 * Every batch call takes one zero-defaulted parameter struct (`{0}` in C99), supports byte strides
 * per argument (`0` broadcasts a single scalar across all `tasks` for zero-repack AoS/SoA), and
 * writes variable-length outputs (row bytes, Arrow-style u32 offset tapes, validity bitmaps) into
 * the caller's `unir_arena_t`, returning UNIR_ENOMEM without mutating `arena->len` on overflow. */
typedef struct unir_arena_t {
  uint8_t *base;
  uint64_t cap;
  uint64_t len;
} unir_arena_t;

typedef struct unir_batch_read_t {
  unir_store *store;
  unir_arena_t *arena;
  uint64_t tasks;
  const char *const *refs;
  uint64_t refs_stride;
  const uint32_t *pins;
  uint64_t pins_stride;
  const uint8_t *const *keys;
  uint64_t keys_stride;
  const uint32_t *key_lens;
  uint64_t key_lens_stride;
  uint32_t **out_offsets;
  uint8_t **out_found;
  uint8_t **out_values;
  uint64_t *out_values_len;
} unir_batch_read_t;

typedef struct unir_batch_write_t {
  unir_store *store;
  const char *ref_name;
  const uint8_t *schema_id;
  uint32_t row_width;
  uint32_t pin;
  uint64_t tasks;
  const uint8_t *const *rows;
  uint64_t rows_stride;
  const uint32_t *row_lens;
  uint64_t row_lens_stride;
  uint8_t watch_none;
  uint8_t ack_durable;
  uint64_t *out_version_source;
  uint64_t *out_version_counter;
} unir_batch_write_t;

typedef struct unir_batch_scan_t {
  unir_store *store;
  unir_arena_t *arena;
  const char *ref_name;
  uint32_t pin;
  const uint8_t *start_key;
  uint32_t start_key_len;
  uint32_t count;
  uint32_t *out_count;
  uint8_t *out_more;
  uint32_t **out_offsets;
  uint8_t **out_values;
  uint8_t **out_next_key;
  uint32_t *out_next_key_len;
} unir_batch_scan_t;

typedef struct unir_batch_sample_t {
  unir_store *store;
  unir_arena_t *arena;
  const char *ref_name;
  uint32_t pin;
  uint32_t k;
  uint64_t seed;
  uint32_t *out_count;
  uint64_t **out_indices;
  uint32_t **out_offsets;
  uint8_t **out_values;
} unir_batch_sample_t;

typedef struct unir_batch_gather_t {
  unir_store *store;
  unir_arena_t *arena;
  const char *ref_name;
  uint32_t pin;
  uint64_t start;
  uint32_t count;
  uint32_t col_offset;
  uint32_t col_width;
  uint32_t *out_count;
  uint8_t **out_values;
  uint64_t **out_validity;
} unir_batch_gather_t;

int32_t unir_batch_read(const unir_batch_read_t *req);
int32_t unir_batch_write(const unir_batch_write_t *req);
int32_t unir_batch_scan(const unir_batch_scan_t *req);
int32_t unir_batch_sample(const unir_batch_sample_t *req);
int32_t unir_batch_gather(const unir_batch_gather_t *req);

/* ---- Stage 2 composable unir-fs primitives C99 ABI (#653, #634) ----
 * DirMap, MultiGraph, LayeredDoc, HostFsProjection, and multi-ref StagedTxn.
 * Variable-length outputs are carved out of the caller-owned `unir_arena_t`, returning
 * UNIR_ENOMEM without mutating `arena->len` on insufficient capacity. */

typedef struct unir_dir_list_t {
  unir_store *store;
  unir_arena_t *arena;
  const char *ref_name;
  const uint8_t *start_name;
  uint32_t start_name_len;
  uint32_t count;
  uint32_t *out_count;
  uint8_t *out_more;
  uint32_t **out_name_offsets;
  uint8_t **out_names;
  uint64_t **out_sources;
  uint64_t **out_counters;
  uint8_t **out_next_name;
  uint32_t *out_next_name_len;
} unir_dir_list_t;

int32_t unir_dir_put(unir_store *store, const char *ref_name, const uint8_t *name,
                     uint32_t name_len, uint64_t target_source, uint64_t target_counter,
                     uint64_t *out_source, uint64_t *out_counter);
int32_t unir_dir_remove(unir_store *store, const char *ref_name, const uint8_t *name,
                        uint32_t name_len, uint8_t *out_removed, uint64_t *out_source,
                        uint64_t *out_counter);
int32_t unir_dir_get(unir_store *store, const char *ref_name, const uint8_t *name,
                     uint32_t name_len, uint8_t *out_found, uint64_t *out_source,
                     uint64_t *out_counter);
int32_t unir_dir_list(const unir_dir_list_t *req);

typedef struct unir_graph_edges_t {
  unir_store *store;
  unir_arena_t *arena;
  const char *ref_name;
  uint64_t vertex;
  uint8_t incoming;
  uint32_t *out_count;
  uint64_t **out_srcs;
  uint64_t **out_dsts;
  uint64_t **out_edge_ids;
  uint32_t **out_payload_offsets;
  uint8_t **out_payloads;
} unir_graph_edges_t;

int32_t unir_graph_put_edge(unir_store *store, const char *ref_name, uint64_t src, uint64_t dst,
                            uint64_t edge_id, const uint8_t *payload, uint32_t payload_len,
                            uint64_t *out_source, uint64_t *out_counter);
int32_t unir_graph_remove_edge(unir_store *store, const char *ref_name, uint64_t src, uint64_t dst,
                               uint64_t edge_id, uint8_t *out_removed, uint64_t *out_source,
                               uint64_t *out_counter);
int32_t unir_graph_edges(const unir_graph_edges_t *req);

typedef struct unir_layered_commit_t {
  unir_store *store;
  const char *ref_name;
  const unir_edit *edits;
  uint64_t n_edits;
  const char *layer;
  const unir_annotation *add;
  uint64_t n_add;
  const uint64_t *remove;
  uint64_t n_remove;
  uint64_t stamp;
  uint64_t *out_version;
  uint64_t *out_source;
  uint64_t *out_counter;
} unir_layered_commit_t;

typedef struct unir_layered_anns_t {
  unir_store *store;
  unir_arena_t *arena;
  const char *ref_name;
  const char *layer;
  uint64_t from;
  uint64_t to;
  uint32_t *out_count;
  unir_annotation **out_anns;
} unir_layered_anns_t;

int32_t unir_layered_commit(const unir_layered_commit_t *req);
int64_t unir_layered_len(unir_store *store, const char *ref_name);
int64_t unir_layered_read_text(unir_store *store, const char *ref_name, uint64_t at, uint8_t *buf,
                               size_t cap);
int32_t unir_layered_layers(unir_store *store, unir_arena_t *arena, const char *ref_name,
                            uint32_t *out_count, uint32_t **out_offsets, uint8_t **out_names);
int32_t unir_layered_annotations(const unir_layered_anns_t *req);
int32_t unir_layered_changes(unir_store *store, uint64_t from, uint64_t to, const char *layer,
                             unir_changes *changes);

typedef struct unir_host_fs unir_host_fs;

#define UNIR_PROJ_UNCHANGED 0u
#define UNIR_PROJ_IMPORTED 1u
#define UNIR_PROJ_FLUSHED 2u
#define UNIR_PROJ_CONFLICT 3u

typedef struct unir_host_stat_t {
  uint8_t dir;
  uint64_t size;
  int64_t mtime;
} unir_host_stat_t;

typedef int64_t (*unir_host_fs_read_fn)(void *ctx, const uint8_t *path, uint32_t path_len,
                                        uint8_t *out_buf, uint64_t cap);
typedef int32_t (*unir_host_fs_write_fn)(void *ctx, const uint8_t *path, uint32_t path_len,
                                         const uint8_t *bytes, uint64_t len);
typedef int32_t (*unir_host_fs_stat_fn)(void *ctx, const uint8_t *path, uint32_t path_len,
                                        unir_host_stat_t *out);
typedef int64_t (*unir_host_fs_list_fn)(void *ctx, const uint8_t *dir, uint32_t dir_len,
                                        uint8_t *out_buf, uint64_t cap);

typedef struct unir_host_fs_ops_t {
  void *ctx;
  unir_host_fs_read_fn read;
  unir_host_fs_write_fn write_atomic;
  unir_host_fs_stat_fn stat;
  unir_host_fs_list_fn list;
} unir_host_fs_ops_t;

typedef struct unir_projection_outcome_t {
  uint32_t kind;
  uint64_t version;
  uint32_t reattached;
  uint32_t orphaned;
  uint64_t kept_source;
  uint64_t kept_counter;
} unir_projection_outcome_t;

unir_host_fs *unir_host_fs_open(const unir_host_fs_ops_t *ops, const char *prefix);
unir_host_fs *unir_host_fs_open_mem(const char *prefix);
int32_t unir_host_fs_mem_write(unir_host_fs *proj, const char *path, const uint8_t *bytes,
                               uint64_t len);
int32_t unir_host_fs_mem_read(unir_host_fs *proj, unir_arena_t *arena, const char *path,
                              uint8_t *out_found, uint8_t **out_bytes, uint64_t *out_len);
int32_t unir_host_fs_pull(unir_host_fs *proj, unir_store *store, const char *path, uint64_t stamp,
                          unir_projection_outcome_t *out_outcome);
int32_t unir_host_fs_flush(unir_host_fs *proj, unir_store *store, const char *path, uint64_t stamp,
                           unir_projection_outcome_t *out_outcome);
int32_t unir_host_fs_list(unir_host_fs *proj, unir_arena_t *arena, const char *dir,
                          uint32_t *out_count, uint32_t **out_offsets, uint8_t **out_names);
void unir_host_fs_free(unir_host_fs *proj);

typedef struct unir_staged_txn unir_staged_txn;

unir_staged_txn *unir_staged_txn_begin(uint8_t watch_none);
int32_t unir_staged_txn_dir_put(unir_staged_txn *txn, unir_store *store, const char *ref_name,
                                const uint8_t *name, uint32_t name_len, uint64_t target_source,
                                uint64_t target_counter);
int32_t unir_staged_txn_dir_remove(unir_staged_txn *txn, unir_store *store, const char *ref_name,
                                   const uint8_t *name, uint32_t name_len);
int32_t unir_staged_txn_graph_put(unir_staged_txn *txn, unir_store *store, const char *ref_name,
                                  uint64_t src, uint64_t dst, uint64_t edge_id,
                                  const uint8_t *payload, uint32_t payload_len);
int32_t unir_staged_txn_graph_remove(unir_staged_txn *txn, unir_store *store, const char *ref_name,
                                     uint64_t src, uint64_t dst, uint64_t edge_id);
int32_t unir_staged_txn_text(unir_staged_txn *txn, unir_store *store, const char *ref_name,
                             const unir_changes *changes);
int32_t unir_staged_txn_validate(const unir_staged_txn *txn, unir_store *store);
int32_t unir_staged_txn_commit(unir_staged_txn *txn, unir_store *store, uint64_t stamp,
                               uint8_t ack_durable);
void unir_staged_txn_free(unir_staged_txn *txn);

/* Partial-version replicas (§9.11 amendment; #271 slice 6, #629): open from Roots without
 * fetching the body, read on demand (returning UNIR_EWAIT when an unfetched object is reached),
 * retrieve the needed Wants via unir_store_need or background-fill via unir_store_next_missing,
 * and supply Objects from home via unir_store_supply. */
int64_t unir_store_roots(unir_store *store, uint64_t version, uint8_t *out_roots, size_t cap);
int64_t unir_store_objects(unir_store *store, uint64_t version, const uint8_t *wants,
                           size_t wants_len, uint8_t *out_objects, size_t cap);
int32_t unir_store_open_partial(unir_store *store, const char *ref_name, const uint8_t *roots,
                                size_t roots_len, uint64_t *out_version);
int32_t unir_store_is_whole(const unir_store *store, uint64_t version);
int64_t unir_store_need(unir_store *store, uint8_t *out_version_id16, uint8_t *out_wants,
                        size_t cap);
int64_t unir_store_next_missing(const unir_store *store, uint64_t version, uint32_t max_nodes,
                                uint32_t max_spans, uint8_t *out_wants, size_t cap);
int32_t unir_store_supply(unir_store *store, uint64_t version, const uint8_t *wants,
                          size_t wants_len, const uint8_t *objects, size_t objects_len,
                          uint8_t *out_whole);

/* ---- Stream-native protocol (`stream_proto`, #634, #767, #768) ---- */

#define UNIR_CREATE_SEQ 1u
#define UNIR_CREATE_MAP 2u
#define UNIR_CREATE_PIN_MAP 3u
#define UNIR_CREATE_TEXT_DOC 4u

#define UNIR_CONFLICT_REFUSE 0u
#define UNIR_CONFLICT_DIVERT 1u
#define UNIR_CONFLICT_DISCARD 2u

#define UNIR_TXN_STAGED 1u
#define UNIR_TXN_COMMITTED 2u
#define UNIR_TXN_CONFLICT 3u
#define UNIR_TXN_ABORTED 4u
#define UNIR_TXN_ERROR 5u
#define UNIR_TXN_DIVERTED 6u
#define UNIR_TXN_DISCARDED 7u

#define UNIR_READ_REF_HEAD 1u
#define UNIR_READ_BYTES 2u
#define UNIR_READ_ADVANCED 3u
#define UNIR_READ_ERROR 4u
#define UNIR_READ_PAGE 5u
#define UNIR_READ_OK 6u
#define UNIR_READ_OPT_VERSION 7u
#define UNIR_READ_DIR_ENTRIES 8u
#define UNIR_READ_DIGEST 9u
#define UNIR_READ_REF_LIST 10u
#define UNIR_READ_VERSIONS 11u
#define UNIR_READ_ELEMS 12u
#define UNIR_READ_INFO 13u
#define UNIR_READ_ANNOTATIONS 14u
#define UNIR_READ_FILTERED 15u
#define UNIR_READ_MOVE_LOG 16u
#define UNIR_READ_VIEWS 17u

#define UNIR_VIEW_QUERY 1u
#define UNIR_VIEW_DATALOG 2u

#define UNIR_CUT_HEAD_ONLY 1u
#define UNIR_CUT_DIFF 2u
#define UNIR_CUT_BUNDLE 3u
#define UNIR_CUT_FRONTIER 4u

typedef struct unir_key_field {
  uint32_t offset;
  uint8_t ty;
  uint8_t pad0;
  uint8_t pad1;
  uint8_t pad2;
} unir_key_field;

typedef struct unir_txn_reply {
  uint32_t kind;
  uint32_t durable;
  uint32_t pin;
  uint32_t err_code;
  uint64_t req_id;
  uint64_t ticket;
  uint64_t version_source;
  uint64_t version_counter;
  uint64_t epoch;
  uint64_t seq;
} unir_txn_reply;

typedef struct unir_read_reply {
  uint32_t kind;
  uint32_t err_code;
  uint64_t tag;
  uint64_t version_source;
  uint64_t version_counter;
  uint64_t epoch;
  uint64_t seq;
  uint64_t len;
} unir_read_reply;

typedef struct unir_cut_event {
  uint32_t kind;
  uint32_t edit_count;
  uint64_t version_source;
  uint64_t version_counter;
  uint64_t epoch;
  uint64_t seq;
  uint64_t len;
} unir_cut_event;

typedef struct unir_stream_server unir_stream_server;
typedef struct unir_stream_client unir_stream_client;

unir_stream_server *unir_stream_server_open(uint64_t source);
void unir_stream_server_free(unir_stream_server *s);
int64_t unir_stream_server_push(unir_stream_server *s, const uint8_t *frame, uint64_t len);
int64_t unir_stream_server_step(unir_stream_server *s, uint64_t stamp);
int64_t unir_stream_server_pull(unir_stream_server *s, uint8_t *out, uint64_t cap);

unir_stream_client *unir_stream_client_new(void);
void unir_stream_client_free(unir_stream_client *c);
int64_t unir_stream_client_open_txn(unir_stream_client *c);
int64_t unir_stream_client_open_read(unir_stream_client *c);
int64_t unir_stream_client_open_cut(unir_stream_client *c, const uint8_t *ref_name,
                                    uint64_t ref_len, uint32_t mode, uint32_t payload,
                                    uint32_t pin);
int64_t unir_stream_client_create(unir_stream_client *c, uint32_t sid, uint64_t tag,
                                  const uint8_t *ref_name, uint64_t ref_len, uint32_t kind,
                                  const uint8_t *schema32, uint32_t elem_width, uint32_t flags,
                                  const unir_key_field *key_fields, uint32_t key_fields_n,
                                  uint32_t durable);
int64_t unir_stream_client_txn_upsert(unir_stream_client *c, uint32_t sid, uint64_t req_id,
                                      const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                      const uint8_t *row, uint64_t row_len, uint32_t durable);
int64_t unir_stream_client_txn_remove(unir_stream_client *c, uint32_t sid, uint64_t req_id,
                                      const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                      const uint8_t *key, uint64_t key_len, uint32_t durable);
int64_t unir_stream_client_txn_pin_put(unir_stream_client *c, uint32_t sid, uint64_t req_id,
                                       const uint8_t *ref_name, uint64_t ref_len, uint32_t pin,
                                       const uint8_t *entry_name, uint64_t entry_len,
                                       uint64_t target_source, uint64_t target_counter,
                                       uint32_t durable);
int64_t unir_stream_client_scan_page(unir_stream_client *c, uint32_t sid, uint64_t tag,
                                     uint64_t version_source, uint64_t version_counter,
                                     uint32_t pin, const uint8_t *start_key,
                                     uint64_t start_key_len, uint32_t count);
int64_t unir_stream_client_dir_entry(unir_stream_client *c, uint32_t sid, uint64_t tag,
                                     uint64_t version_source, uint64_t version_counter,
                                     const uint8_t *entry_name, uint64_t entry_len);
int64_t unir_stream_client_on_frame(unir_stream_client *c, const uint8_t *frame, uint64_t len);
int64_t unir_stream_client_pull(unir_stream_client *c, uint8_t *out, uint64_t cap);
int64_t unir_stream_client_recv_txn(unir_stream_client *c, uint32_t sid, unir_txn_reply *reply);
int64_t unir_stream_client_recv_read(unir_stream_client *c, uint32_t sid, unir_read_reply *reply,
                                     uint8_t *out, uint64_t cap);
int64_t unir_stream_client_recv_cut(unir_stream_client *c, uint32_t sid, unir_cut_event *ev,
                                    uint8_t *out, uint64_t cap);
int64_t unir_stream_client_create_typed_seq(unir_stream_client *c, uint32_t sid, uint64_t tag,
                                            const uint8_t *ref_name, uint64_t ref_len,
                                            const uint8_t *schema_doc, uint64_t schema_len,
                                            uint32_t durable);
int64_t unir_stream_client_commit_splice_elems(unir_stream_client *c, uint32_t sid, uint64_t req_id,
                                               const uint8_t *ref_name, uint64_t ref_len,
                                               uint32_t pin, uint64_t at, uint64_t delete_count,
                                               const unir_piece *elems, uint64_t count,
                                               uint32_t durable);
int64_t unir_stream_client_send_read_elems(unir_stream_client *c, uint32_t sid, uint64_t tag,
                                           uint64_t v_src, uint64_t v_ctr, uint32_t pin,
                                           uint64_t at, uint32_t len);
int64_t unir_stream_client_send_read_filtered(unir_stream_client *c, uint32_t sid, uint64_t tag,
                                              uint64_t v_src, uint64_t v_ctr, uint32_t pin,
                                              uint64_t at, uint32_t len, const uint8_t *query,
                                              uint64_t query_len);

#ifdef __cplusplus
}
#endif

#endif
