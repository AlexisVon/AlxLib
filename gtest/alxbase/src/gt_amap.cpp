/*****************************************************************/ /**
 * \file   gt_amap.cpp
 * \brief  map_btree / map_hash / map_read / map_std / map_ustd: functionality, std
 *         differential tests, conver
 *
 * \author alexis
 *
 * Copyright (c) 2026 AlexisVon
 * SPDX-License-Identifier: MIT
 *********************************************************************/

#include "amap.h"
#include "amap_std.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <map>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace alx;

namespace {
    using Tree = map_btree<std::string, int>;
    using Hash = map_hash<std::string, int>;
    using Read = map_read<std::string, int>;
    using Ustd = map_ustd<std::string, int>;
    using Smap = map_std<std::string, int>;
    using Flat = std::unordered_map<std::string, int>;
    using Ordered = std::map<std::string, int>;

    struct owned {
        static int live;
        int value;

        explicit owned(int _v) : value(_v) { ++live; }
        owned(const owned& _o) : value(_o.value) { ++live; }
        ~owned() { --live; }
    };
    int owned::live = 0;

    struct throwing_copy {
        static int live;
        int value;

        throwing_copy() : value(0) { ++live; }
        explicit throwing_copy(int _v) : value(_v) { ++live; }
        throwing_copy(const throwing_copy& _o) : value(_o.value) {
            if (_o.value < 0) throw 42;
            ++live;
        }
        throwing_copy(throwing_copy&& _o) noexcept : value(_o.value) { ++live; }
        throwing_copy& operator=(const throwing_copy& _o) {
            value = _o.value;
            return *this;
        }
        throwing_copy& operator=(throwing_copy&& _o) noexcept {
            value = _o.value;
            return *this;
        }
        ~throwing_copy() { --live; }
    };
    int throwing_copy::live = 0;

    struct throwing_pointee {
        static int live;
        int value;

        explicit throwing_pointee(int _v) : value(_v) { ++live; }
        throwing_pointee(const throwing_pointee& _o) : value(_o.value) {
            if (_o.value < 0) throw 43;
            ++live;
        }
        ~throwing_pointee() { --live; }
    };
    int throwing_pointee::live = 0;

    std::string key_of(int _i) { return "k" + std::to_string(_i); }

    uint_64 next_rand(uint_64& _state) {
        _state ^= _state << 13;
        _state ^= _state >> 7;
        _state ^= _state << 17;
        return _state;
    }

    std::vector<std::string> keys_of(const Tree& _tree) {
        std::vector<std::string> keys;
        for (Tree::const_iterator it = _tree.cbegin(); it != _tree.cend(); ++it) keys.push_back(it->first);
        return keys;
    }

    /// Low 32 bits constant: every key homes to the same L0 slot, forcing L1 and chained blocks
    struct weak_hash {
        static uint_64 hash(const void* _data, size_t _size) { return hash::fnv_64::hash(_data, _size) & 0xFFFFFFFF00000000ULL; }
        static uint_64 hash(uint_64 _x) { return hash::fnv_64::hash(_x) & 0xFFFFFFFF00000000ULL; }
        static bool is_hard() { return false; }
        static constexpr bool is_constexpr() { return false; }
    };

    /// Top six bits cleared: every key shares the slot fragment, so the fragment never rejects
    struct flat_frag_hash {
        static uint_64 hash(const void* _data, size_t _size) { return hash::fnv_64::hash(_data, _size) & 0x03FFFFFFFFFFFFFFULL; }
        static uint_64 hash(uint_64 _x) { return hash::fnv_64::hash(_x) & 0x03FFFFFFFFFFFFFFULL; }
        static bool is_hard() { return false; }
        static constexpr bool is_constexpr() { return false; }
    };

    /// Identity for integer keys: the caller picks the home slot
    struct id_hash {
        static uint_64 hash(const void* _data, size_t _size) { return hash::fnv_64::hash(_data, _size); }
        static uint_64 hash(uint_64 _x) { return _x; }
        static bool is_hard() { return false; }
        static constexpr bool is_constexpr() { return false; }
    };

    /// Low 32 bits cleared: every key homes to slot 0, one long probe cluster
    struct zero_low_hash {
        static uint_64 hash(const void* _data, size_t _size) { return hash::fnv_64::hash(_data, _size) & 0xFFFFFFFF00000000ULL; }
        static uint_64 hash(uint_64 _x) { return hash::fnv_64::hash(_x) & 0xFFFFFFFF00000000ULL; }
        static bool is_hard() { return false; }
        static constexpr bool is_constexpr() { return false; }
    };
}

TEST(gt_amap, Empty) {
    Tree tree;
    ASSERT_TRUE(tree.empty());
    ASSERT_EQ(tree.size(), 0u);
    ASSERT_EQ(tree.begin(), tree.end());
    ASSERT_EQ(tree.cbegin(), tree.cend());
    ASSERT_EQ(tree.find("x"), tree.end());
    ASSERT_EQ(tree.erase("x"), 0u);
    tree.clear();
    ASSERT_TRUE(tree.empty());
}

TEST(gt_amap, InsertFindErase) {
    Tree tree;
    tree.insert("b", 2);
    tree.insert("a", 1);
    tree.insert("c", 3);
    ASSERT_EQ(tree.size(), 3u);
    ASSERT_EQ(tree.find("a")->second, 1);
    ASSERT_EQ(tree.find("b")->second, 2);
    ASSERT_EQ(tree.find("c")->second, 3);
    ASSERT_EQ(tree.find("d"), tree.end());
    const Tree& ctree = tree;
    ASSERT_EQ(ctree.find("a")->second, 1);
    ASSERT_EQ(ctree.find("d"), ctree.cend());

    ASSERT_EQ(tree.erase("b"), 1u);
    ASSERT_EQ(tree.erase("b"), 0u);
    ASSERT_EQ(tree.size(), 2u);
    ASSERT_EQ(tree.find("b"), tree.end());
    ASSERT_EQ(tree.find("a")->second, 1);
}

TEST(gt_amap, InsertOverwrites) {
    Tree tree;
    tree.insert("k", 1);
    Tree::iterator it = tree.insert("k", 2);
    ASSERT_EQ(it->first, "k");
    ASSERT_EQ(it->second, 2);
    ASSERT_EQ(tree.size(), 1u);

    const std::pair<std::string, int> p("k", 3);
    tree.insert(p);
    ASSERT_EQ(tree.find("k")->second, 3);

    tree.insert(std::pair<std::string, int>("k", 4));
    ASSERT_EQ(tree.find("k")->second, 4);

    tree.insert(std::string("k"), 5);
    ASSERT_EQ(tree.find("k")->second, 5);
    ASSERT_EQ(tree.size(), 1u);
}

TEST(gt_amap, EmplaceAndSubscript) {
    map_btree<std::string, std::string> tree;
    auto it = tree.emplace("a", "one");
    ASSERT_EQ(it->first, "a");
    ASSERT_EQ(it->second, "one");
    tree.emplace(std::string("b"), std::string("two"));
    ASSERT_EQ(tree.size(), 2u);

    ASSERT_EQ(tree["c"], "");
    ASSERT_EQ(tree.size(), 3u);
    tree["c"] = "three";
    ASSERT_EQ(tree["c"], "three");
    ASSERT_EQ(tree.size(), 3u);

    Tree numbers;
    numbers.insert("x", 1);
    Tree::iterator dup = numbers.emplace("x", 2);
    ASSERT_EQ(dup->second, 2);
    ASSERT_EQ(numbers.find("x")->second, 2);
    ASSERT_EQ(numbers.size(), 1u);
}

TEST(gt_amap, ContainsCountTryEmplace) {
    Tree tree;
    ASSERT_FALSE(tree.contains("a"));
    ASSERT_EQ(tree.count("a"), 0u);

    std::pair<Tree::iterator, bool> r = tree.try_emplace("a", 1);
    ASSERT_TRUE(r.second);
    ASSERT_EQ(r.first->second, 1);
    ASSERT_TRUE(tree.contains("a"));
    ASSERT_EQ(tree.count("a"), 1u);

    r = tree.try_emplace("a", 2);
    ASSERT_FALSE(r.second);
    ASSERT_EQ(r.first->second, 1);
    ASSERT_EQ(tree.find("a")->second, 1);

    ASSERT_TRUE(tree.try_emplace("d").second);
    ASSERT_EQ(tree.find("d")->second, 0);

    map_btree<std::string, std::string> m;
    m.insert("k", "keep");
    std::string value = "unused";
    std::pair<map_btree<std::string, std::string>::iterator, bool> hit = m.try_emplace("k", std::move(value));
    ASSERT_FALSE(hit.second);
    ASSERT_EQ(m.find("k")->second, "keep");
    ASSERT_EQ(value, "unused");
    ASSERT_TRUE(m.try_emplace(std::string("n"), "fresh").second);
    ASSERT_EQ(m.find("n")->second, "fresh");
    ASSERT_EQ(m.size(), 2u);
}

TEST(gt_amap, IterateInKeyOrder) {
    const int shuffled[] = {5, 3, 9, 1, 7, 2, 8, 0, 6, 4};
    map_btree<int, int> tree;
    for (int k : shuffled) tree.insert(k, k);
    int expect = 0;
    for (const auto& e : tree) {
        ASSERT_EQ(e.first, expect);
        ASSERT_EQ(e.second, expect);
        ++expect;
    }
    ASSERT_EQ(expect, 10);

    map_btree<int, int> back;
    for (int k = 9; k >= 0; --k) back.insert(k, k);
    expect = 0;
    const map_btree<int, int>& cback = back;
    for (map_btree<int, int>::const_iterator it = cback.cbegin(); it != cback.cend(); ++it) {
        ASSERT_EQ(it->first, expect);
        ++expect;
    }
    ASSERT_EQ(expect, 10);
}

TEST(gt_amap, EraseReturnsSuccessor) {
    map_btree<int, int> tree;
    for (int i = 0; i < 100; ++i) tree.insert(i, i * 10);

    map_btree<int, int>::iterator it = tree.begin();
    while (it != tree.end()) {
        map_btree<int, int>::iterator next = it;
        ++next;
        const bool has_next = next != tree.end();
        const int next_key = has_next ? next->first : 0;
        it = tree.erase(it);
        if (has_next) {
            ASSERT_NE(it, tree.end());
            ASSERT_EQ(it->first, next_key);
        } else {
            ASSERT_EQ(it, tree.end());
        }
    }
    ASSERT_TRUE(tree.empty());
    ASSERT_EQ(tree.begin(), tree.end());
}

TEST(gt_amap, GrowShrink) {
    const int n = 2000;
    map_btree<int, int> tree;
    for (int i = 0; i < n; ++i) tree.insert(i, i);
    ASSERT_EQ(tree.size(), (size_t) n);

    int expect = 0;
    for (const auto& e : tree) {
        ASSERT_EQ(e.first, expect);
        ASSERT_EQ(e.second, expect);
        ++expect;
    }
    ASSERT_EQ(expect, n);

    for (int pass = 0; pass < 2; ++pass) {
        for (int i = pass; i < n; i += 2) tree.erase(i);
    }
    ASSERT_TRUE(tree.empty());
    ASSERT_EQ(tree.begin(), tree.end());

    for (int i = 0; i < 50; ++i) tree.insert(i, i);
    ASSERT_EQ(tree.size(), 50u);
    ASSERT_EQ(tree.begin()->first, 0);
}

TEST(gt_amap, OwningPointerValues) {
    using Own = map_btree<int, owned*, true>;
    ASSERT_EQ(owned::live, 0);
    {
        Own m;
        m.insert(1, new owned(10));
        m.insert(2, new owned(20));
        ASSERT_EQ(owned::live, 2);

        m.insert(1, new owned(11));
        ASSERT_EQ(owned::live, 2);
        ASSERT_EQ(m.find(1)->second->value, 11);

        owned* spare = new owned(99);
        auto hit = m.try_emplace(2, spare);
        ASSERT_FALSE(hit.second);
        ASSERT_EQ(m.find(2)->second->value, 20);
        delete spare;

        Own copy(m);
        ASSERT_EQ(owned::live, 4);
        ASSERT_NE(copy.find(1)->second, m.find(1)->second);
        ASSERT_EQ(copy.find(1)->second->value, 11);

        m.erase(1);
        ASSERT_EQ(owned::live, 3);
        m.clear();
        ASSERT_EQ(owned::live, 2);
    }
    ASSERT_EQ(owned::live, 0);
}

TEST(gt_amap, OwningStress) {
    using Own = map_btree<int, owned*, true>;
    uint_64 state = 0x0123456789ABCDEFULL;
    ASSERT_EQ(owned::live, 0);
    {
        Own m;
        std::map<int, int> model;
        for (int step = 0; step < 3000; ++step) {
            const uint_64 r = next_rand(state);
            const int key = (int) (r % 64);
            switch (r % 4) {
            case 0:
            case 1: {
                const int value = (int) ((r >> 32) % 1000);
                m.insert(key, new owned(value));
                model[key] = value;
                break;
            }
            case 2: {
                owned* gone = m.take(key);
                const std::map<int, int>::iterator found = model.find(key);
                ASSERT_EQ(gone != nullptr, found != model.end());
                if (gone != nullptr) {
                    ASSERT_EQ(gone->value, found->second);
                    delete gone;
                    model.erase(found);
                }
                break;
            }
            default:
                ASSERT_EQ(m.erase(key), model.erase(key));
                break;
            }
            ASSERT_EQ(m.size(), model.size());
            ASSERT_EQ(owned::live, (int) model.size());
        }
        Own copy(m);
        ASSERT_EQ(owned::live, (int) (model.size() * 2));
        copy.clear();
        ASSERT_EQ(owned::live, (int) model.size());
    }
    ASSERT_EQ(owned::live, 0);
}

TEST(gt_amap, Take) {
    using Own = map_btree<int, owned*, true>;
    Own m;
    m.insert(1, new owned(10));
    ASSERT_EQ(owned::live, 1);
    owned* got = m.take(1);
    ASSERT_NE(got, nullptr);
    ASSERT_EQ(got->value, 10);
    ASSERT_EQ(owned::live, 1);
    ASSERT_FALSE(m.contains(1));
    ASSERT_EQ(m.size(), 0u);
    delete got;
    ASSERT_EQ(owned::live, 0);
    ASSERT_EQ(m.take(9), nullptr);

    map_btree<std::string, int> plain;
    plain.insert("a", 7);
    ASSERT_EQ(plain.take("a"), 7);
    ASSERT_FALSE(plain.contains("a"));
    ASSERT_EQ(plain.take("a"), 0);
}

TEST(gt_amap, CopyMoveSwap) {
    Tree a;
    for (int i = 0; i < 100; ++i) a.insert(key_of(i), i);

    Tree b(a);
    ASSERT_EQ(b.size(), a.size());
    ASSERT_EQ(keys_of(b), keys_of(a));
    b.insert(key_of(50), -1);
    ASSERT_EQ(a.find(key_of(50))->second, 50);
    ASSERT_EQ(b.find(key_of(50))->second, -1);

    Tree c;
    c = a;
    ASSERT_EQ(conver<Ordered>(c), conver<Ordered>(a));

    Tree d(std::move(c));
    ASSERT_TRUE(c.empty());
    ASSERT_EQ(d.size(), a.size());

    Tree e;
    e.swap(d);
    ASSERT_TRUE(d.empty());
    ASSERT_EQ(keys_of(e), keys_of(a));

    a = a;
    ASSERT_EQ(a.size(), 100u);
}

TEST(gt_amap, Uint64Keys) {
    map_btree<uint_64, uint_64> tree;
    const int n = 1000;
    for (int i = 0; i < n; ++i) tree.insert((uint_64) i * 2654435761ULL % 1000000007ULL, (uint_64) i);
    ASSERT_EQ(tree.size(), (size_t) n);
    uint_64 prev = 0;
    bool first = true;
    size_t count = 0;
    for (const auto& e : tree) {
        if (!first) ASSERT_LT(prev, e.first);
        prev = e.first;
        first = false;
        ++count;
    }
    ASSERT_EQ(count, (size_t) n);
    while (!tree.empty()) tree.erase(tree.begin());
    ASSERT_TRUE(tree.empty());
}

TEST(gt_amap, StdConversion) {
    std::map<std::string, int> src{{"a", 1}, {"b", 2}, {"c", 3}};
    Tree tree = conver<Tree>(src);
    ASSERT_EQ(conver<Ordered>(tree), src);
    ASSERT_EQ(tree.size(), 3u);

    Tree moved = conver<Tree>(std::map<std::string, int>(src));
    ASSERT_EQ(conver<Ordered>(moved), src);

    std::map<std::string, int> back = conver<Ordered>(std::move(moved));
    ASSERT_EQ(back, src);
    ASSERT_TRUE(moved.empty());
}

TEST(gt_amap, RandomAgainstStdMap) {
    const int steps = 20000;
    Tree tree;
    std::map<std::string, int> ref;
    uint_64 state = 0x9E3779B97F4A7C15ULL;

    for (int step = 0; step < steps; ++step) {
        const uint_64 r = next_rand(state);
        const std::string key = key_of((int) (r % 500));
        switch (r % 7) {
        case 0:
        case 1:
        case 2:
        case 3: {
            const int val = (int) (r >> 32);
            Tree::iterator a = tree.insert(key, val);
            std::map<std::string, int>::iterator b = ref.insert_or_assign(key, val).first;
            ASSERT_EQ(a->first, b->first);
            ASSERT_EQ(a->second, b->second);
            break;
        }
        case 4:
            ASSERT_EQ(tree.erase(key), ref.erase(key));
            break;
        case 5: {
            Tree::iterator a = tree.find(key);
            std::map<std::string, int>::iterator b = ref.find(key);
            ASSERT_EQ(a == tree.end(), b == ref.end());
            if (b != ref.end()) ASSERT_EQ(a->second, b->second);
            break;
        }
        default: {
            int& x = tree[key];
            int& y = ref[key];
            ASSERT_EQ(x, y);
            ++x;
            ++y;
            break;
        }
        }
        ASSERT_EQ(tree.size(), ref.size());
        if (0 == step % 251) {
            ASSERT_EQ(conver<Ordered>(tree), ref);
            std::vector<std::string> ref_keys;
            for (const auto& e : ref) ref_keys.push_back(e.first);
            ASSERT_EQ(keys_of(tree), ref_keys);
        }
    }
    ASSERT_EQ(conver<Ordered>(tree), ref);
}

TEST(gt_amap, StressChurn) {
    const int pool = 5000;
    const int steps = 150000;
    Tree tree;
    std::map<std::string, int> ref;
    uint_64 state = 0xA5A5A5A55A5A5A5AULL;

    for (int step = 0; step < steps; ++step) {
        const uint_64 r = next_rand(state);
        const std::string key = key_of((int) (r % pool));
        switch (r % 12) {
        case 0:
        case 1:
        case 2:
        case 3:
        case 4:
        case 5: {
            const int val = (int) (r >> 32);
            tree.insert(key, val);
            ref.insert_or_assign(key, val);
            break;
        }
        case 6:
        case 7:
        case 8:
            ASSERT_EQ(tree.erase(key), ref.erase(key));
            break;
        case 9:
        case 10: {
            Tree::iterator a = tree.find(key);
            std::map<std::string, int>::iterator b = ref.find(key);
            ASSERT_EQ(a == tree.end(), b == ref.end());
            break;
        }
        default:
            ++tree[key];
            ++ref[key];
            break;
        }
        if (0 == step % 4099) ASSERT_EQ(tree.size(), ref.size());
    }
    ASSERT_EQ(conver<Ordered>(tree), ref);
}

TEST(gt_amap, ValueLookup) {
    Tree tree;
    tree.insert("a", 1);
    ASSERT_EQ(tree.value("a"), 1);
    ASSERT_EQ(tree.value("missing"), 0);
    ASSERT_EQ(tree.value("missing", -1), -1);
    ASSERT_EQ(tree.size(), 1u);

    Hash map;
    map.insert("a", 1);
    ASSERT_EQ(map.value("a"), 1);
    ASSERT_EQ(map.value("missing"), 0);
    ASSERT_EQ(map.value("missing", -1), -1);
    ASSERT_EQ(map.size(), 1u);

    map.insert("b", 2);
    const int& stored = map.value("b");
    ASSERT_EQ(stored, 2);
    const int& absent = map.value("none");
    ASSERT_EQ(absent, 0);
}

TEST(gt_amap, CannotContainContract) {
    Hash map;
    ASSERT_TRUE(map.cannot_contain("a"));
    map.insert("a", 1);
    ASSERT_FALSE(map.cannot_contain("a"));

    uint_64 state = 0xDEADBEEFCAFEF00DULL;
    for (int i = 0; i < 300; ++i) map.insert(key_of(i), i);
    for (int step = 0; step < 2000; ++step) {
        const uint_64 r = next_rand(state);
        const std::string key = key_of((int) (r % 400));
        if (0 == r % 4) map.insert(key, (int) (r >> 32));
        if (0 == r % 5) map.erase(key);
        // true only when certainly absent; false says nothing
        if (map.contains(key)) ASSERT_FALSE(map.cannot_contain(key));
        if (0 == step % 97) {
            for (int k = 0; k < 400; ++k) {
                if (map.cannot_contain(key_of(k))) ASSERT_FALSE(map.contains(key_of(k)));
            }
        }
    }
    map.clear();
    ASSERT_TRUE(map.cannot_contain("a"));
}

TEST(gt_amap, HashFragmentAlwaysMatches) {
    using Flat = map_hash<int, int, false, flat_frag_hash>;
    Flat map;
    for (int i = 0; i < 200; ++i) map.insert(i, i * 2);
    ASSERT_EQ(map.size(), 200u);
    for (int i = 0; i < 200; ++i) {
        Flat::iterator it = map.find(i);
        ASSERT_NE(it, map.end());
        ASSERT_EQ(it->second, i * 2);
    }
    ASSERT_EQ(map.find(1000), map.end());
    for (int i = 0; i < 200; i += 5) ASSERT_EQ(map.erase(i), 1u);
    for (int i = 0; i < 200; ++i) ASSERT_EQ(map.contains(i), 0 != i % 5);
    size_t seen = 0;
    for (Flat::const_iterator it = map.cbegin(); it != map.cend(); ++it) ++seen;
    ASSERT_EQ(seen, map.size());
}

TEST(gt_amap, HashEmpty) {
    Hash map;
    ASSERT_TRUE(map.empty());
    ASSERT_EQ(map.size(), 0u);
    ASSERT_EQ(map.begin(), map.end());
    ASSERT_EQ(map.cbegin(), map.cend());
    ASSERT_EQ(map.find("x"), map.end());
    ASSERT_EQ(map.erase("x"), 0u);
    ASSERT_EQ(map.take("x"), 0);
    map.clear();
    ASSERT_TRUE(map.empty());
}

TEST(gt_amap, HashInsertFindErase) {
    Hash map;
    map.insert("b", 2);
    map.insert("a", 1);
    map.insert("c", 3);
    ASSERT_EQ(map.size(), 3u);
    ASSERT_EQ(map.find("a")->second, 1);
    ASSERT_EQ(map.find("b")->second, 2);
    ASSERT_EQ(map.find("c")->second, 3);
    ASSERT_EQ(map.find("d"), map.end());
    const Hash& cmap = map;
    ASSERT_EQ(cmap.find("a")->second, 1);
    ASSERT_EQ(cmap.find("d"), cmap.cend());

    ASSERT_EQ(map.erase("b"), 1u);
    ASSERT_EQ(map.erase("b"), 0u);
    ASSERT_EQ(map.size(), 2u);
    ASSERT_EQ(map.find("b"), map.end());
    ASSERT_EQ(map.find("a")->second, 1);
}

TEST(gt_amap, HashInsertOverwrites) {
    Hash map;
    map.insert("k", 1);
    Hash::iterator it = map.insert("k", 2);
    ASSERT_EQ(it->first, "k");
    ASSERT_EQ(it->second, 2);
    ASSERT_EQ(map.size(), 1u);

    const std::pair<std::string, int> p("k", 3);
    map.insert(p);
    ASSERT_EQ(map.find("k")->second, 3);

    map.insert(std::pair<std::string, int>("k", 4));
    ASSERT_EQ(map.find("k")->second, 4);

    map.insert(std::string("k"), 5);
    ASSERT_EQ(map.find("k")->second, 5);
    ASSERT_EQ(map.size(), 1u);
}

TEST(gt_amap, HashContainsCountTryEmplace) {
    Hash map;
    ASSERT_FALSE(map.contains("a"));
    ASSERT_EQ(map.count("a"), 0u);

    std::pair<Hash::iterator, bool> r = map.try_emplace("a", 1);
    ASSERT_TRUE(r.second);
    ASSERT_EQ(r.first->second, 1);
    ASSERT_TRUE(map.contains("a"));
    ASSERT_EQ(map.count("a"), 1u);

    r = map.try_emplace("a", 2);
    ASSERT_FALSE(r.second);
    ASSERT_EQ(r.first->second, 1);
    ASSERT_EQ(map.find("a")->second, 1);

    ASSERT_TRUE(map.try_emplace("d").second);
    ASSERT_EQ(map.find("d")->second, 0);

    map_hash<std::string, std::string> m;
    m.insert("k", "keep");
    std::string value = "unused";
    std::pair<map_hash<std::string, std::string>::iterator, bool> hit = m.try_emplace("k", std::move(value));
    ASSERT_FALSE(hit.second);
    ASSERT_EQ(m.find("k")->second, "keep");
    ASSERT_EQ(value, "unused");
    ASSERT_TRUE(m.try_emplace(std::string("n"), "fresh").second);
    ASSERT_EQ(m.find("n")->second, "fresh");
    ASSERT_EQ(m.size(), 2u);
}

TEST(gt_amap, HashEmplaceAndSubscript) {
    map_hash<std::string, std::string> map;
    auto it = map.emplace("a", "one");
    ASSERT_EQ(it->first, "a");
    ASSERT_EQ(it->second, "one");
    map.emplace(std::string("b"), std::string("two"));
    ASSERT_EQ(map.size(), 2u);

    ASSERT_EQ(map["c"], "");
    ASSERT_EQ(map.size(), 3u);
    map["c"] = "three";
    ASSERT_EQ(map["c"], "three");
    ASSERT_EQ(map.size(), 3u);

    Hash numbers;
    numbers.insert("x", 1);
    Hash::iterator dup = numbers.emplace("x", 2);
    ASSERT_EQ(dup->second, 2);
    ASSERT_EQ(numbers.size(), 1u);
}

TEST(gt_amap, HashIterateVisitsEachOnce) {
    Hash map;
    std::unordered_map<std::string, int> ref;
    for (int i = 0; i < 500; ++i) {
        map.insert(key_of(i), i);
        ref[key_of(i)] = i;
    }
    size_t seen = 0;
    for (Hash::const_iterator it = map.cbegin(); it != map.cend(); ++it) {
        const std::unordered_map<std::string, int>::const_iterator found = ref.find(it->first);
        ASSERT_NE(found, ref.end());
        ASSERT_EQ(found->second, it->second);
        ++seen;
    }
    ASSERT_EQ(seen, ref.size());

    for (Hash::iterator it = map.begin(); it != map.end(); ++it) it->second += 10;
    ASSERT_EQ(conver<Flat>(map), ([&] {
                  std::unordered_map<std::string, int> out;
                  for (const auto& e : ref) out[e.first] = e.second + 10;
                  return out;
              }()));
}

TEST(gt_amap, HashEraseReturnsSuccessor) {
    Hash map;
    for (int i = 0; i < 300; ++i) map.insert(key_of(i), i);
    Hash::iterator it = map.begin();
    size_t steps = 0;
    while (it != map.end()) {
        Hash::iterator next = it;
        ++next;
        if (next == map.end()) {
            it = map.erase(it);
            ASSERT_EQ(it, map.end());
        } else {
            const std::string next_key = next->first;
            it = map.erase(it);
            ASSERT_NE(it, map.end());
            ASSERT_EQ(it->first, next_key);
        }
        ++steps;
    }
    ASSERT_EQ(steps, 300u);
    ASSERT_TRUE(map.empty());
    ASSERT_EQ(map.begin(), map.end());
}

TEST(gt_amap, HashWeakHashChains) {
    using Weak = map_hash<int, int, false, weak_hash>;
    Weak map;
    for (int i = 0; i < 400; ++i) map.insert(i, i * 3);
    ASSERT_EQ(map.size(), 400u);
    for (int i = 0; i < 400; ++i) {
        Weak::iterator it = map.find(i);
        ASSERT_NE(it, map.end());
        ASSERT_EQ(it->second, i * 3);
    }

    for (int i = 0; i < 400; i += 3) ASSERT_EQ(map.erase(i), 1u);
    size_t seen = 0;
    for (Weak::const_iterator it = map.cbegin(); it != map.cend(); ++it) {
        ASSERT_NE(it->first % 3, 0);
        ++seen;
    }
    ASSERT_EQ(seen, map.size());

    Weak::iterator it = map.begin();
    while (it != map.end()) it = map.erase(it);
    ASSERT_TRUE(map.empty());
    ASSERT_EQ(map.begin(), map.end());
}

TEST(gt_amap, HashCopyKeepsDemotedHomes) {
    using Weak = map_hash<int, int, false, weak_hash>;
    Weak map;
    map.insert(1, 10);
    map.insert(2, 20); // same home; demoted into L1 or a chain
    ASSERT_EQ(map.erase(1), 1u);
    Weak copy(map);
    ASSERT_EQ(copy.size(), 1u);
    ASSERT_TRUE(copy.contains(2));
    ASSERT_FALSE(copy.cannot_contain(2));
    ASSERT_EQ(copy.find(2)->second, 20);
    copy.insert(2, 21);
    ASSERT_EQ(copy.size(), 1u);
    ASSERT_EQ(copy.find(2)->second, 21);
}

TEST(gt_amap, HashGrowShrink) {
    const int n = 5000;
    Hash map;
    for (int i = 0; i < n; ++i) map.insert(key_of(i), i);
    ASSERT_EQ(map.size(), (size_t) n);
    for (int i = 0; i < n; ++i) ASSERT_EQ(map.find(key_of(i))->second, i);

    for (int pass = 0; pass < 2; ++pass) {
        for (int i = pass; i < n; i += 2) map.erase(key_of(i));
    }
    ASSERT_TRUE(map.empty());
    ASSERT_EQ(map.begin(), map.end());

    for (int i = 0; i < 50; ++i) map.insert(key_of(i), i);
    ASSERT_EQ(map.size(), 50u);
    ASSERT_TRUE(map.contains(key_of(0)));
}

TEST(gt_amap, HashReserve) {
    Hash map;
    map.reserve(1000);
    for (int i = 0; i < 1000; ++i) map.insert(key_of(i), i);
    ASSERT_EQ(map.size(), 1000u);
    for (int i = 0; i < 1000; ++i) ASSERT_EQ(map.find(key_of(i))->second, i);
    map.reserve(10);
    ASSERT_EQ(map.size(), 1000u);
    map.reserve(0);
    ASSERT_EQ(map.size(), 1000u);
    map.clear();
    ASSERT_TRUE(map.empty());
}

TEST(gt_amap, HashPointerKeys) {
    int a = 1;
    int b = 2;
    int c = 3;
    map_hash<const int*, std::string> map;
    map.insert(&a, "a");
    map.insert(&b, "b");
    ASSERT_EQ(map.size(), 2u);
    ASSERT_EQ(map.find(&a)->second, "a");
    ASSERT_EQ(map.find(&c), map.end());
    ASSERT_EQ(map.erase(&a), 1u);
    ASSERT_FALSE(map.contains(&a));
    ASSERT_TRUE(map.contains(&b));
}

TEST(gt_amap, HashCopyMoveSwap) {
    Hash a;
    for (int i = 0; i < 100; ++i) a.insert(key_of(i), i);

    Hash b(a);
    ASSERT_EQ(b.size(), a.size());
    ASSERT_EQ(conver<Flat>(b), conver<Flat>(a));
    b.insert(key_of(50), -1);
    ASSERT_EQ(a.find(key_of(50))->second, 50);
    ASSERT_EQ(b.find(key_of(50))->second, -1);

    Hash c;
    c = a;
    ASSERT_EQ(conver<Flat>(c), conver<Flat>(a));

    Hash d(std::move(c));
    ASSERT_TRUE(c.empty());
    ASSERT_EQ(d.size(), a.size());

    Hash e;
    e.swap(d);
    ASSERT_TRUE(d.empty());
    ASSERT_EQ(conver<Flat>(e), conver<Flat>(a));

    a = a;
    ASSERT_EQ(a.size(), 100u);
}

TEST(gt_amap, HashOwningPointerValues) {
    using Own = map_hash<int, owned*, true>;
    ASSERT_EQ(owned::live, 0);
    {
        Own m;
        m.insert(1, new owned(10));
        m.insert(2, new owned(20));
        ASSERT_EQ(owned::live, 2);

        m.insert(1, new owned(11));
        ASSERT_EQ(owned::live, 2);
        ASSERT_EQ(m.find(1)->second->value, 11);

        owned* spare = new owned(99);
        auto hit = m.try_emplace(2, spare);
        ASSERT_FALSE(hit.second);
        ASSERT_EQ(m.find(2)->second->value, 20);
        delete spare;

        Own copy(m);
        ASSERT_EQ(owned::live, 4);
        ASSERT_NE(copy.find(1)->second, m.find(1)->second);
        ASSERT_EQ(copy.find(1)->second->value, 11);

        m.erase(1);
        ASSERT_EQ(owned::live, 3);
        m.clear();
        ASSERT_EQ(owned::live, 2);
    }
    ASSERT_EQ(owned::live, 0);
}

TEST(gt_amap, HashOwningStress) {
    using Own = map_hash<int, owned*, true>;
    uint_64 state = 0x0123456789ABCDEFULL;
    ASSERT_EQ(owned::live, 0);
    {
        Own m;
        std::map<int, int> model;
        for (int step = 0; step < 3000; ++step) {
            const uint_64 r = next_rand(state);
            const int key = (int) (r % 64);
            switch (r % 4) {
            case 0:
            case 1: {
                const int value = (int) ((r >> 32) % 1000);
                m.insert(key, new owned(value));
                model[key] = value;
                break;
            }
            case 2: {
                owned* gone = m.take(key);
                const std::map<int, int>::iterator found = model.find(key);
                ASSERT_EQ(gone != nullptr, found != model.end());
                if (gone != nullptr) {
                    ASSERT_EQ(gone->value, found->second);
                    delete gone;
                    model.erase(found);
                }
                break;
            }
            default:
                ASSERT_EQ(m.erase(key), model.erase(key));
                break;
            }
            ASSERT_EQ(m.size(), model.size());
            ASSERT_EQ(owned::live, (int) model.size());
        }
        Own copy(m);
        ASSERT_EQ(owned::live, (int) (model.size() * 2));
        copy.clear();
        ASSERT_EQ(owned::live, (int) model.size());
    }
    ASSERT_EQ(owned::live, 0);
}

TEST(gt_amap, HashTake) {
    using Own = map_hash<int, owned*, true>;
    Own m;
    m.insert(1, new owned(10));
    ASSERT_EQ(owned::live, 1);
    owned* got = m.take(1);
    ASSERT_NE(got, nullptr);
    ASSERT_EQ(got->value, 10);
    ASSERT_EQ(owned::live, 1);
    ASSERT_FALSE(m.contains(1));
    ASSERT_EQ(m.size(), 0u);
    delete got;
    ASSERT_EQ(owned::live, 0);
    ASSERT_EQ(m.take(9), nullptr);

    map_hash<std::string, int> plain;
    plain.insert("a", 7);
    ASSERT_EQ(plain.take("a"), 7);
    ASSERT_FALSE(plain.contains("a"));
    ASSERT_EQ(plain.take("a"), 0);
}

TEST(gt_amap, HashStdConversion) {
    std::unordered_map<std::string, int> src{{"a", 1}, {"b", 2}, {"c", 3}};
    Hash map = conver<Hash>(src);
    ASSERT_EQ(conver<Flat>(map), src);
    ASSERT_EQ(map.size(), 3u);

    Hash moved = conver<Hash>(std::unordered_map<std::string, int>(src));
    ASSERT_EQ(conver<Flat>(moved), src);

    std::unordered_map<std::string, int> back = conver<Flat>(std::move(moved));
    ASSERT_EQ(back, src);
    ASSERT_TRUE(moved.empty());
}

TEST(gt_amap, HashRandomAgainstStdUnorderedMap) {
    const int steps = 20000;
    Hash map;
    std::unordered_map<std::string, int> ref;
    uint_64 state = 0x9E3779B97F4A7C15ULL;

    for (int step = 0; step < steps; ++step) {
        const uint_64 r = next_rand(state);
        const std::string key = key_of((int) (r % 500));
        switch (r % 7) {
        case 0:
        case 1:
        case 2:
        case 3: {
            const int val = (int) (r >> 32);
            Hash::iterator a = map.insert(key, val);
            std::unordered_map<std::string, int>::iterator b = ref.insert_or_assign(key, val).first;
            ASSERT_EQ(a->first, b->first);
            ASSERT_EQ(a->second, b->second);
            break;
        }
        case 4:
            ASSERT_EQ(map.erase(key), ref.erase(key));
            break;
        case 5: {
            Hash::iterator a = map.find(key);
            std::unordered_map<std::string, int>::iterator b = ref.find(key);
            ASSERT_EQ(a == map.end(), b == ref.end());
            if (b != ref.end()) ASSERT_EQ(a->second, b->second);
            break;
        }
        default: {
            int& x = map[key];
            int& y = ref[key];
            ASSERT_EQ(x, y);
            ++x;
            ++y;
            break;
        }
        }
        ASSERT_EQ(map.size(), ref.size());
        if (0 == step % 251) ASSERT_EQ(conver<Flat>(map), ref);
    }
    ASSERT_EQ(conver<Flat>(map), ref);
}

TEST(gt_amap, HashStressChurn) {
    const int pool = 5000;
    const int steps = 150000;
    Hash map;
    std::unordered_map<std::string, int> ref;
    uint_64 state = 0xA5A5A5A55A5A5A5AULL;

    for (int step = 0; step < steps; ++step) {
        const uint_64 r = next_rand(state);
        const std::string key = key_of((int) (r % pool));
        switch (r % 12) {
        case 0:
        case 1:
        case 2:
        case 3:
        case 4:
        case 5: {
            const int val = (int) (r >> 32);
            map.insert(key, val);
            ref.insert_or_assign(key, val);
            break;
        }
        case 6:
        case 7:
        case 8:
            ASSERT_EQ(map.erase(key), ref.erase(key));
            break;
        case 9:
        case 10: {
            Hash::iterator a = map.find(key);
            std::unordered_map<std::string, int>::iterator b = ref.find(key);
            ASSERT_EQ(a == map.end(), b == ref.end());
            break;
        }
        default:
            ++map[key];
            ++ref[key];
            break;
        }
        if (0 == step % 4099) ASSERT_EQ(map.size(), ref.size());
    }
    ASSERT_EQ(conver<Flat>(map), ref);
}

TEST(gt_amap, HashTinyTiers) {
    // Every size from the linear block through the bucket table into the two zones
    for (int n = 1; n <= 64; ++n) {
        Hash map;
        std::unordered_map<std::string, int> ref;
        for (int i = 0; i < n; ++i) {
            map.insert(key_of(i), i * 3);
            ref.insert_or_assign(key_of(i), i * 3);
        }
        ASSERT_EQ(map.size(), (size_t) n);
        ASSERT_EQ(conver<Flat>(map), ref);
        for (int i = 0; i < n; ++i) {
            ASSERT_EQ(map.find(key_of(i))->second, i * 3);
            ASSERT_FALSE(map.cannot_contain(key_of(i)));
        }
        ASSERT_FALSE(map.contains("absent_" + std::to_string(n)));

        // clear returns to the linear shape and the map refills there
        map.clear();
        ASSERT_TRUE(map.empty());
        ASSERT_EQ(map.begin(), map.end());
        map.insert("a", 1);
        map.insert("b", 2);
        ASSERT_EQ(map.size(), 2u);
        ASSERT_EQ(map.find("b")->second, 2);
        for (Hash::iterator it = map.begin(); it != map.end();) it = map.erase(it);
        ASSERT_TRUE(map.empty());
    }
}

TEST(gt_amap, HashWeakHashTiers) {
    // A constant low hash half must not collapse the bucket table, and the promotion into
    // two zones still spreads the keys by the high half
    using Weak = map_hash<int, int, false, weak_hash>;
    for (int n : {5, 8, 15, 16, 17, 30, 32, 33, 64, 129}) {
        Weak map;
        for (int i = 0; i < n; ++i) map.insert(i, i * 5);
        ASSERT_EQ(map.size(), (size_t) n);
        for (int i = 0; i < n; ++i) {
            Weak::iterator it = map.find(i);
            ASSERT_NE(it, map.end());
            ASSERT_EQ(it->second, i * 5);
        }
        for (int i = 0; i < n; i += 2) ASSERT_EQ(map.erase(i), 1u);
        for (int i = 0; i < n; ++i) ASSERT_EQ(map.contains(i), 0 != (i & 1));
        ASSERT_EQ(map.size(), (size_t) (n / 2));
    }
}

TEST(gt_amap, HashCopyEmpty) {
    Hash empty;
    Hash copy(empty);
    ASSERT_TRUE(copy.empty());
    copy.insert("a", 1);
    ASSERT_EQ(copy.size(), 1u);
    ASSERT_EQ(copy.find("a")->second, 1);

    Hash assigned;
    assigned.insert("x", 9);
    assigned = empty;
    ASSERT_TRUE(assigned.empty());
    assigned.insert("b", 2);
    ASSERT_EQ(assigned.size(), 1u);
    ASSERT_EQ(assigned.find("b")->second, 2);
}

TEST(gt_amap, Peek) {
    Tree tree;
    tree.insert("a", 1);
    tree.insert("b", 2);
    const Tree& view = tree;
    ASSERT_EQ(*view.peek("a"), 1);
    ASSERT_EQ(*view.peek("b"), 2);
    ASSERT_EQ(view.peek("absent"), nullptr);

    int* slot = tree.peek("a");
    ASSERT_NE(slot, nullptr);
    *slot = 11;
    ASSERT_EQ(*view.peek("a"), 11);
    ASSERT_EQ(tree.find("a")->second, 11);
}

TEST(gt_amap, HashPeek) {
    // Every shape from the linear block through the bucket table into the two zones
    for (int n = 1; n <= 64; ++n) {
        Hash map;
        for (int i = 0; i < n; ++i) map.insert(key_of(i), i);
        const Hash& view = map;
        for (int i = 0; i < n; ++i) {
            ASSERT_EQ(*view.peek(key_of(i)), i);
            ASSERT_NE(map.peek(key_of(i)), nullptr);
        }
        ASSERT_EQ(view.peek("absent_" + std::to_string(n)), nullptr);

        int* slot = map.peek(key_of(0));
        ASSERT_NE(slot, nullptr);
        *slot = 1000;
        ASSERT_EQ(map.find(key_of(0))->second, 1000);

        map.erase(key_of(0));
        ASSERT_EQ(view.peek(key_of(0)), nullptr);
    }
}

TEST(gt_amap, ReadEmpty) {
    Read map;
    ASSERT_TRUE(map.empty());
    ASSERT_EQ(map.size(), 0u);
    ASSERT_EQ(map.begin(), map.end());
    ASSERT_EQ(map.cbegin(), map.cend());
    ASSERT_EQ(map.find("x"), map.end());
    ASSERT_EQ(map.erase("x"), 0u);
    ASSERT_EQ(map.take("x"), 0);
    map.clear();
    ASSERT_TRUE(map.empty());
}

TEST(gt_amap, ReadInsertFindErase) {
    Read map;
    map.insert("b", 2);
    map.insert("a", 1);
    map.insert("c", 3);
    ASSERT_EQ(map.size(), 3u);
    ASSERT_EQ(map.find("a")->second, 1);
    ASSERT_EQ(map.find("b")->second, 2);
    ASSERT_EQ(map.find("c")->second, 3);
    ASSERT_EQ(map.find("d"), map.end());
    const Read& cmap = map;
    ASSERT_EQ(cmap.find("a")->second, 1);
    ASSERT_EQ(cmap.find("d"), cmap.cend());

    ASSERT_EQ(map.erase("b"), 1u);
    ASSERT_EQ(map.erase("b"), 0u);
    ASSERT_EQ(map.size(), 2u);
    ASSERT_EQ(map.find("b"), map.end());
    ASSERT_EQ(map.find("a")->second, 1);
}

TEST(gt_amap, ReadInsertOverwrites) {
    Read map;
    map.insert("a", 1);
    map.insert("a", 2);
    ASSERT_EQ(map.size(), 1u);
    ASSERT_EQ(map.find("a")->second, 2);

    Read::value_type entry("b", 3);
    map.insert(entry);
    ASSERT_EQ(map.find("b")->second, 3);
    map.insert(Read::value_type("b", 4));
    ASSERT_EQ(map.find("b")->second, 4);

    std::string key = "c";
    map.insert(std::move(key), 5);
    ASSERT_EQ(map.find("c")->second, 5);
}

TEST(gt_amap, ReadContainsCountTryEmplace) {
    Read map;
    ASSERT_FALSE(map.contains("a"));
    ASSERT_EQ(map.count("a"), 0u);
    map.insert("a", 1);
    ASSERT_TRUE(map.contains("a"));
    ASSERT_EQ(map.count("a"), 1u);

    std::pair<Read::iterator, bool> hit = map.try_emplace("a", 9);
    ASSERT_FALSE(hit.second);
    ASSERT_EQ(hit.first->second, 1);

    std::pair<Read::iterator, bool> fresh = map.try_emplace("b", 2);
    ASSERT_TRUE(fresh.second);
    ASSERT_EQ(fresh.first->second, 2);
    ASSERT_EQ(map.size(), 2u);
}

TEST(gt_amap, ReadEmplaceAndSubscript) {
    Read map;
    map.emplace("a", 1);
    ASSERT_EQ(map.find("a")->second, 1);

    int& slot = map["b"];
    ASSERT_EQ(slot, 0);
    slot = 7;
    ASSERT_EQ(map.find("b")->second, 7);
    ASSERT_EQ(map.size(), 2u);
    map["b"] = 8;
    ASSERT_EQ(map.find("b")->second, 8);
}

TEST(gt_amap, ReadIterateVisitsEachOnce) {
    Read map;
    const int n = 300;
    for (int i = 0; i < n; ++i) map.insert(key_of(i), i * 3);
    std::vector<bool> seen((size_t) n, false);
    size_t count = 0;
    for (Read::const_iterator it = map.cbegin(); it != map.cend(); ++it) {
        const int idx = std::stoi(it->first.substr(1));
        ASSERT_FALSE(seen[(size_t) idx]);
        seen[(size_t) idx] = true;
        ASSERT_EQ(it->second, idx * 3);
        ++count;
    }
    ASSERT_EQ(count, (size_t) n);

    for (int i = 0; i < n; i += 2) map.erase(key_of(i));
    count = 0;
    for (Read::iterator it = map.begin(); it != map.end(); ++it) {
        ASSERT_EQ(std::stoi(it->first.substr(1)) % 2, 1);
        ++count;
    }
    ASSERT_EQ(count, (size_t) (n / 2));
}

TEST(gt_amap, ReadEraseReturnsSuccessor) {
    for (int n : {0, 1, 2, 4, 5, 17, 64}) {
        Read map;
        for (int i = 0; i < n; ++i) map.insert(key_of(i), i);
        int erased = 0;
        for (Read::iterator it = map.begin(); it != map.end();) {
            it = map.erase(it);
            ++erased;
        }
        ASSERT_EQ(erased, n);
        ASSERT_TRUE(map.empty());
    }

    Read map;
    map.insert("a", 1);
    Read::iterator next = map.erase(map.find("a"));
    ASSERT_EQ(next, map.end());
}

TEST(gt_amap, ReadEraseDuringScan) {
    // Keys 13/14/15 home to 5/6/7 and 29 back to 5, so its probe wraps past the table end;
    // erasing 13 used to shift it into the freed slot, so a forward scan met it twice
    using Id = map_read<int, int, false, id_hash>;
    Id map;
    map.reserve(4); // capacity 8
    map.insert(13, 1);
    map.insert(14, 2);
    map.insert(15, 3);
    map.insert(29, 4);

    std::vector<int> seen;
    for (Id::iterator it = map.begin(); it != map.end();) {
        seen.push_back(it->second);
        if (13 == it->first) it = map.erase(it);
        else ++it;
    }
    ASSERT_EQ(seen, (std::vector<int>{4, 1, 2, 3}));
    ASSERT_EQ(map.size(), 3u);
    ASSERT_EQ(map.erase(29), 1u);
    ASSERT_EQ(map.size(), 2u);

    // a tombstone is reused: refill past the erased slots and read everything back
    for (int i = 0; i < 40; ++i) map.insert(100 + i, 100 + i);
    ASSERT_EQ(map.size(), 42u);
    for (int i = 0; i < 40; ++i) ASSERT_EQ(*map.peek(100 + i), 100 + i);
    size_t count = 0;
    for (Id::iterator it = map.begin(); it != map.end(); ++it) ++count;
    ASSERT_EQ(count, map.size());
}

TEST(gt_amap, ReadEraseMiddleOfCluster) {
    // Every key homes to slot 0: one long cluster, so a middle erasure exercises the
    // backward shift over many entries
    using Weak = map_read<int, int, false, zero_low_hash>;
    const int n = 200;
    Weak map;
    for (int i = 0; i < n; ++i) map.insert(i, i * 5);
    for (int i = 0; i < n; ++i) {
        ASSERT_EQ(map.erase(i), 1u);
        ASSERT_EQ(map.size(), (size_t) (n - i - 1));
        for (int k = i + 1; k < n; ++k) ASSERT_EQ(*map.peek(k), k * 5);
        ASSERT_EQ(map.peek(i), nullptr);
    }
    ASSERT_TRUE(map.empty());
}

TEST(gt_amap, ReadGrowShrink) {
    const int n = 5000;
    Read map;
    for (int i = 0; i < n; ++i) map.insert(key_of(i), i);
    ASSERT_EQ(map.size(), (size_t) n);
    for (int i = 0; i < n; ++i) ASSERT_EQ(map.find(key_of(i))->second, i);

    for (int pass = 0; pass < 2; ++pass) {
        for (int i = pass; i < n; i += 2) map.erase(key_of(i));
    }
    ASSERT_TRUE(map.empty());
    ASSERT_EQ(map.begin(), map.end());

    for (int i = 0; i < 50; ++i) map.insert(key_of(i), i);
    ASSERT_EQ(map.size(), 50u);
    ASSERT_TRUE(map.contains(key_of(0)));
}

TEST(gt_amap, ReadReserve) {
    Read map;
    map.reserve(1000);
    for (int i = 0; i < 1000; ++i) map.insert(key_of(i), i);
    ASSERT_EQ(map.size(), 1000u);
    for (int i = 0; i < 1000; ++i) ASSERT_EQ(map.find(key_of(i))->second, i);
    map.reserve(10);
    ASSERT_EQ(map.size(), 1000u);
    map.reserve(0);
    ASSERT_EQ(map.size(), 1000u);
    map.clear();
    ASSERT_TRUE(map.empty());
}

TEST(gt_amap, ReadPointerKeys) {
    int a = 1;
    int b = 2;
    int c = 3;
    map_read<const int*, std::string> map;
    map.insert(&a, "a");
    map.insert(&b, "b");
    ASSERT_EQ(map.size(), 2u);
    ASSERT_EQ(map.find(&a)->second, "a");
    ASSERT_EQ(map.find(&c), map.end());
    ASSERT_EQ(map.erase(&a), 1u);
    ASSERT_FALSE(map.contains(&a));
    ASSERT_TRUE(map.contains(&b));
}

TEST(gt_amap, ReadCopyMoveSwap) {
    Read a;
    for (int i = 0; i < 100; ++i) a.insert(key_of(i), i);

    Read b(a);
    ASSERT_EQ(b.size(), a.size());
    ASSERT_EQ(conver<Flat>(b), conver<Flat>(a));
    b.insert(key_of(50), -1);
    ASSERT_EQ(a.find(key_of(50))->second, 50);
    ASSERT_EQ(b.find(key_of(50))->second, -1);

    Read c;
    c = a;
    ASSERT_EQ(conver<Flat>(c), conver<Flat>(a));

    Read d(std::move(c));
    ASSERT_TRUE(c.empty());
    ASSERT_EQ(d.size(), a.size());

    Read e;
    e.swap(d);
    ASSERT_TRUE(d.empty());
    ASSERT_EQ(conver<Flat>(e), conver<Flat>(a));

    a = a;
    ASSERT_EQ(a.size(), 100u);

    Read empty;
    Read copy(empty);
    ASSERT_TRUE(copy.empty());
    copy.insert("a", 1);
    ASSERT_EQ(copy.size(), 1u);
    copy = empty;
    ASSERT_TRUE(copy.empty());
}

TEST(gt_amap, ReadTombstoneCopySwap) {
    // A copy or swap has to carry the tombstone count with the arrays; the answers stay
    // correct either way, so this pins the tombstone-carrying paths down through behaviour
    Read a;
    for (int i = 0; i < 100; ++i) a.insert(key_of(i), i);
    for (int i = 0; i < 50; ++i) a.erase(key_of(i));

    Read b;
    b.insert("x", 1);
    b = a;
    ASSERT_EQ(b.size(), 50u);
    for (int i = 50; i < 100; ++i) ASSERT_EQ(*b.peek(key_of(i)), i);
    ASSERT_EQ(b.peek(key_of(0)), nullptr);

    // refilling reuses the tombstones; every later lookup must still answer
    for (int i = 0; i < 50; ++i) b.insert(key_of(i), -i);
    ASSERT_EQ(b.size(), 100u);
    for (int i = 0; i < 50; ++i) ASSERT_EQ(*b.peek(key_of(i)), -i);
    for (int i = 50; i < 100; ++i) ASSERT_EQ(*b.peek(key_of(i)), i);

    Read c;
    for (int i = 0; i < 10; ++i) c.insert(key_of(i), i);
    c.erase(key_of(0));
    b.swap(c);
    ASSERT_EQ(b.size(), 9u);
    ASSERT_EQ(c.size(), 100u);
    for (int i = 1; i < 10; ++i) ASSERT_EQ(*b.peek(key_of(i)), i);
    for (int i = 0; i < 100; ++i) ASSERT_NE(c.peek(key_of(i)), nullptr);
    size_t seen = 0;
    for (Read::const_iterator it = c.cbegin(); it != c.cend(); ++it) ++seen;
    ASSERT_EQ(seen, c.size());
}

TEST(gt_amap, ReadOwningPointerValues) {
    using Own = map_read<int, owned*, true>;
    ASSERT_EQ(owned::live, 0);
    {
        Own m;
        m.insert(1, new owned(10));
        m.insert(2, new owned(20));
        ASSERT_EQ(owned::live, 2);

        m.insert(1, new owned(11));
        ASSERT_EQ(owned::live, 2);
        ASSERT_EQ(m.find(1)->second->value, 11);

        owned* spare = new owned(99);
        auto hit = m.try_emplace(2, spare);
        ASSERT_FALSE(hit.second);
        ASSERT_EQ(m.find(2)->second->value, 20);
        delete spare;

        Own copy(m);
        ASSERT_EQ(owned::live, 4);
        ASSERT_NE(copy.find(1)->second, m.find(1)->second);
        ASSERT_EQ(copy.find(1)->second->value, 11);

        m.erase(1);
        ASSERT_EQ(owned::live, 3);
        m.clear();
        ASSERT_EQ(owned::live, 2);
    }
    ASSERT_EQ(owned::live, 0);
}

TEST(gt_amap, ReadOwningStress) {
    using Own = map_read<int, owned*, true>;
    uint_64 state = 0x0123456789ABCDEFULL;
    ASSERT_EQ(owned::live, 0);
    {
        Own m;
        std::map<int, int> model;
        for (int step = 0; step < 3000; ++step) {
            const uint_64 r = next_rand(state);
            const int key = (int) (r % 64);
            switch (r % 4) {
            case 0:
            case 1: {
                const int value = (int) ((r >> 32) % 1000);
                m.insert(key, new owned(value));
                model[key] = value;
                break;
            }
            case 2: {
                owned* gone = m.take(key);
                const std::map<int, int>::iterator found = model.find(key);
                ASSERT_EQ(gone != nullptr, found != model.end());
                if (gone != nullptr) {
                    ASSERT_EQ(gone->value, found->second);
                    delete gone;
                    model.erase(found);
                }
                break;
            }
            default:
                ASSERT_EQ(m.erase(key), model.erase(key));
                break;
            }
            ASSERT_EQ(m.size(), model.size());
            ASSERT_EQ(owned::live, (int) model.size());
        }
        Own copy(m);
        ASSERT_EQ(owned::live, (int) (model.size() * 2));
        copy.clear();
        ASSERT_EQ(owned::live, (int) model.size());
    }
    ASSERT_EQ(owned::live, 0);
}

TEST(gt_amap, ReadTake) {
    using Own = map_read<int, owned*, true>;
    Own m;
    m.insert(1, new owned(10));
    ASSERT_EQ(owned::live, 1);
    owned* got = m.take(1);
    ASSERT_NE(got, nullptr);
    ASSERT_EQ(got->value, 10);
    ASSERT_EQ(owned::live, 1);
    ASSERT_FALSE(m.contains(1));
    ASSERT_EQ(m.size(), 0u);
    delete got;
    ASSERT_EQ(owned::live, 0);
    ASSERT_EQ(m.take(9), nullptr);

    Read plain;
    plain.insert("a", 7);
    ASSERT_EQ(plain.take("a"), 7);
    ASSERT_FALSE(plain.contains("a"));
    ASSERT_EQ(plain.take("a"), 0);
}

TEST(gt_amap, ReadConver) {
    std::vector<std::pair<std::string, int>> src;
    for (int i = 0; i < 200; ++i) src.emplace_back(key_of(i), i);
    Read map = conver<Read>(src);
    ASSERT_EQ(map.size(), 200u);
    for (int i = 0; i < 200; ++i) ASSERT_EQ(map.find(key_of(i))->second, i);

    Read copy = conver<Read>(map);
    ASSERT_EQ(copy.size(), 200u);
    ASSERT_EQ(conver<Flat>(copy), conver<Flat>(map));

    Hash hm;
    hm.insert("a", 1);
    hm.insert("b", 2);
    ASSERT_EQ(conver<Flat>(conver<Read>(hm)), conver<Flat>(hm));
}

TEST(gt_amap, ReadStdConversion) {
    std::unordered_map<std::string, int> src{{"a", 1}, {"b", 2}, {"c", 3}};
    Read map = conver<Read>(src);
    ASSERT_EQ(conver<Flat>(map), src);
    ASSERT_EQ(map.size(), 3u);

    Read moved_in = conver<Read>(std::unordered_map<std::string, int>(src));
    ASSERT_EQ(conver<Flat>(moved_in), src);

    std::unordered_map<std::string, int> back = conver<Flat>(std::move(map));
    ASSERT_EQ(back, src);
    ASSERT_TRUE(map.empty());
}

TEST(gt_amap, ReadPeek) {
    for (int n = 1; n <= 64; ++n) {
        Read map;
        for (int i = 0; i < n; ++i) map.insert(key_of(i), i);
        const Read& view = map;
        for (int i = 0; i < n; ++i) {
            ASSERT_EQ(*view.peek(key_of(i)), i);
            ASSERT_NE(map.peek(key_of(i)), nullptr);
        }
        ASSERT_EQ(view.peek("absent_" + std::to_string(n)), nullptr);

        int* slot = map.peek(key_of(0));
        ASSERT_NE(slot, nullptr);
        *slot = 1000;
        ASSERT_EQ(map.find(key_of(0))->second, 1000);

        map.erase(key_of(0));
        ASSERT_EQ(view.peek(key_of(0)), nullptr);
    }
}

TEST(gt_amap, ReadValueLookup) {
    Read map;
    ASSERT_EQ(map.value("absent"), 0);
    ASSERT_EQ(map.value("absent", -3), -3);
    map.insert("a", 1);
    ASSERT_EQ(map.value("a"), 1);
    ASSERT_EQ(map.value("a", -3), 1);
}

TEST(gt_amap, ReadRandomAgainstStdUnorderedMap) {
    const int steps = 20000;
    Read map;
    std::unordered_map<std::string, int> ref;
    uint_64 state = 0x9E3779B97F4A7C15ULL;

    for (int step = 0; step < steps; ++step) {
        const uint_64 r = next_rand(state);
        const std::string key = key_of((int) (r % 500));
        switch (r % 7) {
        case 0:
        case 1:
        case 2:
        case 3: {
            const int val = (int) (r >> 32);
            Read::iterator a = map.insert(key, val);
            std::unordered_map<std::string, int>::iterator b = ref.insert_or_assign(key, val).first;
            ASSERT_EQ(a->first, b->first);
            ASSERT_EQ(a->second, b->second);
            break;
        }
        case 4:
            ASSERT_EQ(map.erase(key), ref.erase(key));
            break;
        case 5: {
            Read::iterator a = map.find(key);
            std::unordered_map<std::string, int>::iterator b = ref.find(key);
            ASSERT_EQ(a == map.end(), b == ref.end());
            if (b != ref.end()) ASSERT_EQ(a->second, b->second);
            break;
        }
        default: {
            int& x = map[key];
            int& y = ref[key];
            ASSERT_EQ(x, y);
            ++x;
            ++y;
            break;
        }
        }
        ASSERT_EQ(map.size(), ref.size());
        if (0 == step % 251) ASSERT_EQ(conver<Flat>(map), ref);
    }
    ASSERT_EQ(conver<Flat>(map), ref);
}

TEST(gt_amap, ReadStressChurn) {
    const int pool = 5000;
    const int steps = 150000;
    Read map;
    std::unordered_map<std::string, int> ref;
    uint_64 state = 0xA5A5A5A55A5A5A5AULL;

    for (int step = 0; step < steps; ++step) {
        const uint_64 r = next_rand(state);
        const std::string key = key_of((int) (r % pool));
        switch (r % 12) {
        case 0:
        case 1:
        case 2:
        case 3:
        case 4:
        case 5: {
            const int val = (int) (r >> 32);
            map.insert(key, val);
            ref.insert_or_assign(key, val);
            break;
        }
        case 6:
        case 7:
        case 8:
            ASSERT_EQ(map.erase(key), ref.erase(key));
            break;
        case 9:
        case 10: {
            Read::iterator a = map.find(key);
            std::unordered_map<std::string, int>::iterator b = ref.find(key);
            ASSERT_EQ(a == map.end(), b == ref.end());
            break;
        }
        default:
            ++map[key];
            ++ref[key];
            break;
        }
        if (0 == step % 4099) ASSERT_EQ(map.size(), ref.size());
    }
    ASSERT_EQ(conver<Flat>(map), ref);
}

namespace {
    // The same body must compile and answer the same for every backend: this is the family gate
    template <typename MapT>
    void check_family_contract() {
        typedef typename MapT::key_type key_t;
        typedef typename MapT::mapped_type value_t;
        typedef typename MapT::value_type entry_t;
        typedef typename MapT::iterator iterator_t;

        const key_t ka("alpha");
        const key_t kb("beta");
        const key_t kc("gamma");
        const key_t kd("delta");
        const key_t kx("missing");
        const value_t va(1);
        const value_t vb(2);

        MapT m;
        ASSERT_TRUE(m.empty());
        ASSERT_EQ(size_t(0), m.size());
        ASSERT_TRUE(m.cannot_contain(kx)); // empty: certainly absent
        m.reserve(8);

        m.insert(ka, va);
        ASSERT_EQ(va, m.value(ka));
        ASSERT_FALSE(m.cannot_contain(ka)); // present: never "certainly absent"
        m.insert(ka, vb); // insert overwrites a known key
        ASSERT_EQ(vb, m.value(ka));

        m[kb] = va;
        ASSERT_EQ(va, m.value(kb));

        ASSERT_NE(m.end(), m.find(ka));
        ASSERT_TRUE(m.contains(kb));
        ASSERT_EQ(size_t(1), m.count(kb));
        ASSERT_FALSE(m.contains(kx));

        ASSERT_EQ(nullptr, m.peek(kx));
        value_t* pv = m.peek(kb);
        ASSERT_NE(nullptr, pv);
        *pv = vb;
        ASSERT_EQ(vb, m.value(kb));

        ASSERT_EQ(value_t(), m.value(kx));

        std::pair<iterator_t, bool> r = m.try_emplace(ka, value_t(9));
        ASSERT_FALSE(r.second); // try_emplace keeps a known key untouched
        ASSERT_EQ(vb, r.first->second);
        r = m.try_emplace(kc, value_t(3));
        ASSERT_TRUE(r.second);
        ASSERT_EQ(value_t(3), m.value(kc));

        iterator_t eit = m.emplace(kc, value_t(4));
        ASSERT_EQ(value_t(4), eit->second); // emplace overwrites a known key

        entry_t entry(kd, value_t(5));
        m.insert(entry);
        ASSERT_EQ(value_t(5), m.value(kd));

        size_t visited = 0;
        for (iterator_t it = m.begin(); it != m.end(); ++it) ++visited;
        ASSERT_EQ(m.size(), visited);

        const MapT& cm = m;
        size_t cvisited = 0;
        for (typename MapT::const_iterator it = cm.cbegin(); it != cm.cend(); ++it) ++cvisited;
        ASSERT_EQ(m.size(), cvisited);

        MapT copy(m);
        ASSERT_EQ(m.size(), copy.size());
        MapT swapped;
        swapped.swap(copy);
        ASSERT_EQ(m.size(), swapped.size());
        MapT moved(std::move(swapped));
        ASSERT_EQ(m.size(), moved.size());

        iterator_t del = m.find(ka);
        ASSERT_NE(m.end(), del);
        m.erase(del);
        ASSERT_FALSE(m.contains(ka));
        ASSERT_EQ(size_t(1), m.erase(kb));
        ASSERT_EQ(size_t(0), m.erase(kb));

        ASSERT_EQ(value_t(4), m.take(kc));
        ASSERT_FALSE(m.contains(kc));
        ASSERT_EQ(value_t(), m.take(kc));

        m[kd] = value_t(6);
        ASSERT_EQ(value_t(6), m.value(kd));
        m.clear();
        ASSERT_TRUE(m.empty());
    }

    template <typename MapT>
    void check_reserve() {
        MapT m;
        m.reserve(64);
        for (int i = 0; i < 32; ++i) m.emplace("k" + std::to_string(i), i);
        ASSERT_EQ(size_t(32), m.size());
        for (int i = 0; i < 32; ++i) ASSERT_EQ(i, m.value("k" + std::to_string(i)));
    }

    template <typename MapT, typename BaseT>
    void check_base_round_trip() {
        MapT m;
        m.insert(std::string("x"), 1);
        BaseT out = m.base();
        ASSERT_EQ(1, out.at("x"));

        out["y"] = 2;
        m.base() = std::move(out);
        ASSERT_EQ(2, m.value("y"));
        ASSERT_EQ(1, m.value("x"));
        ASSERT_EQ(size_t(2), m.size());

        BaseT moved = std::move(m.base());
        ASSERT_EQ(size_t(2), moved.size());
        m.clear();
        ASSERT_TRUE(m.empty());
    }

    template <typename MapT>
    void check_initializer_list() {
        MapT m = {{"a", 1}, {"b", 2}};
        ASSERT_EQ(size_t(2), m.size());
        ASSERT_EQ(1, m.value("a"));
        ASSERT_EQ(2, m.value("b"));

        MapT dup = {{"a", 1}, {"a", 2}}; // a later duplicate overwrites the earlier one
        ASSERT_EQ(size_t(1), dup.size());
        ASSERT_EQ(2, dup.value("a"));
    }

    template <typename MapT>
    void check_copy_move_swap() {
        MapT a;
        a.insert(std::string("k"), 3);
        MapT b(a);
        ASSERT_EQ(3, b.value("k"));

        MapT c;
        c.swap(b);
        ASSERT_EQ(3, c.value("k"));
        ASSERT_TRUE(b.empty());

        MapT d(std::move(c));
        ASSERT_EQ(3, d.value("k"));
    }

    template <typename T>
    class has_base {
        template <typename U>
        static auto test(int) -> decltype(std::declval<U&>().base(), std::true_type());
        template <typename U>
        static std::false_type test(...);

    public:
        static const bool value = decltype(test<T>(0))::value;
    };

    // An explicit template argument must not flip base() on an owning adapter
    template <typename T>
    class has_base_knob {
        template <typename U>
        static auto test(int) -> decltype(std::declval<U&>().template base<false>(), std::true_type());
        template <typename U>
        static std::false_type test(...);

    public:
        static const bool value = decltype(test<T>(0))::value;
    };

    template <typename MapT>
    void check_owning_pointer_values() {
        MapT m;

        owned* a = new owned(1);
        m.insert(std::string("a"), a); // lvalue -> clone
        ASSERT_EQ(2, owned::live);
        delete a;
        ASSERT_EQ(1, owned::live);
        ASSERT_EQ(1, m.value("a")->value);

        owned* b = new owned(2);
        m.insert(std::string("a"), b); // overwrite clones b and deletes the old clone
        ASSERT_EQ(2, owned::live);
        delete b;
        ASSERT_EQ(1, owned::live);
        ASSERT_EQ(2, m.value("a")->value);

        owned* adopted = new owned(3);
        m.insert(std::string("b"), static_cast<owned*&&>(adopted)); // rvalue -> adopt, source null
        ASSERT_EQ(2, owned::live);
        ASSERT_EQ(nullptr, adopted);

        m.insert(std::string("c"), static_cast<owned*>(nullptr)); // a null pointer stays null
        ASSERT_EQ(2, owned::live);
        ASSERT_EQ(nullptr, m.value("c"));
        ASSERT_EQ(size_t(1), m.erase("c"));
        ASSERT_EQ(2, owned::live);

        MapT n(m); // copy clones every pointee
        ASSERT_EQ(4, owned::live);

        owned* taken = n.take(std::string("a")); // take hands the pointee over
        ASSERT_EQ(4, owned::live);
        ASSERT_EQ(2, taken->value);
        delete taken;
        ASSERT_EQ(3, owned::live);

        ASSERT_EQ(size_t(1), n.erase("b")); // erase deletes
        ASSERT_EQ(2, owned::live);

        MapT o(std::move(m)); // move transfers without cloning or deleting
        ASSERT_EQ(2, owned::live);
        ASSERT_EQ(2, o.value("a")->value);
        m = MapT();
        ASSERT_EQ(2, owned::live);

        o = MapT();
        ASSERT_EQ(0, owned::live);
    }

    template <typename MapT>
    void check_owning_adoption_and_clear() {
        {
            MapT m;

            owned* adopted = new owned(1);
            m.emplace(std::string("e"), adopted); // emplace adopts
            ASSERT_EQ(1, owned::live);
            ASSERT_EQ(1, m.value("e")->value);

            owned* untouched = new owned(2);
            std::pair<typename MapT::iterator, bool> r = m.try_emplace(std::string("e"), untouched);
            ASSERT_FALSE(r.second); // hit: the argument stays the caller's
            ASSERT_EQ(2, owned::live);
            ASSERT_EQ(2, untouched->value);
            delete untouched;
            ASSERT_EQ(1, owned::live);

            ASSERT_EQ(size_t(1), m.erase(std::string("e")));
            ASSERT_EQ(0, owned::live);

            m.emplace(std::string("a"), new owned(3));
            m.emplace(std::string("b"), new owned(4));
            ASSERT_EQ(2, owned::live);
            m.clear(); // clear deletes every pointee
            ASSERT_EQ(0, owned::live);

            m.emplace(std::string("a"), new owned(5));
            MapT other;
            other.emplace(std::string("b"), new owned(6));
            m = other; // non-empty copy assignment releases the old pointee and clones the source
            ASSERT_EQ(2, owned::live);
            ASSERT_EQ(6, m.value("b")->value);

            MapT scanned;
            scanned.emplace(std::string("x"), new owned(7));
            typename MapT::iterator it = scanned.find(std::string("x"));
            ASSERT_NE(scanned.end(), it);
            scanned.erase(it); // erase(iterator) deletes
            ASSERT_EQ(2, owned::live);
        }
        ASSERT_EQ(0, owned::live);
    }

    template <typename MapT>
    void check_owning_initializer_list_throw() {
        throwing_pointee* a = new throwing_pointee(1);
        throwing_pointee* b = new throwing_pointee(-1);
        bool threw = false;
        try {
            MapT m = {{"a", a}, {"b", b}};
        } catch (int) {
            threw = true;
        }
        ASSERT_TRUE(threw);
        ASSERT_EQ(2, throwing_pointee::live); // the clone of a was released; a and b stay the caller's
        delete a;
        delete b;
        ASSERT_EQ(0, throwing_pointee::live);
    }
}

TEST(gt_amap, FamilyContractAcrossBackends) {
    check_family_contract<Tree>();
    check_family_contract<Hash>();
    check_family_contract<Read>();
    check_family_contract<Ustd>();
    check_family_contract<Smap>();
}

TEST(gt_amap, ReserveOnEveryMap) {
    check_reserve<Tree>();
    check_reserve<Hash>();
    check_reserve<Read>();
    check_reserve<Ustd>();
    check_reserve<Smap>();
}

TEST(gt_amap, AdapterBaseRoundTrip) {
    check_base_round_trip<Ustd, std::unordered_map<std::string, int>>();
    check_base_round_trip<Smap, std::map<std::string, int>>();
}

TEST(gt_amap, InitializerListConstruct) {
    check_initializer_list<Tree>();
    check_initializer_list<Hash>();
    check_initializer_list<Read>();
    check_initializer_list<Ustd>();
    check_initializer_list<Smap>();
}

TEST(gt_amap, HashInitializerListThrowDoesNotLeak) {
    bool threw = false;
    try {
        map_hash<std::string, throwing_copy> m = {{"a", throwing_copy(1)}, {"b", throwing_copy(-1)}};
    } catch (int) {
        threw = true;
    }
    ASSERT_TRUE(threw);
    ASSERT_EQ(0, throwing_copy::live);
}

TEST(gt_amap, AdapterCopyMoveSwap) {
    check_copy_move_swap<Ustd>();
    check_copy_move_swap<Smap>();
}

TEST(gt_amap, AdapterOwningPointers) {
    check_owning_pointer_values<map_ustd<std::string, owned*, true>>();
    check_owning_pointer_values<map_std<std::string, owned*, true>>();
    check_owning_adoption_and_clear<map_ustd<std::string, owned*, true>>();
    check_owning_adoption_and_clear<map_std<std::string, owned*, true>>();
    check_owning_initializer_list_throw<map_ustd<std::string, throwing_pointee*, true>>();
    check_owning_initializer_list_throw<map_std<std::string, throwing_pointee*, true>>();
}

TEST(gt_amap, AdapterBaseOnlyWhenNonOwning) {
    static_assert(has_base<Ustd>::value, "a non-owning adapter offers base()");
    static_assert(has_base<Smap>::value, "a non-owning adapter offers base()");
    static_assert(!has_base<map_ustd<std::string, owned*, true>>::value, "an owning adapter hides base()");
    static_assert(!has_base<map_std<std::string, owned*, true>>::value, "an owning adapter hides base()");
    static_assert(has_base_knob<Ustd>::value, "the knob is not needed on a non-owning adapter");
    static_assert(!has_base_knob<map_ustd<std::string, owned*, true>>::value, "the knob cannot enable base() on an owning adapter");
    static_assert(!has_base_knob<map_std<std::string, owned*, true>>::value, "the knob cannot enable base() on an owning adapter");
}

TEST(gt_amap, AdapterConverRefusesOwning) {
    static_assert(!amap_std_detail::conver_plain<map_ustd<std::string, owned*, true>, Flat>::value, "an owning adapter target is refused");
    static_assert(!amap_std_detail::conver_plain<Ustd, map_ustd<std::string, owned*, true>>::value, "an owning adapter source is refused");
    static_assert(!amap_std_detail::conver_plain<map_std<std::string, owned*, true>, Flat>::value, "an owning adapter target is refused");
    static_assert(!amap_std_detail::conver_plain<Smap, map_std<std::string, owned*, true>>::value, "an owning adapter source is refused");
    static_assert(amap_std_detail::conver_plain<Ustd, Flat>::value, "a plain adapter converts");
}

namespace {
    struct throwing_text {
        static bool armed;
        std::string text;

        throwing_text() = default;
        throwing_text(const char* _s) : text(_s) {}
        throwing_text(const throwing_text& _o) : text(_o.text) {
            if (armed) throw 55;
        }
        throwing_text(throwing_text&& _o) noexcept : text(std::move(_o.text)) {}
        throwing_text& operator=(const throwing_text& _o) {
            text = _o.text;
            return *this;
        }
        throwing_text& operator=(throwing_text&& _o) noexcept {
            text = std::move(_o.text);
            return *this;
        }

        const char* data() const { return text.data(); }
        std::size_t size() const { return text.size(); }
    };
    bool throwing_text::armed = false;

    bool operator==(const throwing_text& _a, const throwing_text& _b) { return _a.text == _b.text; }
    bool operator<(const throwing_text& _a, const throwing_text& _b) { return _a.text < _b.text; }

    template <typename MapT>
    void check_insert_copy_throw() {
        typedef typename MapT::key_type key_t;
        {
            MapT empty; // an empty map stays empty when the first insert throws
            const key_t ka("b");
            owned* p = new owned(7);
            throwing_text::armed = true;
            bool threw = false;
            try {
                empty.insert(ka, p); // the clone is released; p is still the caller's
            } catch (int) {
                threw = true;
            }
            throwing_text::armed = false;
            ASSERT_TRUE(threw);
            ASSERT_TRUE(empty.empty());
            ASSERT_EQ(1, owned::live);
            delete p;
            ASSERT_EQ(0, owned::live);

            empty.insert(ka, new owned(8)); // and the empty map is usable
            ASSERT_EQ(1, owned::live);
            ASSERT_EQ(8, empty.value(ka)->value);
        }
        ASSERT_EQ(0, owned::live);

        {
            MapT m;

            const key_t ka("b");
            const key_t kb("d");
            m.insert(ka, new owned(1));
            m.insert(kb, new owned(2));
            ASSERT_EQ(2, owned::live);

            const key_t kc("c"); // sorts between ka and kb, so the btree shift is exercised
            owned* p = new owned(3);
            throwing_text::armed = true;
            bool threw = false;
            try {
                m.insert(kc, p); // clone p, then the key copy throws
            } catch (int) {
                threw = true;
            }
            throwing_text::armed = false;
            ASSERT_TRUE(threw);
            ASSERT_EQ(3, owned::live); // the clone was released; p is still the caller's
            delete p;
            ASSERT_EQ(2, owned::live);

            ASSERT_EQ(size_t(2), m.size()); // the map is unchanged
            owned* va = m.value(ka);
            ASSERT_NE(nullptr, va);
            ASSERT_EQ(1, va->value);
            owned* vb = m.value(kb);
            ASSERT_NE(nullptr, vb);
            ASSERT_EQ(2, vb->value);

            owned* q = new owned(5);
            const typename MapT::value_type entry(kc, q);
            throwing_text::armed = true;
            bool threw_entry = false;
            try {
                m.insert(entry); // the entry form clones q, then the key copy throws
            } catch (int) {
                threw_entry = true;
            }
            throwing_text::armed = false;
            ASSERT_TRUE(threw_entry);
            ASSERT_EQ(3, owned::live); // the clone was released; q is still the caller's
            delete q;
            ASSERT_EQ(2, owned::live);
            ASSERT_EQ(size_t(2), m.size());

            m.insert(kc, new owned(4)); // and still works
            ASSERT_EQ(3, owned::live);
            ASSERT_EQ(4, m.value(kc)->value);
        }
        ASSERT_EQ(0, owned::live);
    }
}

namespace std {
    template <>
    struct hash<throwing_text> {
        size_t operator()(const throwing_text& _v) const { return hash<std::string>()(_v.text); }
    };
}

TEST(gt_amap, InsertCopyThrowKeepsMapIntact) {
    check_insert_copy_throw<map_btree<throwing_text, owned*, true>>();
    check_insert_copy_throw<map_hash<throwing_text, owned*, true>>();
    check_insert_copy_throw<map_read<throwing_text, owned*, true>>();
    check_insert_copy_throw<map_std<throwing_text, owned*, true>>();
    check_insert_copy_throw<map_ustd<throwing_text, owned*, true>>();
}

namespace {
    size_t allocations_until_failure = SIZE_MAX; // SIZE_MAX disarms; 0 fails the next allocation, a positive count lets that many through

    void* test_allocate(std::size_t _n) {
        if (0 == allocations_until_failure) {
            allocations_until_failure = SIZE_MAX;
            throw std::bad_alloc();
        }
        if (SIZE_MAX != allocations_until_failure) --allocations_until_failure;
        void* p = std::malloc(_n ? _n : 1);
        if (!p) throw std::bad_alloc();
        return p;
    }
}

// Inject allocation failures to reach the split paths; the scalar new/delete family goes through malloc/free,
// so a nothrow new and its delete stay a matched pair under a sanitizer
void* operator new(std::size_t _n) { return test_allocate(_n); }
void* operator new[](std::size_t _n) { return test_allocate(_n); }
void* operator new(std::size_t _n, const std::nothrow_t&) noexcept {
    try {
        return test_allocate(_n);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t _n, const std::nothrow_t&) noexcept {
    try {
        return test_allocate(_n);
    } catch (...) {
        return nullptr;
    }
}
void operator delete(void* _p) noexcept { std::free(_p); }
void operator delete[](void* _p) noexcept { std::free(_p); }
void operator delete(void* _p, std::size_t) noexcept { std::free(_p); }
void operator delete[](void* _p, std::size_t) noexcept { std::free(_p); }
void operator delete(void* _p, const std::nothrow_t&) noexcept { std::free(_p); }
void operator delete[](void* _p, const std::nothrow_t&) noexcept { std::free(_p); }

TEST(gt_amap, BtreeSplitAllocFailureKeepsMapIntact) {
    map_btree<uint_64, uint_64> m;
    for (uint_64 k = 0; k < 30; ++k) m.insert(k, k);

    bool threw = false;
    uint_64 failed_key = 0;
    for (uint_64 k = 30; k < 400 && !threw; ++k) {
        allocations_until_failure = 0; // the reservation's first node fails
        try {
            m.insert(k, k);
        } catch (const std::bad_alloc&) {
            threw = true;
            failed_key = k;
        }
        allocations_until_failure = SIZE_MAX;
    }
    ASSERT_TRUE(threw); // a split could not reserve its nodes
    ASSERT_EQ(size_t(failed_key), m.size()); // the tree is intact, not cleared
    ASSERT_FALSE(m.contains(failed_key));
    for (uint_64 k = 0; k < failed_key; ++k) ASSERT_EQ(k, m.value(k));

    m.insert(failed_key, failed_key); // the retry succeeds
    ASSERT_EQ(uint_64(failed_key), m.value(failed_key));
    ASSERT_EQ(size_t(failed_key) + 1, m.size());
}

TEST(gt_amap, BtreeRootSplitReservationFailureKeepsMapIntact) {
    bool threw = false;
    for (uint_64 k = 1; k < 64 && !threw; ++k) {
        map_btree<uint_64, uint_64> m;
        for (uint_64 j = 0; j < k; ++j) m.insert(j, j); // k <= CAPACITY keeps the root a single leaf

        allocations_until_failure = 1; // the right sibling gets through, the fresh root fails
        try {
            m.insert(k, k);
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        allocations_until_failure = SIZE_MAX;

        if (threw) {
            ASSERT_EQ(size_t(k), m.size()); // the partial reservation was released, every entry survives
            ASSERT_FALSE(m.contains(k));
            m.insert(k, k);
            ASSERT_EQ(size_t(k) + 1, m.size());
        }
    }
    ASSERT_TRUE(threw); // the root leaf overflowed once it stood at CAPACITY
}

TEST(gt_amap, BtreePartialReservationFailureKeepsMapIntact) {
    map_btree<std::string, uint_64> m;
    for (uint_64 k = 0; k < 20; ++k) m.insert(std::string(64, 'k') + std::to_string(k), k);

    bool threw = false;
    std::string failed_key;
    size_t size_before = 0;
    for (uint_64 k = 20; k < 600 && !threw; ++k) {
        std::string key = std::string(64, 'k') + std::to_string(k);
        size_before = m.size();
        allocations_until_failure = 1; // one reserved node gets through, then the next allocation fails
        try {
            m.insert(key, k);
        } catch (const std::bad_alloc&) {
            threw = true;
            failed_key = key;
        }
        allocations_until_failure = SIZE_MAX;
    }
    ASSERT_TRUE(threw);
    ASSERT_EQ(size_before, m.size()); // every entry survives
    ASSERT_FALSE(m.contains(failed_key));

    m.insert(failed_key, uint_64(999)); // and the retry succeeds
    ASSERT_EQ(uint_64(999), m.value(failed_key));
    ASSERT_EQ(size_before + 1, m.size());
}
