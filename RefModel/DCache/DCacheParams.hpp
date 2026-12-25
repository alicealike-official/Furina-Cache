// DCacheParams.hpp -- DCache 参数、派生宽度、地址解码和字节访问辅助。
#pragma once
#include "../Common/CacheTypes.hpp"
#include "../Common/GeneratedParams.hpp"
#include <array>
#include <cstdint>
#include <cassert>

namespace dcache {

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
using cache::ByteMask;
using cache::FULL_WORD_MASK;
using cache::Line;
using cache::mergeBytes;
using cache::validAccessSize;
using cache::alignedAccess;

// =============================================================
// Layer 0 : DCache 参数（文档 3.1 / 3.2 / 3.3 / 5.1）
//
// 唯一参数源是 Config/param.cfg，由 scripts/gen_params.py 生成
// Common/GeneratedParams.hpp。本文件只做别名导出和地址辅助；
// 修改参数请编辑 cfg 并重新生成，不要在 C++ 中手写一份默认值。
// 默认值是参考配置，不是架构冻结值。运行时 cache::Geometry 和共享
// MSHR 的 FillData 构造参数仍保留为显式实验覆盖接口。
// =============================================================
constexpr int NUM_SETS            = cache::params::dcache::NUM_SETS;
constexpr int NUM_WAYS            = cache::params::dcache::NUM_WAYS;
constexpr int MSHR_ENTRIES        = cache::params::dcache::MSHR_ENTRIES;
constexpr int MSHR_MAX_PENDING    = cache::params::dcache::MSHR_MAX_PENDING;
constexpr int MSHR_SLOTS          = cache::params::dcache::MSHR_SLOTS;
constexpr int MSHR_MAX_ENTRIES    = cache::params::dcache::MSHR_MAX_ENTRIES;
constexpr int MSHR_FILL_SLOTS     = cache::params::dcache::MSHR_FILL_SLOTS;
constexpr int ID_WIDTH            = cache::params::dcache::ID_WIDTH;
constexpr int NUM_BUS_OUTSTANDING = cache::params::dcache::NUM_BUS_OUTSTANDING;
constexpr int WBB_DATA_SLOTS      = cache::params::dcache::WBB_DATA_SLOTS;
constexpr int WBB_TRACK_ENTRIES   = cache::params::dcache::WBB_TRACK_ENTRIES;
// 固定资源 WBB 与共享 WBB 的数据槽数相同；保留旧名供现有接口使用。
constexpr int WBB_ENTRIES         = WBB_DATA_SLOTS;
constexpr int RESP_QUEUE_DEPTH    = cache::params::dcache::RESP_QUEUE_DEPTH;

constexpr int INDEX_WIDTH           = cache::params::dcache::INDEX_WIDTH;
constexpr int OFFSET_WIDTH          = cache::params::dcache::OFFSET_WIDTH;
constexpr int TAG_WIDTH             = cache::params::dcache::TAG_WIDTH;
constexpr int WORD_OFF_WIDTH        = cache::params::dcache::WORD_OFF_WIDTH;
constexpr int MSHR_ID_WIDTH         = cache::params::dcache::MSHR_ID_WIDTH;
constexpr int MSHR_ENTRY_ID_WIDTH   = cache::params::dcache::MSHR_ENTRY_ID_WIDTH;
constexpr int MSHR_SLOT_INDEX_WIDTH = cache::params::dcache::MSHR_SLOT_INDEX_WIDTH;
constexpr int MSHR_FILL_SLOT_WIDTH  = cache::params::dcache::MSHR_FILL_SLOT_WIDTH;
constexpr int BUS_ID_WIDTH          = cache::params::dcache::BUS_ID_WIDTH;
constexpr int WBB_ID_WIDTH          = cache::params::dcache::WBB_ID_WIDTH;
constexpr int WBB_DATA_SLOT_WIDTH   = cache::params::dcache::WBB_DATA_SLOT_WIDTH;
constexpr int WBB_TRACK_ID_WIDTH    = cache::params::dcache::WBB_TRACK_ID_WIDTH;
constexpr int MAX_FIXED_MSHR_PENDING = cache::params::dcache::MAX_FIXED_MSHR_PENDING;
constexpr int MAX_MSHR_PENDING       = cache::params::dcache::MAX_MSHR_PENDING;

// 独立 IP、DPI 和未指定容量的顶层模型沿用默认参考配置。
inline constexpr cache::Geometry DEFAULT_GEOMETRY{
    uint64_t(NUM_SETS) * NUM_WAYS * BLOCK_SIZE, NUM_WAYS};

// 编译期安全兜底（主检查在 scripts/gen_params.py；这里防止生成结果被手改后破坏类型宽度）。
constexpr bool paramIsPow2(int v) { return v > 0 && (v & (v - 1)) == 0; }
static_assert(paramIsPow2(NUM_SETS), "NUM_SETS must be a positive power of two");
static_assert(paramIsPow2(NUM_WAYS), "NUM_WAYS must be a positive power of two");
static_assert(paramIsPow2(BLOCK_SIZE), "BLOCK_SIZE must be power of two");
static_assert(paramIsPow2(MSHR_ENTRIES), "MSHR_ENTRIES must be a positive power of two");
static_assert(paramIsPow2(MSHR_MAX_PENDING), "MSHR_MAX_PENDING must be a positive power of two");
static_assert(paramIsPow2(MSHR_SLOTS), "MSHR_SLOTS must be a positive power of two");
static_assert(paramIsPow2(MSHR_MAX_ENTRIES), "MSHR_MAX_ENTRIES must be a positive power of two");
static_assert(MSHR_MAX_ENTRIES <= MSHR_SLOTS, "MSHR_MAX_ENTRIES <= MSHR_SLOTS");
static_assert(MSHR_FILL_SLOTS >= 1 && MSHR_FILL_SLOTS <= MSHR_MAX_ENTRIES,
              "MSHR_FILL_SLOTS must be in [1, MSHR_MAX_ENTRIES]");
static_assert(MSHR_ID_WIDTH <= BUS_ID_WIDTH, "MSHR_ID_WIDTH <= BUS_ID_WIDTH");
static_assert(MSHR_ENTRY_ID_WIDTH <= BUS_ID_WIDTH, "MSHR_ENTRY_ID_WIDTH <= BUS_ID_WIDTH");
static_assert(paramIsPow2(NUM_BUS_OUTSTANDING), "NUM_BUS_OUTSTANDING must be a positive power of two");
static_assert(paramIsPow2(WBB_DATA_SLOTS), "WBB_DATA_SLOTS must be a positive power of two");
static_assert(paramIsPow2(WBB_TRACK_ENTRIES), "WBB_TRACK_ENTRIES must be a positive power of two");
static_assert(WBB_TRACK_ENTRIES <= NUM_BUS_OUTSTANDING,
              "WBB_TRACK_ENTRIES <= NUM_BUS_OUTSTANDING");
static_assert(WBB_TRACK_ID_WIDTH <= BUS_ID_WIDTH, "WBB_TRACK_ID_WIDTH <= BUS_ID_WIDTH");
static_assert(RESP_QUEUE_DEPTH >= 1, "RESP_QUEUE_DEPTH must be >= 1");
static_assert(ID_WIDTH > 0 && ID_WIDTH < 32, "ID_WIDTH must be in [1, 31]");
static_assert((uint64_t(1) << ID_WIDTH) >=
                  uint64_t(MAX_MSHR_PENDING + 1 + 2 * RESP_QUEUE_DEPTH),
              "ID_WIDTH must cover MSHR + Stage2 + read/write response queues");

// CPU 请求 ID 的合法取值范围是 [0, CPU_ID_LIMIT)。
constexpr CpuId CPU_ID_LIMIT = (CpuId(1) << ID_WIDTH);

// ---------- 5.1 地址分解 ----------
// 布局 : [ tag | index | wordOff | byte ]
constexpr Addr INDEX_MASK    = (1u << INDEX_WIDTH)    - 1u;
constexpr Addr WORD_OFF_MASK = (1u << WORD_OFF_WIDTH) - 1u;
constexpr Addr OFFSET_MASK   = (1u << OFFSET_WIDTH)   - 1u;

inline int decodeIndex(Addr a) { return DEFAULT_GEOMETRY.decodeIndex(a); }
inline int  decodeWordOff(Addr a) { return static_cast<int>((a >> 2)             & WORD_OFF_MASK); }
inline Tag decodeTag(Addr a) { return DEFAULT_GEOMETRY.decodeTag(a); }
inline Addr toBlockAddr  (Addr a) { return a & ~OFFSET_MASK;                                     }

} // namespace dcache
