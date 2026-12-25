// v2.1 ICache 准入和冻结专项。CPU 在握手后立即换请求，等待期间由 Stage2 保存原请求。
#include "ICacheTestbench.hpp"
#include <cstdlib>
#include <random>
#include <type_traits>

using namespace icache_test;

// 停止发新请求后，所有已接收取指都应返回一次，资源全部归还。
template<typename Top>
static void drain(FetchBench<Top>& tb) {
    tb.holdMemResp = false;
    tb.memReady = tb.respReady = true;
    const auto count = tb.top.perf().s1Accepted;
    assert(tb.waitForResponses(count));
    for (int tail = 0; tail < 4; ++tail) tb.idle();

    assert(tb.cpuResps.size() == count);
    for (const auto& request : tb.outstanding) assert(!request);
    assert(!tb.top.s2Valid() && tb.top.readQueueSize() == 0);
    assert(tb.pending.empty() && tb.top.mshr().validEntries() == 0);
    assert(tb.top.mshr().validSlots() == 0);
    assert(tb.top.perf().memReads == tb.top.perf().memRespAccepted);
    assert(tb.top.perf().mshrAllocs == tb.memReqs.size());
    const auto& geometry = tb.top.cache().geometry();
    for (int set = 0; set < geometry.sets; ++set)
        for (int way = 0; way < geometry.ways; ++way)
            assert(!tb.top.locked(set, way));
}

// 占满 MSHR 后连续命中另一组。命中占用响应口，重放和共享池的释放都必须等待。
template<typename Top>
static void fullMshr(bool readFirst, int entries) {
    FetchBench<Top> tb;
    tb.top.setCacheReadFirst(readFirst);
    const Addr hot = lineAddr(NUM_SETS - 1, 1);
    requestAndExpect(tb, hot, 31);

    tb.holdMemResp = true;
    tb.memLatency = 1;
    for (int index = 0; index < entries; ++index)
        assert(tb.submit(lineAddr(index, 2), index, 1));
    tb.idle();
    tb.idle();
    assert(tb.top.mshr().full() && !tb.top.s2Valid());
    assert(tb.pending.size() == unsigned(entries));

    // 内存开始返回，同时每拍取一次热行。没有新分配，也没有人为暂停命中来让出端口。
    tb.holdMemResp = false;
    constexpr int hits = 128;
    for (int hit = 0; hit < hits; ++hit)
        assert(tb.drive(true, hot, 24 + hit % 8));
    assert(tb.top.mshr().validEntries() == entries);
    // 最后一笔刚握手，尚在 Stage2 等待下一拍提交。
    assert(tb.top.perf().hitUnderMiss == hits - 1);
    assert(tb.top.perf().cpuStallCycles == 0);
    assert(tb.memReqs.size() == unsigned(entries + 1));
    if constexpr (std::is_same_v<Top, ICacheTopShared>) {
        assert(tb.top.mshr().occupiedFillSlots() == MSHR_SHARED_FILL_SLOTS);
        assert(tb.memRespStallCycles > 0);
        assert(tb.top.memReadResp_valid && !tb.top.memReadResp_ready);
    }

    // 真正的 Miss 也可先握手。下一拍冻结时，旧 Entry 的重放仍能归还资源。
    const Addr miss = lineAddr(0, 3);
    assert(tb.drive(true, miss, 16));
    assert(tb.top.perf().hitUnderMiss == hits);
    assert(!tb.drive(true, hot, 17));
    assert(tb.top.stallReason() == Top::StallReason::MSHR_FULL);
    assert(tb.top.cache().r1_req.index == decodeIndex(miss));
    assert(tb.top.s2Valid() && !tb.top.mshr().full());
    if constexpr (std::is_same_v<Top, ICacheTopShared>)
        assert(tb.top.memReadResp_valid && !tb.top.memReadResp_ready);

    // 沿前有空位后，原 Miss 分配和下一笔接收同拍完成。
    assert(tb.drive(true, hot, 17));
    if constexpr (std::is_same_v<Top, ICacheTopShared>)
        assert(tb.top.memReadResp_valid && tb.top.memReadResp_ready);
    assert(tb.top.perf().mshrAllocs == unsigned(entries + 2));
    drain(tb);
    assert(tb.top.perf().readHits == hits + 1);
    assert(tb.top.perf().mshrMerges == 0);
    assert(tb.memReqs.back().first == miss);
    if constexpr (std::is_same_v<Top, ICacheTopShared>)
        assert(tb.top.mshr().occupiedFillSlots() == 0);
}

// 只改变第二笔同行取指与内存响应的相对时机，区分 Stage1 接收和 Stage2 提交。
template<typename Top>
static void responseEdge(bool readFirst, bool commitWithResponse) {
    FetchBench<Top> tb;
    tb.top.setCacheReadFirst(readFirst);
    const Addr addr = lineAddr(2, 3);
    tb.memLatency = 1;
    tb.holdMemResp = true;
    assert(tb.submit(addr, 0));
    tb.idle();
    tb.idle();
    assert(tb.pending.size() == 1);

    if (commitWithResponse) {
        // 第二笔已在流水寄存器里。响应握手沿前仍为 MISS_WAIT，可以合并。
        assert(tb.drive(true, addr, 1));
        tb.holdMemResp = false;
        tb.idle();
    } else {
        // 第二笔刚被接收。下一拍进入 FILL，追加与 W2 填充同拍提交。
        tb.holdMemResp = false;
        assert(tb.drive(true, addr, 1));
        tb.idle();
        assert(tb.top.cache().w2_req.en && tb.top.mshr().entry(0).fillDone);
    }
    assert(tb.top.perf().mshrMerges == 1 && !tb.top.s2Stuck());

    drain(tb);
    assert(tb.memReqs.size() == 1 && tb.cpuResps.size() == 2);
    assert(tb.cpuResps[0].id == 0 && tb.cpuResps[1].id == 1);
    assert(tb.cpuResps[1].merged && !tb.cpuResps[1].hit);
}

// 两路全锁时仍有空 Entry。等一路解锁后再选 victim。
template<typename Top>
static void noWay(bool readFirst) {
    FetchBench<Top> tb(cache::Geometry{NUM_SETS * 2 * BLOCK_SIZE, 2});
    tb.top.setCacheReadFirst(readFirst);
    tb.holdMemResp = true;
    assert(tb.submit(lineAddr(0, 1), 1));
    assert(tb.submit(lineAddr(0, 2), 2));
    tb.idle();
    assert(tb.top.locked(0, 0) && tb.top.locked(0, 1) && tb.top.mshr().hasFree());
    assert(tb.drive(true, lineAddr(0, 3), 3));
    tb.idle();
    assert(tb.top.stallReason() == Top::StallReason::NO_WAY);
    assert(tb.top.perf().s2StallCycles == 1 && tb.top.perf().cpuStallCycles == 0);
    drain(tb);
    assert(tb.memReqs.size() == 3 && tb.top.perf().evictions == 1);
}

// 还有空 Slot 时，追加取指和旧请求重放可以同拍发生。Slot 已满则等待解锁。
template<typename Top>
static void sameLine(bool readFirst, int slots, bool duringFill) {
    FetchBench<Top> tb;
    tb.top.setCacheReadFirst(readFirst);
    tb.memLatency = 1;
    tb.holdMemResp = true;
    const Addr addr = lineAddr(1, 4);
    const int initial = duringFill ? 2 : slots;
    for (int index = 0; index < initial; ++index)
        assert(tb.submit(addr, index, 1));
    tb.idle();
    tb.idle();
    assert(tb.top.mshr().validSlots() == initial && tb.pending.size() == 1);
    if (duringFill) {
        tb.holdMemResp = false;
        tb.idle();
        assert(tb.top.perf().memRespAccepted == 1);
    }
    assert(tb.drive(true, addr, initial));
    tb.idle();
    if (duringFill) {
        assert(!tb.top.s2Stuck() && tb.top.mshr().entry(0).replayCnt == 1);
        assert(tb.top.mshr().validSlots() == initial + 1);
    } else {
        assert(tb.top.stallReason() == Top::StallReason::MERGE_BLOCKED);
        assert(tb.top.mshr().validSlots() == slots);
    }
    drain(tb);
    assert(tb.memReqs.size() == 1 && tb.top.perf().mshrMerges == unsigned(initial - 1 + duringFill));
    assert(tb.cpuResps.back().merged == duringFill && tb.cpuResps.back().hit == !duringFill);
    for (int index = 0; index <= initial; ++index)
        assert(tb.cpuResps[index].id == unsigned(index));
}

// 同一行连续追加到旧尾部，直到 Slot 用尽。重放过的 Slot 也要等 Entry 释放才可复用。
template<typename Top>
static void appendAtTail(bool readFirst, int slots) {
    FetchBench<Top> tb;
    tb.top.setCacheReadFirst(readFirst);
    const Addr addr = lineAddr(3, 7);
    tb.memLatency = 1;
    assert(tb.submit(addr, 0));
    while (!tb.top.perf().memRespAccepted && tb.cycle < 10) tb.idle();
    assert(tb.top.perf().memRespAccepted == 1);
    assert(tb.drive(true, addr, 1));  // W2 写入，取指 1 进入 Stage2。
    const auto& mshr = tb.top.mshr();
    const int way = mshr.entry(0).allocWay;
    assert(tb.top.cache().w2_req.en && tb.top.cache().getValid(3, way));

    // 每拍重放一笔，同时 Stage2 提交一笔。锁和数据都必须跨过旧尾 Slot 的握手沿。
    for (int index = 1; index < slots; ++index) {
        assert(tb.drive(true, addr, index + 1));
        const auto& entry = mshr.entry(0);
        assert(entry.valid && entry.fillDone && tb.top.locked(3, way));
        assert(entry.replayCnt == index && entry.validCnt == index + 1);
        assert(!tb.top.cache().w2_req.en && !tb.top.s2Stuck());
        assert(tb.top.perf().readHits == 0 && tb.top.perf().mshrMerges == unsigned(index));
    }

    // 沿前已满，下一笔不能借用本沿归还的槽。真正的尾 Slot 完成后再转为命中。
    tb.idle();
    assert(tb.top.stallReason() == Top::StallReason::MERGE_BLOCKED);
    assert(!mshr.entry(0).valid && !tb.top.locked(3, way));
    assert(mshr.validSlots() == 0);
    drain(tb);
    assert(tb.memReqs.size() == 1 && tb.cpuResps.size() == unsigned(slots + 1));
    for (int index = 0; index <= slots; ++index) {
        const auto& response = tb.cpuResps[index];
        assert(response.id == unsigned(index));
        assert(response.merged == (index > 0 && index < slots));
        assert(response.hit == (index == slots));
    }
}

// 只有 Stage1 接收与最后一次重放同拍时，旧条目照常释放。新请求在下一拍直接命中。
template<typename Top>
static void acceptAtTail(bool readFirst) {
    FetchBench<Top> tb;
    tb.top.setCacheReadFirst(readFirst);
    const Addr addr = lineAddr(3, 7);
    tb.memLatency = 1;
    assert(tb.submit(addr, 0));
    while (!tb.top.mshr().entry(0).fillDone && tb.cycle < 10) tb.idle();
    assert(tb.top.mshr().entry(0).fillDone);
    assert(tb.drive(true, addr, 1));
    assert(tb.top.s2Valid() && !tb.top.mshr().validEntries());
    drain(tb);
    assert(tb.memReqs.size() == 1 && tb.top.perf().mshrMerges == 0);
    assert(tb.cpuResps.back().id == 1 && tb.cpuResps.back().hit);
}

// 两个 FillData 槽都忙时，同行合并只需请求 Slot。内存的第三笔响应仍须等空槽。
static void mergeWithFullFillData(bool readFirst) {
    FetchBench<ICacheTopShared> tb;
    tb.top.setCacheReadFirst(readFirst);
    const Addr hot = lineAddr(5, 1);
    const Addr first = lineAddr(0, 2);
    requestAndExpect(tb, hot, 31);

    // 先送出三笔不同组的 Miss，再连续命中热行，让重放等待。
    tb.memLatency = 1;
    tb.holdMemResp = true;
    for (int index = 0; index < 3; ++index)
        assert(tb.submit(lineAddr(index, 2), index, 1));
    tb.idle();
    tb.idle();
    tb.holdMemResp = false;
    for (int hit = 0; hit < 3; ++hit)
        assert(tb.drive(true, hot, 8 + hit));

    const auto& mshr = tb.top.mshr();
    const auto match = mshr.match(decodeTag(first), decodeIndex(first));
    assert(match.hit && match.mergeable && match.slotFree);
    const auto& entry = mshr.entry(match.entry);
    const int dataSlot = entry.fillSlot;
    assert(entry.fillDone && entry.replayCnt == 0);
    assert(tb.top.memReadResp_valid && !tb.top.memReadResp_ready);
    const BusId heldId = tb.top.memReadResp_id;

    // E0 接收，E1 在旧尾重放的同时追加。保持同一份原始行和路锁。
    assert(tb.drive(true, first, 3));
    tb.idle();
    assert(tb.top.perf().mshrMerges == 1 && !tb.top.s2Stuck());
    assert(entry.replayCnt == 1 && entry.validCnt == 2);
    assert(entry.fillSlot == dataSlot && mshr.fillSlot(dataSlot).owner == match.entry);
    assert(tb.top.locked(entry.index, entry.allocWay));
    assert(tb.top.memReadResp_id == heldId && !mshr.memReadRespReady());
    drain(tb);
    assert(tb.memReqs.size() == 4 && tb.top.perf().readHits == 3);
    assert(mshr.occupiedFillSlots() == 0);
}

// 队列已经满且流水寄存器为空时，只能再接收一笔。取走队首的下一拍恢复提交。
template<typename Top>
static void fullResponseQueue(bool readFirst) {
    FetchBench<Top> tb;
    tb.top.setCacheReadFirst(readFirst);
    const Addr hot = lineAddr(3, 5);
    requestAndExpect(tb, hot, 0);
    tb.respReady = false;
    for (int index = 0; index < RESP_QUEUE_DEPTH; ++index)
        assert(tb.submit(hot, index, 1));
    tb.idle();
    assert(tb.top.readQueueSize() == RESP_QUEUE_DEPTH && !tb.top.s2Valid());
    assert(tb.drive(true, hot, 10));
    for (int wait = 0; wait < 12; ++wait) {
        assert(!tb.drive(true, hot, 11));
        assert(tb.top.stallReason() == Top::StallReason::RESP_FULL);
    }
    tb.respReady = true;
    assert(!tb.drive(true, hot, 11));
    assert(tb.drive(true, hot, 11));
    drain(tb);
    assert(tb.top.perf().readHits == RESP_QUEUE_DEPTH + 2 && tb.memReqs.size() == 1);
}

// 随机改变内存请求反压、响应延迟和 CPU 响应反压，允许内存按不同 ID 乱序返回。
template<typename Top>
static void randomFetch(bool readFirst, unsigned seed) {
    FetchBench<Top> tb;
    tb.top.setCacheReadFirst(readFirst);
    std::mt19937 random(seed);
    constexpr int count = 32768;
    Addr addr = 0;
    for (int accepted = 0; accepted < count;) {
        if (tb.cycle > count * 100LL) {
            tb.top.dump();
            std::abort();
        }
        const CpuId id = accepted % CPU_ID_LIMIT;
        tb.memReady = random() % 4 != 0;
        tb.respReady = random() % 3 != 0 && tb.cycle % 101 >= 10;
        tb.memLatency = 1 + random() % 51;
        if (tb.outstanding[id]) {
            tb.idle();
            continue;
        }
        if (!tb.drive(true, addr, id)) continue;
        ++accepted;
        // 同行重复、同组冲突、跨组访问交替出现。反压期间不切换请求。
        const unsigned choice = random() % 4;
        if (choice != 0) {
            const int set = choice == 1 ? 0 : random() % NUM_SETS;
            addr = lineAddr(set, random() % 9);
        }
    }
    drain(tb);
    assert(tb.reorders > 0 && tb.cpuResps.size() == count);
}

// 对两种 MSHR 组织分别覆盖读优先和写优先的同步存储体。
template<typename Top>
static void run(const char* name, int entries, int slots) {
    for (bool readFirst : {false, true}) {
        std::cout << name << " readFirst=" << readFirst << std::endl;
        fullMshr<Top>(readFirst, entries);
        noWay<Top>(readFirst);
        sameLine<Top>(readFirst, slots, false);
        sameLine<Top>(readFirst, slots, true);
        responseEdge<Top>(readFirst, true);
        responseEdge<Top>(readFirst, false);
        appendAtTail<Top>(readFirst, slots);
        acceptAtTail<Top>(readFirst);
        if constexpr (std::is_same_v<Top, ICacheTopShared>)
            mergeWithFullFillData(readFirst);
        fullResponseQueue<Top>(readFirst);
        for (unsigned seed = 1; seed <= 8; ++seed) {
            std::cout << "  random seed=" << seed << std::endl;
            randomFetch<Top>(readFirst, seed);
        }
    }
}

int main() {
    run<ICacheTop>("baseline", MSHR_ENTRIES, MSHR_MAX_PENDING);
    run<ICacheTopShared>("shared", MSHR_SHARED_ENTRY_COUNT, MSHR_SHARED_SLOTS);
    std::cout << "ICache Stage2 admission tests passed\n";
}
