// test_icachetop_shared.cpp -- 共享池 ICacheTopShared 集成测试
#include "ICacheTestbench.hpp"

using namespace icache_test;
using TB = FetchBench<ICacheTopShared>;

int main() {
    std::cout << "=== ICacheTopShared test ===\n";

    // T1: miss -> full-line replay -> second request hits same line
    {
        TB tb;
        requestAndExpect(tb, lineAddr(0, 1), 1);
        assert(tb.memReqs.size() == 1);
        assert(!tb.cpuResps.back().hit && !tb.cpuResps.back().merged);
        assert(tb.top.perf().memReads == 1);
        assert(tb.top.perf().memRespAccepted == 1);

        tb.idle();
        requestAndExpect(tb, lineAddr(0, 1), 2);
        assert(tb.cpuResps.back().hit);
        assert(tb.memReqs.size() == 1);
        assert(tb.top.perf().cpuReads == 2);
        assert(tb.top.perf().readHits == 1);
        assert(tb.top.mshr().validEntries() == 0);
        assert(tb.top.mshr().occupiedFillSlots() == 0);
    }

    // T2: same-line merge in shared slot chain; replay in order
    {
        TB tb;
        tb.memLatency = 12;
        assert(tb.submit(lineAddr(1, 2), 3));
        assert(tb.submit(lineAddr(1, 2), 4));
        assert(tb.waitForResponses(2));
        assert(tb.memReqs.size() == 1);
        assert(tb.cpuResps[0].id == 3 && tb.cpuResps[0].rData == makeLine(lineAddr(1, 2)));
        assert(tb.cpuResps[1].id == 4 && tb.cpuResps[1].rData == makeLine(lineAddr(1, 2)));
        assert(!tb.cpuResps[0].merged && tb.cpuResps[1].merged);
        assert(tb.top.perf().mshrAllocs == 1);
        assert(tb.top.perf().mshrMerges == 1);
    }

    // T3: max entries = slot count (8); 8 distinct lines send 8 reads; only
    //     2 FillData slots fill, remaining responses are backpressured via
    //     memReadResp_ready=0 and later accepted.
    {
        TB tb;
        tb.memLatency = 1;
        tb.holdMemResp = true;
        for (int i = 0; i < MSHR_SHARED_ENTRY_COUNT; ++i)
            assert(tb.submit(lineAddr(i, i + 1), 8 + i));
        for (int i = 0; i < 20; ++i) tb.idle();
        assert(tb.memReqs.size() == MSHR_SHARED_ENTRY_COUNT);
        assert(tb.top.mshr().validEntries() == MSHR_SHARED_ENTRY_COUNT);
        assert(tb.top.mshr().validSlots() == MSHR_SHARED_SLOTS);
        assert(tb.top.mshr().full());

        tb.holdMemResp = false;
        assert(tb.waitForResponses(MSHR_SHARED_ENTRY_COUNT));
        assert(tb.cpuResps.size() == MSHR_SHARED_ENTRY_COUNT);
        assert(tb.memRespStallCycles > 0);
        assert(tb.top.perf().memReads == MSHR_SHARED_ENTRY_COUNT);
        assert(tb.top.perf().memRespAccepted == MSHR_SHARED_ENTRY_COUNT);

        bool seen[MSHR_SHARED_ENTRY_COUNT] = {};
        for (const auto& r : tb.cpuResps) {
            assert(r.id >= 8 && r.id < 8 + MSHR_SHARED_ENTRY_COUNT);
            const int i = static_cast<int>(r.id - 8);
            assert(!seen[i]);
            seen[i] = true;
            assert(r.rData == makeLine(lineAddr(i, i + 1)));
        }
        for (bool v : seen) assert(v);
        assert(tb.top.mshr().validEntries() == 0);
        assert(tb.top.mshr().occupiedFillSlots() == 0);
    }

    // T4: a single line can use all 8 shared slots in the top-level path
    {
        TB tb;
        tb.memLatency = 12;
        const Addr sharedLine = lineAddr(2, 3);
        for (int i = 0; i < MSHR_SHARED_SLOTS; ++i)
            assert(tb.submit(sharedLine, 16 + i));
        assert(tb.waitForResponses(MSHR_SHARED_SLOTS));
        assert(tb.memReqs.size() == 1);
        assert(tb.top.perf().mshrAllocs == 1);
        assert(tb.top.perf().mshrMerges == MSHR_SHARED_SLOTS - 1);
        for (int i = 0; i < MSHR_SHARED_SLOTS; ++i) {
            assert(tb.cpuResps[i].id == static_cast<CpuId>(16 + i));
            assert(tb.cpuResps[i].rData == makeLine(sharedLine));
        }
        assert(tb.top.mshr().validSlots() == 0);
        assert(tb.top.mshr().occupiedFillSlots() == 0);
    }

    // T5: alternate policies compile and reset
    {
        ICacheTopSharedLru lru;
        ICacheTopSharedFifo fifo;
        lru.reset();
        fifo.reset();
        assert(!lru.cpu_ready && !fifo.cpu_ready);
        assert(!lru.memReadResp_ready && !fifo.memReadResp_ready);
    }

    checkDefaultPlru<ICacheTopShared>();

    std::cout << "=== all ICacheTopShared tests passed ===\n";
    return 0;
}
