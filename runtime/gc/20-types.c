/* ---- Structs and constants: layout of the slot, slab and region tables [rt:types] ---
 *
 * Every later section reads and writes these fields. The type descriptor is the only source that knows which words are pointers at mark time (obligation 4),
 * so it is fixed before any code. */

/* The reference-slot layout of a type: nptr reference fields at offsets off[k]. off points to a separate
 * uint32_t table, so the entry count has no ceiling. The allocation site hands the descriptor to the runtime with the slot, and marking walks the object's own
 * descriptor (obligation 4).
 *
 * `stride` makes the map **repeated**: 0 means off[] are offsets in the slot (one object), and a nonzero value means the slot holds a block of
 * elements laid out every stride bytes, with off[] relative to each element. The element count is the slot's payload size divided by the stride, so
 * `new T[n]` / `alloc<T>(n)` -- whose n is a runtime value -- get an exact map instead of a word-by-word scan. A single-object descriptor
 * writes 0 here, so the field is always initialized explicitly (no -Wmissing-field-initializers warning at the definition).
 *
 * A slot stores a **type number** (16 bits), not a descriptor pointer: a descriptor pointer is 8 bytes per slot, the largest per-slot metadata in this runtime.
 * The number-to-descriptor mapping lives in the slab's **small type table** `ttab` (deduplicated by pointer
 * equality) -- a slab is one size class, usually fed by one or two allocation sites, so a lookup is one comparison.
 * Number meaning: 0 = no descriptor (a data object, no reference fields); 1 = `EXTC_RC_CONSERVATIVE` (fallback,
 * always that one table cell); >=2 = a `ttab` index.
 *
 * EXTC_RC_CONSERVATIVE is the fallback descriptor: which words of the object are pointers is unknown, so marking scans every word of the slot
 * as a candidate pointer. It is emitted when the element type's reference fields cannot be enumerated statically (enum payloads, generic enums,
 * type parameters) or when one element has more than 32 of them. Conservative marking only keeps too much, never misses. */
typedef struct ExtcRcType {
    uint32_t nptr;
    const uint32_t *off;
    uint32_t stride;   /* 0 = off[] are slot offsets; > 0 = the slot repeats one element every stride bytes (off[] relative to the element) */
#ifdef EXTC_RC_FIXED_REPEAT
    uint32_t elements;   /* bounded inline run, excluding any scalar prefix or suffix */
#endif
#ifdef EXTC_RC_INDEXED_MAP
    size_t (*offsetAt)(uint32_t);   /* repeated layout only, in place of off[] */
#endif
} ExtcRcType;
#define EXTC_RC_CONSERVATIVE ((const ExtcRcType *)-1)
/* Elements a descriptor covers in a slot whose payload is ss bytes: one, or the repeat count of a repeated map. The slot payload is the
 * request rounded up to the 16-byte floor (page-rounded for huge blocks) and zeroed whole before it is handed out, so the floor division can
 * include at most one partial element of zeroed padding -- never a word the program wrote, and a zero word pushes nothing. */
__attribute__((unused)) static inline size_t extc_rc_descElems(const ExtcRcType *t, size_t ss) {
#ifdef EXTC_RC_FIXED_REPEAT
    if (t->elements) return t->elements;   /* skip:fixed-repeat */
#endif
    return t->stride ? ss / (size_t)t->stride : 1;
}
/* Byte offset of reference field k of element e inside the slot payload. */
__attribute__((unused)) static inline size_t extc_rc_descOffset(const ExtcRcType *t, size_t e, uint32_t k) {
#ifdef EXTC_RC_INDEXED_MAP
    if (t->offsetAt) return e * (size_t)t->stride + t->offsetAt(k);   /* skip:rt-indexed-offset */
#endif
    return e * (size_t)t->stride + (size_t)t->off[k];
}
/* Hash bucket count of the size-class table (a power of two): the allocation fallback looks up the has-a-free-slot slab chain by slot stride, see extc_rc_classBucket. */
#define EXTC_RC_CLS_BUCKETS 32u

typedef struct ExtcRcSlab ExtcRcSlab;
typedef struct ExtcRcRegion ExtcRcRegion;
