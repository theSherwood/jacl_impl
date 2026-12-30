/* jaclrt.c — runtime unity (whole-program include for Phase 1 tests / the artifact).
 * Include this once at the end of a driver TU (after the driver defines `run`). */
#include "heap_gc.c"
#include "string.c"
#include "collections.c"
#include "stream.c"
#include "builtins.c"
#include "bigint.c"     /* after builtins.c: uses jacl_int_result / jacl_wide_bits */
#include "flatbuf.c"
#include "decimal.c"    /* after flatbuf.c/bigint.c: exact fixed-point Decimal64/128 (#387) */
#include "flat_v2.c"
#include "closure.c"
#include "fiber.c"
#include "sched.c"
#include "fscap.c"
#include "execcap.c"
#include "clockcap.c"
#include "entropycap.c"
#include "interpcap.c"
#include "io.c"
#include "chan.c"     /* after flatbuf.c: builds [Buf n u8] results */
#include "embedcap.c" /* after chan.c: shares value.c canonical value.usc codec (#309) */
#include "portable.c" /* after chan.c/interpcap.c: [portable], [query-ir], $$resolver (#374) */
