// ICacheTop.hpp -- ICache 顶层组装（64B 整行取指，只读；支持非共享基线与共享池 MSHR）
#pragma once
#include "ICacheParams.hpp"
#include "ICacheMem.hpp"
#include "ICacheMSHR.hpp"
#include "ICacheMSHRShared.hpp"
#include "../Common/ReplacePolicy.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <deque>
#include <vector>
#include <iomanip>
#include <iostream>

namespace icache {

using FifoPolicy = cache::FifoPolicyT<NUM_SETS, NUM_WAYS>;
using LruPolicy  = cache::LruPolicyT<NUM_SETS, NUM_WAYS>;
using PlruPolicy = cache::PlruPolicyT<NUM_SETS, NUM_WAYS>;
using DefaultPolicy = ICACHE_DEFAULT_POLICY_TYPE;

// =============================================================
// Layer 2 : ICacheTop 顶层组装（ICache 架构设计文档 §2/§4/§6/§8/§10）
//
// 组成：
//   - Stage1 / Stage2 两级流水 + 命中判断
//   - ICacheMem（valid/tag/data，R1/W2/CLR/INS）
//   - ICacheMSHR（固定 Entry/Slot 基线）或 ICacheMSHRShared（共享 Slot/FillData 池）
//   - 单条读响应队列（每项为完整 64B Cache 行 + ID）
//   - Way Lock 表 + 可插拔替换策略 Policy
//
// 不包含：
//   - CPU 写请求 / 写响应 / 子字访问
//   - dirty / WriteBackBuffer / 内存写通道
//   - flush / cancel / invalidate（由 CPU/上层处理旧响应）
//   - 压缩指令 / 半字取指
//
// 时序约定：
//   1) 布置输入，调用 eval() 观察组合输出
//   2) 调用 tick() 推进时钟沿（tick 内部会再 eval 一次，幂等）
// =============================================================

template <typename Policy = DefaultPolicy, typename Mshr = ICacheMSHR>
class ICacheTopT {
public:
    // ---------- 响应队列条目：完整 64B 行 ----------
    struct ReadResp {
        Line  rData{};
        CpuId id = 0;
        bool  hit = false;
        bool  merged = false;
    };

    // ---------- 性能观测（只读，不影响功能） ----------
    enum class StallReason {
        NONE = 0,
        RESP_FULL,
        MSHR_FULL,
        NO_WAY,
        MERGE_BLOCKED
    };

    struct PerfCounters {
        uint64_t s1Accepted       = 0;   // Stage1 接收的 CPU 取指请求
        uint64_t cpuReads         = 0;   // 接受的取指请求数（与 s1Accepted 同步）
        uint64_t readHits         = 0;   // Stage2 命中
        uint64_t hitUnderMiss     = 0;   // 有 MSHR 未完成时仍命中
        uint64_t mshrAllocs       = 0;   // 分配 MSHR 条目
        uint64_t mshrMerges       = 0;   // 合并进已有 MSHR 条目
        uint64_t readMerges       = 0;
        uint64_t evictions        = 0;   // victim 原本 valid 的替换
        uint64_t memReads         = 0;   // 内存读请求握手
        uint64_t memRespAccepted  = 0;   // 内存读响应握手（valid && ready）
        uint64_t cpuStallCycles   = 0;   // cpu_valid && !cpu_ready
        uint64_t s2StallCycles    = 0;   // Stage2 冻结拍数
        uint64_t stallRespFull    = 0;
        uint64_t stallMshrFull    = 0;
        uint64_t stallNoWay       = 0;
        uint64_t stallMergeBlocked = 0;
        // CPU 等待只计入 cpuStallS2Stuck。保留旧的 Stage1 计数供 gem5 读取，值为零。
        uint64_t cpuStallS2Stuck      = 0;
        uint64_t cpuStallRespFull     = 0;
        uint64_t cpuStallMshrFull     = 0;
        uint64_t cpuStallNoWay        = 0;
        uint64_t cpuStallMergeBlocked = 0;
        uint64_t cpuStallOther        = 0;
    };

    // ================= 公共输入 =================
    bool  cpu_valid = false;
    Addr  cpu_addr  = 0;      // 必须 64B Cache 行对齐
    CpuId cpu_id    = 0;

    bool  cpuResp_ready = false;

    bool  memReadReq_ready  = false;
    bool  memReadResp_valid = false;
    Line  memReadResp_line{};
    BusId memReadResp_id    = 0;

    // ================= 公共输出 =================
    bool  cpu_ready = false;

    bool  cpuResp_valid  = false;
    Line  cpuResp_rData{};
    CpuId cpuResp_id     = 0;
    bool  cpuResp_hit    = false;
    bool  cpuResp_merged = false;

    bool  memReadReq_valid = false;
    Addr  memReadReq_addr  = 0;
    BusId memReadReq_id    = 0;

    // 内存读响应 valid/ready：共享池版本在无空闲 FillData 时拉低 ready。
    bool  memReadResp_ready = false;

    explicit ICacheTopT(cache::Geometry geometry = DEFAULT_GEOMETRY)
        : cache_(geometry), mshr_(geometry), policy_(geometry),
          locked_(geometry.sets, cache::WayFlags(geometry.ways)) {
        reset();
    }

    void reset() {
        cache_.reset();
        mshr_.reset();
        policy_.reset();

        for (auto& locks : locked_)
            std::fill(locks.begin(), locks.end(), 0);

        readQ_.clear();
        readOutValid_ = false;
        readOut_ = ReadResp{};

        s2Valid_ = false;
        s2Tag_ = 0;
        s2Index_ = 0;
        s2Id_ = 0;

        cpu_valid = false; cpu_addr = 0; cpu_id = 0;
        cpuResp_ready = false;
        memReadReq_ready = false;
        memReadResp_valid = false;
        memReadResp_line.fill(0);
        memReadResp_id = 0;

        cpu_ready = false;
        cpuResp_valid = false; cpuResp_rData.fill(0); cpuResp_id = 0;
        cpuResp_hit = false; cpuResp_merged = false;
        memReadReq_valid = false; memReadReq_addr = 0; memReadReq_id = 0;
        memReadResp_ready = false;

        hit_ = false; hitWay_ = -1;
        hitInMshr2_ = false; canMerge2_ = false;
        needEvict_ = false; victimWay_ = -1;
        s2Stuck_ = false; s2Commit_ = false;
        commitEvict_ = false; doMerge_ = false;
        hitRead_ = false;
        hitReadData_.fill(0);
        fill_ = typename Mshr::FillReq{};
        replay_ = typename Mshr::ReplayReq{};
        replayLast_ = false; replayIndex_ = -1; replayWay_ = -1;
        replayPushOk_ = false;
        pushHitRead_ = false; pushReplayRead_ = false;
        s1Fire_ = false;

        perf_ = PerfCounters{};
        stallReason_ = StallReason::NONE;
    }

    // ================= 组合求值 =================
    void eval() {
        // ---------- 1) Stage2：Cache 命中判断 ----------
        hit_ = false;
        hitWay_ = -1;
        for (int w = 0; w < cache_.geometry().ways; ++w) {
            if (cache_.r1_resp.valid[w] &&
                cache_.r1_resp.tag[w] == s2Tag_ &&
                !locked(s2Index_, w)) {
                hit_ = true;
                hitWay_ = w;
                break;
            }
        }

        // ---------- 2) Stage2：MSHR 匹配 ----------
        const typename Mshr::MatchInfo m2 = mshr_.match(s2Tag_, s2Index_);
        hitInMshr2_ = m2.hit;
        canMerge2_  = m2.mergeable && m2.slotFree;

        // ---------- 3) Stage2：victim 选择（无 dirty / WBB） ----------
        needEvict_ = s2Valid_ && !hit_ && !hitInMshr2_;
        victimWay_ = needEvict_ ? pickVictim(s2Index_) : -1;

        // ---------- 4) Stage2：冻结判定 ----------
        const bool respFull2 = respBlocked();
        const bool hasFree2  = mshr_.hasFree();
        const bool hasWay2   = victimWay_ >= 0;

        s2Stuck_ = s2Valid_ && (
              respFull2
           || (!hit_ && hitInMshr2_ && !canMerge2_)
           || (needEvict_ && (!hasFree2 || !hasWay2))
        );
        s2Commit_ = s2Valid_ && !s2Stuck_;

        stallReason_ = StallReason::NONE;
        if (s2Stuck_) {
            if (respFull2)
                stallReason_ = StallReason::RESP_FULL;
            else if (needEvict_ && !hasFree2)
                stallReason_ = StallReason::MSHR_FULL;
            else if (needEvict_ && !hasWay2)
                stallReason_ = StallReason::NO_WAY;
            else if (!hit_ && hitInMshr2_ && !canMerge2_)
                stallReason_ = StallReason::MERGE_BLOCKED;
        }

        // ---------- 5) Stage1：接收取指请求 ----------
        // Stage2 为空或本拍能提交时，可以接收下一笔。新请求的资源在下一拍检查。
        cpu_ready = !s2Stuck_;
        s1Fire_   = cpu_valid && cpu_ready;
        if (s1Fire_) {
            assert(isLineAligned(cpu_addr));
        }

        // ---------- 6) 读端口 R1（冻结期间保持刷新） ----------
        if (s2Stuck_)
            cache_.r1_req = ICacheMem::R1Req{ true, s2Index_ };
        else if (s1Fire_)
            cache_.r1_req = ICacheMem::R1Req{ true, cache_.geometry().decodeIndex(cpu_addr) };
        else
            cache_.r1_req = ICacheMem::R1Req{};

        // ---------- 7) Stage2 提交动作 ----------
        hitRead_    = s2Commit_ && hit_;
        doMerge_    = s2Commit_ && !hit_ && hitInMshr2_ && canMerge2_;
        commitEvict_ = s2Commit_ && needEvict_ && victimWay_ >= 0;

        // Clear：淘汰原子组，无 R2 / WBB / dirty
        cache_.clr_req = ICacheMem::ClearReq{};
        if (commitEvict_)
            cache_.clr_req = ICacheMem::ClearReq{ true, s2Index_, victimWay_ };

        // MSHR 分配 / 合并
        mshr_.alloc_req = typename Mshr::AllocReq{};
        mshr_.merge_req = typename Mshr::MergeReq{};
        if (commitEvict_) {
            mshr_.alloc_req = typename Mshr::AllocReq{
                true, s2Tag_, s2Index_, victimWay_, s2Id_ };
        } else if (doMerge_) {
            mshr_.merge_req = typename Mshr::MergeReq{
                true, m2.entry, s2Id_ };
        }

        // ---------- 8) MSHR 填充 -> W2 ----------
        fill_ = mshr_.fillReq();
        cache_.w2_req = ICacheMem::W2Req{};
        if (fill_.en)
            cache_.w2_req = ICacheMem::W2Req{
                true, fill_.index, fill_.way, fill_.tag, fill_.line };

        // ---------- 9) 内存侧（仅读） ----------
        const typename Mshr::MemRdReq rd = mshr_.sendReq();
        memReadReq_valid = rd.en;
        memReadReq_addr  = rd.addr;
        memReadReq_id    = rd.id;
        mshr_.mem_rd_ready = memReadReq_ready;
        mshr_.mem_rd_resp  = typename Mshr::MemRdResp{
            memReadResp_valid, memReadResp_id, memReadResp_line };
        memReadResp_ready = mshr_.memReadRespReady();
        mshr_.fill_ready = true;

        // ---------- 10) MSHR 重放 + 响应队列 ----------
        replay_ = mshr_.replayReq();
        replayLast_ = false;
        replayIndex_ = -1;
        replayWay_ = -1;
        if (replay_.en) {
            const typename Mshr::Entry& e = mshr_.entry(replay_.entry);
            replayIndex_ = e.index;
            replayWay_   = e.allocWay;
            replayLast_  = (replay_.slot == e.validCnt - 1);
        }

        pushHitRead_    = hitRead_;
        pushReplayRead_ = replay_.en && !respFull2 && !pushHitRead_;
        replayPushOk_   = pushReplayRead_;
        mshr_.replay_ready = replayPushOk_;

        // ---------- 11) 响应输出 ----------
        cpuResp_valid  = RESP_QUEUE_DEPTH == 1 ? !readQ_.empty() : readOutValid_;
        cpuResp_hit    = false;
        cpuResp_merged = false;
        cpuResp_id     = 0;
        cpuResp_rData.fill(0);
        if (cpuResp_valid) {
            const ReadResp& response = RESP_QUEUE_DEPTH == 1 ? readQ_.front() : readOut_;
            cpuResp_rData  = response.rData;
            cpuResp_id     = response.id;
            cpuResp_hit    = response.hit;
            cpuResp_merged = response.merged;
        }

        // ---------- 12) 命中读数据（完整 64B 行） ----------
        hitReadData_.fill(0);
        if (hitRead_)
            hitReadData_ = cache_.r1_resp.line[hitWay_];
    }

    // ================= 时钟沿 =================
    void tick() {
        eval();

        // ---------- 性能计数 ----------
        if (s1Fire_) {
            ++perf_.s1Accepted;
            ++perf_.cpuReads;
        }
        if (s2Commit_ && hit_) {
            ++perf_.readHits;
            if (mshr_.validEntries() > 0) ++perf_.hitUnderMiss;
        }
        if (doMerge_) {
            ++perf_.mshrMerges;
            ++perf_.readMerges;
        }
        if (commitEvict_) {
            ++perf_.mshrAllocs;
            if (cache_.getValid(s2Index_, victimWay_)) ++perf_.evictions;
        }
        if (memReadReq_valid && memReadReq_ready) ++perf_.memReads;
        if (memReadResp_valid && memReadResp_ready) ++perf_.memRespAccepted;

        if (cpu_valid && !cpu_ready) {
            ++perf_.cpuStallCycles;
            ++perf_.cpuStallS2Stuck;
        }
        if (s2Stuck_) {
            ++perf_.s2StallCycles;
            switch (stallReason_) {
                case StallReason::RESP_FULL:     ++perf_.stallRespFull;     break;
                case StallReason::MSHR_FULL:     ++perf_.stallMshrFull;     break;
                case StallReason::NO_WAY:        ++perf_.stallNoWay;        break;
                case StallReason::MERGE_BLOCKED: ++perf_.stallMergeBlocked; break;
                case StallReason::NONE:          break;
            }
        }

        // 1) 同步响应输出寄存器
        advanceResponseRead(readQ_, readOut_, readOutValid_, cpuResp_ready);

        // 2) 响应推入（命中优先于重放）
        if (pushHitRead_)
            readQ_.push_back(ReadResp{ hitReadData_, s2Id_, true, false });
        else if (pushReplayRead_)
            readQ_.push_back(ReadResp{ replay_.rData, replay_.respID, false,
                                       replay_.slot > 0 });

        // 3) Way Lock：分配时置位，条目释放后清除
        if (commitEvict_)
            locked_[s2Index_][victimWay_] = true;

        // 4) 替换策略
        if (s2Commit_ && hit_)
            policy_.onHit(s2Index_, hitWay_);
        if (fill_.en)
            policy_.onFill(fill_.index, fill_.way);

        // 5) Layer 1 沿
        cache_.tick();
        mshr_.tick();

        // 旧尾 Slot 重放同拍若 Stage2 追加了同行请求，条目仍有效，Way Lock 继续保持。
        if (replayPushOk_ && replayLast_ && !mshr_.entry(replay_.entry).valid)
            locked_[replayIndex_][replayWay_] = false;

        // 6) 两级流水
        if (s2Stuck_) {
            // 保持 Stage2 寄存器
        } else {
            if (s2Valid_) s2Valid_ = false;
            if (s1Fire_) {
                s2Valid_ = true;
                s2Tag_   = cache_.geometry().decodeTag(cpu_addr);
                s2Index_ = cache_.geometry().decodeIndex(cpu_addr);
                s2Id_    = cpu_id;
            }
        }
    }

    // ================= 观测 =================
    ICacheMem&       cache()       { return cache_; }
    const ICacheMem& cache() const { return cache_; }
    const Mshr&      mshr()  const { return mshr_; }

    bool locked(int set, int way) const { return locked_[set][way]; }

    bool   s2Valid() const { return s2Valid_; }
    bool   s2Stuck() const { return s2Stuck_; }
    size_t readQueueSize() const {
        return readQ_.size() + (readOutValid_ ? 1u : 0u);
    }

    // 测试专用：切换 ICacheMem 的读/写采样顺序。
    void setCacheReadFirst(bool v) { cache_.readFirst = v; }

    const PerfCounters& perf() const { return perf_; }
    StallReason stallReason() const { return stallReason_; }

    static const char* stallReasonName(StallReason r) {
        switch (r) {
            case StallReason::NONE:          return "none";
            case StallReason::RESP_FULL:     return "respFull";
            case StallReason::MSHR_FULL:     return "mshrFull";
            case StallReason::NO_WAY:        return "noWay";
            case StallReason::MERGE_BLOCKED: return "mergeBlocked";
        }
        return "?";
    }

    void dump(std::ostream& os = std::cout) const {
        os << "=== ICacheTop dump ===\n";
        os << "cpu_ready=" << cpu_ready
           << " s2Valid=" << s2Valid_
           << " s2Stuck=" << s2Stuck_ << "\n";
        os << "readQ=" << readQueueSize() << "\n";
        os << "-- wayLock --\n";
        for (int s = 0; s < cache_.geometry().sets; ++s) {
            bool any = false;
            for (int w = 0; w < cache_.geometry().ways; ++w) if (locked_[s][w]) any = true;
            if (!any) continue;
            os << " set" << s << " : ";
            for (int w = 0; w < cache_.geometry().ways; ++w)
                os << (locked_[s][w] ? 'L' : '.');
            os << "\n";
        }
        cache_.dump(os);
        mshr_.dump(os);
    }

private:
    template <typename Response>
    static void advanceResponseRead(std::deque<Response>& queue, Response& output,
                                    bool& outputValid, bool ready) {
        if (RESP_QUEUE_DEPTH == 1) {
            if (ready && !queue.empty()) queue.pop_front();
            return;
        }
        if (!outputValid || ready) {
            outputValid = !queue.empty();
            if (outputValid) {
                output = queue.front();
                queue.pop_front();
            }
        }
    }

    bool respBlocked() const {
        return readQueueSize() >= RESP_QUEUE_DEPTH;
    }

    int pickVictim(int set) const {
        return policy_.getVictim(set, cache_.validWays(set), locked_[set]);
    }

    // ---------- 子模块 ----------
    ICacheMem   cache_;
    Mshr        mshr_;
    Policy      policy_;

    // ---------- 状态 ----------
    std::vector<cache::WayFlags> locked_;

    std::deque<ReadResp> readQ_;
    ReadResp readOut_{};
    bool readOutValid_ = false;

    // Stage2 流水寄存器
    bool  s2Valid_ = false;
    Tag   s2Tag_   = 0;
    int   s2Index_ = 0;
    CpuId s2Id_    = 0;

    // ---------- 组合中间量 ----------
    bool s1Fire_ = false;
    bool hit_ = false;
    int  hitWay_ = -1;
    bool hitInMshr2_ = false;
    bool canMerge2_ = false;
    bool needEvict_ = false;
    int  victimWay_ = -1;
    bool s2Stuck_ = false;
    bool s2Commit_ = false;
    bool commitEvict_ = false;
    bool doMerge_ = false;
    bool hitRead_ = false;
    Line hitReadData_{};

    typename Mshr::FillReq   fill_{};
    typename Mshr::ReplayReq replay_{};
    bool replayLast_ = false;
    int  replayIndex_ = -1;
    int  replayWay_ = -1;
    bool replayPushOk_ = false;

    bool pushHitRead_ = false;
    bool pushReplayRead_ = false;

    // ---------- 性能观测 ----------
    PerfCounters perf_{};
    StallReason  stallReason_ = StallReason::NONE;
};

// ---------- 常用实例化 ----------
using ICacheTop     = ICacheTopT<>;
using ICacheTopFifo = ICacheTopT<FifoPolicy>;
using ICacheTopLru  = ICacheTopT<LruPolicy>;
using ICacheTopPlru = ICacheTopT<PlruPolicy>;

// 共享池版本（方案 B）：共享 Slot 池 + 共享 FillData 池 + memReadResp valid/ready。
using ICacheTopShared     = ICacheTopT<DefaultPolicy, ICacheMSHRShared>;
using ICacheTopSharedFifo = ICacheTopT<FifoPolicy, ICacheMSHRShared>;
using ICacheTopSharedLru  = ICacheTopT<LruPolicy,  ICacheMSHRShared>;
using ICacheTopSharedPlru = ICacheTopT<PlruPolicy, ICacheMSHRShared>;

} // namespace icache
