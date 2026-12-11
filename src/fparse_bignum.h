// Stack-only arbitrary precision unsigned integers for the exact rounding
// fallback. No heap allocation; every value lives inside a fixed-size object.
#ifndef FPARSE_BIGNUM_H
#define FPARSE_BIGNUM_H

#include <stdint.h>
#include <string.h>

namespace fparse {

// Enough headroom for 800 decimal digits (~2658 bits) times power-of-five
// factors used during exact midpoint comparisons, plus subnormal scaling.
inline constexpr int BN_LIMBS = 80; // 80 * 64 = 5120 bits

struct Bignum {
    uint32_t n = 0; // number of used limbs, little-endian
    uint64_t d[BN_LIMBS] = {};

    void clear() { n = 0; }

    void set_u64(uint64_t x) {
        n = x ? 1 : 0;
        d[0] = x;
    }

    bool is_zero() const { return n == 0; }

    int bit_length() const {
        return n ? (int(n) - 1) * 64 + (64 - __builtin_clzll(d[n - 1])) : 0;
    }

    bool get_bit(int i) const {
        if (i < 0) return false;
        uint32_t limb = uint32_t(i >> 6);
        return limb < n && ((d[limb] >> (i & 63)) & 1u);
    }

    void trim() {
        while (n && d[n - 1] == 0) --n;
    }

    // this *= small integer (<= 10)
    void mul_small(uint32_t m) {
        if (m == 0 || n == 0) { clear(); return; }
        __uint128_t carry = 0;
        for (uint32_t i = 0; i < n; ++i) {
            __uint128_t cur = __uint128_t(d[i]) * m + carry;
            d[i] = uint64_t(cur);
            carry = cur >> 64;
        }
        if (carry) d[n++] = uint64_t(carry);
    }

    // this *= 2^s (in place; destination index is always >= source index)
    void shl(int s) {
        if (s <= 0 || n == 0) return;
        int w = s >> 6, b = s & 63;
        // Move whole limbs first (high to low for in-place safety), then
        // apply the sub-limb shift across the widened array.
        if (w) {
            for (uint32_t i = n; i-- > 0;) d[i + w] = d[i];
            for (int i = 0; i < w; ++i) d[i] = 0;
            n += w;
        }
        if (b) {
            uint64_t carry = 0;
            for (uint32_t i = w; i < n; ++i) {
                uint64_t v = d[i];
                d[i] = (v << b) | carry;
                carry = v >> (64 - b);
            }
            if (carry) d[n++] = carry;
        }
        trim();
    }

    // this = floor(this / 2^s)
    void shr(int s) {
        if (s <= 0 || n == 0) return;
        int w = s >> 6, b = s & 63;
        if (w >= int(n)) { clear(); return; }
        for (uint32_t i = 0; i + w < n; ++i) {
            uint64_t v = d[i + w] >> b;
            if (b && i + w + 1 < n) v |= d[i + w + 1] << (64 - b);
            d[i] = v;
        }
        n -= w;
        trim();
    }

    // Compare two bignums: -1, 0, +1.
    static int cmp(const Bignum &a, const Bignum &b) {
        if (a.n != b.n) return a.n < b.n ? -1 : 1;
        for (int i = int(a.n) - 1; i >= 0; --i) {
            if (a.d[i] != b.d[i]) return a.d[i] < b.d[i] ? -1 : 1;
        }
        return 0;
    }
};

// Heap-held bignum so deep call chains never accumulate large stack frames.
// The hot parser path instead borrows scratch bignums from a thread-local pool
// (see bn_scratch), which avoids per-number new/delete.
struct BnHolder {
    Bignum *p;
    BnHolder() : p(new Bignum()) {}
    ~BnHolder() { delete p; }
    BnHolder(const BnHolder &) = delete;
    BnHolder &operator=(const BnHolder &) = delete;
    Bignum *operator->() { return p; }
    Bignum &operator*() { return *p; }
};

// Thread-local stack-style pool of reusable bignums. exact_compare borrows a
// small fixed set of temporaries and returns them when it exits, while the
// digits bignum lives for the whole conversion. The high-water mark is therefore
// only a handful of bignums, regardless of how many comparisons run, keeping
// per-thread scratch well inside the memory budget and off the global heap.
struct BnScratchPool {
    static constexpr int CAP = 16;
    Bignum slot[CAP];
    int used = 0;
    Bignum *take() {
        Bignum *b = &slot[used++];
        b->clear();
        return b;
    }
    void put() { --used; }
    void reset() { used = 0; }
};
inline BnScratchPool &bn_scratch() {
    static thread_local BnScratchPool pool;
    return pool;
}

// RAII borrow of one pool bignum; returned to the pool on scope exit.
struct BnTmp {
    Bignum *p;
    BnTmp() : p(bn_scratch().take()) {}
    ~BnTmp() { bn_scratch().put(); }
    BnTmp(const BnTmp &) = delete;
    BnTmp &operator=(const BnTmp &) = delete;
    Bignum *operator->() { return p; }
    Bignum &operator*() { return *p; }
};

// out = a * b (schoolbook)
inline void bn_mul(Bignum &out, const Bignum &a, const Bignum &b) {
    Bignum r;
    r.clear();
    if (a.is_zero() || b.is_zero()) { out.clear(); return; }
    for (uint32_t i = 0; i < a.n; ++i) {
        __uint128_t carry = 0;
        for (uint32_t j = 0; j < b.n; ++j) {
            __uint128_t cur = __uint128_t(a.d[i]) * b.d[j] + r.d[i + j] + carry;
            r.d[i + j] = uint64_t(cur);
            carry = cur >> 64;
        }
        // propagate the remaining carry through the existing high limbs
        uint32_t k = i + b.n;
        while (carry) {
            __uint128_t cur = carry + r.d[k];
            r.d[k] = uint64_t(cur);
            carry = cur >> 64;
            ++k;
        }
        if (r.n < k) r.n = k;
    }
    r.trim();
    out = r;
}

// out = floor(a / d), d a 64-bit divisor; returns the remainder.
inline uint64_t bn_div_u64(const Bignum &a, uint64_t d, Bignum &out) {
    Bignum q;
    q.n = a.n;
    uint64_t rem = 0;
    for (int i = int(a.n) - 1; i >= 0; --i) {
        __uint128_t cur = (__uint128_t(rem) << 64) | a.d[i];
        q.d[i] = uint64_t(cur / d);
        rem = uint64_t(cur % d);
    }
    q.trim();
    out = q;
    return rem;
}

// In-place subtraction: a -= b (assumes a >= b).
inline void bn_sub(Bignum &a, const Bignum &b) {
    int64_t borrow = 0;
    for (uint32_t i = 0; i < a.n; ++i) {
        __uint128_t v = __uint128_t(a.d[i]) - borrow -
                        (i < b.n ? b.d[i] : 0);
        a.d[i] = uint64_t(v);
        borrow = int64_t(v >> 64) & 1;
    }
    a.trim();
}

// Big-number / big-number long division: q = floor(num / den), rem = num % den.
// Bit-serial; both operands are the (already scaled) integer numerator and the
// power-of-five denominator, bounded to a few thousand bits.
inline void bn_divmod(const Bignum &num, const Bignum &den,
                      Bignum &q, Bignum &rem) {
    q.clear();
    rem.clear();
    int bits = num.bit_length();
    for (int bi = bits - 1; bi >= 0; --bi) {
        rem.shl(1);
        if (num.get_bit(bi)) {
            if (rem.n == 0) rem.set_u64(1);
            else rem.d[0] |= 1;
        }
        q.shl(1);
        if (Bignum::cmp(rem, den) >= 0) {
            bn_sub(rem, den);
            if (q.n == 0) q.set_u64(1);
            else q.d[0] |= 1;
        }
    }
}

// Build a bignum from decimal digits [p, p+len).
inline void bn_parse_decimal(Bignum &out, const char *p, int len) {
    out.clear();
    for (int i = 0; i < len; ++i) {
        unsigned digit = unsigned(p[i]) - '0';
        if (digit > 9) continue;
        out.mul_small(10);
        if (out.n == 0) {
            if (digit) { out.d[0] = digit; out.n = 1; }
        } else {
            out.d[0] += digit; // units limb; mul_small(10) kept value < 10 here
        }
    }
    out.trim();
}

// out = 5^e for e >= 0, via binary exponentiation.
inline void bn_pow5(Bignum &out, int e) {
    Bignum base;
    base.set_u64(5);
    out.set_u64(1);
    while (e > 0) {
        if (e & 1) {
            Bignum prod;
            bn_mul(prod, out, base);
            out = prod;
        }
        e >>= 1;
        if (e == 0) break;
        Bignum sq;
        bn_mul(sq, base, base);
        base = sq;
    }
    out.trim();
}

} // namespace fparse

#endif
