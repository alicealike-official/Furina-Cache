// test_dcachetop_perf_matrix.cpp
// =============================================================
// C++ 参考模型性能矩阵
//
// 对应 verif_mshr/perf 的 DCache 微基准矩阵（27 组）：
//   - hit_read / hit_write / hit_mixed
//   - independent 串行 vs 连续提交，读延迟 1/8/32/128
//   - merge 每行 1/2/4 笔，读延迟 1/8/32/128
//   - dirty 持续脏淘汰，写确认延迟 1/8/32/128
//
// 同一个矩阵分别跑：
//   baseline : DCacheTop       （固定 4 Entry × 4 Slot 的原模型）
//   shared   : DCacheTopShared （共享 Slot 池 + 动态 Entry + 链表追加）
//
// 编译与运行（RefModel/v2.1 目录下）：
//   make run-dcache-perf-matrix
// =============================================================

#include "DCacheTop.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <deque>
#include <iomanip>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace dcache;

// -------------------------------------------------------------
// 地址 / 数据生成，与 verif_mshr/dcache_perf_sequence.sv 对齐
// -------------------------------------------------------------
static Addr addressOf(int setIndex, int tag, int wordIndex = 0) {
    return (static_cast<Addr>(tag) << (OFFSET_WIDTH + INDEX_WIDTH)) |
           (static_cast<Addr>(setIndex) << OFFSET_WIDTH) |
           (static_cast<Addr>(wordIndex) << 2);
}
static Addr coldAddress(int lineIndex, int wordIndex = 0) {
    return addressOf(lineIndex % NUM_SETS, 64 + lineIndex / NUM_SETS, wordIndex);
}
static Line initialLine(int lineIndex) {
    Line l{};
    for (int w = 0; w < WORDS_PER_BLOCK; ++w)
        l[w] = 0x65000000u + static_cast<Word>(lineIndex) * 256u + static_cast<Word>(w);
    return l;
}

struct PerfPlan {
    std::string scenario;
    std::string submission = "stream";
    int readLatency = 8;
    int writeLatency = 8;
    int groupSize = 1;
    int count = 256;

    std::string tag() const {
        return scenario + "_" + submission + "_r" + std::to_string(readLatency) +
               "_w" + std::to_string(writeLatency) + "_g" + std::to_string(groupSize);
    }
};

static std::vector<PerfPlan> policyProfiles() {
    std::vector<PerfPlan> v;
    auto add = [&](const std::string& scenario, int read, int count) {
        PerfPlan p;
        p.scenario = scenario;
        // 串行提交，排除 DCacheMSHR 合并/Way Lock 干扰，单独观察替换策略的命中率差异。
        p.submission = "serial";
        p.readLatency = read;
        p.writeLatency = 8;
        p.groupSize = 1;
        p.count = count;
        v.push_back(p);
    };
    // 热行保护场景：每 set 一条热行和不断流入的新冷行交错访问。
    add("policy_hot", 8, 4096);
    add("policy_hot", 32, 4096);
    // 加权随机场景：85% 访问 3 条热行，15% 访问 5 条冷行。
    add("policy_random", 8, 8192);
    add("policy_random", 32, 8192);
    return v;
}

static std::vector<PerfPlan> profiles() {
    std::vector<PerfPlan> v;
    auto add = [&](const std::string& scenario, const std::string& submission = "stream",
                   int read = 8, int write = 8, int group = 1, int count = 256) {
        PerfPlan p;
        p.scenario = scenario;
        p.submission = submission;
        p.readLatency = read;
        p.writeLatency = write;
        p.groupSize = group;
        p.count = count;
        v.push_back(p);
    };
    for (const char* s : {"hit_read", "hit_write", "hit_mixed"})
        add(s, "stream", 8, 8, 1, 1024);
    for (int latency : {1, 8, 32, 128}) {
        add("independent", "serial", latency);
        add("independent", "stream", latency);
        for (int group : {1, 2, 4})
            add("merge", "stream", latency, 8, group, 512);
        add("dirty", "stream", 8, latency, 1, 256);
    }
    return v;
}

struct CpuReq {
    Addr addr = 0;
    bool wr = false;
    Word wData = 0;
    CpuId id = 0;
};

struct Metrics {
    long long cpuCycles = 0;
    long long settledCycles = 0;
    double completionThroughput = 0.0;
    int requests = 0;
    int responses = 0;
    int hitCount = 0;
    int allocCount = 0;
    int mergeCount = 0;
    int memReads = 0;
    int memWrites = 0;
    int memReadAcks = 0;
    int memWriteAcks = 0;
    int cpuStallCycles = 0;
    int s2StallCycles = 0;
    int stallMshrFull = 0;
    int stallMergeBlocked = 0;
    int stallWbbFull = 0;
    int peakFill = 0;
    int readHoldCycles = 0;
    double meanFill = 0;
    int peakMshr = 0;
    int peakWbb = 0;
    double meanMshr = 0.0;
    double meanWbb = 0.0;
    std::vector<int> readLatencies;
    std::vector<int> writeLatencies;
    bool dataOk = true;

    static double meanOf(const std::vector<int>& v) {
        if (v.empty()) return 0.0;
        long long s = 0;
        for (int x : v) s += x;
        return static_cast<double>(s) / v.size();
    }
    static int maxOf(const std::vector<int>& v) {
        return v.empty() ? 0 : *std::max_element(v.begin(), v.end());
    }
};

// -------------------------------------------------------------
// 行为级整行 V-R 内存 + 性能观测
// -------------------------------------------------------------
template <typename Top>
class PerfHarness {
public:
    Top top;
    Metrics metrics;

    std::map<Addr, Line> backend;
    std::map<Addr, Line> arch;

    struct RdPend { long long due; Addr addr; BusId id; Line line; };
    struct WrPend { long long due; BusId id; };
    std::deque<RdPend> rdPend;
    std::deque<WrPend> wrPend;
    int memReadLatency = 8;
    int memWriteLatency = 8;

    long long cycle = 0;
    bool measuring = false;
    long long firstPresent = -1;
    long long lastResponse = -1;
    long long lastCompletion = -1;
    long long fillSum = 0;
    long long fillSumAtCompletion = 0;
    long long mshrSum = 0;
    long long wbbSum = 0;
    long long mshrSumAtCompletion = 0;
    long long wbbSumAtCompletion = 0;
    long long allResponses = 0;

    std::deque<CpuReq> source;
    bool serialMode = false;
    int outstanding = 0;
    bool pending[CPU_ID_LIMIT]{};
    long long acceptedAt[CPU_ID_LIMIT]{};
    Word expectedRead[CPU_ID_LIMIT]{};

    typename Top::PerfCounters basePerf{};

    explicit PerfHarness(int fillSlots)
        : top(fillSlots ? Top(DEFAULT_GEOMETRY, fillSlots) : Top()) {
        top.cpuReadResp_ready = true;
        top.cpuWriteResp_ready = true;
    }

    // ---------- 存储预置 ----------
    static Line defaultLine(Addr block) {
        Line l{};
        for (int w = 0; w < WORDS_PER_BLOCK; ++w)
            l[w] = static_cast<Word>(block) + static_cast<Word>(w);
        return l;
    }

    void preload(Addr addr, const Line& line) {
        const Addr block = toBlockAddr(addr);
        backend[block] = line;
        arch[block] = line;
    }

    Line backendLine(Addr addr) const {
        const Addr block = toBlockAddr(addr);
        auto it = backend.find(block);
        return it == backend.end() ? defaultLine(block) : it->second;
    }

    Line& archLine(Addr addr) {
        const Addr block = toBlockAddr(addr);
        auto it = arch.find(block);
        if (it == arch.end())
            it = arch.emplace(block, defaultLine(block)).first;
        return it->second;
    }

    // ---------- 行为级内存 ----------
    // 到期的队首保持 valid、ID 和整行快照，直到模型握手。
    void driveResponses() {
        top.memReadResp_valid = !rdPend.empty() && rdPend.front().due <= cycle;
        if (top.memReadResp_valid) {
            top.memReadResp_line = rdPend.front().line;
            top.memReadResp_id = rdPend.front().id;
        }
        top.memWriteResp_valid = !wrPend.empty() && wrPend.front().due <= cycle;
        if (top.memWriteResp_valid) top.memWriteResp_id = wrPend.front().id;
    }

    // 仅记录本拍握手的请求与响应，读响应反压不阻塞写确认。
    void memTick() {
        if (top.memReadResp_valid && top.memReadResp_ready) rdPend.pop_front();
        if (top.memWriteResp_valid) wrPend.pop_front();

        if (top.memReadReq_valid && top.memReadReq_ready) {
            const Addr addr = top.memReadReq_addr;
            rdPend.push_back({cycle + memReadLatency, addr, top.memReadReq_id, backendLine(addr)});
        }
        if (top.memWriteReq_valid && top.memWriteReq_ready) {
            backend[toBlockAddr(top.memWriteReq_addr)] = top.memWriteReq_line;
            wrPend.push_back({cycle + memWriteLatency, top.memWriteReq_id});
        }
    }

    // ---------- 资源 / 事件处理 ----------
    void sampleResources() {
        const int mshr = top.mshr().validEntries();
        const int wbb = top.wbb().occupiedCount();
        const int fill = top.mshr().occupiedFillSlots();
        metrics.peakFill = std::max(metrics.peakFill, fill);
        fillSum += fill;
        mshrSum += mshr;
        wbbSum += wbb;
        if (mshr > metrics.peakMshr) metrics.peakMshr = mshr;
        if (wbb > metrics.peakWbb) metrics.peakWbb = wbb;
    }

    void handleCpuResponse(bool isWrite, Word rData, CpuId id) {
        if (id >= CPU_ID_LIMIT || !pending[id]) {
            std::cerr << "unexpected CPU response id=" << id << "\n";
            std::abort();
        }
        if (!isWrite) {
            if (rData != expectedRead[id]) {
                std::cerr << "read data mismatch id=" << id << "\n";
                metrics.dataOk = false;
                std::abort();
            }
            if (measuring) {
                metrics.readLatencies.push_back(
                    static_cast<int>(cycle - acceptedAt[id]));
            }
        } else {
            if (measuring) {
                metrics.writeLatencies.push_back(
                    static_cast<int>(cycle - acceptedAt[id]));
            }
        }
        pending[id] = false;
        --outstanding;
        ++allResponses;
        if (measuring) {
            ++metrics.responses;
            lastResponse = cycle;
        }
    }

    void handleAccept(const CpuReq& r) {
        if (r.id >= CPU_ID_LIMIT || pending[r.id]) {
            std::cerr << "CPU ID reuse id=" << r.id << " at cycle " << cycle << "\n";
            std::abort();
        }
        pending[r.id] = true;
        acceptedAt[r.id] = cycle;
        Line& l = archLine(r.addr);
        const int word = decodeWordOff(r.addr);
        if (r.wr) {
            l[word] = r.wData;
        } else {
            expectedRead[r.id] = l[word];
        }
        ++outstanding;
        if (measuring) ++metrics.requests;
    }

    // ---------- 单拍 ----------
    void step() {
        top.memReadReq_ready = rdPend.size() < static_cast<size_t>(NUM_BUS_OUTSTANDING);
        // 写侧内存代理允许最多 NUM_BUS_OUTSTANDING(16) 笔未完成；原 WBB 自身
        // 最多只会发出 4 笔，共享 WBB 则可用满 16 个 Track ID。
        top.memWriteReq_ready = wrPend.size() < static_cast<size_t>(NUM_BUS_OUTSTANDING);

        const bool canPresent = !source.empty() && (!serialMode || outstanding == 0);
        CpuReq present{};
        if (canPresent) {
            present = source.front();
            top.cpu_valid = true;
            top.cpu_addr = present.addr;
            top.cpu_wrEn = present.wr;
            top.cpu_wData = present.wData;
            top.cpu_id = present.id;
        } else {
            top.cpu_valid = false;
            top.cpu_addr = 0;
            top.cpu_wrEn = false;
            top.cpu_wData = 0;
            top.cpu_id = 0;
        }

        driveResponses();
        top.eval();

        const bool acceptedNow = top.cpu_valid && top.cpu_ready;
        const bool cpuRdFire = top.cpuReadResp_valid && top.cpuReadResp_ready;
        const bool cpuWrFire = top.cpuWriteResp_valid && top.cpuWriteResp_ready;
        const Word cpuRdData = top.cpuReadResp_rData;
        const CpuId cpuRdId = top.cpuReadResp_id;
        const CpuId cpuWrId = top.cpuWriteResp_id;

        const bool memRdReqFire = top.memReadReq_valid && top.memReadReq_ready;
        const bool memWrReqFire = top.memWriteReq_valid && top.memWriteReq_ready;
        const bool memRdRespFire = top.memReadResp_valid && top.memReadResp_ready;
        const bool memWrRespFire = top.memWriteResp_valid;

        if (measuring && firstPresent < 0 && top.cpu_valid)
            firstPresent = cycle;
        if (measuring && firstPresent >= 0)
            sampleResources();

        memTick();
        top.tick();

        if (measuring) {
            if (memRdReqFire) ++metrics.memReads;
            if (memWrReqFire) ++metrics.memWrites;
            if (memRdRespFire) ++metrics.memReadAcks;
            if (memWrRespFire) ++metrics.memWriteAcks;
        }

        if (cpuRdFire) handleCpuResponse(false, cpuRdData, cpuRdId);
        if (cpuWrFire) handleCpuResponse(true, 0, cpuWrId);

        if (measuring && firstPresent >= 0 &&
            (cpuRdFire || cpuWrFire || memRdRespFire || memWrRespFire)) {
            lastCompletion = cycle;
            fillSumAtCompletion = fillSum;
            mshrSumAtCompletion = mshrSum;
            wbbSumAtCompletion = wbbSum;
        }

        if (acceptedNow) {
            handleAccept(present);
            if (!source.empty()) source.pop_front();
        }

        ++cycle;
    }

    bool isIdle() const {
        if (!source.empty()) return false;
        if (!rdPend.empty() || !wrPend.empty()) return false;
        if (top.mshr().validEntries() != 0) return false;
        if (top.wbb().occupiedCount() != 0) return false;
        if (top.s2Valid()) return false;
        if (top.readQueueSize() != 0 || top.writeQueueSize() != 0) return false;
        for (int id = 0; id < static_cast<int>(CPU_ID_LIMIT); ++id)
            if (pending[id]) return false;
        return true;
    }

    void drain() {
        int idleCount = 0;
        for (int limit = 0; limit < 20000; ++limit) {
            if (isIdle()) {
                if (++idleCount >= 2) return;
            } else {
                idleCount = 0;
            }
            step();
        }
        std::cerr << "drain timeout\n";
        std::abort();
    }

    // ---------- 预热辅助 ----------
    void warmAccess(Addr addr, bool wr = false, Word data = 0) {
        const CpuId id = CPU_ID_LIMIT - 1;
        assert(!pending[id]);
        source.push_back(CpuReq{ addr, wr, data, id });
        const long long target = allResponses + 1;
        for (int limit = 0; allResponses < target && limit < 100000; ++limit)
            step();
        assert(allResponses >= target);
        assert(!pending[id]);
    }

    // ---------- 测量窗口 ----------
    void beginMeasurement() {
        assert(!measuring);
        assert(isIdle());
        metrics = Metrics{};
        for (int id = 0; id < static_cast<int>(CPU_ID_LIMIT); ++id) pending[id] = false;
        outstanding = 0;
        basePerf = top.perf();
        cycle = 0;
        firstPresent = -1;
        lastResponse = -1;
        lastCompletion = -1;
        fillSum = fillSumAtCompletion = 0;
        mshrSum = wbbSum = mshrSumAtCompletion = wbbSumAtCompletion = 0;
        measuring = true;
    }

    void finishMeasurement() {
        int idleCount = 0;
        for (int limit = 0; limit < 2000000; ++limit) {
            if (isIdle()) {
                if (++idleCount >= 2) break;
            } else {
                idleCount = 0;
            }
            step();
        }
        assert(isIdle());
        measuring = false;

        const auto& p1 = top.perf();
        metrics.hitCount = static_cast<int>(
            (p1.readHits - basePerf.readHits) + (p1.writeHits - basePerf.writeHits));
        metrics.allocCount = static_cast<int>(p1.mshrAllocs - basePerf.mshrAllocs);
        metrics.mergeCount = static_cast<int>(p1.mshrMerges - basePerf.mshrMerges);
        metrics.memReads = static_cast<int>(p1.memReads - basePerf.memReads);
        metrics.memWrites = static_cast<int>(p1.memWrites - basePerf.memWrites);
        metrics.cpuStallCycles = static_cast<int>(p1.cpuStallCycles - basePerf.cpuStallCycles);
        metrics.s2StallCycles = static_cast<int>(p1.s2StallCycles - basePerf.s2StallCycles);
        metrics.stallMshrFull = static_cast<int>(p1.stallMshrFull - basePerf.stallMshrFull);
        metrics.stallMergeBlocked = static_cast<int>(p1.stallMergeBlocked - basePerf.stallMergeBlocked);
        metrics.stallWbbFull = static_cast<int>(p1.stallWbbFull - basePerf.stallWbbFull);

        assert(firstPresent >= 0);
        assert(lastResponse >= firstPresent);
        assert(lastCompletion >= firstPresent);
        metrics.cpuCycles = lastResponse - firstPresent + 1;
        metrics.settledCycles = lastCompletion - firstPresent + 1;
        metrics.completionThroughput =
            metrics.cpuCycles > 0
                ? static_cast<double>(metrics.responses) / metrics.cpuCycles
                : 0.0;
        metrics.readHoldCycles = static_cast<int>(p1.memRespHoldCycles - basePerf.memRespHoldCycles);
        metrics.meanFill = static_cast<double>(fillSumAtCompletion) / metrics.settledCycles;
        assert(metrics.memReadAcks == int(p1.memRespAccepted - basePerf.memRespAccepted));
        assert(!top.mshr().occupiedFillSlots());
        metrics.meanMshr =
            static_cast<double>(mshrSumAtCompletion) / metrics.settledCycles;
        metrics.meanWbb =
            static_cast<double>(wbbSumAtCompletion) / metrics.settledCycles;
    }
};

// -------------------------------------------------------------
// 每个 profile 的运行流程（对应 UVM sequence）
// -------------------------------------------------------------
template <typename Top>
static Metrics runProfile(const PerfPlan& plan, int fillSlots = 0) {
    PerfHarness<Top> h(fillSlots);
    h.memReadLatency = plan.readLatency;
    h.memWriteLatency = plan.writeLatency;

    auto prepareColdLines = [&](int lineCount) {
        for (int i = 0; i < lineCount; ++i)
            h.preload(coldAddress(i), initialLine(i));
    };

    auto warmHotLines = [&]() {
        for (int set = 0; set < 4; ++set) {
            h.preload(addressOf(set, 1), initialLine(set));
            h.warmAccess(addressOf(set, 1), false, 0);
        }
    };

    auto warmDirtyCache = [&]() {
        int lineIndex = 0;
        for (int set = 0; set < NUM_SETS; ++set) {
            for (int tag = 1; tag <= NUM_WAYS; ++tag) {
                h.preload(addressOf(set, tag), initialLine(1024 + lineIndex));
                h.warmAccess(addressOf(set, tag), true,
                             0xc1000000u + static_cast<Word>(lineIndex));
                ++lineIndex;
            }
        }
    };

    std::vector<CpuReq> reqs;
    if (plan.scenario == "hit_read" || plan.scenario == "hit_write" ||
        plan.scenario == "hit_mixed") {
        warmHotLines();
        for (int index = 0; index < plan.count; ++index) {
            const bool wr = plan.scenario == "hit_write" ||
                            (plan.scenario == "hit_mixed" && index % 2 != 0);
            reqs.push_back(CpuReq{
                addressOf(index % 4, 1, (index / 4) % WORDS_PER_BLOCK),
                wr, 0xb1000000u + static_cast<Word>(index),
                static_cast<CpuId>(index % CPU_ID_LIMIT) });
        }
    } else if (plan.scenario == "independent") {
        prepareColdLines(plan.count);
        for (int index = 0; index < plan.count; ++index) {
            reqs.push_back(CpuReq{
                coldAddress(index, index % WORDS_PER_BLOCK), false, 0,
                static_cast<CpuId>(index % CPU_ID_LIMIT) });
        }
    } else if (plan.scenario == "merge") {
        const int groups = plan.count / plan.groupSize;
        prepareColdLines(groups);
        for (int line = 0; line < groups; ++line) {
            for (int word = 0; word < plan.groupSize; ++word) {
                reqs.push_back(CpuReq{
                    coldAddress(line, word), false, 0,
                    static_cast<CpuId>(reqs.size() % CPU_ID_LIMIT) });
            }
        }
    } else if (plan.scenario == "dirty") {
        prepareColdLines(plan.count);
        warmDirtyCache();
        for (int index = 0; index < plan.count; ++index) {
            reqs.push_back(CpuReq{
                coldAddress(index), true,
                0xd2000000u + static_cast<Word>(index),
                static_cast<CpuId>(index % CPU_ID_LIMIT) });
        }
    } else if (plan.scenario == "policy_hot") {
        // 每轮每 set 八笔：热行 H0 与新冷行 C1..C4 交错。
        // 每轮冷行使用新 tag，保证每轮都产生真实未命中并触发淘汰；H0 被反复访问。
        const int perSetPerRound = 8;
        const int totalUnits = NUM_SETS * perSetPerRound;
        assert(plan.count % totalUnits == 0);
        const int rounds = plan.count / totalUnits;
        const int coldPerRound = 4;
        for (int set = 0; set < NUM_SETS; ++set) {
            for (int tag = 1; tag <= 1 + rounds * coldPerRound; ++tag) {
                const int lineIndex = set * 128 + tag;
                h.preload(addressOf(set, tag, 0), initialLine(lineIndex));
            }
            h.warmAccess(addressOf(set, 1, 0), false, 0);
        }
        for (int round = 0; round < rounds; ++round) {
            for (int set = 0; set < NUM_SETS; ++set) {
                for (int k = 0; k < coldPerRound; ++k) {
                    const int coldTag = 2 + round * coldPerRound + k;
                    reqs.push_back(CpuReq{
                        addressOf(set, 1, 0), false, 0,
                        static_cast<CpuId>(reqs.size() % CPU_ID_LIMIT) });
                    reqs.push_back(CpuReq{
                        addressOf(set, coldTag, 0), false, 0,
                        static_cast<CpuId>(reqs.size() % CPU_ID_LIMIT) });
                }
            }
        }
    } else if (plan.scenario == "policy_random") {
        // 每 set 3 条热行（tags 1..3）占 85%，5 条冷行（tags 4..8）占 15%。
        for (int set = 0; set < NUM_SETS; ++set) {
            for (int tag = 1; tag <= 8; ++tag) {
                const int lineIndex = set * 16 + tag;
                h.preload(addressOf(set, tag, 0), initialLine(lineIndex));
            }
            for (int tag = 1; tag <= 3; ++tag)
                h.warmAccess(addressOf(set, tag, 0), false, 0);
        }
        std::mt19937 rng(0xC0FFEE);
        for (int index = 0; index < plan.count; ++index) {
            const int set = static_cast<int>(rng() % NUM_SETS);
            const bool cold = (rng() % 100) < 15;
            const int tag = cold ? 4 + static_cast<int>(rng() % 5)
                                 : 1 + static_cast<int>(rng() % 3);
            const int word = static_cast<int>(rng() % WORDS_PER_BLOCK);
            reqs.push_back(CpuReq{
                addressOf(set, tag, word), false, 0,
                static_cast<CpuId>(reqs.size() % CPU_ID_LIMIT) });
        }
    } else {
        assert(false);
    }

    h.drain();
    h.serialMode = (plan.submission == "serial");
    h.beginMeasurement();
    for (const CpuReq& r : reqs) h.source.push_back(r);

    for (int limit = 0;
         (h.metrics.responses < plan.count || !h.isIdle()) && limit < 2000000;
         ++limit) {
        h.step();
    }
    h.finishMeasurement();

    assert(h.metrics.requests == plan.count);
    assert(h.metrics.responses == plan.count);
    assert(h.metrics.dataOk);
    assert(h.metrics.hitCount + h.metrics.allocCount + h.metrics.mergeCount == plan.count);
    assert(h.metrics.memReads == h.metrics.memReadAcks);
    assert(h.metrics.memWrites == h.metrics.memWriteAcks);

    if (plan.scenario == "merge") {
        const int groups = plan.count / plan.groupSize;
        assert(h.metrics.memReads == groups);
        assert(h.metrics.allocCount == groups);
        assert(h.metrics.hitCount + h.metrics.mergeCount == plan.count - groups);
    }
    if (plan.scenario == "independent") {
        assert(h.metrics.memReads == plan.count);
        assert(h.metrics.allocCount == plan.count);
        assert(h.metrics.mergeCount == 0);
    }
    if (plan.scenario.rfind("hit_", 0) == 0) {
        assert(h.metrics.hitCount == plan.count);
        assert(h.metrics.memReads == 0);
        assert(h.metrics.memWrites == 0);
        if (plan.submission == "stream")
            assert(h.metrics.cpuStallCycles == 0);
    }
    if (plan.scenario == "dirty") {
        assert(h.metrics.allocCount == plan.count);
        assert(h.metrics.memReads == plan.count);
        assert(h.metrics.memWrites == plan.count);
    }
    if (plan.scenario.rfind("policy_", 0) == 0) {
        assert(h.metrics.memWrites == 0);
        assert(h.metrics.memReads == h.metrics.allocCount);
    }
    if (plan.submission == "serial")
        assert(h.metrics.readLatencies.size() + h.metrics.writeLatencies.size() ==
               static_cast<size_t>(plan.count));
    if (plan.scenario == "dirty") {
        // 测量后的数据回读校验：命中最后一行的脏数据，或从后端取回已写回的旧行，
        // 两者都必须与按程序顺序维护的 arch 期望一致。
        for (int index = 0; index < plan.count; ++index)
            h.warmAccess(coldAddress(index), false, 0);
    }
    return h.metrics;
}

static void printHeader() {
    std::cout << std::left << std::setw(39) << "profile"
              << std::right << std::setw(8) << "cpuCyc"
              << std::setw(8) << "settled"
              << std::setw(9) << "req/cyc"
              << std::setw(8) << "stalls"
              << std::setw(7) << "mshrPk"
              << std::setw(9) << "mshrAvg"
              << std::setw(7) << "wbbPk"
              << std::setw(9) << "wbbAvg"
              << std::setw(7) << "latAvg"
              << std::setw(7) << "latMax"
              << std::setw(9) << "hits"
              << std::setw(7) << "alloc"
              << std::setw(7) << "merge"
              << std::setw(7) << "memR"
              << std::setw(7) << "memW"
              << "  mshrFull/mergeBlk/wbbFull  fillPk fillAvg rdHold\n";
}

static void printRow(const std::string& impl, const PerfPlan& plan,
                     const Metrics& m) {
    std::cout << std::left << std::setw(10) << impl
              << std::setw(29) << plan.tag()
              << std::right << std::setw(8) << m.cpuCycles
              << std::setw(8) << m.settledCycles
              << std::setw(9) << std::fixed << std::setprecision(5)
              << m.completionThroughput
              << std::setw(8) << m.cpuStallCycles
              << std::setw(7) << m.peakMshr
              << std::setw(9) << std::fixed << std::setprecision(3) << m.meanMshr
              << std::setw(7) << m.peakWbb
              << std::setw(9) << std::fixed << std::setprecision(3) << m.meanWbb
              << std::setw(7) << std::fixed << std::setprecision(1)
              << Metrics::meanOf(m.readLatencies.empty() ? m.writeLatencies : m.readLatencies)
              << std::setw(7) << Metrics::maxOf(m.readLatencies.empty() ? m.writeLatencies : m.readLatencies)
              << std::setw(9) << m.hitCount
              << std::setw(7) << m.allocCount
              << std::setw(7) << m.mergeCount
              << std::setw(7) << m.memReads
              << std::setw(7) << m.memWrites
              << std::setw(9) << m.stallMshrFull
              << "/" << m.stallMergeBlocked
              << "/" << m.stallWbbFull
              << std::setw(8) << m.peakFill
              << std::setw(8) << std::fixed << std::setprecision(3) << m.meanFill
              << std::setw(7) << m.readHoldCycles
              << "\n";
}

template <typename Top>
static std::vector<Metrics> runSuite(const std::string& impl, int fillSlots = 0) {
    std::cout << "\n=== " << impl << " ===\n";
    printHeader();
    std::vector<Metrics> out;
    for (const PerfPlan& plan : profiles()) {
        Metrics m = runProfile<Top>(plan, fillSlots);
        printRow(impl, plan, m);
        out.push_back(m);
    }
    return out;
}

static void printComparison(const std::string& label,
                            const std::vector<Metrics>& base,
                            const std::vector<Metrics>& other) {
    const auto plans = profiles();
    std::cout << "\n=== comparison (" << label << " vs baseline) ===\n";
    std::cout << std::left << std::setw(45) << "profile"
              << std::right << std::setw(12) << "baseCyc"
              << std::setw(12) << (label + "Cyc").substr(0, 12)
              << std::setw(12) << "cycRatio"
              << std::setw(12) << "baseThr"
              << std::setw(12) << "otherThr"
              << std::setw(12) << "baseStall"
              << std::setw(12) << "otherStall"
              << std::setw(14) << "baseMshrPk"
              << std::setw(14) << "otherMshrPk" << "\n";
    for (size_t i = 0; i < plans.size() && i < base.size() && i < other.size(); ++i) {
        const auto& b = base[i];
        const auto& o = other[i];
        const double ratio = static_cast<double>(b.cpuCycles) / o.cpuCycles;
        std::cout << std::left << std::setw(45) << plans[i].tag()
                  << std::right << std::setw(12) << b.cpuCycles
                  << std::setw(12) << o.cpuCycles
                  << std::setw(12) << std::fixed << std::setprecision(3) << ratio
                  << std::setw(12) << std::fixed << std::setprecision(5)
                  << b.completionThroughput
                  << std::setw(12) << o.completionThroughput
                  << std::setw(12) << b.cpuStallCycles
                  << std::setw(12) << o.cpuStallCycles
                  << std::setw(14) << b.peakMshr
                  << std::setw(14) << o.peakMshr << "\n";
    }
}

template <typename Top>
static std::vector<Metrics> runPolicySuite(const std::string& name) {
    std::cout << "\n=== policy: " << name << " ===\n";
    printHeader();
    std::vector<Metrics> out;
    for (const PerfPlan& plan : policyProfiles()) {
        Metrics m = runProfile<Top>(plan);
        printRow(name, plan, m);
        out.push_back(m);
    }
    return out;
}

static void printPolicyComparison(const std::vector<PerfPlan>& plans,
                                  const std::vector<std::string>& names,
                                  const std::vector<std::vector<Metrics>>& results) {
    std::cout << "\n=== replacement policy comparison ===\n";
    std::cout << std::left << std::setw(32) << "profile"
              << std::setw(8) << "policy"
              << std::right << std::setw(9) << "cpuCyc"
              << std::setw(9) << "settled"
              << std::setw(10) << "req/cyc"
              << std::setw(9) << "hit%"
              << std::setw(9) << "allocs"
              << std::setw(9) << "merges"
              << std::setw(9) << "memR"
              << std::setw(9) << "stalls"
              << std::setw(9) << "latAvg" << "\n";
    for (size_t p = 0; p < plans.size(); ++p) {
        for (size_t i = 0; i < names.size(); ++i) {
            const Metrics& m = results[i][p];
            const double hitPct = 100.0 * static_cast<double>(m.hitCount) / m.requests;
            const auto lat = m.readLatencies;
            std::cout << std::left << std::setw(32) << plans[p].tag()
                      << std::setw(8) << names[i]
                      << std::right << std::setw(9) << m.cpuCycles
                      << std::setw(9) << m.settledCycles
                      << std::setw(10) << std::fixed << std::setprecision(5)
                      << m.completionThroughput
                      << std::setw(9) << std::fixed << std::setprecision(2) << hitPct
                      << std::setw(9) << m.allocCount
                      << std::setw(9) << m.mergeCount
                      << std::setw(9) << m.memReads
                      << std::setw(9) << m.cpuStallCycles
                      << std::setw(9) << std::fixed << std::setprecision(1)
                      << Metrics::meanOf(lat) << "\n";
        }
    }
}

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "full";
    if (mode == "filldata") {
        // 固定使用共享 MSHR 和共享 WBB，只改变原始行容量。16 行时按 Entry 独占。
        for (int capacity : {16, 4, 2, 1})
            runSuite<DCacheTopAllShared>("fill" + std::to_string(capacity), capacity);
        return 0;
    }
    if (mode == "policy") {
        const auto plans = policyProfiles();
        std::vector<std::string> names = {"FIFO", "LRU", "PLRU"};
        std::vector<std::vector<Metrics>> results;
        results.push_back(runPolicySuite<DCacheTopFifo>("FIFO"));
        results.push_back(runPolicySuite<DCacheTopLru>("LRU"));
        results.push_back(runPolicySuite<DCacheTopPlru>("PLRU"));
        printPolicyComparison(plans, names, results);
        return 0;
    }
    std::vector<std::string> selected;
    if (mode == "baseline") selected = {"baseline"};
    else if (mode == "shared") selected = {"shared"};
    else if (mode == "wbb") selected = {"wbb"};
    else if (mode == "all") selected = {"all"};
    else if (mode == "both") selected = {"baseline", "shared"};
    else if (mode == "wbb-both") selected = {"baseline", "wbb"};
    else if (mode == "all-both") selected = {"baseline", "all"};
    else if (mode == "full") selected = {"baseline", "shared", "wbb", "all"};
    else {
        std::cerr << "usage: " << argv[0]
                  << " [baseline|shared|wbb|all|both|wbb-both|all-both|full|policy|filldata]\n";
        return 2;
    }

    std::map<std::string, std::vector<Metrics>> results;
    for (const std::string& impl : selected) {
        if (impl == "baseline")
            results[impl] = runSuite<DCacheTop>(impl);
        else if (impl == "shared")
            results[impl] = runSuite<DCacheTopShared>(impl);
        else if (impl == "wbb")
            results[impl] = runSuite<DCacheTopWbbShared>(impl);
        else if (impl == "all")
            results[impl] = runSuite<DCacheTopAllShared>(impl);
    }
    if (selected.size() > 1) {
        const auto& base = results[selected[0]];
        for (size_t i = 1; i < selected.size(); ++i)
            printComparison(selected[i], base, results[selected[i]]);
    }
    return 0;
}
