/*****************************************************************/ /**
 * \file   ascript_vm.h
 * \brief  Register-based bytecode VM state & execution entries
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 ******************************************************************************/
#ifndef _ALEXIS_SCRIPT_VM_H_
#define _ALEXIS_SCRIPT_VM_H_

#include "ascript_bc.h"
#include "ascript_rt.h"
#include <deque>
#include <memory>
#include <vector>

namespace alx {
    namespace script {

        struct vm_reg_page {
            std::unique_ptr<variant[]> data;
            uint_32 cap = 0;
            uint_32 pin = 0;
        };

        struct vm_reg_mark {
            uint_32 page = 0;
            variant* ptr = nullptr;

            vm_reg_mark() = default;
            vm_reg_mark(uint_32 _page, variant* _ptr = nullptr) : page(_page), ptr(_ptr) {}
        };

        struct vm_reg_stack {
            std::vector<vm_reg_page> pages;
            uint_32 active_page = 0;
            variant* cur_ptr = nullptr;
            variant* cur_end = nullptr;

            ALX_FCINL vm_reg_mark mark() const { return {active_page, cur_ptr}; }

            ALX_FCINL variant* alloc(uint_32 _n) {
                if (cur_ptr && static_cast<size_t>(cur_end - cur_ptr) >= _n) {
                    variant* out = cur_ptr;
                    cur_ptr = out + _n;
                    return out;
                }
                return alloc_slow(_n);
            }

            ALX_FCINL void rewind(vm_reg_mark _m) {
                if (active_page == _m.page && _m.ptr) {
                    cur_ptr = _m.ptr;
                    return;
                }
                rewind_slow(_m);
            }

            void pin_page(uint_32 _page) {
                if (_page < pages.size()) ++pages[_page].pin;
            }
            void unpin_page(uint_32 _page) {
                if (_page < pages.size() && pages[_page].pin > 0) --pages[_page].pin;
            }

            ALX_NOINL variant* alloc_slow(uint_32 _n);
            ALX_NOINL void rewind_slow(vm_reg_mark _m);
            ALX_NOINL void trim_idle();
        };

        struct vm_frame {
            const bc_module* mod = nullptr;
            const bc_proto* proto = nullptr;
            const call_able* callee = nullptr;
            variant* regs = nullptr;
            vm_reg_mark reg_mark;
            uint_32 pc = 0;
            uint_64 param_mask = 0;
            uint_16 reg_count = 0;
            uint_16 ret_reg = 0;
            uint_16 scope_depth = 0;
            uint_16 ref_count = 0;
            uint_32 ref_base = 0;
            impl_import* ent = nullptr;
            bool is_clean = false;
            src_pos pos;
        };

        struct vm_loop_prot {
            size_t frame_depth = 0;
            size_t pre_size = 0;
        };

        struct vm_iter {
            size_t frame_depth = 0;
            size_t vm_frame_depth = 0;
            uint_16 iter_depth = 0;
            variant container;
            size_t index = 0;
            varlst::const_iterator lst_it;
            std::unique_ptr<varmap::const_iterator> map_it;
            uint_8 kind = 0; // 1=vec, 2=lst, 3=map
        };

        static constexpr size_t VM_IC_SIZE = 1024;
        static constexpr size_t VM_IC_MASK = VM_IC_SIZE - 1;

        struct vm_ic_ext {
            uint_64 proto_id = 0;
            uint_32 pc = 0;
            uint_64 ver = 0;
            native_func fn = nullptr;
        };

        struct vm_ic_def {
            uint_64 proto_id = 0;
            uint_32 pc = 0;
            uint_64 ver = 0;
            const variant* val = nullptr;
        };

        struct vm_ic_call {
            uint_64 proto_id = 0;
            uint_32 pc = 0;
            uint_64 local_def_ver = 0;
            impl_import* ent = nullptr;
            const call_able* ca = nullptr;
            // Pre-decoded fast meta for F=0x80 calls: <=8 args of rvalues/local slots; 0xFF = slow
            uint_8 meta_argc = 0xFF;
            uint_8 ref_bits = 0;
            uint_16 slots[8] = {};
        };

        struct vm_ic_var {
            uint_64 proto_id = 0;
            uint_32 pc = 0;
            impl_import* ent = nullptr;
            uint_64 scope_ver = 0;
            uint_32 slot_idx = 0;
        };

        struct vm_ic {
            vm_ic_ext ic_ext[VM_IC_SIZE];
            vm_ic_def ic_def[VM_IC_SIZE];
            vm_ic_call ic_call[VM_IC_SIZE];
            vm_ic_var ic_var[VM_IC_SIZE];
            uint_64 local_def_ver = 0;

            void clear() {
                for (size_t i = 0; i < VM_IC_SIZE; ++i) {
                    ic_ext[i].proto_id = 0;
                    ic_def[i].proto_id = 0;
                    ic_call[i].proto_id = 0;
                    ic_var[i].proto_id = 0;
                }
                local_def_ver = 0;
            }
        };

        struct vm_state {
            vm_reg_stack regs;
            std::vector<vm_frame> frames;
            // side stack for reference parameter pointers (zero allocation for frames without & params)
            std::vector<variant*> ref_ptrs;
            // deque keeps sf.prot pointers stable across nested loop pushes
            std::deque<vm_loop_prot> loop_prots;
            std::vector<vm_iter> iters;
            std::unique_ptr<vm_ic> owned_ic;
            vm_ic* ic = nullptr;

            vm_state() : owned_ic(new vm_ic()), ic(owned_ic.get()) {}
            explicit vm_state(vm_ic* _shared_ic) : ic(_shared_ic) {}

            void clear_ic() {
                if (ic) ic->clear();
            }
        };

        void vm_destroy_state(vm_state* _s);
        void vm_clear_ic(vm_state* _s);

        variant vm_exec(walker& _w, const bc_module& _mod, vm_state& _vm);
        variant vm_exec(walker& _w, const bc_module& _mod);

        variant vm_call_def(walker& _w, impl_import* _ent, const call_able* _ca,
                            const std::string& _func_name, variant* _args, size_t _argc);
        variant vm_call_def(walker& _w, impl_import* _ent, const call_able* _ca,
                            const std::string& _func_name, walker::call_arg_buf& _args);

    }
}

#endif
