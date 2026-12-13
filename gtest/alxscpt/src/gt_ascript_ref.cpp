/** ****************************************************************
 * \file   gt_ascript_ref.cpp
 * \brief  Reference parameters (&x) and fwrap::is_ref / fwrap::ref tests
 *
 * \author alexis
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************/

#include "ascript.h"
#include <cstdio>
#include <fstream>
#include <gtest/gtest.h>
#include <string>

using namespace alx;
using namespace alx::script;

namespace {

    result run_src(const std::string& _src,
                   void (*_setup)(engine&) = nullptr,
                   const std::string& _home = "") {
        engine* eng = engine::create();
        if (_setup) _setup(*eng);
        bytes b(_src);
        result r = eng->exec(bytes_view(b), _home);
        delete eng;
        return r;
    }

    void ext_bump_ref(fwrap& _fw) {
        variant& v = _fw.ref(0);
        v = variant(v.to<int_64>() + 100);
        _fw.freturn(variant(_fw.is_ref(0)));
    }

    void ext_ref_custom_err(fwrap& _fw) {
        variant& v = _fw.ref(0, "custom ref error");
        v = variant(int_64(999));
        _fw.freturn(v);
    }

    void ext_probe_is_ref(fwrap& _fw) {
        varvec out;
        for (size_t i = 0; i < _fw.size(); ++i) out.push_back(variant(_fw.is_ref(i)));
        _fw.freturn(variant(std::move(out)));
    }

    void ext_oob_is_ref(fwrap& _fw) {
        _fw.freturn(variant(_fw.is_ref(_fw.size())));
    }

    void ext_oob_ref(fwrap& _fw) {
        _fw.freturn(_fw.ref(_fw.size()));
    }

    void ext_op_bracket_write(fwrap& _fw) {
        _fw[0] = variant(int_64(777));
        _fw.freturn(variant(_fw.is_ref(0)));
    }

    void ext_fwrap_call_ref(fwrap& _fw) {
        varvec args;
        args.push_back(variant(int_64(42)));
        _fw.freturn(_fw.call(variant(std::string("inc")), args));
    }

    std::future<result>* g_yield_fut = nullptr;
    engine* g_yield_eng = nullptr;
    void ext_push_yield_ref(fwrap& _fw) {
        varvec args;
        args.push_back(variant(int_64(1)));
        *g_yield_fut = g_yield_eng->yield("inc", args);
        _fw.freturn(variant(int_64(0)));
    }

    void ext_many_args_probe(fwrap& _fw) {
        varvec out;
        out.push_back(variant(_fw.is_ref(0)));
        out.push_back(variant(_fw.is_ref(1)));
        out.push_back(variant(_fw.is_ref(63)));
        out.push_back(variant(_fw.is_ref(64)));
        out.push_back(variant(_fw.is_ref(65)));
        out.push_back(variant(_fw.is_ref(69)));
        _fw.ref(0) = variant(int_64(101));
        _fw.ref(63) = variant(int_64(163));
        _fw.ref(64) = variant(int_64(164));
        _fw.ref(69) = variant(int_64(169));
        _fw.freturn(variant(std::move(out)));
    }

}

// 1. Basic aliasing & mutation
TEST(gt_ascript_ref, BasicIncSwapAndMixedParams) {
    auto r = run_src(
        "def inc(&x) { x += 1; }\n"
        "def swap(&a, &b) { var t = a; a = b; b = t; }\n"
        "def mix(&a, b) { a += b; b = 999; }\n"
        "def incs(&x) { ++x; x++; --x; x--; ++x; }\n"
        "var a = 10; var b = 20; var c = 5;\n"
        "inc(a);\n"
        "swap(a, b);\n"
        "mix(a, c);\n"
        "incs(b);\n"
        "[a, b, c];");
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    const auto& v = r.value.to<varvec>();
    ASSERT_EQ(v.size(), 3u);
    EXPECT_EQ(v[0].to<int_64>(), 25);
    EXPECT_EQ(v[1].to<int_64>(), 12);
    EXPECT_EQ(v[2].to<int_64>(), 5);
}

TEST(gt_ascript_ref, SameVarDoubleAliasTrueAlias) {
    auto r = run_src(
        "def both(&x, &y) {\n"
        "    x = 10;\n"
        "    var seen = y;\n"
        "    y += 5;\n"
        "    return [seen, x, y];\n"
        "}\n"
        "var a = 1;\n"
        "var res = both(a, a);\n"
        "[res[0], res[1], res[2], a];");
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    const auto& v = r.value.to<varvec>();
    ASSERT_EQ(v.size(), 4u);
    EXPECT_EQ(v[0].to<int_64>(), 10);
    EXPECT_EQ(v[1].to<int_64>(), 15);
    EXPECT_EQ(v[2].to<int_64>(), 15);
    EXPECT_EQ(v[3].to<int_64>(), 15);
}

TEST(gt_ascript_ref, MutationPersistsWhenExceptionThrown) {
    auto r = run_src(
        "def boom(&x) { x = 42; throw \"fail\"; x = 99; }\n"
        "var v = 1;\n"
        "try { boom(v); } catch (e) {}\n"
        "v;");
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    EXPECT_EQ(r.value.to<int_64>(), 42);
}

TEST(gt_ascript_ref, ForeachIntoRefParam) {
    auto r = run_src(
        "def last_of(&out, arr) { for (out : arr) {} }\n"
        "var x = 0;\n"
        "last_of(x, [3, 7, 11]);\n"
        "x;");
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    EXPECT_EQ(r.value.to<int_64>(), 11);
}

// 2. Container mutation through reference
TEST(gt_ascript_ref, ContainerMutationAndRemoveThroughRef) {
    auto r = run_src(
        "def mut_vec(&v) {\n"
        "    v[0] = 99;\n"
        "    v[1] += 10;\n"
        "    ++v[2];\n"
        "    remove v[3];\n"
        "}\n"
        "def mut_map(&m) {\n"
        "    m.k = \"ok\";\n"
        "    m[\"n\"] += 5;\n"
        "    remove m.drop;\n"
        "}\n"
        "var v = [1, 2, 3, 4];\n"
        "var m = map{\"k\": \"no\", \"n\": 10, \"drop\": 1};\n"
        "mut_vec(v);\n"
        "mut_map(m);\n"
        "[v, m];");
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    const auto& out = r.value.to<varvec>();
    ASSERT_EQ(out.size(), 2u);
    const auto& v = out[0].to<varvec>();
    const auto& m = out[1].to<varmap>();
    ASSERT_EQ(v.size(), 3u);
    EXPECT_EQ(v[0].to<int_64>(), 99);
    EXPECT_EQ(v[1].to<int_64>(), 12);
    EXPECT_EQ(v[2].to<int_64>(), 4);
    ASSERT_EQ(m.size(), 2u);
    EXPECT_EQ(m.value("k").to<std::string>(), "ok");
    EXPECT_EQ(m.value("n").to<int_64>(), 15);
}

// 3. Multi-level forwarding, scopes, closures, eval, ^x, top-level growth, recursion/TCO
TEST(gt_ascript_ref, ThreeLevelForwardingToNative) {
    auto r = run_src(
        "def g(&y) { return $bump(y); }\n"
        "def f(&x) { x += 1; return g(x); }\n"
        "var a = 5;\n"
        "var ok = f(a);\n"
        "[ok, a];",
        [](engine& _e) { _e.set_extend("bump", ext_bump_ref); });
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    const auto& v = r.value.to<varvec>();
    EXPECT_TRUE(v[0].to<bool>());
    EXPECT_EQ(v[1].to<int_64>(), 106);
}

TEST(gt_ascript_ref, ClosureUpvalEvalAndActOnRefParam) {
    auto r = run_src(
        "def outer(&x) {\n"
        "    def inner() { x += 10; ^x += 2; }\n"
        "    inner();\n"
        "    eval(\"x += 3;\");\n"
        "}\n"
        "var a = 1;\n"
        "outer(a);\n"
        "a;");
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    EXPECT_EQ(r.value.to<int_64>(), 16);
}

TEST(gt_ascript_ref, TopLevelStoreGrowthNoUAF) {
    std::string src =
        "var target = 1;\n"
        "def grow(&x) {\n"
        "    x = 10;\n"
        "    eval(\"";
    for (int i = 0; i < 128; ++i) {
        src += "var g_" + std::to_string(i) + " = " + std::to_string(i) + ";";
    }
    src += "\");\n"
           "    x += 5;\n"
           "}\n"
           "grow(target);\n"
           "target;\n";
    auto r = run_src(src);
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    EXPECT_EQ(r.value.to<int_64>(), 15);
}

TEST(gt_ascript_ref, RecursionAndTailPositionWithRefAndTcoSwap) {
    auto r = run_src(
        "def countdown(n, &acc) {\n"
        "    if (n <= 0) return acc;\n"
        "    acc += n;\n"
        "    return countdown(n - 1, acc);\n"
        "}\n"
        "def tco_swap(n, a, b) {\n"
        "    if (n <= 0) return [a, b];\n"
        "    return tco_swap(n - 1, b, a);\n"
        "}\n"
        "var total = 0;\n"
        "var c = countdown(10, total);\n"
        "var s = tco_swap(5, 1, 2);\n"
        "[c, total, s[0], s[1]];");
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    const auto& v = r.value.to<varvec>();
    EXPECT_EQ(v[0].to<int_64>(), 55);
    EXPECT_EQ(v[1].to<int_64>(), 55);
    EXPECT_EQ(v[2].to<int_64>(), 2);
    EXPECT_EQ(v[3].to<int_64>(), 1);
}

TEST(gt_ascript_ref, IndirectAndDotCallWithRef) {
    auto r = run_src(
        "def inc(&x) { x += 7; }\n"
        "var a = 1;\n"
        "@\"inc\"(a);\n"
        ".inc(a);\n"
        "a;");
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    EXPECT_EQ(r.value.to<int_64>(), 15);
}

// 4. Rvalue rejections (all ArgError)
TEST(gt_ascript_ref, RvalueRejectionsThrowArgError) {
    const char* cases[] = {
        "def f(&x) { x = 1; } f(1);",
        "def f(&x) { x = 1; } var a = 1; f(a + 1);",
        "def g() { return 1; } def f(&x) { x = 1; } f(g());",
        "def f(&x) { x = 1; } var v = [1, 2]; f(v[0]);",
        "def f(&x) { x = 1; } var m = map{\"k\": 1}; f(m.k);",
        "def f(&x) { x = 1; } var m = map{\"k\": 1}; f(m[\"k\"]);",
        "def f(&x) { x = 1; } var arr = [1]; f(arr[]);",
        "def f(&x) { x = 1; } var m = map{\"x\": 1}; f(m[]);",
    };
    for (const char* code : cases) {
        auto r = run_src(code);
        EXPECT_EQ(r.error, error_type::ArgError) << "code: " << code << " msg: "
                                                 << r.value.to<std::string>("");
    }
}

TEST(gt_ascript_ref, CrossModulePathRejectedForRef) {
    std::string sub_path = "alx_gt_ref_sub.axc";
    {
        std::ofstream ofs(sub_path);
        ofs << "var x = 10;\ndef inc(&v) { v += 1; }\n";
    }
    auto r1 = run_src(
        "import \"" + sub_path + "\" as sub;\n"
                                 "def f(&a) { a = 2; }\n"
                                 "f(sub.x);");
    EXPECT_EQ(r1.error, error_type::ArgError) << r1.value.to<std::string>("");

    // Calling imported def with a local bare variable is allowed
    auto r2 = run_src(
        "import \"" + sub_path + "\" as sub;\n"
                                 "var local_v = 5;\n"
                                 "sub.inc(local_v);\n"
                                 "local_v;");
    ASSERT_EQ(r2.error, error_type::NoError) << r2.value.to<std::string>("");
    EXPECT_EQ(r2.value.to<int_64>(), 6);

    std::remove(sub_path.c_str());
}

TEST(gt_ascript_ref, HostCallFwrapCallAndYieldRejectRefParam) {
    engine* eng = engine::create();
    eng->set_extend("call_inc", ext_fwrap_call_ref);
    bytes src("def inc(&x) { x += 1; } 0;");
    auto init_r = eng->exec(bytes_view(src), "");
    ASSERT_EQ(init_r.error, error_type::NoError);

    // engine::call
    varvec args;
    args.push_back(variant(int_64(1)));
    auto r_call = eng->call("inc", args);
    EXPECT_EQ(r_call.error, error_type::ArgError) << r_call.value.to<std::string>("");

    // fwrap::call
    bytes src2("$call_inc();");
    auto r_fw = eng->exec(bytes_view(src2), "");
    EXPECT_EQ(r_fw.error, error_type::ArgError) << r_fw.value.to<std::string>("");

    // engine::yield (enqueued during an active exec, then serviced by yield())
    std::future<result> fut;
    g_yield_fut = &fut;
    g_yield_eng = eng;
    eng->set_extend("push_yield", ext_push_yield_ref);
    bytes src3("$push_yield(); yield(50, 1);");
    auto r_exec = eng->exec(bytes_view(src3), "");
    ASSERT_EQ(r_exec.error, error_type::NoError) << r_exec.value.to<std::string>("");
    auto r_yield = fut.get();
    EXPECT_EQ(r_yield.error, error_type::ArgError) << r_yield.value.to<std::string>("");
    g_yield_fut = nullptr;
    g_yield_eng = nullptr;

    delete eng;
}

TEST(gt_ascript_ref, FunctionNameRejectedForRefParam) {
    auto r1 = run_src("def g() {} def f(&x) { x = 1; } f(g);");
    EXPECT_EQ(r1.error, error_type::TypeError) << r1.value.to<std::string>("");

    auto r2 = run_src("def g() {} def f(x) { return x; } .f(g);");
    EXPECT_EQ(r2.error, error_type::TypeError) << r2.value.to<std::string>("");

    auto r3 = run_src("def g() {} def f(x) { return x; } @\"f\"(g);");
    EXPECT_EQ(r3.error, error_type::TypeError) << r3.value.to<std::string>("");
}

// 5. Syntax, formatting, and .axp round-trip
TEST(gt_ascript_ref, SyntaxErrorsAndRemoveRefParam) {
    auto r1 = run_src("def f(&x = 1) { return x; }");
    EXPECT_EQ(r1.error, error_type::ParseError);

    auto r2 = run_src("var a = 1; var &r = a;");
    EXPECT_EQ(r2.error, error_type::ParseError);

    auto r3 = run_src("def f(&x) { remove x; } var a = 1; f(a);");
    EXPECT_EQ(r3.error, error_type::TypeError);
}

TEST(gt_ascript_ref, PrtfmtKeepsRefAmpersandTight) {
    bytes src("def f(&a, &b, c) { return a & b; }");
    bytes fmt = engine::prtfmt(bytes_view(src));
    std::string s(reinterpret_cast<const char*>(fmt.data()), static_cast<size_t>(fmt.size()));
    EXPECT_NE(s.find("def f(&a, &b, c)"), std::string::npos) << s;
    EXPECT_NE(s.find("return a & b;"), std::string::npos) << s;
}

TEST(gt_ascript_ref, AxpRoundTripPreservesRefParams) {
    bytes src(
        "def inc(&x) { x += 5; }\n"
        "var a = 10;\n"
        "inc(a);\n"
        "a;");
    for (compile_target tgt : {compile_target::bc, compile_target::ast, compile_target::both}) {
        engine* ce = engine::create();
        compile_options opt;
        opt.target = tgt;
        bytes bin = ce->compile(bytes_view(src), "", opt);
        delete ce;
        ASSERT_FALSE(bin.empty());

        engine* re = engine::create();
        auto r = re->exec(bytes_view(bin), "");
        delete re;
        ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
        EXPECT_EQ(r.value.to<int_64>(), 15);
    }
}

// 6. fwrap::is_ref & fwrap::ref
TEST(gt_ascript_ref, FwrapIsRefAndRefBehavior) {
    auto setup = [](engine& _e) {
        _e.set_extend("probe", ext_probe_is_ref);
        _e.set_extend("bump", ext_bump_ref);
        _e.set_extend("custom", ext_ref_custom_err);
        _e.set_extend("oob_is", ext_oob_is_ref);
        _e.set_extend("oob_ref", ext_oob_ref);
        _e.set_extend("op_w", ext_op_bracket_write);
    };

    // Mixed bare var, literal, expr, container elem, spread
    auto r1 = run_src(
        "var a = 1; var v = [2, 3]; var m = map{\"k\": 4};\n"
        "$probe(a, 10, a + 1, v[0], m.k, v[]);",
        setup);
    ASSERT_EQ(r1.error, error_type::NoError) << r1.value.to<std::string>("");
    const auto& flags = r1.value.to<varvec>();
    ASSERT_EQ(flags.size(), 6u);
    EXPECT_TRUE(flags[0].to<bool>());
    EXPECT_FALSE(flags[1].to<bool>());
    EXPECT_FALSE(flags[2].to<bool>());
    EXPECT_FALSE(flags[3].to<bool>());
    EXPECT_FALSE(flags[4].to<bool>());
    EXPECT_FALSE(flags[5].to<bool>());

    // ref(0) on rvalue throws ArgError with default message
    auto r2 = run_src("$bump(123);", setup);
    EXPECT_EQ(r2.error, error_type::ArgError);
    EXPECT_NE(r2.value.to<std::string>().find("variable reference"), std::string::npos);

    // ref(0, "custom") throws ArgError with custom message
    auto r3 = run_src("$custom(1 + 2);", setup);
    EXPECT_EQ(r3.error, error_type::ArgError);
    EXPECT_NE(r3.value.to<std::string>().find("custom ref error"), std::string::npos);

    // operator[] still works on rvalues without throwing
    auto r4 = run_src("var a = 1; var f1 = $op_w(a); var f2 = $op_w(123); [f1, f2, a];", setup);
    ASSERT_EQ(r4.error, error_type::NoError) << r4.value.to<std::string>("");
    const auto& v4 = r4.value.to<varvec>();
    EXPECT_TRUE(v4[0].to<bool>());
    EXPECT_FALSE(v4[1].to<bool>());
    EXPECT_EQ(v4[2].to<int_64>(), 777);

    // Out-of-range throws IndexError
    auto r5 = run_src("$oob_is(1);", setup);
    EXPECT_EQ(r5.error, error_type::IndexError);
    auto r6 = run_src("$oob_ref(1);", setup);
    EXPECT_EQ(r6.error, error_type::IndexError);
}

TEST(gt_ascript_ref, FwrapOver64ArgsRefMaskFallback) {
    std::string src = "var v0 = 0; var v63 = 0; var v64 = 0; var v69 = 0;\nvar res = $many(";
    for (int i = 0; i < 70; ++i) {
        if (i > 0) src += ", ";
        if (i == 0) src += "v0";
        else if (i == 63) src += "v63";
        else if (i == 64) src += "v64";
        else if (i == 69) src += "v69";
        else src += std::to_string(i);
    }
    src += ");\n[res[0], res[1], res[2], res[3], res[4], res[5], v0, v63, v64, v69];";

    auto r = run_src(src, [](engine& _e) { _e.set_extend("many", ext_many_args_probe); });
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    const auto& out = r.value.to<varvec>();
    ASSERT_EQ(out.size(), 10u);
    EXPECT_TRUE(out[0].to<bool>());
    EXPECT_FALSE(out[1].to<bool>());
    EXPECT_TRUE(out[2].to<bool>());
    EXPECT_TRUE(out[3].to<bool>());
    EXPECT_FALSE(out[4].to<bool>());
    EXPECT_TRUE(out[5].to<bool>());
    EXPECT_EQ(out[6].to<int_64>(), 101);
    EXPECT_EQ(out[7].to<int_64>(), 163);
    EXPECT_EQ(out[8].to<int_64>(), 164);
    EXPECT_EQ(out[9].to<int_64>(), 169);
}

TEST(gt_ascript_ref, TcallFallbackReturnsInControlFlowAndShadow) {
    auto r = run_src(
        "def fwhile(n, &x) {\n"
        "    if (n <= 0) { return 0; }\n"
        "    while (true) { return fwhile(n - 1, x); }\n"
        "    return 999;\n"
        "}\n"
        "def fif(n, &x) {\n"
        "    if (n > 0) { return fif(n - 1, x); }\n"
        "    return n;\n"
        "}\n"
        "def fshadow(n) {\n"
        "    def fshadow(k) { return k + 100; }\n"
        "    if (n > 0) { return fshadow(n); }\n"
        "    return -1;\n"
        "}\n"
        "var x = 1;\n"
        "[fwhile(2, x), fif(2, x), fshadow(5)];");
    ASSERT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
    const auto& v = r.value.to<varvec>();
    ASSERT_EQ(v.size(), 3u);
    EXPECT_EQ(v[0].to<int_64>(), 0);
    EXPECT_EQ(v[1].to<int_64>(), 0);
    EXPECT_EQ(v[2].to<int_64>(), 105);
}
