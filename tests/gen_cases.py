#!/usr/bin/env python3
"""Generate differential-test cases: textual numbers plus expected bit
patterns from the independent Decimal reference. Output is a binary stream:

  uint64 n_cases
  per case: uint32 kind (0=double,1=float), uint32 text_len, text bytes,
            uint64 expected_bits
"""
import random
import struct
import sys

sys.path.insert(0, "tests")
from ref_parse import ref_bits  # noqa: E402


def emit(f, text, kind):
    bits = ref_bits(text, kind)
    tb = text.encode()
    f.write(struct.pack("<II", 1 if kind == "single" else 0, len(tb)))
    f.write(tb)
    f.write(struct.pack("<Q", bits))


def main(path):
    rnd = random.Random(2026)
    cases = []

    # fixed edge cases
    fixed = [
        "0", "-0", "+0", "0.0", "-0.0", "0000", "-000.000",
        "1", "-1", "1.5", "2", "0.1", "0.2", "3.141592653589793",
        "1e1", "1E-1", "1e-1", "+2.5E+3", ".5", "-.5", "5.", "5.0",
        "123456789012345678901234567890", "1e308", "1e309", "1e-323",
        "1e-324", "5e-324", "2.2250738585072014e-308",
        "1.7976931348623157e308", "1.7976931348623158e308",
        "9007199254740993", "9007199254740992", "9007199254740994",
        "inf", "INF", "Infinity", "-infinity", "+Inf",
        "nan", "NaN", "NAN", "-nan", "+Nan",
        "1e-45", "1.4e-45", "3.4028235e38", "3.4028236e38",
        "1.17549435e-38", "1e-38", "12345.6789",
    ]
    for s in fixed:
        cases.append((s, "double"))
        cases.append((s, "single"))

    # random doubles in varied formats
    for _ in range(4000):
        r = rnd.uniform(-1e15, 1e15)
        s = rnd.choice([
            lambda v: f"{v:.17g}",
            lambda v: f"{v:.10e}",
            lambda v: f"{v:.3f}",
            lambda v: f"{v:.1g}",
            lambda v: f"{v:.20f}",
        ])(r)
        cases.append((s, "double"))
    for _ in range(4000):
        r = rnd.uniform(-1e12, 1e12)
        s = rnd.choice([
            lambda v: f"{v:.9g}",
            lambda v: f"{v:.6e}",
            lambda v: f"{v:.12f}",
        ])(r)
        cases.append((s, "single"))

    # deep subnormal / overflow exponents
    for _ in range(1000):
        m = rnd.randint(1, 999999999)
        e = rnd.choice([rnd.randint(-330, -300), rnd.randint(300, 320),
                        rnd.randint(-50, -38), rnd.randint(35, 45)])
        cases.append((f"{m}e{e}", "double"))
        cases.append((f"{m}e{e}", "single"))

    # long significant-digit strings (up to 800); small count for the quick
    # suite, perf_test.cpp exercises the full hard-case budget
    for _ in range(30):
        nd = rnd.randint(20, 800)
        digits = "".join(rnd.choice("0123456789") for _ in range(nd))
        lead = rnd.randint(0, 6)
        s = "0" * lead + digits
        if rnd.random() < 0.5:
            pos = rnd.randint(1, len(s) - 1)
            s = s[:pos] + "." + s[pos:]
        if rnd.random() < 0.7:
            s += f"e{rnd.randint(-20, 20):+d}"
        if rnd.random() < 0.2:
            s = "-" + s
        cases.append((s, "double"))
        cases.append((s, "single"))

    # exact halfway-ish constructions: m * 10^e near a binary midpoint
    for _ in range(500):
        m = rnd.randint(1, 10 ** rnd.randint(1, 18))
        e = rnd.randint(-200, 200)
        cases.append((f"{m}e{e}", "double"))
        cases.append((f"{m}e{e}", "single"))

    with open(path, "wb") as f:
        f.write(struct.pack("<Q", len(cases)))
        for text, kind in cases:
            emit(f, text, kind)
    print(f"wrote {len(cases)} cases to {path}")


if __name__ == "__main__":
    main(sys.argv[1])
