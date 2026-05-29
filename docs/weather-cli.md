# Functional C: Building a CLI Weather Fetcher

This is a walkthrough of `weather.c` — a fully functional CLI program that
fetches live weather data from OpenWeatherMap. It demonstrates how far you can
push functional discipline in plain C using three single-header libraries and
one core question: *what happens when you write C as if it were Rust?*

The techniques covered: arena allocation, `Result`/`Option` types, chained
error propagation without `goto`, proper JSON parsing with `json.h`, and HTTP
with libcurl — all composing cleanly into a ~540-line single-file program.

---

## Prerequisites

```sh
# Ubuntu / Debian
sudo apt install gcc libcurl4-openssl-dev

# macOS
brew install curl

# Termux (Android)
pkg install clang curl
```

Get a free API key at [openweathermap.org/api](https://openweathermap.org/api).
The free tier covers the `/data/2.5/weather` endpoint used here.

Download the single-header dependencies:

```sh
curl -O https://raw.githubusercontent.com/sheredom/json.h/master/json.h
# arena.h and rusty_utils.h from this project
```

---

## Project structure

```
weather-cli/
  arena.h        # single-header arena allocator
  rusty_utils.h  # Option/Result/TRY macros
  json.h         # single-header JSON parser  (sheredom/json.h)
  weather.c      # the program
```

No build system. One compilation command:

```sh
gcc -Wall -Wextra -o weather weather.c -lcurl
# or with zig cc
zig cc -Wall -Wextra -o weather weather.c -lcurl
```

---

## The three tools

### arena.h — zero individual `free()` calls

An arena groups allocations by lifetime. You allocate freely and reset or
destroy the whole arena at once. Two arenas cover every case:

```c
Arena perm    = arena_create(64  * 1024);  // config, parsed structs — lives forever
Arena scratch = arena_create(256 * 1024);  // URL, HTTP body, render output — temporary
```

`arena.h` also provides `Str` (a non-owning `{ptr, len}` slice), `AStr` (a
string builder), and `AArr` (a typed dynamic array) — all arena-backed.

### rusty_utils.h — Result and Option in C

Two macros define generic tagged union types:

```c
#define RESULT(T, E)  struct { ResultTag tag; union { T val; E err; }; }
#define OPTION(T)     struct { OptionTag tag; T val; }
```

You define concrete types with a `typedef`:

```c
typedef RESULT(Config, Str) ConfigResult;
typedef RESULT(Str,    Str) FetchResult;
typedef RESULT(Weather,Str) WeatherResult;
```

And construct/inspect them with macros that mirror Rust:

```c
return OK(ConfigResult, cfg);       // Ok(cfg)
return ERR(ConfigResult, msg);      // Err(msg)
IS_OK(r) / IS_ERR(r)               // matches
UNWRAP_OK(r) / UNWRAP_ERR(r)       // extracts, panics on wrong variant
```

### json.h — single-allocation DOM parser

`json_parse()` does one `malloc` and returns a linked DOM. The iterator API
walks it without further allocation:

```c
struct json_value_s  *root = json_parse(body.ptr, body.len);
struct json_object_s *obj  = json_value_as_object(root);
struct json_array_s  *arr  = json_value_as_array(some_value);
struct json_string_s *str  = json_value_as_string(some_value);
struct json_number_s *num  = json_value_as_number(some_value);
free(root);  // one free — entire DOM gone
```

---

## The core idea: a pipeline of Results

Every step in the program is a pure function that returns a `Result`. Nothing
mutates shared state. Nothing allocates outside the arenas. Errors
short-circuit upward naturally — no `goto`, no nested `if/else` pyramids.

The entire control flow lives in `run()`:

```c
static RunResult run(int argc, char **argv, Arena *perm, Arena *scratch) {
    ConfigResult cfg_r = parse_args(argc, argv, perm);
    if (IS_ERR(cfg_r)) return ERR(RunResult, cfg_r.err);
    Config cfg = UNWRAP_OK(cfg_r);

    StrResult url_r = build_url(&cfg, scratch);
    if (IS_ERR(url_r)) return ERR(RunResult, url_r.err);
    Str url = UNWRAP_OK(url_r);

    fprintf(stderr, "Fetching weather for %.*s...\n",
        (int)cfg.city.len, cfg.city.ptr);

    FetchResult fetch_r = http_get(url, scratch);
    if (IS_ERR(fetch_r)) return ERR(RunResult, fetch_r.err);
    Str json = UNWRAP_OK(fetch_r);

    if (cfg.json_output) {
        printf("%.*s\n", (int)json.len, json.ptr);
        return OK(RunResult, 0);
    }

    WeatherResult weather_r = parse_weather(json, perm, scratch);
    if (IS_ERR(weather_r)) return ERR(RunResult, weather_r.err);
    Weather w = UNWRAP_OK(weather_r);

    render_weather(&w, cfg.units, scratch);
    return OK(RunResult, 0);
}
```

`main` owns the arenas and calls `run`. It has exactly one job: guarantee
cleanup regardless of what `run` returned:

```c
int main(int argc, char **argv) {
    Arena perm    = arena_create(PERM_SIZE);
    Arena scratch = arena_create(SCRATCH_SIZE);

    RunResult result = run(argc, argv, &perm, &scratch);

    arena_destroy(&perm);    // always reached
    arena_destroy(&scratch); // always reached

    if (IS_ERR(result)) {
        fprintf(stderr, "error: %.*s\n",
            (int)result.err.len, result.err.ptr);
        return 1;
    }
    return 0;
}
```

Separating the pipeline from the resource owner means cleanup is
**unconditional**. `run` can return early from any step and `main` still
destroys both arenas exactly once.

---

## Step 1 — Domain types

All strings are `Str` slices — non-owning `{ptr, len}` references into arena
memory. No `char *` is ever heap-allocated directly.

```c
typedef struct {
    Str   api_key;
    Str   city;
    Units units;       // UNITS_METRIC | UNITS_IMPERIAL | UNITS_STANDARD
    int   json_output;
} Config;

typedef struct {
    Str   city, country, description, icon;
    float temp, feels_like, temp_min, temp_max;
    int   humidity, wind_deg, visibility, clouds;
    float wind_speed;
    Str   sunrise, sunset;  // "HH:MM UTC"
} Weather;
```

Keeping strings as `Str` throughout eliminates ownership ambiguity. Whoever
holds the arena owns the memory; the structs are just views into it.

---

## Step 2 — Parsing CLI args

`parse_args` is a pure function: reads `argc`/`argv` and the environment,
returns a `ConfigResult`. It never touches global state.

```c
typedef RESULT(Config, Str) ConfigResult;

static ConfigResult parse_args(int argc, char **argv, Arena *perm) {
    if (argc < 2)
        return ERR(ConfigResult, str_from(
            "Usage: weather <city> [--units metric|imperial|standard] [--json]\n"
            "  env: OPENWEATHER_API_KEY=<key>"));

    const char *key_env = getenv("OPENWEATHER_API_KEY");
    if (!key_env || strlen(key_env) == 0)
        return ERR(ConfigResult, str_from(
            "OPENWEATHER_API_KEY not set — get a key at openweathermap.org/api"));

    Config cfg = {
        .api_key     = str_from(arena_strdup(perm, key_env)),
        .city        = str_from(arena_strdup(perm, argv[1])),
        .units       = UNITS_METRIC,
        .json_output = 0,
    };

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--units") == 0 && i + 1 < argc) {
            i++;
            if      (strcmp(argv[i], "imperial") == 0) cfg.units = UNITS_IMPERIAL;
            else if (strcmp(argv[i], "standard") == 0) cfg.units = UNITS_STANDARD;
            else if (strcmp(argv[i], "metric")   == 0) cfg.units = UNITS_METRIC;
            else return ERR(ConfigResult, str_from(
                     "Unknown units. Use: metric, imperial, or standard"));
        } else if (strcmp(argv[i], "--json") == 0) {
            cfg.json_output = 1;
        } else {
            return ERR(ConfigResult,
                str_from(arena_sprintf(perm, "Unknown flag: %s", argv[i])));
        }
    }

    return OK(ConfigResult, cfg);
}
```

`arena_strdup(perm, ...)` copies strings from `argv` and the environment into
the permanent arena so `Config` outlives this function.

---

## Step 3 — Building the URL

Pure computation, no I/O. The URL is built with `arena_sprintf` into scratch —
it only needs to live long enough for the HTTP call.

```c
static StrResult build_url(const Config *cfg, Arena *scratch) {
    const char *units_str;
    switch (cfg->units) {
        case UNITS_METRIC:   units_str = "metric";   break;
        case UNITS_IMPERIAL: units_str = "imperial"; break;
        case UNITS_STANDARD: units_str = "standard"; break;
        default:             units_str = "metric";
    }

    /* percent-encode the city name */
    char city_enc[512] = {0};
    size_t j = 0;
    for (size_t i = 0; i < cfg->city.len && j < sizeof(city_enc) - 4; i++) {
        unsigned char c = (unsigned char)cfg->city.ptr[i];
        if (c == ' ')
            city_enc[j++] = '+';
        else if (isalnum(c) || c == '-' || c == '_' || c == '.')
            city_enc[j++] = (char)c;
        else
            j += snprintf(city_enc + j, sizeof(city_enc) - j, "%%%02X", c);
    }

    char *url = arena_sprintf(scratch,
        "https://api.openweathermap.org/data/2.5/weather"
        "?q=%s&appid=%.*s&units=%s",
        city_enc,
        (int)cfg->api_key.len, cfg->api_key.ptr,
        units_str);

    return OK(StrResult, str_from(url));
}
```

---

## Step 4 — Fetching with libcurl

The curl write callback streams response chunks directly into an `AStr` builder
backed by scratch. No `realloc`, no fixed read buffer.

```c
typedef struct { AStr *builder; } CurlCtx;

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total = size * nmemb;
    CurlCtx *ctx = userdata;
    char tmp[total + 1];
    memcpy(tmp, ptr, total);
    tmp[total] = '\0';
    astr_push(ctx->builder, tmp);   // grows in scratch, never reallocs
    return total;
}

static FetchResult http_get(Str url, Arena *scratch) {
    CURL *curl = curl_easy_init();
    if (!curl) return ERR(FetchResult, str_from("curl_easy_init failed"));

    AStr    body = astr_new(scratch);
    CurlCtx ctx  = { .builder = &body };
    char *url_cstr = arena_strdup_str(scratch, url);  // NUL-terminate for curl

    curl_easy_setopt(curl, CURLOPT_URL,           url_cstr);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,  curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,      &ctx);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,        10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT,      "weather-cli/1.0");

    CURLcode rc = curl_easy_perform(curl);

    FetchResult result;
    if (rc != CURLE_OK) {
        result = ERR(FetchResult,
            str_from(arena_sprintf(scratch, "HTTP error: %s",
                                   curl_easy_strerror(rc))));
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        if      (http_code == 401) result = ERR(FetchResult, str_from("API key invalid"));
        else if (http_code == 404) result = ERR(FetchResult, str_from("City not found"));
        else if (http_code != 200) result = ERR(FetchResult,
            str_from(arena_sprintf(scratch, "Unexpected HTTP %ld", http_code)));
        else
            result = OK(FetchResult, str_from(body.s));
    }

    curl_easy_cleanup(curl);   // only non-arena resource — always cleaned up
    return result;
}
```

---

## Step 5 — Parsing JSON with json.h

`json_parse()` does one `malloc` for the entire DOM. We walk it, copy the
strings we need into `perm`, then call `free(root)` — leaving the arena clean.

### The allocation contract

```
json_parse()  →  one malloc  →  DOM in heap
    │
    │  walk DOM, obj_str() copies strings into perm arena
    ▼
free(root)    →  DOM gone, strings safe in perm
```

### Helper layer

Three small wrappers make the traversal clean:

```c
// Walk a json_object_s linked list — O(n) scan
static struct json_value_s *obj_get(struct json_object_s *obj, const char *key) {
    for (struct json_object_element_s *el = obj->start; el; el = el->next)
        if (strcmp(el->name->string, key) == 0) return el->value;
    return NULL;
}

// float from object key, or default
static float obj_float(struct json_object_s *obj, const char *key, float def) {
    struct json_number_s *n = json_value_as_number(obj_get(obj, key));
    return n ? (float)atof(n->number) : def;
}

// int from object key, or default
static int obj_int(struct json_object_s *obj, const char *key, int def) {
    return (int)obj_float(obj, key, (float)def);
}

// string from object key — copies into arena, returns "" on miss
static Str obj_str(struct json_object_s *obj, const char *key, Arena *a) {
    struct json_string_s *s = json_value_as_string(obj_get(obj, key));
    return s ? str_from(arena_strdup_n(a, s->string, s->string_size))
             : str_from("");
}
```

### parse_weather

```c
static WeatherResult parse_weather(Str body, Arena *perm, Arena *scratch) {
    (void)scratch;
    Weather w = {0};
    w.visibility = -1;

    struct json_value_s *root = json_parse(body.ptr, body.len);
    if (!root) return ERR(WeatherResult, str_from("failed to parse JSON"));

    struct json_object_s *top = json_value_as_object(root);
    if (!top) { free(root); return ERR(WeatherResult, str_from("root not object")); }

    w.city = obj_str(top, "name", perm);
    if (w.city.len == 0) { free(root); return ERR(WeatherResult, str_from("missing 'name'")); }

    struct json_object_s *main_obj = json_value_as_object(obj_get(top, "main"));
    if (!main_obj) { free(root); return ERR(WeatherResult, str_from("missing 'main'")); }

    w.temp       = obj_float(main_obj, "temp",       0.0f);
    w.feels_like = obj_float(main_obj, "feels_like", w.temp);
    w.temp_min   = obj_float(main_obj, "temp_min",   w.temp);
    w.temp_max   = obj_float(main_obj, "temp_max",   w.temp);
    w.humidity   = obj_int  (main_obj, "humidity",   0);

    struct json_array_s *weath_a = json_value_as_array(obj_get(top, "weather"));
    if (weath_a && weath_a->start) {
        struct json_object_s *w0 = json_value_as_object(weath_a->start->value);
        if (w0) {
            w.description = obj_str(w0, "description", perm);
            w.icon        = obj_str(w0, "icon",        perm);
        }
    }
    if (w.description.len == 0) w.description = str_from("unknown");

    struct json_object_s *wind = json_value_as_object(obj_get(top, "wind"));
    if (wind) {
        w.wind_speed = obj_float(wind, "speed", 0.0f);
        w.wind_deg   = obj_int  (wind, "deg",   0);
    }

    struct json_object_s *clouds = json_value_as_object(obj_get(top, "clouds"));
    if (clouds) w.clouds = obj_int(clouds, "all", 0);

    if (json_value_as_number(obj_get(top, "visibility")))
        w.visibility = obj_int(top, "visibility", -1);

    struct json_object_s *sys = json_value_as_object(obj_get(top, "sys"));
    if (sys) {
        w.country = obj_str(sys, "country", perm);
        w.sunrise = format_time_utc(obj_int(sys, "sunrise", 0), perm);
        w.sunset  = format_time_utc(obj_int(sys, "sunset",  0), perm);
    }
    if (w.country.len == 0) w.country = str_from("??");

    free(root);  // one free — entire DOM gone
    return OK(WeatherResult, w);
}
```

---

## Step 6 — Rendering

`render_weather` has no side effects beyond writing to stdout. It builds the
full output string in an `AStr` backed by scratch, then calls `fputs` once.

```c
static void render_weather(const Weather *w, Units units, Arena *scratch) {
    const char *tu = temp_unit(units);   // "°C" / "°F" / " K"
    const char *su = speed_unit(units);  // "m/s" / "mph"
    const char *em = icon_emoji(w->icon);

    AStr out = astr_new(scratch);

    astr_push(&out,  "\n");
    astr_pushf(&out, "  %s %.*s, %.*s\n", em,
        (int)w->city.len, w->city.ptr, (int)w->country.len, w->country.ptr);
    astr_pushf(&out, "  %-20s %.*s\n", "Condition:",
        (int)w->description.len, w->description.ptr);
    astr_push(&out,  "  ──────────────────────────────\n");
    astr_pushf(&out, "  %-20s %.1f%s\n", "Temperature:", w->temp, tu);
    astr_pushf(&out, "  %-20s %.1f%s\n", "Feels like:",  w->feels_like, tu);
    astr_pushf(&out, "  %-20s %.1f / %.1f%s\n",
        "Min / Max:", w->temp_min, w->temp_max, tu);
    astr_pushf(&out, "  %-20s %d%%\n",   "Humidity:",    w->humidity);
    astr_pushf(&out, "  %-20s %.1f %s %s (%d°)\n",
        "Wind:", w->wind_speed, su, wind_dir(w->wind_deg), w->wind_deg);
    if (w->visibility >= 0)
        astr_pushf(&out, "  %-20s %d m\n", "Visibility:", w->visibility);
    astr_pushf(&out, "  %-20s %d%%\n",   "Cloud cover:", w->clouds);
    astr_push(&out,  "  ──────────────────────────────\n");
    astr_pushf(&out, "  %-20s %.*s\n",
        "Sunrise:", (int)w->sunrise.len, w->sunrise.ptr);
    astr_pushf(&out, "  %-20s %.*s\n",
        "Sunset:",  (int)w->sunset.len,  w->sunset.ptr);
    astr_push(&out,  "\n");

    fputs(out.s, stdout);
}
```

Building into `AStr` first rather than calling `printf` per line avoids
interleaved output in a threaded context and makes the function trivially
testable by redirecting stdout.

---

## Memory layout

```
perm arena  (64 KB)
├── api_key string        (arena_strdup from env)
├── city string           (arena_strdup from argv)
├── Config struct
├── Weather struct
│   ├── city, country, description, icon  ← Str slices pointing here
│   └── sunrise, sunset                   ← Str slices pointing here
└── [never reset — lives for the whole program]

scratch arena  (256 KB)
├── URL string            (arena_sprintf in build_url)
├── HTTP response body    (AStr chunks from curl_write_cb)
└── rendered output       (AStr in render_weather)
    [conceptually reset when run() returns]

heap (outside arenas)
└── json.h DOM            (one malloc in json_parse, freed before parse_weather returns)
```

The program makes exactly **two** long-lived allocations (`arena_create`),
**one** short-lived heap allocation per run (the `json.h` DOM, freed
explicitly), and **zero** individual `malloc/free` calls for any string, struct,
or buffer.

---

## Cleanup strategies: `goto`, `defer`, and `run()`

The original version of `main` used `goto fail` — the canonical C pattern for
multiple exit points with shared cleanup. We refactored it, but all three
approaches are valid depending on your constraints.

### `goto fail` — standard C, one cleanup block

```c
int main(int argc, char **argv) {
    Arena perm    = arena_create(PERM_SIZE);
    Arena scratch = arena_create(SCRATCH_SIZE);
    int   rc      = 0;

    StrResult url_r = build_url(&cfg, &scratch);
    if (IS_ERR(url_r)) { rc = 1; goto done; }

    FetchResult fetch_r = http_get(UNWRAP_OK(url_r), &scratch);
    if (IS_ERR(fetch_r)) { rc = 1; goto done; }

    // ...

done:
    arena_destroy(&perm);
    arena_destroy(&scratch);
    return rc;
}
```

Perfectly fine and fully portable. The `goto` is structured — it only jumps
forward to a single cleanup label, never backward. Apple's infamous SSL bug
was a `goto` used badly; this pattern is not that.

### `defer` attribute — GCC/Clang, automatic cleanup

The `__attribute__((cleanup(...)))` extension calls a function automatically
when a variable goes out of scope, just like Rust's `Drop` or Go's `defer`.

```c
// Write one cleanup function per resource type
static void destroy_arena(Arena **a) { arena_destroy(*a); }
static void close_curl(CURL **c)     { if (*c) curl_easy_cleanup(*c); }

// Mark variables with defer — cleanup runs on any return, including early ones
#define defer(fn) __attribute__((cleanup(fn)))

int main(int argc, char **argv) {
    defer(destroy_arena) Arena perm    = arena_create(PERM_SIZE);
    defer(destroy_arena) Arena scratch = arena_create(SCRATCH_SIZE);
    // Both arenas are destroyed automatically on any return path.
    // No goto, no duplicated cleanup block.

    ConfigResult cfg_r = parse_args(argc, argv, &perm);
    if (IS_ERR(cfg_r)) {
        fprintf(stderr, "error: %.*s\n",
            (int)cfg_r.err.len, cfg_r.err.ptr);
        return 1;   // arenas cleaned up here automatically
    }

    // Works for CURL handles too:
    defer(close_curl) CURL *curl = curl_easy_init();
    if (!curl) return 1;   // curl cleaned up automatically

    // ...
    return 0;
}
```

This is the most ergonomic option and zero runtime cost — the compiler inserts
the cleanup calls at each exit point. The downside is it is GCC/Clang only
(`__attribute__` is not standard C). On your stack (gcc + zig cc on Linux) it
works perfectly.

The `defer` macro can also be combined with `TRY` from `rusty_utils.h` for
maximum expressiveness:

```c
int main(int argc, char **argv) {
    defer(destroy_arena) Arena perm    = arena_create(PERM_SIZE);
    defer(destroy_arena) Arena scratch = arena_create(SCRATCH_SIZE);

    // TRY unwraps or returns early — defer handles cleanup on that early return
    Config  cfg  = TRY(parse_args(argc, argv, &perm),   RunResult);
    Str     url  = TRY(build_url(&cfg, &scratch),        RunResult);
    Str     json = TRY(http_get(url, &scratch),          RunResult);
    Weather w    = TRY(parse_weather(json, &perm, &scratch), RunResult);
    render_weather(&w, cfg.units, &scratch);
    return 0;
}
```

Note: `TRY` uses GCC/Clang statement expressions (`__extension__({...})`), so
if you're already relying on that, `defer` adds no new compiler requirement.

### `run()` + flat `main()` — standard C, cleanest separation

The approach used in `weather.c`. Pipeline logic lives in `run()`, resource
ownership lives in `main()`:

```c
// run() propagates errors upward — knows nothing about cleanup
static RunResult run(int argc, char **argv, Arena *perm, Arena *scratch) { ... }

// main() owns arenas, always destroys them
int main(int argc, char **argv) {
    Arena perm    = arena_create(PERM_SIZE);
    Arena scratch = arena_create(SCRATCH_SIZE);

    RunResult result = run(argc, argv, &perm, &scratch);

    arena_destroy(&perm);    // always reached
    arena_destroy(&scratch); // always reached

    if (IS_ERR(result)) {
        fprintf(stderr, "error: %.*s\n",
            (int)result.err.len, result.err.ptr);
        return 1;
    }
    return 0;
}
```

No language extensions, maps directly to how you would structure this in Rust
(`main` calls a function returning `Result`, owns resources), and the
separation of concerns is explicit in the code structure.

### Comparison

| Approach | Standard C | Cleanup location | Best for |
|---|---|---|---|
| `goto fail` | ✅ Yes | One labelled block at bottom | Single resource, legacy codebases |
| `defer` attribute | ❌ GCC/Clang | Automatic at each exit point | Multiple resources, complex exit paths |
| `TRY` + `defer` | ❌ GCC/Clang | Automatic at each exit point | Maximum conciseness |
| `run()` + flat `main()` | ✅ Yes | `main` unconditionally | Pipeline programs, best separation |

---

## Usage

```sh
export OPENWEATHER_API_KEY=your_key_here

./weather Nairobi
./weather "New York" --units imperial
./weather Tokyo --units metric
./weather London --json          # raw JSON passthrough
```

Sample output:

```
Fetching weather for Nairobi...

  ⛅ Nairobi, KE
  Condition:           partly cloudy
  ──────────────────────────────
  Temperature:         19.4°C
  Feels like:          19.1°C
  Min / Max:           17.8 / 20.6°C
  Humidity:            72%
  Wind:                3.1 m/s NE (50°)
  Visibility:          10000 m
  Cloud cover:         40%
  ──────────────────────────────
  Sunrise:             03:36 UTC
  Sunset:              15:42 UTC
```

---

## What's next

Natural extensions to this codebase:

- **Parallel city fetching** — pass a `city[]` array to `run`, fetch with
  pthreads; each thread gets a thread-local scratch arena so there is zero
  allocator lock contention (same pattern as `http.c` in `arena.h`)
- **Caching** — use `locci-kv` as a local store; key = city name, value = JSON
  blob with an expiry timestamp; skip the HTTP call on cache hit
- **WASM target** — compile to WASI with `wasi-sdk` and host in Locci
  Functions; the arena pattern fits linear-memory WASM perfectly since there
  is no system allocator contention
- **Forecast mode** — swap `/data/2.5/weather` for `/data/2.5/forecast` which
  returns an array of 3-hour intervals; `AArr` from `arena.h` is a natural fit
  for collecting them

---

## Full source

- `weather.c` — this document
- `arena.h` — arena allocator, `Str`, `AStr`, `AArr`
- `rusty_utils.h` — `Option`, `Result`, `TRY`
- `json.h` — [github.com/sheredom/json.h](https://github.com/sheredom/json.h)

All code MIT licensed.