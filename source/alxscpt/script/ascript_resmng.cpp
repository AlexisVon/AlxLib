/*****************************************************************/ /**
 * \file   ascript_resmng.cpp
 * \brief  Resource layer implementation — AST cache + link handle pool
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#include "ascript_resmng.h"
#include "afile.h"
#include "averify.h"
#include "avarsolid.h"
#include "script/ascript_compile.h"
#include "script/ascript_emit.h"
#include "script/ascript_fwrap.h"
#include "script/ascript_lex.h"
#include "script/ascript_parse.h"
#include "script/ascript_rt.h"

#if defined(__linux__)
#    include <dlfcn.h>
#elif defined(_WIN32)
#    include <system_error>
#    include <windows.h>
#endif

namespace alx {
    namespace script {

        static bool is_absolute_path(const std::string& _p) {
            if (_p.empty()) return false;
            if (_p[0] == '/') return true;
#if defined(_WIN32)
            if (_p.size() >= 3 && _p[1] == ':' && (_p[2] == '\\' || _p[2] == '/')) return true;
#endif
            return false;
        }

        static std::string join_path(const std::string& _base, const std::string& _rel) {
            if (_base.empty()) return _rel;
            if (_rel.empty()) return _base;
            char last = _base.back();
            std::string sep = (last == '/' || last == '\\') ? "" : "/";
            return _base + sep + _rel;
        }

        static void fire(const alx::signal<uint_64, const std::string&>* _sig,
                         const std::string& _msg) {
            if (!_sig) return;
            _sig->exec(alx::this_tid(), _msg);
        }

        // the script layer's first background thread: one light pass per period, nothing else
        static const std::chrono::milliseconds HB_PERIOD(50);

        res_mng::res_mng() {
            m_hb_thread = std::thread([this] { hb_loop(); });
        }

        res_mng::~res_mng() {
            m_hb_stop.store(true, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(m_hb_wait_mtx);
            }
            m_hb_cv.notify_all();
            if (m_hb_thread.joinable()) m_hb_thread.join();
            clear();
        }

        void res_mng::hb_attach(hb_target* _t) {
            std::lock_guard<std::mutex> lk(m_hb_mtx);
            m_hb.push_back(_t);
        }

        void res_mng::hb_detach(hb_target* _t) {
            std::lock_guard<std::mutex> lk(m_hb_mtx);
            m_hb.remove(_t);
        }

        void res_mng::hb_loop() {
            while (true) {
                {
                    std::unique_lock<std::mutex> lk(m_hb_wait_mtx);
                    m_hb_cv.wait_for(lk, HB_PERIOD, [&] {
                        return m_hb_stop.load(std::memory_order_relaxed);
                    });
                }
                if (m_hb_stop.load(std::memory_order_relaxed)) break;

                auto t0 = std::chrono::steady_clock::now();
                bool threw = false;
                {
                    std::lock_guard<std::mutex> lk(m_hb_mtx);
                    for (hb_target* t : m_hb) {
                        try {
                            t->time_event();
                        } catch (...) {
                            threw = true;
                        }
                    }
                }
                auto cost = std::chrono::steady_clock::now() - t0;
                if (cost > HB_PERIOD) {
                    auto us = std::chrono::duration_cast<std::chrono::microseconds>(cost).count();
                    fire(&on_csys, "heartbeat overrun: " + std::to_string(us) + " us");
                }
                if (threw) fire(&on_csys, "heartbeat error: time_event() threw");
            }
        }

        // '@<16 hex>' is already the compile-side module key: decode it back, never hash it
        // plain path: SHA-256 of the path, first 8 bytes; a fresh hasher per call, so no lock
        uint_64 res_make_key(const std::string& _path) {
            if (!_path.empty() && _path[0] == '@')
                return bytes::from_hex(_path.substr(1)).to<uint_64>(0);

            alx::verify* h = alx::verify::create(alx::verify::SHA_256);
            auto_delete<alx::verify> guard(h);
            h->update(_path);
            return h->bytedigest().to<uint_64>(0);
        }

        // the ast pool's find-or-create: the ref is taken under the same lock as the find
        template <typename MapT, typename CreateFn, typename DiscardFn, typename NotifyFn>
        static typename MapT::mapped_type pool_ref_impl(MapT& _map,
                                                        thread_safe_readwrite<void>& _lock,
                                                        uint_64 _key, CreateFn&& _create,
                                                        DiscardFn&& _discard,
                                                        NotifyFn&& _notify) {
            // find and ref are one step under the read lock: an erase cannot slip in between them
            {
                thread_safe_rlock rl(_lock);
                auto it = _map.find(_key);
                if (it != _map.end()) {
                    it->second->m_ref.ref();
                    return it->second;
                }
            }
            // created outside the locks: parse can re-enter this pool from a host callback
            auto* created = _create();
            bool won = false;
            {
                thread_safe_wlock wl(_lock);
                auto it = _map.find(_key);
                if (it != _map.end()) {

                    if (created) _discard(created);
                    it->second->m_ref.ref();
                    return it->second;
                }
                if (!created) return nullptr;
                _map[_key] = created;
                won = true;
            }
            if (won) _notify(created);
            return created;
        }

        // true = this was the last reference, so the entry is gone and the caller may delete it
        template <typename MapT>
        static bool pool_release_impl(MapT& _map, thread_safe_readwrite<void>& _lock,
                                      typename MapT::mapped_type _r) {
            thread_safe_wlock wl(_lock);
            if (_r->m_ref.deref()) return false;
            auto it = _map.find(_r->m_id);
            if (it == _map.end()) return false;
            _map.erase(it);
            return true;
        }

        ast_resource* res_mng::ref_ast(const std::string& _path, walker* _w,
                                       script_exception& _err) {
            uint_64 key = res_make_key(_path);
            return pool_ref_impl(m_asts, m_lock, key, [&]() -> ast_resource* {
                                     ast_resource* r = new ast_resource();
                                     auto_delete<ast_resource> guard(r);
                                     r->m_id = key;
                                     r->m_path = _path;
                                     _err = {error_type::NoError, std::string()};
                                     if (!load_module_ast(_path, _w, r, _err)) {
                                         if (_err.type == error_type::NoError)
                                             _err = {error_type::ImportError,
                                                     std::string("Cannot load module: ") + _path};
                                         return nullptr;
                                     }
                                     r->m_ref.init_owned();
                                     return guard.take(); }, [](ast_resource* _r) { delete _r; }, [&](ast_resource*) { fire(&on_csys, "ast load: " + _path); });
        }

#if !ALEXISLIB_STATIC
#    if defined(__linux__)
        static std::string link_error_detail() {
            const char* err = dlerror();
            return err ? err : "unknown error";
        }
#    elif defined(_WIN32)
        static std::string link_error_detail(DWORD _code) {
            std::string detail = std::to_string(_code) + " (" +
                                 std::system_category().message(static_cast<int>(_code)) + ")";
            if (_code == 126)
                detail += " [a dependency could not be found]";
            else if (_code == 193)
                detail += " [not a valid image: corrupt file or architecture mismatch]";
            else if (_code == 1114)
                detail += " [DllMain failed]";
            return detail;
        }
#    endif
#endif

        // a link resource carries no count: it stays pooled until clear()
        static void unload_module_link(link_resource* _r) {
            if (!_r->m_handle) return;
#if !ALEXISLIB_STATIC
#    if defined(__linux__)
            dlclose(_r->m_handle);
#    elif defined(_WIN32)
            FreeLibrary((HMODULE) _r->m_handle);
#    endif
#endif
        }

        // deletes a link resource that never reached the pool, its dlopen handle included
        struct link_discard {
            explicit link_discard(link_resource* _r) : m_r(_r) {}
            ~link_discard() {
                if (!m_r) return;
                unload_module_link(m_r);
                delete m_r;
            }
            link_resource* take() {
                link_resource* r = m_r;
                m_r = nullptr;
                return r;
            }
            link_resource* m_r;
        };

        link_resource* res_mng::ref_link(const std::string& _path, walker* _w,
                                         script_exception& _err) {
            (void) _w;
            uint_64 key = res_make_key(_path);
            {
                thread_safe_rlock rl(m_lock);
                auto it = m_links.find(key);
                if (it != m_links.end()) return it->second;
            }
            // created outside the locks: dlopen can re-enter this pool from a host callback
            auto* created = new link_resource();
            link_discard guard(created);
            created->m_id = key;
            created->m_path = _path;
            if (!load_module_link(_path, created, _err)) {
                // a concurrent first take may have pooled it while ours failed
                thread_safe_rlock rl(m_lock);
                auto it = m_links.find(key);
                if (it != m_links.end()) return it->second;
                return nullptr;
            }
            link_resource* kept = nullptr;
            {
                thread_safe_wlock wl(m_lock);
                auto it = m_links.find(key);
                if (it != m_links.end()) kept = it->second;
                else m_links[key] = created;
            }
            if (kept) return kept; // a concurrent first take won: the guard drops ours outside the lock
            guard.take();
            fire(&on_csys, "link load: " + _path);
            return created;
        }

        void res_mng::release_ast(ast_resource* _r) {
            if (!_r) return;
            if (!pool_release_impl(m_asts, m_lock, _r)) return;
            // erased from the pool but not deleted yet: the event still reads _r->m_path
            fire(&on_csys, "ast unload: " + _r->m_path);
            delete _r;
        }
        // the only link unload point; refcounts are ignored, so anything still held outside this pool dangles
        void res_mng::clear() {
            while (!m_asts.empty()) {
                ast_resource* r;
                {
                    thread_safe_wlock wl(m_lock);
                    auto it = m_asts.begin();
                    r = it->second;
                    m_asts.erase(it);
                }
                delete r;
            }
            while (!m_links.empty()) {
                link_resource* r;
                {
                    thread_safe_wlock wl(m_lock);
                    auto it = m_links.begin();
                    r = it->second;
                    m_links.erase(it);
                }
                fire(&on_csys, "link unload: " + r->m_path);
                unload_module_link(r);
                delete r;
            }
        }

        static bool load_axp_outer(const varmap& _outer, const std::string& _path, walker* _w,
                                   ast_resource* _res, script_exception& _err) {
            bytes enc_key;
            if (!walker::call_verify_hook(*_w, _path, _outer, enc_key)) {
                _err = {error_type::InterruptedError,
                        _w->m_interrupt_desc.empty() ? std::string("interrupted")
                                                     : _w->m_interrupt_desc};
                return false;
            }
            if (_outer.contain("enc") && enc_key.empty()) {
                _err = {error_type::ImportError,
                        std::string("encrypted binary: missing key: ") + _path};
                return false;
            }
            if (_outer.contain("bc")) {
                bc_package pkg;
                if (decompress_bc_inner(_outer, pkg, bytes_view(enc_key))) {
                    _res->m_bc = std::move(pkg.main_mod);
                    for (size_t i = 0; i < pkg.modules.size(); ++i)
                        _res->m_inner_modules[pkg.modules[i].key] =
                            variant(std::move(pkg.modules[i].bc_bytes));
                    return true;
                }
                _err = {error_type::ImportError,
                        std::string("corrupt or tampered binary: ") + _path};
                return false;
            }
            varmap inner_modules;
            if (_outer.contain("ast")) {
                if (decompress_inner(_outer, _res->m_ast, inner_modules, bytes_view(enc_key))) {
                    _res->m_inner_modules = std::move(inner_modules);
                    emit_module(_res->m_ast, _res->m_bc, nullptr, _w->m_cfg.opt_enable);
                    return !_res->m_bc.empty();
                }
                _err = {error_type::ImportError,
                        std::string("corrupt or tampered binary: ") + _path};
                return false;
            }
            return false;
        }

        static bool load_embedded_bc_bytes(const bytes& _raw, const std::string& _path, walker* _w,
                                           ast_resource* _res, script_exception& _err) {
            if (bc_decode(bytes_view(_raw), _res->m_bc) && !_res->m_bc.empty()) return true;
            if (varsolid::is_valid(bytes_view(_raw))) {
                varmap outer = varsolid::to_varmap(bytes_view(_raw));
                if (!outer.empty() && (outer.contain("bc") || outer.contain("ast")))
                    return load_axp_outer(outer, _path, _w, _res, _err);
            }
            return false;
        }

        bool res_mng::load_module_ast(const std::string& _path, walker* _w,
                                      ast_resource* _res, script_exception& _err) const {

            // fast path: the .axp-embedded module table -- an inner module need not exist as a file
            if (_w->state.compiled_modules) {
                if (_w->state.compiled_modules->contain(_path)) {
                    const variant& mod_v = _w->state.compiled_modules->value(_path);
                    if (mod_v.is<bytes>())
                        return load_embedded_bc_bytes(mod_v.to<bytes>(), _path, _w, _res, _err);
                    if (mod_v.is_map()) {
                        const varmap& vm = mod_v.to<varmap>();
                        if (vm.contain("bc") && vm.value("bc").is<bytes>())
                            return load_embedded_bc_bytes(vm.value("bc").to<bytes>(), _path, _w, _res,
                                                          _err);
                        if (vm.contain("ast")) {
                            _res->m_ast = vm.value("ast").to<varvec>();
                            if (!_res->m_ast.empty()) {
                                emit_module(_res->m_ast, _res->m_bc, nullptr, _w->m_cfg.opt_enable);
                                return !_res->m_bc.empty();
                            }
                        }
                    }
                    if (mod_v.is_vec()) {
                        _res->m_ast = mod_v.to<varvec>();
                        if (!_res->m_ast.empty()) {
                            emit_module(_res->m_ast, _res->m_bc, nullptr, _w->m_cfg.opt_enable);
                            return !_res->m_bc.empty();
                        }
                    }
                }
            }

            std::string sfx = file_info(_path).suffix();
            // suffix dispatch: 1 = .axc, 2 = .axp, 0 = anything else, tried both ways
            int flag = (sfx == ".axc") ? 1 : (sfx == ".axp") ? 2
                                                             : 0;

            if (0 == flag || 2 == flag) {

                bytes content = file::read_all(_path);
                if (!content.empty() && varsolid::is_valid(bytes_view(content))) {
                    varmap outer = varsolid::to_varmap(bytes_view(content));
                    if (!outer.empty() && (outer.contain("bc") || outer.contain("ast")))
                        return load_axp_outer(outer, _path, _w, _res, _err);
                }

                if (!content.empty()) {
                    token_list tl;
                    tl.tokenize(bytes_view(content));
                    parser p(tl, nullptr, _path, *_w->state.m_search_paths,
                             _w->m_cfg.parse_depth, nullptr, nullptr, nullptr, std::string(), 0,
                             _w->m_cfg.debug_enable);
                    _res->m_ast = p.parse();
                    if (!p.has_error() && !_res->m_ast.empty()) {
                        emit_module(_res->m_ast, _res->m_bc, nullptr, _w->m_cfg.opt_enable);
                        return !_res->m_bc.empty();
                    }
                }
            }
            if (0 == flag || 1 == flag) {

                bytes content = file::read_all(_path);
                if (content.empty()) return false;
                token_list tl;
                tl.tokenize(bytes_view(content));
                parser p(tl, nullptr, _path, *_w->state.m_search_paths,
                         _w->m_cfg.parse_depth, nullptr, nullptr, nullptr, std::string(), 0,
                         _w->m_cfg.debug_enable);
                _res->m_ast = p.parse();
                if (!p.has_error() && !_res->m_ast.empty()) {
                    emit_module(_res->m_ast, _res->m_bc, nullptr, _w->m_cfg.opt_enable);
                    return !_res->m_bc.empty();
                }
                return false;
            }
            return false;
        }

        bool res_mng::load_module_link(const std::string& _path, link_resource* _res,
                                       script_exception& _err) {
            // entry points stay unvalidated here: the instance layer null-tests each before calling
#if ALEXISLIB_STATIC
            (void) _res;
            fire(&on_csys, std::string("link error: disabled in static build: ") + _path);
            _err = {error_type::LinkError, std::string("Cannot link: disabled in static build: ") + _path};
            return false;
#else
#    if defined(__linux__)
            void* h = dlopen(_path.c_str(), RTLD_NOW);
            if (!h) {
                std::string detail = link_error_detail();
                fire(&on_csys, std::string("link error: dlopen failed: ") + _path + ": " + detail);
                _err = {error_type::LinkError, std::string("Cannot link: ") + _path + ": " + detail};
                return false;
            }
            using bind_fn_t = void (*)(fwrap&);
            _res->m_load_fn = (bind_fn_t) dlsym(h, LINK_LOAD);
            _res->m_create_fn = (script_create) dlsym(h, LINK_CREATE);
            _res->m_release_fn = (script_release) dlsym(h, LINK_RELEASE);
            _res->m_unload_fn = (script_unload) dlsym(h, LINK_UNLOAD);
#    elif defined(_WIN32)
            HMODULE h = LoadLibraryA(_path.c_str());
            if (!h) {
                std::string detail = link_error_detail(GetLastError());
                fire(&on_csys, std::string("link error: LoadLibrary failed: ") + _path + ": " + detail);
                _err = {error_type::LinkError, std::string("Cannot link: ") + _path + ": " + detail};
                return false;
            }
            using bind_fn_t = void (*)(fwrap&);
            _res->m_load_fn = (bind_fn_t) GetProcAddress(h, LINK_LOAD);
            _res->m_create_fn = (script_create) GetProcAddress(h, LINK_CREATE);
            _res->m_release_fn = (script_release) GetProcAddress(h, LINK_RELEASE);
            _res->m_unload_fn = (script_unload) GetProcAddress(h, LINK_UNLOAD);
#    endif
            _res->m_handle = h;
            return true;
#endif
        }

        // returns the resolved absolute path, not the caller's spelling: the pool is keyed on it
        std::string res_mng::resolve_runtime_path(const std::string& _path,
                                                  impl_import* _inst,
                                                  const std::list<std::string>& _search_paths,
                                                  const varmap* _compiled_modules) {
            if (_path.empty()) return {};
            if (_path[0] == '@' && _compiled_modules) {
                if (_compiled_modules->contain(_path)) return _path;
            }
            if (is_absolute_path(_path) && file_info(_path).is_exist())
                return file_info(_path).path();

            // instance env paths (own directory, replaced by env()) win over the configured ones
            if (_inst) {
                for (const auto& ep : _inst->m_env_paths) {
                    std::string joined = join_path(ep, _path);
                    if (file_info(joined).is_exist())
                        return file_info(joined).path();
                }
            }
            for (const auto& sp : _search_paths) {
                std::string joined = join_path(sp, _path);
                if (file_info(joined).is_exist())
                    return file_info(joined).path();
            }
            {
                file_info fi(_path);
                if (fi.is_exist()) return fi.path();
            }
            if (file_info(_path).is_exist())
                return file_info(_path).path();
            return {};
        }

        static bool has_extension(const std::string& _path) {
            auto pos = _path.find_last_of("/\\");
            auto name = (pos == std::string::npos) ? _path : _path.substr(pos + 1);
            return name.find('.') != std::string::npos;
        }

        std::string res_mng::resolve_runtime_path_auto_import(const std::string& _path,
                                                              impl_import* _inst,
                                                              const std::list<std::string>& _search_paths,
                                                              const varmap* _compiled_modules) {
            if (has_extension(_path)) return {};
            static const char* exts[] = {".axp", ".axc"};
            for (auto ext : exts) {
                std::string r = resolve_runtime_path(_path + ext, _inst, _search_paths, _compiled_modules);
                if (!r.empty()) return r;
            }
            return {};
        }

        std::string res_mng::resolve_runtime_path_auto_link(const std::string& _path,
                                                            impl_import* _inst,
                                                            const std::list<std::string>& _search_paths,
                                                            const varmap* _compiled_modules) {
            if (has_extension(_path)) return {};
#if defined(__linux__)
            static const char* exts[] = {".so"};
#elif defined(_WIN32)
            static const char* exts[] = {".dll"};
#elif defined(__APPLE__)
            static const char* exts[] = {".dylib"};
#else
            static const char* exts[] = {};
#endif
            for (auto ext : exts) {
                std::string r = resolve_runtime_path(_path + ext, _inst, _search_paths, _compiled_modules);
                if (!r.empty()) return r;
            }
            return {};
        }

    }
}
