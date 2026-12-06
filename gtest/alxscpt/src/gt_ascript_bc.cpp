/** ****************************************************************
 * \file   gt_ascript_bc.cpp
 * \brief  Bytecode ISA codec, binary round-trip & dual-key .axp tests (M1)
 *
 * \author alexis
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************/

#include "ascript.h"
#include "ascript_bc.h"
#include "ascript_compile.h"
#include "ascript_lex.h"
#include "ascript_parse.h"
#include "avarsolid.h"
#include <cmath>
#include <gtest/gtest.h>

using namespace alx;
using namespace alx::script;

namespace {

    bc_module make_sample_module() {
        bc_module mod;

        bc_proto main_p;
        main_p.name = "";
        main_p.max_regs = 8;
        main_p.flags = BCF_NONE;
        main_p.consts.push_back(variant());
        main_p.consts.push_back(variant(true));
        main_p.consts.push_back(variant(false));
        main_p.consts.push_back(variant(static_cast<int_64>(-9876543210LL)));
        main_p.consts.push_back(variant(static_cast<uint_64>(123456789012345ULL)));
        main_p.consts.push_back(variant(3.141592653589793));
        main_p.consts.push_back(variant(std::string("hello_bc")));
        main_p.consts.push_back(variant(bytes("raw\0bin", 7)));
        varvec dot_chain;
        dot_chain.push_back(variant(static_cast<uint_8>(O_DOT)));
        dot_chain.push_back(variant(std::string("a")));
        dot_chain.push_back(variant(std::string("b")));
        main_p.consts.push_back(variant(std::move(dot_chain)));
        varmap here_map;
        here_map["row"] = variant(static_cast<int_64>(10));
        here_map["file"] = variant(std::string("main.axc"));
        main_p.consts.push_back(variant(std::move(here_map)));

        main_p.code.push_back(bc_enc_asbx(BC_LOADI, 0, 42));
        main_p.code.push_back(bc_enc_abx(BC_LOADK, 1, 6));
        main_p.code.push_back(bc_enc_abc(BC_ADD, 2, 0, 1));
        main_p.code.push_back(bc_enc_asbx(BC_JMP, 0, -2));
        main_p.code.push_back(bc_enc_abc(BC_RET, 2, 1, 0));

        main_p.lines.push_back({0, 1, 1, 0});
        main_p.lines.push_back({2, 2, 5, 18});
        main_p.lines.push_back({4, 3, 1, 30});

        main_p.handlers.push_back({0, 4, 4, 6, 1});
        main_p.handlers.push_back({1, 3, 3, BC_NO_CATCH_VAR, 2});

        bc_proto fn_p;
        fn_p.name = "add";
        fn_p.max_regs = 4;
        fn_p.flags = BCF_CLEAN | BCF_HAS_DEFAULTS;
        fn_p.params = {"x", "y"};
        fn_p.param_has_def = {0, 1};
        fn_p.locals = {{"x", 0, 0, 0xFFFFFFFFu}, {"y", 1, 0, 0xFFFFFFFFu}, {"tmp", 2, 1, 4}};
        fn_p.code.push_back(bc_enc_asbx(BC_INIT_DEF, 1, 1));
        fn_p.code.push_back(bc_enc_asbx(BC_LOADI, 1, 10));
        fn_p.code.push_back(bc_enc_abc(BC_ADD, 2, 0, 1));
        fn_p.code.push_back(bc_enc_abc(BC_RET, 2, 1, 0));

        mod.protos.push_back(std::move(main_p));
        mod.protos.push_back(std::move(fn_p));
        return mod;
    }

    varvec parse_src(const char* _src) {
        bytes b(_src);
        token_list tl;
        tl.tokenize(bytes_view(b));
        parser p(tl);
        return p.parse();
    }

}

TEST(gt_ascript_bc, InstEncodeDecode) {
    bc_inst i1 = bc_enc_abc(BC_ADD, 7, 1300, 65535, 0xA5);
    EXPECT_EQ(bc_get_op(i1), BC_ADD);
    EXPECT_EQ(bc_get_f(i1), 0xA5u);
    EXPECT_EQ(bc_get_a(i1), 7u);
    EXPECT_EQ(bc_get_b(i1), 1300u);
    EXPECT_EQ(bc_get_c(i1), 65535u);

    bc_inst i2 = bc_enc_abx(BC_CALL, 4096, 0xDEADBEEFu, 12);
    EXPECT_EQ(bc_get_op(i2), BC_CALL);
    EXPECT_EQ(bc_get_f(i2), 12u);
    EXPECT_EQ(bc_get_a(i2), 4096u);
    EXPECT_EQ(bc_get_bx(i2), 0xDEADBEEFu);

    for (int_32 sbx : {INT32_MIN, -1000000, -1, 0, 1, 1000000, INT32_MAX}) {
        bc_inst i3 = bc_enc_asbx(BC_JMP, 512, sbx, 3);
        EXPECT_EQ(bc_get_op(i3), BC_JMP);
        EXPECT_EQ(bc_get_f(i3), 3u);
        EXPECT_EQ(bc_get_a(i3), 512u);
        EXPECT_EQ(bc_get_sbx(i3), sbx);
    }
}

TEST(gt_ascript_bc, FindLineLookup) {
    bc_proto p;
    src_pos sp;
    EXPECT_FALSE(p.find_line(0, sp));

    p.lines.push_back({2, 10, 3, 100});
    p.lines.push_back({5, 11, 1, 120});
    p.lines.push_back({9, 15, 7, 200});

    EXPECT_FALSE(p.find_line(0, sp));
    EXPECT_FALSE(p.find_line(1, sp));

    ASSERT_TRUE(p.find_line(2, sp));
    EXPECT_EQ(sp.row, 10u);
    EXPECT_EQ(sp.col, 3u);

    ASSERT_TRUE(p.find_line(4, sp));
    EXPECT_EQ(sp.row, 10u);

    ASSERT_TRUE(p.find_line(5, sp));
    EXPECT_EQ(sp.row, 11u);
    EXPECT_EQ(sp.ofst, 120u);

    ASSERT_TRUE(p.find_line(99, sp));
    EXPECT_EQ(sp.row, 15u);
    EXPECT_EQ(sp.col, 7u);
}

TEST(gt_ascript_bc, ModuleRoundTrip) {
    bc_module src = make_sample_module();
    bytes encoded;
    ASSERT_TRUE(bc_encode(src, encoded));
    ASSERT_FALSE(encoded.empty());

    bc_module dst;
    ASSERT_TRUE(bc_decode(bytes_view(encoded), dst));
    ASSERT_EQ(dst.protos.size(), 2u);

    const bc_proto& p0 = dst.protos[0];
    EXPECT_EQ(p0.name, "");
    EXPECT_EQ(p0.max_regs, 8u);
    EXPECT_EQ(p0.flags, BCF_NONE);
    EXPECT_EQ(p0.code, src.protos[0].code);
    ASSERT_EQ(p0.consts.size(), src.protos[0].consts.size());
    EXPECT_TRUE(p0.consts[0].null());
    EXPECT_TRUE(p0.consts[1].is<bool>() && p0.consts[1].to<bool>() == true);
    EXPECT_TRUE(p0.consts[2].is<bool>() && p0.consts[2].to<bool>() == false);
    EXPECT_EQ(p0.consts[3].to<int_64>(), -9876543210LL);
    EXPECT_EQ(p0.consts[4].to<uint_64>(), 123456789012345ULL);
    EXPECT_DOUBLE_EQ(p0.consts[5].to<double>(), 3.141592653589793);
    EXPECT_EQ(p0.consts[6].to<std::string>(), "hello_bc");
    EXPECT_EQ(p0.consts[7].to<bytes>().size(), 7u);
    ASSERT_TRUE(p0.consts[8].is<varvec>());
    EXPECT_EQ(p0.consts[8].to<varvec>()[0].to<uint_8>(), static_cast<uint_8>(O_DOT));
    ASSERT_TRUE(p0.consts[9].is<varmap>());
    EXPECT_EQ(p0.consts[9].to<varmap>().value("file").to<std::string>(), "main.axc");

    ASSERT_EQ(p0.lines.size(), 3u);
    EXPECT_EQ(p0.lines[1].row, 2u);
    ASSERT_EQ(p0.handlers.size(), 2u);
    EXPECT_EQ(p0.handlers[0].catch_var_k, 6u);
    EXPECT_EQ(p0.handlers[1].catch_var_k, BC_NO_CATCH_VAR);

    const bc_proto& p1 = dst.protos[1];
    EXPECT_EQ(p1.name, "add");
    EXPECT_EQ(p1.flags, BCF_CLEAN | BCF_HAS_DEFAULTS);
    EXPECT_EQ(p1.params, src.protos[1].params);
    EXPECT_EQ(p1.param_has_def, src.protos[1].param_has_def);
    EXPECT_EQ(p1.locals, src.protos[1].locals);
}

TEST(gt_ascript_bc, DecodeRejectsMalformed) {
    bc_module dst;
    EXPECT_FALSE(bc_decode(bytes_view(), dst));

    bytes bad_magic("XXXX\x01\x00\x00\x00\x00\x00\x00\x00", 12);
    EXPECT_FALSE(bc_decode(bytes_view(bad_magic), dst));

    bytes bad_ver("ALXB\x99\x00\x00\x00\x00\x00\x00\x00", 12);
    EXPECT_FALSE(bc_decode(bytes_view(bad_ver), dst));

    bytes huge_cnt("ALXB\x01\x00\x00\x00\xFF\xFF\x00\x00", 12);
    EXPECT_FALSE(bc_decode(bytes_view(huge_cnt), dst));

    bc_module src = make_sample_module();
    bytes valid;
    ASSERT_TRUE(bc_encode(src, valid));

    // Truncated at every prefix length must fail cleanly
    for (uint_64 cut = 1; cut < valid.size(); cut += 17) {
        EXPECT_FALSE(bc_decode(bytes_view(valid, 0, cut), dst)) << "cut=" << cut;
    }

    // Trailing garbage byte must fail
    bytes trailing = valid;
    trailing << static_cast<uint_8>(0xAA);
    EXPECT_FALSE(bc_decode(bytes_view(trailing), dst));

    // Unsupported variant type (anyptr) must fail encode
    bc_module bad_mod;
    bc_proto p;
    p.consts.push_back(variant(anyptr_ex<int>::make(new int(1))));
    bad_mod.protos.push_back(std::move(p));
    bytes out;
    EXPECT_FALSE(bc_encode(bad_mod, out));
}

TEST(gt_ascript_bc, PackageRoundTrip) {
    bc_package pkg;
    pkg.main_mod = make_sample_module();

    bc_module sub;
    bc_proto sp;
    sp.code.push_back(bc_enc_abc(BC_RET, 0, 0, 0));
    sub.protos.push_back(std::move(sp));
    bytes sub_bytes;
    ASSERT_TRUE(bc_encode(sub, sub_bytes));

    pkg.modules.push_back({"@0123456789abcdef", "sub.axc", "/tmp/sub.axc", sub_bytes});

    bytes encoded;
    ASSERT_TRUE(bc_encode_package(pkg, encoded));

    bc_package decoded;
    ASSERT_TRUE(bc_decode_package(bytes_view(encoded), decoded));
    EXPECT_EQ(decoded.main_mod.protos.size(), 2u);
    ASSERT_EQ(decoded.modules.size(), 1u);
    EXPECT_EQ(decoded.modules[0].key, "@0123456789abcdef");
    EXPECT_EQ(decoded.modules[0].path, "sub.axc");

    bc_module sub_out;
    ASSERT_TRUE(bc_decode(bytes_view(decoded.modules[0].bc_bytes), sub_out));
    EXPECT_EQ(sub_out.protos.size(), 1u);
}

TEST(gt_ascript_bc, AxpReleaseBcOnly) {
    bc_package pkg;
    pkg.main_mod = make_sample_module();
    compile_result deps;
    deps.imports.push_back("dep.axc");
    bytes hint("release-hint");

    for (bool cmps : {false, true}) {
        bytes bin = make_bc_compile_binary("main.axc", pkg, "app", 3, deps, cmps,
                                           bytes_view(hint), nullptr);
        ASSERT_FALSE(bin.empty());
        ASSERT_TRUE(varsolid::is_valid(bytes_view(bin)));

        varmap outer;
        ASSERT_TRUE(varsolid::to_varmap(bytes_view(bin), outer));
        EXPECT_TRUE(outer.contain("bc"));
        EXPECT_FALSE(outer.contain("ast"));

        bc_package out_pkg;
        ASSERT_TRUE(decompress_bc_inner(outer, out_pkg));
        EXPECT_EQ(out_pkg.main_mod.protos.size(), 2u);

        // prtast falls back to bytecode disassembly when AST is omitted
        std::string dumped = prtast(bytes_view(bin));
        EXPECT_NE(dumped.find("LOADI"), std::string::npos);
        EXPECT_NE(dumped.find("proto #1 add"), std::string::npos);

        // prtinf reports bc_size and bc_sha256
        std::string inf = prtinf(bytes_view(bin));
        EXPECT_NE(inf.find("bc_size="), std::string::npos);
        EXPECT_NE(inf.find("bc_sha256="), std::string::npos);

        // unpack reports bc + hint without requiring ast
        varmap unpacked;
        ASSERT_TRUE(unpack(bytes_view(bin), unpacked));
        EXPECT_TRUE(unpacked.contain("bc"));
        EXPECT_FALSE(unpacked.contain("ast"));
        EXPECT_EQ(unpacked.value("hint").to<std::string>(), "release-hint");

        // Tampering outer["bc"] must be rejected by bc_sha256
        bytes tampered_bc = outer.value("bc").to<bytes>();
        tampered_bc.detach();
        tampered_bc[0] ^= 0xFF;
        outer["bc"] = variant(std::move(tampered_bc));
        EXPECT_FALSE(decompress_bc_inner(outer, out_pkg));
    }
}

TEST(gt_ascript_bc, AxpDebugDualKeyBcAndAst) {
    bc_package pkg;
    pkg.main_mod = make_sample_module();
    varvec ast = parse_src("var x = 42; def add(a, b = 10) { return a + b; }");
    compile_result deps;

    bytes bin = make_bc_compile_binary("dbg.axc", pkg, "dbg", 1, deps, true,
                                       bytes_view(), &ast);
    ASSERT_FALSE(bin.empty());

    varmap outer;
    ASSERT_TRUE(varsolid::to_varmap(bytes_view(bin), outer));
    EXPECT_TRUE(outer.contain("bc"));
    EXPECT_TRUE(outer.contain("ast"));

    bc_package out_pkg;
    ASSERT_TRUE(decompress_bc_inner(outer, out_pkg));
    EXPECT_EQ(out_pkg.main_mod.protos.size(), 2u);

    varvec out_ast;
    varmap out_mods;
    ASSERT_TRUE(decompress_inner(outer, out_ast, out_mods));
    EXPECT_FALSE(out_ast.empty());

    // prtast prefers AST when present; unpack exposes both
    std::string dumped = prtast(bytes_view(bin));
    EXPECT_NE(dumped.find("(VAR"), std::string::npos);

    varmap unpacked;
    ASSERT_TRUE(unpack(bytes_view(bin), unpacked));
    EXPECT_TRUE(unpacked.contain("ast"));
    EXPECT_TRUE(unpacked.contain("bc"));

    // Independence check: corrupting outer["ast"] must not break runtime bc decode
    varmap corrupt_ast = outer;
    bytes bad_ast = corrupt_ast.value("ast").to<bytes>();
    bad_ast.detach();
    bad_ast[0] ^= 0xFF;
    corrupt_ast["ast"] = variant(std::move(bad_ast));
    EXPECT_FALSE(decompress_inner(corrupt_ast, out_ast, out_mods));
    EXPECT_TRUE(decompress_bc_inner(corrupt_ast, out_pkg));
}
