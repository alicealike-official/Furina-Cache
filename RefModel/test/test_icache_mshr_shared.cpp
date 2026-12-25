// test_icache_mshr_shared.cpp -- 共享池 ICacheMSHRShared 单元测试
#include "ICacheMSHRShared.hpp"
#include <cassert>
#include <iostream>

using namespace icache;

static Line makeLine(Word base) {
    Line l{};
    for (int i = 0; i < WORDS_PER_BLOCK; ++i) l[i] = base + static_cast<Word>(i);
    return l;
}

static void alloc(ICacheMSHRShared& m, Tag tag, int index, int way, CpuId id) {
    m.alloc_req = ICacheMSHRShared::AllocReq{ true, tag, index, way, id };
    m.tick();
    m.alloc_req = ICacheMSHRShared::AllocReq{};
}

static void merge(ICacheMSHRShared& m, int entry, CpuId id) {
    m.merge_req = ICacheMSHRShared::MergeReq{ true, entry, id };
    m.tick();
    m.merge_req = ICacheMSHRShared::MergeReq{};
}

static void sendEntry(ICacheMSHRShared& m, int entry, Addr expectedAddr) {
    const auto r = m.sendReq();
    assert(r.en && r.entry == entry && r.addr == expectedAddr);
    assert(r.id == static_cast<BusId>(entry));
    m.mem_rd_ready = true;
    m.tick();
    m.mem_rd_ready = false;
    assert(m.entry(entry).state == ICacheMSHRShared::State::MISS_WAIT);
}

static void acceptResp(ICacheMSHRShared& m, int entry, const Line& line) {
    assert(m.memReadRespReady());
    m.mem_rd_resp = ICacheMSHRShared::MemRdResp{
        true, static_cast<BusId>(entry), line };
    m.tick();
    m.mem_rd_resp = ICacheMSHRShared::MemRdResp{};
    assert(m.entry(entry).state == ICacheMSHRShared::State::FILL);
    assert(m.entry(entry).fillSlot >= 0);
    assert(m.fillSlot(m.entry(entry).fillSlot).valid);
    assert(m.fillSlot(m.entry(entry).fillSlot).owner == entry);
}

static void fillEntry(ICacheMSHRShared& m, int entry, const Line& line) {
    const auto f = m.fillReq();
    assert(f.en && f.entry == entry && f.line == line);
    m.tick();
    assert(m.entry(entry).fillDone);
}

static void replayOne(ICacheMSHRShared& m, int entry, const Line& line,
                      int expectedPos, CpuId expectedId) {
    const auto rp = m.replayReq();
    assert(rp.en && rp.entry == entry && rp.slot == expectedPos);
    assert(rp.rData == line && rp.respID == expectedId);
    m.replay_ready = true;
    m.tick();
    m.replay_ready = false;
}

int main() {
    std::cout << "=== ICacheMSHRShared test ===\n";

    // T1: single request lifecycle; FillData allocated on response, freed on release
    {
        ICacheMSHRShared m;
        assert(m.hasFree() && !m.full());
        alloc(m, 0x11, 3, 2, 0x101);
        assert(m.validEntries() == 1 && m.validSlots() == 1);
        assert(m.occupiedFillSlots() == 0);
        assert(m.entry(0).state == ICacheMSHRShared::State::SEND);
        assert(m.entry(0).headSlot >= 0 && m.entry(0).tailSlot == m.entry(0).headSlot);
        assert(m.entry(0).fillSlot == -1);
        assert(m.slot(m.entry(0).headSlot).respID == 0x101);

        const auto mi = m.match(0x11, 3);
        assert(mi.hit && mi.entry == 0 && mi.mergeable && mi.slotFree);
        assert(mi.freeSlot == 1);

        const Addr addr = blockAddr(0x11, 3);
        sendEntry(m, 0, addr);
        const Line line = makeLine(0x1000);
        acceptResp(m, 0, line);
        assert(m.occupiedFillSlots() == 1);
        assert(m.entry(0).fillSlot >= 0);
        const auto fillMatch = m.match(0x11, 3);
        assert(fillMatch.mergeable && fillMatch.slotFree);

        fillEntry(m, 0, line);
        replayOne(m, 0, line, 0, 0x101);
        assert(!m.entry(0).valid);
        assert(m.validEntries() == 0 && m.validSlots() == 0);
        assert(m.occupiedFillSlots() == 0);
        assert(m.memReadRespReady());
        assert(m.checkInvariants());
    }

    // T2: one Entry can use the full shared slot pool; replay preserves order
    {
        ICacheMSHRShared m;
        alloc(m, 0x22, 1, 0, 0x200);
        const Addr addr = blockAddr(0x22, 1);
        for (int i = 1; i < MSHR_SHARED_SLOTS; ++i)
            merge(m, 0, static_cast<CpuId>(0x200 + i));
        assert(m.entry(0).validCnt == MSHR_SHARED_SLOTS);
        assert(m.validSlots() == MSHR_SHARED_SLOTS);
        assert(!m.match(0x22, 1).slotFree);
        assert(!m.hasFree()); // Slot pool full, no new allocation/merge

        sendEntry(m, 0, addr);
        const Line line = makeLine(0x2200);
        acceptResp(m, 0, line);
        fillEntry(m, 0, line);
        for (int i = 0; i < MSHR_SHARED_SLOTS; ++i)
            replayOne(m, 0, line, i, static_cast<CpuId>(0x200 + i));
        assert(!m.entry(0).valid);
        assert(m.validSlots() == 0 && m.occupiedFillSlots() == 0);
        assert(m.checkInvariants());
    }

    // T3: Entry pointer pool = SLOT_COUNT(8); 8 distinct entries use all slots;
    //     8 memory reads can be outstanding, responses use IDs and are
    //     backpressured when both FillData slots are occupied.
    {
        ICacheMSHRShared m;
        for (int i = 0; i < MSHR_SHARED_ENTRY_COUNT; ++i)
            alloc(m, 0x60 + i, i, i % NUM_WAYS, static_cast<CpuId>(0x600 + i));
        assert(m.validEntries() == MSHR_SHARED_ENTRY_COUNT);
        assert(m.validSlots() == MSHR_SHARED_SLOTS);
        assert(!m.hasFree());
        assert(m.entry(MSHR_SHARED_ENTRY_COUNT - 1).valid);

        for (int i = 0; i < MSHR_SHARED_ENTRY_COUNT; ++i)
            sendEntry(m, i, blockAddr(0x60 + i, i));

        Line lines[MSHR_SHARED_ENTRY_COUNT];
        for (int i = 0; i < MSHR_SHARED_ENTRY_COUNT; ++i)
            lines[i] = makeLine(0xA000 + static_cast<Word>(i) * 0x1000);

        // Out of order: entry 2 first, then entry 0.
        acceptResp(m, 2, lines[2]);
        acceptResp(m, 0, lines[0]);
        assert(m.occupiedFillSlots() == 2);
        assert(!m.memReadRespReady());

        // Present response for entry 1 while both FillData slots are occupied.
        m.mem_rd_resp = ICacheMSHRShared::MemRdResp{ true, 1, lines[1] };
        for (int i = 0; i < 2; ++i) {
            m.tick();
            assert(m.entry(1).state == ICacheMSHRShared::State::MISS_WAIT);
            assert(m.entry(1).fillSlot == -1);
            assert(m.occupiedFillSlots() == 2);
            assert(!m.memReadRespReady());
        }

        // Fill/replay entry 0 -> releases its FillData slot and makes ready high.
        fillEntry(m, 0, lines[0]);
        replayOne(m, 0, lines[0], 0, 0x600);
        assert(m.occupiedFillSlots() == 1);
        assert(m.memReadRespReady());

        // The still-valid response for entry 1 is now accepted.
        m.tick();
        assert(m.entry(1).state == ICacheMSHRShared::State::FILL);
        assert(m.entry(1).fillSlot >= 0);
        assert(m.fillSlot(m.entry(1).fillSlot).line == lines[1]);
        assert(m.occupiedFillSlots() == 2);
        m.mem_rd_resp = ICacheMSHRShared::MemRdResp{};
        assert(!m.memReadRespReady());

        // Drain the remaining entries, accepting one new response per freed slot.
        fillEntry(m, 1, lines[1]);
        replayOne(m, 1, lines[1], 0, 0x601);
        assert(m.memReadRespReady());
        acceptResp(m, 3, lines[3]);
        assert(m.occupiedFillSlots() == 2);

        fillEntry(m, 2, lines[2]);
        replayOne(m, 2, lines[2], 0, 0x602);
        assert(m.memReadRespReady());
        acceptResp(m, 4, lines[4]);
        assert(m.occupiedFillSlots() == 2);

        fillEntry(m, 3, lines[3]);
        replayOne(m, 3, lines[3], 0, 0x603);
        assert(m.memReadRespReady());
        acceptResp(m, 5, lines[5]);
        assert(m.occupiedFillSlots() == 2);

        fillEntry(m, 4, lines[4]);
        replayOne(m, 4, lines[4], 0, 0x604);
        assert(m.memReadRespReady());
        acceptResp(m, 6, lines[6]);
        assert(m.occupiedFillSlots() == 2);

        fillEntry(m, 5, lines[5]);
        replayOne(m, 5, lines[5], 0, 0x605);
        assert(m.memReadRespReady());
        acceptResp(m, 7, lines[7]);
        assert(m.occupiedFillSlots() == 2);

        fillEntry(m, 6, lines[6]);
        replayOne(m, 6, lines[6], 0, 0x606);
        assert(m.memReadRespReady());
        fillEntry(m, 7, lines[7]);
        replayOne(m, 7, lines[7], 0, 0x607);

        assert(m.validEntries() == 0 && m.validSlots() == 0);
        assert(m.occupiedFillSlots() == 0);
        assert(m.memReadRespReady());
    }

    // T4: request send hold; fill hold; entry release sanity
    {
        ICacheMSHRShared m;
        alloc(m, 0x44, 0, 0, 0x400);
        alloc(m, 0x55, 1, 1, 0x401);
        auto r = m.sendReq();
        assert(r.en && r.entry == 0);
        m.mem_rd_ready = false;
        m.tick();
        auto r2 = m.sendReq();
        assert(r2.en && r2.entry == 0); // held without handshake
        m.mem_rd_ready = true;
        m.tick();
        m.mem_rd_ready = false;
        auto r3 = m.sendReq();
        assert(r3.en && r3.entry == 1);
        m.mem_rd_ready = true;
        m.tick();
        m.mem_rd_ready = false;
        assert(m.entry(0).state == ICacheMSHRShared::State::MISS_WAIT);
        assert(m.entry(1).state == ICacheMSHRShared::State::MISS_WAIT);
        assert(m.checkInvariants());
    }

    // T5：FillData 已满，第三笔响应等待。旧尾重放与追加同拍不能归还数据槽。
    {
        ICacheMSHRShared m;
        const Line first = makeLine(0x7000);
        const Line second = makeLine(0x8000);
        const Line waiting = makeLine(0x9000);
        for (int index = 0; index < 3; ++index) {
            alloc(m, 0x70, index, 0, index);
            sendEntry(m, index, blockAddr(0x70, index));
        }
        acceptResp(m, 0, first);
        acceptResp(m, 1, second);
        const int dataSlot = m.entry(0).fillSlot;
        assert(!m.memReadRespReady());
        m.mem_rd_resp = {true, 2, waiting};

        // W2 尚未握手时只延长链表，不改变挂起的填充数据。
        m.fill_ready = false;
        const auto heldFill = m.fillReq();
        assert(heldFill.en && heldFill.entry == 0 && heldFill.line == first);
        merge(m, 0, 3);
        m.fill_ready = true;
        fillEntry(m, 0, first);
        replayOne(m, 0, first, 0, 0);

        // 原尾 Slot 被反压一拍，然后同时重放 ID 3 和合并 ID 4。
        const auto heldReplay = m.replayReq();
        assert(heldReplay.en && heldReplay.respID == 3);
        m.tick();
        m.merge_req = {true, 0, 4};
        replayOne(m, 0, first, 1, 3);
        m.merge_req = {};
        assert(m.entry(0).validCnt == 3 && m.entry(0).replayCnt == 2);
        assert(m.entry(0).fillSlot == dataSlot && m.fillSlot(dataSlot).owner == 0);
        assert(m.occupiedFillSlots() == 2 && !m.memReadRespReady());
        assert(m.entry(2).state == ICacheMSHRShared::State::MISS_WAIT);

        // 本沿重放 ID 4 后才归还，等待的响应最早在下一沿使用该槽。
        replayOne(m, 0, first, 2, 4);
        assert(!m.entry(0).valid && m.memReadRespReady());
        assert(m.entry(2).state == ICacheMSHRShared::State::MISS_WAIT);
        assert(m.validSlots() == 2 && !m.fillSlot(dataSlot).valid);
        m.tick();
        m.mem_rd_resp = {};
        assert(m.entry(2).fillSlot == dataSlot && m.fillSlot(dataSlot).owner == 2);

        fillEntry(m, 1, second);
        replayOne(m, 1, second, 0, 1);
        fillEntry(m, 2, waiting);
        replayOne(m, 2, waiting, 0, 2);
        assert(!m.validEntries() && !m.validSlots() && !m.occupiedFillSlots());
    }

    std::cout << "=== all ICacheMSHRShared tests passed ===\n";
    return 0;
}
