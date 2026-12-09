/*****************************************************************/ /**
 * \file   ascript_bc.h
 * \brief  64-bit fixed-width bytecode codec, module/proto structures & disassembler
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#ifndef _ALEXIS_SCRIPT_BC_H_
#define _ALEXIS_SCRIPT_BC_H_

#include "abytes.h"
#include "ascript_base.h"
#include "ascript_enum.h"
#include <string>
#include <vector>

namespace alx {
    namespace script {

        using bc_inst = uint_64;

        static constexpr uint_16 BC_FORMAT_VERSION = 2;
        static constexpr uint_16 BC_MAX_REGS = 65000;
        static constexpr uint_32 BC_MAX_CONSTS = 0x00FFFFFFu;
        static constexpr uint_32 BC_MAX_PROTOS = 0x000FFFFFu;
        static constexpr uint_32 BC_NO_CATCH_VAR = 0xFFFFFFFFu;

        // 64-bit layout: [C:16][B:16][A:16][F:8][OP:8] or [Bx/sBx:32][A:16][F:8][OP:8]
        inline constexpr bc_inst bc_enc_abc(uint_8 _op, uint_16 _a, uint_16 _b = 0,
                                            uint_16 _c = 0, uint_8 _f = 0) {
            return static_cast<bc_inst>(_op) | (static_cast<bc_inst>(_f) << 8) |
                   (static_cast<bc_inst>(_a) << 16) | (static_cast<bc_inst>(_b) << 32) |
                   (static_cast<bc_inst>(_c) << 48);
        }

        inline constexpr bc_inst bc_enc_abx(uint_8 _op, uint_16 _a, uint_32 _bx, uint_8 _f = 0) {
            return static_cast<bc_inst>(_op) | (static_cast<bc_inst>(_f) << 8) |
                   (static_cast<bc_inst>(_a) << 16) | (static_cast<bc_inst>(_bx) << 32);
        }

        inline constexpr bc_inst bc_enc_asbx(uint_8 _op, uint_16 _a, int_32 _sbx, uint_8 _f = 0) {
            return bc_enc_abx(_op, _a, static_cast<uint_32>(_sbx), _f);
        }

        inline constexpr uint_8 bc_get_op(bc_inst _i) { return static_cast<uint_8>(_i & 0xFFu); }
        inline constexpr uint_8 bc_get_f(bc_inst _i) { return static_cast<uint_8>((_i >> 8) & 0xFFu); }
        inline constexpr uint_16 bc_get_a(bc_inst _i) { return static_cast<uint_16>((_i >> 16) & 0xFFFFu); }
        inline constexpr uint_16 bc_get_b(bc_inst _i) { return static_cast<uint_16>((_i >> 32) & 0xFFFFu); }
        inline constexpr uint_16 bc_get_c(bc_inst _i) { return static_cast<uint_16>((_i >> 48) & 0xFFFFu); }
        inline constexpr uint_32 bc_get_bx(bc_inst _i) { return static_cast<uint_32>(_i >> 32); }
        inline constexpr int_32 bc_get_sbx(bc_inst _i) {
            return static_cast<int_32>(static_cast<uint_32>(_i >> 32));
        }

        struct bc_line {
            uint_32 pc = 0;
            uint_32 row = 0;
            uint_32 col = 0;
            uint_32 ofst = 0;

            bc_line() = default;
            bc_line(uint_32 _pc, uint_32 _row = 0, uint_32 _col = 0, uint_32 _ofst = 0)
                : pc(_pc), row(_row), col(_col), ofst(_ofst) {}
        };

        struct bc_handler {
            uint_32 pc_start = 0;
            uint_32 pc_end = 0;
            uint_32 catch_pc = 0;
            uint_32 catch_var_k = BC_NO_CATCH_VAR;
            uint_16 scope_depth = 0;

            bc_handler() = default;
            bc_handler(uint_32 _pc_start, uint_32 _pc_end = 0, uint_32 _catch_pc = 0,
                       uint_32 _catch_var_k = BC_NO_CATCH_VAR, uint_16 _scope_depth = 0)
                : pc_start(_pc_start), pc_end(_pc_end), catch_pc(_catch_pc),
                  catch_var_k(_catch_var_k), scope_depth(_scope_depth) {}
        };

        struct bc_local {
            std::string name;
            uint_16 reg = 0;
            uint_32 start_pc = 0;
            uint_32 end_pc = 0xFFFFFFFFu;

            bool operator==(const bc_local& _o) const {
                return name == _o.name && reg == _o.reg && start_pc == _o.start_pc &&
                       end_pc == _o.end_pc;
            }
        };

        struct bc_proto {
            std::string name;
            std::vector<std::string> params;
            std::vector<uint_8> param_has_def;
            std::vector<bc_local> locals;
            std::vector<bc_inst> code;
            std::vector<variant> consts;
            std::vector<bc_line> lines;
            std::vector<bc_handler> handlers;
            uint_16 max_regs = 0;
            uint_8 flags = BCF_NONE;
            uint_64 uid = 0;

            bool find_line(uint_32 _pc, src_pos& _out) const;
            int_32 find_local_at(const std::string& _name, uint_32 _pc) const;
        };

        struct bc_module {
            // protos[0] is the module top-level script; subsequent entries are def prototypes
            std::vector<bc_proto> protos;
            bool empty() const { return protos.empty(); }
        };

        struct bc_embedded_mod {
            std::string key;
            std::string path;
            std::string resolved;
            bytes bc_bytes;
        };

        struct bc_package {
            bc_module main_mod;
            std::vector<bc_embedded_mod> modules;
        };

        uint_64 bc_next_proto_uid();

        bool bc_encode(const bc_module& _mod, bytes& _out);
        bool bc_decode(const bytes_view& _data, bc_module& _out);

        bool bc_encode_package(const bc_package& _pkg, bytes& _out);
        bool bc_decode_package(const bytes_view& _data, bc_package& _out);

        std::string bc_disasm_proto(const bc_proto& _proto, uint_32 _index = 0);
        std::string bc_disasm_module(const bc_module& _mod);

    }
}

#endif
