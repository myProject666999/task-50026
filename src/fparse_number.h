// Correctly rounded decimal-to-binary conversion.
// Fast path: a conservative Eisel-Lemire style 128-bit multiplication against
// a precomputed table of powers of five. Everything even slightly ambiguous
// falls through to an exact big-number comparison against binary midpoints,
// which always yields the IEEE-754 nearest value with ties-to-even.
#ifndef FPARSE_NUMBER_H
#define FPARSE_NUMBER_H

#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "fparse_bignum.h"
#include "fparse_powers.h"

namespace fparse {

struct ParsedNumber {
    uint64_t mantissa = 0;      // up to 19 kept significant digits
    int      exponent = 0;      // mantissa * 10^exponent
    bool     truncated = false; // further significant digits were dropped
    bool     negative = false;
    uint8_t  special = 0;       // 0=number, 1=inf/infinity, 2=nan
    bool     negative_zero = false;
    const char *digits = nullptr; // significant digits (no dot/leading zero)
    int      digits_len = 0;
    int      decimal_exp = 0;   // value = digits_int * 10^decimal_exp
};

struct U128 { uint64_t lo, hi; };

static inline U128 mul128(uint64_t a, uint64_t b) {
    __uint128_t r = __uint128_t(a) * b;
    return {uint64_t(r), uint64_t(r >> 64)};
}
struct U192 { uint64_t l0, l1, l2; };
static inline U192 mul192(uint64_t a, uint64_t blo, uint64_t bhi) {
    U128 p0 = mul128(a, blo);
    U128 p1 = mul128(a, bhi);
    __uint128_t sum = __uint128_t(p1.lo) + p0.hi;
    return {p0.lo, uint64_t(sum), p1.hi + uint64_t(sum >> 64)};
}

template <int BITS> struct BinaryFormat;

template <>
struct BinaryFormat<64> {
    static constexpr int mantissa_bits = 52;
    static constexpr int min_subnormal_exp = -1074;
    static constexpr int max_regular_exp = 1023;
    static constexpr uint64_t exponent_bias = 1023;
    static constexpr uint64_t inf_bits = 0x7ff0000000000000ull;
    static constexpr uint64_t sign_mask = 0x8000000000000000ull;
    static constexpr uint64_t mantissa_mask = (1ull << 52) - 1;
    static constexpr int min_table_exp = -348;
    static constexpr int max_table_exp = 340;
    static const power_of_five *table() { return fp_powers_double; }
    static constexpr int table_offset = -348;
    using bits_type = uint64_t;
};

template <>
struct BinaryFormat<32> {
    static constexpr int mantissa_bits = 23;
    static constexpr int min_subnormal_exp = -149;
    static constexpr int max_regular_exp = 127;
    static constexpr uint64_t exponent_bias = 127;
    static constexpr uint32_t inf_bits = 0x7f800000u;
    static constexpr uint32_t sign_mask = 0x80000000u;
    static constexpr uint32_t mantissa_mask = (1u << 23) - 1;
    static constexpr int min_table_exp = -63;
    static constexpr int max_table_exp = 52;
    static const power_of_five *table() { return fp_powers_float; }
    static constexpr int table_offset = -63;
    using bits_type = uint32_t;
};

template <typename B>
static inline typename B::bits_type pack_bits(uint64_t fraction, int integer_exp,
                                              bool negative) {
    using U = typename B::bits_type;
    // integer_exp is the exponent of the full integer significand (implicit bit
    // 2^mbits). The IEEE exponent field stores binade = integer_exp + mbits,
    // then the standard bias is added.
    U r = U(fraction) |
          (U(uint64_t(integer_exp) + B::mantissa_bits + B::exponent_bias)
           << B::mantissa_bits);
    return negative ? (r | B::sign_mask) : r;
}
template <typename B>
static inline typename B::bits_type pack_inf(bool negative) {
    return negative ? (B::inf_bits | B::sign_mask) : B::inf_bits;
}
template <typename B>
static inline typename B::bits_type pack_zero(bool negative) {
    using U = typename B::bits_type;
    return negative ? B::sign_mask : U(0);
}

// ---------------------------------------------------------------------------
// Exact fallback.
// X = digits_int * 10^de (digits_int > 0). Candidate binary value c = m*2^e
// where m carries the implicit 1 for normals and the scaled integer for
// subnormals. Midpoints are (2m +/- 1) * 2^(e-1); every comparison is done
// with exact integer arithmetic after moving powers of 2 and 5 around.
// ---------------------------------------------------------------------------
struct Candidate { uint64_t m; int e; };

template <typename B>
static typename B::bits_type encode_result(uint64_t m, int e, int mbits,
                                            uint64_t frac_mask, bool negative);

// Thread-local, lazily populated cache of 5^k. Decimal exponents reach at most
// ~810 in magnitude, but typical inputs touch only a handful of distinct k. The
// cache is a small open-addressed table of heap-held bignums so a thread's
// scratch stays well under the 4 MB budget and is fully reclaimed on exit.
struct Pow5Cache {
    static constexpr int CAP = 128;
    int keys[CAP];
    Bignum *vals[CAP];
    int used;
    Pow5Cache() : used(0) {
        for (int i = 0; i < CAP; ++i) { keys[i] = -1; vals[i] = nullptr; }
    }
    ~Pow5Cache() {
        for (int i = 0; i < used; ++i) delete vals[i];
    }
    Pow5Cache(const Pow5Cache &) = delete;
    Pow5Cache &operator=(const Pow5Cache &) = delete;
    const Bignum &get(int k) {
        for (int i = 0; i < used; ++i)
            if (keys[i] == k) return *vals[i];
        if (used < CAP) {
            keys[used] = k;
            vals[used] = new Bignum();
            bn_pow5(*vals[used], k);
            return *vals[used++];
        }
        static thread_local Bignum fallback;
        bn_pow5(fallback, k);
        return fallback;
    }
};
static inline Pow5Cache &pow5_cache() {
    static thread_local Pow5Cache c;
    return c;
}

// Compare digits * 10^de against num_m * 2^two_exp exactly.
//
//   de >= 0:  L = digits * 5^de * 2^de
//   de <  0:  L = digits / (5^k * 2^k), k = -de
//   t >= 0:   R = num_m * 2^t
//   t <  0:   R = num_m / 2^-t
//
// Everything is cross-multiplied into two non-negative integers.
static int exact_compare(const Bignum &digits_in, int de,
                         uint64_t num_m, int two_exp) {
    const int t = two_exp;
    BnTmp tL, tR, tRp;
    Bignum &L = *tL;
    Bignum &R = *tR;
    R.set_u64(num_m);

    if (de >= 0) {
        const Bignum &p5 = pow5_cache().get(de);
        bn_mul(L, digits_in, p5);  // digits * 5^de
        L.shl(de);                 // * 2^de
    } else {
        L = digits_in;
    }
    if (t >= 0) R.shl(t);

    if (de >= 0 && t >= 0) return Bignum::cmp(L, R);
    if (de >= 0 && t < 0) {
        L.shl(-t);
        return Bignum::cmp(L, R);
    }
    int k = -de;
    const Bignum &p5 = pow5_cache().get(k);
    if (t >= 0) {
        bn_mul(*tRp, R, p5);
        tRp->shl(k);
        return Bignum::cmp(L, *tRp);
    }
    L.shl(-t);
    bn_mul(*tRp, R, p5);
    tRp->shl(k);
    return Bignum::cmp(L, *tRp);
}

template <typename B>
static typename B::bits_type exact_fallback(const ParsedNumber &pn) {
    const int mbits = B::mantissa_bits;
    const uint64_t frac_mask = B::mantissa_mask;

    // Reuse the thread-local scratch pool for this number's whole conversion.
    bn_scratch().reset();
    BnTmp tdig;
    Bignum &digits = *tdig;
    bn_parse_decimal(digits, pn.digits, pn.digits_len);
    if (digits.is_zero()) return pack_zero<B>(pn.negative);
    int de = pn.decimal_exp;

    // Pure-integer magnitude guards. The value is digits * 10^de with
    // 10^(L-1) <= digits < 10^L where L = digits_len. Its decimal order of
    // magnitude spans [de+L-1, de+L], which is enough to decide clear
    // overflow/underflow without ever evaluating a huge/ting long double.
    const int L = pn.digits_len;
    const int mag_lo = de + L - 1;
    const int mag_hi = de + L;
    // log10 of the overflow/underflow thresholds (with safe margins):
    //  |x| >= 10^(emax+1) certainly overflows; |x| < 10^(emin-1) underflows.
    const int dec_overflow = B::max_regular_exp + 1;      // ~309 / ~39
    const int dec_underflow = B::min_subnormal_exp - 1;   // ~-1075 / -150
    if (mag_lo >= dec_overflow) return pack_inf<B>(pn.negative);
    if (mag_hi <= dec_underflow) return pack_zero<B>(pn.negative);

    // Estimate the binade with long double; exact math corrects any error.
    int binade;
    {
        long double ld;
        long double acc = 0;
        for (int i = 0; i < pn.digits_len; ++i)
            acc = acc * 10.0L + (pn.digits[i] - '0');
        // Clamp the power handed to powl to its representable range; the guards
        // above already handled values that are unambiguously out of range.
        int pe = de < 0 ? -de : de;
        if (pe > 4900) pe = 4900;
        long double p10 = powl(10.0L, pe);
        ld = de >= 0 ? acc * p10 : acc / p10;
        if (ld == 0.0L) binade = B::min_subnormal_exp - 1;
        else if (isinf(ld)) binade = B::max_regular_exp + 2;
        else { int fexp; (void)frexpl(ld, &fexp); binade = fexp - 1; }
    }

    // Physical grid exponent e: ulp = 2^e. m0 is the full integer
    // significand (implicit bit included), so a normal value satisfies
    // m0 * 2^e ~ x with 2^mbits <= m0 < 2^(mbits+1), hence e = binade -
    // mbits ONLY if m0 were normalized to [1,2); here m0 carries mbits+1
    // bits, so the grid exponent is binade - mbits and m0 = x/2^e is right.
    int e;
    if (binade < B::min_subnormal_exp + mbits) e = B::min_subnormal_exp;
    else e = binade - mbits;

    // Overflow: compare x with the upper midpoint of the largest finite value.
    uint64_t top_m = (uint64_t(1) << (mbits + 1)) - 1;
    if (exact_compare(digits, de, 2 * top_m + 1,
                      B::max_regular_exp - mbits - 1) >= 0)
        return pack_inf<B>(pn.negative);

    // m0 = floor(x / 2^e), the grid point at or below x. Seed with an accurate
    // m0 = floor(x / 2^e). Seed with a long-double estimate and correct it with
    // exact comparisons. The estimate is normally within a few ulps, so a short
    // bounded walk handles the common case; if the walk ever exceeds a safety
    // bound (a pathological estimate), fall back to an exact binary search that
    // is guaranteed O(mbits) comparisons and cannot run away.
    uint64_t m0;
    if (binade < B::min_subnormal_exp) {
        m0 = (exact_compare(digits, de, 1, B::min_subnormal_exp) >= 0) ? 1 : 0;
    } else {
        long double acc = 0;
        for (int i = 0; i < pn.digits_len; ++i)
            acc = acc * 10.0L + (pn.digits[i] - '0');
        long double p10 = powl(10.0L, de < 0 ? -de : de);
        long double xld = de >= 0 ? acc * p10 : acc / p10;
        long double est = xld / ldexpl(1.0L, e);
        if (!(est > 0)) est = 1.0L;
        uint64_t seed = (uint64_t)est;
        if (seed > top_m) seed = top_m;

        constexpr int WALK_BOUND = 8;
        uint64_t down = seed, up = seed;
        int steps = 0;
        bool bounded = true;
        while (down && exact_compare(digits, de, down, e) < 0) {
            --down;
            if (++steps > WALK_BOUND) { bounded = false; break; }
        }
        if (bounded) {
            steps = 0;
            while (up < top_m && exact_compare(digits, de, up + 1, e) >= 0) {
                ++up;
                if (++steps > WALK_BOUND) { bounded = false; break; }
            }
        }
        if (bounded) {
            m0 = (exact_compare(digits, de, up, e) >= 0) ? up : down;
        } else {
            // Exact binary search over the full grid range.
            uint64_t lo_m = 0, hi_m = top_m;
            while (lo_m < hi_m) {
                uint64_t mid_m = lo_m + (hi_m - lo_m + 1) / 2;
                if (exact_compare(digits, de, mid_m, e) >= 0) lo_m = mid_m;
                else hi_m = mid_m - 1;
            }
            m0 = lo_m;
        }
    }

    // Compare x with the midpoint (2*m0+1) * 2^(e-1).
    int cmp_mid;
    if (m0 == 0) cmp_mid = exact_compare(digits, de, 1, e - 1);
    else cmp_mid = exact_compare(digits, de, 2 * m0 + 1, e - 1);

    uint64_t m;
    if (cmp_mid > 0) m = m0 + 1;
    else if (cmp_mid == 0) m = (m0 & 1) ? m0 + 1 : m0; // ties to even
    else m = m0;
    return encode_result<B>(m, e, mbits, frac_mask, pn.negative);
}

template <typename B>
static typename B::bits_type encode_result(uint64_t m, int e, int mbits,
                                            uint64_t frac_mask, bool negative) {
    using U = typename B::bits_type;
    if (m == 0) return pack_zero<B>(negative);
    if (e == B::min_subnormal_exp && m < (uint64_t(1) << mbits)) {
        U r = U(m);
        return negative ? (r | B::sign_mask) : r;
    }
    return pack_bits<B>(m & frac_mask, e, negative);
}

// ---------------------------------------------------------------------------
// Conservative Eisel-Lemire fast path.
//
// Each table entry is a 128-bit value (5^q normalized into [2^127, 2^128))
// stored as floor and ceil. Multiplying by the <=19-digit mantissa yields a
// 192-bit product whose top 128 bits form the window (leading 1 at bit 127).
// The binary physical exponent of that leading bit is `power2`. When the floor
// and ceil windows disagree by more than one ulp, or the uncertainty overlaps a
// rounding boundary, we bail out to the exact big-number path.
// ---------------------------------------------------------------------------
// Round the top 128 bits of a 192-bit product into a target floating-point bit
// pattern, given the decimal exponent q and the table's binary power2. Returns
// false if the product cannot be handled on the fast path (subnormal region or
// overflow-to-infinity boundary); otherwise writes the bits to *out.
template <typename B>
static bool round_window(const U192 &p, int q, int power2, bool negative,
                         uint64_t *out) {
    if (p.l2 >> 63) return false; // needs a 193rd bit
    const int mbits = B::mantissa_bits;
    int h;
    if (p.l2 != 0) h = 128 + (63 - __builtin_clzll(p.l2));
    else           h = 64  + (63 - __builtin_clzll(p.l1));
    int physical_exp = h + q - power2 - mbits;
    if (physical_exp > B::max_regular_exp) return false; // let exact path decide inf
    if (physical_exp < B::min_subnormal_exp) return false;

    // Left-justify the full 192-bit product so its leading 1 is at bit 191.
    // We keep three 64-bit limbs (t2:t1:t0); the target fraction and rounding
    // bits are then read at fixed positions relative to bit 191.
    uint64_t t2, t1, t0;
    int lead192;
    if (p.l2 != 0) lead192 = 63 - __builtin_clzll(p.l2); // leading bit offset in l2
    else           lead192 = -1;
    int shift; // left shift needed to place leading 1 at bit 191
    if (p.l2 != 0) shift = 63 - lead192;
    else {
        int lead128 = 63 - __builtin_clzll(p.l1);
        shift = 127 - lead128; // bring bit (128+lead128) up to 191
    }
    if (shift == 0) {
        t2 = p.l2; t1 = p.l1; t0 = p.l0;
    } else if (shift < 64) {
        t2 = (p.l2 << shift) | (p.l1 >> (64 - shift));
        t1 = (p.l1 << shift) | (p.l0 >> (64 - shift));
        t0 = (p.l0 << shift);
    } else {
        int k = shift - 64;
        t2 = (p.l1 << k) | (k ? (p.l0 >> (64 - k)) : 0);
        t1 = (p.l0 << k);
        t0 = 0;
    }
    (void)lead192;

    // After justification the leading 1 is bit 191 (t2 bit63). The mbits
    // fraction bits are [190 .. 191-mbits]; the halfway bit is (190-mbits).
    const int half_pos = 190 - mbits; // index within the 192-bit value
    auto getbit = [&](int pos) -> bool {
        if (pos >= 128) return (t2 >> (pos - 128)) & 1u;
        if (pos >= 64)  return (t1 >> (pos - 64)) & 1u;
        return (t0 >> pos) & 1u;
    };
    // Fraction: bits [190 .. 191-mbits], all inside t2 for mbits<=52.
    int frac_top = 190 - 128;          // =62, position within t2 of top frac bit
    int frac_shift = frac_top - mbits + 1;
    uint64_t fraction = (t2 >> frac_shift) & ((uint64_t(1) << mbits) - 1);

    bool half_bit = getbit(half_pos);
    bool tail_bits = false;
    for (int pos = half_pos - 1; pos >= 0 && !tail_bits; --pos)
        tail_bits = getbit(pos);

    if (half_bit) {
        if (tail_bits || (fraction & 1u)) {
            ++fraction;
            if (fraction == (uint64_t(1) << mbits)) {
                fraction = 0;
                ++physical_exp;
                if (physical_exp > B::max_regular_exp) return false;
            }
        }
    } else if (tail_bits) {
        ++fraction;
        if (fraction == (uint64_t(1) << mbits)) {
            fraction = 0;
            ++physical_exp;
            if (physical_exp > B::max_regular_exp) return false;
        }
    }
    *out = pack_bits<B>(fraction, physical_exp, negative);
    return true;
}

template <typename B>
static bool eisel_lemire(const ParsedNumber &pn, uint64_t *out) {
    if (pn.mantissa == 0) { *out = pack_zero<B>(pn.negative); return true; }
    if (pn.truncated) return false; // >19 significant digits: exact path
    const int q = pn.exponent;
    if (q < B::min_table_exp || q > B::max_table_exp) return false;

    const power_of_five &pw = B::table()[q - B::table_offset];
    const uint64_t m = pn.mantissa;
    U192 lo = mul192(m, pw.floor_lo, pw.floor_hi);
    U192 hi = mul192(m, pw.ceil_lo, pw.ceil_hi);

    // The table entries are floor/ceil approximations of 5^q, so any bit below
    // the 128-bit window (l0) carries approximation error rather than exact
    // rounding information. Only products with a zero low limb are exact enough
    // for the dual-window consensus test; everything else uses exact integer
    // math. This keeps the fast path provably correct.
    if (lo.l0 != 0 || hi.l0 != 0) return false;

    // Accept only when the floor-bounded and ceil-bounded windows round to the
    // identical target value. The true value lies between them, so if both
    // bounds map to the same float that float is the uniquely correct answer.
    uint64_t a = 0, b = 0;
    if (!round_window<B>(lo, q, pw.power2, pn.negative, &a)) return false;
    if (!round_window<B>(hi, q, pw.power2, pn.negative, &b)) return false;
    if (a != b) return false;
    *out = a;
    return true;
}

template <typename B>
static typename B::bits_type convert_number(const ParsedNumber &pn) {
    using U = typename B::bits_type;
    if (pn.special == 1) return pack_inf<B>(pn.negative);
    if (pn.special == 2) {
        U nan = B::inf_bits | (U(1) << (B::mantissa_bits - 1));
        return pn.negative ? (nan | B::sign_mask) : nan;
    }
    if (pn.negative_zero || pn.mantissa == 0) return pack_zero<B>(pn.negative);
    uint64_t bits = 0;
    if (eisel_lemire<B>(pn, &bits)) return U(bits);
    return U(exact_fallback<B>(pn));
}

} // namespace fparse

#endif
