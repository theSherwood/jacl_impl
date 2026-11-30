/* app_heap.c — an application's own heap for unir's unit, which `app_heap.jacl` links beside a
 * runtime built without its own (#301; `jacl_units --app-heap`), as an application keeping a store
 * in the unit serves it (theSherwood/nisaba#48). A bump arena under a spin lock, since the
 * runtime's workers allocate from several threads, that counts its allocations. */
#include <stdint.h>

int __vm_atomic_cas32(void *p, int expected, int desired);
void __vm_atomic_store32(void *p, int v);

#define APP_HEAP_BYTES (1u << 20)
static uint8_t app_heap[APP_HEAP_BYTES] __attribute__((aligned(16)));
static uint64_t app_heap_used;
static int64_t app_heap_allocs;
static int32_t app_heap_lock;

void *unir_host_alloc(uint64_t size, uint64_t align) {
  if (align > 16) return 0;
  uint64_t n = (size + 15u) & ~(uint64_t)15u;
  void *p = 0;
  while (__vm_atomic_cas32(&app_heap_lock, 0, 1) != 0) {}
  if (app_heap_used + n <= APP_HEAP_BYTES) {
    p = app_heap + app_heap_used;
    app_heap_used += n;
    app_heap_allocs += 1;
  }
  __vm_atomic_store32(&app_heap_lock, 0);
  return p;
}

/* A bump arena frees nothing: the test's few allocations fit. */
void unir_host_free(void *ptr, uint64_t size, uint64_t align) {
  (void)ptr;
  (void)size;
  (void)align;
}

/* How many allocations the unit made in this heap: the program's `extern`. */
int64_t app_heap_count(void) {
  while (__vm_atomic_cas32(&app_heap_lock, 0, 1) != 0) {}
  int64_t n = app_heap_allocs;
  __vm_atomic_store32(&app_heap_lock, 0);
  return n;
}
