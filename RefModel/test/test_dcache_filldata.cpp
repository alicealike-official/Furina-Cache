// DCache v2.1：共享行缓冲的分配、反压、按序重放和归还。
#include "DCacheMSHRShared.hpp"
#include <array>
#include <cassert>
#include <iostream>

using namespace dcache;
using Mshr = DCacheMSHRShared;

// 每个地址和字都不同，错误地用 Entry ID 当数据槽号会读到不同的数据。
static Line originalLine(int entry) {
    Line line{};
    for (int word = 0; word < WORDS_PER_BLOCK; ++word)
        line[word] = 0x11220000u | Word(entry << 8) | Word(word);
    return line;
}

// 分配不同组的读 Miss，CPU ID 与读总线 ID 分属两个空间。
static void allocateAndSend(Mshr& model, int entry) {
    model.alloc_req = {true, 3, entry, 0, false, 0, 0, CpuId(entry + 16)};
    model.tick();
    model.alloc_req = {};
    const auto request = model.sendReq();
    assert(request.en && request.entry == entry && request.id == BusId(entry));
    assert(request.addr == DEFAULT_GEOMETRY.blockAddr(3, entry));
    model.mem_rd_ready = true;
    model.tick();
    model.mem_rd_ready = false;
    assert(model.entry(entry).state == Mshr::State::MISS_WAIT);
    assert(model.entry(entry).fillSlot == -1);
}

// 在 fill 被阻塞的情况下接收一笔响应，不消耗已有的填充候选。
static void acceptLine(Mshr& model, int entry) {
    assert(model.memReadRespReady());
    model.mem_rd_resp = {true, BusId(entry), originalLine(entry)};
    model.tick();
    model.mem_rd_resp = {};
    const int slot = model.entry(entry).fillSlot;
    assert(slot >= 0 && slot < model.fillSlotCount());
    assert(model.fillSlot(slot).valid && model.fillSlot(slot).owner == entry);
    assert(model.fillSlot(slot).line == originalLine(entry));
}

// 16 笔读都能发出。倒序返回、交叉填充和重放，核对每个 ID 的数据和唯一性。
static void reverseResponses(int capacity) {
    Mshr model(DEFAULT_GEOMETRY, capacity);
    constexpr int entries = Mshr::ENTRY_COUNT;
    for (int entry = 0; entry < entries; ++entry) allocateAndSend(model, entry);
    assert(model.full() && model.occupiedFillSlots() == 0);

    int next = entries - 1;
    for (int index = 0; index < capacity; ++index) {
        acceptLine(model, next);
        if (capacity == entries) assert(model.entry(next).fillSlot == next);
        --next;
    }
    assert(!model.memReadRespReady() && model.occupiedFillSlots() == capacity);

    std::array<bool, entries> filled{}, replayed{};
    model.replay_ready = true;
    for (int cycle = 0; cycle < 100 && model.validEntries(); ++cycle) {
        if (next >= 0) model.mem_rd_resp = {true, BusId(next), originalLine(next)};
        const bool take = next >= 0 && model.memReadRespReady();
        const auto fill = model.fillReq();
        const auto replay = model.replayReq();
        const int before = model.occupiedFillSlots();
        if (fill.en) {
            assert(!filled[fill.entry] && !fill.dirty);
            assert(fill.line == originalLine(fill.entry));
            filled[fill.entry] = true;
        }
        if (replay.en) {
            assert(filled[replay.entry] && !replayed[replay.entry]);
            assert(replay.respID == CpuId(replay.entry + 16));
            assert(replay.rData == originalLine(replay.entry)[0]);
            replayed[replay.entry] = true;
        }
        model.tick();
        assert(model.occupiedFillSlots() == before + take - replay.en);
        if (take) {
            --next;
            model.mem_rd_resp = {};
        } else if (next >= 0) {
            assert(model.entry(next).state == Mshr::State::MISS_WAIT);
            assert(model.entry(next).fillSlot == -1);
        }
    }
    for (bool complete : replayed) assert(complete);
    assert(next == -1 && !model.validEntries() && !model.validSlots());
    assert(!model.occupiedFillSlots() && model.memReadRespReady());
}

// 前四笔占满数据槽后发出第五笔。挂起时追加写和读，响应握手时再追加一笔掩码写。
static void maskedHistory() {
    Mshr model;
    assert(model.fillSlotCount() == 4);
    for (int entry = 0; entry < 4; ++entry) {
        allocateAndSend(model, entry);
        acceptLine(model, entry);
    }
    assert(!model.memReadRespReady() && model.hasFree());
    constexpr int waiting = 4;
    allocateAndSend(model, waiting);
    const Line original = originalLine(waiting);
    model.mem_rd_resp = {true, waiting, original};
    const int firstSlot = model.entry(0).fillSlot;

    // 先完成 Entry 0 的 W2。内存响应继续等待，目标仍可合并写。
    const auto fill = model.fillReq();
    assert(fill.en && fill.entry == 0);
    model.merge_req = {true, waiting, true, 0x000000AAu, 0, 1, 0x1};
    model.tick();
    assert(model.entry(waiting).validCnt == 2);
    assert(model.entry(waiting).state == Mshr::State::MISS_WAIT);

    // Entry 0 的旧尾 Slot 和新读同拍，不能提前释放或改写原始行。
    model.replay_ready = true;
    const auto first = model.replayReq();
    assert(first.en && first.respID == 16 && first.rData == originalLine(0)[0]);
    model.merge_req = {true, 0, false, 0, 1, 2};
    model.tick();
    assert(model.entry(0).fillSlot == firstSlot && model.entry(0).replayCnt == 1);
    assert(!model.memReadRespReady() && model.fillSlot(firstSlot).owner == 0);

    // 真正释放的这一沿仍然没有空槽。第 5 笔读的中间版本应当只看到第一次写。
    const auto tail = model.replayReq();
    assert(tail.en && tail.respID == 2 && tail.rData == originalLine(0)[1]);
    model.merge_req = {true, waiting, false, 0, 0, 3};
    model.tick();
    assert(!model.entry(0).valid && !model.fillSlot(firstSlot).valid);
    assert(model.entry(waiting).state == Mshr::State::MISS_WAIT);
    assert(model.memReadRespReady() && model.occupiedFillSlots() == 3);

    // 恰好与响应同时提交的写仍按沿前 MISS_WAIT 合并。
    model.merge_req = {true, waiting, true, 0xBB00CC00u, 0, 4, 0xA};
    model.tick();
    model.mem_rd_resp = {};
    assert(model.entry(waiting).fillSlot == firstSlot);
    assert(model.fillSlot(firstSlot).owner == waiting && !model.memReadRespReady());
    assert(!model.match(3, waiting, true).mergeable);

    // FILL 后再追加读。其他条目也能依次填充和重放。
    model.merge_req = {true, waiting, false, 0, 0, 5};
    model.tick();
    model.merge_req = {};
    Line finalLine = original;
    finalLine[0] = 0xBB22CCAAu;
    const CpuId ids[] = {20, 1, 3, 4, 5};
    const Word data[] = {original[0], 0, 0x112204AAu, 0, finalLine[0]};
    int fills = 0, responses = 0;
    for (int cycle = 0; cycle < 40 && model.validEntries(); ++cycle) {
        const auto candidate = model.fillReq();
        if (candidate.en && candidate.entry == waiting) {
            assert(candidate.dirty && candidate.line == finalLine);
            ++fills;
        }
        const auto response = model.replayReq();
        if (response.en && response.entry == waiting) {
            assert(responses < 5 && response.respID == ids[responses]);
            assert(response.isWrite == (responses == 1 || responses == 3));
            if (!response.isWrite) assert(response.rData == data[responses]);
            ++responses;
        }
        if (model.entry(waiting).valid) assert(model.fillSlot(firstSlot).line == original);
        model.tick();
    }
    assert(fills == 1 && responses == 5);
    assert(!model.validEntries() && !model.validSlots() && !model.occupiedFillSlots());
}

// 复位清除占用和绑定，旧数据不参与下一次分配。
static void resetFullPool() {
    Mshr model;
    for (int entry = 0; entry < model.fillSlotCount(); ++entry) {
        allocateAndSend(model, entry);
        acceptLine(model, entry);
    }
    assert(!model.memReadRespReady());
    model.reset();
    assert(model.memReadRespReady() && !model.occupiedFillSlots());
    assert(!model.validEntries() && !model.validSlots() && model.checkInvariants());
    for (int index = 0; index < model.fillSlotCount(); ++index)
        assert(!model.fillSlot(index).valid && model.fillSlot(index).owner == -1);
    allocateAndSend(model, 0);
    acceptLine(model, 0);
}

int main() {
    for (int count = 1; count <= Mshr::ENTRY_COUNT; ++count) reverseResponses(count);
    maskedHistory();
    resetFullPool();
    std::cout << "DCache FillData tests passed\n";
}
