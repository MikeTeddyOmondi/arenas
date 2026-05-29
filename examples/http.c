/*
 * http.c — Minimal arena-backed HTTP/1.1 server
 *
 * Arena patterns demonstrated:
 *   perm    arena — route table + server config (never reset)
 *   scratch arena — per-request allocation, reset after each request
 *   thread-local  — one scratch arena per thread, zero lock contention
 *   arena_save/restore — rollback on parse error, free all per-request
 *                        memory in O(1) at end of connection
 *
 * Compile (from repo root):
 *   gcc -Wall -Wextra -pthread -o bin/http_server examples/http.c
 *   zig cc -Wall -Wextra -pthread -o bin/http_server examples/http.c
 *
 * Run:
 *   ./http_server 8080
 *
 * Test:
 *   curl http://localhost:8080/
 *   curl http://localhost:8080/health
 *   curl -X POST http://localhost:8080/echo -d "hello"
 *   curl http://localhost:8080/stats
 */

#define ARENA_IMPLEMENTATION
#include "../arena.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <signal.h>
#include <stdatomic.h>

/* ================================================================== */
/*  Config                                                              */
/* ================================================================== */

#define DEFAULT_PORT      8080
#define BACKLOG           128
#define RECV_BUF_SIZE     (8  * 1024)   /* 8 KB read buffer per request  */
#define SCRATCH_SIZE      (64 * 1024)   /* 64 KB per-thread scratch arena */
#define PERM_SIZE         (256 * 1024)  /* 256 KB permanent arena         */
#define MAX_HEADERS       32
#define MAX_ROUTES        64

/* ================================================================== */
/*  Types                                                               */
/* ================================================================== */

typedef struct {
    Str key;
    Str value;
} Header;

typedef struct {
    Str    method;
    Str    path;
    Str    version;
    Header headers[MAX_HEADERS];
    int    header_count;
    Str    body;
} Request;

typedef struct {
    int         status;
    const char *status_text;
    const char *content_type;
    char       *body;        /* arena-allocated, may be NULL */
    size_t      body_len;
} Response;

/* Handler: receives parsed request + scratch arena, returns a Response.
 * All strings in the Response must be allocated from scratch. */
typedef Response (*HandlerFn)(const Request *req, Arena *scratch);

typedef struct {
    const char *method;   /* "GET", "POST", "*" = any method  */
    const char *path;     /* exact path, "*" = catch-all       */
    HandlerFn   handler;
} Route;

typedef struct {
    Route  routes[MAX_ROUTES];
    int    route_count;
    Arena *perm;           /* routes are interned here          */
} Router;

/* Passed through to each connection thread */
typedef struct {
    int     fd;
    Router *router;
    char    client_ip[INET_ADDRSTRLEN];
} ConnCtx;

/* ================================================================== */
/*  Global stats (atomic so threads can update safely)                  */
/* ================================================================== */

static atomic_size_t g_requests_total   = 0;
static atomic_size_t g_requests_200     = 0;
static atomic_size_t g_requests_404     = 0;
static atomic_size_t g_requests_other   = 0;

/* ================================================================== */
/*  Thread-local scratch arena — one per thread, no locking needed     */
/* ================================================================== */

static __thread Arena t_scratch;
static __thread int   t_scratch_init = 0;

static Arena *get_scratch(void) {
    if (!t_scratch_init) {
        t_scratch      = arena_create(SCRATCH_SIZE);
        t_scratch_init = 1;
    }
    return &t_scratch;
}

/* ================================================================== */
/*  Response helpers                                                    */
/* ================================================================== */

static Response make_response(int status, const char *status_text,
                               const char *content_type, char *body) {
    return (Response){
        .status       = status,
        .status_text  = status_text,
        .content_type = content_type,
        .body         = body,
        .body_len     = body ? strlen(body) : 0,
    };
}

/*
 * Serialise a Response to the fd.
 * The header line is built in scratch — no static buffers, any size.
 */
static void write_response(int fd, const Response *res, Arena *scratch) {
    char *header = arena_sprintf(scratch,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n",
        res->status,
        res->status_text  ? res->status_text  : "OK",
        res->content_type ? res->content_type : "text/plain",
        res->body_len
    );
    write(fd, header, strlen(header));
    if (res->body && res->body_len > 0)
        write(fd, res->body, res->body_len);
}

/* ================================================================== */
/*  Request parser                                                      */
/*                                                                      */
/*  All strings in the returned Request are Str slices into scratch.   */
/*  No copies into perm — everything disappears when scratch resets.   */
/* ================================================================== */

static Request *parse_request(const char *raw, Arena *scratch) {
    /*
     * Save the scratch position before we touch it.
     * On failure we roll back — the caller's mark is unaffected.
     */
    ArenaMark mark = arena_save(scratch);
    Request  *req  = arena_alloc_zero(scratch, sizeof(Request));

    /* Mutable working copy so we can NUL-terminate in-place */
    char *work = arena_strdup(scratch, raw);
    char *rest;

    /* ---- Request line: METHOD SP path SP HTTP/version CRLF ---- */
    char *nl = strchr(work, '\n');
    if (!nl) goto fail;
    *nl  = '\0';
    rest = nl + 1;

    /* trim trailing \r */
    if (nl > work && *(nl-1) == '\r') *(nl-1) = '\0';

    char *sp1 = strchr(work, ' ');
    if (!sp1) goto fail;
    *sp1 = '\0';

    char *sp2 = strchr(sp1 + 1, ' ');
    if (sp2) {
        *sp2          = '\0';
        req->version  = str_from(sp2 + 1);
    }

    req->method = str_from(work);
    req->path   = str_from(sp1 + 1);

    /* ---- Headers: Key: Value CRLF ... blank line ---- */
    char *line = rest;
    while (*line) {
        /* blank line = end of headers */
        if (*line == '\r' && *(line+1) == '\n') { line += 2; break; }
        if (*line == '\n')                       { line += 1; break; }

        nl = strchr(line, '\n');
        if (!nl) break;
        *nl  = '\0';
        rest = nl + 1;

        size_t llen = strlen(line);
        if (llen && line[llen-1] == '\r') line[--llen] = '\0';

        char *colon = strchr(line, ':');
        if (!colon) { line = rest; continue; }
        *colon = '\0';

        const char *val = colon + 1;
        while (*val == ' ') val++;

        if (req->header_count < MAX_HEADERS) {
            Header *h = &req->headers[req->header_count++];
            h->key    = str_from(line);
            h->value  = str_from(val);
        }
        line = rest;
    }

    /* ---- Body (whatever remains after blank line) ---- */
    if (*line) req->body = str_from(line);

    return req;

fail:
    arena_restore(scratch, mark);
    return NULL;
}

/* ================================================================== */
/*  Router                                                              */
/* ================================================================== */

/*
 * Routes are stored in perm arena so they survive for the server lifetime.
 * Lookup is O(n) linear scan — fine for small route tables.
 */
static void router_add(Router *r, const char *method, const char *path,
                        HandlerFn handler) {
    if (r->route_count >= MAX_ROUTES) return;
    Route *route  = &r->routes[r->route_count++];
    route->method  = arena_strdup(r->perm, method);
    route->path    = arena_strdup(r->perm, path);
    route->handler = handler;
}

static HandlerFn router_match(const Router *r, Str method, Str path) {
    for (int i = 0; i < r->route_count; i++) {
        const Route *rt = &r->routes[i];
        int m = strcmp(rt->method, "*") == 0 || str_eq(method, str_from(rt->method));
        int p = strcmp(rt->path,   "*") == 0 || str_eq(path,   str_from(rt->path));
        if (m && p) return rt->handler;
    }
    return NULL;
}

/* ================================================================== */
/*  Route handlers                                                      */
/*                                                                      */
/*  Each handler allocates its response body in scratch.               */
/*  The body is written to the socket then scratch is reset — gone.    */
/* ================================================================== */

static Response handle_index(const Request *req, Arena *scratch) {
    (void)req;
    char *body = arena_strdup(scratch,
        "{\n"
        "  \"server\": \"arena-http\",\n"
        "  \"routes\": [\n"
        "    {\"method\":\"GET\",  \"path\":\"/\",       \"desc\":\"this page\"},\n"
        "    {\"method\":\"GET\",  \"path\":\"/health\", \"desc\":\"health check\"},\n"
        "    {\"method\":\"*\",    \"path\":\"/echo\",   \"desc\":\"echo method, path, headers, body\"},\n"
        "    {\"method\":\"GET\",  \"path\":\"/stats\",  \"desc\":\"request counters\"}\n"
        "  ]\n"
        "}\n"
    );
    return make_response(200, "OK", "application/json", body);
}

static Response handle_health(const Request *req, Arena *scratch) {
    (void)req;
    char *body = arena_strdup(scratch, "{\"status\":\"ok\"}\n");
    return make_response(200, "OK", "application/json", body);
}

static Response handle_echo(const Request *req, Arena *scratch) {
    AStr b = astr_new(scratch);
    astr_pushf(&b, "{\n  \"method\": \"%.*s\",\n  \"path\": \"%.*s\",\n  \"version\": \"%.*s\",\n  \"headers\": {",
        (int)req->method.len,  req->method.ptr,
        (int)req->path.len,    req->path.ptr,
        (int)req->version.len, req->version.ptr ? req->version.ptr : "");

    for (int i = 0; i < req->header_count; i++) {
        const Header *h = &req->headers[i];
        astr_pushf(&b, "\n    \"%.*s\": \"%.*s\"%s",
            (int)h->key.len, h->key.ptr,
            (int)h->value.len, h->value.ptr,
            i < req->header_count - 1 ? "," : "");
    }

    astr_push(&b, "\n  }");
    if (req->body.ptr && req->body.len > 0)
        astr_pushf(&b, ",\n  \"body\": \"%.*s\"", (int)req->body.len, req->body.ptr);
    astr_push(&b, "\n}\n");

    return make_response(200, "OK", "application/json", b.s);
}

static Response handle_stats(const Request *req, Arena *scratch) {
    (void)req;
    size_t total = atomic_load(&g_requests_total);
    size_t r200  = atomic_load(&g_requests_200);
    size_t r404  = atomic_load(&g_requests_404);
    size_t other = atomic_load(&g_requests_other);

    char *body = arena_sprintf(scratch,
        "{\n"
        "  \"requests_total\" : %zu,\n"
        "  \"requests_200\"   : %zu,\n"
        "  \"requests_404\"   : %zu,\n"
        "  \"requests_other\" : %zu\n"
        "}\n",
        total, r200, r404, other
    );
    return make_response(200, "OK", "application/json", body);
}

static Response handle_not_found(const Request *req, Arena *scratch) {
    (void)req;
    return make_response(404, "Not Found", "application/json",
        arena_strdup(scratch, "{\"error\":\"not found\"}\n"));
}

static Response handle_method_not_allowed(const Request *req, Arena *scratch) {
    (void)req;
    return make_response(405, "Method Not Allowed", "application/json",
        arena_strdup(scratch, "{\"error\":\"method not allowed\"}\n"));
}

/* ================================================================== */
/*  Connection handler — runs in a detached thread                     */
/* ================================================================== */

static void *conn_thread(void *arg) {
    ConnCtx *ctx     = arg;
    Arena   *scratch = get_scratch();  /* thread-local: no mutex needed */

    /*
     * Save scratch BEFORE any per-request work.
     * arena_restore at the end = O(1) free of everything allocated
     * for this request: read buffer, parsed request, response body.
     */
    ArenaMark tick = arena_save(scratch);

    /* Read the request into scratch — no fixed global buffer */
    char    *buf = arena_alloc(scratch, RECV_BUF_SIZE);
    ssize_t  n   = recv(ctx->fd, buf, RECV_BUF_SIZE - 1, 0);

    Response res;

    if (n <= 0) {
        goto done;
    }
    buf[n] = '\0';

    {
        Request *req = parse_request(buf, scratch);

        if (!req) {
            res = make_response(400, "Bad Request", "application/json",
                                arena_strdup(scratch, "{\"error\":\"bad request\"}\n"));
            write_response(ctx->fd, &res, scratch);
            goto log_done;
        }

        /*
         * Route lookup:
         * 1. Exact method + path match → call handler
         * 2. Path matches but different method → 405
         * 3. No path match → 404
         */
        HandlerFn handler = router_match(ctx->router, req->method, req->path);
        if (handler) {
            res = handler(req, scratch);
        } else {
            Str any = str_from("*");
            HandlerFn any_method = router_match(ctx->router, any, req->path);
            res = any_method
                ? handle_method_not_allowed(req, scratch)
                : handle_not_found(req, scratch);
        }

        write_response(ctx->fd, &res, scratch);

log_done:
        /* Update stats */
        atomic_fetch_add(&g_requests_total, 1);
        if      (res.status == 200) atomic_fetch_add(&g_requests_200, 1);
        else if (res.status == 404) atomic_fetch_add(&g_requests_404, 1);
        else                        atomic_fetch_add(&g_requests_other, 1);

        printf("[%s] %.*s %.*s → %d  (scratch used: %zu B)\n",
            ctx->client_ip,
            req ? (int)req->method.len : 1, req ? req->method.ptr : "?",
            req ? (int)req->path.len   : 1, req ? req->path.ptr   : "?",
            res.status,
            arena_bytes_used(scratch));
    }

done:
    close(ctx->fd);

    /*
     * One restore call frees:
     *   - the 8 KB read buffer
     *   - the mutable working copy of the raw request
     *   - all parsed Str slices and the Request struct
     *   - the formatted response body
     *   - the serialised HTTP header line
     *
     * Zero individual free() calls. No leaks possible.
     */
    arena_restore(scratch, tick);

    free(ctx);   /* ctx was malloc'd so the thread can own it */
    return NULL;
}

/* ================================================================== */
/*  main                                                                */
/* ================================================================== */

int main(int argc, char **argv) {
    int port = argc > 1 ? atoi(argv[1]) : DEFAULT_PORT;

    /*
     * perm arena — lives for the server's lifetime.
     * Route strings are interned here once at startup.
     */
    Arena  perm   = arena_create(PERM_SIZE);
    Router router = { .route_count = 0, .perm = &perm };

    router_add(&router, "GET", "/",       handle_index);
    router_add(&router, "GET", "/health", handle_health);
    router_add(&router, "*",   "/echo",   handle_echo);
    router_add(&router, "GET", "/stats",  handle_stats);

    /* TCP socket */
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); return 1; }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family      = AF_INET,
        .sin_port        = htons((uint16_t)port),
        .sin_addr.s_addr = INADDR_ANY,
    };
    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); return 1;
    }
    if (listen(server_fd, BACKLOG) < 0) { perror("listen"); return 1; }

    signal(SIGPIPE, SIG_IGN);  /* ignore broken-pipe on disconnected clients */

    printf("arena-http listening on :%d\n", port);
    printf("perm arena  : %d KB\n", PERM_SIZE  / 1024);
    printf("scratch/thr : %d KB (thread-local, reset each request)\n",
           SCRATCH_SIZE / 1024);
    printf("perm used at startup: %zu B (route table)\n\n",
           arena_bytes_used(&perm));

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t          client_len = sizeof(client_addr);
        int fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (fd < 0) { perror("accept"); continue; }

        /*
         * ConnCtx is malloc'd — the thread takes full ownership and free's it.
         * Everything else (buffers, parsed data) goes into the thread-local
         * scratch arena and is freed via arena_restore.
         */
        ConnCtx *ctx = malloc(sizeof(ConnCtx));
        if (!ctx) { close(fd); continue; }

        ctx->fd     = fd;
        ctx->router = &router;
        inet_ntop(AF_INET, &client_addr.sin_addr,
                  ctx->client_ip, sizeof(ctx->client_ip));

        pthread_t      tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_create(&tid, &attr, conn_thread, ctx);
        pthread_attr_destroy(&attr);
    }

    /* Unreachable under normal operation */
    arena_destroy(&perm);
    close(server_fd);
    return 0;
}
