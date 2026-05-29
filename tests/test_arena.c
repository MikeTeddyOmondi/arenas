#define ARENA_IMPLEMENTATION
#include "../arena.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ------------------------------------------------------------------ */
/*  Test harness                                                        */
/* ------------------------------------------------------------------ */

static int g_pass = 0;
static int g_fail = 0;

#define ASSERT(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "  FAIL  %s:%d — %s\n", __FILE__, __LINE__, #cond); \
        g_fail++; \
        return; \
    } \
} while (0)

#define RUN(fn) do { \
    printf("  %-40s", #fn); \
    fn(); \
    if (g_fail == prev_fail) { printf("ok\n"); g_pass++; } \
    prev_fail = g_fail; \
} while (0)

/* ------------------------------------------------------------------ */
/*  Arena lifecycle                                                     */
/* ------------------------------------------------------------------ */

static void test_create_destroy(void) {
    Arena a = arena_create(1024);
    ASSERT(a.head != NULL);
    ASSERT(a.chunk_size == 1024);
    ASSERT(a.total_allocd == 0);
    arena_destroy(&a);
    ASSERT(a.head == NULL);
}

static void test_default_chunk_size(void) {
    Arena a = arena_create(0);   /* 0 → default 64 KB */
    ASSERT(a.chunk_size == 64 * 1024);
    arena_destroy(&a);
}

/* ------------------------------------------------------------------ */
/*  Allocation                                                          */
/* ------------------------------------------------------------------ */

static void test_basic_alloc(void) {
    Arena a = arena_create(1024);
    int *x = arena_alloc(&a, sizeof(int));
    ASSERT(x != NULL);
    *x = 42;
    ASSERT(*x == 42);
    ASSERT(arena_bytes_used(&a) >= sizeof(int));
    arena_destroy(&a);
}

static void test_alloc_zero(void) {
    Arena a = arena_create(1024);
    int *x = arena_alloc_zero(&a, sizeof(int) * 8);
    for (int i = 0; i < 8; i++) ASSERT(x[i] == 0);
    arena_destroy(&a);
}

static void test_alignment(void) {
    Arena a = arena_create(1024);
    /* allocate 1 byte then a pointer — pointer must be aligned */
    (void)arena_alloc(&a, 1);
    void **p = arena_alloc(&a, sizeof(void *));
    ASSERT(((size_t)p % sizeof(void *)) == 0);
    arena_destroy(&a);
}

static void test_chunk_overflow(void) {
    Arena a = arena_create(64);   /* tiny chunk */
    /* Fill the first chunk, force a second */
    void *p1 = arena_alloc(&a, 48);
    void *p2 = arena_alloc(&a, 48);   /* must trigger new chunk */
    ASSERT(p1 != NULL);
    ASSERT(p2 != NULL);
    ASSERT(p1 != p2);
    ASSERT(a.head->next != NULL);     /* two chunks exist */
    arena_destroy(&a);
}

static void test_oversized_alloc(void) {
    Arena a = arena_create(64);
    void *big = arena_alloc(&a, 4096);   /* larger than chunk_size */
    ASSERT(big != NULL);
    arena_destroy(&a);
}

/* ------------------------------------------------------------------ */
/*  Save / restore                                                      */
/* ------------------------------------------------------------------ */

static void test_save_restore(void) {
    Arena a = arena_create(1024);
    int *before = arena_alloc_zero(&a, sizeof(int));
    *before = 99;

    ArenaMark mark = arena_save(&a);
    size_t used_before = arena_bytes_used(&a);

    int *tmp = arena_alloc(&a, sizeof(int) * 16);
    (void)tmp;
    ASSERT(arena_bytes_used(&a) > used_before);

    arena_restore(&a, mark);
    /* bytes_used doesn't shrink (it tracks total handed out) but the
       chunk pos is rewound — a fresh alloc reuses the same memory */
    int *reused = arena_alloc_zero(&a, sizeof(int));
    ASSERT((void *)reused == (void *)tmp);  /* same address reused */
    ASSERT(*before == 99);                  /* earlier alloc intact */
    arena_destroy(&a);
}

static void test_restore_frees_chunks(void) {
    Arena a = arena_create(64);
    ArenaMark mark = arena_save(&a);

    /* Force several extra chunks */
    for (int i = 0; i < 10; i++)
        arena_alloc(&a, 64);
    ASSERT(a.head->next != NULL);

    arena_restore(&a, mark);
    ASSERT(a.head->next == NULL);   /* extra chunks freed */
    arena_destroy(&a);
}

static void test_arena_reset(void) {
    Arena a = arena_create(64);
    for (int i = 0; i < 8; i++) arena_alloc(&a, 64);
    ASSERT(a.head->next != NULL);

    arena_reset(&a);
    ASSERT(a.head->next == NULL);   /* only first chunk survives */
    ASSERT(a.head->pos == 0);
    arena_destroy(&a);
}

/* ------------------------------------------------------------------ */
/*  String helpers                                                      */
/* ------------------------------------------------------------------ */

static void test_strdup(void) {
    Arena a = arena_create(1024);
    char *s = arena_strdup(&a, "hello");
    ASSERT(strcmp(s, "hello") == 0);
    arena_destroy(&a);
}

static void test_strdup_n(void) {
    Arena a = arena_create(1024);
    char *s = arena_strdup_n(&a, "hello world", 5);
    ASSERT(strcmp(s, "hello") == 0);
    ASSERT(s[5] == '\0');
    arena_destroy(&a);
}

static void test_strdup_n_embedded_nul(void) {
    Arena a = arena_create(1024);
    char src[] = {'a', '\0', 'b'};
    char *s = arena_strdup_n(&a, src, 3);
    ASSERT(s[0] == 'a');
    ASSERT(s[1] == '\0');
    ASSERT(s[2] == 'b');
    ASSERT(s[3] == '\0');
    arena_destroy(&a);
}

static void test_strdup_str(void) {
    Arena a = arena_create(1024);
    Str   sv = str_from("arena");
    char *s  = arena_strdup_str(&a, sv);
    ASSERT(strcmp(s, "arena") == 0);
    arena_destroy(&a);
}

static void test_sprintf(void) {
    Arena a = arena_create(1024);
    char *s = arena_sprintf(&a, "x=%d y=%s", 7, "hi");
    ASSERT(strcmp(s, "x=7 y=hi") == 0);
    arena_destroy(&a);
}

static void test_sprintf_large(void) {
    Arena a = arena_create(64);   /* smaller than the formatted string */
    char *s = arena_sprintf(&a, "%0100d", 0);   /* 100-char zero-padded int */
    ASSERT(strlen(s) == 100);
    arena_destroy(&a);
}

static void test_concat(void) {
    Arena a = arena_create(1024);
    char *s = arena_concat(&a, "foo", "bar");
    ASSERT(strcmp(s, "foobar") == 0);
    arena_destroy(&a);
}

/* ------------------------------------------------------------------ */
/*  Str slice helpers                                                   */
/* ------------------------------------------------------------------ */

static void test_str_from(void) {
    Str s = str_from("hello");
    ASSERT(s.len == 5);
    ASSERT(memcmp(s.ptr, "hello", 5) == 0);
}

static void test_str_eq(void) {
    ASSERT( str_eq(str_from("abc"), str_from("abc")));
    ASSERT(!str_eq(str_from("abc"), str_from("abcd")));
    ASSERT(!str_eq(str_from("abc"), str_from("xyz")));
    ASSERT( str_eq(str_from(""),    str_from("")));
}

static void test_str_slice(void) {
    Str s   = str_from("hello world");
    Str sub = str_slice(s, 6, 11);
    ASSERT(sub.len == 5);
    ASSERT(memcmp(sub.ptr, "world", 5) == 0);
}

static void test_str_starts_with(void) {
    Str s = str_from("foobar");
    ASSERT( str_starts_with(s, str_from("foo")));
    ASSERT( str_starts_with(s, str_from("")));
    ASSERT( str_starts_with(s, str_from("foobar")));
    ASSERT(!str_starts_with(s, str_from("bar")));
    ASSERT(!str_starts_with(s, str_from("foobarbaz")));
}

static void test_str_ends_with(void) {
    Str s = str_from("foobar");
    ASSERT( str_ends_with(s, str_from("bar")));
    ASSERT( str_ends_with(s, str_from("")));
    ASSERT( str_ends_with(s, str_from("foobar")));
    ASSERT(!str_ends_with(s, str_from("foo")));
    ASSERT(!str_ends_with(s, str_from("foobarbaz")));
}

static void test_str_contains(void) {
    Str s = str_from("hello world");
    ASSERT( str_contains(s, str_from("world")));
    ASSERT( str_contains(s, str_from("hello")));
    ASSERT( str_contains(s, str_from("lo wo")));
    ASSERT( str_contains(s, str_from("")));
    ASSERT(!str_contains(s, str_from("xyz")));
    ASSERT(!str_contains(s, str_from("hello world!")));
}

static void test_str_trim(void) {
    Str s = str_trim(str_from("  hello  "));
    ASSERT(s.len == 5);
    ASSERT(memcmp(s.ptr, "hello", 5) == 0);

    Str tabs = str_trim(str_from("\t\nhello\r\n"));
    ASSERT(tabs.len == 5);

    Str empty = str_trim(str_from("   "));
    ASSERT(empty.len == 0);

    Str clean = str_trim(str_from("no-trim"));
    ASSERT(clean.len == 7);
}

/* ------------------------------------------------------------------ */
/*  AStr builder                                                        */
/* ------------------------------------------------------------------ */

static void test_astr_push(void) {
    Arena a = arena_create(1024);
    AStr  b = astr_new(&a);
    ASSERT(b.len == 0);
    ASSERT(strcmp(b.s, "") == 0);

    astr_push(&b, "hello");
    ASSERT(b.len == 5);
    ASSERT(strcmp(b.s, "hello") == 0);

    astr_push(&b, " world");
    ASSERT(b.len == 11);
    ASSERT(strcmp(b.s, "hello world") == 0);
    arena_destroy(&a);
}

static void test_astr_pushf(void) {
    Arena a = arena_create(1024);
    AStr  b = astr_new(&a);

    astr_pushf(&b, "n=%d", 42);
    ASSERT(b.len == 4);
    ASSERT(strcmp(b.s, "n=42") == 0);

    astr_pushf(&b, " s=%s", "hi");
    ASSERT(b.len == 9);
    ASSERT(strcmp(b.s, "n=42 s=hi") == 0);
    arena_destroy(&a);
}

static void test_astr_len_macro(void) {
    Arena a = arena_create(1024);
    AStr  b = astr_new(&a);
    astr_push(&b, "abc");
    ASSERT(astr_len(b) == 3);
    astr_push(&b, "de");
    ASSERT(astr_len(b) == 5);
    arena_destroy(&a);
}

static void test_astr_loop(void) {
    Arena a = arena_create(1024);
    AStr  b = astr_new(&a);
    for (int i = 0; i < 5; i++)
        astr_pushf(&b, "%d", i);
    ASSERT(strcmp(b.s, "01234") == 0);
    ASSERT(b.len == 5);
    arena_destroy(&a);
}

/* ------------------------------------------------------------------ */
/*  AArr dynamic array                                                  */
/* ------------------------------------------------------------------ */

static void test_aarr_push_int(void) {
    Arena a = arena_create(1024);
    AArr  arr = aarr_new(&a, sizeof(int), 4);
    ASSERT(arr.len == 0);
    ASSERT(arr.cap == 4);

    for (int i = 0; i < 4; i++)
        aarr_push_val(&arr, int, i * 10);

    for (int i = 0; i < 4; i++)
        ASSERT(aarr_get(&arr, int, (size_t)i) == i * 10);

    arena_destroy(&a);
}

static void test_aarr_grows(void) {
    Arena a   = arena_create(4096);
    AArr  arr = aarr_new(&a, sizeof(int), 2);

    for (int i = 0; i < 16; i++)
        aarr_push_val(&arr, int, i);

    ASSERT(arr.len == 16);
    ASSERT(arr.cap >= 16);

    for (int i = 0; i < 16; i++)
        ASSERT(aarr_get(&arr, int, (size_t)i) == i);

    arena_destroy(&a);
}

static void test_aarr_struct(void) {
    typedef struct { int x; int y; } Point;

    Arena a   = arena_create(1024);
    AArr  arr = aarr_new(&a, sizeof(Point), 4);

    Point p = {1, 2}; aarr_push(&arr, &p);
    p = (Point){3, 4}; aarr_push(&arr, &p);

    ASSERT(aarr_get(&arr, Point, 0).x == 1);
    ASSERT(aarr_get(&arr, Point, 0).y == 2);
    ASSERT(aarr_get(&arr, Point, 1).x == 3);
    ASSERT(aarr_get(&arr, Point, 1).y == 4);
    arena_destroy(&a);
}

static void test_aarr_default_cap(void) {
    Arena a   = arena_create(1024);
    AArr  arr = aarr_new(&a, sizeof(int), 0);   /* 0 → default 8 */
    ASSERT(arr.cap == 8);
    arena_destroy(&a);
}

/* ------------------------------------------------------------------ */
/*  main                                                                */
/* ------------------------------------------------------------------ */

int main(void) {
    int prev_fail = 0;
    printf("arena.h tests\n");
    printf("─────────────────────────────────────────────────\n");

    printf("lifecycle\n");
    RUN(test_create_destroy);
    RUN(test_default_chunk_size);

    printf("allocation\n");
    RUN(test_basic_alloc);
    RUN(test_alloc_zero);
    RUN(test_alignment);
    RUN(test_chunk_overflow);
    RUN(test_oversized_alloc);

    printf("save/restore\n");
    RUN(test_save_restore);
    RUN(test_restore_frees_chunks);
    RUN(test_arena_reset);

    printf("string helpers\n");
    RUN(test_strdup);
    RUN(test_strdup_n);
    RUN(test_strdup_n_embedded_nul);
    RUN(test_strdup_str);
    RUN(test_sprintf);
    RUN(test_sprintf_large);
    RUN(test_concat);

    printf("Str slice\n");
    RUN(test_str_from);
    RUN(test_str_eq);
    RUN(test_str_slice);
    RUN(test_str_starts_with);
    RUN(test_str_ends_with);
    RUN(test_str_contains);
    RUN(test_str_trim);

    printf("AStr builder\n");
    RUN(test_astr_push);
    RUN(test_astr_pushf);
    RUN(test_astr_len_macro);
    RUN(test_astr_loop);

    printf("AArr dynamic array\n");
    RUN(test_aarr_push_int);
    RUN(test_aarr_grows);
    RUN(test_aarr_struct);
    RUN(test_aarr_default_cap);

    printf("─────────────────────────────────────────────────\n");
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
