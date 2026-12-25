// test_icachetop.cpp -- ICacheTop 集成测试（64B 整行、只读、非共享 MSHR）
#include "ICacheTestbench.hpp"

using namespace icache_test;
using TB = FetchBench<ICacheTop>;

int main() {
    std::cout << "=== ICacheTop test ===\n";

    // T1: miss -> full-line replay -> second request hits same line
    {
        TB tb;
        requestAndExpect(tb, lineAddr(0, 1), 1);
        assert(tb.memReqs.size() == 1);
        assert(tb.memReqs[0].first == lineAddr(0, 1));
        assert(!tb.cpuResps.back().hit);
        assert(!tb.cpuResps.back().merged);

        // Wait a cycle for entry release / WayLock clear, then hit.
        tb.idle();
        requestAndExpect(tb, lineAddr(0, 1), 2);
        assert(tb.cpuResps.back().hit);
        assert(tb.memReqs.size() == 1);
        assert(tb.top.perf().cpuReads == 2);
        assert(tb.top.perf().readHits == 1);
    }

    // T2: two requests to same line merge into one MSHR entry; replay in order
    {
        TB tb;
        tb.memLatency = 12;
        assert(tb.submit(lineAddr(1, 2), 3));
        assert(tb.submit(lineAddr(1, 2), 4));
        assert(tb.waitForResponses(2));
        assert(tb.memReqs.size() == 1);
        assert(tb.cpuResps[0].id == 3);
        assert(tb.cpuResps[0].rData == makeLine(lineAddr(1, 2)));
        assert(!tb.cpuResps[0].hit && !tb.cpuResps[0].merged);
        assert(tb.cpuResps[1].id == 4);
        assert(tb.cpuResps[1].rData == makeLine(lineAddr(1, 2)));
        assert(!tb.cpuResps[1].hit && tb.cpuResps[1].merged);
        assert(tb.top.perf().mshrAllocs == 1);
        assert(tb.top.perf().mshrMerges == 1);
    }

    // T3: MSHR full backpressure, then release and continue; same-set victim eviction
    {
        TB tb;
        tb.memLatency = 8;
        // 4 distinct lines (all map to set 0 -> different tags) fill MSHR
        for (int i = 0; i < MSHR_ENTRIES; ++i)
            assert(tb.submit(lineAddr(0, i + 1), 8 + i));
        // Allow pipeline to allocate all entries.
        for (int i = 0; i < 6; ++i) tb.idle();

        // 满时先接收第 5 笔，下一拍在 Stage2 冻结，释放后只分配一次。
        assert(tb.top.mshr().full() && !tb.top.s2Valid());
        assert(tb.submit(lineAddr(0, 5), 12, 1));
        tb.idle();
        assert(tb.top.s2Stuck());
        assert(tb.waitForResponses(5, 1000));
        assert(tb.cpuResps.size() == 5);
        assert(tb.memReqs.size() == 5);
        // 不同 Cache 行的响应允许乱序；按 id 核对每个响应对应的整行数据。
        bool seen[5] = {false, false, false, false, false};
        for (const auto& r : tb.cpuResps) {
            assert(r.id >= 8 && r.id <= 12);
            const int i = static_cast<int>(r.id - 8);
            assert(!seen[i]);
            seen[i] = true;
            assert(r.rData == makeLine(lineAddr(0, i + 1)));
        }
        for (bool v : seen) assert(v);
        assert(tb.top.perf().evictions >= 1); // 5th line evicts one of 4 ways
    }

    // T4: response queue full causes Stage2/CPU backpressure; releasing ready drains
    {
        TB tb;
        // Prefill one line so later requests hit without memory traffic.
        requestAndExpect(tb, lineAddr(2, 7), 16);
        tb.idle();
        tb.respReady = false;
        // 队列与 Stage2 都占满后，下一笔请求保持到反压解除。
        const Addr hot = lineAddr(2, 7);
        for (int id = 0; id <= RESP_QUEUE_DEPTH; ++id)
            assert(tb.submit(hot, id, 1));
        const CpuId nextId = RESP_QUEUE_DEPTH + 1;
        assert(!tb.drive(true, hot, nextId));
        assert(tb.top.s2Stuck() && tb.top.readQueueSize() == RESP_QUEUE_DEPTH);
        tb.respReady = true;
        assert(tb.submit(hot, nextId));
        assert(tb.waitForResponses(RESP_QUEUE_DEPTH + 3));
    }

    // T5: read-first storage mode still functions for full-line fetch
    {
        TB tb;
        tb.top.setCacheReadFirst(true);
        requestAndExpect(tb, lineAddr(3, 9), 24);
        tb.idle();
        requestAndExpect(tb, lineAddr(3, 9), 25);
        assert(tb.cpuResps.back().hit);
    }

    // T6: alternate policy instantiations compile and basic reset/eval work
    {
        ICacheTopLru lru;
        ICacheTopFifo fifo;
        lru.reset();
        fifo.reset();
        assert(!lru.cpu_ready);
        assert(!fifo.cpu_ready);
    }

    // T7: 两个实例交替取同样的行，4 KiB 直接映射会冲突，8 KiB 可以同时驻留。
    {
        TB small(cache::Geometry{4096, 1});
        TB large(cache::Geometry{8192, 1});
        for (Addr block : {0x10fc0u, 0x11fc0u, 0x10fc0u}) {
            requestAndExpect(small, block, 1);
            requestAndExpect(large, block, 1);
        }
        assert(small.memReqs.size() == 3 && !small.cpuResps.back().hit);
        assert(large.memReqs.size() == 2 && large.cpuResps.back().hit);
    }

    checkDefaultPlru<ICacheTop>();

    std::cout << "=== all ICacheTop tests passed ===\n";
    return 0;
}
