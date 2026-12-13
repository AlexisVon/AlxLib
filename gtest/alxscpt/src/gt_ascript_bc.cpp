/** ****************************************************************
 * \file   gt_ascript_bc.cpp
 * \brief  Bytecode ISA codec, binary round-trip & dual-key .axp tests (M1)
 *
 * \author alexis
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************/

#include "afile.h"
#include "ascript.h"
#include "ascript_bc.h"
#include "ascript_compile.h"
#include "ascript_lex.h"
#include "ascript_parse.h"
#include "avarsolid.h"
#include "averify.h"
#include <cmath>
#include <cstdio>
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
        fn_p.param_flags = {0, BCPF_HAS_DEF};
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
    EXPECT_EQ(p1.param_flags, src.protos[1].param_flags);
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

        // prtast refuses bc-only binary; prtbc disassembles it
        std::string ast_dump = prtast(bytes_view(bin));
        EXPECT_EQ(ast_dump.rfind("Error:", 0), 0u) << ast_dump;

        std::string bc_dump = prtbc(bytes_view(bin));
        EXPECT_NE(bc_dump.find(";; etype: app"), std::string::npos);
        EXPECT_NE(bc_dump.find(";; vtype: 3"), std::string::npos);
        EXPECT_NE(bc_dump.find("LOADI"), std::string::npos);
        EXPECT_NE(bc_dump.find("proto #1 add"), std::string::npos);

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

    // prtast dumps AST, prtbc disassembles bytecode; unpack exposes both
    std::string dumped = prtast(bytes_view(bin));
    EXPECT_NE(dumped.find("(VAR"), std::string::npos);

    std::string bc_dumped = prtbc(bytes_view(bin));
    EXPECT_NE(bc_dumped.find(";; etype: dbg"), std::string::npos);
    EXPECT_NE(bc_dumped.find("LOADI"), std::string::npos);
    EXPECT_NE(bc_dumped.find("proto #1 add"), std::string::npos);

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

TEST(gt_ascript_bc, PrtBcSourceAndOpt) {
    bytes src("var x = 1 + 2 * 3;\nx;");

    std::string opt_bc = engine::prtbc(bytes_view(src), true);
    EXPECT_EQ(opt_bc.rfind("Error:", 0), std::string::npos) << opt_bc;
    EXPECT_NE(opt_bc.find("proto #0 <main>"), std::string::npos) << opt_bc;
    EXPECT_NE(opt_bc.find("[L1:1]"), std::string::npos) << opt_bc;
    EXPECT_EQ(opt_bc.find("MUL"), std::string::npos) << opt_bc;

    std::string raw_bc = engine::prtbc(bytes_view(src), false);
    EXPECT_EQ(raw_bc.rfind("Error:", 0), std::string::npos) << raw_bc;
    EXPECT_NE(raw_bc.find("MUL"), std::string::npos) << raw_bc;
    EXPECT_NE(raw_bc.find("ADD"), std::string::npos) << raw_bc;

    bytes bad("var = ;");
    std::string err = engine::prtbc(bytes_view(bad));
    EXPECT_EQ(err.rfind("Error:", 0), 0u) << err;
}

TEST(gt_ascript_bc, CompileWithAstDecoupledFromDebug) {
    bytes src("var a = 1;\nif (a) { a = 2; }\n");

    // debug_enable=true, _with_ast=false: bc has line info, no AST stored in .axp
    {
        auto* eng = engine::create();
        eng->set_debug_enable(true);
        bytes axp = eng->compile(bytes_view(src), "");
        delete eng;
        ASSERT_FALSE(axp.empty());

        varmap outer;
        ASSERT_TRUE(varsolid::to_varmap(bytes_view(axp), outer));
        EXPECT_TRUE(outer.contain("bc"));
        EXPECT_FALSE(outer.contain("ast"));

        EXPECT_EQ(engine::prtast(bytes_view(axp)).rfind("Error:", 0), 0u);
        std::string bc = engine::prtbc(bytes_view(axp));
        EXPECT_NE(bc.find("[L1:1]"), std::string::npos) << bc;
    }

    // debug_enable=false, target=both: both bc and AST stored, AST has no DEBUG markers
    {
        auto* eng = engine::create();
        compile_options opt;
        opt.target = compile_target::both;
        bytes axp = eng->compile(bytes_view(src), "", opt);
        delete eng;
        ASSERT_FALSE(axp.empty());

        varmap outer;
        ASSERT_TRUE(varsolid::to_varmap(bytes_view(axp), outer));
        EXPECT_TRUE(outer.contain("bc"));
        EXPECT_TRUE(outer.contain("ast"));

        std::string ast = engine::prtast(bytes_view(axp));
        EXPECT_NE(ast.find("(VAR"), std::string::npos) << ast;
        EXPECT_EQ(ast.find("DEBUG"), std::string::npos) << ast;

        std::string bc = engine::prtbc(bytes_view(axp));
        EXPECT_NE(bc.find("proto #0 <main>"), std::string::npos) << bc;
    }
}

TEST(gt_ascript_bc, PrtBcLegacyAstOnlyAxp) {
    varvec ast = parse_src("var x = 1 + 2 * 3; x;");
    compile_result deps;
    bytes bin = make_compile_binary("old.axc", ast, "legacy", 2, deps, false);
    ASSERT_FALSE(bin.empty());

    std::string bc_opt = engine::prtbc(bytes_view(bin), true);
    EXPECT_NE(bc_opt.find(";; etype: legacy"), std::string::npos) << bc_opt;
    EXPECT_NE(bc_opt.find(";; vtype: 2"), std::string::npos) << bc_opt;
    EXPECT_EQ(bc_opt.find("MUL"), std::string::npos) << bc_opt;

    std::string bc_raw = engine::prtbc(bytes_view(bin), false);
    EXPECT_NE(bc_raw.find("MUL"), std::string::npos) << bc_raw;
}

namespace {

    struct verify_hook_ctx {
        std::map<std::string, std::string> keys;
        bool allow_plain = true;
        bool reject_all = false;
        int verify_calls = 0;
        std::string last_path;
        std::string last_desc;
        bool last_encrypted = false;
    };

    bool test_verify_hook(hook_info& _info) {
        if (_info.type != hook_event::verify) return true;
        auto* ctx = static_cast<verify_hook_ctx*>(_info.hkdt);
        ctx->verify_calls++;
        const varmap& m = _info.info.to<varmap>();
        ctx->last_path = m.value("path").to<std::string>("");
        ctx->last_encrypted = m.value("encrypted").to<bool>();
        ctx->last_desc = m.value("desc").to<std::string>("");

        if (ctx->reject_all) {
            if (_info.desc) *_info.desc = "rejected by policy";
            return false;
        }
        if (!ctx->last_encrypted) {
            if (!ctx->allow_plain) {
                if (_info.desc) *_info.desc = "plaintext axp forbidden";
                return false;
            }
            return true;
        }
        auto it = ctx->keys.find(ctx->last_desc);
        if (it != ctx->keys.end() && _info.key)
            *_info.key = bytes(it->second.data(), it->second.size());
        return true;
    }

}

TEST(gt_ascript_bc, AxpEncryptRoundtripAndTamper) {
    bytes src("var x = 20;\ndef add(a) { return a + x; }\nadd(22);");
    const std::string secret = "super-secret-master-key";
    const std::string desc = "prod-v1";

    for (bool cmps : {false, true}) {
        auto* ce = engine::create();
        ce->set_etype("app");
        ce->set_vtype(5);
        compile_options opt;
        opt.compress = cmps;
        opt.target = compile_target::both;
        opt.hint = bytes("host-hint");
        opt.enc_key = bytes(secret.data(), secret.size());
        opt.enc_desc = desc;
        bytes bin1 = ce->compile(bytes_view(src), "", opt);
        bytes bin2 = ce->compile(bytes_view(src), "", opt);
        delete ce;
        ASSERT_FALSE(bin1.empty());
        ASSERT_FALSE(bin2.empty());
        // random salt & nonce must make two compiles distinct
        EXPECT_NE(bin1, bin2);

        // prtinf exposes encrypted & enc_desc without needing a key, and never exposes salt
        std::string inf = engine::prtinf(bytes_view(bin1));
        EXPECT_NE(inf.find(";; encrypted: true"), std::string::npos) << inf;
        EXPECT_NE(inf.find(";; enc_desc: prod-v1"), std::string::npos) << inf;
        EXPECT_EQ(inf.find("salt"), std::string::npos) << inf;

        // Static tools refuse without key, refuse with wrong key, succeed with right key
        varmap out;
        EXPECT_FALSE(engine::unpack(bytes_view(bin1), out));
        EXPECT_EQ(engine::prtbc(bytes_view(bin1)).rfind("Error:", 0), 0u);
        EXPECT_EQ(engine::prtast(bytes_view(bin1)).rfind("Error:", 0), 0u);

        bytes wrong_key("wrong-key");
        EXPECT_FALSE(engine::unpack(bytes_view(bin1), out, bytes_view(wrong_key)));
        EXPECT_EQ(engine::prtbc(bytes_view(bin1), true, bytes_view(wrong_key)).rfind("Error:", 0),
                  0u);
        EXPECT_EQ(engine::prtast(bytes_view(bin1), bytes_view(wrong_key)).rfind("Error:", 0), 0u);

        bytes right_key(secret.data(), secret.size());
        ASSERT_TRUE(engine::unpack(bytes_view(bin1), out, bytes_view(right_key)));
        EXPECT_TRUE(out.contain("bc"));
        EXPECT_TRUE(out.contain("ast"));
        EXPECT_EQ(out.value("hint").to<std::string>(), "host-hint");
        EXPECT_NE(engine::prtbc(bytes_view(bin1), true, bytes_view(right_key)).find("proto #1 add"),
                  std::string::npos);
        EXPECT_NE(engine::prtast(bytes_view(bin1), bytes_view(right_key)).find("(VAR"),
                  std::string::npos);

        // Runtime: no hook -> ImportError (missing key)
        {
            auto* re = engine::create();
            re->set_etype("app");
            re->set_vtype(5);
            auto r = re->exec(bytes_view(bin1), "");
            EXPECT_EQ(r.error, error_type::ImportError);
            delete re;
        }

        // Runtime: verify hook supplies right key by desc -> succeeds
        {
            verify_hook_ctx ctx;
            ctx.keys[desc] = secret;
            auto* re = engine::create();
            re->set_etype("app");
            re->set_vtype(5);
            re->set_hook(test_verify_hook, &ctx, 0);
            auto r = re->exec(bytes_view(bin1), "");
            EXPECT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
            EXPECT_EQ(r.value.to<int_64>(), 42);
            EXPECT_EQ(ctx.verify_calls, 1);
            EXPECT_TRUE(ctx.last_encrypted);
            EXPECT_EQ(ctx.last_desc, desc);
            delete re;
        }

        // Runtime: verify hook supplies wrong key -> ImportError
        {
            verify_hook_ctx ctx;
            ctx.keys[desc] = "wrong-secret";
            auto* re = engine::create();
            re->set_etype("app");
            re->set_vtype(5);
            re->set_hook(test_verify_hook, &ctx, 0);
            auto r = re->exec(bytes_view(bin1), "");
            EXPECT_EQ(r.error, error_type::ImportError);
            delete re;
        }

        // Runtime: verify hook returns false -> InterruptedError
        {
            verify_hook_ctx ctx;
            ctx.reject_all = true;
            auto* re = engine::create();
            re->set_etype("app");
            re->set_vtype(5);
            re->set_hook(test_verify_hook, &ctx, 0);
            auto r = re->exec(bytes_view(bin1), "");
            EXPECT_EQ(r.error, error_type::InterruptedError);
            EXPECT_EQ(r.value.to<std::string>(), "rejected by policy");
            delete re;
        }

        // Tampering ciphertext (even with recomputed bc_sha256!) must fail GCM tag check
        {
            varmap outer;
            ASSERT_TRUE(varsolid::to_varmap(bytes_view(bin1), outer));
            bytes bc = outer.value("bc").to<bytes>();
            bc.detach();
            bc[0] ^= 0x01;
            outer["bc"] = variant(bc);
            varmap info = outer.value("info").to<varmap>();
            info["bc_sha256"] = variant(verify::exec(verify::SHA_256, bc));
            outer["info"] = variant(std::move(info));
            bytes tampered = varsolid::to_bytes(outer);

            verify_hook_ctx ctx;
            ctx.keys[desc] = secret;
            auto* re = engine::create();
            re->set_etype("app");
            re->set_vtype(5);
            re->set_hook(test_verify_hook, &ctx, 0);
            auto r = re->exec(bytes_view(tampered), "");
            EXPECT_EQ(r.error, error_type::ImportError);
            delete re;
        }

        // Tampering AAD-bound field (enc.desc) must fail GCM tag check
        {
            varmap outer;
            ASSERT_TRUE(varsolid::to_varmap(bytes_view(bin1), outer));
            varmap enc = outer.value("enc").to<varmap>();
            enc["desc"] = variant(std::string("other-desc"));
            outer["enc"] = variant(std::move(enc));
            bytes tampered = varsolid::to_bytes(outer);

            verify_hook_ctx ctx;
            ctx.keys["other-desc"] = secret;
            auto* re = engine::create();
            re->set_etype("app");
            re->set_vtype(5);
            re->set_hook(test_verify_hook, &ctx, 0);
            auto r = re->exec(bytes_view(tampered), "");
            EXPECT_EQ(r.error, error_type::ImportError);
            delete re;
        }
    }
}

TEST(gt_ascript_bc, VerifyHookPlaintextPolicyAndImportCache) {
    // 1. Plaintext .axp triggers verify with encrypted=false and can be rejected by hook
    auto* ce = engine::create();
    bytes plain_axp = ce->compile(bytes_view(bytes("1 + 2;")), "");
    ASSERT_FALSE(plain_axp.empty());

    {
        verify_hook_ctx ctx;
        ctx.allow_plain = false;
        auto* re = engine::create();
        re->set_hook(test_verify_hook, &ctx, 0);
        auto r = re->exec(bytes_view(plain_axp), "");
        EXPECT_EQ(r.error, error_type::InterruptedError);
        EXPECT_EQ(ctx.verify_calls, 1);
        EXPECT_FALSE(ctx.last_encrypted);

        // Plaintext source still runs without firing verify
        auto r2 = re->exec(bytes_view(bytes("1 + 2;")), "");
        EXPECT_EQ(r2.error, error_type::NoError);
        EXPECT_EQ(r2.value.to<int_64>(), 3);
        EXPECT_EQ(ctx.verify_calls, 1);
        delete re;
    }

    // 2. Encrypted imported module .axp: verify fires once on load, cached in res_mng thereafter
    const std::string mod_path = "/tmp/alexis_enc_mod_test.axp";
    {
        compile_options opt;
        opt.enc_key = bytes("mod-secret-key");
        opt.enc_desc = "mod-k1";
        bytes mod_bin = ce->compile(bytes_view(bytes("def mul(a, b) { return a * b; }")), "", opt);
        ASSERT_FALSE(mod_bin.empty());
        ASSERT_TRUE(file::write_all(mod_path, mod_bin, false));
    }
    delete ce;

    verify_hook_ctx ctx1;
    ctx1.keys["mod-k1"] = "mod-secret-key";
    auto* e1 = engine::create();
    e1->set_hook(test_verify_hook, &ctx1, 0);
    auto r1 = e1->exec(bytes_view(bytes("import \"" + mod_path + "\" as m; m.mul(6, 7);")), "");
    EXPECT_EQ(r1.error, error_type::NoError) << r1.value.to<std::string>("");
    EXPECT_EQ(r1.value.to<int_64>(), 42);
    EXPECT_EQ(ctx1.verify_calls, 1);
    EXPECT_TRUE(ctx1.last_encrypted);
    EXPECT_EQ(ctx1.last_desc, "mod-k1");
    EXPECT_EQ(ctx1.last_path, mod_path);

    // Second engine importing the same path while e1 holds it in res_mng hits the cache
    verify_hook_ctx ctx2;
    auto* e2 = engine::create();
    e2->set_hook(test_verify_hook, &ctx2, 0);
    auto r2 = e2->exec(bytes_view(bytes("import \"" + mod_path + "\" as m; m.mul(3, 9);")), "");
    EXPECT_EQ(r2.error, error_type::NoError) << r2.value.to<std::string>("");
    EXPECT_EQ(r2.value.to<int_64>(), 27);
    EXPECT_EQ(ctx2.verify_calls, 0);

    delete e2;
    delete e1;
    std::remove(mod_path.c_str());
}

TEST(gt_ascript_bc, EmbedEncryptedAxpDeferredVerify) {
    const std::string sub_path = "/tmp/alexis_enc_embed_sub.axp";
    const std::string main_path = "/tmp/alexis_enc_embed_main.axc";

    auto* ce = engine::create();
    // 1. Compile vendor module encrypted with key B
    {
        compile_options sub_opt;
        sub_opt.enc_key = bytes("vendor-secret");
        sub_opt.enc_desc = "vendor-key";
        bytes sub_bin =
            ce->compile(bytes_view(bytes("def triple(n) { return n * 3; }")), "", sub_opt);
        ASSERT_FALSE(sub_bin.empty());
        ASSERT_TRUE(file::write_all(sub_path, sub_bin, false));
    }

    // 2. Embed the encrypted vendor .axp into main .axp (both bc and ast targets) without vendor key
    bytes main_src("import \"" + sub_path + "\" as v; v.triple(14);");
    ASSERT_TRUE(file::write_all(main_path, main_src, false));
    for (compile_target tgt : {compile_target::bc, compile_target::ast}) {
        compile_options main_opt;
        main_opt.embed = true;
        main_opt.target = tgt;
        main_opt.enc_key = bytes("app-secret");
        main_opt.enc_desc = "app-key";
        bytes main_bin = ce->compile(main_path, main_opt);
        ASSERT_FALSE(main_bin.empty());

        // 3. Execute with both keys available in verify hook: outer & embedded both verify and run
        {
            verify_hook_ctx ctx;
            ctx.keys["app-key"] = "app-secret";
            ctx.keys["vendor-key"] = "vendor-secret";
            auto* re = engine::create();
            re->set_hook(test_verify_hook, &ctx, 0);
            auto r = re->exec(bytes_view(main_bin), "");
            EXPECT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
            EXPECT_EQ(r.value.to<int_64>(), 42);
            EXPECT_EQ(ctx.verify_calls, 2);
            delete re;
        }

        // 4. Execute without vendor key: outer decrypts, embedded module fails loudly with ImportError
        {
            verify_hook_ctx ctx;
            ctx.keys["app-key"] = "app-secret";
            auto* re = engine::create();
            re->set_hook(test_verify_hook, &ctx, 0);
            auto r = re->exec(bytes_view(main_bin), "");
            EXPECT_EQ(r.error, error_type::ImportError);
            delete re;
        }
    }
    delete ce;
    std::remove(sub_path.c_str());
    std::remove(main_path.c_str());
}

TEST(gt_ascript_bc, CompileTargetAstOnlyPlainAndEncrypted) {
    bytes src("var x = 1 + 2 * 3;\ndef sq(n) { return n * n; }\nsq(x);");

    for (bool cmps : {false, true}) {
        // Plain AST-only product
        {
            auto* ce = engine::create();
            ce->set_etype("astapp");
            ce->set_vtype(2);
            compile_options opt;
            opt.compress = cmps;
            opt.target = compile_target::ast;
            opt.hint = bytes("ast-hint");
            bytes bin = ce->compile(bytes_view(src), "", opt);
            delete ce;
            ASSERT_FALSE(bin.empty());

            varmap outer;
            ASSERT_TRUE(varsolid::to_varmap(bytes_view(bin), outer));
            EXPECT_TRUE(outer.contain("ast"));
            EXPECT_FALSE(outer.contain("bc"));

            EXPECT_NE(engine::prtinf(bytes_view(bin)).find(";; encrypted: false"),
                      std::string::npos);
            EXPECT_NE(engine::prtast(bytes_view(bin)).find("(VAR"), std::string::npos);
            std::string bc_opt = engine::prtbc(bytes_view(bin), true);
            std::string bc_raw = engine::prtbc(bytes_view(bin), false);
            EXPECT_NE(bc_opt.find("ADDI"), std::string::npos) << bc_opt;
            EXPECT_NE(bc_raw.find("ADD "), std::string::npos) << bc_raw;
            EXPECT_LT(bc_opt.size(), bc_raw.size());

            varmap upk;
            ASSERT_TRUE(engine::unpack(bytes_view(bin), upk));
            EXPECT_TRUE(upk.contain("ast"));
            EXPECT_FALSE(upk.contain("bc"));
            EXPECT_EQ(upk.value("hint").to<std::string>(), "ast-hint");

            auto* re = engine::create();
            re->set_etype("astapp");
            re->set_vtype(2);
            auto r = re->exec(bytes_view(bin), "");
            EXPECT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
            EXPECT_EQ(r.value.to<int_64>(), 49);
            delete re;
        }

        // Encrypted AST-only product
        {
            auto* ce = engine::create();
            ce->set_etype("astapp");
            ce->set_vtype(2);
            compile_options opt;
            opt.compress = cmps;
            opt.target = compile_target::ast;
            opt.enc_key = bytes("ast-secret");
            opt.enc_desc = "ast-k1";
            bytes bin = ce->compile(bytes_view(src), "", opt);
            delete ce;
            ASSERT_FALSE(bin.empty());

            varmap outer;
            ASSERT_TRUE(varsolid::to_varmap(bytes_view(bin), outer));
            EXPECT_TRUE(outer.contain("ast"));
            EXPECT_FALSE(outer.contain("bc"));
            EXPECT_TRUE(outer.contain("enc"));

            std::string inf = engine::prtinf(bytes_view(bin));
            EXPECT_NE(inf.find(";; encrypted: true"), std::string::npos);
            EXPECT_NE(inf.find(";; enc_desc: ast-k1"), std::string::npos);

            // Without key -> refused
            EXPECT_EQ(engine::prtast(bytes_view(bin)).rfind("Error:", 0), 0u);
            EXPECT_EQ(engine::prtbc(bytes_view(bin)).rfind("Error:", 0), 0u);
            varmap upk;
            EXPECT_FALSE(engine::unpack(bytes_view(bin), upk));

            // With key -> works
            bytes k("ast-secret");
            EXPECT_NE(engine::prtast(bytes_view(bin), bytes_view(k)).find("(VAR"),
                      std::string::npos);
            EXPECT_NE(engine::prtbc(bytes_view(bin), false, bytes_view(k)).find("MUL"),
                      std::string::npos);
            ASSERT_TRUE(engine::unpack(bytes_view(bin), upk, bytes_view(k)));
            EXPECT_TRUE(upk.contain("ast"));

            // Runtime without hook -> ImportError
            {
                auto* re = engine::create();
                re->set_etype("astapp");
                re->set_vtype(2);
                EXPECT_EQ(re->exec(bytes_view(bin), "").error, error_type::ImportError);
                delete re;
            }

            // Runtime with verify hook -> succeeds
            {
                verify_hook_ctx ctx;
                ctx.keys["ast-k1"] = "ast-secret";
                auto* re = engine::create();
                re->set_etype("astapp");
                re->set_vtype(2);
                re->set_hook(test_verify_hook, &ctx, 0);
                auto r = re->exec(bytes_view(bin), "");
                EXPECT_EQ(r.error, error_type::NoError) << r.value.to<std::string>("");
                EXPECT_EQ(r.value.to<int_64>(), 49);
                EXPECT_EQ(ctx.verify_calls, 1);
                delete re;
            }

            // Tampering encrypted AST ciphertext (with recomputed sha256) -> ImportError
            {
                varmap tam = outer;
                bytes ast_b = tam.value("ast").to<bytes>();
                ast_b.detach();
                ast_b[0] ^= 0x01;
                tam["ast"] = variant(ast_b);
                varmap info = tam.value("info").to<varmap>();
                info["sha256"] = variant(verify::exec(verify::SHA_256, ast_b));
                tam["info"] = variant(std::move(info));
                bytes bad = varsolid::to_bytes(tam);

                verify_hook_ctx ctx;
                ctx.keys["ast-k1"] = "ast-secret";
                auto* re = engine::create();
                re->set_etype("astapp");
                re->set_vtype(2);
                re->set_hook(test_verify_hook, &ctx, 0);
                EXPECT_EQ(re->exec(bytes_view(bad), "").error, error_type::ImportError);
                delete re;
            }
        }
    }
}
