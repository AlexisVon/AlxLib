/*****************************************************************/ /**
 * \file   ascript_emit.cpp
 * \brief  AST to 64-bit bytecode emitter implementation
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#include "ascript_emit.h"
#include "ascript_opt.h"
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace alx {
    namespace script {

        namespace {

            struct loop_ctx {
                bool is_switch = false;
                uint_16 body_scope_depth = 0;
                std::vector<uint_32> break_patches;
                std::vector<uint_32> continue_patches;
            };

            // Single-pass static local-slot counter for def bodies (all defs run on clean register frames)
            struct def_local_counter {
                std::vector<std::unordered_set<std::string>> scopes;
                size_t total_locals = 0;
                static constexpr size_t MAX_CLEAN_LOCALS = 4096;

                bool declare_local(const std::string& _name, std::string& _err) {
                    if (scopes.back().count(_name) != 0) return true; // same-block collision emits runtime NameError
                    if (total_locals >= MAX_CLEAN_LOCALS) {
                        _err = "function exceeds 4096 local variable limit";
                        return false;
                    }
                    scopes.back().insert(_name);
                    ++total_locals;
                    return true;
                }

                bool scan_variant(const variant& _v, std::string& _err) {
                    if (!_v.is_vec()) return true;
                    const varvec& n = _v.to<varvec>();
                    if (n.empty() || !n[0].is<OPTYPE>()) return true;
                    return scan_node(n, _err);
                }

                bool scan_body_inline(const varvec& _body, std::string& _err) {
                    if (!_body.empty() && _body[0].is<OPTYPE>() &&
                        static_cast<op_enum>(_body[0].to<OPTYPE>()) == O_BLOCK) {
                        for (size_t i = 1; i < _body.size(); ++i) {
                            if (!scan_variant(_body[i], _err)) return false;
                        }
                        return true;
                    }
                    return scan_node(_body, _err);
                }

                bool scan_node(const varvec& _n, std::string& _err) {
                    op_enum op = static_cast<op_enum>(_n[0].to<OPTYPE>());
                    switch (op) {
                    case O_DEF: {
                        if (_n.size() >= 2 && _n[1].is<std::string>() &&
                            !_n[1].to<std::string>().empty()) {
                            return declare_local(_n[1].to<std::string>(), _err);
                        }
                        return true;
                    }

                    case O_IMPORT:
                    case O_LINK: {
                        if (_n.size() >= 3 && _n[2].is<std::string>() &&
                            !_n[2].to<std::string>().empty()) {
                            return declare_local(_n[2].to<std::string>(), _err);
                        }
                        return true;
                    }

                    case O_FOREACH: {
                        if (!scan_variant(_n[2], _err)) return false;
                        scopes.emplace_back();
                        const varvec& target = _n[1].to<varvec>();
                        bool ok = true;
                        if (target.size() >= 2 && target[0].is<OPTYPE>() &&
                            static_cast<op_enum>(target[0].to<OPTYPE>()) == O_VAR) {
                            if (target[1].is<std::string>())
                                ok = declare_local(target[1].to<std::string>(), _err);
                        }
                        if (ok && _n.size() > 3 && _n[3].is_vec())
                            ok = scan_body_inline(_n[3].to<varvec>(), _err);
                        scopes.pop_back();
                        return ok;
                    }

                    case O_TRY: {
                        if (!scan_variant(_n[1], _err)) return false;
                        const varvec& catch_node = _n[2].to<varvec>();
                        const std::string& catch_name = catch_node[1].to<std::string>();
                        scopes.emplace_back();
                        bool ok = true;
                        if (!catch_name.empty()) ok = declare_local(catch_name, _err);
                        if (ok) ok = scan_variant(catch_node[2], _err);
                        scopes.pop_back();
                        return ok;
                    }

                    case O_BLOCK: {
                        scopes.emplace_back();
                        for (size_t i = 1; i < _n.size(); ++i) {
                            if (!scan_variant(_n[i], _err)) {
                                scopes.pop_back();
                                return false;
                            }
                        }
                        scopes.pop_back();
                        return true;
                    }

                    case O_WHILE: {
                        scopes.emplace_back();
                        bool ok = scan_variant(_n[1], _err) &&
                                  (_n[2].is_vec() ? scan_body_inline(_n[2].to<varvec>(), _err)
                                                  : true);
                        scopes.pop_back();
                        return ok;
                    }

                    case O_FOR: {
                        scopes.emplace_back();
                        bool ok = true;
                        if (_n.size() > 1 && !_n[1].null()) ok = scan_variant(_n[1], _err);
                        if (ok && _n.size() > 2 && !_n[2].null()) ok = scan_variant(_n[2], _err);
                        if (ok && _n.size() > 4 && _n[4].is_vec())
                            ok = scan_body_inline(_n[4].to<varvec>(), _err);
                        if (ok && _n.size() > 3 && !_n[3].null()) ok = scan_variant(_n[3], _err);
                        scopes.pop_back();
                        return ok;
                    }

                    case O_VAR: {
                        for (size_t i = 1; i < _n.size(); i += 2) {
                            if (i + 1 < _n.size() && !scan_variant(_n[i + 1], _err)) return false;
                            if (_n[i].is<std::string>() &&
                                !declare_local(_n[i].to<std::string>(), _err))
                                return false;
                        }
                        return true;
                    }

                    default:
                        for (size_t i = 1; i < _n.size(); ++i) {
                            if (!scan_variant(_n[i], _err)) return false;
                        }
                        return true;
                    }
                }

                bool count_def(const std::vector<std::string>& _params, const varmap* _defmap,
                               const varvec& _body, std::string& _err) {
                    if (_params.size() > 64) {
                        _err = "function exceeds 64 parameter limit";
                        return false;
                    }
                    scopes.clear();
                    total_locals = _params.size();
                    scopes.emplace_back();
                    for (size_t i = 0; i < _params.size(); ++i) scopes.back().insert(_params[i]);
                    if (_defmap) {
                        for (size_t i = 0; i < _params.size(); ++i) {
                            if (const variant* dp = _defmap->peek(_params[i])) {
                                if (!scan_variant(*dp, _err)) return false;
                            }
                        }
                    }
                    return scan_body_inline(_body, _err);
                }
            };

            // Static escape analyzer for lifting non-escaping top-level loop/block scopes to regs
            struct top_scope_lifter {
                std::vector<std::unordered_set<std::string>> scopes;
                std::unordered_set<std::string> lifted_names;
                size_t total_locals = 0;
                bool in_try = false;
                static constexpr size_t MAX_LIFT_LOCALS = 256;

                bool declare(const std::string& _name) {
                    if (scopes.back().count(_name) != 0) return false;
                    if (total_locals >= MAX_LIFT_LOCALS) return false;
                    scopes.back().insert(_name);
                    lifted_names.insert(_name);
                    ++total_locals;
                    return true;
                }

                bool collect_variant(const variant& _v) {
                    if (!_v.is_vec()) return true;
                    const varvec& n = _v.to<varvec>();
                    if (n.empty() || !n[0].is<OPTYPE>()) return true;
                    return collect_node(n);
                }

                bool collect_body_inline(const varvec& _body) {
                    if (!_body.empty() && _body[0].is<OPTYPE>() &&
                        static_cast<op_enum>(_body[0].to<OPTYPE>()) == O_BLOCK) {
                        for (size_t i = 1; i < _body.size(); ++i) {
                            if (!collect_variant(_body[i])) return false;
                        }
                        return true;
                    }
                    return collect_node(_body);
                }

                bool collect_node(const varvec& _n) {
                    op_enum op = static_cast<op_enum>(_n[0].to<OPTYPE>());
                    switch (op) {
                    case O_DEF:
                    case O_EVAL:
                    case O_ILOAD:
                    case O_IMPORT:
                    case O_LINK:
                    case O_TRY:
                    case O_CATCH:
                    case O_TRAP:
                    case O_YIELD:
                    case O_ICALL:
                        return false;

                    case O_FOREACH: {
                        if (in_try) return false;
                        if (!collect_variant(_n[2])) return false;
                        scopes.emplace_back();
                        const varvec& target = _n[1].to<varvec>();
                        bool ok = true;
                        if (target.size() >= 2 && target[0].is<OPTYPE>() &&
                            static_cast<op_enum>(target[0].to<OPTYPE>()) == O_VAR) {
                            if (!target[1].is<std::string>() ||
                                !declare(target[1].to<std::string>()))
                                ok = false;
                        }
                        if (ok && _n.size() > 3 && _n[3].is_vec())
                            ok = collect_body_inline(_n[3].to<varvec>());
                        scopes.pop_back();
                        return ok;
                    }

                    case O_BLOCK: {
                        scopes.emplace_back();
                        bool ok = true;
                        for (size_t i = 1; i < _n.size(); ++i) {
                            if (!collect_variant(_n[i])) {
                                ok = false;
                                break;
                            }
                        }
                        scopes.pop_back();
                        return ok;
                    }

                    case O_WHILE: {
                        scopes.emplace_back();
                        bool ok = collect_variant(_n[1]) &&
                                  (_n[2].is_vec() ? collect_body_inline(_n[2].to<varvec>()) : true);
                        scopes.pop_back();
                        return ok;
                    }

                    case O_FOR: {
                        scopes.emplace_back();
                        bool ok = true;
                        if (_n.size() > 1 && !_n[1].null()) ok = collect_variant(_n[1]);
                        if (ok && _n.size() > 2 && !_n[2].null()) ok = collect_variant(_n[2]);
                        if (ok && _n.size() > 4 && _n[4].is_vec())
                            ok = collect_body_inline(_n[4].to<varvec>());
                        if (ok && _n.size() > 3 && !_n[3].null()) ok = collect_variant(_n[3]);
                        scopes.pop_back();
                        return ok;
                    }

                    case O_VAR: {
                        for (size_t i = 1; i < _n.size(); i += 2) {
                            if (i + 1 < _n.size() && !collect_variant(_n[i + 1])) return false;
                            if (!_n[i].is<std::string>() || !declare(_n[i].to<std::string>()))
                                return false;
                        }
                        return true;
                    }

                    default:
                        for (size_t i = 1; i < _n.size(); ++i) {
                            if (!collect_variant(_n[i])) return false;
                        }
                        return true;
                    }
                }

                bool refs_lifted(const variant& _v) const {
                    if (_v.is<std::string>()) return lifted_names.count(_v.to<std::string>()) != 0;
                    if (!_v.is_vec()) return false;
                    const varvec& n = _v.to<varvec>();
                    for (size_t i = 0; i < n.size(); ++i) {
                        if (refs_lifted(n[i])) return true;
                    }
                    return false;
                }

                static bool is_simple_lhs(const varvec& _lhs, const variant*& _idx_out) {
                    if (_lhs.size() == 2 && _lhs[0].is<OPTYPE>() &&
                        static_cast<op_enum>(_lhs[0].to<OPTYPE>()) == O_LOAD &&
                        _lhs[1].is<std::string>()) {
                        _idx_out = nullptr;
                        return true;
                    }
                    if (_lhs.size() == 3 && _lhs[0].is<OPTYPE>() &&
                        static_cast<op_enum>(_lhs[0].to<OPTYPE>()) == O_INDEX && _lhs[1].is_vec()) {
                        const varvec& base = _lhs[1].to<varvec>();
                        if (base.size() == 2 && base[0].is<OPTYPE>() &&
                            static_cast<op_enum>(base[0].to<OPTYPE>()) == O_LOAD &&
                            base[1].is<std::string>()) {
                            _idx_out = &_lhs[2];
                            return true;
                        }
                    }
                    return false;
                }

                bool check_no_escape_variant(const variant& _v) const {
                    if (!_v.is_vec()) return true;
                    const varvec& n = _v.to<varvec>();
                    if (n.empty() || !n[0].is<OPTYPE>()) return true;
                    return check_no_escape_node(n);
                }

                bool check_no_escape_node(const varvec& _n) const {
                    op_enum op = static_cast<op_enum>(_n[0].to<OPTYPE>());
                    switch (op) {
                    case O_DOT: {
                        // Skip all leading scope-nav prefixes (., .., /, ^, ^^, ...)
                        size_t k = 1;
                        while (k < _n.size() && _n[k].is<OPTYPE>()) ++k;
                        if (k < _n.size() && refs_lifted(_n[k])) return false;
                        // Flattened index expressions (e.g. a[i].x) are vec nodes at _n[k+1..]
                        for (size_t i = k + 1; i < _n.size(); ++i) {
                            if (_n[i].is_vec() && refs_lifted(_n[i])) return false;
                        }
                        return true;
                    }

                    case O_NCALL:
                        if (_n.size() >= 2 && refs_lifted(_n[1])) return false;
                        for (size_t i = 2; i < _n.size(); ++i) {
                            if (!check_no_escape_variant(_n[i])) return false;
                        }
                        return true;

                    case O_CALL:
                    case O_TCALL:
                        if (_n.size() >= 2 && refs_lifted(_n[1])) return false;
                        for (size_t i = 2; i < _n.size(); ++i) {
                            if (!check_no_escape_variant(_n[i])) return false;
                        }
                        return true;

                    case O_REMOVE:
                        for (size_t i = 1; i < _n.size(); ++i) {
                            if (refs_lifted(_n[i])) return false;
                        }
                        return true;

                    case O_STORE:
                    case O_ASS_ADD:
                    case O_ASS_SUB:
                    case O_ASS_MUL:
                    case O_ASS_DIV:
                    case O_ASS_MOD:
                    case O_ASS_LSHIFT:
                    case O_ASS_RSHIFT:
                    case O_ASS_BIT_AND:
                    case O_ASS_BIT_OR:
                    case O_ASS_BIT_XOR:
                    case O_PRE_INC:
                    case O_PRE_DEC:
                    case O_POST_INC:
                    case O_POST_DEC: {
                        if (_n.size() >= 2 && _n[1].is_vec()) {
                            const variant* idx = nullptr;
                            if (is_simple_lhs(_n[1].to<varvec>(), idx)) {
                                if (idx && !check_no_escape_variant(*idx)) return false;
                            } else if (refs_lifted(_n[1])) {
                                return false;
                            }
                        }
                        for (size_t i = 2; i < _n.size(); ++i) {
                            if (!check_no_escape_variant(_n[i])) return false;
                        }
                        return true;
                    }

                    default:
                        for (size_t i = 1; i < _n.size(); ++i) {
                            if (!check_no_escape_variant(_n[i])) return false;
                        }
                        return true;
                    }
                }

                bool analyze(const varvec& _node, bool _in_try) {
                    scopes.clear();
                    lifted_names.clear();
                    total_locals = 0;
                    in_try = _in_try;
                    if (!collect_node(_node)) return false;
                    if (lifted_names.empty()) return true;
                    return check_no_escape_node(_node);
                }
            };

            class proto_emitter {
            public:
                struct local_scope {
                    std::unordered_map<std::string, uint_16> map;
                    std::unordered_map<std::string, uint_16> handle_map;
                    std::vector<size_t> local_indices;
                    std::vector<uint_16> handle_slots;
                };

                struct upval_ref {
                    uint_16 depth = 0;
                    uint_16 slot = 0;
                    bool found = false;

                    upval_ref() = default;
                    upval_ref(uint_16 _depth, uint_16 _slot = 0, bool _found = false)
                        : depth(_depth), slot(_slot), found(_found) {}
                };

                void push_local_scope() { m_local_scopes.emplace_back(); }

                bool has_in_cur_scope(const std::string& _name) const {
                    if (m_local_scopes.empty()) return false;
                    const auto& s = m_local_scopes.back();
                    return s.map.count(_name) != 0 || s.handle_map.count(_name) != 0;
                }

                void declare_local_reg(const std::string& _name, uint_16 _slot, uint_32 _start_pc,
                                       bool _bind_var = true) {
                    if (_bind_var) {
                        m_local_scopes.back().map[_name] = _slot;
                    } else {
                        m_local_scopes.back().handle_map[_name] = _slot;
                        m_local_scopes.back().handle_slots.push_back(_slot);
                        if (m_is_clean) proto().flags |= BCF_HAS_HANDLES;
                    }
                    bc_local loc;
                    loc.name = _name;
                    loc.reg = _slot;
                    loc.start_pc = _start_pc;
                    loc.end_pc = 0xFFFFFFFFu;
                    size_t idx = proto().locals.size();
                    proto().locals.push_back(std::move(loc));
                    m_local_scopes.back().local_indices.push_back(idx);
                }

                void pop_local_scope() {
                    const auto& hslots = m_local_scopes.back().handle_slots;
                    for (size_t i = hslots.size(); i > 0; --i)
                        emit(bc_enc_abc(BC_LOADNULL, hslots[i - 1]));
                    uint_32 end = cur_pc();
                    auto& locs = proto().locals;
                    for (size_t idx : m_local_scopes.back().local_indices) {
                        if (idx < locs.size()) locs[idx].end_pc = end;
                    }
                    m_local_scopes.pop_back();
                }

                proto_emitter(bc_module& _mod, uint_32 _proto_idx, std::string& _err,
                              bool _is_clean = false, uint_16 _num_locals = 0,
                              const proto_emitter* _parent = nullptr)
                    : m_mod(_mod), m_proto_idx(_proto_idx), m_err(_err), m_is_clean(_is_clean),
                      m_parent(_parent) {
                    if (m_is_clean && _num_locals > 0) {
                        m_num_locals = _num_locals;
                        alloc_regs(m_num_locals);
                        push_local_scope();
                        const auto& params = proto().params;
                        for (size_t i = 0; i < params.size(); ++i)
                            declare_local_reg(params[i], static_cast<uint_16>(i), 0);
                        m_local_cursor = static_cast<uint_16>(params.size());
                    }
                }

                bool use_local_regs() const { return m_is_clean || m_lift_depth > 0; }

                bool try_enter_lift(const varvec& _node, uint_16& _saved_reg,
                                    uint_16& _saved_cursor) {
                    if (use_local_regs()) return false;
                    top_scope_lifter lifter;
                    if (!lifter.analyze(_node, m_try_depth > 0)) return false;
                    if (static_cast<uint_32>(m_next_reg) + lifter.total_locals + 64u > BC_MAX_REGS)
                        return false;
                    _saved_reg = reg_mark();
                    _saved_cursor = m_local_cursor;
                    m_local_cursor = lifter.total_locals > 0
                                         ? alloc_regs(static_cast<uint_16>(lifter.total_locals))
                                         : m_next_reg;
                    ++m_lift_depth;
                    return true;
                }

                void leave_lift(uint_16 _saved_reg, uint_16 _saved_cursor) {
                    --m_lift_depth;
                    m_local_cursor = _saved_cursor;
                    free_to(_saved_reg);
                }

                int_32 find_local(const std::string& _name) const {
                    if (!use_local_regs()) return -1;
                    for (size_t i = m_local_scopes.size(); i > 0; --i) {
                        const local_scope& sc = m_local_scopes[i - 1];
                        auto it = sc.map.find(_name);
                        if (it != sc.map.end()) return static_cast<int_32>(it->second);
                        if (sc.handle_map.find(_name) != sc.handle_map.end()) return -1;
                    }
                    return -1;
                }

                upval_ref find_upval(const std::string& _name, uint_16 _min_depth = 1) const {
                    if (!m_is_clean || _min_depth == 0) return {};
                    const proto_emitter* p = m_parent;
                    uint_16 d = 1;
                    while (d < _min_depth) {
                        if (!p || !p->m_is_clean) return {};
                        p = p->m_parent;
                        ++d;
                    }
                    while (p && p->m_is_clean) {
                        for (size_t i = p->m_local_scopes.size(); i > 0; --i) {
                            const local_scope& sc = p->m_local_scopes[i - 1];
                            auto it = sc.map.find(_name);
                            if (it != sc.map.end()) return {d, it->second, true};
                            // Shadowed by local def/import/link: let runtime enforce handle guards
                            if (sc.handle_map.find(_name) != sc.handle_map.end()) return {};
                        }
                        p = p->m_parent;
                        ++d;
                    }
                    return {};
                }

                static bool is_act_load_name(const varvec& _n, uint_16& _depth,
                                             std::string& _name) {
                    if (_n.size() < 3 || !_n[0].is<OPTYPE>() ||
                        static_cast<op_enum>(_n[0].to<OPTYPE>()) != O_DOT ||
                        !_n.back().is<std::string>())
                        return false;
                    for (size_t i = 1; i + 1 < _n.size(); ++i) {
                        if (!_n[i].is<OPTYPE>() ||
                            static_cast<op_enum>(_n[i].to<OPTYPE>()) != O_ACT)
                            return false;
                    }
                    _depth = static_cast<uint_16>(_n.size() - 2);
                    _name = _n.back().to<std::string>();
                    return true;
                }

                bool is_ref_slot(uint_16 _slot) const {
                    if (!m_is_clean) return false;
                    const auto& pf = proto().param_flags;
                    return _slot < pf.size() && (pf[_slot] & BCPF_IS_REF) != 0;
                }

                // Zero-copy operand: returns local register directly when _node is a bare local load
                uint_16 emit_operand(const variant& _node) {
                    if (use_local_regs() && _node.is_vec()) {
                        std::string bn;
                        if (is_load_name(_node.to<varvec>(), bn)) {
                            int_32 slot = find_local(bn);
                            if (slot >= 0 && !is_ref_slot(static_cast<uint_16>(slot)))
                                return static_cast<uint_16>(slot);
                        }
                    }
                    uint_16 r = alloc_reg();
                    emit_arg(_node, r);
                    return r;
                }

                bc_proto& proto() { return m_mod.protos[m_proto_idx]; }
                const bc_proto& proto() const { return m_mod.protos[m_proto_idx]; }

                bool failed() const { return !m_err.empty(); }

                void set_error(const std::string& _msg) {
                    if (m_err.empty()) m_err = _msg;
                }

                uint_16 alloc_reg() {
                    if (m_next_reg >= BC_MAX_REGS) {
                        set_error("Register limit exceeded");
                        return 0;
                    }
                    uint_16 r = m_next_reg++;
                    if (m_next_reg > proto().max_regs) proto().max_regs = m_next_reg;
                    return r;
                }

                uint_16 alloc_regs(uint_16 _n) {
                    if (static_cast<uint_32>(m_next_reg) + _n > BC_MAX_REGS) {
                        set_error("Register limit exceeded");
                        return 0;
                    }
                    uint_16 base = m_next_reg;
                    m_next_reg = static_cast<uint_16>(m_next_reg + _n);
                    if (m_next_reg > proto().max_regs) proto().max_regs = m_next_reg;
                    return base;
                }

                uint_16 reg_mark() const { return m_next_reg; }
                void free_to(uint_16 _mark) { m_next_reg = _mark; }

                uint_32 cur_pc() const { return static_cast<uint_32>(proto().code.size()); }

                uint_32 emit(bc_inst _ins) {
                    bc_proto& p = proto();
                    uint_32 pc = static_cast<uint_32>(p.code.size());
                    if (m_has_pending_pos) {
                        if (p.lines.empty() || p.lines.back().row != m_pending_pos.row ||
                            p.lines.back().col != m_pending_pos.col ||
                            p.lines.back().ofst != m_pending_pos.ofst) {
                            p.lines.push_back(
                                {pc, m_pending_pos.row, m_pending_pos.col, m_pending_pos.ofst});
                        }
                        m_has_pending_pos = false;
                    }
                    p.code.push_back(_ins);
                    return pc;
                }

                uint_32 emit_jmp(uint_8 _op, uint_16 _a = 0, uint_8 _f = 0) {
                    return emit(bc_enc_asbx(_op, _a, 0, _f));
                }

                void patch_jmp(uint_32 _jmp_pc, uint_32 _target_pc) {
                    int_64 diff = static_cast<int_64>(_target_pc) - static_cast<int_64>(_jmp_pc + 1);
                    if (diff < std::numeric_limits<int_32>::min() ||
                        diff > std::numeric_limits<int_32>::max()) {
                        set_error("Jump offset out of range");
                        return;
                    }
                    bc_proto& p = proto();
                    bc_inst old = p.code[_jmp_pc];
                    p.code[_jmp_pc] = bc_enc_asbx(bc_get_op(old), bc_get_a(old),
                                                  static_cast<int_32>(diff), bc_get_f(old));
                }

                void patch_list(const std::vector<uint_32>& _list, uint_32 _target_pc) {
                    for (size_t i = 0; i < _list.size(); ++i) patch_jmp(_list[i], _target_pc);
                }

                uint_32 add_const_str(const std::string& _s) {
                    auto it = m_str_consts.find(_s);
                    if (it != m_str_consts.end()) return it->second;
                    uint_32 idx = add_const_raw(variant(_s));
                    m_str_consts[_s] = idx;
                    return idx;
                }

                uint_32 add_const_raw(variant&& _v) {
                    bc_proto& p = proto();
                    if (p.consts.size() >= BC_MAX_CONSTS) {
                        set_error("Constant pool limit exceeded");
                        return 0;
                    }
                    uint_32 idx = static_cast<uint_32>(p.consts.size());
                    p.consts.push_back(std::move(_v));
                    return idx;
                }

                uint_32 add_const_raw(const variant& _v) {
                    variant copy = _v;
                    return add_const_raw(std::move(copy));
                }

                static bool is_load_name(const varvec& _node, std::string& _out) {
                    if (_node.size() == 2 && _node[0].is<OPTYPE>() &&
                        static_cast<op_enum>(_node[0].to<OPTYPE>()) == O_LOAD &&
                        _node[1].is<std::string>()) {
                        _out = _node[1].to<std::string>();
                        return true;
                    }
                    return false;
                }

                static bool is_block_node(const varvec& _node) {
                    return !_node.empty() && _node[0].is<OPTYPE>() &&
                           static_cast<op_enum>(_node[0].to<OPTYPE>()) == O_BLOCK;
                }

                void emit_literal(const variant& _v, uint_16 _dst) {
                    if (_v.null()) {
                        emit(bc_enc_abc(BC_LOADNULL, _dst));
                        return;
                    }
                    if (_v.is<bool>()) {
                        emit(bc_enc_abc(BC_LOADBOOL, _dst, _v.to<bool>() ? 1 : 0));
                        return;
                    }
                    if (_v.is<int_64>()) {
                        int_64 iv = _v.to<int_64>();
                        if (iv >= std::numeric_limits<int_32>::min() &&
                            iv <= std::numeric_limits<int_32>::max()) {
                            emit(bc_enc_asbx(BC_LOADI, _dst, static_cast<int_32>(iv)));
                            return;
                        }
                        uint_32 k = add_const_raw(_v);
                        emit(bc_enc_abx(BC_LOADK, _dst, k));
                        return;
                    }
                    if (_v.is<std::string>()) {
                        uint_32 k = add_const_str(_v.to<std::string>());
                        emit(bc_enc_abx(BC_LOADK, _dst, k));
                        return;
                    }
                    uint_32 k = add_const_raw(_v);
                    emit(bc_enc_abx(BC_LOADK, _dst, k));
                }

                void emit_arg(const variant& _node, uint_16 _dst) {
                    if (failed()) return;
                    if (_node.is_vec()) {
                        const varvec& v = _node.to<varvec>();
                        if (v.empty()) {
                            emit(bc_enc_abc(BC_LOADNULL, _dst));
                            return;
                        }
                        if (!v[0].is<OPTYPE>()) {
                            emit_literal(v[0], _dst);
                            return;
                        }
                        emit_node(v, _dst);
                        return;
                    }
                    emit_literal(_node, _dst);
                }

                void emit_stmt_list(const varvec& _nodes, size_t _start, uint_16 _dst,
                                    bool _discard_last = false) {
                    bool wrote = false;
                    for (size_t i = _start; i < _nodes.size(); ++i) {
                        if (failed()) return;
                        if (!_nodes[i].is_vec()) continue;
                        const varvec& st = _nodes[i].to<varvec>();
                        if (st.empty()) continue;
                        if (st[0].is<OPTYPE>() &&
                            static_cast<op_enum>(st[0].to<OPTYPE>()) == O_DEBUG) {
                            if (st.size() >= 4) {
                                m_pending_pos.row = static_cast<uint_32>(st[1].to<int_64>());
                                m_pending_pos.col = static_cast<uint_32>(st[2].to<int_64>());
                                m_pending_pos.ofst = static_cast<uint_32>(st[3].to<int_64>());
                                m_has_pending_pos = true;
                            }
                            continue;
                        }
                        bool has_next = false;
                        for (size_t j = i + 1; j < _nodes.size(); ++j) {
                            if (!_nodes[j].is_vec()) continue;
                            const varvec& ns = _nodes[j].to<varvec>();
                            if (ns.empty()) continue;
                            if (ns[0].is<OPTYPE>()) {
                                op_enum nop = static_cast<op_enum>(ns[0].to<OPTYPE>());
                                if (nop == O_DEBUG) continue;
                                // break/continue preserve _dst from the preceding statement
                                if (nop == O_BREAK || nop == O_CONTINUE) break;
                            }
                            has_next = true;
                            break;
                        }
                        m_discard_result = has_next || _discard_last;
                        emit_arg(_nodes[i], _dst);
                        m_discard_result = false;
                        wrote = true;
                    }
                    if (!wrote && !_discard_last) emit(bc_enc_abc(BC_LOADNULL, _dst));
                }

                void emit_body_inline(const varvec& _body, uint_16 _dst, bool _discard = false) {
                    if (is_block_node(_body)) {
                        emit_stmt_list(_body, 1, _dst, _discard);
                    } else {
                        m_discard_result = _discard;
                        emit_node(_body, _dst);
                        m_discard_result = false;
                    }
                }

                static bool is_pure_expr(const variant& _v) {
                    if (!_v.is_vec()) return true;
                    const varvec& n = _v.to<varvec>();
                    if (n.empty() || !n[0].is<OPTYPE>()) return true;
                    switch (static_cast<op_enum>(n[0].to<OPTYPE>())) {
                    case O_CALL:
                    case O_TCALL:
                    case O_NCALL:
                    case O_ICALL:
                    case O_EXCALL:
                    case O_EVAL:
                    case O_YIELD:
                    case O_IMPORT:
                    case O_LINK:
                    case O_DEF:
                    case O_VAR:
                    case O_STORE:
                    case O_REMOVE:
                    case O_TRAP:
                    case O_THROW:
                    case O_PRE_INC:
                    case O_PRE_DEC:
                    case O_POST_INC:
                    case O_POST_DEC:
                    case O_ASS_ADD:
                    case O_ASS_SUB:
                    case O_ASS_MUL:
                    case O_ASS_DIV:
                    case O_ASS_MOD:
                    case O_ASS_LSHIFT:
                    case O_ASS_RSHIFT:
                    case O_ASS_BIT_AND:
                    case O_ASS_BIT_OR:
                    case O_ASS_BIT_XOR:
                        return false;
                    default:
                        for (size_t i = 1; i < n.size(); ++i) {
                            if (!is_pure_expr(n[i])) return false;
                        }
                        return true;
                    }
                }

                void emit_binary(uint_8 _bc_op, const varvec& _n, uint_16 _dst) {
                    uint_16 mark = reg_mark();
                    uint_16 r1 = 0;
                    if (is_pure_expr(_n[2])) {
                        r1 = emit_operand(_n[1]);
                    } else {
                        // Snapshot LHS before an impure RHS can mutate the local slot
                        r1 = alloc_reg();
                        emit_arg(_n[1], r1);
                    }
                    uint_16 r2 = emit_operand(_n[2]);
                    emit(bc_enc_abc(_bc_op, _dst, r1, r2));
                    free_to(mark);
                }

                void emit_unary(uint_8 _bc_op, const varvec& _n, uint_16 _dst) {
                    uint_16 mark = reg_mark();
                    uint_16 r1 = emit_operand(_n[1]);
                    emit(bc_enc_abc(_bc_op, _dst, r1));
                    free_to(mark);
                }

                void emit_inc_dec(uint_8 _bc_op, const varvec& _n, uint_16 _dst) {
                    const varvec& lhs = _n[1].to<varvec>();
                    const uint_8 inc_f = _bc_op == BC_PRE_INC_VAR    ? 3
                                         : _bc_op == BC_PRE_DEC_VAR  ? 2
                                         : _bc_op == BC_POST_INC_VAR ? 1
                                                                     : 0;
                    std::string vname;
                    if (is_load_name(lhs, vname)) {
                        int_32 slot = find_local(vname);
                        if (slot >= 0) {
                            uint_16 s = static_cast<uint_16>(slot);
                            if (is_ref_slot(s)) {
                                emit(bc_enc_abc(BC_INC_REF, _dst, s, 0, inc_f));
                                return;
                            }
                            uint_8 reg_op = _bc_op == BC_PRE_INC_VAR    ? BC_PRE_INC_REG
                                            : _bc_op == BC_PRE_DEC_VAR  ? BC_PRE_DEC_REG
                                            : _bc_op == BC_POST_INC_VAR ? BC_POST_INC_REG
                                                                        : BC_POST_DEC_REG;
                            emit(bc_enc_abc(reg_op, _dst, s));
                            return;
                        }
                        upval_ref uv = find_upval(vname);
                        if (uv.found) {
                            emit(bc_enc_abc(BC_INC_UPVAL, _dst, uv.depth, uv.slot, inc_f));
                            return;
                        }
                        uint_32 k = add_const_str(vname);
                        emit(bc_enc_abx(_bc_op, _dst, k, 0));
                    } else {
                        uint_16 act_depth = 0;
                        if (is_act_load_name(lhs, act_depth, vname)) {
                            upval_ref uv = find_upval(vname, act_depth);
                            if (uv.found) {
                                emit(bc_enc_abc(BC_INC_UPVAL, _dst, uv.depth, uv.slot, inc_f));
                                return;
                            }
                        }
                        // Fast path: v[key]++ / ++v[key]
                        if (lhs.size() == 3 && lhs[0].is<OPTYPE>() &&
                            static_cast<op_enum>(lhs[0].to<OPTYPE>()) == O_INDEX &&
                            lhs[1].is_vec() && is_load_name(lhs[1].to<varvec>(), vname)) {
                            int_32 slot = find_local(vname);
                            uint_16 mark = reg_mark();
                            if (slot >= 0) {
                                uint_16 s = static_cast<uint_16>(slot);
                                uint_16 key_r = emit_operand(lhs[2]);
                                uint_8 ref_bit = is_ref_slot(s) ? 0x20u : 0u;
                                emit(bc_enc_abc(BC_INDEX_INC, _dst, s, key_r, inc_f | ref_bit));
                            } else {
                                uint_16 base = alloc_regs(2);
                                emit_arg(lhs[2], static_cast<uint_16>(base + 1));
                                uint_32 k = add_const_str(vname);
                                emit(bc_enc_abx(BC_INDEX_INC, base, k, inc_f | 0x80u));
                                emit(bc_enc_abc(BC_MOV, _dst, base));
                            }
                            free_to(mark);
                            return;
                        }
                        uint_32 k = add_const_raw(_n[1]);
                        emit(bc_enc_abx(_bc_op, _dst, k, 1));
                    }
                }

                void emit_ass_op(bc_ass_op _sub, const varvec& _n, uint_16 _dst, bool _discard) {
                    const varvec& lhs = _n[1].to<varvec>();
                    const uint_8 disc_bit = _discard ? 0x40u : 0u;
                    std::string vname;
                    if (is_load_name(lhs, vname)) {
                        int_32 slot = find_local(vname);
                        if (slot >= 0) {
                            uint_16 s = static_cast<uint_16>(slot);
                            if (is_ref_slot(s)) {
                                emit_arg(_n[2], _dst);
                                emit(bc_enc_abc(BC_ASS_REF, _dst, s, 0,
                                                static_cast<uint_8>(_sub) | disc_bit));
                                return;
                            }
                            uint_16 mark = reg_mark();
                            uint_16 rhs_r = emit_operand(_n[2]);
                            uint_16 out_r = _discard ? s : _dst;
                            emit(bc_enc_abc(BC_ASS_REG, out_r, s, rhs_r,
                                            static_cast<uint_8>(_sub)));
                            free_to(mark);
                            return;
                        }
                        upval_ref uv = find_upval(vname);
                        if (uv.found) {
                            emit_arg(_n[2], _dst);
                            emit(bc_enc_abc(BC_ASS_UPVAL, _dst, uv.depth, uv.slot,
                                            static_cast<uint_8>(_sub) | disc_bit));
                            return;
                        }
                        // Evaluate RHS before resolving target so nothing runs between resolve and write-back
                        emit_arg(_n[2], _dst);
                        uint_32 k = add_const_str(vname);
                        emit(bc_enc_abx(BC_ASS_VAR, _dst, k,
                                        static_cast<uint_8>(_sub) | disc_bit));
                    } else {
                        uint_16 act_depth = 0;
                        if (is_act_load_name(lhs, act_depth, vname)) {
                            upval_ref uv = find_upval(vname, act_depth);
                            if (uv.found) {
                                emit_arg(_n[2], _dst);
                                emit(bc_enc_abc(BC_ASS_UPVAL, _dst, uv.depth, uv.slot,
                                                static_cast<uint_8>(_sub) | disc_bit));
                                return;
                            }
                        }
                        // Fast path: v[key] op= rhs
                        if (lhs.size() == 3 && lhs[0].is<OPTYPE>() &&
                            static_cast<op_enum>(lhs[0].to<OPTYPE>()) == O_INDEX &&
                            lhs[1].is_vec() && is_load_name(lhs[1].to<varvec>(), vname)) {
                            int_32 slot = find_local(vname);
                            uint_16 mark = reg_mark();
                            if (slot >= 0) {
                                uint_16 s = static_cast<uint_16>(slot);
                                emit_arg(_n[2], _dst);
                                uint_16 key_r = emit_operand(lhs[2]);
                                uint_8 ref_bit = is_ref_slot(s) ? 0x20u : 0u;
                                emit(bc_enc_abc(BC_INDEX_ASS, _dst, s, key_r,
                                                static_cast<uint_8>(_sub) | disc_bit | ref_bit));
                            } else {
                                uint_16 base = alloc_regs(2);
                                emit_arg(_n[2], base);
                                emit_arg(lhs[2], static_cast<uint_16>(base + 1));
                                uint_32 k = add_const_str(vname);
                                emit(bc_enc_abx(BC_INDEX_ASS, base, k,
                                                static_cast<uint_8>(_sub) | 0x80u | disc_bit));
                                if (!_discard) emit(bc_enc_abc(BC_MOV, _dst, base));
                            }
                            free_to(mark);
                            return;
                        }
                        emit_arg(_n[2], _dst);
                        // Flag bit 7 marks complex LHS AST in K(bx)
                        uint_32 k = add_const_raw(_n[1]);
                        emit(bc_enc_abx(BC_ASS_VAR, _dst, k,
                                        static_cast<uint_8>(_sub) | 0x80u | disc_bit));
                    }
                }

                void emit_seq_lit(uint_8 _new_op, bc_cast_type _cast_t, const varvec& _n,
                                  uint_16 _dst) {
                    if (_n.size() < 2) {
                        emit(bc_enc_abc(BC_TYPE_CAST, _dst, 0, 0, static_cast<uint_8>(_cast_t)));
                        return;
                    }
                    if (_n.size() == 2) {
                        uint_16 mark = reg_mark();
                        uint_16 arg = alloc_reg();
                        emit_arg(_n[1], arg);
                        emit(bc_enc_abc(BC_TYPE_CAST, _dst, arg, 1, static_cast<uint_8>(_cast_t)));
                        free_to(mark);
                        return;
                    }
                    if (_n.size() == 4 && _n[1].is<varvec>() &&
                        (_n[1].to<varvec>().empty() || _n[2].null())) {
                        const varvec& elems = _n[1].to<varvec>();
                        uint_16 mark = reg_mark();
                        if (!elems.empty()) {
                            bool has_cnt = !_n[3].null();
                            uint_16 total = static_cast<uint_16>(elems.size() + (has_cnt ? 1 : 0));
                            uint_16 base = alloc_regs(total);
                            for (size_t i = 0; i < elems.size(); ++i)
                                emit_arg(elems[i], static_cast<uint_16>(base + i));
                            if (has_cnt)
                                emit_arg(_n[3], static_cast<uint_16>(base + elems.size()));
                            emit(bc_enc_abc(_new_op, _dst, base,
                                            static_cast<uint_16>(elems.size()), has_cnt ? 1 : 0));
                        } else {
                            uint_16 base = alloc_regs(2);
                            if (!_n[2].null()) emit_arg(_n[2], base);
                            else emit(bc_enc_abc(BC_LOADNULL, base));
                            if (!_n[3].null()) emit_arg(_n[3], static_cast<uint_16>(base + 1));
                            else emit(bc_enc_asbx(BC_LOADI, static_cast<uint_16>(base + 1), 0));
                            emit(bc_enc_abc(_new_op, _dst, base, 0, 2));
                        }
                        free_to(mark);
                        return;
                    }
                    // Excess arguments: refuse before evaluating extra arguments
                    uint_16 argc = static_cast<uint_16>(_n.size() - 1);
                    emit(bc_enc_abc(BC_TYPE_CAST, _dst, 0, argc, static_cast<uint_8>(_cast_t)));
                }

                void emit_type_cast(bc_cast_type _cast_t, const varvec& _n, uint_16 _dst) {
                    uint_16 argc = _n.size() > 1 ? static_cast<uint_16>(_n.size() - 1) : 0;
                    bool bad_arity = false;
                    switch (_cast_t) {
                    case BC_CAST_INT:
                    case BC_CAST_FLOAT:
                    case BC_CAST_BOOL:
                    case BC_CAST_TYPE:
                    case BC_CAST_VEC:
                    case BC_CAST_LST:
                        bad_arity = (argc > 1);
                        break;
                    case BC_CAST_BYTES:
                        bad_arity = (argc > 2);
                        break;
                    case BC_CAST_MAP:
                        bad_arity = (argc > 1 && (argc % 2 == 1));
                        break;
                    default:
                        break;
                    }
                    if (bad_arity) {
                        emit(bc_enc_abc(BC_TYPE_CAST, _dst, 0, argc, static_cast<uint_8>(_cast_t)));
                        return;
                    }
                    uint_16 mark = reg_mark();
                    uint_16 base = argc > 0 ? alloc_regs(argc) : 0;
                    if (_cast_t == BC_CAST_STRING && argc > 2) {
                        emit_arg(_n[1], base);
                        // Guard: refuse int/float/bytes >2-arg forms before evaluating extra args
                        emit(bc_enc_abc(BC_TYPE_CAST, _dst, base, 1,
                                        static_cast<uint_8>(BC_CAST_STRING | 0x80u)));
                        for (size_t i = 2; i < _n.size(); ++i)
                            emit_arg(_n[i], static_cast<uint_16>(base + i - 1));
                    } else {
                        for (size_t i = 1; i < _n.size(); ++i)
                            emit_arg(_n[i], static_cast<uint_16>(base + i - 1));
                    }
                    emit(bc_enc_abc(BC_TYPE_CAST, _dst, base, argc, static_cast<uint_8>(_cast_t)));
                    free_to(mark);
                }

                static bool is_pure_arg(const variant& _arg) {
                    if (!_arg.is_vec()) return true;
                    const varvec& v = _arg.to<varvec>();
                    if (v.empty() || !v[0].is<OPTYPE>()) return true;
                    std::string bn;
                    return is_load_name(v, bn);
                }

                // _allow_bare_name: true for calls that may hit native fwrap::arg(i) by reference
                void emit_call_with_target(uint_8 _bc_op, const variant& _target_const,
                                           const varvec& _n, size_t _arg_start, uint_16 _dst,
                                           bool _allow_bare_name) {
                    size_t argc = _n.size() > _arg_start ? (_n.size() - _arg_start) : 0;
                    bool need_meta = (argc > 127);
                    if (!need_meta) {
                        for (size_t i = _arg_start; i < _n.size(); ++i) {
                            if (!_n[i].is_vec()) continue;
                            const varvec& a = _n[i].to<varvec>();
                            if (!a.empty() && a[0].is<OPTYPE>()) {
                                op_enum aop = static_cast<op_enum>(a[0].to<OPTYPE>());
                                if (aop == O_UNPACK) {
                                    need_meta = true;
                                    break;
                                }
                                std::string bn;
                                if (_allow_bare_name && is_load_name(a, bn)) {
                                    need_meta = true;
                                    break;
                                }
                            }
                        }
                    }

                    // Track last non-pure arg so bare-name args before it preserve left-to-right error ordering
                    int_64 last_impure = -1;
                    for (size_t i = 0; i < argc; ++i) {
                        if (!is_pure_arg(_n[_arg_start + i])) last_impure = static_cast<int_64>(i);
                    }
                    std::vector<std::pair<uint_16, std::string>> end_reads;

                    if (argc == 0 && !need_meta) {
                        uint_32 k = _target_const.is<std::string>()
                                        ? add_const_str(_target_const.to<std::string>())
                                        : add_const_raw(_target_const);
                        emit(bc_enc_abx(_bc_op, _dst, k, 0));
                        return;
                    }

                    uint_16 mark = reg_mark();
                    uint_16 base = alloc_regs(static_cast<uint_16>(1 + argc));
                    if (!need_meta) {
                        for (size_t i = 0; i < argc; ++i) {
                            const variant& arg = _n[_arg_start + i];
                            uint_16 r = static_cast<uint_16>(base + 1 + i);
                            emit_arg(arg, r);
                            if (static_cast<int_64>(i) < last_impure && arg.is_vec()) {
                                std::string bn;
                                if (is_load_name(arg.to<varvec>(), bn))
                                    end_reads.push_back(std::make_pair(r, std::move(bn)));
                            }
                        }
                        for (size_t i = 0; i < end_reads.size(); ++i) {
                            int_32 slot = find_local(end_reads[i].second);
                            if (slot >= 0) {
                                emit(bc_enc_abc(BC_MOV, end_reads[i].first,
                                                static_cast<uint_16>(slot)));
                            } else {
                                upval_ref uv = find_upval(end_reads[i].second);
                                if (uv.found)
                                    emit(bc_enc_abc(BC_GET_UPVAL, end_reads[i].first, uv.depth,
                                                    uv.slot));
                                else
                                    emit(bc_enc_abx(BC_GET_VAR, end_reads[i].first,
                                                    add_const_str(end_reads[i].second)));
                            }
                        }
                        uint_32 k = _target_const.is<std::string>()
                                        ? add_const_str(_target_const.to<std::string>())
                                        : add_const_raw(_target_const);
                        emit(bc_enc_abx(_bc_op, base, k, static_cast<uint_8>(argc)));
                    } else {
                        varvec meta;
                        meta.reserve(argc);
                        for (size_t i = 0; i < argc; ++i) {
                            const variant& arg = _n[_arg_start + i];
                            uint_16 r = static_cast<uint_16>(base + 1 + i);
                            if (arg.is_vec()) {
                                const varvec& av = arg.to<varvec>();
                                std::string bn;
                                if (_allow_bare_name && is_load_name(av, bn)) {
                                    int_32 slot = find_local(bn);
                                    if (slot >= 0) {
                                        meta.push_back(variant(int_64(2 + slot)));
                                        continue;
                                    }
                                    // Preserve left-to-right NameError ordering before later impure args
                                    if (static_cast<int_64>(i) < last_impure &&
                                        !find_upval(bn).found &&
                                        (_bc_op == BC_CALL || _bc_op == BC_TCALL)) {
                                        emit(bc_enc_abx(BC_GET_VAR, r, add_const_str(bn)));
                                    } else {
                                        emit(bc_enc_abc(BC_LOADNULL, r));
                                    }
                                    meta.push_back(variant(std::move(bn)));
                                    continue;
                                }
                                if (!av.empty() && av[0].is<OPTYPE>() &&
                                    static_cast<op_enum>(av[0].to<OPTYPE>()) == O_UNPACK) {
                                    emit_arg(av[1], r);
                                    meta.push_back(variant(int_64(1)));
                                    continue;
                                }
                            }
                            emit_arg(arg, r);
                            if (static_cast<int_64>(i) < last_impure && arg.is_vec()) {
                                std::string bn;
                                if (is_load_name(arg.to<varvec>(), bn))
                                    end_reads.push_back(std::make_pair(r, std::move(bn)));
                            }
                            meta.push_back(variant(int_64(0)));
                        }
                        for (size_t i = 0; i < end_reads.size(); ++i) {
                            int_32 slot = find_local(end_reads[i].second);
                            if (slot >= 0) {
                                emit(bc_enc_abc(BC_MOV, end_reads[i].first,
                                                static_cast<uint_16>(slot)));
                            } else {
                                upval_ref uv = find_upval(end_reads[i].second);
                                if (uv.found)
                                    emit(bc_enc_abc(BC_GET_UPVAL, end_reads[i].first, uv.depth,
                                                    uv.slot));
                                else
                                    emit(bc_enc_abx(BC_GET_VAR, end_reads[i].first,
                                                    add_const_str(end_reads[i].second)));
                            }
                        }
                        varvec pkg;
                        pkg.push_back(_target_const);
                        pkg.push_back(variant(std::move(meta)));
                        uint_32 k = add_const_raw(variant(std::move(pkg)));
                        emit(bc_enc_abx(_bc_op, base, k, 0x80u));
                    }
                    emit(bc_enc_abc(BC_MOV, _dst, base));
                    free_to(mark);
                }

                void emit_vararg_op(uint_8 _bc_op, const varvec& _n, uint_16 _dst) {
                    uint_16 argc = _n.size() > 1 ? static_cast<uint_16>(_n.size() - 1) : 0;
                    if ((_bc_op == BC_ENV && argc > 1) ||
                        (_bc_op == BC_EVAL && (argc == 0 || argc > 2)) ||
                        (_bc_op == BC_YIELD && argc > 2)) {
                        emit(bc_enc_abc(_bc_op, _dst, 0, argc));
                        return;
                    }
                    uint_16 mark = reg_mark();
                    uint_16 base = argc > 0 ? alloc_regs(argc) : 0;
                    for (size_t i = 1; i < _n.size(); ++i)
                        emit_arg(_n[i], static_cast<uint_16>(base + i - 1));
                    emit(bc_enc_abc(_bc_op, _dst, base, argc));
                    free_to(mark);
                }

                void emit_import_link(uint_8 _bc_op, const varvec& _n, uint_16 _dst) {
                    if (_n.size() >= 3) {
                        varvec pair;
                        pair.push_back(_n[1]);
                        pair.push_back(_n[2]);
                        uint_32 k = add_const_raw(variant(std::move(pair)));
                        if (m_is_clean && _n[2].is<std::string>() &&
                            !_n[2].to<std::string>().empty()) {
                            const std::string& alias = _n[2].to<std::string>();
                            if (has_in_cur_scope(alias)) {
                                emit(bc_enc_abx(BC_VAR, 0, add_const_str(alias), 1));
                            } else {
                                uint_16 slot = m_local_cursor++;
                                emit(bc_enc_abx(_bc_op, slot, k, 1));
                                declare_local_reg(alias, slot, cur_pc(), false);
                            }
                        } else {
                            emit(bc_enc_abx(_bc_op, 0, k));
                        }
                    }
                    emit(bc_enc_abc(BC_LOADNULL, _dst));
                }

                void emit_var(const varvec& _n, uint_16 _dst) {
                    if (use_local_regs()) {
                        for (size_t i = 1; i < _n.size(); i += 2) {
                            const std::string& vname = _n[i].to<std::string>();
                            if (has_in_cur_scope(vname)) {
                                if (i + 1 < _n.size() && _n[i + 1].is_vec()) {
                                    uint_16 mark = reg_mark();
                                    uint_16 tmp = alloc_reg();
                                    emit_arg(_n[i + 1], tmp);
                                    free_to(mark);
                                }
                                emit(bc_enc_abx(BC_VAR, 0, add_const_str(vname), 1));
                                continue;
                            }
                            uint_16 slot = m_local_cursor++;
                            if (i + 1 < _n.size() && _n[i + 1].is_vec())
                                emit_arg(_n[i + 1], slot);
                            else
                                emit(bc_enc_abc(BC_LOADNULL, slot));
                            declare_local_reg(vname, slot, cur_pc());
                        }
                        emit(bc_enc_abc(BC_LOADNULL, _dst));
                        return;
                    }
                    uint_16 mark = reg_mark();
                    uint_16 tmp = alloc_reg();
                    for (size_t i = 1; i < _n.size(); i += 2) {
                        if (i + 1 < _n.size() && _n[i + 1].is_vec())
                            emit_arg(_n[i + 1], tmp);
                        else
                            emit(bc_enc_abc(BC_LOADNULL, tmp));
                        uint_32 k = _n[i].is<std::string>()
                                        ? add_const_str(_n[i].to<std::string>())
                                        : add_const_raw(_n[i]);
                        emit(bc_enc_abx(BC_VAR, tmp, k));
                    }
                    free_to(mark);
                    emit(bc_enc_abc(BC_LOADNULL, _dst));
                    return;
                }

                void emit_store(const varvec& _n, uint_16 _dst) {
                    const varvec& lhs = _n[1].to<varvec>();
                    std::string vname;
                    if (is_load_name(lhs, vname)) {
                        int_32 slot = find_local(vname);
                        if (slot >= 0) {
                            uint_16 lr = static_cast<uint_16>(slot);
                            if (is_ref_slot(lr)) {
                                if (_n.size() > 2) emit_arg(_n[2], _dst);
                                else emit(bc_enc_abc(BC_LOADNULL, _dst));
                                emit(bc_enc_abc(BC_SET_REF, _dst, lr));
                                return;
                            }
                            // RHS lands in a register other than the target slot: an RHS that
                            // reads the slot (u = (u[0] += 1)) must see it intact
                            if (_dst == lr) {
                                uint_16 mark = reg_mark();
                                uint_16 tmp = alloc_reg();
                                if (_n.size() > 2) emit_arg(_n[2], tmp);
                                else emit(bc_enc_abc(BC_LOADNULL, tmp));
                                emit(bc_enc_abc(BC_MOV, lr, tmp));
                                free_to(mark);
                            } else {
                                if (_n.size() > 2) emit_arg(_n[2], _dst);
                                else emit(bc_enc_abc(BC_LOADNULL, _dst));
                                emit(bc_enc_abc(BC_MOV, lr, _dst));
                            }
                            return;
                        }
                        if (_n.size() > 2) emit_arg(_n[2], _dst);
                        else emit(bc_enc_abc(BC_LOADNULL, _dst));
                        upval_ref uv = find_upval(vname);
                        if (uv.found) {
                            emit(bc_enc_abc(BC_SET_UPVAL, _dst, uv.depth, uv.slot));
                            return;
                        }
                        uint_32 k = add_const_str(vname);
                        emit(bc_enc_abx(BC_SET_VAR, _dst, k));
                        return;
                    }
                    if (_n.size() > 2) emit_arg(_n[2], _dst);
                    else emit(bc_enc_abc(BC_LOADNULL, _dst));

                    {
                        uint_16 act_depth = 0;
                        if (is_act_load_name(lhs, act_depth, vname)) {
                            upval_ref uv = find_upval(vname, act_depth);
                            if (uv.found) {
                                emit(bc_enc_abc(BC_SET_UPVAL, _dst, uv.depth, uv.slot));
                                return;
                            }
                        }
                    }

                    // Fast zero-copy path: v[idx] = val
                    if (lhs.size() == 3 && lhs[0].is<OPTYPE>() &&
                        static_cast<op_enum>(lhs[0].to<OPTYPE>()) == O_INDEX &&
                        lhs[1].is_vec() && is_load_name(lhs[1].to<varvec>(), vname)) {
                        int_32 slot = find_local(vname);
                        if (slot >= 0) {
                            uint_16 s = static_cast<uint_16>(slot);
                            uint_16 mark = reg_mark();
                            uint_16 idx_r = emit_operand(lhs[2]);
                            emit(bc_enc_abc(BC_INDEX_SET, s, idx_r, _dst, is_ref_slot(s) ? 1u : 0u));
                            free_to(mark);
                            return;
                        }
                        uint_16 mark = reg_mark();
                        uint_16 base = alloc_regs(2);
                        emit(bc_enc_abc(BC_MOV, base, _dst));
                        emit_arg(lhs[2], static_cast<uint_16>(base + 1));
                        uint_32 k = add_const_str(vname);
                        emit(bc_enc_abx(BC_SET_INDEX_VAR, base, k, 1));
                        emit(bc_enc_abc(BC_MOV, _dst, base));
                        free_to(mark);
                        return;
                    }
                    uint_32 lhs_k = add_const_raw(_n[1]);
                    emit(bc_enc_abx(BC_STORE_TARGET, _dst, lhs_k));
                    return;
                }

                void emit_remove(const varvec& _n, uint_16 _dst) {
                    if (_n.size() >= 2 && _n[1].is<std::string>()) {
                        uint_32 k = add_const_str(_n[1].to<std::string>());
                        emit(bc_enc_abx(BC_REMOVE_VAR, _dst, k, 0));
                        return;
                    }
                    if (_n.size() >= 2 && _n[1].is_vec()) {
                        const varvec& target = _n[1].to<varvec>();
                        std::string vname;
                        if (is_load_name(target, vname)) {
                            uint_32 k = add_const_str(vname);
                            emit(bc_enc_abx(BC_REMOVE_VAR, _dst, k, 0));
                            return;
                        }
                        if (target.size() == 2 && target[0].is<OPTYPE>() &&
                            static_cast<op_enum>(target[0].to<OPTYPE>()) == O_ILOAD) {
                            uint_16 mark = reg_mark();
                            uint_16 r = alloc_reg();
                            emit_arg(target[1], r);
                            emit(bc_enc_abc(BC_REMOVE_IVAR, _dst, r));
                            free_to(mark);
                            return;
                        }
                    }
                    uint_32 k = add_const_raw(_n[1]);
                    emit(bc_enc_abx(BC_REMOVE_VAR, _dst, k, 1));
                    return;
                }

                void emit_while(const varvec& _n, uint_16 _dst, bool _discard) {
                    uint_16 lift_reg = 0, lift_cursor = 0;
                    const bool lifted = try_enter_lift(_n, lift_reg, lift_cursor);
                    const bool use_regs = use_local_regs();

                    if (!_discard) emit(bc_enc_abc(BC_LOADNULL, _dst));
                    if (use_regs) {
                        push_local_scope();
                    } else {
                        emit(bc_enc_abc(BC_PUSH_SCOPE, FF_BREAK | FF_CONT));
                        ++m_scope_depth;
                    }

                    loop_ctx ctx;
                    ctx.is_switch = false;
                    ctx.body_scope_depth = m_scope_depth;
                    m_loops.push_back(ctx);

                    uint_32 loop_start = cur_pc();
                    uint_16 mark = reg_mark();
                    uint_16 cond_r = emit_operand(_n[1]);
                    uint_32 exit_jmp = emit_jmp(BC_JMP_IF_NOT, cond_r);
                    free_to(mark);

                    emit_body_inline(_n[2].to<varvec>(), _dst, _discard);

                    uint_32 cont_pc = cur_pc();
                    if (!use_regs) emit(bc_enc_abc(BC_RESET_SCOPE, 0, 0, 0, 0));
                    uint_32 back_jmp = emit_jmp(BC_JMP);
                    patch_jmp(back_jmp, loop_start);

                    uint_32 end_pc = cur_pc();
                    patch_jmp(exit_jmp, end_pc);
                    patch_list(m_loops.back().continue_patches, cont_pc);
                    patch_list(m_loops.back().break_patches, end_pc);
                    m_loops.pop_back();

                    if (use_regs) {
                        pop_local_scope();
                    } else {
                        emit(bc_enc_abc(BC_POP_SCOPE, 1));
                        --m_scope_depth;
                    }
                    if (lifted) leave_lift(lift_reg, lift_cursor);
                    return;
                }

                void emit_for(const varvec& _n, uint_16 _dst, bool _discard) {
                    uint_16 lift_reg = 0, lift_cursor = 0;
                    const bool lifted = try_enter_lift(_n, lift_reg, lift_cursor);
                    const bool use_regs = use_local_regs();

                    if (!_discard) emit(bc_enc_abc(BC_LOADNULL, _dst));
                    if (use_regs) {
                        push_local_scope();
                    } else {
                        emit(bc_enc_abc(BC_PUSH_SCOPE, FF_BREAK | FF_CONT));
                        ++m_scope_depth;
                    }

                    if (_n.size() > 1 && !_n[1].null() && _n[1].is_vec()) {
                        uint_16 mark = reg_mark();
                        uint_16 tmp = alloc_reg();
                        m_discard_result = true;
                        emit_arg(_n[1], tmp);
                        m_discard_result = false;
                        free_to(mark);
                    }
                    if (!use_regs) emit(bc_enc_abc(BC_PROT_SCOPE, 0));

                    loop_ctx ctx;
                    ctx.is_switch = false;
                    ctx.body_scope_depth = m_scope_depth;
                    m_loops.push_back(ctx);

                    uint_32 loop_start = cur_pc();
                    uint_32 exit_jmp = 0;
                    bool has_cond = _n.size() > 2 && !_n[2].null() && _n[2].is_vec() &&
                                    !_n[2].to<varvec>().empty();
                    if (has_cond) {
                        uint_16 mark = reg_mark();
                        uint_16 cond_r = emit_operand(_n[2]);
                        exit_jmp = emit_jmp(BC_JMP_IF_NOT, cond_r);
                        free_to(mark);
                    }

                    if (_n.size() > 4 && _n[4].is_vec())
                        emit_body_inline(_n[4].to<varvec>(), _dst, _discard);

                    uint_32 cont_pc = cur_pc();
                    if (_n.size() > 3 && !_n[3].null() && _n[3].is_vec()) {
                        uint_16 mark = reg_mark();
                        uint_16 tmp = alloc_reg();
                        m_discard_result = true;
                        emit_arg(_n[3], tmp);
                        m_discard_result = false;
                        free_to(mark);
                    }
                    if (!use_regs) emit(bc_enc_abc(BC_RESET_SCOPE, 0, 0, 0, 1));
                    uint_32 back_jmp = emit_jmp(BC_JMP);
                    patch_jmp(back_jmp, loop_start);

                    uint_32 end_pc = cur_pc();
                    if (has_cond) patch_jmp(exit_jmp, end_pc);
                    patch_list(m_loops.back().continue_patches, cont_pc);
                    patch_list(m_loops.back().break_patches, end_pc);
                    m_loops.pop_back();

                    if (use_regs) {
                        pop_local_scope();
                    } else {
                        emit(bc_enc_abc(BC_POP_SCOPE, 1));
                        --m_scope_depth;
                    }
                    if (lifted) leave_lift(lift_reg, lift_cursor);
                    return;
                }

                void emit_foreach(const varvec& _n, uint_16 _dst, bool _discard) {
                    uint_16 lift_reg = 0, lift_cursor = 0;
                    const bool lifted = try_enter_lift(_n, lift_reg, lift_cursor);
                    const bool use_regs = use_local_regs();

                    if (!_discard) emit(bc_enc_abc(BC_LOADNULL, _dst));
                    if (use_regs) {
                        push_local_scope();
                        ++m_foreach_depth;
                    } else {
                        emit(bc_enc_abc(BC_PUSH_SCOPE, FF_BREAK | FF_CONT));
                        ++m_scope_depth;
                    }

                    uint_16 mark = reg_mark();
                    uint_16 iter_r = alloc_reg();
                    emit_arg(_n[2], iter_r);
                    emit(bc_enc_abc(BC_ITER_INIT, iter_r));
                    free_to(mark);

                    const varvec& target = _n[1].to<varvec>();
                    bool is_var = target.size() >= 2 && target[0].is<OPTYPE>() &&
                                  static_cast<op_enum>(target[0].to<OPTYPE>()) == O_VAR;
                    int_32 target_slot = -1;
                    uint_32 name_k = 0;
                    if (use_regs) {
                        const std::string& tname = target[1].to<std::string>();
                        if (is_var) {
                            uint_16 slot = m_local_cursor++;
                            emit(bc_enc_abc(BC_LOADNULL, slot));
                            declare_local_reg(tname, slot, cur_pc());
                            target_slot = static_cast<int_32>(slot);
                        } else {
                            target_slot = find_local(tname);
                            if (target_slot < 0) name_k = add_const_str(tname);
                        }
                    } else {
                        name_k = target[1].is<std::string>()
                                     ? add_const_str(target[1].to<std::string>())
                                     : add_const_raw(target[1]);
                        if (is_var) {
                            uint_16 m2 = reg_mark();
                            uint_16 tmp = alloc_reg();
                            emit(bc_enc_abc(BC_LOADNULL, tmp));
                            emit(bc_enc_abx(BC_VAR, tmp, name_k));
                            free_to(m2);
                        }
                        emit(bc_enc_abc(BC_PROT_SCOPE, 0));
                    }

                    loop_ctx ctx;
                    ctx.is_switch = false;
                    ctx.body_scope_depth = m_scope_depth;
                    m_loops.push_back(ctx);

                    uint_32 loop_start = cur_pc();
                    uint_32 exit_jmp = 0;
                    if (target_slot >= 0) {
                        uint_16 ts = static_cast<uint_16>(target_slot);
                        if (is_ref_slot(ts)) {
                            uint_16 elem_mark = reg_mark();
                            uint_16 elem_r = alloc_reg();
                            exit_jmp = emit_jmp(BC_ITER_NEXT, elem_r);
                            emit(bc_enc_abc(BC_SET_REF, elem_r, ts));
                            free_to(elem_mark);
                        } else {
                            exit_jmp = emit_jmp(BC_ITER_NEXT, ts);
                        }
                    } else {
                        uint_16 elem_mark = reg_mark();
                        uint_16 elem_r = alloc_reg();
                        exit_jmp = emit_jmp(BC_ITER_NEXT, elem_r);
                        emit(bc_enc_abx(BC_SET_VAR, elem_r, name_k));
                        free_to(elem_mark);
                    }

                    emit_body_inline(_n[3].to<varvec>(), _dst, _discard);

                    uint_32 cont_pc = cur_pc();
                    if (!use_regs) emit(bc_enc_abc(BC_RESET_SCOPE, 0, 0, 0, 1));
                    uint_32 back_jmp = emit_jmp(BC_JMP);
                    patch_jmp(back_jmp, loop_start);

                    uint_32 end_pc = cur_pc();
                    patch_list(m_loops.back().continue_patches, cont_pc);
                    patch_list(m_loops.back().break_patches, end_pc);
                    m_loops.pop_back();

                    if (use_regs) {
                        // break still has iterator on stack; normal exhaustion already popped it
                        emit(bc_enc_abc(BC_POP_SCOPE, 0, 1));
                        patch_jmp(exit_jmp, cur_pc());
                        --m_foreach_depth;
                        pop_local_scope();
                    } else {
                        patch_jmp(exit_jmp, end_pc);
                        emit(bc_enc_abc(BC_POP_SCOPE, 1));
                        --m_scope_depth;
                    }
                    if (lifted) leave_lift(lift_reg, lift_cursor);
                    return;
                }

                void emit_switch(const varvec& _n, uint_16 _dst, bool _discard) {
                    uint_16 mark = reg_mark();
                    bool pure_cases = true;
                    for (size_t i = 2; i < _n.size(); ++i) {
                        const varvec& cn = _n[i].to<varvec>();
                        if (!cn.empty() && cn[0].is<OPTYPE>() &&
                            static_cast<op_enum>(cn[0].to<OPTYPE>()) == O_CASE &&
                            !is_pure_expr(cn[1])) {
                            pure_cases = false;
                            break;
                        }
                    }
                    uint_16 test_r = 0;
                    if (pure_cases) {
                        test_r = emit_operand(_n[1]);
                    } else {
                        test_r = alloc_reg();
                        emit_arg(_n[1], test_r);
                    }
                    if (!_discard) emit(bc_enc_abc(BC_LOADNULL, _dst));

                    loop_ctx ctx;
                    ctx.is_switch = true;
                    ctx.body_scope_depth = m_scope_depth;
                    m_loops.push_back(ctx);

                    std::vector<uint_32> done_jmps;
                    const varvec* default_body = nullptr;
                    uint_16 case_r = alloc_reg();
                    uint_16 cmp_r = alloc_reg();

                    for (size_t i = 2; i < _n.size(); ++i) {
                        const varvec& cn = _n[i].to<varvec>();
                        if (cn.empty() || !cn[0].is<OPTYPE>()) continue;
                        op_enum cop = static_cast<op_enum>(cn[0].to<OPTYPE>());
                        if (cop == O_CASE) {
                            emit_arg(cn[1], case_r);
                            // F=1 on BC_EQ: switch same-type equality (never throws on type mismatch)
                            emit(bc_enc_abc(BC_EQ, cmp_r, test_r, case_r, 1));
                            uint_32 jf = emit_jmp(BC_JMP_IF_NOT, cmp_r);
                            m_discard_result = _discard;
                            emit_arg(cn[2], _dst);
                            m_discard_result = false;
                            done_jmps.push_back(emit_jmp(BC_JMP));
                            patch_jmp(jf, cur_pc());
                        } else if (cop == O_DEFAULT && !default_body) {
                            default_body = &cn[1].to<varvec>();
                        }
                    }

                    if (default_body) {
                        m_discard_result = _discard;
                        emit_node(*default_body, _dst);
                        m_discard_result = false;
                    }

                    uint_32 end_pc = cur_pc();
                    patch_list(done_jmps, end_pc);
                    patch_list(m_loops.back().break_patches, end_pc);
                    m_loops.pop_back();
                    free_to(mark);
                    return;
                }

                void emit_index(const varvec& _n, uint_16 _dst) {
                    std::string vname;
                    // Fast zero-copy path: v[idx]
                    if (_n.size() == 3 && _n[1].is_vec() &&
                        is_load_name(_n[1].to<varvec>(), vname)) {
                        int_32 slot = find_local(vname);
                        if (slot >= 0) {
                            uint_16 s = static_cast<uint_16>(slot);
                            uint_16 mark = reg_mark();
                            uint_16 idx_r = emit_operand(_n[2]);
                            emit(bc_enc_abc(BC_INDEX_GET, _dst, s, idx_r, is_ref_slot(s) ? 1u : 0u));
                            free_to(mark);
                            return;
                        }
                        uint_16 mark = reg_mark();
                        uint_16 base = alloc_regs(2);
                        emit_arg(_n[2], static_cast<uint_16>(base + 1));
                        uint_32 k = add_const_str(vname);
                        emit(bc_enc_abx(BC_GET_INDEX_VAR, base, k, 1));
                        emit(bc_enc_abc(BC_MOV, _dst, base));
                        free_to(mark);
                        return;
                    }
                    // Index chain: evaluate keys left to right before reading the base container
                    std::vector<const varvec*> chain;
                    const varvec* cur = &_n;
                    while (!cur->empty() && (*cur)[0].is<OPTYPE>() &&
                           static_cast<op_enum>((*cur)[0].to<OPTYPE>()) == O_INDEX) {
                        chain.push_back(cur);
                        cur = &(*cur)[1].to<varvec>();
                    }
                    uint_16 mark = reg_mark();
                    uint_16 keys_base = alloc_regs(static_cast<uint_16>(chain.size()));
                    for (size_t i = 0; i < chain.size(); ++i) {
                        emit_arg((*chain[chain.size() - 1 - i])[2],
                                 static_cast<uint_16>(keys_base + i));
                    }
                    emit_node(*cur, _dst);
                    for (size_t i = 0; i < chain.size(); ++i) {
                        uint_8 f = (i + 1 < chain.size()) ? 2u : 0u;
                        emit(bc_enc_abc(BC_INDEX_GET, _dst, _dst,
                                        static_cast<uint_16>(keys_base + i), f));
                    }
                    free_to(mark);
                    return;
                }

                void emit_slice(const varvec& _n, uint_16 _dst) {
                    // Bounds evaluate before the container is read
                    uint_16 mark = reg_mark();
                    uint_16 base = alloc_regs(4);
                    auto emit_bound = [&](size_t _idx, uint_16 _r) {
                        if (_n.size() > _idx && !_n[_idx].null()) emit_arg(_n[_idx], _r);
                        else emit(bc_enc_abc(BC_LOADNULL, _r));
                    };
                    emit_bound(2, static_cast<uint_16>(base + 1));
                    emit_bound(3, static_cast<uint_16>(base + 2));
                    emit_bound(4, static_cast<uint_16>(base + 3));
                    emit_arg(_n[1], base);
                    emit(bc_enc_abc(BC_SLICE_GET, _dst, base));
                    free_to(mark);
                    return;
                }

                void emit_def(const varvec& _n, uint_16 _dst) {
                    if (m_mod.protos.size() >= BC_MAX_PROTOS) {
                        set_error("Function prototype limit exceeded");
                        return;
                    }
                    uint_32 child_idx = static_cast<uint_32>(m_mod.protos.size());
                    m_mod.protos.emplace_back();
                    {
                        bc_proto& cp = m_mod.protos[child_idx];
                        cp.name = _n[1].to<std::string>();
                        const varvec& pnames = _n[2].to<varvec>();
                        const varmap* defmap = _n[3].is<varmap>() ? &_n[3].to<varmap>() : nullptr;
                        const varvec* refflags =
                            (_n.size() > 5 && _n[5].is_vec()) ? &_n[5].to<varvec>() : nullptr;
                        cp.params.reserve(pnames.size());
                        cp.param_flags.reserve(pnames.size());
                        bool any_def = false;
                        bool any_ref = false;
                        for (size_t i = 0; i < pnames.size(); ++i) {
                            const std::string& pn = pnames[i].to<std::string>();
                            cp.params.push_back(pn);
                            uint_8 pf = BCPF_NONE;
                            if (defmap && defmap->peek(pn) != nullptr) {
                                pf |= BCPF_HAS_DEF;
                                any_def = true;
                            }
                            if (refflags && i < refflags->size() && (*refflags)[i].to<bool>(false)) {
                                pf |= BCPF_IS_REF;
                                any_ref = true;
                            }
                            cp.param_flags.push_back(pf);
                        }
                        if (any_def) cp.flags |= BCF_HAS_DEFAULTS;
                        if (any_ref) cp.flags |= BCF_HAS_REF;
                    }

                    uint_16 clean_local_cnt = 0;
                    {
                        def_local_counter dlc;
                        const varmap* defmap = _n[3].is<varmap>() ? &_n[3].to<varmap>() : nullptr;
                        if (!dlc.count_def(m_mod.protos[child_idx].params, defmap,
                                           _n[4].to<varvec>(), m_err)) {
                            return;
                        }
                        clean_local_cnt = static_cast<uint_16>(dlc.total_locals);
                        m_mod.protos[child_idx].flags |= BCF_CLEAN;
                    }

                    proto_emitter child_pe(m_mod, child_idx, m_err, true, clean_local_cnt, this);
                    if (m_mod.protos[child_idx].flags & BCF_HAS_DEFAULTS) {
                        const varmap& defmap = _n[3].to<varmap>();
                        const size_t pcnt = m_mod.protos[child_idx].params.size();
                        for (size_t i = 0; i < pcnt; ++i) {
                            if (!(m_mod.protos[child_idx].param_flags[i] & BCPF_HAS_DEF)) continue;
                            const std::string pname = m_mod.protos[child_idx].params[i];
                            const variant* dp = defmap.peek(pname);
                            if (!dp) continue;
                            uint_32 skip_jmp =
                                child_pe.emit_jmp(BC_INIT_DEF, static_cast<uint_16>(i));
                            child_pe.emit_arg(*dp, static_cast<uint_16>(i));
                            child_pe.patch_jmp(skip_jmp, child_pe.cur_pc());
                        }
                    }
                    uint_16 ret_r = child_pe.alloc_reg();
                    child_pe.emit_body_inline(_n[4].to<varvec>(), ret_r);
                    child_pe.emit(bc_enc_abc(BC_RET, ret_r, 1));

                    if (m_is_clean && !m_mod.protos[child_idx].name.empty()) {
                        const std::string& dname = m_mod.protos[child_idx].name;
                        if (has_in_cur_scope(dname)) {
                            emit(bc_enc_abx(BC_VAR, 0, add_const_str(dname), 1));
                        } else {
                            uint_16 slot = m_local_cursor++;
                            emit(bc_enc_abx(BC_DEF, slot, child_idx, 1));
                            declare_local_reg(dname, slot, cur_pc(), false);
                        }
                    } else {
                        emit(bc_enc_abx(BC_DEF, 0, child_idx));
                    }
                    emit(bc_enc_abc(BC_LOADNULL, _dst));
                    return;
                }

                void emit_icall(const varvec& _n, uint_16 _dst, bool _value_call) {
                    if (_n.size() < 2) {
                        emit(bc_enc_abc(BC_LOADNULL, _dst));
                        return;
                    }
                    size_t argc = _n.size() - 2;
                    uint_16 mark = reg_mark();
                    uint_16 base = alloc_regs(static_cast<uint_16>(1 + argc));
                    varvec meta;
                    meta.reserve(argc);
                    for (size_t i = 0; i < argc; ++i) {
                        const variant& arg = _n[2 + i];
                        uint_16 r = static_cast<uint_16>(base + 1 + i);
                        if (arg.is_vec()) {
                            const varvec& av = arg.to<varvec>();
                            std::string bn;
                            if (is_load_name(av, bn)) {
                                int_32 slot = find_local(bn);
                                if (slot >= 0) {
                                    meta.push_back(variant(int_64(2 + slot)));
                                    continue;
                                }
                                emit(bc_enc_abc(BC_LOADNULL, r));
                                meta.push_back(variant(std::move(bn)));
                                continue;
                            }
                            if (!av.empty() && av[0].is<OPTYPE>() &&
                                static_cast<op_enum>(av[0].to<OPTYPE>()) == O_UNPACK) {
                                emit_arg(av[1], r);
                                meta.push_back(variant(int_64(1)));
                                continue;
                            }
                        }
                        emit_arg(arg, r);
                        meta.push_back(variant(int_64(0)));
                    }
                    // Callee expression evaluates after args
                    emit_arg(_n[1], base);
                    uint_32 mk = add_const_raw(variant(std::move(meta)));
                    emit(bc_enc_abx(BC_ICALL, base, mk, _value_call ? 1u : 0u));
                    emit(bc_enc_abc(BC_MOV, _dst, base));
                    free_to(mark);
                    return;
                }

                void emit_try(const varvec& _n, uint_16 _dst) {
                    const varvec& catch_node = _n[2].to<varvec>();
                    const std::string& catch_name = catch_node[1].to<std::string>();

                    uint_32 pc_start = cur_pc();
                    ++m_try_depth;
                    emit_arg(_n[1], _dst);
                    --m_try_depth;
                    uint_32 pc_end = cur_pc();
                    uint_32 jmp_done = emit_jmp(BC_JMP);

                    uint_32 catch_pc = cur_pc();
                    if (m_is_clean) {
                        push_local_scope();
                        uint_32 catch_slot = BC_NO_CATCH_VAR;
                        if (!catch_name.empty()) {
                            uint_16 slot = m_local_cursor++;
                            declare_local_reg(catch_name, slot, catch_pc);
                            catch_slot = slot;
                        }
                        proto().handlers.push_back(
                            {pc_start, pc_end, catch_pc, catch_slot, m_foreach_depth});
                        emit_arg(catch_node[2], _dst);
                        pop_local_scope();
                        patch_jmp(jmp_done, cur_pc());
                        return;
                    }

                    uint_32 catch_var_k =
                        catch_name.empty() ? BC_NO_CATCH_VAR : add_const_str(catch_name);
                    uint_16 saved_scope = m_scope_depth;
                    // Inner try blocks finish first, so linear scan finds innermost handler first
                    proto().handlers.push_back(
                        {pc_start, pc_end, catch_pc, catch_var_k, saved_scope});

                    ++m_scope_depth;
                    emit_arg(catch_node[2], _dst);
                    emit(bc_enc_abc(BC_POP_SCOPE, 1));
                    --m_scope_depth;
                    patch_jmp(jmp_done, cur_pc());
                    return;
                }

                void emit_trap(const varvec& _n, uint_16 _dst) {
                    uint_32 here_k = add_const_raw(_n[1]);
                    if (_n.size() == 2) {
                        emit(bc_enc_abx(BC_TRAP, 0, here_k, 0));
                    } else if (_n.size() == 3) {
                        // F=2: skip evaluating trap args when no hook is installed
                        uint_32 skip_nh = emit_jmp(BC_TRAP, 0, 2);
                        uint_16 mark = reg_mark();
                        uint_16 ar = alloc_reg();
                        emit_arg(_n[2], ar);
                        emit(bc_enc_abx(BC_TRAP, ar, here_k, 1));
                        free_to(mark);
                        patch_jmp(skip_nh, cur_pc());
                    } else if (_n.size() >= 4) {
                        uint_32 skip_nh = emit_jmp(BC_TRAP, 0, 2);
                        uint_16 mark = reg_mark();
                        uint_16 cr = alloc_reg();
                        emit_arg(_n[2], cr);
                        uint_32 jf = emit_jmp(BC_JMP_IF_NOT, cr);
                        uint_16 ar = alloc_reg();
                        emit_arg(_n[3], ar);
                        emit(bc_enc_abx(BC_TRAP, ar, here_k, 1));
                        patch_jmp(jf, cur_pc());
                        free_to(mark);
                        patch_jmp(skip_nh, cur_pc());
                    }
                    emit(bc_enc_abc(BC_LOADNULL, _dst));
                    return;
                }

                static bool node_declares_in_cur_scope(const variant& _v) {
                    if (!_v.is_vec()) return false;
                    const varvec& n = _v.to<varvec>();
                    if (n.empty()) return false;
                    size_t start = 0;
                    if (n[0].is<OPTYPE>()) {
                        op_enum op = static_cast<op_enum>(n[0].to<OPTYPE>());
                        if (op == O_VAR || op == O_DEF || op == O_IMPORT || op == O_LINK ||
                            op == O_EVAL)
                            return true;
                        // Nested scope-creating statements own their own frame
                        if (op == O_BLOCK || op == O_FOR || op == O_WHILE || op == O_FOREACH)
                            return false;
                        start = 1;
                    }
                    for (size_t i = start; i < n.size(); ++i) {
                        if (node_declares_in_cur_scope(n[i])) return true;
                    }
                    return false;
                }

                static bool block_needs_scope(const varvec& _block) {
                    for (size_t i = 1; i < _block.size(); ++i) {
                        if (node_declares_in_cur_scope(_block[i])) return true;
                    }
                    return false;
                }

                void emit_node(const varvec& _n, uint_16 _dst) {
                    const bool discard = m_discard_result;
                    m_discard_result = false;
                    if (failed()) return;
                    if (_n.empty()) {
                        emit(bc_enc_abc(BC_LOADNULL, _dst));
                        return;
                    }
                    if (!_n[0].is<OPTYPE>()) {
                        emit_literal(_n[0], _dst);
                        return;
                    }

                    op_enum op = static_cast<op_enum>(_n[0].to<OPTYPE>());
                    switch (op) {
                    case O_NOP:
                        emit(bc_enc_abc(BC_LOADNULL, _dst));
                        break;

                    case O_PROGRAM:
                        emit_stmt_list(_n, 1, _dst);
                        break;

                    case O_BLOCK: {
                        if (use_local_regs()) {
                            push_local_scope();
                            emit_stmt_list(_n, 1, _dst, discard);
                            pop_local_scope();
                            break;
                        }
                        if (!block_needs_scope(_n)) {
                            emit_stmt_list(_n, 1, _dst, discard);
                            break;
                        }
                        uint_16 lift_reg = 0, lift_cursor = 0;
                        if (try_enter_lift(_n, lift_reg, lift_cursor)) {
                            push_local_scope();
                            emit_stmt_list(_n, 1, _dst, discard);
                            pop_local_scope();
                            leave_lift(lift_reg, lift_cursor);
                            break;
                        }
                        emit(bc_enc_abc(BC_PUSH_SCOPE, FF_NONE));
                        ++m_scope_depth;
                        emit_stmt_list(_n, 1, _dst, discard);
                        emit(bc_enc_abc(BC_POP_SCOPE, 1));
                        --m_scope_depth;
                        break;
                    }

                    case O_VAR: emit_var(_n, _dst); break;
                    case O_LOAD: {
                        if (_n.size() >= 2 && _n[1].is<std::string>()) {
                            const std::string& name = _n[1].to<std::string>();
                            int_32 slot = find_local(name);
                            if (slot >= 0) {
                                uint_16 s = static_cast<uint_16>(slot);
                                if (is_ref_slot(s))
                                    emit(bc_enc_abc(BC_GET_REF, _dst, s));
                                else if (_dst != s)
                                    emit(bc_enc_abc(BC_MOV, _dst, s));
                                break;
                            }
                            upval_ref uv = find_upval(name);
                            if (uv.found) {
                                emit(bc_enc_abc(BC_GET_UPVAL, _dst, uv.depth, uv.slot));
                                break;
                            }
                            uint_32 k = add_const_str(name);
                            emit(bc_enc_abx(BC_GET_VAR, _dst, k));
                        } else {
                            emit(bc_enc_abc(BC_LOADNULL, _dst));
                        }
                        break;
                    }

                    case O_ILOAD: {
                        uint_16 mark = reg_mark();
                        uint_16 r = alloc_reg();
                        emit_arg(_n[1], r);
                        emit(bc_enc_abc(BC_GET_IVAR, _dst, r));
                        free_to(mark);
                        break;
                    }

                    case O_STORE: emit_store(_n, _dst); break;
                    case O_REMOVE: emit_remove(_n, _dst); break;
                    case O_IF: {
                        uint_16 mark = reg_mark();
                        uint_16 cond_r = emit_operand(_n[1]);
                        uint_32 jf = emit_jmp(BC_JMP_IF_NOT, cond_r);
                        free_to(mark);
                        m_discard_result = discard;
                        emit_arg(_n[2], _dst);
                        m_discard_result = false;
                        if (_n.size() > 3) {
                            uint_32 je = emit_jmp(BC_JMP);
                            patch_jmp(jf, cur_pc());
                            m_discard_result = discard;
                            emit_arg(_n[3], _dst);
                            m_discard_result = false;
                            patch_jmp(je, cur_pc());
                        } else if (!discard) {
                            uint_32 je = emit_jmp(BC_JMP);
                            patch_jmp(jf, cur_pc());
                            emit(bc_enc_abc(BC_LOADNULL, _dst));
                            patch_jmp(je, cur_pc());
                        } else {
                            patch_jmp(jf, cur_pc());
                        }
                        break;
                    }

                    case O_TERNARY: {
                        uint_16 mark = reg_mark();
                        uint_16 cond_r = emit_operand(_n[1]);
                        uint_32 jf = emit_jmp(BC_JMP_IF_NOT, cond_r);
                        free_to(mark);
                        emit_arg(_n[2], _dst);
                        uint_32 je = emit_jmp(BC_JMP);
                        patch_jmp(jf, cur_pc());
                        emit_arg(_n[3], _dst);
                        patch_jmp(je, cur_pc());
                        break;
                    }

                    case O_COMMA: {
                        uint_16 mark = reg_mark();
                        uint_16 discard = alloc_reg();
                        emit_arg(_n[1], discard);
                        free_to(mark);
                        emit_arg(_n[2], _dst);
                        break;
                    }

                    case O_AND: {
                        emit_arg(_n[1], _dst);
                        uint_32 jf = emit_jmp(BC_JMP_IF_NOT, _dst);
                        emit_arg(_n[2], _dst);
                        uint_32 jf2 = emit_jmp(BC_JMP_IF_NOT, _dst);
                        emit(bc_enc_abc(BC_LOADBOOL, _dst, 1));
                        uint_32 je = emit_jmp(BC_JMP);
                        uint_32 false_pc = cur_pc();
                        patch_jmp(jf, false_pc);
                        patch_jmp(jf2, false_pc);
                        emit(bc_enc_abc(BC_LOADBOOL, _dst, 0));
                        patch_jmp(je, cur_pc());
                        break;
                    }

                    case O_OR: {
                        emit_arg(_n[1], _dst);
                        uint_32 jt = emit_jmp(BC_JMP_IF, _dst);
                        emit_arg(_n[2], _dst);
                        uint_32 jt2 = emit_jmp(BC_JMP_IF, _dst);
                        emit(bc_enc_abc(BC_LOADBOOL, _dst, 0));
                        uint_32 je = emit_jmp(BC_JMP);
                        uint_32 true_pc = cur_pc();
                        patch_jmp(jt, true_pc);
                        patch_jmp(jt2, true_pc);
                        emit(bc_enc_abc(BC_LOADBOOL, _dst, 1));
                        patch_jmp(je, cur_pc());
                        break;
                    }

                    case O_WHILE: emit_while(_n, _dst, discard); break;
                    case O_FOR: emit_for(_n, _dst, discard); break;
                    case O_FOREACH: emit_foreach(_n, _dst, discard); break;
                    case O_SWITCH: emit_switch(_n, _dst, discard); break;
                    case O_BREAK: {
                        if (m_loops.empty()) {
                            // Top-level break outside loop/switch is a no-op
                            emit(bc_enc_abc(BC_LOADNULL, _dst));
                            break;
                        }
                        loop_ctx& ctx = m_loops.back();
                        if (m_scope_depth > ctx.body_scope_depth)
                            emit(bc_enc_abc(BC_POP_SCOPE,
                                            static_cast<uint_16>(m_scope_depth -
                                                                 ctx.body_scope_depth)));
                        ctx.break_patches.push_back(emit_jmp(BC_JMP));
                        break;
                    }

                    case O_CONTINUE: {
                        loop_ctx* target = nullptr;
                        for (size_t i = m_loops.size(); i > 0; --i) {
                            if (!m_loops[i - 1].is_switch) {
                                target = &m_loops[i - 1];
                                break;
                            }
                        }
                        if (!target) {
                            emit(bc_enc_abc(BC_LOADNULL, _dst));
                            break;
                        }
                        if (m_scope_depth > target->body_scope_depth)
                            emit(bc_enc_abc(BC_POP_SCOPE,
                                            static_cast<uint_16>(m_scope_depth -
                                                                 target->body_scope_depth)));
                        target->continue_patches.push_back(emit_jmp(BC_JMP));
                        break;
                    }

                    case O_INDEX: emit_index(_n, _dst); break;
                    case O_SLICE: emit_slice(_n, _dst); break;
                    case O_INT: emit_type_cast(BC_CAST_INT, _n, _dst); break;
                    case O_FLOAT: emit_type_cast(BC_CAST_FLOAT, _n, _dst); break;
                    case O_STRING: emit_type_cast(BC_CAST_STRING, _n, _dst); break;
                    case O_BOOL: emit_type_cast(BC_CAST_BOOL, _n, _dst); break;
                    case O_BYTES: emit_type_cast(BC_CAST_BYTES, _n, _dst); break;
                    case O_TYPE: emit_type_cast(BC_CAST_TYPE, _n, _dst); break;
                    case O_VEC: emit_seq_lit(BC_NEW_VEC, BC_CAST_VEC, _n, _dst); break;
                    case O_LST: emit_seq_lit(BC_NEW_LST, BC_CAST_LST, _n, _dst); break;

                    case O_MAP: {
                        if (_n.size() <= 2 || (_n.size() % 2 == 0)) {
                            emit_type_cast(BC_CAST_MAP, _n, _dst);
                            break;
                        }
                        uint_16 mark = reg_mark();
                        uint_16 pairs = static_cast<uint_16>((_n.size() - 1) / 2);
                        uint_16 base = alloc_regs(static_cast<uint_16>(pairs * 2));
                        for (size_t i = 1; i < _n.size(); ++i)
                            emit_arg(_n[i], static_cast<uint_16>(base + i - 1));
                        emit(bc_enc_abc(BC_NEW_MAP, _dst, base, pairs));
                        free_to(mark);
                        break;
                    }

                    case O_UPLUS: emit_unary(BC_UPLUS, _n, _dst); break;
                    case O_UMINUS: emit_unary(BC_UMINUS, _n, _dst); break;
                    case O_BIT_NEG: emit_unary(BC_BIT_NEG, _n, _dst); break;
                    case O_NOT: emit_unary(BC_NOT, _n, _dst); break;

                    case O_PRE_INC: emit_inc_dec(BC_PRE_INC_VAR, _n, _dst); break;
                    case O_PRE_DEC: emit_inc_dec(BC_PRE_DEC_VAR, _n, _dst); break;
                    case O_POST_INC: emit_inc_dec(BC_POST_INC_VAR, _n, _dst); break;
                    case O_POST_DEC: emit_inc_dec(BC_POST_DEC_VAR, _n, _dst); break;

                    case O_ADD: emit_binary(BC_ADD, _n, _dst); break;
                    case O_SUB: emit_binary(BC_SUB, _n, _dst); break;
                    case O_MUL: emit_binary(BC_MUL, _n, _dst); break;
                    case O_DIV: emit_binary(BC_DIV, _n, _dst); break;
                    case O_MOD: emit_binary(BC_MOD, _n, _dst); break;
                    case O_LSHIFT: emit_binary(BC_LSHIFT, _n, _dst); break;
                    case O_RSHIFT: emit_binary(BC_RSHIFT, _n, _dst); break;
                    case O_BIT_AND: emit_binary(BC_BIT_AND, _n, _dst); break;
                    case O_BIT_OR: emit_binary(BC_BIT_OR, _n, _dst); break;
                    case O_BIT_XOR: emit_binary(BC_BIT_XOR, _n, _dst); break;
                    case O_EQ: emit_binary(BC_EQ, _n, _dst); break;
                    case O_NE: emit_binary(BC_NE, _n, _dst); break;
                    case O_LT: emit_binary(BC_LT, _n, _dst); break;
                    case O_GT: emit_binary(BC_GT, _n, _dst); break;
                    case O_LE: emit_binary(BC_LE, _n, _dst); break;
                    case O_GE: emit_binary(BC_GE, _n, _dst); break;

                    case O_ASS_ADD: emit_ass_op(BC_ASS_ADD, _n, _dst, discard); break;
                    case O_ASS_SUB: emit_ass_op(BC_ASS_SUB, _n, _dst, discard); break;
                    case O_ASS_MUL: emit_ass_op(BC_ASS_MUL, _n, _dst, discard); break;
                    case O_ASS_DIV: emit_ass_op(BC_ASS_DIV, _n, _dst, discard); break;
                    case O_ASS_MOD: emit_ass_op(BC_ASS_MOD, _n, _dst, discard); break;
                    case O_ASS_LSHIFT: emit_ass_op(BC_ASS_LSHIFT, _n, _dst, discard); break;
                    case O_ASS_RSHIFT: emit_ass_op(BC_ASS_RSHIFT, _n, _dst, discard); break;
                    case O_ASS_BIT_AND: emit_ass_op(BC_ASS_BIT_AND, _n, _dst, discard); break;
                    case O_ASS_BIT_OR: emit_ass_op(BC_ASS_BIT_OR, _n, _dst, discard); break;
                    case O_ASS_BIT_XOR: emit_ass_op(BC_ASS_BIT_XOR, _n, _dst, discard); break;

                    case O_DEF: emit_def(_n, _dst); break;
                    case O_RETURN: {
                        if (_n.size() > 1) {
                            uint_16 mark = reg_mark();
                            uint_16 rr = emit_operand(_n[1]);
                            emit(bc_enc_abc(BC_RET, rr, 1));
                            free_to(mark);
                        } else {
                            emit(bc_enc_abc(BC_RET, 0, 0));
                        }
                        break;
                    }

                    case O_CALL: {
                        if (_n.size() < 2) {
                            emit(bc_enc_abc(BC_LOADNULL, _dst));
                            break;
                        }
                        if (_n[1].is<std::string>()) {
                            emit_call_with_target(BC_CALL, _n[1], _n, 2, _dst, true);
                        } else {
                            // Non-string callee: evaluate args then callee expression via emit_icall
                            emit_icall(_n, _dst, true);
                        }
                        break;
                    }

                    case O_TCALL: {
                        if (_n.size() < 2) {
                            emit(bc_enc_abc(BC_LOADNULL, _dst));
                            emit(bc_enc_abc(BC_RET, _dst, 1));
                            break;
                        }
                        emit_call_with_target(BC_TCALL, _n[1], _n, 2, _dst, true);
                        // Return edge for fallback (BCF_HAS_REF or shadowed def); skipped on true TCO
                        emit(bc_enc_abc(BC_RET, _dst, 1));
                        break;
                    }

                    case O_NCALL: {
                        if (_n.size() < 2) {
                            emit(bc_enc_abc(BC_LOADNULL, _dst));
                            break;
                        }
                        emit_call_with_target(BC_NCALL, _n[1], _n, 2, _dst, true);
                        break;
                    }

                    case O_ICALL: emit_icall(_n, _dst, false); break;
                    case O_EXCALL: {
                        if (_n.size() < 2) {
                            emit(bc_enc_abc(BC_LOADNULL, _dst));
                            break;
                        }
                        emit_call_with_target(BC_EXCALL, _n[1], _n, 2, _dst, true);
                        break;
                    }

                    case O_ECONST: {
                        uint_32 k = add_const_str(_n[1].to<std::string>());
                        emit(bc_enc_abx(BC_ECONST, _dst, k));
                        break;
                    }

                    case O_DOT: {
                        uint_16 act_depth = 0;
                        std::string act_name;
                        if (is_act_load_name(_n, act_depth, act_name)) {
                            upval_ref uv = find_upval(act_name, act_depth);
                            if (uv.found) {
                                emit(bc_enc_abc(BC_GET_UPVAL, _dst, uv.depth, uv.slot));
                                break;
                            }
                        }
                        uint_32 k = add_const_raw(variant(_n));
                        emit(bc_enc_abx(BC_DOT_GET, _dst, k));
                        break;
                    }

                    case O_IMPORT: emit_import_link(BC_IMPORT, _n, _dst); break;
                    case O_LINK: emit_import_link(BC_LINK, _n, _dst); break;
                    case O_ENV: emit_vararg_op(BC_ENV, _n, _dst); break;
                    case O_TRY: emit_try(_n, _dst); break;
                    case O_THROW: {
                        uint_16 mark = reg_mark();
                        uint_16 r = alloc_reg();
                        emit_arg(_n[1], r);
                        emit(bc_enc_abc(BC_THROW, r));
                        free_to(mark);
                        break;
                    }

                    case O_HERE: {
                        if (_n.size() > 1) {
                            uint_32 k = add_const_raw(_n[1]);
                            emit(bc_enc_abx(BC_HERE, _dst, k));
                        } else {
                            emit(bc_enc_abc(BC_LOADNULL, _dst));
                        }
                        break;
                    }

                    case O_TRAP: emit_trap(_n, _dst); break;
                    case O_EVAL: emit_vararg_op(BC_EVAL, _n, _dst); break;
                    case O_YIELD: emit_vararg_op(BC_YIELD, _n, _dst); break;
                    case O_UNPACK: {
                        // Bare spread outside call args throws TypeError at runtime
                        emit(bc_enc_abc(BC_UNPACK, _dst));
                        break;
                    }

                    default:
                        set_error(std::string("Unsupported AST op in emitter: ") +
                                  s_op_names[static_cast<size_t>(op)]);
                        break;
                    }
                }


            private:
                bc_module& m_mod;
                uint_32 m_proto_idx = 0;
                std::string& m_err;
                uint_16 m_next_reg = 0;
                uint_16 m_scope_depth = 0;
                uint_16 m_foreach_depth = 0;
                uint_16 m_lift_depth = 0;
                uint_16 m_try_depth = 0;
                bool m_is_clean = false;
                const proto_emitter* m_parent = nullptr;
                uint_16 m_num_locals = 0;
                uint_16 m_local_cursor = 0;
                std::vector<local_scope> m_local_scopes;
                std::vector<loop_ctx> m_loops;
                std::unordered_map<std::string, uint_32> m_str_consts;
                src_pos m_pending_pos;
                bool m_has_pending_pos = false;
                bool m_discard_result = false;
            };

        }

        bool emit_module(const varvec& _ast, bc_module& _out, emit_error* _err, bool _optimize) {
            bc_module mod;
            mod.protos.resize(1);
            std::string err_msg;
            proto_emitter pe(mod, 0, err_msg);

            uint_16 ret_r = pe.alloc_reg();
            pe.emit_node(_ast, ret_r);
            pe.emit(bc_enc_abc(BC_RET, ret_r, 1));

            if (pe.failed()) {
                if (_err) _err->message = err_msg;
                return false;
            }
            if (_optimize) opt_module(mod);
            for (size_t i = 0; i < mod.protos.size(); ++i) mod.protos[i].uid = bc_next_proto_uid();
            _out = std::move(mod);
            return true;
        }

    }
}
