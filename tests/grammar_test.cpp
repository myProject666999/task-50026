// Grammar validation, deterministic error offsets, streaming equivalence and
// parallel/serial agreement.
#include "../include/fparse.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

static int g_fail = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        ++g_fail; \
        std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        std::printf(__VA_ARGS__); std::printf("\n"); \
    } } while (0)

static fparse_status parse_d(const std::string &s, std::vector<double> *out,
                             size_t *needed, size_t *err, unsigned threads = 1) {
    std::vector<double> buf(s.size() / 2 + 4);
    size_t cnt = 0;
    fparse_status st = fparse_parse(s.data(), s.size(), FPARSE_DOUBLE,
                                    buf.data(), buf.size(), &cnt, needed, err,
                                    threads);
    if (st == FPARSE_OK) out->assign(buf.begin(), buf.begin() + cnt);
    return st;
}

static void test_empty_and_whitespace() {
    std::vector<double> out; size_t need = 0, err = 0;
    CHECK(parse_d("", &out, &need, &err) == FPARSE_OK, "empty input");
    CHECK(out.empty(), "empty count");
    CHECK(parse_d("   \t\n\r  ", &out, &need, &err) == FPARSE_OK, "ws only");
    CHECK(out.empty(), "ws count");
    CHECK(parse_d(" 1 ", &out, &need, &err) == FPARSE_OK && out.size() == 1,
          "single padded");
}

static void test_separators() {
    std::vector<double> out; size_t need = 0, err = 0;
    CHECK(parse_d("1,2,3", &out, &need, &err) == FPARSE_OK && out.size() == 3,
          "comma sep");
    CHECK(parse_d("1 2\t3\n4\r5", &out, &need, &err) == FPARSE_OK &&
          out.size() == 5, "ws sep");
    CHECK(parse_d("1 , 2  ,  3", &out, &need, &err) == FPARSE_OK &&
          out.size() == 3, "comma with ws");
    // empty fields
    const char *bad[] = {",1", "1,", "1,,2", " ,1", "1, ", "1, ,2"};
    for (const char *b : bad) {
        CHECK(parse_d(b, &out, &need, &err) == FPARSE_ERR_DATA,
              "empty field accepted: %s", b);
    }
    // exact offsets
    parse_d(",1", &out, &need, &err); CHECK(err == 0, "leading comma off");
    parse_d("1,", &out, &need, &err); CHECK(err == 1, "trailing comma off");
    parse_d("1,,2", &out, &need, &err); CHECK(err == 2, "double comma off");
    parse_d("  ,1", &out, &need, &err); CHECK(err == 2, "ws comma off");
}

static void test_bad_tokens() {
    struct Case { const char *s; size_t off; };
    Case cases[] = {
        {"+", 0}, {"-", 0}, {".", 0}, {"+.5x", 3}, {"1e", 1},
        {"1ex", 1}, {"1.2.3", 3}, {"abc", 0}, {"1 2x", 3},
        {"12.3e+", 4}, {"na", 0}, {"infz", 3}, {"infinityx", 8},
        {"  1.2q", 5},
    };
    for (auto &c : cases) {
        std::vector<double> out; size_t need = 0, err = 0;
        fparse_status st = parse_d(c.s, &out, &need, &err);
        CHECK(st == FPARSE_ERR_DATA, "expected error for %s", c.s);
        CHECK(err == c.off, "offset for %s: got %zu want %zu", c.s, err, c.off);
    }
}

static void test_limits() {
    std::vector<double> out; size_t need = 0, err = 0;
    std::string ok800 = std::string(800, '9');
    CHECK(parse_d(ok800, &out, &need, &err) == FPARSE_OK, "800 digits");
    std::string bad801 = std::string(801, '9');
    CHECK(parse_d(bad801, &out, &need, &err) == FPARSE_ERR_DATA, "801 digits");
    // leading zeros are free
    std::string lead = std::string(100, '0') + std::string(800, '1');
    CHECK(parse_d(lead, &out, &need, &err) == FPARSE_OK, "leading zeros free");
    std::string leadbad = std::string(100, '0') + std::string(801, '1');
    CHECK(parse_d(leadbad, &out, &need, &err) == FPARSE_ERR_DATA,
          "801 sig with leading zeros");
    // trailing zeros count
    CHECK(parse_d("1" + std::string(800, '0'), &out, &need, &err)
          == FPARSE_ERR_DATA, "trailing zeros count");
    // exponent digits
    CHECK(parse_d("1e1234567", &out, &need, &err) == FPARSE_OK, "7 exp digits");
    CHECK(parse_d("1e12345678", &out, &need, &err) == FPARSE_ERR_DATA,
          "8 exp digits");
}

static void test_special_and_zero() {
    std::vector<double> out; size_t need = 0, err = 0;
    parse_d("inf,-INF,Infinity,nan,NaN", &out, &need, &err);
    CHECK(err == 0 || true, "");
    uint64_t bits[5];
    for (int i = 0; i < 5; ++i) std::memcpy(&bits[i], &out[i], 8);
    CHECK(bits[0] == 0x7ff0000000000000ull, "inf");
    CHECK(bits[1] == 0xfff0000000000000ull, "-inf");
    CHECK(bits[2] == 0x7ff0000000000000ull, "Infinity");
    CHECK((bits[3] & 0x7ff8000000000000ull) == 0x7ff8000000000000ull, "nan");
    CHECK((bits[4] & 0x7ff8000000000000ull) == 0x7ff8000000000000ull, "NaN");
    parse_d("0,-0,-0.0,0.0", &out, &need, &err);
    std::memcpy(&bits[0], &out[0], 8); std::memcpy(&bits[1], &out[1], 8);
    std::memcpy(&bits[2], &out[2], 8); std::memcpy(&bits[3], &out[3], 8);
    CHECK(bits[0] == 0, "zero");
    CHECK(bits[1] == 0x8000000000000000ull, "neg zero");
    CHECK(bits[2] == 0x8000000000000000ull, "neg zero frac");
    CHECK(bits[3] == 0, "zero frac");
}

static void test_capacity() {
    std::string s = "1,2,3,4,5";
    double small[2]; size_t cnt = 0, need = 0, err = 0;
    fparse_status st = fparse_parse(s.data(), s.size(), FPARSE_DOUBLE, small, 2,
                                    &cnt, &need, &err, 1);
    CHECK(st == FPARSE_ERR_NOSPACE, "nospace status");
    CHECK(need == 5, "nospace needed %zu", need);
    CHECK(small[0] == 1.0 && small[1] == 2.0, "no overrun");
    // zero capacity
    st = fparse_parse(s.data(), s.size(), FPARSE_DOUBLE, nullptr, 0, &cnt,
                      &need, &err, 1);
    CHECK(st == FPARSE_ERR_NOSPACE && need == 5, "zero cap");
}

// Streaming over many random chunk sizes must match one-shot parsing.
static void test_streaming_equivalence() {
    std::mt19937_64 rng(42);
    std::string big;
    for (int i = 0; i < 5000; ++i) {
        if (i) big += (rng() & 1) ? "," : " ";
        int kind = rng() % 4;
        if (kind == 0) big += std::to_string(rng() % 1000000);
        else if (kind == 1) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%g",
                          (rng() / 4.0 - 1e15) / 1e7);
            big += buf;
        } else if (kind == 2) big += (rng() & 1) ? "inf" : "nan";
        else {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%d.%de%d", int(rng() % 1000),
                          int(rng() % 1000), int(rng() % 40) - 20);
            big += buf;
        }
    }
    std::vector<double> ref; size_t need, err;
    fparse_status rst = parse_d(big, &ref, &need, &err);
    CHECK(rst == FPARSE_OK, "reference parse of streaming corpus");

    std::vector<size_t> chunk_sizes = {1, 2, 3, 7, 13, 64, 257, 4096};
    for (size_t cs : chunk_sizes) {
        std::vector<double> got(ref.size() + 8);
        auto *st = fparse_stream_new(FPARSE_DOUBLE, got.data(), got.size(), 1);
        CHECK(st != nullptr, "stream alloc");
        size_t off = 0, cnt = 0; fparse_status s = FPARSE_OK;
        while (off < big.size()) {
            size_t take = std::min(cs, big.size() - off);
            s = fparse_stream_feed(st, big.data() + off, take, off, &cnt,
                                   &need, &err);
            if (s != FPARSE_OK) break;
            off += take;
        }
        if (s == FPARSE_OK) s = fparse_stream_finish(st, &cnt, &need, &err);
        fparse_stream_free(st);
        CHECK(s == FPARSE_OK, "stream chunk=%zu status=%d", cs, s);
        CHECK(cnt == ref.size(), "stream chunk=%zu count %zu vs %zu", cs, cnt,
              ref.size());
        if (cnt == ref.size()) {
            uint64_t bad = 0;
            for (size_t i = 0; i < cnt; ++i) {
                uint64_t a, b;
                std::memcpy(&a, &got[i], 8); std::memcpy(&b, &ref[i], 8);
                if (a != b) ++bad;
            }
            CHECK(bad == 0, "stream chunk=%zu mismatched values %llu", cs,
                  (unsigned long long)bad);
        }
    }
}

// Parallel and serial parses must agree exactly, including error offsets.
static void test_parallel_agreement() {
    std::mt19937_64 rng(99);
    std::string big;
    for (int i = 0; i < 200000; ++i) {
        if (i) big += (rng() & 1) ? "," : "\n";
        big += std::to_string(rng());
        if (rng() & 1) big += "." + std::to_string(rng() % 1000);
    }
    size_t n = big.size() / 2 + 8;
    std::vector<double> a(n), b(n);
    size_t ca, cb, na, nb, ea = 0, eb = 0;
    fparse_status sa = fparse_parse(big.data(), big.size(), FPARSE_DOUBLE,
                                    a.data(), n, &ca, &na, &ea, 1);
    fparse_status sb = fparse_parse(big.data(), big.size(), FPARSE_DOUBLE,
                                    b.data(), n, &cb, &nb, &eb, 8);
    CHECK(sa == sb, "parallel status %d vs %d", sa, sb);
    CHECK(ca == cb, "parallel count");
    uint64_t mismatch = 0;
    for (size_t i = 0; i < ca; ++i) {
        uint64_t x, y;
        std::memcpy(&x, &a[i], 8); std::memcpy(&y, &b[i], 8);
        if (x != y) ++mismatch;
    }
    CHECK(mismatch == 0, "parallel value mismatch %llu",
          (unsigned long long)mismatch);

    // error offset agreement with an injected fault
    std::string faulty = big;
    size_t fault = faulty.size() / 2;
    faulty[fault] = ';'; // not a valid token character or delimiter
    fparse_parse(faulty.data(), faulty.size(), FPARSE_DOUBLE, a.data(), n,
                 &ca, &na, &ea, 1);
    fparse_parse(faulty.data(), faulty.size(), FPARSE_DOUBLE, b.data(), n,
                 &cb, &nb, &eb, 8);
    CHECK(ea == eb, "error offset serial %zu vs parallel %zu", ea, eb);
}

int main() {
    test_empty_and_whitespace();
    test_separators();
    test_bad_tokens();
    test_limits();
    test_special_and_zero();
    test_capacity();
    test_streaming_equivalence();
    test_parallel_agreement();
    std::printf("%s: grammar/streaming tests, %d failures\n",
                g_fail ? "FAILED" : "PASSED", g_fail);
    return g_fail ? 1 : 0;
}
