# 带 MSHR 的非阻塞数据 Cache 架构设计文档（v2.1）

> 版本：v2.1（Stage2 统一判断、共享 Slot MSHR、数据槽与 Track 解耦的 WBB）
> DCache 共享 MSHR 参考配置采用 16 个 Entry、16 个请求 Slot 和 4 个共享 FillData 槽；这些参数均可由配置修改，具体取值不属于架构冻结内容。C++ 与 gem5 已实现 §7.8 的响应反压。配置与 Entry 数相同的 FillData 槽可复现每个 Entry 独占一行的对照。
> [v2](../Archive/Arch2.0/Cache架构设计文档v2.md) 的验证基线保留原有保守反压。本文描述 v2.1 DCache，[C++ 模型](../../RefModel/v2.1/DCache/DCacheTop.hpp) 已采用新准入，RTL 待实现。ICache 保持自己的接口契约。
> v2.1 关键变化：MSHR 将固定 4 Entry × 4 Slot 改为 `MSHR_SLOTS=16` 共享 Slot 池 + 动态 Entry（上限16）+ 链表 Slot，并允许 FILL 期间追加只读 Slot；WBB 将 4 个共用槽拆为 `WBB_DATA_SLOTS=4` 数据槽 + `WBB_TRACK_ENTRIES=16` Track 表，DataSlot 在 send 握手后立即释放，Track 保留到 memWriteResp；读写总线 ID 分别使用 Entry 下标和 Track 下标（均4位）。
> v2 的 CPU 接口仅支持按字对齐的 32 位整字读写。v2.1 新增 `size` 和 `wMask`，支持自然对齐的 1、2、4 字节访问。读响应仍返回完整的 32 位字，CacheMem 命中写、写后读旁路和 MSHR 写合并均按字节掩码更新。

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
8. WriteBackBuffer
9. Response Queue
10. 替换策略
11. 反压、Stall 与仲裁
12. 时序图汇总
13. 不变量与假设清单
14. 待解决项与后续工作
15. 附录

---

## 0. 文档说明与阅读指南

内存侧AXI4的拟议接入方式暂时搁置。该文档为待评审方案，CPU侧接口沿用现有约定，不表示本主规格的AXI路径已经实现或验证。

v2.1 的共享 MSHR 与共享 WBB 详细契约分别见 [MSHR共享Slot架构设计文档](MSHR共享Slot架构设计文档.md) 和 [WBB数据槽与Track架构设计文档](WBB数据槽与Track架构设计文档.md)。v2 基线的模块连接、采样沿、仲裁及实现差异说明仍见 [DCache顶层集成与连接说明](../Archive/Arch2.0/DCache顶层集成与连接说明.md)，未修改的独立接口契约见 [MSHR IP架构文档](../Archive/Arch2.0/MSHR_IP架构设计文档.md) 和 [WBB IP架构文档](../Archive/Arch2.0/WBB_IP架构设计文档.md)。

本文档描述一个面向处理器的、带缺失状态保持寄存器（MSHR, Miss Status Holding Register）与写回缓冲（WBB, WriteBackBuffer）的**非阻塞数据 Cache**。所谓"非阻塞"，指的是当一条访问请求未命中 Cache 时，Cache 不会停住整个流水线死等内存，而是把该请求登记进 MSHR 后放行后续请求，从而允许在未命中未完成时继续处理其他命中请求（即 hit-under-miss）。

本文面向需要理解、评审或实现该模块的工程人员。文中一拍指一个时钟周期，流式接口在时钟上升沿采样到 `valid && ready` 时完成一次握手。DCache 采用异步低有效复位，复位行为见 §5.6。除另有说明外，控制寄存器默认复位值为 0，状态机复位到空闲状态。文中用【待解决】标记尚未最终确定、留待后续补充的内容。

需要强调的是，本设计定位为**架构学习与自研实践**，因此刻意采用"从简"原则：不实现异常处理、总线错误上报、超时机制、ECC、多核一致性协议、可缓存属性、原子操作以及跨 32 位字的非对齐访问。第一版支持自然对齐的 1/2/4 字节访问；更宽的访问和跨行访问留作后续扩展。

与初版相比，本版特别补充了以下此前未闭合或存在歧义的内容：MSHR 的 SEND 发送状态与发送仲裁、命中路径的 Stage2 冻结（Stall）机制、级流水之间的原子性边界、WBB 槽位预留（reserve）机制、写回缓冲与填充顺序保证的窗口处理、`wayLocked` 参与命中判断的规则与副作用、双读双写端口模型及其备选仲裁表、以及替换策略的 onHit/onFill 契约。这些内容在初版中缺失或不完整，是本次修订的重点。

---

## 1. 引言

### 1.1 设计目的

现代处理器与主存之间存在巨大的速度鸿沟，如果每次访存都直接访问内存，流水线将被严重拖慢。Cache 的作用正是利用程序访存的**时间局部性**与**空间局部性**，把经常访问的数据放在离 CPU 更近、访问更快的小容量存储中。

然而，一个只会"命中就快、未命中就等"的阻塞式 Cache 会在未命中时让 CPU 完全停顿。为了兼顾正确性与吞吐，本设计引入两个关键部件：MSHR 用于**记录并合并正在进行的未命中请求**，WriteBackBuffer 用于**把被替换的脏数据行异步写回内存**。二者共同使 Cache 在未命中期间仍能服务其他请求。

### 1.2 设计范围

本设计覆盖：Cache 的存储体组织、地址映射、读/写命中路径、未命中处理、MSHR 的合并、发送、填充与重放、脏行写回与写回缓冲预留、响应返回与排队、两级流水之间的原子性与 Stall、反压与端口仲裁、可配置替换策略及其与 Way Lock 的联动，以及相关的时序与不变量。

### 1.3 设计目标

组数、路数、块大小等参数决定存储体组织。MSHR 将同一 Cache 行的请求按序合并，减少重复访存。流水线可以在前一笔提交的同一拍接收下一笔。资源不足时，已握手的请求留在 Stage2 等待。排空条件和持续命中对重放的影响见 §11.4。

### 1.4 非目标（暂不实现）

为控制复杂度，本设计明确**不**支持：跨 32 位字或跨 Cache 行的非对齐访问；异常、总线错误与超时上报；ECC；多核 Cache 一致性；可缓存/可写透等内存属性；原子与独占访问。第一版支持自然对齐的 1/2/4 字节读写：读返回对齐的 32 位字，写通过 4 位字节掩码 `wMask` 只更新选中的字节。非对齐/跨字访问由上层拆分或保证不出现，Cache 不定义其行为。这些内容留作后续扩展。

### 1.5 术语与缩写

| 缩写 | 全称 | 释义 |
| --- | --- | --- |
| Cache | — | 高速缓存，本设计指数据 Cache |
| CacheLine / 行 | — | Cache 的最小管理单位，由若干字组成 |
| Way / 路 | — | 组相联 Cache 中的一个并列存储体 |
| Set / 组 | — | 由 index 选中的一组各路的集合 |
| MSHR | Miss Status Holding Register | 未命中状态保持寄存器，登记未完成请求 |
| Entry | — | MSHR 中的一个条目，对应一条 CacheLine 的未完成访问 |
| Slot | — | Entry 内的单个待处理请求 |
| SEND | — | MSHR 条目状态：已分配但尚未把读请求送上总线 |
| Fill | — | 从内存取回整行数据并写入 Cache |
| Replay | — | 把 MSHR 中挂起的请求逐个返回给 CPU |
| WBB | WriteBackBuffer | 写回缓冲，暂存被替换的脏行并异步写回内存 |
| Reserved | — | WBB 条目已被某个未命中预留、但数据尚未写入的状态 |
| Response Queue | — | 响应队列，缓存待返回 CPU 的读写响应 |
| Stall | — | Stage2 冻结：因无法完成本拍请求而暂时停住流水并反压 Stage1 |
| RAW | Read After Write | 写后读冒险 |
| Bypass | — | 旁路，用较新的数据直接替代较旧数据 |
| TDP | True Dual Port | 真双端口存储体，两个端口均可独立读写 |
| LRU / PLRU | (Pseudo) Least Recently Used | （伪）最近最少使用替换策略 |
| Way Lock | — | 路锁，锁定正在被 MSHR 处理的路，防止被替换 |

---

## 2. 总体架构

### 2.1 系统定位与使用场景

本 Cache 位于处理器与外部内存之间，向上通过一组流式接口接收 CPU 的读/写请求并返回响应，向下通过独立的读、写通道访问内存。它假设内存支持多个未完成事务（outstanding）且**可能乱序返回**，因此必须依靠请求 ID 把响应锚定回对应的发起者。

Cache 采用**写回（write-back）+ 写分配（write-allocate）**策略：命中写只改 Cache 并置脏位，不立即写内存；未命中写会先把整行取回（写分配），合并写入后再标记为脏。命中响应与重放响应的返回**允许乱序**（跨不同 Cache 行的响应可能先于更早发出的未命中响应返回），这正是请求 ID 存在的意义。

### 2.2 顶层结构与模块划分

顶层将数据存储、未命中跟踪、写回缓冲、响应排队和替换策略拆分为相互协作的模块。其连接关系如下图所示。

```text
                 +-----------------------------------------------------------+
   CPU           |                        DCache（顶层）                      |
  ------         |                                                           |
  cpu  --------->|   +-----------+    +-------+    +-------+    +----------+  |
  cpuReadResp <--|   | 请求流水线 |<-->| MSHR  |<-->|  WBB  |<-->| Response |  |
  cpuWriteResp<--|   | & 命中判断 |    |       |    |       |    | Queue    |  |
                 |   +-----+-----+    +---+---+    +---+---+    +----------+  |
                 |         |              |            |                      |
                 |         v              v            v                      |
                 |   +-------------------------------------------+           |
                 |   |                CacheMem                   |           |
                 |   |  valid / dirty / tag / data 存储体          |           |
                 |   |  + 替换策略（Policy）                       |           |
                 |   +-------------------------------------------+           |
                 +-----------------------------------------------------------+
                              |                            ^
                              v                            |
                     memReadReq / memWriteReq        memReadResp / memWriteResp
                              |                            |
                              v                            |
                        +----------------------------------------+
                        |              内存 / 总线                 |
                        +----------------------------------------+
```

各模块职责如下：**CacheMem** 保存 tag、valid、dirty 与数据，并按"路"分体以支持并行比较与并行访问，对外提供两个字读/写通道与整行读/写能力；**MSHR** 负责未命中的登记、合并、向内存发起读请求、填充以及重放；**WBB** 负责暂存被替换的脏行并异步写回，并支持在淘汰动作发生前**预留**槽位；**Response Queue** 负责把命中响应与重放响应排队后返回 CPU；**替换策略（Policy）** 为可插拔模块，决定 victim 路的选择。

### 2.3 数据通路

向上，CPU 请求进入流水线后被分解为 tag、index、wordOff；请求信息随流水打拍，同时 CacheMem 开始同步读。在命中判断阶段，各路的 tag 与 valid 并行比较、并叠加 `!wayLocked` 得到命中路；若命中，读请求从对应路的数据体中取出并送往响应，写请求驱动单字写端口修改命中路的数据。若未命中，请求被送往 MSHR，由其发起内存读；数据返回后写入 CacheMem，并通过重放把结果送回 CPU。向下，内存读由 MSHR 发起，内存写由 WBB 发起，两条通道彼此独立。

### 2.4 控制通路

控制通路区分**接收、提交和完成**。`cpuReady` 表示流水寄存器能否接收一笔请求。握手后，Cache 负责保管请求。Stage2 按当前资源状态决定提交或冻结。响应分别进入读、写队列，CPU 按 ID 取走。内存侧读 ID 取 MSHR Entry 下标，写 ID 取 WBB Track 下标。

### 2.5 关键设计决策与权衡

**其一，为何按路分体存储。** 在命中判断时，必须对同一组的所有路并行比较 tag，因此每一路必须能独立、并行地读出自己的 tag/valid/dirty，故这三类存储按路分体。而数据体则按"路 × 字"分体，原因有二：不同路可能同时被读写；更重要的是，填充整行时同一周期的多个字需要同时写入，若数据存在单一窄口存储体中，就无法一拍写完整行。

**其二，为何采用两级流水。** 同步读存储体在时钟沿采样地址，下一拍才有数据。Stage1 接收请求并发起读取，Stage2 完成命中判断和提交。无阻塞时相邻两拍可以连续接收两笔请求。

**其三，为何把资源判断集中在 Stage2。** v2 在接收前先查一遍 MSHR、WBB 和可用路。到提交时，前一笔请求可能已用掉最后一个 Slot，仍需重新判断。v2.1 只对 Stage2 已保存的请求查询一次，等待时逐拍重查。MSHR 满时仍能处理 Cache 命中。若接收的是一笔无法分配的 Miss，它会占住 Stage2 并挡住后续请求。

**其四，为何需要响应队列。** 命中、重放都可以产生响应。CPU 暂时无法取走响应时，队列保存数据和 ID。任一队列满会阻止有效的 Stage2 请求提交，空闲流水寄存器仍有地方保存一笔新请求。

**其五，为何需要 SEND 状态与发送仲裁。** 未命中条目的内存读请求可能因总线繁忙而无法立即发出。若把"分配条目"与"发出请求"强行绑在同一拍，就会在总线忙时无法表达"已分配但未发送"。因此引入独立的 SEND 状态，把分配与发送解耦，并用仲裁器在多个待发条目间选择。

---

## 3. 参数与配置

### 3.1 主要参数

下表数值是当前**参考配置**，不是架构冻结值。唯一参数源是 `Config/param.cfg`；`scripts/gen_params.py` 校验约束并生成 C++ 的 `RefModel/v2.1/Common/GeneratedParams.hpp` 与 Spinal 的 `Design/Cache/src/main/scala/furina/dcache/GeneratedParamConfig.scala`。`DCacheParams.hpp` 只导出生成值。`NUM_SETS`/`NUM_WAYS` 仍可由运行时 `cache::Geometry` 显式覆盖，`MSHR_FILL_SLOTS` 仍可由共享 MSHR 构造参数覆盖；这些覆盖只用于模型实验，不代表 RTL 参数。修改 cfg 后重新生成，端口宽度、内部数组规模和派生宽度随之变化。

| 参数 | 参考值 | `Config/param.cfg` 配置项 | 含义 |
| --- | ---: | --- | --- |
| NUM_SETS | 32 | `[dcache] num_sets` / `Geometry` | Cache 的组数 |
| BLOCK_SIZE | 64 字节 | `[common] block_size`（当前平台固定 64） | 每个 Cache 行的大小 |
| NUM_WAYS | 4 | `[dcache] num_ways` / `Geometry` | 组相联的路数 |
| DATA_WIDTH | 32 位 | `[common] data_width`（当前平台固定 32） | 字宽，也是单次 CPU 访问的数据宽度 |
| ADDR_WIDTH | 32 位 | `[common] addr_width`（当前平台固定 32） | 物理地址宽度 |
| MSHR_ENTRIES | 4 | `[dcache] mshr_entries` | 固定资源对照的 MSHR Entry 数 |
| MSHR_MAX_PENDING | 4 | `[dcache] mshr_max_pending` | 固定资源对照每条目最大 Slot 数 |
| MSHR_SLOTS | 16 | `[dcache] mshr_slots` | 共享 Slot 池总 Slot 数 |
| MSHR_MAX_ENTRIES | 16 | `[dcache] mshr_max_entries` | 动态 Entry 描述符上限，独立参数 |
| MSHR_FILL_SLOTS | 4 | `[dcache] mshr_fill_slots` / 构造参数 | 全局共享原始返回行槽数 |
| ID_WIDTH | 5 | `[dcache] id_width` | CPU 请求 ID 位宽 |
| NUM_BUS_OUTSTANDING | 16 | `[dcache] num_bus_outstanding` | 总线支持的最大未完成事务数 |
| WBB_DATA_SLOTS | 4 | `[dcache] wbb_data_slots` | WBB 数据槽数，保存整行数据 |
| WBB_TRACK_ENTRIES | 16 | `[dcache] wbb_track_entries` | WBB 写回 Track 表项数 |
| RESP_QUEUE_DEPTH | 4 | `[dcache] resp_queue_depth` | 读写响应队列各自的深度 |

### 3.2 派生参数

所有派生宽度都由 3.1 的当前配置重新计算，下表给出参考配置下的数值。

| 参数 | 计算关系 | 参考值 |
| --- | --- | --- |
| indexWidth | log2(NUM_SETS) | 5 |
| offsetWidth | log2(BLOCK_SIZE) | 6 |
| tagWidth | ADDR_WIDTH − offsetWidth − indexWidth | 21 |
| wordsPerBlock | BLOCK_SIZE ÷ (DATA_WIDTH ÷ 8) | 16 |
| wordOffWidth | log2(wordsPerBlock) | 4 |
| mshrIdWidth | max(1, ceil(log2(MSHR_ENTRIES))) | 2 |
| mshrEntryIdWidth | max(1, ceil(log2(MSHR_MAX_ENTRIES))) | 4 |
| mshrSlotIndexWidth | max(1, ceil(log2(MSHR_SLOTS))) | 4 |
| mshrFillSlotWidth | max(1, ceil(log2(MSHR_FILL_SLOTS))) | 2，内部数据槽号 |
| busIdWidth | log2(NUM_BUS_OUTSTANDING) | 4 |
| wbbDataSlotWidth | max(1, ceil(log2(WBB_DATA_SLOTS))) | 2 |
| wbbTrackIdWidth | max(1, ceil(log2(WBB_TRACK_ENTRIES))) | 4 |

### 3.3 参数约束

`scripts/gen_params.py` 在生成前校验以下约束；`DCacheParams.hpp` 保留静态断言作为生成结果的安全兜底；构造时可覆盖的 `Geometry` 和 FillData 槽数在构造时检查。非法配置必须生成失败、编译失败或抛出异常，不能静默截断。

- 地址与几何：`BLOCK_SIZE` 是字宽字节数的整数倍且为 2 的幂；`NUM_SETS`、`NUM_WAYS` 为正 2 的幂；`tagWidth > 0`；`wordsPerBlock >= 2`。
- 固定资源 MSHR：`MSHR_ENTRIES`、`MSHR_MAX_PENDING` 为正 2 的幂；`mshrIdWidth <= busIdWidth`。
- 共享 MSHR：`MSHR_SLOTS`、`MSHR_MAX_ENTRIES` 为正 2 的幂且 `MSHR_MAX_ENTRIES <= MSHR_SLOTS`；`MSHR_FILL_SLOTS` 在 `[1, MSHR_MAX_ENTRIES]` 内（不要求为 2 的幂）；`mshrEntryIdWidth <= busIdWidth`。每个有效 Entry 至少占 1 个 Slot，因此 `validEntries <= validSlots <= MSHR_SLOTS`；最大在途内存读事务数不超过 `min(MSHR_MAX_ENTRIES, NUM_BUS_OUTSTANDING)`。
- 共享 WBB：`WBB_DATA_SLOTS`、`WBB_TRACK_ENTRIES` 为正 2 的幂；`WBB_TRACK_ENTRIES <= NUM_BUS_OUTSTANDING`；`wbbTrackIdWidth <= busIdWidth`。
- CPU 请求 ID：`ID_WIDTH` 在 `[1, 31]` 内，并满足 `2^ID_WIDTH >= max(MSHR_ENTRIES × MSHR_MAX_PENDING, MSHR_SLOTS) + 1 + 2 × RESP_QUEUE_DEPTH`。该约束的前提是 CPU 在收到响应之前不复用同一个请求 ID。

### 3.4 参考配置说明

参考配置采用 32 组、4 路、64 字节块，故整个 Cache 容量为 32 × 4 × 64 = 8192 字节，共 8KB。每行 16 个字；tag 21 位，index 5 位，offset 6 位（其中 wordOff 4 位、字节偏移 2 位）。修改 `NUM_SETS`、`NUM_WAYS` 或 `BLOCK_SIZE` 后，容量和派生宽度按同一公式重新计算。

参考配置下共享 Slot 池可同时挂起 `MSHR_SLOTS = 16` 个待处理请求，动态 Entry 上限 `MSHR_MAX_ENTRIES = 16`；一个请求从被接收（Stage1 握手）到响应被 CPU 取走之前，还可能停留在 Stage2 流水寄存器（最多 1 条）以及读/写响应队列（各最多 `RESP_QUEUE_DEPTH = 4` 条）。因此在途请求数上界为 `max(固定 MSHR 挂起数, MSHR_SLOTS) + 1 + 2 × RESP_QUEUE_DEPTH`，参考配置下为 16 + 1 + 8 = 25，`ID_WIDTH = 5` 满足 32 ≥ 25。

CPU ID 只做透传（见 4.5）：Entry 位次、Slot 下标、总线 ID、WBB DataSlot 号和 Track 位次都是独立空间，与 CPU ID 位宽无关；它们分别由各自的参数按 3.2 派生。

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

向上有三条流：请求流 `cpu`、读响应流 `cpuReadResp`、写响应流 `cpuWriteResp`。请求流由 CPU 发起、Cache 接收，因此对 Cache 而言是输入（从端）。读响应与写响应由 Cache 发起、CPU 接收，因此是输出（主端）。请求载荷包含：`addr`（字节地址）、`size`（1/2/4 字节）、`wrEn`（1 表示写、0 表示读）、`wData`（按字对齐的 32 位数据）、`wMask`（4 位字节写使能，bit0 对应字内最低字节）和 `id`。读请求忽略 `wMask`；写请求只更新 `wMask` 选中的字节，`wMask` 必须非 0。读响应载荷包含对齐的 32 位读数据和请求 ID，由 CPU/适配层按 `addr[1:0]` 和 `size` 取字节或半字；写响应载荷只包含请求 ID。

### 4.2 内存侧接口

向下有四条流，读写各成一对。Cache 作为主端发出 `memReadReq`（地址 + 读 ID）与 `memWriteReq`（地址 + 整行写数据 + 写 ID）；作为从端接收 `memReadResp`（整行读数据 + 读 ID）与 `memWriteResp`（写 ID）。内存地址是字节地址但要求**块对齐**，即低 offsetWidth 位恒为 0；读数据与写数据都是整个 Cache 行的宽度（wordsPerBlock × DATA_WIDTH）。

读写通道相互独立，因此读 ID 与写 ID 属于两个独立的 ID 空间，可以同时存在、互不影响。内存支持多个未完成事务并可能乱序返回，故所有响应都以各自通道的 ID 作为锚点回填。内存每拍最多返回一个读响应和一个写响应，但读、写可以同拍各响应一个；这一约定是 MSHR 填充与 WBB 写回时序的前提。v2.1 中读请求 ID 为 MSHR Entry 下标零扩展（4 位），写请求 ID 为 WBB Track 下标（4 位）；WBB DataSlot 号只用于预留与 push，不作为写请求/响应 ID。

### 4.3 地址语义与对齐

CPU 地址是字节地址，要求自然对齐：1 字节访问地址任意，2 字节访问地址为偶数，4 字节访问地址 4 字节对齐。这样一次访问一定落在同一个 32 位字内，不会跨字或跨 Cache 行。内存地址仍是字节地址并要求按块对齐。对齐约束由上层系统保证，Cache 不对非对齐/跨字地址定义行为；本版不支持 RV64 的 8 字节访问。

### 4.4 数据语义

每次 CPU 读返回对齐的 32 位字；写请求按 `wMask` 更新目标字中的指定字节，未被选中的字节保持不变，并在写命中/写填充合并时置 dirty。Cache 行仍以 32 位字为单位存储；填充（Fill）以整行为单位写入所有字，因此内存读响应仍一次性返回整行数据。

### 4.5 ID 语义与位宽匹配

CPU 请求 ID 由外部提供，Cache 只做透传：命中读直接把请求 ID 放进读响应，命中写直接把请求 ID 放进写响应，重放时则使用当时记录在 Slot 中的响应 ID。v2.1 中内部 ID 区分如下：MSHR Entry 位次宽度为 `mshrEntryIdWidth = 4`，Slot 下标宽度为 `mshrSlotIndexWidth = 4`（仅内部链表指针使用）；WBB DataSlot 号宽度为 `wbbDataSlotWidth = 2`（仅用于 push），WBB Track 位次宽度为 `wbbTrackIdWidth = 4`（用于写请求/写响应 ID）；内存总线读写 ID 位宽均为 `busIdWidth = 4`。向内存发请求时把 Entry/Track 下标**零扩展**到总线 ID 宽度；接收响应时按低对应宽度索引并校验高位为 0（高位非 0 属于【待解决】异常场景，暂不处理）。Slot 下标与 DataSlot 号不暴露到内存总线 ID 上。

### 4.6 握手与反压

所有流均遵循标准 valid/ready 语义：发送方拉高 valid 并保持载荷稳定，直到接收方拉高 ready 且完成握手；一次握手后载荷才可改变。反压时，发送方的 valid 必须保持、载荷必须保持，不得撤回请求。这一语义与常见总线的 valid/ready 契约一致，因此该 Cache 可以直接与符合该契约的 CPU 和内存模型对接。

CPU 请求和响应分开握手。以下约定适用于复位释放后的正常运行。

| 事件 | 采样上升沿的条件 | 对这笔请求的承诺 |
| --- | --- | --- |
| 接收 Accept | `cpu.valid && cpu.ready` | Cache 锁存完整请求，上游可撤下该请求，无须重发。此时尚未为它分配 MSHR 或 WBB |
| 提交 Commit | `s2Valid && !s2Stuck` | 命中读、命中写、合并、分配四者恰有一项生效。合并或分配后由 MSHR 负责后续响应 |
| 完成 Complete | 对应读或写响应的 `valid && ready` | CPU 取走一次对应 ID 的响应，此后可复用该 ID |

`cpuReady` 只承诺接收能力。握手时不保证下一拍可以提交，也不承诺固定响应延迟。上游可以在下一拍提供新请求，但须保持它直到新的握手发生。

---

## 5. 地址映射与 CacheMem 组织

### 5.1 地址分解

对于 CPU 请求地址，自高到低划分为 tag、index、offset 三段：tag 用于与各路的 tag 比较以判断命中；index 用于选择组（set）；offset 表示块内偏移。offset 内部又分为高位的 wordOff（块内第几个字）与低位的字节偏移（2 位）。Cache 访问仍以字为单位，用 `{tag, index, wordOff}` 选行、选路和选字；字节偏移不参与 Cache 行索引，只在读响应选择字节或写掩码中体现。内存请求地址取 CPU 地址去掉低 offsetWidth 位，得到块对齐的字节地址。

```text
 31                21 20        6 5          2 1   0
+--------------------+-----------+------------+-----+
|        tag         |   index   |  wordOff   |byte |
+--------------------+-----------+------------+-----+
        21 位            5 位         4 位      2 位

   内存地址 = CPU 地址去掉低 6 位（offsetWidth）
```

### 5.2 存储体划分及原因

有效位（valid）、脏位（dirty）与 tag 三者按**路**分体：每一路各有自己的 valid/dirty/tag 存储体，体内按 set 索引。这样在命中判断时，同一个 set 的所有路可以并行读出各自的 tag 与 valid 并同时比较，得到 wayHits 向量，进而得到命中与否以及命中路。数据体则按**路 × 字**分体：每一路的每一个字各占一个独立存储体，体内按 set 索引。

```text
  valid / dirty / tag：按路分体            data：按 路 × 字 分体

      way0        way1                           word0    word1   word2  ...
    +--------+  +--------+                  way0 +------+ +------+ +------+
    | set0   |  | set0   |                       |bank00| |bank01| |bank02|
    | set1   |  | set1   |                  way1 +------+ +------+ +------+
    | set2   |  | set2   |                  way2 +------+ +------+ +------+
    |  ...   |  |  ...   |                  way3 +------+ +------+ +------+
    +--------+  +--------+                        （每个 bank 深度 = NUM_SETS）
```

如此划分的直接收益是：命中比较可以并行；填充整行时，由于每一路的每个字都有独立存储体，可以在一拍内把整行 16 个字同时写入。

### 5.3 读端口

本设计对外提供**两个字读通道**：

- **读通道 R1（流水线字读）**：用于命中判断。它按 index 读出同一组所有路的 tag、valid、dirty，并按 wordOff 读出每一路的那个字。每个 CPU 请求都需要它，属于关键路径。
- **读通道 R2（victim 整行读）**：用于把被替换的 victim 行整行取出、送往 WBB。它以 victim 的 set 与 way 为地址，一次并行读出该路下的全部 wordsPerBlock 个字，拼成一整行（当前配置为 512 位）。它只在未命中且 victim 为脏时发生。

两个读通道可同拍各自工作；由于每个存储体是真双端口（见 5.5），同一拍对同一个 bank 的两次读不会冲突。

### 5.4 写端口

本设计对外提供**两个写通道**，另有独立的清零通路。写操作分三类：

第一类是**填充写**：当 MSHR 从内存取回整行、准备写入 Cache 时使用。它写入组号、路号、tag，把 valid 置 1，把 dirty 置为"该行是否有写请求"的结果，并把整行数据一次写入所有字。该类写走写通道 W2。

第二类是**命中单字写**：当 CPU 写请求命中时使用。它访问目标字所在的存储体，并按 `wMask` 只更新选中的字节；同一字的其他字节和同行其他字保持不变，同时把该行的 dirty 置 1。写端口携带目标字偏移和字节掩码。该类写走写通道 W1。

第三类是**替换清零**。新 Miss 分配成功时清除 victim 的 valid。若该路有效且脏，清 valid、读取整行和预留 WBB 必须在同一沿提交，随后再 push 数据。预留失败时保留原行，见 §8.4。

清零与写回缓冲的关系至关重要：**必须先确认脏数据已成功进入 WBB（或 WBB 槽位已成功预留），才能清除该行的 valid**，否则会丢数据。

### 5.5 端口访问规则与仲裁

本设计的端口模型为"2 读 + 2 写"，且**每个存储体为真双端口（TDP）**：每个 bank 的两个端口均可独立进行读或写。由此可以证明：同一拍内，任一 bank 最多被访问两次（或两次读、或两次写、或一读一写），恰好落在两个端口上。因此**正常情况下不存在同 bank 端口冲突，无需在同 bank 上再做仲裁**。

| 通道 | 用途 | 优先级/说明 |
| --- | --- | --- |
| 读通道 R1 | 流水线字读 | 每个请求都要用，关键路径，不能被抢占 |
| 读通道 R2 | victim 整行读 | 仅在未命中且 victim 为脏时发生 |
| 写通道 W1 | 命中单字写 | 可顺延一拍，由 Stage2 Stall 保持请求 |
| 写通道 W2 | 填充整行写 | 未命中关键路径，延迟它会反压内存，优先级高于 W1 |
| 清零通路 | victim 清 valid | 只写有效位存储体，与数据体读写不冲突 |

关于 W1 与 W2：当命中写（W1）与填充写（W2）同拍、且恰好落在同一个 bank 时，**W2 优先，W1 顺延到下一拍**，并由 Stage2 Stall 保持该写请求不丢。在 TDP 存储体下该情形不会出现，此规则仅作为最坏情况的兜底；若后续因面积/功耗改用单端口或 1R1W 的低成本存储体，可启用附录 15.2 的备选仲裁表。

### 5.6 复位与初始化

DCache 采用**异步低有效复位**。`rst_n` 拉低时立即清除本地有效状态，无需等待时钟上升沿。

- **CacheMem** 的所有行都将 `valid` 和 `dirty` 清零。`tag` 和 `data` 无须清零，复位后允许保留旧值或为未知值。只要 `valid=0`，该行就不能命中，也不能触发脏行写回。后续 W2 填充时写入新的 tag 和整行数据，并更新 valid 和 dirty。
- **流水线与响应队列**清除请求有效位、写旁路有效位和待执行的 WBB push 标志，清空读写响应队列及其输出有效位。
- **MSHR 与 WBB** 释放全部本地资源。MSHR 条目回到 IDLE，清除请求 Slot、FillData 槽的占用和全部 Way Lock。WBB 的 DataSlot 与 Track 全部空闲。替换策略恢复到 §10.5 规定的初值。

---

## 6. CPU 请求流水线

### 6.1 流水线阶段划分

**Stage1** 接收请求，驱动同步读端口 R1。**Stage2** 使用已保存的请求和读出的数据，判断命中、合并、分配或等待。两级之间只有一个请求寄存器，记其有效位为 `s2Valid`。

### 6.2 Stage1 接收与读取

接收沿保存地址、读写类型、`size`、`wData`、`wMask` 和 `id`。地址可拆成 tag、index、wordOff 和块地址保存。Stage1 只用 index 和 wordOff 发起 R1 读取。MSHR、WBB 各有一路面向 Stage2 的查询。Stage1 不为正在输入的请求检查 Entry、Slot、Way Lock、写回冲突或响应队列空间。

```text
accept     = cpu.valid && cpuReady
r1Enable   = accept || s2Stuck
r1Index    = s2Stuck ? s2Index   : cpuIndex
r1WordOff  = s2Stuck ? s2WordOff : cpuWordOff
```

Stage2 冻结时 `accept=0`，R1 持续刷新原请求的数据。原请求可以提交时，R1 可在同一沿采样新请求的地址。没有接收也没有冻结时，R1 不发起读取。

### 6.3 Stage2：命中判断与执行

Stage2 将锁存的 tag 与各路读出的 tag 并行比较，且要求该路 valid 有效、**且该路未被 Way Lock 锁定**，得到 wayHits。只要任一路命中即为命中，并给出命中路。

> **命中判断的基础规则：** 某路的命中条件为该路 valid 有效、tag 匹配、且 `!wayLocked(该 set, 该路)`。`wayLocked` 参与命中判断，是为了让正在被淘汰或正在被 MSHR 填充/重放的路对命中判断不可见（其副作用见 10.4 与 13 章）。

Stage2 用锁存的请求并行查询 Cache、MSHR 和 WBB。只有 `commit=1` 时，以下动作才会生效。

若 Cache 命中且为读，则从命中路数据体中取出对应字送往读响应（读请求的 `size` 只用于对齐检查，数据由上层按地址选取）；若 Cache 命中且为写，则驱动带字节掩码的单字写端口，并在本拍产生写响应。

若 Cache 未命中，Stage2 先查是否已有同一行的 MSHR 条目。已有条目且可合并时，把请求追加到该条目的 Slot 链表尾部。已有条目但暂时不能合并时，冻结当前请求并逐拍重查，禁止为同一行重复分配。只有未命中 MSHR 且资源足够时，才分配新条目、选出 victim 路，并在 victim 有效且脏时预留 WBB（见第 8 章）。

### 6.4 命中读流程与时序

无冻结时，接收沿发出 R1 读取，下一拍 Stage2 完成命中判断并将数据和 ID 推入读响应队列。CPU 实际取走响应的时间还取决于队列延迟和反压。

### 6.5 命中写流程与时序

无冻结时，接收沿发出 R1 读取，下一拍 Stage2 选中命中路。在提交沿，W1 按字节掩码更新数据并置脏，同时写响应入队。CPU 在写响应握手时确认完成。仅接收写请求不会产生写响应。

### 6.6 写后读冒险与旁路

写命中提交与下一笔读请求的 R1 读取可能同沿访问同一字。读口可能采到写前值。提交沿保存命中写的组号、路号、字偏移、写数据和字节掩码。下一拍命中读若访问同一组、同一路、同一字，按掩码把写入的字节合并到读出值中。

```text
   rdData(hitWay) ----+
                      +----> [MUX] ----> cpuReadResp.rData
   wrWordData --------+                 ^
                                        |
                                  conflictHit
```

由于旁路按字节掩码把上一拍写数据合并到读出的字上，无论存储体是读优先还是写优先，结果都一致，从而消除了实现不确定性。

需要区分的是，这里讲的是 **CPU 流水线内部的写后读旁路**；MSHR 重放时的"填充数据 + 前序写"合并是另一条独立通路，也按字节掩码合并，见 7.11。

### 6.7 命中路径的优先级

**同一响应通道内，Hit 优先于 Replay。** 目标是降低命中延迟。若一笔命中读本拍入队，重放读保持，等下一次有机会再入队。写通道同理。两个通道独立，命中读和重放写可以同时入队。多个 MSHR Entry 之间仍按 §7.12 轮询。

持续的同类命中可能让已经填充的请求长时间等不到重放。等待期间须保持重放载荷、Entry 和 Way Lock。当前接受这项取舍，不对 Hit 与 Replay 做轮询，也不设置强制抢占阈值。

### 6.8 Stage2 冻结（Stall）

如果已接收的请求当前无法提交，Stage2 逐拍重查 §11.2 的条件。

- 保持该请求的所有字段及有效位，拉低 `cpuReady`。后续请求不能越过它。
- 该请求不触发 W1、清 valid、R2、WBB 预留、MSHR 分配或合并、命中响应入队或 `onHit`。
- R1 每拍重读当前请求的组和字。冻结期间可能发生填充、解锁或写回完成，恢复时使用最新的读结果和资源状态。
- 已有的内存请求与响应、W2、`onFill`、重放、响应出队和此前已预留的 WBB push 按各自条件继续。不能因当前请求冻结而取消这些动作。

首次满足条件的上升沿只提交一次。该沿若有新请求握手，直接用新请求替换流水寄存器中的旧请求。

---

## 7. MSHR

### 7.1 作用

> v2.1 使用共享 Slot 池和动态 Entry，允许 FILL 期间追加读请求。与 v2 的差异见 7.15，完整契约见 [MSHR共享Slot架构设计文档](MSHR共享Slot架构设计文档.md)。

MSHR 是未命中处理的枢纽。它把一条 Cache 行上的未完成访问集中管理：登记未命中、合并同行的后续请求、向内存发起整行读、等数据返回后填入 Cache，最后按原始顺序把每个请求的结果重放给 CPU。由于同一行只发一次内存读，MSHR 既省带宽又提高了并行度。

### 7.2 Entry 与 Slot 结构

每个有效 Entry 对应一条正在处理的 Cache 行，每个 Slot 记录一笔 CPU 请求。最多 16 个 Entry 共用 16 个 Slot，同行的请求按到达顺序追加到链尾。采用共享 FillData 后，Entry 在内存读响应握手时取得一个数据槽，保存其下标。该行的原始数据和请求链表一直保留到 Entry 释放。

Entry 的主要字段如下：

| 字段 | 含义 |
| --- | --- |
| valid | 该条目是否有效 |
| tag / index | 该行在 Cache 中的标识（命中判断/填充用） |
| allocWay | 为该行分配的 Cache 路 |
| fillSlot | 本条目在共享 FillData 池中的槽号，仅在 FILL（含重放）期间有效 |
| headSlot / tailSlot | 本条目在共享 Slot 池中的链表头、尾下标 |
| state | 条目状态：IDLE（空闲）/ SEND（已分配待发送）/ MISS_WAIT（已发送待响应）/ FILL（填充与重放中） |
| replayCnt | 当前重放到第几个 Slot |
| validCnt | 本条目共有多少个需要重放的 Slot |
| hasWriteSlot | 本条目是否含写请求（决定填充时的 dirty） |
| wbSlotIdx | 淘汰脏行时预留的 WBB DataSlot 号，仅用于后续 push |

Slot 的主要字段如下：

| 字段 | 含义 |
| --- | --- |
| valid | 该槽位是否有效 |
| isWrite | 该请求是读还是写 |
| wData | 写数据 |
| wordOff | 请求在行内的字偏移 |
| respID | 返回给 CPU 时使用的请求 ID |
| wMask | 写字节使能（读 Slot 忽略，写 Slot 必须非 0） |
| next | 同一 Entry 中下一个 Slot 的下标，链尾无后继 |

注意：MSHR 条目不区分"读条目/写条目"，读写只由 Slot 记录。因此同一行上的读与写可以合并进同一条目。此外，多个 MSHR 条目可以指向不同的行并行处理，从而提高内存级并行度。

### 7.3 状态机

每个 Entry 维护一个独立状态机，在四个状态间迁移：IDLE（空闲，等待分配）、SEND（已分配，正尝试把读请求送上总线）、MISS_WAIT（读请求已被总线接受，等待内存响应）、FILL（内存数据已到，正在填充与重放）。迁移关系为：

- IDLE 在被分配时转入 SEND；
- SEND 在"本条目的读请求被总线接受（握手成功）"时转入 MISS_WAIT；
- MISS_WAIT 在对应读响应 `memReadResp_valid && memReadResp_ready` 握手时转入 FILL。只看到 valid 时仍处于 MISS_WAIT；
- FILL 在尾 Slot 重放握手且同拍没有向本条目追加读请求时回到 IDLE，归还整条链表的 Slot。若同拍追加了读请求，条目保持 FILL，Way Lock 继续有效。

```text
          分配条目              总线接受              内存响应
  IDLE ------------> SEND ----------------> MISS_WAIT --------> FILL
    ^                                                            |
    |                    重放完成                                 |
    +------------------------------------------------------------+
```

总线繁忙时，已分配的条目可以停留在 SEND 等待发送。此时和发出读请求后的 MISS_WAIT 阶段都允许合并同行读写请求。进入 FILL 后，填充行的写入内容已经确定，只允许追加读请求。

### 7.4 命中判定

有效 Entry 的 tag 和 index 都与请求匹配时，`hitInMshr=1`。同一行内不同字的请求可以匹配同一个 Entry。能否追加 Slot 还取决于该 Entry 的状态、当前请求的读写类型和全局 Slot 池的剩余空间。

Stage2 用已锁存的地址和读写类型查询 MSHR，按本拍沿前状态计算 `canMerge`（见 §11.2）。等待期间即使同一行从 MISS_WAIT 进入 FILL 或 Entry 释放，也必须用当前状态判断。若已解锁并命中 Cache，直接走命中路径。

若 Stage2 提交与内存读响应握手同拍，沿前仍为 MISS_WAIT 且有空 Slot 时，读写都可以合并。该拍追加的写参与本次填充和 dirty 计算。从下一拍进入 FILL 起，只允许追加读请求。

### 7.5 合并与分配规则
下表针对 Stage2 的 Cache Miss。任一响应队列满或 WBB 有同址冲突时，当前请求先冻结。
| 情形 | 条件 | 行为 |
| --- | --- | --- |
| 命中且可合并 | 命中条目且全局有空 Slot。SEND 和 MISS_WAIT 允许读写，FILL 只允许读 | 追加到该条目链表尾部 |
| 命中且不可合并 | 已命中条目，但全局 Slot 池已满，或条目处于 FILL 且当前请求为写 | Stage2 保持请求并逐拍重查 |
| 未命中且资源可用 | 未命中 MSHR，有空 Entry、空 Slot 和可用 way，无同址写回，若 victim 有效且脏则 WBB 预留成功 | Stage2 分配新条目 |
| 未命中且资源不足 | 未命中 MSHR，分配所需资源不足或有同址写回 | Stage2 冻结，见第 11 章 |

分配和合并都只使用沿前空闲资源，每拍最多提交一笔。若本拍最后一个 Slot 被用掉，同沿仍可接收下一笔。下一拍若该请求命中 Cache 就直接提交，若需要 Slot 就在 Stage2 等待。

### 7.6 Slot 排序

v2.1 中同一 Entry 的 Slot 通过共享池链表按到达顺序串联，重放按链表顺序处理；共享 Slot 的物理下标不表示请求顺序。

### 7.7 向内存发起读请求

新条目在 Stage2 被分配后立即进入 SEND 状态，并尝试把整行读请求送上内存读通道。由于总线可能繁忙，发送与分配解耦：

- 多个处于 SEND 的条目可能同时想发送，需要一个**发送仲裁器**。本设计采用简单的**低位下标优先**（即优先级编码），因为 MSHR 规模小、发送频率低，暂时不担心饥饿；若后续扩展 MSHR 条数，可改为轮询。
- 被选中的请求一旦驱动到总线上，**其结果必须锁存到被总线接受为止**（不可抢占）：即无论仲裁器如何在多个待发条目间选择，正在占用总线的那个请求的载荷不能改变，直到握手完成。这由发送仲裁器输出到总线之间的保持寄存器保证。
- 条目"属于本条目且握手成功"是转入 MISS_WAIT 的唯一条件；由于多个 SEND 条目可能同拍存在，该条件必须带"本条目即被选中者"的限定，否则会出现"未被选中的条目误以为已发送"而丢失请求。
- 若总线持续繁忙，条目停留在 SEND；这不直接反压 `cpuReady`。只有当条目因长期发不出去而被 Slot 填满时，才可能间接导致 `cpuReady` 拉低。
- 内存读请求的地址为该行的块对齐地址，ID 取该条目的位次并零扩展到总线 ID 宽度。

### 7.8 内存响应与填充

**共享 FillData。** 等待内存返回期间，Entry 只需记录请求和目标路。将原始返回行集中到 4 个共享数据槽后，最多仍可发出 16 笔在途读请求，同时处于 FILL（含重放）的 Entry 最多有 4 个。按 64B 一行计算，原始行存储量从 16 × 64B = 1024B 降到 4 × 64B = 256B。这个数字只计算数据位，实际面积还取决于控制逻辑和读写端口。

分配 Entry 和发送读请求时都不预占数据槽。内存可以乱序返回，4 位读 ID 始终指向 Entry。读响应握手时，MSHR 把原始行写入一个空闲数据槽，并将 2 位槽号记入对应的 Entry。下文的 `fillData` 指该 Entry 通过 `fillSlot` 读到的原始行。

若沿前 4 个数据槽都已占用，MSHR 拉低 `memReadResp_ready`，内存保持响应 ID 和整行数据。等待期间该 Entry 仍按 MISS_WAIT 规则接收同行读写合并。已有 Entry 的填充和重放继续推进。只有最后一个 Slot 重放握手且同拍没有追加读请求时，才随 Entry 一起归还数据槽，下一拍可复用。具体边沿示例见 [共享 MSHR 规格 §8.4、§13.6](MSHR共享Slot架构设计文档.md)。

在 `memReadResp_valid && !memReadResp_ready` 期间，ID 和整行数据由内存保持。等待中的 Entry 仍可按 MISS_WAIT 规则合并写，包括响应最终握手的同一沿。握手后，W2 在原始行的副本上按顺序叠加所有写。读重放使用未修改的原始行，仅叠加该读之前的同字写。FILL 期间追加的读不再申请数据槽。

补充接口约定：MSHR的`fill_en`承担valid语义，`fillReady`承担ready语义；只有二者同时有效才接受填充。`fill_en && !fillReady`时必须保持en以及tag/index/way/dirty/整行数据，直到握手，新候选不得替换挂起填充。

设计基于PPA不要求为fill增加独立仲裁器；每拍最多接受一笔fill，spec不规定低下标优先或轮询顺序。参考模型的低下标选择仅是模型实现选择，不能作为DUT的强制顺序。每拍一个响应不排除反压下存在积压；若仍接受后续响应，必须保留各自填充义务，不能丢失、重复或提前重放，有限待填充集合在下游持续允许时最终完成。

### 7.9 mergedData 合并规则

填充进 Cache 的数据并非 `fillData` 原样，而是把条目内所有写 Slot 按到达顺序合并到 `fillData` 上得到的"合并数据"。每个写 Slot 携带 `wMask`，只更新对应字中被选中的字节；同一字上的多次写按字节覆盖，未被任何写选中的字节保留 `fillData` 原值。

### 7.10 Fill 的 dirty 规则

填充时该行是否置脏，取决于本条目内是否存在写请求，即"填充且存在写 Slot"才置脏；若本条目全是读请求，则填充后该行是干净的。不能用"是否填充"直接当作 dirty，否则纯读未命中也会错误地把行标脏。

### 7.11 Replay

Replay 在 FILL 状态下进行。先通过 W2 把合并后的整行写入 Cache，从填充握手的下一拍起，该 Entry 才能参与重放仲裁。每次重放握手将一个 Slot 的响应送入对应的 CPU 响应队列。

v2.1 允许 FILL 期间追加只读 Slot；若尾 Slot 重放与追加发生在同一拍，Entry 延迟释放，Way Lock 保持到 post-tick 确认 Entry 实际无效后再清除。下面为重放数据视图规则：

对读 Slot，返回的数据来自"`fillData` + 该 Slot 之前的同字写"的合并视图，而**不是**去读 Cache：因为此时 Cache 中已是所有写合并后的最终值，若直接读 Cache，读请求就会看到位于它之后的写在程序语义上"穿越"过来的值，违背顺序。为此在条目内部做旁路：从左到右依次把该 Slot 之前的写 Slot 按 `wMask` 合并到 `fillData` 对应字上；前序写未选中的字节保持原值。对写 Slot，只需返回写响应（其写数据早已在填充时合并进 Cache），不再重复写 Cache。

```text
  W2 填充握手
        |
        v
  按链表顺序重放，每次握手后检查是否还有待处理的 Slot
        |
        +-- 还有后继或同拍追加了读请求 → 保持 FILL 和 Way Lock，等待下次重放
        |
        +-- 尾 Slot 已握手且同拍无追加 → 归还全部 Slot，释放 Entry 和 Way Lock
```

与字节掩码相关的重放规则可以整理为：

| 场景 | 规则 |
| --- | --- |
| 同一字上多次掩码写 | 按到达顺序逐字节覆盖，未被任何写选中的字节保持 `fillData` 原值。 |
| 读位于掩码写之前/之后 | 读只看到它之前 Slot 的写；之后的写不能穿越到该读结果中。 |
| 内存响应与带掩码 merge 同沿 | 新 Slot 纳入随后的 fill 和 replay，不能按旧 Slot 数合成最终行。 |
| 命中写后紧接同字读 | 旁路把上一拍写数据按 `wMask` 合并到读字，不是整字替换。 |
| 写入字节值等于旧值 | 仍算写请求，置 dirty，不能因数值相等清除写义务。 |

### 7.12 多 Entry Replay 轮询

多个 Entry 都已完成填充且有待重放的 Slot 时，仲裁器每拍最多选中一个 Entry。该 Entry 内按请求到达的链表顺序重放。若下游反压，保持当前 Slot 的响应，直到握手。每次握手后，轮询从该 Entry 的下一个位置开始。即使本拍刚好向该 Entry 追加了读请求，下一次重放也要参与轮询。

### 7.13 条目释放

条目在其所有 Slot 都重放完毕后释放：v2.1 当重放位置到达当前有效 Slot 链表末尾且该 Slot 完成握手、且同拍没有向该 Entry 追加新 Slot 时，清除条目并沿链表归还全部 Slot，回到 IDLE；Way Lock 在 post-tick 条目确认释放后清除（见 10.4）。释放后该 Entry 指针可被后续未命中重用。

### 7.14 与命中路径的关系

从分配到最后一次重放完成，Way Lock 使该路不能命中 Cache。即使 W2 已经写入整行，同行读请求仍须按 7.5 追加到已有 Entry，排在先前的请求之后。若共享 Slot 池已满，读请求也要等待。同行写请求在 FILL 期间等待，直到条目释放、路解锁后再判断 Cache 命中。

### 7.15 v2.1 共享 Slot MSHR 修改汇总

v2.1 以 [MSHR共享Slot架构设计文档](MSHR共享Slot架构设计文档.md) 为共享 MSHR 的完整契约，相对 v2 的主要修改为：

| 项目 | v2 基线 | v2.1 |
| --- | --- | --- |
| Slot 组织 | 固定 `4 Entry × 4 Slot`，每 Entry 内嵌数组 | 全局 `MSHR_SLOTS=16` 共享池 + 链表 |
| Entry 组织 | 固定 4 个 Entry | 动态 Entry，上限 `MSHR_MAX_ENTRIES=16`，每个有效 Entry 至少1 Slot |
| 顶层匹配 | Stage1 预查，Stage2 重查 | Stage2 使用一路地址和读写类型查询，冻结时逐拍更新结果 |
| FILL 期间追加 | 不允许 | 允许只读 Slot 追加；写 Slot 仍不可合并 |
| Slot 顺序 | 按下标从低到高 | 按链表到达顺序 |
| 尾 Slot 重放与追加同拍 | 无此情况 | 延迟释放 Entry；Way Lock 在 post-tick 条目失效后清除 |
| ID 宽度 | Entry 位次2位 | Entry 位次4位（`log2(16)`），Slot 下标4位仅内部使用 |
| 内存读 ID | Entry 位次零扩展到4位 | Entry 位次4位（零扩展/截断规则不变） |
| 填充存储 | 每 Entry 一份，共 4 份 | 16 个 Entry 默认共享 4 份，池满时保持内存读响应。16 份独占配置用于对照 |

其余 SEND 状态、发送保持、内存响应/填充保持、重放数据历史视图、条目级轮询和 Way Lock 语义沿用 v2，具体 corner 定义以共享文档为准。

---

## 8. WriteBackBuffer

### 8.1 作用

> **v2.1 修改**：v2.1 将 v2 的“4 个槽同时保存地址与整行数据直到写响应”拆为 `WBB_DATA_SLOTS=4` 数据槽池 + `WBB_TRACK_ENTRIES=16` Track 表；数据槽在发送握手后立即释放，Track 保留到 memWriteResp；完整契约见 [WBB数据槽与Track架构设计文档](WBB数据槽与Track架构设计文档.md)。

当发生未命中且需要替换一个脏行时，必须先把脏行写回内存，才能让新行占用该路。若让 Cache 停下来等写回完成，会严重拖慢处理。WBB 的作用就是**接管脏行的写回**：把被替换的脏行暂存进缓冲，由缓冲在后台异步写回内存，Cache 本身则可立即继续处理新行的填充。为在"淘汰动作发生的当拍"就保证脏数据有地方安置，WBB 还提供**槽位预留（reserve）**能力。

### 8.2 结构

v2.1 将原缓冲条目拆成两类资源：**DataSlot（4个）**只保存整行数据（reserved/loaded/owner），生命周期为 `reserve → push → send 握手`；**Track（16项）**保存写回地址、状态（occupied/reserved/loaded/issued）和 DataSlot 指针，从 reserve 保留到 memWriteResp；写请求 ID 使用 Track 下标（4位），DataSlot 号仅用于 push。下面 v2 原结构说明保留作差异背景，v2.1 详细规则见 8.9。

| 字段 | 含义 |
| --- | --- |
| valid | 该缓冲是否已装载有效数据 |
| reserved | 该槽位已被某个未命中预留、但数据尚未写入 |
| addr | 写回地址（块对齐） |
| data | 整行数据 |
| issued | 是否已向内存发出写回请求 |

### 8.3 状态编码与生命周期

缓冲条目的生命周期为：**预留（写 addr）→ push（写 data、置 valid）→ memWriteResp（释放）**。其中：

- **预留**：在淘汰动作发生的当拍，选出一个空闲槽位并置 `reserved=1`，同时写入 victim 的地址；`valid` 仍为 0。
- **push**：下一拍（victim 整行数据从读通道 R2 返回后），把整行数据写入该槽位，置 `valid=1`、清 `reserved`。此后该槽位的所有权移交 WBB，MSHR 不再干预。
- **释放**：收到内存写响应（`memWriteResp`）握手后，清 `valid`，槽位变为空。ID 不释放——因为 valid 已清零，该条目只需等待下一次覆盖。

槽位的"占用"与"空闲"判定必须**同时计入 `valid` 与 `reserved`**：选择空闲槽时需要跳过 `reserved`，判断"满"时也需要把 `reserved` 计入。否则会出现两个未命中预留到同一槽位（双占）或把已预留的槽位当成空闲。

### 8.4 预留机制

并非所有未命中都需要预留：**只有 victim 为脏行时才需要**（写回缓冲模块本身只为脏行服务，干净行直接放弃、被替换即可）。预留成功与否，决定淘汰动作能否发生：

- 淘汰动作的使能为 `doAllocate && wbReserveSuccess`。
- 预留成功时，才执行"清 victim 的 valid、分配 MSHR 条目、置 Way Lock、读出 victim 整行"这一组动作。
- 预留失败时，**整组动作都不做**：victim 的 valid 保持为 1、脏数据仍留在 Cache 中，请求留在 Stage2 进入冻结，等 WBB 有空位后再重试。

这样设计保证了"要么脏数据被安全安置、要么一切照旧"，不会出现"valid 已清而脏数据无处安放"的丢数据。

### 8.5 替换写回流程与时序

发生未命中需要替换脏行时，时序如下：Stage2 判定未命中，组合选出 victim，并按 §10.4 的属性查询并行确定 evictDirty；同拍组合准备"Way Lock、WBB 预留+写 addr、清 valid、分配 MSHR、读 victim 整行"；在 Stage2 的下一时钟沿，这组动作**原子生效**。之后某一拍整行数据从 R2 返回并 push 进预留槽；再之后某一拍 WBB 轮询选中该槽位、发出内存写请求并置 issued；最终收到内存写响应后槽位释放。

### 8.6 发送仲裁

当同时存在多个"有效且等待发出（valid=1 且 issued=0）"的缓冲条目时，由轮询仲裁器决定每拍发出哪一个，以保证公平、避免低优先级条目被长期饿死。v2.1 中按 Track 轮询候选 `occupied && loaded && !issued`，send 握手时写 ID 为 Track 下标并立即释放对应 DataSlot；若 ready=0 必须保持当前 Track 的地址、数据和 ID，不因新候选或轮询指针变化替换。

### 8.7 同地址顺序保证

存在一个隐蔽但重要的风险：被替换脏行的写回可能尚未完成，而针对**同一地址**的新未命中却已经开始从内存读回数据。如果内存先返回了读数据，就会用旧数据覆盖掉尚未写回的新数据，破坏顺序。

Stage2 用当前请求的块地址与全部 occupied Track 比较，覆盖 RESERVED、LOADED 和 ISSUED。Cache 未命中且 WBB 同址时，等待写响应握手并在下一拍重查。即使前一笔淘汰在本请求接收沿才创建预留，本请求到达 Stage2 时也能看见该 Track。等待期间禁止为同一行提早发读，见 §12.3。

### 8.8 满与 reserved 的判定

`reserveOk = freeTrack && freeDataSlot`，`full = !reserveOk`。当拍释放的资源下一拍才能用于预留。仅当 Stage2 需要替换有效脏行时才要求 `reserveOk`。WBB 已满仍允许 Cache 命中、无同址冲突的合并以及使用无效路或干净路的新分配。

### 8.9 v2.1 数据槽/Track 解耦 WBB 修改汇总

v2.1 以 [WBB数据槽与Track架构设计文档](WBB数据槽与Track架构设计文档.md) 为共享 WBB 的完整契约，相对 v2 的主要修改为：

| 项目 | v2 基线 | v2.1 |
| --- | --- | --- |
| 槽位组成 | 4个槽，每槽同时保存 addr+512b 整行数据 | `WBB_DATA_SLOTS=4` 数据槽 + `WBB_TRACK_ENTRIES=16` Track |
| 数据生命周期 | `reserve → push → memWriteResp` 都占数据槽 | 数据槽 `reserve → push → send 握手` 后立即释放 |
| 地址/状态生命周期 | 与数据槽一致，写响应后释放 | Track 从 reserve 保留到 `memWriteResp` |
| 写请求/响应 ID | 槽位下标（2位） | Track 下标（4位，`wbbTrackIdWidth=log2(TRACK_ENTRIES)`） |
| 预留返回号 | 槽号 | DataSlot 号（仅用于 push，不是写响应 ID） |
| 同地址查询 | 扫描原4槽（valid/reserved） | Stage2 单路扫描全部 occupied Track（RESERVED/LOADED/ISSUED） |
| 满/预留条件 | 4槽均不可用 | `reserveOk = freeTrack && freeDataSlot`；同拍释放不旁路同拍 reserve |
| 写并发能力 | 最多4笔在途写 | 最多 `WBB_TRACK_ENTRIES=16` 笔在途写（受总线 ID 空间限制） |
| 严格 push | 预留下一拍 push | 保持 strict 模式；可选延迟 push 仅作为验证配置 |

v2.1 WBB 不改变同址唯一与同址顺序、预留失败整组回退、轮询发送保持、内存写响应释放等外部语义；DataSlot 的加载、释放、Track 状态与地址查询的详细边沿规则见共享文档第 6–10 章。RTL 落地前需确认 `WBB_DATA_SLOTS`/`WBB_TRACK_ENTRIES` 参数拆分、Track ID 与顶层接口宽度以及验证环境写并发上限。

---

## 9. Response Queue

### 9.1 必要性

CPU 响应有两个来源：命中路径（Stage2 产生）与 MSHR 重放路径。若让它们直连顶层响应端口，当 CPU 因自身原因暂时无法接收响应时，响应就会丢失；同时两个来源直接对接也会造成多驱动冲突。因此需要响应队列：先把响应压入队列，再由队列按流式协议交给 CPU。

### 9.2 结构

读响应与写响应各用一条独立队列（因为二者数据类型不同）。两条队列的深度均可参数化，当前取 4（深度只是参数示例）。每条队列都是一个先进先出缓冲，**每拍只有一个写口**：命中响应与重放响应都向其推入，队首向 CPU 弹出。

```text
   命中响应 --+
              +--> push --> [ 读响应 FIFO ] --pop--> cpuReadResp
   重放响应 --+                    |
                                   +--> 满 --> 阻止有效 Stage2 请求提交

   命中响应 --+
              +--> push --> [ 写响应 FIFO ] --pop--> cpuWriteResp
   重放响应 --+                    |
                                   +--> 满 --> 阻止有效 Stage2 请求提交
```

### 9.3 规则

读写响应队列各自保存响应，命中与重放的仲裁见 §6.7。Stage2 仍采用联合反压。任一队列满时，有效的 Stage2 请求保持，另一条有空间的队列仍可接收对应的重放响应。两条队列均允许 CPU 按各自握手取走响应。

如果队列已满但 Stage2 为空，允许再接收一笔请求。若下一拍队列仍满，Stage2 保持这笔请求，直到两条队列都有空间才提交。队列满本身不会让一个空闲的流水寄存器拒绝接收。

---

## 10. 替换策略

### 10.1 接口抽象

替换策略被抽象为一个可插拔模块：allocWay 根据组号与当前 Way Lock 状态选出候选替换路；allocWayMatches 查询同一候选路是否满足给定的逐路属性；onHit 和 onFill 分别在命中、填充时更新策略状态。属性查询与路号查询必须依据同一拍状态和同一偏好顺序，不能各自选择不同的路。Cache 顶层通过工厂在编译期注入具体策略，从而在不改动主体逻辑的前提下切换算法。策略内部通常为每个组维护独立的状态（如顺序队列、PLRU 树位等）。

### 10.2 候选策略

v2.1 的 DCache 默认使用 **Tree-PLRU**，也支持显式选择 FIFO 或 LRU。C++ 顶层通过模板选择策略，gem5 通过 `--dcache-policy` 指定该侧的策略。固定资源和共享资源配置使用相同的默认值。随机策略留待后续补充。

- **FIFO**：每 set 一个 way 顺序队列，填充时把该路移到队尾；命中不改变顺序。
- **LRU**：同上，但命中也会把该路移到队尾（队首即最久未使用）。
- **PLRU（tree-PLRU）**：每 set 一棵完全二叉树，内部节点共 NUM_WAYS−1 位（堆式编号 1..NUM_WAYS−1，叶子编号 NUM_WAYS+way）。`bit(node)=0` 优先左子树、`1` 优先右子树；访问某路时把它到根路径上的每一位都置为指向"远离该路"的一侧。复位时全部为 0，因此初始偏好序为 0,1,…,NUM_WAYS−1，与 FIFO/LRU 一致。

### 10.3 onHit / onFill 契约

- **onHit**：在 Stage2 命中且实际提交的那一拍触发，参数为 `s1Index`（命中的组）与 `hitWay`（命中的路），语义为"该路刚被访问"。命中读与命中写都应触发。
- **onFill**：在填充写 Cache 的那一拍触发，参数为 `index` 与 `allocWay`，语义为"该路刚被填充"。

以上是主数据通路与策略之间的接口契约；策略内部的具体实现细节可后续补充。

### 10.4 victim 选择与 Way Lock

选择 victim 时，首先优先使用该组中"尚无效（空）且未被锁定"的路；若有多个这样的路，必须选择 **way 下标最低**的一路，此时不按替换策略的偏好顺序选择。例如 way0 已锁定、way1 与 way3 均无效且未锁定时，应选择 way1。若无这样的路，才交由替换策略给出候选。若所有路都被锁、或既无空路又无可替换路，则需要分配新路的请求在 Stage2 冻结。

**候选的产生方式（必须满足）：** 策略必须在**自身的偏好顺序**中**先剔除本拍被 Way Lock 锁定的路**，再取剩余顺序中最靠前的一路——即"最该被替换且当前可用"的那一路。实现不得退化为"从策略候选开始按 way 编号向后扫描"：后者会丢掉策略的年龄/树偏好语义，使 FIFO/LRU 在最老路被锁时可能淘汰一条比它新得多的行。例如 FIFO 顺序为 `[2,0,3,1]` 且 way2 被锁时，候选必须是 way0（次老），而不是按编号相邻的 way3。PLRU 同理：在树偏好序中剔除锁定叶子，若首选子树已无未锁叶子则回退到同父的另一支，再逐层向上回退。

**写回属性与替换路号并行产生（当前采用的优化）：** Stage2 的控制路径不必先等待最终 victimWay 编码，再按路号串行读取 valid/dirty。先对每一路计算当前状态的有效脏属性，再由策略在同一候选选择条件下直接给出该属性。定义如下：

```text
dirtyValid[w] = curValid[w] && curDirty[w]
policyWay    = allocWay(setIndex, lockMask)
policyDirty  = allocWayMatches(setIndex, lockMask, dirtyValid)
hasEmpty     = 存在 valid=0 且未锁的路
hasVictim    = 存在可选受害路
victimWay    = 有空路时取原空路候选，否则取 policyWay
evictDirty   = hasVictim && !hasEmpty && policyDirty
```

curValid/curDirty 使用当前组的当前状态，不能换成可能过时的流水快照。policyDirty 描述策略候选的属性；有空路时最终 victim 优先取空路，因此必须用 !hasEmpty 屏蔽写回。没有可选路时 hasVictim 屏蔽写回，条目不能分配。有可选 victim 时，上式与“所选 victim 有效且脏”表达同一写回条件。

FIFO/LRU 的属性查询按顺序位置产生首个未锁候选的选中条件，将该位置对应的 dirtyValid 合并输出；路号仍由原 allocWay 产生。默认属性查询可取 dirtyValid[allocWay(...)]，当前 PLRU 使用该默认方式，不能据 FIFO 综合结果声称所有策略均获得并行化收益。全锁时策略属性查询与路号查询保持相同默认候选，但其结果不得用于发起淘汰。

这一组织不改变空路优先、替换顺序维护、Way Lock、请求拍数和淘汰原子性。WBB 预留、victim 整行读取使能及资源不足导致的冻结均使用 evictDirty；地址仍来自最终 victimWay 对应的原行。

实现及实验边界见 [DCACHE-PPA-002](../DebugNote/DCACHE-PPA-002_并行写回判断优化尝试.md)，本节不把综合收益当作功能验证或物理签核结论。

**Way Lock 的生命周期与 MSHR 条目严格一致**：从 MSHR 分配该条目的那一刻置位（置位对象为该条目的 `allocWay`），一直到条目释放（尾 Slot 重放握手且同拍未向本条目追加读请求）才清除。之所以不能在"填充写完成"时提前释放，是因为会引发二次释放 bug：假设条目 0 填充完某路后立即清锁，随后条目 1 可能又选中该路并重新置锁，而当条目 0 真正释放时若再次清锁，就会把条目 1 的锁误清，导致该路在条目 1 仍在使用时被替换策略再次选中，造成数据错乱。因此锁的释放必须与条目的释放一一对应。

```text
   MSHR 分配条目  ──置位──►  WayLock[set][allocWay] = 1
         │
         │（MISS_WAIT / SEND / FILL 全程保持锁定）
         ▼
   条目释放（重放完成）──清除──►  WayLock[set][allocWay] = 0
```

**Way Lock 与同行合并。** Way Lock 在条目存活期间屏蔽该路的 Cache 命中。同行请求能否追加由 MSHR 判定。SEND 和 MISS_WAIT 允许读写合并，FILL（含重放）只允许追加读请求，三者都要求全局有空 Slot。尾 Slot 重放握手与同行读追加同时发生时，继续保持锁定（见 12.7）。

### 10.5 复位值

替换策略的状态在复位时应有确定初值：FIFO/LRU 的顺序队列初始化为 0、1、…、NUM_WAYS−1；PLRU 的全部树位置 0（初始偏好序同样是 0..NUM_WAYS−1）。随机策略的复位值在实现时另行规定。

---

## 11. 反压、Stall 与仲裁

### 11.1 cpuReady 的精确条件

正常运行时，`s2Valid` 是沿前流水寄存器的有效位，`s2Stuck` 已包含 `s2Valid` 条件。`commit` 作用于上一笔已保存的请求，`accept` 作用于 CPU 当前提供的请求。

```text
commit      = s2Valid && !s2Stuck
cpuReady    = !s2Valid || commit       // 等价于 !s2Stuck
accept      = cpu.valid && cpuReady
s2ValidNext = (s2Valid && !commit) || accept
```

| 沿前 Stage2 | cpuReady | 本沿动作 | 沿后 Stage2 |
| --- | --- | --- | --- |
| 空 | 1 | 有新请求则接收 | 新请求或空 |
| 有请求，可以提交 | 1 | 提交旧请求，同沿可以接收下一笔 | 新请求或空 |
| 有请求，不能提交 | 0 | 不提交、不接收，R1 重读原请求 | 仍保存原请求 |

`cpuReady` 不依赖新请求的地址、读写类型或 `valid`。当拍 Stage2 的冻结判断仍组合控制 `cpuReady` 和 R1 地址选择。没有把反压延迟一拍，也没有额外增加请求缓冲。

### 11.2 Stage2 冻结的精确条件

下面的地址、读写类型和命中判断均属于当前 Stage2 请求。资源状态取自采样沿前。`hit` 包含 valid、tag 和 `!wayLocked` 检查。

```text
canMerge = hitInMshr && slotFree
           && (state == SEND || state == MISS_WAIT
               || (state == FILL && !isWrite))
needAlloc = !hit && !hitInMshr
hasFree   = entryFree && slotFree

s2Stuck = s2Valid && (
       respAnyFull
    || (!hit && wbSameAddr)
    || (!hit && hitInMshr && !canMerge)
    || (needAlloc && (!hasFree || !hasAvailableWay))
    || (needAlloc && evictDirty && !wbReserveOk)
)
```

- `respAnyFull` 表示读、写响应队列至少有一条满，按 §9.3 联合冻结。
- `wbSameAddr` 用 Stage2 请求的块地址查询全部已占用 Track，包括刚完成预留、尚未 push 的 Track。
- `slotFree` 和 `entryFree` 对应共享请求 Slot 和 Entry。合并只消耗 Slot。`hasAvailableWay` 表示该组存在未锁定路，只有新分配才使用它。
- `evictDirty = hasVictim && !hasEmpty && policyDirty`，见 §10.4。仅脏淘汰要求 `wbReserveOk = freeTrack && freeDataSlot`。

本拍刚释放的 Entry、请求 Slot、Way Lock、DataSlot 或 Track 不旁路给同拍的判断。从下一拍开始使用更新后的状态。

### 11.3 资源不足时如何处理

以下场景均假设其他条件满足。只要 Stage2 为空，第一笔请求都能握手。下表说明它在 Stage2 的处理方式。

| 沿前状态 | 可以提交 | 必须等待 |
| --- | --- | --- |
| MSHR 全满 | Cache 命中 | 需要新 Entry 或没有可追加 Slot 的请求 |
| 目标组全部上锁 | 命中已有 Entry 且可合并 | 需要新选一路的 Miss |
| WBB 满 | Cache 命中、可合并的请求、使用空路或干净路的 Miss | 必须淘汰脏行的 Miss |
| Cache 未命中且 WBB 同址 | 等同址 Track 释放后重新判断 | 写响应握手当拍仍有冲突 |
| 命中 FILL 条目 | 有空 Slot 时可追加读 | 写请求等待解锁后重新判断 |
| 任一响应队列满 | 后台仍可向另一条有空间的队列重放 | 当前 Stage2 请求，包括响应类型与满队列不同的请求 |

一笔阻塞的 Miss 会占住流水寄存器，后续的 Hit 也必须等待。非阻塞能力来自已经登记到 MSHR 的请求不占用该寄存器。

### 11.4 反压依赖与推进条件

Stage2 冻结时不会产生新的命中响应。MSHR 可以继续发读、填充和重放，WBB 可以继续 push、发送及接收写响应，CPU 也可以取走此前生成的响应。这些动作都无需等待下一笔 CPU 请求握手。

在有限请求流下，若内存最终接受请求并返回响应、填充最终能握手且 CPU 持续接收响应，已有条目能完成并归还资源。§7.8 的共享 FillData 池满只直接反压内存读响应，持有数据槽的条目可以独立完成 W2 和重放。

持续的同类 Hit 可一直获得响应入队优先权。此时 Replay 的等待拍数没有上界。Entry 之间的轮询仅在获得重放机会时生效，不能保证 Hit 与 Replay 之间公平。

### 11.5 端口仲裁

如 5.5 所述，在"2 读 + 2 写 + 真双端口 bank"的模型下，任一 bank 每拍最多两次访问、恰落在两个端口上，因此正常路径无需同 bank 仲裁。唯一的兜底规则是：命中写（W1）与填充写（W2）若在同一个 bank 上相遇（仅在非 TDP 或极端情况下），W2 优先、W1 顺延并由 Stage2 冻结保持。若后续改用单端口或 1R1W 的低成本存储体，则启用附录 15.2 的备选仲裁表。

### 11.6 内存端口仲裁

读通道由 MSHR 独占发起，ID 取条目位次；写通道由 WBB 独占发起，ID 取 Track 下标。两通道彼此独立，可同拍各自响应；内存每拍最多返回一个读响应和一个写响应，但读写可以同时响应。

---

## 12. 时序图汇总

v2.1 保留同步读、写后读旁路和淘汰原子组。CPU 准入与冻结以本章和 §11 为准。以下 E[n] 表示采样上升沿，队列入队与 CPU 取走响应是不同事件。

### 12.1 命中读

E0 接收请求并驱动 R1。若 E1 命中且可以提交，读响应入队。若发生冻结，保持该请求直到首次可提交的上升沿。CPU 取走响应还需等待队列输出有效及下游 ready。

### 12.2 命中写

E0 接收写请求并驱动 R1。若 E1 命中且可以提交，W1 按掩码更新目标字，写响应同沿入队。若 E1 还接收了同字读请求，后续读命中使用 §6.6 的旁路规则。

### 12.3 未命中淘汰：三拍原子时序（含窗口裁决）

下表把"淘汰原子组"与"下一条请求"的相位对齐。设 A 是一条未命中请求（其 Stage2 在周期 N），B 是紧随其后的一条请求（其 Stage1 在 N、Stage2 在 N+1）。

| 边沿 | A（Stage2 在 N） | B（Stage1 在 N、Stage2 在 N+1） |
| --- | --- | --- |
| N | 组合选 victim；组合准备 Way Lock、WBB 预留+写 addr、清 valid、分配 MSHR、读 victim 整行 | Stage1：发出 tag 读地址 |
| N→N+1 | 上述动作作为**原子组整体生效** | — |
| N+1 | 条目处于 SEND（总线接受后转 MISS_WAIT） | Stage2：用 N 拍快照比较，读到 `wayLocked=1` → 未命中；查询 MSHR 和 WBB（含 reserved），无冲突且资源足够才能分配 |
| N+1→N+2 | — | 若分配，则 B 的条目生效 |

要点：

- 淘汰原子组的全部使能条件必须在 **N 拍组合可知**（有空 WBB 槽、有空 MSHR 条目、有可用 way、非 TDP 时的 R2 bank 可用）；否则会出现"锁已置位而组被中止"的锁泄漏。
- `wayLocked` 与原子组同沿（N→N+1）生效，使其在 **N+1 对 B 的 Stage2 可见**，从而挡住 B 对 victim 行的假命中。
- 若 B 因 `!wayLocked` 被判为未命中而尝试去内存读同一行数据，则其同拍必须看到 A 的 WBB 预留（addr 已在 N→N+1 写入）——因此 N+1 的 WBB 同地址查询必须覆盖 `reserved`，冲突则冻结等待写回完成。这样，B 读到的一定是写回之后的最新数据。

### 12.4 未命中且 MSHR 命中（合并）

假设共享 Slot 池有空位，响应队列有空间，且没有其他冻结原因。T 拍接收一笔请求，它所在行的 MSHR 条目正处于 MISS_WAIT。同沿内存读响应握手，条目进入 FILL。

| T 拍接收的请求 | T+1 拍 Stage2 判断 | 后续处理 |
| --- | --- | --- |
| 同行读 | FILL 允许追加读请求，将新 Slot 挂到链尾 | 按链表顺序重放，无需再次读内存 |
| 同行写 | FILL 禁止追加写请求，Stage2 冻结 | 保持请求，待条目释放、路解锁后重新判断命中 |

若内存读响应晚一拍，在 T+1 拍与 Stage2 提交同时握手，沿前条目仍为 MISS_WAIT。此时同行写可以合并，填充行包含这次写入。

### 12.5 WBB 写回

```text
  周期      T              T+1              T+2 ...        收 memWriteResp
  WBB      预留+写addr      push data        轮询选中发写请求   释放
  状态     {reserved=1}    {valid=1}        {valid=1,issued=1} {空}
```

v2.1 差异：send 握手后 DataSlot 立即释放回池，Track 置为 issued 并保留地址/状态直到 memWriteResp；写请求 ID 为 Track 下标。详细时序见 12.8。

### 12.6 命中写在淘汰窗口的裁决（旁路）

写请求命中时，其写入与紧随其后的读若目标一致，采用 6.6 的读旁路；若写请求恰与某条未命中淘汰动作的 victim 行同地址，则由 `!wayLocked` 把该写请求改为未命中并走 MSHR（写分配），从而避免"写落入正在被淘汰的行而被丢弃"。

---

### 12.7 v2.1 共享 MSHR：FILL 只读追加与尾 Slot 同拍延迟释放

![共享 MSHR FILL 追加与尾 Slot 延迟释放](./figures/v2.1_dcache_shared/mshr-shared-fill-append-release.svg)

时序要点：

- 在 E0/E1 已重放旧 Slot 0/1 期间，FILL 状态收到只读 `merge.en`，新 Slot 2 追加到链表尾；
- E1 的尾 Slot 重放与追加同拍发生时，Entry 不在该沿释放，`Entry.valid` 保持到后续重放完新追加的 Slot；
- E2 重放追加的 Slot 2 后 Entry 才释放；Way Lock 在 post-tick 确认 Entry 失效后才清除；写请求在 FILL 仍不可追加；
- 完整规则见共享文档 [MSHR共享Slot架构设计文档](MSHR共享Slot架构设计文档.md)。

### 12.8 v2.1 WBB：DataSlot 发送释放与 Track 延迟到写响应

![WBB DataSlot/Track 生命周期](./figures/v2.1_dcache_shared/wbb-dataslot-track.svg)

时序要点：

- E0 reserve A 同时占用 Track0 与 DataSlot0；E1 push A；
- E2 send A 握手后 DataSlot0 立即释放，Track0 置 ISSUED 并继续保留地址 A 等 memWriteResp；
- E3 新地址 B 的 reserve 可复用 DataSlot0，同时创建 Track1；E4 push B；E5 send B 再次释放 DataSlot0；
- Track0 的写响应在 E5 之后才返回，期间同址 A 查询仍命中 Track0；写请求/响应 ID 使用 Track 下标；
- 同拍 send/response 释放的 DataSlot/Track 不旁路给同拍 reserve，完整规则见 [WBB数据槽与Track架构设计文档](WBB数据槽与Track架构设计文档.md)。

### 12.9 MSHR 满时的接收、冻结与恢复

![MSHR 满时命中提交与未命中等待](./figures/v2.1_dcache_shared/stage2-admission.svg)

假设 MSHR 已满，A 是未锁定的已缓存行，B 是需要新 Entry 的 Miss，C 是紧随其后的请求。三笔请求属于不同行。响应队列有空间，B 有可用的干净路。

| 采样沿 | CPU 请求 | Stage2 动作 | 沿后保存 |
| --- | --- | --- | --- |
| E0 | 接收 A | 空闲 | A |
| E1 | 接收 B | A 命中并推入响应队列，MSHR 仍满 | B |
| E2 | C 等待 | B 无法分配，保持并重读 | B |
| E3 | C 继续等待 | B 仍冻结。后台尾 Slot 重放握手，本沿释放一个 Entry | B |
| E4 | 接收 C | B 使用空出的资源分配一次 | C |

C 从 E2 到 E4 保持 valid 和载荷。B 只在 E1 被接收过一次。E4 同时发生 B 的提交与 C 的接收。

---

## 13. 不变量与假设清单

从复位释放开始累计，任一采样沿后 `接收数 − 提交数 = s2Valid`，取值只能为 0 或 1。冻结期间保持已接收请求的全部字段。对于有限请求流，在 §11.4 的推进条件下，排空后接收、提交和完成的笔数相等，每个 ID 恰好完成一次后才可复用。

以下不变量在正常运行时应恒成立，可作为设计检查与验证的参考清单：

第一，若某 MSHR 条目有效且处于 SEND/MISS_WAIT 状态，则其对应的 Cache 行在填充完成前不应被标记为有效。第二，Cache 命中与 MSHR 命中不会对同一请求同时成立：填充后该行虽有效，但其路仍处于 Way Lock 下，命中判断因 `!wayLocked` 而不成立。第三，WBB 中同一地址至多存在一个条目（含 reserved），且同地址的未命中填充必须等该写回完成。第四，被 MSHR 占用的路一定处于 Way Lock 保护下，不会被替换选中。第五，MSHR 条目只有在其所有 Slot 重放完毕后才被释放，Way Lock 也只在此时清除。第六，写入 WBB 的脏行数据在被清除 valid 之前必须已完成预留（保证有槽可放）。第七，淘汰原子组的使能条件在 Stage2 组合可知，保证不会出现"锁已置位而组被中止"。第八，所有 CPU 访问按 1/2/4 字节自然对齐且不跨 32 位字，所有内存访问按块对齐。

v2.1 共享优化增加的不变量：MSHR 共享 Slot 池中每个有效 Slot 只属于一个有效 Entry 链表，链表长度等于 Entry.validCnt，所有 Entry 的 Slot 数之和等于池中有效 Slot 数；每个有效 Entry 至少有一个 Slot，动态 Entry 数不超过 `MSHR_MAX_ENTRIES`；FILL 只读追加与尾 Slot 重放同拍时不提前释放 Entry/Way Lock。WBB 中每个 RESERVED/LOADED Track 恰绑定一个 DataSlot，ISSUED Track 不占用 DataSlot；每个 DataSlot 至多属于一个 Track；occupied Track 地址唯一且同址查询覆盖 RESERVED/LOADED/ISSUED；`reserveOk` 同时要求空闲 Track 与空闲 DataSlot；同拍 send/memWriteResp 释放的资源不旁路给同拍 reserve。

本设计使用单一时钟域，上升沿采样，`rst_n` 异步低有效（见 §5.6）。CPU 每周期最多发出一个访存请求，响应允许乱序返回。内存支持多个未完成事务，可按 ID 乱序返回，每拍最多返回一个读响应和一个写响应，读写可同拍返回。

---

## 14. 待解决项与后续工作

第一，**CPU 请求 ID 位宽的最终确认**。按 3.4 的推导暂定为 **5 位**（MSHR 槽位 16 + Stage2 1 + 读/写响应队列 8 = 25 ≤ 32），规格与参考模型均取 5，v2.1 RTL 待实现。仍需 CPU 侧确认两件事：其一，其 ID 分配器满足"响应返回前不复用同一 ID"的约束；其二，若外部因与自身 ROB/发射队列编号对齐而要求更宽，则按外部值覆盖 `ID_WIDTH`，Cache 只做透传、不受影响。内部条目位次（mshrIdWidth）、总线 ID（busIdWidth）、WBB 位次（wbbIdWidth）三者的零扩展与截取规则见 4.5，与 CPU ID 位宽无关。

第二，**替换策略的微架构**：FIFO / LRU / tree-PLRU 已实现且契约一致；随机策略待补充。三类策略的复位值均已确定（见 10.5），onHit/onFill 的触发契约见 10.3。

第三，**异常处理**（内存响应错误、超时、非法 ID）暂不考虑，后续可扩展。

第四，**命中延迟和重放等待**。当前优先保证 Hit 的响应延迟，保留同类命中优先。若实际 workload 显示重放等待使资源长期占用、整体性能下降，再对照评估 Hit 与 Replay 轮询。

第五，**端口模型的降本选项**：当前使用真双端口 bank；若因面积/功耗需要改用单端口或 1R1W 存储体，需按附录 15.2 启用备选仲裁，并补充相应时序说明。

第六，**Stage2 到前端的时序**。Stage1 取消 MSHR 和 WBB 查询后，仍需评估 `s2Stuck → cpuReady` 及 `s2Stuck → R1 地址选择` 两条组合路径。准入逻辑精简不等于已达到频率目标。

第七，**v2.1 共享资源的参数与面积/时序确认**。C++ 和 gem5 默认使用 4 槽。最终容量还需结合负载、实际存储体端口和物理实现决定。RTL 评估需覆盖 16 项匹配、数据槽分配、填充与重放并发读的面积及 700MHz 时序。WBB 仍需评估 4 个 DataSlot、16 项 Track 的地址比较、写 ID 宽度和内存写并发上限。

---

## 15. 附录

### 15.1 术语表

| 术语 | 含义 |
| --- | --- |
| MSHR | 未命中状态保持寄存器，记录并合并未完成访存 |
| WBB | 写回缓冲，暂存并异步写回被替换的脏行 |
| Entry | MSHR 中对应一条 Cache 行的条目 |
| Slot | MSHR Entry 内单个待处理请求；v2.1 中属于全局共享 Slot 池 |
| DataSlot | v2.1 WBB 中保存整行数据的短生命周期数据槽 |
| Track | v2.1 WBB 中保存地址、状态和数据槽指针的写回跟踪项 |
| SEND | MSHR 条目状态：已分配但尚未把读请求送上总线 |
| Fill | 从内存取回整行并写入 Cache |
| Replay | 把 MSHR 中挂起请求按序返回给 CPU |
| Reserved | WBB 槽位已被预留、数据尚未写入 |
| Way Lock | 锁定正在被处理的路，防止被替换 |
| Bypass | 旁路，用较新数据替代旧数据 |
| RAW | 写后读冒险 |
| Stall | Stage2 冻结，暂时停住流水并反压 Stage1 |
| Hit-under-miss | 未命中未完成时仍可服务其他命中请求 |
| MLP | 内存级并行度 |
| TDP | 真双端口存储体 |
| LRU / PLRU | （伪）最近最少使用替换策略 |

### 15.2 备选端口仲裁表（非 TDP / 单端口 bank 时使用）

说明：本表仅在后续改用非真双端口（如单端口或 1R1W）存储体、出现同 bank 端口竞争时启用；当前 TDP 模型下无需仲裁，本表仅作备用参考。

| 端口 | 请求源 | 优先级 | 冲突对象 | 仲裁规则 |
| --- | --- | --- | --- | --- |
| 读通道 R1 | 流水线字读 | 1（最高） | — | 关键路径，不可被抢占 |
| 读通道 R2 | victim 整行读 | 2 | 与 R1 同 bank 时 | R1 优先，R2 随淘汰原子组一并重试 |
| 写通道 W1 | 命中单字写 | 2 | 与 W2 同 bank 时 | W2 优先，W1 顺延 + Stage2 冻结 |
| 写通道 W2 | 填充整行写 | 1（最高） | 与 W1 同 bank 时 | W2 优先 |
| 清零通路 | victim 清 valid | — | 无 | 只写有效位存储体，不参与仲裁 |

特别说明：R2（victim 整行读）属于淘汰原子组的一部分，若因端口冲突无法当拍完成，**不能只挂起 R2**，而应让整个淘汰原子组一并重试（保持 victim valid、Stage2 冻结），否则会出现"valid 已清而脏数据未读出"的丢数据。这一点在 TDP 模型下不会发生，但改用单端口 bank 后必须遵守。
