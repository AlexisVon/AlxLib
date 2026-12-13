/*****************************************************************/ /**
 * \file   ascript_rt_ops.cpp
 * \brief  Runtime value operations: indexing, slicing, dot/remove, target resolution, type casts
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 *********************************************************************/
#include "ascript_rt.h"
#include "ascript_dot.h"
#include "ascript_utils.h"
#include "astring.h"
#include <algorithm>
#include <cctype>
#include <limits>
#include <utility>

namespace alx {
    namespace script {
        namespace {
            // A byte container's element value: the ordinary integer conversion, then the 0-255
            // write-back policy -- wrap by default, an overflow error when the config asks
            int_64 byte_value(const variant& _val, bool _overflow_check) {
                int_64 v = cov_int(_val);
                if (!_overflow_check) return v & 0xFF;
                if (v < 0 || v > 255)
                    throw script_exception{error_type::OverflowError,
                                           std::string("Byte value out of range (0-255): ") + std::to_string(v)};
                return v;
            }

            // The position a byte write lands on: the index folds [-1] and is checked first, so an
            // out-of-range position reports before the value is looked at
            uint_64 byte_index(variant& _parent, const variant& _key) {
                bool is_str = _parent.is<std::string>();
                uint_64 size = is_str ? _parent.as<std::string>().size() : _parent.as<bytes>().size();
                if (!_key.is<int_64>())
                    throw script_exception{error_type::TypeError,
                                           std::string(is_str ? "string index must be an integer"
                                                              : "bytes index must be an integer")};
                int_64 i = _key.to<int_64>();
                if (i == -1) i = static_cast<int_64>(size) - 1;
                if (i < 0 || static_cast<uint_64>(i) >= size)
                    throw script_exception{error_type::IndexError,
                                           std::string(is_str ? "string index out of range" : "bytes index out of range")};
                return static_cast<uint_64>(i);
            }

            // Append one byte: the value is converted by the caller, so a refusal leaves no byte behind
            void byte_append(variant& _parent, int_64 _byte) {
                if (_parent.is<std::string>()) {
                    _parent.as<std::string>().push_back(static_cast<char>(_byte));
                    return;
                }
                uint_8 b = static_cast<uint_8>(_byte);
                _parent.as<bytes>().append(&b, 1);
            }

            void byte_put(variant& _parent, uint_64 _i, int_64 _byte) {
                if (_parent.is<std::string>()) {
                    _parent.as<std::string>()[_i] = static_cast<char>(_byte);
                    return;
                }
                _parent.as<bytes>()[_i] = static_cast<uint_8>(_byte);
            }

            // The number of positions a slice visits; the read walk and the write scatter share it
            int_64 slice_count(int_64 _from, int_64 _to, int_64 _step) {
                if (_step > 0) return _from >= _to ? 0 : (_to - _from + _step - 1) / _step;
                return _from <= _to ? 0 : (_from - _to - _step - 1) / (-_step);
            }

            // The slice-assignment messages, shared by every container branch
            std::string slice_length_error(int_64 _want, uint_64 _got) {
                return "slice assignment length mismatch: " + std::to_string(_want) + " positions, " +
                       std::to_string(_got) + " values";
            }

            std::string slice_type_error(const char* _want, const variant& _got) {
                return std::string("slice assignment expects ") + _want + ", got " + type_name_script(_got);
            }

            // Read-side element access, shared by every level of an index chain: [i] / [-1] / [null] /
            // key. A string or bytes element reads as its byte value (0-255)
            /// Force-inlined: the op_index fast path and the generic chain both index through it
            ALX_FCINL variant index_value(const variant& _obj, const variant& _idx) {
                if (_obj.is<varvec>()) {
                    auto& vec = _obj.to<varvec>();
                    if (_idx.null()) return variant(static_cast<int_64>(vec.size()));
                    int_64 i = cov_int(_idx);
                    if (i == -1) i = static_cast<int_64>(vec.size()) - 1;
                    if (i >= 0 && static_cast<uint_64>(i) < vec.size())
                        return vec[static_cast<size_t>(i)];
                    throw script_exception{error_type::IndexError, std::string("vec index out of range")};
                }
                if (_obj.is<varlst>()) {
                    auto& lst = _obj.to<varlst>();
                    if (_idx.null()) return variant(static_cast<int_64>(lst.size()));
                    int_64 i = cov_int(_idx);
                    if (i == -1) i = static_cast<int_64>(lst.size()) - 1;
                    if (i < 0 || static_cast<uint_64>(i) >= lst.size())
                        throw script_exception{error_type::IndexError, std::string("lst index out of range")};
                    auto it = lst.begin();
                    for (int_64 n = 0; n < i; ++n) ++it;
                    return *it;
                }
                if (_obj.is<varmap>()) {
                    auto& m = _obj.to<varmap>();
                    if (_idx.null()) return variant(static_cast<int_64>(m.size()));
                    if (!_idx.is<std::string>())
                        throw script_exception{error_type::TypeError, std::string("map key must be a string")};
                    const std::string& key = _idx.to<std::string>();
                    if (const variant* p = m.peek(key)) return *p;
                    throw script_exception{error_type::KeyError, std::string("map key not found: " + key)};
                }
                if (_obj.is<std::string>()) {
                    auto& s = _obj.to<std::string>();
                    if (_idx.null()) return variant(static_cast<int_64>(s.size()));
                    int_64 i = cov_int(_idx);
                    if (i == -1) i = static_cast<int_64>(s.size()) - 1;
                    if (i >= 0 && static_cast<uint_64>(i) < s.size())
                        return variant(static_cast<int_64>(static_cast<uint_8>(s[static_cast<size_t>(i)])));
                    throw script_exception{error_type::IndexError, std::string("string index out of range")};
                }
                if (_obj.is<bytes>()) {
                    auto& b = _obj.to<bytes>();
                    if (_idx.null()) return variant(static_cast<int_64>(b.size()));
                    int_64 i = cov_int(_idx);
                    if (i == -1) i = static_cast<int_64>(b.size()) - 1;
                    if (i >= 0 && static_cast<uint_64>(i) < b.size())
                        return variant(static_cast<int_64>(b[static_cast<uint_64>(i)]));
                    throw script_exception{error_type::IndexError, std::string("bytes index out of range")};
                }
                throw script_exception{error_type::TypeError, std::string("Type does not support [i] index")};
            }
        }

        static bool reflection_is_chain(const varvec& _expr) {
            if (_expr.empty() || !_expr[0].is<OPTYPE>()) return false;
            op_enum head = static_cast<op_enum>(_expr[0].to<OPTYPE>());
            return head == O_LOAD || head == O_DOT || head == O_INDEX;
        }

        static void check_reflection_chain(const varvec& _expr, const std::string& _path) {
            if (reflection_is_chain(_expr)) return;
            std::string shown = _path.size() > 80 ? _path.substr(0, 80) + "..." : _path;
            throw script_exception{error_type::NameError,
                                   "reflection is not a legal name or chain: " + shown};
        }

        variant walker::op_iload(const varvec& _tree, walker& _w) {
            variant name_val = walker::eval_arg(_tree[1], _w);
            if (!name_val.is<std::string>())
                throw script_exception{error_type::TypeError,
                                       std::string("Indirect load: variable did not evaluate to a string")};
            std::string path = name_val.to<std::string>();

            if (!path.empty() && path[0] == '$') {

                if (is_bare_ext_name(path.substr(1))) {
                    std::string name = path.substr(1);
                    if (_w.state.m_engine->fid_define(name))
                        return _w.state.m_engine->get_define(name);

                    if (_w.state.m_engine->fid_extend(name))
                        throw script_exception{error_type::TypeError,
                                               std::string("extension function cannot be read as value: $" + name)};
                    throw script_exception{error_type::NameError,
                                           std::string("static definition not found: $" + name)};
                }
            }

            if (walker::is_simple_name(path)) {
                variant* p = _w.state.var_ptr(path);
                if (!p) throw script_exception{error_type::NameError, std::string("Undefined: " + path)};
                return *p;
            }

            auto expr = walker::iload_parse_expr(path, _w.m_cfg.parse_depth);
            check_reflection_chain(expr, path);
            return eval_arg(variant(std::move(expr)), _w);
        }

        variant walker::op_dot(const varvec& _tree, walker& _w) {
            auto r = resolve_dot(_tree, _w.state);
            const variant& rk = r.key();

            // the shield first: data reached through a link is invisible at any depth, before any element handling
            if (r.link_owner && r.kind == TerminalKind::T_Variant) {
                error_type et;
                std::string msg;
                dot_failure(DotOp::Read, r, classify_dot(r, r.parent), DotMiss::None, et, msg);
                throw script_exception{et, msg};
            }

            if (rk.null() && r.kind == TerminalKind::T_Variant && r.parent) {
                if (r.parent->is<varvec>())
                    return variant(static_cast<int_64>(r.parent->to<varvec>().size()));
                if (r.parent->is<varlst>())
                    return variant(static_cast<int_64>(r.parent->to<varlst>().size()));
                if (r.parent->is<varmap>())
                    return variant(static_cast<int_64>(r.parent->to<varmap>().size()));
                if (r.parent->is<std::string>())
                    return variant(static_cast<int_64>(r.parent->to<std::string>().size()));
                if (r.parent->is<bytes>())
                    return variant(static_cast<int_64>(r.parent->to<bytes>().size()));
            }

            // A byte element is not a variant*, so it is materialised as its byte value (0-255)
            if (rk.is<int_64>() && r.kind == TerminalKind::T_Variant && r.parent &&
                (r.parent->is<std::string>() || r.parent->is<bytes>())) {
                int_64 i = rk.to<int_64>();
                if (r.parent->is<std::string>()) {
                    const std::string& s = r.parent->to<std::string>();
                    if (i == -1) i = static_cast<int_64>(s.size()) - 1;
                    if (i < 0 || static_cast<uint_64>(i) >= s.size())
                        throw script_exception{error_type::IndexError,
                                               std::string("string index out of range")};
                    return variant(static_cast<int_64>(static_cast<uint_8>(s[static_cast<uint_64>(i)])));
                }
                const bytes& b = r.parent->to<bytes>();
                if (i == -1) i = static_cast<int_64>(b.size()) - 1;
                if (i < 0 || static_cast<uint_64>(i) >= b.size())
                    throw script_exception{error_type::IndexError,
                                           std::string("bytes index out of range")};
                return variant(static_cast<int_64>(b[static_cast<uint_64>(i)]));
            }
            if (r.is_act_name()) {
                const std::string& name = rk.to<std::string>();
                variant* v = _w.state.var_ptr(name, nullptr, r.act_base);
                if (!v) throw script_exception{error_type::NameError, std::string("Undefined: " + name)};
                return *v;
            }
            variant* p = r.get(true);
            if (p) {
                // a link handle's own slot cannot be read as a variable (a callable keeps its own message)
                if (p == r.parent && p->is<anyptr>() && anyptr_ex<impl_link>::as(p->to<anyptr>())) {
                    error_type et;
                    std::string msg;
                    dot_failure(DotOp::Read, r, classify_dot(r, p), DotMiss::None, et, msg);
                    throw script_exception{et, msg};
                }
                return *p;
            }
            {
                auto t = classify_dot(r, nullptr);
                error_type et;
                std::string msg;
                if (dot_failure(DotOp::Read, r, t, DotMiss::None, et, msg)) throw script_exception{et, msg};
            }
            return variant();
        }

        // The bounds can run script code: evaluate them before any container pointer is taken
        void walker::slice_eval_bounds(const varvec& _tree, walker& _w,
                                       variant& _fv, variant& _tv, int_64& _step) {
            auto eval_bound = [&](const variant& _op) -> variant {
                if (_op.is<int_64>() || _op.null()) return _op;
                return walker::eval_arg(_op, _w);
            };

            _fv = eval_bound(_tree[2]);
            _tv = eval_bound(_tree[3]);
            variant sv = eval_bound(_tree[4]);
            if (sv.null()) _step = 1;
            else if (!sv.is<int_64>())
                throw script_exception{error_type::TypeError,
                                       std::string("slice step must be an integer")};
            else _step = sv.to<int_64>();

            if (_step == 0)
                throw script_exception{error_type::ArgError,
                                       std::string("slice step cannot be zero")};
        }

        // Fold the bounds against the container size; a straddling step clamps, so the walk stays in range
        void walker::slice_apply_bounds(const variant& _obj, const variant& _fv, const variant& _tv,
                                        int_64& _step, int_64& _from, int_64& _to) {
            int_64 size = 0;
            if (_obj.is<varvec>()) size = static_cast<int_64>(_obj.to<varvec>().size());
            else if (_obj.is<varlst>()) size = static_cast<int_64>(_obj.to<varlst>().size());
            else if (_obj.is<std::string>()) size = static_cast<int_64>(_obj.to<std::string>().size());
            else if (_obj.is<bytes>()) size = static_cast<int_64>(_obj.to<bytes>().size());
            else
                throw script_exception{error_type::TypeError,
                                       std::string("Type does not support [i, j] slice")};

            _from = _fv.null() ? size : cov_int(_fv);
            _to = _tv.null() ? size : cov_int(_tv);

            if (_from < 0) _from += size;
            if (_to < 0) _to += size;

            if (_from < 0 || _from > size || _to < 0 || _to > size)
                throw script_exception{error_type::IndexError,
                                       std::string("slice index out of range")};

            // a negative step starting at size would read one element past the end
            if (_step < 0 && _from == size) _from = size - 1;

            // a step beyond the span visits the same positions; the clamp keeps the arithmetic in range
            _step = _step > 0 ? alx::min_value(_step, size + 1) : alx::max_value(_step, -(size + 1));
        }

        variant walker::slice_vec(const varvec& _vec, int_64 _start, int_64 _end, int_64 _step) {
            varvec result;
            if (_step > 0) {
                for (int_64 i = _start; i < _end; i += _step)
                    result.push_back(_vec[static_cast<size_t>(i)]);
            } else {
                for (int_64 i = _start; i > _end; i += _step)
                    result.push_back(_vec[static_cast<size_t>(i)]);
            }
            return variant(std::move(result));
        }

        variant walker::slice_lst(const varlst& _lst, int_64 _start, int_64 _end, int_64 _step) {
            varlst result;
            int_64 abs_step = _step > 0 ? _step : -_step;
            // varlst is forward-only: walk it once in scan order, then flip for a reverse traversal
            int_64 idx = 0;
            for (auto& elem : _lst) {
                bool in_range = _step > 0 ? (idx >= _start && idx < _end)
                                          : (idx <= _start && idx > _end);
                if (in_range) {
                    int_64 dist = _step > 0 ? (idx - _start) : (_start - idx);
                    if (dist % abs_step == 0) result.push_back(elem);
                }
                if (_step > 0 && idx >= _end) break;
                if (_step < 0 && idx > _start) break;
                ++idx;
            }
            if (_step < 0) result.reverse();
            return variant(std::move(result));
        }

        variant walker::slice_str(const std::string& _str, int_64 _start, int_64 _end, int_64 _step) {
            std::string result;
            result.reserve(static_cast<size_t>(slice_count(_start, _end, _step)));
            for (int_64 i = _start; _step > 0 ? i < _end : i > _end; i += _step)
                result.push_back(_str[static_cast<size_t>(i)]);
            return variant(std::move(result));
        }

        variant walker::slice_bytes(const bytes& _buf, int_64 _start, int_64 _end, int_64 _step) {
            bytes result(static_cast<uint_64>(slice_count(_start, _end, _step)));
            uint_8* out = result.data();
            int_64 k = 0;
            for (int_64 i = _start; _step > 0 ? i < _end : i > _end; i += _step)
                out[k++] = _buf[static_cast<uint_64>(i)];
            return variant(std::move(result));
        }

        static const char* const s_remove_target =
            "remove target must be a container element or link area";

        variant walker::op_remove(const varvec& _tree, walker& _w) {
            auto& target = _tree[1];

            if (target.is<std::string>())
                return variant(remove_name(target, _w));

            auto& subtree = target.to<varvec>();
            if (!subtree.empty() && subtree[0].is<OPTYPE>()) {
                switch (static_cast<op_enum>(subtree[0].to<OPTYPE>())) {
                case O_ILOAD: return variant(remove_name(target, _w));
                case O_DOT: return variant(remove_dot(subtree, _w));
                case O_INDEX: return variant(remove_index(subtree, _w));
                default: break;
                }
            }
            throw script_exception{error_type::TypeError, std::string(s_remove_target)};
        }

        static const char* const s_not_a_target =
            "assignment target must be a variable, member access, or index expression";

        static walker::target_resolved target_fail(bool _writing, error_type _type, std::string _info) {
            if (!_writing) return {};
            throw script_exception{_type, std::move(_info)};
        }

        // The container an element or slice write lands in: an addressable base resolves, anything
        // else is an rvalue and never a container
        static variant* resolve_container_of(const varvec& _t, walker& _w, walker::resolve_mode _mode,
                                             bool _rmw, impl_import*& _owner) {
            if (_t.empty() || !_t[0].is<OPTYPE>()) return nullptr;
            auto op = static_cast<op_enum>(_t[0].to<OPTYPE>());
            if (op != O_LOAD && op != O_ILOAD && op != O_INDEX && op != O_DOT) return nullptr;
            walker::target_resolved br = walker::resolve_target(_t, _w, _mode, _rmw, false);
            if (br.type == walker::target_resolved::kind::slot) {
                _owner = br.owner;
                return br.slot;
            }
            if (br.type == walker::target_resolved::kind::byte) {
                if (_mode != walker::resolve_mode::write) return nullptr;
                throw script_exception{error_type::TypeError, std::string("Type does not support [i]")};
            }
            return nullptr;
        }

        static walker::target_resolved resolve_target_dot(const varvec& _lhs, walker& _w, bool _writing,
                                                          bool _rmw, bool _tail_create) {
            walker::target_resolved r;
            auto dr = resolve_dot(_lhs, _w.state);
            const variant& drk = dr.key();
            r.owner = dr.slot_owner;

            if (_writing) {
                bool link_guard =
                    (dr.kind == TerminalKind::T_Slot && dr.parent && dr.parent->is<anyptr>() &&
                     anyptr_ex<impl_link>::as(dr.parent->to<anyptr>())) ||
                    (dr.link_owner && dr.kind == TerminalKind::T_Variant);
                if (link_guard) {
                    error_type et;
                    std::string msg;
                    dot_failure(DotOp::Write, dr, classify_dot(dr, nullptr), DotMiss::None, et, msg);
                    throw script_exception{et, msg};
                }
            }
            bool byte_pos = dr.kind == TerminalKind::T_Variant && dr.parent &&
                            (drk.null() || drk.is<int_64>()) &&
                            (dr.parent->is<std::string>() || dr.parent->is<bytes>());
            if (_rmw && !byte_pos && dr.kind == TerminalKind::T_Variant && dr.parent && drk.null())
                throw script_exception{error_type::TypeError,
                                       std::string("append index [null] is not a valid target for read-modify-write")};
            if (dr.is_act_name()) {
                const std::string& name = drk.to<std::string>();
                variant* p = _w.state.var_ptr(name, nullptr, dr.act_base);
                if (!p) {
                    if (!_writing) return r;
                    error_type et;
                    std::string msg;
                    dot_failure(DotOp::Write, dr, classify_dot(dr, nullptr), DotMiss::None, et, msg);
                    throw script_exception{et, msg};
                }
                r.type = walker::target_resolved::kind::slot;
                r.slot = p;
                r.owner = _w.state.current;
                return r;
            }
            variant* p = dr.get(!_tail_create);
            if (p) {
                if (_writing && dr.parent_kind == ParentKind::Area) {
                    error_type et;
                    std::string msg;
                    dot_failure(DotOp::Write, dr, DotTerminal{DotWhere::AreaTable, DotWhat::Callable, p},
                                DotMiss::None, et, msg);
                    throw script_exception{et, msg};
                }
                r.type = walker::target_resolved::kind::slot;
                r.slot = p;
                return r;
            }
            if (dr.kind == TerminalKind::T_Variant && dr.parent) {
                if (_writing && byte_pos) {
                    r.type = walker::target_resolved::kind::byte;
                    r.parent = dr.parent;
                    r.key = drk;
                    return r;
                }
                if (_writing) {
                    error_type et;
                    std::string msg;
                    if (dot_failure(DotOp::Write, dr, classify_dot(dr, nullptr), DotMiss::None, et, msg))
                        throw script_exception{et, msg};
                }
            }
            if (drk.is<std::string>())
                return target_fail(_writing, error_type::NameError, "Undefined: " + drk.to<std::string>());
            return target_fail(_writing, error_type::TypeError, s_not_a_target);
        }

        static walker::target_resolved resolve_target_slice(const varvec& _lhs, walker& _w,
                                                            walker::resolve_mode _mode, bool _rmw) {
            walker::target_resolved r;
            if (_mode != walker::resolve_mode::write) return r;
            variant fv, tv;
            int_64 step;
            walker::slice_eval_bounds(_lhs, _w, fv, tv, step);
            if (_rmw)
                throw script_exception{error_type::TypeError,
                                       std::string("slice does not support compound assignment or increment")};
            impl_import* base_owner = nullptr;
            variant* parent = resolve_container_of(_lhs[1].to<varvec>(), _w, _mode, _rmw, base_owner);
            if (!parent)
                throw script_exception{error_type::TypeError, std::string("cannot assign to an rvalue")};
            if (!parent->is<varvec>() && !parent->is<varlst>() && !parent->is<std::string>() &&
                !parent->is<bytes>())
                throw script_exception{error_type::TypeError,
                                       std::string("Type does not support [i, j] slice")};
            int_64 from, to;
            walker::slice_apply_bounds(*parent, fv, tv, step, from, to);
            r.type = walker::target_resolved::kind::slice;
            r.parent = parent;
            r.owner = base_owner;
            r.from = from;
            r.to = to;
            r.step = step;
            return r;
        }

        static variant* step_index_mid(variant* _v, const variant& _key, bool _writing) {
            auto fail_ptr = [&](error_type _et, std::string _msg) -> variant* {
                if (!_writing) return nullptr;
                throw script_exception{_et, std::move(_msg)};
            };
            if (_v->is<varvec>()) {
                if (_key.null()) return fail_ptr(error_type::TypeError, "cannot index an append position");
                int_64 i = cov_int(_key);
                varvec& vec = _v->as<varvec>();
                if (i == -1) i = static_cast<int_64>(vec.size()) - 1;
                if (i < 0 || static_cast<uint_64>(i) >= vec.size())
                    return fail_ptr(error_type::IndexError, "vec index out of range");
                return &vec[static_cast<uint_64>(i)];
            }
            if (_v->is<varlst>()) {
                if (_key.null()) return fail_ptr(error_type::TypeError, "cannot index an append position");
                int_64 i = cov_int(_key);
                varlst& lst = _v->as<varlst>();
                if (i == -1) i = static_cast<int_64>(lst.size()) - 1;
                if (i < 0 || static_cast<uint_64>(i) >= lst.size())
                    return fail_ptr(error_type::IndexError, "lst index out of range");
                auto it = lst.begin();
                for (int_64 n = 0; n < i; ++n) ++it;
                return &*it;
            }
            if (_v->is<varmap>()) {
                if (!_key.is<std::string>()) return fail_ptr(error_type::TypeError, "map key must be a string");
                varmap& m = _v->as<varmap>();
                const std::string& ks = _key.to<std::string>();
                variant* slot = m.peek(ks);
                if (!slot) return fail_ptr(error_type::KeyError, "map key not found: " + ks);
                return slot;
            }
            return fail_ptr(error_type::TypeError, "Type does not support [i]");
        }

        static walker::target_resolved resolve_index_tail(variant* _v, const variant& _key,
                                                          impl_import* _owner, bool _writing,
                                                          bool _rmw, bool _tail_create) {
            walker::target_resolved r;
            r.owner = _owner;
            if (_v->is<varvec>()) {
                varvec& vec = _v->as<varvec>();
                if (_key.null()) {
                    if (_rmw)
                        throw script_exception{error_type::TypeError,
                                               std::string("append index [null] is not a valid target for read-modify-write")};
                    if (!_tail_create)
                        return target_fail(_writing, error_type::TypeError, "cannot index an append position");
                    vec.push_back(variant(static_cast<int_64>(0)));
                    r.type = walker::target_resolved::kind::slot;
                    r.slot = &vec.back();
                    return r;
                }
                int_64 i = cov_int(_key);
                if (i == -1) i = static_cast<int_64>(vec.size()) - 1;
                if (i < 0 || static_cast<uint_64>(i) >= vec.size())
                    return target_fail(_writing, error_type::IndexError, "vec index out of range");
                r.type = walker::target_resolved::kind::slot;
                r.slot = &vec[static_cast<uint_64>(i)];
                return r;
            }
            if (_v->is<varlst>()) {
                varlst& lst = _v->as<varlst>();
                if (_key.null()) {
                    if (_rmw)
                        throw script_exception{error_type::TypeError,
                                               std::string("append index [null] is not a valid target for read-modify-write")};
                    if (!_tail_create)
                        return target_fail(_writing, error_type::TypeError, "cannot index an append position");
                    lst.push_back(variant(static_cast<int_64>(0)));
                    r.type = walker::target_resolved::kind::slot;
                    r.slot = &lst.back();
                    return r;
                }
                int_64 i = cov_int(_key);
                if (i == -1) i = static_cast<int_64>(lst.size()) - 1;
                if (i < 0 || static_cast<uint_64>(i) >= lst.size())
                    return target_fail(_writing, error_type::IndexError, "lst index out of range");
                auto it = lst.begin();
                for (int_64 n = 0; n < i; ++n) ++it;
                r.type = walker::target_resolved::kind::slot;
                r.slot = &*it;
                return r;
            }
            if (_v->is<varmap>()) {
                if (!_key.is<std::string>())
                    return target_fail(_writing, error_type::TypeError, "map key must be a string");
                varmap& m = _v->as<varmap>();
                const std::string& ks = _key.to<std::string>();
                variant* slot = m.peek(ks);
                if (!slot) {
                    if (!_tail_create)
                        return target_fail(_writing, error_type::KeyError, "map key not found: " + ks);
                    slot = &m[ks];
                }
                r.type = walker::target_resolved::kind::slot;
                r.slot = slot;
                return r;
            }
            if (_writing && (_v->is<std::string>() || _v->is<bytes>())) {
                r.type = walker::target_resolved::kind::byte;
                r.parent = _v;
                r.key = _key;
                return r;
            }
            if (_v->is<std::string>())
                return target_fail(_writing, error_type::TypeError, "string does not support index write");
            return target_fail(_writing, error_type::TypeError, "Type does not support [i]");
        }

        static walker::target_resolved resolve_target_index(const varvec& _lhs, walker& _w,
                                                            walker::resolve_mode _mode, bool _rmw,
                                                            bool _tail_create) {
            bool writing = _mode == walker::resolve_mode::write;
            impl_import* base_owner = nullptr;
            const varvec* base_node = &_lhs[1].to<varvec>();
            const bool is_single = base_node->empty() || !(*base_node)[0].is<OPTYPE>() ||
                                   static_cast<op_enum>((*base_node)[0].to<OPTYPE>()) != O_INDEX;

            if (is_single) {
                variant single_key = walker::eval_arg(_lhs[2], _w);
                variant* v = nullptr;
                if (base_node->size() == 2 && (*base_node)[0].is<OPTYPE>() &&
                    static_cast<op_enum>((*base_node)[0].to<OPTYPE>()) == O_LOAD &&
                    (*base_node)[1].is<std::string>()) {
                    const std::string& vname = (*base_node)[1].to<std::string>();
                    v = _w.state.var_ptr(vname);
                    if (!v) return target_fail(writing, error_type::NameError, "Undefined: " + vname);
                    base_owner = _w.state.current;
                } else {
                    v = resolve_container_of(*base_node, _w, _mode, _rmw, base_owner);
                    if (!v) return target_fail(writing, error_type::TypeError, "cannot assign to an rvalue");
                }
                return resolve_index_tail(v, single_key, base_owner, writing, _rmw, _tail_create);
            }

            // Evaluate every index left-to-right before taking any container pointer
            constexpr size_t STACK_DEPTH = 8;
            const varvec* chain_sbuf[STACK_DEPTH];
            std::vector<const varvec*> chain_heap;
            size_t depth = 0;
            const varvec* node = &_lhs;
            while (!node->empty() && (*node)[0].is<OPTYPE>() &&
                   static_cast<op_enum>((*node)[0].to<OPTYPE>()) == O_INDEX) {
                if (chain_heap.empty() && depth < STACK_DEPTH) {
                    chain_sbuf[depth++] = node;
                } else {
                    if (chain_heap.empty()) {
                        chain_heap.reserve(STACK_DEPTH * 2);
                        chain_heap.assign(chain_sbuf, chain_sbuf + STACK_DEPTH);
                    }
                    chain_heap.push_back(node);
                    depth = chain_heap.size();
                }
                node = &(*node)[1].to<varvec>();
            }
            const varvec* const* chain = chain_heap.empty() ? chain_sbuf : chain_heap.data();
            variant keys_sbuf[STACK_DEPTH];
            std::vector<variant> keys_heap;
            variant* keys = keys_sbuf;
            if (depth > STACK_DEPTH) {
                keys_heap.resize(depth);
                keys = keys_heap.data();
            }
            for (size_t k = 0; k < depth; k++)
                keys[k] = walker::eval_arg((*chain[depth - 1 - k])[2], _w);

            variant* v = resolve_container_of(*node, _w, _mode, _rmw, base_owner);
            if (!v) return target_fail(writing, error_type::TypeError, "cannot assign to an rvalue");
            for (size_t k = 0; k + 1 < depth; k++) {
                v = step_index_mid(v, keys[k], writing);
                if (!v) return {};
            }
            return resolve_index_tail(v, keys[depth - 1], base_owner, writing, _rmw, _tail_create);
        }

        walker::target_resolved walker::resolve_target(const varvec& _lhs, walker& _w, resolve_mode _mode,
                                                       bool _rmw, bool _tail_create) {
            target_resolved r;
            bool writing = _mode == resolve_mode::write;
            if (_lhs.empty()) return r;
            if (!_lhs[0].is<OPTYPE>()) {
                if (writing)
                    throw script_exception{error_type::TypeError, std::string(s_not_a_target)};
                return r;
            }

            switch (static_cast<op_enum>(_lhs[0].to<OPTYPE>())) {
            case O_LOAD: {
                variant* p = _w.state.var_ptr(_lhs[1].to<std::string>());
                if (!p)
                    return target_fail(writing, error_type::NameError,
                                       "Undefined: " + _lhs[1].to<std::string>());
                r.type = target_resolved::kind::slot;
                r.slot = p;
                r.owner = _w.state.current;
                return r;
            }

            case O_ILOAD: {
                variant name_val = walker::eval_arg(_lhs[1], _w);
                if (!name_val.is<std::string>())
                    throw script_exception{error_type::TypeError, std::string("Indirect load: variable did not evaluate to a string")};
                std::string path = name_val.to<std::string>();
                if (walker::is_simple_name(path)) {
                    variant* p = _w.state.var_ptr(path);
                    if (!p) return target_fail(writing, error_type::NameError, "Undefined: " + path);
                    r.type = target_resolved::kind::slot;
                    r.slot = p;
                    r.owner = _w.state.current;
                    return r;
                }
                auto expr = walker::iload_parse_expr(path, _w.m_cfg.parse_depth);
                if (writing) check_reflection_chain(expr, path);
                return walker::resolve_target(expr, _w, _mode, _rmw, _tail_create);
            }

            case O_DOT: return resolve_target_dot(_lhs, _w, writing, _rmw, _tail_create);
            case O_SLICE: return resolve_target_slice(_lhs, _w, _mode, _rmw);
            case O_INDEX: return resolve_target_index(_lhs, _w, _mode, _rmw, _tail_create);

            default:
                if (writing)
                    throw script_exception{error_type::TypeError, std::string(s_not_a_target)};
                return r;
            }
        }

        variant* walker::resolve_slot(const varvec& _lhs, walker& _w, bool _rmw) {

            // a read-modify-write reads first: a missing key is a refusal, not a slot to create
            target_resolved t = walker::resolve_target(_lhs, _w, resolve_mode::write, _rmw, false);
            if (t.type == target_resolved::kind::slot) return t.slot;
            if (t.type == target_resolved::kind::byte)
                throw script_exception{error_type::TypeError,
                                       std::string(t.parent->is<std::string>() ? "string" : "bytes") +
                                           " element does not support compound assignment or increment"};
            if (t.type == target_resolved::kind::slice)
                throw script_exception{error_type::TypeError,
                                       std::string("slice does not support compound assignment or increment")};
            return nullptr;
        }

        variant* walker::resolve_iload(const varvec& _lhs, walker& _w, bool _tail_create) {
            target_resolved t = walker::resolve_target(_lhs, _w, resolve_mode::nav, false, _tail_create);
            return t.type == target_resolved::kind::slot ? t.slot : nullptr;
        }

        void walker::store_slice(const target_resolved& _t, const variant& _val) {
            variant* parent = _t.parent;
            int_64 from = _t.from, to = _t.to, step = _t.step;
            int_64 count = slice_count(from, to, step);

            // The operand is the same container type, scattered in the read's own position order, and
            // its length must equal the position count; a fill is written as a constructed [v: N]
            if (parent->is<varvec>()) {
                if (!_val.is<varvec>()) throw script_exception{error_type::TypeError, slice_type_error("vec", _val)};
                const varvec& src = _val.to<varvec>();
                if (static_cast<int_64>(src.size()) != count)
                    throw script_exception{error_type::ArgError, slice_length_error(count, src.size())};
                auto& dst = parent->as<varvec>();
                int_64 k = 0;
                for (int_64 i = from; step > 0 ? i < to : i > to; i += step) {
                    dst[static_cast<uint_64>(i)] = src[static_cast<uint_64>(k++)];
                    bind_owner(dst[static_cast<uint_64>(i)], _t.owner);
                }
                return;
            }
            if (parent->is<varlst>()) {
                if (!_val.is<varlst>()) throw script_exception{error_type::TypeError, slice_type_error("lst", _val)};
                const varlst& src = _val.to<varlst>();
                if (static_cast<int_64>(src.size()) != count)
                    throw script_exception{error_type::ArgError, slice_length_error(count, src.size())};

                // forward-only: the target positions are collected in the read's order first, then assigned
                auto& dst = parent->as<varlst>();
                std::vector<variant*> targets(static_cast<size_t>(count));
                int_64 idx = 0, found = 0;
                for (auto it = dst.begin(); it != dst.end(); ++it, ++idx) {
                    bool hit = step > 0 ? (idx >= from && idx < to && (idx - from) % step == 0)
                                        : (idx <= from && idx > to && (from - idx) % (-step) == 0);
                    if (!hit) continue;
                    targets[static_cast<size_t>((idx - from) / step)] = &*it;
                    ++found;
                }
                if (found != count)
                    throw script_exception{error_type::IndexError, std::string("slice index out of range")};
                auto rit = src.begin();
                for (int_64 k = 0; k < count; ++k) {
                    *targets[static_cast<size_t>(k)] = *rit;
                    bind_owner(*targets[static_cast<size_t>(k)], _t.owner);
                    ++rit;
                }
                return;
            }
            if (parent->is<std::string>()) {
                if (!_val.is<std::string>())
                    throw script_exception{error_type::TypeError, slice_type_error("string", _val)};
                const std::string& src = _val.to<std::string>();
                if (static_cast<int_64>(src.size()) != count)
                    throw script_exception{error_type::ArgError, slice_length_error(count, src.size())};
                auto& dst = parent->as<std::string>();
                int_64 k = 0;
                for (int_64 i = from; step > 0 ? i < to : i > to; i += step)
                    dst[static_cast<uint_64>(i)] = src[static_cast<uint_64>(k++)];
                return;
            }
            if (!_val.is<bytes>()) throw script_exception{error_type::TypeError, slice_type_error("bytes", _val)};
            const bytes& src = _val.to<bytes>();
            if (static_cast<int_64>(src.size()) != count)
                throw script_exception{error_type::ArgError, slice_length_error(count, src.size())};
            auto& dst = parent->as<bytes>();
            int_64 k = 0;
            for (int_64 i = from; step > 0 ? i < to : i > to; i += step)
                dst[static_cast<uint_64>(i)] = src[static_cast<uint_64>(k++)];
        }

        bool walker::remove_name(const variant& _target, walker& _w) {
            if (_target.is<std::string>())
                throw script_exception{error_type::TypeError, std::string(s_remove_target)};

            auto& iload_tree = _target.to<varvec>();
            variant name_val = walker::eval_arg(iload_tree[1], _w);
            if (!name_val.is<std::string>())
                throw script_exception{error_type::TypeError,
                                       std::string("remove @: expression did not evaluate to a string")};
            std::string name = name_val.to<std::string>();

            if (walker::is_simple_name(name))
                throw script_exception{error_type::TypeError, std::string(s_remove_target)};

            auto expr = walker::iload_parse_expr(name, _w.m_cfg.parse_depth);
            check_reflection_chain(expr, name);
            op_enum head = static_cast<op_enum>(expr[0].to<OPTYPE>());
            if (head == O_DOT) return remove_dot(expr, _w);
            if (head == O_INDEX) return remove_index(expr, _w);
            throw script_exception{error_type::TypeError, std::string(s_remove_target)};
        }

        static bool remove_dot_link(const dot_resolved& _r, const std::string& _kstr) {
            auto* link = _r.link_owner;
            if (!link && _r.parent && _r.parent->is<anyptr>())
                link = anyptr_ex<impl_link>::as(_r.parent->to<anyptr>());
            if (!link) return false;
            variant* lv = link->m_store.find(_kstr);
            if (!lv) return false;
            auto fail = [&](DotWhat _what) {
                error_type et;
                std::string msg;
                dot_failure(DotOp::Remove, _r, DotTerminal{DotWhere::LinkTable, _what, lv},
                            DotMiss::None, et, msg);
                throw script_exception{et, msg};
            };
            if (!lv->is<anyptr>()) fail(DotWhat::Data);
            const anyptr& lap = lv->to<anyptr>();
            if (anyptr_ex<call_able>::as(lap)) fail(DotWhat::Callable);
            if (!anyptr_ex<link_area>::as(lap)) fail(DotWhat::Data);
            link->m_store.remove(_kstr);
            return true;
        }

        bool walker::remove_dot(const varvec& _tree, walker& _w) {
            if (_tree.size() < 3) return false;
            dot_resolved r = resolve_dot(_tree, _w.state);
            const variant& rk = r.key();

            auto remove_fail = [&](const DotTerminal& _t) {
                error_type et;
                std::string msg;
                dot_failure(DotOp::Remove, r, _t, DotMiss::None, et, msg);
                throw script_exception{et, msg};
            };

            if (r.kind == TerminalKind::T_Callable || rk.null()) remove_fail(classify_dot(r, r.parent));

            static const std::string s_empty;
            const std::string& kstr = rk.is<std::string>() ? rk.to<std::string>() : s_empty;
            bool ok = false;

            if (r.link_owner && r.parent_kind != ParentKind::Area) remove_fail(classify_dot(r, r.parent));

            switch (r.parent_kind) {
            case ParentKind::Frame:
            case ParentKind::Entity:
                if (r.parent) remove_fail(DotTerminal{DotWhere::Slot, DotWhat::Data, r.parent});
                throw script_exception{error_type::TypeError, std::string(s_remove_target)};

            case ParentKind::Link: ok = remove_dot_link(r, kstr); break;
            case ParentKind::Area: remove_fail(DotTerminal{DotWhere::AreaTable, DotWhat::Callable, r.parent});
            case ParentKind::Value: remove_fail(classify_dot(r, r.parent));

            case ParentKind::Map: {
                if (!r.parent || !r.parent->is<varmap>())
                    throw script_exception{error_type::TypeError,
                                           std::string("Type does not support remove [i]")};
                if (!rk.is<std::string>())
                    throw script_exception{error_type::TypeError,
                                           std::string("map key must be a string")};
                auto& m = r.parent->as<varmap>();
                if (m.contain(kstr)) {
                    m.erase(kstr);
                    ok = true;
                }
                break;
            }
            case ParentKind::Vec: ok = remove_vec(*r.parent, rk); break;
            case ParentKind::Lst: ok = remove_lst(*r.parent, rk); break;
            default:
                throw script_exception{error_type::TypeError, std::string(s_remove_target)};
            }
            return ok;
        }

        bool walker::remove_index(const varvec& _tree, walker& _w) {
            auto& obj_load = _tree[1].to<varvec>();
            variant idx = walker::eval_arg(_tree[2], _w);

            variant* v = nullptr;
            if (!obj_load.empty() && obj_load[0].is<OPTYPE>()) {
                op_enum obj_op = static_cast<op_enum>(obj_load[0].to<OPTYPE>());
                if (obj_op == O_LOAD) {
                    const std::string& vname = obj_load[1].to<std::string>();
                    v = _w.state.var_ptr(vname);
                    if (!v) return false;
                } else if (obj_op == O_INDEX || obj_op == O_DOT || obj_op == O_ILOAD) {
                    target_resolved tr =
                        walker::resolve_target(obj_load, _w, resolve_mode::write, false, false);
                    if (tr.type == target_resolved::kind::slot) v = tr.slot;
                }
            }
            if (!v)
                throw script_exception{error_type::TypeError,
                                       std::string("Cannot remove from temporary index")};

            switch (v->type()) {
            case variant::id<varvec>(): return remove_vec(*v, idx);
            case variant::id<varlst>(): return remove_lst(*v, idx);
            case variant::id<varmap>(): return remove_map(*v, idx);
            default:
                throw script_exception{error_type::TypeError,
                                       std::string("Type does not support remove [i]")};
            }
        }

        bool walker::remove_vec(variant& _container, const variant& _key) {
            if (!_container.is<varvec>())
                throw script_exception{error_type::TypeError,
                                       std::string("Type does not support remove [i]")};
            if (_key.null())
                throw script_exception{error_type::ConvError, std::string("Cannot remove with null index")};
            auto& vec = _container.as<varvec>();
            int_64 i = cov_int(_key);
            if (i == -1) i = static_cast<int_64>(vec.size()) - 1;
            if (i < 0 || static_cast<size_t>(i) >= vec.size()) return false;
            vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
            return true;
        }

        bool walker::remove_lst(variant& _container, const variant& _key) {
            if (!_container.is<varlst>())
                throw script_exception{error_type::TypeError,
                                       std::string("Type does not support remove [i]")};
            if (_key.null())
                throw script_exception{error_type::ConvError, std::string("Cannot remove with null index")};
            auto& lst = _container.as<varlst>();
            int_64 i = cov_int(_key);
            if (i == -1) i = static_cast<int_64>(lst.size()) - 1;
            if (i < 0 || static_cast<size_t>(i) >= lst.size()) return false;
            auto it = lst.begin();
            for (int_64 n = 0; n < i; ++n) ++it;
            lst.erase(it);
            return true;
        }

        bool walker::remove_map(variant& _container, const variant& _key) {
            if (!_container.is<varmap>())
                throw script_exception{error_type::TypeError,
                                       std::string("Type does not support remove [i]")};
            if (_key.null())
                throw script_exception{error_type::ConvError, std::string("Cannot remove with null index")};
            if (!_key.is<std::string>())
                throw script_exception{error_type::TypeError, std::string("map key must be a string")};
            auto& map = _container.as<varmap>();
            const std::string& key = _key.to<std::string>();
            if (!map.contain(key)) return false;
            map.erase(key);
            return true;
        }

        variant walker::index_get_val(const variant& _obj, const variant& _key) {
            return index_value(_obj, _key);
        }

        variant walker::index_set_val(variant& _obj, const variant& _key, variant&& _val,
                                      impl_import* _owner, bool _overflow_check) {
            if (_obj.is<std::string>() || _obj.is<bytes>()) {
                if (_key.null()) {
                    int_64 b = byte_value(_val, _overflow_check);
                    byte_append(_obj, b);
                    return variant(b);
                }
                uint_64 idx = byte_index(_obj, _key);
                int_64 b = byte_value(_val, _overflow_check);
                byte_put(_obj, idx, b);
                return variant(b);
            }
            if (_obj.is<varvec>()) {
                auto& vec = _obj.as<varvec>();
                if (_key.null()) {
                    vec.push_back(std::move(_val));
                    bind_owner(vec.back(), _owner);
                    return vec.back();
                }
                int_64 idx = to_int_strict(_key);
                if (idx == -1) idx = static_cast<int_64>(vec.size()) - 1;
                if (idx < 0 || static_cast<size_t>(idx) >= vec.size())
                    throw script_exception{error_type::IndexError,
                                           std::string("vec index out of range")};
                vec[static_cast<size_t>(idx)] = std::move(_val);
                bind_owner(vec[static_cast<size_t>(idx)], _owner);
                return vec[static_cast<size_t>(idx)];
            }
            if (_obj.is<varlst>()) {
                auto& lst = _obj.as<varlst>();
                if (_key.null()) {
                    lst.push_back(std::move(_val));
                    bind_owner(lst.back(), _owner);
                    return lst.back();
                }
                int_64 idx = to_int_strict(_key);
                if (idx == -1) idx = static_cast<int_64>(lst.size()) - 1;
                if (idx < 0 || static_cast<size_t>(idx) >= lst.size())
                    throw script_exception{error_type::IndexError,
                                           std::string("lst index out of range")};
                auto it = lst.begin();
                std::advance(it, static_cast<size_t>(idx));
                *it = std::move(_val);
                bind_owner(*it, _owner);
                return *it;
            }
            if (_obj.is<varmap>()) {
                if (!_key.is<std::string>())
                    throw script_exception{error_type::TypeError,
                                           std::string("map key must be a string")};
                auto& mp = _obj.as<varmap>();
                variant& slot = mp[_key.to<std::string>()];
                slot = std::move(_val);
                bind_owner(slot, _owner);
                return slot;
            }
            throw script_exception{error_type::TypeError,
                                   std::string("Cannot index ") + type_name_script(_obj)};
        }

        static std::string normalize_enc(const std::string& _enc) {
            std::string result;
            result.reserve(_enc.size());
            for (char c : _enc) {
                if (c >= 'A' && c <= 'Z') result += char(c - 'A' + 'a');
                else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) result += c;
            }
            return result;
        }

        static const char* const s_enc_names[]{"utf8", "utf8bom", "gbk", "utf16", "utf16le", "utf16lebom", "utf16be", "utf16bebom", "hex", "base64"};
        static const size_t s_enc_name_count = sizeof(s_enc_names) / sizeof(s_enc_names[0]);

        static size_t enc_edit_distance(const std::string& _a, const std::string& _b) {
            std::vector<size_t> row(_b.size() + 1);
            for (size_t j = 0; j <= _b.size(); j++) row[j] = j;
            for (size_t i = 1; i <= _a.size(); i++) {
                size_t diag = row[0];
                row[0] = i;
                for (size_t j = 1; j <= _b.size(); j++) {
                    size_t above = row[j];
                    row[j] = alx::min_value(diag + (_a[i - 1] == _b[j - 1] ? 0 : 1), alx::min_value(above + 1, row[j - 1] + 1));
                    diag = above;
                }
            }
            return row[_b.size()];
        }

        static std::string unknown_encoding(const std::string& _enc, const std::string& _key) {
            std::vector<std::pair<size_t, size_t>> ranked(s_enc_name_count);
            for (size_t i = 0; i < s_enc_name_count; i++)
                ranked[i] = std::make_pair(enc_edit_distance(_key, s_enc_names[i]), i);
            std::sort(ranked.begin(), ranked.end());

            std::string result{"Unknown encoding: "};
            result += _enc + " (did you mean: ";
            for (size_t i = 0; i < 3; i++) result += std::string(i ? ", " : "") + s_enc_names[ranked[i].second];
            result += "; valid: ";
            for (size_t i = 0; i < s_enc_name_count; i++) result += std::string(i ? ", " : "") + s_enc_names[i];
            return result + "; case and separators are ignored)";
        }

        static strutil::CODE_FORMAT parse_code_format(const std::string& _enc) {
            static const struct {
                const char* key;
                strutil::CODE_FORMAT fmt;
            } s_aliases[]{
                {"utf8", strutil::UTF8},
                {"utf8bom", strutil::UTF8_BOM},
                {"gbk", strutil::GBK},
                {"utf16", strutil::UTF16_LE},
                {"utf16le", strutil::UTF16_LE},
                {"utf16lebom", strutil::UTF16_LE_BOM},
                {"utf16be", strutil::UTF16_BE},
                {"utf16bebom", strutil::UTF16_BE_BOM},
            };
            std::string key = normalize_enc(_enc);
            for (const auto& alias : s_aliases) {
                if (key == alias.key) return alias.fmt;
            }

            throw script_exception{error_type::ConvError, unknown_encoding(_enc, key)};
        }

        static variant cast_to_string(const variant* _args, size_t _argc) {
            if (_argc == 0) return variant(std::string());
            const variant& v1 = _args[0];
            if (_argc == 1) return variant(cov_string(v1));
            if (_argc == 2) {
                if (v1.is<bytes>()) {
                    std::string enc = cov_string(_args[1]);
                    std::string key = normalize_enc(enc);
                    auto& b = v1.to<bytes>();
                    if (key == "hex") return variant(b.to_hex());
                    if (key == "base64") return variant(b.to_base64());
                    auto fmt = parse_code_format(enc);
                    return variant(strutil::code_conver(
                        std::string(reinterpret_cast<const char*>(b.data()), b.size()),
                        strutil::UTF8, fmt));
                }
                if (v1.is<int_64>()) {
                    int_64 val = v1.to<int_64>();
                    int base = static_cast<int>(cov_int(_args[1]));
                    if (base != 2 && base != 8 && base != 10 && base != 16)
                        throw script_exception{error_type::ConvError,
                                               std::string("Base must be 2, 8, 10, or 16")};
                    static const char digits[] = "0123456789abcdef";
                    bool neg = val < 0;
                    uint_64 u = val >= 0 ? static_cast<uint_64>(val)
                                         : static_cast<uint_64>(-(val + 1)) + 1ULL;
                    const char* prefix = base == 16 ? "0x" : base == 8 ? "0o"
                                                         : base == 2   ? "0b"
                                                                       : "";
                    if (u == 0) return variant((neg ? "-" : std::string()) + prefix + "0");
                    char buf[72];
                    char* p = buf + sizeof(buf);
                    uint_64 ub = static_cast<uint_64>(base);
                    while (u > 0) {
                        *--p = digits[u % ub];
                        u /= ub;
                    }
                    std::string out;
                    if (neg) out.push_back('-');
                    out.append(prefix);
                    out.append(p, static_cast<size_t>((buf + sizeof(buf)) - p));
                    return variant(std::move(out));
                }
                if (v1.is<double>()) {
                    double val = v1.to<double>();
                    int_64 raw_prec = cov_int(_args[1]);
                    char buf[512];
                    int needed = 0;
                    if (raw_prec == 0) {
                        needed = snprintf(buf, sizeof(buf), "%.0f", val);
                    } else if (raw_prec > 0) {
                        constexpr int_64 k_max_fprec = 65536;
                        int prec = static_cast<int>(raw_prec > k_max_fprec ? k_max_fprec : raw_prec);
                        needed = snprintf(buf, sizeof(buf), "%.*f", prec, val);
                        if (needed >= static_cast<int>(sizeof(buf))) {
                            std::string out(static_cast<size_t>(needed), '\0');
                            snprintf(&out[0], out.size() + 1, "%.*f", prec, val);
                            return variant(std::move(out));
                        }
                    } else {
                        uint_64 abs_p = static_cast<uint_64>(0) - static_cast<uint_64>(raw_prec);
                        int prec = static_cast<int>(abs_p > 1024u ? 1024u : abs_p);
                        needed = snprintf(buf, sizeof(buf), "%.*g", prec, val);
                        if (needed >= static_cast<int>(sizeof(buf))) {
                            std::string out(static_cast<size_t>(needed), '\0');
                            snprintf(&out[0], out.size() + 1, "%.*g", prec, val);
                            return variant(std::move(out));
                        }
                    }
                    if (needed < 0) return variant(std::string());
                    return variant(std::string(buf, static_cast<size_t>(needed)));
                }
            }
            if (v1.is<bytes>() || v1.is<int_64>() || v1.is<double>())
                throw script_exception{error_type::ArgError,
                                       std::string("string: too many arguments for this form")};
            std::string pattern = cov_string(v1);
            std::vector<std::string> fmt_args;
            fmt_args.reserve(_argc - 1);
            for (size_t i = 1; i < _argc; ++i) {
                const variant& v = _args[i];
                switch (v.type()) {
                case variant::id<std::string>(): fmt_args.push_back(v.to<std::string>()); break;
                case variant::id<int_64>(): fmt_args.push_back(std::to_string(v.to<int_64>())); break;
                case variant::id<double>(): fmt_args.push_back(fmt_double(v.to<double>())); break;
                case variant::id<bool>(): fmt_args.push_back(v.to<bool>() ? "true" : "false"); break;
                default: fmt_args.push_back(cov_string(v)); break;
                }
            }
            return variant(strutil::format(pattern, fmt_args));
        }

        static variant cast_to_bytes(const variant* _args, size_t _argc) {
            if (_argc == 0) return variant(bytes());
            if (_argc > 2)
                throw script_exception{error_type::ArgError,
                                       std::string("bytes: at most 2 arguments")};
            const variant& v1 = _args[0];
            if (v1.null()) return variant(bytes());
            if (!v1.is<std::string>())
                throw script_exception{error_type::TypeError,
                                       std::string("bytes() expects string, got ") +
                                           type_name_script(v1)};
            if (_argc == 1) return variant(bytes(v1.to<std::string>()));
            std::string enc = cov_string(_args[1]);
            std::string key = normalize_enc(enc);
            const auto& s = v1.to<std::string>();
            if (key == "hex") return variant(bytes::from_hex(s));
            if (key == "base64") return variant(bytes::from_base64(s));
            auto fmt = parse_code_format(enc);
            return variant(bytes(strutil::code_conver(s, fmt, strutil::UTF8)));
        }

        variant walker::eval_type_cast(uint_8 _cast_type, const variant* _args, size_t _argc,
                                       walker& _w) {
            if ((_cast_type & 0x80u) != 0) {
                if (_argc >= 1 &&
                    (_args[0].is<bytes>() || _args[0].is<int_64>() || _args[0].is<double>()))
                    throw script_exception{error_type::ArgError,
                                           std::string("string: too many arguments for this form")};
                return variant();
            }
            switch (static_cast<bc_cast_type>(_cast_type)) {
            case BC_CAST_INT:
                if (_argc == 0) return variant(int_64(0));
                if (_argc == 1) return variant(cov_int(_args[0]));
                throw script_exception{error_type::ArgError, std::string("int: at most 1 argument")};
            case BC_CAST_FLOAT:
                if (_argc == 0) return variant(0.0);
                if (_argc == 1) return variant(cov_float(_args[0]));
                throw script_exception{error_type::ArgError, std::string("float: at most 1 argument")};
            case BC_CAST_BOOL:
                if (_argc == 0) return variant(false);
                if (_argc == 1) return variant(cov_bool(_args[0]));
                throw script_exception{error_type::ArgError, std::string("bool: at most 1 argument")};
            case BC_CAST_STRING: return cast_to_string(_args, _argc);
            case BC_CAST_BYTES: return cast_to_bytes(_args, _argc);
            case BC_CAST_VEC:
                if (_argc == 0) return variant(varvec());
                if (_argc == 1) return variant(cov_vec(_args[0]));
                throw script_exception{error_type::ArgError, std::string("vec: at most 1 argument")};
            case BC_CAST_MAP:
                if (_argc == 0) return variant(varmap());
                if (_argc == 1) return variant(cov_map(_args[0]));
                throw script_exception{error_type::ArgError,
                                       std::string("map: incomplete key/value pair")};
            case BC_CAST_LST:
                if (_argc == 0) return variant(varlst());
                if (_argc == 1) return variant(cov_lst(_args[0]));
                throw script_exception{error_type::ArgError, std::string("lst: at most 1 argument")};
            case BC_CAST_TYPE: {
                if (_argc > 1)
                    throw script_exception{error_type::ArgError,
                                           std::string("type: at most 1 argument")};
                variant v = _argc == 1 ? _args[0] : variant();
                return variant(std::string(type_name_script(v, _w.m_cfg.type_ex_ptr,
                                                            _w.m_cfg.type_ex_ud, _w.mgr)));
            }
            default:
                throw script_exception{error_type::RuntimeError, std::string("Invalid cast type")};
            }
        }

        variant walker::store_target_val(const varvec& _lhs, variant&& _val, walker& _w) {
            target_resolved t = walker::resolve_target(_lhs, _w, resolve_mode::write, false);
            if (t.type == target_resolved::kind::byte) {
                if (t.key.null()) {
                    int_64 b = byte_value(_val, _w.m_cfg.overflow_check);
                    byte_append(*t.parent, b);
                    return variant(b);
                }
                uint_64 i = byte_index(*t.parent, t.key);
                int_64 b = byte_value(_val, _w.m_cfg.overflow_check);
                byte_put(*t.parent, i, b);
                return variant(b);
            }
            if (t.type == target_resolved::kind::slice) {
                walker::store_slice(t, _val);
                return _val;
            }
            if (t.type == target_resolved::kind::slot) {
                if (t.slot->is<anyptr>() && anyptr_ex<call_able>::as(t.slot->to<anyptr>()))
                    throw script_exception{error_type::NameError,
                                           std::string("Cannot assign to function")};
                *t.slot = std::move(_val);
                bind_owner(*t.slot, t.owner);
                return *t.slot;
            }
            return _val;
        }

    }
}
