// ICacheMem.hpp -- ICache 只读存储主体（valid/tag/data，R1/W2/CLR/INS）
#pragma once
#include "ICacheParams.hpp"
#include <vector>
#include <cstdint>
#include <iostream>
#include <iomanip>

namespace icache {

// =============================================================
// Layer 1 : ICache 存储体（逻辑 1R1W + clear；无 dirty/W1/R2）
//
// 对应 ICache 架构设计文档 §5.2 - §5.6。
//
// 时序约定（松散时序）：
//   - 每拍外部布置 r1_req / w2_req / clr_req
//   - 调用 tick() 推进时钟沿
//   - tick 后 r1_resp 有效，携带同 group 所有路的 tag/valid/整行数据
// =============================================================
class ICacheMem {
public:
    // ----- R1 端口：整行读，每路返回全部 wordsPerBlock 个 word -----
    struct R1Req {
        bool en    = false;
        int  index = 0;
    };
    struct R1Resp {
        explicit R1Resp(int ways = NUM_WAYS)
            : tag(ways), valid(ways), line(ways) {}

        std::vector<Tag> tag;
        cache::WayFlags valid;
        std::vector<Line> line;
    };

    // ----- W2 端口：填充整行写（无 dirty） -----
    struct W2Req {
        bool en    = false;
        int  index = 0;
        int  way   = 0;
        Tag  tag   = 0;
        Line line{};
    };

    // ----- CLR：victim 清 valid -----
    struct ClearReq {
        bool en    = false;
        int  index = 0;
        int  way   = 0;
    };

    // ---------- 端口输入 ----------
    R1Req    r1_req;
    W2Req    w2_req;
    ClearReq clr_req;

    // ---------- 端口输出（tick 后有效） ----------
    R1Resp   r1_resp;

    explicit ICacheMem(cache::Geometry geometry = DEFAULT_GEOMETRY)
        : r1_resp(geometry.ways), geometry_(geometry),
          sets_(geometry.sets, Set(geometry.ways)) {}

    const cache::Geometry& geometry() const { return geometry_; }

    void reset() {
        for (auto& set : sets_)
            set = Set(geometry_.ways);
        r1_req  = R1Req{};
        w2_req  = W2Req{};
        clr_req = ClearReq{};
        r1_resp = R1Resp(geometry_.ways);
    }

    // 测试专用：倒置 R1/W2/CLR 的采样次序，验证架构不依赖同拍同址返回值。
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

    // ---------- 观测 / 预置（调试、单测用） ----------
    const cache::WayFlags& validWays(int s) const { return sets_[s].valid; }
    bool getValid(int s, int w) const { return sets_[s].valid[w]; }
    Tag  getTag  (int s, int w) const { return sets_[s].tag[w]; }
    Word getWord (int s, int w, int o) const { return sets_[s].data[w][o]; }

    Line getLine(int s, int w) const { return sets_[s].data[w]; }

    void pokeValid(int s, int w, bool v)        { sets_[s].valid[w]    = v; }
    void pokeTag  (int s, int w, Tag t)         { sets_[s].tag[w]    = t; }
    void pokeWord (int s, int w, int o, Word d) { sets_[s].data[w][o] = d; }
    void pokeLine (int s, int w, const Line& l) { sets_[s].data[w] = l; }

    void dump(std::ostream& os = std::cout) const {
        os << "=== ICacheMem dump ===\n";
        for (int s = 0; s < geometry_.sets; ++s) {
            bool any = false;
            for (int w = 0; w < geometry_.ways; ++w) if (sets_[s].valid[w]) any = true;
            if (!any) continue;
            os << "set " << s << ":\n";
            for (int w = 0; w < geometry_.ways; ++w) {
                if (!sets_[s].valid[w]) continue;
                os << "  way" << w
                   << " tag=0x" << std::hex << sets_[s].tag[w] << std::dec
                   << " : ";
                for (int o = 0; o < WORDS_PER_BLOCK; ++o)
                    os << std::hex << std::setw(8) << std::setfill('0')
                       << sets_[s].data[w][o] << " ";
                os << std::dec << "\n";
            }
        }
    }

private:
    void applyWrites() {
        if (w2_req.en) {
            const int s = w2_req.index;
            const int w = w2_req.way;
            sets_[s].tag[w] = w2_req.tag;
            sets_[s].valid[w] = true;
            sets_[s].data[w] = w2_req.line;
        }
        if (clr_req.en)
            sets_[clr_req.index].valid[clr_req.way] = false;
    }

    void sampleReads() {
        if (r1_req.en) {
            const int s = r1_req.index;
            for (int w = 0; w < geometry_.ways; ++w) {
                r1_resp.tag  [w] = sets_[s].tag[w];
                r1_resp.valid[w] = sets_[s].valid[w];
                r1_resp.line[w] = sets_[s].data[w];
            }
        }
    }

    // 每组保存所有路，容量在构造时确定，采样和提交阶段只访问已有存储。
    struct Set {
        explicit Set(int ways) : valid(ways), tag(ways), data(ways) {}

        cache::WayFlags valid;
        std::vector<Tag> tag;
        std::vector<Line> data;
    };

    cache::Geometry geometry_;
    std::vector<Set> sets_;
};

} // namespace icache
