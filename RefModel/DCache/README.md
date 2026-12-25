# DCache 参考模型（RefModel/v2.1/DCache）

本目录是[DCache v2.1 规格](../../../Architecture/v2.1/DCache架构设计文档v2.1.md)的行为级 C++ 参考模型，按层拆分。三个 Layer 1 模块彼此独立、可单测，也共用同一套"每拍两步"的时序约定。

| 文件 | 类 | 职责 | 对应文档 |
|---|---|---|---|
| `../Common/CacheTypes.hpp` | — | 公共类型、clog2、行几何、字节掩码辅助 | §3 / §4.5 / §5.1 |
| `DCacheParams.hpp` | — | DCache 参数、派生宽度、地址解码、ID 映射 | §3 / §4.2 / §5.1 |
| `DCacheMem.hpp` | `DCacheMem` | tag/valid/dirty/data 存储体，2 读 + 2 写 + 清零 | §5 |
| `DCacheMSHR.hpp` | `DCacheMSHR` | 未命中登记、合并、发读、填充、重放（固定资源对照） | §7 |
| `DCacheMSHRShared.hpp` | `DCacheMSHRShared` | 性能探索版：共享请求 Slot、动态 Entry、共享 FillData 和返回反压 | §7 的衍生优化 |
| `WriteBackBuffer.hpp` | `WriteBackBuffer` | 脏行写回缓冲：预留 / push / 异步写回 / 释放（固定资源对照） | §8 |
| `WriteBackBufferShared.hpp` | `WriteBackBufferShared` | 性能探索版：数据槽池 + 写回地址跟踪表（数据槽 send 后释放） | §8 的衍生优化 |
| `../Common/ReplacePolicy.hpp` | `FifoPolicy` / `LruPolicy` / `PlruPolicy` | 可插拔替换策略（Policy Concept）：victim 选择 / onHit / onFill（DCache/ICache 共用模板） | §10 |
| `DCacheTop.hpp` | `DCacheTopT<Policy, Mshr, Wbb>`（`DCacheTop` = Tree-PLRU + 原 DCacheMSHR/WBB） | 顶层组装：两级流水、命中判断、Way Lock、响应队列、三模块互联；策略/DCacheMSHR/WBB 可由模板参数注入 | §2 / §6 / §10 / §11 / §12 |

Layer 1（`DCacheMem` / `DCacheMSHR` / `WriteBackBuffer`）只做各自的存储与状态机；`DCacheTop` 负责把它们组装成完整 DCache（含 Stage2 冻结、`cpuReady`、victim 选择、Way Lock、响应队列）。

---

## 参数化配置入口

`Config/param.cfg` 是唯一的参数源，`scripts/gen_params.py` 读取它、校验约束并生成：

- C++：`RefModel/v2.1/Common/GeneratedParams.hpp`
- Spinal：`Design/Cache/src/main/scala/furina/dcache/GeneratedParamConfig.scala`

`DCacheParams.hpp` 只从生成头文件导出常量，不再维护第二份数值。表中数值为当前参考配置，不是冻结值。

| `Config/param.cfg` 配置项 | 参考值 | 参数 |
|---|---:|---|
| `[dcache] num_sets` / `num_ways` | 32 / 4 | Cache 组数和路数；也可由 `cache::Geometry` 运行时覆盖（模型实验） |
| `[dcache] mshr_entries` / `mshr_max_pending` | 4 / 4 | 固定资源对照 MSHR 的 Entry 数和每条目 Slot 数 |
| `[dcache] mshr_slots` | 16 | 共享 Slot 池总 Slot 数 |
| `[dcache] mshr_max_entries` | 16 | 共享动态 Entry 上限；须 `<= mshr_slots` |
| `[dcache] mshr_fill_slots` | 4 | 共享 FillData 槽数；也可由 `DCacheMSHRShared(geometry, fillSlots)` 运行时覆盖，范围 `[1, ENTRY_COUNT]` |
| `[dcache] id_width` | 5 | CPU 请求 ID 位宽 |
| `[dcache] num_bus_outstanding` | 16 | 总线最大未完成事务数 |
| `[dcache] wbb_data_slots` | 4 | 共享 WBB DataSlot 数（`WBB_ENTRIES` 为同一数值的别名） |
| `[dcache] wbb_track_entries` | 16 | 共享 WBB Track 表项数；须 `<= num_bus_outstanding` |
| `[dcache] resp_queue_depth` | 4 | 读/写响应队列各自的深度 |
| `[dcache] default_policy` | plru | C++ 默认替换策略（`fifo`/`lru`/`plru`） |

约束由生成器校验：相关容量必须是正 2 的幂（FillData 槽数除外，只要求落在 `[1, MSHR_MAX_ENTRIES]`）；`mshr_max_entries <= mshr_slots`；`wbb_track_entries <= num_bus_outstanding`；派生 Entry/Track ID 宽度必须容纳在总线 ID 中；CPU `id_width` 必须覆盖 MSHR 挂起、Stage2 寄存和读写响应队列的在途请求上界。生成失败时不会写出不完整文件；`DCacheParams.hpp` 的 `static_assert` 和运行时构造检查作为安全兜底。

```sh
# 修改 Config/param.cfg 后重新生成 C++ 与 Spinal 参数文件
python3 scripts/gen_params.py
python3 scripts/gen_params.py --check
make -C RefModel/v2.1 run-config-contract
```

---

## 统一时序约定

每个模块都是"松散时序"：

```cpp
// (1) 本拍开始：布置 *_req 输入，读取组合输出
// (2) 调用 tick()：表示本拍时钟沿，状态更新
```

`tick()` 内所有更新都基于"本拍开始时的状态"，等价于硬件"组合求值 → 沿上更新"。

### 关于命中写的生效拍与读写优先级

- 模型里命中的 W1 在 Stage2 那一拍的 `tick()` 生效，即 `T+1 → T+2` 的沿，对 `T+2` 可见；
  这与文档 §6.5 / §12.2 的"第二到第三拍的时钟沿生效"一致。
- `DCacheMem` 默认按 `W2 → W1 → Clear → R1 → R2` 串行化，即同沿读写被确定性地解析为**写优先**。
  因此 `DCacheTop` 的 `prevW1` 旁路（§6.6）在默认模式下不会改变结果，属于防御性实现。
- 为验证 §6.6 旁路与 §2.5 的 `!wayLocked` 旧快照窗口，`DCacheMem` 提供**测试专用**的
  `readFirst = true`（R1/R2 先采样，模拟读优先存储体），默认关闭；
  可通过 `DCacheTop::setCacheReadFirst(true)` 切换。
- 本模型是功能级参考模型，**不承诺与 RTL 逐拍等价**；逐拍比对时需要把上述优先级/流水差异考虑进去。

---

## 1. DCacheMem —— 存储主体

**做什么**：按 set/way 保存 valid/dirty/tag/data，提供两个读通道、两个写通道和 victim 清零。

**接口**

| 方向 | 端口 | 说明 |
|---|---|---|
| 输入 | `r1_req {en,index,wordOff}` | 流水线字读（同组各路 tag/valid/dirty + 该字） |
| 输入 | `r2_req {en,index,way}` | victim 整行读 |
| 输入 | `w1_req {en,index,way,wordOff,data,mask}` | 命中单字写，按字节掩码更新并置 dirty |
| 输入 | `w2_req {en,index,way,tag,dirty,line}` | 填充整行写 |
| 输入 | `clr_req {en,index,way}` | 清 victim valid（不动 data/dirty） |
| 输出 | `r1_resp {tag[],valid[],dirty[],data[]}` | tick 后有效 |
| 输出 | `r2_resp {line}` | tick 后有效 |

方法：`reset()`、`tick()`；调试用 `getValid/getDirty/getTag/getWord`、`poke*`、`dump()`。

> 同拍访问顺序：`W2 → W1 → Clear → R1 → R2`，读口看到的是本拍写入后的值。

---

## 2. DCacheMSHR —— 未命中处理

**做什么**：一条 Cache 行一个 Entry、一个 CPU 请求一个 Slot；负责合并同地址请求、向内存发整行读、填充、按顺序重放。

**Entry 状态**：`IDLE → SEND → MISS_WAIT → FILL → IDLE`。

**接口**

| 方向 | 端口/方法 | 说明 |
|---|---|---|
| 输入 | `alloc_req {en,tag,index,allocWay,isWrite,wData,wordOff,respID,wbSlotIdx,wMask}` | 分配新条目（Stage2 权威提交） |
| 输入 | `merge_req {en,entry,isWrite,wData,wordOff,respID,wMask}` | 合并进已有条目 |
| 输入 | `mem_rd_resp {en,id,line}` | en 表示 valid，与 `memReadRespReady()` 同时为真才保存整行并转入 FILL |
| 输入 | `mem_rd_ready` / `replay_ready` / `fill_ready` | 发送 / 重放 / 填充握手 |
| 查询 | `memReadRespReady()` | 固定分区始终为真。共享 MSHR 只在沿前有空闲 FillData 时为真 |
| 查询 | `match(tag,index,isWrite)` | `{hit,entry,state,mergeable,slotFree,freeSlot}` |
| 查询 | `hasFree()` / `full()` / `validEntries()` | 条目占用情况 |
| 输出 | `sendReq()` | 内存读请求（低位优先，**调用即锁存**到握手） |
| 输出 | `fillReq()` | W2 填充请求，`en && fill_ready` 时提交 |
| 输出 | `replayReq()` | 重放候选（条目级轮询，条目内低 Slot 优先） |

方法：`reset()`、`tick()`；调试用 `entry(i)`、`dump()`。

**关键规则**：两种 MSHR 在 `SEND`/`MISS_WAIT` 均可合并。`FILL` 期间固定槽停止追加，共享池仅追加读请求；填充 `dirty = hasWriteSlot`；写 Slot 保存 `wMask`，fill 整行和重放历史都按字节合并前序写；重放读数据来自 `fillData + 前序同字写`（不读 Cache）；写 Slot 只回写响应。

---

## 3. WriteBackBuffer —— 脏行写回

**做什么**：暂存被替换的脏行，异步写回内存。生命周期：`预留(写 addr) → push(写 data) → 发送 → memWriteResp 释放`。

**接口**

| 方向 | 端口/方法 | 说明 |
|---|---|---|
| 输入 | `rsv_req {en,addr}` | 预留槽位 + 写块地址 |
| 输入 | `push_req {en,slot,line}` | 把 victim 整行装入预留槽 |
| 输入 | `mem_wr_ready` / `mem_wr_resp {en,id}` | 内存写握手 / 完成 |
| 查询 | `reserve()` / `reserve(bool en)` | 组合探测：`{ok,slot}` |
| 查询 | `full()` / `hasSameAddr(blockAddr)` | 满（含 reserved）/ 同地址 |
| 输出 | `sendReq()` | 内存写请求（轮询仲裁） |

方法：`reset()`、`tick()`；调试用 `get*`、`poke*`、`dump()`。

**关键规则**：占用 = `valid || reserved`；预留当拍写 addr；同地址检查覆盖 `reserved + valid`；只有 victim 满足 `valid && dirty` 才预留（清 valid 不清 dirty，无效路上的残留 dirty 不算脏，§10.4/§11.2）。

---

## 4. DCacheTop —— 顶层组装

**做什么**：把三个 Layer 1 模块接成完整 DCache：Stage1/Stage2、命中判断、DCacheMSHR 合并/分配、淘汰原子组、Stage2 冻结、Way Lock、响应队列、可插拔替换策略（默认 Tree-PLRU）。

**接口**

| 方向 | 端口 | 说明 |
|---|---|---|
| 输入 | `cpu_valid/addr/wrEn/wData/size/wMask/id` | CPU 请求；`size` 为 1/2/4 字节，读忽略 `wMask`，写按字节掩码更新 |
| 输入 | `cpuReadResp_ready` / `cpuWriteResp_ready` | 响应反压 |
| 输入 | `memReadReq_ready` / `memWriteReq_ready` | 内存请求 ready |
| 输入 | `memReadResp_valid/line/id` | 内存读响应 |
| 输入 | `memWriteResp_valid/id` | 内存写响应 |
| 输出 | `cpu_ready` | Stage2 为空或本拍可提交时为 1 |
| 输出 | `cpuReadResp_valid/rData/id` | 读响应；`rData` 为包含目标访问的对齐 32 位字 |
| 输出 | `cpuReadResp_hit/merged` | 观测：Cache 命中 / DCacheMSHR 合并 |
| 输出 | `cpuWriteResp_valid/id` | 写响应 |
| 输出 | `cpuWriteResp_hit/merged` | 观测：Cache 命中 / DCacheMSHR 合并 |
| 输出 | `memReadResp_ready` | 池满时为 0，返回方保持 valid、ID 和原始行直到握手 |
| 输出 | `memReadReq_valid/addr/id` | 内存读请求（来自 DCacheMSHR） |
| 输出 | `memWriteReq_valid/addr/line/id` | 内存写请求（来自 WBB） |

每拍用法：

```cpp
top.eval();                 // 观察本拍组合输出
const bool readAccepted = top.memReadResp_valid && top.memReadResp_ready;
top.tick();                 // 时钟沿
if (readAccepted) { /* 此时才可移除读响应队首 */ }
```

`tick()` 内部会再 `eval()` 一次（幂等）；`dump()` 可打印 DCacheMem / DCacheMSHR / WBB / WayLock。

### 4.1 替换策略的模板注入（§10.1）

构造时可用 `cache::Geometry{容量字节数, 路数}` 指定每个模型的配置，例如 `DCacheTopAllShared top(cache::Geometry{32768, 8});` 创建 32 KiB、8 路、64 组的 Cache。空参构造沿用 `DCacheParams.hpp` 的默认值。非默认配置下，外部观察代码通过 `top.cache().geometry()` 获取实际的组数、路数和地址解码函数。

`DCacheTop`、`DCacheTopShared`、`DCacheTopWbbShared` 和 `DCacheTopAllShared` 默认都用 Tree-PLRU。可通过模板参数独立选择策略和资源配置。

```cpp
DCacheTop      top;        // 默认 Tree-PLRU，等价于 DCacheTopT<>
DCacheTopFifo  fifoTop;    // = DCacheTopT<FifoPolicy>
DCacheTopLru   lruTop;     // = DCacheTopT<LruPolicy>
DCacheTopPlru  plruTop;    // = DCacheTopT<PlruPolicy>
DCacheTopT<MyPolicy> my;   // 自定义策略
```

自定义策略只需满足 `ReplacePolicy.hpp` 顶部描述的 Policy Concept：

```cpp
explicit MyPolicy(cache::Geometry geometry);
void reset();
int  getVictim(int set, const cache::WayFlags& valid,
               const cache::WayFlags& locked) const;
void onHit (int set, int way);   // Stage2 命中提交拍（§10.3）
void onFill(int set, int way);   // 填充写 Cache 拍（§10.3）
```

`getVictim` 必须是**纯函数**，并遵守 §10.4：优先"valid=0 且未锁"的路；否则按策略顺序给候选且跳过锁定路；全锁返回 -1。策略本身不感知 valid/locked，这两个数组每拍由 `DCacheTop` 传入，因此淘汰被中止时不会污染策略状态。

默认策略 `PlruPolicy` 在复位时将树位置零。显式指定 `FifoPolicy` 或 `LruPolicy` 可切换算法。`test/test_policy.cpp`（`make run-policy`）对三者跑同一套契约测试、锁定队首的顺延语义、以及端到端 victim 选择（FIFO→way0 / LRU→way1 / PLRU→way2）。

### 4.2 子字访问约定

- 第一版支持 1/2/4 字节访问，要求自然对齐：1 字节任意地址，2 字节地址偶数，4 字节地址 4 对齐。
- 读请求返回对齐的 32 位字，CPU/适配层根据 `addr[1:0]` 和 `size` 取字节或半字。
- 写请求用 `wData` + 4 位 `wMask` 表示，`wMask` 的 bit0 对应字内最低字节；写掩码必须非 0。
- `DCacheMem` 的 W1、DCacheMSHR Slot、fill 合并、重放历史和 `DCacheTop` 的相邻写后读旁路都按掩码处理；控制状态机、仲裁和反压规则不变。
- `DCacheMSHRShared` 的链表写历史和 fill 合并同步支持 `wMask`。
- 当前不支持跨 32 位字/跨 Cache 行访问、RV64 8 字节访问、原子/独占访问；非法请求在调试构建下触发断言。
- `make run-dcache-subword` 运行 `test/test_dcache_subword.cpp`，覆盖 DCacheMem 掩码写、DCacheMSHR/DCacheMSHRShared 掩码历史、DCacheTop 缺失合并/旁路和脏行写回。

### 4.3 CPU 请求 ID 的激励约束（§3.4）

`CpuId` 在参考模型里仍是 32 位整数，**不刻意收窄成 `ID_WIDTH` 位**；但激励必须满足 `id < CPU_ID_LIMIT`（`= 2^ID_WIDTH`，当前 32），否则在 RTL 上会被截断/别名。`test_dcachetop*.cpp` 的 `submit()` 都带这个断言；`test_dcachetop_perf.cpp` 用一个小 ID 池，在请求被接收时分配、响应返回时归还，并断言池不空（等价于验证"在途请求 ≤ 25 < 32"）。

---

## 5. Stage2 统一判断

[顶层模型](DCacheTop.hpp) 的所有 DCache 变体均使用 `cpu_ready = !s2Stuck_`。旧版 UVM 的[独立模型](../../v2.0/DCache/README.md)保留保守准入。`baseline` 在这里表示固定 MSHR 和固定 WBB 的 v2.1 对照配置。

1. CPU 请求在 `cpu_valid && cpu_ready` 时被接收。调用方随后可提供下一笔请求，原 ID 保留到响应握手。
2. Stage2 用锁存的请求判断 Cache、MSHR 和 WBB。命中不需要空 Entry，脏替换才需要预留 WBB。任一响应队列满会阻止当前请求提交。
3. 无法提交时保持请求并刷新 R1，停止接收新请求。先前请求的 fill、replay、WBB push、内存应答和响应出队继续独立工作。
4. 提交沿只执行命中读、命中写、合并、分配之一。同沿可接收下一笔。写入、合并和读旁路保留字节掩码。共享 MSHR 在 FILL 只追加读，固定 MSHR 在 FILL 等待。
5. 同一响应通道内命中优先，持续命中可能让 Replay 一直等待。命中流停止后，若下游持续推进，所有已接收的请求都应完成。

`cpuStallCycles` 统计上游确实有请求且被反压的拍数，等于 `cpuStallS2Stuck`。`s2StallCycles` 包含上游没有新请求时的冻结。原 Stage1 预查原因计数保留为零，资源瓶颈看 `stallMshrFull`、`stallWbbFull`、`stallMergeBlocked` 等 Stage2 计数。

[专项测试](../test/test_dcache_stage2.cpp) 按 ID 检查每笔返回。每个采样沿后，累计接收数减去提交数等于 Stage2 有效位。完整顶层测试中的 T18 在 MSHR 全满期间要求热行请求仍能命中。

---

## 6. 构建与自测

```bash
cd RefModel/v2.1
make run          # DCacheMem 测试（build/test_dcache_mem）
make run-dcache-mshr
make run-dcache-filldata         # 1 至 16 槽、池满等待、掩码历史和释放边界
make run-dcache-perf-filldata    # 同一 all-shared 配置扫描 16、4、2、1 槽
make run-dcache-mshr-shared      # 共享 Slot / 动态 Entry / 链表追加
make run-dcache-wbb
make run-dcache-wbb-shared       # 数据槽 / Track 解耦的 WBB
make run-dcache-top
make run-dcache-stage2     # 满资源接收、冻结、同拍提交与接收、命中优先和随机对照
make run-dcache-top-full   # 内部数据 + 状态 + 随机影子模型 + 乱序响应
make run-dcache-perf            # 局部性性能测试
make run-policy          # 替换策略契约测试 + DCacheTop 模板实例化
make run-dcache-subword         # 子字访问：字节掩码、掩码历史、RAW 旁路、写回
make run-dcache-perf-matrix     # C++ 参考模型性能矩阵（baseline/shared/wbb/all 对照）
```

`DCacheMSHR` 与 `WriteBackBuffer` 带不变量自检（`checkInvariants()`），在调试构建下由 `tick()` 自动断言；`DCacheMem` 提供 `get*` / `poke*` 供测试直接检查存储内容。

---

## 7. 局部性性能测试（`test_dcachetop_perf.cpp`）

`make run-dcache-perf` 运行一个受控的局部性工作负载（模式 A），而不是顺序流/纯随机/容量扫描：

- **地址空间**：1024 个 Cache 行 = **64KB**（Cache 容量 8KB，工作集是 8 倍）。
- **总指令数**：`1024 × 50 = 51,200` 条 L/S；L/S 比例 50/50，store 数据随机。
- **模式**：每 100 条为一个 block：
  - 偶数 block：下一条有 **60%** 概率与上一条**同地址**；
  - 奇数 block：下一条 **0%** 同地址，总是随机选一个不同地址；
  - 每 100 条切换一次，循环；共 512 个 block（256 个 60% + 256 个 0%）。
- **地址**：`line × 64 + wordOff × 4`，随机 `line ∈ [1,1024]`、随机 `wordOff ∈ [0,15]`。

输出：

- **整体**：Cache 命中率 / 有效命中率（把 DCacheMSHR 合并算作未再读内存）、吞吐、延迟、DCacheMSHR/WBB/WayLock 占用、Stall 分解、内存流量。
- **阶段拆分**：60% 同地址阶段 vs 0% 随机阶段。
- **局部性拆分**：
  - **同地址**（时间局部性）；
  - **同行不同字**（空间局部性）；
  - **不同行**（无局部性）。
- **阶段 × 局部性矩阵**：直接看时间/空间局部性在不同阶段的表现。
- 每次读响应都与按程序顺序维护的影子内存比对，确保统计来自正确执行。

观测接口（只读，不改变行为）：

```cpp
const DCacheTop::PerfCounters& p = top.perf();
top.stallReason();          // 本拍 Stage2 冻结原因
DCacheTop::stallReasonName(top.stallReason());

// 响应级观测
top.cpuReadResp_hit;        // 该读响应来自 Cache 命中
top.cpuReadResp_merged;     // 该读响应来自 DCacheMSHR 合并 Slot
top.cpuWriteResp_hit;
top.cpuWriteResp_merged;
```

> 说明：这是**功能级参考模型**上的局部性评估，不是 RTL 逐拍性能保证。绝对数值依赖 `rdLatency=8`、`wrLatency=8` 等外部假设；适合比较不同局部性模式/参数下的相对趋势。`same line, diff word` 在“1024 行均匀随机”下天然很少；如果要强化空间局部性，可以在生成器里让 40% 非重复地址偏向相邻行/同一行其他字。


---

## 8. 微基准性能矩阵与共享 Slot / 共享 WBB 模型

### 8.1 `test_dcachetop_perf_matrix.cpp`

`make run-dcache-perf-matrix`（默认 `full`）在 C++ 参考模型上复现 `verif_mshr/perf` 的 27 组微基准矩阵：

- `hit_read` / `hit_write` / `hit_mixed`：连续命中吞吐与延迟；
- `independent`：串行 vs 连续提交，读延迟 1/8/32/128；
- `merge`：每行 1/2/4 笔，读延迟 1/8/32/128；
- `dirty`：持续脏淘汰，写确认延迟 1/8/32/128。

同一套地址、数据、预热、测量窗口、影子内存检查与计数口径来自 UVM `dcache_perf_sequence.sv` / `dcache_perf_monitor.sv`。支持四种模型：

| 名称 | 模板实例 | 说明 |
|---|---|---|
| baseline | `DCacheTop` | 原 DCacheMSHR（4 Entry×4 Slot）+ 原 WBB（4 槽） |
| shared | `DCacheTopShared` | 共享 Slot / 动态 Entry DCacheMSHR + 原 WBB |
| wbb | `DCacheTopWbbShared` | 原 DCacheMSHR + 数据槽/Track 解耦 WBB |
| all | `DCacheTopAllShared` | 共享 DCacheMSHR + 数据槽/Track 解耦 WBB |

```bash
cd RefModel/v2.1
make run-dcache-perf-matrix
./build/test_dcachetop_perf_matrix baseline    # 只跑原模型
./build/test_dcachetop_perf_matrix shared      # 共享 DCacheMSHR
./build/test_dcachetop_perf_matrix wbb         # 共享 WBB
./build/test_dcachetop_perf_matrix all         # 两者都开启
./build/test_dcachetop_perf_matrix wbb-both     # baseline + wbb 对照
./build/test_dcachetop_perf_matrix all-both     # baseline + all 对照
```

v2.1 的 baseline 用于本版本内对比资源配置。v2.0 的 UVM 采用不同的准入规则，性能数据应分别记录。

### 8.2 `DCacheMSHRShared` 优化内容

`DCacheTop` / `DCacheTopLru` / `DCacheTopPlru` 是 v2.1 的固定资源对照。四种资源组合均使用 Stage2 统一判断。

- `DCacheMSHRShared.hpp`：共享 Slot 池（总 16 Slot）+ 动态 Entry（最多 16 条不同 Cache 行）+ 链表 Slot + FILL 期间只读追加；`DCacheTop` / `DCacheTopT` 的 `Policy / Mshr / Wbb` 三个模板参数允许替换任一子模块。
- 同拍尾 Slot 重放与追加：DCacheMSHR 延迟释放判定，`DCacheTop` 在 `mshr_.tick()` 后按 Entry 实际存活状态清 Way Lock，避免追加新 Slot 时误清锁。

#### 共享 FillData

`DCacheTopShared` 和 `DCacheTopAllShared` 默认由 16 个 Entry 共享 4 个 64B 数据槽。`DCacheTop` 和 `DCacheTopWbbShared` 仍为 4 个固定 Entry，每个 Entry 独占一行。

```cpp
DCacheTopAllShared pooled;                           // 默认 4 个共享槽
DCacheTopAllShared dedicated(DEFAULT_GEOMETRY, 16);  // 按 Entry 下标独占
DCacheMSHRShared stress(DEFAULT_GEOMETRY, 1);        // 单槽压力测试
```

共享 MSHR 的第二个构造参数取 1 至 16。总线 ID 始终选 Entry，实际数据从 `fillSlot(entry.fillSlot).line` 读取。`occupiedFillSlots()` 返回当前占用，`fillSlotCount()` 返回实例容量。原始行保持不变，W2 使用叠加全部写后的副本，读重放只叠加本笔之前的同字写。真正释放 Entry 时才归还数据槽。

[专项测试](../test/test_dcache_filldata.cpp)覆盖乱序返回、满池期间合并写、握手同拍合并、尾 Slot 追加和复位。性能矩阵的 `fillPk`、`fillAvg`、`rdHold` 分别表示峰值、平均占用和读响应等待拍数。顶层 `perf().memRespAccepted` 统计响应握手，`memRespHoldCycles` 统计 `valid && !ready`。

### 8.3 `WriteBackBufferShared` 优化内容

原 WBB 每个槽从 `reserve` 一直占用到 `memWriteResp`，把 512b 数据也锁在槽里；拆分后：

1. **DataSlot 池**：`DATA_SLOTS = WBB_ENTRIES = 4`，只保存整行数据，生命周期为 `reserve → push → send 握手`；
2. **Track 表**：`TRACK_ENTRIES = NUM_BUS_OUTSTANDING = 16`，保存 `addr / reserved / loaded / issued / dataSlot`，从 `reserve` 保留到 `memWriteResp`；
3. `send` 握手成功后立即释放 DataSlot，并置 Track `issued`、数据槽指针清空；写请求 ID 使用 Track 下标（4 位，`BUS_ID_WIDTH=4` 刚好容纳 16 项）；
4. `memWriteResp` 按 Track ID 释放；`hasSameAddr` 扫描全部 Track（含已 issued），因此同地址未完成写回仍反压，不会提前放行；
5. `reserve` 必须同时有空 Track 和空 DataSlot，`full`/`reserveOk` 同时考虑两者；同拍 send 释放的数据槽不旁路给同拍 reserve（沿前资源口径）。

> 注：`push` 的 slot 仍使用 DataSlot 号，`send`/`memWriteResp` 的 ID 改为 Track 号；`WBBShared` 只用于性能探索。RTL 化时需要拆参数、扩展写 ID 位宽语义，并将验证环境内存侧写事务并发上限从 4 改为跟踪表容量。

### 8.4 主要性能变化（`make run-dcache-perf-matrix`）

以下为切换 Stage2 准入前的历史实验。复测请用本版本的同一套流水线比较各资源配置。

共享 DCacheMSHR 侧：

| 场景 | baseline 周期/吞吐/停顿 | shared 周期/吞吐/停顿 | 变化 |
|---|---|---|---|
| 连续命中 1024 笔 | 1027 / 0.99708 / 0 | 1027 / 0.99708 / 0 | 不变 |
| 1 拍内存同行 4 笔 | 1027 / 0.49854 / 508 | 519 / 0.98651 / 0 | 约 1.98×，FILL 冻结消失 |
| 8 拍内存独立冷流 | 774 / 0.33075 / 504 | 270 / 0.94815 / 0 | 约 2.87× |
| 32 拍内存独立冷流 | 2310 / 0.11082 / 2016 | 594 / 0.43098 / 300 | 约 3.89× |
| 128 拍内存独立冷流 | 8454 / 0.03028 / 8064 | 2130 / 0.12019 / 1740 | 4.0× |
| 32 拍内存 merge 1 笔组 | 4614 / 0.11097 / 4064 | 1170 / 0.43761 / 620 | 约 3.94× |

共享 WBB 侧（dirty 场景，`wbb` 模式）：

| 写确认延迟 | baseline 周期/吞吐/停顿 | wbb 周期/吞吐/停顿 | 变化 |
|---:|---|---|---|
| 1 | 774 / 0.33075 / 504 | 774 / 0.33075 / 504 | 受 DCacheMSHR 限制，不变 |
| 8 | 774 / 0.33075 / 504 | 774 / 0.33075 / 504 | 受 DCacheMSHR 限制，不变 |
| 32 | 2223 / 0.11516 / 1953 | 774 / 0.33075 / 504 | 约 2.87×，WBB 瓶颈消失 |
| 128 | 8271 / 0.03095 / 8001 | 2019 / 0.12680 / 1749 | 约 4.10× |

两者同时开启（`all` 模式）时 dirty 继续提升：写延迟 8 拍 270 周期（0.94815 笔/拍），32 拍 555 周期（0.46126 笔/拍），128 拍 1995 周期（0.12832 笔/拍）。

### 8.5 替换策略性能对照（`make run-dcache-perf-policy`）

`make run-dcache-perf-policy`（或 `./build/test_dcachetop_perf_matrix policy`）在 C++ 模型上比较 FIFO / LRU / PLRU。为避免 DCacheMSHR 合并和 Way Lock 干扰命中率观察，策略场景使用串行提交（一次只允许一笔请求在途），数据正确性检查保持开启：

- `policy_hot`：每个 set 一条热行与不断流入的新冷行交错访问，观察 FIFO 不刷新命中导致热行被淘汰；
- `policy_random`：每 set 3 条热行占 85%、5 条冷行占 15% 的确定性加权随机访问。

当前结果：

| 场景 | 策略 | 命中率 | CPU 周期 | 吞吐（笔/拍） | 内存读 |
|---|---|---:|---:|---:|---:|
| policy_hot，8 拍内存（4096 笔） | FIFO | 38.28% | 44192 | 0.09269 | 2528 |
|  | LRU | 50.00% | 38912 | 0.10526 | 2048 |
|  | PLRU | 50.00% | 38912 | 0.10526 | 2048 |
| policy_hot，32 拍内存（4096 笔） | FIFO | 38.28% | 104864 | 0.03906 | 2528 |
|  | LRU | 50.00% | 88064 | 0.04651 | 2048 |
|  | PLRU | 50.00% | 88064 | 0.04651 | 2048 |
| policy_random，8 拍内存（8192 笔） | FIFO | 76.92% | 53569 | 0.15292 | 1891 |
|  | LRU | 82.10% | 48894 | 0.16755 | 1466 |
|  | PLRU | 81.18% | 49730 | 0.16473 | 1542 |
| policy_random，32 拍内存（8192 笔） | FIFO | 76.92% | 98953 | 0.08279 | 1891 |
|  | LRU | 82.10% | 84078 | 0.09743 | 1466 |
|  | PLRU | 81.18% | 86738 | 0.09445 | 1542 |

结果符合预期：FIFO 在热行受保护场景被反复淘汰，LRU/PLRU 的命中率高出约 12 个百分点；加权随机场景下 LRU 命中率最高（比 FIFO 高约 5 个百分点），PLRU 接近 LRU。以上仍为 C++ 功能级模型、串行提交口径，不代表 RTL/并发场景下的最终数值。

> 说明：这是功能级 C++ 模型的性能探索结果，不代表 RTL 已验证。共享 DCacheMSHR 增加 Entry 状态与匹配/仲裁宽度，共享 WBB 增加 Track 表与 16 项地址比较；RTL 化时需要重新评估面积和 700MHz 时序。
