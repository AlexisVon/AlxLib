/*****************************************************************/ /**
 * \file   ascript_bc.cpp
 * \brief  Bytecode binary codec, line lookup & disassembler
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#include "ascript_bc.h"
#include "ascript_utils.h"
#include <algorithm>
#include <atomic>
#include <cstring>

namespace alx {
    namespace script {

        namespace {

            constexpr uint_8 k_mod_magic[4] = {'A', 'L', 'X', 'B'};
            constexpr uint_8 k_pkg_magic[4] = {'A', 'L', 'X', 'P'};
            constexpr uint_32 k_max_nest = 64;
            constexpr uint_32 k_max_embed_mods = 65536;

            enum bc_const_tag : uint_8 {
                BCT_NULL = 0,
                BCT_BOOL = 1,
                BCT_INT64 = 2,
                BCT_UINT64 = 3,
                BCT_DOUBLE = 4,
                BCT_STRING = 5,
                BCT_BYTES = 6,
                BCT_UINT8 = 7,
                BCT_VARVEC = 8,
                BCT_VARMAP = 9,
            };

            struct bc_writer {
                std::vector<uint_8> buf;

                void write_raw(const void* _p, size_t _n) {
                    if (_n == 0) return;
                    const uint_8* src = static_cast<const uint_8*>(_p);
                    buf.insert(buf.end(), src, src + _n);
                }

                void write_u8(uint_8 _v) { buf.push_back(_v); }

                void write_u16(uint_16 _v) {
                    buf.push_back(static_cast<uint_8>(_v & 0xFFu));
                    buf.push_back(static_cast<uint_8>((_v >> 8) & 0xFFu));
                }

                void write_u32(uint_32 _v) {
                    buf.push_back(static_cast<uint_8>(_v & 0xFFu));
                    buf.push_back(static_cast<uint_8>((_v >> 8) & 0xFFu));
                    buf.push_back(static_cast<uint_8>((_v >> 16) & 0xFFu));
                    buf.push_back(static_cast<uint_8>((_v >> 24) & 0xFFu));
                }

                void write_u64(uint_64 _v) {
                    for (int i = 0; i < 8; ++i)
                        buf.push_back(static_cast<uint_8>((_v >> (i * 8)) & 0xFFu));
                }

                bool write_str(const std::string& _s) {
                    if (_s.size() > 0xFFFFFFFFu) return false;
                    write_u32(static_cast<uint_32>(_s.size()));
                    write_raw(_s.data(), _s.size());
                    return true;
                }

                bool write_bytes(const bytes& _b) {
                    if (_b.size() > 0xFFFFFFFFu) return false;
                    write_u32(static_cast<uint_32>(_b.size()));
                    if (!_b.empty()) write_raw(_b.data(), static_cast<size_t>(_b.size()));
                    return true;
                }

                bool write_variant(const variant& _v, uint_32 _depth) {
                    if (_depth > k_max_nest) return false;
                    if (_v.null()) {
                        write_u8(BCT_NULL);
                        return true;
                    }
                    if (_v.is<bool>()) {
                        write_u8(BCT_BOOL);
                        write_u8(_v.to<bool>() ? 1 : 0);
                        return true;
                    }
                    if (_v.is<int_64>()) {
                        write_u8(BCT_INT64);
                        write_u64(static_cast<uint_64>(_v.to<int_64>()));
                        return true;
                    }
                    if (_v.is<uint_64>()) {
                        write_u8(BCT_UINT64);
                        write_u64(_v.to<uint_64>());
                        return true;
                    }
                    if (_v.is<double>()) {
                        write_u8(BCT_DOUBLE);
                        uint_64 bits = 0;
                        double d = _v.to<double>();
                        std::memcpy(&bits, &d, sizeof(bits));
                        write_u64(bits);
                        return true;
                    }
                    if (_v.is<std::string>()) {
                        write_u8(BCT_STRING);
                        return write_str(_v.to<std::string>());
                    }
                    if (_v.is<bytes>()) {
                        write_u8(BCT_BYTES);
                        return write_bytes(_v.to<bytes>());
                    }
                    if (_v.is<uint_8>()) {
                        write_u8(BCT_UINT8);
                        write_u8(_v.to<uint_8>());
                        return true;
                    }
                    if (_v.is<varvec>()) {
                        const varvec& vec = _v.to<varvec>();
                        if (vec.size() > 0xFFFFFFFFu) return false;
                        write_u8(BCT_VARVEC);
                        write_u32(static_cast<uint_32>(vec.size()));
                        for (size_t i = 0; i < vec.size(); ++i) {
                            if (!write_variant(vec[i], _depth + 1)) return false;
                        }
                        return true;
                    }
                    if (_v.is<varmap>()) {
                        const varmap& mp = _v.to<varmap>();
                        if (mp.size() > 0xFFFFFFFFu) return false;
                        write_u8(BCT_VARMAP);
                        write_u32(static_cast<uint_32>(mp.size()));
                        for (auto it = mp.cbegin(); it != mp.cend(); ++it) {
                            if (!write_str(it.key())) return false;
                            if (!write_variant(it.value(), _depth + 1)) return false;
                        }
                        return true;
                    }
                    return false;
                }
            };

            struct bc_reader {
                const uint_8* data = nullptr;
                size_t size = 0;
                size_t pos = 0;

                bc_reader(const uint_8* _d, size_t _s) : data(_d), size(_s), pos(0) {}

                size_t remaining() const { return size - pos; }

                bool has(size_t _n) const { return _n <= remaining(); }

                bool read_raw(void* _dst, size_t _n) {
                    if (!has(_n)) return false;
                    if (_n > 0) {
                        std::memcpy(_dst, data + pos, _n);
                        pos += _n;
                    }
                    return true;
                }

                bool read_u8(uint_8& _v) {
                    if (!has(1)) return false;
                    _v = data[pos++];
                    return true;
                }

                bool read_u16(uint_16& _v) {
                    if (!has(2)) return false;
                    _v = static_cast<uint_16>(data[pos]) |
                         (static_cast<uint_16>(data[pos + 1]) << 8);
                    pos += 2;
                    return true;
                }

                bool read_u32(uint_32& _v) {
                    if (!has(4)) return false;
                    _v = static_cast<uint_32>(data[pos]) |
                         (static_cast<uint_32>(data[pos + 1]) << 8) |
                         (static_cast<uint_32>(data[pos + 2]) << 16) |
                         (static_cast<uint_32>(data[pos + 3]) << 24);
                    pos += 4;
                    return true;
                }

                bool read_u64(uint_64& _v) {
                    if (!has(8)) return false;
                    uint_64 out = 0;
                    for (int i = 0; i < 8; ++i)
                        out |= static_cast<uint_64>(data[pos + i]) << (i * 8);
                    pos += 8;
                    _v = out;
                    return true;
                }

                bool read_str(std::string& _s) {
                    uint_32 len = 0;
                    if (!read_u32(len) || !has(len)) return false;
                    _s.assign(reinterpret_cast<const char*>(data + pos), len);
                    pos += len;
                    return true;
                }

                bool read_bytes(bytes& _b) {
                    uint_32 len = 0;
                    if (!read_u32(len) || !has(len)) return false;
                    if (len == 0) _b = bytes();
                    else _b = bytes(data + pos, len);
                    pos += len;
                    return true;
                }

                bool read_variant(variant& _v, uint_32 _depth) {
                    if (_depth > k_max_nest) return false;
                    uint_8 tag = 0;
                    if (!read_u8(tag)) return false;
                    switch (tag) {
                    case BCT_NULL:
                        _v = variant();
                        return true;
                    case BCT_BOOL: {
                        uint_8 b = 0;
                        if (!read_u8(b) || b > 1) return false;
                        _v = variant(b != 0);
                        return true;
                    }
                    case BCT_INT64: {
                        uint_64 raw = 0;
                        if (!read_u64(raw)) return false;
                        _v = variant(static_cast<int_64>(raw));
                        return true;
                    }
                    case BCT_UINT64: {
                        uint_64 raw = 0;
                        if (!read_u64(raw)) return false;
                        _v = variant(raw);
                        return true;
                    }
                    case BCT_DOUBLE: {
                        uint_64 bits = 0;
                        if (!read_u64(bits)) return false;
                        double d = 0.0;
                        std::memcpy(&d, &bits, sizeof(d));
                        _v = variant(d);
                        return true;
                    }
                    case BCT_STRING: {
                        std::string s;
                        if (!read_str(s)) return false;
                        _v = variant(std::move(s));
                        return true;
                    }
                    case BCT_BYTES: {
                        bytes b;
                        if (!read_bytes(b)) return false;
                        _v = variant(std::move(b));
                        return true;
                    }
                    case BCT_UINT8: {
                        uint_8 u = 0;
                        if (!read_u8(u)) return false;
                        _v = variant(u);
                        return true;
                    }
                    case BCT_VARVEC: {
                        uint_32 cnt = 0;
                        if (!read_u32(cnt) || cnt > remaining()) return false;
                        varvec vec;
                        vec.reserve(cnt);
                        for (uint_32 i = 0; i < cnt; ++i) {
                            variant elem;
                            if (!read_variant(elem, _depth + 1)) return false;
                            vec.push_back(std::move(elem));
                        }
                        _v = variant(std::move(vec));
                        return true;
                    }
                    case BCT_VARMAP: {
                        uint_32 cnt = 0;
                        // Each map entry needs at least a 4-byte key length + 1-byte value tag
                        if (!read_u32(cnt) || cnt > remaining() / 5) return false;
                        varmap mp;
                        for (uint_32 i = 0; i < cnt; ++i) {
                            std::string k;
                            variant val;
                            if (!read_str(k) || !read_variant(val, _depth + 1)) return false;
                            mp[k] = std::move(val);
                        }
                        _v = variant(std::move(mp));
                        return true;
                    }
                    default: return false;
                    }
                }
            };

            bool is_abx_op(uint_8 _op) {
                switch (_op) {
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
                case BC_DEF:
                case BC_CALL:
                case BC_TCALL:
                case BC_ICALL:
                case BC_EXCALL:
                case BC_ECONST:
                case BC_IMPORT:
                case BC_LINK:
                case BC_HERE:
                case BC_TRAP:
                    return true;
                default: return false;
                }
            }

            bool is_asbx_op(uint_8 _op) {
                switch (_op) {
                case BC_LOADI:
                case BC_JMP:
                case BC_JMP_IF:
                case BC_JMP_IF_NOT:
                case BC_ITER_NEXT:
                case BC_INIT_DEF:
                    return true;
                default: return false;
                }
            }

            std::string format_const_brief(const variant& _v) {
                if (_v.null()) return "null";
                if (_v.is<bool>()) return _v.to<bool>() ? "true" : "false";
                if (_v.is<int_64>()) return std::to_string(_v.to<int_64>());
                if (_v.is<uint_64>()) return std::to_string(_v.to<uint_64>()) + "u";
                if (_v.is<double>()) return fmt_double(_v.to<double>());
                if (_v.is<std::string>()) return "\"" + _v.to<std::string>() + "\"";
                if (_v.is<bytes>()) return "bytes(" + std::to_string(_v.to<bytes>().size()) + ")";
                if (_v.is<varvec>()) return "varvec(" + std::to_string(_v.to<varvec>().size()) + ")";
                if (_v.is<varmap>()) return "varmap(" + std::to_string(_v.to<varmap>().size()) + ")";
                return "?";
            }

        }

        bool bc_proto::find_line(uint_32 _pc, src_pos& _out) const {
            if (lines.empty()) return false;
            auto it = std::upper_bound(
                lines.begin(), lines.end(), _pc,
                [](uint_32 _p, const bc_line& _l) { return _p < _l.pc; });
            if (it == lines.begin()) return false;
            --it;
            _out.row = it->row;
            _out.col = it->col;
            _out.ofst = it->ofst;
            return true;
        }

        int_32 bc_proto::find_local_at(const std::string& _name, uint_32 _pc) const {
            for (size_t i = locals.size(); i > 0; --i) {
                const bc_local& l = locals[i - 1];
                if (_pc >= l.start_pc && _pc < l.end_pc && l.name == _name)
                    return static_cast<int_32>(l.reg);
            }
            return -1;
        }

        bool bc_encode(const bc_module& _mod, bytes& _out) {
            if (_mod.protos.size() > BC_MAX_PROTOS) return false;
            bc_writer w;
            w.write_raw(k_mod_magic, 4);
            w.write_u16(BC_FORMAT_VERSION);
            w.write_u16(0);
            w.write_u32(static_cast<uint_32>(_mod.protos.size()));

            for (size_t pi = 0; pi < _mod.protos.size(); ++pi) {
                const bc_proto& p = _mod.protos[pi];
                if (p.params.size() > 0xFFFFu || p.locals.size() > 0xFFFFu) return false;
                if (!p.param_flags.empty() && p.param_flags.size() != p.params.size())
                    return false;
                if (p.consts.size() > BC_MAX_CONSTS) return false;
                if (p.code.size() > 0xFFFFFFFFu || p.lines.size() > 0xFFFFFFFFu ||
                    p.handlers.size() > 0xFFFFFFFFu)
                    return false;

                if (!w.write_str(p.name)) return false;
                w.write_u16(p.max_regs);
                w.write_u8(p.flags);

                w.write_u16(static_cast<uint_16>(p.params.size()));
                for (size_t i = 0; i < p.params.size(); ++i) {
                    if (!w.write_str(p.params[i])) return false;
                    w.write_u8(p.param_flags.empty() ? 0 : p.param_flags[i]);
                }

                w.write_u16(static_cast<uint_16>(p.locals.size()));
                for (size_t i = 0; i < p.locals.size(); ++i) {
                    if (!w.write_str(p.locals[i].name)) return false;
                    w.write_u16(p.locals[i].reg);
                    w.write_u32(p.locals[i].start_pc);
                    w.write_u32(p.locals[i].end_pc);
                }

                w.write_u32(static_cast<uint_32>(p.code.size()));
                for (size_t i = 0; i < p.code.size(); ++i) w.write_u64(p.code[i]);

                w.write_u32(static_cast<uint_32>(p.consts.size()));
                for (size_t i = 0; i < p.consts.size(); ++i) {
                    if (!w.write_variant(p.consts[i], 0)) return false;
                }

                w.write_u32(static_cast<uint_32>(p.lines.size()));
                for (size_t i = 0; i < p.lines.size(); ++i) {
                    w.write_u32(p.lines[i].pc);
                    w.write_u32(p.lines[i].row);
                    w.write_u32(p.lines[i].col);
                    w.write_u32(p.lines[i].ofst);
                }

                w.write_u32(static_cast<uint_32>(p.handlers.size()));
                for (size_t i = 0; i < p.handlers.size(); ++i) {
                    w.write_u32(p.handlers[i].pc_start);
                    w.write_u32(p.handlers[i].pc_end);
                    w.write_u32(p.handlers[i].catch_pc);
                    w.write_u32(p.handlers[i].catch_var_k);
                    w.write_u16(p.handlers[i].scope_depth);
                }
            }

            _out = bytes(w.buf.data(), w.buf.size());
            return true;
        }

        uint_64 bc_next_proto_uid() {
            static std::atomic<uint_64> s_uid{1};
            return s_uid.fetch_add(1, std::memory_order_relaxed);
        }

        bool bc_decode(const bytes_view& _data, bc_module& _out) {
            bc_reader r(_data.data(), static_cast<size_t>(_data.size()));
            uint_8 magic[4] = {0, 0, 0, 0};
            if (!r.read_raw(magic, 4) || std::memcmp(magic, k_mod_magic, 4) != 0) return false;
            uint_16 ver = 0;
            uint_16 flags = 0;
            uint_32 proto_cnt = 0;
            if (!r.read_u16(ver) || ver != BC_FORMAT_VERSION) return false;
            if (!r.read_u16(flags) || flags != 0) return false;
            if (!r.read_u32(proto_cnt) || proto_cnt == 0 || proto_cnt > BC_MAX_PROTOS) return false;
            // Minimum encoded size per proto is 27 bytes (all counts zero, empty name)
            if (proto_cnt > r.remaining() / 27) return false;

            bc_module mod;
            mod.protos.resize(proto_cnt);

            for (uint_32 pi = 0; pi < proto_cnt; ++pi) {
                bc_proto& p = mod.protos[pi];
                if (!r.read_str(p.name)) return false;
                if (!r.read_u16(p.max_regs) || !r.read_u8(p.flags)) return false;

                uint_16 param_cnt = 0;
                if (!r.read_u16(param_cnt) || param_cnt > r.remaining() / 5) return false;
                p.params.resize(param_cnt);
                p.param_flags.resize(param_cnt);
                for (uint_16 i = 0; i < param_cnt; ++i) {
                    if (!r.read_str(p.params[i]) || !r.read_u8(p.param_flags[i])) return false;
                    uint_8 pf = p.param_flags[i];
                    if ((pf & ~(BCPF_HAS_DEF | BCPF_IS_REF)) != 0 ||
                        ((pf & BCPF_HAS_DEF) && (pf & BCPF_IS_REF)))
                        return false;
                }

                uint_16 local_cnt = 0;
                if (!r.read_u16(local_cnt) || local_cnt > r.remaining() / 14) return false;
                p.locals.resize(local_cnt);
                for (uint_16 i = 0; i < local_cnt; ++i) {
                    if (!r.read_str(p.locals[i].name) || !r.read_u16(p.locals[i].reg) ||
                        !r.read_u32(p.locals[i].start_pc) || !r.read_u32(p.locals[i].end_pc))
                        return false;
                }

                uint_32 code_cnt = 0;
                if (!r.read_u32(code_cnt) || code_cnt > r.remaining() / 8) return false;
                p.code.resize(code_cnt);
                for (uint_32 i = 0; i < code_cnt; ++i) {
                    if (!r.read_u64(p.code[i]) || bc_get_op(p.code[i]) >= BC_OP_COUNT) return false;
                }

                uint_32 const_cnt = 0;
                if (!r.read_u32(const_cnt) || const_cnt > BC_MAX_CONSTS ||
                    const_cnt > r.remaining())
                    return false;
                p.consts.resize(const_cnt);
                for (uint_32 i = 0; i < const_cnt; ++i) {
                    if (!r.read_variant(p.consts[i], 0)) return false;
                }

                uint_32 line_cnt = 0;
                if (!r.read_u32(line_cnt) || line_cnt > r.remaining() / 16) return false;
                p.lines.resize(line_cnt);
                for (uint_32 i = 0; i < line_cnt; ++i) {
                    if (!r.read_u32(p.lines[i].pc) || !r.read_u32(p.lines[i].row) ||
                        !r.read_u32(p.lines[i].col) || !r.read_u32(p.lines[i].ofst))
                        return false;
                }

                uint_32 handler_cnt = 0;
                if (!r.read_u32(handler_cnt) || handler_cnt > r.remaining() / 18) return false;
                p.handlers.resize(handler_cnt);
                for (uint_32 i = 0; i < handler_cnt; ++i) {
                    if (!r.read_u32(p.handlers[i].pc_start) ||
                        !r.read_u32(p.handlers[i].pc_end) ||
                        !r.read_u32(p.handlers[i].catch_pc) ||
                        !r.read_u32(p.handlers[i].catch_var_k) ||
                        !r.read_u16(p.handlers[i].scope_depth))
                        return false;
                }
            }

            if (r.remaining() != 0) return false;
            for (size_t i = 0; i < mod.protos.size(); ++i) mod.protos[i].uid = bc_next_proto_uid();
            _out = std::move(mod);
            return true;
        }

        bool bc_encode_package(const bc_package& _pkg, bytes& _out) {
            if (_pkg.modules.size() > k_max_embed_mods) return false;
            bytes main_bytes;
            if (!bc_encode(_pkg.main_mod, main_bytes)) return false;

            bc_writer w;
            w.write_raw(k_pkg_magic, 4);
            w.write_u16(BC_FORMAT_VERSION);
            w.write_u16(0);
            if (!w.write_bytes(main_bytes)) return false;

            w.write_u32(static_cast<uint_32>(_pkg.modules.size()));
            for (size_t i = 0; i < _pkg.modules.size(); ++i) {
                const bc_embedded_mod& m = _pkg.modules[i];
                if (!w.write_str(m.key) || !w.write_str(m.path) || !w.write_str(m.resolved) ||
                    !w.write_bytes(m.bc_bytes))
                    return false;
            }

            _out = bytes(w.buf.data(), w.buf.size());
            return true;
        }

        bool bc_decode_package(const bytes_view& _data, bc_package& _out) {
            bc_reader r(_data.data(), static_cast<size_t>(_data.size()));
            uint_8 magic[4] = {0, 0, 0, 0};
            if (!r.read_raw(magic, 4) || std::memcmp(magic, k_pkg_magic, 4) != 0) return false;
            uint_16 ver = 0;
            uint_16 flags = 0;
            if (!r.read_u16(ver) || ver != BC_FORMAT_VERSION) return false;
            if (!r.read_u16(flags) || flags != 0) return false;

            bytes main_bytes;
            if (!r.read_bytes(main_bytes)) return false;

            bc_package pkg;
            if (!bc_decode(bytes_view(main_bytes), pkg.main_mod)) return false;

            uint_32 mod_cnt = 0;
            if (!r.read_u32(mod_cnt) || mod_cnt > k_max_embed_mods ||
                mod_cnt > r.remaining() / 16)
                return false;
            pkg.modules.resize(mod_cnt);
            for (uint_32 i = 0; i < mod_cnt; ++i) {
                bc_embedded_mod& m = pkg.modules[i];
                if (!r.read_str(m.key) || !r.read_str(m.path) || !r.read_str(m.resolved) ||
                    !r.read_bytes(m.bc_bytes))
                    return false;
            }

            if (r.remaining() != 0) return false;
            _out = std::move(pkg);
            return true;
        }

        std::string bc_disasm_proto(const bc_proto& _proto, uint_32 _index) {
            std::string out;
            out += "; proto #" + std::to_string(_index) + " ";
            out += _proto.name.empty() ? "<main>" : _proto.name;
            out += "(";
            for (size_t i = 0; i < _proto.params.size(); ++i) {
                if (i > 0) out += ", ";
                uint_8 pf = i < _proto.param_flags.size() ? _proto.param_flags[i] : 0;
                if (pf & BCPF_IS_REF) out += "&";
                out += _proto.params[i];
                if (pf & BCPF_HAS_DEF) out += "=?";
            }
            out += ") regs=" + std::to_string(_proto.max_regs);
            out += " consts=" + std::to_string(_proto.consts.size());
            out += " code=" + std::to_string(_proto.code.size());
            if (_proto.flags & BCF_CLEAN) out += " [clean]";
            if (_proto.flags & BCF_HAS_REF) out += " [ref]";
            out += "\n";

            for (uint_32 pc = 0; pc < static_cast<uint_32>(_proto.code.size()); ++pc) {
                bc_inst ins = _proto.code[pc];
                uint_8 op = bc_get_op(ins);
                uint_8 f = bc_get_f(ins);
                uint_16 a = bc_get_a(ins);

                char hdr[32];
                std::snprintf(hdr, sizeof(hdr), "  %04u  %-16s", pc, bc_op_name(op));
                out += hdr;

                if (is_abx_op(op)) {
                    uint_32 bx = bc_get_bx(ins);
                    out += " A=" + std::to_string(a) + " Bx=" + std::to_string(bx);
                    if (f != 0) out += " F=" + std::to_string(f);
                    if (op != BC_DEF && bx < _proto.consts.size())
                        out += " ; " + format_const_brief(_proto.consts[bx]);
                } else if (op == BC_ADDI) {
                    int_16 imm = static_cast<int_16>(bc_get_c(ins));
                    out += " A=" + std::to_string(a) + " B=" + std::to_string(bc_get_b(ins)) +
                           " imm=" + std::to_string(imm);
                    if (f != 0) out += " F=" + std::to_string(f);
                } else if (op == BC_JMP_CMP) {
                    int_16 sbx = static_cast<int_16>(bc_get_c(ins));
                    out += " A=" + std::to_string(a) + " B=" + std::to_string(bc_get_b(ins)) +
                           " sC=" + std::to_string(sbx) + " F=" + std::to_string(f) + " (-> " +
                           std::to_string(static_cast<int_64>(pc + 1) + sbx) + ")";
                } else if (op == BC_JMP_CMPI) {
                    int_16 imm = static_cast<int_16>(bc_get_b(ins));
                    int_16 sbx = static_cast<int_16>(bc_get_c(ins));
                    out += " A=" + std::to_string(a) + " imm=" + std::to_string(imm) +
                           " sC=" + std::to_string(sbx) + " F=" + std::to_string(f) + " (-> " +
                           std::to_string(static_cast<int_64>(pc + 1) + sbx) + ")";
                } else if (is_asbx_op(op)) {
                    int_32 sbx = bc_get_sbx(ins);
                    out += " A=" + std::to_string(a) + " sBx=" + std::to_string(sbx);
                    if (f != 0) out += " F=" + std::to_string(f);
                    if (op != BC_LOADI)
                        out += " (-> " + std::to_string(static_cast<int_64>(pc + 1) + sbx) + ")";
                } else {
                    out += " A=" + std::to_string(a) + " B=" + std::to_string(bc_get_b(ins)) +
                           " C=" + std::to_string(bc_get_c(ins));
                    if (f != 0) out += " F=" + std::to_string(f);
                }

                src_pos sp;
                if (_proto.find_line(pc, sp) && sp.row > 0)
                    out += "  [L" + std::to_string(sp.row) + ":" + std::to_string(sp.col) + "]";
                out += "\n";
            }
            return out;
        }

        std::string bc_disasm_module(const bc_module& _mod) {
            std::string out;
            for (uint_32 i = 0; i < static_cast<uint_32>(_mod.protos.size()); ++i) {
                if (i > 0) out += "\n";
                out += bc_disasm_proto(_mod.protos[i], i);
            }
            return out;
        }

    }
}
