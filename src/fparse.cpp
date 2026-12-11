#include "fparse.h"
#include "fparse_scan.h"
#include "fparse_number.h"

#include <atomic>
#include <cstring>
#include <cstdlib>
#include <vector>

#include <pthread.h>

namespace fparse {

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------
static inline const char *skip_other(const char *p, const char *end) {
    while (p < end && cclass(*p) == C_OTHER) ++p;
    return p;
}
static inline const char *next_token(const char *p, const char *end) {
    while (p < end && cclass(*p) != C_OTHER) ++p;
    return p;
}
template <typename F, typename U>
static inline F bit_from(U u) {
    F f;
    std::memcpy(&f, &u, sizeof(F));
    return f;
}
template <typename T>
static inline void emit_value(const ParsedNumber &pn, T *slot) {
    if constexpr (sizeof(T) == 8) {
        uint64_t b = convert_number<BinaryFormat<64>>(pn);
        *slot = bit_from<double, uint64_t>(b);
    } else {
        uint32_t b = convert_number<BinaryFormat<32>>(pn);
        *slot = bit_from<float, uint32_t>(b);
    }
}

struct RegionResult {
    size_t count = 0;
    bool has_error = false;
    size_t first_error = size_t(-1);
};

// Serial parse of one contiguous region. Runs the structural FSM (so empty
// fields are caught with their exact byte offset) and parses every token.
// Values are written only while idx < out_cap, but counting continues so the
// caller learns the required capacity.
template <typename T>
static RegionResult parse_region(const char *base, size_t len,
                                 size_t base_offset,
                                 T *out, size_t out_cap,
                                 size_t idx_begin, size_t *idx_end) {
    RegionResult rr;
    const char *end = base + len;
    size_t idx = idx_begin;
    FsmState st = ST_START;
    const char *p = base;
    while (p < end) {
        CClass cc = cclass(*p);
        if (cc == C_OTHER) {
            const char *tb = p;
            const char *te = skip_other(p, end);
            if (st != ST_TOKEN) st = ST_TOKEN;
            TokenInfo ti;
            size_t err_rel;
            if (!parse_token(tb, te, &ti, &err_rel)) {
                size_t off = base_offset + size_t(tb - base) + err_rel;
                if (off < rr.first_error) rr.first_error = off;
                rr.has_error = true;
            } else {
                ++rr.count;
                if (idx < out_cap) emit_value(ti.pn, out + idx);
                ++idx;
            }
            p = te;
            continue;
        }
        uint8_t ns = FSM_NEXT[st][cc];
        if (ns == 0xFF) {
            size_t off = base_offset + size_t(p - base);
            if (off < rr.first_error) rr.first_error = off;
            rr.has_error = true;
            st = ST_COMMA;
        } else {
            st = FsmState(ns);
        }
        ++p;
    }
    // A comma (or START with no token) left dangling at the end is an empty
    // final field. Its offending byte is the last comma in the input.
    if (st == ST_COMMA || st == ST_START) {
        if (st == ST_COMMA) {
            const char *last_comma = base;
            for (const char *q = base; q < end; ++q)
                if (*q == ',') last_comma = q;
            size_t off = base_offset + size_t(last_comma - base);
            if (off < rr.first_error) rr.first_error = off;
            rr.has_error = true;
        }
    }
    *idx_end = idx;
    return rr;
}

// ---------------------------------------------------------------------------
// Parallel driver
// ---------------------------------------------------------------------------
struct WorkSeg {
    const char *base;
    size_t len;
    size_t base_offset;
    SegmentScan scans[4];
};

// Sense-reversing reusable barrier. wait() is safe to call repeatedly; the
// last arriving thread flips the generation and releases all waiters.
struct Barrier {
    std::atomic<unsigned> arrived{0};
    std::atomic<unsigned> gen{0};
    unsigned nthreads;
    void wait(unsigned /*tid*/) {
        unsigned g = gen.load(std::memory_order_acquire);
        if (arrived.fetch_add(1, std::memory_order_acq_rel) == nthreads - 1) {
            arrived.store(0, std::memory_order_relaxed);
            gen.store(g + 1, std::memory_order_release); // release everyone
        } else {
            while (gen.load(std::memory_order_acquire) == g)
                __builtin_ia32_pause();
        }
    }
};

template <typename T>
struct ThreadArg {
    unsigned tid;
    unsigned nthreads;
    unsigned nseg;
    WorkSeg *segs;
    Barrier *barrier;
    T *out;
    size_t out_cap;
    size_t *seg_out_base;
    RegionResult rr;
};

template <typename T>
static void *worker_main(void *raw) {
    auto *a = static_cast<ThreadArg<T> *>(raw);
    Barrier *bar = a->barrier;

    // Phase 1: structural scan under every possible incoming state.
    for (unsigned i = a->tid; i < a->nseg; i += a->nthreads) {
        WorkSeg &ws = a->segs[i];
        for (int st = 0; st < 4; ++st)
            ws.scans[st] = scan_segment(ws.base, ws.len, FsmState(st));
    }
    bar->wait(a->tid);
    // Main thread resolves incoming states and output bases while all other
    // threads are blocked on the barrier; then everyone enters phase 2.
    if (a->tid == 0) {
        FsmState st0 = ST_START;
        size_t prefix = 0;
        for (unsigned i = 0; i < a->nseg; ++i) {
            const SegmentScan &sc = a->segs[i].scans[st0];
            a->seg_out_base[i] = prefix;
            prefix += sc.count;
            st0 = sc.end_state;
        }
    }
    bar->wait(a->tid);

    // Phase 2: convert tokens. Segment boundaries are aligned to delimiters, so
    // every token that starts in a segment ends in the same segment.
    for (unsigned i = a->tid; i < a->nseg; i += a->nthreads) {
        WorkSeg &ws = a->segs[i];
        const char *base = ws.base;
        const char *end = base + ws.len;
        size_t idx = a->seg_out_base[i];
        const char *p = next_token(base, end);
        while (p < end) {
            const char *te = skip_other(p, end);
            TokenInfo ti;
            size_t err_rel;
            if (!parse_token(p, te, &ti, &err_rel)) {
                size_t off = ws.base_offset + size_t(p - base) + err_rel;
                if (off < a->rr.first_error) a->rr.first_error = off;
                a->rr.has_error = true;
            } else {
                if (idx < a->out_cap) emit_value(ti.pn, a->out + idx);
            }
            ++idx;
            p = next_token(te, end);
        }
    }
    return nullptr;
}

// Resolve per-segment incoming states by chaining the 4-way scans.
static void resolve_segments(WorkSeg *segs, unsigned nseg,
                             FsmState initial, size_t *seg_count,
                             size_t *seg_err /* nseg+1 prefix */,
                             size_t *seg_out_base,
                             size_t *total_count, size_t *global_err) {
    FsmState st = initial;
    size_t prefix = 0;
    size_t gerr = size_t(-1);
    for (unsigned i = 0; i < nseg; ++i) {
        const SegmentScan &sc = segs[i].scans[st];
        seg_out_base[i] = prefix;
        seg_count[i] = sc.count;
        if (sc.first_error != size_t(-1)) {
            size_t abs = segs[i].base_offset + sc.first_error;
            if (abs < gerr) gerr = abs;
        }
        prefix += sc.count;
        st = sc.end_state;
    }
    (void)seg_err;
    *total_count = prefix;
    *global_err = gerr;
}

// Split into roughly equal segments, aligning every boundary to a delimiter so
// that no number token spans two segments. A token longer than the target chunk
// (e.g. an 800-digit number) simply makes one segment larger.
static unsigned split_segments(const char *base, size_t len,
                               unsigned target, WorkSeg *segs) {
    if (len == 0) return 0;
    unsigned n = target;
    size_t chunk = (len + n - 1) / n;
    if (chunk < 1u << 16) {
        n = unsigned((len + (1u << 16) - 1) >> 16);
        if (n == 0) n = 1;
        chunk = (len + n - 1) / n;
    }
    unsigned used = 0;
    size_t off = 0;
    while (off < len && used < 256) {
        size_t end = off + chunk;
        if (end >= len) end = len;
        // Advance the boundary past the token it would otherwise split.
        while (end < len && cclass(base[end]) == C_OTHER) ++end;
        size_t take = end - off;
        segs[used].base = base + off;
        segs[used].len = take;
        segs[used].base_offset = off;
        ++used;
        off = end;
    }
    return used;
}

template <typename T>
static fparse_status run_parallel(const char *base, size_t len,
                                  T *out, size_t cap, unsigned nthreads,
                                  size_t *out_count, size_t *needed,
                                  size_t *err_offset) {
    const unsigned MAX_SEG = 256;
    WorkSeg segs[MAX_SEG];
    size_t seg_count[MAX_SEG];
    size_t seg_out_base[MAX_SEG];
    unsigned nseg = split_segments(base, len, nthreads * 4, segs);
    if (nseg <= 1 || nthreads <= 1) {
        size_t idx_end;
        RegionResult rr = parse_region(base, len, 0, out, cap, 0, &idx_end);
        if (rr.has_error) { *err_offset = rr.first_error; return FPARSE_ERR_DATA; }
        if (idx_end > cap) { *needed = idx_end; return FPARSE_ERR_NOSPACE; }
        *out_count = idx_end;
        return FPARSE_OK;
    }

    Barrier barrier;
    barrier.nthreads = nthreads;
    ThreadArg<T> args[64];
    pthread_t tids[64];
    for (unsigned i = 0; i < nthreads; ++i) {
        args[i] = {i, nthreads, nseg, segs, &barrier, out, cap, seg_out_base, {}};
    }
    for (unsigned i = 1; i < nthreads; ++i)
        pthread_create(&tids[i], nullptr, worker_main<T>, &args[i]);
    worker_main<T>(&args[0]); // main thread participates
    for (unsigned i = 1; i < nthreads; ++i)
        pthread_join(tids[i], nullptr);

    size_t total, gerr;
    resolve_segments(segs, nseg, ST_START, seg_count, nullptr,
                     seg_out_base, &total, &gerr);
    if (gerr != size_t(-1)) { *err_offset = gerr; return FPARSE_ERR_DATA; }
    // Merge worker-local token errors (grammar errors found in phase 2).
    for (unsigned i = 0; i < nthreads; ++i) {
        if (args[i].rr.has_error && args[i].rr.first_error < gerr)
            gerr = args[i].rr.first_error;
    }
    if (gerr != size_t(-1)) { *err_offset = gerr; return FPARSE_ERR_DATA; }
    if (total > cap) { *needed = total; return FPARSE_ERR_NOSPACE; }
    *out_count = total;
    return FPARSE_OK;
}

// ---------------------------------------------------------------------------
// Streaming
// ---------------------------------------------------------------------------
struct Carry {
    // Bytes of a token that was still open when the previous chunk ended.
    char buf[MAX_TOKEN_BYTES + 2];
    size_t len = 0;
};

struct StreamState {
    fparse_kind kind;
    void *out;
    size_t cap;
    unsigned max_threads;
    size_t produced = 0;
    size_t global_consumed = 0;
    FsmState gap_state = ST_START; // FSM state for the delimiter stream
    Carry carry;
    bool failed = false;
    bool finished = false;
};

// Walk a fully-available region under FSM state `incoming`, parsing every
// complete token. A token that reaches the region's final byte while still
// open is returned via `carry`; its bytes are copied because the caller's
// chunk buffer may be recycled between feeds.
struct FeedResult {
    RegionResult rr;
    FsmState end_state;
};

template <typename T>
static FeedResult feed_region(const char *base, size_t len, size_t base_offset,
                              FsmState incoming, Carry *carry,
                              T *out, size_t cap, size_t idx_begin) {
    FeedResult fr;
    fr.end_state = incoming;
    size_t idx = idx_begin;
    const char *p = base;
    const char *end = base + len;
    FsmState st = incoming;

    // If a token is carried open from the previous chunk, the first delimiter
    // run in this chunk closes it. Parse that completed token first.
    auto finish_carry = [&](const char *delim) {
        TokenInfo ti;
        size_t err_rel;
        if (!parse_token(carry->buf, carry->buf + carry->len, &ti, &err_rel)) {
            size_t off = base_offset - carry->len + err_rel;
            if (off < fr.rr.first_error) fr.rr.first_error = off;
            fr.rr.has_error = true;
        } else {
            ++fr.rr.count;
            if (idx < cap) emit_value(ti.pn, out + idx);
            ++idx;
        }
        carry->len = 0;
        st = ST_GAP; // a real token just ended; delim handling follows
        (void)delim;
    };

    while (p < end) {
        CClass cc = cclass(*p);
        if (cc == C_OTHER) {
            const char *tb = p;
            const char *te = skip_other(p, end);
            if (te == end && carry) {
                // Open token at chunk end: carry its bytes (appending to any
                // bytes already carried).
                size_t n = size_t(te - tb);
                if (carry->len + n <= sizeof(carry->buf)) {
                    std::memcpy(carry->buf + carry->len, tb, n);
                    carry->len += n;
                    st = ST_TOKEN;
                } else {
                    fr.rr.has_error = true;
                    fr.rr.first_error = base_offset + size_t(tb - base);
                }
                p = te;
                break;
            }
            if (st != ST_TOKEN) st = ST_TOKEN;
            const char *full_b = tb;
            const char *full_e = te;
            char joined[MAX_TOKEN_BYTES + 2];
            if (carry && carry->len > 0) {
                size_t add = size_t(te - tb);
                std::memcpy(joined, carry->buf, carry->len);
                std::memcpy(joined + carry->len, tb, add);
                full_b = joined;
                full_e = joined + carry->len + add;
                carry->len = 0;
            }
            TokenInfo ti;
            size_t err_rel;
            if (!parse_token(full_b, full_e, &ti, &err_rel)) {
                size_t off;
                if (full_b == joined)
                    off = base_offset - size_t(tb - base) + err_rel;
                else
                    off = base_offset + size_t(tb - base) + err_rel;
                if (off < fr.rr.first_error) fr.rr.first_error = off;
                fr.rr.has_error = true;
            } else {
                ++fr.rr.count;
                if (idx < cap) emit_value(ti.pn, out + idx);
                ++idx;
            }
            p = te;
            continue;
        }
        // Delimiter byte. If a carried token was still open, close it now.
        if (carry && carry->len > 0) finish_carry(p);
        uint8_t ns = FSM_NEXT[st][cc];
        if (ns == 0xFF) {
            size_t off = base_offset + size_t(p - base);
            if (off < fr.rr.first_error) fr.rr.first_error = off;
            fr.rr.has_error = true;
            st = ST_COMMA;
        } else {
            st = FsmState(ns);
        }
        ++p;
    }
    fr.end_state = st;
    return fr;
}

} // namespace fparse

// ---------------------------------------------------------------------------
// C ABI
// ---------------------------------------------------------------------------
using namespace fparse;

static unsigned clamp_threads(unsigned requested) {
    if (requested == 0) return 1;
    if (requested > 32) return 32;
    return requested;
}

fparse_status fparse_parse(const char *input, size_t len, fparse_kind kind,
                           void *out, size_t capacity, size_t *out_count,
                           size_t *needed, size_t *err_offset,
                           unsigned max_threads) {
    unsigned nthreads = clamp_threads(max_threads);
    // Serial threshold: small inputs must never pay thread startup.
    const size_t SERIAL_LIMIT = 1u << 15;
    fparse_status st;
    if (kind == FPARSE_DOUBLE) {
        auto *o = static_cast<double *>(out);
        if (len <= SERIAL_LIMIT || nthreads <= 1) {
            size_t idx_end;
            RegionResult rr = parse_region(input, len, 0, o, capacity, 0, &idx_end);
            if (rr.has_error) { *err_offset = rr.first_error; st = FPARSE_ERR_DATA; goto done; }
            if (idx_end > capacity) { *needed = idx_end; st = FPARSE_ERR_NOSPACE; goto done; }
            *out_count = idx_end; st = FPARSE_OK; goto done;
        }
        st = run_parallel(input, len, o, capacity, nthreads,
                          out_count, needed, err_offset);
        goto done;
    } else {
        auto *o = static_cast<float *>(out);
        if (len <= SERIAL_LIMIT || nthreads <= 1) {
            size_t idx_end;
            RegionResult rr = parse_region(input, len, 0, o, capacity, 0, &idx_end);
            if (rr.has_error) { *err_offset = rr.first_error; st = FPARSE_ERR_DATA; goto done; }
            if (idx_end > capacity) { *needed = idx_end; st = FPARSE_ERR_NOSPACE; goto done; }
            *out_count = idx_end; st = FPARSE_OK; goto done;
        }
        st = run_parallel(input, len, o, capacity, nthreads,
                          out_count, needed, err_offset);
        goto done;
    }
done:
    return st;
}

::fparse_stream *fparse_stream_new(fparse_kind kind, void *out, size_t capacity,
                                 unsigned max_threads) {
    auto *st = new (std::nothrow) StreamState;
    if (!st) return nullptr;
    st->kind = kind;
    st->out = out;
    st->cap = capacity;
    st->max_threads = clamp_threads(max_threads);
    return reinterpret_cast<::fparse_stream *>(st);
}

fparse_status fparse_stream_feed(::fparse_stream *handle, const char *input,
                                 size_t len, size_t base_offset,
                                 size_t *out_count, size_t *needed,
                                 size_t *err_offset) {
    auto *st = reinterpret_cast<StreamState *>(handle);
    if (st->failed || st->finished) {
        *err_offset = 0;
        return FPARSE_ERR_DATA;
    }
    FeedResult fr;
    FsmState incoming = st->carry.len ? ST_TOKEN : st->gap_state;
    if (st->kind == FPARSE_DOUBLE) {
        fr = feed_region(input, len, base_offset, incoming, &st->carry,
                         static_cast<double *>(st->out), st->cap, st->produced);
    } else {
        fr = feed_region(input, len, base_offset, incoming, &st->carry,
                         static_cast<float *>(st->out), st->cap, st->produced);
    }
    st->global_consumed += len;
    st->gap_state = fr.end_state;
    if (fr.rr.has_error) {
        st->failed = true;
        *err_offset = fr.rr.first_error;
        return FPARSE_ERR_DATA;
    }
    st->produced += fr.rr.count;
    if (st->produced > st->cap) {
        *needed = st->produced;
        st->failed = true;
        return FPARSE_ERR_NOSPACE;
    }
    *out_count = st->produced;
    return FPARSE_OK;
}

fparse_status fparse_stream_finish(::fparse_stream *handle, size_t *out_count,
                                   size_t *needed, size_t *err_offset) {
    auto *st = reinterpret_cast<StreamState *>(handle);
    fparse_status rc = FPARSE_OK;
    if (st->carry.len > 0) {
        // The input ended right after a token's bytes, so the carried token is
        // in fact complete: validate and emit it. A genuinely malformed token
        // (e.g. dangling exponent) is reported at its first byte.
        TokenInfo ti;
        size_t err_rel = 0;
        if (!parse_token(st->carry.buf, st->carry.buf + st->carry.len, &ti,
                         &err_rel)) {
            st->failed = true;
            *err_offset = st->global_consumed - st->carry.len + err_rel;
            st->finished = true;
            return FPARSE_ERR_DATA;
        }
        if (st->kind == FPARSE_DOUBLE) {
            auto *o = static_cast<double *>(st->out);
            if (st->produced < st->cap) emit_value(ti.pn, o + st->produced);
        } else {
            auto *o = static_cast<float *>(st->out);
            if (st->produced < st->cap) emit_value(ti.pn, o + st->produced);
        }
        ++st->produced;
        st->carry.len = 0;
    }
    if (st->produced > st->cap) {
        *needed = st->produced;
        st->finished = true;
        return FPARSE_ERR_NOSPACE;
    }
    *out_count = st->produced;
    st->finished = true;
    return rc;
}

void fparse_stream_free(::fparse_stream *handle) {
    delete reinterpret_cast<StreamState *>(handle);
}

const char *fparse_version(void) { return "fparse 0.1"; }
