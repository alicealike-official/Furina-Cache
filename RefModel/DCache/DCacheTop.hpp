// DCacheTop.hpp
#pragma once
#include "DCacheParams.hpp"
#include "DCacheMem.hpp"
#include "DCacheMSHR.hpp"
#include "DCacheMSHRShared.hpp"
#include "WriteBackBuffer.hpp"
#include "WriteBackBufferShared.hpp"
#include "../Common/ReplacePolicy.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <deque>
#include <vector>
#include <iomanip>
#include <iostream>

namespace dcache {

using FifoPolicy = cache::FifoPolicyT<NUM_SETS, NUM_WAYS>;
using LruPolicy  = cache::LruPolicyT<NUM_SETS, NUM_WAYS>;
using PlruPolicy = cache::PlruPolicyT<NUM_SETS, NUM_WAYS>;
using DefaultPolicy = DCACHE_DEFAULT_POLICY_TYPE;

// =============================================================
// Layer 2 : DCacheTop 顶层组装（替换策略由模板参数注入）
//
// 对应文档：§2、§6、§9、§10、§11、§12、§13
//
// 组成：
//   - Stage1 / Stage2 两级流水 + 命中判断
//   - DCacheMem（存储体）
//   - DCacheMSHR（未命中 / 合并 / 填充 / 重放）
//   - WriteBackBuffer（脏行写回）
//   - 读 / 写响应队列
//   - Way Lock 表 + 可插拔替换策略 Policy（§10.1）
//
// 用法：
//   DCacheTop top;                  // 默认 Tree-PLRU
//   DCacheTopFifo fifoTop;           // 显式选择 FIFO
//   DCacheTopLru lruTop;             // = DCacheTopT<LruPolicy>
//   DCacheTopPlru plruTop;           // = DCacheTopT<PlruPolicy>
//   DCacheTopT<MyPolicy> myTop;     // 自定义策略，只需满足 ReplacePolicy.hpp
//                                  // 里描述的 Policy Concept
//
// 时序约定（与三个 Layer 1 模块一致）：
//   1) 布置输入，调用 eval() 观察组合输出
//   2) 调用 tick() 推进时钟沿（tick 内部会再 eval 一次，幂等）
//
//   bool ok = top.cpu_ready;   // eval() 之后有效
//   top.tick();
//
// 说明：
//   - cpu_ready / 响应 valid / 内存请求 valid 都是"本拍组合输出"
//   - tick() 之后这些字段仍保留本拍的值；下一拍前请重新 eval()
// =============================================================

template <typename Policy = DefaultPolicy, typename Mshr = DCacheMSHR, typename Wbb = WriteBackBuffer>
class DCacheTopT {
public:
    // ---------- 响应队列条目 ----------
    // hit    : 该响应来自 Cache 命中（Stage2 直接命中）
    // merged : 该响应来自 DCacheMSHR 合并 Slot（slot > 0），不是新分配条目
    struct ReadResp  { Word rData = 0; CpuId id = 0; bool hit = false; bool merged = false; };
    struct WriteResp { CpuId id = 0; bool hit = false; bool merged = false; };

    // ---------- 性能观测（只读，不影响功能） ----------
    // Stage2 冻结原因（多条件同时成立时按下面枚举顺序取第一个）
    enum class StallReason {
        NONE = 0,
        RESP_FULL,       // 响应队列满
        WBB_FULL,        // 脏 victim 但 WBB 无空槽
        MSHR_FULL,       // 需要分配 DCacheMSHR 但条目满
        NO_WAY,          // 需要 victim 但本组无可替换路（全锁/全忙）
        MERGE_BLOCKED,   // DCacheMSHR 命中但不可合并（FILL 或 Slot 满）
        WB_SAME          // 同地址写回未完成
    };

    struct PerfCounters {
        uint64_t s1Accepted     = 0;   // Stage1 接收的 CPU 请求
        uint64_t cpuReads       = 0;
        uint64_t cpuWrites      = 0;
        uint64_t readHits       = 0;   // Stage2 命中读
        uint64_t writeHits      = 0;   // Stage2 命中写
        uint64_t hitUnderMiss   = 0;   // 有 DCacheMSHR 未完成时仍命中的请求
        uint64_t mshrAllocs     = 0;   // 未命中分配 DCacheMSHR 条目（含冷行填充）
        uint64_t mshrMerges     = 0;   // 合并进已有 DCacheMSHR 条目（读+写）
        uint64_t readMerges     = 0;
        uint64_t writeMerges    = 0;
        uint64_t evictions      = 0;   // victim 为 valid 的替换
        uint64_t dirtyEvictions = 0;   // victim 为脏的替换
        uint64_t writebacks     = 0;   // 装入 WBB 的写回行
        uint64_t memReads       = 0;   // 内存读请求握手
        uint64_t memRespAccepted = 0;   // 内存读响应握手
        uint64_t memRespHoldCycles = 0; // 完整响应已就绪但无空闲 FillData
        uint64_t memWrites      = 0;   // 内存写握手
        uint64_t cpuStallCycles = 0;   // cpu_valid && !cpu_ready 的拍数
        uint64_t s2StallCycles  = 0;   // Stage2 冻结拍数
        uint64_t stallRespFull    = 0;
        uint64_t stallWbbFull     = 0;
        uint64_t stallMshrFull    = 0;
        uint64_t stallNoWay       = 0;
        uint64_t stallMergeBlocked = 0;
        uint64_t stallWbSame      = 0;
        // CPU 等待只计入 cpuStallS2Stuck。其余 Stage1 计数保持零，兼容 gem5 统计接口。
        uint64_t cpuStallS2Stuck      = 0;
        uint64_t cpuStallRespFull    = 0;
        uint64_t cpuStallWbbFull     = 0;
        uint64_t cpuStallMshrFull    = 0;
        uint64_t cpuStallNoWay       = 0;
        uint64_t cpuStallWbSame      = 0;
        uint64_t cpuStallMergeBlocked = 0;
        uint64_t cpuStallOther       = 0;
    };

    // ================= 公共输入 =================
    // CPU 请求
    bool  cpu_valid = false;
    Addr  cpu_addr  = 0;
    bool  cpu_wrEn  = false;
    Word  cpu_wData = 0;
    uint8_t cpu_size = 4;                 // 1 / 2 / 4 字节
    ByteMask cpu_wMask = FULL_WORD_MASK;  // 写字节使能，读请求忽略
    CpuId cpu_id    = 0;

    // CPU 响应反压
    bool  cpuReadResp_ready  = false;
    bool  cpuWriteResp_ready = false;

    // 内存侧
    bool  memReadReq_ready   = false;
    bool  memReadResp_valid  = false;
    Line  memReadResp_line{};
    BusId memReadResp_id     = 0;

    bool  memWriteReq_ready  = false;
    bool  memWriteResp_valid = false;
    BusId memWriteResp_id    = 0;

    // ================= 公共输出 =================
    bool  cpu_ready = false;

    bool  cpuReadResp_valid = false;
    Word  cpuReadResp_rData = 0;
    CpuId cpuReadResp_id    = 0;
    bool  cpuReadResp_hit   = false;   // 观测：Cache 命中
    bool  cpuReadResp_merged = false;  // 观测：DCacheMSHR 合并

    bool  cpuWriteResp_valid = false;
    CpuId cpuWriteResp_id    = 0;
    bool  cpuWriteResp_hit   = false;
    bool  cpuWriteResp_merged = false;

    bool  memReadResp_ready = false;
    bool  memReadReq_valid = false;
    Addr  memReadReq_addr  = 0;
    BusId memReadReq_id    = 0;

    bool  memWriteReq_valid = false;
    Addr  memWriteReq_addr  = 0;
    BusId memWriteReq_id    = 0;
    Line  memWriteReq_line{};

    // ================= 构造 / 复位 =================
    explicit DCacheTopT(cache::Geometry geometry = DEFAULT_GEOMETRY,
                        int fillSlots = Mshr::FILL_SLOT_COUNT)
        : cache_(geometry), mshr_(geometry, fillSlots), policy_(geometry),
          locked_(geometry.sets, cache::WayFlags(geometry.ways)) {
        reset();
    }

    void reset() {
        cache_.reset();
        mshr_.reset();
        wbb_.reset();
        policy_.reset();

        for (auto& locks : locked_)
            std::fill(locks.begin(), locks.end(), 0);

        readQ_.clear();
        writeQ_.clear();
        readOutValid_ = false; writeOutValid_ = false;
        readOut_ = ReadResp{}; writeOut_ = WriteResp{};

        s2Valid_ = false;
        s2Tag_ = 0; s2Index_ = 0; s2WordOff_ = 0; s2BlockAddr_ = 0;
        s2Size_ = 4; s2WMask_ = FULL_WORD_MASK;
        s2WrEn_ = false; s2WData_ = 0; s2Id_ = 0;

        prevW1Valid_ = false; prevW1Set_ = 0; prevW1Way_ = 0;
        prevW1WordOff_ = 0; prevW1Data_ = 0; prevW1Mask_ = FULL_WORD_MASK;

        pushPending_ = false; pushSlot_ = -1;

        // 输入
        cpu_valid = false; cpu_addr = 0; cpu_wrEn = false; cpu_wData = 0;
        cpu_size = 4; cpu_wMask = FULL_WORD_MASK; cpu_id = 0;
        cpuReadResp_ready = false; cpuWriteResp_ready = false;
        memReadReq_ready = false; memReadResp_valid = false;
        memReadResp_ready = false;
        memReadResp_line.fill(0); memReadResp_id = 0;
        memWriteReq_ready = false; memWriteResp_valid = false; memWriteResp_id = 0;

        // 输出
        cpu_ready = false;
        cpuReadResp_valid = false; cpuReadResp_rData = 0; cpuReadResp_id = 0;
        cpuReadResp_hit = false; cpuReadResp_merged = false;
        cpuWriteResp_valid = false; cpuWriteResp_id = 0;
        cpuWriteResp_hit = false; cpuWriteResp_merged = false;
        memReadReq_valid = false; memReadReq_addr = 0; memReadReq_id = 0;
        memWriteReq_valid = false; memWriteReq_addr = 0; memWriteReq_id = 0;
        memWriteReq_line.fill(0);

        // 组合中间量
        hit_ = false; hitWay_ = -1;
        hitInMshr2_ = false; canMerge2_ = false;
        needEvict_ = false; victimWay_ = -1; victimDirty_ = false;
        victimTag_ = 0; victimBlockAddr_ = 0;
        rsvOk_ = true; rsvSlot_ = -1;
        s2Stuck_ = false; s2Commit_ = false;
        commitEvict_ = false; doMerge_ = false;
        hitRead_ = false; hitWrite_ = false;
        hitReadData_ = 0;
        fill_ = typename Mshr::FillReq{};
        replay_ = typename Mshr::ReplayReq{};
        replayLast_ = false; replayIndex_ = -1; replayWay_ = -1;
        replayPushOk_ = false;
        pushHitRead_ = false; pushHitWrite_ = false;
        pushReplayRead_ = false; pushReplayWrite_ = false;
        s1Fire_ = false;

        // 性能观测
        perf_ = PerfCounters{};
        stallReason_ = StallReason::NONE;
    }

    // ================= 组合求值 =================
    // 计算本拍所有组合信号，并把请求布置到三个 Layer 1 模块的输入端口。
    // 可多次调用（幂等）；tick() 内部也会调用。
    void eval() {
        // ---------- 0) CPU 地址分解 ----------
        const int  cIdx  = cache_.geometry().decodeIndex(cpu_addr);
        const int  cWoff = decodeWordOff(cpu_addr);

        // ---------- 1) Stage2：命中判断 ----------
        hit_ = false; hitWay_ = -1;
        for (int w = 0; w < cache_.geometry().ways; ++w) {
            if (cache_.r1_resp.valid[w] &&
                cache_.r1_resp.tag[w] == s2Tag_ &&
                !locked(s2Index_, w)) {
                hit_ = true;
                hitWay_ = w;
                break;
            }
        }

        // ---------- 2) Stage2：DCacheMSHR 匹配 ----------
        const typename Mshr::MatchInfo m2 = mshr_.match(s2Tag_, s2Index_, s2WrEn_);
        hitInMshr2_ = m2.hit;
        canMerge2_  = m2.mergeable && m2.slotFree;

        // ---------- 3) Stage2：victim 选择 / WBB 预留 ----------
        needEvict_ = s2Valid_ && !hit_ && !hitInMshr2_;
        victimWay_ = needEvict_ ? pickVictim(s2Index_) : -1;
        // 只有"有效且脏"的行才需要写回；清 valid 时不清 dirty（§5.4），
        // 因此无效路上的残留 dirty 绝不能触发预留/写回（§8.4）。
        victimDirty_ = (victimWay_ >= 0) && cache_.getValid(s2Index_, victimWay_) &&
                       cache_.getDirty(s2Index_, victimWay_);
        victimTag_ = (victimWay_ >= 0) ? cache_.getTag(s2Index_, victimWay_) : 0;
        victimBlockAddr_ = cache_.geometry().blockAddr(victimTag_, s2Index_);

        const typename Wbb::RsvResp rsv = wbb_.reserve();   // 纯组合
        rsvOk_   = !victimDirty_ || rsv.ok;
        rsvSlot_ = rsv.slot;

        // ---------- 4) Stage2：冻结判定（§11.2） ----------
        const bool respFull2 = respAnyFull();
        const bool wbSame2   = wbb_.hasSameAddr(s2BlockAddr_);
        const bool hasFree2  = mshr_.hasFree();
        const bool hasWay2   = victimWay_ >= 0;
        const bool reserveFail = needEvict_ && !rsvOk_;

        s2Stuck_ = s2Valid_ && (
              respFull2
           || (!hit_ && hitInMshr2_ && !canMerge2_)
           || (needEvict_ && (!hasFree2 || !hasWay2))
           || (!hit_ && wbSame2)
           || reserveFail
        );
        s2Commit_ = s2Valid_ && !s2Stuck_;

        // 冻结原因（只观测；多条件同时成立时按枚举顺序取第一个）
        stallReason_ = StallReason::NONE;
        if (s2Stuck_) {
            if (respFull2)
                stallReason_ = StallReason::RESP_FULL;
            else if (reserveFail)
                stallReason_ = StallReason::WBB_FULL;
            else if (needEvict_ && !hasFree2)
                stallReason_ = StallReason::MSHR_FULL;
            else if (needEvict_ && !hasWay2)
                stallReason_ = StallReason::NO_WAY;
            else if (!hit_ && hitInMshr2_ && !canMerge2_)
                stallReason_ = StallReason::MERGE_BLOCKED;
            else if (!hit_ && wbSame2)
                stallReason_ = StallReason::WB_SAME;
        }

        // v2.1：每次握手只占用一份流水寄存器。
        // 当前 Stage2 为空或本拍能提交，就能接收下一笔。资源冲突由 Stage2 保持并重查。
        cpu_ready = !s2Stuck_;
        s1Fire_ = cpu_valid && cpu_ready;

        if (s1Fire_) {
            assert(validAccessSize(cpu_size));
            assert(alignedAccess(cpu_addr, cpu_size));
            assert((cpu_wMask & ~FULL_WORD_MASK) == 0);
            if (cpu_wrEn) assert(cpu_wMask != 0);
        }

        // ---------- 6) 读端口 R1（冻结期间保持刷新） ----------
        if (s2Stuck_)
            cache_.r1_req = DCacheMem::R1Req{ true, s2Index_, s2WordOff_ };
        else if (s1Fire_)
            cache_.r1_req = DCacheMem::R1Req{ true, cIdx, cWoff };
        else
            cache_.r1_req = DCacheMem::R1Req{};

        // ---------- 7) Stage2 提交动作 ----------
        hitRead_  = s2Commit_ && hit_ && !s2WrEn_;
        hitWrite_ = s2Commit_ && hit_ && s2WrEn_;
        doMerge_  = s2Commit_ && !hit_ && hitInMshr2_ && canMerge2_;
        commitEvict_ = s2Commit_ && needEvict_ && victimWay_ >= 0 && rsvOk_;

        // W1：命中单字写
        cache_.w1_req = DCacheMem::W1Req{};
        if (hitWrite_)
            cache_.w1_req = DCacheMem::W1Req{
                true, s2Index_, hitWay_, s2WordOff_, s2WData_, s2WMask_ };

        // Clear / R2：淘汰原子组（§8.4 / §12.3）
        cache_.clr_req = DCacheMem::ClearReq{};
        cache_.r2_req  = DCacheMem::R2Req{};
        if (commitEvict_) {
            cache_.clr_req = DCacheMem::ClearReq{ true, s2Index_, victimWay_ };
            if (victimDirty_)
                cache_.r2_req = DCacheMem::R2Req{ true, s2Index_, victimWay_ };
        }

        // DCacheMSHR 分配 / 合并
        mshr_.alloc_req = typename Mshr::AllocReq{};
        mshr_.merge_req = typename Mshr::MergeReq{};
        if (commitEvict_) {
            mshr_.alloc_req = typename Mshr::AllocReq{
                true, s2Tag_, s2Index_, victimWay_, s2WrEn_, s2WData_,
                s2WordOff_, s2Id_, victimDirty_ ? rsvSlot_ : -1, s2WMask_ };
        } else if (doMerge_) {
            mshr_.merge_req = typename Mshr::MergeReq{
                true, m2.entry, s2WrEn_, s2WData_, s2WordOff_, s2Id_, s2WMask_ };
        }

        // WBB 预留（仅脏 victim）
        wbb_.rsv_req = typename Wbb::RsvReq{};
        if (commitEvict_ && victimDirty_)
            wbb_.rsv_req = typename Wbb::RsvReq{ true, victimBlockAddr_ };

        // ---------- 8) DCacheMSHR 填充 -> W2 ----------
        fill_ = mshr_.fillReq();
        cache_.w2_req = DCacheMem::W2Req{};
        if (fill_.en)
            cache_.w2_req = DCacheMem::W2Req{
                true, fill_.index, fill_.way, fill_.tag, fill_.dirty, fill_.line };

        // ---------- 9) WBB push（上一拍预留的槽） ----------
        wbb_.push_req = typename Wbb::PushReq{};
        if (pushPending_)
            wbb_.push_req = typename Wbb::PushReq{
                true, pushSlot_, cache_.r2_resp.line };

        // ---------- 10) 内存侧 ----------
        const typename Mshr::MemRdReq rd = mshr_.sendReq();          // 发送仲裁（锁存）
        memReadReq_valid = rd.en;
        memReadReq_addr  = rd.addr;
        memReadReq_id    = rd.id;
        mshr_.mem_rd_ready = memReadReq_ready;
        memReadResp_ready = mshr_.memReadRespReady();
        mshr_.mem_rd_resp  = typename Mshr::MemRdResp{
            memReadResp_valid, memReadResp_id, memReadResp_line };

        const typename Wbb::MemWrReq wr = wbb_.sendReq();
        memWriteReq_valid = wr.en;
        memWriteReq_addr  = wr.addr;
        memWriteReq_id    = wr.id;
        memWriteReq_line  = wr.data;
        wbb_.mem_wr_ready = memWriteReq_ready;
        wbb_.mem_wr_resp  = typename Wbb::MemWrResp{
            memWriteResp_valid, memWriteResp_id };

        mshr_.fill_ready = true;

        // ---------- 11) DCacheMSHR 重放 + 响应队列 ----------
        replay_ = mshr_.replayReq();
        replayLast_ = false; replayIndex_ = -1; replayWay_ = -1;
        if (replay_.en) {
            const typename Mshr::Entry& e = mshr_.entry(replay_.entry);
            replayIndex_ = e.index;
            replayWay_   = e.allocWay;
            replayLast_  = (replay_.slot == e.validCnt - 1);
        }

        const bool readQFull  = readQueueSize()  >= RESP_QUEUE_DEPTH;
        const bool writeQFull = writeQueueSize() >= RESP_QUEUE_DEPTH;

        pushHitRead_  = hitRead_  && !readQFull;
        pushHitWrite_ = hitWrite_ && !writeQFull;

        // 同一队列内：命中优先于重放（§6.7 / §9.3）
        pushReplayRead_  = replay_.en && !replay_.isWrite &&
                           !readQFull  && !pushHitRead_;
        pushReplayWrite_ = replay_.en &&  replay_.isWrite &&
                           !writeQFull && !pushHitWrite_;
        replayPushOk_ = pushReplayRead_ || pushReplayWrite_;
        mshr_.replay_ready = replayPushOk_;

        // ---------- 12) 响应输出 ----------
        cpuReadResp_valid  = RESP_QUEUE_DEPTH == 1 ? !readQ_.empty() : readOutValid_;
        cpuReadResp_hit    = false;
        cpuReadResp_merged = false;
        if (cpuReadResp_valid) {
            const ReadResp& response = RESP_QUEUE_DEPTH == 1 ? readQ_.front() : readOut_;
            cpuReadResp_rData  = response.rData;
            cpuReadResp_id     = response.id;
            cpuReadResp_hit    = response.hit;
            cpuReadResp_merged = response.merged;
        }
        cpuWriteResp_valid  = RESP_QUEUE_DEPTH == 1 ? !writeQ_.empty() : writeOutValid_;
        cpuWriteResp_hit    = false;
        cpuWriteResp_merged = false;
        if (cpuWriteResp_valid) {
            const WriteResp& response = RESP_QUEUE_DEPTH == 1 ? writeQ_.front() : writeOut_;
            cpuWriteResp_id     = response.id;
            cpuWriteResp_hit    = response.hit;
            cpuWriteResp_merged = response.merged;
        }

        // ---------- 13) 命中读数据 + RAW 旁路（§6.6） ----------
        hitReadData_ = 0;
        if (hitRead_) {
            hitReadData_ = cache_.r1_resp.data[hitWay_];
            if (prevW1Valid_ && prevW1Set_ == s2Index_ &&
                prevW1Way_ == hitWay_ && prevW1WordOff_ == s2WordOff_)
                hitReadData_ = mergeBytes(hitReadData_, prevW1Data_, prevW1Mask_);
        }
    }

    // ================= 时钟沿 =================
    void tick() {
        eval();   // 确保所有模块输入与组合信号都是本拍的

        // ---------- 性能计数（每拍一次；基于本拍组合结果与拍初状态） ----------
        if (s1Fire_) {
            ++perf_.s1Accepted;
            if (cpu_wrEn) ++perf_.cpuWrites;
            else          ++perf_.cpuReads;
        }
        if (s2Commit_ && hit_) {
            if (s2WrEn_) ++perf_.writeHits;
            else         ++perf_.readHits;
            if (mshr_.validEntries() > 0) ++perf_.hitUnderMiss;
        }
        if (doMerge_) {
            ++perf_.mshrMerges;
            if (s2WrEn_) ++perf_.writeMerges;
            else         ++perf_.readMerges;
        }
        if (commitEvict_) {
            ++perf_.mshrAllocs;
            // 拍初状态：cold fill 用的是 invalid way，不算替换
            if (cache_.getValid(s2Index_, victimWay_)) {
                ++perf_.evictions;
                if (victimDirty_) ++perf_.dirtyEvictions;
            }
        }
        if (pushPending_) ++perf_.writebacks;
        if (memReadReq_valid  && memReadReq_ready)  ++perf_.memReads;
        if (memReadResp_valid) {
            if (memReadResp_ready) ++perf_.memRespAccepted;
            else ++perf_.memRespHoldCycles;
        }
        if (memWriteReq_valid && memWriteReq_ready) ++perf_.memWrites;

        if (cpu_valid && !cpu_ready) {
            ++perf_.cpuStallCycles;
            ++perf_.cpuStallS2Stuck;
        }
        if (s2Stuck_) {
            ++perf_.s2StallCycles;
            switch (stallReason_) {
                case StallReason::RESP_FULL:     ++perf_.stallRespFull;     break;
                case StallReason::WBB_FULL:      ++perf_.stallWbbFull;      break;
                case StallReason::MSHR_FULL:     ++perf_.stallMshrFull;     break;
                case StallReason::NO_WAY:        ++perf_.stallNoWay;        break;
                case StallReason::MERGE_BLOCKED: ++perf_.stallMergeBlocked; break;
                case StallReason::WB_SAME:       ++perf_.stallWbSame;       break;
                case StallReason::NONE:          break;
            }
        }

        // 1) 同步读出：仅从沿前已有的数据预取，随后才处理本沿入队。
        // 输出有效且受阻时保持；被消费或输出为空时可加载下一笔。
        advanceResponseRead(readQ_, readOut_, readOutValid_, cpuReadResp_ready);
        advanceResponseRead(writeQ_, writeOut_, writeOutValid_, cpuWriteResp_ready);

        // 2) 响应推入（命中优先于重放）
        if (pushHitRead_)
            readQ_.push_back(ReadResp{ hitReadData_, s2Id_, true, false });
        else if (pushReplayRead_)
            readQ_.push_back(ReadResp{ replay_.rData, replay_.respID, false,
                                       replay_.slot > 0 });

        if (pushHitWrite_)
            writeQ_.push_back(WriteResp{ s2Id_, true, false });
        else if (pushReplayWrite_)
            writeQ_.push_back(WriteResp{ replay_.respID, false,
                                         replay_.slot > 0 });

        // 3) Way Lock（与 DCacheMSHR 条目同生同死）
        if (commitEvict_)
            locked_[s2Index_][victimWay_] = true;

        // 4) WBB push 流水：本拍消费旧的，下一拍 push 新预留的
        if (pushPending_) pushPending_ = false;
        if (commitEvict_ && victimDirty_) {
            pushPending_ = true;
            pushSlot_    = rsvSlot_;
        }

        // 5) 替换策略
        if (s2Commit_ && hit_)
            policy_.onHit(s2Index_, hitWay_);
        if (fill_.en)
            policy_.onFill(fill_.index, fill_.way);

        // 6) RAW 旁路寄存器
        if (s2Commit_ && hit_ && s2WrEn_) {
            prevW1Valid_   = true;
            prevW1Set_     = s2Index_;
            prevW1Way_     = hitWay_;
            prevW1WordOff_ = s2WordOff_;
            prevW1Data_    = s2WData_;
            prevW1Mask_    = s2WMask_;
        } else {
            prevW1Valid_ = false;
        }

        // 7) 三个 Layer 1 模块的沿
        cache_.tick();
        mshr_.tick();
        wbb_.tick();

        // 重放最后一个 Slot 时：如果同拍又向同一 Entry 追加了新 Slot，
        // Entry 在 mshr_.tick() 后仍保持 valid，此时不能清除 Way Lock。
        // 放在 mshr_.tick() 之后用实际存活状态判定，兼容共享 Slot 链表。
        if (replayPushOk_ && replayLast_ && !mshr_.entry(replay_.entry).valid)
            locked_[replayIndex_][replayWay_] = false;

        // 8) 两级流水
        if (s2Stuck_) {
            // Stage2 冻结：保持 s2 寄存器
        } else {
            if (s2Valid_) s2Valid_ = false;
            if (s1Fire_) {
                s2Valid_     = true;
                s2Tag_       = cache_.geometry().decodeTag(cpu_addr);
                s2Index_     = cache_.geometry().decodeIndex(cpu_addr);
                s2WordOff_   = decodeWordOff(cpu_addr);
                s2BlockAddr_ = toBlockAddr(cpu_addr);
                s2Size_      = cpu_size;
                s2WMask_     = cpu_wMask;
                s2WrEn_      = cpu_wrEn;
                s2WData_     = cpu_wData;
                s2Id_        = cpu_id;
            }
        }
    }

    // ================= 观测 =================
    DCacheMem&             cache()       { return cache_; }
    const DCacheMem&       cache() const { return cache_; }
    const Mshr&           mshr()  const { return mshr_;  }
    const Wbb&            wbb()  const { return wbb_;   }

    bool locked(int set, int way) const { return locked_[set][way]; }

    bool   s2Valid()        const { return s2Valid_; }
    bool   s2Stuck()        const { return s2Stuck_; }
    size_t readQueueSize()  const { return readQ_.size() + (readOutValid_ ? 1u : 0u); }
    size_t writeQueueSize() const { return writeQ_.size() + (writeOutValid_ ? 1u : 0u); }

    // 测试专用：切换 DCacheMem 的读/写采样顺序（默认写优先）。
    // 用于验证 §6.6 旁路与 §2.5 的 !wayLocked 旧快照窗口。
    void setCacheReadFirst(bool v) { cache_.readFirst = v; }

    // 性能观测（只读；计数器在 tick() 中累加）
    const PerfCounters& perf() const { return perf_; }
    StallReason stallReason() const { return stallReason_; }

    static const char* stallReasonName(StallReason r) {
        switch (r) {
            case StallReason::NONE:           return "none";
            case StallReason::RESP_FULL:      return "respFull";
            case StallReason::WBB_FULL:       return "wbbFull";
            case StallReason::MSHR_FULL:      return "mshrFull";
            case StallReason::NO_WAY:         return "noWay";
            case StallReason::MERGE_BLOCKED:  return "mergeBlocked";
            case StallReason::WB_SAME:        return "wbSame";
        }
        return "?";
    }

    void dump(std::ostream& os = std::cout) const {
        os << "=== DCacheTop dump ===\n";
        os << "cpu_ready=" << cpu_ready
           << " s2Valid=" << s2Valid_
           << " s2Stuck=" << s2Stuck_ << "\n";
        os << "readQ=" << readQueueSize() << " writeQ=" << writeQueueSize() << "\n";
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
        wbb_.dump(os);
    }

private:
    // ---------- 小工具 ----------
    // 对应 StreamFifo 默认的同步存储读口。输出寄存器也计入总容量，
    // 预取不释放容量；只有 CPU 实际接受响应才释放一个位置。
    template<typename Response>
    static void advanceResponseRead(std::deque<Response>& queue, Response& output,
                                    bool& outputValid, bool ready) {
        // StreamFifo 深度为 1 时使用单寄存器，不另加同步读级。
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

    // 任一响应队列满时，已占用的 Stage2 冻结，空闲的 Stage2 可以接收一笔。
    bool respAnyFull() const {
        return readQueueSize() >= RESP_QUEUE_DEPTH ||
               writeQueueSize() >= RESP_QUEUE_DEPTH;
    }

    int pickVictim(int set) const {
        return policy_.getVictim(set, cache_.validWays(set), locked_[set]);
    }

    // ---------- 子模块 ----------
    DCacheMem       cache_;
    Mshr           mshr_;
    Wbb            wbb_;
    Policy         policy_;

    // ---------- 状态 ----------
    std::vector<cache::WayFlags> locked_;

    std::deque<ReadResp>  readQ_;
    std::deque<WriteResp> writeQ_;
    // SRAM 同步读出的响应寄存器；queue 保存尚未预取的响应。
    ReadResp readOut_{};
    WriteResp writeOut_{};
    bool readOutValid_ = false;
    bool writeOutValid_ = false;

    // Stage2 流水寄存器
    bool  s2Valid_ = false;
    Tag   s2Tag_ = 0;
    int   s2Index_ = 0;
    int   s2WordOff_ = 0;
    Addr  s2BlockAddr_ = 0;
    uint8_t s2Size_ = 4;
    ByteMask s2WMask_ = FULL_WORD_MASK;
    bool  s2WrEn_ = false;
    Word  s2WData_ = 0;
    CpuId s2Id_ = 0;

    // RAW 旁路（上一拍的命中写）
    bool prevW1Valid_ = false;
    int  prevW1Set_ = 0;
    int  prevW1Way_ = 0;
    int  prevW1WordOff_ = 0;
    Word prevW1Data_ = 0;
    ByteMask prevW1Mask_ = FULL_WORD_MASK;

    // WBB push 流水
    bool pushPending_ = false;
    int  pushSlot_ = -1;

    // ---------- 组合中间量（eval 写入，tick 使用） ----------
    bool  s1Fire_ = false;
    bool  hit_ = false;
    int   hitWay_ = -1;
    bool  hitInMshr2_ = false;
    bool  canMerge2_ = false;
    bool  needEvict_ = false;
    int   victimWay_ = -1;
    bool  victimDirty_ = false;
    Tag   victimTag_ = 0;
    Addr  victimBlockAddr_ = 0;
    bool  rsvOk_ = true;
    int   rsvSlot_ = -1;
    bool  s2Stuck_ = false;
    bool  s2Commit_ = false;
    bool  commitEvict_ = false;
    bool  doMerge_ = false;
    bool  hitRead_ = false;
    bool  hitWrite_ = false;
    Word  hitReadData_ = 0;

    typename Mshr::FillReq   fill_{};
    typename Mshr::ReplayReq replay_{};
    bool replayLast_ = false;
    int  replayIndex_ = -1;
    int  replayWay_ = -1;
    bool replayPushOk_ = false;

    bool pushHitRead_ = false;
    bool pushHitWrite_ = false;
    bool pushReplayRead_ = false;
    bool pushReplayWrite_ = false;

    // ---------- 性能观测 ----------
    PerfCounters perf_{};
    StallReason  stallReason_ = StallReason::NONE;
};

// ---------- 常用实例化（编译期选定策略，§10.1） ----------
using DCacheTop     = DCacheTopT<>;
using DCacheTopFifo = DCacheTopT<FifoPolicy>;
using DCacheTopLru  = DCacheTopT<LruPolicy>;
using DCacheTopPlru = DCacheTopT<PlruPolicy>;
using DCacheTopShared     = DCacheTopT<DefaultPolicy, DCacheMSHRShared>;
using DCacheTopSharedFifo = DCacheTopT<FifoPolicy, DCacheMSHRShared>;
using DCacheTopSharedLru  = DCacheTopT<LruPolicy,  DCacheMSHRShared>;
using DCacheTopSharedPlru = DCacheTopT<PlruPolicy, DCacheMSHRShared>;

using DCacheTopWbbShared  = DCacheTopT<DefaultPolicy, DCacheMSHR, WriteBackBufferShared>;
using DCacheTopAllShared  = DCacheTopT<DefaultPolicy, DCacheMSHRShared, WriteBackBufferShared>;

} // namespace dcache
