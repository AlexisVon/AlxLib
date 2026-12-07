/** ****************************************************************
 * \file   gt_ascript_vm.cpp
 * \brief  M2 Emitter + Core VM differential tests against walker
 *
 * \author alexis
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************/

#include "ascript.h"
#include "ascript_bc.h"
#include "ascript_compile.h"
#include "ascript_emit.h"
#include "ascript_lex.h"
#include "ascript_modmng.h"
#include "ascript_parse.h"
#include "ascript_utils.h"
#include "ascript_vm.h"
#include "ascript_rt.h"
#include "avarsolid.h"
#include <cstdio>
#include <fstream>
#include <gtest/gtest.h>

using namespace alx;
using namespace alx::script;

namespace {

    struct run_outcome {
        bool threw = false;
        error_type err = error_type::NoError;
        variant val;
    };

    varvec parse_script(const char* _src, bool _debug = false) {
        bytes b(_src);
        token_list tl;
        tl.tokenize(bytes_view(b));
        parser p(tl, nullptr, "", {}, 1024, nullptr, nullptr, nullptr, std::string(), 0, _debug);
        varvec ast = p.parse();
        EXPECT_FALSE(p.has_error()) << "Parse failed for: " << _src;
        return ast;
    }

    run_outcome run_walker(const char* _src, const engine_config& _cfg) {
        engine* eng = engine::create(_cfg);
        bytes b(_src);
        auto res = eng->exec(bytes_view(b), "");
        delete eng;
        run_outcome out;
        if (res.error != error_type::NoError) {
            out.threw = true;
            out.err = res.error;
        }
        out.val = std::move(res.value);
        return out;
    }

    run_outcome run_vm(const varvec& _ast, const engine_config& _cfg) {
        bc_module mod;
        emit_error eerr;
        EXPECT_TRUE(emit_module(_ast, mod, &eerr)) << eerr.message;

        // Round-trip through binary codec to verify emitted modules always serialize cleanly
        bytes bin;
        EXPECT_TRUE(bc_encode(mod, bin));
        bc_module decoded;
        EXPECT_TRUE(bc_decode(bytes_view(bin), decoded));

        walker w(_cfg);
        w.state.root = &w.m_root;
        w.state.root_entity = &w.m_root;
        w.state.current = &w.m_root;
        run_outcome out;
        try {
            out.val = vm_exec(w, decoded);
        } catch (const script_exception& e) {
            out.threw = true;
            out.err = e.type;
            out.val = variant(e.info);
        }
        return out;
    }

    void expect_same(const char* _src, const engine_config& _cfg = engine_config()) {
        varvec ast = parse_script(_src, _cfg.debug_enable);
        run_outcome w_res = run_walker(_src, _cfg);
        run_outcome v_res = run_vm(ast, _cfg);
        ASSERT_EQ(v_res.threw, w_res.threw) << "src: " << _src;
        if (w_res.threw) {
            EXPECT_EQ(v_res.err, w_res.err) << "src: " << _src;
        } else {
            EXPECT_TRUE(eq_cmp(v_res.val, w_res.val))
                << "src: " << _src
                << "\n  walker=" << variant_to_display(w_res.val)
                << "\n  vm    =" << variant_to_display(v_res.val);
        }
    }

}

TEST(gt_ascript_vm, ArithmeticBitwiseAndUnary) {
    expect_same("1 + 2 * 3 - 4 / 2 + 10 % 3;");
    expect_same("1.5 + 2 * 3.5 - 4.0 / 2;");
    expect_same("-(10 + 5) + +7;");
    expect_same("(0xF0 & 0x3C) | (0x03 ^ 0x05);");
    expect_same("~0 + (1 << 10) + (1024 >> 3);");
    expect_same("\"hello \" + \"world\";");
    expect_same("vec[1, 2] + vec[3, 4];");
    expect_same("map{\"a\": 1} + map{\"b\": 2};");
    expect_same("10 / 0;");
    expect_same("10 % 0;");

    engine_config ovf;
    ovf.overflow_check = true;
    expect_same("9223372036854775807 + 1;", ovf);
    expect_same("-9223372036854775807 - 2;", ovf);
    expect_same("1 << 64;", ovf);
}

TEST(gt_ascript_vm, ComparisonsLogicTernaryComma) {
    expect_same("1 < 2 && 2 <= 2 && 3 > 2 && 3 >= 3 && 4 == 4 && 4 != 5;");
    expect_same("\"abc\" < \"abd\" && \"abc\" == \"abc\";");
    expect_same("!false && !0 && !(!true);");

    // Short-circuit must skip RHS side effect
    expect_same("var x = 0; var r = false && ((x = 1) > 0); vec[r, x];");
    expect_same("var x = 0; var r = true || ((x = 1) > 0); vec[r, x];");

    expect_same("var a = 5; a > 3 ? a * 2 : a * 3;");
    expect_same("var a = 1; (a = 2, a = a + 3, a * 10);");
}

TEST(gt_ascript_vm, VariablesScopesIncDecAndCompoundAssign) {
    expect_same("var a = 10, b = 20; { var a = 1; b = b + a; } a + b;");
    expect_same("var x = 5; var a = ++x; var b = x++; var c = --x; var d = x--; vec[a, b, c, d, x];");
    expect_same(
        "var x = 10; x += 5; x -= 3; x *= 2; x /= 4; x %= 5; "
        "x = 3; x <<= 4; x >>= 1; x &= 0x1F; x |= 0x04; x ^= 0x01; x;");
    expect_same("var s = \"ab\"; s += \"cd\"; s;");
    expect_same("var v = vec[1]; v += vec[2, 3]; v;");
    expect_same("var x = 42; var k = \"x\"; @k;");
    expect_same("var m = map{\"a\": 1, \"b\": 2}; var r1 = remove m.a; var r2 = remove m.a; vec[r1, r2, m.b];");
    expect_same("var x = 42; remove x;"); // removing a variable throws TypeError
}

TEST(gt_ascript_vm, LoopsAndScopeProtection) {
    // while with per-iteration local var reset
    expect_same(
        "var s = 0, i = 0; "
        "while (i < 10) { var t = i * 2; s += t; i++; } "
        "s;");

    // for loop with continue, break, nested blocks & scope balancing
    expect_same(
        "var s = 0; "
        "for (var i = 0; i < 20; i++) { "
        "  { var tmp = i; if (tmp % 2 == 0) continue; } "
        "  { if (i > 11) break; s += i; } "
        "} "
        "s;");

    // remove on loop header variable throws TypeError
    expect_same("for (var i = 0; i < 2; i++) { remove i; }");

    // foreach over vec, lst, map
    expect_same("var s = 0; for (var x : vec[1, 2, 3, 4]) { var d = x * 2; s += d; } s;");
    expect_same("var s = 0; for (var x : lst(10, 20, 30)) { s += x; } s;");
    expect_same(
        "var s = \"\"; "
        "for (var kv : map{\"a\": 1, \"b\": 2}) { s += kv[\"key\"] + string(kv[\"value\"]); } "
        "s;");
    // foreach on non-container throws TypeError
    expect_same("for (var x : 123) { x; }");
    // remove on foreach variable throws TypeError
    expect_same("for (var x : vec[1]) { remove x; }");
}

TEST(gt_ascript_vm, SwitchAndNestedBreak) {
    expect_same(
        "var out = 0; "
        "for (var i = 0; i < 4; i++) { "
        "  switch (i) { "
        "    case 0: out += 1; break; "
        "    case 1: out += 10; "
        "    case 2: out += 100; break; "
        "    default: out += 1000; "
        "  } "
        "} "
        "out;");
}

TEST(gt_ascript_vm, ContainersIndexSliceAndCasts) {
    expect_same("var v = vec[10, 20, 30]; v[1] = 99; v[-1] + v[1];");
    expect_same("var v = vec[7:4]; v;");
    expect_same("var v = vec[1, 2:4]; v;");
    expect_same("var l = lst[3:3]; l[1];");
    expect_same("var m = map{\"a\": vec[1, 2, 3]}; m[\"a\"][2] = 77; m[\"a\"][2];");
    expect_same("var v = vec[0, 1, 2, 3, 4, 5]; v[1, 5, 2];");
    expect_same("var v = vec[0, 1, 2, 3, 4]; v[1, 3] = vec[8, 9]; v;");
    expect_same("var s = \"abcdef\"; s[4, 1, -1];");
    expect_same("var b = bytes(\"abc\"); b[1] = 66; string(b);");
    expect_same(
        "vec[int(\"42\"), float(\"3.5\"), bool(1), string(255, 16), "
        "string(3.14159, 2), string(\"{0}:{1}\", \"k\", 9), type(vec[])];");
}

TEST(gt_ascript_vm, DebugLineTableAndInterruptCheckpoint) {
    const char* src = "var a = 1;\nvar b = 2;\nvar c = a + b;\nc;";
    varvec ast = parse_script(src, true);
    bc_module mod;
    ASSERT_TRUE(emit_module(ast, mod));
    ASSERT_FALSE(mod.protos[0].lines.empty());
    src_pos sp;
    ASSERT_TRUE(mod.protos[0].find_line(mod.protos[0].lines.back().pc, sp));
    EXPECT_GE(sp.row, 3u);

    // Infinite loop must stop promptly via checkpoint() hook rejection
    varvec loop_ast = parse_script("var i = 0; while (true) { i++; }");
    bc_module loop_mod;
    ASSERT_TRUE(emit_module(loop_ast, loop_mod));

    engine_config cfg;
    cfg.hook_interval = 10;
    cfg.hook_fn_ptr = [](hook_info& _hi) -> bool {
        if (_hi.desc) *_hi.desc = "stopped";
        return false;
    };
    walker w(cfg);
    w.state.root = &w.m_root;
    w.state.root_entity = &w.m_root;
    w.state.current = &w.m_root;
    vm_exec(w, loop_mod);
    EXPECT_TRUE(w.m_interrupted.load());
}

TEST(gt_ascript_vm, FunctionsRecursionAndDefaults) {
    expect_same("def add(a, b) { return a + b; } add(17, 25);");
    expect_same("def implicit_ret(x) { var y = x * 3; y + 1; } implicit_ret(10);");
    expect_same(
        "def fib(n) { if (n < 2) return n; return fib(n - 1) + fib(n - 2); } "
        "fib(15);");
    // Default parameters referencing earlier params + dynamic expression
    expect_same(
        "var base = 100; "
        "def f(a, b = a + 5, c = base + b) { return vec[a, b, c]; } "
        "vec[f(1), f(1, 20), f(1, 20, 30)];");
    // Spread operator
    expect_same(
        "def sum3(a, b, c) { return a + b + c; } "
        "var arr = vec[20, 30]; sum3(10, arr[]);");
    // Arg count errors
    expect_same("def f(a, b) { return a + b; } f(1);");
    expect_same("def f(a, b) { return a + b; } f(1, 2, 3);");
    // Nested def
    expect_same(
        "def outer(x) { "
        "  def inner(y) { return y * 2; } "
        "  return inner(x) + 1; "
        "} "
        "outer(21);");
}

TEST(gt_ascript_vm, TailCallOptimization) {
    // 100,000-deep tail recursion must succeed without stack overflow
    expect_same(
        "def sum_tco(n, acc) { "
        "  if (n <= 0) return acc; "
        "  return sum_tco(n - 1, acc + n); "
        "} "
        "sum_tco(100000, 0);");

    // TCO from inside a nested block scope
    expect_same(
        "def countdown(n, acc) { "
        "  if (n <= 0) return acc; "
        "  { var step = 1; return countdown(n - step, acc + 1); } "
        "} "
        "countdown(5000, 0);");
}

TEST(gt_ascript_vm, ExtendDefineFwrapCallbackAndIndirectCall) {
    script_map_readmore<std::string, native_func> exts;
    script_map_readmore<std::string, variant> defs;
    defs["PI_INT"] = variant(int_64(314));
    // Native that mutates a bare variable argument in place
    exts["bump"] = [](fwrap& _fw) {
        int_64 v = _fw[0].to<int_64>() + _fw[1].to<int_64>();
        _fw[0] = variant(v);
        _fw.freturn(variant(v));
    };
    // Native that calls back into a bytecode def via fwrap::call
    exts["apply"] = [](fwrap& _fw) {
        variant fn = _fw[0];
        varvec args;
        args.push_back(_fw[1]);
        _fw.freturn(_fw.call(fn, args));
    };

    const char* src =
        "def triple(x) { return x * 3; } "
        "var v = 10; "
        "var r1 = $bump(v, 5); "
        "var r2 = $apply(\"triple\", v); "
        "var fn = \"triple\"; "
        "var r3 = @fn(7); "
        "var r4 = @\"$bump\"(v, 2); "
        "vec[v, r1, r2, r3, r4, $PI_INT];";

    bytes b(src);
    token_list tl;
    tl.tokenize(bytes_view(b));
    parser p(tl, nullptr, "", {}, 1024, &exts, &defs);
    varvec ast = p.parse();
    ASSERT_FALSE(p.has_error());

    bc_module mod;
    emit_error eerr;
    ASSERT_TRUE(emit_module(ast, mod, &eerr)) << eerr.message;

    engine_config cfg;
    walker w(cfg);
    w.state.root = &w.m_root;
    w.state.root_entity = &w.m_root;
    w.state.current = &w.m_root;
    w.m_extends = &exts;
    w.m_defines = &defs;

    variant out = vm_exec(w, mod);
    ASSERT_TRUE(out.is_vec());
    const varvec& vec = out.to<varvec>();
    ASSERT_EQ(vec.size(), 6u);
    EXPECT_EQ(vec[0].to<int_64>(), 17);
    EXPECT_EQ(vec[1].to<int_64>(), 15);
    EXPECT_EQ(vec[2].to<int_64>(), 45);
    EXPECT_EQ(vec[3].to<int_64>(), 21);
    EXPECT_EQ(vec[4].to<int_64>(), 17);
    EXPECT_EQ(vec[5].to<int_64>(), 314);
}

TEST(gt_ascript_vm, DotChainAndModuleImport) {
    // Container dot access & length
    expect_same("var m = map{\"x\": 10, \"y\": 20}; m.x + m.y;");
    expect_same("var v = vec[1, 2, 3, 4]; v[null];");

    // Cross-module import + dot call via mod_mng
    const std::string mod_path = "/tmp/alx_vm_m3_sub.axc";
    {
        std::ofstream ofs(mod_path);
        ASSERT_TRUE(ofs.good());
        ofs << "var base = 100;\n"
            << "def add_base(x) { return base + x; }\n";
    }

    const std::string main_src =
        "import \"" + mod_path + "\" as sub; "
                                 "var r1 = sub.add_base(23); "
                                 "sub.base = 200; "
                                 "var r2 = sub.add_base(23); "
                                 "vec[r1, r2];";

    varvec ast = parse_script(main_src.c_str());
    bc_module mod;
    emit_error eerr;
    ASSERT_TRUE(emit_module(ast, mod, &eerr)) << eerr.message;

    engine_config cfg;
    mod_mng mgr;
    walker w(cfg);
    w.mgr = &mgr;
    w.state.root = &w.m_root;
    w.state.root_entity = &w.m_root;
    w.state.current = &w.m_root;
    w.state.m_search_paths = &cfg.search_paths;

    variant out = vm_exec(w, mod);
    std::remove(mod_path.c_str());
    ASSERT_TRUE(out.is_vec());
    EXPECT_EQ(out.to<varvec>()[0].to<int_64>(), 123);
    EXPECT_EQ(out.to<varvec>()[1].to<int_64>(), 223);
}

TEST(gt_ascript_vm, LegacyAstAxpCompatibility) {
    // Build a legacy AST-only .axp via make_compile_binary and execute it on the VM engine
    varvec ast = parse_script(
        "def fact(n, acc = 1) { if (n <= 1) return acc; return fact(n - 1, acc * n); } "
        "fact(10);");
    compile_result r;
    bytes legacy_axp = make_compile_binary("legacy.axc", ast, "leg", 1, r, true);
    ASSERT_FALSE(legacy_axp.empty());

    varmap outer;
    ASSERT_TRUE(varsolid::to_varmap(bytes_view(legacy_axp), outer));
    EXPECT_TRUE(outer.contain("ast"));
    EXPECT_FALSE(outer.contain("bc"));

    engine* eng = engine::create();
    eng->set_etype("leg");
    eng->set_vtype(1);
    auto res = eng->exec(bytes_view(legacy_axp), "");
    ASSERT_EQ(res.error, error_type::NoError) << res.value.to<std::string>();
    EXPECT_EQ(res.value.to<int_64>(), 3628800);
    delete eng;
}

TEST(gt_ascript_vm, CleanFuncFlagAndDisqualifiers) {
    const char* src =
        "def clean_fn(a, b) { var c = a + b; for (var i = 0; i < 3; ++i) { c += i; } return c; }\n"
        "def refl_fn(x) { var k = \"x\"; return @k; }\n"
        "def del_fn(x) { var m = map{\"a\": x}; remove m.a; return x; }\n"
        "def eval_fn(x) { return eval(\"x + 1;\"); }\n"
        "def nested_fn(x) { def inner() { return x; } return inner(); }\n"
        "clean_fn(10, 20);\n";
    varvec ast = parse_script(src);
    bc_module mod;
    emit_error eerr;
    ASSERT_TRUE(emit_module(ast, mod, &eerr)) << eerr.message;
    ASSERT_GE(mod.protos.size(), size_t(6));
    EXPECT_EQ(mod.protos[0].flags & BCF_CLEAN, 0u);
    EXPECT_NE(mod.protos[1].flags & BCF_CLEAN, 0u);
    EXPECT_NE(mod.protos[2].flags & BCF_CLEAN, 0u); // @k iload supported in register frame
    EXPECT_NE(mod.protos[3].flags & BCF_CLEAN, 0u); // delete supported in register frame
    EXPECT_NE(mod.protos[4].flags & BCF_CLEAN, 0u); // eval supported in register frame
    EXPECT_NE(mod.protos[5].flags & BCF_CLEAN, 0u); // nested def supported in register frame
    EXPECT_EQ(mod.protos[1].locals.size(), size_t(4)); // a, b, c, i
}

TEST(gt_ascript_vm, CleanFuncShadowingDefaultsTco) {
    const char* src =
        "def shadow_test(x, y = 10) {\n"
        "  var s = x + y;\n"
        "  { var s = s * 2; y += s; }\n"
        "  var v = [1, 2, 3];\n"
        "  v[1] = s;\n"
        "  return y + v[1];\n"
        "}\n"
        "def sum_tco(n, acc = 0) {\n"
        "  if (n <= 0) return acc;\n"
        "  return sum_tco(n - 1, acc + n);\n"
        "}\n"
        "vec[shadow_test(5), sum_tco(5000)];\n";
    engine* eng = engine::create();
    auto res = eng->exec(bytes_view(bytes(src)), "");
    ASSERT_EQ(res.error, error_type::NoError) << res.value.to<std::string>();
    ASSERT_TRUE(res.value.is<varvec>());
    EXPECT_EQ(res.value.to<varvec>()[0].to<int_64>(), 55); // (10 + 30) + 15
    EXPECT_EQ(res.value.to<varvec>()[1].to<int_64>(), 12502500); // 5000 * 5001 / 2
    delete eng;
}

TEST(gt_ascript_vm, CleanFuncDebugHookLocals) {
    struct probe_ctx {
        bool saw_clean = false;
        int_64 seen_acc = -1;
    };
    auto hook = [](hook_info& _info) -> bool {
        auto* ctx = static_cast<probe_ctx*>(_info.hkdt);
        if (_info.type != hook_event::trap) return true;
        uint_64 n = _info.wkfm_size();
        for (uint_64 i = 0; i < n; ++i) {
            if (_info.wkfm_func(i) == "work") {
                ctx->saw_clean = true;
                const variant* vp = _info.wkfm_data_cptr(i, "acc");
                if (vp && vp->is<int_64>()) ctx->seen_acc = vp->to<int_64>();
            }
        }
        return true;
    };
    const char* src =
        "def work(n) {\n"
        "  var acc = n * 2;\n"
        "  trap();\n"
        "  return acc;\n"
        "}\n"
        "work(21);\n";
    engine* eng = engine::create();
    probe_ctx ctx;
    eng->set_hook(hook, &ctx, 0);
    auto res = eng->exec(bytes_view(bytes(src)), "");
    eng->set_hook(nullptr, nullptr, 0);
    ASSERT_EQ(res.error, error_type::NoError);
    EXPECT_EQ(res.value.to<int_64>(), 42);
    EXPECT_TRUE(ctx.saw_clean);
    EXPECT_EQ(ctx.seen_acc, 42);
    delete eng;
}

TEST(gt_ascript_vm, SingleTrack_PagedStackPinAndReclaim) {
    vm_reg_stack stk;
    vm_reg_mark m0 = stk.mark();
    variant* p0 = stk.alloc(200);
    ASSERT_NE(p0, nullptr);
    p0[0] = variant(int_64(111));
    EXPECT_EQ(stk.pages.size(), size_t(1));

    // Push 5 more frames (200 slots each) to force 6 pages total
    std::vector<vm_reg_mark> marks;
    for (int i = 0; i < 5; ++i) {
        marks.push_back(stk.mark());
        variant* pi = stk.alloc(200);
        pi[0] = variant(int_64(200 + i));
    }
    EXPECT_EQ(stk.pages.size(), size_t(6));
    // Original pointer in page 0 remains valid and intact across multi-page growth
    EXPECT_EQ(p0[0].to<int_64>(), 111);

    // Pin the last page (page 5) before rewinding back to page 0: it must stay allocated
    stk.pin_page(5);
    stk.rewind(marks[0]);
    EXPECT_EQ(stk.pages.size(), size_t(6));
    EXPECT_EQ(p0[0].to<int_64>(), 111);

    // Unpin page 5 and rewind to m0 via trim_idle: shrinks back to page 0
    stk.unpin_page(5);
    stk.rewind(m0);
    stk.trim_idle();
    EXPECT_EQ(stk.pages.size(), size_t(1));
}

TEST(gt_ascript_vm, SingleTrack_StablePointerAcrossMultiPageReentry) {
    engine* eng = engine::create();
    eng->set_extend("deep_mutate", [](fwrap& _fw) {
        variant* slot = &_fw[0];
        ASSERT_TRUE(slot->is<int_64>());
        int_64 before = slot->to<int_64>();
        // Re-enter script with 80-frame recursion (~10+ 4KB pages) while holding slot pointer
        varvec args;
        args.push_back(variant(int_64(80)));
        variant r = _fw.call("deep_rec", args);
        EXPECT_EQ(r.to<int_64>(), 80);
        // Write back through the original register pointer after multi-page growth/rewind
        *slot = variant(before + r.to<int_64>());
        _fw.freturn(variant(slot->to<int_64>()));
    });
    const char* src =
        "def deep_rec(n) {\n"
        "  var a = n; var b = n + 1; var c = n + 2; var d = n + 3;\n"
        "  if (n <= 0) { return 0; }\n"
        "  return 1 + deep_rec(n - 1);\n"
        "}\n"
        "def caller() {\n"
        "  var x = 100;\n"
        "  var r = $deep_mutate(x);\n"
        "  return x * 1000 + r;\n"
        "}\n"
        "caller();\n";
    auto res = eng->exec(bytes_view(bytes(src)), "");
    ASSERT_EQ(res.error, error_type::NoError);
    EXPECT_EQ(res.value.to<int_64>(), 180180);
    delete eng;
}

TEST(gt_ascript_vm, SingleTrack_TryCatchForeachAndClosures) {
    const char* src =
        "def test_try_foreach() {\n"
        "  var sum = 0;\n"
        "  try {\n"
        "    for (var x : vec[1, 2, 3, 4]) {\n"
        "      if (x == 3) { throw \"boom\"; }\n"
        "      sum += x;\n"
        "    }\n"
        "  } catch (e) {\n"
        "    if (e[\"info\"] == \"boom\") { sum += 100; }\n"
        "  }\n"
        "  for (var y : vec[10, 20, 30]) {\n"
        "    sum += y;\n"
        "    if (y == 20) { break; }\n"
        "  }\n"
        "  return sum;\n"
        "}\n"
        "def test_closures() {\n"
        "  var x = 5;\n"
        "  def mid() {\n"
        "    var y = 7;\n"
        "    def leaf() { return x + y + ^^x; }\n"
        "    return leaf();\n"
        "  }\n"
        "  return mid();\n"
        "}\n"
        "def test_dyn() {\n"
        "  var m = map{\"k\": 1, \"rm\": 2};\n"
        "  m.k = 9;\n"
        "  var rm_ok = remove m.rm;\n"
        "  var acc = 0;\n"
        "  for (var i = 0; i < 3; ++i) {\n"
        "    var tmp = i + 1;\n"
        "    acc += tmp;\n"
        "  }\n"
        "  var ev = eval(\"var z = 4; acc += z; return z;\");\n"
        "  return [m.k, rm_ok ? 1 : 0, acc, ev];\n"
        "}\n"
        "[test_try_foreach(), test_closures(), test_dyn()];\n";
    engine* eng = engine::create();
    auto res = eng->exec(bytes_view(bytes(src)), "");
    ASSERT_EQ(res.error, error_type::NoError);
    ASSERT_TRUE(res.value.is<varvec>());
    const auto& out = res.value.to<varvec>();
    EXPECT_EQ(out[0].to<int_64>(), 133); // 1 + 2 + 100 + 10 + 20
    EXPECT_EQ(out[1].to<int_64>(), 17); // 5 + 7 + 5
    const auto& dyn = out[2].to<varvec>();
    EXPECT_EQ(dyn[0].to<int_64>(), 9);
    EXPECT_EQ(dyn[1].to<int_64>(), 1); // remove m.rm succeeded
    EXPECT_EQ(dyn[2].to<int_64>(), 10); // (1 + 2 + 3) + 4
    EXPECT_EQ(dyn[3].to<int_64>(), 4);
    delete eng;
}

TEST(gt_ascript_vm, SingleTrack_NonRootImportAndBlockScoping) {
    std::string sub_path = "/tmp/alx_nonroot_imp_sub.axc";
    {
        std::ofstream ofs(sub_path);
        ofs << "var v = 77; def get() { return v; }\n";
    }
    std::string src =
        "def use_sub() {\n"
        "  var r = 0;\n"
        "  {\n"
        "    import \"" +
        sub_path + "\" as sub;\n"
                   "    r = sub.get();\n"
                   "  }\n"
                   "  var escaped = false;\n"
                   "  try { sub.get(); escaped = true; } catch (e) {}\n"
                   "  return [r, escaped ? 1 : 0];\n"
                   "}\n"
                   "use_sub();\n";
    engine* eng = engine::create();
    auto res = eng->exec(bytes_view(bytes(src)), "");
    ASSERT_EQ(res.error, error_type::NoError);
    ASSERT_TRUE(res.value.is<varvec>());
    EXPECT_EQ(res.value.to<varvec>()[0].to<int_64>(), 77);
    EXPECT_EQ(res.value.to<varvec>()[1].to<int_64>(), 0); // sub is out of scope after }

    // Embed compilation also captures non-root import inside def/block
    compile_options opt;
    opt.embed = true;
    bytes bin = eng->compile(bytes_view(bytes(src)), "", opt);
    ASSERT_FALSE(bin.empty());
    std::remove(sub_path.c_str());

    engine* eng2 = engine::create();
    auto res2 = eng2->exec(bytes_view(bin), "");
    ASSERT_EQ(res2.error, error_type::NoError);
    ASSERT_TRUE(res2.value.is<varvec>());
    EXPECT_EQ(res2.value.to<varvec>()[0].to<int_64>(), 77);
    EXPECT_EQ(res2.value.to<varvec>()[1].to<int_64>(), 0);
    delete eng2;
    delete eng;
}

TEST(gt_ascript_vm, StaticUpval_OpcodesAndSemantics) {
    const char* src =
        "def grand(g) {\n"
        "  var acc = 10;\n"
        "  def mid(m) {\n"
        "    var acc = 20;\n"
        "    def leaf() {\n"
        "      var acc = 30;\n"
        "      var r0 = g;\n"
        "      var r1 = ^acc;\n"
        "      var r2 = ^^acc;\n"
        "      ^acc = 25;\n"
        "      ^^acc += 5;\n"
        "      ++m;\n"
        "      g--;\n"
        "      return [acc, r0, r1, r2, ^acc, ^^acc, m, g];\n"
        "    }\n"
        "    return leaf();\n"
        "  }\n"
        "  return mid(100);\n"
        "}\n"
        "grand(50);\n";

    // Verify leaf proto emits static UPVAL ops instead of name/dot lookups
    varvec ast = parse_script(src);
    bc_module mod;
    emit_error err;
    ASSERT_TRUE(emit_module(ast, mod, &err)) << err.message;
    ASSERT_GE(mod.protos.size(), 4u);
    const bc_proto& leaf = mod.protos[3];
    ASSERT_EQ(leaf.name, "leaf");
    int n_get = 0, n_set = 0, n_ass = 0, n_inc = 0, n_var_or_dot = 0;
    for (bc_inst ins : leaf.code) {
        uint_8 op = bc_get_op(ins);
        if (op == BC_GET_UPVAL) ++n_get;
        else if (op == BC_SET_UPVAL) ++n_set;
        else if (op == BC_ASS_UPVAL) ++n_ass;
        else if (op == BC_INC_UPVAL) ++n_inc;
        else if (op == BC_GET_VAR || op == BC_SET_VAR || op == BC_ASS_VAR || op == BC_DOT_GET ||
                 op == BC_PRE_INC_VAR || op == BC_POST_DEC_VAR)
            ++n_var_or_dot;
    }
    EXPECT_GE(n_get, 5);
    EXPECT_EQ(n_set, 1);
    EXPECT_EQ(n_ass, 1);
    EXPECT_EQ(n_inc, 2);
    EXPECT_EQ(n_var_or_dot, 0);

    engine* eng = engine::create();
    auto res = eng->exec(bytes_view(bytes(src)), "");
    ASSERT_EQ(res.error, error_type::NoError);
    ASSERT_TRUE(res.value.is<varvec>());
    const auto& out = res.value.to<varvec>();
    ASSERT_EQ(out.size(), 8u);
    EXPECT_EQ(out[0].to<int_64>(), 30);
    EXPECT_EQ(out[1].to<int_64>(), 50);
    EXPECT_EQ(out[2].to<int_64>(), 20);
    EXPECT_EQ(out[3].to<int_64>(), 10);
    EXPECT_EQ(out[4].to<int_64>(), 25);
    EXPECT_EQ(out[5].to<int_64>(), 15);
    EXPECT_EQ(out[6].to<int_64>(), 101);
    EXPECT_EQ(out[7].to<int_64>(), 49);
    delete eng;
}

TEST(gt_ascript_vm, StaticUpval_HandleShadow) {
    // Handle shadowing: writing to outer local def must throw NameError, not write module var
    const char* src_write_def =
        "var f = 1;\n"
        "def mid() {\n"
        "  def f() { return 2; }\n"
        "  def bad() { f = 99; }\n"
        "  bad();\n"
        "}\n"
        "mid();\n";
    engine* eng = engine::create();
    auto r1 = eng->exec(bytes_view(bytes(src_write_def)), "");
    EXPECT_EQ(r1.error, error_type::NameError);

    // Handle shadowing: reading outer local def as value must throw TypeError, not read module var
    eng->reset();
    const char* src_read_def =
        "var f = 1;\n"
        "def mid() {\n"
        "  def f() { return 2; }\n"
        "  def bad() { return f; }\n"
        "  return bad();\n"
        "}\n"
        "mid();\n";
    auto r2 = eng->exec(bytes_view(bytes(src_read_def)), "");
    EXPECT_EQ(r2.error, error_type::TypeError);
    delete eng;
}

TEST(gt_ascript_vm, ReviewBatch1_ForeachAndRecursion) {
    // C8: nested clean foreach & function call containing foreach inside foreach
    const char* src_foreach =
        "def nested() {\n"
        "  var s = 0;\n"
        "  for (var a : [1, 2]) {\n"
        "    for (var b : [3, 4]) { s += b; }\n"
        "  }\n"
        "  return s;\n"
        "}\n"
        "def inner() { var s = 0; for (var x : [1, 2]) { s += x; } return s; }\n"
        "def outer() { var t = 0; for (var a : [10, 20]) { t += inner() + a; } return t; }\n"
        "def mixed_break() {\n"
        "  var s = 0;\n"
        "  for (var a : [1, 2, 3]) {\n"
        "    for (var b : [10, 20]) {\n"
        "      if (a == 2) { break; }\n"
        "      s += b;\n"
        "    }\n"
        "    s += a;\n"
        "  }\n"
        "  return s;\n"
        "}\n"
        "[nested(), outer(), mixed_break()];\n";
    engine* eng = engine::create();
    auto r1 = eng->exec(bytes_view(bytes(src_foreach)), "");
    ASSERT_EQ(r1.error, error_type::NoError);
    ASSERT_TRUE(r1.value.is<varvec>());
    EXPECT_EQ(r1.value.to<varvec>()[0].to<int_64>(), 14);
    EXPECT_EQ(r1.value.to<varvec>()[1].to<int_64>(), 36);
    EXPECT_EQ(r1.value.to<varvec>()[2].to<int_64>(), 66);

    // C0: indirect recursion via @("rec") must enforce max_stack with StackError
    engine_config cfg;
    cfg.max_stack = 64;
    engine* eng2 = engine::create(cfg);
    auto r2 = eng2->exec(
        bytes_view(bytes("def rec(n) { if (n <= 0) { return 0; } return @(\"rec\")(n - 1); } rec(200);")),
        "");
    EXPECT_EQ(r2.error, error_type::StackError);
    delete eng2;
    delete eng;
}

TEST(gt_ascript_vm, ReviewBatch1_OperandOrderShadowEvalBridge) {
    // C1: LHS local must be snapshotted before impure RHS mutates it
    const char* src_c1 =
        "def sub_probe() {\n"
        "  var x = 1;\n"
        "  def bump() { x = 99; return 5; }\n"
        "  return x - bump();\n"
        "}\n"
        "def str_probe() {\n"
        "  var s = \"x\";\n"
        "  def grow() { s += \"y\"; return \"\"; }\n"
        "  return s + grow();\n"
        "}\n"
        "def eval_probe() {\n"
        "  var x = 1;\n"
        "  return x + eval(\"x = 99; return 0;\");\n"
        "}\n"
        "[sub_probe(), str_probe(), eval_probe()];\n";
    engine* eng = engine::create();
    auto r1 = eng->exec(bytes_view(bytes(src_c1)), "");
    ASSERT_EQ(r1.error, error_type::NoError);
    EXPECT_EQ(r1.value.to<varvec>()[0].to<int_64>(), -4);
    EXPECT_EQ(r1.value.to<varvec>()[1].to<std::string>(), "x");
    EXPECT_EQ(r1.value.to<varvec>()[2].to<int_64>(), 1);

    // C2: inner block/def shadowing outer var is legal
    eng->reset();
    const char* src_c2 =
        "def outer() {\n"
        "  var x = 1;\n"
        "  def mid() { def x() { return 2; } return x(); }\n"
        "  var a = mid();\n"
        "  var b = 0;\n"
        "  { def x() { return 3; } b = x(); }\n"
        "  return [a, b, x];\n"
        "}\n"
        "outer();\n";
    auto r2 = eng->exec(bytes_view(bytes(src_c2)), "");
    ASSERT_EQ(r2.error, error_type::NoError);
    EXPECT_EQ(r2.value.to<varvec>()[0].to<int_64>(), 2);
    EXPECT_EQ(r2.value.to<varvec>()[1].to<int_64>(), 3);
    EXPECT_EQ(r2.value.to<varvec>()[2].to<int_64>(), 1);

    // C3: non-string callee expression evaluates side effects before failing
    eng->reset();
    auto r3 = eng->exec(
        bytes_view(bytes("var n = 0; def se() { n += 1; return 42; } try { se()(1); } catch (e) {} n;")),
        "");
    ASSERT_EQ(r3.error, error_type::NoError);
    EXPECT_EQ(r3.value.to<int_64>(), 1);

    // C7: clean locals visible to runtime AST evaluation (eval_arg)
    eng->reset();
    const char* src_c7 =
        "def f() {\n"
        "  var i = 1; var j = 0;\n"
        "  var v = [0, 0, 0];\n"
        "  v[i + 1] += 5;\n"
        "  v[i + 1]++;\n"
        "  var mat = [[1, 2], [3, 4]];\n"
        "  mat[i][j + 1] = 7;\n"
        "  var s = [1, 2, 3, 4];\n"
        "  s[i, i + 2] = [8, 9];\n"
        "  var rm = [10, 20, 30];\n"
        "  remove rm[i + 1];\n"
        "  var m = map{\"k\": 11};\n"
        "  return [v[2], mat[1][1], s[1] + s[2], rm[0] + rm[1], @(\"m.k\")];\n"
        "}\n"
        "f();\n";
    auto r7 = eng->exec(bytes_view(bytes(src_c7)), "");
    ASSERT_EQ(r7.error, error_type::NoError);
    EXPECT_EQ(r7.value.to<varvec>()[0].to<int_64>(), 6);
    EXPECT_EQ(r7.value.to<varvec>()[1].to<int_64>(), 7);
    EXPECT_EQ(r7.value.to<varvec>()[2].to<int_64>(), 17);
    EXPECT_EQ(r7.value.to<varvec>()[3].to<int_64>(), 30);
    EXPECT_EQ(r7.value.to<varvec>()[4].to<int_64>(), 11);

    // C10: eval inside nested clean closure sees grandparent clean local
    eng->reset();
    const char* src_c10 =
        "def B() {\n"
        "  var g = 40;\n"
        "  def C() { return eval(\"g;\"); }\n"
        "  return C();\n"
        "}\n"
        "B();\n";
    auto r10 = eng->exec(bytes_view(bytes(src_c10)), "");
    ASSERT_EQ(r10.error, error_type::NoError);
    EXPECT_EQ(r10.value.to<int_64>(), 40);

    // C5/C6: codec rejects empty module and invalid opcode
    bc_module empty_mod;
    bytes empty_bin;
    ASSERT_TRUE(bc_encode(empty_mod, empty_bin));
    bc_module decoded;
    EXPECT_FALSE(bc_decode(bytes_view(empty_bin), decoded));

    bc_module bad_op_mod;
    bad_op_mod.protos.resize(1);
    bad_op_mod.protos[0].code.push_back(bc_enc_abc(BC_OP_COUNT, 0));
    bytes bad_op_bin;
    ASSERT_TRUE(bc_encode(bad_op_mod, bad_op_bin));
    EXPECT_FALSE(bc_decode(bytes_view(bad_op_bin), decoded));
    delete eng;
}

TEST(gt_ascript_vm, ReviewBatch3_O1O2O3) {
    engine* eng = engine::create();

    // O1: index compound assign & inc/dec fast path (local + global + error guards)
    const char* src_o1 =
        "var gv = [10, 20, 30];\n"
        "var gi = 1;\n"
        "gv[gi + 0] += 5;\n"
        "var gpre = ++gv[gi + 1];\n"
        "var gpost = gv[gi]--;\n"
        "def f() {\n"
        "  var v = [1, 2, 3];\n"
        "  var m = map{\"a\": 10};\n"
        "  var i = 1;\n"
        "  v[i + 1] += 7;\n"
        "  var pre = ++v[i];\n"
        "  var post = m[\"a\"]++;\n"
        "  var s = \"ab\";\n"
        "  var s_err = false;\n"
        "  try { s[0] += 1; } catch (e) { s_err = (e.what == \"TypeError\"); }\n"
        "  var n_err = false;\n"
        "  try { v[null] += 1; } catch (e) { n_err = (e.what == \"TypeError\"); }\n"
        "  return [v[2], pre, post, m[\"a\"], s_err ? 1 : 0, n_err ? 1 : 0];\n"
        "}\n"
        "[gv[1], gpre, gpost, f()];\n";
    auto r1 = eng->exec(bytes_view(bytes(src_o1)), "");
    ASSERT_EQ(r1.error, error_type::NoError);
    EXPECT_EQ(r1.value.to<varvec>()[0].to<int_64>(), 24);
    EXPECT_EQ(r1.value.to<varvec>()[1].to<int_64>(), 31);
    EXPECT_EQ(r1.value.to<varvec>()[2].to<int_64>(), 25);
    const auto& fr = r1.value.to<varvec>()[3].to<varvec>();
    EXPECT_EQ(fr[0].to<int_64>(), 10);
    EXPECT_EQ(fr[1].to<int_64>(), 3);
    EXPECT_EQ(fr[2].to<int_64>(), 10);
    EXPECT_EQ(fr[3].to<int_64>(), 11);
    EXPECT_EQ(fr[4].to<int_64>(), 1);
    EXPECT_EQ(fr[5].to<int_64>(), 1);

    // O2: in-place compound assign including self-concat and statement-result expression
    eng->reset();
    const char* src_o2 =
        "def f() {\n"
        "  var s = \"ab\";\n"
        "  s += \"cd\";\n"
        "  s += s;\n"
        "  var v = [1, 2];\n"
        "  v += v;\n"
        "  var r = (s += \"!\");\n"
        "  return [s, r, v[null]];\n"
        "}\n"
        "f();\n";
    auto r2 = eng->exec(bytes_view(bytes(src_o2)), "");
    ASSERT_EQ(r2.error, error_type::NoError);
    EXPECT_EQ(r2.value.to<varvec>()[0].to<std::string>(), "abcdabcd!");
    EXPECT_EQ(r2.value.to<varvec>()[1].to<std::string>(), "abcdabcd!");
    EXPECT_EQ(r2.value.to<varvec>()[2].to<int_64>(), 4);

    // O3: local_def_ver invalidates def-call IC on local def shadow while keeping root calls fast
    eng->reset();
    const char* src_o3 =
        "def helper() { return 1; }\n"
        "def run() {\n"
        "  var sum = 0;\n"
        "  for (var i = 0; i < 4; ++i) {\n"
        "    if (i == 2) {\n"
        "      def helper() { return 10; }\n"
        "      sum += helper();\n"
        "    } else {\n"
        "      sum += helper();\n"
        "    }\n"
        "  }\n"
        "  return sum;\n"
        "}\n"
        "run();\n";
    auto r3 = eng->exec(bytes_view(bytes(src_o3)), "");
    ASSERT_EQ(r3.error, error_type::NoError);
    EXPECT_EQ(r3.value.to<int_64>(), 13);
    delete eng;
}

TEST(gt_ascript_vm, ExcallSpillByrefWriteback) {
    script_map_readmore<std::string, native_func> exts;
    exts["mut0"] = [](fwrap& _fw) {
        _fw[0] = variant(int_64(777));
        _fw.freturn(variant(int_64(0)));
    };
    const char* src =
        "def fast() {\n"
        "  var a = 1;\n"
        "  $mut0(a, 2, 3, 4, 5, 6, 7);\n"
        "  return a;\n"
        "}\n"
        "def nine() {\n"
        "  var a = 1;\n"
        "  $mut0(a, 2, 3, 4, 5, 6, 7, 8, 9);\n"
        "  return a;\n"
        "}\n"
        "def spread() {\n"
        "  var a = 1;\n"
        "  var xs = [2, 3];\n"
        "  $mut0(a, xs[]);\n"
        "  return a;\n"
        "}\n"
        "vec[fast(), nine(), spread()];";

    bytes b(src);
    token_list tl;
    tl.tokenize(bytes_view(b));
    parser p(tl, nullptr, "", {}, 1024, &exts, nullptr);
    varvec ast = p.parse();
    ASSERT_FALSE(p.has_error());

    bc_module mod;
    emit_error eerr;
    ASSERT_TRUE(emit_module(ast, mod, &eerr)) << eerr.message;

    engine_config cfg;
    walker w(cfg);
    w.state.root = &w.m_root;
    w.state.root_entity = &w.m_root;
    w.state.current = &w.m_root;
    w.m_extends = &exts;

    variant out = vm_exec(w, mod);
    ASSERT_TRUE(out.is_vec());
    const varvec& vec = out.to<varvec>();
    ASSERT_EQ(vec.size(), 3u);
    EXPECT_EQ(vec[0].to<int_64>(), 777);
    EXPECT_EQ(vec[1].to<int_64>(), 777);
    EXPECT_EQ(vec[2].to<int_64>(), 777);
}

TEST(gt_ascript_vm, StoreSelfAliasIndex) {
    engine* eng = engine::create();
    struct {
        const char* src;
        int_64 want;
    } cases[] = {
        {"def f() { var u = [10]; u = (u[0] += 1); return u; } f();", 11},
        {"def f() { var u = [10]; u = (u[0] = 5); return u; } f();", 5},
        {"def f() { var u = [10, 20]; u = (u[0] += u[1]); return u; } f();", 30},
    };
    for (const auto& c : cases) {
        eng->reset();
        auto r = eng->exec(bytes_view(bytes(c.src)), "");
        ASSERT_EQ(r.error, error_type::NoError) << c.src;
        EXPECT_EQ(r.value.to<int_64>(), c.want) << c.src;
    }
    delete eng;
}

TEST(gt_ascript_vm, IndirectCallSimpleNameFastPath) {
    engine* eng = engine::create();
    {
        auto r = eng->exec(bytes_view(bytes("def add(a, b) { return a + b; } @(\"add\")(3, 4);")),
                           "");
        ASSERT_EQ(r.error, error_type::NoError);
        EXPECT_EQ(r.value.to<int_64>(), 7);
    }
    {
        eng->reset();
        auto r = eng->exec(bytes_view(bytes("@(\"no_such_fn\")(1);")), "");
        EXPECT_EQ(r.error, error_type::NameError);
        EXPECT_NE(r.value.to<std::string>().find("undefined function 'no_such_fn'"),
                  std::string::npos);
    }
    {
        eng->reset();
        auto r = eng->exec(bytes_view(bytes("@(\"if\")();")), "");
        EXPECT_EQ(r.error, error_type::ParseError);
    }
    delete eng;
}

TEST(gt_ascript_vm, TopLevelLoopResetScopePromotedSlotMap) {
    engine* eng = engine::create();
    const char* src =
        "var x = 100;\n"
        "var sum = 0;\n"
        "for (var i = 0; i < 5; i += 1) {\n"
        "  var a = i + 1;\n"
        "  var b = a + 1;\n"
        "  var c = b + 1;\n"
        "  var d = c + 1;\n"
        "  var x = d + 1;\n"
        "  sum += x;\n"
        "}\n"
        "vec[sum, x];";
    auto r = eng->exec(bytes_view(bytes(src)), "");
    ASSERT_EQ(r.error, error_type::NoError);
    ASSERT_TRUE(r.value.is_vec());
    const varvec& v = r.value.to<varvec>();
    ASSERT_EQ(v.size(), 2u);
    EXPECT_EQ(v[0].to<int_64>(), 5 + 6 + 7 + 8 + 9);
    EXPECT_EQ(v[1].to<int_64>(), 100);
    delete eng;
}

TEST(gt_ascript_vm, SingleTrackDefDuplicateNameRuntimeOnly) {
    engine* eng = engine::create();
    {
        const char* src =
            "def f(c) {\n"
            "  if (c) { var x = 1; var x = 2; }\n"
            "  return 7;\n"
            "}\n"
            "f(false);";
        auto r = eng->exec(bytes_view(bytes(src)), "");
        ASSERT_EQ(r.error, error_type::NoError);
        EXPECT_EQ(r.value.to<int_64>(), 7);
    }
    {
        eng->reset();
        const char* src =
            "def f(c) {\n"
            "  if (c) { var x = 1; var x = 2; }\n"
            "  return 7;\n"
            "}\n"
            "f(true);";
        auto r = eng->exec(bytes_view(bytes(src)), "");
        EXPECT_EQ(r.error, error_type::NameError);
    }
    {
        eng->reset();
        auto r = eng->exec(bytes_view(bytes("def f(x) { var x = 2; return x; } f(1);")), "");
        EXPECT_EQ(r.error, error_type::NameError);
    }
    {
        eng->reset();
        const char* src =
            "def f(c) {\n"
            "  var g = 1;\n"
            "  if (c) return g;\n"
            "  def g() { return 2; }\n"
            "  return 0;\n"
            "}\n"
            "f(true);";
        auto r = eng->exec(bytes_view(bytes(src)), "");
        ASSERT_EQ(r.error, error_type::NoError);
        EXPECT_EQ(r.value.to<int_64>(), 1);
    }
    delete eng;
}

TEST(gt_ascript_vm, OptLayerDifferentialAndShrink) {
    const char* cases[] = {
        "def f(n) { if (n > 0) { return n + 1; var dead = 99; return dead; } return 0; } f(5);",
        "def g() { var a = 3.14; var b = 3.14; var c = 3.14; return a + b + c; } g();",
        "def h(x) {\n"
        "  var r = 0;\n"
        "  try {\n"
        "    if (x == 1) { throw \"boom\"; r = 999; }\n"
        "    r = 42;\n"
        "  } catch (e) {\n"
        "    r = 7;\n"
        "  }\n"
        "  return r;\n"
        "}\n"
        "vec[h(0), h(1)];",
        "def loop_t(n) {\n"
        "  var s = 0;\n"
        "  for (var i = 0; i < n; i += 1) {\n"
        "    if (i == 3) continue;\n"
        "    if (i == 7) break;\n"
        "    s += i;\n"
        "  }\n"
        "  return s;\n"
        "}\n"
        "loop_t(10);",
    };
    size_t total_unopt_code = 0;
    size_t total_opt_code = 0;
    size_t total_unopt_consts = 0;
    size_t total_opt_consts = 0;
    for (const char* src : cases) {
        bytes b(src);
        token_list tl;
        tl.tokenize(bytes_view(b));
        parser p(tl);
        varvec ast = p.parse();
        ASSERT_FALSE(p.has_error()) << src;

        bc_module m_unopt, m_opt;
        emit_error err;
        ASSERT_TRUE(emit_module(ast, m_unopt, &err, false)) << err.message;
        ASSERT_TRUE(emit_module(ast, m_opt, &err, true)) << err.message;

        for (const auto& pr : m_unopt.protos) {
            total_unopt_code += pr.code.size();
            total_unopt_consts += pr.consts.size();
        }
        for (const auto& pr : m_opt.protos) {
            total_opt_code += pr.code.size();
            total_opt_consts += pr.consts.size();
        }

        engine_config cfg;
        walker w1(cfg), w2(cfg);
        w1.state.root = w1.state.root_entity = w1.state.current = &w1.m_root;
        w2.state.root = w2.state.root_entity = w2.state.current = &w2.m_root;
        variant r1 = vm_exec(w1, m_unopt);
        variant r2 = vm_exec(w2, m_opt);
        EXPECT_EQ(r1, r2) << src;
    }
    EXPECT_LT(total_opt_code, total_unopt_code);
    EXPECT_LT(total_opt_consts, total_unopt_consts);
}

TEST(gt_ascript_vm, OptFusedAddiAndJmpCmp) {
    const char* src =
        "def fib(n) {\n"
        "  if (n <= 1) return n;\n"
        "  return fib(n - 1) + fib(n - 2);\n"
        "}\n"
        "def lt2(a, b) { if (a < b) return a; return b; }\n"
        "def cfold() { return (60 * 1000) + (1 << 10) + (~0); }\n"
        "vec[fib(10), lt2(3, 5), cfold()];";
    bytes b(src);
    token_list tl;
    tl.tokenize(bytes_view(b));
    parser p(tl);
    varvec ast = p.parse();
    ASSERT_FALSE(p.has_error());

    bc_module m_opt;
    emit_error err;
    ASSERT_TRUE(emit_module(ast, m_opt, &err, true)) << err.message;
    bool has_addi = false, has_jmp_cmp = false, has_jmp_cmpi = false;
    for (const auto& pr : m_opt.protos) {
        for (bc_inst ins : pr.code) {
            if (bc_get_op(ins) == BC_ADDI) has_addi = true;
            if (bc_get_op(ins) == BC_JMP_CMP) has_jmp_cmp = true;
            if (bc_get_op(ins) == BC_JMP_CMPI) has_jmp_cmpi = true;
        }
    }
    EXPECT_TRUE(has_addi);
    EXPECT_TRUE(has_jmp_cmp);
    EXPECT_TRUE(has_jmp_cmpi);

    engine* eng = engine::create();
    {
        auto r = eng->exec(bytes_view(b), "");
        ASSERT_EQ(r.error, error_type::NoError);
        ASSERT_TRUE(r.value.is_vec());
        const varvec& v = r.value.to<varvec>();
        EXPECT_EQ(v[0].to<int_64>(), 55);
        EXPECT_EQ(v[1].to<int_64>(), 3);
        EXPECT_EQ(v[2].to<int_64>(), 60000 + 1024 - 1);
    }
    {
        eng->reset();
        auto r = eng->exec(bytes_view(bytes("def f(s) { return s - 1; } f(\"abc\");")), "");
        EXPECT_EQ(r.error, error_type::TypeError);
    }
    {
        eng->reset();
        auto r = eng->exec(bytes_view(bytes("def f() { return 10 / 0; } f();")), "");
        EXPECT_EQ(r.error, error_type::DivZeroError);
    }
    {
        eng->reset();
        auto r = eng->exec(bytes_view(bytes("def f(s) { if (s < \"b\") return 1; return 2; } vec[f(\"a\"), f(\"c\")];")), "");
        ASSERT_EQ(r.error, error_type::NoError);
        ASSERT_TRUE(r.value.is_vec());
        EXPECT_EQ(r.value.to<varvec>()[0].to<int_64>(), 1);
        EXPECT_EQ(r.value.to<varvec>()[1].to<int_64>(), 2);
    }
    {
        eng->reset();
        auto r = eng->exec(bytes_view(bytes("def f() { if (\"abc\") {} return 1; } f();")), "");
        EXPECT_EQ(r.error, error_type::TypeError);
    }
    delete eng;
}

TEST(gt_ascript_vm, AuditOptBatches1To4) {
    engine* eng = engine::create();

    // 1. vm_op_dot_get & vm_op_store_target self-aliasing (no UAF on m = m.a or m.a = m)
    {
        const char* src =
            "def f() {\n"
            "  var m = map{\"a\": \"hello world long string beyond sso\"};\n"
            "  m = m.a;\n"
            "  var g = map{\"a\": map{\"b\": 1}};\n"
            "  g.a = g;\n"
            "  return [m, g.a.a.b];\n"
            "}\n"
            "f();\n";
        auto r = eng->exec(bytes_view(bytes(src)), "");
        ASSERT_EQ(r.error, error_type::NoError);
        ASSERT_TRUE(r.value.is_vec());
        EXPECT_EQ(r.value.to<varvec>()[0].to<std::string>(), "hello world long string beyond sso");
        EXPECT_EQ(r.value.to<varvec>()[1].to<int_64>(), 1);
    }

    // 2. catch frame move preserves dirty -> scope_ver bumped on catch exit
    {
        eng->reset();
        const char* src =
            "var e = 99;\n"
            "var out = 0;\n"
            "for (var i = 0; i < 3; ++i) {\n"
            "  try { throw \"boom\"; } catch (e) { out += 1; }\n"
            "  out += e;\n"
            "}\n"
            "out;\n";
        auto r = eng->exec(bytes_view(bytes(src)), "");
        ASSERT_EQ(r.error, error_type::NoError);
        EXPECT_EQ(r.value.to<int_64>(), 300);
    }

    // 3. vm_op_ncall_dispatch arity error caught in loop does not leak reg arena
    {
        eng->reset();
        const char* src =
            "def foo(a, b) { return a + b; }\n"
            "var caught = 0;\n"
            "for (var i = 0; i < 50; ++i) {\n"
            "  try { .foo(i); } catch (e) { caught += 1; }\n"
            "}\n"
            "caught;\n";
        auto r = eng->exec(bytes_view(bytes(src)), "");
        ASSERT_EQ(r.error, error_type::NoError);
        EXPECT_EQ(r.value.to<int_64>(), 50);
    }

    // 4. vm_op_remove_var does not UB on -INT64_MIN under overflow_check
    {
        eng->reset();
        eng->set_overflow_check(true);
        const char* src = "var v = [1, 2]; remove v[-(-9223372036854775807 - 1)];";
        auto r = eng->exec(bytes_view(bytes(src)), "");
        EXPECT_NE(r.error, error_type::NoError);
    }

    delete eng;
}
