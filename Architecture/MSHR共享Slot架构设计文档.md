# 共享 Slot 的 MSHR IP 架构设计文档（v1）

> 版本：v1（共享 Slot / 动态 Entry 优化版）
> 日期：2026-12-17
> 状态：共享 Slot、动态 Entry 和 4 槽共享 FillData 已接入 v2.1 C++ 模型及 gem5。独占行对照与容量测试见 §15。RTL 待实现。
> 依据：[DCache 架构设计文档 v2.1](DCache架构设计文档v2.1.md)、[MSHR IP 架构设计文档](../Archive/Arch2.0/MSHR_IP架构设计文档.md)、[ICache 架构设计文档 v2.1](ICache架构设计文档v2.1.md) 及 C++ 性能模型 [DCacheMSHRShared.hpp](../../RefModel/v2.1/DCache/DCacheMSHRShared.hpp)。
> 说明：本文描述在保持原 MSHR 对外职责的前提下，将固定 `Entry × Slot` 改为**共享 Slot 池 + 动态 Entry + 链表 Slot**的架构。原 [MSHR_IP架构设计文档](../Archive/Arch2.0/MSHR_IP架构设计文档.md) 仍是 v2 基准行为的契约；本文是优化版的设计基线，不作为现有 RTL 已实现的声明。

## 目录

0. 文档说明与契约来源
1. 引言与模块边界
2. 总体架构与事务所有权
3. 参数、地址、数据及 ID
4. 接口定义
5. 时钟、复位与事件记法
6. Entry 与 Slot 生命周期
7. 查询、分配与合并
8. 内存读请求与响应
9. 填充与整行数据合成
10. 重放、读历史视图与顺序
11. Way Lock 与资源释放
12. 同拍裁决与 corner 定义
13. 时序图与边沿示例
14. 守恒、进展与异常边界
15. 验证责任与可观察范围
16. 集成要求与待确认事项

---

## 0. 文档说明与契约来源

共享 Slot MSHR 位于 Cache 请求提交、内存读通道、整行填充和响应重放之间。它解决原 MSHR 的两个容量问题：

1. 固定 `MSHR_ENTRIES × MSHR_MAX_PENDING` 的二维分区会产生碎片：4 个 Entry 各只有 1 个请求时，Entry 已满但 12 个 Slot 空着；
2. 单个 Entry 最多 `MSHR_MAX_PENDING` 个 Slot，同一行连续请求超过这个数量时，即使全局容量还有空位也必须冻结。

本文使用以下来源标签：

| 标签 | 含义 | 本文中的主要内容 |
| --- | --- | --- |
| 【继承】 | v2 Cache / 原 MSHR 架构已有 | 两级流水配合的 alloc/merge、SEND/MISS_WAIT 合并、一次内存读、fill、replay、Way Lock、lockMask、异步低有效复位 |
| 【用户确认】 | 本轮讨论明确的设计方向 | Slot 改为全局共享池；Entry 作为 Slot 的句柄动态创建；同一 Entry 的 Slot 使用链表按到达顺序维护；性能探索先在 C++ 模型验证 |
| 【补充定义】 | 为实现共享池和链表补充的边沿规则 | Entry 数量上限由 `MSHR_MAX_ENTRIES` 独立配置且不超过 Slot 总数；FILL 期间只允许只读请求追加；分配/合并使用沿前空闲资源；尾 Slot 重放与追加同拍时延迟释放；匹配查询增加请求读写类型 |
| 【当前配置】 | 当前 C++ 参考模型和性能矩阵使用的参考值（非冻结值） | 总 Slot 16、Entry 上限 16、FillData 槽 4、总线读 ID 4 位、单拍最多一次 alloc 或 merge |
| 【待确认】 | 架构方向确定但 RTL 实现未闭合 | RTL 匹配/填充/重放时序与面积、FILL 追加在 DCache 写路径上的边界、ICache 裁剪方式；参数取值不冻结 |

主要行为依据为 [MSHR IP 架构设计文档](../Archive/Arch2.0/MSHR_IP架构设计文档.md) §6–§12 和 [DCache 架构设计文档 v2.1](DCache架构设计文档v2.1.md) §7、§11、§13；本优化版在 [DCacheMSHRShared.hpp](../../RefModel/v2.1/DCache/DCacheMSHRShared.hpp) 中有功能级 C++ 参考实现，并由 [test_dcache_mshr_shared.cpp](../../RefModel/v2.1/test/test_dcache_mshr_shared.cpp) 与 [test_dcachetop_perf_matrix.cpp](../../RefModel/v2.1/test/test_dcachetop_perf_matrix.cpp) 检查。本文不以 C++ 模型代替 RTL 契约；凡 RTL 需要重新评估的面积、时序和接口宽度在 16 章列出。

## 1. 引言与模块边界

### 1.1 设计目的

原 MSHR 的核心职责不变：缓存未命中时登记 Cache 行、合并同一 Cache 行的后续请求、只发一次内存读、填充 Cache 行并按顺序重放各请求的响应。优化只改变内部资源的组织方式：

- **Slot 全局共享**：总 Slot 数由 `MSHR_SLOTS` 配置（参考 16），不再静态分给某个 Entry；
- **Entry 动态创建**：Entry 只保存行级上下文，按实际在途行数动态占用，上限由 `MSHR_MAX_ENTRIES` 配置（不超过 Slot 总数）；
- **Slot 链表**：每个 Entry 用 `headSlot / tailSlot / next` 维护自己持有的 Slot，重放顺序仍按请求到达顺序；
- **FILL 只读追加**：只读请求即使在条目进入 FILL 后也能追加到链表尾部，解决低内存延迟下“快速返回导致后续请求冻结”的窗口。

### 1.2 本模块负责的内容

共享 Slot MSHR 负责：

- 全局 Slot 池和动态 Entry 池的分配与释放；
- 同地址（tag + index）匹配、SEND/MISS_WAIT 合并、FILL 只读合并；
- 尾部追加 Slot 与链表顺序维护；
- 内存读请求发送、保持、响应归属；
- 原始返回行保存、整行数据合成与 W2 填充请求；
- 链表顺序重放、Entry 间轮询重放；
- `lockMask` 输出与条目生命周期一致的 Way Lock。

它不接收原始 CPU 请求 Stream，不决定 Cache 是否命中，不选择 victim，不直接产生 `cpuReady`，不驱动 WBB 预留/push，不处理内存写响应，也不实现响应 FIFO。上游 Stage2 提供 `alloc`、`merge`、查询和请求类型；`fill` 只是向 CacheMem 及其控制逻辑提交整行更新。

### 1.3 非目标

当前版本不定义：单请求取消、投机取指冲刷、异常响应、总线错误、重试、单行部分写回、零拍内存响应、跨字/跨行非对齐访问、硬件超时、AXI 突发封装或一致性探测。写请求的字节掩码`wMask`随Slot保存并按字节合并。共享 Slot 化也不改变“同一 Cache 行至多一个 Entry”的约束，不允许把不同 Cache 行合并到同一个 Entry。

## 2. 总体架构与事务所有权

```text
                    上游 Stage2 提交控制
               alloc / merge          query (含 isWrite)
                     │                       │
                     ▼                       ▼
             +------------------------------------+
             | 全局 Slot 池（MSHR_SLOTS） 动态 Entry 池 |
             |   Slot 链表 head/tail/next         |──> hasFree / freeEntry / match
             |   同地址匹配、SEND/FILL 合并       |──> lockMask
             |   待发选择与请求保持 ──────────────|──> memReadReq
             |   共享 FillData 池（可配置）       |<── memReadResp
             |   链表顺序合成与重放 ──────────────|──> fill / replay
             +------------------------------------+
                             CacheMem / 下游响应通路
```

一次 Cache 行未命中对应一个 Entry；每笔已提交的 CPU 请求对应一个 Slot。与原设计不同：

- `alloc` 同时创建一个 Entry 和一个初始 Slot（从全局 Slot 池取），Entry 的 `head=tail=slot`；
- `merge` 只从全局 Slot 池取一个空闲 Slot，追加到目标 Entry 的链表尾部；
- Entry 不预先“拥有”固定数量的 Slot；它只拥有当前链表中实际挂着的 Slot；
- Entry 释放时，沿链表清空它持有的所有 Slot。

**事务所有权**与原 MSHR 一致：合法 `alloc`/`merge` 被采样后，MSHR 取得返回这些 Slot 结果的义务；内存读握手只表示请求被接受；读响应握手只表示原始行交给 MSHR；fill 接受只表示最终行交给 Cache 更新路径；只有该 Entry 的所有 Slot 重放握手完成（且同拍没有追加新 Slot）后，Entry 和 Way Lock 才释放。

`replay` 握手表示结果已交给下游响应通路，不等于 CPU 已消费结果；CPU ID 的回收仍由集成端按响应队列和 CPU 握手管理。

## 3. 参数、地址、数据及 ID

### 3.1 参数与派生宽度

记 `SLOT_COUNT = MSHR_SLOTS`、`ENTRY_COUNT = MSHR_MAX_ENTRIES`、`FILL_SLOT_COUNT = MSHR_FILL_SLOTS`、`W = WORDS_PER_BLOCK`。固定资源对照使用的 `MSHR_ENTRIES` / `MSHR_MAX_PENDING` 仅属于固定 MSHR，不参与共享池容量推导。

```text
SLOT_COUNT       = MSHR_SLOTS                         // 全局共享 Slot 池，参考 16
ENTRY_COUNT      = MSHR_MAX_ENTRIES                   // 动态 Entry 描述符上限，参考 16
FILL_SLOT_COUNT  = MSHR_FILL_SLOTS                    // 共享 FillData 槽数，参考 4
SLOT_INDEX_WIDTH = max(1, ceil(log2(SLOT_COUNT)))     // 参考 4
ENTRY_ID_WIDTH   = max(1, ceil(log2(ENTRY_COUNT)))    // 参考 4
FILL_SLOT_WIDTH  = max(1, ceil(log2(FILL_SLOT_COUNT)))// 参考 2
```

| 参数或字段宽度 | 参考值 | 共享 Slot 版含义 |
| --- | ---: | --- |
| MSHR_SLOTS / SLOT_COUNT | 16 | 共享 Slot 池总数，正 2 的幂 |
| MSHR_MAX_ENTRIES / ENTRY_COUNT | 16 | 最多同时存在的不同 Cache 行条目数，正 2 的幂，须 `<= SLOT_COUNT` |
| SLOT_INDEX_WIDTH | 4 | 全局 Slot 下标宽度（内部链表指针） |
| MSHR_FILL_SLOTS | 4 | DCache 原始返回行池容量，取值范围 `[1, ENTRY_COUNT]`，不要求为 2 的幂 |
| FILL_SLOT_WIDTH | 2 | `max(1, ceil(log2(MSHR_FILL_SLOTS)))`，仅用于索引 FillData 池 |
| ENTRY_ID_WIDTH | 4 | Entry 位次/总线读 ID 宽度；必须 `<= BUS_ID_WIDTH` |
| BUS_ID_WIDTH | 4 | 内存读请求/响应 ID 宽度，由 `NUM_BUS_OUTSTANDING` 派生 |
| CPU_ID_WIDTH | 5 | alloc/merge 的 `respId` 与 replay 返回 ID |
| WBB_SLOT_WIDTH | 2 | `alloc.wbSlot` 宽度由 WBB 数据槽数派生 |
| LOCK_WIDTH | `NUM_SETS × NUM_WAYS` | 参考配置为 128 |

参数约束：

- `SLOT_COUNT`、`ENTRY_COUNT` 为正 2 的幂；`ENTRY_COUNT <= SLOT_COUNT`；`ENTRY_ID_WIDTH <= BUS_ID_WIDTH`；
- `MSHR_FILL_SLOTS` 在 `[1, ENTRY_COUNT]` 内；每个有效 Entry 至少持有一个有效 Slot，故始终有 `validEntries <= validSlots <= SLOT_COUNT`；
- 最大在途内存读事务数不超过 `min(ENTRY_COUNT, NUM_BUS_OUTSTANDING)`；
- CPU ID 位宽仍按 3.3 的全局在途请求上界推导；
- 非法参数必须在编译期（`static_assert`）或构造时被拒绝，不得静默截断。

参数化入口：唯一参数源是 `Config/param.cfg` 的 `[dcache] mshr_slots`、`mshr_max_entries`、`mshr_fill_slots`，经 `scripts/gen_params.py` 生成 C++ `GeneratedParams.hpp` 和 Spinal `GeneratedParamConfig.scala`。共享 MSHR 构造参数仍可覆盖 FillData 槽数（模型实验用途）；具体取值只是参考配置，不是架构冻结值。

### 3.2 地址与字序

`alloc` 提供 tag、index、wordOff；`merge` 只指向已有 Entry 和 wordOff。块地址仍按：

```text
blockAddr = { tag, index, {OFFSET_WIDTH{1'b0}} }
```

内存读请求地址为块对齐地址；填充返回整行字序与 [DCache 架构设计文档 v2.1](DCache架构设计文档v2.1.md) 一致：`fillData[w]` 对应 wordOff = w，字内小端。写Slot还保存4位`wMask`（bit0对应字内最低字节），填充和读历史按掩码逐字节合并。

### 3.3 编号与本版本新增的映射

| 编号 | 位宽 | 用途 |
| --- | --- | --- |
| CPU 请求 ID | `ID_WIDTH` | 外部提供，保存在 Slot.respId，replay 原样透传 |
| Entry 位次 | `ENTRY_ID_WIDTH` | 内部动态句柄，零扩展后作为内存读请求 ID；读响应按低位索引 Entry |
| Slot 下标 | `SLOT_INDEX_WIDTH` | 内部共享池下标，仅出现在链表指针/调试观测，不对总线暴露 |
| FillData 槽号 | `FILL_SLOT_WIDTH` | 内部行缓冲下标，在读响应握手时分配，内存仍用 Entry ID 返回 |
| WBB 槽号 | `WBB_SLOT_WIDTH` | 淘汰时 WBB 预留返回的数据槽号，保存在 Entry/Slot 归属信息中 |
| 内存读 ID | `BUS_ID_WIDTH` | 发送时为 Entry 位次的零扩展；接收时取低 `ENTRY_ID_WIDTH` 位 |

由于 Entry 位次宽度由 `MSHR_MAX_ENTRIES` 派生（参考 4 位），接收读响应时必须按当前 `ENTRY_ID_WIDTH` 校验/截取；高位非 0 仍属于待确认异常场景。写通道 ID 属于 WBB 独立空间，与 MSHR 读 ID 不冲突。

## 4. 接口定义

对上层接口保持与原 MSHR 同名同方向，仅语义/字段约束变化：

| 接口组 | 信号/字段 | 方向 | 共享 Slot 版语义 |
| --- | --- | --- | --- |
| alloc | en / tag / index / way / isWrite / wData / wordOff / respId / wbSlot / wMask | 输入 | 无匹配 Entry 时分配一个 Entry + 全局空闲 Slot；要求存在空闲 Entry 和 Slot |
| merge | en / entry / isWrite / wData / wordOff / respId / wMask | 输入 | 向 Entry 链表尾部追加全局空闲 Slot；Entry 必须在沿前可合并 |
| 查询结果 match | hit/entry/state/mergeable/slotFree/freeSlot | 输出 | FILL 只允许读合并，slotFree/freeSlot 来自全局 Slot 池 |
| 单路查询 query | tag/index/isWrite | 输入 | 由 Stage2 已锁存的请求驱动，冻结期间每拍查当前状态 |
| hasFree | out | 输出 | 同时存在空闲 Entry 和空闲 Slot |
| freeEntry | out | 输出 | 最低下标的空闲 Entry（动态创建用） |
| memReadReq | valid/ready, payload{addr,id} | 输出 | ID 为 Entry 位次零扩展；仲裁保持逻辑同原版 |
| memReadResp | valid/ready, payload{rData,id} | valid 与载荷输入，ready 输出 | 响应 ID 定位 MISS_WAIT 条目，握手时分配空闲 FillData 槽并保存原始行 |
| fill | en/ready, payload{index,way,tag,dirty,line} | 输出 | 来自 FILL 条目链表的整行合成；dirty=是否存在写 Slot |
| replay | valid/ready, payload{rData,id,isWrite} | 输出 | 按 Entry 轮询、Entry 内按链表顺序；写 Slot 返回写响应，读 Slot 返回历史视图 |
| lockMask | out[SETS*WAYS-1:0] | 输出 | 由有效 Entry 的 index/way 生成，生命周期与 Entry 一致 |

【补充定义】`match` 接口需要增加请求读写类型参数（可在 RTL 上作为组合输入 `isWrite`），因为 FILL 读请求可合并、FILL 写请求不可合并，而原接口只有 tag/index。该参数只影响 `mergeable`，不改变同地址 `hit` 判定。

## 5. 时钟、复位与事件记法

### 5.1 沿前状态和接受事件

所有同拍事件先基于沿前状态判定合法性，再统一形成下一状态。记第 n 个上升沿前状态为 `Q[n]`：

```text
Alloc[n]  = alloc_en[n] && alloc_req 沿前合法
Merge[n]  = merge_en[n] && merge_req 沿前合法
Resp[n]   = memReadResp_valid[n] && memReadResp_ready[n]
Send[n]   = memReadReq_valid[n] && memReadReq_ready[n]
Fill[n]   = fill_en[n] && fill_ready[n]
Replay[n] = replay_valid[n] && replay_ready[n]
```

- `alloc`/`merge` 共用同一沿前空闲 Slot/Entry 选择结果；当前配置二者互斥；
- 读响应、发送、填充、重放、分配/合并都按沿前状态判定；
- Entry 释放只发生在最后一个旧 Slot 完成 replay 握手且没有同拍向该 Entry 追加新 Slot 的沿。

### 5.2 异步低有效复位

目标复位沿用用户确认的异步低有效：复位清除共享 Slot 池、Entry 池、发送/填充/重放保持寄存器、轮询指针和事件呈现标志。复位后 `hasFree = 1`（容量非 0 时）、`validEntries = 0`、`validSlots = 0`、`lockMask = 0`、`memReadReq/valid = 0`、`fill/en = 0`、`replay/valid = 0`。运行中热复位如何隔离已发出的内存读响应仍是【待确认】。

共享 FillData 池随本地复位清空占用并解除全部 Entry 与数据槽的绑定。复位释放后所有数据槽可用，未分配槽的旧数据无效。

## 6. Entry 与 Slot 生命周期

### 6.1 Entry 结构（行级句柄）

| 字段 | 含义 |
| --- | --- |
| valid | 该条目是否有效 |
| tag / index | 该行在 Cache 中的标识 |
| allocWay | 为该行分配的 Cache 路 |
| state | IDLE / SEND / MISS_WAIT / FILL |
| fillSlot | 共享 FillData 槽号，只有处于 FILL（含重放）时有效 |
| fillDone | 是否已完成一次 W2 填充提交 |
| replayCnt | 已重放的 Slot 数量（当前位置） |
| validCnt | 当前链表中挂起的 Slot 总数（也是链表长度） |
| hasWriteSlot | 链表内是否存在写 Slot（决定 W2 dirty） |
| wbSlotIdx | 淘汰时 WBB 预留的数据槽号（若无写回为 -1） |
| headSlot / tailSlot | 链表头/尾 Slot 下标 |

Entry 不再包含固定长度的 `slots[]` 数组。`replayCnt == validCnt` 表示所有当前 Slot 已重放；若同拍没有新 Slot 追加，条目释放。

### 6.2 Slot 结构与全局池

| 字段 | 含义 |
| --- | --- |
| valid | 该全局 Slot 是否被占用 |
| next | 同一 Entry 链表的后继 Slot 下标，尾为 -1 |
| isWrite / wData / wordOff / respId | 与原 Slot 相同 |
| wMask | 4位写字节使能；读 Slot 忽略，写 Slot 必须非0 |

全局 Slot 池由 `valid` 位图管理；空闲 Slot 的选择按最低下标优先（实现可替换为其他编码）。Entry 与 Slot 的一致性不变量：

- 每个链表长度恰等于 Entry.validCnt；
- 所有链表中 Slot 总数等于 `SLOT_COUNT` 中 valid 的 Slot 数；
- 任一 Slot 只属于一个 Entry；
- `hasWriteSlot` 等于链表中是否存在有效写 Slot。

### 6.3 Slot 生命周期与顺序

- `alloc`：选一个空闲 Entry 和一个空闲 Slot，Slot 写入请求字段，Entry.head = tail = slot，`validCnt=1`；
- `merge`：选一个空闲 Slot，写入请求字段，`tail.next = slot`，更新 tail，`validCnt++`；
- `replay`：从 head 沿链表按到达顺序取当前 `replayCnt` 位置；握手后 `replayCnt++`；
- `release`：当 `replayCnt` 达到 `validCnt` 且没有同拍追加时，沿 head→next 清空该 Entry 的所有 Slot 并重置 Entry；
- Slot 不要求连续分配，也不按 Entry 分组；同一 Entry 的先后关系完全由链表顺序而非 Slot 下标决定。

## 7. 查询、分配与合并

### 7.1 查询键和输出有效性

查询键为 `(tag, index)`；一个有效 Entry 匹配即 `hit=1`，`entry` 返回其位次、`state` 返回状态。查询还携带当前请求的 `isWrite`：

```text
pipelineMergeable = (state == SEND || state == MISS_WAIT)
fillReadMergeable = (state == FILL && !isWrite)
mergeable         = hit && (pipelineMergeable || fillReadMergeable)
slotFree          = 全局存在空闲 Slot
freeSlot          = 最低下标空闲 Slot（无为空则 -1）
```

[DCache v2.1 §11](DCache架构设计文档v2.1.md#11-反压stall-与仲裁) 在 Stage2 统一判断资源。Stage1 不查询 MSHR。Stage2 冻结期间保持查询键和读写类型，匹配结果按当前沿前状态更新。Entry 释放后需重新判断 Cache 命中，不能沿用先前的 Entry 编号。

### 7.2 分配条件与空 Entry 选择

`alloc` 成功需要同时满足：

1. 沿前不存在同 `(tag,index)` 的有效 Entry；
2. 存在空闲 Entry 描述符；
3. 存在空闲全局 Slot。

分配选择最低空闲 Entry 和最低空闲 Slot（或由实现定义合法选择）；`hasFree` 必须同时覆盖空闲 Entry 和空闲 Slot。当 `ENTRY_COUNT == SLOT_COUNT` 且每个 Active Entry 至少占一个 Slot 时，有空闲 Slot 就必然有空闲 Entry；当 `ENTRY_COUNT < SLOT_COUNT` 时仍需分别检查 Entry 与 Slot。因此接口分别返回 `hasFree/freeEntry/slotFree/freeSlot`，以支持不同参数组合。

### 7.3 合并条件与全局容量

| 情形 | 沿前条件 | 行为 |
| --- | --- | --- |
| 合并到 SEND/MISS_WAIT | 匹配 Entry，有空闲全局 Slot | 追加到链表尾，允许读写 |
| 合并到 FILL（读） | 匹配 Entry 且 `!isWrite`，有空闲全局 Slot | 追加到链表尾，等待后续重放 |
| 合并到 FILL（写） | 匹配 Entry 且 `isWrite` | 不可合并，Stage2 冻结；等条目释放后作为 Cache 命中处理 |
| 无匹配且资源可用 | 有空闲 Entry + Slot + victim | `alloc` 新 Entry；同时清 victim valid/置锁 |
| 无匹配但资源不足 | 无 Entry/Slot/way | 反压/冻结 |

**为什么 FILL 写请求仍不可合并**：在 v2 DCache 中，写 Slot 的写数据在 W2 填充时通过 `mergedData` 合并进 Cache 行；W2 完成（或已呈现）后再追加写 Slot，该写既不会进入已完成的 W2，也不会在重放时单独写 Cache，会造成写丢失。因此优化版只开放 FILL 的**只读**追加。ICache 的请求全部只读，固定槽和共享池在 FILL 与重放期间均可追加，见 [ICache §7.11](ICache架构设计文档v2.1.md#711-条目释放)。

### 7.4 合并的边沿截止点

- `merge` 的可合并性按沿前状态判定：若沿前处于 MISS_WAIT，即使同拍 `memReadResp` 将其推进到 FILL，merge 仍按 MISS_WAIT 合法提交，并与响应同沿追加到链表；
- 若沿前已处于 FILL，只能合并只读 Slot；
- 若同拍既有 merge 又发生 `fill` 握手：只读 merge 不改变 `fill.line`（`mergedData` 只受写 Slot 影响），合法；
- 若 `merge` 与 `replay` 同拍指向同一 Entry：见 10.4 与第 12 章尾 Slot 追加规则。

## 8. 内存读请求与响应

### 8.1 发送资格、仲裁和次数

发送候选为 `valid && state == SEND` 的 Entry；按最低 Entry 下标优先选择（可替换为轮询），在选择沿锁存保持寄存器直到握手。发送请求地址为：

```text
addr = { tag, index, {OFFSET_WIDTH{1'b0}} }
id   = Entry 位次零扩展到 BUS_ID_WIDTH
```

每个 Entry 从 SEND 首次被接受后转 MISS_WAIT，整个生命周期只发一次内存读。条目"属于本条目且握手成功"是转入 MISS_WAIT 的唯一条件，不能用全局 send_fire 误伤其他 SEND 条目。

### 8.2 响应资格与顺序

合法读响应的总线 ID 指向沿前处于 MISS_WAIT 的有效 Entry。内存可以乱序返回，每拍最多握手一笔。仅在 `Resp[n]` 成立时保存原始行、将对应条目转入 FILL 并清零 `fillDone` 和 `replayCnt`。

### 8.3 后端数据来源与边界

MSHR 不访问内存或 Cache 后端，只消费 `memReadResp.line` 快照；读请求/响应 ID 与 WBB 写 ID 是独立空间。内存读 ID 宽度必须至少覆盖 Entry 位次（`ENTRY_ID_WIDTH <= BUS_ID_WIDTH`），否则无法寻址全部动态 Entry。

### 8.4 DCache 共享 FillData 池

默认配置为 16 个 Entry、16 个请求 Slot 和 4 个共享 FillData 槽。每个数据槽记录有效位、所属 Entry 和一条 64B 原始行。Entry 通过 `fillSlot` 找到自己的数据槽。例如读 ID 13 可以绑定数据槽 2，后续填充和重放都从槽 2 取数。

C++ 模型支持 1 至 16 个数据槽。小于 16 槽时选沿前最低下标空槽。16 槽对照按 Entry 下标固定映射。两种配置的内存读 ID 都只表示 Entry。正常运行时按沿前的池占用决定是否接收响应。

```text
memReadResp_ready[n] = 存在沿前空闲的 FillData 槽
Resp[n]              = memReadResp_valid[n] && memReadResp_ready[n]
```

1. **分配与发送**。alloc 只占 Entry 和首个请求 Slot。SEND 发读时不预留 FillData。即使数据槽已满，其他 Entry 仍可发读。
2. **等待与接收**。内存因 ready 低而等待时，保持 valid、ID 和整行数据。目标 Entry 仍处于 MISS_WAIT，有空闲请求 Slot 时可继续合并读写。握手沿按读 ID 绑定一个沿前空闲槽，只保存一次原始行。该沿提交的同行写仍参与填充。
3. **填充与重放**。下文 `fillData` 表示 `FillData[entry.fillSlot].line`。W2 从原始行合成最终行，读重放从同一原始行合并前序同字写。两者都保留原始行内容。即使 W2 已完成，较早的读仍可能需要写入前的值，见 §13.5。
4. **归还**。按 §11.2 释放 Entry 时，同时归还 FillData 槽、请求 Slot 和 Way Lock。尾 Slot 重放与同行读追加同拍时保留绑定。若另一 Entry 同拍接收响应，只能使用沿前已有的空闲槽。

池满只反压读响应。已有 Entry 的 W2 和 replay 可独立推进，写回响应也可继续接收。实现需考虑同拍为不同 Entry 保存新返回行、读取 W2 原始行和读取 replay 所需字的访问需求。

## 9. 填充与整行数据合成

### 9.1 目标与接受语义

填充候选为有效且在 FILL、`!fillDone` 的 Entry；每次只选一个，若 `fill.en && !fill.ready` 必须保持 en、index、way、tag、line、dirty 不变，直到握手，新候选不得替换挂起填充。`fill_ready` 恒真时填充每拍可接受。

### 9.2 整行合成

填充数据从 `fillData` 拷贝后按链表从头到尾依次覆盖写 Slot：

```text
line = fillData
for slot in list(head -> next):
    if slot.valid && slot.isWrite:
        line[slot.wordOff] = mergeBytes(line[slot.wordOff], slot.wData, slot.wMask)
dirty = hasWriteSlot
```

与固定数组相比，遍历对象从 `slots[0..validCnt-1]` 变成链表；合并顺序仍为到达顺序，同一字上的多个写 Slot 按各自`wMask`逐字节覆盖，未选中的字节保持原值。读 Slot 不改变合成行。

### 9.3 FILL 期间只读追加的影响

FILL 期间追加只读 Slot 不改变 `fillData/mergedData/dirty`；若追加发生在 fill 握手前，新 Slot 直接参与后续重放；若发生在 fill 握手后（fillDone=1），条目仍保留 fillData 供该 Slot 重放。写 Slot 不可在 FILL 追加，故无需为补写 Cache 维护新的 W2 路径。

### 9.4 填充顺序与正常集成场景

每拍最多一个读响应，因此最多一个条目由 MISS_WAIT 转 FILL 并产生首次填充候选。多个已 fillDone 的条目的重放由 replay 轮询仲裁；填充写 Cache 与重放仲裁相互独立。当前 DCacheTop 集成把 `fillReady` 置真，若 RTL 将来让 W2 背压，必须保持 9.1 的保持语义。

## 10. 重放、读历史视图与顺序

### 10.1 资格与数据来源

重放候选为 `valid && state == FILL && fillDone && replayCnt < validCnt` 的有效 Entry。Entry 之间按轮询指针选择，Entry 内部严格按链表顺序（即到达顺序）。一个 Slot 的 `replay` 载荷：

- 读 Slot：`rData = replayReadData(entry, replayCnt)`；
- 写 Slot：只返回写响应，`rData` 无意义；
- `respID` 取 Slot.respId；`id` 为 CPU ID；`isWrite` 来自 Slot。

### 10.2 每个读 Slot 的历史视图

与 v2 一致，读 Slot 不直接读 Cache；它看到的是：

```text
data = fillData[wordOff]
for preceding slot j in list before current slot:
    if slot[j].isWrite && slot[j].wordOff == wordOff:
        data = mergeBytes(data, slot[j].wData, slot[j].wMask)
```

链表实现需要从 head 遍历到当前 `replayCnt` 位置，并只应用当前位置之前的写 Slot；当前写 Slot 不影响更早读 Slot。FILL 期间追加只读 Slot 排在所有已有 Slot 之后，因此它看到所有前序写 Slot 的结果，语义正确。

### 10.3 Entry 间轮询与背压保持

- 轮询指针每次 replay 握手后前移到 `entry + 1`；条目内部不轮询，永远从当前位置沿链表向后；
- `replay.valid && !replay.ready` 时必须保持当前 Entry/Slot 载荷不变，不能被刚刚 fillDone 的新候选或新追加 Slot 抢占；
- 保持期间若同 Entry 追加了只读 Slot，只改变 tail/validCnt，不改变当前已呈现的 head/当前位置 Slot 的字段；保持仍安全。

同类型的 Cache 命中响应优先入队，另一类型的重放可以同时入队。Entry 间轮询仅决定 MSHR 内部的重放候选。连续命中可能使该候选持续等待，不能据此提前释放 Entry 或清锁。

### 10.4 尾 Slot 重放与追加同拍

这是共享链表新增的关键 corner：

```text
沿前状态：Entry E 的 validCnt = n，replayCnt = n-1（当前位置是最后一个 Slot）
同拍事件：
  Replay_fire：E 的最后一个旧 Slot 完成握手
  Merge_read：向 E 追加一个新的只读 Slot
```

正确行为是：Replay 握手使 `replayCnt` 变为 n，Merge 追加使 `validCnt` 变为 n+1，`replayCnt < validCnt`，Entry **保持有效且 Way Lock 不清**；下一拍继续重放新追加的 Slot。若同拍没有向同一 Entry 追加，则 `replayCnt == validCnt`，Entry 释放、清锁并回收其所有 Slot。

实现必须把 Entry 释放判断延后到同拍 merge 处理之后，或用等价的组合抑制逻辑；不能按“旧 validCnt 的最后一个 Slot 握手即释放”直接清空。

## 11. Way Lock 与资源释放

### 11.1 锁矩阵的含义

`lockMask[set][way]` 由所有有效 Entry 的 `(index, allocWay)` 生成；每个 Entry 从 `alloc` 生效沿起锁定其分到的路，到 Entry 真正释放沿才清除。锁生命周期与 Entry 一致，不因填充完成提前释放。

### 11.2 释放条件与复用

Entry 释放需要同时满足：

1. 沿前处于 FILL 且 fillDone；
2. 本拍 replay 握手的是链表中最后一个 Slot（沿前 `replayCnt == validCnt-1`）；
3. 同拍没有向该 Entry 追加新的 Slot。

释放动作清空 Entry 所有字段并沿链表清空其所有 Slot（Slot.valid=0，后继清理）；释放出的 Entry 和 Slot 从**下一拍**开始可被新请求使用，同拍 alloc/merge 使用沿前空闲资源，不复用本拍刚释放的资源。Way Lock 也随 Entry 存活状态在下一拍对命中判断可见。

## 12. 同拍裁决与 corner 定义

| 同拍事件 | 沿前状态要求 | 结果 |
| --- | --- | --- |
| alloc + merge | 当前配置互斥 | 不允许同拍提交两者 |
| merge + 读响应握手（同一 Entry） | 沿前 MISS_WAIT，有空闲请求 Slot 和数据槽 | 保存原始行并转 FILL，追加的 Slot 参与填充与重放 |
| merge + 读响应受阻（同一 Entry） | 沿前 MISS_WAIT，有空闲请求 Slot，数据槽全满 | 允许追加读写，仍处于 MISS_WAIT，内存保持响应 |
| 数据槽全满时释放一项 + 另一笔响应有效 | 沿前无空闲数据槽 | 本拍 ready 为 0，下一拍可接收挂起响应 |
| merge(read) + fill 握手 | Entry 沿前 FILL | fill 按旧链表合成（读不改变 line），fillDone 置位，只读 Slot 追加尾部 |
| merge(write) 在 FILL | Entry 沿前 FILL | 不可合并；上层冻结，等待释放后命中 |
| replay 尾 Slot + merge（同一 Entry） | 沿前 FILL 且可合并 | 不释放 Entry，不清 Way Lock，继续下一 Slot |
| replay 释放 + alloc/merge | replay 释放资源本拍释放 | 新分配不能使用本拍释放的 Entry/Slot（沿前资源选择） |
| merge + send | 无冲突 | send 只影响 SEND→MISS_WAIT 与 MEM ID，merge 只追加链表 |
| fill + replay（同一 Entry） | 沿前 fillDone=0 | 本拍 fill 握手；replay 候选按沿前必须 fillDone=1，因此不在同拍重放该 Entry |
| 全局 Slot 满 | Slot 池无空闲 | 不能提交 alloc 或 merge。空闲 Stage2 仍可接收请求，Cache 命中无需 Slot |
| 全局 Entry 满（如独立参数 ENTRY_COUNT < SLOT_COUNT） | 无空闲 Entry | 新 alloc 不可提交；已有 Entry 的 merge 仍可继续 |
| 重复行 alloc | 已存在同 tag/index Entry | 非法输入；应由上层 merge 或反压 |

## 13. 时序图与边沿示例

### 13.1 动态 Entry（突破原 4 Entry 上限）

```text
沿：       E0        E1        E2        ...   E15
alloc A0  -> Entry0(SEND, slot0)
alloc A1  -> Entry1(SEND, slot1)
...
alloc A15 -> Entry15(SEND, slot15)
状态：validEntries=16, validSlots=16, hasFree=0
```

原模型在第 5 条不同行时因只有 4 个 Entry 必须冻结；共享模型可在总 Slot 允许范围内继续接收。

### 13.2 单 Entry 链表追加与重放

```text
alloc A(w0,id0): Entry0.head=tail=slot0
merge A(w1,id1): slot0.next=slot1, tail=slot1, validCnt=2
merge A(w2,id2): slot1.next=slot2, tail=slot2, validCnt=3
send A -> MISS_WAIT -> memReadResp -> fill(W2) -> fillDone
replay slot0(id0) -> replay slot1(id1) -> replay slot2(id2)
最后一次 replay 握手且无同拍追加 -> release Entry0 + 清3个 Slot + 清锁
```

### 13.3 FILL 期间只读追加

```text
Entry0 已 FILL 且 fillDone=1，正在重放 slot0。
同拍 Stage2 收到同地址读请求：
  match(tag,index,isWrite=0) -> hit, state=FILL, mergeable=1, slotFree=1
  merge 追加 slotN 到 tail；validCnt++
下一拍/后续轮询继续重放 slotN；读数据来自 fillData[slotN.wordOff] + 前序写。
同地址写请求：
  match(...,isWrite=1) -> mergeable=0 -> Stage2 冻结；释放后写命中 Cache。
```

### 13.4 尾 Slot 重放与追加同拍

```text
cycle T: Entry0 有 slot0(旧), replayCnt=0, validCnt=1
         replay.valid=1, replay.ready=1（旧 slot0 最后）
         merge.en=1(read, new slot1), merge.entry=Entry0
沿 T→T+1:
  replay 使 replayCnt=1；merge 使 validCnt=2、tail=slot1
  replayCnt(1) < validCnt(2) => Entry0 不释放、WayLock 不清
cycle T+1: replay 从 head 走到位置1得到 slot1，继续返回；完成后释放。
```

### 13.5 写合并历史视图

```text
slot0: 读 word1
slot1: 写 word1=0xAAAA
slot2: 读 word1
fillData[1]=0x1001
fill line word1 = 0xAAAA（mergedData）
replay slot0 读数据 = 0x1001（只看前序，无写）
replay slot1 写响应（不返回数据）
replay slot2 读数据 = 0xAAAA（应用前序写）
```

### 13.6 数据槽满时第 5 笔响应的接收时机

![数据槽池满、尾 Slot 追加和读响应恢复](./figures/v2.1_dcache_shared/filldata-backpressure.svg)

假设 4 个数据槽都已占用，Entry 13 的响应等待接收。Entry 3 占用槽 2，其余三个槽在下表期间一直忙。

| 采样沿 | 槽 2 所属条目的动作 | Entry 13 的读响应 |
| --- | --- | --- |
| E0 | Entry 3 的旧尾 Slot 重放握手，同拍追加同行读，继续占用槽 2 | valid=1、ready=0，保持 ID 13 和原始行 |
| E1 | 新追加的读重放握手，同拍无追加，沿后归还槽 2 | 沿前池仍满，ready=0，继续等待 |
| E2 | 槽 2 已空闲，分配给 Entry 13 | valid=1、ready=1，保存原始行，沿后进入 FILL |

## 14. 守恒、进展与异常边界

### 14.1 数量守恒

正常运行时始终满足：

```text
validSlots       = sum(entry.validCnt for valid entries)
                 = count(slot.valid == 1)
0 <= validEntries <= validSlots <= SLOT_COUNT
每个有效 Entry 的链表无环、无重复 Slot，长度为 validCnt
```

Slot 守恒：alloc 消耗 1 Slot；merge 消耗 1 Slot；release 归还该 Entry 的 validCnt 个 Slot；memReadResp/fill 不改变 Slot 数；replay 推进位置但不提前回收 Slot，直到 Entry 释放统一归还。

共享 FillData 方案中，每个 FILL 条目恰好占有一个数据槽，每个有效数据槽只属于一个 FILL 条目。IDLE、SEND 和 MISS_WAIT 不占数据槽。每拍占用数增加本拍读响应握手数，减去本拍实际释放的 Entry 数，始终在 0 到 `MSHR_FILL_SLOTS` 之间。

### 14.2 有条件进展

在“内存最终接受读请求并返回响应、响应通路最终接受 replay、上游最终不发新请求”的公平性前提下：

- SEND 条目最终发出并进入 MISS_WAIT；
- MISS_WAIT 收到响应进入 FILL；
- FILL 在 fillReady 时完成填充并进入重放资格；
- replay 轮询保证多个 FILL 条目最终都被服务；
- Entry 释放归还 Slot/Entry/锁，唤醒因容量不足冻结的请求。

### 14.3 非法输入和复位后的处理

非法情况包括：重复行 alloc、merge 指向无效或不可合并 Entry 且无空闲 Slot、merge 写请求指向 FILL、replay/响应 ID 越界或状态不符、fillReady 背压时不保持载荷。RTL/断言应对这些情况报错或断言；系统级热复位取消仍待确认。复位清空共享池和链表，不存在残留 Slot 所有权。

## 15. 验证责任与可观察范围

共享 MSHR 的参考配置使用 4 个数据槽，容量可由配置或构造参数覆盖。测试入口见 [DCache 参考模型](../../RefModel/v2.1/DCache/README.md)。

- [test_dcache_filldata.cpp](../../RefModel/v2.1/test/test_dcache_filldata.cpp) 覆盖 1 至 16 槽、16 笔发读后倒序返回、池满时新发读、等待和握手沿的写合并、原始行与掩码历史值、尾 Slot 同拍追加、次拍复用及满池复位。
- [test_dcache_stage2.cpp](../../RefModel/v2.1/test/test_dcache_stage2.cpp) 让命中响应持续占用重放端口。池满时检查等待中的响应，停止命中后按 ID 核对数据和资源排空。

- [test_dcache_mshr_shared.cpp](../../RefModel/v2.1/test/test_dcache_mshr_shared.cpp)：动态 8 Entry、单 Entry 8 Slot、FILL 只读追加且写不可合并、尾 Slot 重放同拍追加、写合并历史视图；
- [test_dcachetop_perf_matrix.cpp](../../RefModel/v2.1/test/test_dcachetop_perf_matrix.cpp)：全部 27 组微基准中 `shared` 模式的数据检查、计数守恒、MSHR 占用与性能；
- 每拍 `checkInvariants()`：链表长度、Slot 归属、重复地址、Slot 总数、发送保持指针、Entry 状态。

RTL 实现后需要补充/保持的观察点：

1. Slot 池 valid 计数 + Entry 链表所有权；alloc/merge/release 每拍守恒；
2. `match` 的 isWrite 参数与 FILL 读/写 mergeable 行为；
3. 尾 Slot replay + merge 同拍不释放 Entry、Way Lock 正确保持；
4. 16 Entry 下 `memReadReq.id` 与 `memReadResp.id` 的完整宽度检查；
5. 满池仍接收一笔，Cache 命中照常提交，需要 Slot 的请求冻结，资源恢复后只提交一次。见 [Stage2 专项测试](../../RefModel/v2.1/test/test_dcache_stage2.cpp)；
6. 在 700MHz 时序下 MSHR 匹配、fill/replay 仲裁路径和拥挤数据通路的实际延迟。

## 16. 集成要求与待确认事项

### 16.1 集成必须保证的前提

- Entry 数量与 Slot 数量参数在顶层、MSHR、总线读 ID 宽度、验证模型之间一致；
- 仅连接一路查询，传入 Stage2 当前请求的 tag、index、`isWrite`。不使用新输入请求预查；
- 上游保证同一 Cache 行不重复分配 Entry（同地址请求走匹配/合并或冻结）；
- 顶层 Way Lock 的清零语义需适配尾 Slot 追加：Entry 释放后（或 `tick` 后条目实际无效时）才清锁，不能在旧 `validCnt` 的最后 Slot 握手时无条件清锁；
- 写请求仍走 WBB 预留/同址检查；FILL 写请求不合并，等待 Entry 释放后从命中路径处理；
- 内存读通道允许足够的 outstanding（至少最大同时 SEND/MISS_WAIT 条目数，不超过总线读 ID 空间）。

### 16.2 待确认表

| 项目 | 当前结论/待确认内容 |
| --- | --- |
| 参数化契约 | `MSHR_SLOTS` / `MSHR_MAX_ENTRIES` / `MSHR_FILL_SLOTS` 已拆分并定义约束；具体取值不冻结，RTL 需保持同一配置入口和派生规则 |
| 共享 FillData | 参考配置下由 Entry 池共享 FillData 槽。RTL 需按所选参数配置评估同时接收新行、W2 读整行和 Replay 读字的端口成本及数据选择时序 |
| 匹配/仲裁时序 | Stage2 单路 Entry 匹配、fill/replay 多路选择及反压路径的时序，按代表性参数配置评估 |
| FILL 写合并 | 当前禁止；若未来支持，需要定义 W2 之后的写更新/版本/旁路路径 |
| ICache 适配 | ICache 只读，FILL 期间可追加。RTL 需保持旧尾重放与追加同沿时的锁和 FillData 绑定 |
| 验证环境 | 需要按共享版参数生成内存读 ID 宽度和容量约束；补充代表性配置、边界配置和链表 corner 的 RTL case |
| 与 DCacheTop 连接 | `match` 增加 isWrite 输入、Way Lock 维持与 post-tick 检查等连接更新需在 DCache 顶层连接说明中同步记录 |

> 本优化版已在 C++ 模型上验证性能趋势：长延迟独立冷流吞吐约提升 4 倍，1 拍内存同行 4 笔冻结消失；这些数值不代表 RTL 面积/时序签核结果，RTL 化时以本章待确认项为准。
