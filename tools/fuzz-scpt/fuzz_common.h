// Copyright (c) 2026 AlexisVon
// SPDX-License-Identifier: MIT

/// Shared setup for the libFuzzer harnesses: one engine per process, reset before each input.
///
/// The natives are deterministic and side-effect-free. They exist to put the host bridge under
/// the fuzzer -- return marshalling, a write through fwrap::operator[], a raise -- not to model
/// a capability set; the CLI's $fread/$fwrite/$exec have no place in an unattended campaign.
#ifndef ALX_FUZZ_COMMON_H
#define ALX_FUZZ_COMMON_H

#include "ascript.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>

namespace alx {
    namespace fuzz {

        /// Write each numeric argument back through the reference. A bare variable name aliases the
        /// script's slot, so the write has to be visible there (the fwrap::operator[] contract).
        inline void native_mut(script::fwrap& _fw) {
            for (size_t i = 0; i < _fw.size(); i++) {
                variant& v = _fw[i];
                if (v.is<int_64>()) {
                    v = variant(v.to<int_64>() + 1);
                } else if (v.is<double>()) {
                    v = variant(v.to<double>() + 1.0);
                }
            }
        }

        /// Return every argument as a vec: each value kind crosses the native boundary and back.
        inline void native_echo(script::fwrap& _fw) {
            varvec out;
            for (size_t i = 0; i < _fw.size(); i++) out.push_back(_fw[i]);
            _fw.freturn(variant(std::move(out)));
        }

        inline void native_raise(script::fwrap& _fw) {
            if (_fw.size())
                _fw.raise(_fw[0]);
            else
                _fw.raise(variant(std::string("fz_raise")));
        }

        /// Exercise fwrap::ref() and fwrap::is_ref() across all argument counts (incl. >64 fallback).
        inline void native_ref(script::fwrap& _fw) {
            variant& v = _fw.ref(0, "fz_ref: arg 0 must be a variable");
            if (v.is<int_64>())
                v = variant(v.to<int_64>() + 1);
            else if (v.is<double>())
                v = variant(v.to<double>() + 1.0);
            varvec flags;
            flags.reserve(_fw.size());
            for (size_t i = 0; i < _fw.size(); ++i) flags.push_back(variant(_fw.is_ref(i)));
            _fw.freturn(variant(std::move(flags)));
        }

        inline script::engine*& engine_slot() {
            static script::engine* slot = nullptr;
            return slot;
        }

        /// Fires every hook interval; returning false turns the run into InterruptedError, which
        /// a script cannot catch. Zero fires disables the budget.
        struct insn_budget {
            uint_64 fires;
        };

        inline bool budget_hook(script::hook_info& _hi) {
            if (_hi.type != script::hook_event::exec) return true;
            auto* b = static_cast<insn_budget*>(_hi.hkdt);
            if (static_cast<uint_64>(_hi.info.to<int_64>()) >= b->fires) {
                *_hi.desc = "instruction budget";
                return false;
            }
            return true;
        }

        inline uint_64 env_u64(const char* _name, uint_64 _dflt) {
            const char* p = std::getenv(_name);
            return p && *p ? std::strtoull(p, nullptr, 10) : _dflt;
        }

        /// The process's one engine; the atexit handler deletes it before LSan's exit check.
        inline script::engine* engine_instance() {
            static const bool prepared = [] {
                script::engine_config cfg;
                cfg.debug_enable = false; // positions cost on compute-bound loops and buy nothing here
                // ASan's per-frame stack is larger than a normal build's, so the engine's 1024-frame
                // recursion limit overflows the 8 MB harness stack before StackError can fire;
                // run.sh sets a safe default, 0 keeps the engine's unlimited convention
                cfg.max_stack = env_u64("ALX_FUZZ_MAX_STACK", 256);
                // a finite fill cap keeps a script's [x:N] away from the ASan allocation abort;
                // an over-limit fill is the engine's ResourceError, an OOM its MemoryError
                cfg.max_vecfill = env_u64("ALX_FUZZ_MAX_VECFILL", 1 << 20);
                script::engine* e = script::engine::create(cfg);
                e->set_extend("fz_mut", native_mut);
                e->set_extend("fz_echo", native_echo);
                e->set_extend("fz_raise", native_raise);
                e->set_extend("fz_ref", native_ref);
                // Any nonzero interval puts the VM on its slow dispatch path (~2x); 65536 keeps
                // the cutoff granularity at milliseconds and 256 fires at ~16M instructions.
                const uint_64 interval = env_u64("ALX_FUZZ_HOOK_INTERVAL", 65536);
                const uint_64 fires = env_u64("ALX_FUZZ_HOOK_BUDGET", 256);
                if (interval && fires) {
                    static insn_budget budget{fires};
                    e->set_hook(budget_hook, &budget, interval);
                }
                engine_slot() = e;
                std::atexit([] {
                    delete engine_slot();
                    engine_slot() = nullptr;
                });
                return true;
            }();
            (void) prepared;
            return engine_slot();
        }

        /// Import home; run.sh points it at the scratch directory that holds fuzz_init.axc.
        inline const std::string& home_dir() {
            static const std::string home = [] {
                const char* p = std::getenv("ALX_FUZZ_HOME");
                return p ? std::string(p) : std::string();
            }();
            return home;
        }

    } // namespace fuzz
} // namespace alx

#endif // ALX_FUZZ_COMMON_H
