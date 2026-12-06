/*****************************************************************/ /**
 * \file   ascript_map.h
 * \brief  Private script container configuration and the activation name table
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 *********************************************************************/
#ifndef _ALEXIS_SCRIPT_MAP_H_
#define _ALEXIS_SCRIPT_MAP_H_

#include "amap.h"
#include "autility.h"

#include <cstddef>
#include <new>
#include <string>
#include <utility>

namespace alx {
    namespace script {

        // Private container configuration: one row per access pattern; each script-side map names
        // the row its workload fits, so re-selecting a backend is one row edit plus a full alxscpt
        // run. Only script_map_order keeps key order; readmore/writemore cannot_contain is
        // one-sided. O is IsOwnPtr, off unless a position owns its pointers.
        template <typename K, typename V, bool O = false>
        using script_map_readmore = map_read<K, V, O>; // built once, then looked up
        template <typename K, typename V, bool O = false>
        using script_map_writemore = map_hash<K, V, O>; // churned by inserts
        template <typename K, typename V, bool O = false>
        using script_map_lessmem = map_btree<K, V, O>; // dense, no order requirement
        template <typename K, typename V, bool O = false>
        using script_map_order = map_btree<K, V, O>; // key order required

        // An activation's name table: raw storage that starts unconstructed, so a frame that never
        // declares a name pays nothing. The first store builds the linear tier; the fifth distinct
        // name replaces it with the promoted map in place. clear() keeps a promoted table promoted.
        template <uint_64 SLOT_SIZE>
        class slot_map {
        public:
            using hash_type = script_map_readmore<std::string, uint_64>;

            static_assert(SLOT_SIZE > 0 && SLOT_SIZE <= 8, "SLOT_SIZE invalid!");

            struct slot_array {
                static constexpr uint_64 size = SLOT_SIZE;
                std::string key[SLOT_SIZE];
                uint_64 val[SLOT_SIZE];
                slot_array() {
                    for (uint_64 i = 0; i < SLOT_SIZE; i++) val[i] = uint_64_npos;
                }
            };

        private:
            enum state_t : uint_8 { ST_UNINIT = 0,
                                    ST_SLOTS,
                                    ST_RMAP };
            static constexpr size_t STORAGE = sizeof(slot_array) > sizeof(hash_type) ? sizeof(slot_array) : sizeof(hash_type);
            static_assert(alignof(hash_type) <= alignof(slot_array), "slot_map: the promoted map must fit the tier's alignment");

            slot_array& slots() { return r_interpret<slot_array>(m_raw); }
            const slot_array& slots() const { return r_interpret<slot_array>(m_raw); }
            hash_type& rmap() { return r_interpret<hash_type>(m_raw); }
            const hash_type& rmap() const { return r_interpret<hash_type>(m_raw); }

            /// Drop whatever the storage holds and return to the unconstructed state
            void unmake() {
                if (ST_SLOTS == m_state) slots().~slot_array();
                else if (ST_RMAP == m_state) rmap().~hash_type();
                m_state = ST_UNINIT;
            }

            /// Construct this storage the way _o holds it; a throw leaves this one unconstructed
            void adopt(const slot_map& _o) {
                if (ST_SLOTS == _o.m_state) {
                    new (m_raw) slot_array(_o.slots());
                    m_state = ST_SLOTS;
                } else if (ST_RMAP == _o.m_state) {
                    new (m_raw) hash_type(_o.rmap());
                    m_state = ST_RMAP;
                }
            }
            void adopt(slot_map&& _o) noexcept {
                if (ST_SLOTS == _o.m_state) {
                    new (m_raw) slot_array(std::move(_o.slots()));
                    m_state = ST_SLOTS;
                } else if (ST_RMAP == _o.m_state) {
                    new (m_raw) hash_type(std::move(_o.rmap()));
                    m_state = ST_RMAP;
                }
                _o.unmake();
            }

        public:
            slot_map() noexcept = default;
            ~slot_map() { unmake(); }

            slot_map(const slot_map& _o) { adopt(_o); }
            slot_map& operator=(const slot_map& _o) {
                if (this != &_o) {
                    unmake();
                    adopt(_o);
                }
                return *this;
            }
            slot_map(slot_map&& _o) noexcept { adopt(std::move(_o)); }
            slot_map& operator=(slot_map&& _o) noexcept {
                if (this != &_o) {
                    unmake();
                    adopt(std::move(_o));
                }
                return *this;
            }

            void set(const std::string& _name, uint_64 _idx) {
                if (ST_UNINIT == m_state) {
                    new (m_raw) slot_array();
                    m_state = ST_SLOTS;
                }
                if (ST_RMAP == m_state) {
                    rmap()[_name] = _idx;
                    return;
                }
                slot_array& s = slots();
                uint_64 empty = SLOT_SIZE;
                for (uint_64 i = 0; i < SLOT_SIZE; i++) {
                    if (s.val[i] == uint_64_npos) {
                        if (empty == SLOT_SIZE) empty = i;
                        continue;
                    }
                    if (s.key[i] == _name) {
                        s.val[i] = _idx;
                        return;
                    }
                }
                if (empty < SLOT_SIZE) {
                    s.key[empty] = _name;
                    s.val[empty] = _idx;
                    return;
                }
                // the linear tier is spent: build the promoted table aside (twice the tier at the
                // half load) and only then replace the tier in place, so a throw changes nothing
                slot_array carried(s);
                hash_type fresh;
                fresh.reserve(SLOT_SIZE * 2);
                for (uint_64 i = 0; i < SLOT_SIZE; i++) fresh[carried.key[i]] = carried.val[i];
                fresh[_name] = _idx;
                slots().~slot_array();
                new (m_raw) hash_type(std::move(fresh));
                m_state = ST_RMAP;
            }

            ALX_FCINL uint_64 get(const std::string& _name) const {
                if (ST_UNINIT == m_state) return uint_64_npos;
                if (ST_RMAP == m_state) {
                    const uint_64* v = rmap().peek(_name);
                    return v ? *v : uint_64_npos;
                }
                const slot_array& s = slots();
                for (uint_64 i = 0; i < SLOT_SIZE; i++)
                    if (s.val[i] != uint_64_npos && s.key[i] == _name) return s.val[i];
                return uint_64_npos;
            }

            bool has(const std::string& _name) const { return get(_name) != uint_64_npos; }

            uint_64 take(const std::string& _name) {
                if (ST_RMAP == m_state) {
                    auto it = rmap().find(_name);
                    if (it == rmap().end()) return uint_64_npos;
                    uint_64 idx = it->second;
                    rmap().erase(it);
                    return idx;
                }
                if (ST_UNINIT == m_state) return uint_64_npos;
                slot_array& s = slots();
                for (uint_64 i = 0; i < SLOT_SIZE; i++)
                    if (s.val[i] != uint_64_npos && s.key[i] == _name) {
                        uint_64 idx = s.val[i];
                        s.val[i] = uint_64_npos;
                        return idx;
                    }
                return uint_64_npos;
            }

            void clear() {
                if (ST_RMAP == m_state) {
                    rmap().clear_keep();
                    return;
                }
                if (ST_UNINIT == m_state) return;
                for (uint_64 i = 0; i < SLOT_SIZE; i++) slots().val[i] = uint_64_npos;
            }

            void erase_range(uint_64 _min_val, uint_64 _max_excl) {
                if (ST_UNINIT == m_state) return;
                if (ST_RMAP == m_state) {
                    auto& m = rmap();
                    for (auto it = m.begin(); it != m.end();) {
                        if (it->second >= _min_val && it->second < _max_excl) it = m.erase(it);
                        else ++it;
                    }
                    return;
                }
                slot_array& s = slots();
                for (uint_64 i = 0; i < SLOT_SIZE; i++) {
                    if (s.val[i] != uint_64_npos && s.val[i] >= _min_val && s.val[i] < _max_excl)
                        s.val[i] = uint_64_npos;
                }
            }

            bool is_promoted() const { return ST_RMAP == m_state; }
            /// An activation that never declared a name presents an empty tier; a promoted table's
            /// live names are reachable only through get_hash()
            const slot_array& get_slot() const {
                static const slot_array s_empty;
                return ST_SLOTS == m_state ? slots() : s_empty;
            }
            /// The live names; valid only while is_promoted()
            const hash_type& get_hash() const { return rmap(); }

        private:
            alignas(alignof(slot_array)) uint_8 m_raw[STORAGE];
            state_t m_state = ST_UNINIT;
        };

    }
}

#endif
