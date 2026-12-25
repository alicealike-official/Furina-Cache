// ICacheMSHRShared.hpp -- ICache 只读共享池 MSHR（方案 B）
#pragma once
#include "ICacheParams.hpp"
#include <array>
#include <cassert>
#include <cstdint>
#include <iomanip>
#include <iostream>

// 设计要点（ICache 架构设计文档 v2.1 第 7 章 / 共享池扩展）：
//   - Entry 指针池大小 = SLOT_COUNT（8）：Entry 只是行级元数据和指针，
//     每个有效 Entry 至少占 1 个 Slot，只要有空闲 Slot 就必有空闲 Entry 指针；
//   - Slot 全局共享池（MSHR_SHARED_SLOTS=8），同一 Entry 用链表按到达顺序
//     持有自己的 Slot；
//   - FillData 全局共享池（MSHR_SHARED_FILL_SLOTS=2），收到 memReadResp
//     握手时才写入，尾 Slot 重放且没有同拍追加时随 Entry 归还；
//   - memReadResp 为 valid/ready 协议：没有空闲 FillData 槽时拉低 ready，
//     反压内存侧；不接收时不改变 Entry 状态；
//   - 所有请求都是只读 64B 整行请求，因此 Slot 只有 valid/respID/next，
//     FillData 只有 valid/owner/line。
//
// 与固定槽版本一样，整行数据可以供填充和重放期间追加的取指复用。
// =============================================================

#ifndef ICACHE_MSHR_SHARED_ASSERT
#  if defined(NDEBUG)
#    define ICACHE_MSHR_SHARED_ASSERT(x) ((void)0)
#  else
#    define ICACHE_MSHR_SHARED_ASSERT(x) assert(x)
#  endif
#endif

namespace icache {

class ICacheMSHRShared {
public:
    enum class State { IDLE, SEND, MISS_WAIT, FILL };

    static constexpr int SLOT_COUNT     = MSHR_SHARED_SLOTS;
    static constexpr int ENTRY_COUNT    = SLOT_COUNT;
    static constexpr int FILL_SLOT_COUNT = MSHR_SHARED_FILL_SLOTS;
    static constexpr int ENTRY_ID_WIDTH = MSHR_SHARED_ENTRY_ID_WIDTH;
    static constexpr int SLOT_INDEX_WIDTH = MSHR_SHARED_SLOT_INDEX_WIDTH;
    static constexpr int FILL_SLOT_WIDTH = MSHR_SHARED_FILL_SLOT_WIDTH;

    // ---------- 共享 Slot ----------
    struct Slot {
        bool  valid  = false;
        CpuId respID = 0;
        int   next   = -1;   // 同一 Entry 链表中的后继，-1 表示尾
    };

    // ---------- 共享 FillData ----------
    struct FillSlot {
        bool  valid = false;
        int   owner = -1;    // 占用该槽的 Entry 下标
        Line  line{};
    };

    // ---------- Entry 指针表项 ----------
    struct Entry {
        bool   valid      = false;
        Tag    tag        = 0;
        int    index      = 0;
        int    allocWay   = 0;
        State  state      = State::IDLE;
        int    headSlot   = -1;
        int    tailSlot   = -1;
        int    replayCnt  = 0;
        int    validCnt   = 0;
        int    fillSlot   = -1;   // 收到 memReadResp 后才分配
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

    // ---------- 下游：内存读响应（valid/ready） ----------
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
    bool       mem_rd_ready = false;    // memReadReq_ready（与基线命名兼容）
    bool       replay_ready = false;
    bool       fill_ready   = true;

    explicit ICacheMSHRShared(cache::Geometry geometry = DEFAULT_GEOMETRY)
        : geometry_(geometry) {
        reset();
    }

    void reset() {
        for (auto& e : entries_) e = Entry{};
        for (auto& s : slots_) s = Slot{};
        for (auto& f : fillSlots_) f = FillSlot{};

        sendHoldValid_   = false;
        sendHoldEntry_   = -1;
        sendPresented_   = false;
        fillPresented_   = false;
        fillHoldValid_   = false;
        fillHoldEntry_   = -1;
        replayPtr_       = 0;
        replayHoldValid_ = false;
        replayHoldEntry_ = -1;

        alloc_req    = AllocReq{};
        merge_req    = MergeReq{};
        mem_rd_resp  = MemRdResp{};
        mem_rd_ready = false;
        replay_ready = false;
        fill_ready   = true;
    }

    // ========== 组合查询 ==========
    MatchInfo match(Tag t, int idx) const {
        MatchInfo m;
        for (int i = 0; i < ENTRY_COUNT; ++i) {
            const Entry& e = entries_[i];
            if (e.valid && e.tag == t && e.index == idx) {
                m.hit       = true;
                m.entry     = i;
                m.state     = e.state;
                // FILL 期间继续使用已有的 FillData，只额外占用一个请求 Slot。
                m.mergeable = e.state != State::IDLE;
                m.freeSlot  = freeSlot();
                m.slotFree  = (m.freeSlot >= 0);
                break;
            }
        }
        return m;
    }

    // Entry 指针池大小等于 Slot 总数；有空闲 Slot 时必为空闲 Entry 分配成功，
    // 因此真正限制容量的只有共享 Slot 池。
    bool hasFree() const { return freeSlot() >= 0; }
    bool full()    const { return !hasFree(); }

    // 内存读响应 ready：存在空闲 FillData 槽时才接收新响应。
    bool memReadRespReady() const { return freeFillSlot() >= 0; }

    int validEntries() const {
        int n = 0;
        for (int i = 0; i < ENTRY_COUNT; ++i)
            if (entries_[i].valid) ++n;
        return n;
    }

    int validSlots() const {
        int n = 0;
        for (int s = 0; s < SLOT_COUNT; ++s)
            if (slots_[s].valid) ++n;
        return n;
    }

    int occupiedFillSlots() const {
        int n = 0;
        for (int f = 0; f < FILL_SLOT_COUNT; ++f)
            if (fillSlots_[f].valid) ++n;
        return n;
    }

    // ========== 组合输出 ==========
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
            ICACHE_MSHR_SHARED_ASSERT(e.fillSlot >= 0 &&
                                      e.fillSlot < FILL_SLOT_COUNT);
            ICACHE_MSHR_SHARED_ASSERT(fillSlots_[e.fillSlot].valid &&
                                      fillSlots_[e.fillSlot].owner == i);
            r.en    = true;
            r.entry = i;
            r.index = e.index;
            r.way   = e.allocWay;
            r.tag   = e.tag;
            r.line  = fillSlots_[e.fillSlot].line;
        }
        return r;
    }

    ReplayReq replayReq() const {
        ReplayReq r;
        const int i = pickReplay();
        if (i >= 0) {
            const Entry& e = entries_[i];
            const int sIdx = slotAt(e, e.replayCnt);
            ICACHE_MSHR_SHARED_ASSERT(sIdx >= 0 && sIdx < SLOT_COUNT);
            ICACHE_MSHR_SHARED_ASSERT(e.fillSlot >= 0 &&
                                      e.fillSlot < FILL_SLOT_COUNT);
            ICACHE_MSHR_SHARED_ASSERT(fillSlots_[e.fillSlot].valid &&
                                      fillSlots_[e.fillSlot].owner == i);
            const Slot& s = slots_[sIdx];
            r.en     = true;
            r.entry  = i;
            r.slot   = e.replayCnt;
            r.rData  = fillSlots_[e.fillSlot].line;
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
        const bool respFire   = mem_rd_resp.en && memReadRespReady();
        const int  allocSel   = freeEntry();
        const int  newSlot    = freeSlot();  // alloc、merge 互斥，都只能使用沿前空闲槽。

        ICACHE_MSHR_SHARED_ASSERT(!(alloc_req.en && merge_req.en));

        // (a) 内存读响应握手：按 ID 找 Entry，再分配空闲 FillData 槽。
        //     mem_rd_resp.en && !memReadRespReady() 时保持原状态不变，
        //     由内存侧继续保持 valid/id/line 直到 ready=1。
        if (respFire) {
            const int fs = freeFillSlot();
            ICACHE_MSHR_SHARED_ASSERT(fs >= 0 && fs < FILL_SLOT_COUNT);
            const int i = busToEntry(mem_rd_resp.id);
            ICACHE_MSHR_SHARED_ASSERT(0 <= i && i < ENTRY_COUNT);
            Entry& e = entries_[i];
            ICACHE_MSHR_SHARED_ASSERT(e.valid && e.state == State::MISS_WAIT);
            ICACHE_MSHR_SHARED_ASSERT(e.fillSlot == -1);
            fillSlots_[fs] = FillSlot{ true, i, mem_rd_resp.line };
            e.fillSlot  = fs;
            e.state     = State::FILL;
            e.fillDone  = false;
            e.replayCnt = 0;
        }

        // (b) 发送握手：SEND -> MISS_WAIT
        if (sendFire) {
            ICACHE_MSHR_SHARED_ASSERT(0 <= sendSel && sendSel < ENTRY_COUNT);
            Entry& e = entries_[sendSel];
            ICACHE_MSHR_SHARED_ASSERT(e.valid && e.state == State::SEND);
            e.state        = State::MISS_WAIT;
            sendHoldValid_ = false;
        }
        sendPresented_ = false;

        // (c) 填充完成
        if (fillFire) {
            fillHoldValid_ = false;
            ICACHE_MSHR_SHARED_ASSERT(entries_[fillSel].valid &&
                                      entries_[fillSel].state == State::FILL);
            entries_[fillSel].fillDone = true;
        } else if (fillPresented_ && fillSel >= 0 && !fill_ready) {
            fillHoldValid_ = true;
            fillHoldEntry_ = fillSel;
        }
        fillPresented_ = false;

        // (d) 重放一个 Slot：先推进计数，Entry 释放延后到 merge 之后
        if (replayFire) {
            replayHoldValid_ = false;
            Entry& e = entries_[replaySel];
            ICACHE_MSHR_SHARED_ASSERT(e.valid && e.state == State::FILL &&
                                      e.fillDone);
            e.replayCnt++;
            replayPtr_ = (replaySel + 1) % ENTRY_COUNT;
        } else if (replaySel >= 0) {
            replayHoldValid_ = true;
            replayHoldEntry_ = replaySel;
        }

        // (e) 分配新条目
        if (alloc_req.en) {
            ICACHE_MSHR_SHARED_ASSERT(allocSel >= 0 && allocSel < ENTRY_COUNT);
            ICACHE_MSHR_SHARED_ASSERT(newSlot >= 0 && newSlot < SLOT_COUNT);
            ICACHE_MSHR_SHARED_ASSERT(!match(alloc_req.tag, alloc_req.index).hit);
            initEntry(allocSel, newSlot, alloc_req);
        }

        // (f) 只追加链尾，不改变已呈现的填充或重放载荷。
        if (merge_req.en) {
            ICACHE_MSHR_SHARED_ASSERT(0 <= merge_req.entry &&
                                      merge_req.entry < ENTRY_COUNT);
            Entry& e = entries_[merge_req.entry];
            ICACHE_MSHR_SHARED_ASSERT(e.valid && e.state != State::IDLE);
            ICACHE_MSHR_SHARED_ASSERT(newSlot >= 0 && newSlot < SLOT_COUNT);
            appendSlot(e, newSlot, merge_req);
        }

        // (g) 重放完成释放：最后一个 Slot 完成且没有同拍追加时释放 Entry、
        //     Slot 链与 FillData 槽。
        if (replayFire) {
            Entry& e = entries_[replaySel];
            if (e.replayCnt == e.validCnt)
                releaseEntry(e);
        }

        ICACHE_MSHR_SHARED_ASSERT(checkInvariants());
    }

    // ========== 不变量自检 ==========
    bool checkInvariants(std::ostream* err = nullptr) const {
        bool ok = true;
        auto fail = [&](const char* m, int i) {
            ok = false;
            if (err) *err << "[ICacheMSHRShared invariant] entry" << i
                          << ": " << m << "\n";
        };

        std::array<int, SLOT_COUNT> slotOwner{};
        slotOwner.fill(-1);
        std::array<int, FILL_SLOT_COUNT> fillOwner{};
        fillOwner.fill(-1);

        for (int i = 0; i < ENTRY_COUNT; ++i) {
            const Entry& e = entries_[i];
            if (!e.valid) {
                if (e.state != State::IDLE) fail("invalid but not IDLE", i);
                if (e.validCnt != 0) fail("invalid but validCnt != 0", i);
                if (e.replayCnt != 0) fail("invalid but replayCnt != 0", i);
                if (e.headSlot != -1 || e.tailSlot != -1)
                    fail("invalid entry has list pointers", i);
                if (e.fillSlot != -1) fail("invalid entry has fillSlot", i);
                if (e.fillDone) fail("invalid entry fillDone", i);
                continue;
            }

            if (e.state == State::IDLE) fail("valid but IDLE", i);
            if (e.validCnt < 1 || e.validCnt > SLOT_COUNT)
                fail("validCnt out of range", i);
            if (e.replayCnt < 0 || e.replayCnt >= e.validCnt)
                fail("replayCnt out of range", i);
            if (e.allocWay < 0 || e.allocWay >= geometry_.ways)
                fail("allocWay out of range", i);

            int cur = e.headSlot;
            int count = 0;
            while (cur >= 0) {
                if (cur >= SLOT_COUNT) {
                    fail("slot index out of range", i);
                    break;
                }
                if (slotOwner[cur] != -1) {
                    fail("slot owned twice", i);
                    break;
                }
                slotOwner[cur] = i;
                const Slot& s = slots_[cur];
                if (!s.valid) {
                    fail("list contains invalid slot", i);
                    break;
                }
                ++count;
                if (count > SLOT_COUNT) {
                    fail("slot list cycle", i);
                    break;
                }
                cur = s.next;
            }
            if (count != e.validCnt) fail("list length != validCnt", i);
            if (e.tailSlot < 0 || e.tailSlot >= SLOT_COUNT ||
                !slots_[e.tailSlot].valid)
                fail("tail invalid", i);
            else if (slots_[e.tailSlot].next != -1)
                fail("tail has next", i);

            if ((e.state == State::SEND || e.state == State::MISS_WAIT)) {
                if (e.replayCnt != 0) fail("SEND/MISS_WAIT replayCnt != 0", i);
                if (e.fillSlot != -1) fail("pre-response entry has fillSlot", i);
                if (e.fillDone) fail("pre-response entry fillDone", i);
            } else if (e.state == State::FILL) {
                if (e.fillSlot < 0 || e.fillSlot >= FILL_SLOT_COUNT)
                    fail("FILL entry fillSlot out of range", i);
                else if (fillOwner[e.fillSlot] != -1)
                    fail("fill slot owned twice", i);
                else
                    fillOwner[e.fillSlot] = i;
            }

            for (int j = i + 1; j < ENTRY_COUNT; ++j) {
                const Entry& o = entries_[j];
                if (o.valid && o.tag == e.tag && o.index == e.index)
                    fail("duplicate line", i);
            }
        }

        int validSlotCount = 0;
        for (int s = 0; s < SLOT_COUNT; ++s) {
            if (slots_[s].valid) {
                ++validSlotCount;
                if (slotOwner[s] < 0) fail("valid orphan slot", s);
            } else if (slotOwner[s] >= 0) {
                fail("owned slot is invalid", s);
            }
        }
        int expectedSlots = 0;
        for (int i = 0; i < ENTRY_COUNT; ++i)
            if (entries_[i].valid) expectedSlots += entries_[i].validCnt;
        if (validSlotCount != expectedSlots)
            fail("slot accounting mismatch", 0);

        for (int f = 0; f < FILL_SLOT_COUNT; ++f) {
            if (fillSlots_[f].valid) {
                if (fillSlots_[f].owner < 0 ||
                    fillSlots_[f].owner >= ENTRY_COUNT)
                    fail("fill slot owner out of range", f);
                else if (fillOwner[f] != fillSlots_[f].owner)
                    fail("fill slot owner mismatch", f);
            } else if (fillOwner[f] >= 0) {
                fail("owned fill slot is invalid", f);
            }
        }

        if (sendHoldValid_) {
            if (sendHoldEntry_ < 0 || sendHoldEntry_ >= ENTRY_COUNT)
                fail("sendHold out of range", 0);
            else if (!entries_[sendHoldEntry_].valid ||
                     entries_[sendHoldEntry_].state != State::SEND)
                fail("sendHold not SEND", sendHoldEntry_);
        }
        if (fillHoldValid_) {
            if (fillHoldEntry_ < 0 || fillHoldEntry_ >= ENTRY_COUNT)
                fail("fillHold out of range", 0);
            else if (!entries_[fillHoldEntry_].valid ||
                     entries_[fillHoldEntry_].state != State::FILL ||
                     entries_[fillHoldEntry_].fillDone)
                fail("fillHold invalid", fillHoldEntry_);
        }
        if (replayHoldValid_) {
            if (replayHoldEntry_ < 0 || replayHoldEntry_ >= ENTRY_COUNT)
                fail("replayHold out of range", 0);
            else if (!entries_[replayHoldEntry_].valid ||
                     entries_[replayHoldEntry_].state != State::FILL ||
                     !entries_[replayHoldEntry_].fillDone)
                fail("replayHold invalid", replayHoldEntry_);
        }
        if (replayPtr_ < 0 || replayPtr_ >= ENTRY_COUNT)
            fail("replayPtr out of range", 0);

        return ok;
    }

    // ========== 观测 / 调试 ==========
    const Entry& entry(int i) const { return entries_[i]; }
    const Slot&  slot(int i) const { return slots_[i]; }
    const FillSlot& fillSlot(int i) const { return fillSlots_[i]; }

    int slotAt(const Entry& e, int position) const {
        if (position < 0 || position >= e.validCnt) return -1;
        int cur = e.headSlot;
        for (int k = 0; k < position; ++k) {
            if (cur < 0 || cur >= SLOT_COUNT) return -1;
            cur = slots_[cur].next;
        }
        return cur;
    }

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
        os << "=== ICacheMSHRShared dump ===\n";
        for (int i = 0; i < ENTRY_COUNT; ++i) {
            const Entry& e = entries_[i];
            os << " entry" << i << " : "
               << (e.valid ? stateName(e.state) : "IDLE")
               << " tag=0x" << std::hex << e.tag << std::dec
               << " idx=" << e.index << " way=" << e.allocWay
               << " validCnt=" << e.validCnt
               << " replayCnt=" << e.replayCnt
               << " fillSlot=" << e.fillSlot << "\n";
            if (!e.valid) continue;
            int cur = e.headSlot;
            while (cur >= 0 && cur < SLOT_COUNT) {
                os << "   slot" << cur << " : respID="
                   << slots_[cur].respID << " next=" << slots_[cur].next << "\n";
                cur = slots_[cur].next;
            }
        }
        for (int f = 0; f < FILL_SLOT_COUNT; ++f) {
            os << " fill" << f << " : valid=" << fillSlots_[f].valid
               << " owner=" << fillSlots_[f].owner << "\n";
        }
    }

private:
    int freeEntry() const {
        for (int i = 0; i < ENTRY_COUNT; ++i)
            if (!entries_[i].valid) return i;
        return -1;
    }

    int freeSlot() const {
        for (int s = 0; s < SLOT_COUNT; ++s)
            if (!slots_[s].valid) return s;
        return -1;
    }

    int freeFillSlot() const {
        for (int f = 0; f < FILL_SLOT_COUNT; ++f)
            if (!fillSlots_[f].valid) return f;
        return -1;
    }

    int pickSend() const {
        for (int i = 0; i < ENTRY_COUNT; ++i)
            if (entries_[i].valid && entries_[i].state == State::SEND)
                return i;
        return -1;
    }

    int pickFill() const {
        if (fillHoldValid_) return fillHoldEntry_;
        for (int i = 0; i < ENTRY_COUNT; ++i)
            if (entries_[i].valid && entries_[i].state == State::FILL &&
                !entries_[i].fillDone)
                return i;
        return -1;
    }

    int pickReplay() const {
        if (replayHoldValid_) return replayHoldEntry_;
        for (int k = 0; k < ENTRY_COUNT; ++k) {
            const int i = (replayPtr_ + k) % ENTRY_COUNT;
            const Entry& e = entries_[i];
            if (e.valid && e.state == State::FILL && e.fillDone &&
                e.replayCnt < e.validCnt)
                return i;
        }
        return -1;
    }

    static int busToEntry(BusId id) {
        const int i = static_cast<int>(id);
        ICACHE_MSHR_SHARED_ASSERT(i >= 0 && i < ENTRY_COUNT);
        return i;
    }

    int appendSlot(Entry& e, int s, const MergeReq& r) {
        ICACHE_MSHR_SHARED_ASSERT(e.tailSlot >= 0 && e.tailSlot < SLOT_COUNT);
        ICACHE_MSHR_SHARED_ASSERT(s >= 0 && s < SLOT_COUNT);
        slots_[e.tailSlot].next = s;
        slots_[s] = Slot{ true, r.respID, -1 };
        e.tailSlot = s;
        e.validCnt++;
        return s;
    }

    void initEntry(int i, int slot, const AllocReq& r) {
        Entry& e = entries_[i];
        ICACHE_MSHR_SHARED_ASSERT(slot >= 0 && slot < SLOT_COUNT);
        slots_[slot] = Slot{ true, r.respID, -1 };
        e = Entry{};
        e.valid     = true;
        e.tag       = r.tag;
        e.index     = r.index;
        e.allocWay  = r.allocWay;
        e.state     = State::SEND;
        e.headSlot  = slot;
        e.tailSlot  = slot;
        e.validCnt  = 1;
        e.replayCnt = 0;
        e.fillSlot  = -1;
        e.fillDone  = false;
    }

    void releaseEntry(Entry& e) {
        int cur = e.headSlot;
        while (cur >= 0 && cur < SLOT_COUNT) {
            const int next = slots_[cur].next;
            slots_[cur] = Slot{};
            cur = next;
        }
        if (e.fillSlot >= 0 && e.fillSlot < FILL_SLOT_COUNT) {
            ICACHE_MSHR_SHARED_ASSERT(fillSlots_[e.fillSlot].valid);
            ICACHE_MSHR_SHARED_ASSERT(fillSlots_[e.fillSlot].owner >= 0);
            fillSlots_[e.fillSlot] = FillSlot{};
        }
        e = Entry{};
    }

    // ========== 状态 ==========
    cache::Geometry geometry_;
    std::array<Entry, ENTRY_COUNT> entries_{};
    std::array<Slot, SLOT_COUNT> slots_{};
    std::array<FillSlot, FILL_SLOT_COUNT> fillSlots_{};

    bool sendHoldValid_   = false;
    int  sendHoldEntry_   = -1;
    bool sendPresented_   = false;
    bool fillHoldValid_   = false;
    int  fillHoldEntry_   = -1;
    bool fillPresented_   = false;
    bool replayHoldValid_ = false;
    int  replayHoldEntry_ = -1;
    int  replayPtr_       = 0;
};

} // namespace icache
