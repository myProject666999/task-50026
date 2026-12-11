#!/usr/bin/env python3
"""Independent reference: correctly rounded decimal -> IEEE-754 bits.

Uses Python's Decimal with a working precision far above any input so every
comparison against binary midpoints is exact. Supports double (53-bit) and
single (24-bit) precision, round to nearest ties to even.
"""
import struct
from decimal import Decimal, getcontext

getcontext().prec = 2000


def ref_bits(text: str, kind: str) -> int:
    t = text.strip()
    sign = 0
    low = t.lower()
    if low.startswith(("+", "-")):
        if low[0] == "-":
            sign = 1
        t = t[1:]
        low = t.lower()
    if kind == "double":
        mbits, emin, emax, bias = 52, -1074, 1023, 1075
        inf_bits = 0x7ff0000000000000
        nan_bits = 0x7ff8000000000000
    else:
        mbits, emin, emax, bias = 23, -149, 127, 150
        inf_bits = 0x7f800000
        nan_bits = 0x7fc00000
    sign_bit = 1 << (mbits + 11) if kind == "double" else 1 << 31
    frac_mask = (1 << mbits) - 1
    if low in ("inf", "infinity"):
        return inf_bits | (sign and sign_bit)
    if low == "nan":
        return nan_bits | (sign and sign_bit)

    x = Decimal(t)
    if x == 0:
        return sign_bit if sign else 0
    if x < 0:
        sign = 1
        x = -x

    # largest e with 2^e <= x
    lo_e, hi_e = -2000, 2000
    while lo_e < hi_e:
        mid = (lo_e + hi_e + 1) // 2
        if Decimal(2) ** mid <= x:
            lo_e = mid
        else:
            hi_e = mid - 1
    binade = lo_e

    # Physical exponent e: grid ulp is 2^e. m0 = floor(x / 2^e) is the grid
    # point at or below x; rounding only decides between m0 and m0+1.
    if binade < emin + mbits:
        e = emin
        m0 = int(x // (Decimal(2) ** e))
    else:
        e = binade - mbits
        m0 = int(x // (Decimal(2) ** e))

    # Overflow: compare against the upper midpoint of the largest finite value.
    top_m = (1 << (mbits + 1)) - 1
    top_upper = Decimal(2 * top_m + 1) * Decimal(2) ** (emax - mbits - 1)
    cmp_top = (x > top_upper) - (x < top_upper)
    if cmp_top > 0 or (cmp_top == 0 and (2 * top_m + 1) & 1):
        return inf_bits | (sign and sign_bit)

    mid = Decimal(2 * m0 + 1) * Decimal(2) ** (e - 1)
    if x > mid:
        m = m0 + 1
    elif x == mid:
        m = m0 if (m0 & 1) == 0 else m0 + 1  # ties to even
    else:
        m = m0

    if m == 0:
        return sign_bit if sign else 0
    if e == emin and m < (1 << mbits):
        return m | (sign and sign_bit)  # subnormal encoding
    return (m & frac_mask) | ((e + bias) << mbits) | (sign and sign_bit)


def _step_up(m, e, mbits, emin, emax):
    if e >= emax and m == (1 << mbits):
        return None, None
    if e < emin + mbits and (m & (1 << mbits)) == 0:
        return m + 1, e
    m2 = m + 1
    if (m2 & (1 << mbits)) == 0:
        m2 = (1 << mbits) | (m2 & ((1 << mbits) - 1))
        return m2, e + 1
    return m2, e


def _step_down(m, e, mbits, emin):
    if e == emin and m == 1:
        return 0, emin
    if e < emin + mbits:
        return m - 1, e
    frac_mask = (1 << mbits) - 1
    if (m & frac_mask) == 0:
        return (1 << mbits) | frac_mask, e - 1
    return m - 1, e


def ref_double(text: str) -> float:
    return struct.unpack("<d", struct.pack("<Q", ref_bits(text, "double")))[0]


def ref_float_bits(text: str) -> int:
    return ref_bits(text, "single")


if __name__ == "__main__":
    # quick self-check against the platform's correctly rounded strtod
    import random
    random.seed(1)
    bad = 0
    for _ in range(2000):
        s = f"{random.uniform(-1e9, 1e9):.17g}"
        if struct.unpack("<Q", struct.pack("<d", float(s)))[0] != ref_bits(s, "double"):
            bad += 1
            print("MISMATCH", s)
    print("self-check mismatches:", bad)
