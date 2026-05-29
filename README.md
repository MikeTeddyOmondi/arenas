# arenas

Single-header arena allocator for C with ergonomic string building and typed dynamic arrays.  
No dependencies. Drop `arena.h` into your project and go.

## Why use an arena?

`malloc`/`free` pairing is tedious, error-prone, and slow under contention.
Arenas solve this by grouping allocations by lifetime — you reset or destroy
the whole arena at once instead of tracking individual frees.

**Where it pays off:**

- **Servers / request handlers** — the perm+scratch pattern means zero `free()` calls per request; you just reset a pointer.
- **Compilers / parsers** — AST nodes, tokens, and temp strings share a lifetime. One `arena_destroy` at the end covers everything.
- **Game loops** — per-frame scratch arena replaces a frame allocator with no custom allocator code.
- **Multithreaded workloads** — thread-local arenas eliminate allocator lock contention entirely, which matters at high RPS.

**What it doesn't solve:**

- Objects with independent, unpredictable lifetimes still need `malloc`/`free` or a pool allocator.
- The arena grows but never shrinks mid-run — not suitable for long-lived processes with wildly variable allocation patterns.

---

## Usage

### 1. Bootstrap

In **one** `.c` file define the implementation before including:

```c
#define ARENA_IMPLEMENTATION
#include "arena.h"
```

Every other file just includes the header:

```c
#include "arena.h"
```

**Compile-time options** (define before `ARENA_IMPLEMENTATION`):

```c
#define ARENA_ASSERT(x)        /* custom assert — default: <assert.h>  */
#define ARENA_MALLOC(n)        /* custom allocator — default: malloc    */
#define ARENA_FREE(p)          /* custom free — default: free           */
#define ARENA_OOM_HANDLER(sz)  /* called on alloc failure — default: assert */
```

---

### 2. Create and destroy

```c
Arena a = arena_create(64 * 1024);  /* 64 KB initial chunk */
// ... use it ...
arena_destroy(&a);                  /* one free for everything */
```

Pass `0` to use the default chunk size (64 KB):

```c
Arena a = arena_create(0);
```

---

### 3. Allocate

```c
MyStruct *s = arena_alloc(&a, sizeof(MyStruct));       /* uninitialized */
MyStruct *s = arena_alloc_zero(&a, sizeof(MyStruct));  /* zeroed        */
char     *p = arena_strdup(&a, "hello");               /* NUL-term copy */
char     *p = arena_strdup_n(&a, ptr, len);            /* n-byte copy   */
char     *p = arena_strdup_str(&a, str);               /* copy a Str    */
char     *p = arena_sprintf(&a, "x=%d y=%d", x, y);   /* formatted     */
char     *p = arena_concat(&a, s1, s2);                /* join two strs */
```

There is no `free`. Allocations live until the arena is reset or destroyed.

---

### 4. Scratch pattern — reset in O(1)

Use `arena_save` / `arena_restore` to reclaim a batch of allocations in one
shot — ideal for per-request or per-frame work:

```c
Arena scratch = arena_create(16 * 1024);

for each request {
    ArenaMark tick = arena_save(&scratch);

    char *buf = arena_alloc(&scratch, 8192);
    char *tmp = arena_sprintf(&scratch, "id=%d", id);
    // ... do work ...

    arena_restore(&scratch, tick);  /* O(1): rewinds the pointer */
}
```

---

### 5. Perm + scratch — two-arena pattern

Keep long-lived data in a permanent arena and temporary work in scratch:

```c
Arena perm    = arena_create(256 * 1024);
Arena scratch = arena_create(16  * 1024);

/* startup: intern config into perm (never freed) */
Config *cfg = arena_alloc_zero(&perm, sizeof(Config));

for each request {
    ArenaMark tick = arena_save(&scratch);

    char *tmp = arena_sprintf(&scratch, "/v1/%s", req->path);
    process(cfg, tmp);

    arena_restore(&scratch, tick);  /* tmp gone; cfg still alive */
}

arena_destroy(&perm);
arena_destroy(&scratch);
```

---

### 6. AStr — ergonomic string builder

`AStr` binds an arena to a growing string so you stop repeating the arena
argument on every call. Length is tracked in O(1) — no `strlen` on access.

```c
AStr b = astr_new(&scratch);

astr_push(&b,  "HTTP/1.1 200 OK\r\n");
astr_push(&b,  "Content-Type: application/json\r\n\r\n");
astr_pushf(&b, "{\"path\":\"%s\",\"status\":%d}", path, status);

/* per-item loop — no intermediate variables */
for (int i = 0; i < n; i++)
    astr_pushf(&b, ",\"%s\":\"%s\"", keys[i], vals[i]);

printf("len=%zu body=%s\n", astr_len(b), b.s);
send(fd, b.s, astr_len(b), 0);
```

Compare to the equivalent without `AStr`:

```c
char *body = arena_sprintf(&scratch, "HTTP/1.1 200 OK\r\n...");
for (int i = 0; i < n; i++) {
    char *row = arena_sprintf(&scratch, "...", keys[i], vals[i]);
    body = arena_concat(&scratch, body, row);  /* arena repeated everywhere */
}
```

---

### 7. AArr — typed dynamic array

`AArr` is a push-style dynamic array backed by the arena. It doubles capacity
on overflow by allocating a new block and copying — the old block is reclaimed
when the arena is reset or destroyed.

```c
AArr arr = aarr_new(&a, sizeof(int), 8);  /* stride, initial cap */

aarr_push_val(&arr, int, 10);
aarr_push_val(&arr, int, 20);
aarr_push_val(&arr, int, 30);

printf("%d\n", aarr_get(&arr, int, 1));  /* 20 */
printf("len=%zu\n", arr.len);            /* 3  */
```

Works with structs too:

```c
typedef struct { int x, y; } Point;

AArr pts = aarr_new(&a, sizeof(Point), 4);
Point p  = {1, 2};
aarr_push(&pts, &p);

Point got = aarr_get(&pts, Point, 0);  /* {1, 2} */
```

---

### 8. String slices — `Str`

`Str` is a non-owning `{ptr, len}` slice. No NUL required inside the data —
use it to refer to substrings without copying.

```c
Str s   = str_from("hello world");
Str sub = str_slice(s, 6, 11);                     /* "world" — no alloc */
int eq  = str_eq(sub, str_from("world"));          /* 1 */
int sw  = str_starts_with(s, str_from("hello"));   /* 1 */
int ew  = str_ends_with(s, str_from("world"));     /* 1 */
int has = str_contains(s, str_from("lo wo"));      /* 1 */
Str t   = str_trim(str_from("  hi  "));            /* "hi", no alloc */

/* commit a slice into an arena when you need a NUL-terminated copy */
char *copy = arena_strdup_str(&a, sub);
```

---

### 9. Thread-local scratch — zero lock contention

Each thread keeps its own scratch arena, so allocations never need a mutex:

```c
static __thread Arena t_scratch;
static __thread int   t_scratch_init = 0;

Arena *get_scratch(void) {
    if (!t_scratch_init) {
        t_scratch      = arena_create(64 * 1024);
        t_scratch_init = 1;
    }
    return &t_scratch;
}
```

---

## API reference

### Arena lifecycle

| Function             | Description                                      |
|----------------------|--------------------------------------------------|
| `arena_create(size)` | Create arena; `size=0` uses default 64 KB chunk  |
| `arena_destroy(a)`   | Free all chunks                                  |
| `arena_reset(a)`     | Free all chunks except first, reset position     |

### Allocation

| Function                      | Description                                    |
|-------------------------------|------------------------------------------------|
| `arena_alloc(a, size)`        | Allocate `size` bytes (aligned, uninitialized) |
| `arena_alloc_zero(a, size)`   | Same, zeroed                                   |
| `arena_strdup(a, s)`          | Copy NUL-terminated string                     |
| `arena_strdup_n(a, s, n)`     | Copy `n` bytes, append NUL                     |
| `arena_strdup_str(a, str)`    | Copy a `Str` slice, append NUL                 |
| `arena_sprintf(a, fmt, ...)`  | Printf into arena                              |
| `arena_concat(a, s1, s2)`     | Concatenate two strings                        |

### Save / restore

| Function                  | Description                            |
|---------------------------|----------------------------------------|
| `arena_save(a)`           | Returns `ArenaMark` snapshot           |
| `arena_restore(a, mark)`  | Rewind to snapshot, free newer chunks  |

### AStr builder

| Function                   | Description                        |
|----------------------------|------------------------------------|
| `astr_new(a)`              | Create builder bound to arena `a`  |
| `astr_push(b, s)`          | Append literal string              |
| `astr_pushf(b, fmt, ...)`  | Append formatted string            |
| `astr_len(b)`              | Current length (O(1) macro)        |
| `b.s`                      | Plain `char *` to the built string |

### AArr dynamic array

| Function                        | Description                                      |
|---------------------------------|--------------------------------------------------|
| `aarr_new(a, stride, cap)`      | Create array; `cap=0` defaults to 8              |
| `aarr_push(arr, elem)`          | Append element (by pointer), returns slot        |
| `aarr_push_val(arr, T, val)`    | Macro: push a typed value by copy                |
| `aarr_at(arr, i)`               | Return `void *` to element `i`                   |
| `aarr_get(arr, T, i)`           | Macro: return typed element at index `i`         |
| `arr.len`                       | Current element count                            |
| `arr.cap`                       | Current capacity (doubles on overflow)           |

### Str slice

| Function                    | Description                              |
|-----------------------------|------------------------------------------|
| `str_from(cstr)`            | Slice from NUL-terminated string         |
| `str_slice(s, start, end)`  | Sub-slice (no allocation)                |
| `str_eq(a, b)`              | Compare two slices                       |
| `str_starts_with(s, pfx)`   | 1 if `s` begins with `pfx`              |
| `str_ends_with(s, sfx)`     | 1 if `s` ends with `sfx`               |
| `str_contains(s, needle)`   | 1 if `needle` appears anywhere in `s`   |
| `str_trim(s)`               | Strip leading/trailing whitespace (no alloc) |

### Stats

| Function               | Description                               |
|------------------------|-------------------------------------------|
| `arena_bytes_used(a)`  | Total bytes handed out (for diagnostics)  |

---

## Dev setup

```sh
# clone and enter
git clone <repo> && cd arenas

# build HTTP server example (gcc, default)
make

# build with zig cc
make zig

# build both compilers side-by-side
make both           # → bin/http_server_gcc, bin/http_server_zig

# run HTTP server on :8080
make run
make run-zig

# run test suite
make test           # compiles + runs tests/test_arena.c

# clean all build output
make clean
```

Build and run the standalone arena example:

```sh
gcc -Wall -Wextra -o bin/arena examples/arena.c
./bin/arena
```

---

## Examples

| File | Demonstrates |
|------|--------------|
| [`examples/arena.c`](examples/arena.c) | perm + scratch, `AStr`, `AArr`, `Str` slices, save/restore |
| [`examples/http.c`](examples/http.c)   | thread-local scratch, multi-threaded HTTP server, JSON responses |

---

## Tests

```
tests/test_arena.c   — 32 tests across 6 groups
```

| Group | What it covers |
|-------|----------------|
| lifecycle | create, destroy, default chunk size |
| allocation | alloc, alloc_zero, alignment, chunk overflow, oversized alloc |
| save/restore | rewind correctness, chunk freeing, arena_reset |
| string helpers | strdup, strdup_n, strdup_str, sprintf, concat |
| Str slice | from, eq, slice, starts_with, ends_with, contains, trim |
| AStr builder | push, pushf, len macro, loop builds |
| AArr | int push, growth/doubling, struct elements, default cap |

---

## License

MIT — see [LICENSE](LICENSE).
