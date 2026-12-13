/*****************************************************************/ /**
 * \file   ascript_opt.cpp
 * \brief  Bytecode optimization passes: jump threading, peephole, DCE/PC-remap, const-pool compaction
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 *********************************************************************/
#include "ascript_opt.h"
#include <cstring>
#include <limits>
#include <unordered_map>

namespace alx {
    namespace script {

        namespace {

            static_assert(BC_OP_COUNT == 93,
                          "ascript_opt.cpp: update opcode tables when bc_op changes");

            bool is_jump_ins(bc_inst _ins) {
                switch (bc_get_op(_ins)) {
                case BC_JMP:
                case BC_JMP_IF:
                case BC_JMP_IF_NOT:
                case BC_ITER_NEXT:
                case BC_INIT_DEF:
                case BC_JMP_CMP:
                case BC_JMP_CMPI: return true;
                case BC_TRAP: return bc_get_f(_ins) == 2;
                default: return false;
                }
            }

            bool is_uncond_terminator(bc_inst _ins) {
                uint_8 op = bc_get_op(_ins);
                return op == BC_JMP || op == BC_RET || op == BC_THROW;
            }

            bool ins_uses_const(bc_inst _ins) {
                switch (bc_get_op(_ins)) {
                case BC_LOADK:
                case BC_VAR:
                case BC_GET_VAR:
                case BC_SET_VAR:
                case BC_REMOVE_VAR:
                case BC_ASS_VAR:
                case BC_STORE_TARGET:
                case BC_GET_INDEX_VAR:
                case BC_SET_INDEX_VAR:
                case BC_PRE_INC_VAR:
                case BC_PRE_DEC_VAR:
                case BC_POST_INC_VAR:
                case BC_POST_DEC_VAR:
                case BC_DOT_GET:
                case BC_NCALL:
                case BC_CALL:
                case BC_TCALL:
                case BC_ICALL:
                case BC_EXCALL:
                case BC_ECONST:
                case BC_IMPORT:
                case BC_LINK:
                case BC_HERE: return true;
                case BC_TRAP: return bc_get_f(_ins) != 2;
                case BC_INDEX_ASS:
                case BC_INDEX_INC: return (bc_get_f(_ins) & 0x80u) != 0;
                default: return false;
                }
            }

            // Opcodes that write purely to R[A] without reading R[A] or using R[A+1..]
            bool is_pure_dst_a_op(uint_8 _op) {
                switch (_op) {
                case BC_MOV:
                case BC_LOADK:
                case BC_LOADBOOL:
                case BC_LOADI:
                case BC_GET_VAR:
                case BC_GET_UPVAL:
                case BC_GET_REF:
                case BC_ECONST:
                case BC_HERE:
                case BC_DOT_GET:
                case BC_ADD:
                case BC_SUB:
                case BC_MUL:
                case BC_DIV:
                case BC_MOD:
                case BC_LSHIFT:
                case BC_RSHIFT:
                case BC_BIT_AND:
                case BC_BIT_OR:
                case BC_BIT_XOR:
                case BC_UPLUS:
                case BC_UMINUS:
                case BC_BIT_NEG:
                case BC_NOT:
                case BC_EQ:
                case BC_NE:
                case BC_LT:
                case BC_GT:
                case BC_LE:
                case BC_GE:
                case BC_INDEX_GET:
                case BC_NEW_VEC:
                case BC_NEW_LST:
                case BC_NEW_MAP:
                case BC_TYPE_CAST:
                case BC_ADDI: return true;
                default: return false;
                }
            }

            // Conservative check: does _ins read register _r?
            bool ins_may_read_reg(const bc_proto& _p, bc_inst _ins, uint_16 _r) {
                uint_8 op = bc_get_op(_ins);
                uint_16 a = bc_get_a(_ins);
                uint_16 b = bc_get_b(_ins);
                uint_16 c = bc_get_c(_ins);
                switch (op) {
                case BC_NOP:
                case BC_LOADK:
                case BC_LOADNULL:
                case BC_LOADBOOL:
                case BC_LOADI:
                case BC_PUSH_SCOPE:
                case BC_POP_SCOPE:
                case BC_PROT_SCOPE:
                case BC_RESET_SCOPE:
                case BC_GET_VAR:
                case BC_GET_UPVAL:
                case BC_GET_REF:
                case BC_REMOVE_VAR:
                case BC_PRE_INC_VAR:
                case BC_PRE_DEC_VAR:
                case BC_POST_INC_VAR:
                case BC_POST_DEC_VAR:
                case BC_JMP:
                case BC_DOT_GET:
                case BC_DEF:
                case BC_INIT_DEF:
                case BC_ECONST:
                case BC_IMPORT:
                case BC_LINK:
                case BC_HERE: return false;

                case BC_MOV:
                case BC_UPLUS:
                case BC_UMINUS:
                case BC_BIT_NEG:
                case BC_NOT:
                case BC_GET_IVAR:
                case BC_REMOVE_IVAR:
                case BC_ADDI: return b == _r;

                case BC_JMP_CMP: return a == _r || b == _r;
                case BC_JMP_CMPI: return a == _r;

                case BC_VAR:
                case BC_SET_VAR:
                case BC_ASS_VAR:
                case BC_STORE_TARGET:
                case BC_SET_UPVAL:
                case BC_ASS_UPVAL:
                case BC_INC_UPVAL:
                case BC_SET_REF:
                case BC_ASS_REF:
                case BC_INC_REF:
                case BC_JMP_IF:
                case BC_JMP_IF_NOT:
                case BC_ITER_INIT:
                case BC_THROW:
                case BC_UNPACK: return a == _r;

                case BC_RET: return b != 0 && a == _r;

                case BC_TRAP: return bc_get_f(_ins) == 1 && a == _r;

                case BC_ADD:
                case BC_SUB:
                case BC_MUL:
                case BC_DIV:
                case BC_MOD:
                case BC_LSHIFT:
                case BC_RSHIFT:
                case BC_BIT_AND:
                case BC_BIT_OR:
                case BC_BIT_XOR:
                case BC_EQ:
                case BC_NE:
                case BC_LT:
                case BC_GT:
                case BC_LE:
                case BC_GE:
                case BC_INDEX_GET: return b == _r || c == _r;

                case BC_ASS_REG:
                case BC_PRE_INC_REG:
                case BC_PRE_DEC_REG:
                case BC_POST_INC_REG:
                case BC_POST_DEC_REG: return b == _r || c == _r;

                case BC_INDEX_SET: return a == _r || b == _r || c == _r;

                case BC_NEW_VEC:
                case BC_NEW_LST:
                case BC_TYPE_CAST:
                case BC_ENV:
                case BC_EVAL:
                case BC_YIELD:
                    return c > 0 && static_cast<uint_32>(_r) >= b &&
                           static_cast<uint_32>(_r) < static_cast<uint_32>(b) + c;

                case BC_NEW_MAP:
                    return c > 0 && static_cast<uint_32>(_r) >= b &&
                           static_cast<uint_32>(_r) < static_cast<uint_32>(b) + uint_32(c) * 2;

                case BC_SLICE_GET:
                    return static_cast<uint_32>(_r) >= b &&
                           static_cast<uint_32>(_r) < static_cast<uint_32>(b) + 4;

                case BC_CALL:
                case BC_TCALL:
                case BC_EXCALL:
                case BC_NCALL: {
                    uint_8 f = bc_get_f(_ins);
                    if (f & 0x80u) {
                        uint_32 bx = bc_get_bx(_ins);
                        if (bx >= _p.consts.size() || !_p.consts[bx].is_vec()) return true;
                        const varvec& pkg = _p.consts[bx].to<varvec>();
                        if (pkg.size() < 2 || !pkg[1].is_vec()) return true;
                        const varvec& meta = pkg[1].to<varvec>();
                        for (size_t i = 0; i < meta.size(); ++i) {
                            if (meta[i].is<int_64>()) {
                                int_64 tag = meta[i].to<int_64>();
                                if (tag >= 2) {
                                    if (_r == static_cast<uint_16>(tag - 2)) return true;
                                } else {
                                    if (_r == static_cast<uint_16>(a + 1 + i)) return true;
                                }
                            }
                        }
                        return false;
                    }
                    return f > 0 && static_cast<uint_32>(_r) > a &&
                           static_cast<uint_32>(_r) <= static_cast<uint_32>(a) + f;
                }

                default: return true;
                }
            }

            // Conservative check: does _ins definitely overwrite _r without reading it?
            bool ins_overwrites_reg(const bc_proto& _p, bc_inst _ins, uint_16 _r) {
                uint_8 op = bc_get_op(_ins);
                if (op == BC_LOADNULL) {
                    uint_16 a = bc_get_a(_ins);
                    uint_16 cnt = bc_get_b(_ins);
                    return static_cast<uint_32>(_r) >= a &&
                           static_cast<uint_32>(_r) <= static_cast<uint_32>(a) + cnt;
                }
                if ((op == BC_CALL || op == BC_TCALL || op == BC_EXCALL || op == BC_NCALL) &&
                    (bc_get_f(_ins) & 0x80u) == 0) {
                    return bc_get_a(_ins) == _r;
                }
                return is_pure_dst_a_op(op) && bc_get_a(_ins) == _r &&
                       !ins_may_read_reg(_p, _ins, _r);
            }

            // Check if _tmp is provably dead starting at _start_pc within the current basic block
            bool reg_dead_in_block(const bc_proto& _p, const std::vector<uint_8>& _barrier,
                                   size_t _start_pc, uint_16 _tmp) {
                const auto& code = _p.code;
                const size_t n = code.size();
                for (size_t pc = _start_pc; pc < n; ++pc) {
                    if (pc > _start_pc && _barrier[pc]) return false;
                    bc_inst ins = code[pc];
                    if (ins_may_read_reg(_p, ins, _tmp)) return false;
                    if (ins_overwrites_reg(_p, ins, _tmp)) return true;
                    uint_8 op = bc_get_op(ins);
                    if (op == BC_RET || op == BC_THROW) return true;
                    if (is_jump_ins(ins)) return false;
                }
                return true;
            }

            int_64 jump_target(uint_32 _pc, bc_inst _ins) {
                uint_8 op = bc_get_op(_ins);
                int_64 sbx = (op == BC_JMP_CMP || op == BC_JMP_CMPI)
                                 ? static_cast<int_64>(static_cast<int_16>(bc_get_c(_ins)))
                                 : static_cast<int_64>(bc_get_sbx(_ins));
                return static_cast<int_64>(_pc) + 1 + sbx;
            }

            bc_inst retarget_jump(bc_inst _ins, int_64 _diff) {
                uint_8 op = bc_get_op(_ins);
                if (op == BC_JMP_CMP || op == BC_JMP_CMPI) {
                    return bc_enc_abc(op, bc_get_a(_ins), bc_get_b(_ins),
                                      static_cast<uint_16>(static_cast<int_16>(_diff)),
                                      bc_get_f(_ins));
                }
                return bc_enc_asbx(op, bc_get_a(_ins), static_cast<int_32>(_diff),
                                   bc_get_f(_ins));
            }

            void pass_thread_jumps(bc_proto& _p) {
                auto& code = _p.code;
                const size_t n = code.size();
                for (size_t pc = 0; pc < n; ++pc) {
                    bc_inst ins = code[pc];
                    if (!is_jump_ins(ins)) continue;

                    uint_8 op = bc_get_op(ins);
                    int_64 orig_t = jump_target(static_cast<uint_32>(pc), ins);
                    const bool orig_back = orig_t <= static_cast<int_64>(pc);
                    const bool has_ckpt = (op == BC_JMP || op == BC_JMP_IF || op == BC_JMP_IF_NOT ||
                                           op == BC_JMP_CMP || op == BC_JMP_CMPI);
                    int_64 t = orig_t;

                    // Follow unconditional BC_JMP chains while preserving backward-edge checkpoint semantics
                    for (int hop = 0; hop < 32; ++hop) {
                        if (t < 0 || static_cast<size_t>(t) >= n) break;
                        bc_inst tins = code[static_cast<size_t>(t)];
                        if (bc_get_op(tins) != BC_JMP) break;
                        int_64 next_t = jump_target(static_cast<uint_32>(t), tins);
                        if (next_t == t) break;
                        if (orig_back && next_t > static_cast<int_64>(pc)) break;
                        if (next_t <= t && (!has_ckpt || (!orig_back && next_t > static_cast<int_64>(pc))))
                            break;
                        t = next_t;
                    }

                    // Only unconditional BC_JMP +0 is a pure no-op; conditional jumps enforce to_bool_strict
                    if (t == static_cast<int_64>(pc) + 1 && op == BC_JMP) {
                        code[pc] = bc_enc_abc(BC_NOP, 0);
                        continue;
                    }

                    if (t != orig_t) {
                        int_64 diff = t - (static_cast<int_64>(pc) + 1);
                        const bool short_jmp = (op == BC_JMP_CMP || op == BC_JMP_CMPI);
                        if (short_jmp ? (diff >= -32768 && diff <= 32767)
                                      : (diff >= std::numeric_limits<int_32>::min() &&
                                         diff <= std::numeric_limits<int_32>::max())) {
                            code[pc] = retarget_jump(ins, diff);
                        }
                    }
                }
            }

            void build_barriers(const bc_proto& _p, std::vector<uint_8>& _barrier,
                                uint_16& _num_locals) {
                const size_t n = _p.code.size();
                _barrier.assign(n + 1, 0);
                for (size_t pc = 0; pc < n; ++pc) {
                    if (is_jump_ins(_p.code[pc])) {
                        int_64 t = jump_target(static_cast<uint_32>(pc), _p.code[pc]);
                        if (t >= 0 && static_cast<size_t>(t) <= n)
                            _barrier[static_cast<size_t>(t)] = 1;
                    }
                }
                for (const auto& h : _p.handlers) {
                    if (h.pc_start <= n) _barrier[h.pc_start] = 1;
                    if (h.pc_end <= n) _barrier[h.pc_end] = 1;
                    if (h.catch_pc <= n) _barrier[h.catch_pc] = 1;
                }
                _num_locals = 0;
                for (const auto& loc : _p.locals) {
                    if (loc.start_pc <= n) _barrier[loc.start_pc] = 1;
                    if (loc.end_pc != 0xFFFFFFFFu && loc.end_pc <= n) _barrier[loc.end_pc] = 1;
                    if (loc.reg + 1 > _num_locals) _num_locals = static_cast<uint_16>(loc.reg + 1);
                }
            }

            bool is_local_reg_at(const bc_proto& _p, uint_16 _num_locals, size_t _pc,
                                 uint_16 _reg) {
                if ((_p.flags & BCF_CLEAN) != 0) return _reg < _num_locals;
                if (_reg >= _num_locals) return false;
                for (const auto& loc : _p.locals) {
                    if (loc.reg == _reg && _pc + 2 >= loc.start_pc && _pc < loc.end_pc) return true;
                }
                return false;
            }

            void pass_peephole(bc_proto& _p) {
                auto& code = _p.code;
                const size_t n = code.size();
                if (n == 0) return;

                std::vector<uint_8> barrier;
                uint_16 num_locals = 0;
                build_barriers(_p, barrier, num_locals);

                for (size_t pc = 0; pc < n; ++pc) {
                    bc_inst ins = code[pc];
                    uint_8 op = bc_get_op(ins);
                    if (op == BC_MOV && bc_get_a(ins) == bc_get_b(ins)) {
                        code[pc] = bc_enc_abc(BC_NOP, 0);
                        continue;
                    }

                    if (pc + 1 < n && !barrier[pc + 1] && is_pure_dst_a_op(op)) {
                        bc_inst next = code[pc + 1];
                        if (bc_get_op(next) == BC_MOV) {
                            uint_16 tmp = bc_get_a(ins);
                            uint_16 dst = bc_get_a(next);
                            if (bc_get_b(next) == tmp && !is_local_reg_at(_p, num_locals, pc, tmp) &&
                                !ins_may_read_reg(_p, ins, dst) &&
                                reg_dead_in_block(_p, barrier, pc + 2, tmp)) {
                                // Rewrite ins to write directly to dst and drop the redundant MOV
                                bc_inst rewritten =
                                    (ins & ~(uint_64(0xFFFFu) << 16)) | (uint_64(dst) << 16);
                                code[pc] = rewritten;
                                code[pc + 1] = bc_enc_abc(BC_NOP, 0);
                            }
                        }
                    }
                }
            }

            void pass_fold_consts(bc_proto& _p) {
                auto& code = _p.code;
                const size_t n = code.size();
                if (n < 2) return;

                std::vector<uint_8> barrier;
                uint_16 num_locals = 0;
                build_barriers(_p, barrier, num_locals);

                for (size_t pc = 0; pc + 1 < n; ++pc) {
                    bc_inst ins0 = code[pc];
                    if (bc_get_op(ins0) != BC_LOADI) continue;
                    uint_16 r1 = bc_get_a(ins0);
                    if (is_local_reg_at(_p, num_locals, pc, r1) || barrier[pc + 1]) continue;
                    int_64 v1 = static_cast<int_64>(bc_get_sbx(ins0));

                    bc_inst ins1 = code[pc + 1];
                    uint_8 op1 = bc_get_op(ins1);

                    // Unary constant fold: LOADI r1, v1 + UMINUS/UPLUS/BIT_NEG/NOT dst, r1
                    if ((op1 == BC_UMINUS || op1 == BC_UPLUS || op1 == BC_BIT_NEG ||
                         op1 == BC_NOT) &&
                        bc_get_b(ins1) == r1) {
                        uint_16 dst = bc_get_a(ins1);
                        if (dst == r1 || reg_dead_in_block(_p, barrier, pc + 2, r1)) {
                            if (op1 == BC_NOT) {
                                code[pc] = bc_enc_abc(BC_NOP, 0);
                                code[pc + 1] = bc_enc_abc(BC_LOADBOOL, dst, v1 == 0 ? 1u : 0u);
                                ++pc;
                                continue;
                            }
                            int_64 res = (op1 == BC_UPLUS) ? v1 : (op1 == BC_UMINUS ? -v1 : ~v1);
                            if (res >= std::numeric_limits<int_32>::min() &&
                                res <= std::numeric_limits<int_32>::max()) {
                                code[pc] = bc_enc_abc(BC_NOP, 0);
                                code[pc + 1] =
                                    bc_enc_asbx(BC_LOADI, dst, static_cast<int_32>(res));
                                ++pc;
                                continue;
                            }
                        }
                    }

                    // Binary constant fold: LOADI r1, v1 + LOADI r2, v2 + BINOP dst, r1, r2
                    if (op1 == BC_LOADI && pc + 2 < n && !barrier[pc + 2]) {
                        uint_16 r2 = bc_get_a(ins1);
                        if (is_local_reg_at(_p, num_locals, pc + 1, r2) || r2 == r1) continue;
                        int_64 v2 = static_cast<int_64>(bc_get_sbx(ins1));
                        bc_inst ins2 = code[pc + 2];
                        uint_8 op2 = bc_get_op(ins2);
                        if (bc_get_b(ins2) != r1 || bc_get_c(ins2) != r2) continue;
                        uint_16 dst = bc_get_a(ins2);
                        if ((dst != r1 && !reg_dead_in_block(_p, barrier, pc + 3, r1)) ||
                            (dst != r2 && !reg_dead_in_block(_p, barrier, pc + 3, r2)))
                            continue;

                        bool is_bool = false;
                        bool bres = false;
                        bool ok = true;
                        int_64 res = 0;
                        switch (op2) {
                        case BC_ADD: res = v1 + v2; break;
                        case BC_SUB: res = v1 - v2; break;
                        case BC_MUL: res = v1 * v2; break;
                        case BC_DIV:
                            if (v2 == 0) ok = false;
                            else res = v1 / v2;
                            break;
                        case BC_MOD:
                            if (v2 == 0) ok = false;
                            else res = v1 % v2;
                            break;
                        case BC_BIT_AND: res = v1 & v2; break;
                        case BC_BIT_OR: res = v1 | v2; break;
                        case BC_BIT_XOR: res = v1 ^ v2; break;
                        case BC_LSHIFT:
                            if (v2 < 0 || v2 >= 31 || v1 < 0) ok = false;
                            else res = v1 << v2;
                            break;
                        case BC_RSHIFT:
                            if (v2 < 0 || v2 >= 63) ok = false;
                            else res = v1 >> v2;
                            break;
                        case BC_EQ:
                            is_bool = true;
                            bres = (v1 == v2);
                            break;
                        case BC_NE:
                            is_bool = true;
                            bres = (v1 != v2);
                            break;
                        case BC_LT:
                            is_bool = true;
                            bres = (v1 < v2);
                            break;
                        case BC_GT:
                            is_bool = true;
                            bres = (v1 > v2);
                            break;
                        case BC_LE:
                            is_bool = true;
                            bres = (v1 <= v2);
                            break;
                        case BC_GE:
                            is_bool = true;
                            bres = (v1 >= v2);
                            break;
                        default: ok = false; break;
                        }
                        if (!ok) continue;
                        if (is_bool) {
                            code[pc] = bc_enc_abc(BC_NOP, 0);
                            code[pc + 1] = bc_enc_abc(BC_NOP, 0);
                            code[pc + 2] = bc_enc_abc(BC_LOADBOOL, dst, bres ? 1u : 0u);
                            pc += 2;
                        } else if (res >= std::numeric_limits<int_32>::min() &&
                                   res <= std::numeric_limits<int_32>::max()) {
                            code[pc] = bc_enc_abc(BC_NOP, 0);
                            code[pc + 1] = bc_enc_abc(BC_NOP, 0);
                            code[pc + 2] = bc_enc_asbx(BC_LOADI, dst, static_cast<int_32>(res));
                            pc += 2;
                        }
                    }
                }
            }

            void pass_fuse_jmp_cmpi(bc_proto& _p) {
                auto& code = _p.code;
                const size_t n = code.size();
                if (n < 2) return;

                std::vector<uint_8> barrier;
                uint_16 num_locals = 0;
                build_barriers(_p, barrier, num_locals);

                for (size_t pc = 0; pc + 1 < n; ++pc) {
                    if (barrier[pc + 1]) continue;
                    bc_inst ins0 = code[pc];
                    bc_inst ins1 = code[pc + 1];
                    if (bc_get_op(ins0) != BC_LOADI || bc_get_op(ins1) != BC_JMP_CMP) continue;
                    uint_16 tmp = bc_get_a(ins0);
                    int_32 imm = bc_get_sbx(ins0);
                    uint_16 lhs = bc_get_a(ins1);
                    uint_16 rhs = bc_get_b(ins1);
                    if (is_local_reg_at(_p, num_locals, pc, tmp) || rhs != tmp || lhs == tmp ||
                        imm < -32768 || imm > 32767)
                        continue;
                    int_64 old_t = jump_target(static_cast<uint_32>(pc + 1), ins1);
                    int_64 new_diff = old_t - (static_cast<int_64>(pc) + 1);
                    if (new_diff < -32768 || new_diff > 32767 || old_t < 0 ||
                        static_cast<size_t>(old_t) > n)
                        continue;
                    if (!reg_dead_in_block(_p, barrier, pc + 2, tmp) ||
                        !reg_dead_in_block(_p, barrier, static_cast<size_t>(old_t), tmp))
                        continue;
                    code[pc] = bc_enc_abc(BC_JMP_CMPI, lhs,
                                          static_cast<uint_16>(static_cast<int_16>(imm)),
                                          static_cast<uint_16>(static_cast<int_16>(new_diff)),
                                          bc_get_f(ins1));
                    code[pc + 1] = bc_enc_abc(BC_NOP, 0);
                    ++pc;
                }
            }

            void pass_fuse_ops(bc_proto& _p) {
                auto& code = _p.code;
                const size_t n = code.size();
                if (n < 2) return;

                std::vector<uint_8> barrier;
                uint_16 num_locals = 0;
                build_barriers(_p, barrier, num_locals);

                for (size_t pc = 0; pc + 1 < n; ++pc) {
                    if (barrier[pc + 1]) continue;
                    bc_inst ins0 = code[pc];
                    bc_inst ins1 = code[pc + 1];
                    uint_8 op0 = bc_get_op(ins0);
                    uint_8 op1 = bc_get_op(ins1);

                    // LOADI tmp, imm + ADD/SUB dst, lhs, tmp -> ADDI dst, lhs, +-imm
                    if (op0 == BC_LOADI && (op1 == BC_ADD || op1 == BC_SUB)) {
                        uint_16 tmp = bc_get_a(ins0);
                        int_32 imm = bc_get_sbx(ins0);
                        uint_16 dst = bc_get_a(ins1);
                        uint_16 lhs = bc_get_b(ins1);
                        uint_16 rhs = bc_get_c(ins1);
                        if (!is_local_reg_at(_p, num_locals, pc, tmp) && rhs == tmp && lhs != tmp &&
                            imm >= -32767 && imm <= 32767 &&
                            (dst == tmp || reg_dead_in_block(_p, barrier, pc + 2, tmp))) {
                            int_16 eff_imm = static_cast<int_16>(op1 == BC_ADD ? imm : -imm);
                            uint_8 f = op1 == BC_ADD ? 0u : 1u;
                            code[pc] = bc_enc_abc(BC_ADDI, dst, lhs,
                                                  static_cast<uint_16>(eff_imm), f);
                            code[pc + 1] = bc_enc_abc(BC_NOP, 0);
                            ++pc;
                            continue;
                        }
                    }

                    // CMP tmp, a, b + JMP_IF[_NOT] tmp, sbx -> JMP_CMP a, b, sbx+1
                    if ((op1 == BC_JMP_IF || op1 == BC_JMP_IF_NOT) &&
                        (op0 == BC_EQ || op0 == BC_NE || op0 == BC_LT || op0 == BC_GT ||
                         op0 == BC_LE || op0 == BC_GE)) {
                        uint_16 tmp = bc_get_a(ins0);
                        if (!is_local_reg_at(_p, num_locals, pc, tmp) && bc_get_a(ins1) == tmp) {
                            int_64 old_t = jump_target(static_cast<uint_32>(pc + 1), ins1);
                            int_64 new_diff = old_t - (static_cast<int_64>(pc) + 1);
                            if (new_diff >= -32768 && new_diff <= 32767 && old_t >= 0 &&
                                static_cast<size_t>(old_t) <= n &&
                                reg_dead_in_block(_p, barrier, pc + 2, tmp) &&
                                reg_dead_in_block(_p, barrier, static_cast<size_t>(old_t), tmp)) {
                                uint_8 cmp_code = 0;
                                if (op0 == BC_EQ) cmp_code = bc_get_f(ins0) == 1 ? 6u : 0u;
                                else if (op0 == BC_NE) cmp_code = 1u;
                                else if (op0 == BC_LT) cmp_code = 2u;
                                else if (op0 == BC_GT) cmp_code = 3u;
                                else if (op0 == BC_LE) cmp_code = 4u;
                                else cmp_code = 5u;
                                if (op1 == BC_JMP_IF_NOT) cmp_code |= 8u;
                                code[pc] = bc_enc_abc(
                                    BC_JMP_CMP, bc_get_b(ins0), bc_get_c(ins0),
                                    static_cast<uint_16>(static_cast<int_16>(new_diff)), cmp_code);
                                code[pc + 1] = bc_enc_abc(BC_NOP, 0);
                                ++pc;
                                continue;
                            }
                        }
                    }
                }
            }

            void pass_compact_code(bc_proto& _p) {
                auto& code = _p.code;
                const size_t n = code.size();
                if (n == 0) return;

                // Fixed-point CFG reachability from pc=0 and reachable try-block handlers
                std::vector<uint_8> reach(n, 0);
                std::vector<size_t> work;
                work.reserve(n);
                reach[0] = 1;
                work.push_back(0);

                auto mark = [&](int_64 _t) {
                    if (_t >= 0 && static_cast<size_t>(_t) < n && !reach[static_cast<size_t>(_t)]) {
                        reach[static_cast<size_t>(_t)] = 1;
                        work.push_back(static_cast<size_t>(_t));
                    }
                };

                bool changed = true;
                while (changed) {
                    changed = false;
                    while (!work.empty()) {
                        size_t pc = work.back();
                        work.pop_back();
                        bc_inst ins = code[pc];
                        if (is_jump_ins(ins)) mark(jump_target(static_cast<uint_32>(pc), ins));
                        if (!is_uncond_terminator(ins)) mark(static_cast<int_64>(pc) + 1);
                    }
                    for (const auto& h : _p.handlers) {
                        if (h.catch_pc >= n || reach[h.catch_pc]) continue;
                        uint_32 hi = h.pc_end < n ? h.pc_end : static_cast<uint_32>(n);
                        for (uint_32 p = h.pc_start; p < hi; ++p) {
                            if (reach[p]) {
                                mark(h.catch_pc);
                                changed = true;
                                break;
                            }
                        }
                    }
                }

                // Keep reachable non-NOP instructions
                std::vector<uint_8> keep(n, 0);
                size_t kept = 0;
                for (size_t pc = 0; pc < n; ++pc) {
                    if (reach[pc] && bc_get_op(code[pc]) != BC_NOP) {
                        keep[pc] = 1;
                        ++kept;
                    }
                }
                if (kept == n) return;

                // Map every old_pc in [0..n] to its new_pc (dead slots map to the next live slot)
                std::vector<uint_32> pc_map(n + 1, 0);
                uint_32 cur = 0;
                for (size_t pc = 0; pc < n; ++pc) {
                    pc_map[pc] = cur;
                    if (keep[pc]) ++cur;
                }
                pc_map[n] = cur;

                std::vector<bc_inst> new_code;
                new_code.reserve(kept);
                for (size_t pc = 0; pc < n; ++pc) {
                    if (!keep[pc]) continue;
                    bc_inst ins = code[pc];
                    if (is_jump_ins(ins)) {
                        int_64 old_t = jump_target(static_cast<uint_32>(pc), ins);
                        uint_32 new_t = (old_t >= 0 && static_cast<size_t>(old_t) <= n)
                                            ? pc_map[static_cast<size_t>(old_t)]
                                            : cur;
                        uint_32 new_pc = static_cast<uint_32>(new_code.size());
                        int_64 diff =
                            static_cast<int_64>(new_t) - (static_cast<int_64>(new_pc) + 1);
                        ins = retarget_jump(ins, diff);
                    }
                    new_code.push_back(ins);
                }
                code = std::move(new_code);

                // Remap lines: preserve last line entry per compacted PC (matches upper_bound lookup)
                if (!_p.lines.empty()) {
                    std::vector<bc_line> new_lines;
                    new_lines.reserve(_p.lines.size());
                    for (auto ln : _p.lines) {
                        uint_32 np = ln.pc <= n ? pc_map[ln.pc] : cur;
                        if (np >= cur) continue;
                        ln.pc = np;
                        if (!new_lines.empty() && new_lines.back().pc == np)
                            new_lines.back() = ln;
                        else
                            new_lines.push_back(ln);
                    }
                    _p.lines = std::move(new_lines);
                }

                // Remap try/catch handlers; drop handlers whose protected range became empty
                if (!_p.handlers.empty()) {
                    std::vector<bc_handler> new_handlers;
                    new_handlers.reserve(_p.handlers.size());
                    for (auto h : _p.handlers) {
                        uint_32 ns = h.pc_start <= n ? pc_map[h.pc_start] : cur;
                        uint_32 ne = h.pc_end <= n ? pc_map[h.pc_end] : cur;
                        if (ns >= ne) continue;
                        h.pc_start = ns;
                        h.pc_end = ne;
                        h.catch_pc = h.catch_pc <= n ? pc_map[h.catch_pc] : cur;
                        new_handlers.push_back(h);
                    }
                    _p.handlers = std::move(new_handlers);
                }

                // Remap local variable live ranges
                for (auto& loc : _p.locals) {
                    loc.start_pc = loc.start_pc <= n ? pc_map[loc.start_pc] : cur;
                    if (loc.end_pc != 0xFFFFFFFFu)
                        loc.end_pc = loc.end_pc <= n ? pc_map[loc.end_pc] : cur;
                }
            }

            struct scalar_const_key {
                uint_8 tag = 0;
                uint_64 bits = 0;
                std::string str;

                bool operator==(const scalar_const_key& _o) const {
                    return tag == _o.tag && bits == _o.bits && str == _o.str;
                }
            };

            struct scalar_const_hash {
                size_t operator()(const scalar_const_key& _k) const noexcept {
                    size_t h = static_cast<size_t>(_k.tag) * 1315423911u;
                    h ^= std::hash<uint_64>()(_k.bits) + 0x9e3779b9u + (h << 6) + (h >> 2);
                    if (!_k.str.empty())
                        h ^= std::hash<std::string>()(_k.str) + 0x9e3779b9u + (h << 6) + (h >> 2);
                    return h;
                }
            };

            bool make_scalar_key(const variant& _v, scalar_const_key& _out) {
                if (_v.null()) {
                    _out.tag = 0;
                    return true;
                }
                if (_v.is<bool>()) {
                    _out.tag = 1;
                    _out.bits = _v.to<bool>() ? 1u : 0u;
                    return true;
                }
                if (_v.is<int_64>()) {
                    _out.tag = 2;
                    _out.bits = static_cast<uint_64>(_v.to<int_64>());
                    return true;
                }
                if (_v.is<uint_64>()) {
                    _out.tag = 3;
                    _out.bits = _v.to<uint_64>();
                    return true;
                }
                if (_v.is<double>()) {
                    _out.tag = 4;
                    double d = _v.to<double>();
                    std::memcpy(&_out.bits, &d, sizeof(d));
                    return true;
                }
                if (_v.is<std::string>()) {
                    _out.tag = 5;
                    _out.str = _v.to<std::string>();
                    return true;
                }
                return false;
            }

            void pass_compact_consts(bc_proto& _p) {
                const size_t cn = _p.consts.size();
                if (cn == 0) return;

                const bool is_clean = (_p.flags & BCF_CLEAN) != 0;
                std::vector<uint_8> used(cn, 0);
                for (bc_inst ins : _p.code) {
                    if (ins_uses_const(ins)) {
                        uint_32 bx = bc_get_bx(ins);
                        if (bx < cn) used[bx] = 1;
                    }
                }
                if (!is_clean) {
                    for (const auto& h : _p.handlers) {
                        if (h.catch_var_k != BC_NO_CATCH_VAR && h.catch_var_k < cn)
                            used[h.catch_var_k] = 1;
                    }
                }

                std::vector<uint_32> remap(cn, 0);
                std::vector<variant> new_consts;
                new_consts.reserve(cn);
                std::unordered_map<scalar_const_key, uint_32, scalar_const_hash> dedup;
                dedup.reserve(cn);

                for (size_t i = 0; i < cn; ++i) {
                    if (!used[i]) continue;
                    scalar_const_key key;
                    if (make_scalar_key(_p.consts[i], key)) {
                        auto it = dedup.find(key);
                        if (it != dedup.end()) {
                            remap[i] = it->second;
                            continue;
                        }
                        uint_32 ni = static_cast<uint_32>(new_consts.size());
                        dedup.emplace(std::move(key), ni);
                        new_consts.push_back(std::move(_p.consts[i]));
                        remap[i] = ni;
                    } else {
                        uint_32 ni = static_cast<uint_32>(new_consts.size());
                        new_consts.push_back(std::move(_p.consts[i]));
                        remap[i] = ni;
                    }
                }

                if (new_consts.size() == cn) {
                    _p.consts = std::move(new_consts);
                    return;
                }

                _p.consts = std::move(new_consts);
                for (bc_inst& ins : _p.code) {
                    if (ins_uses_const(ins)) {
                        uint_32 bx = bc_get_bx(ins);
                        if (bx < cn)
                            ins = bc_enc_abx(bc_get_op(ins), bc_get_a(ins), remap[bx],
                                             bc_get_f(ins));
                    }
                }
                if (!is_clean) {
                    for (auto& h : _p.handlers) {
                        if (h.catch_var_k != BC_NO_CATCH_VAR && h.catch_var_k < cn)
                            h.catch_var_k = remap[h.catch_var_k];
                    }
                }
            }

        }

        void opt_proto(bc_proto& _proto) {
            if (_proto.code.empty()) return;
            pass_thread_jumps(_proto);
            pass_peephole(_proto);
            pass_compact_code(_proto);
            pass_fold_consts(_proto);
            pass_compact_code(_proto);
            pass_fuse_ops(_proto);
            pass_compact_code(_proto);
            pass_fuse_jmp_cmpi(_proto);
            pass_compact_code(_proto);
            pass_compact_consts(_proto);
        }

        void opt_module(bc_module& _mod) {
            for (auto& p : _mod.protos) opt_proto(p);
        }

    }
}
