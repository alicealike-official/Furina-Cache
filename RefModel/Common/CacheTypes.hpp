// CacheTypes.hpp -- common types and helpers shared by DCache and ICache models.
#pragma once
#include <array>
#include <cstdint>
#include <cassert>
#include <stdexcept>
#include <vector>
#include "GeneratedParams.hpp"

namespace cache {

// 编译期 log2，只对 2 的幂有效
constexpr int clog2(int v, int acc = 0) {
    return v <= 1 ? acc : clog2(v / 2, acc + 1);
}

// 公共物理几何参数（DCache/ICache 当前都使用 32 位字、64B 行）
// 数值由 Config/param.cfg 经 scripts/gen_params.py 生成。
constexpr int DATA_WIDTH    = params::common::DATA_WIDTH;
constexpr int ADDR_WIDTH    = params::common::ADDR_WIDTH;
constexpr int BLOCK_SIZE    = params::common::BLOCK_SIZE;
constexpr int BYTE_WIDTH    = params::common::BYTE_WIDTH;
constexpr int WORDS_PER_BLOCK = params::common::WORDS_PER_BLOCK;

using Word   = uint32_t;
using Addr   = uint32_t;
using Tag    = uint32_t;
using CpuId  = uint32_t;
using BusId  = uint32_t;
using ByteMask = uint8_t;

constexpr ByteMask FULL_WORD_MASK = 0xFu;

// 一行数据：整行宽度 = WORDS_PER_BLOCK × DATA_WIDTH
using Line = std::array<Word, WORDS_PER_BLOCK>;
using WayFlags = std::vector<uint8_t>;

// 各实例独立配置。CPU 查找、MSHR 发读和脏行写回共用同一套地址拆分。
struct Geometry {
    int sets;
    int ways;
    int indexWidth;

    constexpr Geometry(uint64_t sizeBytes, int assoc)
        : sets(0), ways(assoc), indexWidth(0) {
        if (assoc <= 0 || (assoc & (assoc - 1)) ||
            sizeBytes < uint64_t(assoc) * BLOCK_SIZE ||
            (sizeBytes & (sizeBytes - 1)) || sizeBytes >= (1ULL << ADDR_WIDTH))
            throw std::invalid_argument(
                "Cache size and associativity must be powers of two, "
                "with at least one 64B line per way and size below 4GiB");
        sets = static_cast<int>(sizeBytes / BLOCK_SIZE / assoc);
        indexWidth = clog2(sets);
    }

    int decodeIndex(Addr addr) const {
        return (addr / BLOCK_SIZE) & (sets - 1);
    }

    Tag decodeTag(Addr addr) const {
        return (addr / BLOCK_SIZE) >> indexWidth;
    }

    Addr blockAddr(Tag tag, int index) const {
        return ((tag << indexWidth) | static_cast<Addr>(index)) * BLOCK_SIZE;
    }
};

// 把 newWord 中被 mask 选中的字节合并到 oldWord，其余字节保持不变。
inline Word mergeBytes(Word oldWord, Word newWord, ByteMask mask) {
    Word result = oldWord;
    for (int byte = 0; byte < BYTE_WIDTH; ++byte) {
        if (mask & static_cast<ByteMask>(1u << byte)) {
            const unsigned shift = static_cast<unsigned>(byte * 8);
            const Word byteBits = Word(0xFFu) << shift;
            result = (result & ~byteBits) | (newWord & byteBits);
        }
    }
    return result;
}

inline bool validAccessSize(uint8_t size) {
    return size == 1 || size == 2 || size == 4;
}

// 自然对齐，访问不跨越 32 位字边界。
inline bool alignedAccess(Addr addr, uint8_t size) {
    return size == 1 ||
           (size == 2 && (addr & 1u) == 0) ||
           (size == 4 && (addr & 3u) == 0);
}

} // namespace cache
