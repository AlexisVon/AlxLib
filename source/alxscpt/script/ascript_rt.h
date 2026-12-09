/*****************************************************************/ /**
 * \file   ascript_rt.h
 * \brief  Script runtime host — owns execution state, yield queue, entry ladder, and VM helpers
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#ifndef _ALEXIS_SCRIPT_RT_H_
#define _ALEXIS_SCRIPT_RT_H_

#include "ascript_dot.h"
#include "ascript_resmng.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <vector>

namespace alx {
    namespace script {

        // One delivery: late-bound by name; ttd and nbf are stamped at enqueue
        // (default = never expires / eligible immediately)
        struct yield_request {
            std::string name;
            varvec args;
            std::chrono::steady_clock::time_point ttd{};
            std::chrono::steady_clock::time_point nbf{};
            std::promise<result> ret;
            uint_32 pri = 0;
            uint_64 seq = 0;

            yield_request() = default;
            yield_request(std::string _name, varvec _args,
                          std::chrono::steady_clock::time_point _ttd,
                          std::chrono::steady_clock::time_point _nbf, std::promise<result> _ret,
                          uint_32 _pri = 0, uint_64 _seq = 0)
                : name(std::move(_name)), args(std::move(_args)), ttd(_ttd), nbf(_nbf),
                  ret(std::move(_ret)), pri(_pri), seq(_seq) {}
        };

        // The pending set. The container owns the nodes; a take transfers ownership. The lock
        // spans structural instants only -- never across execution, never across a wait.
        class yield_queue {
        public:
            explicit yield_queue(const engine_config& _cfg) : m_limit(_cfg.yield_limit) {}
            // the last net: leftovers drain as `not executed`, so no promise ever dies unset
            ~yield_queue();

            // admission: this delivery's future, or an already-fulfilled `yield full`
            std::future<result> push(std::string _name, varvec&& _args, uint_32 _pri,
                                     uint_32 _expiry_ms, uint_32 _delay_ms);
            // take: the maximum among the eligible (nbf == 0), earliest on ties, removed;
            // nullptr = none eligible. The taker judges expiration, executes and fulfills
            yield_request* pop_max();
            // a stamped ttd that has passed
            static bool expired(const yield_request& _r, std::chrono::steady_clock::time_point _now) {
                return _r.ttd != std::chrono::steady_clock::time_point{} && _r.ttd <= _now;
            }
            // one heartbeat pass: expired nodes removed, due nodes made eligible; fulfillment
            // outside the lock; try_lock only, a locked queue is skipped and the next pass
            // catches up
            void tick(std::chrono::steady_clock::time_point _now);
            // settle entries with pri <= _priority, oldest first, at most _maxcnt (0 = unlimited)
            uint_64 clear(uint_32 _priority, uint_64 _maxcnt);
            // teardown: everything removed, fulfilled as _type/_msg outside the lock
            void drain(error_type _type, const std::string& _msg);
            // the residency wait: returns at an eligible entry or the deadline; the caller
            // judges the interrupt after the wake
            void wait_for_item(std::chrono::steady_clock::time_point _deadline, const std::atomic<bool>& _stop);
            // the external wake (set_interrupt): the flag is stored first, then this
            void wake();
            // capacity, synced by set_limit: a delivery thread's push races that setter,
            // so the admission value lives here as an atomic instead of in the config
            void set_limit(size_t _n) { m_limit.store(_n, std::memory_order_relaxed); }

        private:
            std::atomic<size_t> m_limit; // 0 = unlimited
            std::mutex m_mtx;
            std::map<uint_32, std::deque<yield_request*>> m_ready;
            std::vector<yield_request*> m_delayed;
            size_t m_total = 0;
            size_t m_expiring = 0;
            uint_32 m_waiters = 0;
            uint_64 m_next_seq = 0;
            std::condition_variable m_cv;
        };

        class walker {
        public:
            // must precede `state`: ~walk_state runs first, and its frame dtors truncate m_root's store
            impl_import m_root;
            // synthetic fly owned by this walker alone; m_root carries no mod_mng, so it is never refcounted
            fly_import m_root_fly;
            std::list<bc_module> m_root_bcs;
            // borrows the engine's config, which outlives this walker
            const engine_config& m_cfg;

            walk_state state;
            // non-owning back pointer to the module layer; import/link silently no-op while it is null
            mod_mng* mgr = nullptr;
            // non-owning pointers to engine_impl::m_extend / m_define and their mutation versions
            const script_map_readmore<std::string, native_func>* m_extends = nullptr;
            const script_map_readmore<std::string, variant>* m_defines = nullptr;
            const uint_64* m_ext_ver = nullptr;
            const uint_64* m_def_ver = nullptr;
            // persistent VM state (reuses register stack & call-site inline caches across execs)
            struct vm_state* m_vm = nullptr;
            // currently executing VM state (may point to a re-entrant stack vm_state)
            struct vm_state* m_active_vm = nullptr;

            ALX_FCINL native_func find_extend(const std::string& _name) const {
                if (m_extends) {
                    const native_func* h = m_extends->peek(_name);
                    return h ? *h : nullptr;
                }
                return state.m_engine ? state.m_engine->get_extend(_name) : nullptr;
            }

            // host-side writers (set_hook/set_interrupt) against the exec thread: each field is atomic on its own
            std::atomic<hook_fn> m_hook{nullptr};
            std::atomic<void*> m_hook_ud{nullptr};
            std::atomic<uint_64> m_hook_interval{0};
            // m_insn counts ops since the last exec event; m_insn_total counts the events (hook_info::info)
            uint_64 m_insn = 0;
            uint_64 m_insn_total = 0;
            std::atomic<bool> m_interrupted{false};
            // hook_info::desc points here: the hook writes the reject reason, exec reads it after the walk
            std::string m_interrupt_desc;

            // pending deliveries: constructed with the walker, settled by reset() and the dtor
            // before the store and the module layer go
            yield_queue m_yq;
            // active op_yield levels; engine_config::yield_nest bounds this (0 = unlimited)
            size_t m_yield_depth = 0;
            // set on the sub-walker an import init runs on: yield there is a script-level error
            bool m_init_walk = false;

            walker(const engine_config& _cfg);
            ~walker();

            void reset();
            // false = interrupted; the due hook_event::exec fires from inside checkpoint_fire()
            ALX_FCINL bool checkpoint() {
                if (m_interrupted.load(std::memory_order_relaxed)) return false;
                uint_64 interval = m_hook_interval.load(std::memory_order_relaxed);
                if (!interval || ++m_insn < interval) return true;
                return checkpoint_fire();
            }
            bool checkpoint_fire();

            /// An entry body run_entry drives; _ud carries the entry's own context
            using entry_fn = variant (walker::*)(void*);

            /// call()'s context for its entry
            struct call_ctx {
                call_able* ca = nullptr;
                std::string name;
                varvec args;
            };

            variant entry_vm(void*);
            variant entry_call(void* _ud);
            variant entry_init(void* _ud);

            /// The shared ladder of every engine entry: the entry body plus the final catch layer
            /// (five error arms, the interrupt outranking them all); a failure ends this run only —
            /// the engine state stays, so nothing is reset here
            engine::result run_entry(const std::chrono::steady_clock::time_point& _t0,
                                     entry_fn _fn, void* _ud);
            engine::result interrupt_result(const std::chrono::steady_clock::time_point& _t0);

        public:
            static variant op_yield(const varvec&, walker&);
            static variant op_iload(const varvec&, walker&);
            static variant op_import(const varvec&, walker&, variant* _slot_out = nullptr);
            static variant op_link(const varvec&, walker&, variant* _slot_out = nullptr);
            static variant op_dot(const varvec&, walker&);
            static void slice_eval_bounds(const varvec& _tree, walker& _w,
                                          variant& _fv, variant& _tv, int_64& _step);
            static void slice_apply_bounds(const variant& _obj, const variant& _fv, const variant& _tv,
                                           int_64& _step, int_64& _from, int_64& _to);
            static variant slice_vec(const varvec& _vec, int_64 _start, int_64 _end, int_64 _step);
            static variant slice_lst(const varlst& _lst, int_64 _start, int_64 _end, int_64 _step);
            static variant slice_str(const std::string& _str, int_64 _start, int_64 _end, int_64 _step);
            static variant slice_bytes(const bytes& _buf, int_64 _start, int_64 _end, int_64 _step);
            static variant op_remove(const varvec&, walker&);

            // What an assignment target resolved to: a variant slot, one byte of a string/bytes, or a
            // slice range. One pass decides all three, so the evaluation order -- index/bounds before
            // the container, nothing after the address is taken -- lives in a single place
            struct target_resolved {
                enum class kind : uint_8 { none,
                                           slot,
                                           byte,
                                           slice };

                kind type = kind::none;
                // slot: the writable variant; byte/slice: the container holding the positions
                variant* slot = nullptr;
                variant* parent = nullptr;
                // byte: the evaluated index (null = append); slice: the position sequence
                variant key;
                int_64 from = 0;
                int_64 to = 0;
                int_64 step = 1;
                // the entity the target lives in, for the binding sites to stamp on a handle value
                impl_import* owner = nullptr;
            };

            // write runs the write-side guards; nav is the host probe (guards off, an unresolved name or
            // path yields none) -- a script write must never resolve in nav mode
            enum class resolve_mode : uint_8 { write,
                                               nav };

            // _rmw: the caller reads and writes back the same slot, so an append index ([null]) is not a
            // usable target; _tail_create: the terminal map key or the append may be created -- false for
            // the base of an element or slice write, where a miss is an error and nothing may be left behind
            static target_resolved resolve_target(const varvec& _lhs, walker& _w, resolve_mode _mode,
                                                  bool _rmw, bool _tail_create = true);
            // Slot-only view: a byte element or a slice has no variant slot to hand back
            static variant* resolve_slot(const varvec& _lhs, walker& _w, bool _rmw);
            // Host view (fwrap), named after the op it runs: an indirect load by path. `call` is the
            // host's dispatcher and uses _tail_create = false -- locating a callee creates nothing;
            // `fwrap::iload` is the host's one slot handle and hands back a writable slot, so it keeps
            // the write posture (a missing terminal key is created)
            static variant* resolve_iload(const varvec& _lhs, walker& _w, bool _tail_create = true);
            // Slice assignment: the operand is the same container type, scattered in the read's own
            // position order, and its length must equal the position count
            static void store_slice(const target_resolved& _t, const variant& _val);
            static void store_raw(walker& _w, const variant& _name, variant&& _init_val);
            static const call_able* find_def(walker& _w, const std::string& _name);
            static variant eval_arg(const variant& _node, walker& _w);
            // call()'s look-up, shared by the yield service: a root-scope name to its def; null
            // with _err filled when the name is absent or is not a def
            static call_able* resolve_def(impl_import& _root, const std::string& _name, std::string& _err);

            /// An argument scanned before any address is taken: a value, or a bare name deferred until
            /// the callee's path has run
            struct call_arg {
                enum kind_enum {
                    V_VALUE,
                    V_NAME,
                    V_UNPACK,
                    V_REF
                };
                kind_enum kind = V_VALUE;
                variant val;
                // non-owning aliases into live storage for the duration of the call
                const std::string* name = nullptr;
                variant* ref = nullptr;
            };

            // Inline 8-arg buffer so typical calls avoid heap allocation; spills to heap vector above 8
            struct call_arg_buf {
                static constexpr size_t INLINE_CAP = 8;
                call_arg sbuf[INLINE_CAP];
                size_t count = 0;
                std::vector<call_arg> heap;

                void reserve(size_t _n) {
                    if (_n > INLINE_CAP) heap.reserve(_n);
                }
                void push_back(call_arg&& _a) {
                    if (heap.empty() && count < INLINE_CAP) {
                        sbuf[count++] = std::move(_a);
                        return;
                    }
                    if (heap.empty()) {
                        if (heap.capacity() < count + 1) heap.reserve(INLINE_CAP * 2);
                        for (size_t i = 0; i < count; ++i) heap.push_back(std::move(sbuf[i]));
                    }
                    heap.push_back(std::move(_a));
                    count = heap.size();
                }
                size_t size() const { return count; }
                bool empty() const { return count == 0; }
                call_arg* data() { return heap.empty() ? sbuf : heap.data(); }
                call_arg* begin() { return data(); }
                call_arg* end() { return data() + count; }
            };

            // deferred names resolve to their slots into caller-owned storage of at least _args.size()
            static void native_arg_ptrs(call_arg_buf& _args, walker& _w, variant** _out);

            static bool is_bare_ext_name(const std::string& _s);
            static variant invoke_extend(walker& _w, const std::string& _name,
                                         call_arg_buf& _args);
            static variant invoke_dot(const dot_resolved& _r, walker& _w,
                                      call_arg_buf& _args);
            static bool remove_name(const variant& _target, walker& _w);
            static bool remove_dot(const varvec& _tree, walker& _w);
            static bool remove_index(const varvec& _tree, walker& _w);
            static bool remove_vec(variant& _container, const variant& _key);
            static bool remove_lst(variant& _container, const variant& _key);
            static bool remove_map(variant& _container, const variant& _key);

            // _f = nullptr = top level: the root script's file, or walk_state::top_pos in pos_map
            static std::string pos_file(const scope_frame* _f, impl_import* _root);
            static std::string pos_func(const scope_frame* _f);
            static varmap pos_map(const scope_frame* _f, const walk_state& _st, impl_import* _root);
            static std::string walk_state_trace(walker& _w);

            // _clear_insn = false (debug/verify events) leaves the checkpoint counter alone, so the cadence holds
            static bool call_hook(walker& _w, hook_event _type, variant _info,
                                  bool _clear_insn = true, bytes* _key_out = nullptr);
            static bool call_verify_hook(walker& _w, const std::string& _path,
                                         const varmap& _outer, bytes& _out_key);

            static void check_name_conflict(walker& _w, const std::string& _name);
            static bool is_simple_name(const std::string& _s);
            static varvec parse_path_expr(const std::string& _path, size_t _max_nest,
                                          const char* _err_prefix, error_type _empty_err,
                                          bool _quote_shown);
            static varvec iload_parse_expr(const std::string& _path, size_t _max_nest);
            static variant index_get_val(const variant& _obj, const variant& _key);
            static variant index_set_val(variant& _obj, const variant& _key, variant&& _val,
                                         impl_import* _owner, bool _overflow_check);
            static variant eval_type_cast(uint_8 _cast_type, const variant* _args, size_t _argc,
                                          walker& _w);
            static variant store_target_val(const varvec& _lhs, variant&& _val, walker& _w);
        };

    }
}

#endif
