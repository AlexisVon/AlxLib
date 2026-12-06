/*****************************************************************/ /**
 * \file   ascript.cpp
 * \brief  Script engine — thin wrapper over context + compile
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#include "ascript.h"

#include <new>
#include <stdexcept>
#include "acompress.h"
#include "afile.h"
#include "astring.h"
#include "avarsolid.h"
#include "script/ascript_bc.h"
#include "script/ascript_compile.h"
#include "script/ascript_emit.h"
#include "script/ascript_lex.h"
#include "script/ascript_parse.h"
#include "script/ascript_modmng.h"
#include "script/ascript_utils.h"
#include "script/ascript_rt.h"
#include "script/ascript_vm.h"
#include <chrono>

namespace alx {
    namespace script {
        namespace {

            // A running entry marks the engine busy for as long as it runs (every exit included)
            struct running_guard {
                std::atomic<bool>& flag;
                running_guard(std::atomic<bool>& _f) : flag(_f) { flag.store(true, std::memory_order_relaxed); }
                ~running_guard() { flag.store(false, std::memory_order_relaxed); }
            };

            // settle whatever a run leaves queued; declared before a running_guard so the guard
            // clears first and no delivery can land after the flag clears
            struct settle_guard {
                walker& w;
                ~settle_guard() {
                    if (!w.m_interrupted) {
                        w.m_yq.drain(error_type::YieldError, "not executed");
                        return;
                    }
                    w.m_yq.drain(error_type::InterruptedError,
                                 w.m_interrupt_desc.empty() ? std::string("interrupted")
                                                            : w.m_interrupt_desc);
                }
            };

            // exec's result must be retainable data — basic types and containers; an anyptr anywhere is refused
            const variant* find_anyptr(const variant& _v) {
                if (_v.is<anyptr>()) return &_v;
                if (_v.is<varmap>()) {
                    for (const auto& e : _v.to<varmap>()) {
                        if (const variant* hit = find_anyptr(*e.second)) return hit;
                    }
                    return nullptr;
                }
                if (_v.is<varvec>()) {
                    for (const auto& e : _v.to<varvec>()) {
                        if (const variant* hit = find_anyptr(e)) return hit;
                    }
                    return nullptr;
                }
                if (_v.is<varlst>()) {
                    for (const auto& e : _v.to<varlst>()) {
                        if (const variant* hit = find_anyptr(e)) return hit;
                    }
                    return nullptr;
                }
                return nullptr;
            }
        }

        class engine_impl : public engine, private hb_target {
        public:
            engine_impl(const engine_config& _cfg) : m_cfg(_cfg), m_w(m_cfg) {
                reset();
                m_mod.m_res->hb_attach(this);
            }

            ~engine_impl() override {

                // out of the heartbeat first: no pass may reach the walker below
                m_mod.m_res->hb_detach(this);
                // walker next: reset() drops the impls while m_mod and the shared layer are alive
                m_w.reset();
            }

            void reset() override {
                m_w.mgr = &m_mod;
                m_w.reset();
                m_w.state.m_engine = this;
                m_w.m_extends = &m_extend;
                m_w.m_defines = &m_define;
                m_w.m_ext_ver = &m_ext_ver;
                m_w.m_def_ver = &m_def_ver;
                m_w.state.m_search_paths = &m_cfg.search_paths;
                m_w.state.on_cerr = &on_cerr;
            }

            bool is_running() const override { return m_running.load(std::memory_order_relaxed); }
            void set_interrupt() override {
                m_w.m_interrupted.store(true, std::memory_order_relaxed);
                // the store above precedes the wake, so a residency wait cannot check and then sleep through it
                m_w.m_yq.wake();
            }
            // the management face: only a run owns pending deliveries, so an idle engine answers 0
            uint_64 clr_yield(uint_32 _priority, uint_64 _maxcnt) override {
                if (!is_running()) return 0;
                return m_w.m_yq.clear(_priority, _maxcnt);
            }

            variant* load(const std::string& _name,
                          bool _auto_create = false) override {
                variant* p = m_w.m_root.m_store.find(_name);
                if (p) return p;
                if (!_auto_create) return nullptr;
                return m_w.m_root.m_store.store(_name, variant());
            }

            result call(const std::string& _name, const varvec& _args) override {
                varvec copy(_args);
                return call(_name, std::move(copy));
            }

            result call(const std::string& _name, varvec&& _args) override {
                // settle deliveries a previous run left behind before this entry may accept new ones
                m_w.m_yq.drain(error_type::YieldError, "not executed");
                m_w.m_interrupted = false;
                m_w.m_interrupt_desc.clear();

                std::string err;
                call_able* ca = walker::resolve_def(m_w.m_root, _name, err);
                if (!ca) return {variant(err), 0, error_type::NameError};

                settle_guard _qs{m_w};
                auto t0 = std::chrono::steady_clock::now();
                running_guard _rg(m_running);
                walker::call_ctx cw;
                cw.ca = ca;
                cw.name = _name;
                cw.args = std::move(_args);
                return m_w.run_entry(t0, &walker::entry_call, &cw);
            }

            std::future<result> yield(const std::string& _name, const varvec& _args,
                                      uint_32 _priority, uint_32 _expiry_ms,
                                      uint_32 _delay_ms) override {
                varvec copy(_args);
                return yield(_name, std::move(copy), _priority, _expiry_ms, _delay_ms);
            }

            std::future<result> yield(const std::string& _name, varvec&& _args,
                                      uint_32 _priority, uint_32 _expiry_ms,
                                      uint_32 _delay_ms) override {
                if (!is_running()) {
                    std::promise<result> pro;
                    std::future<result> fut = pro.get_future();
                    pro.set_value(result{variant(std::string("no main fiber")), 0,
                                         error_type::YieldError});
                    return fut;
                }
                return m_w.m_yq.push(_name, std::move(_args), _priority, _expiry_ms, _delay_ms);
            }

            result exec(const bytes_view& _data,
                        const std::string& _home_dir) override {
                // settle deliveries a previous run left behind before this entry may accept new ones
                m_w.m_yq.drain(error_type::YieldError, "not executed");
                settle_guard _qs{m_w};
                auto t0 = std::chrono::steady_clock::now();
                result res;
                running_guard _rg(m_running);

                m_w.m_insn = 0;
                m_w.m_insn_total = 0;
                m_w.m_interrupted = false;
                m_w.m_interrupt_desc.clear();

                bc_module bc_mod;
                if (varsolid::is_valid(_data)) {
                    varmap vm;
                    varsolid::to_varmap(_data, vm);

                    std::string verr = check_version(vm);
                    if (!verr.empty()) {
                        res.error = error_type::VersionError;
                        res.value = variant(verr);
                        on_cerr(verr);
                        return res;
                    }

                    bytes enc_key;
                    if (!walker::call_verify_hook(m_w, m_src_file, vm, enc_key)) {
                        std::string msg = m_w.m_interrupt_desc.empty()
                                              ? std::string("interrupted")
                                              : m_w.m_interrupt_desc;
                        res.error = error_type::InterruptedError;
                        res.value = variant(msg);
                        on_cerr(msg);
                        return res;
                    }
                    if (vm.contain("enc") && enc_key.empty()) {
                        const char* msg = "encrypted binary: missing key";
                        res.error = error_type::ImportError;
                        res.value = variant(msg);
                        on_cerr(msg);
                        return res;
                    }

                    if (vm.contain("bc")) {
                        bc_package pkg;
                        if (!decompress_bc_inner(vm, pkg, bytes_view(enc_key))) {
                            const char* msg = "corrupt or tampered binary";
                            res.error = error_type::ImportError;
                            res.value = variant(msg);
                            on_cerr(msg);
                            return res;
                        }
                        bc_mod = std::move(pkg.main_mod);
                        if (!pkg.modules.empty()) {
                            varmap mods;
                            for (size_t i = 0; i < pkg.modules.size(); ++i)
                                mods[pkg.modules[i].key] =
                                    variant(std::move(pkg.modules[i].bc_bytes));
                            vm["modules"] = variant(std::move(mods));
                        }
                    } else {
                        varvec ast;
                        varmap inner_modules;
                        if (!decompress_inner(vm, ast, inner_modules, bytes_view(enc_key))) {
                            const char* msg = "corrupt or tampered binary";
                            res.error = error_type::ImportError;
                            res.value = variant(msg);
                            on_cerr(msg);
                            return res;
                        }
                        if (!inner_modules.empty())
                            vm["modules"] = variant(inner_modules);
                        emit_error eerr;
                        if (!emit_module(ast, bc_mod, &eerr, m_cfg.opt_enable)) {
                            res.error = error_type::RuntimeError;
                            res.value = variant(eerr.message);
                            on_cerr(eerr.message);
                            return res;
                        }
                    }
                    // a member on purpose: state.compiled_modules points into it for the whole run
                    m_compiled_vm = std::move(vm);
                    m_w.state.compiled_modules = m_compiled_vm.contain("modules")
                                                     ? &m_compiled_vm.value("modules").to<varmap>()
                                                     : nullptr;
                } else {
                    varvec ast = do_parse(_data, _home_dir);
                    if (ast.empty()) {
                        res.error = error_type::ParseError;
                        return res;
                    }
                    emit_error eerr;
                    if (!emit_module(ast, bc_mod, &eerr, m_cfg.opt_enable)) {
                        res.error = error_type::RuntimeError;
                        res.value = variant(eerr.message);
                        on_cerr(eerr.message);
                        return res;
                    }
                }

                m_w.m_root_fly.m_path = file_info(_home_dir).path();

                m_w.m_root.m_env_paths.clear();
                if (!m_w.m_root_fly.m_path.empty())
                    m_w.m_root.m_env_paths.push_back(m_w.m_root_fly.m_path);

                // a list, so protos stay put: a registered def keeps a pointer into this bc_module
                m_w.m_root_bcs.push_back(std::move(bc_mod));
                m_w.state.root = &m_w.m_root;
                res = m_w.run_entry(t0, &walker::entry_vm, nullptr);
                if (res.error == error_type::NoError) {
                    if (const variant* bad = find_anyptr(res.value)) {
                        std::string msg = "exec result: " +
                                          std::string(type_name_script(*bad, m_cfg.type_ex_ptr,
                                                                       m_cfg.type_ex_ud, &m_mod)) +
                                          " cannot be returned";
                        // release while the module world is alive: the value's refs unwind in place
                        res.value = variant();
                        res.value = variant(msg);
                        res.error = error_type::TypeError;
                    }
                }
                return res;
            }

            bytes compile(const bytes_view& _data,
                          const std::string& _home_dir,
                          const compile_options& _opt) const override {
                compile_result result;
                auto ast = do_parse(_data, _home_dir, _opt.embed ? &result : nullptr);
                if (ast.empty()) return bytes();
                // embed mode already filled result, and its AST holds module keys, not paths
                if (!_opt.embed) collect_deps(ast, result);

                const std::string& main_file = m_src_file.empty() ? _home_dir : m_src_file;
                if (_opt.target == compile_target::ast) {
                    return make_compile_binary(main_file, ast, m_cfg.etype, m_cfg.vtype, result,
                                               _opt.compress, bytes_view(_opt.hint),
                                               bytes_view(_opt.enc_key), _opt.enc_desc);
                }

                bc_package pkg;
                if (!emit_module(ast, pkg.main_mod, nullptr, m_cfg.opt_enable)) return bytes();
                for (auto& kv : result.modules) {
                    bc_embedded_mod em;
                    em.key = kv.first;
                    if (kv.second.is<varmap>()) {
                        const varmap& m = kv.second.to<varmap>();
                        em.path = m.value("path").to<std::string>();
                        em.resolved = m.value("resolved").to<std::string>();
                        if (m.contain("bc") && m.value("bc").is<bytes>()) {
                            em.bc_bytes = m.value("bc").to<bytes>();
                        } else if (m.contain("ast") && m.value("ast").is_vec()) {
                            bc_module sub;
                            if (!emit_module(m.value("ast").to<varvec>(), sub, nullptr, m_cfg.opt_enable) ||
                                !bc_encode(sub, em.bc_bytes))
                                return bytes();
                        }
                    } else if (kv.second.is_vec()) {
                        bc_module sub;
                        if (!emit_module(kv.second.to<varvec>(), sub, nullptr, m_cfg.opt_enable) ||
                            !bc_encode(sub, em.bc_bytes))
                            return bytes();
                    }
                    if (!em.bc_bytes.empty()) pkg.modules.push_back(std::move(em));
                }

                return make_bc_compile_binary(
                    main_file, pkg, m_cfg.etype, m_cfg.vtype, result, _opt.compress,
                    bytes_view(_opt.hint), _opt.target == compile_target::both ? &ast : nullptr,
                    bytes_view(_opt.enc_key), _opt.enc_desc);
            }

            std::string type(const variant& _v) const override {
                return type_name_script(_v, m_cfg.type_ex_ptr, m_cfg.type_ex_ud, &m_mod);
            }
            bool desc(const anyptr& _h, std::string& _out) const override {
                const mod_mng::type_entry* e = m_mod.type_info(_h.rid());
                if (!e || !e->m_desc) return false;
                _out = e->m_desc(_h);
                return !_out.empty();
            }
            bool view(const anyptr& _h, variant& _out) const override {
                const mod_mng::type_entry* e = m_mod.type_info(_h.rid());
                if (!e || !e->m_view) return false;
                _out = e->m_view(_h);
                return _out.type() != -1;
            }

            bool set_extend(const std::string& _name, native_func _handler) override {
                if (!walker::is_bare_ext_name(_name)) return false;
                if (alx::script::is_reserved_name(_name)) return false;
                if (m_define.peek(_name)) return false;
                m_extend[_name] = _handler;
                ++m_ext_ver;
                return true;
            }
            void del_extend(const std::string& _name) override {
                m_extend.erase(_name);
                ++m_ext_ver;
            }
            native_func get_extend(const std::string& _name) const override {
                const native_func* handler = m_extend.peek(_name);
                return handler ? *handler : nullptr;
            }
            bool fid_extend(const std::string& _name) const override {
                return nullptr != m_extend.peek(_name);
            }

            bool set_define(const std::string& _name, const variant& _value) override {
                if (!walker::is_bare_ext_name(_name)) return false;
                if (alx::script::is_reserved_name(_name)) return false;
                if (m_extend.peek(_name)) return false;
                m_define[_name] = _value;
                ++m_def_ver;
                return true;
            }
            void del_define(const std::string& _name) override {
                m_define.erase(_name);
                ++m_def_ver;
            }
            variant get_define(const std::string& _name) const override {
                const variant* value = m_define.peek(_name);
                return value ? *value : variant();
            }
            bool fid_define(const std::string& _name) const override {
                return nullptr != m_define.peek(_name);
            }

            const engine_config& config() const override { return m_cfg; }
            void set_etype(const std::string& _type) override { m_cfg.etype = _type; }
            void set_vtype(uint_64 _ver) override { m_cfg.vtype = _ver; }
            void set_debug_enable(bool _on) override { m_cfg.debug_enable = _on; }
            void set_opt_enable(bool _on) override { m_cfg.opt_enable = _on; }
            void set_max_stack(size_t _n) override { m_cfg.max_stack = _n; }
            void set_parse_depth(size_t _n) override { m_cfg.parse_depth = _n; }
            void set_overflow_check(bool _on) override { m_cfg.overflow_check = _on; }
            void set_max_vecfill(size_t _n) override { m_cfg.max_vecfill = _n; }
            void set_yield_limit(size_t _n) override {
                m_cfg.yield_limit = _n;
                // the admission value the delivery threads read: synced, so a concurrent push
                // cannot tear it
                m_w.m_yq.set_limit(_n);
            }
            void set_yield_nest(size_t _n) override { m_cfg.yield_nest = _n; }
            void set_yield_rsvprio(uint_32 _n) override { m_cfg.yield_rsvprio = _n; }
            void set_search_paths(const std::list<std::string>& _paths) override {
                m_cfg.search_paths = _paths;
            }

            void set_type_extend(type_ex _fn, void* _ud) override {
                m_cfg.type_ex_ptr = _fn;
                m_cfg.type_ex_ud = _ud;
            }

            void set_hook(hook_fn _fn, void* _ud, uint_64 _interval) override {
                m_cfg.hook_fn_ptr = _fn;
                m_cfg.hook_ud = _ud;
                m_cfg.hook_interval = _interval;
                // the walker calls its own atomic copies; the m_cfg fields are what config() reports
                m_w.m_hook.store(_fn);
                m_w.m_hook_ud.store(_ud);
                m_w.m_hook_interval.store(_interval);
            }

            void set_pipe(pipe_in _in, pipe_out _out, void* _in_ud, void* _out_ud) override {
                m_cfg.pipe_in_ptr = _in;
                m_cfg.pipe_out_ptr = _out;
                m_cfg.pipe_in_ud = _in_ud;
                m_cfg.pipe_out_ud = _out_ud;
            }

            alx::signal<uint_64, const std::string&>& get_csys() override { return m_mod.m_res->on_csys; }

            // the heartbeat's per-engine duty: liquidate expired deliveries and make due ones
            // eligible; try_lock only
            void time_event() override { m_w.m_yq.tick(std::chrono::steady_clock::now()); }

            varvec do_parse(const bytes_view& _src, const std::string& _file_path,
                            compile_result* _embed_out = nullptr) const {

                const std::string& parse_path = m_src_file.empty() ? _file_path : m_src_file;
                token_list tl;
                tl.tokenize(_src, &on_cmpl, parse_path);
                parser p(tl, &on_cmpl, parse_path, m_cfg.search_paths, m_w.m_cfg.parse_depth, &m_extend, &m_define,
                         _embed_out, m_cfg.etype, m_cfg.vtype, m_cfg.debug_enable);
                varvec ast = p.parse();
                // an empty AST is the failure sentinel: the parser recovers and reports via on_cmpl
                if (p.has_error()) return {};
                return ast;
            }

        private:
            std::string check_version(const varmap& _vm) const {

                if (m_cfg.etype.empty() && m_cfg.vtype == 0) return {};

                std::string axp_type = _vm.value("etype").to<std::string>("");
                uint_64 axp_ver = _vm.value("vtype").to<uint_64>(0);

                if (axp_type != m_cfg.etype)
                    return "engine type mismatch: expected '" + m_cfg.etype + "', got '" + axp_type + "'";

                if (axp_ver > m_cfg.vtype)
                    return "version too new: axp v" + std::to_string(axp_ver) +
                           ", engine v" + std::to_string(m_cfg.vtype);

                return {};
            }

            engine_config m_cfg;
            mod_mng m_mod;
            // must precede m_w: m_w.m_extends points into m_extend
            script_map_readmore<std::string, native_func> m_extend;
            script_map_readmore<std::string, variant> m_define;
            uint_64 m_ext_ver = 1;
            uint_64 m_def_ver = 1;
            walker m_w;
            varmap m_compiled_vm;

            std::atomic<bool> m_running{false};

        public:
            void set_src_file(const std::string& _f) const { m_src_file = _f; }
            void clr_src_file() const { m_src_file.clear(); }
            // bound by the file wrappers for their scope: diagnostics, here() and the product's file
            mutable std::string m_src_file;

            struct src_file_guard {
                const engine_impl* impl;
                src_file_guard(const engine_impl* _i, const std::string& _f)
                    : impl(_i) {
                    impl->set_src_file(_f);
                }
                ~src_file_guard() { impl->clr_src_file(); }
            };
        };

        engine* engine::create(const engine_config& _cfg) { return new engine_impl(_cfg); }

        bool engine::unpack(const bytes_view& _data, varmap& _out, const bytes_view& _key) {
            return ::alx::script::unpack(_data, _out, _key);
        }

        std::string engine::prtast(const bytes_view& _data, const bytes_view& _key) {

            return ::alx::script::prtast(_data, nullptr, _key);
        }

        std::string engine::prtbc(const bytes_view& _data, bool _opt, const bytes_view& _key) {

            return ::alx::script::prtbc(_data, _opt, _key);
        }

        bytes engine::prtfmt(const bytes_view& _data) {

            return ::alx::script::prtfmt(_data);
        }

        std::string engine::prtinf(const bytes_view& _data) {

            return ::alx::script::prtinf(_data);
        }

        engine::result engine::exec(const std::string& _file_path) {
            bytes content = file::read_all(_file_path);
            // read_all cannot tell them apart: an empty file reports the same as an unreadable one
            if (content.empty())
                return {variant("cannot read file: " + _file_path), 0,
                        error_type::RuntimeError};
            file_info fi(_file_path);
            std::string home_dir = fi.is_dir() ? fi.path() : fi.get_parent().path();
            auto* impl = static_cast<engine_impl*>(this);
            engine_impl::src_file_guard g(impl, fi.is_dir() ? std::string() : fi.path());
            return exec(bytes_view(content), home_dir);
        }

        bytes engine::compile(const std::string& _path, const compile_options& _opt) const {
            bytes content = file::read_all(_path);
            if (content.empty()) return bytes();
            file_info fi(_path);
            std::string home_dir = fi.is_dir() ? fi.path() : fi.get_parent().path();
            auto* impl = const_cast<engine_impl*>(static_cast<const engine_impl*>(this));
            engine_impl::src_file_guard g(impl, fi.is_dir() ? std::string() : fi.path());
            return compile(bytes_view(content), home_dir, _opt);
        }

        const engine_config& hook_info::wkconfig() const {
            return static_cast<const walker*>(wkdt)->m_cfg;
        }
        static void resolve_hook_frame(const walker& _w, uint_64 _idx, const scope_frame*& _sf,
                                       const vm_frame*& _vf) {
            _sf = nullptr;
            _vf = nullptr;
            const auto& sfs = *_w.state.frames;
            const size_t n_sf = sfs.size();
            const vm_state* vm = _w.m_active_vm ? _w.m_active_vm : _w.m_vm;
            if (!vm || vm->frames.empty()) {
                if (_idx < n_sf) _sf = &sfs[_idx];
                return;
            }
            const auto& vfs = vm->frames;
            size_t si = 0, vi = 0;
            uint_64 cur = 0;
            while (si < n_sf || vi < vfs.size()) {
                while (vi < vfs.size() && !vfs[vi].is_clean) ++vi;
                if (vi < vfs.size() && vfs[vi].scope_depth <= si) {
                    if (cur == _idx) {
                        _vf = &vfs[vi];
                        return;
                    }
                    ++vi;
                    ++cur;
                } else if (si < n_sf) {
                    if (cur == _idx) {
                        _sf = &sfs[si];
                        return;
                    }
                    ++si;
                    ++cur;
                }
            }
        }

        uint_64 hook_info::wkfm_size() const {
            const auto& w = *static_cast<const walker*>(wkdt);
            uint_64 n = w.state.frames->size();
            const vm_state* vm = w.m_active_vm ? w.m_active_vm : w.m_vm;
            if (vm) {
                for (const auto& vf : vm->frames)
                    if (vf.is_clean) ++n;
            }
            return n;
        }

        std::string hook_info::wkfm_func(uint_64 _i) const {
            const auto& w = *static_cast<const walker*>(wkdt);
            const scope_frame* sf = nullptr;
            const vm_frame* vf = nullptr;
            resolve_hook_frame(w, _i, sf, vf);
            if (vf) return vf->proto ? vf->proto->name : std::string("?");
            if (!sf || !sf->def) return std::string(sf && (sf->flags & FF_RET) ? "eval" : "?");
            return sf->def->m_proto ? sf->def->m_proto->name : std::string("?");
        }

        const void* hook_info::wkfm_eptr(uint_64 _i) const {
            const auto& w = *static_cast<const walker*>(wkdt);
            const scope_frame* sf = nullptr;
            const vm_frame* vf = nullptr;
            resolve_hook_frame(w, _i, sf, vf);
            if (vf) return vf->ent;
            return sf ? sf->ent : nullptr;
        }

        std::vector<std::string> hook_info::wkfm_data_keys(uint_64 _i) {
            const auto& w = *static_cast<const walker*>(wkdt);
            const scope_frame* sf = nullptr;
            const vm_frame* vf = nullptr;
            resolve_hook_frame(w, _i, sf, vf);
            if (vf) {
                std::vector<std::string> keys;
                if (vf->proto) {
                    const uint_32 cur_pc = vf->pc;
                    for (const auto& l : vf->proto->locals) {
                        if (cur_pc >= l.start_pc && cur_pc < l.end_pc) keys.push_back(l.name);
                    }
                }
                return keys;
            }
            if (!sf) return {};
            const auto& f = *sf;
            std::vector<std::string> keys;
            // promoted: the slot array is released and the map holds the live names
            if (f.var_map.is_promoted()) {

                const auto& hm = f.var_map.get_hash();
                keys.reserve(hm.size());
                for (auto& p : hm)
                    if (!scope_frame::is_root_tag(p.second)) keys.push_back(p.first);
            } else {
                const auto& sa = f.var_map.get_slot();
                for (uint_64 i = 0; i < sa.size; i++)
                    if (sa.val[i] != uint_64_npos && !scope_frame::is_root_tag(sa.val[i]))
                        keys.push_back(sa.key[i]);
            }
            return keys;
        }

        const variant* hook_info::wkfm_data_cptr(uint_64 _i, const char* _key) const {
            const auto& w = *static_cast<const walker*>(wkdt);
            const scope_frame* sf = nullptr;
            const vm_frame* vf = nullptr;
            resolve_hook_frame(w, _i, sf, vf);
            if (vf && vf->proto && vf->regs) {
                int_32 slot = vf->proto->find_local_at(_key, vf->pc);
                if (slot >= 0 && static_cast<uint_16>(slot) < vf->reg_count)
                    return &vf->regs[slot];
                return nullptr;
            }
            if (!sf) return nullptr;
            uint_64 idx = sf->var_map.get(_key);
            if (idx == uint_64_npos || scope_frame::is_root_tag(idx)) return nullptr;
            return &sf->ent->m_store.m_data[idx];
        }

        const void* hook_info::wken_of(const variant* _v) const {
            if (!_v || !_v->is<anyptr>()) return nullptr;
            return anyptr_ex<impl_import>::as(_v->to<anyptr>());
        }

        const void* hook_info::wken_root() const {
            return static_cast<const walker*>(wkdt)->state.root;
        }

        std::vector<std::string> hook_info::wken_data_keys(const void* _e) {
            auto& w = *static_cast<const walker*>(wkdt);
            auto* ent = static_cast<const impl_import*>(_e);
            // a slot at or past a frame's base is that frame's local, so entity level ends below it
            size_t base = ent->m_store.m_data.size();
            for (const auto& f : *w.state.frames)
                if (f.ent == ent && f.base < base) base = f.base;
            std::vector<std::string> keys;
            for (auto& p : ent->m_store.m_map)
                if (p.second < base) keys.push_back(p.first);
            return keys;
        }

        const variant* hook_info::wken_data_cptr(const void* _e, const char* _key) const {
            auto& w = *static_cast<const walker*>(wkdt);
            auto* ent = static_cast<const impl_import*>(_e);
            size_t base = ent->m_store.m_data.size();
            for (const auto& f : *w.state.frames)
                if (f.ent == ent && f.base < base) base = f.base;
            auto it = ent->m_store.m_map.find(_key);
            if (it == ent->m_store.m_map.end() || it->second >= base) return nullptr;
            return &ent->m_store.m_data[it->second];
        }

        std::string hook_info::wken_file(const void* _e) const {
            auto* ent = static_cast<const impl_import*>(_e);
            if (!ent->m_fly) return "::";
            return ent->m_fly->m_path.empty() ? "::" : ent->m_fly->m_path;
        }

        const std::string& hook_info::wken_path(const void* _e) const {
            // the root's fly carries the home directory (empty when the exec had none)
            return static_cast<const impl_import*>(_e)->m_fly->m_path;
        }

        std::string hook_info::wken_name(const void* _e) const {
            return static_cast<const impl_import*>(_e)->m_alias;
        }

        const void* hook_info::wken_pptr(const void* _e) const {
            return static_cast<const impl_import*>(_e)->m_parent;
        }

        const void* hook_info::wklk_of(const variant* _v) const {
            if (!_v || !_v->is<anyptr>()) return nullptr;
            return anyptr_ex<impl_link>::as(_v->to<anyptr>());
        }

        std::vector<std::string> hook_info::wklk_data_keys(const void* _l) {
            auto* lk = static_cast<const impl_link*>(_l);
            std::vector<std::string> keys;
            keys.reserve(lk->m_store.m_map.size());
            for (auto& p : lk->m_store.m_map) keys.push_back(p.first);
            return keys;
        }

        const variant* hook_info::wklk_data_cptr(const void* _l, const char* _key) const {
            auto* lk = static_cast<const impl_link*>(_l);
            auto it = lk->m_store.m_map.find(_key);
            if (it == lk->m_store.m_map.end()) return nullptr;
            return &lk->m_store.m_data[it->second];
        }

        std::vector<std::string> hook_info::wklk_area_funs(const void* _l, const char* _area) {
            auto* lk = static_cast<const impl_link*>(_l);
            std::vector<std::string> names;
            auto it = lk->m_store.m_map.find(_area);
            if (it == lk->m_store.m_map.end() ||
                it->second >= lk->m_store.m_data.size())
                return names;
            auto& dv = lk->m_store.m_data[it->second];
            if (!dv.is<anyptr>()) return names;
            auto* area = anyptr_ex<link_area>::as(dv.to<anyptr>());
            if (!area) return names;
            names.reserve(area->m_natives.size());
            for (auto& p : area->m_natives) names.push_back(p.first);
            return names;
        }

        const void* hook_info::wklk_pptr(const void* _l) const {
            return static_cast<const impl_link*>(_l)->m_parent;
        }

        std::string hook_info::wktype(const variant& _v) const {
            const walker* w = static_cast<const walker*>(wkdt);
            return type_name_script(_v, w->m_cfg.type_ex_ptr, w->m_cfg.type_ex_ud, w->mgr);
        }
        bool hook_info::wkdesc(const anyptr& _h, std::string& _out) const {
            const walker* w = static_cast<const walker*>(wkdt);
            if (!w->mgr) return false;
            const mod_mng::type_entry* e = w->mgr->type_info(_h.rid());
            if (!e || !e->m_desc) return false;
            _out = e->m_desc(_h);
            return !_out.empty();
        }
        bool hook_info::wkview(const anyptr& _h, variant& _out) const {
            const walker* w = static_cast<const walker*>(wkdt);
            if (!w->mgr) return false;
            const mod_mng::type_entry* e = w->mgr->type_info(_h.rid());
            if (!e || !e->m_view) return false;
            _out = e->m_view(_h);
            return _out.type() != -1;
        }

        bool hook_info::wkis_ent(const variant* _v) const {
            return _v && _v->is<anyptr>() &&
                   anyptr_ex<impl_import>::as(_v->to<anyptr>()) != nullptr;
        }

        bool hook_info::wkis_link(const variant* _v) const {
            return _v && _v->is<anyptr>() &&
                   anyptr_ex<impl_link>::as(_v->to<anyptr>()) != nullptr;
        }

        bool hook_info::wkis_func(const variant* _v) const {
            return _v && _v->is<anyptr>() &&
                   anyptr_ex<call_able>::as(_v->to<anyptr>()) != nullptr;
        }

        bool hook_info::wkis_area(const variant* _v) const {
            return _v && _v->is<anyptr>() &&
                   anyptr_ex<link_area>::as(_v->to<anyptr>()) != nullptr;
        }

        static std::string clean_frame_file(const vm_frame& _vf, impl_import* _root) {
            if (!_vf.ent || !_vf.ent->m_fly || _vf.ent == _root) return std::string();
            const std::string& p = _vf.ent->m_fly->m_path;
            auto pos = p.find_last_of("/\\");
            return (pos != std::string::npos && pos + 1 < p.size()) ? p.substr(pos + 1) : p;
        }

        static const vm_frame* top_clean_frame(const walker& _w) {
            const vm_state* vm = _w.m_active_vm ? _w.m_active_vm : _w.m_vm;
            if (!vm || vm->frames.empty()) return nullptr;
            const vm_frame& top = vm->frames.back();
            return top.is_clean ? &top : nullptr;
        }

        uint_32 hook_info::wkdt_row() const {
            auto& w = *static_cast<const walker*>(wkdt);
            if (const vm_frame* vf = top_clean_frame(w)) return vf->pos.row;
            return w.state.pos_slot().row;
        }

        uint_32 hook_info::wkdt_col() const {
            auto& w = *static_cast<const walker*>(wkdt);
            if (const vm_frame* vf = top_clean_frame(w)) return vf->pos.col;
            return w.state.pos_slot().col;
        }

        varmap hook_info::wkdt_pos() const {
            auto& w = *static_cast<const walker*>(wkdt);
            if (const vm_frame* vf = top_clean_frame(w)) {
                varmap m;
                m["row"] = variant(static_cast<int_64>(vf->pos.row));
                m["col"] = variant(static_cast<int_64>(vf->pos.col));
                m["ofst"] = variant(static_cast<int_64>(vf->pos.ofst));
                m["file"] = variant(clean_frame_file(*vf, w.state.root_entity));
                return m;
            }
            const scope_frame* f = w.state.frames->empty() ? nullptr : &w.state.frames->back();
            return walker::pos_map(f, w.state, w.state.root_entity);
        }

        std::list<varmap> hook_info::wkdt_fpos() const {
            auto& w = *static_cast<const walker*>(wkdt);
            std::list<varmap> out;

            const auto& sfs = *w.state.frames;
            const vm_state* vm = w.m_active_vm ? w.m_active_vm : w.m_vm;
            int_64 si = static_cast<int_64>(sfs.size()) - 1;
            int_64 vi = (vm && !vm->frames.empty())
                            ? static_cast<int_64>(vm->frames.size()) - 1
                            : -1;
            while (si >= 0 || vi >= 0) {
                while (vi >= 0 && !vm->frames[static_cast<size_t>(vi)].is_clean) --vi;
                if (vi >= 0 &&
                    static_cast<int_64>(vm->frames[static_cast<size_t>(vi)].scope_depth) > si) {
                    const vm_frame& vf = vm->frames[static_cast<size_t>(vi)];
                    varmap m;
                    m["row"] = variant(static_cast<int_64>(vf.pos.row));
                    m["col"] = variant(static_cast<int_64>(vf.pos.col));
                    m["ofst"] = variant(static_cast<int_64>(vf.pos.ofst));
                    m["file"] = variant(clean_frame_file(vf, w.state.root_entity));
                    m["func"] = variant(vf.proto ? vf.proto->name : std::string("?"));
                    out.push_back(std::move(m));
                    --vi;
                } else if (si >= 0) {
                    const scope_frame& sf = sfs[static_cast<size_t>(si)];
                    if ((sf.flags & FF_RET) || sf.pos.row) {
                        varmap m = walker::pos_map(&sf, w.state, w.state.root_entity);
                        m["func"] = variant(walker::pos_func(&sf));
                        out.push_back(std::move(m));
                    }
                    --si;
                }
            }
            varmap top = walker::pos_map(nullptr, w.state, w.state.root_entity);
            top["func"] = variant(std::string());
            out.push_back(std::move(top));
            return out;
        }

    }
}
