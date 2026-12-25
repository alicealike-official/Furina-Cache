// test_dcache_subword.cpp
// =============================================================
// F1 子字访问测试
//
// 覆盖：
//   S0 DCacheMem：W1 按字节掩码更新，dirty 保持
//   S1 DCacheMSHR / DCacheMSHRShared：带掩码的写历史视图和 fill 行合并
//   S2 DCacheTop：冷写缺失合并、字节写后整字读、重放结果
//   S3 DCacheTop：命中字节写后紧接整字读的 RAW 旁路
//   S4 DCacheTop：字节写脏行淘汰后的整行写回内容
// =============================================================

#include "DCacheTop.hpp"

#include <cassert>
#include <cstdint>
#include <deque>
#include <iostream>
#include <map>
#include <vector>

using namespace dcache;

struct SimpleMem {
    std::map<Addr, Line> mem;
    std::vector<std::pair<Addr, Line>> writes;
    int rdLatency = 2;
    int wrLatency = 2;

    struct RdPend { int remain; Addr addr; BusId id; };
    struct WrPend { int remain; BusId id; };
    std::deque<RdPend> rdPend;
    std::deque<WrPend> wrPend;

    bool rdRespValid = false;
    Line rdRespLine{};
    BusId rdRespId = 0;
    bool wrRespValid = false;
    BusId wrRespId = 0;

    Line readLine(Addr a) const {
        auto it = mem.find(a);
        if (it != mem.end()) return it->second;
        Line l{};
        for (int i = 0; i < WORDS_PER_BLOCK; ++i)
            l[i] = static_cast<Word>(a) + static_cast<Word>(i);
        return l;
    }

    void preload(Addr block, const Line& l) { mem[toBlockAddr(block)] = l; }

    void tick(bool rdV, Addr rdA, BusId rdId, bool rdR,
              bool wrV, Addr wrA, const Line& wrL, BusId wrId, bool wrR) {
        rdRespValid = false;
        wrRespValid = false;
        if (!rdPend.empty()) {
            if (--rdPend.front().remain <= 0) {
                rdRespValid = true;
                rdRespLine = readLine(rdPend.front().addr);
                rdRespId = rdPend.front().id;
                rdPend.pop_front();
            }
        }
        if (!wrPend.empty()) {
            if (--wrPend.front().remain <= 0) {
                wrRespValid = true;
                wrRespId = wrPend.front().id;
                wrPend.pop_front();
            }
        }
        if (rdV && rdR)
            rdPend.push_back(RdPend{ rdLatency, rdA, rdId });
        if (wrV && wrR) {
            mem[wrA] = wrL;
            writes.push_back({ wrA, wrL });
            wrPend.push_back(WrPend{ wrLatency, wrId });
        }
    }
};

struct CpuReq {
    Addr addr = 0;
    bool wr = false;
    Word wData = 0;
    CpuId id = 0;
    uint8_t size = 4;
    ByteMask wMask = FULL_WORD_MASK;
};

struct Harness {
    DCacheTop top;
    SimpleMem mem;
    std::deque<CpuReq> reqs;
    std::vector<DCacheTop::ReadResp> rdResps;
    std::vector<DCacheTop::WriteResp> wrResps;
    int cycles = 0;

    Harness() {
        top.memReadReq_ready = true;
        top.memWriteReq_ready = true;
        top.cpuReadResp_ready = true;
        top.cpuWriteResp_ready = true;
    }

    void submit(Addr a, bool wr, Word wd, CpuId id,
                uint8_t size = 4, ByteMask wMask = FULL_WORD_MASK) {
        assert(id < CPU_ID_LIMIT);
        reqs.push_back(CpuReq{ a, wr, wd, id, size, wMask });
    }

    void step() {
        if (!reqs.empty()) {
            const CpuReq& r = reqs.front();
            top.cpu_valid = true;
            top.cpu_addr = r.addr;
            top.cpu_wrEn = r.wr;
            top.cpu_wData = r.wData;
            top.cpu_size = r.size;
            top.cpu_wMask = r.wMask;
            top.cpu_id = r.id;
        } else {
            top.cpu_valid = false;
        }

        top.eval();
        const bool accepted = top.cpu_valid && top.cpu_ready;

        mem.tick(top.memReadReq_valid, top.memReadReq_addr, top.memReadReq_id,
                 top.memReadReq_ready,
                 top.memWriteReq_valid, top.memWriteReq_addr,
                 top.memWriteReq_line, top.memWriteReq_id,
                 top.memWriteReq_ready);

        top.memReadResp_valid = mem.rdRespValid;
        top.memReadResp_line = mem.rdRespLine;
        top.memReadResp_id = mem.rdRespId;
        top.memWriteResp_valid = mem.wrRespValid;
        top.memWriteResp_id = mem.wrRespId;

        top.tick();

        if (top.cpuReadResp_valid && top.cpuReadResp_ready)
            rdResps.push_back(DCacheTop::ReadResp{ top.cpuReadResp_rData,
                                                  top.cpuReadResp_id });
        if (top.cpuWriteResp_valid && top.cpuWriteResp_ready)
            wrResps.push_back(DCacheTop::WriteResp{ top.cpuWriteResp_id });

        if (accepted) reqs.pop_front();
        ++cycles;
    }

    template <typename Pred>
    bool runUntil(Pred pred, int maxCycles = 500) {
        for (int i = 0; i < maxCycles; ++i) {
            if (pred()) return true;
            step();
        }
        return pred();
    }
};

static void testCachememMask() {
    std::cout << "[S0] DCacheMem 掩码写 ... ";
    DCacheMem mem;
    mem.w2_req = DCacheMem::W2Req{ true, 0, 0, 0x10, false, {} };
    mem.w2_req.line[0] = 0xAABBCCDDu;
    mem.tick();
    mem.w2_req = DCacheMem::W2Req{};

    mem.w1_req = DCacheMem::W1Req{ true, 0, 0, 0, 0x11223344u, 0x2u };
    mem.tick();
    mem.w1_req = DCacheMem::W1Req{};
    assert(mem.getWord(0, 0, 0) == 0xAABB33DDu);
    assert(mem.getDirty(0, 0));

    // 写入字节值与旧值相同，dirty 仍必须置位
    mem.w2_req = DCacheMem::W2Req{ true, 0, 0, 0x10, false, {} };
    mem.w2_req.line[0] = 0xAABB33DDu;
    mem.tick();
    mem.w2_req = DCacheMem::W2Req{};
    mem.w1_req = DCacheMem::W1Req{ true, 0, 0, 0, 0x00003300u, 0x2u };
    mem.tick();
    mem.w1_req = DCacheMem::W1Req{};
    assert(mem.getWord(0, 0, 0) == 0xAABB33DDu);
    assert(mem.getDirty(0, 0));
    std::cout << "ok\n";
}

template <typename M>
static void testMshrMaskHistory(const char* name) {
    std::cout << "[S1] " << name << " 掩码历史 ... ";
    M m;
    const Tag T = 0x55;
    const int IDX = 2;
    const int WOFF = 1;
    const Line base = [] {
        Line l{};
        for (int i = 0; i < WORDS_PER_BLOCK; ++i)
            l[i] = 0x10000000u + static_cast<Word>(i);
        l[1] = 0x11223344u;
        return l;
    }();

    m.alloc_req = typename M::AllocReq{
        true, T, IDX, 0, false, 0, WOFF, 0, -1, FULL_WORD_MASK };
    m.tick();
    m.alloc_req = typename M::AllocReq{};

    auto mi = m.match(T, IDX, false);
    m.merge_req = typename M::MergeReq{
        true, mi.entry, true, 0x0000AA00u, WOFF, 1, 0x2u };
    m.tick();
    m.merge_req = typename M::MergeReq{};

    mi = m.match(T, IDX, false);
    m.merge_req = typename M::MergeReq{
        true, mi.entry, false, 0, WOFF, 2, FULL_WORD_MASK };
    m.tick();
    m.merge_req = typename M::MergeReq{};

    mi = m.match(T, IDX, false);
    m.merge_req = typename M::MergeReq{
        true, mi.entry, true, 0x0000CCDDu, WOFF, 3, 0x3u };
    m.tick();
    m.merge_req = typename M::MergeReq{};

    auto s = m.sendReq();
    assert(s.en);
    m.mem_rd_ready = true;
    m.tick();
    m.mem_rd_ready = false;

    m.mem_rd_resp = typename M::MemRdResp{ true, s.id, base };
    m.tick();
    m.mem_rd_resp = typename M::MemRdResp{};

    auto f = m.fillReq();
    assert(f.en && f.dirty);
    assert(f.line[WOFF] == 0x1122CCDDu);
    m.tick();

    auto r0 = m.replayReq();
    assert(r0.en && r0.rData == 0x11223344u);
    m.replay_ready = true;
    m.tick();
    m.replay_ready = false;

    auto r1 = m.replayReq();
    assert(r1.en && r1.isWrite);
    m.replay_ready = true;
    m.tick();
    m.replay_ready = false;

    auto r2 = m.replayReq();
    assert(r2.en && r2.rData == 0x1122AA44u);
    m.replay_ready = true;
    m.tick();
    m.replay_ready = false;

    auto r3 = m.replayReq();
    assert(r3.en && r3.isWrite);
    m.replay_ready = true;
    m.tick();
    m.replay_ready = false;

    assert(!m.match(T, IDX, false).hit);

    // 内存响应与带掩码 merge 同沿：新增 Slot 必须纳入 fill/replay
    {
        M m2;
        m2.alloc_req = typename M::AllocReq{
            true, T, IDX, 0, false, 0, WOFF, 10, -1, FULL_WORD_MASK };
        m2.tick();
        m2.alloc_req = typename M::AllocReq{};
        auto s2 = m2.sendReq();
        assert(s2.en);
        m2.mem_rd_ready = true;
        m2.tick();
        m2.mem_rd_ready = false;

        auto mi2 = m2.match(T, IDX, false);
        assert(mi2.mergeable && mi2.slotFree);
        m2.merge_req = typename M::MergeReq{
            true, mi2.entry, true, 0x0000AA00u, WOFF, 11, 0x2u };
        m2.mem_rd_resp = typename M::MemRdResp{ true, s2.id, base };
        m2.tick();
        m2.merge_req = typename M::MergeReq{};
        m2.mem_rd_resp = typename M::MemRdResp{};

        auto f2 = m2.fillReq();
        assert(f2.en && f2.dirty);
        assert(f2.line[WOFF] == 0x1122AA44u);
    }

    std::cout << "ok\n";
}

static void testCacheTopMissAndBypass() {
    std::cout << "[S2] DCacheTop 子字缺失合并与旁路 ... ";
    Harness h;
    const Addr A = 0x2000;
    Line l{};
    for (int i = 0; i < WORDS_PER_BLOCK; ++i)
        l[i] = 0x30000000u + static_cast<Word>(i);
    l[0] = 0x11223344u;
    h.mem.preload(A, l);
    h.mem.rdLatency = 6;

    // 冷写：只写字节 1（0x2 掩码），写入 0xAA
    h.submit(A, true, 0x0000AA00u, 1, 1, 0x2u);
    // 同线读：应合并进同一个 DCacheMSHR，看到写入后的字
    h.submit(A, false, 0, 2, 4, FULL_WORD_MASK);
    assert(h.runUntil([&] { return h.rdResps.size() >= 1 && h.wrResps.size() >= 1; }));
    assert(h.wrResps[0].id == 1);
    assert(h.rdResps[0].id == 2);
    assert(h.rdResps[0].rData == 0x1122AA44u);

    // 命中字节写：写字节 2 为 0xBB，紧跟整字读测试 RAW 掩码旁路
    h.submit(A, true, 0x00BB0000u, 3, 1, 0x4u);
    h.submit(A, false, 0, 4, 4, FULL_WORD_MASK);
    assert(h.runUntil([&] { return h.rdResps.size() >= 2 && h.wrResps.size() >= 2; }));
    assert(h.wrResps[1].id == 3);
    assert(h.rdResps[1].id == 4);
    assert(h.rdResps[1].rData == 0x11BBAA44u);
    std::cout << "ok\n";
}

static void testCacheTopDirtyEvict() {
    std::cout << "[S3] DCacheTop 字节写脏行写回 ... ";
    Harness h;
    const Addr bases[4] = { 0x1000, 0x2000, 0x3000, 0x4000 };
    for (int i = 0; i < 4; ++i) {
        Line l{};
        for (int o = 0; o < WORDS_PER_BLOCK; ++o)
            l[o] = 0x10000000u * static_cast<Word>(i + 1) + static_cast<Word>(o);
        l[0] = 0x55667788u + static_cast<Word>(i);
        h.mem.preload(bases[i], l);
    }

    // 先读入 way0 并写命中，再填其余三路，使 PLRU 在下一次缺失时选中脏行。
    h.submit(bases[0], false, 0, 10);
    assert(h.runUntil([&] { return h.rdResps.size() == 1; }));
    // 对 0x1000 的第 0 字做高字节写，成为脏行
    h.submit(bases[0], true, 0xAA000000u, 20, 1, 0x8u);
    assert(h.runUntil([&] { return !h.wrResps.empty(); }));

    for (int i = 1; i < 4; ++i) {
        const size_t before = h.rdResps.size();
        h.submit(bases[i], false, 0, static_cast<CpuId>(10 + i));
        assert(h.runUntil([&] { return h.rdResps.size() > before; }));
    }

    // 访问同 set 新行，触发脏行淘汰和整行写回
    const size_t rdBefore = h.rdResps.size();
    h.submit(0x5000, false, 0, 30);
    assert(h.runUntil([&] { return h.rdResps.size() > rdBefore; }, 200));
    assert(h.runUntil([&] { return !h.mem.writes.empty(); }, 300));
    assert(h.mem.writes[0].first == 0x1000);
    const Word old = 0x55667788u;
    const Word expected = (old & 0x00FFFFFFu) | 0xAA000000u;
    assert(h.mem.writes[0].second[0] == expected);
    std::cout << "ok\n";
}

int main() {
    std::cout << "=== subword access tests ===\n";
    testCachememMask();
    testMshrMaskHistory<DCacheMSHR>("DCacheMSHR");
    testMshrMaskHistory<DCacheMSHRShared>("DCacheMSHRShared");
    testCacheTopMissAndBypass();
    testCacheTopDirtyEvict();
    std::cout << "=== all subword tests passed ===\n";
    return 0;
}
