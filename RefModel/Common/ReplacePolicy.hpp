// ReplacePolicy.hpp -- 可插拔替换策略（DCache/ICache 共用，按参数实例化）
#pragma once
#include "CacheTypes.hpp"
#include <algorithm>
#include <array>
#include <deque>
#include <vector>

namespace cache {

// =============================================================
// 可插拔替换策略（文档 §10.1 - §10.5）
//
// 策略以模板参数形式注入顶层（DCacheTopT<Policy> 等），采用 duck typing、
// 无虚函数，编译期即可选定算法。
//
// 策略需要实现下面四个成员（Policy Concept）：
//
//   void reset();
//   int  getVictim(int set, const Flags& valid, const Flags& locked) const;
// Flags 按 way 索引，既可使用 DPI 的固定数组，也可使用模型的动态数组。
//   void onHit (int set, int way);
//   void onFill(int set, int way);
//
// getVictim 的契约（§10.4，所有策略共用）：
//   1) 优先返回 "valid=0 且未锁" 的路（低下标优先）；
//   2) 否则在本策略自身的偏好顺序中，先剔除被 Way Lock 锁定的路，
//      再取剩余顺序中最靠前的一路；
//   3) 若全部路都被锁定 -> 返回 -1（本请求不可接收）。
// =============================================================

namespace policy_detail {

// §10.4 第 1 步：优先 "valid=0 且未锁"，低下标优先。
template <typename Flags>
inline int lowestFreeWay(const Flags& valid, const Flags& locked) {
    for (int w = 0; w < static_cast<int>(valid.size()); ++w)
        if (!valid[w] && !locked[w]) return w;
    return -1;
}

} // namespace policy_detail

// -------------------------------------------------------------
// 顺序队列基类：每个 set 一个 way 顺序队列，队首为最老
// -------------------------------------------------------------
template <int NumSets, int NumWays>
class OrderedPolicyBaseT {
public:
    OrderedPolicyBaseT() : order_(NumSets), ways_(NumWays) { reset(); }

    explicit OrderedPolicyBaseT(Geometry geometry)
        : order_(geometry.sets), ways_(geometry.ways) {
        reset();
    }

    void reset() {
        for (auto& order : order_) {
            order.clear();
            for (int w = 0; w < ways_; ++w)
                order.push_back(w);
        }
    }

protected:

    template <typename Flags>
    int orderedCandidate(int set,
                         const Flags& valid,
                         const Flags& locked) const {
        for (int w : order_[set])
            if (valid[w] && !locked[w]) return w;
        return -1;
    }

    void touch(int set, int way) {
        auto& q = order_[set];
        for (auto it = q.begin(); it != q.end(); ++it) {
            if (*it == way) {
                q.erase(it);
                break;
            }
        }
        q.push_back(way);
    }

    std::vector<std::deque<int>> order_;
    int ways_;
};

// -------------------------------------------------------------
// FIFO：命中不改变顺序，填充时把该路移到队尾
// -------------------------------------------------------------
template <int NumSets, int NumWays>
class FifoPolicyT : public OrderedPolicyBaseT<NumSets, NumWays> {
public:
    using OrderedPolicyBaseT<NumSets, NumWays>::OrderedPolicyBaseT;

    template <typename Flags>
    int getVictim(int set,
                  const Flags& valid,
                  const Flags& locked) const {
        const int free = policy_detail::lowestFreeWay(valid, locked);
        if (free >= 0) return free;
        return this->orderedCandidate(set, valid, locked);
    }

    void onHit(int /*set*/, int /*way*/) {}

    void onFill(int set, int way) { this->touch(set, way); }

    static const char* name() { return "FIFO"; }
};

// -------------------------------------------------------------
// LRU：命中与填充都把该路移到队尾（队首 = 最久未使用）
// -------------------------------------------------------------
template <int NumSets, int NumWays>
class LruPolicyT : public OrderedPolicyBaseT<NumSets, NumWays> {
public:
    using OrderedPolicyBaseT<NumSets, NumWays>::OrderedPolicyBaseT;

    template <typename Flags>
    int getVictim(int set,
                  const Flags& valid,
                  const Flags& locked) const {
        const int free = policy_detail::lowestFreeWay(valid, locked);
        if (free >= 0) return free;
        return this->orderedCandidate(set, valid, locked);
    }

    void onHit(int set, int way) { this->touch(set, way); }

    void onFill(int set, int way) { this->touch(set, way); }

    static const char* name() { return "LRU"; }
};

// -------------------------------------------------------------
// Tree-PLRU：每 set 一棵完全二叉树，内部节点 1..N-1（堆式编号）
// -------------------------------------------------------------
template <int NumSets, int NumWays>
class PlruPolicyT {
public:
    PlruPolicyT() : bits_(NumSets, WayFlags(NumWays - 1)), ways_(NumWays) {}

    explicit PlruPolicyT(Geometry geometry)
        : bits_(geometry.sets, WayFlags(geometry.ways - 1)), ways_(geometry.ways) {}

    void reset() {
        for (auto& bits : bits_)
            std::fill(bits.begin(), bits.end(), 0);
    }

    template <typename Flags>
    int getVictim(int set,
                  const Flags& valid,
                  const Flags& locked) const {
        const int free = policy_detail::lowestFreeWay(valid, locked);
        if (free >= 0) return free;
        return pick(set, locked, 1);
    }

    void onHit(int set, int way) { access(set, way); }

    void onFill(int set, int way) { access(set, way); }

    static const char* name() { return "PLRU"; }

private:
    template <typename Flags>
    bool subtreeHasUnlocked(const Flags& locked,
                            int node) const {
        if (node >= ways_) return !locked[node - ways_];
        return subtreeHasUnlocked(locked, 2 * node) ||
               subtreeHasUnlocked(locked, 2 * node + 1);
    }

    template <typename Flags>
    int pick(int set, const Flags& locked, int node) const {
        if (node >= ways_)
            return locked[node - ways_] ? -1 : node - ways_;

        const bool goRight = bits_[set][node - 1];
        const int  left     = 2 * node;
        const int  right    = 2 * node + 1;
        const int  first    = goRight ? right : left;
        const int  second   = goRight ? left  : right;

        if (subtreeHasUnlocked(locked, first))
            return pick(set, locked, first);
        return pick(set, locked, second);
    }

    void access(int set, int way) {
        int node = ways_ + way;
        while (node > 1) {
            const int parent = node / 2;
            bits_[set][parent - 1] = (node % 2 == 0);
            node = parent;
        }
    }

    std::vector<WayFlags> bits_;
    int ways_;
};

} // namespace cache
