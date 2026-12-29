/*
 * JACL Unified Schema Registry & Canonical Pre-Order Unir Table Builder (#371)
 *
 * Bridges Type System v2 flat structs and rich Unir schemas (`text`, `bytes`,
 * `optional`, `list`, `array`, `sum`, `secret<T>`, `Decimal64(S)`, `Decimal128(S)`).
 *
 * Pre-order DFS matches `unir-schemac/src/build.rs` identically:
 * a type takes the next index when first reached, before its fields/variants/element
 * are emitted, and a type reached twice shares one entry. Root is always index 0.
 */

#ifndef JACL_SCHEMA_C
#define JACL_SCHEMA_C

#define SCHEMA_MAX_DECLS    128
#define SCHEMA_MAX_TYPES    256
#define SCHEMA_MAX_MEMBERS  64
#define SCHEMA_KEY_MAX      192

typedef enum {
  SCHEMA_KIND_STRUCT = 0,
  SCHEMA_KIND_SUM    = 1,
  SCHEMA_KIND_ALIAS  = 2
} SchemaKind;

typedef enum {
  STYPE_PRIM = 0,     /* unit primitive: bool, u8..i64, f32, f64, bytes, text, timestamp, blob, region, post, notification */
  STYPE_STRUCT,       /* struct { name, fields: [(name, type_idx)] } */
  STYPE_SUM,          /* sum { name, tag_bytes, variants: [(name, has_type, type_idx)] } */
  STYPE_LIST,         /* list(elem_idx) */
  STYPE_ARRAY,        /* array { elem: elem_idx, len } */
  STYPE_OPTIONAL,     /* optional(elem_idx) */
  STYPE_SECRET,       /* secret(elem_idx) */
  STYPE_DECIMAL64,    /* decimal64(scale) */
  STYPE_DECIMAL128    /* decimal128(scale) */
} SchemaTypeTag;

typedef struct {
  SchemaTypeTag tag;
  const char*   name;
  uint32_t      name_len;
  uint32_t      elem_idx;     /* LIST, ARRAY, OPTIONAL, SECRET */
  uint32_t      array_len;    /* ARRAY length, or DECIMAL scale (u8) */
  uint8_t       tag_bytes;    /* SUM tag width (1, 2, or 4) */
  uint32_t      member_count; /* STRUCT fields or SUM variants */
  const char*   member_names[SCHEMA_MAX_MEMBERS];
  uint32_t      member_name_lens[SCHEMA_MAX_MEMBERS];
  uint8_t       member_has_type[SCHEMA_MAX_MEMBERS];
  uint32_t      member_type_idxs[SCHEMA_MAX_MEMBERS];
} SchemaTypeEntry;

typedef struct {
  SchemaTypeEntry entries[SCHEMA_MAX_TYPES];
  char            keys[SCHEMA_MAX_TYPES][SCHEMA_KEY_MAX];
  uint32_t        key_lens[SCHEMA_MAX_TYPES];
  uint32_t        count;
  uint8_t         profile;
  uint32_t        root_idx;
} SchemaTable;

typedef struct {
  const char* name;
  uint32_t    name_len;
  AstNode*    node; /* AST_DEFSCHEMA or AST_DEFSTRUCT */
} SchemaDeclRef;

typedef struct {
  SchemaDeclRef decls[SCHEMA_MAX_DECLS];
  uint32_t      count;
} SchemaRegistry;

static bool schema__is_unir_prim(const char* s, uint32_t len) {
  static const char* const prims[] = {
    "bool", "u8", "u16", "u32", "u64",
    "i8", "i16", "i32", "i64", "f32", "f64",
    "bytes", "text", "timestamp", "blob",
    "region", "post", "notification"
  };
  for (size_t i = 0; i < sizeof(prims) / sizeof(prims[0]); i++) {
    size_t pl = strlen(prims[i]);
    if (pl == len && memcmp(s, prims[i], len) == 0) return true;
  }
  return false;
}

static bool schema__is_flat_prim(const char* s, uint32_t len) {
  static const char* const prims[] = {
    "bool", "u8", "u16", "u32", "u64",
    "i8", "i16", "i32", "i64", "f32", "f64"
  };
  for (size_t i = 0; i < sizeof(prims) / sizeof(prims[0]); i++) {
    size_t pl = strlen(prims[i]);
    if (pl == len && memcmp(s, prims[i], len) == 0) return true;
  }
  return false;
}

void schema_reg_init(SchemaRegistry* reg) {
  reg->count = 0;
}

void schema_reg_add(SchemaRegistry* reg, AstNode* node) {
  if (!reg || !node) return;
  const char* nm = NULL;
  uint32_t nl = 0;
  if (node->type == AST_DEFSCHEMA) {
    nm = node->data.defschema.name;
    nl = node->data.defschema.name_len;
  } else if (node->type == AST_DEFSTRUCT) {
    nm = node->data.defstruct.name;
    nl = node->data.defstruct.name_len;
  } else {
    return;
  }
  for (uint32_t i = 0; i < reg->count; i++) {
    if (reg->decls[i].name_len == nl && memcmp(reg->decls[i].name, nm, nl) == 0) {
      reg->decls[i].node = node;
      return;
    }
  }
  if (reg->count < SCHEMA_MAX_DECLS) {
    reg->decls[reg->count].name = nm;
    reg->decls[reg->count].name_len = nl;
    reg->decls[reg->count].node = node;
    reg->count++;
  }
}

void schema_reg_collect(SchemaRegistry* reg, AstNode** nodes, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (!nodes[i]) continue;
    if (nodes[i]->type == AST_DEFSCHEMA || nodes[i]->type == AST_DEFSTRUCT) {
      schema_reg_add(reg, nodes[i]);
    }
  }
}

AstNode* schema_reg_find(const SchemaRegistry* reg, const char* name, uint32_t len) {
  if (!reg || !name || len == 0) return NULL;
  for (uint32_t i = 0; i < reg->count; i++) {
    if (reg->decls[i].name_len == len && memcmp(reg->decls[i].name, name, len) == 0) {
      return reg->decls[i].node;
    }
  }
  return NULL;
}

/* Parse a canonical type expression prefix `tag{...}`, splitting out inner string. */
static bool schema__split_wrapper(const char* s, uint32_t len, const char* prefix,
                                  const char** inner, uint32_t* inner_len) {
  size_t pl = strlen(prefix);
  if (len <= pl + 2) return false;
  if (memcmp(s, prefix, pl) != 0 || s[pl] != '{' || s[len - 1] != '}') return false;
  *inner = s + pl + 1;
  *inner_len = len - (uint32_t)pl - 2;
  return true;
}

/* Split `N,T` at the top-level comma (depth 0 w.r.t. `{}`). */
static bool schema__split_array_args(const char* inner, uint32_t inner_len,
                                     uint32_t* out_n, const char** out_elem, uint32_t* out_elem_len) {
  uint32_t comma = UINT32_MAX;
  int depth = 0;
  for (uint32_t i = 0; i < inner_len; i++) {
    if (inner[i] == '{') depth++;
    else if (inner[i] == '}') depth--;
    else if (inner[i] == ',' && depth == 0) { comma = i; break; }
  }
  if (comma == UINT32_MAX || comma == 0 || comma + 1 >= inner_len) return false;
  uint64_t n = 0;
  for (uint32_t i = 0; i < comma; i++) {
    if (inner[i] < '0' || inner[i] > '9') return false;
    n = n * 10 + (uint64_t)(inner[i] - '0');
    if (n > UINT32_MAX) return false;
  }
  *out_n = (uint32_t)n;
  *out_elem = inner + comma + 1;
  *out_elem_len = inner_len - comma - 1;
  return true;
}

static bool schema__parse_u32(const char* s, uint32_t len, uint32_t* out) {
  if (len == 0) return false;
  uint64_t v = 0;
  for (uint32_t i = 0; i < len; i++) {
    if (s[i] < '0' || s[i] > '9') return false;
    v = v * 10 + (uint64_t)(s[i] - '0');
    if (v > UINT32_MAX) return false;
  }
  *out = (uint32_t)v;
  return true;
}

/* Recursively check if a type expression is a Type System v2 flat static type. */
static bool schema__type_is_flat(const SchemaRegistry* reg, const char* t, uint32_t tl, int depth) {
  if (depth > 32 || !t || tl == 0) return false;
  if (schema__is_flat_prim(t, tl)) return true;
  const char* inner = NULL;
  uint32_t ilen = 0;
  if (schema__split_wrapper(t, tl, "Buf", &inner, &ilen) ||
      schema__split_wrapper(t, tl, "array", &inner, &ilen)) {
    uint32_t n = 0;
    const char* elem = NULL; uint32_t elen = 0;
    if (!schema__split_array_args(inner, ilen, &n, &elem, &elen) || n == 0) return false;
    return schema__type_is_flat(reg, elem, elen, depth + 1);
  }
  if (schema__split_wrapper(t, tl, "Ptr", &inner, &ilen) ||
      schema__split_wrapper(t, tl, "Slice", &inner, &ilen) ||
      schema__split_wrapper(t, tl, "Arr", &inner, &ilen) ||
      schema__split_wrapper(t, tl, "FnPtr", &inner, &ilen)) {
    return true;
  }
  AstNode* ref = schema_reg_find(reg, t, tl);
  if (!ref) return false;
  if (ref->type == AST_DEFSTRUCT) return true;
  if (ref->type == AST_DEFSCHEMA && ref->data.defschema.kind == SCHEMA_KIND_STRUCT &&
      ref->data.defschema.entry_count > 0) {
    for (uint32_t i = 0; i < ref->data.defschema.entry_count; i++) {
      if (!schema__type_is_flat(reg, ref->data.defschema.entry_types[i],
                                ref->data.defschema.entry_type_lens[i], depth + 1)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

bool schema_is_flat_struct(const SchemaRegistry* reg, AstNode* node) {
  if (!node || node->type != AST_DEFSCHEMA) return false;
  if (node->data.defschema.kind != SCHEMA_KIND_STRUCT) return false;
  if (node->data.defschema.entry_count == 0) return false;
  for (uint32_t i = 0; i < node->data.defschema.entry_count; i++) {
    if (!schema__type_is_flat(reg, node->data.defschema.entry_types[i],
                              node->data.defschema.entry_type_lens[i], 0)) {
      return false;
    }
  }
  return true;
}

/* Convert schema field type string to Type System v2 field type string (only rewrites
 * `array{N,T}` -> `Buf{N,T}` recursively). */
static const char* schema_to_v2_field_type(arena_t* arena, const char* t, uint32_t tl, uint32_t* out_len) {
  const char* inner = NULL; uint32_t ilen = 0;
  if (schema__split_wrapper(t, tl, "array", &inner, &ilen)) {
    uint32_t n = 0; const char* elem = NULL; uint32_t elen = 0;
    if (schema__split_array_args(inner, ilen, &n, &elem, &elen)) {
      uint32_t sub_len = 0;
      const char* sub = schema_to_v2_field_type(arena, elem, elen, &sub_len);
      char buf[256];
      int r = snprintf(buf, sizeof(buf), "Buf{%u,%.*s}", n, (int)sub_len, sub);
      if (r > 0 && (uint32_t)r < sizeof(buf)) {
        char* copy = (char*)arena_alloc(arena, (uint32_t)r + 1);
        memcpy(copy, buf, (uint32_t)r);
        copy[r] = '\0';
        *out_len = (uint32_t)r;
        return copy;
      }
    }
  }
  *out_len = tl;
  return t;
}

static int schema__find_key(const SchemaTable* tbl, const char* key, uint32_t klen) {
  for (uint32_t i = 0; i < tbl->count; i++) {
    if (tbl->key_lens[i] == klen && memcmp(tbl->keys[i], key, klen) == 0) {
      return (int)i;
    }
  }
  return -1;
}

/* Normalize `Buf{N,T}` -> `array{N,T}` so dedup keys match Unir canonically. */
static uint32_t schema__canon_key(const char* t, uint32_t tl, char* out, uint32_t cap) {
  const char* inner = NULL; uint32_t ilen = 0;
  if (schema__split_wrapper(t, tl, "Buf", &inner, &ilen)) {
    uint32_t n = 0; const char* elem = NULL; uint32_t elen = 0;
    if (schema__split_array_args(inner, ilen, &n, &elem, &elen)) {
      char sub[SCHEMA_KEY_MAX];
      uint32_t sl = schema__canon_key(elem, elen, sub, sizeof(sub));
      int r = snprintf(out, cap, "array{%u,%.*s}", n, (int)sl, sub);
      return (r > 0 && (uint32_t)r < cap) ? (uint32_t)r : 0;
    }
  }
  if (tl >= cap) return 0;
  memcpy(out, t, tl);
  out[tl] = '\0';
  return tl;
}

static int32_t schema__emit_type(const SchemaRegistry* reg, SchemaTable* tbl,
                                 const char* t, uint32_t tl,
                                 char* err, size_t err_cap, int depth) {
  if (depth > 64) {
    if (err && err_cap) snprintf(err, err_cap, "schema type nesting too deep");
    return -1;
  }
  char ckey[SCHEMA_KEY_MAX];
  uint32_t cklen = schema__canon_key(t, tl, ckey, sizeof(ckey));
  if (cklen == 0) {
    if (err && err_cap) snprintf(err, err_cap, "schema type name too long");
    return -1;
  }
  int existing = schema__find_key(tbl, ckey, cklen);
  if (existing >= 0) return (int32_t)existing;

  /* Resolve named alias before reserving slot, matching unir-schemac. */
  AstNode* decl = schema_reg_find(reg, ckey, cklen);
  if (decl && decl->type == AST_DEFSCHEMA && decl->data.defschema.kind == SCHEMA_KIND_ALIAS) {
    return schema__emit_type(reg, tbl,
                             decl->data.defschema.target_type,
                             decl->data.defschema.target_type_len,
                             err, err_cap, depth + 1);
  }

  if (tbl->count >= SCHEMA_MAX_TYPES) {
    if (err && err_cap) snprintf(err, err_cap, "schema exceeds max %d types", SCHEMA_MAX_TYPES);
    return -1;
  }

  /* Pre-order reservation: reserve slot `idx` BEFORE emitting children. */
  uint32_t idx = tbl->count++;
  memcpy(tbl->keys[idx], ckey, cklen + 1);
  tbl->key_lens[idx] = cklen;
  memset(&tbl->entries[idx], 0, sizeof(tbl->entries[idx]));

  if (schema__is_unir_prim(ckey, cklen)) {
    tbl->entries[idx].tag = STYPE_PRIM;
    tbl->entries[idx].name = tbl->keys[idx];
    tbl->entries[idx].name_len = cklen;
    return (int32_t)idx;
  }

  const char* inner = NULL; uint32_t ilen = 0;
  if (schema__split_wrapper(ckey, cklen, "list", &inner, &ilen)) {
    int32_t e = schema__emit_type(reg, tbl, inner, ilen, err, err_cap, depth + 1);
    if (e < 0) return -1;
    tbl->entries[idx].tag = STYPE_LIST;
    tbl->entries[idx].elem_idx = (uint32_t)e;
    return (int32_t)idx;
  }
  if (schema__split_wrapper(ckey, cklen, "optional", &inner, &ilen)) {
    int32_t e = schema__emit_type(reg, tbl, inner, ilen, err, err_cap, depth + 1);
    if (e < 0) return -1;
    tbl->entries[idx].tag = STYPE_OPTIONAL;
    tbl->entries[idx].elem_idx = (uint32_t)e;
    return (int32_t)idx;
  }
  if (schema__split_wrapper(ckey, cklen, "secret", &inner, &ilen)) {
    int32_t e = schema__emit_type(reg, tbl, inner, ilen, err, err_cap, depth + 1);
    if (e < 0) return -1;
    tbl->entries[idx].tag = STYPE_SECRET;
    tbl->entries[idx].elem_idx = (uint32_t)e;
    return (int32_t)idx;
  }
  if (schema__split_wrapper(ckey, cklen, "array", &inner, &ilen)) {
    uint32_t n = 0; const char* elem = NULL; uint32_t elen = 0;
    if (!schema__split_array_args(inner, ilen, &n, &elem, &elen)) {
      if (err && err_cap) snprintf(err, err_cap, "invalid array type '%.*s'", (int)cklen, ckey);
      return -1;
    }
    int32_t e = schema__emit_type(reg, tbl, elem, elen, err, err_cap, depth + 1);
    if (e < 0) return -1;
    tbl->entries[idx].tag = STYPE_ARRAY;
    tbl->entries[idx].elem_idx = (uint32_t)e;
    tbl->entries[idx].array_len = n;
    return (int32_t)idx;
  }
  if (schema__split_wrapper(ckey, cklen, "decimal64", &inner, &ilen)) {
    uint32_t scale = 0;
    if (!schema__parse_u32(inner, ilen, &scale) || scale > 18) {
      if (err && err_cap) snprintf(err, err_cap, "Decimal64 scale must be 0..18 in '%.*s'", (int)cklen, ckey);
      return -1;
    }
    tbl->entries[idx].tag = STYPE_DECIMAL64;
    tbl->entries[idx].array_len = scale;
    return (int32_t)idx;
  }
  if (schema__split_wrapper(ckey, cklen, "decimal128", &inner, &ilen)) {
    uint32_t scale = 0;
    if (!schema__parse_u32(inner, ilen, &scale) || scale > 38) {
      if (err && err_cap) snprintf(err, err_cap, "Decimal128 scale must be 0..38 in '%.*s'", (int)cklen, ckey);
      return -1;
    }
    tbl->entries[idx].tag = STYPE_DECIMAL128;
    tbl->entries[idx].array_len = scale;
    return (int32_t)idx;
  }

  if (decl && decl->type == AST_DEFSTRUCT) {
    uint32_t fc = decl->data.defstruct.field_count;
    if (fc > SCHEMA_MAX_MEMBERS) fc = SCHEMA_MAX_MEMBERS;
    uint32_t fidxs[SCHEMA_MAX_MEMBERS];
    for (uint32_t i = 0; i < fc; i++) {
      int32_t fi = schema__emit_type(reg, tbl,
                                     decl->data.defstruct.field_types[i],
                                     decl->data.defstruct.field_type_lens[i],
                                     err, err_cap, depth + 1);
      if (fi < 0) return -1;
      fidxs[i] = (uint32_t)fi;
    }
    SchemaTypeEntry* ent = &tbl->entries[idx];
    ent->tag = STYPE_STRUCT;
    ent->name = decl->data.defstruct.name;
    ent->name_len = decl->data.defstruct.name_len;
    ent->member_count = fc;
    for (uint32_t i = 0; i < fc; i++) {
      ent->member_names[i] = decl->data.defstruct.field_names[i];
      ent->member_name_lens[i] = decl->data.defstruct.field_name_lens[i];
      ent->member_has_type[i] = 1;
      ent->member_type_idxs[i] = fidxs[i];
    }
    return (int32_t)idx;
  }

  if (decl && decl->type == AST_DEFSCHEMA) {
    if (decl->data.defschema.kind == SCHEMA_KIND_STRUCT) {
      uint32_t fc = decl->data.defschema.entry_count;
      if (fc > SCHEMA_MAX_MEMBERS) fc = SCHEMA_MAX_MEMBERS;
      uint32_t fidxs[SCHEMA_MAX_MEMBERS];
      for (uint32_t i = 0; i < fc; i++) {
        int32_t fi = schema__emit_type(reg, tbl,
                                       decl->data.defschema.entry_types[i],
                                       decl->data.defschema.entry_type_lens[i],
                                       err, err_cap, depth + 1);
        if (fi < 0) return -1;
        fidxs[i] = (uint32_t)fi;
      }
      SchemaTypeEntry* ent = &tbl->entries[idx];
      ent->tag = STYPE_STRUCT;
      ent->name = decl->data.defschema.name;
      ent->name_len = decl->data.defschema.name_len;
      ent->member_count = fc;
      for (uint32_t i = 0; i < fc; i++) {
        ent->member_names[i] = decl->data.defschema.entry_names[i];
        ent->member_name_lens[i] = decl->data.defschema.entry_name_lens[i];
        ent->member_has_type[i] = 1;
        ent->member_type_idxs[i] = fidxs[i];
      }
      return (int32_t)idx;
    }
    if (decl->data.defschema.kind == SCHEMA_KIND_SUM) {
      uint32_t vc = decl->data.defschema.entry_count;
      if (vc > SCHEMA_MAX_MEMBERS) vc = SCHEMA_MAX_MEMBERS;
      uint32_t vidxs[SCHEMA_MAX_MEMBERS];
      uint8_t  vhas[SCHEMA_MAX_MEMBERS];
      for (uint32_t i = 0; i < vc; i++) {
        if (decl->data.defschema.entry_types[i] && decl->data.defschema.entry_type_lens[i] > 0) {
          int32_t vi = schema__emit_type(reg, tbl,
                                         decl->data.defschema.entry_types[i],
                                         decl->data.defschema.entry_type_lens[i],
                                         err, err_cap, depth + 1);
          if (vi < 0) return -1;
          vidxs[i] = (uint32_t)vi;
          vhas[i] = 1;
        } else {
          vidxs[i] = 0;
          vhas[i] = 0;
        }
      }
      SchemaTypeEntry* ent = &tbl->entries[idx];
      ent->tag = STYPE_SUM;
      ent->name = decl->data.defschema.name;
      ent->name_len = decl->data.defschema.name_len;
      ent->tag_bytes = decl->data.defschema.tag_bytes ? decl->data.defschema.tag_bytes : 1;
      ent->member_count = vc;
      for (uint32_t i = 0; i < vc; i++) {
        ent->member_names[i] = decl->data.defschema.entry_names[i];
        ent->member_name_lens[i] = decl->data.defschema.entry_name_lens[i];
        ent->member_has_type[i] = vhas[i];
        ent->member_type_idxs[i] = vidxs[i];
      }
      return (int32_t)idx;
    }
  }

  if (err && err_cap) {
    snprintf(err, err_cap, "unknown schema type '%.*s'", (int)cklen, ckey);
  }
  return -1;
}

bool schema_build_table(const SchemaRegistry* reg, const char* name, uint32_t name_len,
                        SchemaTable* out, char* err, size_t err_cap) {
  memset(out, 0, sizeof(*out));
  out->profile = 1; /* sequenced */
  AstNode* decl = schema_reg_find(reg, name, name_len);
  if (!decl) {
    if (err && err_cap) snprintf(err, err_cap, "unknown schema '%.*s'", (int)name_len, name);
    return false;
  }
  if (decl->type == AST_DEFSCHEMA) {
    out->profile = decl->data.defschema.profile;
  }
  int32_t root = schema__emit_type(reg, out, name, name_len, err, err_cap, 0);
  if (root < 0) return false;
  out->root_idx = (uint32_t)root;
  return true;
}

#endif /* JACL_SCHEMA_C */
