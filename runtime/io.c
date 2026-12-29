/* io.c — host I/O builtins via the temen powerbox (P3.5).
 *
 * `print` writes a value's text representation + a newline to stdout. temen-llvm lowers the
 * libc `write` to a `Stream.write` cap.call on the stashed stdout handle, and (because the
 * program uses a powerbox import + defines `main`) synthesizes the `_start` powerbox entry
 * that stashes the granted handles. So a JACL program that prints is a powerbox program:
 * the host grants stdout and observes the bytes. Matches the old VM's `print` (value text
 * + trailing newline).
 */
#include "jaclrt.h"
#include <stdint.h>

/* temen-llvm libc shim: lowers to Stream.write on the stashed stdout handle. */
int write(int fd, const char *buf, long n);
/* Explicit stdin read via `self.resolve("stdin")`: child vats without stdin do not require an
 * ambient `read` manifest import (temen strict import binding). */
extern long __vm_read(int handle, void *buf, long n);

/* The value's 5-bit type index behind an OPAQUE boundary. Without this, clang reassociates
 * a cascade of `jaclrt_type_index(v) == K` tests into a single `switch (v & TYPE_MASK)`
 * whose cases are `K << 56` — a *sparse* switch (span ~2^57) temen-llvm rejects. Taking the
 * tag through a noinline call forces the dispatch onto the small index (0..31). */
__attribute__((noinline)) static uint32_t jacl_tag_of(JaclVal v) { return jaclrt_type_index(v); }

/* i64 → decimal into buf (no NUL); returns the byte length. */
static int jacl_itoa(long v, char *buf) {
  char tmp[24];
  int n = 0, len = 0, neg = (v < 0);
  unsigned long u = neg ? (unsigned long)(-(v + 1)) + 1u : (unsigned long)v;
  do { tmp[n++] = (char)('0' + (int)(u % 10u)); u /= 10u; } while (u);
  if (neg) buf[len++] = '-';
  for (int i = n - 1; i >= 0; i--) buf[len++] = tmp[i];
  return len;
}

/* ---- in-memory virtual filesystem ----
 * The temen powerbox exposes only stdout/stdin/exit — there is no host filesystem capability
 * (its sandbox deliberately excludes arbitrary FS). So file I/O is modelled guest-side: a
 * runtime map keyed by absolute path holds each file's contents. This reproduces the corpus's
 * observable behaviour (write→read round-trips, a missing read → error, a write into a
 * nonexistent directory → error) without touching the real host FS, and is identical on the
 * interpreter and the JIT (the map lives in guest memory, fresh per run). The global holds a
 * heap value, so it is a GC root (jacl_vfs_mark_root, from jacl_sched_mark_roots). */
JaclVal jacl_vfs;   /* path(string) -> content(string); nil == empty */
/* Read-only view; every update replaces the root by compare-and-swap (see jacl_root_peek). */
static JaclVal jacl_vfs_map(void) { return jacl_root_map(jacl_root_peek(&jacl_vfs)); }

/* A write succeeds only if the path's parent directory "exists": the model knows just the
 * root and /tmp (where the corpus writes), so a path like /tmp/foo.txt is writable but
 * /tmp/no_such_dir/out.txt is not — mirroring open()'s ENOENT on a missing directory. */
static int jacl_vfs_parent_ok(JaclVal path) {
  char p[1024];
  uint32_t len = jacl_str_len(path);
  if (len >= sizeof p) return 0;
  jacl_str_bytes(path, p, sizeof p);
  p[len] = 0;
  int slash = -1;
  for (uint32_t i = 0; i < len; i++) if (p[i] == '/') slash = (int)i;
  if (slash < 0) return 0;                 /* no directory component */
  if (slash == 0) return 1;                /* parent is "/" */
  return slash == 4 && p[0] == '/' && p[1] == 't' && p[2] == 'm' && p[3] == 'p';  /* "/tmp" */
}

/* `[read-file PATH]` — the file's contents, or an error value on a missing file. With an
 * embedder-granted "fs" capability the read goes through real cap ops (fscap.c); without
 * one the pure-guest VFS map serves — same observable semantics either way. */
/* `[try-read-line]` — the host stdin's next line, without its newline, if a whole one is there:
 * false if not yet (the host's stdin answered -EAGAIN, temen#2019: it has nothing now), nil at end
 * of input. What it read of a line not yet whole waits here for the next call. A line longer than
 * the buffer keeps its first JACL_LINE_MAX bytes. Reads a byte at a time, so it never consumes past
 * the line: whatever reads stdin next starts at the following one. */
#define JACL_LINE_MAX 4096
#define JACL_EAGAIN (-11)
static char jacl_line[JACL_LINE_MAX];
static uint32_t jacl_line_len;
static int jacl_line_any;
static int jacl_stdin_cap = -2;
static int stdin_cap(void) {
  if (jacl_stdin_cap == -2) jacl_stdin_cap = __vm_cap_resolve("stdin", 5);
  return jacl_stdin_cap;
}
JaclVal jacl_try_read_line(void) {
  int h = stdin_cap();
  if (h < 0) return JACL_NIL;
  for (;;) {
    char c;
    long r = __vm_read(h, &c, 1);
    if (r == JACL_EAGAIN) return JACL_FALSE;
    if (r != 1) break;
    jacl_line_any = 1;
    if (c == '\n') break;
    if (jacl_line_len < JACL_LINE_MAX) jacl_line[jacl_line_len++] = c;
  }
  if (!jacl_line_any) return JACL_NIL;
  uint32_t n = jacl_line_len;
  if (n && jacl_line[n - 1] == '\r') n--;
  jacl_line_len = 0;
  jacl_line_any = 0;
  return jacl_str_new(jacl_line, n);
}

/* The host's stdin bell, granted as `stdin.bell` (unir decision #259.1): op 0 waits, off the
 * caller's thread, until the host rings it, when stdin may have bytes; op 1 rings it. A ring
 * between two waits ends the next at once, and need not say what arrived. -2 until looked up, -1
 * if none is granted. */
static int jacl_stdin_bell = -2;
static int stdin_bell(void) {
  if (jacl_stdin_bell == -2) jacl_stdin_bell = __vm_cap_resolve("stdin.bell", 10);
  return jacl_stdin_bell;
}

/* Rings the stdin bell, if one is granted, so a `read-line` waiting on it looks again: a cancel or
 * a suspend (sched.c's job_request) then reaches it. */
static void stdin_bell_ring(void) {
  int b = stdin_bell();
  if (b >= 0) (void)__vm_host_call(b, 1, 0, 0, 0, 0);
}

/* `[read-line]` — `[try-read-line]` that waits for the line, a job-control point before each
 * read (as `sleep`). While the host has nothing yet it waits on the host's stdin bell. A host that
 * answers "nothing yet" and grants no bell leaves it nothing to wait on, so it reads again every
 * 10 ms. */
JaclVal jacl_read_line(void) {
  for (;;) {
    jacl_ctl_point();
    JaclVal l = jacl_try_read_line();
    if (l != JACL_FALSE) return l;
    int bell = stdin_bell();
    if (bell >= 0) (void)__vm_host_call(bell, 0, 0, 0, 0, 0);
#ifndef JACL_SINGLE_THREADED
    else if (!jacl_sched_wait_timer(10000000L)) (void)__vm_wait32(&jacl_sleep_word, 0, 10000000L);
#endif
  }
}

/* Dispatch a file operation through `$ctx->fs` when explicitly bound (#369).
 * Returns 0 when `$ctx->fs` is unset (use default fscap / VFS).
 * When set: nil/false denies the op; a map looks up a handler closure by op name (e.g.
 * "read-file", "write-file", "list-dir"); a closure is invoked with (op, args...). */
static int jacl_ctx_fs_dispatch(const char *op, uint32_t op_len, uint32_t argc,
                                const JaclVal *argv, JaclVal *out) {
  JaclVal ov;
  if (!jacl_ctx_cap_lookup("fs", 2, &ov)) return 0;
  if (jaclrt_is_error(ov)) { *out = ov; return 1; }
  if (jaclrt_is_nil(ov) || (jaclrt_is_bool(ov) && !jaclrt_as_bool(ov))) {
    *out = jacl_error_new(jacl_str_new("fs: denied by $ctx", 18));
    return 1;
  }
  if (jaclrt_type_index(ov) == 0x07) {
    JaclVal k = jacl_str_new(op, op_len);
    if (!jacl_map_has(ov, k)) {
      *out = jacl_error_new(jacl_str_new("fs: op not supported by $ctx->fs", 32));
      return 1;
    }
    JaclVal fn = jacl_map_get(ov, k);
    if (jaclrt_is_nil(fn) || (jaclrt_is_bool(fn) && !jaclrt_as_bool(fn))) {
      *out = jacl_error_new(jacl_str_new("fs: op denied by $ctx->fs", 25));
      return 1;
    }
    *out = jacl_closure_invoke(fn, argc, argv);
    return 1;
  }
  if (jaclrt_type_index(ov) == 0x08) {
    JaclVal call_args[3];
    call_args[0] = jacl_str_new(op, op_len);
    for (uint32_t i = 0; i < argc && i < 2; i++) call_args[i + 1] = argv[i];
    *out = jacl_closure_invoke(ov, argc + 1, call_args);
    return 1;
  }
  *out = jacl_error_new(jacl_str_new("fs: $ctx->fs must be a map, proc/closure, or nil", 48));
  return 1;
}

JaclVal jacl_read_file(JaclVal path) {
  if (jaclrt_is_error(path)) return path;
  if (!jaclrt_is_string(path)) return jaclrt_error();
  JaclVal fs_res;
  if (jacl_ctx_fs_dispatch("read-file", 9, 1, &path, &fs_res)) return fs_res;
  if (jacl_fs_granted()) return jacl_fscap_read_file(path);
  JaclVal v = jacl_map_get(jacl_vfs_map(), path);
  if (jaclrt_is_nil(v)) return jaclrt_error();   /* no such file → error (try/catch-able) */
  return v;
}

/* `[write-file CONTENT PATH]` — create/truncate; error if the parent directory is unknown. */
JaclVal jacl_write_file(JaclVal content, JaclVal path) {
  if (jaclrt_is_error(content)) return content;
  if (jaclrt_is_error(path)) return path;
  if (jaclrt_is_secret(content)) return jaclrt_error();
  if (!jaclrt_is_string(path) || !jaclrt_is_string(content)) return jaclrt_error();
  JaclVal fs_args[2] = {content, path}, fs_res;
  if (jacl_ctx_fs_dispatch("write-file", 10, 2, fs_args, &fs_res)) return fs_res;
  if (jacl_fs_granted()) return jacl_fscap_write_file(content, path);
  if (!jacl_vfs_parent_ok(path)) return jaclrt_error();
  for (;;) {
    JaclVal seen = jacl_root_peek(&jacl_vfs);
    if (jacl_root_replace(&jacl_vfs, seen, jacl_map_set(jacl_root_map(seen), path, content))) return jaclrt_nil();
  }
}

/* `[append-file CONTENT PATH]` — extend an existing file, or create it like write-file. */
JaclVal jacl_append_file(JaclVal content, JaclVal path) {
  if (jaclrt_is_error(content)) return content;
  if (jaclrt_is_error(path)) return path;
  if (jaclrt_is_secret(content)) return jaclrt_error();
  if (!jaclrt_is_string(path) || !jaclrt_is_string(content)) return jaclrt_error();
  JaclVal fs_args[2] = {content, path}, fs_res;
  if (jacl_ctx_fs_dispatch("append-file", 11, 2, fs_args, &fs_res)) return fs_res;
  if (jacl_fs_granted()) return jacl_fscap_append_file(content, path);
  for (;;) {
    JaclVal seen = jacl_root_peek(&jacl_vfs), map = jacl_root_map(seen);
    JaclVal cur = jacl_map_get(map, path), next;
    if (jaclrt_is_nil(cur)) {                  /* new file: same rule as write-file */
      if (!jacl_vfs_parent_ok(path)) return jaclrt_error();
      next = jacl_map_set(map, path, content);
    } else {
      next = jacl_map_set(map, path, jacl_str_concat(cur, content));
    }
    if (jacl_root_replace(&jacl_vfs, seen, next)) return jaclrt_nil();
  }
}

/* Is PATH one of the guest VFS's model directories ("/" and "/tmp" exist; nothing else)? */
static int jacl_vfs_is_dir(JaclVal path) {
  char p[16];
  uint32_t len = jacl_str_len(path);
  if (len >= sizeof p) return 0;
  jacl_str_bytes(path, p, sizeof p);
  if (len == 1 && p[0] == '/') return 1;
  return len == 4 && memcmp(p, "/tmp", 4) == 0;
}

/* `[delete-file PATH]` — remove; error value on a missing file (unlink's ENOENT). */
JaclVal jacl_delete_file(JaclVal path) {
  if (jaclrt_is_error(path)) return path;
  if (!jaclrt_is_string(path)) return jaclrt_error();
  JaclVal fs_res;
  if (jacl_ctx_fs_dispatch("delete-file", 11, 1, &path, &fs_res)) return fs_res;
  if (jacl_fs_granted()) return jacl_fscap_delete_file(path);
  for (;;) {
    JaclVal seen = jacl_root_peek(&jacl_vfs), map = jacl_root_map(seen);
    if (jaclrt_is_nil(jacl_map_get(map, path))) return jaclrt_error();
    if (jacl_root_replace(&jacl_vfs, seen, jacl_map_remove(map, path))) return jaclrt_nil();
  }
}

/* `[file-exists? PATH]` — a file or directory at PATH (bool; never errors on missing). */
JaclVal jacl_file_exists(JaclVal path) {
  if (jaclrt_is_error(path)) return path;
  if (!jaclrt_is_string(path)) return jaclrt_error();
  JaclVal fs_res;
  if (jacl_ctx_fs_dispatch("file-exists?", 12, 1, &path, &fs_res)) return fs_res;
  if (jacl_fs_granted()) return jacl_fscap_file_exists(path);
  if (!jaclrt_is_nil(jacl_map_get(jacl_vfs_map(), path))) return jaclrt_bool(1);
  return jaclrt_bool(jacl_vfs_is_dir(path));
}

/* What `[file-info PATH]` returns: `[map "size" SIZE "dir" DIR]`. */
JaclVal jacl_file_info_map(int64_t size, int dir) {
  JaclVal m = jacl_map_set(jacl_map_empty(), jacl_str_new("size", 4), jacl_i64_box(size));
  return jacl_map_set(m, jacl_str_new("dir", 3), jaclrt_bool(dir));
}

/* `[file-info PATH]` — what is at PATH: its size in bytes and whether it is a directory, or an
 * error value when nothing is (as read-file's missing file). On the guest VFS a file's size is
 * its content's, and a model directory's is 0. */
JaclVal jacl_file_info(JaclVal path) {
  if (jaclrt_is_error(path)) return path;
  if (!jaclrt_is_string(path)) return jaclrt_error();
  JaclVal fs_res;
  if (jacl_ctx_fs_dispatch("file-info", 9, 1, &path, &fs_res)) return fs_res;
  if (jacl_fs_granted()) return jacl_fscap_file_info(path);
  JaclVal v = jacl_map_get(jacl_vfs_map(), path);
  if (!jaclrt_is_nil(v)) return jacl_file_info_map(jacl_str_len(v), 0);
  if (jacl_vfs_is_dir(path)) return jacl_file_info_map(0, 1);
  return jaclrt_error();
}

/* `[list-dir PATH]` — sorted vector of PATH's immediate entry names (no "."/".."), or an
 * error value on a missing directory. On the guest VFS the children are the map keys one
 * level under PATH (deduped through their first '/'); the model dirs are "/" and "/tmp". */
JaclVal jacl_list_dir(JaclVal path) {
  if (jaclrt_is_error(path)) return path;
  if (!jaclrt_is_string(path)) return jaclrt_error();
  JaclVal fs_res;
  if (jacl_ctx_fs_dispatch("list-dir", 8, 1, &path, &fs_res)) return fs_res;
  if (jacl_fs_granted()) return jacl_fscap_list_dir(path);
  if (!jacl_vfs_is_dir(path)) return jaclrt_error();
  char prefix[8];
  uint32_t plen = jacl_str_len(path);
  jacl_str_bytes(path, prefix, sizeof prefix);
  uint32_t pl = plen;                       /* bytes before a child name starts */
  if (!(plen == 1 && prefix[0] == '/')) prefix[pl++] = '/';   /* "/tmp" -> "/tmp/" */
  JaclVal keys = jacl_map_keys_v(jacl_vfs_map());
  JaclVal arr = jacl_arr_new();
  int32_t nk = jaclrt_as_i32(jacl_len(keys));
  for (int32_t i = 0; i < nk; i++) {
    JaclVal k = jacl_vec_get(keys, (uint32_t)i);
    char kb[1024];
    uint32_t klen = jacl_str_len(k);
    if (klen <= pl || klen >= sizeof kb) continue;
    jacl_str_bytes(k, kb, sizeof kb);
    if (memcmp(kb, prefix, pl) != 0) continue;
    uint32_t end = pl;                      /* the child name: up to the next '/' (a subdir) */
    while (end < klen && kb[end] != '/') end++;
    JaclVal name = jacl_str_new(kb + pl, end - pl);
    int dup = 0;                            /* dedupe (two files under one subdir) */
    int32_t na = jaclrt_as_i32(jacl_len(arr));
    for (int32_t j = 0; j < na && !dup; j++)
      dup = jacl_str_eq(jacl_arr_get_at(arr, jaclrt_i32(j)), name);
    if (!dup) (void)jacl_arr_push(arr, name);
  }
  return jacl_names_sorted_vec(arr);
}

void jacl_out(const char *b, long n);   /* chan.c: a pipeline stage's stdout edge, or fd 1 */

/* `print V` — write V's text form + newline to stdout; returns nil (like the old VM). */
JaclVal jacl_print(JaclVal v) {
  char buf[64];
  /* Error-flagged values print as `<error: PAYLOAD>` (payload rendered by the shared
   * repr, flag cleared) — matches the old VM's error display. Checked before the tag
   * dispatch since the flag is orthogonal to the value's type index. */
  if (jaclrt_is_error(v)) {
    if (jaclrt_is_secret(v)) {
      jacl_out("<error: [secret]>\n", 18);
      return jaclrt_nil();
    }
    JaclVal payload = jacl_error_val(v);
    JaclVal s = jacl_to_string(payload);
    char sb[1024];
    uint32_t len = jaclrt_is_string(s) ? jacl_str_len(s) : 0;
    if (len > sizeof sb - 1) len = sizeof sb - 1;
    if (len) jacl_str_bytes(s, sb, sizeof sb);
    jacl_out("<error: ", 8);
    jacl_out(sb, (long)len);
    jacl_out(">\n", 2);
    return jaclrt_nil();
  }
  if (jaclrt_is_secret(v)) {
    jacl_out("[secret]\n", 9);
    return jaclrt_nil();
  }
  uint32_t t = jacl_tag_of(v);
  if (t == 0x04 || t == 0x05 || t == 0x14) {     /* inline / heap / rope string */
    uint32_t len = jacl_str_len(v);
    char sb[1024];
    if (len > sizeof sb - 1) len = sizeof sb - 1;
    jacl_str_bytes(v, sb, sizeof sb);
    jacl_out(sb, (long)len);
    jacl_out("\n", 1);
  } else if (t == 0x02) {                          /* i32 */
    int len = jacl_itoa((long)jaclrt_as_i32(v), buf);
    buf[len++] = '\n';
    jacl_out(buf, len);
  } else if (t == 0x03) {                          /* f32: shared repr via to_string */
    JaclVal s = jacl_to_string(v);
    uint32_t len = jacl_str_len(s);
    char fb[64];
    if (len > sizeof fb - 1) len = sizeof fb - 1;
    jacl_str_bytes(v ? s : s, fb, sizeof fb);
    jacl_out(fb, (long)len);
    jacl_out("\n", 1);
  } else if (t == 0x00) {                          /* nil */
    jacl_out("nil\n", 4);
  } else if (t == 0x01) {                          /* bool */
    if (jaclrt_as_bool(v)) jacl_out("true\n", 5);
    else jacl_out("false\n", 6);
  } else if (t == 0x06 || t == 0x07 || t == 0x11 || t == 0x12 || t == 0x13 || t == 0x16 || t == 0x17 ||
             t == 0x1A || t == 0x1B || t == 0x1C || t == 0x1E ||
             t == 0x08 || t == 0x09 || t == 0x0E || t == 0x10 ||
             t == 0x0B || t == 0x0C) {   /* collections (incl. cap/flat structs/slices/fnptrs/buf) + closure + wide/bigint + box/atom */
    JaclVal s = jacl_to_string(v);
    uint32_t len = jacl_str_len(s);
    char sb[2048];
    if (len > sizeof sb - 1) len = sizeof sb - 1;
    jacl_str_bytes(s, sb, sizeof sb);
    jacl_out(sb, (long)len);
    jacl_out("\n", 1);
  } else {
    jacl_out("?\n", 2);
  }
  return jaclrt_nil();
}
