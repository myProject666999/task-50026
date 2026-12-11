// Differential test: compares fparse against expected bit patterns produced
// by the independent Python Decimal reference.
#include "../include/fparse.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static uint64_t read_u64(FILE *f) {
    uint64_t v;
    if (fread(&v, 8, 1, f) != 1) { std::perror("read"); std::exit(2); }
    return v;
}
static uint32_t read_u32(FILE *f) {
    uint32_t v;
    if (fread(&v, 4, 1, f) != 1) { std::perror("read"); std::exit(2); }
    return v;
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "tests/cases.bin";
    FILE *f = std::fopen(path, "rb");
    if (!f) { std::perror(path); return 2; }
    uint64_t n = read_u64(f);
    int failures = 0;
    for (uint64_t i = 0; i < n; ++i) {
        uint32_t kind = read_u32(f);
        uint32_t tlen = read_u32(f);
        std::string text(tlen, '\0');
        if (fread(text.data(), 1, tlen, f) != tlen) { std::perror("read"); return 2; }
        uint64_t expected = read_u64(f);

        // give the parser room; use a deliberately tight-ish capacity path too
        if (kind == 0) {
            double out[4] = {};
            size_t cnt = 0, needed = 0, err = 0;
            fparse_status st = fparse_parse(text.data(), text.size(),
                                            FPARSE_DOUBLE, out, 4, &cnt,
                                            &needed, &err, 1);
            if (st != FPARSE_OK) {
                std::printf("FAIL [%s] status=%d err=%zu\n", text.c_str(), st, err);
                if (++failures > 20) break;
                continue;
            }
            uint64_t got;
            std::memcpy(&got, &out[0], 8);
            if (got != expected) {
                std::printf("FAIL [%s] got %016lx want %016lx\n",
                            text.c_str(), (unsigned long)got,
                            (unsigned long)expected);
                if (++failures > 20) break;
            }
        } else {
            float out[4] = {};
            size_t cnt = 0, needed = 0, err = 0;
            fparse_status st = fparse_parse(text.data(), text.size(),
                                            FPARSE_FLOAT, out, 4, &cnt,
                                            &needed, &err, 1);
            if (st != FPARSE_OK) {
                std::printf("FAIL [%s] status=%d err=%zu\n", text.c_str(), st, err);
                if (++failures > 20) break;
                continue;
            }
            uint32_t got;
            std::memcpy(&got, &out[0], 4);
            if (uint64_t(got) != expected) {
                std::printf("FAIL [%s] got %08x want %08lx\n", text.c_str(),
                            got, (unsigned long)expected);
                if (++failures > 20) break;
            }
        }
    }
    std::fclose(f);
    std::printf("%s: %llu cases, %d failures\n",
                failures ? "FAILED" : "PASSED",
                (unsigned long long)n, failures);
    return failures ? 1 : 0;
}
