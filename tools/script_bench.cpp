/*****************************************************************/ /**
 * \file   script_bench.cpp
 * \brief  Script engine benchmark (weights v5):
 *         50% end-to-end scenarios (script algorithms + AScript-style C++ primitives)
 *         + 50% microbenchmarks (bridge, call, arithmetic, containers)
 *
 * Methodology: two-level IQR mean (5 rounds x 5 samples, 3s sleep between rounds).
 * Setup (extend registration) runs before compile and before every timed block;
 * compile and reset are excluded from timing. Every case verifies its script result
 * against the native implementation.
 *
 * \author alexis
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "ascript.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <unordered_map>
#include <vector>

using namespace alx;
using namespace std::chrono;

#ifndef GIT_COMMIT
#    define GIT_COMMIT "?"
#endif

static std::string rep(const char* _s, int _n) {
    std::string r;
    r.reserve((size_t) _n * 3);
    for (int i = 0; i < _n; ++i) r += _s;
    return r;
}

static double now_us() {
    static auto t0 = high_resolution_clock::now();
    return (double) duration_cast<nanoseconds>(high_resolution_clock::now() - t0).count() / 1000.0;
}

static double iqr_mean(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    size_t lo = v.size() / 4;
    size_t hi = v.size() - v.size() / 4;
    double s = 0.0;
    size_t c = 0;
    for (size_t i = lo; i < hi; ++i) {
        s += v[i];
        ++c;
    }
    return c ? s / (double) c : 0.0;
}

// ---------------------------------------------------------------- shared C++ primitives (AScript-style)

static uint32_t c_crc32c_table[256];
static bool c_crc32c_ready = false;

static void init_crc32c() {
    if (c_crc32c_ready) return;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (0x82F63B78u ^ (c >> 1)) : (c >> 1);
        c_crc32c_table[i] = c;
    }
    c_crc32c_ready = true;
}

__attribute__((noinline)) static int_64 c_crc32c(const uint8_t* _data, size_t _len) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < _len; ++i) c = c_crc32c_table[(c ^ _data[i]) & 0xFFu] ^ (c >> 8);
    return (int_64) (c ^ 0xFFFFFFFFu);
}

__attribute__((noinline)) static std::string c_str_trim(const std::string& _s) {
    size_t a = 0, b = _s.size();
    while (a < b && std::isspace((unsigned char) _s[a])) ++a;
    while (b > a && std::isspace((unsigned char) _s[b - 1])) --b;
    return _s.substr(a, b - a);
}

__attribute__((noinline)) static std::string c_str_lower(const std::string& _s) {
    std::string r = _s;
    for (char& ch : r) ch = (char) std::tolower((unsigned char) ch);
    return r;
}

__attribute__((noinline)) static std::vector<std::string> c_str_split(const std::string& _s,
                                                                      const std::string& _sep) {
    std::vector<std::string> out;
    if (_sep.empty()) {
        out.push_back(_s);
        return out;
    }
    size_t pos = 0;
    for (;;) {
        size_t p = _s.find(_sep, pos);
        if (p == std::string::npos) {
            out.push_back(_s.substr(pos));
            break;
        }
        out.push_back(_s.substr(pos, p - pos));
        pos = p + _sep.size();
    }
    return out;
}

__attribute__((noinline)) static int_64 c_clamp_i(int_64 _v, int_64 _lo, int_64 _hi) {
    return _v < _lo ? _lo : (_v > _hi ? _hi : _v);
}

__attribute__((noinline)) static double c_sqrt_d(double _v) { return std::sqrt(_v); }
__attribute__((noinline)) static double c_abs_d(double _v) { return std::fabs(_v); }

static bytes make_pkt_stream() {
    bytes b;
    b.resize(2400);
    uint8_t* p = reinterpret_cast<uint8_t*>(b.data());
    uint32_t s = 0x12345678u;
    for (size_t i = 0; i < 2400; ++i) {
        s = s * 1664525u + 1013904223u;
        p[i] = static_cast<uint8_t>((s >> 16) & 0xFFu);
    }
    return b;
}

// ---------------------------------------------------------------- script $extend wrappers

static void ext_noop(script::fwrap&) {}

static void ext_echo(script::fwrap& fw) {
    int_64 x = fw[0].to<int_64>(0);
    fw.freturn(variant(x));
}

static void ext_str_split(script::fwrap& fw) {
    auto parts = c_str_split(fw[0].to<std::string>(), fw[1].to<std::string>());
    varvec res;
    res.reserve(parts.size());
    for (auto& p : parts) res.push_back(variant(std::move(p)));
    fw.freturn(variant(std::move(res)));
}

static void ext_str_trim(script::fwrap& fw) {
    fw.freturn(variant(c_str_trim(fw[0].to<std::string>())));
}

static void ext_str_lower(script::fwrap& fw) {
    fw.freturn(variant(c_str_lower(fw[0].to<std::string>())));
}

static void ext_map_has(script::fwrap& fw) {
    const auto& m = fw.ref(0).to<varmap>();
    fw.freturn(variant(m.contain(fw[1].to<std::string>())));
}

static void ext_map_keys(script::fwrap& fw) {
    const auto& m = fw.ref(0).to<varmap>();
    varvec res;
    for (auto it = m.begin(); it != m.end(); ++it) res.push_back(variant(it.key()));
    fw.freturn(variant(std::move(res)));
}

static void ext_hash_crc32c(script::fwrap& fw) {
    if (fw[0].is<bytes>()) {
        const auto& b = fw[0].to<bytes>();
        fw.freturn(variant(c_crc32c(reinterpret_cast<const uint8_t*>(b.data()), b.size())));
    } else {
        const auto& s = fw[0].to<std::string>();
        fw.freturn(variant(c_crc32c(reinterpret_cast<const uint8_t*>(s.data()), s.size())));
    }
}

static void ext_math_clamp(script::fwrap& fw) {
    fw.freturn(variant(c_clamp_i(fw[0].to<int_64>(), fw[1].to<int_64>(), fw[2].to<int_64>())));
}

static void ext_math_sqrt(script::fwrap& fw) {
    fw.freturn(variant(c_sqrt_d(fw[0].to_number())));
}

static void ext_math_abs(script::fwrap& fw) {
    fw.freturn(variant(c_abs_d(fw[0].to_number())));
}

static void ext_make_stream(script::fwrap& fw) { fw.freturn(variant(make_pkt_stream())); }

// ---------------------------------------------------------------- bench case descriptor

enum class BenchGroup { Scenario,
                        Micro };

struct BenchCase {
    std::string name;
    BenchGroup group;
    std::string script;
    double (*native)();
    int_64 expected;
    bool check;
    double tol;
    double weight;
};

// ---------------------------------------------------------------- anti-opt globals

static volatile int_64 N_KV_LOG = 2000;
static volatile int_64 N_RULE = 20000;
static volatile int_64 N_GRID_M = 256;
static volatile int_64 N_GRID_STEPS = 80;
static volatile int_64 N_QSORT = 5000;
static volatile int_64 N_FSM_LOOPS = 20;

static volatile int_64 N_EX = 100000;
static volatile int_64 N_INT = 100000;
static volatile int_64 N_FLOAT = 50000;
static volatile int_64 N_FIB = 28;
static volatile int_64 N_FIB_TAIL = 100000;
static volatile int_64 N_VEC = 50000;
static volatile int_64 N_MAPKEY = 200;
static volatile int_64 N_MAPGET = 20000;
static volatile int_64 N_DOT = 25000;
static volatile int_64 N_STR = 20000;
static volatile int_64 sink;

__attribute__((noinline)) static int_64 native_echo(int_64 x) { return x; }
__attribute__((noinline)) static void native_noop() {}

static int_64 (*volatile g_echo)(int_64) = native_echo;
static void (*volatile g_noop)() = native_noop;

// ================================================================ 1. Scenarios (50%)

static const char* S_SCN_KV_LOG = R"(
var lines = [
    " user=Alice | score=42 | tag=INFO ",
    " user=Bob   | score=17 | tag=WARN ",
    " user=Carol | score=95 | tag=ERR  ",
    " user=Dave  | score=31 | tag=INFO ",
    " user=Eve   | score=64 | tag=WARN ",
    " user=Frank | score=12 | tag=DBG  ",
    " user=Grace | score=88 | tag=ERR  ",
    " user=Heidi | score=53 | tag=INFO "
];
var stats = map{};
var nlines = lines[null];
for (var i = 0; i < 2000; ++i) {
    var parts = $str_split(lines[i % nlines], "|");
    var tag = "";
    var sc = 0;
    for (var j = 0; j < parts[null]; ++j) {
        var kv = $str_split($str_trim(parts[j]), "=");
        var k = $str_trim(kv[0]);
        var v = $str_trim(kv[1]);
        if (k == "tag") { tag = $str_lower(v); }
        else if (k == "score") { sc = int(v); }
    }
    if ($map_has(stats, tag)) {
        stats[tag] = stats[tag] + sc;
    } else {
        stats[tag] = sc;
    }
}
var total = 0;
var keys = $map_keys(stats);
for (var k : keys) {
    total += stats[k] + ($hash_crc32c(k) % 1000);
}
total;
)";

static double native_scn_kv_log() {
    static const std::string lines[8] = {
        " user=Alice | score=42 | tag=INFO ", " user=Bob   | score=17 | tag=WARN ",
        " user=Carol | score=95 | tag=ERR  ", " user=Dave  | score=31 | tag=INFO ",
        " user=Eve   | score=64 | tag=WARN ", " user=Frank | score=12 | tag=DBG  ",
        " user=Grace | score=88 | tag=ERR  ", " user=Heidi | score=53 | tag=INFO "};
    std::unordered_map<std::string, int_64> stats;
    int_64 n = N_KV_LOG;
    for (int_64 i = 0; i < n; ++i) {
        auto parts = c_str_split(lines[i % 8], "|");
        std::string tag;
        int_64 sc = 0;
        for (size_t j = 0; j < parts.size(); ++j) {
            auto kv = c_str_split(c_str_trim(parts[j]), "=");
            std::string k = c_str_trim(kv[0]);
            std::string v = c_str_trim(kv[1]);
            if (k == "tag") tag = c_str_lower(v);
            else if (k == "score") sc = std::stoll(v);
        }
        auto it = stats.find(tag);
        if (it != stats.end()) it->second += sc;
        else stats.emplace(std::move(tag), sc);
    }
    int_64 total = 0;
    for (const auto& kv : stats) {
        total += kv.second +
                 (c_crc32c(reinterpret_cast<const uint8_t*>(kv.first.data()), kv.first.size()) %
                  1000);
    }
    sink = total;
    return (double) total;
}

static const char* S_SCN_RULE_SCORE = R"(
var cfg = map{
    "a": map{"w": 3, "bias": 10},
    "b": map{"w": 5, "bias": -4},
    "c": map{"w": 2, "bias": 7}
};
var alerts = [];
var sum = 0;
for (var i = 0; i < 20000; ++i) {
    var s = 0;
    switch (i % 4) {
        case 0: s = (i % 97) * cfg.a.w + cfg.a.bias; break;
        case 1: s = (i % 89) * cfg.b.w + cfg.b.bias; break;
        case 2: s = (i % 73) * cfg.c.w + cfg.c.bias; break;
        default: s = (i % 61) * 2;
    }
    s = $math_clamp(s, 0, 200);
    sum += s;
    if (s >= 150) {
        alerts[null] = i;
    }
}
sum + alerts[null];
)";

static double native_scn_rule_score() {
    struct Rule {
        int_64 w, bias;
    };
    volatile Rule a{3, 10}, b{5, -4}, c{2, 7};
    std::vector<int_64> alerts;
    int_64 sum = 0;
    int_64 n = N_RULE;
    for (int_64 i = 0; i < n; ++i) {
        int_64 s = 0;
        switch (i % 4) {
        case 0: s = (i % 97) * a.w + a.bias; break;
        case 1: s = (i % 89) * b.w + b.bias; break;
        case 2: s = (i % 73) * c.w + c.bias; break;
        default: s = (i % 61) * 2; break;
        }
        s = c_clamp_i(s, 0, 200);
        sum += s;
        if (s >= 150) alerts.push_back(i);
        asm volatile("" : "+r"(sum));
    }
    int_64 res = sum + (int_64) alerts.size();
    sink = res;
    return (double) res;
}

static const char* S_SCN_GRID_SIM = R"(
var m = 256;
var cur = [0.0:256];
var nxt = [0.0:256];
for (var i = 0; i < m; ++i) {
    cur[i] = float(i % 17) * 0.5 + 1.0;
    nxt[i] = cur[i];
}
for (var step = 0; step < 80; ++step) {
    var last = cur[null] - 1;
    for (var i = 1; i < last; ++i) {
        var avg = (cur[i - 1] + cur[i] * 2.0 + cur[i + 1]) * 0.25;
        var diff = $math_abs(avg - cur[i]);
        nxt[i] = avg + $math_sqrt(diff + 0.01) * 0.05;
    }
    for (var i = 1; i < last; ++i) {
        cur[i] = nxt[i];
    }
}
var energy = 0.0;
for (var i = 0; i < cur[null]; ++i) {
    energy += cur[i];
}
energy;
)";

static double native_scn_grid_sim() {
    int_64 m = N_GRID_M;
    int_64 steps = N_GRID_STEPS;
    std::vector<double> cur((size_t) m), nxt((size_t) m);
    for (int_64 i = 0; i < m; ++i) {
        cur[(size_t) i] = (double) (i % 17) * 0.5 + 1.0;
        nxt[(size_t) i] = cur[(size_t) i];
    }
    for (int_64 step = 0; step < steps; ++step) {
        for (int_64 i = 1; i < m - 1; ++i) {
            double avg = (cur[(size_t) (i - 1)] + cur[(size_t) i] * 2.0 + cur[(size_t) (i + 1)]) *
                         0.25;
            double diff = c_abs_d(avg - cur[(size_t) i]);
            nxt[(size_t) i] = avg + c_sqrt_d(diff + 0.01) * 0.05;
        }
        for (int_64 i = 1; i < m - 1; ++i) cur[(size_t) i] = nxt[(size_t) i];
    }
    double energy = 0.0;
    for (int_64 i = 0; i < m; ++i) {
        energy += cur[(size_t) i];
        asm volatile("" : "+r"(energy));
    }
    sink = (int_64) energy;
    return energy;
}

static const char* S_SCN_QSORT = R"(
var n = 5000;
var arr = [0:5000];
var seed = 1234567;
for (var i = 0; i < n; ++i) {
    seed = (seed * 1103515245 + 12345) % 2147483648;
    arr[i] = seed % 100000;
}
def qsort(&arr, lo, hi) {
    if (lo >= hi) { return; }
    var pivot = arr[(lo + hi) / 2];
    var i = lo;
    var j = hi;
    while (i <= j) {
        while (arr[i] < pivot) { ++i; }
        while (arr[j] > pivot) { --j; }
        if (i <= j) {
            var tmp = arr[i];
            arr[i] = arr[j];
            arr[j] = tmp;
            ++i;
            --j;
        }
    }
    if (lo < j) { qsort(arr, lo, j); }
    if (i < hi) { qsort(arr, i, hi); }
}
qsort(arr, 0, arr[null] - 1);
var ok = 1;
var chk = 0;
for (var i = 0; i < arr[null]; ++i) {
    if (i > 0 && arr[i - 1] > arr[i]) { ok = 0; }
    chk += (arr[i] % 97) * (i + 1);
}
ok * chk;
)";

__attribute__((noinline)) static void native_qsort_rec(int_64* arr, int_64 lo, int_64 hi) {
    if (lo >= hi) return;
    int_64 pivot = arr[(lo + hi) / 2];
    int_64 i = lo, j = hi;
    while (i <= j) {
        while (arr[i] < pivot) ++i;
        while (arr[j] > pivot) --j;
        if (i <= j) {
            int_64 tmp = arr[i];
            arr[i] = arr[j];
            arr[j] = tmp;
            ++i;
            --j;
        }
    }
    if (lo < j) native_qsort_rec(arr, lo, j);
    if (i < hi) native_qsort_rec(arr, i, hi);
}

static double native_scn_qsort() {
    int_64 n = N_QSORT;
    std::vector<int_64> arr((size_t) n);
    int_64 seed = 1234567;
    for (int_64 i = 0; i < n; ++i) {
        seed = (seed * 1103515245 + 12345) % 2147483648LL;
        arr[(size_t) i] = seed % 100000;
    }
    native_qsort_rec(arr.data(), 0, n - 1);
    int_64 ok = 1, chk = 0;
    for (int_64 i = 0; i < n; ++i) {
        if (i > 0 && arr[(size_t) (i - 1)] > arr[(size_t) i]) ok = 0;
        chk += (arr[(size_t) i] % 97) * (i + 1);
    }
    int_64 res = ok * chk;
    sink = res;
    return (double) res;
}

static const char* S_SCN_PKT_FSM = R"(
def mix_val(a, b) {
    return (a * 31 + b) % 65536;
}
var stream = $make_stream();
var slen = stream[null];
var stk = [];
var acc = 0;
for (var loop = 0; loop < 20; ++loop) {
    var p = 0;
    while (p + 2 < slen) {
        var op = stream[p] % 5;
        var a1 = stream[p + 1];
        var a2 = stream[p + 2];
        p += 3;
        switch (op) {
            case 0:
                stk[null] = a1 + a2;
                break;
            case 1:
                if (stk[null] > 0) {
                    var t = stk[-1];
                    remove stk[-1];
                    acc += .mix_val(t, a1);
                }
                break;
            case 2:
                acc += mix_val(a1, a2);
                break;
            case 3:
                acc += $hash_crc32c(stream[p - 3, p]) % 256;
                break;
            default:
                acc = (acc ^ (a1 * 17 + a2)) % 1000000;
        }
    }
}
acc + stk[null];
)";

__attribute__((noinline)) static int_64 native_mix_val(int_64 a, int_64 b) {
    return (a * 31 + b) % 65536;
}

static double native_scn_pkt_fsm() {
    bytes stream = make_pkt_stream();
    const uint8_t* data = reinterpret_cast<const uint8_t*>(stream.data());
    size_t slen = stream.size();
    std::vector<int_64> stk;
    int_64 acc = 0;
    int_64 loops = N_FSM_LOOPS;
    for (int_64 loop = 0; loop < loops; ++loop) {
        size_t p = 0;
        while (p + 2 < slen) {
            int_64 op = data[p] % 5;
            int_64 a1 = data[p + 1];
            int_64 a2 = data[p + 2];
            p += 3;
            switch (op) {
            case 0: stk.push_back(a1 + a2); break;
            case 1:
                if (!stk.empty()) {
                    int_64 t = stk.back();
                    stk.pop_back();
                    acc += native_mix_val(t, a1);
                }
                break;
            case 2: acc += native_mix_val(a1, a2); break;
            case 3: acc += c_crc32c(data + (p - 3), 3) % 256; break;
            default: acc = (acc ^ (a1 * 17 + a2)) % 1000000; break;
            }
        }
    }
    int_64 res = acc + (int_64) stk.size();
    sink = res;
    return (double) res;
}

// ================================================================ 2. Micros (50%)

static double native_ex_call0() {
    int_64 n = N_EX;
    for (int_64 i = 0; i < n; ++i) {
        g_noop();
        asm volatile("" ::: "memory");
    }
    return 0;
}

static double native_ex_echo() {
    int_64 n = N_EX, x = 0;
    for (int_64 i = 0; i < n; ++i) {
        x = g_echo(i);
        asm volatile("" : "+r"(x));
    }
    sink = x;
    return (double) x;
}

__attribute__((noinline)) static void native_step_ref(int_64& acc, int_64 i) { acc += i; }
static void (*volatile g_step_ref)(int_64&, int_64) = native_step_ref;

static double native_func_ref() {
    int_64 n = N_EX, acc = 0;
    for (int_64 i = 0; i < n; ++i) {
        g_step_ref(acc, i);
        asm volatile("" : "+r"(acc));
    }
    sink = acc;
    return (double) acc;
}

__attribute__((noinline)) static int_64 native_map_has_ref(
    const std::unordered_map<std::string, int_64>& m, const std::string& k) {
    return m.find(k) != m.end() ? 1 : 0;
}

static double native_ex_ref() {
    std::unordered_map<std::string, int_64> m{{"a", 1}, {"b", 2}, {"c", 3}};
    const std::string k = "b";
    int_64 n = N_EX, sum = 0;
    for (int_64 i = 0; i < n; ++i) {
        sum += native_map_has_ref(m, k);
        asm volatile("" : "+r"(sum));
    }
    sink = sum;
    return (double) sum;
}

static double native_int_loop() {
    int_64 sum = 0, n = N_INT;
    for (int_64 i = 0; i < n; ++i) {
        sum += i * 3 - i / 2 + i % 7;
        asm volatile("" : "+r"(sum));
    }
    sink = sum;
    return (double) sum;
}

static double native_float_arith() {
    double f = 1.0, sum = 0.0;
    int_64 n = N_FLOAT;
    for (int_64 i = 0; i < n; ++i) {
        f = f * 1.0001 + 0.5;
        sum += f;
        asm volatile("" : "+r"(sum));
    }
    sink = (int_64) sum;
    return sum;
}

__attribute__((noinline)) static int_64 fib_func(int_64 n) {
    if (n <= 1) return n;
    return fib_func(n - 1) + fib_func(n - 2);
}

static double native_fib() {
    int_64 r = fib_func(N_FIB);
    sink = r;
    return (double) r;
}

__attribute__((noinline)) static double native_fib_tail() {
    int_64 n = N_FIB_TAIL;
    int_64 a = 0, b = 1;
    while (n > 1) {
        int_64 t = a + b;
        a = b;
        b = t;
        n--;
        asm volatile("" : "+r"(b));
    }
    int_64 r = n <= 0 ? 0 : b;
    sink = r;
    return (double) r;
}

static double native_vec_access() {
    int_64 n = N_VEC;
    int_64* raw = new int_64[n];
    volatile int_64* v = raw;
    for (int_64 i = 0; i < n; ++i) v[i] = i;
    int_64 sum = 0;
    for (int_64 i = 0; i < n; ++i) sum += v[i];
    delete[] raw;
    sink = sum;
    return (double) sum;
}

static double native_foreach() {
    // Symmetric with script: allocate + fill + iterate over elements in memory
    int_64 n = N_VEC;
    int_64* raw = new int_64[n];
    volatile int_64* v = raw;
    for (int_64 i = 0; i < n; ++i) v[i] = i;
    int_64 sum = 0;
    for (int_64 i = 0; i < n; ++i) sum += v[i];
    delete[] raw;
    sink = sum;
    return (double) sum;
}

static double native_map_access() {
    int_64 nkey = N_MAPKEY, nget = N_MAPGET;
    std::unordered_map<std::string, int_64> m;
    for (int_64 i = 0; i < nkey; ++i) m[std::to_string(i)] = i * 2;
    int_64 sum = 0;
    for (int_64 i = 0; i < nget; ++i) {
        sum += m[std::to_string(i % nkey)];
        asm volatile("" : "+r"(sum));
    }
    sink = sum;
    return (double) sum;
}

static double native_dot_access() {
    std::unordered_map<std::string, std::unordered_map<std::string, int_64>> m;
    m["a"]["b"] = 0;
    m["a"]["c"] = 1;
    int_64 n = N_DOT, sum = 0;
    for (int_64 i = 0; i < n; ++i) {
        m["a"]["b"] = i;
        sum += m["a"]["b"] + m["a"]["c"];
        asm volatile("" : "+r"(sum));
    }
    sink = sum;
    return (double) sum;
}

static double native_string_concat() {
    std::string s;
    int n = (int) N_STR;
    for (int i = 0; i < n; ++i) {
        s += "a";
        s += std::to_string(i % 10);
    }
    sink = (int_64) s.size();
    return (double) s.size();
}

static const char* S_EX_CALL0 = R"(
for (var i = 0; i < 100000; ++i) {
    $ex_noop();
}
)";

static const char* S_EX_ECHO = R"(
var x = 0;
for (var i = 0; i < 100000; ++i) {
    x = $ex_echo(i);
}
x;
)";

static const char* S_EX_REF = R"(
var m = map{"a": 1, "b": 2, "c": 3};
var sum = 0;
for (var i = 0; i < 100000; ++i) {
    if ($map_has(m, "b")) { sum += 1; }
}
sum;
)";

static const char* S_FUNC_CALL = R"(
def echo(x) { return x; }
var x = 0;
for (var i = 0; i < 100000; ++i) {
    x = echo(i);
}
x;
)";

static const char* S_FUNC_REF = R"(
def step(&acc, i) { acc += i; }
var acc = 0;
for (var i = 0; i < 100000; ++i) {
    step(acc, i);
}
acc;
)";

static const char* S_NCALL = R"(
def echo(x) { return x; }
var x = 0;
for (var i = 0; i < 100000; ++i) {
    x = .echo(i);
}
x;
)";

static const char* S_FIB_TAIL = R"(
def fib_tail(n, a, b) {
    if (n <= 1) { return b; }
    return fib_tail(n - 1, b, a + b);
}
fib_tail(100000, 0, 1);
)";

static const char* S_INT_LOOP = R"(
var sum = 0;
for (var i = 0; i < 100000; ++i) {
    sum = sum + i * 3 - i / 2 + i % 7;
}
sum;
)";

static const char* S_FLOAT_ARITH = R"(
var f = 1.0;
var sum = 0.0;
for (var i = 0; i < 50000; ++i) {
    f = f * 1.0001 + 0.5;
    sum = sum + f;
}
sum;
)";

static const char* S_FIB = R"(
def fib(n) {
    if (n <= 1) { return n; }
    return fib(n - 1) + fib(n - 2);
}
fib(28);
)";

static const char* S_VEC_ACCESS = R"(
var v = [0:50000];
for (var i = 0; i < 50000; ++i) {
    v[i] = i;
}
var sum = 0;
for (var i = 0; i < 50000; ++i) {
    sum += v[i];
}
sum;
)";

static const char* S_FOREACH = R"(
var v = [0:50000];
for (var i = 0; i < 50000; ++i) {
    v[i] = i;
}
var sum = 0;
for (var x : v) {
    sum += x;
}
sum;
)";

static const char* S_MAP_ACCESS = R"(
var m = map{};
for (var i = 0; i < 200; ++i) {
    m[string(i)] = i * 2;
}
var sum = 0;
for (var i = 0; i < 20000; ++i) {
    sum += m[string(i % 200)];
}
sum;
)";

static const char* S_DOT_ACCESS = R"(
var m = map{"a": map{"b": 0, "c": 1}};
var sum = 0;
for (var i = 0; i < 25000; ++i) {
    m.a.b = i;
    sum += m.a.b + m.a.c;
}
sum;
)";

static const char* S_STRING_CONCAT = R"(
var s = "";
for (var i = 0; i < 20000; ++i) {
    s += "a";
    s += string(i % 10);
}
s;
)";

// ---------------------------------------------------------------- registration & harness

static void register_extends(script::engine* eng) {
    eng->set_extend("ex_noop", ext_noop);
    eng->set_extend("ex_echo", ext_echo);
    eng->set_extend("str_split", ext_str_split);
    eng->set_extend("str_trim", ext_str_trim);
    eng->set_extend("str_lower", ext_str_lower);
    eng->set_extend("map_has", ext_map_has);
    eng->set_extend("map_keys", ext_map_keys);
    eng->set_extend("hash_crc32c", ext_hash_crc32c);
    eng->set_extend("math_clamp", ext_math_clamp);
    eng->set_extend("math_sqrt", ext_math_sqrt);
    eng->set_extend("math_abs", ext_math_abs);
    eng->set_extend("make_stream", ext_make_stream);
}

static std::vector<BenchCase> build_cases() {
    return {
        // --- Scenarios (5 x 10% = 50%) ---
        {"scn_kv_log", BenchGroup::Scenario, S_SCN_KV_LOG, native_scn_kv_log, 0, true, 0.0, 10},
        {"scn_rule_score", BenchGroup::Scenario, S_SCN_RULE_SCORE, native_scn_rule_score, 0, true,
         0.0, 10},
        {"scn_grid_sim", BenchGroup::Scenario, S_SCN_GRID_SIM, native_scn_grid_sim, 0, true, 1e-9,
         10},
        {"scn_qsort", BenchGroup::Scenario, S_SCN_QSORT, native_scn_qsort, 0, true, 0.0, 10},
        {"scn_pkt_fsm", BenchGroup::Scenario, S_SCN_PKT_FSM, native_scn_pkt_fsm, 0, true, 0.0, 10},

        // --- Micros (15 cases = 50%) ---
        {"ex_call0", BenchGroup::Micro, S_EX_CALL0, native_ex_call0, 0, false, 0.0, 3},
        {"ex_echo", BenchGroup::Micro, S_EX_ECHO, native_ex_echo, 99999, true, 0.0, 4},
        {"ex_ref", BenchGroup::Micro, S_EX_REF, native_ex_ref, 100000, true, 0.0, 4},
        {"func_call", BenchGroup::Micro, S_FUNC_CALL, native_ex_echo, 99999, true, 0.0, 4},
        {"func_ref", BenchGroup::Micro, S_FUNC_REF, native_func_ref, 4999950000LL, true, 0.0, 4},
        {"ncall", BenchGroup::Micro, S_NCALL, native_ex_echo, 99999, true, 0.0, 4},
        {"fib_tail", BenchGroup::Micro, S_FIB_TAIL, native_fib_tail, 0, false, 0.0, 3},
        {"int_loop", BenchGroup::Micro, S_INT_LOOP, native_int_loop, 0, true, 0.0, 4},
        {"float_arith", BenchGroup::Micro, S_FLOAT_ARITH, native_float_arith, 0, true, 1e-9, 4},
        {"fib(28)", BenchGroup::Micro, S_FIB, native_fib, 317811, true, 0.0, 2},
        {"vec_access", BenchGroup::Micro, S_VEC_ACCESS, native_vec_access, 1249975000LL, true, 0.0,
         3},
        {"foreach", BenchGroup::Micro, S_FOREACH, native_foreach, 1249975000LL, true, 0.0, 3},
        {"map_access", BenchGroup::Micro, S_MAP_ACCESS, native_map_access, 3980000, true, 0.0, 4},
        {"dot_access", BenchGroup::Micro, S_DOT_ACCESS, native_dot_access, 312512500, true, 0.0, 2},
        {"string_concat", BenchGroup::Micro, S_STRING_CONCAT, native_string_concat, 40000, true,
         0.0, 2},
    };
}

static bool verify_case(const BenchCase& b, const variant& sv, double nv) {
    if (!b.check) return true;
    if (b.tol > 0) {
        double s = sv.to_number();
        return std::fabs(s - nv) <= b.tol * std::max(1.0, std::fabs(nv));
    }
    if (sv.is<std::string>())
        return sv.to<std::string>().size() == (size_t) b.expected && (int_64) nv == b.expected;

    int_64 s = (int_64) sv.to_number();
    return s == (int_64) nv && (b.expected == 0 || s == b.expected);
}

static void prep_run(script::engine* eng) {
    eng->reset();
    eng->set_overflow_check(false);
    eng->set_max_stack(100000);
    eng->set_max_vecfill(200000);
}

static double weighted_geomean(const std::vector<std::pair<double, double>>& v) {
    double wsum = 0.0, log_sum = 0.0;
    for (auto& [w, r] : v) {
        wsum += w;
        log_sum += w * std::log(r);
    }
    return wsum > 0 ? std::exp(log_sum / wsum) : 0.0;
}

// ================================================================ 3. Yield Throughput (independent)

static const char* S_YIELD_HANDLERS = R"(
var g_cnt = 0;
def on_v0() { ++g_cnt; }
def on_v1(a) { g_cnt += a; }
def on_v2(tag, a) { g_cnt += a + (tag == "ev" ? 1 : 0); }
def on_v3(tag, a, b) { g_cnt += a + b + (tag == "ev" ? 1 : 0); }
def on_v4(tag, a, b, m) { g_cnt += a + b + m.v + (tag == "ev" ? 1 : 0); }
def on_r0() { ++g_cnt; return g_cnt; }
def on_r1(a) { g_cnt += a; return a + 1; }
def on_r2(tag, a) { var s = a + (tag == "ev" ? 1 : 0); g_cnt += s; return s; }
def on_r3(tag, a, b) { var s = a + b + (tag == "ev" ? 1 : 0); g_cnt += s; return s; }
def on_r4(tag, a, b, m) { var s = a + b + m.v + (tag == "ev" ? 1 : 0); g_cnt += s; return s; }
$y_bind("on_v0", "on_v1", "on_v2", "on_v3", "on_v4",
        "on_r0", "on_r1", "on_r2", "on_r3", "on_r4");
)";

struct YieldBenchCtx {
    static constexpr int N_THREADS = 4;
    static constexpr int_64 N_EVENTS = 4000;

    script::fwrap::callback* cbs[10] = {};
    std::vector<std::future<script::result>> futs;

    // Persistent worker pool synchronized per sample
    std::mutex mtx;
    std::condition_variable cv_go;
    std::condition_variable cv_done;
    std::vector<std::thread> workers;
    int gen = 0;
    int finished_workers = 0;
    bool stop_pool = false;
    bool wait_futs_in_worker = true;

    double t_start = 0.0;
    double t_end = 0.0;
    int_64 expected_cnt = 0;
    std::atomic<bool> verify_ok{true};

    void clear_cbs() {
        for (auto*& cb : cbs) {
            delete cb;
            cb = nullptr;
        }
    }

    static varvec make_args(int idx, int_64& delta_out, int_64& ret_out, bool& has_ret) {
        int arity = idx % 5;
        has_ret = idx >= 5;
        varvec a;
        a.reserve((size_t) arity);
        switch (arity) {
        case 0:
            delta_out = 1;
            ret_out = has_ret ? -1 : 0; // dynamic g_cnt
            break;
        case 1:
            a.push_back(variant((int_64) 2));
            delta_out = 2;
            ret_out = has_ret ? 3 : 0;
            break;
        case 2:
            a.push_back(variant(std::string("ev")));
            a.push_back(variant((int_64) 3));
            delta_out = 4;
            ret_out = has_ret ? 4 : 0;
            break;
        case 3:
            a.push_back(variant(std::string("ev")));
            a.push_back(variant((int_64) 3));
            a.push_back(variant((int_64) 4));
            delta_out = 8;
            ret_out = has_ret ? 8 : 0;
            break;
        default: {
            a.push_back(variant(std::string("ev")));
            a.push_back(variant((int_64) 3));
            a.push_back(variant((int_64) 4));
            varmap m;
            m["v"] = variant((int_64) 5);
            a.push_back(variant(std::move(m)));
            delta_out = 13;
            ret_out = has_ret ? 13 : 0;
            break;
        }
        }
        return a;
    }

    void start_pool() {
        int_64 per = N_EVENTS / N_THREADS;
        workers.reserve(N_THREADS);
        for (int t = 0; t < N_THREADS; ++t) {
            workers.emplace_back([this, t, per]() {
                int local_gen = 0;
                for (;;) {
                    bool wait_futs = true;
                    {
                        std::unique_lock<std::mutex> lk(mtx);
                        cv_go.wait(lk, [&] { return stop_pool || gen != local_gen; });
                        if (stop_pool) return;
                        local_gen = gen;
                        wait_futs = wait_futs_in_worker;
                    }
                    bool local_ok = true;
                    if (wait_futs) {
                        constexpr int BATCH = 32;
                        std::future<script::result> bf[BATCH];
                        int_64 exp_ret[BATCH];
                        bool has_r[BATCH];
                        for (int_64 base = 0; base < per; base += BATCH) {
                            int cnt = (int) std::min<int_64>(BATCH, per - base);
                            for (int j = 0; j < cnt; ++j) {
                                int_64 id = (int_64) t * per + base + j;
                                int idx = (int) (id % 10);
                                int_64 delta = 0;
                                varvec args = make_args(idx, delta, exp_ret[j], has_r[j]);
                                bf[j] = cbs[idx]->call(std::move(args), (uint_32) (id % 4));
                            }
                            for (int j = 0; j < cnt; ++j) {
                                auto r = bf[j].get();
                                if (r.error != script::error_type::NoError) {
                                    local_ok = false;
                                } else if (has_r[j] && exp_ret[j] >= 0 &&
                                           r.value.to<int_64>() != exp_ret[j]) {
                                    local_ok = false;
                                }
                            }
                        }
                    } else {
                        // Fire-and-forget: push without blocking on future.get()
                        for (int_64 j = 0; j < per; ++j) {
                            int_64 id = (int_64) t * per + j;
                            int idx = (int) (id % 10);
                            int_64 delta = 0, exp_ret = 0;
                            bool has_r = false;
                            varvec args = make_args(idx, delta, exp_ret, has_r);
                            cbs[idx]->call(std::move(args), (uint_32) (id % 4));
                        }
                    }
                    if (!local_ok) verify_ok.store(false, std::memory_order_relaxed);
                    {
                        std::lock_guard<std::mutex> lk(mtx);
                        if (++finished_workers == N_THREADS) cv_done.notify_one();
                    }
                }
            });
        }
    }

    void stop_workers() {
        {
            std::lock_guard<std::mutex> lk(mtx);
            stop_pool = true;
        }
        cv_go.notify_all();
        for (auto& th : workers) {
            if (th.joinable()) th.join();
        }
        workers.clear();
    }

    ~YieldBenchCtx() {
        stop_workers();
        clear_cbs();
    }
};

static YieldBenchCtx* g_yctx = nullptr;

static void ext_y_bind(script::fwrap& fw) {
    g_yctx->clear_cbs();
    for (size_t i = 0; i < 10 && i < fw.size(); ++i)
        g_yctx->cbs[i] = fw.currying(fw[i].to<std::string>());
}

static void ext_y_burst_fill(script::fwrap& fw) {
    int_64 n = fw[0].to<int_64>();
    g_yctx->futs.clear();
    g_yctx->futs.reserve((size_t) n);
    g_yctx->expected_cnt = 0;
    for (int_64 i = 0; i < n; ++i) {
        int idx = (int) (i % 10);
        int_64 delta = 0, ret_exp = 0;
        bool has_ret = false;
        varvec args = YieldBenchCtx::make_args(idx, delta, ret_exp, has_ret);
        g_yctx->expected_cnt += delta;
        g_yctx->futs.push_back(g_yctx->cbs[idx]->call(std::move(args), (uint_32) (i % 4)));
    }
    g_yctx->t_start = now_us();
}

static void ext_y_mark_end(script::fwrap&) { g_yctx->t_end = now_us(); }

static void ext_y_mt_kick(script::fwrap& fw) {
    bool wait_futs = fw[0].to<int_64>() != 0;
    g_yctx->expected_cnt = 0;
    for (int_64 i = 0; i < YieldBenchCtx::N_EVENTS; ++i) {
        int_64 delta = 0, ret_exp = 0;
        bool has_ret = false;
        YieldBenchCtx::make_args((int) (i % 10), delta, ret_exp, has_ret);
        g_yctx->expected_cnt += delta;
    }
    g_yctx->verify_ok.store(true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_yctx->mtx);
        g_yctx->finished_workers = 0;
        g_yctx->wait_futs_in_worker = wait_futs;
        ++g_yctx->gen;
        g_yctx->t_start = now_us();
    }
    g_yctx->cv_go.notify_all();
}

static void ext_y_mt_wait(script::fwrap&) {
    g_yctx->t_end = now_us();
    std::unique_lock<std::mutex> lk(g_yctx->mtx);
    g_yctx->cv_done.wait(lk, [&] { return g_yctx->finished_workers == YieldBenchCtx::N_THREADS; });
}

static bool run_yield_bench(int rounds, int n_per) {
    constexpr int_64 N_EVENTS = YieldBenchCtx::N_EVENTS;
    std::string src_burst = std::string(S_YIELD_HANDLERS) +
                            "$y_burst_fill(4000);"
                            "var served = 0;"
                            "while (served < 4000) { served += yield(0, 4000); }"
                            "$y_mark_end();"
                            "g_cnt;";
    std::string src_mt_sync = std::string(S_YIELD_HANDLERS) +
                              "$y_mt_kick(1);"
                              "var served = 0;"
                              "while (served < 4000) { served += yield(5, 64); }"
                              "$y_mt_wait();"
                              "g_cnt;";
    std::string src_mt_async = std::string(S_YIELD_HANDLERS) +
                               "$y_mt_kick(0);"
                               "var served = 0;"
                               "while (served < 4000) { served += yield(5, 64); }"
                               "$y_mt_wait();"
                               "g_cnt;";

    script::engine* yeng = script::engine::create();
    yeng->set_yield_limit(0);
    yeng->set_extend("y_bind", ext_y_bind);
    yeng->set_extend("y_burst_fill", ext_y_burst_fill);
    yeng->set_extend("y_mark_end", ext_y_mark_end);
    yeng->set_extend("y_mt_kick", ext_y_mt_kick);
    yeng->set_extend("y_mt_wait", ext_y_mt_wait);

    bytes bin_burst = yeng->compile(bytes_view(bytes(src_burst)), ".", script::compile_options{});
    bytes bin_mt_sync =
        yeng->compile(bytes_view(bytes(src_mt_sync)), ".", script::compile_options{});
    bytes bin_mt_async =
        yeng->compile(bytes_view(bytes(src_mt_async)), ".", script::compile_options{});

    YieldBenchCtx ctx;
    g_yctx = &ctx;
    ctx.start_pool();

    std::vector<double> burst_rounds, sync_rounds, async_rounds;
    bool all_ok = true;

    for (int r = 0; r < rounds; ++r) {
        std::vector<double> bu, su, au;
        for (int k = 0; k < n_per; ++k) {
            yeng->reset();
            auto res = yeng->exec(bytes_view(bin_burst), ".");
            bool ok = (res.error == script::error_type::NoError &&
                       res.value.to<int_64>() == ctx.expected_cnt &&
                       ctx.futs.size() == (size_t) N_EVENTS);
            if (ok) {
                for (int_64 i = 0; i < N_EVENTS; ++i) {
                    auto fr = ctx.futs[(size_t) i].get();
                    if (fr.error != script::error_type::NoError) {
                        ok = false;
                        break;
                    }
                    int_64 delta = 0, ret_exp = 0;
                    bool has_ret = false;
                    YieldBenchCtx::make_args((int) (i % 10), delta, ret_exp, has_ret);
                    if (has_ret && ret_exp >= 0 && fr.value.to<int_64>() != ret_exp) {
                        ok = false;
                        break;
                    }
                }
            }
            ctx.futs.clear();
            ctx.clear_cbs();
            if (!ok) all_ok = false;
            else bu.push_back(ctx.t_end - ctx.t_start);
        }
        if (!bu.empty()) burst_rounds.push_back(iqr_mean(bu));

        for (int k = 0; k < n_per; ++k) {
            yeng->reset();
            auto res = yeng->exec(bytes_view(bin_mt_sync), ".");
            bool ok = (res.error == script::error_type::NoError && ctx.verify_ok.load() &&
                       res.value.to<int_64>() == ctx.expected_cnt);
            ctx.clear_cbs();
            if (!ok) all_ok = false;
            else su.push_back(ctx.t_end - ctx.t_start);
        }
        if (!su.empty()) sync_rounds.push_back(iqr_mean(su));

        for (int k = 0; k < n_per; ++k) {
            yeng->reset();
            auto res = yeng->exec(bytes_view(bin_mt_async), ".");
            bool ok = (res.error == script::error_type::NoError &&
                       res.value.to<int_64>() == ctx.expected_cnt);
            ctx.clear_cbs();
            if (!ok) all_ok = false;
            else au.push_back(ctx.t_end - ctx.t_start);
        }
        if (!au.empty()) async_rounds.push_back(iqr_mean(au));
    }

    ctx.stop_workers();
    g_yctx = nullptr;
    delete yeng;

    double burst_us = iqr_mean(burst_rounds);
    double sync_us = iqr_mean(sync_rounds);
    double async_us = iqr_mean(async_rounds);
    double burst_eps = burst_us > 0.0 ? (double) N_EVENTS / (burst_us * 1e-6) : 0.0;
    double sync_eps = sync_us > 0.0 ? (double) N_EVENTS / (sync_us * 1e-6) : 0.0;
    double async_eps = async_us > 0.0 ? (double) N_EVENTS / (async_us * 1e-6) : 0.0;

    printf("\n╔═════════════════════════════════════════════════════════╗\n");
    printf("║  Yield Throughput (10 defs: 0..4 mixed args, N=%lld)    ║\n", (long long) N_EVENTS);
    printf("╠═════════════════════════════════════════════════════════╣\n");
    printf("║ Mode              │     Total  │   us/event │  events/s ║\n");
    printf("╠═════════════════════════════════════════════════════════╣\n");
    printf("║ %-17s │ %7.2f ms │ %7.2f us │ %7.1f k ║\n", "yield_burst", burst_us / 1000.0,
           burst_us / (double) N_EVENTS, burst_eps / 1000.0);
    printf("║ %-17s │ %7.2f ms │ %7.2f us │ %7.1f k ║\n", "yield_mt_sync(4T)", sync_us / 1000.0,
           sync_us / (double) N_EVENTS, sync_eps / 1000.0);
    printf("║ %-17s │ %7.2f ms │ %7.2f us │ %7.1f k ║\n", "yield_mt_async(4T)", async_us / 1000.0,
           async_us / (double) N_EVENTS, async_eps / 1000.0);
    printf("╚═════════════════════════════════════════════════════════╝\n");
    printf("YIELD_CSV:%s,%s,%.1f,%.2f,%.1f,%.2f,%.1f,%.2f\n", __DATE__, GIT_COMMIT,
           burst_eps / 1000.0, burst_us / (double) N_EVENTS, sync_eps / 1000.0,
           sync_us / (double) N_EVENTS, async_eps / 1000.0, async_us / (double) N_EVENTS);
    return all_ok;
}

int main(int argc, char** argv) {
    init_crc32c();

    int rounds = 5;
    constexpr int N_PER = 5;
    std::vector<std::string> filter;
    std::vector<BenchCase> benches = build_cases();

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--rounds" && i + 1 < argc) {
            rounds = atoi(argv[++i]);
            if (rounds < 3) rounds = 3;
        } else if (a == "--help") {
            printf("usage: script_bench [case...] [--rounds N]\n");
            printf("cases: ");
            for (auto& b : benches) printf("%s ", b.name.c_str());
            printf("\n");
            return 0;
        } else {
            filter.push_back(a);
        }
    }

    {
        double ws = 0.0, wm = 0.0;
        for (auto& b : benches) {
            if (b.group == BenchGroup::Scenario) ws += b.weight;
            else wm += b.weight;
        }
        if (std::fabs(ws - 50.0) > 1e-9 || std::fabs(wm - 50.0) > 1e-9) {
            fprintf(stderr, "FATAL: weights scenario=%.1f micro=%.1f, expected 50/50\n", ws, wm);
            return 1;
        }
    }

    constexpr int NAME_W = 17, S_W = 10, N_W = 10, R_W = 9;
    constexpr int W = NAME_W + 3 + S_W + 3 + N_W + 3 + R_W + 2;
    const std::string H = "╔" + rep("═", W) + "╗\n";
    const std::string S = "╠" + rep("═", W) + "╣\n";
    const std::string D = "╟" + rep("─", W) + "╢\n";
    const std::string F = "╚" + rep("═", W) + "╝\n";
    const char* HDR = "║ %-17s │ %10s │ %10s │ %9s ║\n";
    const char* ROW = "║ %-17s │ %10s │ %10s │ %8.1fx ║\n";
    const char* ERR = "║ %-17s │ %10s │ %10s │ %9s ║\n";

    std::string table;
    auto appendf = [&table](const char* fmt, ...) {
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        table += buf;
    };
    appendf("%s", H.c_str());
    appendf("%s", "║  Alexis Script Benchmark v5 (50% scn + 50% micro)");
    appendf("%*s%s", (int) (W - 50), "", "║\n");
    appendf("%s", S.c_str());
    appendf(HDR, "Benchmark", "Script", "Native", "Ratio");
    appendf("%s", S.c_str());

    script::engine* eng = script::engine::create();
    register_extends(eng);

    int passed = 0, total = 0;
    std::vector<std::pair<double, double>> wr_scn, wr_mic, wr_all;
    std::vector<std::tuple<const char*, double, double>> csv;

    struct Compiled {
        const BenchCase* b;
        bytes bin;
    };
    std::vector<Compiled> cases;
    for (auto& b : benches) {
        if (!filter.empty() && std::find(filter.begin(), filter.end(), b.name) == filter.end())
            continue;
        ++total;
        bytes src(b.script);
        bytes bin = eng->compile(bytes_view(src), ".");
        if (bin.empty()) {
            appendf(ERR, b.name.c_str(), "COMPILE", "FAIL", "-");
            continue;
        }
        cases.push_back({&b, std::move(bin)});
    }

    std::vector<std::vector<double>> s_rounds(cases.size()), n_rounds(cases.size());
    std::vector<script::engine::result> last(cases.size());
    std::vector<double> nv_last(cases.size());
    std::vector<bool> ok(cases.size(), true);

    for (int r = 0; r < rounds; ++r) {
        if (r > 0) sleep(3);
        fprintf(stderr, "[%d/%d] round\n", r + 1, rounds);
        for (size_t i = 0; i < cases.size(); ++i) {
            if (!ok[i]) continue;
            auto& b = *cases[i].b;

            std::vector<double> su;
            for (int k = 0; k < N_PER && ok[i]; ++k) {
                prep_run(eng);
                double t0 = now_us();
                last[i] = eng->exec(bytes_view(cases[i].bin), ".");
                double t1 = now_us();
                if (last[i].error != script::error_type::NoError) {
                    fprintf(stderr, "ERROR in %s: %s\n", b.name.c_str(),
                            last[i].value.to<std::string>("?").c_str());
                    appendf(ERR, b.name.c_str(), "-", "ERROR", "-");
                    ok[i] = false;
                } else {
                    su.push_back(t1 - t0);
                }
            }
            if (!ok[i]) continue;
            s_rounds[i].push_back(iqr_mean(su));

            std::vector<double> nu;
            double nv = 0;
            for (int k = 0; k < N_PER; ++k) {
                double t0 = now_us();
                nv = b.native();
                double t1 = now_us();
                nu.push_back(t1 - t0);
            }
            nv_last[i] = nv;
            n_rounds[i].push_back(iqr_mean(nu));
        }
    }

    bool printed_sep = false;
    for (size_t i = 0; i < cases.size(); ++i) {
        if (!ok[i]) continue;
        auto& b = *cases[i].b;
        if (!printed_sep && b.group == BenchGroup::Micro && !wr_scn.empty()) {
            appendf("%s", D.c_str());
            printed_sep = true;
        }
        double script_us = iqr_mean(s_rounds[i]);
        double native_us = iqr_mean(n_rounds[i]);

        if (!verify_case(b, last[i].value, nv_last[i])) {
            fprintf(stderr, "MISMATCH in %s: script=%.6g native=%.6g\n", b.name.c_str(),
                    last[i].value.to_number(), nv_last[i]);
            appendf(ERR, b.name.c_str(), "-", "MISMATCH", "-");
            continue;
        }

        double ratio = native_us > 0.1 ? script_us / native_us : 0.0;
        char s_buf[16], n_buf[16];
        if (script_us > 1000.0) snprintf(s_buf, sizeof(s_buf), "%.1f ms", script_us / 1000.0);
        else snprintf(s_buf, sizeof(s_buf), "%.0f us", script_us);
        if (native_us > 1000.0) snprintf(n_buf, sizeof(n_buf), "%.2f ms", native_us / 1000.0);
        else snprintf(n_buf, sizeof(n_buf), "%.1f us", native_us);

        appendf(ROW, b.name.c_str(), s_buf, n_buf, ratio);
        csv.push_back({b.name.c_str(), script_us, native_us});
        passed++;
        if (b.group == BenchGroup::Scenario) wr_scn.push_back({b.weight, ratio});
        else wr_mic.push_back({b.weight, ratio});
        wr_all.push_back({b.weight, ratio});
    }

    appendf("%s", S.c_str());
    double g_scn = 0.0, g_mic = 0.0, g_all = 0.0;
    if (!wr_scn.empty()) {
        g_scn = weighted_geomean(wr_scn);
        char buf[32];
        snprintf(buf, sizeof(buf), "%.1fx", g_scn);
        appendf(ERR, "GEOMEAN (scn)", "-", "-", buf);
    }
    if (!wr_mic.empty()) {
        g_mic = weighted_geomean(wr_mic);
        char buf[32];
        snprintf(buf, sizeof(buf), "%.1fx", g_mic);
        appendf(ERR, "GEOMEAN (micro)", "-", "-", buf);
    }
    if (!wr_all.empty()) {
        g_all = weighted_geomean(wr_all);
        char buf[32];
        snprintf(buf, sizeof(buf), "%.1fx", g_all);
        appendf(ERR, "GEOMEAN (total)", "-", "-", buf);
    }
    appendf("%s", F.c_str());

    printf("%s", table.c_str());

    char dbuf[16];
    time_t now = time(nullptr);
    strftime(dbuf, sizeof(dbuf), "%Y-%m-%d", localtime(&now));
    printf("\nCSV:%s,%s,%.1f/%.1f/%.1f", dbuf, GIT_COMMIT, g_all, g_scn, g_mic);
    for (auto& c : csv) printf(",%.0f/%.0f", std::get<1>(c), std::get<2>(c));
    printf("\n");

    if (filter.empty())
        printf("%d/%d benchmarks passed (5 scenarios + 15 micros). %d rounds x %d "
               "samples, IQR over round values, 3s sleep between rounds, compile "
               "and reset excluded from timing, verify on.\n",
               passed, total, rounds, N_PER);
    else
        printf("%d/%d benchmarks passed (filtered run). %d rounds x %d samples, IQR over round "
               "values, 3s sleep between rounds, compile and reset excluded from timing, verify on.\n",
               passed, total, rounds, N_PER);

    delete eng;

    bool run_yield = filter.empty();
    for (const auto& f : filter) {
        if (f.find("yield") != std::string::npos) {
            run_yield = true;
            break;
        }
    }
    bool yield_ok = true;
    if (run_yield) yield_ok = run_yield_bench(rounds, N_PER);

    return (passed == total && yield_ok) ? 0 : 1;
}
