// test_config_contract.cpp -- 验证参数化配置入口、派生关系和基本边界。
// 参数来自 Config/param.cfg 生成的 Common/GeneratedParams.hpp。
#include "DCacheParams.hpp"
#include "DCacheMSHRShared.hpp"
#include "WriteBackBufferShared.hpp"
#include "ICacheParams.hpp"
#include "ICacheMSHRShared.hpp"
#include <cassert>
#include <iostream>
#include <stdexcept>

static void checkDcacheConfig() {
    using namespace dcache;
    assert(DEFAULT_GEOMETRY.sets == NUM_SETS);
    assert(DEFAULT_GEOMETRY.ways == NUM_WAYS);
    assert(DCacheMSHRShared::SLOT_COUNT == MSHR_SLOTS);
    assert(DCacheMSHRShared::ENTRY_COUNT == MSHR_MAX_ENTRIES);
    assert(DCacheMSHRShared::ENTRY_ID_WIDTH == MSHR_ENTRY_ID_WIDTH);
    assert(DCacheMSHRShared::FILL_SLOT_COUNT == MSHR_FILL_SLOTS);
    assert(WriteBackBufferShared::DATA_SLOTS == WBB_DATA_SLOTS);
    assert(WriteBackBufferShared::TRACK_ENTRIES == WBB_TRACK_ENTRIES);
    assert(WriteBackBufferShared::TRACK_ID_WIDTH == WBB_TRACK_ID_WIDTH);
    assert(CPU_ID_LIMIT == (CpuId(1) << ID_WIDTH));
    assert((uint64_t(1) << ID_WIDTH) >=
           uint64_t(MAX_MSHR_PENDING + 1 + 2 * RESP_QUEUE_DEPTH));

    // FillData 槽数既可由参数给出，也可在构造时覆盖；越界必须拒绝。
    DCacheMSHRShared m(DEFAULT_GEOMETRY, MSHR_FILL_SLOTS);
    assert(m.fillSlotCount() == MSHR_FILL_SLOTS);
    assert(m.memReadRespReady());
    bool threw = false;
    try {
        DCacheMSHRShared bad(DEFAULT_GEOMETRY, MSHR_MAX_ENTRIES + 1);
        (void)bad;
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    assert(threw);

    WriteBackBufferShared w;
    assert(w.reserveOk() == (WBB_DATA_SLOTS > 0 && WBB_TRACK_ENTRIES > 0));
    assert(w.checkInvariants());
}

static void checkIcacheConfig() {
    using namespace icache;
    assert(DEFAULT_GEOMETRY.sets == NUM_SETS);
    assert(DEFAULT_GEOMETRY.ways == NUM_WAYS);
    assert(ICacheMSHRShared::SLOT_COUNT == MSHR_SHARED_SLOTS);
    assert(ICacheMSHRShared::ENTRY_COUNT == MSHR_SHARED_ENTRY_COUNT);
    assert(ICacheMSHRShared::FILL_SLOT_COUNT == MSHR_SHARED_FILL_SLOTS);
    assert(ICacheMSHRShared::ENTRY_ID_WIDTH == MSHR_SHARED_ENTRY_ID_WIDTH);
    assert(ICacheMSHRShared::SLOT_INDEX_WIDTH == MSHR_SHARED_SLOT_INDEX_WIDTH);
    assert(ICacheMSHRShared::FILL_SLOT_WIDTH == MSHR_SHARED_FILL_SLOT_WIDTH);
    assert(CPU_ID_LIMIT == (CpuId(1) << ID_WIDTH));
    assert((uint64_t(1) << ID_WIDTH) >=
           uint64_t(MAX_MSHR_PENDING + 1 + RESP_QUEUE_DEPTH));

    ICacheMSHRShared m;
    assert(m.hasFree());
    assert(m.checkInvariants());
}

int main() {
    checkDcacheConfig();
    checkIcacheConfig();
    std::cout << "config contract ok: dcache sets=" << dcache::NUM_SETS
              << " ways=" << dcache::NUM_WAYS
              << " mshr_slots=" << dcache::MSHR_SLOTS
              << " mshr_entries=" << dcache::MSHR_MAX_ENTRIES
              << " fill_slots=" << dcache::MSHR_FILL_SLOTS
              << " wbb_data=" << dcache::WBB_DATA_SLOTS
              << " wbb_tracks=" << dcache::WBB_TRACK_ENTRIES
              << " icache_sets=" << icache::NUM_SETS
              << " icache_ways=" << icache::NUM_WAYS
              << " icache_shared_slots=" << icache::MSHR_SHARED_SLOTS
              << " icache_fill_slots=" << icache::MSHR_SHARED_FILL_SLOTS
              << "\n";
    return 0;
}
