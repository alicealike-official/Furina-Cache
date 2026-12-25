// DCacheMSHRShared.hpp
#pragma once
#include "DCacheParams.hpp"
#include <array>
#include <cassert>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace dcache {

// =============================================================
// DCacheMSHRShared：共享 Slot 池 + 动态 Entry + 链表追加
//
// 与 DCacheMSHR 保持相同的对外接口，供 DCacheTopT<Policy, Mshr> 直接替换：
//   - 总 Slot 数 = MSHR_SLOTS（DCacheParams 可配置，参考 16）
//   - Entry 描述符上限 = MSHR_MAX_ENTRIES（可配置，参考 16；须 <= MSHR_SLOTS）
//   - 每个 Entry 通过 head/tail 链表持有自己的 Slot，不再按 Entry 固定切分；
//   - SEND/MISS_WAIT 可合并；FILL 期间只允许只读 Slot 追加（写 Slot 仍等待
//     条目释放后命中 Cache），这也是针对低延迟快速返回场景的优化点。
//
//   - 共享 FillData 池默认 MSHR_FILL_SLOTS 份（参考 4），也可用构造参数覆盖。
//     配置为 ENTRY_COUNT 份时，数据槽与 Entry 一一对应，用于原独占方案对照。
// =============================================================

#ifndef DCACHE_MSHR_ASSERT
#  if defined(NDEBUG)
#    define DCACHE_MSHR_ASSERT(x) ((void)0)
#  else
#    define DCACHE_MSHR_ASSERT(x) assert(x)
#  endif
#endif

class DCacheMSHRShared {
public:
    enum class State { IDLE, SEND, MISS_WAIT, FILL };

    static constexpr int SLOT_COUNT  = MSHR_SLOTS;
    static constexpr int ENTRY_COUNT = MSHR_MAX_ENTRIES;
    static constexpr int ENTRY_ID_WIDTH = MSHR_ENTRY_ID_WIDTH;
    static constexpr int SLOT_INDEX_WIDTH = MSHR_SLOT_INDEX_WIDTH;

    static constexpr int FILL_SLOT_COUNT = MSHR_FILL_SLOTS;
    static_assert(ENTRY_COUNT <= SLOT_COUNT);
    static_assert(ENTRY_ID_WIDTH <= BUS_ID_WIDTH);

    struct FillSlot {
        bool valid = false;
        int  owner = -1;
        Line line{};
    };

    // ---------- Slot ----------
    struct Slot {
        bool  valid   = false;
        bool  isWrite = false;
        Word  wData   = 0;
        int   wordOff = 0;
        CpuId respID  = 0;
        int   next    = -1;   // 同一 Entry 内部的链表后继
        ByteMask wMask = FULL_WORD_MASK;
    };

    // ---------- Entry（一组 Slot 的句柄） ----------
    struct Entry {
        bool   valid      = false;
        Tag    tag        = 0;
        int    index      = 0;
        int    allocWay   = 0;
        int    fillSlot   = -1;     // 只有 FILL（含重放）期间才绑定原始行
        State  state      = State::IDLE;
        int    replayCnt  = 0;      // 已重放的 Slot 数
        int    validCnt   = 0;      // 当前链表中挂起的 Slot 数
        bool   hasWriteSlot = false;
        int    wbSlotIdx  = -1;
        bool   fillDone   = false;
        int    headSlot   = -1;
        int    tailSlot   = -1;
    };

    // 与 DCacheMSHR 相同的请求/响应结构（DCacheTop 模板依赖字段顺序）
    struct AllocReq {
        bool  en        = false;
        Tag   tag       = 0;
        int   index     = 0;
        int   allocWay  = 0;
        bool  isWrite   = false;
        Word  wData     = 0;
        int   wordOff   = 0;
        CpuId respID    = 0;
        int   wbSlotIdx = -1;
        ByteMask wMask  = FULL_WORD_MASK;
    };

    struct MergeReq {
        bool  en      = false;
        int   entry   = -1;
        bool  isWrite = false;
        Word  wData   = 0;
        int   wordOff = 0;
        CpuId respID  = 0;
        ByteMask wMask = FULL_WORD_MASK;
    };

    struct MemRdReq {
        bool  en    = false;
        Addr  addr  = 0;
        BusId id    = 0;
        int   entry = -1;
    };

    struct MemRdResp {
        bool  en   = false;
        BusId id   = 0;
        Line  line{};
    };

    struct FillReq {
        bool  en    = false;
        int   entry = -1;
        int   index = 0;
        int   way   = 0;
        Tag   tag   = 0;
        bool  dirty = false;
        Line  line{};
    };

    struct ReplayReq {
        bool  en      = false;
        int   entry   = -1;
        int   slot    = -1;
        bool  isWrite = false;
        int   wordOff = 0;
        Word  rData   = 0;
        CpuId respID  = 0;
    };

    struct MatchInfo {
        bool  hit       = false;
        int   entry     = -1;
        State state     = State::IDLE;
        bool  mergeable = false;
        bool  slotFree  = false;
        int   freeSlot  = -1;
    };

    AllocReq   alloc_req;
    MergeReq   merge_req;
    MemRdResp  mem_rd_resp;
    bool       mem_rd_ready = false;
    bool       replay_ready = false;
    bool       fill_ready   = true;

    explicit DCacheMSHRShared(cache::Geometry geometry = DEFAULT_GEOMETRY,
                              int fillSlots = FILL_SLOT_COUNT)
        : geometry_(geometry) {
        if (fillSlots < 1 || fillSlots > ENTRY_COUNT)
            throw std::invalid_argument("FillData capacity must be in [1, ENTRY_COUNT]");
        fillSlots_.resize(fillSlots);
        reset();
    }

    void reset() {
        for (auto& e : entries_) e = Entry{};
        for (auto& s : slots_) s = Slot{};
        for (auto& data : fillSlots_) data = FillSlot{};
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

    // ========== 组合查询 ==========

    // isWrite 用于 FILL 阶段策略：只读请求允许直接追加到链表尾部，
    // 写请求必须等待条目释放后作为 Cache 命中处理（避免改写已填充的行）。
    MatchInfo match(Tag t, int idx, bool isWrite = false) const {
        MatchInfo m;
        for (int i = 0; i < ENTRY_COUNT; ++i) {
            const Entry& e = entries_[i];
            if (e.valid && e.tag == t && e.index == idx) {
                m.hit   = true;
                m.entry = i;
                m.state = e.state;
                const bool pipelineMergeable =
                    (e.state == State::SEND || e.state == State::MISS_WAIT);
                const bool fillReadMergeable =
                    (e.state == State::FILL && !isWrite);
                m.mergeable = pipelineMergeable || fillReadMergeable;
                m.freeSlot  = freeSlot();
                m.slotFree  = (m.freeSlot >= 0);
                break;
            }
        }
        return m;
    }

    bool hasFree() const { return freeEntry() >= 0 && freeSlot() >= 0; }
    bool full()    const { return !hasFree(); }

    // 池满只反压返回通道。分配、合并和发读都不预占数据槽。
    bool memReadRespReady() const { return freeFillSlot() >= 0; }
    int fillSlotCount() const { return static_cast<int>(fillSlots_.size()); }

    int occupiedFillSlots() const {
        int count = 0;
        for (const auto& data : fillSlots_)
            if (data.valid) ++count;
        return count;
    }

    int validEntries() const {
        int n = 0;
        for (int i = 0; i < ENTRY_COUNT; ++i)
            if (entries_[i].valid) ++n;
        return n;
    }

    int validSlots() const {
        int n = 0;
        for (int i = 0; i < SLOT_COUNT; ++i)
            if (slots_[i].valid) ++n;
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
            r.en    = true;
            r.entry = i;
            r.index = e.index;
            r.way   = e.allocWay;
            r.tag   = e.tag;
            r.dirty = e.hasWriteSlot;
            r.line  = mergedData(e);
        }
        return r;
    }

    ReplayReq replayReq() const {
        ReplayReq r;
        const int i = pickReplay();
        if (i >= 0) {
            const Entry& e = entries_[i];
            const int sIdx = slotAt(e, e.replayCnt);
            DCACHE_MSHR_ASSERT(sIdx >= 0);
            const Slot& s = slots_[sIdx];
            r.en      = true;
            r.entry   = i;
            r.slot    = e.replayCnt;
            r.isWrite = s.isWrite;
            r.wordOff = s.wordOff;
            r.respID  = s.respID;
            r.rData   = s.isWrite ? 0 : replayReadData(e, e.replayCnt);
        }
        return r;
    }

    // ========== 一拍 ==========
    void tick() {
        const int  fillSel   = pickFill();
        const bool fillFire  = fillPresented_ && (fillSel >= 0) && fill_ready;

        const int  replaySel = pickReplay();
        const bool replayFire = (replaySel >= 0) && replay_ready;

        const bool sendFire  = sendPresented_ && sendHoldValid_ && mem_rd_ready;
        const int  sendSel   = sendHoldEntry_;

        const int  allocSel  = freeEntry();
        const int  allocSlot = freeSlot();

        const State mergeState0 =
            (merge_req.en && merge_req.entry >= 0 && merge_req.entry < ENTRY_COUNT)
                ? entries_[merge_req.entry].state
                : State::IDLE;

        DCACHE_MSHR_ASSERT(!(alloc_req.en && merge_req.en));

        // (a) 只用沿前空槽。满池时目标仍在 MISS_WAIT，可以继续合并写。
        //     本沿最后一次重放归还的槽，下一拍才可分配。
        const int freeData = freeFillSlot();
        if (mem_rd_resp.en && freeData >= 0) {
            const int i = busToEntry(mem_rd_resp.id);
            DCACHE_MSHR_ASSERT(0 <= i && i < ENTRY_COUNT);
            Entry& e = entries_[i];
            DCACHE_MSHR_ASSERT(e.valid && e.state == State::MISS_WAIT);
            const int dataSlot = fillSlotCount() == ENTRY_COUNT ? i : freeData;
            DCACHE_MSHR_ASSERT(!fillSlots_[dataSlot].valid && e.fillSlot == -1);
            fillSlots_[dataSlot] = FillSlot{true, i, mem_rd_resp.line};
            e.fillSlot  = dataSlot;
            e.state     = State::FILL;
            e.fillDone  = false;
            e.replayCnt = 0;
        }

        // (b) 发送握手
        if (sendFire) {
            DCACHE_MSHR_ASSERT(0 <= sendSel && sendSel < ENTRY_COUNT);
            Entry& e = entries_[sendSel];
            DCACHE_MSHR_ASSERT(e.valid && e.state == State::SEND);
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

        // (d) 重放一个 Slot：先推进计数，release 延后到 merge 处理之后
        if (replayFire) {
            replayHoldValid_ = false;
            Entry& e = entries_[replaySel];
            e.replayCnt++;
            replayPtr_ = (replaySel + 1) % ENTRY_COUNT;
        } else if (replaySel >= 0) {
            replayHoldValid_ = true;
            replayHoldEntry_ = replaySel;
        }

        // (e) 分配新条目
        if (alloc_req.en) {
            DCACHE_MSHR_ASSERT(allocSel >= 0 && allocSlot >= 0);
            DCACHE_MSHR_ASSERT(!match(alloc_req.tag, alloc_req.index).hit);
            initEntry(entries_[allocSel], allocSlot, alloc_req);
        }

        // (f) 合并到已有条目（允许 FILL 期间追加只读 Slot）
        if (merge_req.en) {
            DCACHE_MSHR_ASSERT(0 <= merge_req.entry && merge_req.entry < ENTRY_COUNT);
            Entry& e = entries_[merge_req.entry];
            DCACHE_MSHR_ASSERT(e.valid);
            const bool pipelineMergeable =
                (mergeState0 == State::SEND || mergeState0 == State::MISS_WAIT);
            const bool fillReadMergeable =
                (mergeState0 == State::FILL && !merge_req.isWrite);
            DCACHE_MSHR_ASSERT(pipelineMergeable || fillReadMergeable);
            const int s = freeSlot();
            DCACHE_MSHR_ASSERT(s >= 0);
            appendSlot(e, s, merge_req);
        }

        // (g) 重放完成释放：如果同拍向同一 Entry 追加了新 Slot，则不能释放
        if (replayFire) {
            Entry& e = entries_[replaySel];
            if (e.replayCnt == e.validCnt)
                releaseEntry(e);
        }

        DCACHE_MSHR_ASSERT(checkInvariants());
    }

    // ========== 不变量自检 ==========
    bool checkInvariants(std::ostream* err = nullptr) const {
        bool ok = true;
        auto fail = [&](const char* m, int i) {
            ok = false;
            if (err) *err << "[DCacheMSHRShared invariant] entry" << i << ": " << m << "\n";
        };

        std::array<int, SLOT_COUNT> owner{};
        owner.fill(-1);

        for (int i = 0; i < ENTRY_COUNT; ++i) {
            const Entry& e = entries_[i];
            // 正向检查每个条目的行归属，同一个槽不能同时绑定两个 Entry。
            if (e.state == State::FILL) {
                if (e.fillSlot < 0 || e.fillSlot >= fillSlotCount())
                    fail("missing FillData slot", i);
                else if (!fillSlots_[e.fillSlot].valid || fillSlots_[e.fillSlot].owner != i)
                    fail("FillData owner mismatch", i);
            } else if (e.fillSlot != -1 || e.fillDone) {
                fail("non-FILL entry owns FillData or has filled", i);
            }
            if (!e.valid) {
                if (e.state != State::IDLE) fail("invalid but not IDLE", i);
                if (e.validCnt != 0)        fail("invalid but validCnt != 0", i);
                if (e.replayCnt != 0)       fail("invalid but replayCnt != 0", i);
                if (e.hasWriteSlot)         fail("invalid but hasWriteSlot", i);
                if (e.headSlot != -1 || e.tailSlot != -1)
                                            fail("invalid entry has list pointers", i);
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
            bool anyWrite = false;
            while (cur >= 0) {
                if (cur >= SLOT_COUNT) { fail("slot index out of range", i); break; }
                if (owner[cur] != -1) { fail("slot owned twice", i); break; }
                owner[cur] = i;
                const Slot& s = slots_[cur];
                if (!s.valid) { fail("list contains invalid slot", i); break; }
                if (s.isWrite) {
                    anyWrite = true;
                    if (s.wMask == 0) fail("write slot has zero mask", i);
                }
                ++count;
                if (count > SLOT_COUNT) { fail("slot list cycle", i); break; }
                cur = s.next;
            }
            if (count != e.validCnt) fail("list length != validCnt", i);
            if (e.validCnt > 0 && e.tailSlot < 0) fail("missing tail", i);
            if (e.tailSlot >= 0) {
                if (e.tailSlot >= SLOT_COUNT || !slots_[e.tailSlot].valid)
                    fail("tail invalid", i);
                else if (slots_[e.tailSlot].next != -1)
                    fail("tail has next", i);
            }
            if (e.hasWriteSlot != anyWrite) fail("hasWriteSlot mismatch", i);

            if ((e.state == State::SEND || e.state == State::MISS_WAIT) &&
                e.replayCnt != 0)
                fail("SEND/MISS_WAIT but replayCnt != 0", i);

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
                if (owner[s] < 0) { fail("valid orphan slot", s); }
            } else if (owner[s] >= 0) {
                fail("owned slot is invalid", s);
            }
        }
        int expectedSlots = 0;
        for (int i = 0; i < ENTRY_COUNT; ++i)
            if (entries_[i].valid) expectedSlots += entries_[i].validCnt;
        if (validSlotCount != expectedSlots)
            fail("slot accounting mismatch", 0);

        // 反向检查，避免条目释放后留下孤立的数据槽。
        for (int index = 0; index < fillSlotCount(); ++index) {
            const FillSlot& data = fillSlots_[index];
            if (!data.valid) {
                if (data.owner != -1) fail("free FillData has an owner", data.owner);
            } else if (data.owner < 0 || data.owner >= ENTRY_COUNT ||
                       !entries_[data.owner].valid || entries_[data.owner].fillSlot != index) {
                fail("orphan FillData slot", data.owner);
            }
        }

        if (sendHoldValid_) {
            if (sendHoldEntry_ < 0 || sendHoldEntry_ >= ENTRY_COUNT)
                fail("sendHold out of range", 0);
            else if (!entries_[sendHoldEntry_].valid ||
                     entries_[sendHoldEntry_].state != State::SEND)
                fail("sendHold not SEND", sendHoldEntry_);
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
        int cur = e.headSlot;
        for (int k = 0; k < position && cur >= 0; ++k)
            cur = slots_[cur].next;
        return cur;
    }

    bool sendHeld()      const { return sendHoldValid_; }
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
        os << "=== DCacheMSHRShared dump ===\n";
        for (int i = 0; i < ENTRY_COUNT; ++i) {
            const Entry& e = entries_[i];
            if (!e.valid) continue;
            os << " entry" << i << " : " << stateName(e.state)
               << " tag=0x" << std::hex << e.tag << std::dec
               << " idx=" << e.index << " way=" << e.allocWay
               << " fillSlot=" << e.fillSlot
               << " validCnt=" << e.validCnt
               << " replayCnt=" << e.replayCnt
               << (e.hasWriteSlot ? " W" : " -") << "\n";
            int cur = e.headSlot;
            int pos = 0;
            while (cur >= 0) {
                const Slot& s = slots_[cur];
                os << "   slot" << pos << " (idx " << cur << ") : "
                   << (s.isWrite ? "W" : "R") << " off=" << s.wordOff;
                if (s.isWrite) {
                    os << " data=0x" << std::hex << s.wData << std::dec
                       << " mask=0x" << std::hex << int(s.wMask) << std::dec;
                }
                os << " respID=" << s.respID << "\n";
                cur = s.next;
                ++pos;
            }
        }
    }

private:
    int freeFillSlot() const {
        for (int index = 0; index < fillSlotCount(); ++index)
            if (!fillSlots_[index].valid) return index;
        return -1;
    }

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

    int pickSend() const {
        for (int i = 0; i < ENTRY_COUNT; ++i)
            if (entries_[i].valid && entries_[i].state == State::SEND) return i;
        return -1;
    }

    int pickFill() const {
        if (fillHoldValid_) return fillHoldEntry_;
        for (int i = 0; i < ENTRY_COUNT; ++i)
            if (entries_[i].valid && entries_[i].state == State::FILL &&
                !entries_[i].fillDone) return i;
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

    Line mergedData(const Entry& e) const {
        // W2 只修改副本。原始行还要供排在写请求之前的读重放。
        Line l = fillSlots_[e.fillSlot].line;
        int cur = e.headSlot;
        while (cur >= 0) {
            const Slot& s = slots_[cur];
            if (s.valid && s.isWrite)
                l[s.wordOff] = mergeBytes(l[s.wordOff], s.wData, s.wMask);
            cur = s.next;
        }
        return l;
    }

    Word replayReadData(const Entry& e, int position) const {
        const int target = slotAt(e, position);
        DCACHE_MSHR_ASSERT(target >= 0);
        const int off = slots_[target].wordOff;
        Word d = fillSlots_[e.fillSlot].line[off];
        int cur = e.headSlot;
        int pos = 0;
        while (cur >= 0 && pos < position) {
            const Slot& s = slots_[cur];
            if (s.valid && s.isWrite && s.wordOff == off)
                d = mergeBytes(d, s.wData, s.wMask);
            cur = s.next;
            ++pos;
        }
        return d;
    }

    void initEntry(Entry& e, int slotIndex, const AllocReq& r) {
        e.valid      = true;
        e.tag        = r.tag;
        e.index      = r.index;
        e.allocWay   = r.allocWay;
        e.fillSlot   = -1;
        e.state      = State::SEND;
        e.replayCnt  = 0;
        e.validCnt   = 1;
        e.hasWriteSlot = r.isWrite;
        e.wbSlotIdx  = r.wbSlotIdx;
        e.fillDone   = false;
        e.headSlot   = slotIndex;
        e.tailSlot   = slotIndex;
        slots_[slotIndex] = Slot{};
        slots_[slotIndex].valid   = true;
        slots_[slotIndex].isWrite = r.isWrite;
        slots_[slotIndex].wData   = r.wData;
        slots_[slotIndex].wordOff = r.wordOff;
        slots_[slotIndex].respID  = r.respID;
        slots_[slotIndex].wMask   = r.wMask;
        slots_[slotIndex].next    = -1;
    }

    void appendSlot(Entry& e, int slotIndex, const MergeReq& r) {
        DCACHE_MSHR_ASSERT(e.tailSlot >= 0);
        slots_[slotIndex] = Slot{};
        slots_[slotIndex].valid   = true;
        slots_[slotIndex].isWrite = r.isWrite;
        slots_[slotIndex].wData   = r.wData;
        slots_[slotIndex].wordOff = r.wordOff;
        slots_[slotIndex].respID  = r.respID;
        slots_[slotIndex].wMask   = r.wMask;
        slots_[slotIndex].next    = -1;
        slots_[e.tailSlot].next   = slotIndex;
        e.tailSlot = slotIndex;
        e.validCnt++;
        e.hasWriteSlot = e.hasWriteSlot || r.isWrite;
    }

    void releaseEntry(Entry& e) {
        // 只有更新完同拍追加且不再有待重放请求，才归还原始数据和整条请求链。
        fillSlots_[e.fillSlot] = FillSlot{};
        int cur = e.headSlot;
        while (cur >= 0) {
            const int nxt = slots_[cur].next;
            slots_[cur] = Slot{};
            cur = nxt;
        }
        e = Entry{};
    }

    static int busToEntry(BusId id) {
        return static_cast<int>(id);
    }

    cache::Geometry geometry_;
    std::array<Entry, ENTRY_COUNT> entries_{};
    std::array<Slot, SLOT_COUNT>   slots_{};
    std::vector<FillSlot> fillSlots_;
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

} // namespace dcache
