/*****************************************************************/ /**
 * \file   ascript_base.h
 * \brief  Script base types — shared by walk, resmng, fwrap
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#ifndef _ALEXIS_SCRIPT_BASE_H_
#define _ALEXIS_SCRIPT_BASE_H_

#include "abase.h"
#include "amap.h"
#include "arefcount.h"
#include "ascript.h"
#include "ascript_enum.h"
#include "ascript_map.h"
#include "autility.h"
#include <atomic>
#include <cstddef>
#include <deque>
#include <iterator>
#include <list>
#include <mutex>
#include <new>
#include <string>
#include <vector>

namespace alx {
    namespace script {

        // Register stack page size: 256 * sizeof(variant) (16 B) = 4 KiB (1 OS page)
        static constexpr uint_32 VM_REG_PAGE_SLOTS = 256;
        static constexpr size_t VM_REG_KEEP_SPARE = 2;

        struct link_area;
        struct bc_module;
        struct bc_proto;
        struct vm_state;
        class impl_import;

        // Probe register frame lexical chain from _from_vm (-1 = top): >0 hit (_out set), 0 boundary miss (_home set), <0 non-clean
        int vm_find_in_vm_chain(vm_state* _vm, int_32 _from_vm, const std::string& _name,
                                variant*& _out, int_32& _home);
        // Probe top register frame in _vm: >0 hit local slot (_out set), 0 clean boundary miss (_home set), <0 non-clean
        int vm_find_top_clean_local(vm_state* _vm, const std::string& _name, variant*& _out,
                                    int_32& _home);
        // Resolve ^ (O_ACT) parent frame from _from (-1 = top, <= -2 = vm frame): returns encoded act_base or -1 if non-clean
        int_32 vm_act_parent(vm_state* _vm, int_32 _from);
        bool vm_has_active_clean_frame(vm_state* _vm, const impl_import* _ent);
        // Probe clean register frame anchored at _scope_depth (used by eval inside clean functions)
        int vm_find_clean_local_at_scope(vm_state* _vm, size_t _scope_depth,
                                         const std::string& _name, variant*& _out, int_32& _home);

        // m_is_def selects bytecode def (m_mod/m_proto) vs native (m_fn); pointers borrow module storage
        class call_able {
        public:
            call_able() = default;
            call_able(const bc_module* mod, const bc_proto* proto)
                : m_is_def(true), m_mod(mod), m_proto(proto) {}
            call_able(native_func fn) : m_is_def(false), m_fn(fn) {}

            // A callable is not a value — a facet of its owner, not an entity: any copy is refused here,
            // wherever the walk attempts one
            call_able(const call_able&) {
                throw script_exception{error_type::TypeError,
                                       std::string("function cannot be read as a value")};
            }
            call_able(call_able&&) = default;
            call_able& operator=(call_able&&) = default;
            call_able& operator=(const call_able&) = delete;

            /// The engine's own duplication — the only route that may copy a callable
            static call_able* clone(const call_able& _o) {
                call_able* c = new call_able();
                c->m_is_def = _o.m_is_def;
                if (_o.m_is_def) {
                    c->m_mod = _o.m_mod;
                    c->m_proto = _o.m_proto;
                } else {
                    c->m_fn = _o.m_fn;
                }
                c->m_area = _o.m_area;
                c->home = _o.home;
                c->home_vm = _o.home_vm;
                c->home_pc = _o.home_pc;
                return c;
            }

            bool is_def() const { return m_is_def; }
            bool is_native() const { return !m_is_def; }
            bool is_bc() const { return m_is_def && m_proto != nullptr; }

            bool m_is_def = true;
            native_func m_fn = nullptr;
            const bc_module* m_mod = nullptr;
            const bc_proto* m_proto = nullptr;
            link_area* m_area = nullptr;
            // frame index this def was declared in; -1 = module top level
            int_32 home = -1;
            // register frame index this def was declared in; -1 = not in a register frame
            int_32 home_vm = -1;
            // PC in home_vm at declaration time (scopes later sibling blocks out of lexical chain)
            uint_32 home_pc = 0;
        };

        struct link_area {
            anyptr m_object;
            // each value is an anyptr holding a call_able, keyed by native method name
            script_map_readmore<std::string, variant> m_natives;

            link_area() = default;
            // An area belongs to its instance — like a callable it is not a value, and any copy is refused
            link_area(const link_area&) {
                throw script_exception{error_type::TypeError, std::string("link area cannot be copied")};
            }
            link_area(link_area&&) = default;
            link_area& operator=(link_area&&) = default;
            link_area& operator=(const link_area&) = delete;

            /// The engine's own duplication: the copy's natives are rebuilt and re-point at the copy,
            /// so a cloned store never reaches the original's host object
            static link_area* clone(const link_area& _o) {
                auto_delete<link_area> guard(new link_area());
                link_area* a = guard.get();
                a->m_object = _o.m_object;
                for (const auto& n : _o.m_natives) {
                    if (n.second.is<anyptr>()) {
                        if (auto* ca = anyptr_ex<call_able>::as(n.second.to<anyptr>())) {
                            call_able* c = call_able::clone(*ca);
                            c->m_area = a;
                            a->m_natives[n.first] = variant(anyptr_ex<call_able>::make(c));
                            continue;
                        }
                    }
                    a->m_natives[n.first] = n.second;
                }
                return guard.take();
            }
        };

        struct data_store {
            // deque keeps element addresses stable across push_back so ref params to top-level vars never dangle
            std::deque<variant> m_data;
            script_map_readmore<std::string, size_t> m_map;
            std::vector<size_t> m_free;
            // bumped on remove()/clear() so frame-cached root indices can detect slot recycling in O(1)
            uint_64 m_remove_ver = 0;

            void clear() {
                m_data.clear();
                m_map.clear();
                m_free.clear();
                ++m_remove_ver;
            }

            variant* find(const std::string& _name) {
                const size_t* idx = m_map.peek(_name);
                if (!idx) return nullptr;
                return (*idx < m_data.size()) ? &m_data[*idx] : nullptr;
            }

            variant* find_idx(const std::string& _name, size_t& _idx) {
                const size_t* idx = m_map.peek(_name);
                if (!idx || *idx >= m_data.size()) return nullptr;
                _idx = *idx;
                return &m_data[*idx];
            }

            variant* store(const std::string& _name, const variant& _val) {
                if (m_map.peek(_name))
                    throw script_exception{error_type::NameError,
                                           std::string("duplicate variable: ") + _name};
                size_t idx;
                if (!m_free.empty()) {
                    idx = m_free.back();
                    m_free.pop_back();
                    m_data[idx] = _val;
                } else {
                    idx = m_data.size();
                    m_data.push_back(_val);
                }
                m_map[_name] = idx;
                return &m_data[idx];
            }

            variant* store(const std::string& _name, variant&& _val) {
                if (m_map.peek(_name))
                    throw script_exception{error_type::NameError,
                                           std::string("duplicate variable: ") + _name};
                size_t idx;
                if (!m_free.empty()) {
                    idx = m_free.back();
                    m_free.pop_back();
                    m_data[idx] = std::move(_val);
                } else {
                    idx = m_data.size();
                    m_data.push_back(std::move(_val));
                }
                m_map[_name] = idx;
                return &m_data[idx];
            }

            bool contain(const std::string& _name) const {
                return m_map.peek(_name) != nullptr;
            }

            // freed slots are recycled by a later store(), so a variant* held across both calls can alias another variable
            bool remove(const std::string& _name) {
                auto it = m_map.find(_name);
                if (it == m_map.end()) return false;
                m_data[it->second] = variant();
                m_free.push_back(it->second);
                m_map.erase(it);
                ++m_remove_ver;
                return true;
            }
        };

        class res_mng;
        class mod_mng;
        class fly_import;
        class fly_link;
        class impl_import;
        class impl_link;
        struct ast_resource;
        struct link_resource;

        class impl_import {
        public:
            fly_import* m_fly = nullptr;
            mod_mng* m_mng = nullptr;
            data_store m_store;
            std::vector<std::string> m_env_paths;

            impl_import* m_parent = nullptr;
            std::string m_alias;

            impl_import() = default;

            impl_import(impl_import&&) noexcept = default;
            impl_import& operator=(impl_import&&) noexcept = default;

            // deep copy takes its own fly reference, released by the dtor
            impl_import(const impl_import& _o);
            impl_import& operator=(const impl_import& _o);

            ~impl_import();
        };

        class impl_link {
        public:
            fly_link* m_fly = nullptr;
            mod_mng* m_mng = nullptr;
            data_store m_store;

            impl_import* m_parent = nullptr;
            std::string m_alias;

            impl_link() = default;

            impl_link(impl_link&&) noexcept = default;
            impl_link& operator=(impl_link&&) noexcept = default;

            // deep copy takes its own fly reference, released by the dtor
            impl_link(const impl_link& _o);
            impl_link& operator=(const impl_link& _o);

            ~impl_link();
        };

        class fly_import {
        public:
            uint_64 m_id;
            std::string m_path;
            ast_resource* m_ast = nullptr;
            // the template root: the init walk runs directly on it, so what that walk binds as a parent
            // (a nested import / link) stays valid for as long as the fly is pooled
            impl_import m_root;

            ref_count m_ref;

            // init gate: written only by the owning engine, deliberately not atomic
            bool m_init_done = false;
            bool m_bad = false;
            error_type m_err_type = error_type::UnknownError;
            std::string m_err_value;
        };

        // One type registration collected by a link's load entry; committed only when the entry returns
        struct type_reg {
            uint_64 m_rid;
            const char* m_name;
            std::string (*m_desc)(const anyptr&);
            variant (*m_view)(const anyptr&);
        };

        class fly_link {
        public:
            uint_64 m_id;
            std::string m_path;
            link_resource* m_link = nullptr;
            data_store m_store;
            // type ids this module registered in this engine; dropped together with the fly
            std::vector<uint_64> m_types;

            ref_count m_ref;

            // init gate: written only by the owning engine, deliberately not atomic
            bool m_init_done = false;
            bool m_bad = false;
            error_type m_err_type = error_type::UnknownError;
            std::string m_err_value;
        };

        // a module handle belongs to the entity that holds it: every binding site stamps the slot it just wrote
        inline void bind_owner(const variant& _val, impl_import* _owner) {
            if (!_owner || !_val.is<anyptr>()) return;
            const anyptr& ap = _val.to<anyptr>();
            if (auto* imp = anyptr_ex<impl_import>::as(ap)) imp->m_parent = _owner;
            else if (auto* lnk = anyptr_ex<impl_link>::as(ap)) lnk->m_parent = _owner;
        }

        class walker;

        // pop_frame clears only the flags a frame owns: loops take BREAK|CONT, eval and function frames all four, blocks none
        enum frame_flag : uint_8 {
            FF_NONE = 0,
            FF_RET = 1 << 0,
            FF_BREAK = 1 << 1,
            FF_CONT = 1 << 2,
            FF_TAIL = 1 << 3,
            FF_CTRL_MASK = FF_RET | FF_BREAK | FF_CONT | FF_TAIL,
        };

        // row/col are 1-based; row 0 means no position has been recorded
        struct src_pos {
            uint_32 row = 0;
            uint_32 col = 0;
            uint_32 ofst = 0;
        };

        struct scope_frame {
            // high bit marks a promoted entity-store (root) index in var_map, never a frame-owned slot
            static constexpr uint_64 ROOT_TAG = uint_64(1) << 63;
            static constexpr bool is_root_tag(uint_64 _vi) { return (_vi & ROOT_TAG) != 0; }

            impl_import* ent = nullptr;
            size_t base = 0;
            // stamped once at frame creation; ROOT_TAG cache entries stay valid while equal to ent->m_store.m_remove_ver
            uint_64 root_ver = 0;
            bool dirty = false;
            // free slot offsets relative to base (data_store::m_free holds absolute indices)
            std::vector<size_t> free;
            slot_map<4> var_map;
            // the callable this activation runs; null on eval and non-activation frames
            const call_able* def = nullptr;
            // names this layer may not delete: the for/foreach head snapshot
            uint_8 flags = FF_NONE;
            src_pos pos;

            scope_frame() = default;
            scope_frame(const scope_frame&) = delete;
            scope_frame& operator=(const scope_frame&) = delete;

            explicit scope_frame(impl_import* _ent)
                : ent(_ent) {
                if (!ent) return;
                base = ent->m_store.m_data.size();
                root_ver = ent->m_store.m_remove_ver;
            }

            // _other.ent is nulled so the moved-from frame's dtor does not truncate the store under the new owner
            scope_frame(scope_frame&& _other) noexcept
                : ent(_other.ent), base(_other.base), root_ver(_other.root_ver),
                  dirty(_other.dirty),
                  free(std::move(_other.free)),
                  var_map(std::move(_other.var_map)),
                  def(_other.def), flags(_other.flags), pos(_other.pos) {
                _other.ent = nullptr;
                _other.dirty = false;
            }

            scope_frame& operator=(scope_frame&& _other) noexcept {
                if (this != &_other) {
                    ent = _other.ent;
                    base = _other.base;
                    root_ver = _other.root_ver;
                    dirty = _other.dirty;
                    free = std::move(_other.free);
                    var_map = std::move(_other.var_map);
                    def = _other.def;
                    flags = _other.flags;
                    pos = _other.pos;
                    _other.ent = nullptr;
                    _other.dirty = false;
                }
                return *this;
            }

            // the frame owns ent->m_store.m_data[base..size), so the dtor truncates the store back to base
            ~scope_frame() {
                if (!ent) return;
                ent->m_store.m_data.resize(base);
            }

            // Rebind a parked frame in place for reuse without reconstructing slot_array or free vector
            void rebind(impl_import* _ent) {
                ent = _ent;
                base = _ent ? _ent->m_store.m_data.size() : 0;
                root_ver = _ent ? _ent->m_store.m_remove_ver : 0;
                dirty = false;
                def = nullptr;
                flags = FF_NONE;
                pos = src_pos();
            }

            // Truncate owned store slots and park the frame cleanly for later reuse
            void release() {
                if (ent) {
                    ent->m_store.m_data.resize(base);
                    ent = nullptr;
                }
                base = 0;
                root_ver = 0;
                free.clear();
                var_map.clear();
                def = nullptr;
                flags = FF_NONE;
                dirty = false;
                pos = src_pos();
            }

            ALX_FCINL variant* find(const std::string& _name, size_t* _idx = nullptr, bool* _is_root = nullptr) const {
                if (!ent) return nullptr;
                uint_64 vi = var_map.get(_name);
                if (vi == uint_64_npos) return nullptr;
                if (vi & ROOT_TAG) {
                    if (root_ver != ent->m_store.m_remove_ver) return nullptr;
                    size_t ri = static_cast<size_t>(vi & ~ROOT_TAG);
                    if (ri >= ent->m_store.m_data.size()) return nullptr;
                    safe_set(_idx, vi);
                    safe_set(_is_root, true);
                    return const_cast<variant*>(&ent->m_store.m_data[ri]);
                }
                if (vi >= ent->m_store.m_data.size()) return nullptr;
                safe_set(_idx, vi);
                safe_set(_is_root, false);
                return const_cast<variant*>(&ent->m_store.m_data[vi]);
            }

            variant* store(const std::string& _name, const variant& _val) {
                if (!ent) return nullptr;
                return raw_store(_name, variant(_val));
            }

            variant* store(const std::string& _name, variant&& _val) {
                if (!ent) return nullptr;
                return raw_store(_name, std::move(_val));
            }

        private:
            variant* raw_store(const std::string& _name, variant&& _val) {
                auto& ds = ent->m_store;
                size_t idx;
                if (!free.empty()) {
                    size_t offset = free.back();
                    free.pop_back();
                    idx = base + offset;
                    ds.m_data[idx] = std::move(_val);
                } else {
                    ds.m_data.push_back(std::move(_val));
                    idx = ds.m_data.size() - 1;
                }
                var_map.set(_name, idx);
                dirty = true;
                bind_owner(ds.m_data[idx], ent);
                return &ds.m_data[idx];
            }

        public:
        };

        // The engine's own store clones: the two non-copyable handle kinds are rebuilt explicitly
        inline variant clone_handle(const variant& _v) {
            if (_v.is<anyptr>()) {
                const anyptr& ap = _v.to<anyptr>();
                if (auto* ca = anyptr_ex<call_able>::as(ap))
                    return variant(anyptr_ex<call_able>::make(call_able::clone(*ca)));
                if (auto* ar = anyptr_ex<link_area>::as(ap))
                    return variant(anyptr_ex<link_area>::make(link_area::clone(*ar)));
            }
            return _v;
        }

        inline void copy_store(data_store& _dst, const data_store& _src) {
            _dst.clear();
            for (const auto& e : _src.m_data) _dst.m_data.push_back(clone_handle(e));
            _dst.m_map = _src.m_map;
            _dst.m_free = _src.m_free;
        }

        // High-water-mark frame stack over std::deque<scope_frame>: preserves reference stability
        // while parking popped frames so repeated calls avoid deque chunk allocs and slot_array churn
        class frame_stack {
        public:
            using iterator = std::deque<scope_frame>::iterator;
            using const_iterator = std::deque<scope_frame>::const_iterator;
            using reverse_iterator = std::reverse_iterator<iterator>;
            using const_reverse_iterator = std::reverse_iterator<const_iterator>;

            frame_stack() = default;
            frame_stack(const frame_stack&) = delete;
            frame_stack& operator=(const frame_stack&) = delete;

            ~frame_stack() {
                // unwind live frames inner-to-outer before deque destroys parked slots
                while (m_depth > 0) pop_back();
            }

            size_t size() const { return m_depth; }
            bool empty() const { return m_depth == 0; }

            ALX_FCINL scope_frame& back() { return *m_top; }
            ALX_FCINL const scope_frame& back() const { return *m_top; }

            scope_frame& operator[](size_t _i) { return m_buf[_i]; }
            const scope_frame& operator[](size_t _i) const { return m_buf[_i]; }

            iterator begin() { return m_buf.begin(); }
            iterator end() { return m_buf.begin() + static_cast<std::ptrdiff_t>(m_depth); }
            const_iterator begin() const { return m_buf.begin(); }
            const_iterator end() const { return m_buf.begin() + static_cast<std::ptrdiff_t>(m_depth); }
            const_iterator cbegin() const { return m_buf.cbegin(); }
            const_iterator cend() const { return m_buf.cbegin() + static_cast<std::ptrdiff_t>(m_depth); }

            reverse_iterator rbegin() { return reverse_iterator(end()); }
            reverse_iterator rend() { return reverse_iterator(begin()); }
            const_reverse_iterator rbegin() const { return const_reverse_iterator(end()); }
            const_reverse_iterator rend() const { return const_reverse_iterator(begin()); }
            const_reverse_iterator crbegin() const { return const_reverse_iterator(cend()); }
            const_reverse_iterator crend() const { return const_reverse_iterator(cbegin()); }

            scope_frame& emplace_back(impl_import* _ent) {
                if (m_depth < m_buf.size()) {
                    scope_frame& f = m_buf[m_depth++];
                    f.rebind(_ent);
                    m_top = &f;
                    return f;
                }
                m_buf.emplace_back(_ent);
                ++m_depth;
                m_top = &m_buf.back();
                return *m_top;
            }

            void push_back(scope_frame&& _f) {
                if (m_depth < m_buf.size()) {
                    scope_frame& dst = m_buf[m_depth++];
                    dst = std::move(_f);
                    m_top = &dst;
                    return;
                }
                m_buf.push_back(std::move(_f));
                ++m_depth;
                m_top = &m_buf.back();
            }

            void pop_back() {
                if (m_depth == 0) return;
                m_buf[--m_depth].release();
                m_top = m_depth ? &m_buf[m_depth - 1] : nullptr;
            }

            // Release parked slots too (called on walk_state::clear() / engine reset)
            void shrink_clear() {
                while (m_depth > 0) pop_back();
                m_buf.clear();
                m_top = nullptr;
            }

        private:
            std::deque<scope_frame> m_buf;
            size_t m_depth = 0;
            scope_frame* m_top = nullptr;
        };

        struct walk_state {
            const varvec* code = nullptr;

            impl_import* root = nullptr;
            impl_import* root_entity = nullptr;

            // the storage the pointer defaults to; a yield service parks the walk by repointing it, never by moving this
            frame_stack frames_main;
            frame_stack* frames = &frames_main;

            impl_import* current = nullptr;

            src_pos top_pos;

            // bitmask of FF_RET | FF_BREAK | FF_CONT | FF_TAIL
            uint_8 ctrl_flags = 0;
            // bumped on frame push/pop and frame-local store/remove to validate VM variable ICs
            uint_64 scope_ver = 1;
            vm_state* vm = nullptr;

            const varmap* compiled_modules = nullptr;

            class engine* m_engine = nullptr;
            const std::list<std::string>* m_search_paths = nullptr;

            const alx::signal<const std::string&>* on_cerr = nullptr;

            const engine_config* m_cfg = nullptr;

            walk_state()
                : root(nullptr), current(nullptr) {}
            // frames aims into this object's own storage — never let a copy re-aim at the source's
            walk_state(const walk_state&) = delete;
            walk_state& operator=(const walk_state&) = delete;
            ~walk_state() { clear(); }
            void clear() {
                frames->shrink_clear();
                ++scope_ver;
                current = nullptr;
                root = nullptr;
                root_entity = nullptr;
                clear_pos();
            }

            // frames must die inner-to-outer: a frame's dtor truncates its entity's store, freeing handles a lower frame still points at
            void unwind_frames() {
                if (!frames->empty()) {
                    while (!frames->empty()) frames->pop_back();
                    ++scope_ver;
                }
            }

            src_pos& pos_slot() { return frames->empty() ? top_pos : frames->back().pos; }
            const src_pos& pos_slot() const { return frames->empty() ? top_pos : frames->back().pos; }

            void clear_pos() { top_pos = src_pos(); }

            scope_frame& push_frame(impl_import* _ent = nullptr, uint_8 _flags = FF_NONE) {
                if (m_cfg && m_cfg->max_stack > 0 && frames->size() >= m_cfg->max_stack)
                    throw script_exception{error_type::StackError, std::string("stack overflow")};
                impl_import* target = _ent ? _ent : current;
                frames->emplace_back(target);
                frames->back().flags = _flags;
                if (target != current) ++scope_ver;
                return frames->back();
            }
            // popping the last frame leaves current on the popped entity until the caller restores it
            void pop_frame() {
                if (!frames->empty()) {
                    const bool was_dirty = frames->back().dirty;
                    impl_import* prev_ent = frames->back().ent;
                    ctrl_flags &= ~(frames->back().flags & FF_CTRL_MASK);
                    frames->pop_back();
                    if (!frames->empty()) current = frames->back().ent;
                    if (was_dirty || prev_ent != current) ++scope_ver;
                }
            }

            // frames only: the same walk as var_ptr, without falling back to the entity store
            bool var_in_frame(const std::string& _name) {
                bool in = false;
                var_ptr(_name, &in);
                return in;
            }

            // the declaration frame of the callable enclosing _from (-1 = the running activation)
            int_32 act_parent(int_32 _from = -1) const {
                if (vm && _from < 0) {
                    int_32 res = vm_act_parent(vm, _from);
                    if (res != -1) return res;
                }
                int_32 i = _from < 0 ? static_cast<int_32>(frames->size()) - 1 : _from;
                while (i >= 0 && !(*frames)[i].def) --i;
                if (i < 0) throw script_exception{error_type::NavError, std::string("^ exceeds activation depth")};
                int_32 home = (*frames)[i].def->home;
                if (home < 0 || home >= i)
                    throw script_exception{error_type::NavError, std::string("^ exceeds activation depth")};
                return home;
            }

            // a callable's frame is the activation boundary: the walk continues where that callable was declared;
            // any hit below the top (frame or entity store) is cached into the top frame
            ALX_FCINL variant* var_ptr(const std::string& _name, bool* _in_frame = nullptr, int_32 _from = -1) {
                if (_from <= -2 && vm) {
                    variant* vp = nullptr;
                    int_32 home = -1;
                    int hit = vm_find_in_vm_chain(vm, -(_from + 2), _name, vp, home);
                    if (hit > 0) {
                        safe_set(_in_frame, true);
                        return vp;
                    }
                    if (home >= 0) return var_ptr_slow(_name, _in_frame, home);
                    safe_set(_in_frame, false);
                    return current ? current->m_store.find(_name) : nullptr;
                }
                if (_from < 0 && vm) {
                    variant* vp = nullptr;
                    int_32 home = -1;
                    int hit = vm_find_top_clean_local(vm, _name, vp, home);
                    if (hit > 0) {
                        safe_set(_in_frame, true);
                        return vp;
                    }
                    if (hit == 0) {
                        if (home >= 0) return var_ptr_slow(_name, _in_frame, home);
                        safe_set(_in_frame, false);
                        return current ? current->m_store.find(_name) : nullptr;
                    }
                }
                if (_from < 0 && !frames->empty()) {
                    bool is_root = false;
                    auto& top = frames->back();
                    if (variant* p = top.find(_name, nullptr, &is_root)) {
                        if (!is_root || top.ent == current) {
                            safe_set(_in_frame, !is_root);
                            return p;
                        }
                    }
                }
                return var_ptr_slow(_name, _in_frame, _from);
            }

            // Called only from var_ptr(): when _from < 0, the top frame was already checked above
            variant* var_ptr_slow(const std::string& _name, bool* _in_frame, int_32 _from) {
                safe_set(_in_frame, false);
                if (!frames->empty()) {
                    int_32 top = static_cast<int_32>(frames->size()) - 1;
                    int_32 i = _from < 0 ? top : _from;
                    if (_from < 0) {
                        auto& tf = (*frames)[top];
                        if (tf.def) {
                            if (tf.def->home < 0 && tf.def->home_vm >= 0 && vm) {
                                variant* vp = nullptr;
                                int_32 home = -1;
                                int hit = vm_find_in_vm_chain(vm, tf.def->home_vm, _name, vp, home);
                                if (hit > 0) {
                                    safe_set(_in_frame, true);
                                    return vp;
                                }
                                i = home;
                            } else {
                                int_32 home = tf.def->home;
                                if (home >= top)
                                    throw script_exception{error_type::RuntimeError,
                                                           "frame home out of order: " + _name};
                                i = home;
                            }
                        } else {
                            if (vm) {
                                variant* vp = nullptr;
                                int_32 home = -1;
                                int hit = vm_find_clean_local_at_scope(
                                    vm, static_cast<size_t>(top), _name, vp, home);
                                if (hit > 0) {
                                    safe_set(_in_frame, true);
                                    return vp;
                                }
                                if (hit == 0) {
                                    i = home;
                                } else {
                                    i = top - 1;
                                }
                            } else {
                                i = top - 1;
                            }
                        }
                    }
                    while (i >= 0) {
                        auto& f = (*frames)[i];
                        size_t idx;
                        bool is_root = false;
                        if (variant* p = f.find(_name, &idx, &is_root)) {
                            // a root tag cached in another entity's frame never shadows current->m_store
                            if (!is_root || f.ent == current) {
                                // an anchored walk skips the frames above its start, so its hit must not seed the top cache
                                if (_from < 0 && i != top) {
                                    if (!is_root) {
                                        frames->back().var_map.set(_name, idx);
                                    } else {
                                        auto& bf = frames->back();
                                        if (bf.ent == current && bf.root_ver == current->m_store.m_remove_ver)
                                            bf.var_map.set(_name, idx);
                                    }
                                }
                                safe_set(_in_frame, !is_root);
                                return p;
                            }
                        }
                        if (f.def) {
                            if (f.def->home < 0 && f.def->home_vm >= 0 && vm) {
                                variant* vp = nullptr;
                                int_32 home = -1;
                                int hit = vm_find_in_vm_chain(vm, f.def->home_vm, _name, vp, home);
                                if (hit > 0) {
                                    safe_set(_in_frame, true);
                                    return vp;
                                }
                                i = home;
                            } else {
                                int_32 home = f.def->home;
                                // a declared frame is always strictly below the activation that runs it
                                if (home >= i)
                                    throw script_exception{error_type::RuntimeError,
                                                           "frame home out of order: " + _name};
                                i = home;
                            }
                        } else {
                            if (vm) {
                                variant* vp = nullptr;
                                int_32 home = -1;
                                int hit = vm_find_clean_local_at_scope(
                                    vm, static_cast<size_t>(i), _name, vp, home);
                                if (hit > 0) {
                                    safe_set(_in_frame, true);
                                    return vp;
                                }
                                if (hit == 0) {
                                    if (home >= 0) {
                                        i = home;
                                        continue;
                                    }
                                    break;
                                }
                            }
                            --i;
                        }
                    }
                }

                if (!root) {
                    return nullptr;
                }
                if (current) {
                    size_t idx = 0;
                    if (variant* p = current->m_store.find_idx(_name, idx)) {
                        if (_from < 0 && !frames->empty()) {
                            auto& bf = frames->back();
                            if (bf.ent == current && bf.root_ver == current->m_store.m_remove_ver)
                                bf.var_map.set(_name, static_cast<uint_64>(idx) | scope_frame::ROOT_TAG);
                        }
                        return p;
                    }
                }
                return nullptr;
            }
        };

    }
}


#endif
