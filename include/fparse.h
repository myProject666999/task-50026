/*
 * fparse - exact, high-performance batch parsing of decimal text into IEEE-754
 * single/double precision floating point arrays.
 *
 * Guarantees:
 *   - Every produced value is the correctly rounded nearest float (round to
 *     nearest, ties to even, IEEE-754 default), for both float and double.
 *     Single precision is rounded directly from the decimal value; it is never
 *     produced by first rounding to double.
 *   - Deterministic error reporting: when several malformed numbers exist, the
 *     one with the smallest byte offset in the whole input is reported,
 *     independent of chunking and thread count.
 *   - Streaming: a number split across consecutive feed() calls produces
 *     results identical to feeding the whole input at once.
 *
 * Grammar (per number):
 *   sign? (digits '.' digits? | '.' digits | digits) ( [eE] sign? digits )?
 *   | sign? (inf | infinity | nan)
 * Separators: a comma (with optional surrounding whitespace) or a run of
 * whitespace; whitespace is space/tab/CR/LF. Leading/trailing whitespace is
 * allowed. A leading comma, trailing comma, or two consecutive commas denote
 * an empty field and are errors.
 *
 * Limits: at most 800 significant digits (leading zeros do not count, trailing
 * zeros do; more is an error), at most 7 exponent digits. Out-of-range values
 * become +/-infinity; values in the subnormal range are rounded per standard;
 * negative zero stays negative zero.
 *
 * Error offset convention:
 *   - malformed token: offset of the token's first byte (a lone sign, a
 *     decimal point with no digits on either side, a missing exponent number,
 *     or a character that cannot continue the token);
 *   - empty field (leading/trailing/double comma): offset of that comma;
 *   - limit violation (too many significant/exponent digits): offset of the
 *   offending digit.
 */
#ifndef FPARSE_FPARSE_H
#define FPARSE_FPARSE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The library builds with hidden default visibility; explicitly export the C ABI. */
#if defined(_WIN32)
#define FPARSE_API __declspec(dllexport)
#else
#define FPARSE_API __attribute__((visibility("default")))
#endif

typedef enum {
    FPARSE_OK = 0,            /* all numbers parsed (possibly zero of them)   */
    FPARSE_ERR_DATA = 1,      /* malformed input; *err_offset is the position */
    FPARSE_ERR_NOSPACE = 2    /* output array too small; *needed has capacity */
} fparse_status;

typedef enum {
    FPARSE_DOUBLE = 0,
    FPARSE_FLOAT  = 1
} fparse_kind;

/*
 * Parse one complete buffer.
 * On FPARSE_OK, *out_count is the number of values written.
 * On FPARSE_ERR_NOSPACE, *needed is the total number of values in the input
 * and nothing is written outside [out, out+capacity); nothing beyond
 * input[len-1] is ever read.
 * On FPARSE_ERR_DATA, *err_offset is the smallest error byte offset.
 * max_threads: 0 or 1 = serial; capped internally to a sane maximum.
 */
FPARSE_API fparse_status fparse_parse(const char *input, size_t len, fparse_kind kind,
                           void *out, size_t capacity, size_t *out_count,
                           size_t *needed, size_t *err_offset,
                           unsigned max_threads);

/* Streaming parser. A number may span consecutive feed() calls. */
typedef struct fparse_stream fparse_stream;

/* Creates a stream; returns NULL on allocation failure. */
FPARSE_API fparse_stream *fparse_stream_new(fparse_kind kind, void *out, size_t capacity,
                                 unsigned max_threads);

/*
 * Feeds the next chunk. base_offset is this chunk's byte offset in the whole
 * logical input (the first call must pass 0, subsequent calls pass the sum of
 * previous lengths). On error, *err_offset is relative to the whole input and
 * the stream must not be used further. NOSPACE reports *needed as the total
 * number of values the full input has (known only at finish, or earlier when
 * the capacity is exceeded during feeding).
 */
FPARSE_API fparse_status fparse_stream_feed(fparse_stream *st, const char *input,
                                 size_t len, size_t base_offset,
                                 size_t *out_count, size_t *needed,
                                 size_t *err_offset);

/*
 * Finishes the stream: validates that no partial token is dangling and reports
 * final counts. Frees all scratch memory regardless of outcome.
 */
FPARSE_API fparse_status fparse_stream_finish(fparse_stream *st, size_t *out_count,
                                   size_t *needed, size_t *err_offset);

FPARSE_API void fparse_stream_free(fparse_stream *st);

/* Library version string. */
FPARSE_API const char *fparse_version(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* FPARSE_FPARSE_H */
