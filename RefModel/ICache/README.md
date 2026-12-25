# ICache 参考模型（RefModel/v2.1/ICache）

本目录是 `Architecture/v2.1/ICache架构设计文档v2.1.md` 的行为级 C++ 参考模型。当前同时保留两种 MSHR 组织供对比：

- **非共享基线**：固定 `MSHR_ENTRIES × MSHR_MAX_PENDING`（4 Entry × 4 Slot），每个 Entry 自带 Slot 数组和 `fillData`；
- **共享池方案 B**：Entry 指针池（最大条目数等于 Slot 总数 8）+ 全局共享 Slot 池（8 个）+ 全局共享 FillData 池（2 个），内存读响应采用 valid/ready 反压。

公共类型与可插拔替换策略来自 `RefModel/v2.1/Common/`。

构造时可用 `cache::Geometry{容量字节数, 路数}` 指定每个模型的配置。例如 `ICacheTopShared top(cache::Geometry{65536, 4});` 使用 64 KiB、4 路、256 组。空参构造沿用 `ICacheParams.hpp` 的参考配置。非默认配置下，通过 `top.cache().geometry()` 获取实际的组数、路数和地址解码函数。

## 参数化配置入口

`Config/param.cfg` 是唯一的参数源，`scripts/gen_params.py` 读取它、校验约束并生成 C++ `Common/GeneratedParams.hpp` 与 Spinal `GeneratedParamConfig.scala`。`ICacheParams.hpp` 只导出生成值，不再手写第二份默认值。表中数值为当前参考配置，不是冻结值。

| `Config/param.cfg` 配置项 | 参考值 | 参数 |
|---|---:|---|
| `[icache] num_sets` / `num_ways` | 32 / 4 | Cache 组数和路数；也可由 `cache::Geometry` 运行时覆盖（模型实验） |
| `[icache] mshr_entries` / `mshr_max_pending` | 4 / 4 | 非共享对照 MSHR 的 Entry 数和每条目 Slot 数 |
| `[icache] shared_slots` | 8 | 共享池全局 Slot 池大小；Entry 指针池上限自动等于此值 |
| `[icache] shared_fill_slots` | 2 | 共享池全局 FillData 槽数；须为不超过 Slot 总数的正 2 的幂 |
| `[icache] id_width` | 5 | CPU 请求 ID 位宽 |
| `[icache] num_bus_outstanding` | 16 | 总线最大未完成事务数 |
| `[icache] resp_queue_depth` | 4 | 读响应队列深度 |
| `[icache] default_policy` | plru | C++ 默认替换策略（`fifo`/`lru`/`plru`） |

约束由生成器校验：相关容量为正 2 的幂，共享 FillData 槽数不超过共享 Slot 数，派生 Entry ID 宽度不超过总线 ID 宽度，`id_width` 必须覆盖 `max(固定 MSHR 挂起数, 共享 Slot 数) + 1 + resp_queue_depth` 的在途请求上界。`ICacheParams.hpp` 的 `static_assert` 和 `Geometry` 构造检查作为安全兜底。

```sh
python3 scripts/gen_params.py
python3 scripts/gen_params.py --check
make -C RefModel/v2.1 run-config-contract
```

## 文件

| 文件 | 类 | 职责 |
|---|---|---|
| `ICacheParams.hpp` | — | 参数、派生宽度、64B 行对齐地址辅助；包含非共享基线与共享池两套 MSHR 参数 |
| `ICacheMem.hpp` | `ICacheMem` | valid/tag/data 存储体；R1 整行读、W2 整行填充、CLR、inspect |
| `ICacheMSHR.hpp` | `ICacheMSHR` | 非共享基线：固定 Entry × Slot，每 Entry 自带 `fillData` |
| `ICacheMSHRShared.hpp` | `ICacheMSHRShared` | 共享池方案 B：Entry 指针 + 共享 Slot 链表 + 共享 FillData 池 + memReadResp ready |
| `ICacheTop.hpp` | `ICacheTopT<Policy, Mshr>` / `ICacheTop` / `ICacheTopShared` | 两级流水、Stage2 冻结、单读响应队列、Way Lock 与策略；模板参数可注入两种 MSHR |

## 接口语义

CPU 请求按 64B Cache 行对齐，一次返回整行：

```text
cpu:
  cpu_valid / cpu_ready
  cpu_addr     // addr[5:0] == 0
  cpu_id

cpuResp:
  cpuResp_valid / cpuResp_ready
  cpuResp_rData // 完整 64B Cache 行（16 × 32bit）
  cpuResp_id
```

内存侧只有读通道，均遵循 valid/ready：

```text
memReadReq:  memReadReq_valid / memReadReq_ready, addr, id
memReadResp: memReadResp_valid / memReadResp_ready, line, id
```

- `memReadResp_valid && memReadResp_ready` 才算响应接受；
- `valid && !ready` 时内存侧保持 `line` 和 `id` 不变；
- 非共享基线的 `memReadResp_ready` 恒为 1；
- 共享池方案 B 在 FillData 池有空闲槽时 `memReadResp_ready=1`，两个槽都占用时拉低 ready 反压内存，不接收时不改变 Entry 状态。

不包含：

- CPU 写通道、`wData`、`wMask`、子字访问；
- dirty / WriteBackBuffer / 内存写通道；
- 压缩指令 / 半字取指；
- Cache 侧 flush/cancel/invalidate（由 CPU/上层丢弃旧响应）。

## 取指接收与提交

两个模型都使用 [Stage2 统一判断](../../../Architecture/v2.1/ICache架构设计文档v2.1.md#101-cpuready-的精确条件)。`cpu_ready = !s2Stuck_`。Stage2 为空或本拍提交时可接收一笔新的取指，握手后请求由 ICache 保存。Stage1 只发起 R1 同步读，不预查新请求的 MSHR、可用路或响应队列。

- Stage2 用保存的地址判断命中，同时只查询一次 MSHR。Cache 命中无需空 Entry。分配新行才需要可替换路。
- SEND、MISS_WAIT、FILL 和重放期间均可合并同行取指。固定槽检查匹配条目是否有空 Slot，共享池检查全局是否有空 Slot。每笔追加只保存新的请求 ID，复用同一条 64B 行和已有填充，不重复发读或写 W2。
- 先计入 Stage2 实际提交的合并，再判断该条目是否已全部重放。旧尾重放同拍追加时，Entry、请求 Slot、FillData 和 Way Lock 全部保留。若同拍仅 Stage1 接收，旧条目仍正常释放，下一拍可直接命中。见[时序图](../../../Architecture/figures/v2.1_icache/fill-replay-merge.svg)。
- 响应队列满会阻止有效的 Stage2 请求提交，空闲的 Stage2 仍可接收一笔。冻结期间 R1 刷新原地址，W2、重放、内存应答和响应出队照常推进。
- 读响应入队保持命中优先。连续命中可以延后重放，令共享池的 `memReadResp_ready` 保持低电平。见[握手时序图](../../../Architecture/figures/v2.1_icache/stage2-admission.svg)。

## 非共享基线

- `ICacheMSHR`：固定 4 Entry × 4 Slot，每 Entry 内嵌 `fillData`；`MSHR_ENTRIES=4`、`MSHR_MAX_PENDING=4`；
- `ICacheTop` 和 `ICacheTopT<>` 默认使用 Tree-PLRU，与 `ICacheTopPlru` 等价。可用 `ICacheTopFifo` 或 `ICacheTopLru` 显式切换。

## 共享池方案 B

`ICacheMSHRShared` 的参数：

```text
MSHR_SHARED_SLOTS      = 8   // 全局共享 Slot 池
MSHR_SHARED_ENTRY_COUNT = 8  // Entry 指针池上限 = Slot 总数
MSHR_SHARED_FILL_SLOTS = 2   // 全局共享 FillData 池
```

结构：

- Entry：`valid/tag/index/allocWay/state/headSlot/tailSlot/replayCnt/validCnt/fillSlot/fillDone`；
- Slot：`valid/respID/next`，通过链表挂在 Entry 上；
- FillSlot：`valid/owner/line`，只在 `memReadResp` 握手时分配。

关键时序：

- 最多 8 个 Entry（Entry 指针池上限等于 Slot 总数）可以各自发出内存读，发送时不占 FillData；
- 内存响应按 ID 匹配 Entry；有空闲 FillData 槽才握手并写入整行，Entry 从 `MISS_WAIT` 进入 `FILL`；
- 两个 FillData 槽都被 FILL/replay 占用时，`memReadResp_ready=0`，内存侧保持响应，不进入 FILL、不丢数据；
- FillData 已满仍可向已有条目追加请求，前提是沿前有空请求 Slot 且 Stage2 能提交。最后一个 Slot 重放完成且没有同拍追加才释放 Entry 和 FillData，空槽下一拍可供内存响应使用；
- `ICacheTopShared` 默认使用 Tree-PLRU，与 `ICacheTopSharedPlru` 等价。可用 `ICacheTopSharedFifo` 或 `ICacheTopSharedLru` 显式切换。

## 时序与状态

- `ICacheTopT::eval()` 计算组合输出并布置 Layer 1 输入；
- `ICacheTopT::tick()` 推进时钟沿，内部会再次 `eval()`；
- 与 DCache 相同，响应队列具有同步输出寄存器，`cpuResp_*` 在 `eval()` 后观察；
- 64B Cache 行命中后直接返回完整整行，MSHR 重放也返回完整 `fillData` 整行；
- 同一 Cache 行的多个请求可合并进同一 MSHR Entry；基线按固定槽位下标顺序重放，共享池方案 B 按 Slot 链表顺序重放；
- 替换策略复用 `Common/ReplacePolicy.hpp` 的 `FifoPolicyT` / `LruPolicyT` / `PlruPolicyT`。

## 性能计数

`ICacheTopT::PerfCounters` 记录：

- `s1Accepted` / `cpuReads` / `readHits` / `hitUnderMiss`；
- `mshrAllocs` / `mshrMerges` / `readMerges`；
- `evictions` / `memReads` / `memRespAccepted`；
- `cpuStallCycles` 只统计 `cpu_valid && !cpu_ready`，等于 `cpuStallS2Stuck`。旧 Stage1 预查原因计数保留为零以兼容 gem5。
- `s2StallCycles` 统计所有冻结拍，包括上游没有新取指的周期。按 `stallRespFull`、`stallMshrFull`、`stallNoWay`、`stallMergeBlocked` 区分原因。多个条件同时成立时按上述顺序计入第一项。

不含写请求、写回、WBB 和 `WbSame` 统计。

## 测试

在 `RefModel/v2.1/` 下运行：

```bash
make run-icache-mem
make run-icache-mshr
make run-icache-top
make run-icache-mshr-shared
make run-icache-top-shared
make run-icache-stage2
make run-icache-perf
```

对应测试文件：

- `test/test_icache_mem.cpp`
- `test/test_icache_mshr.cpp`
- `test/test_icachetop.cpp`
- `test/test_icache_mshr_shared.cpp`
- `test/test_icachetop_shared.cpp`
- [test/test_icache_stage2.cpp](../test/test_icache_stage2.cpp) 结合[共用测试环境](../test/ICacheTestbench.hpp)检查满载命中、Miss 冻结与恢复、整组上锁、同行合并、尾 Slot 同拍追加、FillData 满时继续合并、响应队列满和乱序返回。两种 MSHR 配置均覆盖读优先与写优先存储体。
- `test/test_icache_perf.cpp`（两种配置的微基准对照。内存读延迟 1 拍、每行 4 笔取指的 `merge_g4_r1` 覆盖快速返回后继续合并）
