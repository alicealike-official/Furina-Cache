// test_dcache_mshr_shared.cpp
// =============================================================
// DCacheMSHRShared 单元测试（共享 Slot 池 + 动态 Entry + 链表追加）
//
// 覆盖：
//   S1 动态 Entry：8 条不同行各 1 个 Slot 可同时在途（突破原 4 Entry）
//   S2 共享 Slot：单 Entry 可超过原 4 Slot 上限，且链表顺序正确
//   S3 FILL 只读追加：重放期间新只读请求可挂到链表尾部；写请求仍不可合并
//   S4 同拍重放尾 Slot + 追加：Entry 不能释放，新 Slot 下一拍继续重放
//   S5 写合并历史视图：linked-list 顺序下 mergedData / replayReadData 正确
// =============================================================

#include "DCacheMSHRShared.hpp"

#include <cassert>
#include <iostream>

using namespace dcache;

static Line makeLine(Word base) {
    Line l{};
    for (int i = 0; i < WORDS_PER_BLOCK; ++i)
        l[i] = base + static_cast<Word>(i);
    return l;
}

static void tick(DCacheMSHRShared& m) {
    m.tick();
    assert(m.checkInvariants());
}

int main() {
    std::cout << "=== DCacheMSHRShared test ===\n";

    // S1: 8 条不同行同时存在
    {
        std::cout << "[S1] 动态 Entry ... ";
        DCacheMSHRShared m;
        for (int i = 0; i < 8; ++i) {
            m.alloc_req = DCacheMSHRShared::AllocReq{
                true, static_cast<Tag>(0x100 + i), i % NUM_SETS, i % NUM_WAYS,
                false, 0, i % WORDS_PER_BLOCK, static_cast<CpuId>(i), -1 };
            tick(m);
            m.alloc_req = DCacheMSHRShared::AllocReq{};
        }
        assert(m.validEntries() == 8);
        assert(m.validSlots() == 8);
        assert(m.hasFree());
        for (int i = 0; i < 8; ++i) {
            auto mi = m.match(static_cast<Tag>(0x100 + i), i % NUM_SETS);
            assert(mi.hit && mi.mergeable && mi.slotFree);
        }
        std::cout << "ok\n";
    }

    // S2: 单 Entry 持有 >4 个 Slot，重放顺序与数据正确
    {
        std::cout << "[S2] 单 Entry 共享多 Slot ... ";
        DCacheMSHRShared m;
        const Tag T = 0x200;
        const int IDX = 3;
        m.alloc_req = DCacheMSHRShared::AllocReq{ true, T, IDX, 0, false, 0, 0, 0, -1 };
        tick(m);
        m.alloc_req = DCacheMSHRShared::AllocReq{};
        for (int k = 1; k < 8; ++k) {
            auto mi = m.match(T, IDX, false);
            assert(mi.mergeable && mi.slotFree);
            m.merge_req = DCacheMSHRShared::MergeReq{
                true, mi.entry, false, 0, k, static_cast<CpuId>(k) };
            tick(m);
            m.merge_req = DCacheMSHRShared::MergeReq{};
        }
        assert(m.entry(0).validCnt == 8);
        assert(m.match(T, IDX, false).slotFree); // 还有 8 个共享空槽
        auto s = m.sendReq();
        assert(s.en);
        m.mem_rd_ready = true;
        tick(m);
        m.mem_rd_ready = false;
        const Line L = makeLine(0x1000);
        m.mem_rd_resp = DCacheMSHRShared::MemRdResp{ true, 0, L };
        tick(m);
        m.mem_rd_resp = DCacheMSHRShared::MemRdResp{};
        auto f = m.fillReq();
        assert(f.en && f.line == L);
        tick(m);
        for (int k = 0; k < 8; ++k) {
            auto r = m.replayReq();
            assert(r.en && r.entry == 0 && r.slot == k &&
                   r.respID == static_cast<CpuId>(k) && r.rData == L[k]);
            m.replay_ready = true;
            tick(m);
            m.replay_ready = false;
        }
        assert(!m.match(T, IDX).hit);
        assert(m.validSlots() == 0);
        std::cout << "ok\n";
    }

    // S3: FILL/重放期间只读追加；写请求不可在 FILL 合并
    {
        std::cout << "[S3] FILL 只读追加 ... ";
        DCacheMSHRShared m;
        const Tag T = 0x300;
        const int IDX = 4;
        m.alloc_req = DCacheMSHRShared::AllocReq{ true, T, IDX, 1, false, 0, 1, 1, -1 };
        tick(m);
        m.alloc_req = DCacheMSHRShared::AllocReq{};
        m.merge_req = DCacheMSHRShared::MergeReq{ true, 0, false, 0, 2, 2 };
        tick(m);
        m.merge_req = DCacheMSHRShared::MergeReq{};

        auto s = m.sendReq();
        assert(s.en && s.id == 0);
        m.mem_rd_ready = true;
        tick(m);
        m.mem_rd_ready = false;
        const Line L = makeLine(0x2000);
        m.mem_rd_resp = DCacheMSHRShared::MemRdResp{ true, 0, L };
        tick(m);
        m.mem_rd_resp = DCacheMSHRShared::MemRdResp{};
        auto f = m.fillReq();
        assert(f.en);
        tick(m);
        assert(m.entry(0).state == DCacheMSHRShared::State::FILL &&
               m.entry(0).fillDone);

        // 写请求在 FILL 不可合并；只读请求可合并
        assert(!m.match(T, IDX, true).mergeable);
        auto mi = m.match(T, IDX, false);
        assert(mi.mergeable && mi.slotFree);
        m.merge_req = DCacheMSHRShared::MergeReq{ true, mi.entry, false, 0, 3, 3 };
        tick(m);
        m.merge_req = DCacheMSHRShared::MergeReq{};
        assert(m.entry(0).validCnt == 3);

        // 重放期间再追加一条只读请求，应排在尾部
        auto r0 = m.replayReq();
        assert(r0.en && r0.respID == 1 && r0.rData == L[1]);
        m.replay_ready = true;
        tick(m);
        m.replay_ready = false;
        mi = m.match(T, IDX, false);
        assert(mi.mergeable && m.entry(0).validCnt == 3);
        m.merge_req = DCacheMSHRShared::MergeReq{ true, mi.entry, false, 0, 4, 4 };
        tick(m);
        m.merge_req = DCacheMSHRShared::MergeReq{};
        assert(m.entry(0).validCnt == 4);

        for (auto [expectedId, expectedWord] : {
                 std::pair<CpuId, int>{2, 2}, {3, 3}, {4, 4}}) {
            auto r = m.replayReq();
            assert(r.en && r.respID == expectedId && r.rData == L[expectedWord]);
            m.replay_ready = true;
            tick(m);
            m.replay_ready = false;
        }
        assert(!m.match(T, IDX).hit);
        std::cout << "ok\n";
    }

    // S4: 最后一个 Slot 重放的同一拍追加新 Slot，Entry 保持有效
    {
        std::cout << "[S4] 最后重放同拍追加 ... ";
        DCacheMSHRShared m;
        const Tag T = 0x400;
        const int IDX = 5;
        m.alloc_req = DCacheMSHRShared::AllocReq{ true, T, IDX, 2, false, 0, 0, 10, -1 };
        tick(m);
        m.alloc_req = DCacheMSHRShared::AllocReq{};
        auto s = m.sendReq();
        assert(s.en);
        m.mem_rd_ready = true;
        tick(m);
        m.mem_rd_ready = false;
        m.mem_rd_resp = DCacheMSHRShared::MemRdResp{ true, 0, makeLine(0x3000) };
        tick(m);
        m.mem_rd_resp = DCacheMSHRShared::MemRdResp{};
        auto f = m.fillReq();
        assert(f.en);
        tick(m);

        auto r0 = m.replayReq();
        assert(r0.en && r0.slot == 0);
        auto mi = m.match(T, IDX, false);
        assert(mi.mergeable && mi.slotFree);
        // 同一拍：重放 slot0 并且追加新 slot
        m.replay_ready = true;
        m.merge_req = DCacheMSHRShared::MergeReq{ true, 0, false, 0, 5, 11 };
        tick(m);
        m.replay_ready = false;
        m.merge_req = DCacheMSHRShared::MergeReq{};
        assert(m.entry(0).valid);
        assert(m.entry(0).validCnt == 2 && m.entry(0).replayCnt == 1);
        auto r1 = m.replayReq();
        assert(r1.en && r1.slot == 1 && r1.respID == 11);
        m.replay_ready = true;
        tick(m);
        m.replay_ready = false;
        assert(!m.match(T, IDX).hit);
        std::cout << "ok\n";
    }

    // S5: 写合并历史视图
    {
        std::cout << "[S5] 写合并历史视图 ... ";
        DCacheMSHRShared m;
        const Tag T = 0x500;
        const int IDX = 6;
        const int WOFF = 2;
        m.alloc_req = DCacheMSHRShared::AllocReq{ true, T, IDX, 3, false, 0, WOFF, 20, -1 };
        tick(m);
        m.alloc_req = DCacheMSHRShared::AllocReq{};
        auto mi = m.match(T, IDX, false);
        m.merge_req = DCacheMSHRShared::MergeReq{ true, mi.entry, true, 0xAAAAu, WOFF, 21 };
        tick(m);
        m.merge_req = DCacheMSHRShared::MergeReq{};
        mi = m.match(T, IDX, false);
        m.merge_req = DCacheMSHRShared::MergeReq{ true, mi.entry, false, 0, WOFF, 22 };
        tick(m);
        m.merge_req = DCacheMSHRShared::MergeReq{};

        auto s = m.sendReq();
        assert(s.en);
        m.mem_rd_ready = true;
        tick(m);
        m.mem_rd_ready = false;
        const Line L = makeLine(0x4000);
        m.mem_rd_resp = DCacheMSHRShared::MemRdResp{ true, 0, L };
        tick(m);
        m.mem_rd_resp = DCacheMSHRShared::MemRdResp{};
        auto f = m.fillReq();
        assert(f.en && f.dirty);
        Line exp = L;
        exp[WOFF] = 0xAAAAu;
        assert(f.line == exp);
        tick(m);

        auto r0 = m.replayReq();
        assert(r0.en && r0.respID == 20 && r0.rData == L[WOFF]);
        m.replay_ready = true;
        tick(m);
        m.replay_ready = false;
        auto r1 = m.replayReq();
        assert(r1.en && r1.isWrite && r1.respID == 21);
        m.replay_ready = true;
        tick(m);
        m.replay_ready = false;
        auto r2 = m.replayReq();
        assert(r2.en && r2.respID == 22 && r2.rData == 0xAAAAu);
        m.replay_ready = true;
        tick(m);
        m.replay_ready = false;
        assert(!m.match(T, IDX).hit);
        std::cout << "ok\n";
    }

    std::cout << "=== all DCacheMSHRShared tests passed ===\n";
    return 0;
}
