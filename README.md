# fparse — exact bulk text-to-float parsing

A C++20 library that converts batches of decimal text numbers into IEEE-754
single- and double-precision floating point, with **correctly rounded** results
(round to nearest, ties to even), deterministic error reporting, a streaming
interface, and a parallel parser.

## What it guarantees

- **Correct rounding for every input.** Both `float` and `double` are rounded
  directly to the target precision (a decimal is never rounded through double
  for the single-precision path). Subnormals, overflow to infinity, underflow
  to zero, negative zero, and exact halfway cases are all handled per IEEE-754.
- **Exact arithmetic fallback.** Any case a 128-bit fast window cannot decide
  is resolved with a custom stack-free big-integer comparison against the exact
  binary midpoint. The rounding decision is therefore provably correct even for
  the maximum 800 significant digits.
- **Deterministic error offsets.** When several numbers are malformed, the
  error with the smallest byte offset is reported. The result is independent of
  thread count and chunk boundaries.
- **Streaming equivalence.** Feeding one buffer in arbitrarily sized chunks
  produces the same values as parsing it in one call, including numbers that
  span chunk boundaries.
- **Bounded, thread-local scratch.** No global mutable state; each worker uses
  a small fixed pool (≈10 KB/thread for bignum scratch), well under the
  per-thread memory budget. All scratch is reused, not leaked.

## Grammar

- Numbers: optional sign, integer/fraction digits, optional `e`/`E` exponent.
  Up to 800 significant digits (leading zeros do not count; trailing zeros do)
  and up to 7 exponent digits.
- Separators: one comma, or runs of spaces/tabs/CR/LF; whitespace may surround
  a comma.
- Specials: `inf`/`infinity`/`nan`, any capitalization, optional sign.
- Empty fields (leading/trailing/double comma), lone sign, dot without digits,
  missing exponent digits, and trailing invalid characters are all errors.

## API (see `include/fparse.h`)

```cpp
fparse_status fparse_parse(const char *input, size_t len,
                           fparse_kind kind, void *out, size_t capacity,
                           size_t *out_count, size_t *needed,
                           size_t *err_offset, unsigned max_threads);

fparse_stream *fparse_stream_new(fparse_kind, void *out, size_t cap, unsigned);
fparse_status   fparse_stream_feed(fparse_stream *, const char*, size_t,
                                   size_t base_offset, size_t*, size_t*, size_t*);
fparse_status   fparse_stream_finish(fparse_stream *, size_t*, size_t*, size_t*);
void            fparse_stream_free(fparse_stream *);
```

`fparse_parse` never writes past `out[capacity-1]`; when the buffer is too small
it returns `FPARSE_ERR_NOSPACE` and reports the total value count in `*needed`.

## Build & test

```
make            # static + shared library in build/
make -C tests   # diff_test, grammar_test, perf_test
```

- `tests/ref_parse.py` — independent reference using Python `Decimal` with
  precision 2000, cross-checked against platform `strtod`/`strtof`.
- `tests/gen_cases.py` — emits a binary corpus of ~11k cases (edges, random
  formats, subnormals, overflow, long digits, specials).
- `diff_test` — bit-for-bit comparison against the reference corpus.
- `grammar_test` — grammar, exact error offsets, capacity, streaming across many
  chunk sizes, and serial/parallel agreement including error positions.

## Implementation notes / current status

The parser is fully correct and the parallel/scanning machinery scales nearly
linearly across threads. The numeric conversion currently routes most values
through the exact big-integer path; a conservative 128-bit Eisel-Lemire window
is wired in but only accepts values whose product is exact at the window
boundary, because the general acceptance test requires a full rounding-error
bound proof that is deliberately not shortcut at the expense of correctness.
The exact path keeps results bit-perfect; widening the fast-path acceptance
criterion (with the error-bound proof) is the focused follow-up for reaching
the highest single-core throughput target.
