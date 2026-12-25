// ICacheParams.hpp -- ICache 参数、派生宽度和 64B 行取指地址辅助。
#pragma once
#include "../Common/CacheTypes.hpp"
#include "../Common/GeneratedParams.hpp"
#include <array>
#include <cstdint>
#include <cassert>

namespace icache {

using cache::clog2;
using cache::DATA_WIDTH;
using cache::ADDR_WIDTH;
using cache::BLOCK_SIZE;
using cache::BYTE_WIDTH;
using cache::WORDS_PER_BLOCK;
using cache::Word;
using cache::Addr;
using cache::Tag;
using cache::CpuId;
using cache::BusId;
using cache::Line;

// =============================================================
// Layer 0 : ICache 参数（ICache 架构设计文档 §3.1 / §3.2 / §3.3 / §5.1）
//
// 唯一参数源是 Config/param.cfg，由 scripts/gen_params.py 生成
// Common/GeneratedParams.hpp。本文件只做别名导出和地址辅助；
// 修改参数请编辑 cfg 并重新生成，不要在 C++ 中手写一份默认值。
// 默认值是参考配置，不是架构冻结值。运行时 cache::Geometry 仍保留为
// 显式实验覆盖接口。
// =============================================================
constexpr int FETCH_BYTES         = cache::params::icache::FETCH_BYTES;
constexpr int NUM_SETS            = cache::params::icache::NUM_SETS;
constexpr int NUM_WAYS            = cache::params::icache::NUM_WAYS;
constexpr int MSHR_ENTRIES        = cache::params::icache::MSHR_ENTRIES;
constexpr int MSHR_MAX_PENDING    = cache::params::icache::MSHR_MAX_PENDING;
constexpr int MSHR_SHARED_SLOTS   = cache::params::icache::MSHR_SHARED_SLOTS;
constexpr int MSHR_SHARED_ENTRY_COUNT = cache::params::icache::MSHR_SHARED_ENTRY_COUNT;
constexpr int MSHR_SHARED_FILL_SLOTS = cache::params::icache::MSHR_SHARED_FILL_SLOTS;
constexpr int ID_WIDTH            = cache::params::icache::ID_WIDTH;
constexpr int NUM_BUS_OUTSTANDING = cache::params::icache::NUM_BUS_OUTSTANDING;
constexpr int RESP_QUEUE_DEPTH    = cache::params::icache::RESP_QUEUE_DEPTH;

constexpr int LINE_WIDTH       = cache::params::icache::LINE_WIDTH;
constexpr int INDEX_WIDTH      = cache::params::icache::INDEX_WIDTH;
constexpr int OFFSET_WIDTH     = cache::params::icache::OFFSET_WIDTH;
constexpr int TAG_WIDTH        = cache::params::icache::TAG_WIDTH;
constexpr int WORD_OFF_WIDTH   = cache::params::icache::WORD_OFF_WIDTH;
constexpr int MSHR_ID_WIDTH    = cache::params::icache::MSHR_ID_WIDTH;
constexpr int MSHR_SHARED_ENTRY_ID_WIDTH = cache::params::icache::MSHR_SHARED_ENTRY_ID_WIDTH;
constexpr int MSHR_SHARED_SLOT_INDEX_WIDTH = cache::params::icache::MSHR_SHARED_SLOT_INDEX_WIDTH;
constexpr int MSHR_SHARED_FILL_SLOT_WIDTH = cache::params::icache::MSHR_SHARED_FILL_SLOT_WIDTH;
constexpr int BUS_ID_WIDTH     = cache::params::icache::BUS_ID_WIDTH;
constexpr int MAX_FIXED_MSHR_PENDING = cache::params::icache::MAX_FIXED_MSHR_PENDING;
constexpr int MAX_MSHR_PENDING       = cache::params::icache::MAX_MSHR_PENDING;

// 独立 IP、DPI 和未指定容量的顶层模型沿用默认参考配置。
inline constexpr cache::Geometry DEFAULT_GEOMETRY{
    uint64_t(NUM_SETS) * NUM_WAYS * BLOCK_SIZE, NUM_WAYS};

// 编译期安全兜底（主检查在 scripts/gen_params.py）。
constexpr bool paramIsPow2(int v) { return v > 0 && (v & (v - 1)) == 0; }
static_assert(paramIsPow2(NUM_SETS), "NUM_SETS must be a positive power of two");
static_assert(paramIsPow2(NUM_WAYS), "NUM_WAYS must be a positive power of two");
static_assert(paramIsPow2(BLOCK_SIZE), "BLOCK_SIZE must be power of two");
static_assert(paramIsPow2(MSHR_ENTRIES), "MSHR_ENTRIES must be a positive power of two");
static_assert(paramIsPow2(MSHR_MAX_PENDING), "MSHR_MAX_PENDING must be a positive power of two");
static_assert(paramIsPow2(MSHR_SHARED_SLOTS), "MSHR_SHARED_SLOTS must be a positive power of two");
static_assert(paramIsPow2(MSHR_SHARED_FILL_SLOTS),
              "MSHR_SHARED_FILL_SLOTS must be a positive power of two");
static_assert(MSHR_SHARED_FILL_SLOTS <= MSHR_SHARED_SLOTS,
              "MSHR_SHARED_FILL_SLOTS <= MSHR_SHARED_SLOTS");
static_assert(MSHR_ID_WIDTH <= BUS_ID_WIDTH, "mshrIdWidth <= busIdWidth");
static_assert(MSHR_SHARED_ENTRY_ID_WIDTH <= BUS_ID_WIDTH,
              "shared entry ID width must fit in bus ID width");
static_assert(paramIsPow2(NUM_BUS_OUTSTANDING),
              "NUM_BUS_OUTSTANDING must be a positive power of two");
static_assert(RESP_QUEUE_DEPTH >= 1, "RESP_QUEUE_DEPTH must be >= 1");
static_assert(TAG_WIDTH > 0, "tagWidth > 0");
static_assert(WORDS_PER_BLOCK >= 2, "wordsPerBlock >= 2");
static_assert(FETCH_BYTES == BLOCK_SIZE, "FETCH_BYTES must equal BLOCK_SIZE");
static_assert(ID_WIDTH > 0 && ID_WIDTH < 32, "ID_WIDTH must be in [1, 31]");
static_assert((uint64_t(1) << ID_WIDTH) >=
                  uint64_t(MAX_MSHR_PENDING + 1 + RESP_QUEUE_DEPTH),
              "ID_WIDTH must cover MSHR + Stage2 + read response queue");

constexpr CpuId CPU_ID_LIMIT = (CpuId(1) << ID_WIDTH);

// ---------- §5.1 地址分解 ----------
// CPU 请求地址按 64B Cache 行对齐：offset 低 6 位恒为 0。
constexpr Addr INDEX_MASK  = (1u << INDEX_WIDTH)  - 1u;
constexpr Addr OFFSET_MASK = (1u << OFFSET_WIDTH) - 1u;

inline int decodeIndex(Addr a) { return DEFAULT_GEOMETRY.decodeIndex(a); }
inline Tag decodeTag(Addr a) { return DEFAULT_GEOMETRY.decodeTag(a); }
inline Addr toBlockAddr (Addr a) { return a & ~OFFSET_MASK; }
inline bool isLineAligned(Addr a) { return (a & OFFSET_MASK) == 0; }

inline Addr blockAddr(Tag t, int idx) { return DEFAULT_GEOMETRY.blockAddr(t, idx); }

} // namespace icache
