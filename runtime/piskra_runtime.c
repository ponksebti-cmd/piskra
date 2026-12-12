/* Piskra runtime implementation. See piskra_runtime.h. */
#include "piskra_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- generic refcount ---------- */

typedef struct {
    long rc;
    long len;
    long cap;
    long kind; /* only meaningful for arrays; strings ignore */
    void *data; /* only for arrays */
} Header;

void piskra_retain(void *ptr) {
    if (!ptr) return;
    ((Header *)ptr)->rc++;
}

static void array_release_elements(void *arr) {
    Header *h = (Header *)arr;
    if (h->kind == 3 && h->data) {
        long *slots = (long *)h->data;
        for (long i = 0; i < h->len; i++) {
            if (slots[i]) piskra_release((void *)slots[i]);
        }
    }
}

void piskra_release(void *ptr) {
    if (!ptr) return;
    Header *h = (Header *)ptr;
    if (--h->rc > 0) return;
    /* Distinguish String vs Array by magic? We store kind in Header for
     * arrays; strings have len in slot 1 and data inline. To tell them
     * apart we use a tag: arrays have cap>=0 and data pointer; strings
     * have inline bytes. Instead, the compiler only calls release on
     * objects it knows; we need a reliable discriminator.
     *
     * Solution: strings and arrays share the same header layout:
     *   rc, len, cap, kind, data
     * For strings: cap = -1, kind = -1, data = NULL, bytes follow header.
     * For arrays:  cap >= 0, kind in 0..3, data = malloc'd slots.
     * This keeps one release path.
     */
    if (h->cap >= 0) {
        array_release_elements(ptr);
        free(h->data);
    }
    free(ptr);
}

void piskra_free(void *ptr) { free(ptr); }

/* ---------- strings ---------- */

static void *str_alloc(long len) {
    Header *h = (Header *)malloc(sizeof(Header) + (size_t)len + 1);
    if (!h) { fprintf(stderr, "piskra: out of memory\n"); exit(1); }
    h->rc = 1;
    h->len = len;
    h->cap = -1;
    h->kind = -1;
    h->data = NULL;
    return h;
}

static const char *str_data(void *s) { return (const char *)((Header *)s + 1); }

void *piskra_str_new(const char *s) {
    long len = (long)strlen(s);
    void *r = str_alloc(len);
    memcpy((char *)((Header *)r + 1), s, (size_t)len + 1);
    return r;
}

void *piskra_str_from_int(long v) {
    char buf[32];
    snprintf(buf, sizeof buf, "%ld", v);
    return piskra_str_new(buf);
}

void *piskra_str_from_float(double v) {
    char buf[64];
    snprintf(buf, sizeof buf, "%.15g", v);
    return piskra_str_new(buf);
}

void *piskra_str_from_bool(long v) {
    return piskra_str_new(v ? "true" : "false");
}

void *piskra_str_concat(void *a, void *b) {
    Header *ha = (Header *)a, *hb = (Header *)b;
    long len = ha->len + hb->len;
    void *r = str_alloc(len);
    char *dst = (char *)((Header *)r + 1);
    memcpy(dst, str_data(a), (size_t)ha->len);
    memcpy(dst + ha->len, str_data(b), (size_t)hb->len);
    dst[len] = '\0';
    return r;
}

long piskra_str_len(void *s) { return ((Header *)s)->len; }

long piskra_str_eq(void *a, void *b) {
    Header *ha = (Header *)a, *hb = (Header *)b;
    if (ha->len != hb->len) return 0;
    return memcmp(str_data(a), str_data(b), (size_t)ha->len) == 0 ? 1 : 0;
}

/* ---------- copies ---------- */

void *piskra_str_copy(void *s) {
    Header *h = (Header *)s;
    return piskra_str_new(str_data(s));
}

void *piskra_array_copy(void *arr) {
    Header *h = (Header *)arr;
    Header *r = (Header *)malloc(sizeof(Header));
    r->rc = 1;
    r->len = h->len;
    r->cap = h->cap;
    r->kind = h->kind;
    r->data = malloc(sizeof(long) * (size_t)h->cap);
    long *sd = (long *)h->data, *rd = (long *)r->data;
    for (long i = 0; i < h->len; i++) {
        if (h->kind == 3 && sd[i]) {
            piskra_retain((void *)sd[i]);
            rd[i] = sd[i];
        } else {
            rd[i] = sd[i];
        }
    }
    return r;
}

/* ---------- arrays ---------- */

void *piskra_array_new(long kind, long cap) {
    Header *h = (Header *)malloc(sizeof(Header));
    if (!h) { fprintf(stderr, "piskra: out of memory\n"); exit(1); }
    h->rc = 1;
    h->len = 0;
    h->cap = cap > 0 ? cap : 4;
    h->kind = kind;
    h->data = malloc(sizeof(long) * (size_t)h->cap);
    if (!h->data) { fprintf(stderr, "piskra: out of memory\n"); exit(1); }
    return h;
}

static void array_grow(Header *h) {
    long ncap = h->cap * 2;
    void *nd = realloc(h->data, sizeof(long) * (size_t)ncap);
    if (!nd) { fprintf(stderr, "piskra: out of memory\n"); exit(1); }
    h->data = nd;
    h->cap = ncap;
}

void piskra_array_push(void *arr, long val) {
    Header *h = (Header *)arr;
    if (h->len >= h->cap) array_grow(h);
    if (h->kind == 3 && val) piskra_retain((void *)val);
    ((long *)h->data)[h->len++] = val;
}

void piskra_array_push_float(void *arr, double val) {
    Header *h = (Header *)arr;
    if (h->len >= h->cap) array_grow(h);
    long bits; memcpy(&bits, &val, 8);
    ((long *)h->data)[h->len++] = bits;
}

long piskra_array_pop(void *arr) {
    Header *h = (Header *)arr;
    if (h->len <= 0) piskra_panic("array pop from empty array");
    return ((long *)h->data)[--h->len];
}

double piskra_array_pop_float(void *arr) {
    long bits = piskra_array_pop(arr);
    double v; memcpy(&v, &bits, 8); return v;
}

long piskra_array_len(void *arr) { return ((Header *)arr)->len; }

static void check_bounds(Header *h, long idx) {
    if (idx < 0 || idx >= h->len) {
        char buf[128];
        snprintf(buf, sizeof buf, "array index %ld out of bounds (len %ld)", idx, h->len);
        piskra_panic(buf);
    }
}

long piskra_array_get(void *arr, long idx) {
    Header *h = (Header *)arr;
    check_bounds(h, idx);
    return ((long *)h->data)[idx];
}

double piskra_array_get_float(void *arr, long idx) {
    long bits = piskra_array_get(arr, idx);
    double v; memcpy(&v, &bits, 8); return v;
}

void piskra_array_set(void *arr, long idx, long val) {
    Header *h = (Header *)arr;
    check_bounds(h, idx);
    long *slots = (long *)h->data;
    if (h->kind == 3) {
        if (val) piskra_retain((void *)val);
        if (slots[idx]) piskra_release((void *)slots[idx]);
    }
    slots[idx] = val;
}

void piskra_array_set_float(void *arr, long idx, double val) {
    long bits; memcpy(&bits, &val, 8);
    piskra_array_set(arr, idx, bits);
}

/* ---------- structs ---------- */

void *piskra_new_struct(long size_bytes) {
    void *p = malloc((size_t)size_bytes);
    if (!p) { fprintf(stderr, "piskra: out of memory\n"); exit(1); }
    memset(p, 0, (size_t)size_bytes);
    return p;
}

/* ---------- printing / io ---------- */

void piskra_print_int(long v) { printf("%ld\n", v); fflush(stdout); }
void piskra_print_float(double v) { printf("%.15g\n", v); fflush(stdout); }
void piskra_print_bool(long v) { printf("%s\n", v ? "true" : "false"); fflush(stdout); }
void piskra_print_str(void *s) { printf("%s\n", str_data(s)); fflush(stdout); }

void *piskra_read_line(void) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t n = getline(&line, &cap, stdin);
    if (n < 0) { free(line); return piskra_str_new(""); }
    while (n > 0 && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = '\0';
    void *r = piskra_str_new(line);
    free(line);
    return r;
}

/* ---------- conversions ---------- */

long piskra_to_int_float(double v) { return (long)v; }
double piskra_to_float_int(long v) { return (double)v; }
long piskra_bool_to_int(long v) { return v ? 1 : 0; }
long piskra_parse_int(void *s) { return strtol(str_data(s), NULL, 10); }
double piskra_parse_float(void *s) { return strtod(str_data(s), NULL); }

/* ---------- errors ---------- */

void piskra_panic(const char *msg) {
    fprintf(stderr, "piskra: panic: %s\n", msg);
    exit(1);
}

void piskra_assert(long cond, const char *msg) {
    if (!cond) piskra_panic(msg ? msg : "assertion failed");
}
