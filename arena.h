/*
 * arena.h — Single-header arena allocator (STB-style)
 *
 * USAGE
 * -----
 * In exactly ONE .c file, before including this header:
 *
 *   #define ARENA_IMPLEMENTATION
 *   #include "arena.h"
 *
 * In all other files just:
 *
 *   #include "arena.h"
 *
 * OPTIONS (define before ARENA_IMPLEMENTATION)
 *   #define ARENA_ASSERT(x)         custom assert          (default: <assert.h>)
 *   #define ARENA_MALLOC(n)         custom allocator       (default: malloc)
 *   #define ARENA_FREE(p)           custom free            (default: free)
 *   #define ARENA_OOM_HANDLER(sz)   called on alloc failure (default: assert)
 */

#ifndef ARENA_H
#define ARENA_H

#include <stddef.h>  /* size_t */
#include <stdarg.h>  /* va_list */

/* ------------------------------------------------------------------ */
/*  Public types                                                        */
/* ------------------------------------------------------------------ */

typedef struct ArenaChunk ArenaChunk;
struct ArenaChunk {
    ArenaChunk *next;
    size_t      cap;
    size_t      pos;
    char        buf[];   /* flexible array — data lives here */
};

typedef struct {
    ArenaChunk *head;
    size_t      chunk_size;
    size_t      total_allocd;
} Arena;

/* Lightweight non-owning string slice */
typedef struct {
    const char *ptr;
    size_t      len;
} Str;

/* Saved position for rollback */
typedef struct {
    ArenaChunk *chunk;
    size_t      pos;
} ArenaMark;

/* String builder — binds an arena to a growing string */
typedef struct {
    Arena *a;
    char  *s;
    size_t len;
} AStr;

#define astr_len(b) ((b).len)

/* Dynamic array backed by an arena */
typedef struct {
    Arena *a;
    void  *data;
    size_t len;
    size_t cap;
    size_t stride;
} AArr;

/* Type-safe AArr helpers */
#define aarr_push_val(arr, T, val) (*(T *)aarr_push(arr, &(T){val}))
#define aarr_get(arr, T, i)        (*(T *)aarr_at(arr, i))

/* ------------------------------------------------------------------ */
/*  Public API                                                          */
/* ------------------------------------------------------------------ */

/* Lifecycle */
Arena    arena_create(size_t chunk_size);
void     arena_destroy(Arena *a);
void     arena_reset(Arena *a);

/* Allocation */
void    *arena_alloc(Arena *a, size_t size);
void    *arena_alloc_zero(Arena *a, size_t size);

/* Save / restore */
ArenaMark arena_save(Arena *a);
void      arena_restore(Arena *a, ArenaMark mark);

/* String helpers */
char    *arena_strdup(Arena *a, const char *s);
char    *arena_strdup_n(Arena *a, const char *s, size_t n);
char    *arena_strdup_str(Arena *a, Str s);
char    *arena_sprintf(Arena *a, const char *fmt, ...);
char    *arena_concat(Arena *a, const char *s1, const char *s2);

/* Str slice helpers */
Str      str_from(const char *cstr);
Str      str_slice(Str s, size_t start, size_t end);
int      str_eq(Str a, Str b);
int      str_starts_with(Str s, Str prefix);
int      str_ends_with(Str s, Str suffix);
int      str_contains(Str s, Str needle);
Str      str_trim(Str s);

/* AStr builder */
AStr  astr_new(Arena *a);
void  astr_push(AStr *b, const char *s);
void  astr_pushf(AStr *b, const char *fmt, ...);

/* AArr dynamic array */
AArr  aarr_new(Arena *a, size_t stride, size_t initial_cap);
void *aarr_push(AArr *arr, const void *elem);
void *aarr_at(const AArr *arr, size_t i);

/* Stats */
size_t   arena_bytes_used(const Arena *a);

#endif /* ARENA_H */


/* ================================================================== */
/*  IMPLEMENTATION                                                      */
/* ================================================================== */

#ifdef ARENA_IMPLEMENTATION

#include <string.h>
#include <stdio.h>

#ifndef ARENA_ASSERT
#  include <assert.h>
#  define ARENA_ASSERT(x) assert(x)
#endif

#ifndef ARENA_MALLOC
#  include <stdlib.h>
#  define ARENA_MALLOC(n) malloc(n)
#  define ARENA_FREE(p)   free(p)
#endif

#ifndef ARENA_OOM_HANDLER
#  define ARENA_OOM_HANDLER(sz) ARENA_ASSERT(0 && "arena: out of memory")
#endif

#define ARENA_ALIGN          (sizeof(void *))
#define ARENA_DEFAULT_CHUNK  (1024 * 64)

/* ------------------------------------------------------------------ */
/*  Internal helpers                                                    */
/* ------------------------------------------------------------------ */

static size_t arena__align_up(size_t n) {
    return (n + ARENA_ALIGN - 1) & ~(ARENA_ALIGN - 1);
}

static ArenaChunk *arena__new_chunk(size_t cap) {
    ArenaChunk *c = ARENA_MALLOC(sizeof(ArenaChunk) + cap);
    if (!c) { ARENA_OOM_HANDLER(cap); return NULL; }
    c->next = NULL;
    c->cap  = cap;
    c->pos  = 0;
    return c;
}

/* ------------------------------------------------------------------ */
/*  Lifecycle                                                           */
/* ------------------------------------------------------------------ */

Arena arena_create(size_t chunk_size) {
    if (chunk_size == 0) chunk_size = ARENA_DEFAULT_CHUNK;
    Arena a;
    a.chunk_size   = chunk_size;
    a.total_allocd = 0;
    a.head         = arena__new_chunk(chunk_size);
    return a;
}

void arena_destroy(Arena *a) {
    ArenaChunk *c = a->head;
    while (c) {
        ArenaChunk *next = c->next;
        ARENA_FREE(c);
        c = next;
    }
    a->head         = NULL;
    a->total_allocd = 0;
}

void arena_reset(Arena *a) {
    while (a->head && a->head->next) {
        ArenaChunk *old = a->head;
        a->head = a->head->next;
        ARENA_FREE(old);
    }
    if (a->head) a->head->pos = 0;
    a->total_allocd = 0;
}

/* ------------------------------------------------------------------ */
/*  Allocation                                                          */
/* ------------------------------------------------------------------ */

void *arena_alloc(Arena *a, size_t size) {
    size = arena__align_up(size);

    if (a->head->pos + size <= a->head->cap) {
        void *ptr    = a->head->buf + a->head->pos;
        a->head->pos    += size;
        a->total_allocd += size;
        return ptr;
    }

    size_t new_cap = a->chunk_size > size ? a->chunk_size : size * 2;
    ArenaChunk *c  = arena__new_chunk(new_cap);
    if (!c) return NULL;
    c->next         = a->head;
    a->head         = c;
    void *ptr       = c->buf;
    c->pos             = size;
    a->total_allocd   += size;
    return ptr;
}

void *arena_alloc_zero(Arena *a, size_t size) {
    void *ptr = arena_alloc(a, size);
    if (ptr) memset(ptr, 0, size);
    return ptr;
}

/* ------------------------------------------------------------------ */
/*  Save / restore                                                      */
/* ------------------------------------------------------------------ */

ArenaMark arena_save(Arena *a) {
    return (ArenaMark){ .chunk = a->head, .pos = a->head->pos };
}

void arena_restore(Arena *a, ArenaMark mark) {
    while (a->head != mark.chunk) {
        ArenaChunk *old = a->head;
        a->head = a->head->next;
        ARENA_FREE(old);
    }
    a->head->pos = mark.pos;
}

/* ------------------------------------------------------------------ */
/*  String helpers                                                      */
/* ------------------------------------------------------------------ */

char *arena_strdup(Arena *a, const char *s) {
    ARENA_ASSERT(s);
    size_t len = strlen(s) + 1;
    char  *dst = arena_alloc(a, len);
    memcpy(dst, s, len);
    return dst;
}

char *arena_strdup_n(Arena *a, const char *s, size_t n) {
    ARENA_ASSERT(s);
    char *dst = arena_alloc(a, n + 1);
    memcpy(dst, s, n);
    dst[n] = '\0';
    return dst;
}

char *arena_strdup_str(Arena *a, Str s) {
    return arena_strdup_n(a, s.ptr, s.len);
}

char *arena_sprintf(Arena *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    ARENA_ASSERT(len >= 0);
    char *dst = arena_alloc(a, (size_t)len + 1);
    va_start(ap, fmt);
    vsnprintf(dst, (size_t)len + 1, fmt, ap);
    va_end(ap);
    return dst;
}

char *arena_concat(Arena *a, const char *s1, const char *s2) {
    size_t l1  = strlen(s1), l2 = strlen(s2);
    char  *dst = arena_alloc(a, l1 + l2 + 1);
    memcpy(dst,      s1, l1);
    memcpy(dst + l1, s2, l2);
    dst[l1 + l2] = '\0';
    return dst;
}

/* ------------------------------------------------------------------ */
/*  Str helpers                                                         */
/* ------------------------------------------------------------------ */

Str str_from(const char *cstr) {
    return (Str){ .ptr = cstr, .len = strlen(cstr) };
}

Str str_slice(Str s, size_t start, size_t end) {
    ARENA_ASSERT(start <= end && end <= s.len);
    return (Str){ .ptr = s.ptr + start, .len = end - start };
}

int str_eq(Str a, Str b) {
    return a.len == b.len && memcmp(a.ptr, b.ptr, a.len) == 0;
}

int str_starts_with(Str s, Str prefix) {
    return s.len >= prefix.len && memcmp(s.ptr, prefix.ptr, prefix.len) == 0;
}

int str_ends_with(Str s, Str suffix) {
    return s.len >= suffix.len &&
           memcmp(s.ptr + s.len - suffix.len, suffix.ptr, suffix.len) == 0;
}

int str_contains(Str s, Str needle) {
    if (needle.len == 0) return 1;
    if (needle.len > s.len) return 0;
    size_t limit = s.len - needle.len;
    for (size_t i = 0; i <= limit; i++)
        if (memcmp(s.ptr + i, needle.ptr, needle.len) == 0) return 1;
    return 0;
}

Str str_trim(Str s) {
    while (s.len && (*s.ptr == ' ' || *s.ptr == '\t' ||
                     *s.ptr == '\n' || *s.ptr == '\r')) {
        s.ptr++;
        s.len--;
    }
    while (s.len && (s.ptr[s.len-1] == ' ' || s.ptr[s.len-1] == '\t' ||
                     s.ptr[s.len-1] == '\n' || s.ptr[s.len-1] == '\r'))
        s.len--;
    return s;
}

/* ------------------------------------------------------------------ */
/*  AStr string builder                                                 */
/* ------------------------------------------------------------------ */

AStr astr_new(Arena *a) {
    return (AStr){ .a = a, .s = arena_strdup(a, ""), .len = 0 };
}

void astr_push(AStr *b, const char *s) {
    size_t slen = strlen(s);
    b->s   = arena_concat(b->a, b->s, s);
    b->len += slen;
}

void astr_pushf(AStr *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    ARENA_ASSERT(len >= 0);
    char *tmp = arena_alloc(b->a, (size_t)len + 1);
    va_start(ap, fmt);
    vsnprintf(tmp, (size_t)len + 1, fmt, ap);
    va_end(ap);
    b->s    = arena_concat(b->a, b->s, tmp);
    b->len += (size_t)len;
}

/* ------------------------------------------------------------------ */
/*  AArr dynamic array                                                  */
/* ------------------------------------------------------------------ */

AArr aarr_new(Arena *a, size_t stride, size_t initial_cap) {
    if (initial_cap == 0) initial_cap = 8;
    AArr arr;
    arr.a      = a;
    arr.stride = stride;
    arr.len    = 0;
    arr.cap    = initial_cap;
    arr.data   = arena_alloc(a, stride * initial_cap);
    return arr;
}

void *aarr_push(AArr *arr, const void *elem) {
    if (arr->len == arr->cap) {
        size_t new_cap  = arr->cap * 2;
        void  *new_data = arena_alloc(arr->a, arr->stride * new_cap);
        memcpy(new_data, arr->data, arr->stride * arr->len);
        arr->data = new_data;
        arr->cap  = new_cap;
    }
    void *slot = (char *)arr->data + arr->len * arr->stride;
    memcpy(slot, elem, arr->stride);
    arr->len++;
    return slot;
}

void *aarr_at(const AArr *arr, size_t i) {
    ARENA_ASSERT(i < arr->len);
    return (char *)arr->data + i * arr->stride;
}

/* ------------------------------------------------------------------ */
/*  Stats                                                               */
/* ------------------------------------------------------------------ */

size_t arena_bytes_used(const Arena *a) {
    return a->total_allocd;
}

#endif /* ARENA_IMPLEMENTATION */
