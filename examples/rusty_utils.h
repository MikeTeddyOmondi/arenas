/*
 * rusty_utils.h — Option<T>, Result<T,E>, TRY for C
 *
 * Requires arena.h (for Str). Drop both headers into your project.
 *
 * USAGE
 * -----
 * In exactly ONE .c file, before including:
 *
 *   #define RUSTY_UTILS_IMPLEMENTATION
 *   #include "rusty_utils.h"
 *
 * All other files:
 *   #include "rusty_utils.h"
 */

#ifndef RUSTY_UTILS_H
#define RUSTY_UTILS_H

#include <stddef.h>
#include <stdio.h>

/* ------------------------------------------------------------------ */
/*  Option<T>                                                           */
/* ------------------------------------------------------------------ */

typedef enum { OPTION_NONE, OPTION_SOME } OptionTag;

/*
 * Declare a concrete Option type:
 *   typedef OPTION(int)  OptionInt;
 *   typedef OPTION(Str)  OptionStr;
 */
#define OPTION(T)          \
    struct {               \
        OptionTag tag;     \
        T         val;     \
    }

#define SOME(T, v)         ((T){ .tag = OPTION_SOME, .val  = (v) })
#define NONE(T)            ((T){ .tag = OPTION_NONE                })

#define IS_SOME(o)         ((o).tag == OPTION_SOME)
#define IS_NONE(o)         ((o).tag == OPTION_NONE)

/* Panics in debug builds if called on NONE */
#define UNWRAP(o)          \
    ( IS_SOME(o)           \
        ? (o).val          \
        : (fprintf(stderr, "UNWRAP on NONE at %s:%d\n", __FILE__, __LINE__), \
           __builtin_trap(), (o).val) )

#define UNWRAP_OR(o, def)  (IS_SOME(o) ? (o).val : (def))

/* ------------------------------------------------------------------ */
/*  Result<T, E>                                                        */
/* ------------------------------------------------------------------ */

typedef enum { RESULT_OK, RESULT_ERR } ResultTag;

/*
 * Declare a concrete Result type:
 *   typedef RESULT(int, Str)  IntResult;
 *   typedef RESULT(Config*,Str) ConfigResult;
 */
#define RESULT(T, E)       \
    struct {               \
        ResultTag tag;     \
        union {            \
            T val;         \
            E err;         \
        };                 \
    }

#define OK(T, v)           ((T){ .tag = RESULT_OK,  .val = (v) })
#define ERR(T, e)          ((T){ .tag = RESULT_ERR, .err = (e) })

#define IS_OK(r)           ((r).tag == RESULT_OK)
#define IS_ERR(r)          ((r).tag == RESULT_ERR)

#define UNWRAP_OK(r)       \
    ( IS_OK(r)             \
        ? (r).val          \
        : (fprintf(stderr, "UNWRAP_OK on ERR at %s:%d\n", __FILE__, __LINE__), \
           __builtin_trap(), (r).val) )

#define UNWRAP_ERR(r)      \
    ( IS_ERR(r)            \
        ? (r).err          \
        : (fprintf(stderr, "UNWRAP_ERR on OK at %s:%d\n", __FILE__, __LINE__), \
           __builtin_trap(), (r).err) )

/* ------------------------------------------------------------------ */
/*  TRY — Rust's ? operator                                             */
/*                                                                      */
/*  Requires GCC/Clang statement-expression extension (__auto_type).   */
/*  OutT must be a Result type whose .err field matches _r.err.        */
/*                                                                      */
/*  int port = TRY(parse_port(s, scratch), ConfigResult);              */
/* ------------------------------------------------------------------ */
#define TRY(expr, OutT)                         \
    __extension__({                             \
        __auto_type _r = (expr);                \
        if (IS_ERR(_r))                         \
            return ERR(OutT, _r.err);           \
        UNWRAP_OK(_r);                          \
    })

/* ------------------------------------------------------------------ */
/*  Common Result aliases                                               */
/*                                                                      */
/*  These need Str from arena.h — include arena.h first.               */
/* ------------------------------------------------------------------ */

/* Result<Str, Str>  — string value or error message */
typedef RESULT(Str, Str)   StrResult;

/* Result<int, Str>  — int value or error message    */
typedef RESULT(int, Str)   IntResult;

/* Result<void*, Str> — pointer or error message     */
typedef RESULT(void*, Str) PtrResult;

/* Result<int, Str> used as "unit Ok" (val unused)   */
typedef RESULT(int, Str)   VoidResult;

#define OK_VOID(T)  OK(T, 0)

/* ------------------------------------------------------------------ */
/*  Option aliases                                                      */
/* ------------------------------------------------------------------ */

typedef OPTION(int)   OptionInt;
typedef OPTION(Str)   OptionStr;
typedef OPTION(float) OptionFloat;

#endif /* RUSTY_UTILS_H */