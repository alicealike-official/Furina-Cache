// test_wbb_shared.cpp
// =============================================================
// WriteBackBufferShared 单元测试
//
// 覆盖：
//   W1 基础 reserve -> push -> send -> memWriteResp 生命周期
//   W2 send 后释放数据槽，但 Track 仍占用且同地址查询继续命中
//   W3 数据槽 4 个可用完即 full；send 释放数据槽后可继续预留
//   W4 Track 表 16 项满时即使数据槽空闲也拒绝预留
//   W5 同一拍 send 释放的数据槽不旁路给同拍 reserve（沿前资源口径）
// =============================================================

#include "WriteBackBufferShared.hpp"

#include <cassert>
#include <iostream>

using namespace dcache;

static Line makeLine(Word base) {
    Line l{};
    for (int i = 0; i < WORDS_PER_BLOCK; ++i)
        l[i] = base + static_cast<Word>(i);
    return l;
}

static Addr block(int line) { return static_cast<Addr>(line) << OFFSET_WIDTH; }

static void tick(WriteBackBufferShared& w) {
    w.tick();
    assert(w.checkInvariants());
}

int main() {
    std::cout << "=== WriteBackBufferShared test ===\n";

    // W1/W2: 生命周期 + send 后释放数据槽但保留地址跟踪
    {
        std::cout << "[W1/W2] 生命周期与数据槽释放 ... ";
        WriteBackBufferShared w;
        const Addr A = block(1);
        w.rsv_req = { true, A };
        auto r = w.reserve();
        assert(r.ok && r.slot >= 0);
        const int dataSlot = r.slot;
        tick(w);
        w.rsv_req = {};
        assert(w.occupiedCount() == 1);
        assert(w.hasSameAddr(A));
        assert(w.track(0).occupied && w.track(0).reserved);

        w.push_req = { true, dataSlot, makeLine(0x1000) };
        tick(w);
        w.push_req = {};
        assert(w.track(0).loaded && !w.track(0).reserved);
        assert(w.dataSlot(dataSlot).loaded);

        w.mem_wr_ready = true;
        auto s = w.sendReq();
        assert(s.en && s.id == 0 && s.addr == A);
        assert(s.data == makeLine(0x1000));
        tick(w);
        w.mem_wr_ready = false;
        assert(w.track(0).issued && w.track(0).dataSlot == -1);
        assert(!w.dataSlot(dataSlot).reserved && !w.dataSlot(dataSlot).loaded);
        assert(w.hasSameAddr(A)); // 已发出但未响应，地址仍占用

        // 数据槽已释放，可以开始第二笔不同地址
        const Addr B = block(2);
        w.rsv_req = { true, B };
        auto r2 = w.reserve();
        assert(r2.ok && r2.slot == dataSlot);
        tick(w);
        w.rsv_req = {};
        assert(w.occupiedCount() == 2);
        assert(w.hasSameAddr(A) && w.hasSameAddr(B));

        // 写响应按 Track ID 释放
        w.mem_wr_resp = { true, 0 };
        tick(w);
        w.mem_wr_resp = {};
        assert(w.occupiedCount() == 1);
        assert(!w.hasSameAddr(A));
        assert(w.hasSameAddr(B));
        std::cout << "ok\n";
    }

    // W3: 数据槽耗尽即 full，send 后可继续
    {
        std::cout << "[W3] 数据槽耗尽 ... ";
        WriteBackBufferShared w;
        for (int i = 0; i < WriteBackBufferShared::DATA_SLOTS; ++i) {
            assert(w.reserveOk());
            w.rsv_req = { true, block(10 + i) };
            tick(w);
            w.rsv_req = {};
        }
        assert(!w.reserveOk() && w.full());
        // 预留一个 push 并 send，释放数据槽
        w.push_req = { true, 0, makeLine(0x2000) };
        tick(w);
        w.push_req = {};
        assert(!w.reserveOk()); // 仍无空闲数据槽
        w.mem_wr_ready = true;
        auto s = w.sendReq();
        assert(s.en);
        tick(w);
        w.mem_wr_ready = false;
        assert(w.reserveOk() && !w.full());
        std::cout << "ok\n";
    }

    // W4: Track 表满
    {
        std::cout << "[W4] Track 表满 ... ";
        WriteBackBufferShared w;
        for (int i = 0; i < WriteBackBufferShared::TRACK_ENTRIES; ++i) {
            assert(w.reserveOk());
            w.rsv_req = { true, block(100 + i) };
            auto r = w.reserve();
            const int d = r.slot;
            tick(w);
            w.rsv_req = {};
            w.push_req = { true, d, makeLine(0x3000 + i) };
            tick(w);
            w.push_req = {};
            w.mem_wr_ready = true;
            auto s = w.sendReq();
            assert(s.en);
            tick(w);
            w.mem_wr_ready = false;
        }
        assert(w.occupiedCount() == WriteBackBufferShared::TRACK_ENTRIES);
        assert(w.freeDataSlot() >= 0); // 数据槽已全部释放
        assert(!w.reserveOk() && w.full()); // 但 Track 表满
        std::cout << "ok\n";
    }

    // W5: 同拍 send 释放的数据槽不旁路同拍 reserve
    {
        std::cout << "[W5] 同拍释放不旁路预留 ... ";
        WriteBackBufferShared w;
        // 占满 4 个数据槽，其中一个已 loaded 等待 send
        for (int i = 0; i < WriteBackBufferShared::DATA_SLOTS; ++i) {
            w.rsv_req = { true, block(200 + i) };
            auto r = w.reserve();
            const int d = r.slot;
            tick(w);
            w.rsv_req = {};
            if (i == 0) {
                w.push_req = { true, d, makeLine(0x4000) };
                tick(w);
                w.push_req = {};
            }
        }
        assert(w.full());
        w.mem_wr_ready = true;
        auto s = w.sendReq();
        assert(s.en);
        // 同拍尝试 reserve：沿前无空闲数据槽，必须失败
        w.rsv_req = { true, block(300) };
        tick(w);
        w.rsv_req = {};
        w.mem_wr_ready = false;
        assert(w.occupiedCount() == WriteBackBufferShared::DATA_SLOTS);
        assert(w.hasSameAddr(block(300)) == false);
        // 下一拍才能使用刚释放的数据槽
        assert(w.reserveOk());
        std::cout << "ok\n";
    }

    std::cout << "=== all WriteBackBufferShared tests passed ===\n";
    return 0;
}
