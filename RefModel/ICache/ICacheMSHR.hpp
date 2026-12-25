// ICacheMSHR.hpp -- ICache 只读未命中状态保持寄存器（固定 Entry/Slot，非共享池）
#pragma once
#include "ICacheParams.hpp"
#include <array>
#include <cassert>
#include <cstdint>
#include <iomanip>
#include <iostream>

namespace icache {

// =============================================================
// Layer 1 : ICacheMSHR（固定 4 Entry × 4 Slot，只读整行取指）
//
// 对应 ICache 架构设计文档第 7 章。
//
// 每个 Slot 只有一个 CPU 响应 ID；所有请求都是 64B 整行请求，
// 因此没有 wordOff、isWrite、wData、wMask 和 WBB 字段。
//
// 时序约定与 DCacheMSHR 相同：
//   - 每拍布置 *_req，读取组合输出；
//   - tick() 推进时钟沿；
//   - sendReq()/fillReq()/replayReq() 在 tick 之前调用。
// =============================================================

#ifndef ICACHE_MSHR_ASSERT
#  if defined(NDEBUG)
#    define ICACHE_MSHR_ASSERT(x) ((void)0)
#  else
#    define ICACHE_MSHR_ASSERT(x) assert(x)
#  endif
#endif

class ICacheMSHR {
public:
    enum class State { IDLE, SEND, MISS_WAIT, FILL };

    // ---------- Slot（§7.2） ----------
    struct Slot {
        bool  valid  = false;
        CpuId respID = 0;   // 返回 CPU 时使用的请求 ID
    };

    // ---------- Entry（§7.2） ----------
    struct Entry {
        bool   valid      = false;
        Tag    tag        = 0;
        int    index      = 0;
        int    allocWay   = 0;
        Line   fillData{};
        std::array<Slot, MSHR_MAX_PENDING> slots{};
        State  state      = State::IDLE;
        int    replayCnt  = 0;
        int    validCnt   = 0;
        bool   fillDone   = false;
    };

    // ---------- 上游：分配（Stage2 权威提交） ----------
    struct AllocReq {
        bool  en       = false;
        Tag   tag      = 0;
        int   index    = 0;
        int   allocWay = 0;
        CpuId respID   = 0;
    };

    // ---------- 上游：合并（Stage2 权威提交） ----------
    struct MergeReq {
        bool  en     = false;
        int   entry  = -1;
        CpuId respID = 0;
    };

    // ---------- 下游：内存读请求 ----------
    struct MemRdReq {
        bool  en    = false;
        Addr  addr  = 0;
        BusId id    = 0;
        int   entry = -1;
    };

    // ---------- 下游：内存读响应 ----------
    struct MemRdResp {
        bool  en   = false;
        BusId id   = 0;
        Line  line{};
    };

    // ---------- 下游：填充写 Cache（W2） ----------
    struct FillReq {
        bool  en    = false;
        int   entry = -1;
        int   index = 0;
        int   way   = 0;
        Tag   tag   = 0;
        Line  line{};
    };

    // ---------- 下游：重放完整 64B 行 ----------
    struct ReplayReq {
        bool  en     = false;
        int   entry  = -1;
        int   slot   = -1;
        Line  rData{};
        CpuId respID = 0;
    };

    // ---------- 匹配查询（Stage2 用锁存的行地址判断是否可以合并） ----------
    struct MatchInfo {
        bool  hit       = false;
        int   entry     = -1;
        State state     = State::IDLE;
        bool  mergeable = false;
        bool  slotFree  = false;
        int   freeSlot  = -1;
    };

    // ---------- 端口输入 ----------
    AllocReq   alloc_req;
    MergeReq   merge_req;
    MemRdResp  mem_rd_resp;
    bool       mem_rd_ready = false;
    bool       replay_ready = false;
    bool       fill_ready   = true;

    explicit ICacheMSHR(cache::Geometry geometry = DEFAULT_GEOMETRY)
        : geometry_(geometry) {
        reset();
    }

    void reset() {
        for (auto& e : entries_) e = Entry{};
        sendHoldValid_   = false;
        sendHoldEntry_   = -1;
        sendPresented_   = false;
        fillPresented_   = false;
        fillHoldValid_   = false;
        fillHoldEntry_   = -1;
        replayPtr_       = 0;
        replayHoldValid_ = false;
        replayHoldEntry_ = -1;
        alloc_req        = AllocReq{};
        merge_req        = MergeReq{};
        mem_rd_resp      = MemRdResp{};
        mem_rd_ready     = false;
        replay_ready     = false;
        fill_ready       = true;
    }

    // ========== 组合查询（tick 之前读取；纯函数） ==========
    MatchInfo match(Tag t, int idx) const {
        MatchInfo m;
        for (int i = 0; i < MSHR_ENTRIES; ++i) {
            const Entry& e = entries_[i];
            if (e.valid && e.tag == t && e.index == idx) {
                m.hit       = true;
                m.entry     = i;
                m.state     = e.state;
                // 只读取指在 SEND、MISS_WAIT 和 FILL（含重放）均可追加，容量由 slotFree 表示。
                m.mergeable = e.state != State::IDLE;
                m.freeSlot  = (e.validCnt < MSHR_MAX_PENDING) ? e.validCnt : -1;
                m.slotFree  = (m.freeSlot >= 0);
                break;
            }
        }
        return m;
    }

    bool hasFree() const { return freeEntry() >= 0; }
    bool full()    const { return freeEntry() < 0; }

    // 非共享基线每个 Entry 自带一份 fillData，因此内存读响应恒可接收；
    // 保留与共享池版本一致的 valid/ready 接口语义。
    bool memReadRespReady() const { return true; }

    int validEntries() const {
        int n = 0;
        for (int i = 0; i < MSHR_ENTRIES; ++i)
            if (entries_[i].valid) ++n;
        return n;
    }

    int validSlots() const {
        int n = 0;
        for (int i = 0; i < MSHR_ENTRIES; ++i) {
            if (!entries_[i].valid) continue;
            for (int k = 0; k < MSHR_MAX_PENDING; ++k)
                if (entries_[i].slots[k].valid) ++n;
        }
        return n;
    }

    // ========== 组合输出（tick 之前读取） ==========
    MemRdReq sendReq() {
        sendPresented_ = true;
        if (!sendHoldValid_) {
            const int sel = pickSend();
            if (sel >= 0) {
                sendHoldEntry_ = sel;
                sendHoldValid_ = true;
            }
        }
        MemRdReq r;
        if (sendHoldValid_) {
            const Entry& e = entries_[sendHoldEntry_];
            r.en    = true;
            r.entry = sendHoldEntry_;
            r.id    = static_cast<BusId>(sendHoldEntry_);
            r.addr  = geometry_.blockAddr(e.tag, e.index);
        }
        return r;
    }

    FillReq fillReq() {
        fillPresented_ = true;
        FillReq r;
        const int i = pickFill();
        if (i >= 0) {
            const Entry& e = entries_[i];
            r.en    = true;
            r.entry = i;
            r.index = e.index;
            r.way   = e.allocWay;
            r.tag   = e.tag;
            r.line  = e.fillData;
        }
        return r;
    }

    ReplayReq replayReq() const {
        ReplayReq r;
        const int i = pickReplay();
        if (i >= 0) {
            const Entry& e = entries_[i];
            const Slot&  s = e.slots[e.replayCnt];
            r.en     = true;
            r.entry  = i;
            r.slot   = e.replayCnt;
            r.rData  = e.fillData;
            r.respID = s.respID;
        }
        return r;
    }

    // ========== 一拍 ==========
    void tick() {
        const int  fillSel    = pickFill();
        const bool fillFire   = fillPresented_ && (fillSel >= 0) && fill_ready;
        const int  replaySel  = pickReplay();
        const bool replayFire = (replaySel >= 0) && replay_ready;
        const bool sendFire   = sendPresented_ && sendHoldValid_ && mem_rd_ready;
        const int  sendSel    = sendHoldEntry_;
        const int  allocSel   = freeEntry();

        ICACHE_MSHR_ASSERT(!(alloc_req.en && merge_req.en));

        // (a) 内存读响应握手：MISS_WAIT -> FILL（基线 ready 恒为 1）
        if (mem_rd_resp.en && memReadRespReady()) {
            const int i = busToEntry(mem_rd_resp.id);
            ICACHE_MSHR_ASSERT(0 <= i && i < MSHR_ENTRIES);
            Entry& e = entries_[i];
            ICACHE_MSHR_ASSERT(e.valid && e.state == State::MISS_WAIT);
            e.fillData  = mem_rd_resp.line;
            e.state     = State::FILL;
            e.fillDone  = false;
            e.replayCnt = 0;
        }

        // (b) 发送握手：SEND -> MISS_WAIT
        if (sendFire) {
            ICACHE_MSHR_ASSERT(0 <= sendSel && sendSel < MSHR_ENTRIES);
            Entry& e = entries_[sendSel];
            ICACHE_MSHR_ASSERT(e.valid && e.state == State::SEND);
            e.state        = State::MISS_WAIT;
            sendHoldValid_ = false;
        }
        sendPresented_ = false;

        // (c) 填充完成
        if (fillFire) {
            fillHoldValid_ = false;
            entries_[fillSel].fillDone = true;
        } else if (fillPresented_ && fillSel >= 0 && !fill_ready) {
            fillHoldValid_ = true;
            fillHoldEntry_ = fillSel;
        }
        fillPresented_ = false;

        // (d) 先推进重放位置。同沿可能有新取指追加到旧尾 Slot 后面。
        if (replayFire) {
            replayHoldValid_ = false;
            Entry& e = entries_[replaySel];
            e.replayCnt++;
            replayPtr_ = (replaySel + 1) % MSHR_ENTRIES;
        } else if (replaySel >= 0) {
            replayHoldValid_ = true;
            replayHoldEntry_ = replaySel;
        }

        // (e) 分配新条目
        if (alloc_req.en) {
            ICACHE_MSHR_ASSERT(allocSel >= 0);
            ICACHE_MSHR_ASSERT(!match(alloc_req.tag, alloc_req.index).hit);
            initEntry(entries_[allocSel], alloc_req);
        }

        // (f) 合并到已有条目
        if (merge_req.en) {
            ICACHE_MSHR_ASSERT(0 <= merge_req.entry && merge_req.entry < MSHR_ENTRIES);
            Entry& e = entries_[merge_req.entry];
            ICACHE_MSHR_ASSERT(e.valid && e.state != State::IDLE);
            ICACHE_MSHR_ASSERT(e.validCnt < MSHR_MAX_PENDING);
            appendSlot(e, merge_req);
        }

        // (g) 用追加后的请求数判断是否全部重放完毕，保留尚有请求的条目和原始行。
        if (replayFire) {
            Entry& replayed = entries_[replaySel];
            if (replayed.replayCnt == replayed.validCnt)
                releaseEntry(replayed);
        }

        ICACHE_MSHR_ASSERT(checkInvariants());
    }

    // ========== 不变量自检 ==========
    bool checkInvariants(std::ostream* err = nullptr) const {
        bool ok = true;
        auto fail = [&](const char* m, int i) {
            ok = false;
            if (err) *err << "[ICacheMSHR invariant] entry" << i << ": " << m << "\n";
        };

        for (int i = 0; i < MSHR_ENTRIES; ++i) {
            const Entry& e = entries_[i];
            if (!e.valid) {
                if (e.state != State::IDLE) fail("invalid but not IDLE", i);
                if (e.validCnt != 0)        fail("invalid but validCnt != 0", i);
                for (int k = 0; k < MSHR_MAX_PENDING; ++k)
                    if (e.slots[k].valid)   fail("invalid entry has valid slot", i);
                continue;
            }

            if (e.state == State::IDLE) fail("valid but IDLE", i);
            if (e.validCnt < 1 || e.validCnt > MSHR_MAX_PENDING)
                fail("validCnt out of range", i);
            if (e.replayCnt < 0 || e.replayCnt >= e.validCnt)
                fail("replayCnt out of range", i);
            if (e.allocWay < 0 || e.allocWay >= geometry_.ways)
                fail("allocWay out of range", i);

            for (int k = 0; k < MSHR_MAX_PENDING; ++k) {
                const bool should = (k < e.validCnt);
                if (e.slots[k].valid != should) fail("slot valid not contiguous", i);
            }

            if ((e.state == State::SEND || e.state == State::MISS_WAIT) &&
                e.replayCnt != 0)
                fail("SEND/MISS_WAIT but replayCnt != 0", i);

            for (int j = i + 1; j < MSHR_ENTRIES; ++j) {
                const Entry& o = entries_[j];
                if (o.valid && o.tag == e.tag && o.index == e.index)
                    fail("duplicate line", i);
            }
        }

        if (sendHoldValid_) {
            if (sendHoldEntry_ < 0 || sendHoldEntry_ >= MSHR_ENTRIES)
                fail("sendHold out of range", 0);
            else if (!entries_[sendHoldEntry_].valid ||
                     entries_[sendHoldEntry_].state != State::SEND)
                fail("sendHold not SEND", sendHoldEntry_);
        }
        if (fillHoldValid_) {
            if (fillHoldEntry_ < 0 || fillHoldEntry_ >= MSHR_ENTRIES)
                fail("fillHold out of range", 0);
            else if (!entries_[fillHoldEntry_].valid ||
                     entries_[fillHoldEntry_].state != State::FILL ||
                     entries_[fillHoldEntry_].fillDone)
                fail("fillHold invalid", fillHoldEntry_);
        }
        if (replayHoldValid_) {
            if (replayHoldEntry_ < 0 || replayHoldEntry_ >= MSHR_ENTRIES)
                fail("replayHold out of range", 0);
            else if (!entries_[replayHoldEntry_].valid ||
                     entries_[replayHoldEntry_].state != State::FILL ||
                     !entries_[replayHoldEntry_].fillDone)
                fail("replayHold invalid", replayHoldEntry_);
        }
        if (replayPtr_ < 0 || replayPtr_ >= MSHR_ENTRIES)
            fail("replayPtr out of range", 0);

        return ok;
    }

    // ========== 观测 / 调试 ==========
    const Entry& entry(int i) const { return entries_[i]; }
    bool sendHeld() const { return sendHoldValid_; }
    int  sendHeldEntry() const { return sendHoldEntry_; }

    static const char* stateName(State s) {
        switch (s) {
            case State::IDLE:      return "IDLE";
            case State::SEND:      return "SEND";
            case State::MISS_WAIT: return "MISS_WAIT";
            case State::FILL:      return "FILL";
        }
        return "?";
    }

    void dump(std::ostream& os = std::cout) const {
        os << "=== ICacheMSHR dump ===\n";
        for (int i = 0; i < MSHR_ENTRIES; ++i) {
            const Entry& e = entries_[i];
            os << " entry" << i << " : "
               << (e.valid ? stateName(e.state) : "IDLE")
               << " tag=0x" << std::hex << e.tag << std::dec
               << " idx=" << e.index
               << " way=" << e.allocWay
               << " validCnt=" << e.validCnt
               << " replayCnt=" << e.replayCnt << "\n";
            if (!e.valid) continue;
            for (int k = 0; k < e.validCnt; ++k)
                os << "   slot" << k << " : respID=" << e.slots[k].respID << "\n";
        }
    }

private:
    int freeEntry() const {
        for (int i = 0; i < MSHR_ENTRIES; ++i)
            if (!entries_[i].valid) return i;
        return -1;
    }

    int pickSend() const {
        for (int i = 0; i < MSHR_ENTRIES; ++i)
            if (entries_[i].valid && entries_[i].state == State::SEND) return i;
        return -1;
    }

    int pickFill() const {
        if (fillHoldValid_) return fillHoldEntry_;
        for (int i = 0; i < MSHR_ENTRIES; ++i)
            if (entries_[i].valid && entries_[i].state == State::FILL &&
                !entries_[i].fillDone) return i;
        return -1;
    }

    int pickReplay() const {
        if (replayHoldValid_) return replayHoldEntry_;
        for (int k = 0; k < MSHR_ENTRIES; ++k) {
            const int i = (replayPtr_ + k) % MSHR_ENTRIES;
            const Entry& e = entries_[i];
            if (e.valid && e.state == State::FILL && e.fillDone &&
                e.replayCnt < e.validCnt)
                return i;
        }
        return -1;
    }

    static void initEntry(Entry& e, const AllocReq& r) {
        e.valid    = true;
        e.tag      = r.tag;
        e.index    = r.index;
        e.allocWay = r.allocWay;
        e.fillData.fill(0);
        for (auto& s : e.slots) s = Slot{};
        e.slots[0] = Slot{ true, r.respID };
        e.state    = State::SEND;
        e.replayCnt = 0;
        e.validCnt  = 1;
        e.fillDone  = false;
    }

    static void appendSlot(Entry& e, const MergeReq& r) {
        e.slots[e.validCnt] = Slot{ true, r.respID };
        e.validCnt++;
    }

    static void releaseEntry(Entry& e) {
        e.valid     = false;
        e.state     = State::IDLE;
        e.replayCnt = 0;
        e.validCnt  = 0;
        e.fillDone  = false;
        for (auto& s : e.slots) s = Slot{};
    }

    static int busToEntry(BusId id) {
        return static_cast<int>(id & ((1u << MSHR_ID_WIDTH) - 1u));
    }

    cache::Geometry geometry_;
    std::array<Entry, MSHR_ENTRIES> entries_{};
    bool sendHoldValid_ = false;
    int  sendHoldEntry_ = -1;
    bool sendPresented_ = false;
    bool fillHoldValid_ = false;
    int  fillHoldEntry_ = -1;
    bool fillPresented_ = false;
    bool replayHoldValid_ = false;
    int  replayHoldEntry_ = -1;
    int  replayPtr_ = 0;
};

} // namespace icache
