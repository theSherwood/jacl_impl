/* fscap.c — the "fs" named-capability adapter (docs/TEMEN_FS_DESIGN.md, layer 2).
 *
 * At the first file builtin, probe the §7 capability-name directory for an embedder-granted
 * "fs" capability (temen Universal B grouped fs interface + companion "fs.msg" SharedRegion,
 * temen#3574). Granted, `read-file` / `write-file` / `append-file` / `delete-file` /
 * `file-exists?` / `file-info` / `list-dir` route through real cap ops — against whatever
 * backend the host chose (in-memory mem_fs, a seeded data image, or host_fs rooted at a
 * directory). Not granted, the callers in io.c fall back to the pure-guest VFS map, so a
 * program runs identically on a host with no filesystem at all. Capability decides authority;
 * the language surface never changes.
 *
 * Path model: JACL's absolute namespace is rooted at the grant — the adapter strips the
 * leading '/'s, so JACL's "/tmp/x.txt" names "tmp/x.txt" inside the granted root. Both
 * temen-fs backends refuse absolute / ".." / empty paths host-side (-EACCES), so vetting is
 * not duplicated here. Errors (negative errnos) surface as JACL error values — the same
 * try/catch-able failures the guest VFS produces, so `# expect-error` oracles keep matching.
 *
 * `__vm_cap_resolve` / `__vm_host_call` / `__vm_region_*` are temen-llvm intrinsics lowered at
 * translate time (each `__vm_host_call` passes its op as a literal — the lowering requires a
 * constant op). */
#include <string.h>

extern int  __vm_cap_resolve(const char *name, long len);
extern long __vm_host_call(int h, int op, long a, long b, long c, long d);
extern long __vm_region_len(int region);
extern long __vm_region_map_any(int region, long off, long len, int prot, int repeat);

/* temen Universal B fs protocol constants (crates/temen-fs/src/lib.rs, temen#3574). Ops are
 * passed as literals at each call site (constant-op requirement); these name flags/whence. */
#define JFS_O_READ    1
#define JFS_O_WRITE   2
#define JFS_O_APPEND  4
#define JFS_O_TRUNC   8
#define JFS_O_CREATE 16
#define JFS_SEEK_SET  0
#define JFS_SEEK_END  2
#define JFS_STATBUF_LEN 72
#define JFS_S_IFMT  0170000u
#define JFS_S_IFDIR 0040000u

/* Probe once, cache the handle and mapped companion `fs.msg` region.
 * -2 = unprobed; negative = not granted; >=0 = the handle. */
static int jacl_fs_handle = -2;
static char *jacl_fs_msg_base = (char *)0;
static long jacl_fs_msg_cap = 0;
static int jacl_fs_msg_init = 0;

static int jacl_fs(void) {
  if (jacl_fs_handle == -2) jacl_fs_handle = __vm_cap_resolve("fs", 2);
  return jacl_fs_handle;
}
static int jacl_fs_msg_ensure(void) {
  if (!jacl_fs_msg_init) {
    jacl_fs_msg_init = 1;
    int r = __vm_cap_resolve("fs.msg", 6);
    if (r >= 0) {
      long cap = __vm_region_len(r);
      long base = cap > 0 ? __vm_region_map_any(r, 0, cap, 3, 1) : -1;
      if (base > 0) {
        jacl_fs_msg_base = (char *)(uintptr_t)base;
        jacl_fs_msg_cap = cap;
      }
    }
  }
  return jacl_fs_msg_base != (char *)0 && jacl_fs_msg_cap > 0;
}
int jacl_fs_granted(void) { return jacl_fs() >= 0; }

/* Copy a JACL path string into `buf`, mapping it into the granted root (strip leading
 * '/'s). Returns the mapped length, or -1 on an over-long path. */
static long jacl_fs_path(JaclVal path, char *buf, uint32_t cap) {
  uint32_t len = jacl_str_len(path);
  if (len + 1 > cap) return -1;
  jacl_str_bytes(path, buf, cap);
  buf[len] = 0;
  uint32_t s = 0;
  while (buf[s] == '/') s++;
  if (s) memmove(buf, buf + s, (size_t)(len - s) + 1);
  return (long)(len - s);
}

/* Parent-directory gate for a create-open: stat the mapped path's parent and require a
 * directory. A rootward path (no '/' — its parent is the granted root itself) passes.
 * Mirrors open()'s ENOENT on a missing directory — and the guest VFS's parent model — so a
 * granted and an ungranted run score identically (mem_fs's own open(O_CREATE) would happily
 * create at any depth). */
static int jacl_fs_parent_ok(int h, const char *p, long plen) {
  long slash = -1;
  for (long i = 0; i < plen; i++)
    if (p[i] == '/') slash = i;
  if (slash <= 0) return 1;                       /* parent is the granted root */
  if (!jacl_fs_msg_ensure() || slash + JFS_STATBUF_LEN > jacl_fs_msg_cap) return 0;
  memcpy(jacl_fs_msg_base, p, (size_t)slash);
  long r = __vm_host_call(h, 11 /*stat*/, 0, slash, slash, JFS_STATBUF_LEN);
  if (r != 0) return 0;
  uint32_t mode;
  memcpy(&mode, jacl_fs_msg_base + slash, 4);     /* StatBuf offset 0: mode (LE u32) */
  return (mode & JFS_S_IFMT) == JFS_S_IFDIR;
}

/* `[read-file PATH]` through the cap: whole contents as a string, or an error value if the
 * open fails (missing file — matches the VFS's missing-read -> error). */
JaclVal jacl_fscap_read_file(JaclVal path) {
  int h = jacl_fs();
  char p[1024];
  long plen = jacl_fs_path(path, p, sizeof p);
  if (plen < 0 || !jacl_fs_msg_ensure() || plen > jacl_fs_msg_cap) return jaclrt_error();
  memcpy(jacl_fs_msg_base, p, (size_t)plen);
  long fd = __vm_host_call(h, 0 /*open*/, 0, plen, JFS_O_READ, 0);
  if (fd < 0) return jaclrt_error();
  long size = __vm_host_call(h, 3 /*seek*/, fd, JFS_SEEK_END, 0, 0);
  (void)__vm_host_call(h, 3 /*seek*/, fd, JFS_SEEK_SET, 0, 0);
  if (size < 0) { (void)__vm_host_call(h, 4 /*close*/, fd, 0, 0, 0); return jaclrt_error(); }
  JACL_ROOTS_0();
  JaclObj *blob = (JaclObj *)jacl_alloc(JOBJ_BLOB, (uint32_t)(size ? size : 1));
  char *buf = (char *)jacl_obj_payload(blob);
  long got = 0;
  while (got < size) {
    long want = size - got;
    if (want > jacl_fs_msg_cap) want = jacl_fs_msg_cap;
    long n = __vm_host_call(h, 1 /*read*/, fd, 0, want, 0);
    if (n <= 0) break;
    if (n > want) n = want;
    memcpy(buf + got, jacl_fs_msg_base, (size_t)n);
    got += n;
  }
  (void)__vm_host_call(h, 4 /*close*/, fd, 0, 0, 0);
  JaclVal res = jacl_str_new(buf, (uint32_t)got);
  JACL_ROOTS_0_END();
  return res;
}

/* Shared open+write-all+close for write-file / append-file. Parent-dir gated; short writes
 * and open failures surface as error values. Returns nil on success (like the VFS path). */
static JaclVal jacl_fscap_spill(JaclVal content, JaclVal path, long flags) {
  int h = jacl_fs();
  char p[1024];
  long plen = jacl_fs_path(path, p, sizeof p);
  if (plen < 0 || !jacl_fs_msg_ensure() || plen > jacl_fs_msg_cap) return jaclrt_error();
  if (!jacl_fs_parent_ok(h, p, plen)) return jaclrt_error();
  uint32_t clen = jacl_str_len(content);
  JaclObj *blob = (JaclObj *)jacl_alloc(JOBJ_BLOB, clen + 1);
  char *buf = (char *)jacl_obj_payload(blob);
  jacl_str_bytes(content, buf, clen + 1);
  memcpy(jacl_fs_msg_base, p, (size_t)plen);
  long fd = __vm_host_call(h, 0 /*open*/, 0, plen, flags, 0);
  if (fd < 0) return jaclrt_error();
  long sent = 0;
  while (sent < (long)clen) {
    long want = (long)clen - sent;
    if (want > jacl_fs_msg_cap) want = jacl_fs_msg_cap;
    memcpy(jacl_fs_msg_base, buf + sent, (size_t)want);
    long n = __vm_host_call(h, 2 /*write*/, fd, 0, want, 0);
    if (n <= 0) { (void)__vm_host_call(h, 4 /*close*/, fd, 0, 0, 0); return jaclrt_error(); }
    sent += n;
  }
  (void)__vm_host_call(h, 4 /*close*/, fd, 0, 0, 0);
  return jaclrt_nil();
}
JaclVal jacl_fscap_write_file(JaclVal content, JaclVal path) {
  return jacl_fscap_spill(content, path, JFS_O_WRITE | JFS_O_CREATE | JFS_O_TRUNC);
}
JaclVal jacl_fscap_append_file(JaclVal content, JaclVal path) {
  return jacl_fscap_spill(content, path, JFS_O_WRITE | JFS_O_APPEND | JFS_O_CREATE);
}

/* Bytewise compare of two JACL strings (entry-name-sized; drives sorted listings). */
static int jacl_fs_name_cmp(JaclVal a, JaclVal b) {
  char ab[512], bb[512];
  uint32_t al = jacl_str_len(a), bl = jacl_str_len(b);
  if (al > sizeof ab - 1) al = sizeof ab - 1;
  if (bl > sizeof bb - 1) bl = sizeof bb - 1;
  jacl_str_bytes(a, ab, sizeof ab);
  jacl_str_bytes(b, bb, sizeof bb);
  uint32_t m = al < bl ? al : bl;
  int c = memcmp(ab, bb, m);
  return c ? c : (int)al - (int)bl;
}
/* Insertion-sort an arr of name strings in place, then freeze it into a vec — the shared
 * tail of both list-dir backends (readdir order and VFS map order are both arbitrary; a
 * sorted listing is the deterministic contract, matching the reference VM's qsort). */
JaclVal jacl_names_sorted_vec(JaclVal arr) {
  int32_t n = jaclrt_as_i32(jacl_len(arr));
  for (int32_t i = 1; i < n; i++) {
    JaclVal x = jacl_arr_get_at(arr, jaclrt_i32(i));
    int32_t j = i - 1;
    while (j >= 0 && jacl_fs_name_cmp(jacl_arr_get_at(arr, jaclrt_i32(j)), x) > 0) {
      (void)jacl_arr_set_at(arr, jaclrt_i32(j + 1), jacl_arr_get_at(arr, jaclrt_i32(j)));
      j--;
    }
    (void)jacl_arr_set_at(arr, jaclrt_i32(j + 1), x);
  }
  JaclVal vec = jacl_vec_empty();
  for (int32_t i = 0; i < n; i++) vec = jacl_vec_push(vec, jacl_arr_get_at(arr, jaclrt_i32(i)));
  return vec;
}

/* `[delete-file PATH]` through the cap: op 5 remove — 0 -> nil, -errno (missing) -> error. */
JaclVal jacl_fscap_delete_file(JaclVal path) {
  int h = jacl_fs();
  char p[1024];
  long plen = jacl_fs_path(path, p, sizeof p);
  if (plen < 0 || !jacl_fs_msg_ensure() || plen > jacl_fs_msg_cap) return jaclrt_error();
  memcpy(jacl_fs_msg_base, p, (size_t)plen);
  long r = __vm_host_call(h, 5 /*remove*/, 0, plen, 0, 0);
  return r == 0 ? jaclrt_nil() : jaclrt_error();
}
/* `[file-exists? PATH]` through the cap: op 11 stat — a file or directory. The bare root
 * ("/" -> empty mapped path) exists by definition (the capability IS the root). */
JaclVal jacl_fscap_file_exists(JaclVal path) {
  int h = jacl_fs();
  char p[1024];
  long plen = jacl_fs_path(path, p, sizeof p);
  if (plen < 0) return jaclrt_error();
  if (plen == 0) return jaclrt_bool(1);
  if (!jacl_fs_msg_ensure() || plen + JFS_STATBUF_LEN > jacl_fs_msg_cap) return jaclrt_error();
  memcpy(jacl_fs_msg_base, p, (size_t)plen);
  long r = __vm_host_call(h, 11 /*stat*/, 0, plen, plen, JFS_STATBUF_LEN);
  return jaclrt_bool(r == 0);
}
/* `[file-info PATH]` through the cap: op 11 stat — the size (StatBuf offset 8, LE i64) and
 * whether the mode is a directory's. The bare root is "." here, as list-dir's is. */
JaclVal jacl_fscap_file_info(JaclVal path) {
  int h = jacl_fs();
  char p[1024];
  long plen = jacl_fs_path(path, p, sizeof p);
  if (plen < 0) return jaclrt_error();
  if (plen == 0) { p[0] = '.'; p[1] = 0; plen = 1; }
  if (!jacl_fs_msg_ensure() || plen + JFS_STATBUF_LEN > jacl_fs_msg_cap) return jaclrt_error();
  memcpy(jacl_fs_msg_base, p, (size_t)plen);
  long r = __vm_host_call(h, 11 /*stat*/, 0, plen, plen, JFS_STATBUF_LEN);
  if (r != 0) return jaclrt_error();
  uint32_t mode;
  int64_t size;
  memcpy(&mode, jacl_fs_msg_base + plen, 4);
  memcpy(&size, jacl_fs_msg_base + plen + 8, 8);
  return jacl_file_info_map(size, (mode & JFS_S_IFMT) == JFS_S_IFDIR);
}
/* `[list-dir PATH]` through the cap: opendir/readdir/closedir (ops 14/15/16), sorted.
 * "/" maps to "." (temen-fs's read_path admits CurDir; norm() folds it to the root). */
JaclVal jacl_fscap_list_dir(JaclVal path) {
  int h = jacl_fs();
  char p[1024];
  long plen = jacl_fs_path(path, p, sizeof p);
  if (plen < 0) return jaclrt_error();
  if (plen == 0) { p[0] = '.'; p[1] = 0; plen = 1; }
  if (!jacl_fs_msg_ensure() || plen > jacl_fs_msg_cap) return jaclrt_error();
  memcpy(jacl_fs_msg_base, p, (size_t)plen);
  long dh = __vm_host_call(h, 14 /*opendir*/, 0, plen, 0, 0);
  if (dh < 0) return jaclrt_error();                    /* missing dir -> error */
  JaclVal arr = jacl_arr_new();
  long ncap = 512;
  if (ncap > jacl_fs_msg_cap) ncap = jacl_fs_msg_cap;
  for (;;) {
    long n = __vm_host_call(h, 15 /*readdir*/, dh, 0, ncap, 0);
    if (n <= 0) break;                                  /* 0 = exhausted; <0 = give up */
    if (n > ncap) n = ncap;
    JaclVal s = jacl_str_new(jacl_fs_msg_base, (uint32_t)n);
    (void)jacl_arr_push(arr, s);
  }
  (void)__vm_host_call(h, 16 /*closedir*/, dh, 0, 0, 0);
  return jacl_names_sorted_vec(arr);
}
