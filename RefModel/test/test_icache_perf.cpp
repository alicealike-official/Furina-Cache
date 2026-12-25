// test_icache_perf.cpp -- ICache 非共享基线 vs 共享池方案 B 性能对照
#include "ICacheTop.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <deque>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

using namespace icache;

static Addr lineAddr(int set, int tag) {
    return (static_cast<Addr>(tag) << (INDEX_WIDTH + OFFSET_WIDTH)) |
           (static_cast<Addr>(set) << OFFSET_WIDTH);
}

static Addr coldAddr(int index) {
    return lineAddr(index % NUM_SETS, 64 + index / NUM_SETS);
}

static Line lineFor(Addr addr) {
    Line l{};
    const Word base = static_cast<Word>(addr >> OFFSET_WIDTH);
    for (int i = 0; i < WORDS_PER_BLOCK; ++i)
        l[i] = base * 256u + static_cast<Word>(i);
    return l;
}

static int occupiedFill(const ICacheMSHR&) { return 0; }
static int occupiedFill(const ICacheMSHRShared& m) {
    return m.occupiedFillSlots();
}

struct Metrics {
    long long cycles = 0;
    int requests = 0;
    int responses = 0;
    int hitCount = 0;
    int allocCount = 0;
    int mergeCount = 0;
    int memReads = 0;
    int memRespAccepted = 0;
    int cpuStallCycles = 0;
    int s2StallCycles = 0;
    int stallMshrFull = 0;
    int stallNoWay = 0;
    int stallMergeBlocked = 0;
    int stallRespFull = 0;
    int memRespStallCycles = 0;
    int peakEntries = 0;
    int peakSlots = 0;
    int peakFillSlots = 0;
    double throughput = 0.0;
};

struct CpuReq {
    Addr addr = 0;
    CpuId id = 0;
};

template <typename Top>
class Harness {
public:
    Top top;
    struct PendingResp {
        long long due;
        Line line;
        BusId id;
    };

    std::deque<CpuReq> source;
    std::deque<PendingResp> memPending;
    bool pending[CPU_ID_LIMIT]{};
    Line expected[CPU_ID_LIMIT]{};

    long long cycle = 0;
    int memLatency = 8;
    int outstanding = 0;
    long long totalResponses = 0;
    long long measAccepted = 0;
    long long measResponses = 0;
    long long measMemRespStalls = 0;
    bool measuring = false;
    long long firstPresent = -1;
    int peakEntries = 0;
    int peakSlots = 0;
    int peakFill = 0;

    typename Top::PerfCounters basePerf{};

    void step() {
        top.memReadReq_ready = memPending.size() <
            static_cast<size_t>(NUM_BUS_OUTSTANDING);

        bool present = false;
        CpuReq req{};
        if (!source.empty() && !pending[source.front().id]) {
            req = source.front();
            present = true;
            top.cpu_valid = true;
            top.cpu_addr = req.addr;
            top.cpu_id = req.id;
        } else {
            top.cpu_valid = false;
            top.cpu_addr = 0;
            top.cpu_id = 0;
        }
        top.cpuResp_ready = true;

        top.memReadResp_valid = false;
        if (!memPending.empty() && memPending.front().due <= cycle) {
            top.memReadResp_valid = true;
            top.memReadResp_line = memPending.front().line;
            top.memReadResp_id = memPending.front().id;
        }

        top.eval();

        if (measuring && firstPresent < 0 && present)
            firstPresent = cycle;
        if (measuring && firstPresent >= 0) {
            peakEntries = std::max(peakEntries, top.mshr().validEntries());
            peakSlots = std::max(peakSlots, top.mshr().validSlots());
            peakFill = std::max(peakFill, occupiedFill(top.mshr()));
        }

        const bool cpuAccept = top.cpu_valid && top.cpu_ready;
        const bool cpuRespFire = top.cpuResp_valid && top.cpuResp_ready;
        const CpuId respId = top.cpuResp_id;
        const Line respLine = top.cpuResp_rData;

        const bool memReqFire = top.memReadReq_valid && top.memReadReq_ready;
        const Addr memReqAddr = top.memReadReq_addr;
        const BusId memReqId = top.memReadReq_id;

        const bool memRespPresent = top.memReadResp_valid;
        const bool memRespFire = memRespPresent && top.memReadResp_ready;
        if (measuring && memRespPresent && !top.memReadResp_ready)
            ++measMemRespStalls;

        top.tick();

        if (memReqFire) {
            memPending.push_back(PendingResp{
                cycle + memLatency, lineFor(memReqAddr), memReqId });
        }
        if (memRespFire)
            memPending.pop_front();

        if (cpuRespFire) {
            if (respId >= CPU_ID_LIMIT || !pending[respId]) {
                std::cerr << "unexpected CPU response id=" << respId << "\n";
                std::abort();
            }
            if (respLine != expected[respId]) {
                std::cerr << "response data mismatch id=" << respId << "\n";
                std::abort();
            }
            pending[respId] = false;
            --outstanding;
            ++totalResponses;
            if (measuring) ++measResponses;
        }

        if (cpuAccept) {
            if (pending[req.id]) {
                std::cerr << "CPU ID reuse id=" << req.id << "\n";
                std::abort();
            }
            pending[req.id] = true;
            expected[req.id] = lineFor(req.addr);
            ++outstanding;
            source.pop_front();
            if (measuring) ++measAccepted;
        }

        ++cycle;
    }

    bool idle() const {
        if (!source.empty()) return false;
        if (!memPending.empty()) return false;
        if (top.mshr().validEntries() != 0) return false;
        if (top.mshr().validSlots() != 0) return false;
        if (top.s2Valid()) return false;
        if (top.readQueueSize() != 0) return false;
        if (outstanding != 0) return false;
        for (int i = 0; i < static_cast<int>(CPU_ID_LIMIT); ++i)
            if (pending[i]) return false;
        return true;
    }

    void drain() {
        int idleCount = 0;
        for (int i = 0; i < 200000; ++i) {
            if (idle()) {
                if (++idleCount >= 2) return;
            } else {
                idleCount = 0;
            }
            step();
        }
        std::cerr << "drain timeout\n";
        std::abort();
    }

    void warm(Addr addr) {
        const CpuId id = CPU_ID_LIMIT - 1;
        assert(!pending[id]);
        source.push_back(CpuReq{ addr, id });
        const long long want = totalResponses + 1;
        for (int i = 0; totalResponses < want && i < 10000; ++i)
            step();
        assert(totalResponses >= want);
        source.clear();
        drain();
    }

    Metrics run(const std::vector<CpuReq>& reqs, int latency) {
        assert(idle());
        source.assign(reqs.begin(), reqs.end());
        memLatency = latency;
        measuring = true;
        measAccepted = measResponses = 0;
        measMemRespStalls = 0;
        firstPresent = -1;
        peakEntries = peakSlots = peakFill = 0;
        basePerf = top.perf();
        const long long startCycle = cycle;

        int idleCount = 0;
        for (int i = 0; i < 2000000; ++i) {
            if (idle()) {
                if (++idleCount >= 2) break;
            } else {
                idleCount = 0;
            }
            step();
        }
        assert(idle());
        measuring = false;
        assert(measAccepted == static_cast<long long>(reqs.size()));
        assert(measResponses == static_cast<long long>(reqs.size()));

        Metrics m;
        m.cycles = cycle - startCycle;
        m.requests = static_cast<int>(measAccepted);
        m.responses = static_cast<int>(measResponses);
        const auto& p1 = top.perf();
        m.hitCount = static_cast<int>(p1.readHits - basePerf.readHits);
        m.allocCount = static_cast<int>(p1.mshrAllocs - basePerf.mshrAllocs);
        m.mergeCount = static_cast<int>(p1.mshrMerges - basePerf.mshrMerges);
        m.memReads = static_cast<int>(p1.memReads - basePerf.memReads);
        m.memRespAccepted =
            static_cast<int>(p1.memRespAccepted - basePerf.memRespAccepted);
        m.cpuStallCycles =
            static_cast<int>(p1.cpuStallCycles - basePerf.cpuStallCycles);
        m.s2StallCycles =
            static_cast<int>(p1.s2StallCycles - basePerf.s2StallCycles);
        m.stallMshrFull =
            static_cast<int>(p1.stallMshrFull - basePerf.stallMshrFull);
        m.stallNoWay =
            static_cast<int>(p1.stallNoWay - basePerf.stallNoWay);
        m.stallMergeBlocked =
            static_cast<int>(p1.stallMergeBlocked - basePerf.stallMergeBlocked);
        m.stallRespFull =
            static_cast<int>(p1.stallRespFull - basePerf.stallRespFull);
        m.memRespStallCycles = static_cast<int>(measMemRespStalls);
        m.peakEntries = peakEntries;
        m.peakSlots = peakSlots;
        m.peakFillSlots = peakFill;
        m.throughput = m.cycles > 0
            ? static_cast<double>(m.requests) / m.cycles : 0.0;
        return m;
    }
};

struct Plan {
    std::string name;
    int latency;
    int requests;
    int groupSize;
    bool hotHit;
};

static std::vector<Plan> plans() {
    std::vector<Plan> p;
    p.push_back({ "hit_1024", 8, 1024, 1, true });
    for (int lat : { 1, 8, 32, 128 })
        p.push_back({ "cold_ind_r" + std::to_string(lat), lat, 256, 1, false });
    // 内存一拍返回时，后续同行取指可以在 W2 和 Replay 期间追加。
    for (int lat : { 1, 8, 32 }) {
        for (int g : { 2, 4, 8 }) {
            p.push_back({ "merge_g" + std::to_string(g) + "_r" +
                          std::to_string(lat), lat, 512, g, false });
        }
    }
    return p;
}

static std::vector<CpuReq> makeReqs(const Plan& p) {
    std::vector<CpuReq> reqs;
    if (p.hotHit) {
        for (int i = 0; i < p.requests; ++i) {
            reqs.push_back({ lineAddr(i % 4, 1),
                             static_cast<CpuId>(i % CPU_ID_LIMIT) });
        }
    } else if (p.groupSize == 1) {
        for (int i = 0; i < p.requests; ++i) {
            reqs.push_back({ coldAddr(i),
                             static_cast<CpuId>(i % CPU_ID_LIMIT) });
        }
    } else {
        const int groups = p.requests / p.groupSize;
        for (int g = 0; g < groups; ++g) {
            const Addr a = coldAddr(g);
            for (int k = 0; k < p.groupSize; ++k) {
                reqs.push_back({ a,
                    static_cast<CpuId>((g * p.groupSize + k) % CPU_ID_LIMIT) });
            }
        }
    }
    return reqs;
}

template <typename Top>
static std::vector<Metrics> runAll(const std::vector<Plan>& ps,
                                   const std::string& tag) {
    std::vector<Metrics> out;
    for (const auto& p : ps) {
        Harness<Top> h;
        auto reqs = makeReqs(p);
        if (p.hotHit) {
            for (int i = 0; i < 4; ++i)
                h.warm(lineAddr(i, 1));
        }
        Metrics m = h.run(reqs, p.latency);
        out.push_back(m);
        std::cout << std::left << std::setw(18) << p.name
                  << std::setw(8) << tag
                  << " cycles=" << std::setw(8) << m.cycles
                  << " req=" << std::setw(5) << m.requests
                  << " tput=" << std::fixed << std::setprecision(4) << m.throughput
                  << " hits=" << m.hitCount
                  << " alloc=" << m.allocCount
                  << " merge=" << m.mergeCount
                  << " memR=" << m.memReads
                  << " memResp=" << m.memRespAccepted
                  << " cpuStall=" << m.cpuStallCycles
                  << " s2Stall=" << m.s2StallCycles
                  << " mshrFull=" << m.stallMshrFull
                  << " noWay=" << m.stallNoWay
                  << " mergeBlk=" << m.stallMergeBlocked
                  << " respFull=" << m.stallRespFull
                  << " memRespStall=" << m.memRespStallCycles
                  << " pkE=" << m.peakEntries
                  << " pkS=" << m.peakSlots
                  << " pkF=" << m.peakFillSlots
                  << "\n";
    }
    return out;
}

int main() {
    std::cout << "=== ICacheTop vs ICacheTopShared perf ===\n";
    auto ps = plans();
    std::cout << "--- non-shared baseline ---\n";
    auto base = runAll<ICacheTop>(ps, "base");
    std::cout << "--- shared pool scheme B ---\n";
    auto shared = runAll<ICacheTopShared>(ps, "shared");
    std::cout << "--- comparison ---\n";
    for (size_t i = 0; i < ps.size(); ++i) {
        const double ratio = base[i].cycles
            ? static_cast<double>(shared[i].cycles) / base[i].cycles : 0.0;
        std::cout << std::left << std::setw(18) << ps[i].name
                  << " base=" << std::setw(8) << base[i].cycles
                  << " shared=" << std::setw(8) << shared[i].cycles
                  << " ratio=" << std::fixed << std::setprecision(4) << ratio
                  << "\n";
    }
    return 0;
}
