// cachemem.hpp
#pragma once
#include "DCacheParams.hpp"
#include <vector>
#include <cstdint>
#include <iostream>
#include <iomanip>

namespace dcache {

// =============================================================
// Layer 1 : DCacheMem 存储主体（2R2W + clear）
//
// 对应文档 5.2 - 5.6。
//
// 时序约定（松散时序）：
//   - 每拍分两步：
//       (1) 外部写各端口的 *_req 字段
//       (2) 调用 tick()，表示本拍时钟沿
//   - tick() 内：写端口在沿上生效；读端口采样地址并锁存到 *_resp
//   - tick() 返回后，r1_resp / r2_resp 即为本次采样的结果
//
// 端口模型（文档 5.5）：
//   物理上每个 bank 为 TDP，2R2W+clear 互不冲突。
//   本模型为确定性，tick() 内按
//      W2 -> W1 -> Clear -> R1 -> R2
//   串行化。若同拍同 bank 发生读写，读端口看到新值，
//   与文档 6.6 CPU 旁路后的语义一致。
//
// 本层明确不做（属于 Layer 2 / Layer 3）：
//   命中判断、Way Lock、victim 选择、端口冲突仲裁、
//   Stage2 冻结、"W1 被 W2 顶掉后保持请求" 等控制流。
// =============================================================
class DCacheMem {
public:
    // ---------- 端口请求 / 响应 ----------

    // ----- R1端口，单word读 -----
    struct R1Req  {
        bool en      = false;
        int  index   = 0;   // 0 .. geometry.sets-1
        int  wordOff = 0;   // 0 .. WORDS_PER_BLOCK-1
    };

    struct R1Resp {
        explicit R1Resp(int ways = NUM_WAYS)
            : tag(ways), valid(ways), dirty(ways), data(ways) {}

        std::vector<Tag> tag;
        cache::WayFlags valid;
        cache::WayFlags dirty;
        std::vector<Word> data;   // 各路上 wordOff 处的字
    };

    // ----- R2端口，整行读 -----
    struct R2Req  {
        bool en    = false;
        int  index = 0;
        int  way   = 0;
    };
    struct R2Resp {
        Line line{};
    };

    // ----- W1端口，word写（可按字节掩码更新） -----
    struct W1Req {
        bool en      = false;
        int  index   = 0;
        int  way     = 0;
        int  wordOff = 0;
        Word data    = 0;
        ByteMask mask = FULL_WORD_MASK;
    };

    // ----- W2端口，整行写 -----
    struct W2Req {
        bool en    = false;
        int  index = 0;
        int  way   = 0;
        Tag  tag   = 0;
        bool dirty = false;   // 由外部按 hasWriteSlot 决定
        Line line{};
    };

    // Clear : victim 清 valid（文档 5.4）
    struct ClearReq {
        bool en    = false;
        int  index = 0;
        int  way   = 0;
    };

    // ---------- 端口输入（由驱动方每拍布置） ----------
    R1Req    r1_req;
    R2Req    r2_req;
    W1Req    w1_req;
    W2Req    w2_req;
    ClearReq clr_req;

    // ---------- 端口输出（tick 后有效） ----------
    R1Resp   r1_resp;
    R2Resp   r2_resp;

    // ---------- 构造 / 复位（文档 5.6） ----------
    explicit DCacheMem(cache::Geometry geometry = DEFAULT_GEOMETRY)
        : r1_resp(geometry.ways), geometry_(geometry),
          sets_(geometry.sets, Set(geometry.ways)) {}

    const cache::Geometry& geometry() const { return geometry_; }

    void reset() {
        for (auto& set : sets_)
            set = Set(geometry_.ways);
        r1_req  = R1Req{};
        r2_req  = R2Req{};
        w1_req  = W1Req{};
        w2_req  = W2Req{};
        clr_req = ClearReq{};
        r1_resp = R1Resp(geometry_.ways);
        r2_resp = R2Resp{};
    }

    // ---------- 一拍 ----------
    // 测试专用：true 时 R1/R2 先采样、再应用写端口（模拟"读优先"存储体）；
    // 默认 false（写优先），不改变正常功能。
    // 文档 §6.6 要求旁路使结果与存储体优先级无关，该开关用于验证旁路与
    // §2.5 的 !wayLocked 旧快照窗口。
    bool readFirst = false;

    void tick() {
        if (readFirst) {
            sampleReads();
            applyWrites();
        } else {
            applyWrites();
            sampleReads();
        }
    }

    // ---------- 观测 / 预置（调试、单测用；绕过端口） ----------
    const cache::WayFlags& validWays(int s) const { return sets_[s].valid; }
    bool getValid(int s, int w)         const { return sets_[s].valid[w]; }
    bool getDirty(int s, int w)         const { return sets_[s].dirty[w]; }
    Tag  getTag  (int s, int w)         const { return sets_[s].tag[w]; }
    Word getWord (int s, int w, int o)  const { return sets_[s].data[w][o]; }

    void pokeValid(int s, int w, bool v)         { sets_[s].valid[w]    = v; }
    void pokeDirty(int s, int w, bool v)         { sets_[s].dirty[w]    = v; }
    void pokeTag  (int s, int w, Tag t)          { sets_[s].tag[w]    = t; }
    void pokeWord (int s, int w, int o, Word d)  { sets_[s].data[w][o] = d; }

    void dump(std::ostream& os = std::cout) const {
        os << "=== DCacheMem dump ===\n";
        for (int s = 0; s < geometry_.sets; ++s) {
            bool any = false;
            for (int w = 0; w < geometry_.ways; ++w) if (sets_[s].valid[w]) any = true;
            if (!any) continue;
            os << "set " << s << ":\n";
            for (int w = 0; w < geometry_.ways; ++w) {
                if (!sets_[s].valid[w]) continue;
                os << "  way" << w
                   << " tag=0x" << std::hex << sets_[s].tag[w] << std::dec
                   << (sets_[s].dirty[w] ? " D" : "  ") << " : ";
                for (int o = 0; o < WORDS_PER_BLOCK; ++o)
                    os << std::hex << std::setw(8) << std::setfill('0')
                       << sets_[s].data[w][o] << " ";
                os << std::dec << "\n";
            }
        }
    }

private:
    // ===== 写端口在时钟沿生效 =====
    void applyWrites() {
        // W2：填充整行。tag / valid / dirty / 整行 data 一次写入。
        if (w2_req.en) {
            const int s = w2_req.index;
            const int w = w2_req.way;
            sets_[s].tag[w] = w2_req.tag;
            sets_[s].valid[w] = true;
            sets_[s].dirty[w] = w2_req.dirty;   // 文档 7.10：dirty 由外部按 hasWriteSlot 决定
            sets_[s].data[w] = w2_req.line;
        }

        // W1：命中单字写。按字节掩码更新目标字 + 置 dirty（文档 5.4）。
        if (w1_req.en) {
            Word& word = sets_[w1_req.index].data[w1_req.way][w1_req.wordOff];
            word = mergeBytes(word, w1_req.data, w1_req.mask);
            sets_[w1_req.index].dirty[w1_req.way] = true;
        }

        // Clear：只清 valid；不清 dirty、不清 data（文档 5.4）。
        if (clr_req.en) {
            sets_[clr_req.index].valid[clr_req.way] = false;
        }
    }

    // ===== 读端口采样并锁存输出（同步读、一拍延迟） =====
    void sampleReads() {
        // R1：并行读同组所有路的 tag / valid / dirty 与指定 wordOff 的字。
        if (r1_req.en) {
            const int s = r1_req.index;
            const int o = r1_req.wordOff;
            for (int w = 0; w < geometry_.ways; ++w) {
                r1_resp.tag  [w] = sets_[s].tag[w];
                r1_resp.valid[w] = sets_[s].valid[w];
                r1_resp.dirty[w] = sets_[s].dirty[w];
                r1_resp.data [w] = sets_[s].data[w][o];
            }
        }

        // R2：整行读指定路。
        if (r2_req.en) {
            const int s = r2_req.index;
            const int w = r2_req.way;
            r2_resp.line = sets_[s].data[w];
        }
    }

    // 每组保存所有路，容量在构造时确定，采样和提交阶段只访问已有存储。
    struct Set {
        explicit Set(int ways) : valid(ways), dirty(ways), tag(ways), data(ways) {}

        cache::WayFlags valid;
        cache::WayFlags dirty;
        std::vector<Tag> tag;
        std::vector<Line> data;
    };

    cache::Geometry geometry_;
    std::vector<Set> sets_;
};

} // namespace dcache
