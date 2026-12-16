/*
 * JACL Type-Shape Registry (Type System v2)
 *
 * Unified flat type-shape registry shared by the typer and codegen.
 * Every static shape has an exact, deterministic LP64 little-endian
 * memory representation (C11 ABI / Unir Invariant 6).
 *
 * Registry indices share the 32-bit type-idx namespace with scalar
 * sentinels (JACL_SCALAR_TYPE_IDX in ast.c / jacl.h): values in
 * [0..0xFEFF] are registry indices; [0xFF00..0xFFFF] are scalar
 * JaclType sentinels.
 */

#ifndef SHAPES_C
#define SHAPES_C

#include <stdlib.h>
#include <string.h>

#ifndef SHAPES_SCALAR_VEC_BASE
#define SHAPES_SCALAR_VEC_BASE 0xFF00u
#endif

#define STRUCT_REGISTRY_INIT_CAP 32
#define STRUCT_MAX_FIELDS        256

typedef struct {
  const char* name;
  uint32_t    name_len;
  JaclType    type;
  uint32_t    struct_type_idx; /* registry idx for STRUCT/BUF/PTR/SLICE/ARR/FNPTR
                                * (scalar sentinel or registry idx). */
  uint32_t    offset;          /* byte offset in struct memory (LP64 LE C-ABI) */
  uint32_t    size;            /* field size in bytes (LP64 LE C-ABI) */
  uint32_t    alignment;       /* field alignment in bytes */
  bool        is_mutable;
  uint32_t    buf_len;         /* TYPE_BUF: N (in elements). 0 otherwise. */
} StructTypeField;

typedef struct {
  const char*     name;
  uint32_t        name_len;
  uint32_t        field_count;
  uint32_t        total_size;  /* total size including trailing padding (LP64 LE) */
  uint32_t        alignment;   /* max alignment of all fields */
  StructTypeField fields[];    /* flexible array member */
} StructTypeDef;

typedef enum {
  TYPE_SHAPE_NONE = 0,         /* reserved / slot 0 (dyn placeholder) */
  TYPE_SHAPE_STRUCT,           /* user-declared flat struct -- u.struct_def */
  TYPE_SHAPE_CTX,              /* ambient $ctx record -- u.struct_def */
  TYPE_SHAPE_BUF,              /* [Buf N T] -- u.buf.{len, elem_idx} */
  TYPE_SHAPE_PTR,              /* [Ptr T] -- u.ptr.pointee_idx */
  TYPE_SHAPE_SLICE,            /* [Slice T] -- u.slice.elem_idx ({ ptr: u64, len: u64 }) */
  TYPE_SHAPE_TYPED_ARR,        /* [Arr T] -- u.tarr.elem_idx (flat unboxed growable array) */
  TYPE_SHAPE_FNPTR             /* [FnPtr {P...} R] -- u.fnptr.{params_off, param_count, return_idx} */
} TypeShapeKind;

typedef struct {
  TypeShapeKind kind;
  union {
    StructTypeDef* struct_def;                   /* STRUCT, CTX */
    struct { uint32_t len;
             uint32_t elem_idx; } buf;           /* BUF */
    struct { uint32_t pointee_idx; } ptr;        /* PTR */
    struct { uint32_t elem_idx; } slice;         /* SLICE */
    struct { uint32_t elem_idx; } tarr;          /* TYPED_ARR */
    struct { uint32_t params_off;
             uint16_t param_count;
             uint32_t return_idx; } fnptr;       /* FNPTR */
  } u;
} TypeShape;

typedef struct StructTypeRegistry StructTypeRegistry;
struct StructTypeRegistry {
  StructTypeDef** defs;        /* defs[idx] -> StructTypeDef* (NULL for non-struct kinds) */
  TypeShape*      shapes;      /* shapes[idx] -- kind tag + payload */
  uint32_t        count;       /* next available idx (starts at 2; 0/1 reserved) */
  uint32_t        capacity;
  arena_t*        arena;       /* arena for StructTypeDef allocations (not owned) */
  uint32_t        ctx_type_idx;
  uint32_t*       fnptr_param_pool;
  uint32_t        fnptr_param_count;
  uint32_t        fnptr_param_cap;
};

/* --- Alignment / LP64 LE layout helpers --- */

static inline uint32_t jacl_align_up(uint32_t offset, uint32_t align) {
  if (align <= 1) return offset;
  return (offset + align - 1u) & ~(align - 1u);
}

static inline TypeShapeKind type_shape_kind(const StructTypeRegistry* reg,
                                             uint32_t idx) {
  if (!reg || idx >= reg->count) return TYPE_SHAPE_NONE;
  return reg->shapes[idx].kind;
}

static StructTypeDef* struct_registry__alloc_def(StructTypeRegistry* reg,
                                                  uint32_t field_count) {
  size_t sz = sizeof(StructTypeDef) + field_count * sizeof(StructTypeField);
  return (StructTypeDef*)arena_alloc(reg->arena, sz);
}

static bool struct_registry__grow(StructTypeRegistry* reg) {
  if (reg->count < reg->capacity) return true;
  uint32_t new_cap = reg->capacity * 2;
  if (new_cap < STRUCT_REGISTRY_INIT_CAP) new_cap = STRUCT_REGISTRY_INIT_CAP;
  if (new_cap >= SHAPES_SCALAR_VEC_BASE) return false;
  StructTypeDef** new_defs = (StructTypeDef**)realloc(reg->defs,
      new_cap * sizeof(StructTypeDef*));
  if (!new_defs) return false;
  TypeShape* new_shapes = (TypeShape*)realloc(reg->shapes,
      new_cap * sizeof(TypeShape));
  if (!new_shapes) { reg->defs = new_defs; return false; }
  for (uint32_t i = reg->capacity; i < new_cap; i++) {
    new_defs[i] = NULL;
    new_shapes[i].kind = TYPE_SHAPE_NONE;
    new_shapes[i].u.struct_def = NULL;
  }
  reg->defs = new_defs;
  reg->shapes = new_shapes;
  reg->capacity = new_cap;
  return true;
}

static void struct_registry__init(StructTypeRegistry* reg, arena_t* arena) {
  reg->arena = arena;
  reg->capacity = STRUCT_REGISTRY_INIT_CAP;
  reg->defs = (StructTypeDef**)calloc(reg->capacity, sizeof(StructTypeDef*));
  reg->shapes = (TypeShape*)calloc(reg->capacity, sizeof(TypeShape));
  reg->count = 2; /* slot 0: dyn placeholder; slot 1: ctx */
  reg->ctx_type_idx = 1;
  reg->fnptr_param_pool = NULL;
  reg->fnptr_param_count = 0;
  reg->fnptr_param_cap = 0;
}

static void struct_registry__init_at_offset(StructTypeRegistry* reg,
                                             uint32_t start_count) {
  reg->arena = NULL;
  reg->capacity = start_count + STRUCT_REGISTRY_INIT_CAP;
  reg->defs = (StructTypeDef**)calloc(reg->capacity, sizeof(StructTypeDef*));
  reg->shapes = (TypeShape*)calloc(reg->capacity, sizeof(TypeShape));
  reg->count = start_count;
  reg->ctx_type_idx = 0;
  reg->fnptr_param_pool = NULL;
  reg->fnptr_param_count = 0;
  reg->fnptr_param_cap = 0;
}

static void struct_registry__destroy(StructTypeRegistry* reg) {
  if (!reg) return;
  free(reg->defs);
  free(reg->shapes);
  free(reg->fnptr_param_pool);
  reg->defs = NULL;
  reg->shapes = NULL;
  reg->fnptr_param_pool = NULL;
  reg->fnptr_param_count = 0;
  reg->fnptr_param_cap = 0;
  reg->count = 0;
  reg->capacity = 0;
}

static uint32_t type_shape_intern_buf(StructTypeRegistry* reg,
                                       uint32_t len, uint32_t elem_idx) {
  if (!reg) return UINT32_MAX;
  for (uint32_t i = 1; i < reg->count; i++) {
    if (reg->shapes[i].kind == TYPE_SHAPE_BUF &&
        reg->shapes[i].u.buf.len == len &&
        reg->shapes[i].u.buf.elem_idx == elem_idx) {
      return i;
    }
  }
  if (!struct_registry__grow(reg)) return UINT32_MAX;
  uint32_t idx = reg->count++;
  reg->defs[idx] = NULL;
  reg->shapes[idx].kind = TYPE_SHAPE_BUF;
  reg->shapes[idx].u.buf.len = len;
  reg->shapes[idx].u.buf.elem_idx = elem_idx;
  return idx;
}

static uint32_t type_shape_intern_ptr(StructTypeRegistry* reg,
                                       uint32_t pointee_idx) {
  if (!reg) return UINT32_MAX;
  for (uint32_t i = 1; i < reg->count; i++) {
    if (reg->shapes[i].kind == TYPE_SHAPE_PTR &&
        reg->shapes[i].u.ptr.pointee_idx == pointee_idx) {
      return i;
    }
  }
  if (!struct_registry__grow(reg)) return UINT32_MAX;
  uint32_t idx = reg->count++;
  reg->defs[idx] = NULL;
  reg->shapes[idx].kind = TYPE_SHAPE_PTR;
  reg->shapes[idx].u.ptr.pointee_idx = pointee_idx;
  return idx;
}

static uint32_t type_shape_intern_slice(StructTypeRegistry* reg,
                                         uint32_t elem_idx) {
  if (!reg) return UINT32_MAX;
  for (uint32_t i = 1; i < reg->count; i++) {
    if (reg->shapes[i].kind == TYPE_SHAPE_SLICE &&
        reg->shapes[i].u.slice.elem_idx == elem_idx) {
      return i;
    }
  }
  if (!struct_registry__grow(reg)) return UINT32_MAX;
  uint32_t idx = reg->count++;
  reg->defs[idx] = NULL;
  reg->shapes[idx].kind = TYPE_SHAPE_SLICE;
  reg->shapes[idx].u.slice.elem_idx = elem_idx;
  return idx;
}

static uint32_t type_shape_intern_typed_arr(StructTypeRegistry* reg,
                                            uint32_t elem_idx) {
  if (!reg) return UINT32_MAX;
  for (uint32_t i = 1; i < reg->count; i++) {
    if (reg->shapes[i].kind == TYPE_SHAPE_TYPED_ARR &&
        reg->shapes[i].u.tarr.elem_idx == elem_idx) {
      return i;
    }
  }
  if (!struct_registry__grow(reg)) return UINT32_MAX;
  uint32_t idx = reg->count++;
  reg->defs[idx] = NULL;
  reg->shapes[idx].kind = TYPE_SHAPE_TYPED_ARR;
  reg->shapes[idx].u.tarr.elem_idx = elem_idx;
  return idx;
}

static uint32_t type_shape_intern_fnptr(StructTypeRegistry* reg,
                                        const uint32_t* param_idxs,
                                        uint16_t param_count,
                                        uint32_t return_idx) {
  if (!reg) return UINT32_MAX;
  for (uint32_t i = 1; i < reg->count; i++) {
    if (reg->shapes[i].kind != TYPE_SHAPE_FNPTR) continue;
    if (reg->shapes[i].u.fnptr.param_count != param_count) continue;
    if (reg->shapes[i].u.fnptr.return_idx != return_idx) continue;
    uint32_t off = reg->shapes[i].u.fnptr.params_off;
    bool same = true;
    for (uint16_t k = 0; k < param_count; k++) {
      if (reg->fnptr_param_pool[off + k] != param_idxs[k]) { same = false; break; }
    }
    if (same) return i;
  }
  if (!struct_registry__grow(reg)) return UINT32_MAX;
  uint32_t off = reg->fnptr_param_count;
  if (reg->fnptr_param_count + param_count > reg->fnptr_param_cap) {
    uint32_t new_cap = reg->fnptr_param_cap ? reg->fnptr_param_cap * 2 : 16;
    while (new_cap < reg->fnptr_param_count + param_count) new_cap *= 2;
    uint32_t* np = (uint32_t*)realloc(reg->fnptr_param_pool,
                                      new_cap * sizeof(uint32_t));
    if (!np) return UINT32_MAX;
    reg->fnptr_param_pool = np;
    reg->fnptr_param_cap = new_cap;
  }
  for (uint16_t k = 0; k < param_count; k++)
    reg->fnptr_param_pool[off + k] = param_idxs[k];
  reg->fnptr_param_count += param_count;
  uint32_t idx = reg->count++;
  reg->defs[idx] = NULL;
  reg->shapes[idx].kind = TYPE_SHAPE_FNPTR;
  reg->shapes[idx].u.fnptr.params_off = off;
  reg->shapes[idx].u.fnptr.param_count = param_count;
  reg->shapes[idx].u.fnptr.return_idx = return_idx;
  return idx;
}

/* LP64 little-endian C-ABI size for a JaclType. */
uint32_t struct__type_size(JaclType t, StructTypeRegistry* reg, uint32_t struct_idx) {
  switch (t) {
    case TYPE_NIL:       return 0;
    case TYPE_BOOL:
    case TYPE_I8:
    case TYPE_U8:        return 1;
    case TYPE_I16:
    case TYPE_U16:       return 2;
    case TYPE_I32:
    case TYPE_U32:
    case TYPE_F32:       return 4;
    case TYPE_I64:
    case TYPE_U64:
    case TYPE_F64:
    case TYPE_PTR:
    case TYPE_FNPTR:     return 8;
    case TYPE_SLICE:     return 16; /* { ptr: u64, len: u64 } */
    case TYPE_TYPED_ARR: return 24; /* { data: *T, len: u64, cap: u64 } */
    case TYPE_STRUCT:
      if (reg && struct_idx < reg->count && reg->defs[struct_idx]) {
        return reg->defs[struct_idx]->total_size;
      }
      return 8;
    default:             return 8;  /* dyn JaclVal */
  }
}

/* LP64 little-endian C-ABI alignment for a JaclType. */
uint32_t struct__type_align(JaclType t, StructTypeRegistry* reg, uint32_t struct_idx) {
  switch (t) {
    case TYPE_NIL:
    case TYPE_BOOL:
    case TYPE_I8:
    case TYPE_U8:        return 1;
    case TYPE_I16:
    case TYPE_U16:       return 2;
    case TYPE_I32:
    case TYPE_U32:
    case TYPE_F32:       return 4;
    case TYPE_I64:
    case TYPE_U64:
    case TYPE_F64:
    case TYPE_PTR:
    case TYPE_FNPTR:
    case TYPE_SLICE:
    case TYPE_TYPED_ARR: return 8;
    case TYPE_STRUCT:
      if (reg && struct_idx < reg->count && reg->defs[struct_idx]) {
        return reg->defs[struct_idx]->alignment;
      }
      return 8;
    default:             return 8;
  }
}

uint64_t compiler__encoding_byte_size(StructTypeRegistry* reg,
                                      uint32_t encoded) {
  if (JACL_IS_SCALAR_TYPE_IDX(encoded)) {
    return struct__type_size(JACL_TYPE_IDX_TO_SCALAR(encoded), NULL, 0);
  }
  if (!reg || encoded >= reg->count) return 0;
  TypeShape* shape = &reg->shapes[encoded];
  switch (shape->kind) {
    case TYPE_SHAPE_STRUCT:
    case TYPE_SHAPE_CTX:
      return shape->u.struct_def ? shape->u.struct_def->total_size : 0;
    case TYPE_SHAPE_BUF:
      return (uint64_t)shape->u.buf.len *
             compiler__encoding_byte_size(reg, shape->u.buf.elem_idx);
    case TYPE_SHAPE_PTR:
    case TYPE_SHAPE_FNPTR:
      return 8;
    case TYPE_SHAPE_SLICE:
      return 16;
    case TYPE_SHAPE_TYPED_ARR:
      return 24;
    default:
      return 0;
  }
}

uint32_t compiler__encoding_align(StructTypeRegistry* reg, uint32_t encoded) {
  if (JACL_IS_SCALAR_TYPE_IDX(encoded)) {
    return struct__type_align(JACL_TYPE_IDX_TO_SCALAR(encoded), NULL, 0);
  }
  if (!reg || encoded >= reg->count) return 1;
  TypeShape* shape = &reg->shapes[encoded];
  switch (shape->kind) {
    case TYPE_SHAPE_STRUCT:
    case TYPE_SHAPE_CTX:
      return shape->u.struct_def ? shape->u.struct_def->alignment : 1;
    case TYPE_SHAPE_BUF:
      return compiler__encoding_align(reg, shape->u.buf.elem_idx);
    case TYPE_SHAPE_PTR:
    case TYPE_SHAPE_FNPTR:
    case TYPE_SHAPE_SLICE:
    case TYPE_SHAPE_TYPED_ARR:
      return 8;
    default:
      return 1;
  }
}

#endif /* SHAPES_C */
