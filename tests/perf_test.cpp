// Performance benchmarks for the throughput, latency and hard-case budgets.
#include "../include/fparse.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using clk = std::chrono::steady_clock;

static double gb_s(size_t bytes, std::chrono::nanoseconds dt) {
    return (double(bytes) / (1024.0 * 1024.0 * 1024.0)) /
           (double(dt.count()) / 1e9);
}

// Build ~nbytes of random 17-significant-digit doubles, ~20 bytes each.
static std::string make_corpus(size_t target_bytes) {
    std::mt19937_64 rng(1234);
    std::string s;
    s.reserve(target_bytes + 64);
    char buf[64];
    while (s.size() < target_bytes) {
        uint64_t m = rng();
        int e = int(rng() % 21) - 10;
        int len = std::snprintf(buf, sizeof(buf), "%llu",
                                (unsigned long long)(m % 100000000000000000ull));
        // ensure 17 significant digits
        uint64_t v = 10000000000000000ull + (m % 90000000000000000ull);
        len = std::snprintf(buf, sizeof(buf), "%llue%d",
                            (unsigned long long)v, e);
        if (!s.empty()) s.push_back(' ');
        s.append(buf, len);
    }
    return s;
}

static void bench_throughput() {
    const size_t target = 6ull * 1024 * 1024 * 1024;
    std::string corpus = make_corpus(target);
    size_t nvals = corpus.size() / 20 + 16;
    std::vector<double> out(nvals);
    size_t cnt = 0, need = 0, err = 0;

    // warmup + single-thread measurement on a 256MB window
    size_t window = 256ull * 1024 * 1024;
    auto t0 = clk::now();
    fparse_status st = fparse_parse(corpus.data(), window, FPARSE_DOUBLE,
                                    out.data(), out.size(), &cnt, &need, &err, 1);
    auto t1 = clk::now();
    auto dt1 = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0);
    std::printf("serial   : %.3f GB/s (%zu values, st=%d)\n",
                gb_s(window, dt1), cnt, st);

    // 16-thread full 6GB
    t0 = clk::now();
    st = fparse_parse(corpus.data(), corpus.size(), FPARSE_DOUBLE, out.data(),
                      out.size(), &cnt, &need, &err, 16);
    t1 = clk::now();
    auto dt16 = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0);
    std::printf("16 thread: %.3f s for %.2f GB (%.2f GB/s), st=%d cnt=%zu\n",
                dt16.count() / 1e9, corpus.size() / (1024.0 * 1024 * 1024.0),
                gb_s(corpus.size(), dt16), st, cnt);
}

static void bench_latency() {
    // p99 over small batches of 1..64 numbers.
    std::mt19937_64 rng(7);
    constexpr int N = 20000;
    std::vector<uint64_t> samples_ns;
    samples_ns.reserve(N);
    double out[80];
    for (int i = 0; i < N; ++i) {
        int k = 1 + (rng() % 64);
        std::string s;
        char buf[40];
        for (int j = 0; j < k; ++j) {
            if (j) s.push_back(',');
            std::snprintf(buf, sizeof(buf), "%llu.%llu",
                          (unsigned long long)(rng() % 100000),
                          (unsigned long long)(rng() % 1000000));
            s += buf;
        }
        size_t cnt = 0, need = 0, err = 0;
        auto t0 = clk::now();
        fparse_parse(s.data(), s.size(), FPARSE_DOUBLE, out, 80, &cnt, &need,
                     &err, 1);
        auto t1 = clk::now();
        samples_ns.push_back(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                .count());
    }
    std::sort(samples_ns.begin(), samples_ns.end());
    std::printf("small-batch p50=%lluns p99=%lluns max=%lluns\n",
                (unsigned long long)samples_ns[N / 2],
                (unsigned long long)samples_ns[(N * 99) / 100],
                (unsigned long long)samples_ns.back());
}

static void bench_hard_cases() {
    // 100k numbers with many significant digits near binary midpoints.
    std::mt19937_64 rng(11);
    std::vector<std::string> nums;
    nums.reserve(100000);
    for (int i = 0; i < 100000; ++i) {
        int nd = 100 + (rng() % 400);
        std::string s;
        for (int j = 0; j < nd; ++j) s.push_back('0' + (rng() % 10));
        int e = int(rng() % 120) - 60;
        char buf[16];
        std::snprintf(buf, sizeof(buf), "e%d", e);
        s += buf;
        nums.push_back(std::move(s));
    }
    std::string joined;
    for (auto &n : nums) { if (!joined.empty()) joined.push_back(' '); joined += n; }
    std::vector<double> out(nums.size() + 8);
    size_t cnt = 0, need = 0, err = 0;
    auto t0 = clk::now();
    fparse_status st = fparse_parse(joined.data(), joined.size(),
                                    FPARSE_DOUBLE, out.data(), out.size(), &cnt,
                                    &need, &err, 1);
    auto t1 = clk::now();
    auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0);
    std::printf("hard cases: %lld ms for %zu (st=%d)\n",
                (long long)dt.count(), cnt, st);
}

int main() {
    bench_latency();
    bench_hard_cases();
    bench_throughput();
    return 0;
}
