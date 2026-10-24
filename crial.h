/*
 * Header-only struct serialization library.
 * Computes a struct's true size (following pointers into malloc'd arrays and
 * nested structs, unlike sizeof), writes it as raw bytes to a FILE* or to a
 * memory buffer, and rebuilds it from those bytes into a single memory block
 * that one free() releases. WARNING: coded with substantial Claude-code help
 *
 * Copyright (c) 2026 Fernando Muñoz
 * MIT license. See bottom of file.
 */


/*
 * Describe each struct right after its declaration, listing EVERY member in
 * declaration order (a missing or misordered member is a compile error):
 *
 *   typedef struct { int n; double *vals; s_point origin; } s_vec;
 *   CRIAL_DEFINE(s_vec,
 *       (CRIAL_VALUE,     int,     n),
 *       (CRIAL_PTR_ARRAY, double,  vals, n),
 *       (CRIAL_VALUE,     s_point, origin))   // s_point has its own CRIAL_DEFINE
 *
 *   (CRIAL_VALUE,       type, name)         for  type name;
 *   (CRIAL_FIXED_ARRAY, type, name)         for  type name[N];
 *   (CRIAL_PTR_ARRAY,   type, name, count)  for  type *name;  pointing to `count`
 *                                                elements (an integer member,
 *                                                listed earlier as its own
 *                                                CRIAL_VALUE)
 *   (CRIAL_PTR,         type, name)         for  type *name;  pointing to one
 *                                                element, or NULL
 *
 * `type` must be exactly the member's declared type, and either a basic type
 * (int, double, uint32_t, bool, ...: see CRIAL_IS_BASIC_* below) or a struct
 * with its own CRIAL_DEFINE. It must be a single word: for other scalars,
 * typedef a one-word name and mark it as basic:
 *   typedef unsigned long long ull;
 *   #define CRIAL_IS_BASIC_ull CRIAL_BASIC
 * Basic types are copied byte for byte, pointers included, so never mark a
 * type that contains pointers as basic.
 *
 * Given a live object x of type T:
 *   CRIAL_WRITE_SIZE(T, x)                            bytes x serializes to
 *   CRIAL_WRITE_FILE(T, x, f)                         write to a FILE*
 *   CRIAL_WRITE_BUF (T, x, buf, buf_len)              write to memory
 * Given raw_len bytes at raw holding exactly one written object:
 *   CRIAL_READ_MALLOC(T, raw, raw_len)                rebuild into a malloc'd T*
 *   CRIAL_READ_SIZE  (T, raw, raw_len)                bytes READ_INTO needs
 *   CRIAL_READ_INTO  (T, raw, raw_len, dst, dst_len)  rebuild into dst
 * The rebuilt T is an ordinary struct whose pointers point into the same
 * block: free the block, never an inner pointer.
 *
 * All of them return 0 on failure (READ_MALLOC returns NULL), and the int ones
 * 1 on success. Writing fails on a negative count, a NULL array with count > 0,
 * an I/O error or a too small buf. Reading fails on truncated, oversized or
 * malformed raw, or a too small or misaligned dst. Reads never go out of
 * bounds, even on untrusted input. WRITE_FILE may have written part of x when
 * it fails; WRITE_SIZE fails in the same cases, so call it first.
 *
 * Data must be tree-shaped: each pointer owns what it points to. A struct may
 * point to its own type (linked lists, trees), but nesting is limited to
 * CRIAL_MAX_DEPTH levels (200 by default; #define it before including to
 * change it), as each level takes stack space. Anything deeper, any cycle
 * (e.g. a doubly linked or circular list) and input nesting too deeply make
 * every call return 0. Two pointers to the same object are not detected: it
 * is written twice and read back as two copies. Prefer a CRIAL_PTR_ARRAY over
 * a long linked list.
 *
 * Pipes have no message boundaries, so send the size first:
 *   uint64_t n = CRIAL_WRITE_SIZE(T, x);
 *   fwrite(&n, sizeof n, 1, out);
 *   CRIAL_WRITE_FILE(T, x, out);
 * and on the other end read n, then exactly n bytes, then CRIAL_READ_MALLOC.
 * MPI keeps message boundaries itself: MPI_Probe + MPI_Get_count(&status,
 * MPI_BYTE, &n) give raw_len before MPI_Recv.
 *
 * Data is stored in host byte order and with host type sizes, so read it back
 * only on machines that share them (fixed-width types like int32_t help).
 * Requires C11 and GCC or Clang.
 *
 * Example:
 *   typedef struct { double lat, lon; } s_location;
 *   CRIAL_DEFINE(s_location,
 *       (CRIAL_VALUE, double, lat),
 *       (CRIAL_VALUE, double, lon))
 *
 *   typedef struct {
 *       char        name[16];
 *       int         n;
 *       double     *values;     // n readings
 *       s_location *location;   // NULL if unknown
 *   } s_series;
 *   CRIAL_DEFINE(s_series,
 *       (CRIAL_FIXED_ARRAY, char,       name),
 *       (CRIAL_VALUE,       int,        n),
 *       (CRIAL_PTR_ARRAY,   double,     values, n),
 *       (CRIAL_PTR,         s_location, location))
 *
 *   s_location here = { 41.39, 2.11 };
 *   double     v[3] = { 20.5, 21.0, 21.4 };
 *   s_series   s    = { "temperature", 3, v, &here };
 *
 *   size_t n = CRIAL_WRITE_SIZE(s_series, s);           // 16 + 4 + 3*8 + 1 + 16 = 61
 *   unsigned char *buf = malloc(n);
 *   CRIAL_WRITE_BUF(s_series, s, buf, n);               // or CRIAL_WRITE_FILE
 *
 *   s_series *r = CRIAL_READ_MALLOC(s_series, buf, n);  // e.g. after sending buf
 *   printf("%s %g %g\n", r->name, r->values[2], r->location->lat);
 *   free(r);                                            // releases values and location too
 *   free(buf);
 */

#ifndef HLIBS_CRIAL_H
#define HLIBS_CRIAL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>


/* ---------------------------------------------------------------------- */
/* Preprocessor utilities                                                  */
/* ---------------------------------------------------------------------- */

/* A trailing ~ is passed wherever a variadic macro could otherwise get an
 * empty `...`, which is a pedantic warning before C23. */

#define CRIAL_CAT(a, b)  a##b
#define CRIAL_CAT_(a, b) CRIAL_CAT(a, b)    /* expands a and b first */
#define CRIAL_EXPAND(x) x
#define CRIAL_APPLY(macro, args) macro args

/* Parts of an entry: (kind, type, name) or (kind, type, name, count) */
#define CRIAL_FIRST(kind, ...) kind
#define CRIAL_REST(kind, ...)  __VA_ARGS__
#define CRIAL_THIRD_(kind, type, name, ...) name
#define CRIAL_THIRD(...) CRIAL_EXPAND(CRIAL_THIRD_(__VA_ARGS__, ~))
#define CRIAL_NAME_OF(entry) CRIAL_APPLY(CRIAL_THIRD, entry)

/* CRIAL_FOR_EACH(WHAT, T, a, b, ...) expands to WHAT(T, a) WHAT(T, b) ...,
 * for up to 64 arguments. */
#define CRIAL_FE_1(WHAT, T, x)       WHAT(T, x)
#define CRIAL_FE_2(WHAT, T, x, ...)  WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_1(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_3(WHAT, T, x, ...)  WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_2(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_4(WHAT, T, x, ...)  WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_3(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_5(WHAT, T, x, ...)  WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_4(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_6(WHAT, T, x, ...)  WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_5(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_7(WHAT, T, x, ...)  WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_6(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_8(WHAT, T, x, ...)  WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_7(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_9(WHAT, T, x, ...)  WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_8(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_10(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_9(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_11(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_10(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_12(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_11(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_13(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_12(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_14(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_13(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_15(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_14(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_16(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_15(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_17(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_16(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_18(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_17(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_19(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_18(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_20(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_19(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_21(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_20(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_22(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_21(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_23(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_22(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_24(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_23(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_25(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_24(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_26(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_25(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_27(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_26(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_28(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_27(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_29(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_28(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_30(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_29(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_31(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_30(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_32(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_31(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_33(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_32(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_34(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_33(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_35(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_34(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_36(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_35(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_37(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_36(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_38(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_37(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_39(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_38(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_40(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_39(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_41(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_40(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_42(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_41(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_43(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_42(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_44(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_43(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_45(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_44(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_46(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_45(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_47(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_46(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_48(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_47(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_49(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_48(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_50(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_49(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_51(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_50(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_52(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_51(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_53(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_52(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_54(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_53(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_55(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_54(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_56(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_55(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_57(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_56(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_58(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_57(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_59(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_58(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_60(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_59(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_61(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_60(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_62(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_61(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_63(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_62(WHAT, T, __VA_ARGS__))
#define CRIAL_FE_64(WHAT, T, x, ...) WHAT(T, x) CRIAL_EXPAND(CRIAL_FE_63(WHAT, T, __VA_ARGS__))

#define CRIAL_GET_FE( \
    _1,  _2,  _3,  _4,  _5,  _6,  _7,  _8,  _9,  _10, \
    _11, _12, _13, _14, _15, _16, _17, _18, _19, _20, \
    _21, _22, _23, _24, _25, _26, _27, _28, _29, _30, \
    _31, _32, _33, _34, _35, _36, _37, _38, _39, _40, \
    _41, _42, _43, _44, _45, _46, _47, _48, _49, _50, \
    _51, _52, _53, _54, _55, _56, _57, _58, _59, _60, \
    _61, _62, _63, _64, NAME, ...) NAME

#define CRIAL_FOR_EACH(WHAT, T, ...) \
    CRIAL_EXPAND(CRIAL_GET_FE(__VA_ARGS__, \
        CRIAL_FE_64, CRIAL_FE_63, CRIAL_FE_62, CRIAL_FE_61, CRIAL_FE_60, \
        CRIAL_FE_59, CRIAL_FE_58, CRIAL_FE_57, CRIAL_FE_56, CRIAL_FE_55, \
        CRIAL_FE_54, CRIAL_FE_53, CRIAL_FE_52, CRIAL_FE_51, CRIAL_FE_50, \
        CRIAL_FE_49, CRIAL_FE_48, CRIAL_FE_47, CRIAL_FE_46, CRIAL_FE_45, \
        CRIAL_FE_44, CRIAL_FE_43, CRIAL_FE_42, CRIAL_FE_41, CRIAL_FE_40, \
        CRIAL_FE_39, CRIAL_FE_38, CRIAL_FE_37, CRIAL_FE_36, CRIAL_FE_35, \
        CRIAL_FE_34, CRIAL_FE_33, CRIAL_FE_32, CRIAL_FE_31, CRIAL_FE_30, \
        CRIAL_FE_29, CRIAL_FE_28, CRIAL_FE_27, CRIAL_FE_26, CRIAL_FE_25, \
        CRIAL_FE_24, CRIAL_FE_23, CRIAL_FE_22, CRIAL_FE_21, CRIAL_FE_20, \
        CRIAL_FE_19, CRIAL_FE_18, CRIAL_FE_17, CRIAL_FE_16, CRIAL_FE_15, \
        CRIAL_FE_14, CRIAL_FE_13, CRIAL_FE_12, CRIAL_FE_11, CRIAL_FE_10, \
        CRIAL_FE_9,  CRIAL_FE_8,  CRIAL_FE_7,  CRIAL_FE_6,  CRIAL_FE_5,  \
        CRIAL_FE_4,  CRIAL_FE_3,  CRIAL_FE_2,  CRIAL_FE_1, ~)(WHAT, T, __VA_ARGS__))


/* ---------------------------------------------------------------------- */
/* Basic types                                                             */
/* ---------------------------------------------------------------------- */

/* CRIAL_IS_BASIC(type) is 1 if CRIAL_IS_BASIC_<type> is defined as
 * CRIAL_BASIC, else 0. It only looks at the spelling of `type`: the pasted
 * name expands to a comma that shifts CRIAL_CHECK_N's arguments, selecting 1;
 * any other name is left as is, selecting 0. */
#define CRIAL_BASIC , 1
#define CRIAL_CHECK_N(x, n, ...) n
#define CRIAL_CHECK(...) CRIAL_CHECK_N(__VA_ARGS__, 0, ~)
#define CRIAL_IS_BASIC(type) CRIAL_CHECK(CRIAL_CAT_(CRIAL_IS_BASIC_, type))

#define CRIAL_IS_BASIC_char      CRIAL_BASIC
#define CRIAL_IS_BASIC_short     CRIAL_BASIC
#define CRIAL_IS_BASIC_int       CRIAL_BASIC
#define CRIAL_IS_BASIC_long      CRIAL_BASIC
#define CRIAL_IS_BASIC_signed    CRIAL_BASIC
#define CRIAL_IS_BASIC_unsigned  CRIAL_BASIC
#define CRIAL_IS_BASIC_float     CRIAL_BASIC
#define CRIAL_IS_BASIC_double    CRIAL_BASIC
#define CRIAL_IS_BASIC__Bool     CRIAL_BASIC    /* bool before C23 */
#define CRIAL_IS_BASIC_bool      CRIAL_BASIC    /* bool from C23 on */
#define CRIAL_IS_BASIC_size_t    CRIAL_BASIC
#define CRIAL_IS_BASIC_ptrdiff_t CRIAL_BASIC
#define CRIAL_IS_BASIC_intptr_t  CRIAL_BASIC
#define CRIAL_IS_BASIC_uintptr_t CRIAL_BASIC
#define CRIAL_IS_BASIC_int8_t    CRIAL_BASIC
#define CRIAL_IS_BASIC_int16_t   CRIAL_BASIC
#define CRIAL_IS_BASIC_int32_t   CRIAL_BASIC
#define CRIAL_IS_BASIC_int64_t   CRIAL_BASIC
#define CRIAL_IS_BASIC_uint8_t   CRIAL_BASIC
#define CRIAL_IS_BASIC_uint16_t  CRIAL_BASIC
#define CRIAL_IS_BASIC_uint32_t  CRIAL_BASIC
#define CRIAL_IS_BASIC_uint64_t  CRIAL_BASIC

/* 1 if expression x has a signed integer type, 0 if unsigned, -1 if it is not
 * an integer. x is not evaluated. */
#define CRIAL_INT_SIGNEDNESS(x) _Generic((x),                               \
    char: (CHAR_MIN < 0), signed char: 1, short: 1, int: 1, long: 1,        \
    long long: 1, _Bool: 0, unsigned char: 0, unsigned short: 0,            \
    unsigned int: 0, unsigned long: 0, unsigned long long: 0,               \
    default: -1)


/* ---------------------------------------------------------------------- */
/* Field metadata                                                          */
/* ---------------------------------------------------------------------- */

/* Each CRIAL_DEFINE builds an array of crial_field_meta_t, one per member,
 * that the generic functions further below walk at runtime. */

#ifndef CRIAL_MAX_DEPTH
#define CRIAL_MAX_DEPTH 200
#endif

/* depth: how many nested structs deep the walk currently is */
typedef struct { const unsigned char *p, *end; unsigned depth; } crial_reader_t;  /* input bytes */
typedef struct { FILE *f; unsigned char *p, *end; unsigned depth; } crial_writer_t; /* f, or [p, end) */
typedef struct { unsigned char *p, *end; } crial_bump_t;  /* free space in dst */

/* Per-struct functions generated by CRIAL_DEFINE, called through these
 * pointers when that struct is nested in another one. */
typedef size_t (*crial_nested_size_fn_t)(const void *obj, unsigned depth);
typedef int    (*crial_nested_write_fn_t)(const void *obj, crial_writer_t *w);
typedef int    (*crial_nested_read_size_fn_t)(crial_reader_t *r, size_t *extra);
typedef int    (*crial_nested_read_into_fn_t)(void *dst, crial_reader_t *r,
                                               crial_bump_t *b);

/* CRIAL_VALUE and CRIAL_FIXED_ARRAY are both INLINE: inline_count elements
 * stored inside the struct itself (1 for a CRIAL_VALUE). */
typedef enum {
    CRIAL_FIELD_INLINE,
    CRIAL_FIELD_PTR_ARRAY,
    CRIAL_FIELD_PTR
} crial_field_kind_t;

typedef struct {
    crial_field_kind_t           kind;
    size_t                       offset;
    size_t                       elem_size;
    size_t                       elem_align;
    size_t                       inline_count;   /* INLINE only */
    size_t                       count_offset;   /* PTR_ARRAY only */
    size_t                       count_size;     /* PTR_ARRAY only */
    int                          count_signed;   /* PTR_ARRAY only */
    /* NULL for basic elements, set for elements that are registered structs */
    crial_nested_size_fn_t       nested_size_fn;
    crial_nested_write_fn_t      nested_write_fn;
    crial_nested_read_size_fn_t  nested_read_size_fn;
    crial_nested_read_into_fn_t  nested_read_into_fn;
} crial_field_meta_t;


/* ---------------------------------------------------------------------- */
/* Per-entry generators                                                    */
/* ---------------------------------------------------------------------- */

/* Each entry kind K (CRIAL_VALUE, CRIAL_FIXED_ARRAY, CRIAL_PTR_ARRAY,
 * CRIAL_PTR) has three generators, selected by pasting a suffix onto K:
 *   K_META   its crial_field_meta_t row
 *   K_INIT   its initializer in the missing-member check (see further below)
 *   K_CHECK  its compile-time checks
 * The kind names are not macros themselves, so they reach the paste
 * unexpanded. */
#define CRIAL_DISPATCH(T, suffix, entry) \
    CRIAL_DISPATCH_(T, suffix, CRIAL_APPLY(CRIAL_FIRST, entry), CRIAL_APPLY(CRIAL_REST, entry))
#define CRIAL_DISPATCH_(T, suffix, kind, ...) CRIAL_CAT_(kind, suffix)(T, __VA_ARGS__)
#define CRIAL_DISPATCH_META(T, entry)  CRIAL_DISPATCH(T, _META, entry)
#define CRIAL_DISPATCH_INIT(T, entry)  CRIAL_DISPATCH(T, _INIT, entry)
#define CRIAL_DISPATCH_CHECK(T, entry) CRIAL_DISPATCH(T, _CHECK, entry)

#define CRIAL_FIELD_(T, field) (((T*)0)->field)

/* 1 if expr has type `type *` (or `const type *`). Applied to a member's
 * address, it matches the member's exact type: unlike sizeof, it tells int[2]
 * from long, and long from a same-sized int64_t. */
#define CRIAL_IS_TYPE_(expr, type) \
    _Generic((expr), type *: 1, const type *: 1, default: 0)

#define CRIAL_ROW_(T, type, field, k) \
    .kind = k, .offset = offsetof(T, field), \
    .elem_size = sizeof(type), .elem_align = _Alignof(type)

#define CRIAL_NESTED_FNS(type) CRIAL_CAT_(CRIAL_NESTED_FNS_, CRIAL_IS_BASIC(type))(type)
#define CRIAL_NESTED_FNS_1(type)
#define CRIAL_NESTED_FNS_0(type) \
    , .nested_size_fn      = crial_nested_size_##type, \
      .nested_write_fn     = crial_nested_write_##type, \
      .nested_read_size_fn = crial_nested_read_extra_##type, \
      .nested_read_into_fn = crial_nested_read_into_##type

/* The *_INIT initializers must each cover their member as a whole. A bare 0
 * for an aggregate would only fill its first element, and the following
 * initializers would shift onto the wrong members. CRIAL_VALUE uses (type){0}
 * rather than {0} because GCC always warns about braces around a scalar. */

#define CRIAL_VALUE_META(T, type, field) \
    { CRIAL_ROW_(T, type, field, CRIAL_FIELD_INLINE), .inline_count = 1 \
      CRIAL_NESTED_FNS(type) },
#define CRIAL_VALUE_INIT(T, type, field)  (type){0},
#define CRIAL_VALUE_CHECK(T, type, field) \
    _Static_assert(CRIAL_IS_TYPE_(&CRIAL_FIELD_(T, field), type), \
                   #T "." #field ": CRIAL_VALUE member must be of type " #type \
                   " (for an array member, use CRIAL_FIXED_ARRAY)");

/* N is clamped to >= 1 so that type[N] stays a valid type in the check, even
 * when the member is smaller than `type` (the check then fails). */
#define CRIAL_FIXED_N_(T, type, field) \
    (sizeof(CRIAL_FIELD_(T, field)) >= sizeof(type) \
     ? sizeof(CRIAL_FIELD_(T, field)) / sizeof(type) : 1)
#define CRIAL_FIXED_ARRAY_META(T, type, field) \
    { CRIAL_ROW_(T, type, field, CRIAL_FIELD_INLINE), \
      .inline_count = sizeof(CRIAL_FIELD_(T, field)) / sizeof(type) \
      CRIAL_NESTED_FNS(type) },
#define CRIAL_FIXED_ARRAY_INIT(T, type, field)  {0},
#define CRIAL_FIXED_ARRAY_CHECK(T, type, field) \
    _Static_assert(_Generic(&CRIAL_FIELD_(T, field), \
                            type (*)[CRIAL_FIXED_N_(T, type, field)]: 1, \
                            const type (*)[CRIAL_FIXED_N_(T, type, field)]: 1, \
                            default: 0), \
                   #T "." #field ": CRIAL_FIXED_ARRAY member must be an array of " #type);

/* The count must be its own CRIAL_VALUE entry, listed before the array:
 * reading only knows the count once that entry has been read. */
#define CRIAL_PTR_ARRAY_META(T, type, field, count) \
    { CRIAL_ROW_(T, type, field, CRIAL_FIELD_PTR_ARRAY), \
      .count_offset = offsetof(T, count), \
      .count_size   = sizeof(CRIAL_FIELD_(T, count)), \
      .count_signed = CRIAL_INT_SIGNEDNESS(CRIAL_FIELD_(T, count)) \
      CRIAL_NESTED_FNS(type) },
#define CRIAL_PTR_ARRAY_INIT(T, type, field, count)  0,
#define CRIAL_PTR_ARRAY_CHECK(T, type, field, count) \
    _Static_assert(offsetof(T, count) < offsetof(T, field), \
                   #T "." #field ": the count member must be declared and listed before the array"); \
    _Static_assert(CRIAL_INT_SIGNEDNESS(CRIAL_FIELD_(T, count)) >= 0, \
                   #T "." #count ": a CRIAL_PTR_ARRAY count must be an integer"); \
    _Static_assert(CRIAL_IS_TYPE_(CRIAL_FIELD_(T, field), type), \
                   #T "." #field ": CRIAL_PTR_ARRAY member must be a pointer to " #type);

#define CRIAL_PTR_META(T, type, field) \
    { CRIAL_ROW_(T, type, field, CRIAL_FIELD_PTR) CRIAL_NESTED_FNS(type) },
#define CRIAL_PTR_INIT(T, type, field)  0,
#define CRIAL_PTR_CHECK(T, type, field) \
    _Static_assert(CRIAL_IS_TYPE_(CRIAL_FIELD_(T, field), type), \
                   #T "." #field ": CRIAL_PTR member must be a pointer to " #type);


/* ---------------------------------------------------------------------- */
/* Whole-struct checks: no missing members, declaration order              */
/* ---------------------------------------------------------------------- */

/* Missing members: compiles (never calls) a function holding a positional
 * initializer of T with one *_INIT per entry. If a member was left out, the
 * initializer is incomplete, and -Wmissing-field-initializers -- made an
 * error between push and pop only -- stops the build. -Wmissing-braces is
 * silenced there: it only objects to the style of {0} for an array of
 * structs. */
#define CRIAL_COVERAGE_CHECK(T, ...)                                    \
    _Pragma("GCC diagnostic push")                                      \
    _Pragma("GCC diagnostic error \"-Wmissing-field-initializers\"")    \
    _Pragma("GCC diagnostic ignored \"-Wmissing-braces\"")              \
    static inline __attribute__((unused)) void crial_coverage_check_##T(void) { \
        (void)sizeof((T){ __VA_ARGS__ });                               \
    }                                                                   \
    _Pragma("GCC diagnostic pop")

/* Order: each pair of consecutive entries must have increasing offsets. */
#define CRIAL_ASSERT_PAIR(T, x, y) \
    _Static_assert(offsetof(T, CRIAL_NAME_OF(x)) < offsetof(T, CRIAL_NAME_OF(y)), \
                   #T ": CRIAL_DEFINE field order does not match struct declaration order");

/* A single entry has no pair to compare. GCC also skips the missing-member
 * warning for an initializer that is just {0} or 0 (the "zero everything"
 * idiom), so check directly that T has no other member. */
#define CRIAL_ORDER_1(T, x) \
    _Static_assert(sizeof(T) == sizeof(CRIAL_FIELD_(T, CRIAL_NAME_OF(x))), \
                   #T ": CRIAL_DEFINE lists only one field, but the struct has more members");
#define CRIAL_ORDER_2(T, x, y)              CRIAL_ASSERT_PAIR(T, x, y)
#define CRIAL_ORDER_3(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_2(T, y, __VA_ARGS__))
#define CRIAL_ORDER_4(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_3(T, y, __VA_ARGS__))
#define CRIAL_ORDER_5(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_4(T, y, __VA_ARGS__))
#define CRIAL_ORDER_6(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_5(T, y, __VA_ARGS__))
#define CRIAL_ORDER_7(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_6(T, y, __VA_ARGS__))
#define CRIAL_ORDER_8(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_7(T, y, __VA_ARGS__))
#define CRIAL_ORDER_9(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_8(T, y, __VA_ARGS__))
#define CRIAL_ORDER_10(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_9(T, y, __VA_ARGS__))
#define CRIAL_ORDER_11(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_10(T, y, __VA_ARGS__))
#define CRIAL_ORDER_12(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_11(T, y, __VA_ARGS__))
#define CRIAL_ORDER_13(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_12(T, y, __VA_ARGS__))
#define CRIAL_ORDER_14(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_13(T, y, __VA_ARGS__))
#define CRIAL_ORDER_15(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_14(T, y, __VA_ARGS__))
#define CRIAL_ORDER_16(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_15(T, y, __VA_ARGS__))
#define CRIAL_ORDER_17(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_16(T, y, __VA_ARGS__))
#define CRIAL_ORDER_18(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_17(T, y, __VA_ARGS__))
#define CRIAL_ORDER_19(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_18(T, y, __VA_ARGS__))
#define CRIAL_ORDER_20(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_19(T, y, __VA_ARGS__))
#define CRIAL_ORDER_21(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_20(T, y, __VA_ARGS__))
#define CRIAL_ORDER_22(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_21(T, y, __VA_ARGS__))
#define CRIAL_ORDER_23(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_22(T, y, __VA_ARGS__))
#define CRIAL_ORDER_24(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_23(T, y, __VA_ARGS__))
#define CRIAL_ORDER_25(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_24(T, y, __VA_ARGS__))
#define CRIAL_ORDER_26(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_25(T, y, __VA_ARGS__))
#define CRIAL_ORDER_27(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_26(T, y, __VA_ARGS__))
#define CRIAL_ORDER_28(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_27(T, y, __VA_ARGS__))
#define CRIAL_ORDER_29(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_28(T, y, __VA_ARGS__))
#define CRIAL_ORDER_30(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_29(T, y, __VA_ARGS__))
#define CRIAL_ORDER_31(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_30(T, y, __VA_ARGS__))
#define CRIAL_ORDER_32(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_31(T, y, __VA_ARGS__))
#define CRIAL_ORDER_33(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_32(T, y, __VA_ARGS__))
#define CRIAL_ORDER_34(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_33(T, y, __VA_ARGS__))
#define CRIAL_ORDER_35(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_34(T, y, __VA_ARGS__))
#define CRIAL_ORDER_36(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_35(T, y, __VA_ARGS__))
#define CRIAL_ORDER_37(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_36(T, y, __VA_ARGS__))
#define CRIAL_ORDER_38(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_37(T, y, __VA_ARGS__))
#define CRIAL_ORDER_39(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_38(T, y, __VA_ARGS__))
#define CRIAL_ORDER_40(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_39(T, y, __VA_ARGS__))
#define CRIAL_ORDER_41(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_40(T, y, __VA_ARGS__))
#define CRIAL_ORDER_42(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_41(T, y, __VA_ARGS__))
#define CRIAL_ORDER_43(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_42(T, y, __VA_ARGS__))
#define CRIAL_ORDER_44(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_43(T, y, __VA_ARGS__))
#define CRIAL_ORDER_45(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_44(T, y, __VA_ARGS__))
#define CRIAL_ORDER_46(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_45(T, y, __VA_ARGS__))
#define CRIAL_ORDER_47(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_46(T, y, __VA_ARGS__))
#define CRIAL_ORDER_48(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_47(T, y, __VA_ARGS__))
#define CRIAL_ORDER_49(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_48(T, y, __VA_ARGS__))
#define CRIAL_ORDER_50(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_49(T, y, __VA_ARGS__))
#define CRIAL_ORDER_51(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_50(T, y, __VA_ARGS__))
#define CRIAL_ORDER_52(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_51(T, y, __VA_ARGS__))
#define CRIAL_ORDER_53(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_52(T, y, __VA_ARGS__))
#define CRIAL_ORDER_54(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_53(T, y, __VA_ARGS__))
#define CRIAL_ORDER_55(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_54(T, y, __VA_ARGS__))
#define CRIAL_ORDER_56(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_55(T, y, __VA_ARGS__))
#define CRIAL_ORDER_57(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_56(T, y, __VA_ARGS__))
#define CRIAL_ORDER_58(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_57(T, y, __VA_ARGS__))
#define CRIAL_ORDER_59(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_58(T, y, __VA_ARGS__))
#define CRIAL_ORDER_60(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_59(T, y, __VA_ARGS__))
#define CRIAL_ORDER_61(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_60(T, y, __VA_ARGS__))
#define CRIAL_ORDER_62(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_61(T, y, __VA_ARGS__))
#define CRIAL_ORDER_63(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_62(T, y, __VA_ARGS__))
#define CRIAL_ORDER_64(T, x, y, ...) CRIAL_ASSERT_PAIR(T, x, y) CRIAL_EXPAND(CRIAL_ORDER_63(T, y, __VA_ARGS__))

#define CRIAL_GET_ORDER( \
    _1,  _2,  _3,  _4,  _5,  _6,  _7,  _8,  _9,  _10, \
    _11, _12, _13, _14, _15, _16, _17, _18, _19, _20, \
    _21, _22, _23, _24, _25, _26, _27, _28, _29, _30, \
    _31, _32, _33, _34, _35, _36, _37, _38, _39, _40, \
    _41, _42, _43, _44, _45, _46, _47, _48, _49, _50, \
    _51, _52, _53, _54, _55, _56, _57, _58, _59, _60, \
    _61, _62, _63, _64, NAME, ...) NAME

#define CRIAL_CHECK_ORDER(T, ...) \
    CRIAL_EXPAND(CRIAL_GET_ORDER(__VA_ARGS__, \
        CRIAL_ORDER_64, CRIAL_ORDER_63, CRIAL_ORDER_62, CRIAL_ORDER_61, CRIAL_ORDER_60,\
        CRIAL_ORDER_59, CRIAL_ORDER_58, CRIAL_ORDER_57, CRIAL_ORDER_56, CRIAL_ORDER_55,\
        CRIAL_ORDER_54, CRIAL_ORDER_53, CRIAL_ORDER_52, CRIAL_ORDER_51, CRIAL_ORDER_50,\
        CRIAL_ORDER_49, CRIAL_ORDER_48, CRIAL_ORDER_47, CRIAL_ORDER_46, CRIAL_ORDER_45,\
        CRIAL_ORDER_44, CRIAL_ORDER_43, CRIAL_ORDER_42, CRIAL_ORDER_41, CRIAL_ORDER_40,\
        CRIAL_ORDER_39, CRIAL_ORDER_38, CRIAL_ORDER_37, CRIAL_ORDER_36, CRIAL_ORDER_35,\
        CRIAL_ORDER_34, CRIAL_ORDER_33, CRIAL_ORDER_32, CRIAL_ORDER_31, CRIAL_ORDER_30,\
        CRIAL_ORDER_29, CRIAL_ORDER_28, CRIAL_ORDER_27, CRIAL_ORDER_26, CRIAL_ORDER_25,\
        CRIAL_ORDER_24, CRIAL_ORDER_23, CRIAL_ORDER_22, CRIAL_ORDER_21, CRIAL_ORDER_20,\
        CRIAL_ORDER_19, CRIAL_ORDER_18, CRIAL_ORDER_17, CRIAL_ORDER_16, CRIAL_ORDER_15,\
        CRIAL_ORDER_14, CRIAL_ORDER_13, CRIAL_ORDER_12, CRIAL_ORDER_11, CRIAL_ORDER_10,\
        CRIAL_ORDER_9, CRIAL_ORDER_8, CRIAL_ORDER_7, CRIAL_ORDER_6, CRIAL_ORDER_5,\
        CRIAL_ORDER_4, CRIAL_ORDER_3, CRIAL_ORDER_2, CRIAL_ORDER_1, ~)(T, __VA_ARGS__))


/* ---------------------------------------------------------------------- */
/* Runtime                                                                 */
/* ---------------------------------------------------------------------- */

/* All functions below return 1 on success and 0 on failure, except the
 * size ones, which return 0 on failure (a real size is never 0). */

/* Consumes n input bytes, copying them to out unless it is NULL. */
static inline int crial_take(crial_reader_t *r, void *out, size_t n)
{
    if (n > (size_t)(r->end - r->p)) return 0;
    if (out != NULL && n > 0) memcpy(out, r->p, n);
    r->p += n;
    return 1;
}

static inline int crial_put(crial_writer_t *w, const void *src, size_t n)
{
    if (n == 0) return 1;
    if (w->f != NULL) return fwrite(src, 1, n, w->f) == n;
    if (n > (size_t)(w->end - w->p)) return 0;
    memcpy(w->p, src, n);
    w->p += n;
    return 1;
}

/* Returns an `align`-aligned region of n bytes from b, or NULL if it doesn't
 * fit. */
static inline unsigned char *crial_bump_alloc(crial_bump_t *b, size_t align, size_t n)
{
    size_t room = (size_t)(b->end - b->p);
    size_t pad  = (size_t)((align - (uintptr_t)b->p % align) % align);
    if (pad > room || n > room - pad) return NULL;
    unsigned char *out = b->p + pad;
    b->p = out + n;
    return out;
}

/* Decodes the count of PTR_ARRAY field fm from the bytes at p, using the
 * count member's own size and signedness. Fails if it is negative or doesn't
 * fit in a size_t. */
static inline int crial_decode_count(const crial_field_meta_t *fm,
                                     const unsigned char *p, size_t *out)
{
    long long          s = 0;
    unsigned long long u = 0;

    switch (fm->count_size) {
    case 1: if (fm->count_signed) { int8_t  t; memcpy(&t, p, 1); s = t; }
            else                  { uint8_t  t; memcpy(&t, p, 1); u = t; } break;
    case 2: if (fm->count_signed) { int16_t t; memcpy(&t, p, 2); s = t; }
            else                  { uint16_t t; memcpy(&t, p, 2); u = t; } break;
    case 4: if (fm->count_signed) { int32_t t; memcpy(&t, p, 4); s = t; }
            else                  { uint32_t t; memcpy(&t, p, 4); u = t; } break;
    case 8: if (fm->count_signed) { int64_t t; memcpy(&t, p, 8); s = t; }
            else                  { uint64_t t; memcpy(&t, p, 8); u = t; } break;
    default: return 0;
    }

    if (fm->count_signed) {
        if (s < 0) return 0;
        u = (unsigned long long)s;
    }
#if ULLONG_MAX > SIZE_MAX
    if (u > SIZE_MAX) return 0;
#endif
    *out = (size_t)u;
    return 1;
}

/* *acc += a * b, failing instead of overflowing. */
static inline int crial_add_mul(size_t *acc, size_t a, size_t b)
{
    if (b != 0 && a > SIZE_MAX / b) return 0;
    if (a * b > SIZE_MAX - *acc) return 0;
    *acc += a * b;
    return 1;
}

static inline const unsigned char *crial_get_ptr(const crial_field_meta_t *fm,
                                                 const unsigned char *base)
{
    const void *ptr = NULL;
    memcpy(&ptr, base + fm->offset, sizeof(ptr));
    return (const unsigned char *)ptr;
}

/* The *_elems helpers process `count` contiguous elements of field fm at p:
 * basic elements as one block of bytes, struct elements one by one through
 * fm's nested functions. These are the only places that step into a nested
 * struct, so they enforce CRIAL_MAX_DEPTH. On failure the depth is not
 * restored, as the whole call is abandoned anyway. */

static inline int crial_size_elems(const crial_field_meta_t *fm, const unsigned char *p,
                                   size_t count, size_t *total, unsigned depth)
{
    if (fm->nested_size_fn == NULL) {
        *total += fm->elem_size * count;
        return 1;
    }
    if (count > 0 && depth >= CRIAL_MAX_DEPTH) return 0;
    for (size_t j = 0; j < count; j++) {
        size_t s = fm->nested_size_fn(p + j * fm->elem_size, depth + 1);
        if (s == 0) return 0;
        *total += s;
    }
    return 1;
}

static inline int crial_write_elems(const crial_field_meta_t *fm, const unsigned char *p,
                                    size_t count, crial_writer_t *w)
{
    if (fm->nested_write_fn == NULL) return crial_put(w, p, fm->elem_size * count);
    if (count > 0 && w->depth >= CRIAL_MAX_DEPTH) return 0;
    w->depth++;
    for (size_t j = 0; j < count; j++) {
        if (!fm->nested_write_fn(p + j * fm->elem_size, w)) return 0;
    }
    w->depth--;
    return 1;
}

static inline int crial_read_size_elems(const crial_field_meta_t *fm, crial_reader_t *r,
                                        size_t count, size_t *extra)
{
    if (fm->nested_read_size_fn == NULL) return crial_take(r, NULL, fm->elem_size * count);
    if (count > 0 && r->depth >= CRIAL_MAX_DEPTH) return 0;
    r->depth++;
    for (size_t j = 0; j < count; j++) {
        if (!fm->nested_read_size_fn(r, extra)) return 0;
    }
    r->depth--;
    return 1;
}

static inline int crial_read_into_elems(const crial_field_meta_t *fm, crial_reader_t *r,
                                        unsigned char *dst, size_t count, crial_bump_t *b)
{
    if (fm->nested_read_into_fn == NULL) return crial_take(r, dst, fm->elem_size * count);
    if (count > 0 && r->depth >= CRIAL_MAX_DEPTH) return 0;
    r->depth++;
    for (size_t j = 0; j < count; j++) {
        if (!fm->nested_read_into_fn(dst + j * fm->elem_size, r, b)) return 0;
    }
    r->depth--;
    return 1;
}

/* Returns the index of the field holding PTR_ARRAY field i's count: the
 * earlier basic CRIAL_VALUE entry at count_offset. Returns i itself if there
 * is none (e.g. the count is a member of a nested struct), which makes every
 * function fail. */
static inline size_t crial_count_field(const crial_field_meta_t *fields, size_t i)
{
    for (size_t k = 0; k < i; k++) {
        const crial_field_meta_t *c = &fields[k];
        if (c->kind == CRIAL_FIELD_INLINE && c->nested_size_fn == NULL &&
            c->inline_count == 1 && c->offset == fields[i].count_offset) return k;
    }
    return i;
}

/* Reads PTR_ARRAY field i's count from the live object at base. */
static inline int crial_object_count(const crial_field_meta_t *fields, size_t i,
                                     const unsigned char *base, size_t *out)
{
    if (crial_count_field(fields, i) == i) return 0;
    return crial_decode_count(&fields[i], base + fields[i].count_offset, out);
}

static inline size_t crial_size_generic(const crial_field_meta_t *fields, size_t n,
                                        const void *obj, unsigned depth)
{
    const unsigned char *base = (const unsigned char *)obj;
    size_t total = 0;

    for (size_t i = 0; i < n; i++) {
        const crial_field_meta_t *fm = &fields[i];

        switch (fm->kind) {
        case CRIAL_FIELD_INLINE:
            if (!crial_size_elems(fm, base + fm->offset, fm->inline_count, &total, depth)) return 0;
            break;

        case CRIAL_FIELD_PTR_ARRAY: {
            size_t count = 0;
            if (!crial_object_count(fields, i, base, &count)) return 0;
            const unsigned char *arr = crial_get_ptr(fm, base);
            if (count > 0 && arr == NULL) return 0;
            if (!crial_size_elems(fm, arr, count, &total, depth)) return 0;
            break;
        }

        case CRIAL_FIELD_PTR: {
            const unsigned char *ptr = crial_get_ptr(fm, base);
            total += sizeof(uint8_t);
            if (ptr != NULL && !crial_size_elems(fm, ptr, 1, &total, depth)) return 0;
            break;
        }
        }
    }
    return total;
}

/* Writes the fields in order, without seeking, so pipes work too. A
 * PTR_ARRAY's count is not written again: it is its own CRIAL_VALUE entry,
 * written earlier. A PTR is written as a presence byte (0 or 1), followed by
 * the pointee if present. */
static inline int crial_write_generic(const crial_field_meta_t *fields, size_t n,
                                      const void *obj, crial_writer_t *w)
{
    const unsigned char *base = (const unsigned char *)obj;

    for (size_t i = 0; i < n; i++) {
        const crial_field_meta_t *fm = &fields[i];

        switch (fm->kind) {
        case CRIAL_FIELD_INLINE:
            if (!crial_write_elems(fm, base + fm->offset, fm->inline_count, w)) return 0;
            break;

        case CRIAL_FIELD_PTR_ARRAY: {
            size_t count = 0;
            if (!crial_object_count(fields, i, base, &count)) return 0;
            const unsigned char *arr = crial_get_ptr(fm, base);
            if (count > 0 && arr == NULL) return 0;
            if (!crial_write_elems(fm, arr, count, w)) return 0;
            break;
        }

        case CRIAL_FIELD_PTR: {
            const unsigned char *ptr = crial_get_ptr(fm, base);
            uint8_t present = (ptr != NULL) ? 1 : 0;
            if (!crial_put(w, &present, sizeof(present))) return 0;
            if (present && !crial_write_elems(fm, ptr, 1, w)) return 0;
            break;
        }
        }
    }
    return 1;
}

/* Walks one serialized object and adds to *extra the room its arrays and
 * pointees need beyond sizeof the struct, plus up to elem_align - 1 bytes of
 * alignment padding before each (the real padding depends on where dst ends
 * up). at[i] records where field i starts in the input, so that a PTR_ARRAY
 * can decode its count from there: there is no object to read it from yet. */
static inline int crial_read_size_generic(const crial_field_meta_t *fields, size_t n,
                                          const unsigned char **at, crial_reader_t *r,
                                          size_t *extra)
{
    for (size_t i = 0; i < n; i++) {
        const crial_field_meta_t *fm = &fields[i];
        at[i] = r->p;

        switch (fm->kind) {
        case CRIAL_FIELD_INLINE:
            if (!crial_read_size_elems(fm, r, fm->inline_count, extra)) return 0;
            break;

        case CRIAL_FIELD_PTR_ARRAY: {
            size_t k = crial_count_field(fields, i);
            size_t count = 0;
            if (k == i || !crial_decode_count(fm, at[k], &count)) return 0;
            if (count == 0) break;
            if (!crial_add_mul(extra, fm->elem_size, count)) return 0;
            if (!crial_add_mul(extra, fm->elem_align - 1, 1)) return 0;
            if (!crial_read_size_elems(fm, r, count, extra)) return 0;
            break;
        }

        case CRIAL_FIELD_PTR: {
            uint8_t present = 0;
            if (!crial_take(r, &present, sizeof(present))) return 0;
            if (present > 1) return 0;
            if (!present) break;
            if (!crial_add_mul(extra, fm->elem_size, 1)) return 0;
            if (!crial_add_mul(extra, fm->elem_align - 1, 1)) return 0;
            if (!crial_read_size_elems(fm, r, 1, extra)) return 0;
            break;
        }
        }
    }
    return 1;
}

/* Fills dst from r, placing arrays and pointees in the rest of the same
 * block through b (never calls malloc). */
static inline int crial_read_into_generic(const crial_field_meta_t *fields, size_t n,
                                          void *dst, crial_reader_t *r, crial_bump_t *b)
{
    unsigned char *base = (unsigned char *)dst;

    for (size_t i = 0; i < n; i++) {
        const crial_field_meta_t *fm = &fields[i];

        switch (fm->kind) {
        case CRIAL_FIELD_INLINE:
            if (!crial_read_into_elems(fm, r, base + fm->offset, fm->inline_count, b)) return 0;
            break;

        case CRIAL_FIELD_PTR_ARRAY: {
            size_t count = 0;
            if (!crial_object_count(fields, i, base, &count)) return 0;
            unsigned char *arr = NULL;
            if (count > 0) {
                if (count > SIZE_MAX / fm->elem_size) return 0;
                arr = crial_bump_alloc(b, fm->elem_align, fm->elem_size * count);
                if (arr == NULL) return 0;
                if (!crial_read_into_elems(fm, r, arr, count, b)) return 0;
            }
            memcpy(base + fm->offset, &arr, sizeof(arr));
            break;
        }

        case CRIAL_FIELD_PTR: {
            uint8_t present = 0;
            if (!crial_take(r, &present, sizeof(present))) return 0;
            if (present > 1) return 0;
            unsigned char *target = NULL;
            if (present) {
                target = crial_bump_alloc(b, fm->elem_align, fm->elem_size);
                if (target == NULL) return 0;
                if (!crial_read_into_elems(fm, r, target, 1, b)) return 0;
            }
            memcpy(base + fm->offset, &target, sizeof(target));
            break;
        }
        }
    }
    return 1;
}


/* ---------------------------------------------------------------------- */
/* CRIAL_DEFINE and the public API                                         */
/* ---------------------------------------------------------------------- */

/* For each type T, CRIAL_DEFINE generates its field table, its compile-time
 * checks, untyped crial_nested_*_T functions (used when T is nested in
 * another struct), and typed functions behind the public macros. The nested
 * functions are declared first, so that the field table of a struct pointing
 * to its own type can refer to them. */
#define CRIAL_DEFINE(T, ...)                                                   \
    static inline size_t crial_nested_size_##T(const void *obj, unsigned depth); \
    static inline int crial_nested_write_##T(const void *obj, crial_writer_t *w); \
    static inline int crial_nested_read_extra_##T(crial_reader_t *r, size_t *extra); \
    static inline int crial_nested_read_into_##T(void *dst, crial_reader_t *r, \
                                                 crial_bump_t *b);             \
                                                                               \
    static const crial_field_meta_t crial_fields_##T[] = {                     \
        CRIAL_FOR_EACH(CRIAL_DISPATCH_META, T, __VA_ARGS__)                    \
    };                                                                         \
    static const size_t crial_field_count_##T =                                \
        sizeof(crial_fields_##T) / sizeof(crial_fields_##T[0]);                \
    CRIAL_COVERAGE_CHECK(T, CRIAL_FOR_EACH(CRIAL_DISPATCH_INIT, T, __VA_ARGS__)) \
    CRIAL_CHECK_ORDER(T, __VA_ARGS__)                                          \
    CRIAL_FOR_EACH(CRIAL_DISPATCH_CHECK, T, __VA_ARGS__)                       \
                                                                               \
    static inline __attribute__((unused)) size_t crial_nested_size_##T(const void *obj, \
                                                                       unsigned depth) { \
        return crial_size_generic(crial_fields_##T, crial_field_count_##T, obj, depth); \
    }                                                                          \
    static inline __attribute__((unused)) int crial_nested_write_##T(const void *obj, \
                                                                     crial_writer_t *w) { \
        return crial_write_generic(crial_fields_##T, crial_field_count_##T, obj, w); \
    }                                                                          \
    static inline __attribute__((unused)) int crial_nested_read_extra_##T(crial_reader_t *r, \
                                                                          size_t *extra) { \
        const unsigned char *crial_at_[sizeof(crial_fields_##T) / sizeof(crial_fields_##T[0])]; \
        return crial_read_size_generic(crial_fields_##T, crial_field_count_##T, \
                                       crial_at_, r, extra);                   \
    }                                                                          \
    static inline __attribute__((unused)) int crial_nested_read_into_##T(void *dst, \
                                                                         crial_reader_t *r, \
                                                                         crial_bump_t *b) { \
        return crial_read_into_generic(crial_fields_##T, crial_field_count_##T, \
                                       dst, r, b);                             \
    }                                                                          \
                                                                               \
    static inline __attribute__((unused)) size_t crial_write_size_##T(const T *obj) { \
        return crial_nested_size_##T(obj, 0);                                  \
    }                                                                          \
    static inline __attribute__((unused)) int crial_write_file_##T(const T *obj, FILE *f) { \
        if (f == NULL) return 0;                                               \
        crial_writer_t crial_w_ = { f, NULL, NULL, 0 };                        \
        return crial_nested_write_##T(obj, &crial_w_);                         \
    }                                                                          \
    static inline __attribute__((unused)) int crial_write_buf_##T(const T *obj, void *buf, \
                                                                  size_t buf_len) { \
        if (buf == NULL) return 0;                                             \
        crial_writer_t crial_w_ = { NULL, (unsigned char *)buf,                \
                                    (unsigned char *)buf + buf_len, 0 };       \
        return crial_nested_write_##T(obj, &crial_w_);                         \
    }                                                                          \
    static inline __attribute__((unused)) size_t crial_read_size_##T(const void *raw, \
                                                                     size_t raw_len) { \
        if (raw == NULL) return 0;                                             \
        crial_reader_t crial_r_ = { (const unsigned char *)raw,                \
                                    (const unsigned char *)raw + raw_len, 0 }; \
        size_t crial_total_ = sizeof(T);                                       \
        if (!crial_nested_read_extra_##T(&crial_r_, &crial_total_)) return 0;  \
        if (crial_r_.p != crial_r_.end) return 0;   /* trailing bytes */       \
        return crial_total_;                                                   \
    }                                                                          \
    static inline __attribute__((unused)) int crial_read_into_##T(const void *raw, size_t raw_len, \
                                                                  void *dst, size_t dst_len) { \
        if (raw == NULL || dst == NULL || dst_len < sizeof(T)) return 0;       \
        if ((uintptr_t)dst % _Alignof(T) != 0) return 0;                       \
        crial_reader_t crial_r_ = { (const unsigned char *)raw,                \
                                    (const unsigned char *)raw + raw_len, 0 }; \
        crial_bump_t crial_b_ = { (unsigned char *)dst + sizeof(T),            \
                                  (unsigned char *)dst + dst_len };            \
        if (!crial_nested_read_into_##T(dst, &crial_r_, &crial_b_)) return 0;  \
        return crial_r_.p == crial_r_.end;          /* trailing bytes */       \
    }                                                                          \
    static inline __attribute__((unused)) T *crial_read_malloc_##T(const void *raw, \
                                                                   size_t raw_len) { \
        size_t crial_need_ = crial_read_size_##T(raw, raw_len);                \
        if (crial_need_ == 0) return NULL;                                     \
        void *crial_dst_ = malloc(crial_need_);                                \
        if (crial_dst_ == NULL) return NULL;                                   \
        if (!crial_read_into_##T(raw, raw_len, crial_dst_, crial_need_)) {     \
            free(crial_dst_);                                                  \
            return NULL;                                                       \
        }                                                                      \
        return (T *)crial_dst_;                                                \
    }

#define CRIAL_WRITE_SIZE(T, x)                         crial_write_size_##T(&(x))
#define CRIAL_WRITE_FILE(T, x, f)                      crial_write_file_##T(&(x), (f))
#define CRIAL_WRITE_BUF(T, x, buf, buf_len)            crial_write_buf_##T(&(x), (buf), (buf_len))
#define CRIAL_READ_SIZE(T, raw, raw_len)               crial_read_size_##T((raw), (raw_len))
#define CRIAL_READ_INTO(T, raw, raw_len, dst, dst_len) crial_read_into_##T((raw), (raw_len), (dst), (dst_len))
#define CRIAL_READ_MALLOC(T, raw, raw_len)             crial_read_malloc_##T((raw), (raw_len))

#endif /* HLIBS_CRIAL_H */


/* MIT License.
 *
 * Copyright (c) 2026 Fernando Muñoz.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

