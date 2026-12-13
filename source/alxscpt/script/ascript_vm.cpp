/*****************************************************************/ /**
 * \file   ascript_vm.cpp
 * \brief  Register-based bytecode VM dispatch loop & frame execution
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#include "ascript_vm.h"
#include "ascript_emit.h"
#include "ascript_fwrap.h"
#include "ascript_lex.h"
#include "ascript_parse.h"
#include "ascript_utils.h"
#include <algorithm>
#include <cmath>

namespace alx {
    namespace script {

        namespace {

            inline int_64 vm_wrap_add(int_64 _a, int_64 _b) {
                return static_cast<int_64>(static_cast<uint_64>(_a) + static_cast<uint_64>(_b));
            }
            inline int_64 vm_wrap_sub(int_64 _a, int_64 _b) {
                return static_cast<int_64>(static_cast<uint_64>(_a) - static_cast<uint_64>(_b));
            }
            inline int_64 vm_wrap_mul(int_64 _a, int_64 _b) {
                return static_cast<int_64>(static_cast<uint_64>(_a) * static_cast<uint_64>(_b));
            }
            inline int_64 vm_wrap_shl(int_64 _a, int_64 _b) {
                return static_cast<int_64>(static_cast<uint_64>(_a) << (_b & 63));
            }
            inline int_64 vm_wrap_shr(int_64 _a, int_64 _b) {
                return _a >> (_b & 63);
            }

            ALX_FCINL void vm_set_int(variant& _dst, int_64 _v) {
                if (_dst.is<int_64>()) _dst.as<int_64>() = _v;
                else _dst = variant(_v);
            }

            ALX_FCINL void vm_set_double(variant& _dst, double _v) {
                if (_dst.is<double>()) _dst.as<double>() = _v;
                else _dst = variant(_v);
            }

            ALX_FCINL void vm_set_bool(variant& _dst, bool _v) {
                if (_dst.is<bool>()) _dst.as<bool>() = _v;
                else _dst = variant(_v);
            }

            ALX_FCINL void vm_copy_fast(variant& _dst, const variant& _src) {
                if (_src.is<int_64>()) vm_set_int(_dst, _src.to<int_64>());
                else if (_src.is<double>()) vm_set_double(_dst, _src.to<double>());
                else if (_src.is<bool>()) vm_set_bool(_dst, _src.to<bool>());
                else _dst = _src;
            }

            ALX_FCINL void vm_move_fast(variant& _dst, variant&& _src) {
                if (_src.is<int_64>()) vm_set_int(_dst, _src.to<int_64>());
                else if (_src.is<double>()) vm_set_double(_dst, _src.to<double>());
                else if (_src.is<bool>()) vm_set_bool(_dst, _src.to<bool>());
                else _dst = std::move(_src);
            }

            ALX_FCINL size_t vm_ic_slot(const bc_proto* _p, uint_32 _pc) {
                return (static_cast<size_t>(_p->uid) ^
                        (static_cast<size_t>(_pc) * 2654435761u)) &
                       VM_IC_MASK;
            }

            ALX_NOINL const call_able* vm_find_def_ic_slow(walker& _w, vm_state& _vm,
                                                           const bc_proto* _proto, uint_32 _pc,
                                                           const std::string& _name) {
                impl_import* ent = _w.state.current;
                if (!_vm.frames.empty()) _vm.frames.back().pc = _pc + 1;
                const call_able* ca = walker::find_def(_w, _name);
                if (ca && ca->home == -1 && ca->home_vm == -1 && ent && _proto->uid) {
                    vm_ic_call& ic = _vm.ic->ic_call[vm_ic_slot(_proto, _pc)];
                    ic.proto_id = _proto->uid;
                    ic.pc = _pc;
                    ic.local_def_ver = _vm.ic->local_def_ver;
                    ic.ent = ent;
                    ic.ca = ca;
                    ic.meta_argc = 0xFF;
                }
                return ca;
            }

            // O(1) cached def lookup; invalidated on local def creation via local_def_ver
            ALX_FCINL const call_able* vm_find_def_ic(walker& _w, vm_state& _vm,
                                                      const bc_proto* _proto, uint_32 _pc,
                                                      const std::string& _name) {
                impl_import* ent = _w.state.current;
                if (ent && _proto->uid) {
                    vm_ic_call& ic = _vm.ic->ic_call[vm_ic_slot(_proto, _pc)];
                    if (ic.proto_id == _proto->uid && ic.pc == _pc && ic.ent == ent &&
                        ic.local_def_ver == _vm.ic->local_def_ver) {
                        return ic.ca;
                    }
                }
                return vm_find_def_ic_slow(_w, _vm, _proto, _pc, _name);
            }

            ALX_NOINL variant* vm_var_ptr_ic_slow(walker& _w, vm_state& _vm, const bc_proto* _proto,
                                                  uint_32 _pc, const std::string& _name) {
                impl_import* ent = _w.state.current;
                if (!_vm.frames.empty()) _vm.frames.back().pc = (_pc & 0x0FFFFFFFu) + 1;
                variant* p = _w.state.var_ptr(_name);
                if (p && ent && _proto->uid) {
                    size_t idx = 0;
                    if (ent->m_store.find_idx(_name, idx) == p) {
                        vm_ic_var& ic = _vm.ic->ic_var[vm_ic_slot(_proto, _pc)];
                        ic.proto_id = _proto->uid;
                        ic.pc = _pc;
                        ic.ent = ent;
                        ic.scope_ver = _w.state.scope_ver;
                        ic.slot_idx = static_cast<uint_32>(idx);
                    }
                }
                return p;
            }

            ALX_FCINL variant* vm_var_ptr_ic(walker& _w, vm_state& _vm, const bc_proto* _proto,
                                             uint_32 _pc, const std::string& _name) {
                impl_import* ent = _w.state.current;
                if (ent && _proto->uid) {
                    vm_ic_var& ic = _vm.ic->ic_var[vm_ic_slot(_proto, _pc)];
                    if (ic.proto_id == _proto->uid && ic.pc == _pc && ic.ent == ent) {
                        if (ic.scope_ver == _w.state.scope_ver)
                            return &ent->m_store.m_data[ic.slot_idx];
                        if (!_vm.frames.empty() && _vm.frames.back().is_clean &&
                            (!_vm.frames.back().callee ||
                             (_vm.frames.back().callee->home < 0 &&
                              _vm.frames.back().callee->home_vm < 0))) {
                            ic.scope_ver = _w.state.scope_ver;
                            return &ent->m_store.m_data[ic.slot_idx];
                        }
                    }
                }
                return vm_var_ptr_ic_slow(_w, _vm, _proto, _pc, _name);
            }

            inline bool vm_switch_eq(const variant& _a, const variant& _b) {
                if (_a.null() && _b.null()) return true;
                switch (type_pair(_a, _b)) {
                case type_pair<int_64, int_64>(): return _a.to<int_64>() == _b.to<int_64>();
                case type_pair<double, double>(): return _a.to<double>() == _b.to<double>();
                case type_pair<int_64, double>():
                    return static_cast<double>(_a.to<int_64>()) == _b.to<double>();
                case type_pair<double, int_64>():
                    return _a.to<double>() == static_cast<double>(_b.to<int_64>());
                case type_pair<std::string, std::string>():
                    return _a.to<std::string>() == _b.to<std::string>();
                case type_pair<bool, bool>(): return _a.to<bool>() == _b.to<bool>();
                case type_pair<bytes, bytes>():
                case type_pair<varvec, varvec>():
                case type_pair<varlst, varlst>():
                case type_pair<varmap, varmap>(): return eq_cmp(_a, _b);
                default: return false;
                }
            }

            ALX_NOINL bool vm_cmp_slow(const variant& _a, const variant& _b, uint_8 _op) {
                if (_op == 0) return eq_cmp(_a, _b);
                if (_op == 1) return !eq_cmp(_a, _b);
                if (_op == 6) return vm_switch_eq(_a, _b);
                switch (type_pair(_a, _b)) {
                case type_pair<int_64, double>():
                case type_pair<double, int_64>():
                case type_pair<double, double>(): {
                    double da = _a.is<double>() ? _a.to<double>()
                                                : static_cast<double>(_a.to<int_64>());
                    double db = _b.is<double>() ? _b.to<double>()
                                                : static_cast<double>(_b.to<int_64>());
                    switch (_op) {
                    case 2: return da < db;
                    case 3: return da > db;
                    case 4: return da <= db;
                    default: return da >= db;
                    }
                }
                case type_pair<std::string, std::string>(): {
                    const std::string& sa = _a.to<std::string>();
                    const std::string& sb = _b.to<std::string>();
                    switch (_op) {
                    case 2: return sa < sb;
                    case 3: return sa > sb;
                    case 4: return sa <= sb;
                    default: return sa >= sb;
                    }
                }
                default:
                    throw script_exception{error_type::TypeError,
                                           std::string("Cannot compare different types")};
                }
            }

            inline void vm_trim_aux(vm_state& _vm, size_t _frame_depth) {
                while (!_vm.loop_prots.empty() && _vm.loop_prots.back().frame_depth > _frame_depth)
                    _vm.loop_prots.pop_back();
                while (!_vm.iters.empty() && _vm.iters.back().frame_depth > _frame_depth)
                    _vm.iters.pop_back();
            }

            inline void vm_trim_iters(vm_state& _vm, size_t _vm_frame_depth) {
                while (!_vm.iters.empty() && _vm.iters.back().vm_frame_depth > _vm_frame_depth)
                    _vm.iters.pop_back();
            }

            ALX_NOINL void vm_upval_oob() {
                throw script_exception{error_type::RuntimeError,
                                       std::string("lexical parent frame out of order")};
            }

            ALX_FCINL variant* vm_frame_slot_ptr(const vm_state& _vm, const vm_frame& _f,
                                                 uint_16 _slot) {
                if (_slot < _f.ref_count) {
                    variant* rp = _vm.ref_ptrs[_f.ref_base + _slot];
                    if (rp) return rp;
                }
                return &_f.regs[_slot];
            }

            ALX_FCINL variant* vm_upval_ptr(vm_state& _vm, uint_16 _depth, uint_16 _slot) {
                int_32 fi = static_cast<int_32>(_vm.frames.size()) - 1;
                for (uint_16 d = 0; d < _depth; ++d) {
                    const vm_frame& f = _vm.frames[fi];
                    if (!f.callee || f.callee->home_vm < 0 || f.callee->home_vm >= fi)
                        vm_upval_oob();
                    fi = f.callee->home_vm;
                }
                const vm_frame& target = _vm.frames[fi];
                if (_slot >= target.reg_count) vm_upval_oob();
                return vm_frame_slot_ptr(_vm, target, _slot);
            }

            ALX_FCINL variant* vm_inc_var_target(walker& _w, vm_state& _vm,
                                                 const bc_proto* _proto, uint_32 _pc,
                                                 const variant& _k, uint_8 _f) {
                if (_f == 0) {
                    const std::string& name = _k.to<std::string>();
                    variant* p = vm_var_ptr_ic(_w, _vm, _proto, _pc, name);
                    if (!p)
                        throw script_exception{error_type::NameError,
                                               std::string("Undefined: ") + name};
                    return p;
                }
                _vm.frames.back().pc = _pc + 1;
                variant* p = walker::resolve_slot(_k.to<varvec>(), _w, true);
                if (!p)
                    throw script_exception{error_type::TypeError, std::string("not an lvalue")};
                return p;
            }

            ALX_FCINL void vm_inc_dec_slot(variant* _p, variant& _dst, bool _is_inc,
                                           bool _is_pre, bool _ovf) {
                int_64 old = to_int_strict(*_p);
                if (_is_inc) {
                    if (_ovf && old == max_int_64)
                        throw script_exception{error_type::OverflowError,
                                               std::string("Integer increment overflow")};
                    int_64 val = vm_wrap_add(old, 1);
                    _p->as<int_64>() = val;
                    if (_is_pre) {
                        if (&_dst != _p) vm_set_int(_dst, val);
                    } else {
                        vm_set_int(_dst, old);
                    }
                } else {
                    if (_ovf && old == min_int_64)
                        throw script_exception{error_type::OverflowError,
                                               std::string("Integer decrement overflow")};
                    int_64 val = vm_wrap_sub(old, 1);
                    _p->as<int_64>() = val;
                    if (_is_pre) {
                        if (&_dst != _p) vm_set_int(_dst, val);
                    } else {
                        vm_set_int(_dst, old);
                    }
                }
            }

            ALX_NOINL variant* vm_index_lvalue_slow(variant* _v, const variant& _key) {
                if (_v->is<varvec>()) {
                    if (_key.null())
                        throw script_exception{
                            error_type::TypeError,
                            std::string("append index [null] is not a valid target for read-modify-write")};
                    varvec& vec = _v->as<varvec>();
                    int_64 i = cov_int(_key);
                    if (i == -1) i = static_cast<int_64>(vec.size()) - 1;
                    if (i < 0 || static_cast<uint_64>(i) >= vec.size())
                        throw script_exception{error_type::IndexError,
                                               std::string("vec index out of range")};
                    return &vec[static_cast<uint_64>(i)];
                }
                if (_v->is<varlst>()) {
                    if (_key.null())
                        throw script_exception{
                            error_type::TypeError,
                            std::string("append index [null] is not a valid target for read-modify-write")};
                    varlst& lst = _v->as<varlst>();
                    int_64 i = cov_int(_key);
                    if (i == -1) i = static_cast<int_64>(lst.size()) - 1;
                    if (i < 0 || static_cast<uint_64>(i) >= lst.size())
                        throw script_exception{error_type::IndexError,
                                               std::string("lst index out of range")};
                    auto it = lst.begin();
                    for (int_64 n = 0; n < i; ++n) ++it;
                    return &*it;
                }
                if (_v->is<varmap>()) {
                    if (!_key.is<std::string>())
                        throw script_exception{error_type::TypeError,
                                               std::string("map key must be a string")};
                    varmap& m = _v->as<varmap>();
                    const std::string& ks = _key.to<std::string>();
                    variant* slot = m.peek(ks);
                    if (!slot)
                        throw script_exception{error_type::KeyError,
                                               std::string("map key not found: ") + ks};
                    return slot;
                }
                if (_v->is<std::string>())
                    throw script_exception{
                        error_type::TypeError,
                        std::string("string element does not support compound assignment or increment")};
                if (_v->is<bytes>())
                    throw script_exception{
                        error_type::TypeError,
                        std::string("bytes element does not support compound assignment or increment")};
                throw script_exception{error_type::TypeError,
                                       std::string("Type does not support [i]")};
            }

            ALX_FCINL variant* vm_index_lvalue(variant* _v, const variant& _key) {
                if (_v->is<varvec>() && _key.is<int_64>()) {
                    varvec& vec = _v->as<varvec>();
                    int_64 i = _key.to<int_64>();
                    if (i == -1) i = static_cast<int_64>(vec.size()) - 1;
                    if (i >= 0 && static_cast<uint_64>(i) < vec.size())
                        return &vec[static_cast<uint_64>(i)];
                } else if (_v->is<varmap>() && _key.is<std::string>()) {
                    if (variant* slot = _v->as<varmap>().peek(_key.to<std::string>()))
                        return slot;
                }
                return vm_index_lvalue_slow(_v, _key);
            }

            ALX_NOINL void vm_index_get_slow(variant& _dst, const variant& _ov,
                                             const variant& _kv) {
                if (_ov.is<bytes>() && _kv.is<int_64>()) {
                    const bytes& b = _ov.to<bytes>();
                    int_64 idx = _kv.to<int_64>();
                    if (idx == -1) idx = static_cast<int_64>(b.size()) - 1;
                    if (idx < 0 || static_cast<size_t>(idx) >= b.size())
                        throw script_exception{error_type::IndexError,
                                               std::string("bytes index out of range")};
                    vm_set_int(_dst, static_cast<int_64>(b[static_cast<size_t>(idx)]));
                    return;
                }
                if (_kv.null()) {
                    if (_ov.is<varvec>()) {
                        vm_set_int(_dst, static_cast<int_64>(_ov.to<varvec>().size()));
                        return;
                    }
                    if (_ov.is<bytes>()) {
                        vm_set_int(_dst, static_cast<int_64>(_ov.to<bytes>().size()));
                        return;
                    }
                    if (_ov.is<std::string>()) {
                        vm_set_int(_dst, static_cast<int_64>(_ov.to<std::string>().size()));
                        return;
                    }
                    if (_ov.is<varmap>()) {
                        vm_set_int(_dst, static_cast<int_64>(_ov.to<varmap>().size()));
                        return;
                    }
                    if (_ov.is<varlst>()) {
                        vm_set_int(_dst, static_cast<int_64>(_ov.to<varlst>().size()));
                        return;
                    }
                }
                _dst = walker::index_get_val(_ov, _kv);
            }

            ALX_NOINL void vm_index_set_slow(variant& _ov, const variant& _kv, variant& _vv,
                                             impl_import* _ent, bool _ovf) {
                if (_ov.is<varvec>() && _kv.null()) {
                    auto& vec = _ov.as<varvec>();
                    vec.push_back(_vv);
                    bind_owner(vec.back(), _ent);
                    return;
                }
                _vv = walker::index_set_val(_ov, _kv, std::move(_vv), _ent, _ovf);
            }

            ALX_FCINL void vm_index_get_fast(variant& _dst, const variant& _ov,
                                             const variant& _kv) {
                if (_ov.is<varvec>() && _kv.is<int_64>()) {
                    const auto& vec = _ov.to<varvec>();
                    int_64 idx = _kv.to<int_64>();
                    if (idx == -1) idx = static_cast<int_64>(vec.size()) - 1;
                    if (idx < 0 || static_cast<size_t>(idx) >= vec.size())
                        throw script_exception{error_type::IndexError,
                                               std::string("vec index out of range")};
                    const variant& elem = vec[static_cast<size_t>(idx)];
                    if (elem.is<int_64>()) vm_set_int(_dst, elem.to<int_64>());
                    else if (elem.is<double>()) vm_set_double(_dst, elem.to<double>());
                    else if (elem.is<bool>()) vm_set_bool(_dst, elem.to<bool>());
                    else {
                        variant val = elem;
                        _dst = std::move(val);
                    }
                } else if (_ov.is<varmap>() && _kv.is<std::string>()) {
                    const std::string& ks = _kv.to<std::string>();
                    if (const variant* ep = _ov.to<varmap>().peek(ks)) {
                        variant val = *ep;
                        _dst = std::move(val);
                    } else {
                        throw script_exception{error_type::KeyError,
                                               std::string("map key not found: ") + ks};
                    }
                } else {
                    vm_index_get_slow(_dst, _ov, _kv);
                }
            }

            ALX_FCINL void vm_index_set_fast(variant& _ov, const variant& _kv, variant& _vv,
                                             impl_import* _ent, bool _ovf) {
                if (_ov.is<varvec>() && _kv.is<int_64>()) {
                    auto& vec = _ov.as<varvec>();
                    int_64 idx = _kv.to<int_64>();
                    if (idx == -1) idx = static_cast<int_64>(vec.size()) - 1;
                    if (idx < 0 || static_cast<size_t>(idx) >= vec.size())
                        throw script_exception{error_type::IndexError,
                                               std::string("vec index out of range")};
                    variant& slot = vec[static_cast<size_t>(idx)];
                    vm_copy_fast(slot, _vv);
                    bind_owner(slot, _ent);
                } else if (_ov.is<varmap>() && _kv.is<std::string>()) {
                    variant& slot = _ov.as<varmap>()[_kv.to<std::string>()];
                    vm_copy_fast(slot, _vv);
                    bind_owner(slot, _ent);
                } else {
                    vm_index_set_slow(_ov, _kv, _vv, _ent, _ovf);
                }
            }

            ALX_NOINL void vm_add_slow(variant& _dst, const variant& _va,
                                       const variant& _vb) {
                switch (type_pair(_va, _vb)) {
                case type_pair<int_64, double>():
                case type_pair<double, int_64>():
                case type_pair<double, double>():
                    vm_set_double(_dst, _va.to_number() + _vb.to_number());
                    return;
                case type_pair<std::string, std::string>():
                    _dst = variant(_va.to<std::string>() + _vb.to<std::string>());
                    return;
                case type_pair<varvec, varvec>(): {
                    varvec res = _va.to<varvec>();
                    const varvec& bv = _vb.to<varvec>();
                    res.insert(res.end(), bv.begin(), bv.end());
                    _dst = variant(std::move(res));
                    return;
                }
                case type_pair<varlst, varlst>(): {
                    varlst res = _va.to<varlst>();
                    const varlst& bl = _vb.to<varlst>();
                    res.insert(res.end(), bl.begin(), bl.end());
                    _dst = variant(std::move(res));
                    return;
                }
                case type_pair<varmap, varmap>(): {
                    varmap res = _va.to<varmap>();
                    const varmap& bm = _vb.to<varmap>();
                    for (auto it = bm.cbegin(); it != bm.cend(); ++it) res[it.key()] = it.value();
                    _dst = variant(std::move(res));
                    return;
                }
                default:
                    throw script_exception{
                        error_type::TypeError,
                        std::string("Expected numbers, strings, arrays, lists or maps for +")};
                }
            }

            ALX_NOINL void vm_sub_slow(variant& _dst, const variant& _va,
                                       const variant& _vb) {
                if (_va.is_number() && _vb.is_number()) {
                    vm_set_double(_dst, _va.to_number() - _vb.to_number());
                    return;
                }
                throw script_exception{error_type::TypeError,
                                       std::string("Expected numbers for -")};
            }

            ALX_NOINL void vm_mul_slow(variant& _dst, const variant& _va,
                                       const variant& _vb) {
                if (_va.is_number() && _vb.is_number()) {
                    vm_set_double(_dst, _va.to_number() * _vb.to_number());
                    return;
                }
                throw script_exception{error_type::TypeError,
                                       std::string("Expected numbers for *")};
            }

            ALX_NOINL void vm_div_slow(variant& _dst, const variant& _va,
                                       const variant& _vb) {
                if (_va.is_number() && _vb.is_number()) {
                    double db = _vb.to_number();
                    if (db == 0.0)
                        throw script_exception{error_type::DivZeroError,
                                               std::string("Division by zero")};
                    vm_set_double(_dst, _va.to_number() / db);
                    return;
                }
                throw script_exception{error_type::TypeError,
                                       std::string("Expected numbers for /")};
            }

            ALX_NOINL variant vm_op_get_ivar(walker& _w, const variant& _nv) {
                if (!_nv.is<std::string>())
                    throw script_exception{error_type::TypeError,
                                           std::string("Indirect load expects string, got ") +
                                               type_name_script(_nv)};
                const std::string& path = _nv.to<std::string>();
                if (!path.empty() && path[0] == '$') {
                    std::string name = path.substr(1);
                    if (walker::is_bare_ext_name(name)) {
                        if (_w.state.m_engine && _w.state.m_engine->fid_define(name))
                            return _w.state.m_engine->get_define(name);
                        if (_w.state.m_engine && _w.state.m_engine->fid_extend(name))
                            throw script_exception{
                                error_type::TypeError,
                                std::string("extension function cannot be read as value: $") +
                                    name};
                        throw script_exception{error_type::NameError,
                                               std::string("static definition not found: $") +
                                                   name};
                    }
                }
                if (walker::is_simple_name(path)) {
                    variant* p = _w.state.var_ptr(path);
                    if (!p)
                        throw script_exception{error_type::NameError,
                                               std::string("Undefined: ") + path};
                    return *p;
                }
                varvec node;
                node.push_back(variant(static_cast<OPTYPE>(O_ILOAD)));
                node.push_back(variant(path));
                return walker::op_iload(node, _w);
            }

            ALX_NOINL variant vm_op_remove_var(walker& _w, vm_state& _vm, const bc_proto* _proto,
                                               uint_32 _pc, const variant& _k, uint_8 _f) {
                if (_f == 0) return variant(walker::remove_name(_k, _w));
                if (_k.is_vec()) {
                    const varvec& kv = _k.to<varvec>();
                    // Fast path for `remove vec[const_int]` (e.g. `remove stk[-1]`)
                    if (kv.size() == 3 && kv[0].is<OPTYPE>() &&
                        static_cast<op_enum>(kv[0].to<OPTYPE>()) == O_INDEX && kv[1].is_vec()) {
                        const varvec& base = kv[1].to<varvec>();
                        if (base.size() == 2 && base[0].is<OPTYPE>() &&
                            static_cast<op_enum>(base[0].to<OPTYPE>()) == O_LOAD &&
                            base[1].is<std::string>()) {
                            bool has_idx = false;
                            int_64 idx = 0;
                            if (kv[2].is<int_64>()) {
                                idx = kv[2].to<int_64>();
                                has_idx = true;
                            } else if (kv[2].is_vec()) {
                                const varvec& iv = kv[2].to<varvec>();
                                if (iv.size() == 2 && iv[0].is<OPTYPE>() &&
                                    static_cast<op_enum>(iv[0].to<OPTYPE>()) == O_UMINUS &&
                                    iv[1].is<int_64>() && iv[1].to<int_64>() != min_int_64) {
                                    idx = -iv[1].to<int_64>();
                                    has_idx = true;
                                }
                            }
                            if (has_idx) {
                                variant* pv = vm_var_ptr_ic(_w, _vm, _proto, _pc,
                                                            base[1].to<std::string>());
                                if (pv && pv->is<varvec>()) {
                                    auto& vec = pv->as<varvec>();
                                    if (idx == -1) idx = static_cast<int_64>(vec.size()) - 1;
                                    if (idx >= 0 && static_cast<size_t>(idx) < vec.size()) {
                                        if (static_cast<size_t>(idx) + 1 == vec.size())
                                            vec.pop_back();
                                        else
                                            vec.erase(vec.begin() + static_cast<size_t>(idx));
                                        return variant(true);
                                    }
                                }
                            }
                        }
                    }
                }
                varvec remove_node;
                remove_node.push_back(variant(static_cast<OPTYPE>(O_REMOVE)));
                remove_node.push_back(_k);
                return walker::op_remove(remove_node, _w);
            }

            ALX_NOINL void vm_op_dot_get(walker& _w, vm_state& _vm, const bc_proto* _proto,
                                         uint_32 _pc, variant& _dst, const varvec& _tree) {
                const size_t n = _tree.size();
                if (n >= 3 && _tree[1].is<std::string>()) {
                    variant* cur =
                        vm_var_ptr_ic(_w, _vm, _proto, _pc, _tree[1].to<std::string>());
                    if (cur && cur->is<varmap>()) {
                        size_t i = 2;
                        for (; i < n; ++i) {
                            if (!_tree[i].is<std::string>()) {
                                cur = nullptr;
                                break;
                            }
                            cur = cur->as<varmap>().peek(_tree[i].to<std::string>());
                            if (!cur) break;
                            if (i + 1 < n && !cur->is<varmap>()) {
                                cur = nullptr;
                                break;
                            }
                        }
                        if (cur && !cur->is<anyptr>()) {
                            if (cur->is<int_64>()) vm_set_int(_dst, cur->to<int_64>());
                            else if (cur->is<double>()) vm_set_double(_dst, cur->to<double>());
                            else if (cur->is<bool>()) vm_set_bool(_dst, cur->to<bool>());
                            else {
                                // Copy through a temporary so `_dst = _dst.field` cannot UAF `*cur`
                                variant tmp = *cur;
                                _dst = std::move(tmp);
                            }
                            return;
                        }
                    }
                }
                _dst = walker::op_dot(_tree, _w);
            }

            ALX_NOINL void vm_op_store_target(walker& _w, vm_state& _vm, const bc_proto* _proto,
                                              uint_32 _pc, variant& _val, const varvec& _lhs) {
                const size_t n = _lhs.size();
                if (n >= 3 && _lhs[0].is<OPTYPE>() &&
                    static_cast<op_enum>(_lhs[0].to<OPTYPE>()) == O_DOT &&
                    _lhs[1].is<std::string>() && !_val.is<anyptr>()) {
                    variant* cur =
                        vm_var_ptr_ic(_w, _vm, _proto, _pc, _lhs[1].to<std::string>());
                    if (cur && cur->is<varmap>()) {
                        for (size_t i = 2; i + 1 < n; ++i) {
                            if (!_lhs[i].is<std::string>()) {
                                cur = nullptr;
                                break;
                            }
                            cur = cur->as<varmap>().peek(_lhs[i].to<std::string>());
                            if (!cur || !cur->is<varmap>()) {
                                cur = nullptr;
                                break;
                            }
                        }
                        if (cur && _lhs[n - 1].is<std::string>()) {
                            variant* slot =
                                cur->as<varmap>().peek(_lhs[n - 1].to<std::string>());
                            if (slot && !slot->is<anyptr>()) {
                                if (_val.is<int_64>()) vm_set_int(*slot, _val.to<int_64>());
                                else if (_val.is<double>()) vm_set_double(*slot, _val.to<double>());
                                else if (_val.is<bool>()) vm_set_bool(*slot, _val.to<bool>());
                                else {
                                    // Copy through a temporary so `m.a = m` does not destroy `m.a` before reading `m`
                                    variant tmp = _val;
                                    *slot = std::move(tmp);
                                }
                                return;
                            }
                        }
                    }
                }
                _val = walker::store_target_val(_lhs, std::move(_val), _w);
            }

            ALX_NOINL variant vm_op_remove_ivar(walker& _w, const variant& _nv) {
                if (!_nv.is<std::string>())
                    throw script_exception{error_type::TypeError,
                                           std::string("remove @ expects string, got ") +
                                               type_name_script(_nv)};
                const std::string& path = _nv.to<std::string>();
                if (walker::is_simple_name(path))
                    return variant(walker::remove_name(variant(path), _w));
                varvec iload_node;
                iload_node.push_back(variant(static_cast<OPTYPE>(O_ILOAD)));
                iload_node.push_back(variant(path));
                return variant(walker::remove_name(variant(std::move(iload_node)), _w));
            }

            ALX_NOINL void vm_op_iter_init(walker& _w, vm_state& _vm, variant&& _val) {
                vm_iter it;
                it.frame_depth = _w.state.frames->size();
                it.vm_frame_depth = _vm.frames.size();
                uint_16 id = 0;
                for (size_t i = _vm.iters.size(); i > 0; --i) {
                    if (_vm.iters[i - 1].vm_frame_depth != it.vm_frame_depth) break;
                    ++id;
                }
                it.iter_depth = id + 1;
                it.container = std::move(_val);
                switch (it.container.type()) {
                case variant::id<varvec>():
                    it.kind = 1;
                    it.index = 0;
                    break;
                case variant::id<varlst>():
                    it.kind = 2;
                    break;
                case variant::id<varmap>():
                    it.kind = 3;
                    break;
                default:
                    throw script_exception{error_type::TypeError,
                                           std::string("foreach expects vec, lst, or map")};
                }
                _vm.iters.push_back(std::move(it));
                vm_iter& stored = _vm.iters.back();
                if (stored.kind == 2) stored.lst_it = stored.container.to<varlst>().cbegin();
                else if (stored.kind == 3)
                    stored.map_it.reset(
                        new varmap::const_iterator(stored.container.to<varmap>().cbegin()));
            }

            ALX_FCINL int_64 vm_fill_count(const variant& _v) {
                if (!_v.is<int_64>())
                    throw script_exception{error_type::TypeError,
                                           std::string("fill count must be an integer")};
                return _v.to<int_64>();
            }

            ALX_NOINL variant vm_op_new_vec(walker& _w, variant* _base, uint_16 _c,
                                            uint_8 _f_mode) {
                varvec res;
                if (_f_mode == 2) {
                    int_64 count = vm_fill_count(_base[1]);
                    if (_w.m_cfg.max_vecfill > 0 && count > 0 &&
                        static_cast<size_t>(count) > _w.m_cfg.max_vecfill)
                        throw script_exception{error_type::ResourceError,
                                               std::string("Vec fill count exceeds limit")};
                    if (count > 0) {
                        res.reserve(static_cast<size_t>(count));
                        for (int_64 i = 0; i < count; ++i) res.push_back(_base[0]);
                    }
                } else {
                    res.reserve(_c);
                    for (uint_16 i = 0; i < _c; ++i) res.push_back(std::move(_base[i]));
                    if (_f_mode == 1) {
                        int_64 count = vm_fill_count(_base[_c]);
                        if (_w.m_cfg.max_vecfill > 0 && count > 0 &&
                            static_cast<size_t>(count) > _w.m_cfg.max_vecfill)
                            throw script_exception{error_type::ResourceError,
                                                   std::string("Vec fill count exceeds limit")};
                        if (count > 0 && !res.empty()) {
                            variant last = res.back();
                            res.reserve(res.size() + static_cast<size_t>(count - 1));
                            for (int_64 i = 1; i < count; ++i) res.push_back(last);
                        }
                    }
                }
                return variant(std::move(res));
            }

            ALX_NOINL variant vm_op_new_lst(walker& _w, variant* _base, uint_16 _c,
                                            uint_8 _f_mode) {
                varlst res;
                if (_f_mode == 2) {
                    int_64 count = vm_fill_count(_base[1]);
                    if (_w.m_cfg.max_vecfill > 0 && count > 0 &&
                        static_cast<size_t>(count) > _w.m_cfg.max_vecfill)
                        throw script_exception{error_type::ResourceError,
                                               std::string("Lst fill count exceeds limit")};
                    for (int_64 i = 0; i < count; ++i) res.push_back(_base[0]);
                } else {
                    for (uint_16 i = 0; i < _c; ++i) res.push_back(std::move(_base[i]));
                    if (_f_mode == 1) {
                        int_64 count = vm_fill_count(_base[_c]);
                        if (_w.m_cfg.max_vecfill > 0 && count > 0 &&
                            static_cast<size_t>(count) > _w.m_cfg.max_vecfill)
                            throw script_exception{error_type::ResourceError,
                                                   std::string("Lst fill count exceeds limit")};
                        if (count > 0 && !res.empty()) {
                            variant last = res.back();
                            for (int_64 i = 1; i < count; ++i) res.push_back(last);
                        }
                    }
                }
                return variant(std::move(res));
            }

            ALX_NOINL variant vm_op_new_map(variant* _base, uint_16 _pairs) {
                varmap res;
                for (uint_16 i = 0; i < _pairs; ++i) {
                    const variant& kv = _base[i * 2];
                    if (!kv.is<std::string>())
                        throw script_exception{error_type::TypeError,
                                               std::string("map key must be a string")};
                    res[kv.to<std::string>()] = std::move(_base[i * 2 + 1]);
                }
                return variant(std::move(res));
            }

            ALX_NOINL variant vm_op_slice_get(const variant* _base) {
                const variant& obj = _base[0];
                int_64 step = 1;
                if (!_base[3].null()) {
                    step = to_int_strict(_base[3]);
                    if (step == 0)
                        throw script_exception{error_type::ArgError,
                                               std::string("slice step cannot be zero")};
                }
                int_64 from = 0, to = 0;
                walker::slice_apply_bounds(obj, _base[1], _base[2], step, from, to);
                if (obj.is<varvec>()) return walker::slice_vec(obj.to<varvec>(), from, to, step);
                if (obj.is<varlst>()) return walker::slice_lst(obj.to<varlst>(), from, to, step);
                if (obj.is<std::string>())
                    return walker::slice_str(obj.to<std::string>(), from, to, step);
                return walker::slice_bytes(obj.to<bytes>(), from, to, step);
            }

            ALX_NOINL variant vm_op_econst_slow(walker& _w, vm_ic_def& _ic,
                                                const bc_proto* _proto, uint_32 _pc,
                                                uint_64 _cur_ver, const std::string& _name) {
                if (_w.m_defines) {
                    if (const variant* v = _w.m_defines->peek(_name)) {
                        if (_cur_ver && _proto->uid) {
                            _ic.proto_id = _proto->uid;
                            _ic.pc = _pc;
                            _ic.ver = _cur_ver;
                            _ic.val = v;
                        }
                        return *v;
                    }
                    bool has_ext = _w.m_extends ? (_w.m_extends->peek(_name) != nullptr)
                                                : (_w.state.m_engine &&
                                                   _w.state.m_engine->fid_extend(_name));
                    if (has_ext)
                        throw script_exception{
                            error_type::TypeError,
                            std::string("extension function cannot be read as value: $") + _name};
                    throw script_exception{error_type::NameError,
                                           std::string("static definition not found: $") + _name};
                }
                if (!_w.state.m_engine || !_w.state.m_engine->fid_define(_name)) {
                    if (_w.state.m_engine && _w.state.m_engine->fid_extend(_name))
                        throw script_exception{
                            error_type::TypeError,
                            std::string("extension function cannot be read as value: $") + _name};
                    throw script_exception{error_type::NameError,
                                           std::string("static definition not found: $") + _name};
                }
                return _w.state.m_engine->get_define(_name);
            }

            ALX_NOINL variant vm_op_env(walker& _w, const variant* _args, uint_16 _argc) {
                if (_argc > 1)
                    throw script_exception{error_type::ArgError,
                                           std::string("env: at most 1 argument")};
                if (_argc == 0) {
                    varvec out;
                    out.reserve(_w.state.current->m_env_paths.size());
                    for (const auto& p : _w.state.current->m_env_paths) out.push_back(variant(p));
                    return variant(std::move(out));
                }
                const variant& val = _args[0];
                varvec list;
                if (val.is<varvec>()) {
                    list = val.to<varvec>();
                } else if (val.is<varlst>()) {
                    const auto& src = val.to<varlst>();
                    list.reserve(src.size());
                    for (const auto& e : src) list.push_back(e);
                } else {
                    throw script_exception{error_type::TypeError,
                                           std::string("env: expected a vec or lst of strings")};
                }
                std::string base =
                    (_w.state.current->m_fly && !_w.state.current->m_fly->m_path.empty())
                        ? dirname_of(_w.state.current->m_fly->m_path)
                        : std::string();
                std::vector<std::string> resolved;
                resolved.reserve(list.size());
                for (size_t i = 0; i < list.size(); ++i) {
                    if (!list[i].is<std::string>())
                        throw script_exception{error_type::TypeError,
                                               std::string("env: element ") + std::to_string(i) +
                                                   " is not a string"};
                    std::string s = list[i].to<std::string>();
                    if (s.empty())
                        throw script_exception{error_type::ConvError,
                                               std::string("env: entry ") + std::to_string(i) +
                                                   " is empty"};
                    std::string abs =
                        file_info::is_absolute(s)
                            ? file_info(s).path()
                            : (!base.empty() ? file_info(base + "/" + s).path()
                                             : file_info(s).path());
                    if (abs.empty()) abs = s;
                    resolved.push_back(std::move(abs));
                }
                _w.state.current->m_env_paths = std::move(resolved);
                return variant();
            }

            ALX_NOINL variant vm_op_eval(walker& _w, const variant* _args, uint_16 _argc) {
                if (_argc > 2)
                    throw script_exception{error_type::ArgError,
                                           std::string("eval: at most 2 arguments")};
                if (_argc < 1)
                    throw script_exception{error_type::ArgError,
                                           std::string("eval: missing code string")};
                if (!_args[0].is<std::string>())
                    throw script_exception{error_type::TypeError,
                                           std::string("eval: code must be a string")};
                variant params;
                if (_argc > 1) {
                    params = _args[1];
                    if (!params.is<varmap>())
                        throw script_exception{error_type::TypeError,
                                               std::string("eval: params must be a map")};
                }
                bytes cb(_args[0].to<std::string>());
                token_list tl;
                signal<const compile_error&> cmpl;
                compile_error ce;
                bool got_err = false;
                cmpl.connect([&](const compile_error& _e) {
                    if (got_err) return;
                    ce = _e;
                    got_err = true;
                });
                bool lex_ok = tl.tokenize(bytes_view(cb), &cmpl);
                parser p(tl, &cmpl, "",
                         _w.state.m_search_paths ? *_w.state.m_search_paths
                                                 : std::list<std::string>(),
                         _w.m_cfg.parse_depth, nullptr, nullptr, nullptr, std::string(), 0,
                         _w.m_cfg.debug_enable);
                varvec body = lex_ok ? p.parse_body(false) : varvec();
                if (!lex_ok || p.has_error()) {
                    std::string at = ce.loc.row ? (" at " + std::to_string(ce.loc.row) + ":" +
                                                   std::to_string(ce.loc.col))
                                                : std::string();
                    throw script_exception{error_type::ParseError,
                                           std::string("eval: syntax error") + at +
                                               (ce.msg.empty() ? std::string() : ": " + ce.msg)};
                }
                varvec prog;
                prog.push_back(variant(static_cast<OPTYPE>(O_PROGRAM)));
                for (size_t i = 0; i < body.size(); ++i) prog.push_back(std::move(body[i]));
                bc_module eval_mod;
                emit_error eerr;
                if (!emit_module(prog, eval_mod, &eerr, _w.m_cfg.opt_enable))
                    throw script_exception{error_type::RuntimeError, eerr.message};

                _w.state.push_frame(nullptr, FF_RET | FF_BREAK | FF_CONT | FF_TAIL);
                if (params.is<varmap>()) {
                    const auto& mp = params.to<varmap>();
                    for (auto it = mp.cbegin(); it != mp.cend(); ++it)
                        _w.state.frames->back().store(it.key(), it.value());
                    ++_w.state.scope_ver;
                }
                variant eval_res = vm_exec(_w, eval_mod);
                _w.state.pop_frame();
                _w.state.current = _w.state.frames->empty() ? _w.state.root
                                                            : _w.state.frames->back().ent;
                return eval_res;
            }

            ALX_NOINL bool vm_op_debug_step(walker& _w, vm_state& _vm,
                                            const bc_proto* _proto, uint_32 _pc,
                                            bool _debug_on, bool& _slow_step) {
                _vm.frames.back().pc = _pc + 1;
                if (_w.m_hook_interval.load(std::memory_order_relaxed) != 0 && !_w.checkpoint())
                    return false;
                if (_debug_on && !_proto->lines.empty()) {
                    auto it = std::lower_bound(
                        _proto->lines.begin(), _proto->lines.end(), _pc,
                        [](const bc_line& _l, uint_32 _p) { return _l.pc < _p; });
                    if (it != _proto->lines.end() && it->pc == _pc) {
                        src_pos& sp = _vm.frames.back().is_clean ? _vm.frames.back().pos
                                                                 : _w.state.pos_slot();
                        sp.row = it->row;
                        sp.col = it->col;
                        sp.ofst = it->ofst;
                        if (!walker::call_hook(_w, hook_event::debug, variant(), false))
                            return false;
                        _slow_step = _debug_on ||
                                     (_w.m_hook_interval.load(std::memory_order_relaxed) != 0);
                    }
                }
                return true;
            }

            inline void vm_ass_write_double(variant* _p, double _val) {
                if (_p->is<double>()) _p->as<double>() = _val;
                else *_p = variant(_val);
            }

            void vm_apply_ass_slot(variant* p, bc_ass_op sub, const variant& _rhs, bool ovf) {
                switch (sub) {
                case BC_ASS_ADD:
                    switch (type_pair(*p, _rhs)) {
                    case type_pair<int_64, int_64>(): {
                        int_64 ia = p->to<int_64>(), ib = _rhs.to<int_64>();
                        if (ovf && ((ib > 0 && ia > max_int_64 - ib) ||
                                    (ib < 0 && ia < min_int_64 - ib)))
                            throw script_exception{error_type::OverflowError,
                                                   std::string("Integer addition overflow")};
                        p->as<int_64>() = vm_wrap_add(ia, ib);
                        return;
                    }
                    case type_pair<int_64, double>():
                    case type_pair<double, int_64>():
                    case type_pair<double, double>():
                        vm_ass_write_double(p, p->to_number() + _rhs.to_number());
                        return;
                    case type_pair<std::string, std::string>():
                        p->as<std::string>() += _rhs.to<std::string>();
                        return;
                    case type_pair<varvec, varvec>(): {
                        auto& dst = p->as<varvec>();
                        const auto& src = _rhs.to<varvec>();
                        if (&dst == &src) {
                            varvec copy = src;
                            dst.insert(dst.end(), copy.begin(), copy.end());
                        } else {
                            dst.insert(dst.end(), src.begin(), src.end());
                        }
                        return;
                    }
                    case type_pair<varlst, varlst>(): {
                        auto& dst = p->as<varlst>();
                        const auto& src = _rhs.to<varlst>();
                        if (&dst == &src) {
                            varlst copy = src;
                            dst.insert(dst.end(), copy.begin(), copy.end());
                        } else {
                            dst.insert(dst.end(), src.begin(), src.end());
                        }
                        return;
                    }
                    case type_pair<varmap, varmap>(): {
                        auto& dst = p->as<varmap>();
                        const auto& src = _rhs.to<varmap>();
                        if (&dst != &src) {
                            for (auto it = src.cbegin(); it != src.cend(); ++it)
                                dst[it.key()] = it.value();
                        }
                        return;
                    }
                    default:
                        throw script_exception{
                            error_type::TypeError,
                            std::string("Expected numbers, strings, arrays, lists or maps for +")};
                    }
                case BC_ASS_SUB:
                    if (p->is<int_64>() && _rhs.is<int_64>()) {
                        int_64 ia = p->to<int_64>(), ib = _rhs.to<int_64>();
                        if (ovf && ((ib < 0 && ia > max_int_64 + ib) ||
                                    (ib > 0 && ia < min_int_64 + ib)))
                            throw script_exception{error_type::OverflowError,
                                                   std::string("Integer subtraction overflow")};
                        p->as<int_64>() = vm_wrap_sub(ia, ib);
                        return;
                    }
                    if (p->is_number() && _rhs.is_number()) {
                        vm_ass_write_double(p, p->to_number() - _rhs.to_number());
                        return;
                    }
                    throw script_exception{error_type::TypeError,
                                           std::string("Expected numbers for -")};
                case BC_ASS_MUL:
                    if (p->is<int_64>() && _rhs.is<int_64>()) {
                        int_64 ia = p->to<int_64>(), ib = _rhs.to<int_64>();
                        if (ovf) {
                            bool bad = false;
                            if (ia > 0) {
                                if (ib > 0 && ia > max_int_64 / ib) bad = true;
                                else if (ib < 0 && ib < min_int_64 / ia) bad = true;
                            } else if (ia < 0) {
                                if (ib > 0 && ia < min_int_64 / ib) bad = true;
                                else if (ib < 0 && ia < max_int_64 / ib) bad = true;
                            }
                            if (bad)
                                throw script_exception{
                                    error_type::OverflowError,
                                    std::string("Integer multiplication overflow")};
                        }
                        p->as<int_64>() = vm_wrap_mul(ia, ib);
                        return;
                    }
                    if (p->is_number() && _rhs.is_number()) {
                        vm_ass_write_double(p, p->to_number() * _rhs.to_number());
                        return;
                    }
                    throw script_exception{error_type::TypeError,
                                           std::string("Expected numbers for *")};
                case BC_ASS_DIV:
                    if (p->is<int_64>() && _rhs.is<int_64>()) {
                        int_64 ia = p->to<int_64>(), ib = _rhs.to<int_64>();
                        if (ib == 0)
                            throw script_exception{error_type::DivZeroError,
                                                   std::string("Division by zero")};
                        if (ib == -1 && ia == min_int_64)
                            throw script_exception{error_type::DivOverflowError,
                                                   std::string("Integer division overflow")};
                        p->as<int_64>() = ia / ib;
                        return;
                    }
                    if (p->is_number() && _rhs.is_number()) {
                        double db = _rhs.to_number();
                        if (db == 0.0)
                            throw script_exception{error_type::DivZeroError,
                                                   std::string("Division by zero")};
                        vm_ass_write_double(p, p->to_number() / db);
                        return;
                    }
                    throw script_exception{error_type::TypeError,
                                           std::string("Expected numbers for /")};
                case BC_ASS_MOD: {
                    int_64 ia = to_int_strict(*p), ib = to_int_strict(_rhs);
                    if (ib == 0)
                        throw script_exception{error_type::DivZeroError,
                                               std::string("Modulo by zero")};
                    if (ib == -1 && ia == min_int_64)
                        throw script_exception{error_type::DivOverflowError,
                                               std::string("Integer modulo overflow")};
                    p->as<int_64>() = ia % ib;
                    return;
                }
                case BC_ASS_LSHIFT: {
                    int_64 ia = to_int_strict(*p), ib = to_int_strict(_rhs);
                    if (ovf && (ib < 0 || ib >= 64))
                        throw script_exception{error_type::ShiftError,
                                               std::string("Shift count out of range")};
                    if (ovf && ia < 0)
                        throw script_exception{error_type::ShiftError,
                                               std::string("Left shift of negative value")};
                    p->as<int_64>() = vm_wrap_shl(ia, ib);
                    return;
                }
                case BC_ASS_RSHIFT: {
                    int_64 ia = to_int_strict(*p), ib = to_int_strict(_rhs);
                    if (ovf && (ib < 0 || ib >= 64))
                        throw script_exception{error_type::ShiftError,
                                               std::string("Shift count out of range")};
                    p->as<int_64>() = vm_wrap_shr(ia, ib);
                    return;
                }
                case BC_ASS_BIT_AND:
                    p->as<int_64>() = to_int_strict(*p) & to_int_strict(_rhs);
                    return;
                case BC_ASS_BIT_OR:
                    p->as<int_64>() = to_int_strict(*p) | to_int_strict(_rhs);
                    return;
                case BC_ASS_BIT_XOR:
                    p->as<int_64>() = to_int_strict(*p) ^ to_int_strict(_rhs);
                    return;
                default:
                    throw script_exception{error_type::RuntimeError,
                                           std::string("Invalid compound assignment")};
                }
            }

            ALX_NOINL void vm_clear_frame_handles(const vm_frame& _f, uint_16 _from = 0) {
                for (uint_16 i = _from; i < _f.reg_count; ++i) {
                    if (_f.regs[i].is<anyptr>()) _f.regs[i] = variant();
                }
            }

            struct vm_exec_guard {
                walker& w;
                vm_state& vm;
                vm_state* prev_active_vm;
                vm_state* prev_state_vm;
                vm_reg_mark saved_reg_mark;
                size_t saved_frames;
                size_t saved_refs;
                size_t saved_scopes;
                impl_import* saved_current;
                bool committed = false;

                vm_exec_guard(walker& _w, vm_state& _vm)
                    : w(_w), vm(_vm), prev_active_vm(_w.m_active_vm), prev_state_vm(_w.state.vm),
                      saved_reg_mark(_vm.regs.mark()), saved_frames(_vm.frames.size()),
                      saved_refs(_vm.ref_ptrs.size()),
                      saved_scopes(_w.state.frames->size()), saved_current(_w.state.current) {
                    w.m_active_vm = &vm;
                    w.state.vm = &vm;
                }

                ~vm_exec_guard() {
                    w.m_active_vm = prev_active_vm;
                    w.state.vm = prev_state_vm;
                    // Keep w.state.frames and register slots alive on uncaught throw until run_entry formats the trace;
                    // run_entry's vm_trim_guard calls trim_idle() afterward to release any remaining handle slots.
                    if (!committed) w.state.current = saved_current;
                    vm_trim_aux(vm, saved_scopes);
                    if (!vm.iters.empty()) vm_trim_iters(vm, saved_frames);
                    vm.frames.resize(saved_frames);
                    vm.ref_ptrs.resize(saved_refs);
                    if (saved_frames == 0 && committed) {
                        vm.regs.trim_idle();
                    } else {
                        vm.regs.rewind(saved_reg_mark);
                    }
                }
            };

            ALX_FCINL void vm_check_script_arg_ref(const variant* _vp) {
                if (_vp->is<anyptr>()) {
                    const anyptr& ap = _vp->to<anyptr>();
                    if (anyptr_ex<call_able>::as(ap))
                        throw script_exception{error_type::TypeError,
                                               std::string("function cannot be read as a value")};
                    if (anyptr_ex<link_area>::as(ap))
                        throw script_exception{error_type::TypeError,
                                               std::string("link area cannot be copied")};
                }
            }

            // Bind parameters directly into R[0..pcnt-1] for def functions; returns bound bitmask
            ALX_FCINL uint_64 vm_bind_clean_params(const bc_proto* _proto,
                                                   const std::string& _func_name, bool _tco,
                                                   variant* _dst_regs, variant* _args,
                                                   size_t _argc, impl_import* _ent,
                                                   const varmap* _spread_map = nullptr,
                                                   bool _has_vec_spread = false,
                                                   variant* const* _arg_refs = nullptr,
                                                   variant** _dst_ref_ptrs = nullptr) {
                const size_t pcnt = _proto->params.size();
                const bool has_ref = (_proto->flags & BCF_HAS_REF) != 0;
                if (!has_ref && !_spread_map && !_has_vec_spread && _argc == pcnt) {
                    if (!_arg_refs) {
                        for (size_t i = 0; i < pcnt; ++i) {
                            vm_move_fast(_dst_regs[i], std::move(_args[i]));
                            if (_dst_regs[i].is<anyptr>()) bind_owner(_dst_regs[i], _ent);
                        }
                    } else {
                        for (size_t i = 0; i < pcnt; ++i) {
                            if (_arg_refs[i]) {
                                vm_check_script_arg_ref(_arg_refs[i]);
                                vm_copy_fast(_dst_regs[i], *_arg_refs[i]);
                            } else {
                                vm_move_fast(_dst_regs[i], std::move(_args[i]));
                            }
                            if (_dst_regs[i].is<anyptr>()) bind_owner(_dst_regs[i], _ent);
                        }
                    }
                    return pcnt >= 64 ? ~uint_64(0) : ((uint_64(1) << pcnt) - 1);
                }

                const char* tag = _tco ? "Tail call: " : "";
                if (!_has_vec_spread && _argc > pcnt)
                    throw script_exception{error_type::ArgError,
                                           std::string(tag) + "Too many arguments" +
                                               (_func_name.empty() ? "" : " for " + _func_name)};

                const size_t eff_argc = _argc > pcnt ? pcnt : _argc;
                uint_64 mask = 0;
                for (size_t i = 0; i < eff_argc; ++i) {
                    const bool is_ref =
                        has_ref && i < _proto->param_flags.size() &&
                        (_proto->param_flags[i] & BCPF_IS_REF) != 0;
                    if (is_ref) {
                        variant* rp = _arg_refs ? _arg_refs[i] : nullptr;
                        if (!rp)
                            throw script_exception{
                                error_type::ArgError,
                                std::string("Reference parameter '&") + _proto->params[i] +
                                    "' requires a variable" +
                                    (_func_name.empty() ? "" : " in " + _func_name)};
                        vm_check_script_arg_ref(rp);
                        _dst_ref_ptrs[i] = rp;
                        if (i < 64) mask |= (uint_64(1) << i);
                        continue;
                    }
                    if (_dst_ref_ptrs) _dst_ref_ptrs[i] = nullptr;
                    if (_arg_refs && _arg_refs[i]) {
                        vm_check_script_arg_ref(_arg_refs[i]);
                        vm_copy_fast(_dst_regs[i], *_arg_refs[i]);
                    } else {
                        vm_move_fast(_dst_regs[i], std::move(_args[i]));
                    }
                    if (_dst_regs[i].is<anyptr>()) bind_owner(_dst_regs[i], _ent);
                    if (i < 64) mask |= (uint_64(1) << i);
                }

                size_t spread_used = 0;
                if (_has_vec_spread) spread_used = eff_argc;
                for (size_t i = eff_argc; i < pcnt; ++i) {
                    const bool is_ref =
                        has_ref && i < _proto->param_flags.size() &&
                        (_proto->param_flags[i] & BCPF_IS_REF) != 0;
                    if (is_ref) {
                        if (_spread_map && _spread_map->peek(_proto->params[i]))
                            throw script_exception{
                                error_type::ArgError,
                                std::string("Reference parameter '&") + _proto->params[i] +
                                    "' requires a variable" +
                                    (_func_name.empty() ? "" : " in " + _func_name)};
                        throw script_exception{error_type::ArgError,
                                               std::string(tag) + "Missing argument: " +
                                                   _proto->params[i] +
                                                   (_func_name.empty() ? "" : " for " + _func_name)};
                    }
                    if (_dst_ref_ptrs) _dst_ref_ptrs[i] = nullptr;
                    if (_spread_map) {
                        if (const variant* sv = _spread_map->peek(_proto->params[i])) {
                            _dst_regs[i] = *sv;
                            if (_dst_regs[i].is<anyptr>()) bind_owner(_dst_regs[i], _ent);
                            if (i < 64) mask |= (uint_64(1) << i);
                            ++spread_used;
                            continue;
                        }
                    }
                    if (i >= _proto->param_flags.size() ||
                        (_proto->param_flags[i] & BCPF_HAS_DEF) == 0)
                        throw script_exception{error_type::ArgError,
                                               std::string(tag) + "Missing argument: " +
                                                   _proto->params[i] +
                                                   (_func_name.empty() ? "" : " for " + _func_name)};
                    _dst_regs[i] = variant();
                }
                if ((_has_vec_spread || _spread_map) && spread_used == 0)
                    throw script_exception{
                        error_type::ArgError,
                        std::string("spread [] contributed no values for ") + _func_name};
                return mask;
            }

            void vm_expand_val_args(walker& _w, vm_state& _vm, const vm_frame& _cf,
                                    const varvec& _meta, variant* _src,
                                    std::vector<variant>& _out, std::vector<variant*>& _out_refs,
                                    const varmap*& _out_map, bool& _has_vec_spread) {
                _out.clear();
                _out_refs.clear();
                _out.reserve(_meta.size());
                _out_refs.reserve(_meta.size());
                _out_map = nullptr;
                _has_vec_spread = false;
                for (size_t i = 0; i < _meta.size(); ++i) {
                    const variant& m = _meta[i];
                    if (m.is<std::string>()) {
                        const std::string& vname = m.to<std::string>();
                        variant* vp = _w.state.var_ptr(vname);
                        if (!vp)
                            throw script_exception{error_type::NameError,
                                                   std::string("Undefined: ") + vname};
                        vm_check_script_arg_ref(vp);
                        _out.emplace_back();
                        _out_refs.push_back(vp);
                    } else if (m.is<int_64>()) {
                        int_64 tag = m.to<int_64>();
                        if (tag == 1) {
                            const variant& v = _src[i];
                            if (v.is<varvec>()) {
                                _has_vec_spread = true;
                                const auto& vec = v.to<varvec>();
                                for (size_t j = 0; j < vec.size(); ++j) {
                                    _out.push_back(vec[j]);
                                    _out_refs.push_back(nullptr);
                                }
                            } else if (v.is<varlst>()) {
                                _has_vec_spread = true;
                                const auto& lst = v.to<varlst>();
                                for (const auto& e : lst) {
                                    _out.push_back(e);
                                    _out_refs.push_back(nullptr);
                                }
                            } else if (v.is<varmap>()) {
                                _out_map = &v.to<varmap>();
                            } else {
                                throw script_exception{
                                    error_type::TypeError,
                                    std::string("spread []: expected vec, lst, or map")};
                            }
                        } else if (tag >= 2) {
                            variant* vp =
                                vm_frame_slot_ptr(_vm, _cf, static_cast<uint_16>(tag - 2));
                            vm_check_script_arg_ref(vp);
                            _out.emplace_back();
                            _out_refs.push_back(vp);
                        } else {
                            _out.push_back(std::move(_src[i]));
                            _out_refs.push_back(nullptr);
                        }
                    } else {
                        _out.push_back(std::move(_src[i]));
                        _out_refs.push_back(nullptr);
                    }
                }
            }

            void vm_build_arg_buf(variant* _src, size_t _argc, const varvec* _meta,
                                  walker::call_arg_buf& _out, const vm_state* _vm = nullptr,
                                  const vm_frame* _cf = nullptr) {
                if (!_meta) {
                    _out.reserve(_argc);
                    for (size_t i = 0; i < _argc; ++i) {
                        walker::call_arg ca;
                        ca.kind = walker::call_arg::V_VALUE;
                        ca.val = std::move(_src[i]);
                        _out.push_back(std::move(ca));
                    }
                    return;
                }
                _out.reserve(_meta->size());
                for (size_t i = 0; i < _meta->size(); ++i) {
                    const variant& m = (*_meta)[i];
                    walker::call_arg ca;
                    if (m.is<std::string>()) {
                        ca.kind = walker::call_arg::V_NAME;
                        ca.name = &m.to<std::string>();
                    } else if (m.is<int_64>()) {
                        int_64 tag = m.to<int_64>();
                        if (tag == 1) {
                            ca.kind = walker::call_arg::V_UNPACK;
                            ca.val = std::move(_src[i]);
                        } else if (tag >= 2 && _vm && _cf) {
                            ca.kind = walker::call_arg::V_REF;
                            ca.ref = vm_frame_slot_ptr(*_vm, *_cf, static_cast<uint_16>(tag - 2));
                        } else {
                            ca.kind = walker::call_arg::V_VALUE;
                            ca.val = std::move(_src[i]);
                        }
                    } else {
                        ca.kind = walker::call_arg::V_VALUE;
                        ca.val = std::move(_src[i]);
                    }
                    _out.push_back(std::move(ca));
                }
            }

            [[noreturn]] ALX_NOINL void vm_throw_err(error_type _t, const char* _msg) {
                throw script_exception{_t, std::string(_msg)};
            }

            [[noreturn]] ALX_NOINL void vm_throw_undef(const std::string& _name) {
                throw script_exception{error_type::NameError, std::string("Undefined: ") + _name};
            }

            [[noreturn]] ALX_NOINL void vm_throw_undef_func(const std::string& _name) {
                throw script_exception{error_type::NameError,
                                       std::string("Undefined function: ") + _name};
            }

            [[noreturn]] ALX_NOINL void vm_throw_name_conflict(const std::string& _name) {
                throw script_exception{
                    error_type::NameError,
                    std::string("Name conflict: '") + _name + "' already defined as variable"};
            }

            ALX_NOINL native_func vm_find_ext_ic_slow(walker& _w, vm_ic_ext& _ic,
                                                      const bc_proto* _proto, uint_32 _pc,
                                                      uint_64 _cur_ver, const std::string& _name) {
                native_func handler = _w.find_extend(_name);
                if (!handler)
                    throw script_exception{error_type::NameError,
                                           std::string("extension function not found: $") + _name};
                if (_cur_ver && _proto->uid) {
                    _ic.proto_id = _proto->uid;
                    _ic.pc = _pc;
                    _ic.ver = _cur_ver;
                    _ic.fn = handler;
                }
                return handler;
            }

            ALX_NOINL void vm_excall_many(walker& _w, native_func _handler, variant* _R, uint_16 _a,
                                          size_t _argc) {
                std::vector<variant*> hbuf(_argc);
                for (size_t i = 0; i < _argc; ++i) hbuf[i] = &_R[_a + 1 + i];
                fwrap_native fw(hbuf.data(), _argc, &_R[_a], &_w.state.current->m_store, &_w);
                _handler(fw);
                if (!fw.returned() && !_R[_a].null()) _R[_a] = variant();
            }

            ALX_NOINL void vm_op_excall_meta(walker& _w, vm_state& _vm, const bc_proto* _proto,
                                             uint_32 _pc, native_func _handler, const variant& _kc,
                                             variant* _R, uint_16 _a) {
                const varvec& pkg = _kc.to<varvec>();
                const varvec& meta = pkg[1].to<varvec>();
                const size_t n = meta.size();
                static_assert(walker::call_arg_buf::INLINE_CAP <= 16,
                              "4-bit arg index tag in vm_var_ptr_ic requires INLINE_CAP <= 16");
                if (n <= walker::call_arg_buf::INLINE_CAP) {
                    variant* ptrs[walker::call_arg_buf::INLINE_CAP];
                    uint_64 ref_mask = 0;
                    bool has_spread = false;
                    const vm_frame& cf = _vm.frames.back();
                    for (size_t i = 0; i < n; ++i) {
                        if (meta[i].is<int_64>()) {
                            int_64 tag = meta[i].to<int_64>();
                            if (tag == 0) {
                                ptrs[i] = &_R[_a + 1 + i];
                            } else if (tag == 1) {
                                has_spread = true;
                                break;
                            } else {
                                ptrs[i] = vm_frame_slot_ptr(_vm, cf, static_cast<uint_16>(tag - 2));
                                ref_mask |= (uint_64(1) << i);
                            }
                        } else {
                            const std::string& vname = meta[i].to<std::string>();
                            // High 4 bits distinguish argument index within the same BC_EXCALL pc
                            uint_32 ic_pc = _pc | (static_cast<uint_32>(i & 0xFu) << 28);
                            variant* vp = vm_var_ptr_ic(_w, _vm, _proto, ic_pc, vname);
                            if (!vp) vm_throw_undef(vname);
                            ptrs[i] = vp;
                            ref_mask |= (uint_64(1) << i);
                        }
                    }
                    if (!has_spread) {
                        fwrap_native fw(n ? ptrs : nullptr, n, &_R[_a],
                                        &_w.state.current->m_store, &_w, ref_mask);
                        _handler(fw);
                        if (!fw.returned() && !_R[_a].null()) _R[_a] = variant();
                        return;
                    }
                }
                walker::call_arg_buf ab;
                vm_build_arg_buf(_R + _a + 1, n, &meta, ab, &_vm, &_vm.frames.back());
                _R[_a] = walker::invoke_extend(_w, pkg[0].to<std::string>(), ab);
            }

            ALX_NOINL bool vm_iter_next_slow(vm_iter& _it, variant& _dst) {
                if (_it.kind == 2) {
                    const auto& lst = _it.container.to<varlst>();
                    if (_it.lst_it != lst.cend()) {
                        _dst = *_it.lst_it++;
                        return false;
                    }
                    return true;
                }
                const auto& mp = _it.container.to<varmap>();
                if (*_it.map_it != mp.cend()) {
                    varmap entry;
                    entry["key"] = variant(_it.map_it->key());
                    entry["value"] = _it.map_it->value();
                    _dst = variant(std::move(entry));
                    ++(*_it.map_it);
                    return false;
                }
                return true;
            }

            static int_32 vm_enclosing_act(const vm_state& _vm) {
                for (int_32 i = static_cast<int_32>(_vm.frames.size()) - 1; i >= 0; --i) {
                    if (_vm.frames[i].callee) return i;
                }
                return -1;
            }

            ALX_NOINL void vm_op_def(walker& _w, vm_state& _vm, const bc_module* _mod,
                                     uint_32 _pc, variant* _R, bc_inst _ins) {
                uint_32 idx = bc_get_bx(_ins);
                const bc_proto* cp = &_mod->protos[idx];
                _vm.frames.back().pc = _pc;
                walker::check_name_conflict(_w, cp->name);
                call_able* ca = new call_able(_mod, cp);
                if (bc_get_f(_ins) == 1) {
                    ca->home_vm = static_cast<int_32>(_vm.frames.size()) - 1;
                    ca->home_pc = _pc;
                    ca->home = -1;
                    ++_vm.ic->local_def_ver;
                    _R[bc_get_a(_ins)] = variant(anyptr_ex<call_able>::make(ca));
                } else {
                    ca->home_vm = vm_enclosing_act(_vm);
                    if (ca->home_vm >= 0) ca->home_pc = _vm.frames[ca->home_vm].pc;
                    ca->home = _w.state.frames->empty()
                                   ? -1
                                   : static_cast<int_32>(_w.state.frames->size()) - 1;
                    if (ca->home >= 0 || ca->home_vm >= 0) ++_vm.ic->local_def_ver;
                    walker::store_raw(_w, variant(cp->name),
                                      variant(anyptr_ex<call_able>::make(ca)));
                }
            }

            ALX_NOINL bool vm_op_trap_fire(walker& _w, vm_state& _vm, const variant& _here,
                                           const variant& _arg, uint_8 _f, uint_32 _pc) {
                varmap m;
                m["here"] = _here;
                if (_f == 1) m["args"] = _arg;
                _vm.frames.back().pc = _pc;
                return walker::call_hook(_w, hook_event::trap, variant(std::move(m)));
            }

            ALX_NOINL void vm_op_prot_scope(walker& _w, vm_state& _vm) {
                auto& sf = _w.state.frames->back();
                _vm.loop_prots.emplace_back();
                auto& lp = _vm.loop_prots.back();
                lp.frame_depth = _w.state.frames->size();
                lp.pre_size = sf.ent->m_store.m_data.size();
            }

            ALX_NOINL void vm_op_reset_scope(walker& _w, vm_state& _vm, uint_8 _f) {
                auto& sf = _w.state.frames->back();
                auto& data = sf.ent->m_store.m_data;
                if (_f == 0) {
                    if (data.size() > sf.base) {
                        sf.var_map.clear();
                        sf.free.clear();
                        data.resize(sf.base);
                        ++_w.state.scope_ver;
                    }
                } else if (!_vm.loop_prots.empty()) {
                    const auto& lp = _vm.loop_prots.back();
                    if (data.size() > lp.pre_size) {
                        sf.var_map.erase_range(lp.pre_size, scope_frame::ROOT_TAG);
                        sf.free.clear();
                        data.resize(lp.pre_size);
                        ++_w.state.scope_ver;
                    }
                }
            }

            ALX_NOINL int vm_call_meta(walker& _w, vm_state& _vm, const bc_proto* _proto,
                                       uint_32 _pc, variant* _R, uint_16 _a, bool _is_tcall,
                                       bool _slow_step, const variant& _kc) {
                const varvec& pkg = _kc.to<varvec>();
                const std::string& func_name = pkg[0].to<std::string>();
                if (func_name.empty()) vm_throw_undef_func(func_name);
                const varvec& meta = pkg[1].to<varvec>();
                const size_t n = meta.size();
                _vm.frames.back().pc = _pc;

                variant* ref_sbuf[walker::call_arg_buf::INLINE_CAP];
                std::vector<variant> expanded;
                std::vector<variant*> expanded_refs;
                variant* arg_ptr = nullptr;
                variant* const* ref_ptr = nullptr;
                size_t argc = 0;
                const varmap* spread_map = nullptr;
                bool has_vec_spread = false;
                bool used_inline = false;

                bool all_reg_or_val = (n <= 8);
                uint_8 fast_ref_bits = 0;
                uint_16 fast_slots[8] = {};

                if (n <= walker::call_arg_buf::INLINE_CAP) {
                    bool has_spread = false;
                    const vm_frame& cf = _vm.frames.back();
                    for (size_t i = 0; i < n; ++i) {
                        if (meta[i].is<int_64>()) {
                            int_64 tag = meta[i].to<int_64>();
                            if (tag == 0) {
                                ref_sbuf[i] = nullptr;
                            } else if (tag == 1) {
                                has_spread = true;
                                all_reg_or_val = false;
                                break;
                            } else {
                                uint_16 slot = static_cast<uint_16>(tag - 2);
                                variant* vp = vm_frame_slot_ptr(_vm, cf, slot);
                                vm_check_script_arg_ref(vp);
                                ref_sbuf[i] = vp;
                                if (all_reg_or_val) {
                                    fast_ref_bits |= static_cast<uint_8>(1u << i);
                                    fast_slots[i] = slot;
                                }
                            }
                        } else if (meta[i].is<std::string>()) {
                            all_reg_or_val = false;
                            const std::string& vname = meta[i].to<std::string>();
                            uint_32 ic_pc = (_pc - 1) | (static_cast<uint_32>(i & 0xFu) << 28);
                            variant* vp = vm_var_ptr_ic(_w, _vm, _proto, ic_pc, vname);
                            if (!vp) vm_throw_undef(vname);
                            vm_check_script_arg_ref(vp);
                            ref_sbuf[i] = vp;
                        } else {
                            all_reg_or_val = false;
                            ref_sbuf[i] = nullptr;
                        }
                    }
                    if (!has_spread) {
                        arg_ptr = _R + _a + 1;
                        ref_ptr = n ? ref_sbuf : nullptr;
                        argc = n;
                        used_inline = true;
                    }
                }
                if (!used_inline) {
                    all_reg_or_val = false;
                    vm_expand_val_args(_w, _vm, _vm.frames.back(), meta, _R + _a + 1, expanded,
                                       expanded_refs, spread_map, has_vec_spread);
                    arg_ptr = expanded.empty() ? nullptr : expanded.data();
                    ref_ptr = expanded_refs.empty() ? nullptr : expanded_refs.data();
                    argc = expanded.size();
                }

                const call_able* ca = vm_find_def_ic(_w, _vm, _proto, _pc - 1, func_name);
                if (!ca) vm_throw_undef_func(func_name);

                // Populate fast meta IC when all args are rvalues/local slots and match callee arity/refs
                if (all_reg_or_val && ca->is_bc() && ca->home == -1 && ca->home_vm == -1 &&
                    _proto->uid && argc == ca->m_proto->params.size()) {
                    const bc_proto* cp = ca->m_proto;
                    bool ref_ok = true;
                    if (cp->flags & BCF_HAS_REF) {
                        for (size_t i = 0; i < argc; ++i) {
                            if ((cp->param_flags[i] & BCPF_IS_REF) &&
                                !((fast_ref_bits >> i) & 1u)) {
                                ref_ok = false;
                                break;
                            }
                        }
                    }
                    if (ref_ok) {
                        vm_ic_call& ic = _vm.ic->ic_call[vm_ic_slot(_proto, _pc - 1)];
                        if (ic.proto_id == _proto->uid && ic.pc == _pc - 1 &&
                            ic.ent == _w.state.current &&
                            ic.local_def_ver == _vm.ic->local_def_ver && ic.ca == ca) {
                            ic.meta_argc = static_cast<uint_8>(argc);
                            ic.ref_bits = fast_ref_bits;
                            for (size_t i = 0; i < argc; ++i) ic.slots[i] = fast_slots[i];
                        }
                    }
                }

                if (_is_tcall && ca == _vm.frames.back().callee && ca->is_bc() &&
                    !(ca->m_proto->flags & BCF_HAS_REF)) {
                    vm_frame& cf = _vm.frames.back();
                    if (!_vm.iters.empty()) vm_trim_iters(_vm, _vm.frames.size() - 1);
                    // Materialize any live local slots into disjoint arg buffer before TCO overwrites R[0..pcnt-1]
                    if (ref_ptr) {
                        for (size_t i = 0; i < argc; ++i) {
                            if (ref_ptr[i]) vm_copy_fast(arg_ptr[i], *ref_ptr[i]);
                        }
                    }
                    cf.param_mask = vm_bind_clean_params(_proto, "", true, _R, arg_ptr, argc,
                                                         _w.state.current, spread_map,
                                                         has_vec_spread);
                    if (_proto->flags & BCF_HAS_HANDLES)
                        vm_clear_frame_handles(cf, static_cast<uint_16>(_proto->params.size()));
                    if (_slow_step ? !_w.checkpoint()
                                   : _w.m_interrupted.load(std::memory_order_relaxed))
                        return -1;
                    return 1; // tcall: reset pc = 0
                }
                if (ca->is_bc()) {
                    if (_slow_step ? !_w.checkpoint()
                                   : _w.m_interrupted.load(std::memory_order_relaxed))
                        return -1;
                    const bc_proto* callee_p = ca->m_proto;
                    if (_w.m_cfg.max_stack > 0 && _vm.frames.size() >= _w.m_cfg.max_stack)
                        vm_throw_err(error_type::StackError, "stack overflow");
                    const uint_16 pre_scope = static_cast<uint_16>(_w.state.frames->size());
                    _vm.frames.back().pc = _pc;
                    _vm.frames.back().ret_reg = _a;
                    vm_reg_mark rmark = _vm.regs.mark();
                    variant* new_regs = _vm.regs.alloc(callee_p->max_regs);
                    const uint_32 ref_base = static_cast<uint_32>(_vm.ref_ptrs.size());
                    uint_16 ref_cnt = 0;
                    variant** dst_ref_ptrs = nullptr;
                    if (callee_p->flags & BCF_HAS_REF) {
                        ref_cnt = static_cast<uint_16>(callee_p->params.size());
                        _vm.ref_ptrs.resize(ref_base + ref_cnt, nullptr);
                        dst_ref_ptrs = _vm.ref_ptrs.data() + ref_base;
                    }
                    uint_64 bound_mask = 0;
                    try {
                        bound_mask = vm_bind_clean_params(callee_p, func_name, false, new_regs,
                                                          arg_ptr, argc, _w.state.current,
                                                          spread_map, has_vec_spread, ref_ptr,
                                                          dst_ref_ptrs);
                    } catch (...) {
                        _vm.regs.rewind(rmark);
                        _vm.ref_ptrs.resize(ref_base);
                        throw;
                    }
                    vm_frame nf;
                    nf.mod = ca->m_mod;
                    nf.proto = callee_p;
                    nf.callee = ca;
                    nf.regs = new_regs;
                    nf.reg_mark = rmark;
                    nf.pc = 0;
                    nf.param_mask = bound_mask;
                    nf.reg_count = callee_p->max_regs;
                    nf.ret_reg = 0;
                    nf.scope_depth = pre_scope;
                    nf.ref_count = ref_cnt;
                    nf.ref_base = ref_base;
                    nf.ent = _w.state.current;
                    nf.is_clean = true;
                    _vm.frames.push_back(std::move(nf));
                    return 2; // pushed new frame: sync_frame()
                }
                return 0;
            }

            ALX_NOINL variant vm_op_ncall(walker& _w, const vm_state& _vm, const vm_frame& _cf,
                                          const variant& _kc, uint_8 _f, variant* _args) {
                const varvec* dot_ast = nullptr;
                walker::call_arg_buf ab;
                if (!(_f & 0x80u)) {
                    dot_ast = &_kc.to<varvec>();
                    vm_build_arg_buf(_args, _f, nullptr, ab);
                } else {
                    const varvec& pkg = _kc.to<varvec>();
                    dot_ast = &pkg[0].to<varvec>();
                    const varvec& meta = pkg[1].to<varvec>();
                    vm_build_arg_buf(_args, meta.size(), &meta, ab, &_vm, &_cf);
                }
                return walker::invoke_dot(resolve_dot(*dot_ast, _w.state, 0), _w, ab);
            }

            ALX_NOINL int vm_op_ncall_dispatch(walker& _w, vm_state& _vm, const bc_proto* _proto,
                                               uint_32 _pc, variant* _R, uint_16 _a, uint_8 _f,
                                               const variant& _kc, bool _slow_step) {
                const bool has_meta = (_f & 0x80u) != 0;
                impl_import* ent = _w.state.current;
                const call_able* ca = nullptr;
                if (ent && _proto->uid) {
                    vm_ic_call& ic = _vm.ic->ic_call[vm_ic_slot(_proto, _pc - 1)];
                    if (ic.proto_id == _proto->uid && ic.pc == _pc - 1 && ic.ent == ent) {
                        ca = ic.ca;
                    } else {
                        const varvec& da =
                            has_meta ? _kc.to<varvec>()[0].to<varvec>() : _kc.to<varvec>();
                        if (da.size() == 2 && da[0].is<OPTYPE>() &&
                            static_cast<op_enum>(da[0].to<OPTYPE>()) == O_CURRENT &&
                            da[1].is<std::string>()) {
                            variant* p = ent->m_store.find(da[1].to<std::string>());
                            if (p && p->is<anyptr>()) {
                                const call_able* found = anyptr_ex<call_able>::as(p->to<anyptr>());
                                if (found && found->is_bc() && found->home == -1 &&
                                    found->home_vm == -1) {
                                    ic.proto_id = _proto->uid;
                                    ic.pc = _pc - 1;
                                    ic.local_def_ver = _vm.ic->local_def_ver;
                                    ic.ent = ent;
                                    ic.ca = found;
                                    ic.meta_argc = 0xFF;
                                    ca = found;
                                }
                            }
                        }
                    }
                }
                if (ca) {
                    bool fast_ok = true;
                    variant* arg_ptr = _R + _a + 1;
                    variant* ref_sbuf[walker::call_arg_buf::INLINE_CAP];
                    variant* const* ref_ptr = nullptr;
                    size_t argc = _f;
                    if (has_meta) {
                        const varvec& meta = _kc.to<varvec>()[1].to<varvec>();
                        argc = meta.size();
                        if (argc <= walker::call_arg_buf::INLINE_CAP) {
                            const vm_frame& cf = _vm.frames.back();
                            for (size_t i = 0; i < argc; ++i) {
                                if (meta[i].is<int_64>()) {
                                    int_64 tag = meta[i].to<int_64>();
                                    if (tag == 1) {
                                        fast_ok = false;
                                        break;
                                    } else if (tag >= 2) {
                                        ref_sbuf[i] = vm_frame_slot_ptr(
                                            _vm, cf, static_cast<uint_16>(tag - 2));
                                    } else {
                                        ref_sbuf[i] = nullptr;
                                    }
                                } else if (meta[i].is<std::string>()) {
                                    const std::string& vname = meta[i].to<std::string>();
                                    uint_32 ic_pc =
                                        (_pc - 1) | (static_cast<uint_32>(i & 0xFu) << 28);
                                    variant* vp = vm_var_ptr_ic(_w, _vm, _proto, ic_pc, vname);
                                    if (!vp) {
                                        fast_ok = false;
                                        break;
                                    }
                                    ref_sbuf[i] = vp;
                                } else {
                                    ref_sbuf[i] = nullptr;
                                }
                            }
                            if (fast_ok && argc > 0) ref_ptr = ref_sbuf;
                        } else {
                            fast_ok = false;
                        }
                    }
                    if (fast_ok) {
                        _vm.frames.back().pc = _pc;
                        if (_slow_step ? !_w.checkpoint()
                                       : _w.m_interrupted.load(std::memory_order_relaxed))
                            return -1;
                        const bc_proto* callee_p = ca->m_proto;
                        if (_w.m_cfg.max_stack > 0 && _vm.frames.size() >= _w.m_cfg.max_stack)
                            vm_throw_err(error_type::StackError, "stack overflow");

                        const uint_16 pre_scope = static_cast<uint_16>(_w.state.frames->size());
                        _vm.frames.back().ret_reg = _a;

                        vm_reg_mark rmark = _vm.regs.mark();
                        variant* new_regs = _vm.regs.alloc(callee_p->max_regs);
                        const uint_32 ref_base = static_cast<uint_32>(_vm.ref_ptrs.size());
                        uint_16 ref_cnt = 0;
                        variant** dst_ref_ptrs = nullptr;
                        if (callee_p->flags & BCF_HAS_REF) {
                            ref_cnt = static_cast<uint_16>(callee_p->params.size());
                            _vm.ref_ptrs.resize(ref_base + ref_cnt, nullptr);
                            dst_ref_ptrs = _vm.ref_ptrs.data() + ref_base;
                        }
                        uint_64 bound_mask = 0;
                        try {
                            bound_mask = vm_bind_clean_params(callee_p, callee_p->name, false,
                                                              new_regs, arg_ptr, argc, ent,
                                                              nullptr, false, ref_ptr,
                                                              dst_ref_ptrs);
                        } catch (...) {
                            _vm.regs.rewind(rmark);
                            _vm.ref_ptrs.resize(ref_base);
                            throw;
                        }
                        vm_frame nf;
                        nf.mod = ca->m_mod;
                        nf.proto = callee_p;
                        nf.callee = ca;
                        nf.regs = new_regs;
                        nf.reg_mark = rmark;
                        nf.pc = 0;
                        nf.param_mask = bound_mask;
                        nf.reg_count = callee_p->max_regs;
                        nf.ret_reg = 0;
                        nf.scope_depth = pre_scope;
                        nf.ref_count = ref_cnt;
                        nf.ref_base = ref_base;
                        nf.ent = ent;
                        nf.is_clean = true;
                        _vm.frames.push_back(std::move(nf));
                        return 2;
                    }
                }
                _vm.frames.back().pc = _pc;
                _R[_a] = vm_op_ncall(_w, _vm, _vm.frames.back(), _kc, _f, _R + _a + 1);
                return 0;
            }

            ALX_NOINL variant vm_op_icall(walker& _w, const vm_state& _vm, const vm_frame& _cf,
                                          const varvec& _meta, variant&& _name_val, variant* _args,
                                          bool _value_call) {
                if (_value_call)
                    throw script_exception{error_type::NameError,
                                           std::string("not a function: ") +
                                               type_name_script(_name_val)};
                walker::call_arg_buf ab;
                vm_build_arg_buf(_args, _meta.size(), &_meta, ab, &_vm, &_cf);

                std::string path;
                if (_name_val.is<std::string>()) path = _name_val.to<std::string>();
                if (path.empty())
                    throw script_exception{
                        error_type::NameError,
                        std::string("Indirect call: expected function name string, got ") +
                            type_name_script(_name_val)};

                if (path[0] == '$') {
                    std::string exname = path.substr(1);
                    if (!walker::is_bare_ext_name(exname))
                        throw script_exception{
                            error_type::NameError,
                            std::string("Indirect call: extension function name after $: '") +
                                path + "'"};
                    return walker::invoke_extend(_w, exname, ab);
                }

                if (walker::is_simple_name(path) && !alx::script::is_reserved_name(path)) {
                    const call_able* ca = walker::find_def(_w, path);
                    if (!ca)
                        throw script_exception{
                            error_type::NameError,
                            std::string("Indirect call: undefined function '") + path + "'"};
                    return vm_call_def(_w, _w.state.current, ca, path, ab);
                }

                varvec expr = walker::parse_path_expr(path, _w.m_cfg.parse_depth,
                                                      "Indirect call: cannot parse path",
                                                      error_type::NameError, true);
                if (expr.size() >= 2) {
                    op_enum head = static_cast<op_enum>(expr[0].to<OPTYPE>());
                    if (head == O_LOAD) {
                        std::string fn = expr[1].to<std::string>();
                        const call_able* ca = walker::find_def(_w, fn);
                        if (!ca)
                            throw script_exception{
                                error_type::NameError,
                                std::string("Indirect call: undefined function '") + fn + "'"};
                        return vm_call_def(_w, _w.state.current, ca, fn, ab);
                    }
                    if (head == O_DOT)
                        return walker::invoke_dot(resolve_dot(expr, _w.state), _w, ab);
                    throw script_exception{error_type::NameError,
                                           std::string("Indirect call: invalid path '") + path +
                                               "'"};
                }
                throw script_exception{error_type::NameError,
                                       std::string("Indirect call: invalid path '") + path + "'"};
            }

            ALX_NOINL void vm_op_import_link(walker& _w, const varvec& _pair, bool _is_link,
                                             variant* _slot_out = nullptr) {
                varvec node;
                node.push_back(variant(static_cast<OPTYPE>(_is_link ? O_LINK : O_IMPORT)));
                node.push_back(_pair[0]);
                node.push_back(_pair[1]);
                if (_is_link) walker::op_link(node, _w, _slot_out);
                else walker::op_import(node, _w, _slot_out);
            }

            ALX_NOINL variant vm_op_yield(walker& _w, const variant* _args, uint_16 _argc) {
                varvec node;
                if (_argc > 2) {
                    node.resize(4);
                    node[0] = variant(static_cast<OPTYPE>(O_YIELD));
                    return walker::op_yield(node, _w);
                }
                node.push_back(variant(static_cast<OPTYPE>(O_YIELD)));
                for (uint_16 i = 0; i < _argc; ++i) node.push_back(_args[i]);
                return walker::op_yield(node, _w);
            }

            void vm_stamp_frame_positions(walker& _w, const vm_state& _vm, size_t _base_frame) {
                size_t inserted = 0;
                for (size_t fi = _base_frame; fi < _vm.frames.size(); ++fi) {
                    const vm_frame& f = _vm.frames[fi];
                    uint_32 fault_pc = f.pc > 0 ? f.pc - 1 : 0;
                    src_pos sp;
                    bool has_line = f.proto->find_line(fault_pc, sp);
                    if (f.is_clean) {
                        scope_frame sf;
                        sf.ent = f.ent;
                        sf.base = f.ent ? f.ent->m_store.m_data.size() : 0;
                        sf.flags = FF_RET;
                        sf.def = f.callee;
                        if (has_line) sf.pos = sp;
                        // Insert at the clean frame's walker scope depth so inner eval frames stay on top
                        auto& fs = *_w.state.frames;
                        size_t pos = static_cast<size_t>(f.scope_depth) + inserted;
                        if (pos > fs.size()) pos = fs.size();
                        fs.push_back(std::move(sf));
                        for (size_t j = fs.size() - 1; j > pos; --j) {
                            scope_frame tmp = std::move(fs[j]);
                            fs[j] = std::move(fs[j - 1]);
                            fs[j - 1] = std::move(tmp);
                        }
                        ++inserted;
                        continue;
                    }
                    if (!has_line) continue;
                    if (f.callee == nullptr) {
                        if (f.scope_depth == 0) _w.state.top_pos = sp;
                        else if (f.scope_depth - 1 + inserted < _w.state.frames->size())
                            (*_w.state.frames)[f.scope_depth - 1 + inserted].pos = sp;
                    } else if (f.scope_depth + inserted < _w.state.frames->size()) {
                        (*_w.state.frames)[f.scope_depth + inserted].pos = sp;
                    }
                }
            }

            bool vm_dispatch_exception(walker& _w, vm_state& _vm, size_t _base_frame,
                                       const std::string& _what, const std::string& _info) {
                // An interrupt is never catchable by script try/catch
                if (_w.m_interrupted.load(std::memory_order_relaxed)) {
                    vm_stamp_frame_positions(_w, _vm, _base_frame);
                    return false;
                }
                for (size_t fi = _vm.frames.size(); fi > _base_frame; --fi) {
                    vm_frame& f = _vm.frames[fi - 1];
                    const uint_32 fault_pc = f.pc > 0 ? f.pc - 1 : 0;
                    const auto& handlers = f.proto->handlers;
                    for (size_t hi = 0; hi < handlers.size(); ++hi) {
                        const bc_handler& h = handlers[hi];
                        if (fault_pc < h.pc_start || fault_pc >= h.pc_end) continue;

                        if (fi < _vm.frames.size()) {
                            for (size_t pi = _vm.frames.size(); pi > fi; --pi) {
                                const vm_frame& pf = _vm.frames[pi - 1];
                                if (pf.is_clean && pf.proto && (pf.proto->flags & BCF_HAS_HANDLES))
                                    vm_clear_frame_handles(pf);
                            }
                            _vm.regs.rewind(_vm.frames[fi].reg_mark);
                            _vm.ref_ptrs.resize(_vm.frames[fi].ref_base);
                        }
                        _vm.frames.resize(fi);
                        if (!_vm.iters.empty()) vm_trim_iters(_vm, fi);
                        if (f.is_clean) {
                            while (_w.state.frames->size() > f.scope_depth) _w.state.pop_frame();
                            vm_trim_aux(_vm, f.scope_depth);
                            while (!_vm.iters.empty() && _vm.iters.back().vm_frame_depth == fi &&
                                   _vm.iters.back().iter_depth > h.scope_depth)
                                _vm.iters.pop_back();
                            _w.state.current = f.ent;
                            if (h.catch_var_k != BC_NO_CATCH_VAR && h.catch_var_k < f.reg_count) {
                                varmap catch_info;
                                catch_info["what"] = variant(_what);
                                catch_info["info"] = variant(_info);
                                f.regs[h.catch_var_k] = variant(std::move(catch_info));
                            }
                            f.pc = h.catch_pc;
                            return true;
                        }
                        const size_t target_scope = static_cast<size_t>(f.scope_depth) +
                                                    (f.callee ? 1u : 0u) +
                                                    static_cast<size_t>(h.scope_depth);
                        while (_w.state.frames->size() > target_scope) _w.state.pop_frame();
                        vm_trim_aux(_vm, target_scope);
                        _w.state.current = _w.state.frames->empty() ? _w.state.root
                                                                    : _w.state.frames->back().ent;

                        varmap catch_info;
                        catch_info["what"] = variant(_what);
                        catch_info["info"] = variant(_info);
                        size_t data_snap = _w.state.current->m_store.m_data.size();
                        _w.state.current->m_store.m_data.push_back(variant(std::move(catch_info)));

                        scope_frame sf;
                        sf.ent = _w.state.current;
                        sf.base = data_snap;
                        sf.root_ver = _w.state.current->m_store.m_remove_ver;
                        if (h.catch_var_k != BC_NO_CATCH_VAR &&
                            h.catch_var_k < f.proto->consts.size()) {
                            sf.var_map.set(f.proto->consts[h.catch_var_k].to<std::string>(),
                                           data_snap);
                            sf.dirty = true;
                        }
                        _w.state.frames->push_back(std::move(sf));
                        ++_w.state.scope_ver;
                        _w.state.current = _w.state.frames->back().ent;

                        f.pc = h.catch_pc;
                        return true;
                    }
                }
                vm_stamp_frame_positions(_w, _vm, _base_frame);
                return false;
            }

            variant vm_run_loop(walker& _w, vm_state& _vm, size_t _base_frame) {
                const bool ovf = _w.m_cfg.overflow_check;
                const bool debug_on = _w.m_cfg.debug_enable;
                bool slow_step = debug_on || (_w.m_hook_interval.load(std::memory_order_relaxed) != 0);

                const bc_module* cur_mod = _vm.frames.back().mod;
                const bc_proto* proto = _vm.frames.back().proto;
                const bc_inst* code = proto->code.data();
                size_t code_size = proto->code.size();
                const variant* consts = proto->consts.data();
                variant* R = _vm.frames.back().regs;
                uint_32 pc = _vm.frames.back().pc;

                auto sync_frame = [&]() {
                    const vm_frame& cf = _vm.frames.back();
                    cur_mod = cf.mod;
                    proto = cf.proto;
                    code = proto->code.data();
                    code_size = proto->code.size();
                    consts = proto->consts.data();
                    R = cf.regs;
                    pc = cf.pc;
                };

#if defined(__GNUC__) || defined(__clang__)
#    define VM_COMPUTED_GOTO 1
#    define VM_OP_CAT2(a, b) a##b
#    define VM_OP_CAT(a, b) VM_OP_CAT2(a, b)
#    define VM_OP(name) VM_OP_CAT(L_, name)
#    define VM_NEXT()                                                                  \
        do {                                                                           \
            if (__builtin_expect(slow_step || pc >= code_size, 0)) goto L_SLOW_OR_END; \
            ins = code[pc++];                                                          \
            goto* dispatch_tbl[bc_get_op(ins)];                                        \
        } while (0)
#else
#    define VM_COMPUTED_GOTO 0
#    define VM_OP(name) case name
#    define VM_NEXT() break
#endif
#if VM_COMPUTED_GOTO
                static const void* const dispatch_tbl[BC_OP_COUNT] = {
                    &&L_BC_NOP,
                    &&L_BC_MOV,
                    &&L_BC_LOADK,
                    &&L_BC_LOADNULL,
                    &&L_BC_LOADBOOL,
                    &&L_BC_LOADI,
                    &&L_BC_PUSH_SCOPE,
                    &&L_BC_POP_SCOPE,
                    &&L_BC_PROT_SCOPE,
                    &&L_BC_RESET_SCOPE,
                    &&L_BC_VAR,
                    &&L_BC_GET_VAR,
                    &&L_BC_SET_VAR,
                    &&L_BC_GET_IVAR,
                    &&L_BC_REMOVE_VAR,
                    &&L_BC_REMOVE_IVAR,
                    &&L_BC_ASS_VAR,
                    &&L_BC_STORE_TARGET,
                    &&L_BC_GET_UPVAL,
                    &&L_BC_SET_UPVAL,
                    &&L_BC_ASS_UPVAL,
                    &&L_BC_INC_UPVAL,
                    &&L_BC_ADD,
                    &&L_BC_SUB,
                    &&L_BC_MUL,
                    &&L_BC_DIV,
                    &&L_BC_MOD,
                    &&L_BC_LSHIFT,
                    &&L_BC_RSHIFT,
                    &&L_BC_BIT_AND,
                    &&L_BC_BIT_OR,
                    &&L_BC_BIT_XOR,
                    &&L_BC_UPLUS,
                    &&L_BC_UMINUS,
                    &&L_BC_BIT_NEG,
                    &&L_BC_NOT,
                    &&L_BC_PRE_INC_VAR,
                    &&L_BC_PRE_DEC_VAR,
                    &&L_BC_POST_INC_VAR,
                    &&L_BC_POST_DEC_VAR,
                    &&L_BC_ASS_REG,
                    &&L_BC_PRE_INC_REG,
                    &&L_BC_PRE_DEC_REG,
                    &&L_BC_POST_INC_REG,
                    &&L_BC_POST_DEC_REG,
                    &&L_BC_EQ,
                    &&L_BC_NE,
                    &&L_BC_LT,
                    &&L_BC_GT,
                    &&L_BC_LE,
                    &&L_BC_GE,
                    &&L_BC_JMP,
                    &&L_BC_JMP_IF,
                    &&L_BC_JMP_IF_NOT,
                    &&L_BC_ITER_INIT,
                    &&L_BC_ITER_NEXT,
                    &&L_BC_NEW_VEC,
                    &&L_BC_NEW_LST,
                    &&L_BC_NEW_MAP,
                    &&L_BC_INDEX_GET,
                    &&L_BC_INDEX_SET,
                    &&L_BC_GET_INDEX_VAR,
                    &&L_BC_SET_INDEX_VAR,
                    &&L_BC_INDEX_ASS,
                    &&L_BC_INDEX_INC,
                    &&L_BC_SLICE_GET,
                    &&L_BC_DOT_GET,
                    &&L_BC_NCALL,
                    &&L_BC_DEF,
                    &&L_BC_INIT_DEF,
                    &&L_BC_CALL,
                    &&L_BC_TCALL,
                    &&L_BC_ICALL,
                    &&L_BC_EXCALL,
                    &&L_BC_ECONST,
                    &&L_BC_UNPACK,
                    &&L_BC_RET,
                    &&L_BC_THROW,
                    &&L_BC_IMPORT,
                    &&L_BC_LINK,
                    &&L_BC_ENV,
                    &&L_BC_TYPE_CAST,
                    &&L_BC_HERE,
                    &&L_BC_TRAP,
                    &&L_BC_EVAL,
                    &&L_BC_YIELD,
                    &&L_BC_ADDI,
                    &&L_BC_JMP_CMP,
                    &&L_BC_JMP_CMPI,
                    &&L_BC_GET_REF,
                    &&L_BC_SET_REF,
                    &&L_BC_ASS_REF,
                    &&L_BC_INC_REF,
                };
                static_assert(sizeof(dispatch_tbl) / sizeof(dispatch_tbl[0]) == BC_OP_COUNT, "dispatch_tbl size mismatch");
#endif
                for (;;) {
                    try {
                        bc_inst ins = 0;
#if VM_COMPUTED_GOTO
                        goto L_SLOW_OR_END;
                    L_SLOW_OR_END:
                        if (pc >= code_size) return variant();
                        if (slow_step && !vm_op_debug_step(_w, _vm, proto, pc, debug_on, slow_step))
                            return variant();
                        ins = code[pc++];
                        goto* dispatch_tbl[bc_get_op(ins)];
                        {
#else
                        while (pc < code_size) {
                            if (slow_step &&
                                !vm_op_debug_step(_w, _vm, proto, pc, debug_on, slow_step))
                                return variant();
                            ins = code[pc++];
                            switch (bc_get_op(ins)) {
#endif
                            VM_OP(BC_NOP) : VM_NEXT();

                            VM_OP(BC_MOV) : {
                                variant& dst = R[bc_get_a(ins)];
                                vm_copy_fast(dst, R[bc_get_b(ins)]);
                                if (dst.is<anyptr>()) bind_owner(dst, _w.state.current);
                            }
                            VM_NEXT();

                            VM_OP(BC_LOADK) : R[bc_get_a(ins)] = consts[bc_get_bx(ins)];
                            VM_NEXT();

                            VM_OP(BC_LOADNULL) : {
                                uint_16 a = bc_get_a(ins);
                                uint_16 b = bc_get_b(ins);
                                for (uint_16 i = 0; i <= b; ++i) R[a + i] = variant();
                            }
                            VM_NEXT();

                            VM_OP(BC_LOADBOOL) : vm_set_bool(R[bc_get_a(ins)], bc_get_b(ins) != 0);
                            VM_NEXT();

                            VM_OP(BC_LOADI) : vm_set_int(R[bc_get_a(ins)], static_cast<int_64>(bc_get_sbx(ins)));
                            VM_NEXT();

                            VM_OP(BC_PUSH_SCOPE) : _w.state.push_frame(nullptr, static_cast<uint_8>(bc_get_a(ins)));
                            VM_NEXT();

                            VM_OP(BC_POP_SCOPE) : {
                                uint_16 cnt = bc_get_a(ins);
                                uint_16 icnt = bc_get_b(ins);
                                for (uint_16 i = 0; i < cnt; ++i) _w.state.pop_frame();
                                if (cnt > 0) vm_trim_aux(_vm, _w.state.frames->size());
                                for (uint_16 i = 0; i < icnt && !_vm.iters.empty(); ++i)
                                    _vm.iters.pop_back();
                            }
                            VM_NEXT();

                            VM_OP(BC_PROT_SCOPE) : vm_op_prot_scope(_w, _vm);
                            VM_NEXT();

                            VM_OP(BC_RESET_SCOPE) : vm_op_reset_scope(_w, _vm, bc_get_f(ins));
                            VM_NEXT();

                            VM_OP(BC_VAR) : {
                                if (bc_get_f(ins) != 0)
                                    vm_throw_name_conflict(
                                        consts[bc_get_bx(ins)].to<std::string>());
                                variant val = std::move(R[bc_get_a(ins)]);
                                walker::store_raw(_w, consts[bc_get_bx(ins)], std::move(val));
                            }
                            VM_NEXT();

                            VM_OP(BC_GET_VAR) : {
                                const std::string& name = consts[bc_get_bx(ins)].to<std::string>();
                                variant* p = vm_var_ptr_ic(_w, _vm, proto, pc - 1, name);
                                if (!p) vm_throw_undef(name);
                                if (p->is<int_64>()) vm_set_int(R[bc_get_a(ins)], p->to<int_64>());
                                else if (p->is<double>()) vm_set_double(R[bc_get_a(ins)], p->to<double>());
                                else if (p->is<bool>()) vm_set_bool(R[bc_get_a(ins)], p->to<bool>());
                                else {
                                    variant& dst = R[bc_get_a(ins)];
                                    dst = *p;
                                    if (dst.is<anyptr>()) bind_owner(dst, _w.state.current);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_SET_VAR) : {
                                const uint_16 a = bc_get_a(ins);
                                const std::string& name = consts[bc_get_bx(ins)].to<std::string>();
                                variant* p = vm_var_ptr_ic(_w, _vm, proto, pc - 1, name);
                                if (!p) vm_throw_undef(name);
                                if (p->is<int_64>() && R[a].is<int_64>()) {
                                    p->as<int_64>() = R[a].to<int_64>();
                                } else if (p->is<double>() && R[a].is<double>()) {
                                    p->as<double>() = R[a].to<double>();
                                } else if (p->is<bool>() && R[a].is<bool>()) {
                                    p->as<bool>() = R[a].to<bool>();
                                } else {
                                    if (p->is<anyptr>() && anyptr_ex<call_able>::as(p->to<anyptr>()))
                                        throw script_exception{
                                            error_type::NameError,
                                            std::string("Cannot assign to function: ") + name};
                                    *p = R[a];
                                    bind_owner(*p, _w.state.current);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_GET_IVAR) : {
                                _vm.frames.back().pc = pc;
                                R[bc_get_a(ins)] = vm_op_get_ivar(_w, R[bc_get_b(ins)]);
                            }
                            VM_NEXT();

                            VM_OP(BC_REMOVE_VAR) : {
                                _vm.frames.back().pc = pc;
                                R[bc_get_a(ins)] = vm_op_remove_var(
                                    _w, _vm, proto, pc - 1, consts[bc_get_bx(ins)], bc_get_f(ins));
                            }
                            VM_NEXT();

                            VM_OP(BC_REMOVE_IVAR) : {
                                _vm.frames.back().pc = pc;
                                R[bc_get_a(ins)] = vm_op_remove_ivar(_w, R[bc_get_b(ins)]);
                            }
                            VM_NEXT();

                            VM_OP(BC_ASS_VAR) : {
                                const uint_16 a = bc_get_a(ins);
                                const uint_8 f = bc_get_f(ins);
                                const variant& k = consts[bc_get_bx(ins)];
                                variant* p = nullptr;
                                if ((f & 0x80u) == 0) {
                                    const std::string& name = k.to<std::string>();
                                    p = vm_var_ptr_ic(_w, _vm, proto, pc - 1, name);
                                    if (!p) vm_throw_undef(name);
                                } else {
                                    _vm.frames.back().pc = pc;
                                    p = walker::resolve_slot(k.to<varvec>(), _w, true);
                                }
                                if (p) {
                                    vm_apply_ass_slot(p, static_cast<bc_ass_op>(f & 0x3Fu), R[a],
                                                      ovf);
                                    if ((f & 0x40u) == 0) vm_copy_fast(R[a], *p);
                                } else {
                                    R[a] = variant();
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_STORE_TARGET) : {
                                uint_16 a = bc_get_a(ins);
                                _vm.frames.back().pc = pc;
                                vm_op_store_target(_w, _vm, proto, pc - 1, R[a],
                                                   consts[bc_get_bx(ins)].to<varvec>());
                            }
                            VM_NEXT();

                            VM_OP(BC_GET_UPVAL) : {
                                variant* p = vm_upval_ptr(_vm, bc_get_b(ins), bc_get_c(ins));
                                variant& dst = R[bc_get_a(ins)];
                                vm_copy_fast(dst, *p);
                                if (dst.is<anyptr>()) bind_owner(dst, _w.state.current);
                            }
                            VM_NEXT();

                            VM_OP(BC_SET_UPVAL) : {
                                variant* p = vm_upval_ptr(_vm, bc_get_b(ins), bc_get_c(ins));
                                vm_copy_fast(*p, R[bc_get_a(ins)]);
                                if (p->is<anyptr>()) bind_owner(*p, _w.state.current);
                            }
                            VM_NEXT();

                            VM_OP(BC_ASS_UPVAL) : {
                                const uint_16 a = bc_get_a(ins);
                                const uint_8 f = bc_get_f(ins);
                                variant* p = vm_upval_ptr(_vm, bc_get_b(ins), bc_get_c(ins));
                                vm_apply_ass_slot(p, static_cast<bc_ass_op>(f & 0x3Fu), R[a], ovf);
                                if ((f & 0x40u) == 0) vm_copy_fast(R[a], *p);
                            }
                            VM_NEXT();

                            VM_OP(BC_INC_UPVAL) : {
                                const uint_8 f = bc_get_f(ins);
                                variant* p = vm_upval_ptr(_vm, bc_get_b(ins), bc_get_c(ins));
                                vm_inc_dec_slot(p, R[bc_get_a(ins)], (f & 1u) != 0, (f & 2u) != 0,
                                                ovf);
                            }
                            VM_NEXT();

                            VM_OP(BC_ADD) : {
                                variant& dst = R[bc_get_a(ins)];
                                const variant& va = R[bc_get_b(ins)];
                                const variant& vb = R[bc_get_c(ins)];
                                if (va.is<int_64>() && vb.is<int_64>()) {
                                    int_64 ia = va.to<int_64>(), ib = vb.to<int_64>();
                                    if (ovf && ((ib > 0 && ia > max_int_64 - ib) ||
                                                (ib < 0 && ia < min_int_64 - ib)))
                                        vm_throw_err(error_type::OverflowError,
                                                     "Integer addition overflow");
                                    vm_set_int(dst, vm_wrap_add(ia, ib));
                                } else {
                                    vm_add_slow(dst, va, vb);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_SUB) : {
                                variant& dst = R[bc_get_a(ins)];
                                const variant& va = R[bc_get_b(ins)];
                                const variant& vb = R[bc_get_c(ins)];
                                if (va.is<int_64>() && vb.is<int_64>()) {
                                    int_64 ia = va.to<int_64>(), ib = vb.to<int_64>();
                                    if (ovf && ((ib < 0 && ia > max_int_64 + ib) ||
                                                (ib > 0 && ia < min_int_64 + ib)))
                                        vm_throw_err(error_type::OverflowError,
                                                     "Integer subtraction overflow");
                                    vm_set_int(dst, vm_wrap_sub(ia, ib));
                                } else {
                                    vm_sub_slow(dst, va, vb);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_MUL) : {
                                variant& dst = R[bc_get_a(ins)];
                                const variant& va = R[bc_get_b(ins)];
                                const variant& vb = R[bc_get_c(ins)];
                                if (va.is<int_64>() && vb.is<int_64>()) {
                                    int_64 ia = va.to<int_64>(), ib = vb.to<int_64>();
                                    if (ovf) {
                                        bool bad = false;
                                        if (ia > 0) {
                                            if (ib > 0 && ia > max_int_64 / ib) bad = true;
                                            else if (ib < 0 && ib < min_int_64 / ia) bad = true;
                                        } else if (ia < 0) {
                                            if (ib > 0 && ia < min_int_64 / ib) bad = true;
                                            else if (ib < 0 && ia < max_int_64 / ib) bad = true;
                                        }
                                        if (bad)
                                            vm_throw_err(error_type::OverflowError,
                                                         "Integer multiplication overflow");
                                    }
                                    vm_set_int(dst, vm_wrap_mul(ia, ib));
                                } else {
                                    vm_mul_slow(dst, va, vb);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_DIV) : {
                                variant& dst = R[bc_get_a(ins)];
                                const variant& va = R[bc_get_b(ins)];
                                const variant& vb = R[bc_get_c(ins)];
                                if (va.is<int_64>() && vb.is<int_64>()) {
                                    int_64 ia = va.to<int_64>(), ib = vb.to<int_64>();
                                    if (ib == 0)
                                        throw script_exception{error_type::DivZeroError,
                                                               std::string("Division by zero")};
                                    if (ib == -1 && ia == min_int_64)
                                        throw script_exception{
                                            error_type::DivOverflowError,
                                            std::string("Integer division overflow")};
                                    vm_set_int(dst, ia / ib);
                                } else {
                                    vm_div_slow(dst, va, vb);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_MOD) : {
                                int_64 ia = to_int_strict(R[bc_get_b(ins)]);
                                int_64 ib = to_int_strict(R[bc_get_c(ins)]);
                                if (ib == 0)
                                    throw script_exception{error_type::DivZeroError,
                                                           std::string("Modulo by zero")};
                                if (ib == -1 && ia == min_int_64)
                                    throw script_exception{error_type::DivOverflowError,
                                                           std::string("Integer modulo overflow")};
                                vm_set_int(R[bc_get_a(ins)], ia % ib);
                            }
                            VM_NEXT();

                            VM_OP(BC_LSHIFT) : {
                                int_64 ia = to_int_strict(R[bc_get_b(ins)]);
                                int_64 ib = to_int_strict(R[bc_get_c(ins)]);
                                if (ovf && (ib < 0 || ib >= 64))
                                    throw script_exception{error_type::ShiftError,
                                                           std::string("Shift count out of range")};
                                if (ovf && ia < 0)
                                    throw script_exception{error_type::ShiftError,
                                                           std::string("Left shift of negative value")};
                                R[bc_get_a(ins)] = variant(vm_wrap_shl(ia, ib));
                            }
                            VM_NEXT();

                            VM_OP(BC_RSHIFT) : {
                                int_64 ia = to_int_strict(R[bc_get_b(ins)]);
                                int_64 ib = to_int_strict(R[bc_get_c(ins)]);
                                if (ovf && (ib < 0 || ib >= 64))
                                    throw script_exception{error_type::ShiftError,
                                                           std::string("Shift count out of range")};
                                R[bc_get_a(ins)] = variant(vm_wrap_shr(ia, ib));
                            }
                            VM_NEXT();

                            VM_OP(BC_BIT_AND) : R[bc_get_a(ins)] =
                                                    variant(to_int_strict(R[bc_get_b(ins)]) & to_int_strict(R[bc_get_c(ins)]));
                            VM_NEXT();

                            VM_OP(BC_BIT_OR) : R[bc_get_a(ins)] =
                                                   variant(to_int_strict(R[bc_get_b(ins)]) | to_int_strict(R[bc_get_c(ins)]));
                            VM_NEXT();

                            VM_OP(BC_BIT_XOR) : R[bc_get_a(ins)] =
                                                    variant(to_int_strict(R[bc_get_b(ins)]) ^ to_int_strict(R[bc_get_c(ins)]));
                            VM_NEXT();

                            VM_OP(BC_UPLUS) : {
                                const variant& va = R[bc_get_b(ins)];
                                if (va.is<int_64>() || va.is<double>()) R[bc_get_a(ins)] = va;
                                else
                                    throw script_exception{error_type::TypeError,
                                                           std::string("Expected number for unary +")};
                            }
                            VM_NEXT();

                            VM_OP(BC_UMINUS) : {
                                const variant& va = R[bc_get_b(ins)];
                                if (va.is<int_64>()) {
                                    int_64 iv = va.to<int_64>();
                                    if (ovf && iv == min_int_64)
                                        throw script_exception{error_type::OverflowError,
                                                               std::string("Integer negation overflow")};
                                    R[bc_get_a(ins)] = variant(vm_wrap_sub(0, iv));
                                } else if (va.is_number()) {
                                    R[bc_get_a(ins)] = variant(-va.to_number());
                                } else {
                                    throw script_exception{error_type::TypeError,
                                                           std::string("Expected number for unary -")};
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_BIT_NEG) : R[bc_get_a(ins)] = variant(~to_int_strict(R[bc_get_b(ins)]));
                            VM_NEXT();

                            VM_OP(BC_NOT) : R[bc_get_a(ins)] = variant(!to_bool_strict(R[bc_get_b(ins)]));
                            VM_NEXT();

                            VM_OP(BC_PRE_INC_VAR) : {
                                variant* p = vm_inc_var_target(_w, _vm, proto, pc - 1,
                                                               consts[bc_get_bx(ins)], bc_get_f(ins));
                                vm_inc_dec_slot(p, R[bc_get_a(ins)], true, true, ovf);
                            }
                            VM_NEXT();

                            VM_OP(BC_PRE_DEC_VAR) : {
                                variant* p = vm_inc_var_target(_w, _vm, proto, pc - 1,
                                                               consts[bc_get_bx(ins)], bc_get_f(ins));
                                vm_inc_dec_slot(p, R[bc_get_a(ins)], false, true, ovf);
                            }
                            VM_NEXT();

                            VM_OP(BC_POST_INC_VAR) : {
                                variant* p = vm_inc_var_target(_w, _vm, proto, pc - 1,
                                                               consts[bc_get_bx(ins)], bc_get_f(ins));
                                vm_inc_dec_slot(p, R[bc_get_a(ins)], true, false, ovf);
                            }
                            VM_NEXT();

                            VM_OP(BC_POST_DEC_VAR) : {
                                variant* p = vm_inc_var_target(_w, _vm, proto, pc - 1,
                                                               consts[bc_get_bx(ins)], bc_get_f(ins));
                                vm_inc_dec_slot(p, R[bc_get_a(ins)], false, false, ovf);
                            }
                            VM_NEXT();

                            VM_OP(BC_ASS_REG) : {
                                const uint_16 a = bc_get_a(ins);
                                const uint_16 b = bc_get_b(ins);
                                vm_apply_ass_slot(&R[b], static_cast<bc_ass_op>(bc_get_f(ins)),
                                                  R[bc_get_c(ins)], ovf);
                                if (a != b) vm_copy_fast(R[a], R[b]);
                            }
                            VM_NEXT();

                            VM_OP(BC_PRE_INC_REG)
                                : vm_inc_dec_slot(&R[bc_get_b(ins)], R[bc_get_a(ins)], true, true,
                                                  ovf);
                            VM_NEXT();

                            VM_OP(BC_PRE_DEC_REG)
                                : vm_inc_dec_slot(&R[bc_get_b(ins)], R[bc_get_a(ins)], false, true,
                                                  ovf);
                            VM_NEXT();

                            VM_OP(BC_POST_INC_REG)
                                : vm_inc_dec_slot(&R[bc_get_b(ins)], R[bc_get_a(ins)], true, false,
                                                  ovf);
                            VM_NEXT();

                            VM_OP(BC_POST_DEC_REG)
                                : vm_inc_dec_slot(&R[bc_get_b(ins)], R[bc_get_a(ins)], false, false,
                                                  ovf);
                            VM_NEXT();

                            VM_OP(BC_EQ) : {
                                const variant& va = R[bc_get_b(ins)];
                                const variant& vb = R[bc_get_c(ins)];
                                if (bc_get_f(ins) == 1) {
                                    R[bc_get_a(ins)] = variant(vm_switch_eq(va, vb));
                                } else if (va.is<int_64>() && vb.is<int_64>()) {
                                    R[bc_get_a(ins)] = variant(va.to<int_64>() == vb.to<int_64>());
                                } else {
                                    R[bc_get_a(ins)] = variant(eq_cmp(va, vb));
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_NE) : {
                                const variant& va = R[bc_get_b(ins)];
                                const variant& vb = R[bc_get_c(ins)];
                                if (va.is<int_64>() && vb.is<int_64>())
                                    R[bc_get_a(ins)] = variant(va.to<int_64>() != vb.to<int_64>());
                                else
                                    R[bc_get_a(ins)] = variant(!eq_cmp(va, vb));
                            }
                            VM_NEXT();

#define VM_ORD_CMP(OP_ENUM, CMP)                                                                  \
    VM_OP(OP_ENUM) : {                                                                            \
        const variant& va = R[bc_get_b(ins)];                                                     \
        const variant& vb = R[bc_get_c(ins)];                                                     \
        switch (type_pair(va, vb)) {                                                              \
        case type_pair<int_64, int_64>():                                                         \
            vm_set_bool(R[bc_get_a(ins)], va.to<int_64>() CMP vb.to<int_64>());                   \
            break;                                                                                \
        case type_pair<int_64, double>():                                                         \
        case type_pair<double, int_64>():                                                         \
        case type_pair<double, double>(): {                                                       \
            double da = va.is<double>() ? va.to<double>() : static_cast<double>(va.to<int_64>()); \
            double db = vb.is<double>() ? vb.to<double>() : static_cast<double>(vb.to<int_64>()); \
            vm_set_bool(R[bc_get_a(ins)], da CMP db);                                             \
            break;                                                                                \
        }                                                                                         \
        case type_pair<std::string, std::string>():                                               \
            vm_set_bool(R[bc_get_a(ins)], va.to<std::string>() CMP vb.to<std::string>());         \
            break;                                                                                \
        default:                                                                                  \
            throw script_exception{error_type::TypeError,                                         \
                                   std::string("Cannot compare different types")};                \
        }                                                                                         \
    }                                                                                             \
    VM_NEXT();
                            VM_ORD_CMP(BC_LT, <)
                            VM_ORD_CMP(BC_GT, >)
                            VM_ORD_CMP(BC_LE, <=)
                            VM_ORD_CMP(BC_GE, >=)
#undef VM_ORD_CMP

                            VM_OP(BC_JMP) : {
                                int_32 sbx = bc_get_sbx(ins);
                                if (sbx < 0) {
                                    if (slow_step ? !_w.checkpoint()
                                                  : _w.m_interrupted.load(std::memory_order_relaxed))
                                        return variant();
                                }
                                pc = static_cast<uint_32>(static_cast<int_64>(pc) + sbx);
                            }
                            VM_NEXT();

                            VM_OP(BC_JMP_IF) : {
                                if (to_bool_strict(R[bc_get_a(ins)])) {
                                    int_32 sbx = bc_get_sbx(ins);
                                    if (sbx < 0) {
                                        if (slow_step ? !_w.checkpoint()
                                                      : _w.m_interrupted.load(std::memory_order_relaxed))
                                            return variant();
                                    }
                                    pc = static_cast<uint_32>(static_cast<int_64>(pc) + sbx);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_JMP_IF_NOT) : {
                                if (!to_bool_strict(R[bc_get_a(ins)])) {
                                    int_32 sbx = bc_get_sbx(ins);
                                    if (sbx < 0) {
                                        if (slow_step ? !_w.checkpoint()
                                                      : _w.m_interrupted.load(std::memory_order_relaxed))
                                            return variant();
                                    }
                                    pc = static_cast<uint_32>(static_cast<int_64>(pc) + sbx);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_ITER_INIT) : vm_op_iter_init(_w, _vm, std::move(R[bc_get_a(ins)]));
                            VM_NEXT();

                            VM_OP(BC_ITER_NEXT) : {
                                vm_iter& it = _vm.iters.back();
                                uint_16 a = bc_get_a(ins);
                                bool done = false;
                                if (it.kind == 1) {
                                    const auto& vec = it.container.to<varvec>();
                                    if (it.index < vec.size()) R[a] = vec[it.index++];
                                    else done = true;
                                } else {
                                    done = vm_iter_next_slow(it, R[a]);
                                }
                                if (done) {
                                    _vm.iters.pop_back();
                                    pc = static_cast<uint_32>(static_cast<int_64>(pc) + bc_get_sbx(ins));
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_NEW_VEC)
                                : R[bc_get_a(ins)] = vm_op_new_vec(_w, R + bc_get_b(ins),
                                                                   bc_get_c(ins), bc_get_f(ins));
                            VM_NEXT();

                            VM_OP(BC_NEW_LST)
                                : R[bc_get_a(ins)] = vm_op_new_lst(_w, R + bc_get_b(ins),
                                                                   bc_get_c(ins), bc_get_f(ins));
                            VM_NEXT();

                            VM_OP(BC_NEW_MAP)
                                : R[bc_get_a(ins)] = vm_op_new_map(R + bc_get_b(ins), bc_get_c(ins));
                            VM_NEXT();

                            VM_OP(BC_INDEX_GET) : {
                                const uint_8 f = bc_get_f(ins);
                                const variant& key = R[bc_get_c(ins)];
                                if ((f & 2u) && key.null())
                                    vm_throw_err(error_type::IndexError,
                                                 "null index only allowed as terminal");
                                const variant& cont =
                                    (f & 1u)
                                        ? *vm_frame_slot_ptr(_vm, _vm.frames.back(), bc_get_b(ins))
                                        : R[bc_get_b(ins)];
                                vm_index_get_fast(R[bc_get_a(ins)], cont, key);
                            }
                            VM_NEXT();

                            VM_OP(BC_INDEX_SET) : {
                                variant& cont =
                                    bc_get_f(ins) != 0
                                        ? *vm_frame_slot_ptr(_vm, _vm.frames.back(), bc_get_a(ins))
                                        : R[bc_get_a(ins)];
                                vm_index_set_fast(cont, R[bc_get_b(ins)], R[bc_get_c(ins)],
                                                  _w.state.current, ovf);
                            }
                            VM_NEXT();

                            VM_OP(BC_GET_INDEX_VAR) : {
                                uint_16 a = bc_get_a(ins);
                                const std::string& name = consts[bc_get_bx(ins)].to<std::string>();
                                variant* pv = vm_var_ptr_ic(_w, _vm, proto, pc - 1, name);
                                if (!pv) vm_throw_undef(name);
                                vm_index_get_fast(R[a], *pv, R[a + bc_get_f(ins)]);
                            }
                            VM_NEXT();

                            VM_OP(BC_SET_INDEX_VAR) : {
                                uint_16 a = bc_get_a(ins);
                                const std::string& name = consts[bc_get_bx(ins)].to<std::string>();
                                variant* pv = vm_var_ptr_ic(_w, _vm, proto, pc - 1, name);
                                if (!pv) vm_throw_undef(name);
                                vm_index_set_fast(*pv, R[a + bc_get_f(ins)], R[a], _w.state.current,
                                                  ovf);
                            }
                            VM_NEXT();

                            VM_OP(BC_INDEX_ASS) : {
                                const uint_16 a = bc_get_a(ins);
                                const uint_8 f = bc_get_f(ins);
                                variant* elem = nullptr;
                                if ((f & 0x80u) == 0) {
                                    variant* cp =
                                        (f & 0x20u)
                                            ? vm_frame_slot_ptr(_vm, _vm.frames.back(),
                                                                bc_get_b(ins))
                                            : &R[bc_get_b(ins)];
                                    elem = vm_index_lvalue(cp, R[bc_get_c(ins)]);
                                } else {
                                    const std::string& name =
                                        consts[bc_get_bx(ins)].to<std::string>();
                                    variant* pv = vm_var_ptr_ic(_w, _vm, proto, pc - 1, name);
                                    if (!pv) vm_throw_undef(name);
                                    elem = vm_index_lvalue(pv, R[a + 1]);
                                }
                                vm_apply_ass_slot(elem, static_cast<bc_ass_op>(f & 0x1Fu), R[a],
                                                  ovf);
                                if ((f & 0x40u) == 0) vm_copy_fast(R[a], *elem);
                            }
                            VM_NEXT();

                            VM_OP(BC_INDEX_INC) : {
                                const uint_16 a = bc_get_a(ins);
                                const uint_8 f = bc_get_f(ins);
                                variant* elem = nullptr;
                                if ((f & 0x80u) == 0) {
                                    variant* cp =
                                        (f & 0x20u)
                                            ? vm_frame_slot_ptr(_vm, _vm.frames.back(),
                                                                bc_get_b(ins))
                                            : &R[bc_get_b(ins)];
                                    elem = vm_index_lvalue(cp, R[bc_get_c(ins)]);
                                } else {
                                    const std::string& name =
                                        consts[bc_get_bx(ins)].to<std::string>();
                                    variant* pv = vm_var_ptr_ic(_w, _vm, proto, pc - 1, name);
                                    if (!pv) vm_throw_undef(name);
                                    elem = vm_index_lvalue(pv, R[a + 1]);
                                }
                                vm_inc_dec_slot(elem, R[a], (f & 1u) != 0, (f & 2u) != 0, ovf);
                            }
                            VM_NEXT();

                            VM_OP(BC_SLICE_GET)
                                : R[bc_get_a(ins)] = vm_op_slice_get(R + bc_get_b(ins));
                            VM_NEXT();

                            VM_OP(BC_TYPE_CAST) : {
                                uint_16 a = bc_get_a(ins);
                                uint_16 b = bc_get_b(ins);
                                uint_16 argc = bc_get_c(ins);
                                R[a] = walker::eval_type_cast(bc_get_f(ins), argc > 0 ? &R[b] : nullptr, argc,
                                                              _w);
                            }
                            VM_NEXT();

                            VM_OP(BC_DEF) : vm_op_def(_w, _vm, cur_mod, pc, R, ins);
                            VM_NEXT();

                            VM_OP(BC_INIT_DEF) : {
                                const uint_16 pidx = bc_get_a(ins);
                                if ((_vm.frames.back().param_mask & (uint_64(1) << pidx)) != 0)
                                    pc = static_cast<uint_32>(static_cast<int_64>(pc) +
                                                              bc_get_sbx(ins));
                            }
                            VM_NEXT();

                            VM_OP(BC_CALL) : VM_OP(BC_TCALL) : {
                                const bool is_tcall = (bc_get_op(ins) == BC_TCALL);
                                const uint_16 a = bc_get_a(ins);
                                const uint_8 f = bc_get_f(ins);
                                const variant& kc = consts[bc_get_bx(ins)];
                                if (f & 0x80u) {
                                    if (proto->uid) {
                                        const vm_ic_call& ic =
                                            _vm.ic->ic_call[vm_ic_slot(proto, pc - 1)];
                                        if (ic.proto_id == proto->uid && ic.pc == pc - 1 &&
                                            ic.ent == _w.state.current &&
                                            ic.local_def_ver == _vm.ic->local_def_ver &&
                                            ic.meta_argc != 0xFF) {
                                            const call_able* ca = ic.ca;
                                            const bc_proto* callee_p = ca->m_proto;
                                            const uint_8 argc = ic.meta_argc;
                                            const uint_8 rb = ic.ref_bits;
                                            vm_frame& cf = _vm.frames.back();
                                            if (is_tcall && ca == cf.callee &&
                                                !(callee_p->flags & BCF_HAS_REF)) {
                                                if (!_vm.iters.empty())
                                                    vm_trim_iters(_vm, _vm.frames.size() - 1);
                                                for (uint_8 i = 0; i < argc; ++i) {
                                                    if ((rb >> i) & 1u)
                                                        vm_copy_fast(R[a + 1 + i],
                                                                     *vm_frame_slot_ptr(
                                                                         _vm, cf, ic.slots[i]));
                                                }
                                                for (uint_8 i = 0; i < argc; ++i) {
                                                    vm_move_fast(R[i], std::move(R[a + 1 + i]));
                                                    if (R[i].is<anyptr>())
                                                        bind_owner(R[i], _w.state.current);
                                                }
                                                cf.param_mask = (uint_64(1) << argc) - 1;
                                                if (callee_p->flags & BCF_HAS_HANDLES)
                                                    vm_clear_frame_handles(cf, argc);
                                                if (slow_step ? !_w.checkpoint()
                                                              : _w.m_interrupted.load(
                                                                    std::memory_order_relaxed))
                                                    return variant();
                                                pc = 0;
                                                VM_NEXT();
                                            }
                                            if (slow_step ? !_w.checkpoint()
                                                          : _w.m_interrupted.load(
                                                                std::memory_order_relaxed))
                                                return variant();
                                            if (_w.m_cfg.max_stack > 0 &&
                                                _vm.frames.size() >= _w.m_cfg.max_stack)
                                                vm_throw_err(error_type::StackError,
                                                             "stack overflow");
                                            const uint_16 pre_scope =
                                                static_cast<uint_16>(_w.state.frames->size());
                                            cf.pc = pc;
                                            cf.ret_reg = a;
                                            vm_reg_mark rmark = _vm.regs.mark();
                                            variant* new_regs = _vm.regs.alloc(callee_p->max_regs);
                                            const uint_32 ref_base =
                                                static_cast<uint_32>(_vm.ref_ptrs.size());
                                            uint_16 ref_cnt = 0;
                                            if (!(callee_p->flags & BCF_HAS_REF)) {
                                                for (uint_8 i = 0; i < argc; ++i) {
                                                    if ((rb >> i) & 1u)
                                                        vm_copy_fast(new_regs[i],
                                                                     *vm_frame_slot_ptr(
                                                                         _vm, cf, ic.slots[i]));
                                                    else
                                                        vm_move_fast(new_regs[i],
                                                                     std::move(R[a + 1 + i]));
                                                    if (new_regs[i].is<anyptr>())
                                                        bind_owner(new_regs[i], _w.state.current);
                                                }
                                            } else {
                                                ref_cnt = argc;
                                                _vm.ref_ptrs.resize(ref_base + ref_cnt, nullptr);
                                                variant** dst_rp = _vm.ref_ptrs.data() + ref_base;
                                                const uint_8* pf = callee_p->param_flags.data();
                                                for (uint_8 i = 0; i < argc; ++i) {
                                                    if (pf[i] & BCPF_IS_REF) {
                                                        dst_rp[i] = vm_frame_slot_ptr(
                                                            _vm, cf, ic.slots[i]);
                                                    } else {
                                                        if ((rb >> i) & 1u)
                                                            vm_copy_fast(new_regs[i],
                                                                         *vm_frame_slot_ptr(
                                                                             _vm, cf,
                                                                             ic.slots[i]));
                                                        else
                                                            vm_move_fast(new_regs[i],
                                                                         std::move(R[a + 1 + i]));
                                                        if (new_regs[i].is<anyptr>())
                                                            bind_owner(new_regs[i],
                                                                       _w.state.current);
                                                    }
                                                }
                                            }
                                            vm_frame nf;
                                            nf.mod = ca->m_mod;
                                            nf.proto = callee_p;
                                            nf.callee = ca;
                                            nf.regs = new_regs;
                                            nf.reg_mark = rmark;
                                            nf.pc = 0;
                                            nf.param_mask = (uint_64(1) << argc) - 1;
                                            nf.reg_count = callee_p->max_regs;
                                            nf.ret_reg = 0;
                                            nf.scope_depth = pre_scope;
                                            nf.ref_count = ref_cnt;
                                            nf.ref_base = ref_base;
                                            nf.ent = _w.state.current;
                                            nf.is_clean = true;
                                            _vm.frames.push_back(std::move(nf));
                                            sync_frame();
                                            VM_NEXT();
                                        }
                                    }
                                    int st = vm_call_meta(_w, _vm, proto, pc, R, a, is_tcall,
                                                          slow_step, kc);
                                    if (st < 0) return variant();
                                    if (st == 1) pc = 0;
                                    else if (st == 2) sync_frame();
                                    VM_NEXT();
                                }
                                const std::string& func_name = kc.to<std::string>();
                                if (func_name.empty()) vm_throw_undef_func(func_name);
                                const call_able* ca =
                                    vm_find_def_ic(_w, _vm, proto, pc - 1, func_name);
                                if (!ca) vm_throw_undef_func(func_name);

                                variant* arg_ptr = R + a + 1;
                                const size_t argc = f;
                                if (is_tcall && ca == _vm.frames.back().callee && ca->is_bc() &&
                                    !(ca->m_proto->flags & BCF_HAS_REF)) {
                                    vm_frame& cf = _vm.frames.back();
                                    if (!_vm.iters.empty())
                                        vm_trim_iters(_vm, _vm.frames.size() - 1);
                                    cf.param_mask = vm_bind_clean_params(proto, "", true, R,
                                                                         arg_ptr, argc,
                                                                         _w.state.current);
                                    if (proto->flags & BCF_HAS_HANDLES)
                                        vm_clear_frame_handles(
                                            cf, static_cast<uint_16>(proto->params.size()));
                                    if (slow_step ? !_w.checkpoint()
                                                  : _w.m_interrupted.load(std::memory_order_relaxed))
                                        return variant();
                                    pc = 0;
                                } else if (ca->is_bc()) {
                                    if (slow_step ? !_w.checkpoint()
                                                  : _w.m_interrupted.load(std::memory_order_relaxed))
                                        return variant();
                                    const bc_proto* callee_p = ca->m_proto;
                                    if (_w.m_cfg.max_stack > 0 &&
                                        _vm.frames.size() >= _w.m_cfg.max_stack)
                                        vm_throw_err(error_type::StackError, "stack overflow");

                                    const uint_16 pre_scope =
                                        static_cast<uint_16>(_w.state.frames->size());
                                    _vm.frames.back().pc = pc;
                                    _vm.frames.back().ret_reg = a;

                                    vm_reg_mark rmark = _vm.regs.mark();
                                    variant* new_regs = _vm.regs.alloc(callee_p->max_regs);
                                    const uint_32 ref_base = static_cast<uint_32>(_vm.ref_ptrs.size());
                                    uint_16 ref_cnt = 0;
                                    variant** dst_ref_ptrs = nullptr;
                                    if (callee_p->flags & BCF_HAS_REF) {
                                        ref_cnt = static_cast<uint_16>(callee_p->params.size());
                                        _vm.ref_ptrs.resize(ref_base + ref_cnt, nullptr);
                                        dst_ref_ptrs = _vm.ref_ptrs.data() + ref_base;
                                    }
                                    uint_64 bound_mask = 0;
                                    try {
                                        bound_mask = vm_bind_clean_params(
                                            callee_p, func_name, false, new_regs, arg_ptr, argc,
                                            _w.state.current, nullptr, false, nullptr,
                                            dst_ref_ptrs);
                                    } catch (...) {
                                        _vm.regs.rewind(rmark);
                                        _vm.ref_ptrs.resize(ref_base);
                                        throw;
                                    }
                                    vm_frame nf;
                                    nf.mod = ca->m_mod;
                                    nf.proto = callee_p;
                                    nf.callee = ca;
                                    nf.regs = new_regs;
                                    nf.reg_mark = rmark;
                                    nf.pc = 0;
                                    nf.param_mask = bound_mask;
                                    nf.reg_count = callee_p->max_regs;
                                    nf.ret_reg = 0;
                                    nf.scope_depth = pre_scope;
                                    nf.ref_count = ref_cnt;
                                    nf.ref_base = ref_base;
                                    nf.ent = _w.state.current;
                                    nf.is_clean = true;
                                    _vm.frames.push_back(std::move(nf));
                                    sync_frame();
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_EXCALL) : {
                                const uint_16 a = bc_get_a(ins);
                                const uint_8 f = bc_get_f(ins);
                                const variant& kc = consts[bc_get_bx(ins)];
                                const uint_64 cur_ver = _w.m_ext_ver ? *_w.m_ext_ver : 0;
                                vm_ic_ext& ic = _vm.ic->ic_ext[vm_ic_slot(proto, pc - 1)];
                                native_func handler =
                                    (cur_ver && proto->uid && ic.proto_id == proto->uid &&
                                     ic.pc == pc - 1 && ic.ver == cur_ver)
                                        ? ic.fn
                                        : vm_find_ext_ic_slow(
                                              _w, ic, proto, pc - 1, cur_ver,
                                              (f & 0x80u) ? kc.to<varvec>()[0].to<std::string>()
                                                          : kc.to<std::string>());

                                if (!(f & 0x80u)) {
                                    const size_t argc = f;
                                    if (argc <= walker::call_arg_buf::INLINE_CAP) {
                                        variant* sbuf[walker::call_arg_buf::INLINE_CAP];
                                        for (size_t i = 0; i < argc; ++i) sbuf[i] = &R[a + 1 + i];
                                        fwrap_native fw(argc ? sbuf : nullptr, argc, &R[a],
                                                        &_w.state.current->m_store, &_w);
                                        handler(fw);
                                        if (!fw.returned() && !R[a].null()) R[a] = variant();
                                    } else {
                                        vm_excall_many(_w, handler, R, a, argc);
                                    }
                                } else {
                                    _vm.frames.back().pc = pc;
                                    vm_op_excall_meta(_w, _vm, proto, pc - 1, handler, kc, R, a);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_ECONST) : {
                                const uint_64 cur_ver = _w.m_def_ver ? *_w.m_def_ver : 0;
                                vm_ic_def& ic = _vm.ic->ic_def[vm_ic_slot(proto, pc - 1)];
                                if (cur_ver && proto->uid && ic.proto_id == proto->uid &&
                                    ic.pc == pc - 1 && ic.ver == cur_ver) {
                                    vm_copy_fast(R[bc_get_a(ins)], *ic.val);
                                } else {
                                    R[bc_get_a(ins)] = vm_op_econst_slow(
                                        _w, ic, proto, pc - 1, cur_ver,
                                        consts[bc_get_bx(ins)].to<std::string>());
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_DOT_GET) : {
                                _vm.frames.back().pc = pc;
                                vm_op_dot_get(_w, _vm, proto, pc - 1, R[bc_get_a(ins)],
                                              consts[bc_get_bx(ins)].to<varvec>());
                            }
                            VM_NEXT();

                            VM_OP(BC_NCALL) : {
                                int st = vm_op_ncall_dispatch(_w, _vm, proto, pc, R, bc_get_a(ins),
                                                              bc_get_f(ins), consts[bc_get_bx(ins)],
                                                              slow_step);
                                if (st < 0) return variant();
                                if (st == 2) sync_frame();
                            }
                            VM_NEXT();

                            VM_OP(BC_ICALL) : {
                                const uint_16 a = bc_get_a(ins);
                                _vm.frames.back().pc = pc;
                                R[a] = vm_op_icall(_w, _vm, _vm.frames.back(),
                                                   consts[bc_get_bx(ins)].to<varvec>(),
                                                   std::move(R[a]), R + a + 1, bc_get_f(ins) != 0);
                            }
                            VM_NEXT();

                            VM_OP(BC_IMPORT) : {
                                _vm.frames.back().pc = pc;
                                variant* slot_out =
                                    (bc_get_f(ins) == 1) ? &R[bc_get_a(ins)] : nullptr;
                                vm_op_import_link(_w, consts[bc_get_bx(ins)].to<varvec>(), false,
                                                  slot_out);
                                if (_w.m_interrupted.load(std::memory_order_relaxed))
                                    return variant();
                            }
                            VM_NEXT();

                            VM_OP(BC_LINK) : {
                                _vm.frames.back().pc = pc;
                                variant* slot_out =
                                    (bc_get_f(ins) == 1) ? &R[bc_get_a(ins)] : nullptr;
                                vm_op_import_link(_w, consts[bc_get_bx(ins)].to<varvec>(), true,
                                                  slot_out);
                                if (_w.m_interrupted.load(std::memory_order_relaxed))
                                    return variant();
                            }
                            VM_NEXT();

                            VM_OP(BC_ENV)
                                : R[bc_get_a(ins)] =
                                      vm_op_env(_w, R + bc_get_b(ins), bc_get_c(ins));
                            VM_NEXT();

                            VM_OP(BC_THROW) : throw script_exception{error_type::RuntimeError,
                                                                     cov_string(R[bc_get_a(ins)])};

                            VM_OP(BC_HERE) : R[bc_get_a(ins)] = consts[bc_get_bx(ins)];
                            VM_NEXT();

                            VM_OP(BC_TRAP) : {
                                const uint_8 f = bc_get_f(ins);
                                if (f == 2) {
                                    if (!_w.m_hook.load(std::memory_order_relaxed))
                                        pc = static_cast<uint_32>(static_cast<int_64>(pc) +
                                                                  bc_get_sbx(ins));
                                } else if (_w.m_hook.load(std::memory_order_relaxed)) {
                                    if (!vm_op_trap_fire(_w, _vm, consts[bc_get_bx(ins)],
                                                         R[bc_get_a(ins)], f, pc))
                                        return variant();
                                    slow_step =
                                        debug_on ||
                                        (_w.m_hook_interval.load(std::memory_order_relaxed) != 0);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_EVAL) : {
                                _vm.frames.back().pc = pc;
                                R[bc_get_a(ins)] =
                                    vm_op_eval(_w, R + bc_get_b(ins), bc_get_c(ins));
                            }
                            VM_NEXT();

                            VM_OP(BC_YIELD) : {
                                variant yr = vm_op_yield(_w, R + bc_get_b(ins), bc_get_c(ins));
                                if (_w.m_interrupted.load(std::memory_order_relaxed))
                                    return variant();
                                R[bc_get_a(ins)] = std::move(yr);
                            }
                            VM_NEXT();

                            VM_OP(BC_ADDI) : {
                                variant& dst = R[bc_get_a(ins)];
                                const variant& va = R[bc_get_b(ins)];
                                const int_64 ib =
                                    static_cast<int_64>(static_cast<int_16>(bc_get_c(ins)));
                                if (va.is<int_64>()) {
                                    int_64 ia = va.to<int_64>();
                                    if (ovf && ((ib > 0 && ia > max_int_64 - ib) ||
                                                (ib < 0 && ia < min_int_64 - ib)))
                                        vm_throw_err(error_type::OverflowError,
                                                     bc_get_f(ins) == 0
                                                         ? "Integer addition overflow"
                                                         : "Integer subtraction overflow");
                                    vm_set_int(dst, vm_wrap_add(ia, ib));
                                } else {
                                    if (bc_get_f(ins) == 0) vm_add_slow(dst, va, variant(ib));
                                    else vm_sub_slow(dst, va, variant(-ib));
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_JMP_CMP) : {
                                const variant& va = R[bc_get_a(ins)];
                                const variant& vb = R[bc_get_b(ins)];
                                const uint_8 f = bc_get_f(ins);
                                bool res = false;
                                if (va.is<int_64>() && vb.is<int_64>()) {
                                    const int_64 ia = va.to<int_64>(), ib = vb.to<int_64>();
                                    switch (f & 7u) {
                                    case 0: res = (ia == ib); break;
                                    case 1: res = (ia != ib); break;
                                    case 2: res = (ia < ib); break;
                                    case 3: res = (ia > ib); break;
                                    case 4: res = (ia <= ib); break;
                                    case 5: res = (ia >= ib); break;
                                    default: res = (ia == ib); break;
                                    }
                                } else {
                                    res = vm_cmp_slow(va, vb, f & 7u);
                                }
                                if (res != ((f & 8u) != 0)) {
                                    int_32 sbx = static_cast<int_16>(bc_get_c(ins));
                                    if (sbx < 0) {
                                        if (slow_step ? !_w.checkpoint()
                                                      : _w.m_interrupted.load(
                                                            std::memory_order_relaxed))
                                            return variant();
                                    }
                                    pc = static_cast<uint_32>(static_cast<int_64>(pc) + sbx);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_JMP_CMPI) : {
                                const variant& va = R[bc_get_a(ins)];
                                const int_64 ib =
                                    static_cast<int_64>(static_cast<int_16>(bc_get_b(ins)));
                                const uint_8 f = bc_get_f(ins);
                                bool res = false;
                                if (va.is<int_64>()) {
                                    const int_64 ia = va.to<int_64>();
                                    switch (f & 7u) {
                                    case 0: res = (ia == ib); break;
                                    case 1: res = (ia != ib); break;
                                    case 2: res = (ia < ib); break;
                                    case 3: res = (ia > ib); break;
                                    case 4: res = (ia <= ib); break;
                                    case 5: res = (ia >= ib); break;
                                    default: res = (ia == ib); break;
                                    }
                                } else {
                                    res = vm_cmp_slow(va, variant(ib), f & 7u);
                                }
                                if (res != ((f & 8u) != 0)) {
                                    int_32 sbx = static_cast<int_16>(bc_get_c(ins));
                                    if (sbx < 0) {
                                        if (slow_step ? !_w.checkpoint()
                                                      : _w.m_interrupted.load(
                                                            std::memory_order_relaxed))
                                            return variant();
                                    }
                                    pc = static_cast<uint_32>(static_cast<int_64>(pc) + sbx);
                                }
                            }
                            VM_NEXT();

                            VM_OP(BC_GET_REF) : {
                                variant* p =
                                    vm_frame_slot_ptr(_vm, _vm.frames.back(), bc_get_b(ins));
                                variant& dst = R[bc_get_a(ins)];
                                vm_copy_fast(dst, *p);
                                if (dst.is<anyptr>()) bind_owner(dst, _w.state.current);
                            }
                            VM_NEXT();

                            VM_OP(BC_SET_REF) : {
                                variant* p =
                                    vm_frame_slot_ptr(_vm, _vm.frames.back(), bc_get_b(ins));
                                vm_copy_fast(*p, R[bc_get_a(ins)]);
                                if (p->is<anyptr>()) bind_owner(*p, _w.state.current);
                            }
                            VM_NEXT();

                            VM_OP(BC_ASS_REF) : {
                                const uint_16 a = bc_get_a(ins);
                                const uint_8 f = bc_get_f(ins);
                                variant* p =
                                    vm_frame_slot_ptr(_vm, _vm.frames.back(), bc_get_b(ins));
                                vm_apply_ass_slot(p, static_cast<bc_ass_op>(f & 0x3Fu), R[a], ovf);
                                if ((f & 0x40u) == 0) vm_copy_fast(R[a], *p);
                            }
                            VM_NEXT();

                            VM_OP(BC_INC_REF) : {
                                const uint_8 f = bc_get_f(ins);
                                variant* p =
                                    vm_frame_slot_ptr(_vm, _vm.frames.back(), bc_get_b(ins));
                                vm_inc_dec_slot(p, R[bc_get_a(ins)], (f & 1u) != 0, (f & 2u) != 0,
                                                ovf);
                            }
                            VM_NEXT();

                            VM_OP(BC_UNPACK) : vm_throw_err(error_type::TypeError,
                                                            "spread [] is not a value");

                            VM_OP(BC_RET) : {
                                const bool has_val = (bc_get_b(ins) != 0);
                                const uint_16 ret_src = bc_get_a(ins);
                                const vm_frame finished = _vm.frames.back();
                                _vm.frames.pop_back();
                                if (finished.ref_count > 0) _vm.ref_ptrs.resize(finished.ref_base);
                                if (!finished.is_clean) {
                                    while (_w.state.frames->size() > finished.scope_depth)
                                        _w.state.pop_frame();
                                    vm_trim_aux(_vm, finished.scope_depth);
                                    _w.state.current = _w.state.frames->empty()
                                                           ? _w.state.root
                                                           : _w.state.frames->back().ent;
                                }
                                if (!_vm.iters.empty()) vm_trim_iters(_vm, _vm.frames.size());

                                if (_vm.frames.size() == _base_frame) {
                                    variant ret = has_val ? std::move(R[ret_src]) : variant();
                                    if (finished.is_clean && finished.proto &&
                                        (finished.proto->flags & BCF_HAS_HANDLES))
                                        vm_clear_frame_handles(finished);
                                    _vm.regs.rewind(finished.reg_mark);
                                    return ret;
                                }
                                variant* src_p = has_val ? &R[ret_src] : nullptr;
                                sync_frame();
                                if (src_p) vm_move_fast(R[_vm.frames.back().ret_reg], std::move(*src_p));
                                else R[_vm.frames.back().ret_reg] = variant();
                                if (finished.is_clean && finished.proto &&
                                    (finished.proto->flags & BCF_HAS_HANDLES))
                                    vm_clear_frame_handles(finished);
                                _vm.regs.rewind(finished.reg_mark);
                            }
                            VM_NEXT();

#if !VM_COMPUTED_GOTO
                        default:
                            throw script_exception{error_type::RuntimeError,
                                                   std::string("Unsupported VM opcode: ") +
                                                       bc_op_name(bc_get_op(ins))};
                        }
                    }
#else
                            }
#endif
                    return variant();
                }
                catch (const script_exception& _e) {
                    _vm.frames.back().pc = pc;
                    if (!vm_dispatch_exception(_w, _vm, _base_frame, error_type_name(_e.type),
                                               _e.info))
                        throw;
                    sync_frame();
                }
                catch (const std::bad_alloc&) {
                    _vm.frames.back().pc = pc;
                    if (!vm_dispatch_exception(_w, _vm, _base_frame,
                                               error_type_name(error_type::MemoryError),
                                               "out of memory"))
                        throw;
                    sync_frame();
                }
                catch (const std::length_error& _e) {
                    _vm.frames.back().pc = pc;
                    if (!vm_dispatch_exception(_w, _vm, _base_frame,
                                               error_type_name(error_type::MemoryError),
                                               _e.what()))
                        throw;
                    sync_frame();
                }
                catch (const std::exception& _e) {
                    _vm.frames.back().pc = pc;
                    if (!vm_dispatch_exception(_w, _vm, _base_frame, "NativeError", _e.what()))
                        throw;
                    sync_frame();
                }
                catch (...) {
                    _vm.frames.back().pc = pc;
                    if (!vm_dispatch_exception(_w, _vm, _base_frame, "NativeError",
                                               "unknown native error"))
                        throw;
                    sync_frame();
                }
            }
            return variant();
        }

    }

#undef VM_COMPUTED_GOTO
#undef VM_OP
#undef VM_OP_CAT
#undef VM_OP_CAT2
#undef VM_NEXT
    int vm_find_in_vm_chain(vm_state* _vm, int_32 _from_vm, const std::string& _name,
                            variant*& _out, int_32& _home) {
        if (!_vm || _vm->frames.empty()) return -1;
        int_32 fi = _from_vm < 0 ? static_cast<int_32>(_vm->frames.size()) - 1 : _from_vm;
        if (fi < 0 || static_cast<size_t>(fi) >= _vm->frames.size()) return -1;
        // Skip transient eval_arg module frames that share their caller's walker scope_depth
        while (_from_vm < 0 && fi > 0 && !_vm->frames[fi].is_clean && !_vm->frames[fi].callee &&
               _vm->frames[fi].scope_depth == _vm->frames[fi - 1].scope_depth)
            --fi;
        if (!_vm->frames[fi].is_clean || !_vm->frames[fi].proto) return -1;
        bool use_home_pc = false;
        uint_32 lookup_pc = 0;
        if (_from_vm >= 0) {
            for (size_t ci = _vm->frames.size(); ci > static_cast<size_t>(_from_vm) + 1; --ci) {
                const vm_frame& cf = _vm->frames[ci - 1];
                if (cf.callee && cf.callee->home_vm == _from_vm) {
                    lookup_pc = cf.callee->home_pc;
                    use_home_pc = true;
                    break;
                }
            }
        }
        while (fi >= 0) {
            const vm_frame& f = _vm->frames[fi];
            if (!f.is_clean || !f.proto) break;
            const uint_32 qpc = use_home_pc ? lookup_pc : (f.pc > 0 ? f.pc - 1 : 0);
            int_32 slot = f.proto->find_local_at(_name, qpc);
            if (slot >= 0 && static_cast<uint_16>(slot) < f.reg_count) {
                _out = vm_frame_slot_ptr(*_vm, f, static_cast<uint_16>(slot));
                return 1;
            }
            if (f.callee && f.callee->home_vm >= 0) {
                if (f.callee->home_vm >= fi)
                    throw script_exception{error_type::RuntimeError,
                                           "frame home out of order: " + _name};
                lookup_pc = f.callee->home_pc;
                use_home_pc = true;
                fi = f.callee->home_vm;
                continue;
            }
            _home = f.callee ? f.callee->home : -1;
            return 0;
        }
        _home = -1;
        return 0;
    }

    int vm_find_top_clean_local(vm_state* _vm, const std::string& _name, variant*& _out,
                                int_32& _home) {
        return vm_find_in_vm_chain(_vm, -1, _name, _out, _home);
    }

    int_32 vm_act_parent(vm_state* _vm, int_32 _from) {
        if (!_vm || _vm->frames.empty()) return -1;
        int_32 fi = (_from <= -2) ? -(_from + 2) : static_cast<int_32>(_vm->frames.size()) - 1;
        if (_from == -1) {
            // Skip transient eval/eval_arg and module top-level frames to reach the enclosing activation
            while (fi >= 0 && !_vm->frames[fi].callee) --fi;
            if (fi < 0)
                throw script_exception{error_type::NavError,
                                       std::string("^ exceeds activation depth")};
        }
        if (fi < 0 || static_cast<size_t>(fi) >= _vm->frames.size())
            throw script_exception{error_type::NavError, std::string("^ exceeds activation depth")};
        const vm_frame& f = _vm->frames[fi];
        if (f.callee && f.callee->home_vm >= 0) {
            if (f.callee->home_vm >= fi)
                throw script_exception{error_type::NavError,
                                       std::string("^ exceeds activation depth")};
            return -(f.callee->home_vm + 2);
        }
        throw script_exception{error_type::NavError, std::string("^ exceeds activation depth")};
    }

    bool vm_has_active_clean_frame(vm_state* _vm, const impl_import* _ent) {
        if (!_vm || _vm->frames.empty()) return false;
        size_t fi = _vm->frames.size() - 1;
        while (fi > 0 && !_vm->frames[fi].is_clean && !_vm->frames[fi].callee &&
               _vm->frames[fi].scope_depth == _vm->frames[fi - 1].scope_depth)
            --fi;
        const vm_frame& f = _vm->frames[fi];
        return f.is_clean && f.ent == _ent;
    }

    int vm_find_clean_local_at_scope(vm_state* _vm, size_t _scope_depth, const std::string& _name,
                                     variant*& _out, int_32& _home) {
        if (!_vm || _vm->frames.empty()) return -1;
        for (size_t i = _vm->frames.size(); i > 0; --i) {
            const vm_frame& f = _vm->frames[i - 1];
            if (!f.is_clean || !f.proto) continue;
            if (f.scope_depth != _scope_depth) continue;
            return vm_find_in_vm_chain(_vm, static_cast<int_32>(i - 1), _name, _out, _home);
        }
        return -1;
    }

    ALX_NOINL variant* vm_reg_stack::alloc_slow(uint_32 _n) {
        if (pages.empty()) {
            uint_32 cap = _n > VM_REG_PAGE_SLOTS ? _n : VM_REG_PAGE_SLOTS;
            vm_reg_page p;
            p.data.reset(new variant[cap]);
            p.cap = cap;
            pages.push_back(std::move(p));
            active_page = 0;
            variant* base = pages[0].data.get();
            cur_ptr = base + _n;
            cur_end = base + cap;
            return base;
        }
        uint_32 next = active_page + 1;
        if (next < pages.size() && pages[next].cap >= _n) {
            active_page = next;
            variant* base = pages[next].data.get();
            cur_ptr = base + _n;
            cur_end = base + pages[next].cap;
            return base;
        }
        uint_32 cap = _n > VM_REG_PAGE_SLOTS ? _n : VM_REG_PAGE_SLOTS;
        vm_reg_page p;
        p.data.reset(new variant[cap]);
        p.cap = cap;
        if (next < pages.size()) {
            pages.insert(pages.begin() + next, std::move(p));
        } else {
            pages.push_back(std::move(p));
        }
        active_page = next;
        variant* base = pages[next].data.get();
        cur_ptr = base + _n;
        cur_end = base + cap;
        return base;
    }

    ALX_NOINL void vm_reg_stack::rewind_slow(vm_reg_mark _m) {
        if (pages.empty()) return;
        if (_m.page < pages.size()) {
            active_page = _m.page;
            variant* base = pages[_m.page].data.get();
            cur_ptr = _m.ptr ? _m.ptr : base;
            cur_end = base + pages[_m.page].cap;
        }
        const size_t keep = static_cast<size_t>(active_page) + 1 + VM_REG_KEEP_SPARE;
        while (pages.size() > keep && pages.back().pin == 0) pages.pop_back();
    }

    ALX_NOINL void vm_reg_stack::trim_idle() {
        if (pages.empty()) return;
        active_page = 0;
        while (pages.size() > 1 && pages.back().pin == 0) pages.pop_back();
        for (size_t pi = 0; pi < pages.size(); ++pi) {
            variant* d = pages[pi].data.get();
            for (uint_32 i = 0; i < pages[pi].cap; ++i) {
                if (!d[i].null()) d[i] = variant();
            }
        }
        variant* base = pages[0].data.get();
        cur_ptr = base;
        cur_end = base + pages[0].cap;
    }

    void vm_destroy_state(vm_state* _s) { delete _s; }

    void vm_clear_ic(vm_state* _s) {
        if (_s) _s->clear_ic();
    }

    variant vm_exec(walker& _w, const bc_module& _mod, vm_state& _vm) {
        if (_mod.empty()) return variant();
        const bc_proto* proto = &_mod.protos[0];

        vm_exec_guard guard(_w, _vm);
        const size_t base_frame = _vm.frames.size();
        vm_reg_mark rmark = _vm.regs.mark();
        variant* regs = _vm.regs.alloc(proto->max_regs);

        vm_frame f;
        f.mod = &_mod;
        f.proto = proto;
        f.regs = regs;
        f.reg_mark = rmark;
        f.pc = 0;
        f.reg_count = proto->max_regs;
        f.ret_reg = 0;
        f.scope_depth = static_cast<uint_16>(_w.state.frames->size());
        f.ref_base = static_cast<uint_32>(_vm.ref_ptrs.size());
        f.ent = _w.state.current;
        _vm.frames.push_back(std::move(f));

        variant ret = vm_run_loop(_w, _vm, base_frame);
        guard.committed = true;
        return ret;
    }

    variant vm_exec(walker& _w, const bc_module& _mod) {
        if (!_w.m_vm) _w.m_vm = new vm_state();
        return vm_exec(_w, _mod, *_w.m_vm);
    }

    static variant vm_call_def_impl(walker& _w, impl_import* _ent, const call_able* _ca,
                                    const std::string& _func_name, variant* _args, size_t _argc,
                                    const varmap* _spread_map, bool _has_vec_spread,
                                    variant* const* _arg_refs = nullptr) {
        if (!_w.m_vm) _w.m_vm = new vm_state();
        vm_state& vm = *_w.m_vm;
        vm_exec_guard guard(_w, vm);
        const size_t base_frame = vm.frames.size();
        const uint_16 pre_scope = static_cast<uint_16>(_w.state.frames->size());
        const bc_proto* callee_p = _ca->m_proto;
        if (_w.m_cfg.max_stack > 0 && vm.frames.size() >= _w.m_cfg.max_stack)
            throw script_exception{error_type::StackError, std::string("stack overflow")};

        vm_reg_mark rmark = vm.regs.mark();
        variant* regs = vm.regs.alloc(callee_p->max_regs);
        const uint_32 ref_base = static_cast<uint_32>(vm.ref_ptrs.size());
        uint_16 ref_cnt = 0;
        variant** dst_ref_ptrs = nullptr;
        if (callee_p->flags & BCF_HAS_REF) {
            ref_cnt = static_cast<uint_16>(callee_p->params.size());
            vm.ref_ptrs.resize(ref_base + ref_cnt, nullptr);
            dst_ref_ptrs = vm.ref_ptrs.data() + ref_base;
        }

        impl_import* saved_ent = _w.state.current;
        uint_64 bound_mask = vm_bind_clean_params(callee_p, _func_name, false, regs, _args, _argc,
                                                  _ent, _spread_map, _has_vec_spread, _arg_refs,
                                                  dst_ref_ptrs);
        _w.state.current = _ent;

        vm_frame nf;
        nf.mod = _ca->m_mod;
        nf.proto = callee_p;
        nf.callee = _ca;
        nf.regs = regs;
        nf.reg_mark = rmark;
        nf.pc = 0;
        nf.param_mask = bound_mask;
        nf.reg_count = callee_p->max_regs;
        nf.ret_reg = 0;
        nf.scope_depth = pre_scope;
        nf.ref_count = ref_cnt;
        nf.ref_base = ref_base;
        nf.ent = _ent;
        nf.is_clean = true;
        vm.frames.push_back(std::move(nf));

        variant ret = vm_run_loop(_w, vm, base_frame);
        _w.state.current = saved_ent;
        guard.committed = true;
        return ret;
    }

    variant vm_call_def(walker& _w, impl_import* _ent, const call_able* _ca,
                        const std::string& _func_name, variant* _args, size_t _argc) {
        return vm_call_def_impl(_w, _ent, _ca, _func_name, _args, _argc, nullptr, false);
    }

    variant vm_call_def(walker& _w, impl_import* _ent, const call_able* _ca,
                        const std::string& _func_name, walker::call_arg_buf& _args) {
        std::vector<variant> vals;
        std::vector<variant*> refs;
        vals.reserve(_args.size());
        refs.reserve(_args.size());
        const varmap* spread_map = nullptr;
        bool has_vec_spread = false;
        for (size_t i = 0; i < _args.size(); ++i) {
            walker::call_arg& a = _args.data()[i];
            if (a.kind == walker::call_arg::V_UNPACK) {
                if (a.val.is<varvec>()) {
                    has_vec_spread = true;
                    const auto& vec = a.val.to<varvec>();
                    for (size_t j = 0; j < vec.size(); ++j) {
                        vals.push_back(vec[j]);
                        refs.push_back(nullptr);
                    }
                } else if (a.val.is<varlst>()) {
                    has_vec_spread = true;
                    const auto& lst = a.val.to<varlst>();
                    for (const auto& e : lst) {
                        vals.push_back(e);
                        refs.push_back(nullptr);
                    }
                } else if (a.val.is<varmap>()) {
                    spread_map = &a.val.to<varmap>();
                } else {
                    throw script_exception{error_type::TypeError,
                                           std::string("spread []: expected vec, lst, or map")};
                }
            } else if (a.kind == walker::call_arg::V_NAME) {
                variant* p = _w.state.var_ptr(*a.name);
                if (!p)
                    throw script_exception{error_type::NameError,
                                           std::string("Undefined: ") + *a.name};
                vals.emplace_back();
                refs.push_back(p);
            } else if (a.kind == walker::call_arg::V_REF) {
                vals.emplace_back();
                refs.push_back(a.ref);
            } else {
                vals.push_back(std::move(a.val));
                refs.push_back(nullptr);
            }
        }
        return vm_call_def_impl(_w, _ent, _ca, _func_name,
                                vals.empty() ? nullptr : vals.data(), vals.size(), spread_map,
                                has_vec_spread, refs.empty() ? nullptr : refs.data());
    }

}
}
