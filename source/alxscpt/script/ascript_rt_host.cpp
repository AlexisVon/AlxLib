/*****************************************************************/ /**
 * \file   ascript_rt_host.cpp
 * \brief  Runtime host shell: yield queue, entry ladder, hook, trace, module and call ports
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 *********************************************************************/
#include "ascript_rt.h"
#include "ascript_bc.h"
#include "ascript_emit.h"
#include "ascript_vm.h"

#include "ascript.h"
#include "ascript_compile.h"
#include "ascript_dot.h"
#include "ascript_fwrap.h"
#include "ascript_modmng.h"
#include "ascript_parse.h"
#include "ascript_trace.h"
#include "ascript_utils.h"
#include <algorithm>
#include <memory>
#include <new>
#include <stdexcept>
#include <utility>

namespace alx {
    namespace script {
        namespace {
            // New code runs on a clean root: frames repoint at a local empty deque and the previous
            // pointer is restored on the way out, so nested service levels unwind naturally
            struct context_guard {
                walker& w;
                frame_stack spare;
                frame_stack* saved_frames;
                vm_state* saved_vm;
                impl_import* saved_current;
                uint_8 saved_ctrl;
                src_pos saved_pos;

                explicit context_guard(walker& _w)
                    : w(_w), saved_frames(_w.state.frames), saved_vm(_w.state.vm),
                      saved_current(_w.state.current), saved_ctrl(_w.state.ctrl_flags),
                      saved_pos(_w.state.top_pos) {
                    _w.state.frames = &spare;
                    _w.state.vm = nullptr;
                    _w.state.current = &_w.m_root;
                    _w.state.ctrl_flags = 0;
                    _w.state.top_pos = src_pos();
                    ++_w.state.scope_ver;
                }
                ~context_guard() {
                    // unwind inner-to-outer: a frame dtor truncates the store to its base, and a
                    // front-to-back destruction would regrow it through the higher bases
                    while (!spare.empty()) spare.pop_back();
                    w.state.frames = saved_frames;
                    w.state.vm = saved_vm;
                    w.state.current = saved_current;
                    w.state.ctrl_flags = saved_ctrl;
                    w.state.top_pos = saved_pos;
                    ++w.state.scope_ver;
                }
            };

            // active op_yield levels, argument evaluation included
            struct yield_depth_guard {
                walker& w;
                explicit yield_depth_guard(walker& _w) : w(_w) { ++w.m_yield_depth; }
                ~yield_depth_guard() { --w.m_yield_depth; }
            };
        }

        yield_queue::~yield_queue() {
            drain(error_type::YieldError, "not executed");
        }

        std::future<result> yield_queue::push(std::string _name, varvec&& _args, uint_32 _pri,
                                              uint_32 _expiry_ms, uint_32 _delay_ms) {
            std::promise<result> pro;
            std::future<result> fut = pro.get_future();
            bool accepted = false;
            bool should_wake = false;
            {
                std::lock_guard<std::mutex> lk(m_mtx);
                size_t max = m_limit.load(std::memory_order_relaxed);
                if (!max || m_total < max) {
                    std::chrono::steady_clock::time_point ttd{};
                    std::chrono::steady_clock::time_point nbf{};
                    if (_expiry_ms || _delay_ms) {
                        auto now = std::chrono::steady_clock::now();
                        if (_expiry_ms) ttd = now + std::chrono::milliseconds(_expiry_ms);
                        if (_delay_ms) nbf = now + std::chrono::milliseconds(_delay_ms);
                    }
                    uint_64 seq = ++m_next_seq;
                    // Reserve container slot first so allocation failure leaves _args untouched
                    if (_delay_ms) {
                        m_delayed.push_back(nullptr);
                        try {
                            m_delayed.back() = new yield_request{
                                std::move(_name), std::move(_args), ttd, nbf, std::move(pro), _pri,
                                seq};
                        } catch (...) {
                            m_delayed.pop_back();
                            throw;
                        }
                    } else {
                        auto& dq = m_ready[_pri];
                        dq.push_back(nullptr);
                        try {
                            dq.back() = new yield_request{std::move(_name), std::move(_args), ttd,
                                                          nbf, std::move(pro), _pri, seq};
                        } catch (...) {
                            dq.pop_back();
                            if (dq.empty()) m_ready.erase(_pri);
                            throw;
                        }
                        should_wake = (m_waiters > 0);
                    }
                    ++m_total;
                    if (_expiry_ms) ++m_expiring;
                    accepted = true;
                }
            }
            if (!accepted) {
                pro.set_value(result{variant(std::string("yield full")), 0, error_type::YieldError});
                return fut;
            }
            if (should_wake) m_cv.notify_one();
            return fut;
        }

        yield_request* yield_queue::pop_max() {
            std::lock_guard<std::mutex> lk(m_mtx);
            if (m_ready.empty()) return nullptr;
            auto it = std::prev(m_ready.end());
            auto& dq = it->second;
            yield_request* req = dq.front();
            dq.pop_front();
            if (dq.empty()) m_ready.erase(it);
            --m_total;
            if (req->ttd != std::chrono::steady_clock::time_point{}) --m_expiring;
            return req;
        }

        void yield_queue::tick(std::chrono::steady_clock::time_point _now) {
            std::vector<yield_request*> dead;
            bool should_wake = false;
            {
                std::unique_lock<std::mutex> lk(m_mtx, std::try_to_lock);
                if (!lk.owns_lock()) return;
                if (m_expiring == 0 && m_delayed.empty()) return;

                if (m_expiring > 0) {
                    for (auto mit = m_ready.begin(); mit != m_ready.end();) {
                        auto& dq = mit->second;
                        for (auto it = dq.begin(); it != dq.end();) {
                            if (expired(**it, _now)) {
                                dead.push_back(*it);
                                it = dq.erase(it);
                                --m_total;
                                --m_expiring;
                            } else {
                                ++it;
                            }
                        }
                        if (dq.empty()) mit = m_ready.erase(mit);
                        else ++mit;
                    }
                }

                bool any_ready = false;
                for (size_t i = 0; i < m_delayed.size();) {
                    yield_request* req = m_delayed[i];
                    // Expiry wins over eligibility when both land in the same pass
                    if (expired(*req, _now)) {
                        dead.push_back(req);
                        m_delayed[i] = m_delayed.back();
                        m_delayed.pop_back();
                        --m_total;
                        --m_expiring;
                        continue;
                    }
                    if (req->nbf <= _now) {
                        req->nbf = std::chrono::steady_clock::time_point{};
                        m_delayed[i] = m_delayed.back();
                        m_delayed.pop_back();
                        auto& dq = m_ready[req->pri];
                        auto pos = std::lower_bound(
                            dq.begin(), dq.end(), req->seq,
                            [](const yield_request* _a, uint_64 _seq) { return _a->seq < _seq; });
                        dq.insert(pos, req);
                        any_ready = true;
                        continue;
                    }
                    ++i;
                }
                if (any_ready && m_waiters > 0) should_wake = true;
            }
            for (yield_request* req : dead) {
                req->ret.set_value(result{variant(std::string("expired")), 0, error_type::YieldError});
                delete req;
            }
            if (should_wake) m_cv.notify_all();
        }

        uint_64 yield_queue::clear(uint_32 _priority, uint_64 _maxcnt) {
            std::vector<yield_request*> gone;
            {
                std::lock_guard<std::mutex> lk(m_mtx);
                if (_maxcnt == 0) {
                    for (auto mit = m_ready.begin(); mit != m_ready.end() && mit->first <= _priority;) {
                        for (yield_request* req : mit->second) {
                            gone.push_back(req);
                            --m_total;
                            if (req->ttd != std::chrono::steady_clock::time_point{}) --m_expiring;
                        }
                        mit = m_ready.erase(mit);
                    }
                    for (size_t i = 0; i < m_delayed.size();) {
                        if (m_delayed[i]->pri <= _priority) {
                            yield_request* req = m_delayed[i];
                            gone.push_back(req);
                            m_delayed[i] = m_delayed.back();
                            m_delayed.pop_back();
                            --m_total;
                            if (req->ttd != std::chrono::steady_clock::time_point{}) --m_expiring;
                        } else {
                            ++i;
                        }
                    }
                } else {
                    while (static_cast<uint_64>(gone.size()) < _maxcnt) {
                        uint_64 best_seq = std::numeric_limits<uint_64>::max();
                        auto best_ready = m_ready.end();
                        size_t best_delayed = m_delayed.size();

                        for (auto mit = m_ready.begin();
                             mit != m_ready.end() && mit->first <= _priority; ++mit) {
                            if (!mit->second.empty() && mit->second.front()->seq < best_seq) {
                                best_seq = mit->second.front()->seq;
                                best_ready = mit;
                            }
                        }
                        for (size_t i = 0; i < m_delayed.size(); ++i) {
                            if (m_delayed[i]->pri <= _priority && m_delayed[i]->seq < best_seq) {
                                best_seq = m_delayed[i]->seq;
                                best_ready = m_ready.end();
                                best_delayed = i;
                            }
                        }
                        if (best_ready != m_ready.end()) {
                            yield_request* req = best_ready->second.front();
                            best_ready->second.pop_front();
                            if (best_ready->second.empty()) m_ready.erase(best_ready);
                            gone.push_back(req);
                            --m_total;
                            if (req->ttd != std::chrono::steady_clock::time_point{}) --m_expiring;
                        } else if (best_delayed < m_delayed.size()) {
                            yield_request* req = m_delayed[best_delayed];
                            m_delayed[best_delayed] = m_delayed.back();
                            m_delayed.pop_back();
                            gone.push_back(req);
                            --m_total;
                            if (req->ttd != std::chrono::steady_clock::time_point{}) --m_expiring;
                        } else {
                            break;
                        }
                    }
                }
            }
            for (yield_request* req : gone) {
                req->ret.set_value(result{variant(std::string("cleared")), 0, error_type::YieldError});
                delete req;
            }
            return static_cast<uint_64>(gone.size());
        }

        void yield_queue::drain(error_type _type, const std::string& _msg) {
            std::vector<yield_request*> all;
            {
                std::lock_guard<std::mutex> lk(m_mtx);
                all.reserve(m_total);
                for (auto& kv : m_ready) {
                    for (yield_request* req : kv.second) all.push_back(req);
                }
                m_ready.clear();
                for (yield_request* req : m_delayed) all.push_back(req);
                m_delayed.clear();
                m_total = 0;
                m_expiring = 0;
            }
            for (yield_request* req : all) {
                req->ret.set_value(result{variant(_msg), 0, _type});
                delete req;
            }
        }

        void yield_queue::wait_for_item(std::chrono::steady_clock::time_point _deadline,
                                        const std::atomic<bool>& _stop) {
            std::unique_lock<std::mutex> lk(m_mtx);
            ++m_waiters;
            struct waiter_guard {
                uint_32& w;
                ~waiter_guard() { --w; }
            } wg{m_waiters};
            m_cv.wait_until(lk, _deadline, [&] {
                return _stop.load(std::memory_order_relaxed) || !m_ready.empty();
            });
        }

        void yield_queue::wake() {
            // the lock round-trip pairs with the caller's flag store: a wakeup cannot slip between
            // a waiter's predicate check and its sleep
            {
                std::lock_guard<std::mutex> lk(m_mtx);
            }
            m_cv.notify_all();
        }

        walker::walker(const engine_config& _cfg) : m_cfg(_cfg), m_yq(_cfg) {
            // a hook carried in the config fires from the first exec; these are the atomics set_hook() maintains
            m_hook.store(_cfg.hook_fn_ptr);
            m_hook_ud.store(_cfg.hook_ud);
            m_hook_interval.store(_cfg.hook_interval);
        }
        walker::~walker() {
            vm_destroy_state(m_vm);
            m_vm = nullptr;
        }

        void walker::reset() {
            // settle queued deliveries before the store and the module layer they may point into go
            m_yq.drain(error_type::YieldError, "not executed");
            state.clear();
            state.m_cfg = &m_cfg;
            m_insn = 0;
            m_insn_total = 0;
            m_interrupted = false;
            m_interrupt_desc.clear();

            m_root = impl_import();
            m_root.m_fly = &m_root_fly;
            m_root_fly.m_ast = nullptr;
            m_root_fly.m_root.m_store.clear();
            m_root_fly.m_path.clear();
            m_root_fly.m_root.m_env_paths.clear();
            m_root_bcs.clear();
            vm_clear_ic(m_vm);
            state.root = &m_root;
            state.current = &m_root;
            state.root_entity = &m_root;
        }

        bool walker::checkpoint_fire() {
            m_insn = 0;
            ++m_insn_total;
            return call_hook(*this, hook_event::exec, variant(static_cast<int_64>(m_insn_total)));
        }

        variant walker::entry_vm(void*) {
            if (!m_vm) m_vm = new vm_state();
            return vm_exec(*this, m_root_bcs.back(), *m_vm);
        }

        variant walker::entry_call(void* _ud) {
            auto& c = *static_cast<call_ctx*>(_ud);
            return vm_call_def(*this, state.current, c.ca, c.name,
                               c.args.empty() ? nullptr : c.args.data(), c.args.size());
        }

        variant walker::entry_init(void* _ud) {
            auto* fly = static_cast<fly_import*>(_ud);
            return vm_exec(*this, fly->m_ast->m_bc);
        }

        engine::result walker::run_entry(const std::chrono::steady_clock::time_point& _t0,
                                         entry_fn _fn, void* _ud) {
            // the entry point is the safety net under RAII: a torn leave must not poison this run,
            // and the frame side is three narrow fields -- state.clear() would drop the root bindings
            state.unwind_frames();
            state.current = &m_root;
            state.ctrl_flags = 0;
            state.clear_pos();

            // Trim idle register pages after any uncaught exception trace has been formatted
            struct vm_trim_guard {
                walker& w;
                ~vm_trim_guard() {
                    if (w.m_vm && w.m_vm->frames.empty()) w.m_vm->regs.trim_idle();
                }
            } trim_guard{*this};

            engine::result res;
            try {
                res.value = (this->*_fn)(_ud);
            } catch (const script_exception& _e) {
                if (m_interrupted) return interrupt_result(_t0);
                std::string trace;
                try {
                    trace = walk_state_trace(*this);
                } catch (...) {
                }
                std::string msg = strutil::format("Uncaught: [%1] %2",
                                                  error_type_name(_e.type), _e.info);
                if (!trace.empty()) msg += "\n" + trace;
                if (state.on_cerr) state.on_cerr->exec(msg);
                res.value = _e.info;
                res.error = _e.type;
            } catch (const std::bad_alloc&) {
                if (m_interrupted) return interrupt_result(_t0);
                if (state.on_cerr) state.on_cerr->exec("MemoryError: out of memory");
                res.value = variant(std::string("out of memory"));
                res.error = error_type::MemoryError;
            } catch (const std::length_error& _e) {
                if (m_interrupted) return interrupt_result(_t0);
                if (state.on_cerr) state.on_cerr->exec(std::string("MemoryError: ") + _e.what());
                res.value = variant(std::string(_e.what()));
                res.error = error_type::MemoryError;
            } catch (const std::exception& _e) {
                if (m_interrupted) return interrupt_result(_t0);
                if (state.on_cerr) state.on_cerr->exec("NativeError: " + std::string(_e.what()));
                res.value = variant(std::string(_e.what()));
                res.error = error_type::NativeError;
            } catch (...) {
                if (m_interrupted) return interrupt_result(_t0);
                if (state.on_cerr) state.on_cerr->exec("NativeError: unknown");
                res.error = error_type::NativeError;
            }
            if (m_interrupted) return interrupt_result(_t0);
            res.elapsed_us = static_cast<int_64>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - _t0)
                    .count());
            return res;
        }

        engine::result walker::interrupt_result(const std::chrono::steady_clock::time_point& _t0) {
            // the hook's reject reason, written through hook_info::desc
            std::string desc = m_interrupt_desc;
            std::string reason = "execution interrupted";
            if (!desc.empty()) reason += " — " + desc;
            if (state.on_cerr) state.on_cerr->exec("Uncaught: [InterruptedError] " + reason);
            engine::result r;
            r.value = variant(reason);
            r.error = error_type::InterruptedError;
            r.elapsed_us = static_cast<int_64>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - _t0)
                    .count());
            return r;
        }

        // Serve queued deliveries in priority order until the count/time budget ends or the queue
        // runs dry; the serviced call runs under root pose and the outer posture is restored by RAII
        variant walker::op_yield(const varvec& _tree, walker& _w) {
            if (_w.m_init_walk)
                throw script_exception{error_type::YieldError,
                                       std::string("yield: not available during module init")};
            // the nesting cap (0 = unlimited): the level past it is an ordinary script-level
            // error, which the serviced call may catch
            size_t nest = _w.m_cfg.yield_nest;
            if (nest && _w.m_yield_depth >= nest)
                throw script_exception{error_type::YieldError, std::string("nested yield")};
            yield_depth_guard _depth(_w);
            if (_tree.size() > 3)
                throw script_exception{error_type::ArgError, std::string("yield: at most 2 arguments")};

            int_64 time_ms = 0;
            int_64 max_cnt = 0;
            if (_tree.size() > 1) {
                time_ms = to_int_strict(walker::eval_arg(_tree[1], _w));
                if (time_ms < 0)
                    throw script_exception{error_type::ArgError,
                                           std::string("yield: time_ms must not be negative")};
                // a year is "until interrupted" here; the clamp keeps the deadline arithmetic in range
                if (time_ms > 365LL * 24 * 3600 * 1000) time_ms = 365LL * 24 * 3600 * 1000;
            }
            if (_tree.size() > 2) {
                max_cnt = to_int_strict(walker::eval_arg(_tree[2], _w));
                if (max_cnt < 0)
                    throw script_exception{error_type::ArgError,
                                           std::string("yield: maxcnt must not be negative")};
            }
            std::chrono::steady_clock::time_point deadline{};
            if (time_ms > 0)
                deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(time_ms);

            context_guard pose(_w);

            // the interrupt teardown: every delivery, the in-flight one included, reports the
            // interrupt itself, with the hook's reject reason when there is one
            auto hard_stop = [&](std::promise<result>* _current) {
                std::string why = _w.m_interrupt_desc.empty() ? std::string("interrupted")
                                                              : _w.m_interrupt_desc;
                if (_current) _current->set_value(result{variant(why), 0, error_type::InterruptedError});
                _w.m_yq.drain(error_type::InterruptedError, why);
            };

            size_t served = 0;
            while (true) {
                if (_w.m_interrupted) {
                    hard_stop(nullptr);
                    return variant();
                }
                std::chrono::steady_clock::time_point now{};
                bool has_now = false;
                if (time_ms > 0) {
                    now = std::chrono::steady_clock::now();
                    has_now = true;
                    if (now >= deadline) break;
                }
                if (max_cnt > 0 && served >= static_cast<size_t>(max_cnt)) break;
                yield_request* req = _w.m_yq.pop_max();
                if (!req) {
                    if (time_ms == 0) break;
                    _w.m_yq.wait_for_item(deadline, _w.m_interrupted);
                    continue;
                }
                if (req->ttd != std::chrono::steady_clock::time_point{}) {
                    if (!has_now) {
                        now = std::chrono::steady_clock::now();
                        has_now = true;
                    }
                    if (req->ttd <= now) {
                        req->ret.set_value(
                            result{variant(std::string("expired")), 0, error_type::YieldError});
                        delete req;
                        continue;
                    }
                }

                std::string name = std::move(req->name);
                varvec args = std::move(req->args);
                std::promise<result> pro = std::move(req->ret);
                delete req;
                ++served;

                // the failures in between land in the result directly; the only exception that
                // travels is a script one raised by the call, and run_entry catches it (call's ladder)
                engine::result res;
                std::string err;
                call_able* ca = resolve_def(_w.m_root, name, err);
                if (!ca) {
                    res.value = variant(std::move(err));
                    res.error = error_type::NameError;
                } else {
                    call_ctx cw;
                    cw.ca = ca;
                    cw.name = std::move(name);
                    cw.args = std::move(args);
                    auto call_t0 = has_now ? now : std::chrono::steady_clock::now();
                    res = _w.run_entry(call_t0, &walker::entry_call, &cw);
                    // an error path leaves the serviced call's frames behind; drop them inner-first
                    _w.state.unwind_frames();
                }
                // the flag is the interrupt's truth: a native that raises an InterruptedError
                // without one is just an ordinary failed call
                if (_w.m_interrupted) {
                    hard_stop(&pro);
                    return variant();
                }
                pro.set_value(std::move(res));
            }
            return variant(static_cast<int_64>(served));
        }


        variant walker::op_import(const varvec& _tree, walker& _w, variant* _slot_out) {
            if (_tree.size() < 3) return variant();
            std::string path_val = _tree[1].to<std::string>();
            std::string alias = _tree[2].to<std::string>();
            if (alias.empty()) return variant();

            if (!_w.mgr) return variant();

            walker::check_name_conflict(_w, alias);

            script_exception err{error_type::UnknownError, std::string()};
            impl_import* child = _w.mgr->make_import(path_val, &_w, err);
            if (!child) {

                // An interrupt must not be catchable: the failure branch returns instead of throwing through a try
                if (err.type == error_type::InterruptedError) {
                    _w.m_interrupted = true;
                    return variant();
                }
                throw err;
            }

            child->m_parent = _w.state.current;
            child->m_alias = alias;
            if (_slot_out) {
                *_slot_out = variant(anyptr_ex<impl_import>::make(child));
            } else {
                walker::store_raw(_w, variant(alias),
                                  variant(anyptr_ex<impl_import>::make(child)));
            }
            return variant();
        }

        variant walker::op_link(const varvec& _tree, walker& _w, variant* _slot_out) {
            if (_tree.size() < 3) return variant();
            std::string path_val = _tree[1].to<std::string>();
            std::string alias = _tree[2].to<std::string>();
            if (alias.empty()) return variant();

            if (!_w.mgr) return variant();

            walker::check_name_conflict(_w, alias);

            script_exception err{error_type::UnknownError, std::string()};
            impl_link* child = _w.mgr->make_link(path_val, &_w, err);
            if (!child) {

                if (err.type == error_type::InterruptedError) {
                    _w.m_interrupted = true;
                    return variant();
                }
                throw err;
            }

            child->m_parent = _w.state.current;
            child->m_alias = alias;
            if (_slot_out) {
                *_slot_out = variant(anyptr_ex<impl_link>::make(child));
            } else {
                walker::store_raw(_w, variant(alias),
                                  variant(anyptr_ex<impl_link>::make(child)));
            }
            return variant();
        }

        void walker::store_raw(walker& _w, const variant& _name, variant&& _init_val) {
            const std::string& name = _name.to<std::string>();
            walker::check_name_conflict(_w, name);
            if (_w.state.frames->empty()) {
                variant* p = _w.state.current->m_store.store(name, std::move(_init_val));
                bind_owner(*p, _w.state.current);
            } else {
                _w.state.frames->back().store(name, std::move(_init_val));
                ++_w.state.scope_ver;
            }
        }

        const call_able* walker::find_def(walker& _w, const std::string& _name) {
            if (!_w.state.current) return nullptr;
            variant* v = _w.state.var_ptr(_name);
            if (v && v->is<anyptr>()) {
                const anyptr& ap = v->to<anyptr>();
                if (auto* ca = anyptr_ex<call_able>::as(ap)) {
                    if (ca->is_def()) return ca;
                }
            }
            return nullptr;
        }

        variant walker::eval_arg(const variant& _node, walker& _w) {
            if (!_node.is_vec()) return _node;
            auto& v = _node.to<varvec>();

            if (v.size() == 2 && v[0].is<OPTYPE>() &&
                static_cast<op_enum>(v[0].to<OPTYPE>()) == O_LOAD) {

                if (v[1].is<std::string>()) {
                    variant* p = _w.state.var_ptr(v[1].to<std::string>());
                    if (!p) throw script_exception{error_type::NameError,
                                                   std::string("Undefined: " + v[1].to<std::string>())};
                    return *p;
                }
            }

            if (!v.empty() && !v[0].is<OPTYPE>()) return v[0];
            bc_module mod;
            emit_module(v, mod, nullptr, _w.m_cfg.opt_enable);
            return vm_exec(_w, mod);
        }

        call_able* walker::resolve_def(impl_import& _root, const std::string& _name, std::string& _err) {
            variant* p = _root.m_store.find(_name);
            if (!p || !p->is<anyptr>()) {
                _err = "function not found: " + _name;
                return nullptr;
            }
            call_able* ca = anyptr_ex<call_able>::as(p->to<anyptr>());
            if (!ca || !ca->is_def()) {
                _err = "not a def function: " + _name;
                return nullptr;
            }
            return ca;
        }

        void walker::native_arg_ptrs(call_arg_buf& _args, walker& _w, variant** _out) {
            size_t i = 0;
            for (auto& a : _args) {
                if (a.kind == call_arg::V_NAME) {
                    variant* p = _w.state.var_ptr(*a.name);
                    if (!p)
                        throw script_exception{error_type::NameError,
                                               std::string("Undefined: " + *a.name)};
                    _out[i++] = p;
                    continue;
                }
                if (a.kind == call_arg::V_REF) {
                    _out[i++] = a.ref;
                    continue;
                }
                _out[i++] = &a.val;
            }
        }

        static variant invoke_native(native_func _fn, walker::call_arg_buf& _args,
                                     data_store* _store, link_area* _area, walker& _w) {
            variant ret_slot;
            const size_t n = _args.size();
            variant* sbuf[walker::call_arg_buf::INLINE_CAP];
            std::vector<variant*> hbuf;
            variant** ptrs = sbuf;
            if (n > walker::call_arg_buf::INLINE_CAP) {
                hbuf.resize(n);
                ptrs = hbuf.data();
            }
            walker::native_arg_ptrs(_args, _w, ptrs);
            uint_64 ref_mask = 0;
            std::vector<uint_8> ref_flags;
            if (n <= 64) {
                for (size_t i = 0; i < n; ++i) {
                    const auto k = _args.data()[i].kind;
                    if (k == walker::call_arg::V_NAME || k == walker::call_arg::V_REF)
                        ref_mask |= (uint_64(1) << i);
                }
            } else {
                ref_flags.resize(n, 0);
                for (size_t i = 0; i < n; ++i) {
                    const auto k = _args.data()[i].kind;
                    if (k == walker::call_arg::V_NAME || k == walker::call_arg::V_REF)
                        ref_flags[i] = 1;
                }
            }
            fwrap_native fw(ptrs, n, &ret_slot, _store, &_w, ref_mask,
                            ref_flags.empty() ? nullptr : ref_flags.data());
            fw.m_area = _area;
            _fn(fw);
            return ret_slot;
        }

        bool walker::is_bare_ext_name(const std::string& _s) {
            for (size_t i = 0; i < _s.size(); ++i) {
                const unsigned char c = static_cast<unsigned char>(_s[i]);
                const bool alpha =
                    (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
                if (i == 0 ? !alpha : (!alpha && (c < '0' || c > '9'))) return false;
            }
            return !_s.empty();
        }

        variant walker::invoke_extend(walker& _w, const std::string& _name,
                                      call_arg_buf& _args) {
            native_func handler = _w.find_extend(_name);
            if (!handler)
                throw script_exception{error_type::NameError,
                                       std::string("extension function not found: $" + _name)};
            return invoke_native(handler, _args, &_w.state.current->m_store, nullptr, _w);
        }

        // The call port's one failure: the shared table decides the type and the text (plus the miss attribution).
        [[noreturn]] static void dot_call_fail(const dot_resolved& _r, const variant* _found, DotMiss _miss) {
            error_type et = error_type::NameError;
            const variant& rk = _r.key();
            std::string msg = "Undefined function: " +
                              (rk.is<std::string>() ? rk.to<std::string>() : std::string());
            dot_failure(DotOp::Call, _r, classify_dot(_r, _found), _miss, et, msg);
            throw script_exception{et, msg};
        }

        variant walker::invoke_dot(const dot_resolved& r, walker& _w,
                                   call_arg_buf& _args) {
            const variant& rk = r.key();
            if (!rk.is<std::string>() || rk.to<std::string>().empty())
                throw script_exception{error_type::NameError, std::string("empty function name")};
            const std::string& func_name = rk.to<std::string>();

            if (r.kind == TerminalKind::T_Callable && r.parent) {
                auto& v = *r.parent;
                if (v.is<anyptr>()) {
                    const anyptr& ap = v.to<anyptr>();
                    if (auto* ca = anyptr_ex<call_able>::as(ap)) {
                        if (ca->is_def()) {
                            impl_import* ent = r.slot_owner ? r.slot_owner : _w.state.current;
                            return vm_call_def(_w, ent, ca, func_name, _args);
                        }
                        if (ca->is_native())
                            return invoke_native(ca->m_fn, _args, &_w.state.current->m_store, nullptr, _w);
                    }
                }
                throw script_exception{error_type::NameError,
                                       std::string("Undefined function: " + func_name)};
            }

            if (r.kind == TerminalKind::T_Slot) {
                if (!r.parent) {

                    if (r.is_act_name()) {
                        variant* p = _w.state.var_ptr(func_name, nullptr, r.act_base);
                        if (p && p->is<anyptr>()) {
                            const anyptr& ap = p->to<anyptr>();
                            if (auto* ca = anyptr_ex<call_able>::as(ap)) {
                                if (ca->is_def())
                                    return vm_call_def(_w, _w.state.current, ca, func_name, _args);
                                if (ca->is_native())
                                    return invoke_native(ca->m_fn, _args, &_w.state.current->m_store, nullptr, _w);
                            }
                        }
                        dot_call_fail(r, p, DotMiss::None);
                    }

                    if (r.slot_owner) {

                        // The prefix named the entity: its own table answers, never the caller's frames
                        variant* p = r.slot_owner->m_store.find(func_name);
                        if (p && p->is<anyptr>()) {
                            if (auto* ca = anyptr_ex<call_able>::as(p->to<anyptr>())) {
                                if (ca->is_def())
                                    return vm_call_def(_w, r.slot_owner, ca, func_name, _args);
                                if (ca->is_native())
                                    return invoke_native(ca->m_fn, _args, &r.slot_owner->m_store, nullptr, _w);
                            }
                        }

                        // the entity has no such name: say where the caller does have it, if anywhere
                        dot_call_fail(r, p, p ? DotMiss::None : dot_miss(_w.state, func_name));
                    }
                    dot_call_fail(r, nullptr, DotMiss::None);
                }
                auto& v = *r.parent;
                if (v.is<anyptr>()) {
                    const anyptr& ap = v.to<anyptr>();

                    if (auto* link = anyptr_ex<impl_link>::as(ap)) {
                        variant* lv = link->m_store.find(func_name);
                        if (lv && lv->is<anyptr>()) {
                            const anyptr& lap = lv->to<anyptr>();
                            if (auto* ca = anyptr_ex<call_able>::as(lap)) {
                                if (ca->is_native())
                                    return invoke_native(ca->m_fn, _args, &link->m_store, nullptr, _w);
                            }
                        }
                        throw script_exception{error_type::NameError,
                                               std::string("Undefined function: " + func_name)};
                    }

                    if (auto* area = anyptr_ex<link_area>::as(ap)) {
                        variant* native = area->m_natives.peek(func_name);
                        if (native && native->is<anyptr>()) {
                            auto* ca = anyptr_ex<call_able>::as(native->to<anyptr>());
                            if (ca && ca->is_native()) {
                                data_store* store = r.link_owner ? &r.link_owner->m_store : &_w.state.current->m_store;
                                return invoke_native(ca->m_fn, _args, store, ca->m_area, _w);
                            }
                        }
                        throw script_exception{error_type::NameError,
                                               std::string("Undefined function: " + func_name)};
                    }
                }
            }

            // the chain ended in a value (a container element or a link/area slot): a call needs a callable
            dot_call_fail(r, r.get(true), DotMiss::None);
        }

        static std::string file_base(const std::string& _p) {
            if (_p.empty()) return std::string();
            auto pos = _p.find_last_of("/\\");
            return (pos != std::string::npos && pos + 1 < _p.size()) ? _p.substr(pos + 1) : _p;
        }

        std::string walker::pos_file(const scope_frame* _f, impl_import* _root) {
            if (!_f) {

                if (!_root || !_root->m_fly || !_root->m_fly->m_ast) return std::string();
                return file_base(_root->m_fly->m_path);
            }
            if (!_f->def) return std::string();
            if (!_f->ent || !_f->ent->m_fly || _f->ent == _root) return std::string();
            return file_base(_f->ent->m_fly->m_path);
        }

        std::string walker::pos_func(const scope_frame* _f) {
            if (!_f || !_f->ent) return std::string();
            if (_f->def) return _f->def->m_proto ? _f->def->m_proto->name : std::string("?");
            return (_f->flags & FF_RET) ? std::string("eval") : std::string("?");
        }

        varmap walker::pos_map(const scope_frame* _f, const walk_state& _st, impl_import* _root) {
            varmap m;
            const src_pos& p = _f ? _f->pos : _st.top_pos;
            m["row"] = variant(static_cast<int_64>(p.row));
            m["col"] = variant(static_cast<int_64>(p.col));
            m["ofst"] = variant(static_cast<int_64>(p.ofst));
            m["file"] = variant(pos_file(_f, _root));
            return m;
        }

        std::string walker::walk_state_trace(walker& _w) {

            auto item = [](uint_32 _row, uint_32 _col, const std::string& _ent,
                           const std::string& _name) {
                std::string s = _ent.empty() ? "[::]" : ("[" + _ent + "]");
                if (!_name.empty()) s += " " + _name;
                if (_row) s += ":" + std::to_string(_row) + ":" + std::to_string(_col);
                return s;
            };
            std::vector<std::string> seq;

            for (auto it = _w.state.frames->rbegin(); it != _w.state.frames->rend(); ++it) {
                if (!(it->flags & FF_RET) && !it->pos.row) continue;
                seq.push_back(item(it->pos.row, it->pos.col, pos_file(&*it, _w.state.root_entity),
                                   pos_func(&*it)));
            }

            seq.push_back(item(_w.state.top_pos.row, _w.state.top_pos.col,
                               pos_file(nullptr, _w.state.root_entity), std::string()));

            auto compressed = compress_trace(seq);

            std::string trace;
            format_trace(compressed, trace, "");
            return trace;
        }

        bool walker::call_hook(walker& _w, hook_event _type, variant _info, bool _clear_insn,
                               bytes* _key_out) {
            hook_fn fn = _w.m_hook.load(std::memory_order_relaxed);
            if (!fn) return true;
            if (_clear_insn) _w.m_insn = 0;
            hook_info hi;
            hi.type = _type;
            hi.info = std::move(_info);
            hi.hkdt = _w.m_hook_ud.load(std::memory_order_relaxed);
            hi.desc = &_w.m_interrupt_desc;
            hi.key = _key_out;
            uint_64 cur = _w.m_hook_interval.load(std::memory_order_relaxed);
            hi.freq = cur;
            hi.wkdt = &_w;
            bool cont = true;
            try {
                cont = fn(hi);
            } catch (...) {
                cont = false;
                _w.m_interrupt_desc = "hook callback threw exception";
            }
            if (hi.freq != cur) _w.m_hook_interval.store(hi.freq, std::memory_order_relaxed);
            if (!cont) _w.m_interrupted = true;
            return cont;
        }

        bool walker::call_verify_hook(walker& _w, const std::string& _path, const varmap& _outer,
                                      bytes& _out_key) {
            const bool encrypted = _outer.contain("enc") && _outer.value("enc").is<varmap>();
            std::string enc_desc;
            if (encrypted)
                enc_desc = _outer.value("enc").to<varmap>().value("desc").to<std::string>("");
            varmap info;
            info["path"] = variant(_path);
            info["encrypted"] = variant(encrypted);
            info["desc"] = variant(enc_desc);
            _out_key.clear();
            return call_hook(_w, hook_event::verify, variant(std::move(info)), false,
                             encrypted ? &_out_key : nullptr);
        }

        void walker::check_name_conflict(walker& _w, const std::string& _name) {
            impl_import* ent = _w.state.current;
            if (!ent) return;

            // Clean frames enforce same-block uniqueness via BC_VAR(F=1); cross-block/frame shadowing is allowed
            if (_w.state.vm && vm_has_active_clean_frame(_w.state.vm, ent)) return;
            if (!_w.state.frames->empty()) {
                auto& cf = _w.state.frames->back();
                uint_64 vi = cf.var_map.get(_name);
                if (vi != uint_64_npos && !(vi & scope_frame::ROOT_TAG) && vi >= cf.base)
                    throw script_exception{error_type::NameError,
                                           std::string("Name conflict: '" + _name + "' already defined as variable")};
            } else {

                if (ent->m_store.contain(_name))
                    throw script_exception{error_type::NameError,
                                           std::string("Name conflict: '" + _name + "' already defined as variable")};
            }
        }

        bool walker::is_simple_name(const std::string& _s) {
            return is_bare_ext_name(_s);
        }

        // Parsed without debug markers: they would push the expression down and callers take ast[1]
        varvec walker::parse_path_expr(const std::string& _path, const size_t _max_nest,
                                       const char* _err_prefix, error_type _empty_err,
                                       bool _quote_shown) {
            std::string src = _path + ";";
            bytes b(src.c_str());
            signal<const compile_error&> cmpl;
            compile_error ce;
            bool got_err = false;
            cmpl.connect([&](const compile_error& _e) {
                if (got_err) return;
                ce = _e;
                got_err = true;
            });
            auto ast = parser::parse(bytes_view(b), "", {}, nullptr, nullptr, _max_nest, false,
                                     &cmpl);

            if (got_err) {
                std::string at = ce.loc.row ? (" at " + std::to_string(ce.loc.row) + ":" +
                                               std::to_string(ce.loc.col))
                                            : std::string();
                throw script_exception{error_type::ParseError,
                                       std::string(_err_prefix) + at + ": " + ce.msg};
            }
            if (ast.size() < 2 || !ast[1].is_vec()) {
                std::string shown = _path.size() > 80 ? _path.substr(0, 80) + "..." : _path;
                std::string msg = _quote_shown ? (std::string(_err_prefix) + " '" + shown + "'")
                                               : (std::string(_err_prefix) + ": " + shown);
                throw script_exception{_empty_err, std::move(msg)};
            }
            return ast[1].to<varvec>();
        }

        varvec walker::iload_parse_expr(const std::string& _path, const size_t _max_nest) {
            return parse_path_expr(_path, _max_nest, "Cannot parse path",
                                   error_type::RuntimeError, false);
        }
    }
}
