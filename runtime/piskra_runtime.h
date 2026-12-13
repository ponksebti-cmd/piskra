/* Piskra runtime — ARC heap objects + stdlib helpers.
 *
 * Memory model (Swift-inspired, simplified for v1):
 *  - Value types (Int, Float, Bool, structs) are copied on assignment.
 *  - Reference types (String, Array) are heap objects with a refcount
 *    header at offset 0. The compiler inserts retain/release (ARC).
 *  - Structs are heap-allocated value objects: assignment deep-copies
 *    (retaining reference-typed fields), release frees.
 *
 * All functions use the C ABI so QBE-generated code can call them.
 */
#ifndef PISKRA_RUNTIME_H
#define PISKRA_RUNTIME_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- generic refcount ---- */
void piskra_retain(void *ptr);
void piskra_release(void *ptr);   /* frees when rc hits 0 (handles String/Array) */
void piskra_free(void *ptr);      /* plain free (structs) */

/* ---- strings: { long rc; long len; char data[len+1]; } ---- */
void *piskra_str_new(const char *s);
void *piskra_str_from_int(long v);
void *piskra_str_from_float(double v);
void *piskra_str_from_bool(long v);
void *piskra_str_concat(void *a, void *b); /* new owned string */
long  piskra_str_len(void *s);
long  piskra_str_eq(void *a, void *b);    /* 1 if equal */

/* ---- arrays: { long rc; long len; long cap; long kind; void *data; }
 * kind: 0=Int 1=Float 2=Bool 3=String. Elements are 8-byte slots.
 */
void *piskra_array_new(long kind, long cap);
void  piskra_array_push(void *arr, long val); /* val bits: int/bool/string ptr; float via cast */
void  piskra_array_push_float(void *arr, double val);
long  piskra_array_pop(void *arr);            /* transfers ownership for String */
double piskra_array_pop_float(void *arr);
long  piskra_array_len(void *arr);
long  piskra_array_get(void *arr, long idx);
double piskra_array_get_float(void *arr, long idx);
void  piskra_array_set(void *arr, long idx, long val);
void  piskra_array_set_float(void *arr, long idx, double val);

/* ---- structs ---- */
void *piskra_new_struct(long size_bytes);

/* ---- printing / io ---- */
void piskra_print_int(long v);
void piskra_print_float(double v);
void piskra_print_bool(long v);
void piskra_print_str(void *s);
void *piskra_read_line(void); /* owned String, "" on EOF */

/* ---- deep copies (used for bindings and parameters) ---- */
void *piskra_str_copy(void *s);
void *piskra_array_copy(void *arr);   /* copies header; String elements are retained */

/* ---- conversions ---- */
long   piskra_to_int_float(double v);
double piskra_to_float_int(long v);
long   piskra_bool_to_int(long v);
long   piskra_parse_int(void *s);
double piskra_parse_float(void *s);

/* ---- errors ---- */
void piskra_panic(const char *msg); /* prints to stderr, exit(1) */
void piskra_assert(long cond, const char *msg);

#ifdef __cplusplus
}
#endif

#endif
