// WriteBackBufferShared.hpp
#pragma once
#include "DCacheParams.hpp"
#include <array>
#include <cassert>
#include <cstdint>
#include <iomanip>
#include <iostream>

namespace dcache {

// =============================================================
// WriteBackBufferShared：数据槽池 + 写回地址跟踪表
//
// 原 WriteBackBuffer 每个槽同时保存 addr + 512b line，并一直占用到
// memWriteResp。这里按生命周期拆开：
//   - DataSlot：只保存待发往内存的整行数据，send 握手后立刻释放；
//   - Track   ：保存写回地址、状态和写 ID，从 reserve 一直活到写响应；
// 数据槽数和 Track 数分别由 WBB_DATA_SLOTS / WBB_TRACK_ENTRIES 配置，
// 参考配置 4 个数据槽配合最多 16 个 Track 在途。
//
// 与原模型相同的接口和语义：
//   reserve(addr) -> 返回给上游的 slot 仍是数据槽号（供下一拍 push 使用）
//   push 写入对应数据槽；同地址查询覆盖整个 Track 表（reserved/loaded/issued）
//   写请求 ID = Track 项下标（4 位），memWriteResp 按该 ID 释放 Track 项
//   同地址未完成前仍反压，不会提前释放地址记录。
// =============================================================

#ifndef DCACHE_WBB_ASSERT
#  if defined(NDEBUG)
#    define DCACHE_WBB_ASSERT(x) ((void)0)
#  else
#    define DCACHE_WBB_ASSERT(x) assert(x)
#  endif
#endif

class WriteBackBufferShared {
public:
    static constexpr int DATA_SLOTS = WBB_DATA_SLOTS;          // 大而少：整行数据
    static constexpr int TRACK_ENTRIES = WBB_TRACK_ENTRIES;    // 小而多：写回上下文
    static constexpr int TRACK_ID_WIDTH = WBB_TRACK_ID_WIDTH;
    static_assert(DATA_SLOTS >= 1 && (DATA_SLOTS & (DATA_SLOTS - 1)) == 0,
                  "DATA_SLOTS must be a positive power of two");
    static_assert(TRACK_ENTRIES >= 1 && (TRACK_ENTRIES & (TRACK_ENTRIES - 1)) == 0,
                  "TRACK_ENTRIES must be a positive power of two");
    static_assert(TRACK_ENTRIES <= NUM_BUS_OUTSTANDING,
                  "TRACK_ENTRIES must not exceed NUM_BUS_OUTSTANDING");
    static_assert(TRACK_ID_WIDTH <= BUS_ID_WIDTH,
                  "TRACK_ENTRIES must fit in bus write ID width");

    struct RsvReq {
        bool en   = false;
        Addr addr = 0;
    };
    struct RsvResp {
        bool ok   = false;
        int  slot = -1;   // 数据槽号（供后续 push 使用）
    };
    struct PushReq {
        bool en   = false;
        int  slot = 0;    // 数据槽号
        Line line{};
    };
    struct MemWrReq {
        bool  en   = false;
        Addr  addr = 0;
        Line  data{};
        BusId id   = 0;   // Track 项下标
    };
    struct MemWrResp {
        bool  en = false;
        BusId id = 0;     // Track 项下标
    };

    struct DataSlot {
        bool  reserved = false; // 已被某个 Track 预留，等待 push
        bool  loaded   = false; // 已装载整行数据，等待/正在 send
        int   track    = -1;    // 所属 Track
        Line  data{};
    };

    struct Track {
        bool  occupied = false; // 含 reserved / loaded / issued
        bool  reserved = false; // 已预留，等待 push
        bool  loaded   = false; // 数据已装入 DataSlot
        bool  issued   = false; // send 已完成，等待 memWriteResp
        Addr  addr     = 0;
        int   dataSlot = -1;    // 数据尚未发出时有效；send 后释放置 -1
    };

    RsvReq    rsv_req;
    PushReq   push_req;
    bool      mem_wr_ready = false;
    MemWrResp mem_wr_resp;

    WriteBackBufferShared() { reset(); }

    void reset() {
        for (auto& d : dataSlots_) d = DataSlot{};
        for (auto& t : tracks_) t = Track{};
        rrPtr_ = 0;
        sendHold_ = false;
        sendHoldTrack_ = 0;
        rsv_req = RsvReq{};
        push_req = PushReq{};
        mem_wr_ready = false;
        mem_wr_resp = MemWrResp{};
    }

    // ========== 组合查询 ==========
    int freeDataSlot() const {
        for (int i = 0; i < DATA_SLOTS; ++i)
            if (!dataSlots_[i].reserved && !dataSlots_[i].loaded &&
                dataSlots_[i].track < 0)
                return i;
        return -1;
    }

    int freeTrack() const {
        for (int i = 0; i < TRACK_ENTRIES; ++i)
            if (!tracks_[i].occupied) return i;
        return -1;
    }

    // reserve() 是纯组合探测，ok 需要同时有空数据槽和空 Track。
    RsvResp reserve() const {
        const int d = freeDataSlot();
        const int t = freeTrack();
        const bool ok = (d >= 0 && t >= 0);
        return RsvResp{ ok, ok ? d : -1 };
    }

    RsvResp reserve(bool en) const {
        if (!en) return RsvResp{};
        return reserve();
    }

    bool reserveOk() const { return reserve().ok; }
    int  reserveSlot() const { return reserve().slot; }

    bool full() const { return !reserveOk(); }

    // 同地址查询覆盖所有 occupied Track（reserved/loaded/issued），
    // 已 send 等写响应的地址仍继续命中。
    bool hasSameAddr(Addr a) const {
        for (int i = 0; i < TRACK_ENTRIES; ++i)
            if (tracks_[i].occupied && tracks_[i].addr == a) return true;
        return false;
    }

    MemWrReq sendReq() const {
        MemWrReq r;
        if (sendHold_) {
            const Track& tr = tracks_[sendHoldTrack_];
            r.en   = true;
            r.id   = static_cast<BusId>(sendHoldTrack_);
            r.addr = tr.addr;
            r.data = dataSlots_[tr.dataSlot].data;
            return r;
        }
        for (int k = 0; k < TRACK_ENTRIES; ++k) {
            const int i = (rrPtr_ + k) % TRACK_ENTRIES;
            const Track& tr = tracks_[i];
            if (tr.occupied && tr.loaded && !tr.issued && tr.dataSlot >= 0) {
                r.en   = true;
                r.id   = static_cast<BusId>(i);
                r.addr = tr.addr;
                r.data = dataSlots_[tr.dataSlot].data;
                break;
            }
        }
        return r;
    }

    int occupiedCount() const {
        int n = 0;
        for (int i = 0; i < TRACK_ENTRIES; ++i)
            if (tracks_[i].occupied) ++n;
        return n;
    }

    // ========== 一拍 ==========
    void tick() {
        const RsvResp rsv = reserve(rsv_req.en);
        const bool rOk = rsv.ok;
        const int rDataSlot = rsv.slot;
        const int rTrack = freeTrack();

        const MemWrReq sReq = sendReq();
        const bool sFire = sReq.en && mem_wr_ready;
        const int sTrack = sFire ? static_cast<int>(sReq.id) : -1;

        // (a) 写响应释放 Track（按 Track ID）
        if (mem_wr_resp.en) {
            const int t = static_cast<int>(
                mem_wr_resp.id & ((1u << TRACK_ID_WIDTH) - 1u));
            if (0 <= t && t < TRACK_ENTRIES && tracks_[t].occupied) {
                DCACHE_WBB_ASSERT(tracks_[t].issued);
                tracks_[t] = Track{};
            }
        }

        // (b) send 握手：Track 置 issued，数据槽立即释放给下一笔写回
        if (sFire) {
            sendHold_ = false;
            DCACHE_WBB_ASSERT(0 <= sTrack && sTrack < TRACK_ENTRIES);
            Track& tr = tracks_[sTrack];
            DCACHE_WBB_ASSERT(tr.occupied && tr.loaded && !tr.issued &&
                              tr.dataSlot >= 0);
            const int d = tr.dataSlot;
            DCACHE_WBB_ASSERT(dataSlots_[d].loaded && dataSlots_[d].track == sTrack);
            tr.issued = true;
            tr.dataSlot = -1;
            dataSlots_[d] = DataSlot{};
            rrPtr_ = (sTrack + 1) % TRACK_ENTRIES;
        } else if (sReq.en) {
            sendHold_ = true;
            sendHoldTrack_ = static_cast<int>(sReq.id);
        }

        // (c) push 把整行数据装入先前预留的数据槽，并标记对应 Track loaded
        if (push_req.en) {
            DCACHE_WBB_ASSERT(0 <= push_req.slot && push_req.slot < DATA_SLOTS);
            const int d = push_req.slot;
            DataSlot& ds = dataSlots_[d];
            DCACHE_WBB_ASSERT(ds.reserved && !ds.loaded && ds.track >= 0);
            const int t = ds.track;
            DCACHE_WBB_ASSERT(0 <= t && t < TRACK_ENTRIES &&
                              tracks_[t].occupied && tracks_[t].reserved);
            ds.data = push_req.line;
            ds.reserved = false;
            ds.loaded = true;
            tracks_[t].reserved = false;
            tracks_[t].loaded = true;
        }

        // (d) reserve：同时分配 DataSlot 与 Track（只用沿前空闲资源）
        if (rsv_req.en) {
            DCACHE_WBB_ASSERT(rsv_req.addr == toBlockAddr(rsv_req.addr));
        }
        if (rOk) {
            DCACHE_WBB_ASSERT(rTrack >= 0 && rDataSlot >= 0);
            Track& tr = tracks_[rTrack];
            DataSlot& ds = dataSlots_[rDataSlot];
            DCACHE_WBB_ASSERT(!tr.occupied && !ds.reserved && !ds.loaded &&
                              ds.track < 0);
            tr = Track{};
            tr.occupied = true;
            tr.reserved = true;
            tr.addr = rsv_req.addr;
            tr.dataSlot = rDataSlot;
            ds = DataSlot{};
            ds.reserved = true;
            ds.track = rTrack;
        }

        DCACHE_WBB_ASSERT(checkInvariants());
    }

    // ========== 不变量 ==========
    bool checkInvariants(std::ostream* err = nullptr) const {
        bool ok = true;
        auto fail = [&](const char* m, int i) {
            ok = false;
            if (err) *err << "[WBBShared invariant] track" << i << ": " << m << "\n";
        };

        for (int t = 0; t < TRACK_ENTRIES; ++t) {
            const Track& tr = tracks_[t];
            if (!tr.occupied) {
                if (tr.reserved || tr.loaded || tr.issued || tr.dataSlot != -1)
                    fail("invalid track non-empty state", t);
                continue;
            }
            if (tr.reserved && tr.loaded) fail("reserved && loaded", t);
            if (tr.issued && tr.dataSlot != -1) fail("issued still owns data slot", t);
            if (!tr.issued && tr.dataSlot < 0) fail("not issued without data slot", t);
            if (tr.dataSlot >= 0) {
                if (tr.dataSlot >= DATA_SLOTS) {
                    fail("dataSlot out of range", t);
                } else {
                    const DataSlot& ds = dataSlots_[tr.dataSlot];
                    if (ds.track != t) fail("data slot owner mismatch", t);
                    if (tr.reserved && !(ds.reserved && !ds.loaded))
                        fail("reserved track/slot state mismatch", t);
                    if (tr.loaded && !tr.issued && !(ds.loaded && !ds.reserved))
                        fail("loaded track/slot state mismatch", t);
                }
            }
            for (int j = t + 1; j < TRACK_ENTRIES; ++j)
                if (tracks_[j].occupied && tracks_[j].addr == tr.addr)
                    fail("duplicate addr", t);
        }

        for (int d = 0; d < DATA_SLOTS; ++d) {
            const DataSlot& ds = dataSlots_[d];
            if (!ds.reserved && !ds.loaded) {
                if (ds.track != -1) {
                    ok = false;
                    if (err) *err << "[WBBShared invariant] dataSlot" << d
                                  << ": free slot has owner\n";
                }
                continue;
            }
            if (ds.track < 0 || ds.track >= TRACK_ENTRIES) {
                ok = false;
                if (err) *err << "[WBBShared invariant] dataSlot" << d
                              << ": occupied without valid track\n";
                continue;
            }
            const Track& tr = tracks_[ds.track];
            if (!tr.occupied || tr.issued || tr.dataSlot != d) {
                ok = false;
                if (err) *err << "[WBBShared invariant] dataSlot" << d
                              << ": track ownership mismatch\n";
            }
        }
        return ok;
    }

    // ========== 观测 / 调试 ==========
    const Track&    track(int i) const { return tracks_[i]; }
    const DataSlot& dataSlot(int i) const { return dataSlots_[i]; }

    // 兼容原 WBB 测试中按槽位读状态的接口（按 Track 表解释）。
    bool getValid(int i) const {
        return i >= 0 && i < TRACK_ENTRIES && tracks_[i].occupied && !tracks_[i].reserved;
    }
    bool getReserved(int i) const {
        return i >= 0 && i < TRACK_ENTRIES && tracks_[i].reserved;
    }
    bool getIssued(int i) const {
        return i >= 0 && i < TRACK_ENTRIES && tracks_[i].issued;
    }
    Addr getAddr(int i) const { return tracks_[i].addr; }
    Word getWord(int dataSlotIndex, int o) const {
        return dataSlots_[dataSlotIndex].data[o];
    }

    void dump(std::ostream& os = std::cout) const {
        os << "=== WriteBackBufferShared dump ===\n";
        for (int t = 0; t < TRACK_ENTRIES; ++t) {
            const Track& tr = tracks_[t];
            if (!tr.occupied) continue;
            os << " track" << t << " : "
               << (tr.issued ? "ISSUED" : (tr.loaded ? "LOADED" : "RESERVED"))
               << " addr=0x" << std::hex << tr.addr << std::dec
               << " dataSlot=" << tr.dataSlot << "\n";
        }
        for (int d = 0; d < DATA_SLOTS; ++d) {
            const DataSlot& ds = dataSlots_[d];
            os << " dataSlot" << d << " : "
               << (ds.reserved ? "RESERVED" : (ds.loaded ? "LOADED" : "FREE"))
               << " track=" << ds.track << "\n";
        }
    }

private:
    std::array<DataSlot, DATA_SLOTS> dataSlots_{};
    std::array<Track, TRACK_ENTRIES> tracks_{};
    int  rrPtr_ = 0;
    bool sendHold_ = false;
    int  sendHoldTrack_ = 0;
};

} // namespace dcache
