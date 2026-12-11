// Lexical scanning: token boundaries, grammar validation and the parallel
// state machine. All error offsets are byte positions in the full input.
#ifndef FPARSE_SCAN_H
#define FPARSE_SCAN_H

#include <stdint.h>
#include <stddef.h>

#include "fparse_number.h"

namespace fparse {

inline constexpr int MAX_SIG_DIGITS = 800;
inline constexpr int MAX_EXP_DIGITS = 7;
inline constexpr int MAX_TOKEN_BYTES =
    MAX_SIG_DIGITS + MAX_EXP_DIGITS + 16;

static inline bool is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
static inline bool is_digit(char c) {
    return unsigned(c - '0') <= 9;
}
static inline bool ci_eq(char a, char b) {
    return (a | 0x20) == (b | 0x20);
}

// Structural FSM: tracks where we are between fields.
enum FsmState : uint8_t {
    ST_START = 0, // input start, or after whitespace that followed a comma
    ST_GAP   = 1, // whitespace after a completed number
    ST_COMMA = 2, // last structural char was a comma
    ST_TOKEN = 3, // inside a number token
};

enum CClass : uint8_t { C_WS = 0, C_COMMA = 1, C_OTHER = 2 };

static inline CClass cclass(char c) {
    if (is_ws(c)) return C_WS;
    if (c == ',') return C_COMMA;
    return C_OTHER;
}

// 0xFF marks an illegal transition (empty field).
static const uint8_t FSM_NEXT[4][3] = {
    /* START */ { ST_START, 0xFF,      ST_TOKEN },
    /* GAP   */ { ST_GAP,   ST_COMMA,  ST_TOKEN },
    /* COMMA */ { ST_COMMA, 0xFF,      ST_TOKEN },
    /* TOKEN */ { ST_GAP,   ST_COMMA,  ST_TOKEN },
};

struct SegmentScan {
    size_t count = 0;       // number of OTHER-runs (candidate tokens)
    size_t first_error = size_t(-1); // smallest offset, relative to segment
    FsmState end_state = ST_START;
};

// Lightweight structural scan of one segment, for every possible incoming
// state. Token-internal grammar is NOT checked here; only empty-field errors
// (illegal comma placement) are. The token grammar pass runs separately over
// exactly the same byte spans, so error ordering stays deterministic.
static inline SegmentScan scan_segment(const char *base, size_t len,
                                       FsmState start) {
    SegmentScan r;
    FsmState st = start;
    const char *p = base;
    const char *end = base + len;
    while (p < end) {
        CClass cc = cclass(*p);
        if (cc == C_OTHER) {
            if (st != ST_TOKEN) {
                st = ST_TOKEN;
                ++r.count;
            }
            ++p;
            continue;
        }
        uint8_t ns = FSM_NEXT[st][cc];
        if (ns == 0xFF) {
            size_t off = size_t(p - base);
            if (off < r.first_error) r.first_error = off;
            // Recovery: behave as if a number field just ended before the
            // comma, i.e. move to COMMA so subsequent fields stay aligned.
            st = ST_COMMA;
        } else {
            st = FsmState(ns);
        }
        ++p;
    }
    r.end_state = st;
    return r;
}

struct TokenInfo {
    ParsedNumber pn;
    char digit_buf[MAX_SIG_DIGITS + 1]; // contiguous significant digits
    int total_digits;
};

// Validate and decode one complete token [p, end).
// On failure *err_rel is the offset (relative to p) of the offending byte.
static inline bool parse_token(const char *p, const char *end,
                               TokenInfo *ti, size_t *err_rel) {
    const char *s = p;
    ti->pn = ParsedNumber{};
    ti->total_digits = 0;

    if (s == end) { *err_rel = 0; return false; }

    if (*s == '+' || *s == '-') {
        ti->pn.negative = (*s == '-');
        ++s;
        if (s == end) { *err_rel = 0; return false; } // lone sign -> token start
    }

    if (ci_eq(*s, 'i')) {
        if (end - s >= 3 && ci_eq(s[1], 'n') && ci_eq(s[2], 'f')) {
            s += 3;
            if (end - s >= 5 && ci_eq(s[0], 'i') && ci_eq(s[1], 'n') &&
                ci_eq(s[2], 'i') && ci_eq(s[3], 't') && ci_eq(s[4], 'y'))
                s += 5;
            if (s != end) { *err_rel = size_t(s - p); return false; }
            ti->pn.special = 1;
            return true;
        }
        *err_rel = size_t(s - p); return false;
    }
    if (ci_eq(*s, 'n')) {
        if (end - s >= 3 && ci_eq(s[1], 'a') && ci_eq(s[2], 'n')) {
            s += 3;
            if (s != end) { *err_rel = size_t(s - p); return false; }
            ti->pn.special = 2;
            return true;
        }
        *err_rel = size_t(s - p); return false;
    }

    const char *mant_start = s;
    int leading_zeros = 0;
    int sig_digits = 0;
    int frac_digits = 0;
    bool dot_seen = false;
    bool has_any_digit = false;
    bool saw_nonzero = false;
    const char *first_nonzero = nullptr;
    const char *last_digit = nullptr;
    const char *dot_pos = nullptr;

    while (s < end) {
        char c = *s;
        if (is_digit(c)) {
            has_any_digit = true;
            last_digit = s + 1;
            if (c != '0') {
                if (!saw_nonzero) { saw_nonzero = true; first_nonzero = s; }
            }
            if (saw_nonzero) {
                ++sig_digits;
                if (sig_digits > MAX_SIG_DIGITS) {
                    *err_rel = size_t(s - p); return false;
                }
            } else {
                ++leading_zeros;
            }
            if (dot_seen) ++frac_digits;
            ++s;
        } else if (c == '.' && !dot_seen) {
            dot_seen = true;
            dot_pos = s;
            ++s;
        } else {
            break;
        }
    }

    if (!has_any_digit) {
        // "." or sign+"." with no digits
        *err_rel = size_t(dot_pos ? dot_pos : p) - size_t(p);
        return false;
    }

    int explicit_exp = 0;
    if (s < end && (*s == 'e' || *s == 'E')) {
        const char *e_pos = s;
        ++s;
        bool exp_neg = false;
        if (s < end && (*s == '+' || *s == '-')) {
            exp_neg = (*s == '-');
            ++s;
        }
        const char *exp_start = s;
        int exp_digits = 0;
        long exp_val = 0;
        while (s < end && is_digit(*s)) {
            ++exp_digits;
            if (exp_digits > MAX_EXP_DIGITS) {
                *err_rel = size_t(s - p); return false;
            }
            exp_val = exp_val * 10 + (*s - '0');
            ++s;
        }
        if (s == exp_start) {
            // No exponent digits: point at the 'e' that opened the exponent.
            *err_rel = size_t(e_pos - p); return false;
        }
        explicit_exp = int(exp_neg ? -exp_val : exp_val);
    }

    if (s != end) {
        *err_rel = size_t(s - p); return false;
    }

    ti->total_digits = sig_digits;

    if (!saw_nonzero) {
        ti->pn.negative_zero = ti->pn.negative;
        ti->pn.mantissa = 0;
        ti->pn.decimal_exp = explicit_exp - frac_digits;
        ti->pn.digits = nullptr;
        ti->pn.digits_len = 0;
        return true;
    }

    const char *ds = first_nonzero;
    const char *de = last_digit;
    // Copy the significant digits contiguously (the source span may contain a
    // decimal point).
    int dc = 0;
    for (const char *t = ds; t < de; ++t)
        if (is_digit(*t)) ti->digit_buf[dc++] = *t;
    ti->digit_buf[dc] = '\0';
    ti->pn.digits = ti->digit_buf;
    ti->pn.digits_len = sig_digits;

    uint64_t m = 0;
    int kept = 0;
    for (const char *t = ds; t < de && kept < 19; ++t) {
        if (is_digit(*t)) { m = m * 10 + (*t - '0'); ++kept; }
    }
    ti->pn.mantissa = m;
    ti->pn.truncated = sig_digits > kept;

    int digits_before_dot = dot_pos ? int(dot_pos - mant_start)
                                    : int(last_digit - mant_start);
    int int_sig = digits_before_dot - leading_zeros;
    if (int_sig < 0) int_sig = 0;
    // The value is sig_int * 10^decimal_exp. frac_positions is the number of
    // digit positions after the decimal point up to and including the last
    // significant digit (leading fractional zeros count as positions).
    int frac_positions = 0;
    if (dot_pos && last_digit > dot_pos) {
        frac_positions = int(last_digit - (dot_pos + 1));
    }
    // sig_int is the integer formed by the significant digits. For a value with
    // int_sig integer significant digits, its units place is int_sig positions
    // above the first significant digit, so: value = sig_int * 10^(exp - frac).
    ti->pn.decimal_exp = explicit_exp - frac_positions;
    ti->pn.exponent = ti->pn.decimal_exp + (sig_digits - kept);
    (void)int_sig;
    return true;
}

} // namespace fparse

#endif
