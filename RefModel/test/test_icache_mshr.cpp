// test_icache_mshr.cpp -- ICacheMSHR 测试（固定 Entry/Slot、只读、64B 整行）
#include "ICacheMSHR.hpp"
#include <cassert>
#include <iostream>

using namespace icache;

static Line makeLine(Word base) {
    Line l{};
    for (int i = 0; i < WORDS_PER_BLOCK; ++i) l[i] = base + static_cast<Word>(i);
    return l;
}

static void alloc(ICacheMSHR& m, Tag tag, int index, int way, CpuId id) {
    m.alloc_req = ICacheMSHR::AllocReq{ true, tag, index, way, id };
    m.tick();
    m.alloc_req = ICacheMSHR::AllocReq{};
}

static void merge(ICacheMSHR& m, int entry, CpuId id) {
    m.merge_req = ICacheMSHR::MergeReq{ true, entry, id };
    m.tick();
    m.merge_req = ICacheMSHR::MergeReq{};
}

static void startAndFinishSend(ICacheMSHR& m, int entry, Addr expectedAddr) {
    auto r = m.sendReq();
    assert(r.en && r.entry == entry);
    assert(r.addr == expectedAddr);
    assert(r.id == static_cast<BusId>(entry));
    auto r2 = m.sendReq();
    assert(r2.en && r2.entry == entry && r2.addr == expectedAddr && r2.id == r.id);
    m.mem_rd_ready = true;
    m.tick();
    m.mem_rd_ready = false;
    assert(m.entry(entry).state == ICacheMSHR::State::MISS_WAIT);
    assert(!m.sendHeld());
}

static void fillAndComplete(ICacheMSHR& m, int entry, const Line& line) {
    m.mem_rd_resp = ICacheMSHR::MemRdResp{ true, static_cast<BusId>(entry), line };
    m.tick();
    m.mem_rd_resp = ICacheMSHR::MemRdResp{};
    assert(m.entry(entry).state == ICacheMSHR::State::FILL);
    assert(!m.entry(entry).fillDone);

    const auto f = m.fillReq();
    assert(f.en && f.entry == entry);
    assert(f.line == line);
    m.tick();
    assert(m.entry(entry).fillDone);
}

static CpuId replayOne(ICacheMSHR& m, int entry, const Line& expectedLine, int expectedSlot) {
    const auto rp = m.replayReq();
    assert(rp.en && rp.entry == entry && rp.slot == expectedSlot);
    assert(rp.rData == expectedLine);
    const CpuId id = rp.respID;
    m.replay_ready = true;
    m.tick();
    m.replay_ready = false;
    return id;
}

int main() {
    std::cout << "=== ICacheMSHR test ===\n";

    // T1: single request lifecycle and full-line replay
    {
        ICacheMSHR m;
        assert(m.hasFree() && !m.full());
        alloc(m, 0x11, 3, 2, 0x101);
        assert(m.validEntries() == 1 && m.validSlots() == 1);
        assert(m.entry(0).state == ICacheMSHR::State::SEND);
        assert(m.entry(0).tag == 0x11 && m.entry(0).index == 3 && m.entry(0).allocWay == 2);
        assert(m.entry(0).slots[0].valid && m.entry(0).slots[0].respID == 0x101);

        const auto mi = m.match(0x11, 3);
        assert(mi.hit && mi.entry == 0 && mi.state == ICacheMSHR::State::SEND);
        assert(mi.mergeable && mi.slotFree && mi.freeSlot == 1);

        const Addr expectedAddr = blockAddr(0x11, 3);
        startAndFinishSend(m, 0, expectedAddr);
        const Line line = makeLine(0x1000);
        fillAndComplete(m, 0, line);

        // 已经填充的行仍可合并，原请求与追加请求共用同一份整行数据。
        const auto fillMatch = m.match(0x11, 3);
        assert(fillMatch.hit && fillMatch.state == ICacheMSHR::State::FILL);
        assert(fillMatch.mergeable && fillMatch.slotFree);

        const CpuId id = replayOne(m, 0, line, 0);
        assert(id == 0x101);
        assert(!m.entry(0).valid);
        assert(m.validEntries() == 0 && m.validSlots() == 0);
        assert(m.checkInvariants());
    }

    // T2: merge up to MSHR_MAX_PENDING slots; replay in arrival order; full line each
    {
        ICacheMSHR m;
        alloc(m, 0x22, 1, 0, 0x200);
        const Addr addr = blockAddr(0x22, 1);
        for (int i = 1; i < MSHR_MAX_PENDING; ++i)
            merge(m, 0, static_cast<CpuId>(0x200 + i));
        assert(m.entry(0).validCnt == MSHR_MAX_PENDING);
        const auto mi = m.match(0x22, 1);
        assert(mi.hit && !mi.slotFree && mi.freeSlot == -1);

        startAndFinishSend(m, 0, addr);
        const Line line = makeLine(0x2200);
        fillAndComplete(m, 0, line);

        // Fill hold: not ready keeps entry pending and replays after ready
        m.replay_ready = false;
        const auto rp0 = m.replayReq();
        assert(rp0.en && rp0.slot == 0 && rp0.rData == line);
        m.tick();
        assert(m.entry(0).valid);
        const auto rp0b = m.replayReq();
        assert(rp0b.en && rp0b.entry == 0 && rp0b.slot == 0 && rp0b.rData == line);

        for (int i = 0; i < MSHR_MAX_PENDING; ++i) {
            const CpuId id = replayOne(m, 0, line, i);
            assert(id == static_cast<CpuId>(0x200 + i));
        }
        assert(!m.entry(0).valid);
    }

    // T3：填充和重放分别被反压时追加请求，当前输出必须保持，恢复后按序送出。
    {
        ICacheMSHR m;
        alloc(m, 0x33, 2, 1, 10);
        startAndFinishSend(m, 0, blockAddr(0x33, 2));
        const Line line = makeLine(0x3300);
        m.mem_rd_resp = ICacheMSHR::MemRdResp{ true, 0, line };
        m.tick();
        m.mem_rd_resp = ICacheMSHR::MemRdResp{};
        m.fill_ready = false;
        auto f1 = m.fillReq();
        assert(f1.en && f1.entry == 0 && f1.line == line);
        merge(m, 0, 11);
        assert(!m.entry(0).fillDone);
        auto f2 = m.fillReq();
        assert(f2.en && f2.entry == 0 && f2.line == line && f2.tag == f1.tag);
        assert(f2.index == f1.index && f2.way == f1.way);
        m.fill_ready = true;
        m.tick();
        assert(m.entry(0).fillDone);

        const auto held = m.replayReq();
        assert(held.en && held.respID == 10 && held.slot == 0);
        merge(m, 0, 12);
        assert(m.entry(0).replayCnt == 0 && m.entry(0).validCnt == 3);
        assert(!m.fillReq().en);
        for (int position = 0; position < 3; ++position) {
            const auto id = replayOne(m, 0, line, position);
            assert(id == CpuId(10 + position));
        }
        assert(!m.entry(0).valid && m.validSlots() == 0);
    }

    // T4: multiple entries, FIFO send hold, slot isolation
    {
        ICacheMSHR m;
        alloc(m, 0x44, 0, 0, 0x400);
        alloc(m, 0x55, 1, 1, 0x401);
        assert(m.validEntries() == 2);
        auto r = m.sendReq();
        assert(r.en && r.entry == 0); // low index first
        m.mem_rd_ready = false;
        m.tick();
        auto r2 = m.sendReq();
        assert(r2.en && r2.entry == 0); // held even if no handshake
        m.mem_rd_ready = true;
        m.tick();
        m.mem_rd_ready = false;
        auto r3 = m.sendReq();
        assert(r3.en && r3.entry == 1);
        m.mem_rd_ready = true;
        m.tick();
        m.mem_rd_ready = false;
        assert(m.entry(0).state == ICacheMSHR::State::MISS_WAIT);
        assert(m.entry(1).state == ICacheMSHR::State::MISS_WAIT);
        assert(m.checkInvariants());
    }

    std::cout << "=== all ICacheMSHR tests passed ===\n";
    return 0;
}
