# 带 MSHR 的只读非阻塞指令 Cache（ICache）架构设计文档

> 版本：v2.1（基于 v2.1 DCache 架构精简；最终采用共享池方案 B，非共享基线保留作对比）
> 日期：2026-12-23
> 两种 ICache 配置均在 Stage2 统一判断资源，见 [C++ 顶层](../../RefModel/v2.1/ICache/ICacheTop.hpp)。FILL 和重放期间有空请求 Slot 即可合并同行取指，尾 Slot 同拍追加见 §11.8。RTL 待实现。
> 说明：本文描述 v2.1 的只读非阻塞 ICache 的架构行为、接口契约与微架构组织。它沿用 [DCache 架构设计文档 v2.1](DCache架构设计文档v2.1.md) 中已经验证过的非阻塞骨架，删除数据 Cache 特有的写通路、脏位和写回缓冲（WBB），在本文中单独定义 ICache 的完整行为。v2 版本不包含 ICache；v1.0 的 Cache 架构文档保留在 [Cache架构文档v1.0.md](Cache架构文档v1.0.md)。
>
> v2.1 最终架构采用共享池方案 B；下面同时保留非共享基线组织供性能对照：
> - **非共享基线**：固定 `MSHR_ENTRIES × MSHR_MAX_PENDING`（默认 4 Entry × 4 Slot），每个 Entry 自带 `fillData` 和 Slot 数组；
> - **共享池方案 B**：Entry 指针池（最大条目数等于 Slot 总数）+ 全局共享 Slot 池（默认 8 个）+ 全局共享 FillData 池（默认 2 个），内存读响应采用 valid/ready 反压。Entry 只是行级句柄/指针，不单独设独立 Entry 容量参数。当前 C++ 参考模型分别对应 `ICacheMSHR` / `ICacheTop` 和 `ICacheMSHRShared` / `ICacheTopShared`。

---

## 目录

0. 文档说明与阅读指南
1. 引言
2. 总体架构
3. 参数与配置
4. 接口与协议
5. 地址映射与 CacheMem 组织
6. CPU 请求流水线
7. MSHR
8. Response Queue
9. 替换策略
10. 反压、Stall 与仲裁
11. 时序图汇总
12. 不变量与假设清单
13. 待解决项与后续工作
14. 与 DCache v2.1 的差异及文档维护
15. 附录

---

## 0. 文档说明与阅读指南

本文以架构行为与接口契约为主，同时记录当前采用的微架构组织。文中的表达式、框图和时序图用于说明设计，不限定具体实现语言。

本文与以下文档配套阅读：

- [DCache 架构设计文档 v2.1](DCache架构设计文档v2.1.md)：本设计的来源，所有被保留的流水线、MSHR、Way Lock 和冻结规则以其语义为准，本文只说明 ICache 的差异与裁剪后的完整口径；v2 基线见 [../Archive/Arch2.0/Cache架构设计文档v2.md](../Archive/Arch2.0/Cache架构设计文档v2.md)；
- [DCache 顶层集成与连接说明](../Archive/Arch2.0/DCache顶层集成与连接说明.md)：DCache 的连接与时序参考，ICache 的顶层连接说明另行维护；
- [MSHR IP 架构设计文档](../Archive/Arch2.0/MSHR_IP架构设计文档.md) 与 [MSHR共享Slot架构设计文档](MSHR共享Slot架构设计文档.md)：MSHR 的通用契约及 v2.1 共享 Slot 优化契约，ICache 使用其只读裁剪版本。

全文遵循如下约定：所有接口均为基于 **valid/ready 握手**的流式接口，一次握手定义为 `valid && ready` 同时为高的那一拍；文中以"拍/周期"表示一个时钟周期；所有寄存器默认复位值为 0，所有状态机默认复位到空闲状态，除个别显式声明外不再赘述。文中用【待解决】标记尚未最终确定、留待后续补充的内容。

需要强调，本设计与 v2.1 DCache 一样定位为**架构学习与自研实践**。本设计面向 **32 位指令、64B Cache 行对齐的整行取指**：CPU 每次请求一个 Cache 行地址，ICache 返回完整 64B Cache 行，由 CPU 从返回行中按 PC 偏移选择 32 位指令。本设计明确不支持压缩指令（C 扩展）、半字取指或非对齐取指，也不提供 Cache 侧的 flush/cancel/invalidate；第一版 ICache 不实现异常处理、总线错误上报、超时机制、ECC、多核一致性协议、可缓存属性、原子操作。具体边界见 1.4 与第 13 章。

---

## 1. 引言

### 1.1 设计目的

指令 Cache 位于处理器取指单元与外部内存之间，用于缓存指令所在 Cache 行，降低取指访问主存的延迟与带宽压力。与 DCache 不同，ICache 看到的访问全部是只读取指请求：

- CPU 不会向 ICache 写入指令；
- Cache 行不存在"被 CPU 修改后变脏"的情况；
- 被替换的行可以直接丢弃，不需要写回内存；
- 因此不需要 dirty 位、命中单字写、victim 整行读出和写回缓冲 WBB。

但是，指令取指同样存在未命中，而且取指流通常连续访问同一 Cache 行内的多个字，因此"非阻塞 + 同行请求合并"的价值仍然存在：一个取指未命中在等待内存时，后续对同一行的取指可以合并进同一个 MSHR 条目，其他已命中行的取指仍可继续返回。

### 1.2 设计范围

本设计覆盖：ICache 的存储体组织、地址映射、只读命中路径、未命中处理、MSHR 的合并/发送/填充/重放、响应队列、替换策略、Way Lock、两级流水与 Stage2 冻结、反压与仲裁，以及与 DCache 的差异边界。

本设计以 v2.1 DCache 的架构和实现为基线，只保留与取指相关的数据通路与控制通路。凡是只服务于写请求、脏行管理或写回的功能，都不进入 ICache 设计。

### 1.3 设计目标

第一，**只读且无写回**：ICache 的所有 CPU 请求都是取指读请求，内存侧只需要读通道；替换一行时无需保存旧行数据。

第二，**可参数化**：组数、路数、块大小、字宽、MSHR 条目数、总线宽度等均可配置，便于不同面积/性能目标之间权衡。

第三，**非阻塞且支持同行合并**：同一 Cache 行的多个未命中取指可合并进同一个 MSHR 条目，避免重复内存读；未命中期间其他命中请求仍可继续处理（hit-under-miss）。

第四，**明确接收与提交的时序**。正常命中时，在接收后的下一拍提交。资源不足时保持已经接收的请求，等待期间不重复提交。

第五，**有限请求流可排空**。在内存与 CPU 响应端最终都能握手的条件下，停止输入新请求后已有取指应全部完成。持续命中对重放的影响见 §10.4。

### 1.4 非目标（暂不实现）

第一版 ICache 明确**不**支持：

- CPU 写请求、写响应、字节使能或部分字写；
- dirty 位、写回（write-back）、写分配（write-allocate）、写回缓冲 WBB 以及内存写通道；
- 非对齐取指、半字取指和压缩指令（C 扩展）：本设计只服务 32 位指令，CPU 取指请求地址必须按 64B Cache 行对齐，响应返回完整 64B Cache 行（见 4.3）；
- Cache 侧的 flush/cancel/invalidate：分支重定向等产生的旧取指响应由 CPU/上层丢弃，ICache 不感知取消，仍按普通请求完成 MSHR、填充和响应；
- 异常、总线错误与超时上报；
- ECC、多核 Cache 一致性、可缓存/可写透等内存属性；
- 原子与独占访问；
- 随机替换策略（留待后续补充）。

地址对齐由上层系统保证，不属于 Cache 内部职责。本设计不包含压缩指令或半字取指路径，也不把它们列为后续扩展项；分支预测/重定向的旧响应丢弃和请求 ID 生命周期由 CPU/上层负责，ICache 不接收 flush/cancel/invalidate 控制。

### 1.5 术语与缩写

| 缩写 | 全称 | 释义 |
| --- | --- | --- |
| ICache | Instruction Cache | 本设计描述的只读指令缓存 |
| CacheLine / 行 | — | Cache 的最小管理单位，由若干字组成 |
| Way / 路 | — | 组相联 Cache 中的一个并列存储体 |
| Set / 组 | — | 由 index 选中的一组各路的集合 |
| MSHR | Miss Status Holding Register | 未命中状态保持寄存器 |
| Entry | — | MSHR 中的一个条目，对应一条 CacheLine 的未完成访问 |
| Slot | — | Entry 内的单个待处理取指请求 |
| SEND | — | MSHR 条目状态：已分配但尚未把读请求送上总线 |
| Fill | — | 从内存取回整行数据并写入 Cache |
| Replay | — | 把 MSHR 中挂起的取指请求逐个返回给 CPU |
| Response Queue | — | 响应队列，缓存待返回 CPU 的取指结果 |
| Stall | — | Stage2 冻结：因无法完成本拍请求而暂时停住流水并反压 Stage1 |
| Way Lock | — | 路锁，锁定正在被 MSHR 处理的路，防止被替换 |
| Hit-under-miss | — | 未命中未完成时仍可服务其他命中请求 |
| MLP | — | 内存级并行度（Memory-Level Parallelism） |
| LRU / PLRU | (Pseudo) Least Recently Used | （伪）最近最少使用替换策略 |

---

## 2. 总体架构

### 2.1 系统定位与使用场景

本 Cache 位于处理器取指单元与外部内存之间，向上通过请求流接收 CPU 的 Cache 行取指请求并返回完整 64B Cache 行，向下只通过读通道访问内存。它假设内存支持多个未完成读事务（outstanding）且可能乱序返回，因此使用请求 ID 把响应锚定回对应的发起者。

ICache 不保存任何被 CPU 修改过的数据，所有 Cache 行在填充后始终是"干净"的。因此 Cache 的替换动作只需要清除 victim 的 valid，不需要把 victim 读出或写回。填充响应与命中响应的返回允许乱序，跨不同 Cache 行的响应可能先于更早发出的未命中响应返回，这正是请求 ID 存在的意义。

### 2.2 顶层结构与模块划分

顶层将存储体、未命中跟踪、响应排队和替换策略拆分为相互协作的模块。其连接关系如下：

```text
                 +-----------------------------------------------------+
   CPU           |                     ICache（顶层）                   |
  ------         |                                                     |
  cpu ---------->|   +-----------+    +-------+    +----------------+   |
  cpuResp <------|   | 请求流水线 |<-->| MSHR  |<-->| Response Queue |   |
                 |   | & 命中判断 |    |       |    |   (读响应)     |   |
                 |   +-----+-----+    +---+---+    +----------------+   |
                 |         |              |                             |
                 |         v              v                             |
                 |   +-------------------------------------------+     |
                 |   |                CacheMem                   |     |
                 |   |        valid / tag / data 存储体           |     |
                 |   |        + 替换策略（Policy）                |     |
                 |   +-------------------------------------------+     |
                 +-----------------------------------------------------+
                              |                                       ^
                              v                                       |
                     memReadReq                               memReadResp
                              |                                       |
                              v                                       |
                        +----------------------------------------------+
                        |                  内存 / 总线                  |
                        +----------------------------------------------+
```

各模块职责如下：

- **CacheMem**：保存 valid、tag 与数据，按路分体支持并行 tag 比较，按"路 × 字"分体支持并行整行读取与整行填充；对外提供流水线整行读通道 R1、填充整行写通道 W2、victim 清 valid 通路 CLR 和当前状态查询 INS。不包含 dirty 位，也不包含命中写与 victim 整行读通道。
- **MSHR**：负责未命中的登记、同行合并、向内存发起整行读请求、接收响应并填充 Cache、按顺序重放挂起的取指请求，同时维护 Way Lock。ICache 中所有 Slot 都是读请求，因此 MSHR 不需要区分读写，也不需要保存写数据和写回信息。
- **Response Queue**：负责把命中响应与重放响应排队后返回 CPU；只有一条读响应队列。
- **Policy**：可插拔替换策略，决定 victim 路的选择，并在命中时接收 `onHit`、在填充时接收 `onFill`。

顶层不实例化 WriteBackBuffer，也不生成写响应队列或内存写通道。

MSHR 支持两种可对比的组织：非共享基线使用固定 Entry×Slot 且每个 Entry 自带一份 64B FillData；共享池方案 B 将 Slot（共享池 8 个）和 FillData（共享池 2 个）从 Entry 中移出，Entry 只保存行级元数据与指针，最大有效 Entry 数自然不超过 Slot 总数。两种组织共享同一套 CacheMem、两级流水、Way Lock、替换策略和响应队列；共享池方案 B 的细节见 7.13。

### 2.3 数据通路

向上，CPU 取指请求进入流水线后被分解为 tag、index（CPU 请求已按 Cache 行对齐，无块内偏移）；请求信息随流水打拍，同时 CacheMem 开始同步读。在命中判断阶段，各路的 tag 与 valid 并行比较、并叠加 `!wayLocked` 得到命中路；若命中，从对应路的数据体返回整行送往响应队列。若未命中，请求被送往 MSHR：若命中可合并条目则追加 Slot，否则入选 victim、清其 valid 并分配新条目。内存返回整行后写入 CacheMem，并通过重放把结果送回 CPU。向下只有内存读通道：读请求由 MSHR 独占发起，读数据由内存返回 MSHR，再由 MSHR 发起填充。

### 2.4 控制通路

`cpuReady` 表示流水寄存器本拍能否接收新取指。Stage2 为空，或者原请求能在本拍提交时，前端可以接收一笔。已接收的请求由 ICache 保存。Stage2 根据同步读结果和当前资源状态决定提交或冻结。读响应通过 `cpuResp` 返回，CPU 用请求 ID 区分不同取指。

### 2.5 关键设计决策与权衡

**其一，为什么 ICache 仍然保留非阻塞和 MSHR。** 即使没有写请求，取指未命中仍会造成流水线等待；同一 Cache 行内的连续取指具有很强空间局部性，合并进同一 MSHR 条目可以避免重复发内存读。更重要的是，非阻塞骨架和并发规则已经由 v2.1 DCache 验证和迭代过，直接复用比重新设计阻塞式 ICache 更符合本项目的架构延续性。

**其二，为什么删除 WBB 和 dirty。** ICache 的内容不会被 CPU 改写，被替换的行永远可以直接丢弃。只要旧行的 valid 被清除，新行填充时整行覆盖即可；不存在"脏行必须先写回才能腾出位置"的问题。因此 WBB 的 reserve/push/同址检查以及 MSHR 对 WBB 槽位的记录都没有存在意义。

**其三，为什么存储体从 2R2W 简化为 1R1W。** DCache 需要同时支持命中单字写 W1、victim 整行读 R2、流水线读 R1 和填充写 W2。ICache 只有流水线读 R1 与填充写 W2，每个 bank 每拍至多一次读、一次写，因此不需要四副本 + recency 的严格 2R2W 结构，单个 1R1W 逻辑 bank 即可。这同时降低面积并缩短关键路径。

**其四，为什么仍然按路 × 字分体。** 命中判断必须对同一组的所有路并行比较 tag，因此 tag/valid 按路分体；填充整行时同一路的多个字需要在同一拍写入，因此数据按"路 × 字"分体，每个字一个独立 bank。

**其五，为什么把资源判断集中在 Stage2。** 同步读要到下一拍才能确定取指是否命中。若接收前就要求有空 MSHR，已经缓存的指令行也会被挡住。ICache 只在 Stage2 查询 MSHR 和 Way Lock，保留两级流水。真正需要资源的 Miss 会占住 Stage2 等待，此时后续请求也无法越过它。

**其六，为什么 ICache 第一版不包含取消/冲刷。** 取消在途取指需要定义请求撤回边界、MSHR Entry 和 Slot 的取消规则、响应队列中已入队响应的丢弃规则以及乱序响应与重定向之间的对应关系，是一套独立于"只读裁剪"的新协议。为了先把只读 ICache 的核心架构和 RTL 做清楚，第一版明确不做，后续作为扩展项单独设计（见第 13 章）。

---

## 3. 参数与配置

### 3.1 主要参数

下表数值是当前**参考配置**，不是架构冻结值。唯一参数源是 `Config/param.cfg`；`scripts/gen_params.py` 校验约束并生成 C++ 的 `RefModel/v2.1/Common/GeneratedParams.hpp` 与 Spinal 的 `GeneratedParamConfig.scala`。`ICacheParams.hpp` 只导出生成值；`NUM_SETS`/`NUM_WAYS` 仍可由运行时 `cache::Geometry` 显式覆盖（仅模型实验用途）。修改 cfg 后重新生成，端口宽度、内部数组规模和派生宽度随之变化。

| 参数 | 参考值 | `Config/param.cfg` 配置项 | 含义 |
| --- | ---: | --- | --- |
| NUM_SETS | 32 | `[icache] num_sets` / `Geometry` | Cache 的组数 |
| BLOCK_SIZE | 64 字节 | `[common] block_size`（当前平台固定 64） | 每个 Cache 行的大小 |
| NUM_WAYS | 4 | `[icache] num_ways` / `Geometry` | 组相联的路数 |
| DATA_WIDTH | 32 位 | `[common] data_width`（当前平台固定 32） | 行内字宽（每条指令字宽） |
| FETCH_BYTES | 64 字节 | 由 `block_size` 派生 | CPU 单次取指请求/响应的整行大小 |
| ADDR_WIDTH | 32 位 | `[common] addr_width`（当前平台固定 32） | 物理地址宽度 |
| MSHR_ENTRIES | 4 | `[icache] mshr_entries` | 非共享对照：MSHR 条目数 |
| MSHR_MAX_PENDING | 4 | `[icache] mshr_max_pending` | 非共享对照：每条目最大 Slot 数 |
| MSHR_SHARED_SLOTS | 8 | `[icache] shared_slots` | 共享池方案 B：全局共享 Slot 池总数；Entry 指针池上限等于 Slot 总数，不设独立 Entry 容量参数 |
| MSHR_SHARED_FILL_SLOTS | 2 | `[icache] shared_fill_slots` | 共享池方案 B：全局共享 FillData 行缓冲槽位数 |
| RESP_QUEUE_DEPTH | 4 | `[icache] resp_queue_depth` | 响应队列深度 |
| ID_WIDTH | 5 | `[icache] id_width` | CPU 请求 ID 位宽（推导见 3.3） |
| NUM_BUS_OUTSTANDING | 16 | `[icache] num_bus_outstanding` | 总线支持的最大未完成事务数 |

ICache 不包含 `WBB_DATA_SLOTS` / `WBB_TRACK_ENTRIES` 参数，也不存在 WBB ID 派生宽度。

### 3.2 派生参数

所有派生宽度都由 3.1 的当前配置重新计算，下表给出参考配置下的数值。

| 参数 | 计算关系 | 参考值 |
| --- | --- | --- |
| byteWidthLog2 | log2(DATA_WIDTH ÷ 8) | 2 |
| indexWidth | log2(NUM_SETS) | 5 |
| offsetWidth | log2(BLOCK_SIZE) | 6 |
| tagWidth | ADDR_WIDTH − offsetWidth − indexWidth | 21 |
| wordsPerBlock | BLOCK_SIZE ÷ (DATA_WIDTH ÷ 8) | 16 |
| wordOffWidth | log2(wordsPerBlock) | 4 |
| wayWidth | log2(NUM_WAYS) | 2 |
| lineWidth | wordsPerBlock × DATA_WIDTH | 512 |
| mshrIdWidth | max(1, ceil(log2(MSHR_ENTRIES))) | 2 |
| sharedEntryIdWidth | max(1, ceil(log2(MSHR_SHARED_SLOTS))) | 3 |
| sharedSlotIndexWidth | max(1, ceil(log2(MSHR_SHARED_SLOTS))) | 3 |
| sharedFillSlotWidth | max(1, ceil(log2(MSHR_SHARED_FILL_SLOTS))) | 1 |
| busIdWidth | log2(NUM_BUS_OUTSTANDING) | 4 |
| pendingCntWidth | ceil(log2(MSHR_MAX_PENDING + 1)) | 3 |

### 3.3 参数约束

`scripts/gen_params.py` 在生成前校验以下约束；`ICacheParams.hpp` 保留静态断言作为生成结果的安全兜底；构造时可覆盖的 `Geometry` 在构造时检查。非法配置必须生成失败、编译失败或抛出异常，不能静默截断。

- 地址与几何：`BLOCK_SIZE` 是字宽字节数的整数倍且为 2 的幂；`NUM_SETS`、`NUM_WAYS` 为正 2 的幂；`tagWidth > 0`；`wordsPerBlock >= 2`；`FETCH_BYTES == BLOCK_SIZE`。
- 非共享对照 MSHR：`MSHR_ENTRIES`、`MSHR_MAX_PENDING` 为正 2 的幂；`mshrIdWidth <= busIdWidth`。
- 共享池方案 B：`MSHR_SHARED_SLOTS`、`MSHR_SHARED_FILL_SLOTS` 为正 2 的幂；`MSHR_SHARED_FILL_SLOTS <= MSHR_SHARED_SLOTS`；`sharedEntryIdWidth <= busIdWidth`。Entry 指针池大小直接等于 `MSHR_SHARED_SLOTS`，不设独立 Entry 容量参数；每个有效 Entry 至少占一个 Slot，因此始终有 `validEntries <= validSlots <= MSHR_SHARED_SLOTS`，只要存在空闲 Slot 就必然存在空闲 Entry 指针。
- 响应队列与总线：`RESP_QUEUE_DEPTH >= 1`；`NUM_BUS_OUTSTANDING` 为正 2 的幂。
- CPU 请求 ID：`ID_WIDTH` 在 `[1, 31]` 内，并满足 `2^ID_WIDTH >= max(MSHR_ENTRIES × MSHR_MAX_PENDING, MSHR_SHARED_SLOTS) + 1 + RESP_QUEUE_DEPTH`。该约束的前提是 CPU 在收到响应之前不复用同一个请求 ID。

参考配置下，非共享 MSHR 在途上界为 `4 × 4 + 1 + 4 = 21`，共享池在途上界为 `8 + 1 + 4 = 13`，参考 `ID_WIDTH = 5` 均可覆盖；若通过宏降低 `ID_WIDTH` 而不满足约束，编译期断言会报错。

### 3.4 参考配置说明

参考配置采用 32 组、4 路、64 字节块，故整个 Cache 容量为 32 × 4 × 64 = 8192 字节，共 8KB。每行 16 个 32 位字；tag 21 位，index 5 位，offset 6 位。CPU 请求地址按 64B 行对齐，因此 offset 低 6 位恒为 0；行内指令选择由 CPU 根据 PC 在返回行中的偏移完成。

`ID_WIDTH` 只影响"ID 空间是否够用"，Cache 内部对 CPU ID 只做透传（见 4.5）：内部条目位次、内存总线 ID、共享池 Slot 下标和 FillData 槽号都是独立空间，分别由各自参数按 3.2 派生，与 CPU ID 位宽无关。

修改参数时只编辑 `Config/param.cfg`，然后重新生成两种语言的参数文件：

```sh
python3 scripts/gen_params.py
python3 scripts/gen_params.py --check
make -C RefModel/v2.1 run-config-contract
```

`gen_params.py` 同时更新 C++ 的 `GeneratedParams.hpp` 和 Spinal 的 `GeneratedParamConfig.scala`；`run-config-contract` 检查生成文件与 cfg 一致，并运行默认参考配置的编译期/运行时契约测试。

---

## 4. 接口与协议

### 4.1 CPU 侧接口

向上有两条流：

| 方向 | 接口 | 载荷 |
| --- | --- | --- |
| 输入（从端） | `cpu` | `addr`、`id` |
| 输出（主端） | `cpuResp` | `rData`（整行 64B）、`id` |

请求流由 CPU 发起、ICache 接收；响应流由 ICache 发起、CPU 接收。请求载荷包含取指地址（字节地址、64B Cache 行对齐）和请求 ID。响应载荷包含完整 64B Cache 行（16 个 32 位字）和请求 ID。CPU 从返回行中按当前 PC 的块内偏移选择要执行的 32 位指令，ICache 不负责返回单个指令字。

与 DCache 相比，`cpu` 不再包含 `wrEn` 与 `wData`，顶层也不再提供 `cpuWriteResp`。

### 4.2 内存侧接口

向下只有一对读流：

| 方向 | 接口 | 载荷 |
| --- | --- | --- |
| 输出（主端） | `memReadReq` | `addr`、`id`（valid/ready） |
| 输入（从端） | `memReadResp` | `rData`（整行宽度）、`id`（valid/ready，ready 由 ICache 输出） |

内存地址是字节地址但要求**块对齐**，即低 `offsetWidth` 位恒为 0；读数据是整个 Cache 行的宽度（`wordsPerBlock × DATA_WIDTH`）。ICache 不产生 `memWriteReq`，也不接收 `memWriteResp`。

内存支持多个未完成读事务并可能乱序返回，所有响应都以读 ID 作为锚点回填。内存每拍最多返回一个读响应。`memReadResp` 必须遵循 valid/ready 协议（与 MSHR IP 契约一致）：

- 只有 `memReadResp_valid && memReadResp_ready` 同时为高，才算一次响应接受事件；
- `memReadResp_valid && !memReadResp_ready` 时，内存侧必须保持 `id` 和整行 `rData` 不变，直到 `ready=1`；
- 不支持零拍读响应：请求握手后，对应响应 `valid` 最早在下一个采样沿出现；
- 非共享基线每个 Entry 自带 `fillData`，`memReadResp_ready` 恒为 1；共享池方案 B 只有在存在空闲 FillData 槽时拉高 `ready`，否则反压内存侧。

### 4.3 地址语义与对齐

CPU 地址是字节地址，但要求按 64B Cache 行对齐（`addr[offsetWidth-1:0] == 0`）；内存地址是字节地址，且同样按 Cache 行块对齐。CPU 取指请求地址和内存读请求地址都是同一 Cache 行地址。之所以统一用字节地址表达，是为了与常见总线约定一致；本设计只服务 32 位指令，不支持字节级访问、半字取指或压缩指令（C 扩展）。CPU 取指地址始终行对齐，对齐约束由上层系统保证，Cache 不对非对齐地址定义行为。

本设计明确不支持 16 位压缩指令或半字对齐取指，也不预留返回半字选择、跨字取指或跨行拆分语义；返回的一整行由 CPU 自行按 PC 偏移取 32 位指令。

### 4.4 数据语义

每次 CPU 取指返回一个完整的 64B Cache 行（`lineWidth = wordsPerBlock × DATA_WIDTH = 512` 位）。填充（Fill）时以整行为单位写入所有字，因此要求内存读响应一次性返回整行数据。由于没有 CPU 写路径，Cache 行内容在被替换前保持不变，填充后不会因 CPU 访问而发生局部修改。CPU 在收到整行后按当前 PC 的块内偏移选择 32 位指令字。

### 4.5 ID 语义与位宽匹配

CPU 请求 ID 由外部提供，Cache 只做透传：命中时直接把请求 ID 放进响应，重放时使用当时记录在 Slot 中的响应 ID。内部 ID 位宽含义如下：非共享基线 MSHR 条目位次宽度为 `mshrIdWidth`，共享池方案 B 为 `sharedEntryIdWidth`，内存读接口上的 ID 位宽为 `busIdWidth`。向内存发请求时必须把条目位次**零扩展**到总线 ID 宽度；接收响应时取总线 ID 的低条目位宽去索引条目。高位非 0 的响应属于【待解决】的异常场景，本设计暂不处理。

这一位宽映射必须在文档与实现中保持一致，否则会出现索引错位。共享池方案 B 的 Slot 下标与 FillData 槽号只在 ICache 内部使用，不暴露到内存读 ID 上。

### 4.6 握手与反压

所有流均遵循标准 valid/ready 语义：发送方拉高 valid 并保持载荷稳定，直到接收方拉高 ready 且完成握手；一次握手后载荷才可改变。反压时，发送方的 valid 必须保持、载荷必须保持，不得撤回请求。响应队列和 MSHR 的重放/填充保持机制都遵循这一契约。内存读响应 `memReadResp` 的反压由 ICache 的 `memReadResp_ready` 提供：`valid && !ready` 期间内存侧保持整行数据和 ID，MSHR 不进入 FILL、不减少未返回计数。

正常运行时，每笔取指有三个不同的事件。

| 事件 | 上升沿采样条件 | 本沿完成的动作 |
| --- | --- | --- |
| 接收 Accept | `cpu.valid && cpuReady` | 保存行地址和 ID，发起 R1 同步读。CPU 可以换下一笔请求 |
| 提交 Commit | `s2Valid && !s2Stuck` | 命中响应入队、合并到已有条目、分配新条目三者恰有一项生效 |
| 完成 Complete | `cpuResp.valid && cpuResp.ready` | CPU 取走整行数据和对应 ID，此后可以复用该 ID |

握手时不预留 Entry、Slot 或响应队列位置，也不保证下一拍一定能提交。发生冻结时，CPU 不需要重发已握手的请求。`memReadResp_ready` 只控制内存读响应的接收，独立于 CPU 请求握手。

---

## 5. 地址映射与 CacheMem 组织

### 5.1 地址分解

对于 CPU 请求地址，自高到低划分为 tag、index、offset 三段：tag 用于与各路的 tag 比较以判断命中；index 用于选择组（set）；offset 表示 Cache 行内的字节偏移。由于 CPU 请求按 64B Cache 行对齐，低 `offsetWidth` 位恒为 0，ICache 只使用 tag 与 index 查找 Cache 行；行内第几个字由 CPU 在收到整行后按 PC 偏移自行选择，不属于 ICache 请求字段。内存请求地址直接使用该 Cache 行地址。

```text
 31                21 20        6 5                 0
+--------------------+-----------+-------------------+
|        tag         |   index   |  offset = 0       |
+--------------------+-----------+-------------------+
        21 位            5 位            6 位

   CPU 请求地址 = 内存请求地址 = Cache 行对齐地址
```

由 tag、index 可以还原块对齐地址，用于 MSHR 向内存发起读请求：

```text
blockAddr = { tag, index, {offsetWidth{1'b0}} }
```

### 5.2 存储体划分及原因

有效位（valid）与 tag 按**路**分体：每一路各有自己的 valid/tag 存储体，体内按 set 索引。这样在命中判断时，同一个 set 的所有路可以并行读出各自的 tag 与 valid 并同时比较，得到 wayHits 向量，进而得到命中与否以及命中路。数据体则按**路 × 字**分体：每一路的每一个字各占一个独立存储体，体内按 set 索引。

```text
   valid / tag：按路分体                 data：按 路 × 字 分体

      way0        way1                           word0    word1   word2  ...
    +--------+  +--------+                  way0 +------+ +------+ +------+
    | set0   |  | set0   |                       |bank00| |bank01| |bank02|
    | set1   |  | set1   |                  way1 +------+ +------+ +------+
    | set2   |  | set2   |                  way2 +------+ +------+ +------+
    |  ...   |  |  ...   |                  way3 +------+ +------+ +------+
    +--------+  +--------+                        （每个 bank 深度 = NUM_SETS）
```

如此划分的直接收益是：命中比较可以并行；填充整行时，由于每一路的每个字都有独立存储体，可以在一拍内把整行 16 个字同时写入。ICache 没有 dirty 位，valid 直接按 set × way 寄存器或小存储体实现。

### 5.3 读端口 R1（流水线整行读）

这是 ICache 唯一的 CacheMem 读通道，用于命中判断。它按 index 读出同一组所有路的 tag、valid，并并行读出每一路整行的全部字数据（该 way 下所有 word bank）。每个 CPU 请求都需要它，属于关键路径。

为确保同步读的一拍延迟与元数据对齐，R1 在发起拍的时钟沿采样 index，下一拍输出：

- 各路的 tag；
- 各路的 valid（与读地址对齐打拍）；
- 各路的整行 data（该 way 下 `wordsPerBlock` 个字全部输出，按路输出）；
- 不再需要在 ICache 内按 wordOff 做字选择：CPU 请求已按 Cache 行对齐，返回整行后由 CPU 按 PC 偏移选择指令字。

`R1.en` 在正常接收新请求或 Stage2 冻结刷新时为高；冻结期间地址保持为当前 Stage2 请求的 index，使同步读持续重采。

### 5.4 写端口 W2（填充整行写）与 CLR

ICache 只有一类数据写：**填充写 W2**。当 MSHR 从内存取回整行、准备写入 Cache 时使用。它携带组号 `index`、路号 `way`、tag 和整行数据 `line`，在同一个时钟沿：

- 写入该路对应 set 的 tag；
- 把该 set × way 的 valid 置 1；
- 把该路下所有字 bank 的对应 set 写入整行数据。

W2 不携带 dirty 字段；填充后的行永远被视为干净且有效。

**替换清零 CLR**：当某行被选作 victim 并分配 MSHR 条目时，用它清除该 set × way 的 valid。CLR 只写 valid，不写 tag 和数据；被清无效的 tag/data 不参与命中，后续填充会整行覆写。CLR 走独立的 valid 写通路，不占用字 bank 的写端口。

与 DCache 相比，没有命中单字写 W1，也没有 victim 整行读 R2。

### 5.5 端口访问规则与仲裁

ICache 的存储体模型为"每个 bank 一个读口 + 一个写口（1R1W）"：

- R1 读：按 `index` 读同一组所有路的 tag/valid，并并行读每一路全部字 bank（整行）；
- W2 写：按 `index` 写某一路的 tag、valid 和全部字 bank；
- CLR 写 valid：与字 bank 的读写互不相干。

同一拍内，R1 每个 bank 最多读一次，W2 每个 bank 最多写一次，因此正常情况下不存在同类型端口冲突，无需同 bank 仲裁。

需要明确**同拍同址读写**的语义：当 W2 填充正在写某 set × way 的整行，而同拍 R1 恰好也在读同一个 set × way 的 word banks（同一地址）时，不同 RAM 实现可能返回旧值或新值。ICache 不依赖这一拍的读出值保证正确性，因为：

- 正在填充的路在其 MSHR 条目整个生命周期内都处于 Way Lock 下，命中判断因 `!wayLocked` 排除该路；
- 该拍的 R1 结果即使被 Stage2 看到，也不会被当作命中该锁定路；
- 填充完成后条目仍保持有效并锁定该路直到重放结束，后续新的取指请求在锁释放前同样不会命中该路；
- 锁释放后至少已经过填充沿，后续读一定能看到新写入的 tag/valid/data。

因此 1R1W bank 的同拍同址读写不需要额外的旁路或仲裁逻辑，只需在实现层（以及后续连接说明/验证中）明确其行为并确保不依赖未定义值。

关于 valid 的并发更新：W2 置位与 CLR 清零可能同拍发生在不同 set × way 上是合法的；同一 set × way 同拍既填充又淘汰在本设计的 Way Lock 规则下不会发生（被锁定的路不会被选作 victim）。

### 5.6 复位与初始化

复位时，所有 valid 清零，替换策略状态复位（见第 9 章），MSHR 状态机回到空闲，响应队列清空，Stage2 流水有效位与相关寄存器清零。tag 与数据存储体可以不依赖复位值：只要 valid 为 0，这些存储体的旧内容在命中判断中不被视为有效行，直到被 W2 整行写入后才参与命中。

---

## 6. CPU 请求流水线

### 6.1 流水线阶段划分

**Stage1** 接收对齐的取指地址和 ID，发起同步读取。**Stage2** 对已保存的请求检查命中、合并和分配条件。两级之间只有一个请求寄存器，其沿前有效位记为 `s2Valid`。

### 6.2 Stage1 接收与读取

请求握手时保存 tag、index 和 ID。Stage1 不查询 MSHR，不检查新请求的可替换路、响应队列或 FillData 余量。两种 MSHR 组织使用相同的前端。

```text
accept   = cpu.valid && cpuReady
r1Enable = accept || s2Stuck
r1Index  = s2Stuck ? s2Index : cpuIndex
```

冻结时，R1 只刷新当前 Stage2 的组。若旧请求本拍提交且同时接收下一笔请求，R1 采样新地址。当拍既无接收又无冻结时，R1 不发起读取。

### 6.3 Stage2：命中判断与执行

Stage2 将锁存的 tag 与各路读出的 tag 并行比较，且要求该路 valid 有效、**且该路未被 Way Lock 锁定**，得到 wayHits。只要任一路命中即为命中，并按 way 下标最低的命中路给出 hitWay（正常情况下同 set 同 tag 至多存在一个有效行）。

> **命中判断的基础规则：** 某路的命中条件为该路 valid 有效、tag 匹配、且 `!wayLocked(该 set, 该路)`。`wayLocked` 参与命中判断，是为了让正在被淘汰或正在被 MSHR 填充/重放的路对命中判断不可见（其副作用见 9.4 与第 13 章）。

Stage2 对锁存地址并行检查各路命中、MSHR 匹配和资源状态。响应队列有空间时，按下列规则选择动作。

- **Cache 命中**：从命中路数据体读出完整 64B Cache 行，推入读响应队列，并按请求 ID 返回；
- **Cache 未命中且 MSHR 命中且可合并**：把请求并入对应条目的一个空 Slot；
- **Cache 未命中且匹配条目缺少 Slot**。Stage2 保持请求，直到有空 Slot 可以合并，或原条目释放后重新命中 Cache。
- **Cache 未命中且 MSHR 未命中**：若 MSHR 有空条目且有可用 victim way，则在同一拍选出 victim，原子地清 victim valid、设置 Way Lock、分配 MSHR 条目；资源不足则冻结。

与 DCache 相比，Stage2 没有命中写、写后读旁路、dirty victim 判断和 WBB 预留/push。

### 6.4 命中取指流程与时序

未冻结时，接收沿发起 R1 读取，下一拍选出命中的路，将完整 64B 行和 ID 推入响应队列。两拍描述的是接收与提交。CPU 实际完成取指还要等待响应队列输出和下游握手。

### 6.5 命中路径与 MSHR 重放的优先级

命中的请求优先于 MSHR 的重放请求。当命中请求在本拍产生响应时，会反压（暂停）MSHR 的重放，从而保证同一条读响应队列在同一周期最多只被推入一条响应。Replay 的 `ready` 因此与 `!hitRead` 相与；被压住的重放请求由 MSHR 的保持寄存器保持其载荷，直到后续周期完成握手。

由于 ICache 只有一条读响应队列，这种优先级在每一拍都可能发生。持续命中导致的潜在重放饥饿与 DCache 相同，当前暂不引入额外机制，记录在 13 章。

### 6.6 Stage2 冻结（Stall）

当前请求无法提交时，Stage2 进入冻结，条件见 §10.2。

- 保持 `s2Valid`、tag、index 和 ID，`cpuReady=0`。CPU 若已给出下一笔取指，要保持它直到新握手发生。
- 原请求本拍不触发分配、合并、淘汰清零、命中入队或 `onHit`。R1 保持读使能，按原 index 刷新 tag、valid 和整行数据。
- MSHR 的发送、内存响应接收、W2 填充、`onFill`、重放以及 CPU 响应出队各自继续。已有请求可以借此释放资源。

解除冻结时，用最新的 R1 读结果、锁状态和 MSHR 状态判断当前请求。只提交一次，同沿允许接收新请求。

---

## 7. MSHR

### 7.1 作用

MSHR 是未命中处理的枢纽。它把一条 Cache 行上的未完成取指集中管理：登记未命中、合并同行的后续取指、向内存发起整行读、等数据返回后填入 Cache，最后按原始顺序把每个取指请求的结果重放给 CPU。由于同一行只发一次内存读，MSHR 既省带宽又提高了并行度。

ICache 的 MSHR 是 v2.1 DCache MSHR 的只读裁剪版本：保留 Entry/Slot 组织、四状态机、发送保持、填充保持、重放保持、条目级轮询和 Way Lock；删除所有写相关的 Slot 属性、写数据合并和 WBB 槽位信息。

本章 7.2–7.12 首先描述**非共享基线**的固定 Entry/Slot 与每 Entry `fillData` 组织，该组织在 C++ 模型中保留用于对比；**共享池方案 B** 的 Entry 指针表、全局共享 Slot 池和全局共享 FillData 池见 7.13。

### 7.2 Entry 与 Slot 结构

以下为非共享基线的结构；共享池方案 B 的 Entry/Slot/FillData 结构见 7.13。

MSHR 由若干 Entry 组成，每个 Entry 对应一条正在处理的 Cache 行；Entry 内又由若干 Slot 组成，每个 Slot 对应一个待处理的 CPU 取指请求。

Entry 的主要字段如下：

| 字段 | 含义 |
| --- | --- |
| valid | 该条目是否有效 |
| tag / index | 该行在 Cache 中的标识（命中判断/填充用） |
| entryWay（allocWay） | 为该行分配的 Cache 路 |
| fillData | 从内存返回的原始整行数据 |
| state | 条目状态：IDLE / SEND / MISS_WAIT / FILL |
| fillDone | 条目是否已经完成一次填充写入 Cache |
| replayCnt | 已握手进入响应队列的 Slot 数，也是下一笔待重放请求的位置 |
| validCnt | 该 Entry 从分配到当前累计接收的 Slot 数，包含已重放但尚未释放的 Slot |

Entry 不再包含 `hasWriteSlot`、`wbSlotIdx` 等字段。

Slot 的主要字段如下：

| 字段 | 含义 |
| --- | --- |
| valid | 该槽位是否有效 |
| respId | 返回给 CPU 时使用的请求 ID |

Slot 不再包含 `isWrite`、`wData` 和 `wordOff`：每个 Slot 都是一次整行取指请求，响应返回完整 64B Cache 行。多个 MSHR 条目可以指向不同的行并行处理，从而提高内存级并行度；同一行上的多个取指 Slot 共享一次内存读。

### 7.3 状态机

每个 Entry 维护一个独立状态机，在四个状态间迁移：IDLE（空闲，等待分配）、SEND（已分配，正尝试把读请求送上总线）、MISS_WAIT（读请求已被总线接受，等待内存响应）、FILL（内存数据已到，正在填充与重放）。迁移关系为：

- IDLE 在被分配时转入 SEND；
- SEND 在"本条目的读请求被总线接受（握手成功）"时转入 MISS_WAIT；
- MISS_WAIT 在对应内存读响应握手时转入 FILL；
- FILL 在尾 Slot 重放握手且同一沿没有向本条目追加新 Slot 时回到 IDLE，统一释放条目和所占资源。

```text
          分配条目              总线接受              内存响应
  IDLE ------------> SEND ----------------> MISS_WAIT --------> FILL
    ^                                                            |
    |                尾 Slot 重放且无同行追加                 |
    +------------------------------------------------------------+
```

分配与发送相互独立。总线繁忙时，已分配的条目可以停留在 SEND。只要当前条目仍然有效，后续同行取指就可以使用已有的整行读事务。

### 7.4 命中判定

Stage2 用锁存的 tag 和 index 查询有效 Entry。同一行至多匹配一个条目。ICache 只读，同一条目的各笔取指使用完全相同的 64B 数据，因此 SEND、MISS_WAIT 和 FILL（含 Replay）均允许合并。IDLE 不参与匹配。

`mergeable` 表示匹配条目的状态允许追加，`slotFree` 表示沿前有可用的请求 Slot。两者同时满足且 Stage2 能提交时，记录本笔取指的 CPU ID。固定槽看本条目的剩余容量，共享池看全局 Slot 池。若响应队列已满，仍按 §10.2 等待。

取指在内存响应握手前合并，随原条目等待数据。响应握手后合并，直接复用原始行。两种情况都不再发起内存读。

### 7.5 合并与分配规则

| 情形 | 条件 | 行为 |
| --- | --- | --- |
| 命中且可合并 | 命中有效条目且有空 Slot，包括填充和重放期间 | 按到达顺序追加到末尾 |
| 命中但无法追加 | 所需请求 Slot 已满 | Stage2 冻结并逐拍重查 |
| 未命中且资源可用 | 未命中 MSHR，且有空条目、有可用 way | 分配新条目 |
| 未命中且资源不足 | 未命中 MSHR，但无空条目或无可用 way | Stage2 冻结并逐拍重查 |

上表针对 Cache Miss，且响应队列有空间。每拍至多一笔 Stage2 请求提交，alloc 和 merge 互斥。分配与合并均只用沿前已有的空闲资源。新分配的首个 Slot 保存该请求的 ID。

### 7.6 Slot 排序

同一条目中的取指按接收顺序重放。固定槽基线从低下标向高下标追加，共享池按链表顺序追加。共享 Slot 的物理下标不代表请求先后。

### 7.7 向内存发起读请求

新条目在 Stage2 被分配后进入 SEND 状态，并尝试把整行读请求送上内存读通道。由于总线可能繁忙，发送与分配解耦：

- 多个处于 SEND 的条目可能同时想发送，需要一个**发送仲裁器**。本设计采用简单的**低位下标优先**（优先级编码），MSHR 规模小时可接受；若后续扩展 MSHR 条数，可改为轮询。
- 被选中的请求一旦驱动到总线上，**其结果必须锁存到被总线接受为止**（不可抢占）：保持寄存器锁存当前被选中的条目索引，直到握手完成，避免总线未就绪时因仲裁重选而改变载荷。
- 条目"属于本条目且握手成功"是转入 MISS_WAIT 的唯一条件；由于多个 SEND 条目可能同拍存在，该条件必须带"本条目即被选中者"的限定，否则会出现"未被选中的条目误以为已发送"而丢失请求。
- 若内存持续无法接收请求，条目保持 SEND。Stage2 仍可提交命中和合法合并。只有当前请求缺少所需资源时才会冻结。
- 内存读请求的地址为该行的块对齐地址，ID 取该条目的位次并零扩展到总线 ID 宽度。

### 7.8 内存响应与填充

内存读响应遵循 §4.2 的 valid/ready 握手：只有 `memReadResp_valid && memReadResp_ready` 才把整行原始数据接收进来，并按读 ID 的低位索引回对应条目；`valid && !ready` 时 MSHR 不进入 FILL、不改变 Entry 状态，内存侧保持 ID 和整行数据不变。

非共享基线每个 Entry 自带一份 `fillData`，因此 `memReadResp_ready` 恒为 1，收到响应后直接把整行数据存入该 Entry 的 `fillData`，条目由 MISS_WAIT 转入 FILL，并清零 `fillDone` 与 `replayCnt`。共享池方案 B 的响应握手与共享 FillData 分配见 7.13。

每拍最多接收一笔内存读响应。已有 FILL 条目追加取指不会产生新的填充请求。每个条目在其生命周期内只完成一次 W2。

补充接口约定：MSHR 的 `fill.en` 承担 valid 语义，`fillReady` 承担 ready 语义；只有二者同时有效才接受填充。`fill.en && !fillReady` 时必须保持 en 以及 tag/index/way/整行数据，直到握手，新候选不得替换挂起填充。当前顶层可以把 `fillReady` 常量置 1，使填充每拍直接写入 CacheMem；接口保留 ready 是为了保持模块边界清晰和后续扩展能力。

每拍一个响应不排除反压下存在积压；若仍接受后续响应，必须保留各自填充义务，不能丢失、重复或提前重放。由于 ICache 没有写 Slot，**不存在 mergedData 覆盖规则**：填充数据就是内存返回的 `fillData` 原样；`fill` 中也不需要 `dirty` 字段。

### 7.9 Replay

Replay 在 FILL 状态中进行。W2 握手的下一拍起，该条目才有重放资格。每次 Replay 握手将一笔取指的整行数据和 ID 送入响应队列。此处的握手发生在队列入口，CPU 取走响应可以更晚。

对每个 Slot，返回的读数据直接取完整 `fillData` 整行（全部 `wordsPerBlock` 个字），**不读 Cache**。ICache 中同一 MSHR 条目的所有 Slot 都是整行取指读请求，且 Cache 行在填充后内容不会再被 CPU 修改，因此不存在 DCache 中"read Slot 看到后续写 Slot 数据穿越"的问题，也不需要"fillData + 先前同字写"的 Slot 内部旁路。

| 新取指在 Stage2 提交合并时 | 对当前操作的影响 |
| --- | --- |
| 已进入 FILL，W2 等待或本拍握手 | 追加 ID。填充地址、路号和数据保持不变 |
| W2 已完成 | 保持 `fillDone=1`，追加的 Slot 等待重放，无需重写 Cache |
| Replay 正被反压 | 保持当前 Slot 的 ID、数据和重放位置，新请求排在末尾 |
| 尾 Slot 正在握手 | 旧请求正常入队，Entry 保留，稍后重放新请求 |

重放载荷为 `rData = fillData`（完整 64B 整行）与 `id = slot.respId`，不再包含 `isWrite`，也不再做 `fillWord(slot.wordOff)` 字选择。

### 7.10 多 Entry Replay 轮询

多个条目已完成 W2 且存在待重放的 Slot 时，Entry 之间按轮询仲裁，每次重放握手后移动指针。固定槽按下标顺序、共享池按链表顺序重放同一 Entry 内的请求。命中响应仍优先入队。若当前重放被反压，保持已选 Entry、Slot 和载荷。

与 DCache 相同，MSHR 需要为 fill 与 replay 分别提供背压保持寄存器，保证在 `valid && !ready` 时载荷不变，且新到达的候选不能抢占已经呈现的未握手请求。

### 7.11 条目释放

对每个 Entry 分别判断释放。`append` 表示 Stage2 在本沿向**这个 Entry** 提交了一笔合并。`replayFire` 表示本沿重放的也是这个 Entry。以沿前计数为起点：

```text
validCntNext  = validCnt  + append
replayCntNext = replayCnt + replayFire
release       = replayFire && (replayCntNext == validCntNext)
```

若旧尾 Slot 重放与同行追加同沿发生，两个计数同时加一，仍剩一笔请求。保留 Entry、已有 Slot、行数据和 Way Lock。轮询指针正常推进，新请求从下一拍起参与重放仲裁。向另一条目追加不影响本条目的释放。

若只有 Stage1 接收同行取指，尚未形成 Stage2 合并，旧尾重放后照常释放。下一拍新取指在 Stage2 重新判断，已解锁的行可以直接命中。

释放沿清除条目及其全部 Slot，状态回到 IDLE，两个计数和 `fillDone` 归零。共享池同时归还 FillData。资源从下一拍起可用。沿前无空 Slot 时，即使本拍重放尾 Slot，也不得借用刚归还的槽。

### 7.12 与命中路径的关系

Stage2 同时查看 Cache 和 MSHR。条目存活期间，该路的 Way Lock 屏蔽 Cache 命中。即使 W2 已写入新 tag、valid 和数据，取指仍须等待旧条目重放结束后才能直接命中该路。

- 有空 Slot 且能提交时，命中 SEND、MISS_WAIT 或 FILL 的取指均追加到末尾。Way Lock 保持到条目真正释放。
- 缺少 Slot 时冻结。如果其他条目归还了共享 Slot，可在后续拍合并。若目标条目已释放，则按刷新后的 R1 结果判断命中。
- MSHR 已满时，不需要 Slot 或新 Entry 的 Cache 命中仍可提交。若当前 Stage2 请求因缺资源而冻结，后续请求必须等待。

### 7.13 共享池方案 B：Entry 指针 + 共享 Slot 池 + 共享 FillData 池

方案 B 不再为 Entry 设独立容量参数，Entry 只是行级句柄/指针，其最大数量等于共享 Slot 总数；大块的 Slot 数组和 64B `fillData` 从 Entry 内移出，改为两个全局共享池。下面为参考配置，参数可由 `ICacheParams.hpp` 配置：

```text
MSHR_SHARED_SLOTS       = 8   // 全局共享 Slot 池（参考值）
MSHR_SHARED_ENTRY_COUNT = 8   // Entry 指针池上限 = Slot 总数，无独立容量参数
MSHR_SHARED_FILL_SLOTS  = 2   // 全局共享 FillData 行缓冲池（参考值）
```

Entry、Slot、FillData 的结构如下：

| 结构 | 字段 | 含义 |
| --- | --- | --- |
| Entry | valid / tag / index / allocWay | 行级标识和分配的 Cache 路 |
| Entry | state / fillDone | SEND / MISS_WAIT / FILL 状态及填充完成 |
| Entry | headSlot / tailSlot | 本 Entry 持有的 Slot 链表头尾 |
| Entry | replayCnt / validCnt | 已重放位置和当前链表长度 |
| Entry | fillSlot | 收到 memReadResp 握手后分配到的 FillData 槽号；响应前为 -1 |
| Slot | valid / respID / next | 共享池槽位；只保存 CPU 响应 ID 和链表后继 |
| FillData | valid / owner / line | 共享行缓冲；有效位、所属 Entry、完整 64B 行 |

关键规则：

1. **Entry 指针池与共享 Slot 池**：Entry 只是行级元数据/指针，Entry 指针池大小等于 Slot 总数（8），每个有效 Entry 至少占 1 个 Slot，因此最大有效 Entry 数为 8、最大 Slot 数为 8，不设独立的 Entry 容量限制；共享 Slot 池按最低空闲下标分配，同一 Entry 用链表按到达顺序串联其 Slot，一个 Entry 最多可使用全部 8 个 Slot。Entry 释放时沿链表归还全部 Slot。
2. **分配与合并**。每个有效 Entry 至少占一个 Slot，Entry 指针池大小等于 Slot 总数。因此有空闲全局 Slot 就有空闲 Entry。命中已有条目时只追加一个 Slot，不分配新 Entry 或 FillData。即使两个 FillData 都忙，仍能向 FILL 条目追加同行取指。
3. **发送不占 FillData**：SEND 状态发内存读请求时不分配 FillData；最多 8 个 Entry 可以各自发出一笔内存读，最多形成 8 笔在途读事务，ID 为 Entry 下标零扩展到总线 ID 宽度。
4. **响应握手才分配 FillData**：`memReadResp_ready` 仅在共享 FillData 池存在空闲槽时为高。`memReadResp_valid && memReadResp_ready` 时按 ID 找到处于 MISS_WAIT 的 Entry，分配一个空闲 FillData 槽，写入整行数据并设置 `entry.fillSlot`，Entry 进入 FILL；随后 W2 填充和 replay 都从该 FillData 槽读取整行。
5. **响应反压**：两个 FillData 槽都被 FILL/replay 占用时，`memReadResp_ready = 0`；内存侧保持 `valid/id/line` 不变，Entry 保持 MISS_WAIT，不进入 FILL、不错误地消耗响应。等某个 FillData 槽随 Entry 释放而归还后，`ready` 恢复，再接收被压住的响应。
6. **FillData 生命周期**。响应握手时建立 Entry 与 FillData 的绑定。W2 完成后保持绑定，直到满足 §7.11 的释放条件。旧尾重放同拍追加时不得提前归还或重新分配数据槽。
7. **不增加响应缓冲**：方案 B 不在 ICache 内增加 512b 的 memResp 暂存槽；面积收益来自 FillData 从 4 份降到 2 份，反压由 `memReadResp_ready` 直接传回内存侧。

方案 B 下内存响应反压的时序示意：

```text
Entry A/B/C 分别发出读请求（不占 FillData）
memReadResp A 握手 -> 写入 FillData0，A 进入 FILL
memReadResp B 握手 -> 写入 FillData1，B 进入 FILL
memReadResp C valid，但两个 FillData 都占用 -> memReadResp_ready=0，C 保持等待
A 尾 Slot 重放握手且没有同行追加，沿后归还 FillData0，下一拍 ready 恢复
memReadResp C 握手 -> 写入 FillData0，C 进入 FILL
```

方案 B 与非共享基线的对比：

| 项目 | 非共享基线 | 共享池方案 B |
| --- | --- | --- |
| MSHR Entry | 4 | 最多 8（=Slot 总数，Entry 指针池） |
| Slot 总容量 | 4 × 4 = 16 | 全局 8 |
| 单 Entry 最大 Slot 数 | 4 | 最多 8（受全局池限制） |
| FillData 存储 | 4 × 512 bit | 2 × 512 bit |
| 在途内存读 | 最多 4 | 最多 8 |
| memReadResp_ready | 恒 1 | 有空闲 FillData 时为 1 |
| 响应暂存缓冲 | 不需要 | 不需要（用 ready 反压） |
| 主要收益 | 简单、每 Entry 独立 | 省 2 份 FillData 数据存储；Slot/FillData 容量可独立参数化扩展 |
| 主要代价 | FillData 面积大 | 增加 Slot 链表、FillData 指针分配和 memResp 反压逻辑 |

方案 B 的共享 Slot 池主要提供容量组织和扩展性，Slot 本身只有少量位宽，面积收益主要来自 FillData 池；FillData 槽减少后，高并发未命中场景可能出现响应反压等待，因此需要验证该反压路径和 Entry 释放顺序。

---

## 8. Response Queue

### 8.1 必要性

CPU 响应有两个来源：命中路径（Stage2 产生）与 MSHR 重放路径。若让它们直连顶层响应端口，当 CPU 因自身原因暂时无法接收响应时，响应就会丢失；同时两个来源直接对接也会造成多驱动冲突。因此需要响应队列：先把响应压入队列，再由队列按流式协议交给 CPU。

### 8.2 结构

ICache 只有一条读响应队列（因为不存在写响应）。其深度可参数化，当前取 `RESP_QUEUE_DEPTH = 4`。队列是一个先进先出缓冲，**每拍只有一个写口**：命中响应与重放响应都向其推入，队首向 CPU 弹出。每个队列项保存完整 64B Cache 行与请求 ID。

```text
   命中响应 --+
              +--> push --> [ 读响应 FIFO ] --pop--> cpuResp
   重放响应 --+                    |
                                   +--> 满 --> 阻止有效的 Stage2 请求提交
```

### 8.3 规则

读响应队列只有一个入队口。队列在沿前已满时，有效的 Stage2 请求冻结。即使该沿 CPU 取走一笔，空位也从下一拍起可用。若 Stage2 为空，仍可接收并保存一笔取指。

队列有空间时，已提交的命中响应优先入队。只有本拍没有命中入队时才接受 Replay。被反压的 Replay 保持 ID 和整行数据，直到握手。

---

## 9. 替换策略

### 9.1 接口抽象

替换策略被抽象为一个可插拔模块：`allocWay` 根据组号与当前 Way Lock 状态选出候选替换路；`onHit` 和 `onFill` 分别在命中、填充时更新策略状态。Cache 顶层通过工厂在编译期注入具体策略，从而在不改动主体逻辑的前提下切换算法。策略内部通常为每个组维护独立的状态（如顺序队列、PLRU 树位等）。

与 DCache 相比，ICache 不需要 `allocWayMatches` 属性并行查询和 `dirtyValid` 输入，因为不存在"脏 victim"判定；victim 路直接由空路优先规则和 `allocWay` 给出。

### 9.2 候选策略

v2.1 的 ICache 默认使用 **Tree-PLRU**，也支持显式选择 FIFO 或 LRU。C++ 顶层通过模板选择策略，gem5 通过 `--icache-policy` 指定该侧的策略。固定资源和共享资源配置使用相同的默认值。随机策略留待后续补充。

- **FIFO**：每 set 一个 way 顺序队列，填充时把该路移到队尾；命中不改变顺序。
- **LRU**：同上，但命中也会把该路移到队尾（队首即最久未使用）。
- **PLRU（tree-PLRU）**：每 set 一棵完全二叉树，内部节点共 `NUM_WAYS − 1` 位（堆式编号 1..NUM_WAYS−1，叶子编号 NUM_WAYS+way）。`bit(node)=0` 优先左子树、`1` 优先右子树；访问某路时把它到根路径上的每一位都置为指向"远离该路"的一侧。复位时全部为 0，因此初始偏好序为 0,1,…,NUM_WAYS−1，与 FIFO/LRU 一致。

### 9.3 onHit / onFill 契约

- **onHit**：在 Stage2 命中判定成立并提交的那一拍（命中读提交）触发，参数为 `s2Index`（命中的组）与 `hitWay`（命中的路），语义为"该路刚被访问"。
- **onFill**：在填充写 Cache 的那一拍触发，参数为 MSHR 的填充 `index` 与 `way`，语义为"该路刚被填充"；当前顶层在 `mshr.fill.en && fillReady` 时触发。

以上是主数据通路与策略之间的接口契约；策略内部的具体实现细节可后续补充。

### 9.4 victim 选择与 Way Lock

选择 victim 时，首先优先使用该组中"尚无效（空）且未被锁定"的路；若有多个这样的路，必须选择 **way 下标最低**的一路，此时不按替换策略的偏好顺序选择。例如 way0 已锁定、way1 与 way3 均无效且未锁定时，应选择 way1。若无这样的路，才交由替换策略给出候选。若所有路都被锁，则该请求不可分配新条目。

**候选的产生方式（必须满足）：** 策略必须在**自身的偏好顺序**中**先剔除本拍被 Way Lock 锁定的路**，再取剩余顺序中最靠前的一路——即"最该被替换且当前可用"的那一路。实现不得退化为"从策略候选开始按 way 编号向后扫描"：后者会丢掉策略的年龄/树偏好语义，使 FIFO/LRU 在最老路被锁时可能淘汰一条比它新得多的行。例如 FIFO 顺序为 `[2,0,3,1]` 且 way2 被锁时，候选必须是 way0（次老），而不是按编号相邻的 way3。PLRU 同理：在树偏好序中剔除锁定叶子，若首选子树已无未锁叶子则回退到同父的另一支，再逐层向上回退。

Stage2 用寄存的组号 `s2Index` 读取当前组的锁向量 `wayLocked`，并计算下列组合量。

```text
curValid[w] = 当前该组第 w 路 valid（组合查询，不是流水快照）
emptyVec[w] = !curValid[w] && !wayLocked[w]
hasEmpty    = emptyVec.orR
emptyWay    = priorityLowest(emptyVec)
policyWay   = policy.allocWay(s2Index, wayLocked)
hasRot      = !wayLocked.andR
hasVictim   = hasEmpty || hasRot
victimWay   = Mux(hasEmpty, emptyWay, policyWay)
```

ICache 没有 `evictDirty`、`policyDirty` 和 WBB 预留。只要 `hasVictim` 成立且 MSHR 有空条目，新条目就可以分配；victim 的 valid 在分配的同一时钟沿被清除，随后由未来填充覆盖其 tag 和数据。

victim 的 tag 地址对 ICache 不再用于写回；分配 MSHR 条目只需要新请求的 tag/index 和 victimWay。无效路上的历史 tag/data 不参与任何写回动作。

**Way Lock 与条目同步释放。** 从分配沿起锁定 `allocWay`。填充写入后，该路即使 valid 已置位也不能命中或被选作 victim。旧尾 Slot 重放与合并同拍时必须保持锁。只有 §7.11 的 `release` 成立才清锁，防止提前命中或错清后续条目的锁。

```text
   MSHR 分配条目  ──置位──►  WayLock[set][way] = 1
         │
         │（SEND / MISS_WAIT / FILL 全程保持锁定）
         ▼
   条目释放（尾 Slot 握手且无同行追加）──清除──► WayLock[set][way] = 0
```

只要锁还在，后续同行取指就由 MSHR 处理。冻结期间每拍重新读取同一组，解锁后再按当前 tag、valid 和数据判断命中。

### 9.5 复位值

替换策略的状态在复位时应有确定初值：FIFO/LRU 的顺序队列初始化为 `0, 1, …, NUM_WAYS−1`；PLRU 的全部树位置 0（初始偏好序同样是 `0..NUM_WAYS−1`）。随机策略的复位值在实现时另行规定。

---

## 10. 反压、Stall 与仲裁

### 10.1 cpuReady 的精确条件

复位释放后，`commit` 对应 Stage2 的原请求，`accept` 对应前端的新请求。

```text
commit      = s2Valid && !s2Stuck
cpuReady    = !s2Valid || commit       // 等价于 !s2Stuck
accept      = cpu.valid && cpuReady
s2ValidNext = (s2Valid && !commit) || accept
```

| 沿前 Stage2 | cpuReady | 本沿动作 |
| --- | --- | --- |
| 空闲 | 1 | 有效取指可进入，即使 MSHR 或响应队列已满 |
| 原请求可以提交 | 1 | 提交原请求。有新请求则接收，否则沿后为空 |
| 原请求冻结 | 0 | 保持原请求，刷新 R1，不接收新请求 |

`cpuReady` 不依赖 CPU 当前送入的地址、ID 或 valid。`s2Stuck` 仍组合控制前端反压与 R1 地址选择，本版没有新增请求缓冲或延迟反压。

### 10.2 Stage2 冻结的精确条件

以下条件全部对应已保存的取指。资源状态采样于本拍上升沿之前。

```text
hit        = OR(valid[way] && tagMatch[way] && !wayLocked[way])
canMerge   = hitInMshr && slotFree    // 所有有效状态均可合并，含 FILL 和 Replay
needAlloc  = !hit && !hitInMshr

s2Stuck = s2Valid && (
       respBlocked
    || (!hit && hitInMshr && !canMerge)
    || (needAlloc && (!hasFree || !hasAvailableWay))
)
```

- `respBlocked` 表示读响应队列已满，包含已预取到输出寄存器且尚未被 CPU 取走的一项。
- `slotFree` 是匹配条目能否再追加一笔请求。固定槽只看本条目，共享池看全局空闲 Slot。
- `hasFree` 是能否为新行分配 Entry 和首个 Slot。固定槽要求有空 Entry。共享池中每个有效 Entry 至少占一个 Slot，Entry 数上限等于 Slot 总数，有空 Slot 就能分配新 Entry。
- `hasAvailableWay` 表示目标组有未锁定路，仅新分配需要。命中和合并都无需挑选 victim。

本拍归还的 Entry、Slot、Way Lock 和 FillData 从下一拍起可用。冻结时不能根据新输入地址改变当前请求的处理结果。

### 10.3 两个 ready 的区别

| 场景 | CPU 请求端 | 内存响应端 |
| --- | --- | --- |
| MSHR 满，Stage2 空闲 | 可以接收一笔，下一拍再判断命中或等待 | 有可用 FillData 就能接收 |
| 共享 FillData 满，Stage2 正在提交命中 | 可以继续接收新取指 | `memReadResp_ready=0`，内存保持响应 |
| Stage2 正在等待新 Entry | `cpuReady=0`，后续请求不能越过 | 已发读请求的响应仍可在有空槽时握手 |
| Stage2 正在向 FILL 条目追加 | 有空请求 Slot 且响应队列有空间时提交 | 复用原始行，不额外占用 FillData |

固定槽基线每个 Entry 自带原始行缓冲，`memReadResp_ready` 恒为 1。共享池只在读响应握手时分配 FillData，池满不直接阻止发读、分配或接收 CPU 请求。池满持续较久会延长条目占用时间，从而间接影响新分配。

### 10.4 推进条件与命中优先

Stage2 冻结时不会产生新的命中响应。CPU 取走旧响应后，重放可以使用腾出的入队位置，归还 Entry、Slot、Way Lock 和共享 FillData。后台这些动作都不要求前端先接收新请求。

当请求流有限，内存最终接受请求并返回数据，W2 最终可以提交，CPU 最终接受每笔响应时，ICache 应能排空。持续命中时，Replay 等待时间没有固定上界。MSHR 的 Entry 间轮询只在获得重放机会时生效。

### 10.5 端口仲裁

如 5.5 所述，存储体为 1R1W：每个 bank 每拍至多一次读（R1）和一次写（W2）。正常路径无需同 bank 仲裁；同拍同址读写不依赖读出值保证正确性，也不引入额外旁路。CLR 只写 valid，不占用字 bank 端口。

### 10.6 内存端口仲裁

内存侧只有读通道，由 MSHR 独占发起，ID 取条目位次；不存在 WBB 写通道，也没有读写两个通道之间的仲裁或同址顺序检查。

---

## 11. 时序图汇总

### 11.1 命中取指

假设无冻结，响应队列原先为空，CPU 持续接收响应。下表以当前深度 4、带同步输出寄存器的 C++ 模型为例。

| 采样沿 | 事件 |
| --- | --- |
| E0 | 接收取指地址和 ID，R1 采样组地址 |
| E1 | 命中提交，64B 行和 ID 入队 |
| E2 | 读取队首，沿后输出有效 |
| E3 | CPU 取走响应 |

前两拍完成取指流水线内部处理。若队列已有其他响应或 CPU 反压，完成时间相应推迟。

### 11.2 未命中淘汰：原子时序

设 A 是一条未命中的取指请求（其 Stage2 在周期 N），B 是紧随其后的一条取指请求（其 Stage1 在 N、Stage2 在 N+1）。

| 边沿 | A（Stage2 在 N） | B（Stage1 在 N、Stage2 在 N+1） |
| --- | --- | --- |
| N | 组合选 victim；组合准备 Way Lock、清 victim valid、分配 MSHR 条目 | Stage1：接收 B，发出 R1 读地址 |
| N→N+1 | 上述动作作为**原子组整体生效**：victim valid 清零、Way Lock 置位、MSHR 条目有效并进入 SEND | — |
| N+1 | 条目处于 SEND（总线接受后转 MISS_WAIT） | B 用已保存的地址查询 MSHR。访问 A 的新行可合并，若访问被替换的旧行则锁定路不能命中，需另选可用路或冻结 |

要点：

- 淘汰原子组的全部使能条件必须在 **N 拍组合可知**（有空 MSHR 条目、有可用 way、请求尚未提交且未冻结）；否则会出现"锁已置位而组被中止"的锁泄漏。
- `wayLocked` 与原子组同沿（N→N+1）生效，使其在 **N+1 对 B 的 Stage2 可见**，从而挡住 B 对 victim 行的假命中。
- 如果 B 与 A 访问同一行，B 在 Stage2 匹配已分配的条目。请求 Slot 和响应队列有空间时可以合并，包括冻结后重查时条目已经进入 FILL 的情况。
- ICache 没有 victim 写回，因此不需要 WBB 预留和同地址写回阻塞检查。

### 11.3 未命中且 MSHR 命中（合并）

假设同一行之前已有一笔取指，MSHR 处于 MISS_WAIT。E0 接收第二笔取指，E1 才进行匹配。两次取指的 CPU ID 不同。

| 内存响应握手时机 | E1 判断 | 第二笔结果 |
| --- | --- | --- |
| E0 | Entry 已进入 FILL | 若 Slot 和响应队列有空间，合并可和 W2 同拍完成，随后按顺序重放 |
| E1 | 沿前仍在 MISS_WAIT | 若 Slot 和响应队列有空间，合并与内存响应接收同时生效，两笔按顺序重放 |

两种情况都只发一次内存读。

### 11.4 填充与重放

```text
  周期         T_send      ...      T_resp        T_fill       T_replay
  MSHR        SEND ──握手──> MISS_WAIT ──响应──> FILL ──W2写Cache──> 重放 Slot 0..n-1 ──> IDLE
  内存读请求     #####
  内存读响应                        #####
  CacheMem W2                                      #####
  cpuResp                                                        #####  ...
  Way Lock    置位（分配时） ────────────────────────> 释放（尾 Slot 握手且无同行追加）
```

注意：填充写 W2 在 FILL 状态第一次有机会通过 `fill.en && fillReady` 时发生，之后才具备重放资格；重放可能因响应队列反压或命中路径优先级而暂停多个周期。填充与重放都不依赖 Stage2 冻结状态。

### 11.5 Stage2 冻结与读刷新

```text
  周期         T          T+1          T+2          T+3
  Stage1       接收 A
  Stage2                  发现冻结    保持 A       条件解除，提交 A
  cpuReady                低          低           恢复
  R1.en                   刷新 A 地址  刷新 A 地址  正常
  CPU 新请求              被反压      被反压      可接收
```

冻结期间 MSHR 后台发送/响应/填充/重放以及响应队列出队继续推进；解除冻结后 Stage2 使用刷新后的 R1 快照重新判断。

### 11.6 共享池方案 B 的 memReadResp 反压与 FillData 回收

共享池的两个 FillData 均忙时，内存保持第三笔响应的 valid、ID 和整行数据。只有 Entry 真正释放才会归还数据槽。若 E[n] 在旧尾 Slot 重放时向该条目追加了新取指，原始行仍要供新请求使用。若无其他数据槽释放，内存继续等待。若 E[n] 满足释放条件，原本挂起的响应最早在 E[n+1] 握手。

### 11.7 MSHR 和 FillData 同时满时的命中与冻结

![Stage2 冻结与 FillData 恢复](./figures/v2.1_icache/stage2-admission.svg)

假设 8 个 Slot 分属 8 个 Entry，两个 FillData 均已被占用，最早等待重放的条目只挂着一笔取指。内存持续提供另一条行的响应，CPU 响应队列有空间。热行未上锁，新 Miss 需要分配 Entry，且目标组有可用路。

| 采样沿 | CPU 请求端 | Stage2 与重放 | 内存响应端 |
| --- | --- | --- | --- |
| E0 | 接收热行取指 | 上一笔命中入队，Replay 等待 | 池满，保持响应 |
| E1 | 接收新 Miss | 热行命中入队，Replay 继续等待 | 池满，保持响应 |
| E2 | 后续取指等待 | 新 Miss 缺 Slot，冻结并重读。Replay 获得入队机会，沿后释放 Entry、Slot、锁和 FillData | 沿前池满，仍保持响应 |
| E3 | 接收此前等待的取指 | 原 Miss 分配一次 | 挂起的内存响应握手 |

新 Miss 只在 E1 握手一次。E2 两端都被反压，后台重放仍可以推进。E3 的新分配与内存返回属于不同的 Entry。

### 11.8 填充后追加取指与尾 Slot 重放同拍

![ICache 尾 Slot 重放与同行追加](./figures/v2.1_icache/fill-replay-merge.svg)

假设 Entry 0 只有 ID 10 一笔取指，ID 11 访问同一行。沿前有空请求 Slot，响应队列可接收，没有其他重放候选。

| 采样沿 | 事件 | 沿后条目 |
| --- | --- | --- |
| E0 | 内存读响应握手，取得整行数据 | 进入 FILL，`validCnt=1`，`replayCnt=0` |
| E1 | W2 握手，Stage1 接收 ID 11 | 已填充，Way Lock 保持 |
| E2 | ID 10 重放入队，同时 Stage2 追加 ID 11 | `validCnt=2`，`replayCnt=1`，保留 FillData 和锁 |
| E3 | ID 11 重放入队，无新追加 | 归还全部 Slot、Entry 和共享 FillData，清锁 |
| E4 | 资源可再次分配 | 该行可直接命中 |

如果 ID 11 晚一拍到达，E2 只发生 ID 10 重放与 ID 11 的 Stage1 接收，则 Entry 在 E2 释放，ID 11 在 E3 直接命中。两种时序均只读一次内存且只填充一次。

---

## 12. 不变量与假设清单

复位释放后逐拍累计，沿后 `接收数 − 提交数 = s2Valid`，结果只能是 0 或 1。提交数等于命中入队数、合并数和分配数之和。冻结期间不能重复提交，排空后每次握手的请求按 ID 恰好返回一次。两种配置的检查见 [Stage2 专项测试](../../RefModel/v2.1/test/test_icache_stage2.cpp)。

以下不变量在正常运行时应恒成立。

第一，若某 MSHR 条目有效且处于 SEND/MISS_WAIT 状态，则其对应的 Cache 行在填充完成前不应被标记为有效。第二，Cache 命中与 MSHR 命中不会对同一请求同时成立：填充后该行虽有效，但其路仍处于 Way Lock 下，命中判断因 `!wayLocked` 而不成立。第三，被 MSHR 占用的路一定处于 Way Lock 保护下，不会被替换选中；被锁定的路不会成为空路优先候选，也不会被 `allocWay` 选中。第四，MSHR 条目在尾 Slot 重放且本沿未追加同行请求时才释放，Way Lock 同步清除。沿后每个有效 Entry 均满足 `0 <= replayCnt < validCnt`。第五，淘汰原子组的使能条件在 Stage2 组合可知，保证不会出现"锁已置位而组被中止"。第六，同一时刻同一 set × way 不会同时发生 W2 填充写与 CLR 淘汰清零。第七，所有 CPU 取指地址均按 64B Cache 行对齐，所有内存地址均按 Cache 行块对齐。第八，响应队列中的每一项都对应一个已提交的命中请求或已握手入队的重放 Slot，且每个 CPU 请求最多产生一条响应；响应载荷为完整 64B Cache 行。

共享池方案 B 还需满足以下不变量：

第九，全局 Slot 池中每个有效 Slot 只属于一个有效 Entry 的链表，且 Entry 的 `validCnt` 等于其链表长度；Entry 释放时沿链表归还全部 Slot。

第十，全局 FillData 池中每个有效槽最多属于一个有效 Entry；Entry 只有在响应握手后、处于 FILL 或已完成填充等待重放时才持有 `fillSlot`；Entry 释放时归还 FillData 槽。

第十一，共享池 Entry 指针池大小等于 `MSHR_SHARED_SLOTS`，始终满足 `validEntries <= validSlots <= MSHR_SHARED_SLOTS`；有空闲 Slot 时必有空闲 Entry 指针，不单独产生 Entry 容量阻塞。`memReadResp_ready` 仅在共享 FillData 池存在空闲槽时为高；`valid && !ready` 期间 该响应对应的 Entry 仍处于 MISS_WAIT，其他条目仍可释放 FillData，内存侧保持响应载荷不变；任一响应握手只对应一个 MISS_WAIT Entry，并且按 ID 精确匹配。

第十二，共享池 Entry 的 `fillSlot` 只能在对应 memReadResp 握手时由 -1 变为合法槽号，不能提前占用，也不能在 Entry 释放前提前归还。

此外，本设计作如下前提假设：

- CPU 每周期最多发出一个 Cache 行取指请求，且同一请求 ID 在收到响应前不复用；
- 内存支持多个未完成读事务且可能乱序返回，每拍最多返回一个读响应；`memReadResp` 遵循 valid/ready，`valid && !ready` 时保持 ID 与整行数据；
- 内存响应最早在对应请求握手后的下一个采样沿出现，不支持零拍响应；
- 单时钟域、上升沿采样，目标复位为异步低有效（具体生成配置以 RTL 生成入口为准）；
- 所有流遵循 valid/ready 握手，发送方在反压期间保持载荷稳定；
- 内存最终接受读请求并返回对应 ID 的响应，CPU 最终取走响应（用于无死锁进展论证）；
- 第一版不处理非法/非对齐地址、异常响应、超时和重复 ID。

---

## 13. 待解决项与后续工作

第一，**CPU 请求 ID 位宽的最终确认**。按 3.3 的推导当前取 5 位：非共享基线为 MSHR 16 + Stage2 1 + 读响应队列 4 = 21 ≤ 32；共享池方案 B 为 8 Slot + Stage2 1 + 读响应队列 4 = 13 ≤ 32（理论上可降到 4 位，当前与基线共用 5 位）。需要 CPU 侧确认其 ID 分配器满足"响应返回前不复用同一 ID"的约束；若外部因自身流水线编号要求更宽，则覆盖 `ID_WIDTH`，Cache 只做透传。内部条目位次与总线 ID 的零扩展/截取规则见 4.5，与 CPU ID 位宽无关。

**共享池方案 B 的 RTL 实现**：当前 C++ 模型同时保留非共享基线（`ICacheMSHR`/`ICacheTop`）和共享池方案 B（`ICacheMSHRShared`/`ICacheTopShared`）；参数由 `Config/param.cfg` 统一配置并生成到 C++/Spinal，参考配置（8 Slot / 2 FillData，Entry 指针池上限等于 Slot 数）不冻结。RTL 落地时需保持同一参数化入口、约束和派生规则，并实现 FillData 响应反压在内存侧/总线的具体保持路径。

第二，**替换策略的微架构**：FIFO / LRU / tree-PLRU 已列入候选且契约一致；随机策略待补充。

第三，**命中优先与重放等待**。保留命中优先，持续命中可能延长已填充条目的占用时间，并通过 FillData 池反压内存。若真实负载显示这一取舍影响整体性能，再评估轮询。

第四，**1R1W bank 与同拍同址读写语义**：架构上不依赖同拍同址读出的值，但实现层需要明确所选 RAM 原语的行为，并在后续连接说明和验证中确认不会因为写优先级/读旧值造成未预期路径。当前建议在 RTL 生成后核对实际 RAM 行为和关键路径。

第五，**异常处理**（内存响应错误、超时、非法 ID、高位非零 ID）暂不考虑，后续可扩展。

第六，**ICache 验证计划与 UVM 环境**：本阶段只做架构与 RTL，验证计划待 RTL 稳定后另行编写；届时可复用 DCache 的只读场景思路与内存模型，但需去掉写请求、写响应、WBB 场景，并补充只读 ICache 的合并、冻结、锁和 1R1W 时序检查。

---

## 14. 与 DCache v2.1 的差异及文档维护

### 14.1 接口与模块差异汇总

| 项目 | DCache v2.1 | ICache v2.1 |
| --- | --- | --- |
| CPU 请求 | `addr, size, wrEn, wData, wMask, id` | `addr`（64B 行对齐）、`id` |
| CPU 响应 | `cpuReadResp` + `cpuWriteResp` | 只有 `cpuResp`（完整 64B 行 + id） |
| 内存接口 | 读请求/响应 + 写请求/响应 | 只有读请求/响应 |
| CacheMem | valid/dirty/tag/data，R1/R2/W1/W2/CLR/INS | valid/tag/data，R1/W2/CLR/INS |
| dirty 位 | 有 | 无 |
| MSHR Slot | `isWrite, wData, wMask, wordOff, respId`，共享池含 `next` | `respId`，共享池含 `next` |
| 共享 MSHR | 16 Entry、16 Slot、4 槽共享 FillData | 8 Entry、8 Slot、2 槽共享 FillData |
| FILL 和 Replay 期间合并 | 共享 MSHR 允许追加读，禁止追加写 | 固定槽和共享池都可追加同行取指 |
| MSHR 填充 | `fillData` 合并写 Slot，带 `dirty` | `fillData` 原样，不带 `dirty`；共享池方案 B 在响应握手后从共享 FillData 池分配 |
| 内存读响应 | 读写分开，按 ID 握手 | 只有读响应；`memReadResp_valid/ready`，共享池方案 B 由空闲 FillData 槽反压 |
| WBB | 有 | 无 |
| 响应队列 | 读、写两条 | 只有一条读响应队列 |
| 替换策略属性查询 | `allocWayMatches` / `dirtyValid` | 不需要 |
| 存储体端口 | 逻辑 2R2W（四副本） | 逻辑 1R1W |
| 写后读旁路 | 有 | 无 |
| CPU 请求流水线 | 两级流水，Stage2 统一判断，`cpuReady = !s2Stuck` | 相同，只有一个响应队列 |

### 14.2 实现组织建议

建议 ICache 在独立目录/包中实现（例如 `Design/ICacheMSHR/src/main/scala/furina/icache`，顶层 `ICache`，生成入口 `ICacheVerilog`），不修改现有 `Design/Cache` 的源码与生成入口，以避免 DCache 回归。Config、替换策略、只读 MSHR、只读 CacheMem 与 1R1W bank 按本文定义独立维护；如果后续两者需要长期同步演进，再考虑抽取公共组件。

### 14.3 文档维护

本文随 ICache RTL 的设计与生成结果持续修订。后续新增的顶层连接说明应至少覆盖：

- 模块实例名与层级（UnitCache / UnitMshr / UnitRdFifo / 策略内联）；
- 外部端口字段、方向、位宽与采样沿；
- `accept`、`commit`、`s2Stuck`、`cpuReady`、`fill`、`replay` 的实际连接公式；
- MSHR 查询、alloc/merge、fill/W2、Way Lock、onHit/onFill 的同沿关系；
- 与本文的不变量对应的连接检查项（例如无写端口意外遗留、复用常量 `fillReady` 的边界等）。

---

## 15. 附录

### 15.1 术语表

| 术语 | 含义 |
| --- | --- |
| ICache | 本设计的只读指令缓存 |
| MSHR | 未命中状态保持寄存器，记录并合并未完成取指 |
| Entry | MSHR 中对应一条 Cache 行的条目 |
| Slot | MSHR Entry 内单个待处理取指请求（共享池方案 B 中为全局共享 Slot 池的一项） |
| FillData | 一行 64B 原始返回数据；非共享基线存在 Entry 内，共享池方案 B 中为全局共享槽 |
| SEND | MSHR 条目状态：已分配但尚未把读请求送上总线 |
| Fill | 从内存取回整行并写入 Cache |
| Replay | 把 MSHR 中挂起取指按序返回给 CPU |
| Way Lock | 锁定正在被处理的路，防止被替换或错误命中 |
| Stall | Stage2 冻结，暂时停住流水并反压 Stage1 |
| Hit-under-miss | 未命中未完成时仍可服务其他命中请求 |
| MLP | 内存级并行度 |
| LRU / PLRU | （伪）最近最少使用替换策略 |
| 1R1W | 每个存储体一个读口和一个写口 |
