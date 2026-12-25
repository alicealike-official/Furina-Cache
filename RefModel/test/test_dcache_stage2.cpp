// DCache v2.1：握手后请求只由 Stage2 负责，资源不足时保持，恢复后恰好提交一次。
#include "DCacheTop.hpp"
#include "SparseMemory.hpp"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <optional>
#include <random>
#include <vector>

using namespace dcache;

struct Access {
    Addr addr;
    bool write = false;
    Word data = 0;
    uint8_t size = 4;
};

struct Transfer {
    Addr addr;
    BusId id;
    uint64_t due;
    Line line{};
};

struct Expected {
    bool write;
    Word data;
    Addr addr;
};

template<class Top>
struct Bench {
    Top top;
    cache::SparseMemory memory;
    cache::SparseMemory expected;
    std::array<std::optional<Expected>, CPU_ID_LIMIT> pending{};
    std::vector<Transfer> reads, writes;
    std::optional<size_t> heldRead;
    std::mt19937 timing;
    bool randomTiming = false;
    bool returnReads = true;
    uint64_t cycle = 0, accepted = 0, completed = 0;
    unsigned readReorders = 0, writeReorders = 0;
    std::optional<CpuId> heldReadId, heldWriteId;
    Word heldData = 0;

    // CPU 侧按请求被接受的顺序维护一份独立字节视图。下游内存只在写响应时更新。
    Bench(bool readFirst, unsigned seed = 0) : timing(seed) {
        top.setCacheReadFirst(readFirst);
        top.memReadReq_ready = top.memWriteReq_ready = true;
        top.cpuReadResp_ready = top.cpuWriteResp_ready = true;
    }

    // 上游在握手前保持 payload。ID 从空闲池中取得，响应握手后才可复用。
    void offer(Access request) {
        assert(!top.cpu_valid);
        CpuId id = 0;
        while (id < CPU_ID_LIMIT && pending[id]) ++id;
        assert(id < CPU_ID_LIMIT);
        top.cpu_addr = request.addr;
        top.cpu_wrEn = request.write;
        top.cpu_size = request.size;
        top.cpu_wData = request.data;
        top.cpu_wMask = ((1u << request.size) - 1u) << (request.addr % 4);
        top.cpu_id = id;
        top.cpu_valid = true;
    }

    // 每笔读在接收沿固定预期值，避免后续写入影响已经在途的读。
    void remember() {
        const Addr addr = top.cpu_addr;
        assert(!pending[top.cpu_id]);
        if (top.cpu_wrEn) {
            uint8_t bytes[4]{};
            for (unsigned byte = 0; byte < top.cpu_size; ++byte)
                bytes[byte] = top.cpu_wData >> (8 * (addr % 4 + byte));
            expected.write(addr, bytes, top.cpu_size);
        }
        Word data = expected.readLine(toBlockAddr(addr))[decodeWordOff(addr)];
        pending[top.cpu_id] = Expected{top.cpu_wrEn, data, addr};
        ++accepted;
    }

    // 分开检查读写完成。同一 ID 不能返回两次，也不能串到另一响应通道。
    void complete(CpuId id, bool write, Word data = 0) {
        assert(id < CPU_ID_LIMIT && pending[id] && pending[id]->write == write);
        if (!write && data != pending[id]->data) {
            std::fprintf(stderr, "cycle=%llu id=%u addr=%08x got=%08x expected=%08x\n",
                         (unsigned long long)cycle, id, pending[id]->addr, data, pending[id]->data);
            std::abort();
        }
        pending[id].reset();
        ++completed;
    }

    // 每通道每拍最多返回一笔。只在选中时取一次行快照，避免等待期间被新到期的响应替换。
    void respond(std::vector<Transfer>& queue, bool write) {
        for (auto pos = queue.begin(); pos != queue.end(); ++pos) {
            if (pos->due > cycle) continue;
            if (pos != queue.begin()) {
                if (write) ++writeReorders;
                else ++readReorders;
            }
            if (write) {
                memory.writeLine(pos->addr, pos->line);
                top.memWriteResp_valid = true;
                top.memWriteResp_id = pos->id;
            } else {
                top.memReadResp_valid = true;
                top.memReadResp_id = pos->id;
                top.memReadResp_line = memory.readLine(pos->addr);
                heldRead = pos - queue.begin();
                return;
            }
            queue.erase(pos);
            break;
        }
    }

    // 已送到 CPU 但被反压的响应在下一个采样沿必须保持。
    void checkResponses() {
        if (heldReadId) {
            assert(top.cpuReadResp_valid && top.cpuReadResp_id == *heldReadId);
            assert(top.cpuReadResp_rData == heldData);
        }
        if (heldWriteId) assert(top.cpuWriteResp_valid && top.cpuWriteResp_id == *heldWriteId);
        heldReadId.reset();
        heldWriteId.reset();
        if (top.cpuReadResp_valid) {
            if (top.cpuReadResp_ready) complete(top.cpuReadResp_id, false, top.cpuReadResp_rData);
            else {
                heldReadId = top.cpuReadResp_id;
                heldData = top.cpuReadResp_rData;
            }
        }
        if (top.cpuWriteResp_valid) {
            if (top.cpuWriteResp_ready) complete(top.cpuWriteResp_id, true);
            else heldWriteId = top.cpuWriteResp_id;
        }
    }

    // 分别反压两个 CPU 响应口和内存请求口。定向测试直接控制各路 ready。
    void driveMemory() {
        if (randomTiming) {
            top.cpuReadResp_ready = timing() % 4 && cycle % 113 >= 12;
            top.cpuWriteResp_ready = timing() % 4 && cycle % 157 >= 20;
            top.memReadReq_ready = timing() % 4 && cycle % 97 >= 15;
            top.memWriteReq_ready = timing() % 3 && cycle % 331 >= 96;
        }
        top.memWriteResp_valid = false;
        top.memReadResp_valid = heldRead.has_value();
        if (!heldRead && returnReads) respond(reads, false);
        respond(writes, true);
    }

    // 冻结只阻止当前 CPU 请求提交，后台填充和内存应答可以独立推进。
    void step() {
        driveMemory();
        top.eval();
        const bool take = top.cpu_valid && top.cpu_ready;
        assert(top.cpu_ready == !top.s2Stuck());
        if (top.s2Stuck()) {
            assert(!take && top.s2Valid() && top.cache().r1_req.en);
            assert(!top.cache().w1_req.en && !top.cache().clr_req.en);
            assert(!top.mshr().alloc_req.en && !top.mshr().merge_req.en && !top.wbb().rsv_req.en);
        }

        // 后到的请求可以先返回，但当前响应只能在实际握手后出队。
        if (top.memReadResp_valid && top.memReadResp_ready) {
            reads.erase(reads.begin() + *heldRead);
            heldRead.reset();
        }

        // 检查总线 ID，同址写回未确认前不允许重读。
        if (top.memReadReq_valid && top.memReadReq_ready) {
            for (const auto& item : reads) assert(item.id != top.memReadReq_id);
            for (const auto& item : writes) assert(item.addr != top.memReadReq_addr);
            auto delay = randomTiming ? 1 + timing() % 57 : 3;
            reads.push_back({top.memReadReq_addr, top.memReadReq_id, cycle + delay});
        }
        if (top.memWriteReq_valid && top.memWriteReq_ready) {
            for (const auto& item : writes) assert(item.id != top.memWriteReq_id);
            auto delay = randomTiming ? 1 + timing() % 131 : 4;
            writes.push_back({top.memWriteReq_addr, top.memWriteReq_id, cycle + delay,
                              top.memWriteReq_line});
        }

        if (take) remember();
        checkResponses();
        top.tick();
        ++cycle;
        if (take) top.cpu_valid = false;

        // 已接收但还没有分配、合并或直接命中的请求，只能留在唯一的 Stage2 寄存器内。
        const auto& stats = top.perf();
        const auto commits = stats.readHits + stats.writeHits + stats.mshrAllocs + stats.mshrMerges;
        assert(accepted == stats.s1Accepted && accepted == commits + top.s2Valid());
        constexpr unsigned maxPending = MSHR_ENTRIES * MSHR_MAX_PENDING + 1 + 2 * RESP_QUEUE_DEPTH;
        assert(accepted >= completed && accepted - completed <= maxPending);
        assert(stats.cpuStallCycles == stats.cpuStallS2Stuck);
    }

    // 等待握手，等待期间不改变请求内容。
    void issue(Access request) {
        offer(request);
        unsigned elapsed = 0;
        while (top.cpu_valid) {
            step();
            if (++elapsed >= 10000) std::abort();
        }
    }

    // 核对排空后的全部 CPU 义务、总线事务、槽位和锁，再多跑几拍检查重复响应。
    void drain(bool waitForWbb = true) {
        for (unsigned elapsed = 0; elapsed < 20000; ++elapsed) {
            step();
            if (accepted != completed || top.cpu_valid || top.s2Valid() ||
                !reads.empty() || top.mshr().validEntries()) continue;
            if (waitForWbb && (!writes.empty() || top.wbb().occupiedCount())) continue;
            for (int tail = 0; tail < 4; ++tail) step();
            assert(!top.readQueueSize() && !top.writeQueueSize());
            assert(top.perf().memReads == top.perf().mshrAllocs);
            assert(top.perf().memReads == top.perf().memRespAccepted);
            assert(!heldRead && !top.mshr().occupiedFillSlots());
            for (const auto& slot : pending) assert(!slot);
            for (int set = 0; set < NUM_SETS; ++set)
                for (int way = 0; way < NUM_WAYS; ++way) assert(!top.locked(set, way));
            return;
        }
        std::abort();
    }
};

constexpr Addr hot = (NUM_SETS - 1) * BLOCK_SIZE;
constexpr Addr setStride = NUM_SETS * BLOCK_SIZE;

// 先把所有 Entry 占满，再送一个真正需要新 Entry 的 Miss。后一个请求不能覆盖它。
template<class Top>
void blockedMiss(bool readFirst, int entries) {
    Bench<Top> bench(readFirst);
    auto& top = bench.top;
    bench.returnReads = false;
    for (int index = 0; index < entries; ++index) bench.issue({Addr(index * BLOCK_SIZE)});
    for (int idle = 0; idle < 6; ++idle) bench.step();
    assert(top.mshr().full() && !top.s2Valid());
    bench.offer({hot, true, 0x11223344u});
    bench.step();
    assert(top.s2Valid());
    bench.offer({hot});
    for (int wait = 0; wait < 32; ++wait) {
        bench.step();
        assert(!top.cpu_ready);
        assert(top.stallReason() == Top::StallReason::MSHR_FULL);
    }
    bench.returnReads = true;
    bench.drain();
    assert(bench.completed == unsigned(entries + 2));
    assert(top.perf().memReads == unsigned(entries + 1));
}

// 整个组都已上锁，后续 Miss 只能等其中某一路真正解锁。
template<class Top>
void lockedSet(bool readFirst) {
    Bench<Top> bench(readFirst);
    bench.returnReads = false;
    for (int way = 0; way < NUM_WAYS; ++way) bench.issue({Addr(way * setStride)});
    for (int wait = 0; wait < 6; ++wait) bench.step();
    for (int way = 0; way < NUM_WAYS; ++way) assert(bench.top.locked(0, way));
    bench.offer({0x8000});
    bench.step();
    assert(bench.top.s2Valid());
    bench.step();
    assert(!bench.top.cpu_ready);
    assert(bench.top.s2Stuck());
    bench.returnReads = true;
    bench.drain();
    assert(bench.completed == 5 && bench.top.perf().memReads == 5);
}

// 响应队列已经满且 Stage2 为空。新架构最多多收一笔，恢复后只执行一次。
template<class Top>
void blockedResponse(bool readFirst, bool write) {
    Bench<Top> bench(readFirst);
    auto& top = bench.top;
    bench.issue({hot});
    bench.drain();
    top.cpuReadResp_ready = write;
    top.cpuWriteResp_ready = !write;
    for (int index = 0; index < RESP_QUEUE_DEPTH; ++index)
        bench.issue({hot, write, Word(100 + index)});
    for (int wait = 0; wait < 5; ++wait) bench.step();
    assert(!top.s2Valid());
    assert((write ? top.writeQueueSize() : top.readQueueSize()) == RESP_QUEUE_DEPTH);

    bench.offer({hot, !write, 0x76543210});
    bench.step();
    assert(top.s2Valid());
    bench.offer({hot});
    for (int wait = 0; wait < 16; ++wait) {
        bench.step();
        assert(!top.cpu_ready);
        assert(top.stallReason() == Top::StallReason::RESP_FULL);
    }
    top.cpuReadResp_ready = top.cpuWriteResp_ready = true;
    bench.drain();
    assert(bench.completed == RESP_QUEUE_DEPTH + 3);
}

// 内存响应到达时或刚到 FILL 时送入同行写。写必须等锁释放，且后续读看到新值。
template<class Top>
void fillConflict(bool readFirst, bool onResponse) {
    Bench<Top> bench(readFirst);
    auto& top = bench.top;
    bench.returnReads = false;
    bench.issue({hot});
    for (int wait = 0; wait < 7; ++wait) bench.step();
    bench.returnReads = true;
    if (!onResponse) bench.step();
    bench.offer({hot, true, 0x00120000, 4});
    bench.step();
    assert(top.s2Valid());
    bench.step();
    assert(top.stallReason() == Top::StallReason::MERGE_BLOCKED);
    bench.issue({hot});
    bench.drain();
    assert(top.perf().writeMerges == 0 && top.perf().writeHits == 1);
    assert(top.perf().memReads == 1 && bench.completed == 3);
}

// 禁止下游接收写回，使 4 个数据槽都被占用。检查已缓存读、干净替换和脏替换。
template<class Top>
void fullWriteback(bool readFirst) {
    Bench<Top> bench(readFirst);
    auto& top = bench.top;
    top.memWriteReq_ready = false;
    bench.issue({hot});
    bench.drain();
    for (int line = 0; line < 2 * NUM_WAYS; ++line) {
        bench.issue({Addr(line * setStride), true, Word(0x1000 + line)});
        bench.drain(false);
    }
    assert(top.wbb().full());
    bench.offer({hot});
    bench.step();
    assert(top.s2Valid());
    bench.drain(false);
    assert(top.perf().readHits == 1);
    // set 1 仍是空的，无须预留写回槽。
    bench.issue({64});
    bench.drain(false);
    assert(top.wbb().full() && top.perf().memReads == 10);
    bench.offer({8 * setStride});
    bench.step();
    bench.step();
    assert(top.stallReason() == Top::StallReason::WBB_FULL);
    top.memWriteReq_ready = true;
    bench.drain();
    assert(top.perf().memWrites == 5 && top.perf().memReads == 11);
    for (int line = 0; line < 5; ++line) bench.issue({Addr(line * setStride)});
    bench.drain();
}

// 长时间只发命中，观察已填充请求是否长期抢不到同一响应端口。停发后必须全部排空。
template<class Top>
void replayPressure(bool readFirst, int count, bool write) {
    Bench<Top> bench(readFirst);
    auto& top = bench.top;
    bench.issue({hot});
    bench.drain();
    bench.returnReads = false;
    for (int index = 0; index < count; ++index)
        bench.issue({Addr(index * BLOCK_SIZE), write, Word(index + 17)});
    for (int wait = 0; wait < 6; ++wait) bench.step();
    assert(bench.reads.size() == unsigned(count));
    bench.returnReads = true;
    const auto start = bench.cycle;
    auto stalls = top.perf().cpuStallCycles;
    for (int hit = 0; hit < 4096; ++hit) bench.issue({hot, write, Word(hit + 1)});
    int remaining = top.mshr().validEntries();
    const int buffered = std::min(count, top.mshr().fillSlotCount());
    assert(bench.reads.size() == unsigned(count - buffered));
    assert(top.perf().memReads == unsigned(count + 1));
    assert(top.mshr().occupiedFillSlots() == buffered);
    assert((top.perf().memRespHoldCycles > 0) == (count > buffered));
    int filled = 0;
    for (int index = 0; index < count; ++index) {
        const auto& entry = top.mshr().entry(index);
        assert(entry.valid && entry.replayCnt == 0);
        if (entry.fillDone) ++filled;
    }
    assert(filled == buffered);
    // 每拍命中同一个响应通道时，已填充的 Entry 等待重放，不能提前释放。
    assert(remaining == count && bench.cycle - start == 4096);
    assert(top.perf().cpuStallCycles == stalls);
    assert(top.perf().readHits + top.perf().writeHits == 4095);
    int recovery = 0;
    while (top.mshr().validEntries()) {
        bench.step();
        if (++recovery >= 64) std::abort();
    }
    bench.drain();
    assert(bench.completed == unsigned(4097 + count));
    assert(top.perf().readHits + top.perf().writeHits == 4096);
}

// 每个种子生成固定的请求流。主要访问少数组，混入大范围地址、部分字写和连续同行访问。
template<class Top>
void randomTraffic(bool readFirst, unsigned seed) {
    Bench<Top> bench(readFirst, seed);
    std::mt19937 generator(seed ^ 0x53b1);
    constexpr int lines = 320;
    constexpr int count = 16384;
    for (int index = 0; index < lines; ++index) {
        Line data{};
        for (Word& word : data) word = generator();
        bench.memory.writeLine(index * BLOCK_SIZE, data);
        bench.expected.writeLine(index * BLOCK_SIZE, data);
    }

    bench.randomTiming = true;
    Addr previous = 0;
    for (int index = 0; index < count; ++index) {
        const int choice = generator() % 10;
        const uint8_t size = 1u << (generator() % 3);
        int line = generator() % lines;
        if (choice < 4) line = (generator() % 10) * NUM_SETS + generator() % 3;
        Addr addr = line * BLOCK_SIZE + generator() % BLOCK_SIZE;
        if (choice >= 7) addr = previous;
        if (choice == 6) addr = toBlockAddr(previous) + generator() % BLOCK_SIZE;
        addr &= ~(size - 1u);
        const bool write = generator() % 2;
        bench.issue({addr, write, Word(generator()), size});
        previous = addr;
    }
    bench.drain();
    assert(bench.completed == count);
    assert(bench.readReorders && bench.writeReorders);

    // 再用全新的地址逐组替换旧行，验证最后一次写即使没有被 CPU 读回也能正确写入内存。
    bench.randomTiming = false;
    bench.top.cpuReadResp_ready = bench.top.cpuWriteResp_ready = true;
    bench.top.memReadReq_ready = bench.top.memWriteReq_ready = true;
    for (int line = 0; line < NUM_SETS * NUM_WAYS; ++line) {
        bench.issue({Addr(0x100000 + line * BLOCK_SIZE)});
        bench.drain();
    }
    for (int index = 0; index < lines; ++index) {
        Addr addr = index * BLOCK_SIZE;
        assert(bench.memory.readLine(addr) == bench.expected.readLine(addr));
    }
}

// 对固定槽和共享槽、两种 WBB 及两种同拍读写采样顺序使用相同的检查条件。
template<class Top>
void run(const char* name, int entries, unsigned seeds) {
    for (bool readFirst : {false, true}) {
        std::printf("MODEL %s memory=%s\n", name, readFirst ? "read-first" : "write-first");
        blockedMiss<Top>(readFirst, entries);
        lockedSet<Top>(readFirst);
        blockedResponse<Top>(readFirst, false);
        blockedResponse<Top>(readFirst, true);
        fillConflict<Top>(readFirst, false);
        fillConflict<Top>(readFirst, true);
        fullWriteback<Top>(readFirst);
        for (bool write : {false, true}) {
            replayPressure<Top>(readFirst, 1, write);
            replayPressure<Top>(readFirst, entries, write);
        }
        for (unsigned seed = 1; seed <= seeds; ++seed) {
            std::printf("  random seed=%u\n", seed);
            randomTraffic<Top>(readFirst, seed);
        }
    }
}

int main(int argc, char** argv) {
    const unsigned seeds = argc > 1 ? std::stoul(argv[1]) : 8;
    run<DCacheTop>("baseline", MSHR_ENTRIES, seeds);
    run<DCacheTopShared>("shared-mshr", DCacheMSHRShared::ENTRY_COUNT, seeds);
    run<DCacheTopWbbShared>("shared-wbb", MSHR_ENTRIES, seeds);
    run<DCacheTopAllShared>("all-shared", DCacheMSHRShared::ENTRY_COUNT, seeds);
    std::puts("DCache Stage2 admission tests passed");
}
