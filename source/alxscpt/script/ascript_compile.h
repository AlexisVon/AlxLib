/*****************************************************************/ /**
 * \file   ascript_compile.h
 * \brief  Script compile pipeline — import resolve, module embed, binary output
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#ifndef _ALEXIS_SCRIPT_COMPILE_H_
#define _ALEXIS_SCRIPT_COMPILE_H_

#include "abytes.h"
#include "ascript.h"
#include "ascript_base.h"
#include "ascript_bc.h"
#include <list>
#include <string>

namespace alx {
    namespace script {

        struct compile_result {
            // Module key ("@" + 16 hex of path+content hash) -> varmap {path, resolved, ast}
            script_map_readmore<std::string, variant> modules;
            // Paths nothing resolved: a non-empty list marks the product not self-contained
            std::list<std::string> imports;
            std::list<std::string> links;
        };

        // Top level of _ast only, no resolution: each O_IMPORT/O_LINK path lands as written
        void collect_deps(const varvec& _ast, compile_result& _out);

        // Re-verifies info.sha256 (and GCM tag when encrypted) and caps info.size at 512MB
        bool decompress_inner(const varmap& _outer, varvec& _out_ast,
                              varmap& _out_modules, const bytes_view& _key = bytes_view());

        // An empty _file, no modules and an empty _hint leave their outer keys out entirely.
        // When _enc_key is non-empty, ast is AES-256-GCM encrypted with an internal random salt & nonce.
        bytes make_compile_binary(const std::string& _file, const varvec& _ast,
                                  const std::string& _etype, uint_64 _vtype,
                                  const compile_result& _result, bool _cmps,
                                  const bytes_view& _hint = {},
                                  const bytes_view& _enc_key = bytes_view(),
                                  const std::string& _enc_desc = std::string());

        // Bytecode .axp variant: writes outer["bc"]; when _debug_ast is non-null, also writes independent outer["ast"].
        // When _enc_key is non-empty, bc & ast are AES-256-GCM encrypted with an internal random salt & per-section nonces.
        bytes make_bc_compile_binary(const std::string& _file, const bc_package& _pkg,
                                     const std::string& _etype, uint_64 _vtype,
                                     const compile_result& _result, bool _cmps,
                                     const bytes_view& _hint = {},
                                     const varvec* _debug_ast = nullptr,
                                     const bytes_view& _enc_key = bytes_view(),
                                     const std::string& _enc_desc = std::string());

        // Verifies info.bc_sha256 (and GCM tag when encrypted) and decodes outer["bc"] without touching outer["ast"]
        bool decompress_bc_inner(const varmap& _outer, bc_package& _out_pkg,
                                 const bytes_view& _key = bytes_view());

        // Outer header only: the inner payload is never decompressed here
        bool get_dependencies(const bytes_view& _data, compile_result& _out);

        bool unpack(const bytes_view& _data, varmap& _out,
                    const bytes_view& _key = bytes_view());

        // _eng is a fallback only: plain source is lexed and parsed here first
        std::string prtast(const bytes_view& _data, class engine* _eng = nullptr,
                           const bytes_view& _key = bytes_view());
        std::string prtbc(const bytes_view& _data, bool _opt = true,
                          const bytes_view& _key = bytes_view());
        std::string prtinf(const bytes_view& _data);
        bytes prtfmt(const bytes_view& _data);

    }
}

#endif
