#pragma once

#include "ICacheTop.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <deque>
#include <iostream>
#include <optional>
#include <utility>
#include <vector>

namespace icache_test {
using namespace icache;

// 给不同行和每个字生成可区分的数据，返回时逐字核对完整的 64B。
inline Line makeLine(Addr block) {
    Line data{};
    for (int word = 0; word < WORDS_PER_BLOCK; ++word)
        data[word] = block + Word(word * sizeof(Word));
    return data;
}

inline Addr lineAddr(int set, int tag) {
    return DEFAULT_GEOMETRY.blockAddr(tag, set);
}

// 固定槽和共享池共用同一个 CPU、内存时序和按 ID 检查的取指接口。
template<typename Top>
struct FetchBench {
    struct PendingMemResp {
        long long readyCycle;
        Line line;
        BusId id;
    };

    Top top;
    std::deque<PendingMemResp> pending;
    std::vector<std::pair<Addr, BusId>> memReqs;
    std::vector<typename Top::ReadResp> cpuResps;
    std::array<std::optional<Addr>, CPU_ID_LIMIT> outstanding{};
    std::optional<CpuId> heldResponse;
    long long cycle = 0;
    int memLatency = 4;
    bool respReady = true;
    bool memReady = true;
    bool holdMemResp = false;
    long long memRespStallCycles = 0;
    unsigned reorders = 0;

    explicit FetchBench(cache::Geometry geometry = DEFAULT_GEOMETRY) : top(geometry) {}

    // 按到期时间排队。新请求至少晚一拍返回，不能替换已经有效且被反压的响应。
    void queueRead() {
        const Addr addr = top.memReadReq_addr;
        const BusId id = top.memReadReq_id;
        assert(memLatency >= 1 && isLineAligned(addr));
        for (const auto& reply : pending) assert(reply.id != id);
        memReqs.emplace_back(addr, id);
        const long long due = cycle + memLatency;
        const auto pos = std::upper_bound(pending.begin(), pending.end(), due,
            [](long long time, const PendingMemResp& reply) { return time < reply.readyCycle; });
        if (pos != pending.end()) ++reorders;
        pending.insert(pos, {due, makeLine(addr), id});
    }

    // CPU 反压期间 ID 和数据保持不变，握手后才允许复用 ID。
    void checkResponse() {
        if (heldResponse) assert(top.cpuResp_valid && top.cpuResp_id == *heldResponse);
        if (!top.cpuResp_valid) return;
        const CpuId id = top.cpuResp_id;
        assert(id < CPU_ID_LIMIT && outstanding[id]);
        assert(top.cpuResp_rData == makeLine(*outstanding[id]));
        if (!top.cpuResp_ready) {
            heldResponse = id;
            return;
        }
        cpuResps.push_back({top.cpuResp_rData, id, top.cpuResp_hit, top.cpuResp_merged});
        heldResponse.reset();
        outstanding[id].reset();
    }

    // CPU 请求、CPU 响应和内存两条通道分别采样，返回本拍是否接收了新取指。
    bool drive(bool valid, Addr addr, CpuId id) {
        top.cpu_valid = valid;
        top.cpu_addr = addr;
        top.cpu_id = id;
        top.cpuResp_ready = respReady;
        top.memReadReq_ready = memReady;
        top.memReadResp_valid = !holdMemResp && !pending.empty() &&
                                pending.front().readyCycle <= cycle;
        if (top.memReadResp_valid) {
            top.memReadResp_id = pending.front().id;
            top.memReadResp_line = pending.front().line;
        }
        top.eval();

        const bool accepted = valid && top.cpu_ready;
        assert(top.cpu_ready == !top.s2Stuck());
        if (top.s2Stuck()) {
            assert(top.s2Valid() && top.cache().r1_req.en);
            assert(!top.cache().clr_req.en && !top.mshr().alloc_req.en && !top.mshr().merge_req.en);
        }
        if (accepted) {
            assert(id < CPU_ID_LIMIT && !outstanding[id]);
            outstanding[id] = addr;
        }
        checkResponse();
        if (top.memReadReq_valid && memReady) queueRead();
        if (top.memReadResp_valid) {
            if (top.memReadResp_ready) pending.pop_front();
            else ++memRespStallCycles;
        }
        top.tick();
        ++cycle;

        // 握手和提交可以同拍发生，尚未提交的请求只能有一笔。
        const auto& stats = top.perf();
        const auto commits = stats.readHits + stats.mshrAllocs + stats.mshrMerges;
        assert(stats.s1Accepted == commits + top.s2Valid());
        assert(stats.cpuStallCycles == stats.cpuStallS2Stuck);
        return accepted;
    }

    // 暂停发送新取指，内存和响应队列仍然推进。
    void idle() {
        drive(false, 0, 0);
    }

    // 持续驱动同一请求直到 CPU 握手。
    bool submit(Addr addr, CpuId id, int maxCycles = 300) {
        for (int wait = 0; wait < maxCycles; ++wait)
            if (drive(true, addr, id)) return true;
        return false;
    }

    // 等待已提交的请求返回，按 CPU 实际握手数统计。
    bool waitForResponses(size_t count, int maxCycles = 1000) {
        for (int wait = 0; wait < maxCycles && cpuResps.size() < count; ++wait) idle();
        return cpuResps.size() >= count;
    }
};

// 串行预热一条行，供后续的命中或替换场景使用。
template<typename Top>
void requestAndExpect(FetchBench<Top>& tb, Addr addr, CpuId id) {
    const size_t before = tb.cpuResps.size();
    assert(tb.submit(addr, id));
    assert(tb.waitForResponses(before + 1));
    assert(tb.cpuResps.size() == before + 1);
    assert(tb.cpuResps.back().id == id);
    assert(tb.cpuResps.back().rData == makeLine(addr));
}

// 同组依次填满四路，再命中 way0。下一次缺失时，FIFO、LRU、Tree-PLRU
// 分别淘汰 way0、way1、way2。重读原来的 way2 可从取指口区分默认策略。
template<typename Top>
void checkDefaultPlru() {
    FetchBench<Top> tb;
    for (int tag = 0; tag < 4; ++tag)
        requestAndExpect(tb, lineAddr(0, tag), tag);

    requestAndExpect(tb, lineAddr(0, 0), 4);
    assert(tb.cpuResps.back().hit);
    requestAndExpect(tb, lineAddr(0, 4), 5);
    assert(tb.memReqs.size() == 5);

    requestAndExpect(tb, lineAddr(0, 2), 6);
    assert(!tb.cpuResps.back().hit && tb.memReqs.size() == 6);
    assert(tb.memReqs.back().first == lineAddr(0, 2));
}

} // namespace icache_test
