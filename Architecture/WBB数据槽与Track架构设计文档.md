# 数据槽与 Track 解耦的 WBB IP 架构设计文档（v1）

> 版本：v1（数据槽 / 写回跟踪表解耦优化版）
> 日期：2026-12-17
> 状态：架构设计与 C++ 性能探索模型对齐，RTL 尚未实现。
> 依据：[DCache 架构设计文档 v2.1](DCache架构设计文档v2.1.md)、[WBB IP 架构设计文档](../Archive/Arch2.0/WBB_IP架构设计文档.md) 及 C++ 性能模型 [WriteBackBufferShared.hpp](../../RefModel/v2.1/DCache/WriteBackBufferShared.hpp)。
> 说明：本文描述将原 WBB 的“槽同时保存地址与整行数据直到写响应”改为**数据槽池 + 写回跟踪表（Track）+ 发送后立即释放数据槽**的架构。原 [WBB_IP架构设计文档](../Archive/Arch2.0/WBB_IP架构设计文档.md) 仍是 v2 基准行为的契约；本文是优化版设计基线，不代表现有 RTL 已实现。

## 目录

0. 文档说明与契约来源
1. 引言与模块边界
2. 总体架构与所有权
3. 参数、地址、数据及 ID
4. 接口定义
5. 时钟、复位与事件记法
6. 资源生命周期
7. 预留与 push 协议
8. 内存发送与响应协议
9. 地址查询、容量及可见性
10. 并发裁决与 corner 定义
11. 时序图与边沿示例
12. 进展、公平性、异常边界与性能探索结果
13. IO 断言及责任划分
14. 集成要求与待对齐事项

---

## 0. 文档说明与契约来源

原 WBB 位于 Cache 淘汰路径和内存写通道之间，负责暂存被替换的脏行并异步写回。本文保持其对上对下的协议职责，只改变内部资源按生命周期的组织方式：

- 原设计：一个槽同时保存 `addr + LINE_WIDTH 数据 + reserved/valid/issued`，从 `reserve` 一直占用到 `memWriteResp`；
- 优化版：把“长期存在的写回地址/状态”和“短期存在的整行数据”拆开，**数据槽在内存写请求握手后立即释放，跟踪项保留到写响应返回**。

本文使用以下来源标签：

| 标签 | 含义 | 本文中的主要内容 |
| --- | --- | --- |
| 【继承】 | v2 Cache / 原 WBB 架构已有 | 预留计入占用、先预留再 push、整行写回、同址唯一与同址顺序、发送仲裁与保持、只按写响应释放 |
| 【用户确认】 | 本轮讨论明确的设计方向 | 按生命周期拆分数据槽和写回跟踪表；长期占用/小状态部分扩容；性能探索先在 C++ 模型验证 |
| 【补充定义】 | 为解耦模型补充的边沿规则 | 写请求 ID 改用 Track 下标；数据槽 send 握手即释放；reserve 同时需要空闲 Track 与 DataSlot；同拍释放不旁路同拍 reserve |
| 【当前配置】 | 当前 C++ 参考模型和性能矩阵使用的值 | 数据槽 4、Track 16、Track ID 4 位、总写事务并发上限 16 |
| 【待确认】 | 架构方向确定但 RTL 实现未闭合 | RTL 与顶层接口对齐、地址比较的面积/时序、验证环境写并发上限；参数取值不冻结 |

原文档中的端口/时序口径仍是行为依据：[WBB IP 架构设计文档](../Archive/Arch2.0/WBB_IP架构设计文档.md) §4–§10。优化版在 [WriteBackBufferShared.hpp](../../RefModel/v2.1/DCache/WriteBackBufferShared.hpp) 有功能级 C++ 实现，由 [test_wbb_shared.cpp](../../RefModel/v2.1/test/test_wbb_shared.cpp) 和 [test_dcachetop_perf_matrix.cpp](../../RefModel/v2.1/test/test_dcachetop_perf_matrix.cpp) 检查。

## 1. 引言与模块边界

### 1.1 设计目的

脏行被淘汰时，Cache 必须先保证整行数据有安全保存位置，然后才能清 victim valid、分配 MSHR 并继续工作。原 WBB 用槽位预留保证这一点；但原槽位在内存写请求握手后仍保存整行 512b 数据，直到写响应回来才释放。写响应延迟较长时，有限的槽位会被大量“已经发出、只等确认”的事务占满，导致 `reserveOk=0` 反压上游淘汰。

优化目标是把两种不同生命周期的资源分开：

- **数据槽（DataSlot）**：大而短命，保存 `LINE_WIDTH = 512b` 整行数据，只在 `reserve → push → send 握手` 期间占用；
- **写回跟踪项（Track）**：小而长命，保存 `addr`、状态、所属数据槽号和写 ID，从 `reserve` 保留到 `memWriteResp`。

这样 4 个数据槽可以配合 16 个 Track 项，支持最多 16 笔不同地址的写回同时在途，而不需要 16 份整行数据寄存器。

### 1.2 模块范围

优化版 WBB 负责数据槽和 Track 的分配回收、整行装载、发送仲裁与保持、写 ID 跟踪、写响应释放、Stage2 单路同址查询和容量反馈。

它不决定 victim，不读取 CacheMem，不清 Cache valid，不分配 MSHR，也不控制 Way Lock。它不知道某行是否脏；“只有脏 victim 才发 reserve”仍是上层责任。清 victim valid 与预留成功的原子性只能在 DCache 集成层保证。

### 1.3 非目标

不支持取消单个预留、重复 push 更新同一数据槽、部分行写、字节使能、写合并、重试错误、异常响应、硬件超时、AXI 突发封装或持久化保证。**同一地址仍未完成写回时不做合并或重排，同地址新预留仍被上层反压**；优化只增加不同地址在途写回容量，不改变同址顺序语义。

## 2. 总体架构与所有权

```text
                上游淘汰控制 / CacheMem R2
                  │ reserve(addr)   │ push(dataSlot, line)
                  ▼                 ▼
       +-----------------------------------------+
       | Track 表（16）: addr / state / dataSlot |──> qSame
       | occupied / reserved / loaded / issued   |──> full / reserveOk
       |                │                        |
       |   待发选择 ── 保持已呈现请求 ────────────|──> send(valid, addr, data, id=TrackIdx)
       |   收到 memWriteResp(id=TrackIdx) 释放    |<── memWriteResp
       +----------------┬------------------------+
                        │ 绑定/释放
                        ▼
       +-----------------------------------------+
       | DataSlot 池（4）: line 数据             |
       | reserved / loaded，send 握手后立即释放  |
       +-----------------------------------------+
```

生命周期与所有权：

```text
reserve(A):
  分配空闲 Track t 和空闲 DataSlot d
  Track[t] = {occupied, reserved, addr=A, dataSlot=d}
  DataSlot[d] = {reserved, owner=t}
  向上游返回 d 作为 push 用的 slot 号

push(d, line):
  DataSlot[d].data = line, loaded
  Track[t].loaded = true, reserved = false

send 握手(track t):
  输出 Track[t].addr + DataSlot[Track[t].dataSlot].data + id=t
  内存接受请求
  Track[t].issued = true, dataSlot 置 -1
  DataSlot[d] 立即 FREE

memWriteResp(id=t):
  确认 Track[t] issued；释放 Track[t]
```

Track 从 `reserve` 起持有地址并计入同址查询与容量占用，直到 `memWriteResp` 握手才释放。数据槽从预留成功起被占用（防止下一拍无数据槽 push），到 send 握手即归还池。**数据的所有权在 send 握手后已经交给内存；写回义务/地址记录仍在 Track 中。**

## 3. 参数、地址、数据及 ID

### 3.1 参数

| 参数 | 参考值 | 约束与含义 |
| --- | ---: | --- |
| ADDR_WIDTH | 32 | 字节地址位宽，至少 1 位 |
| BLOCK_SIZE | 64 B | 整行字节数，2 的幂 |
| LINE_WIDTH | 512 | 必须等于 `8 * BLOCK_SIZE` |
| WBB_DATA_SLOTS / DATA_SLOTS | 4 | 数据槽数 D，正 2 的幂；每槽保存整行数据 |
| DATA_SLOT_WIDTH | 2 | `max(1, ceil(log2(D)))`；`push_slot`/`reserveSlot` 宽度 |
| WBB_TRACK_ENTRIES / TRACK_ENTRIES | 16 | Track 表项数 T，正 2 的幂；`<= NUM_BUS_OUTSTANDING` |
| TRACK_ID_WIDTH | 4 | `max(1, ceil(log2(T)))` |
| BUS_ID_WIDTH | 4 | 必须 `TRACK_ID_WIDTH <= BUS_ID_WIDTH`；写请求/响应 ID 宽度 |
| STRICT_NEXT_PUSH | 1 | 验证配置；1 为严格下一拍 push，0 为允许后续拍 push |

上面的数值只是参考配置，不是架构冻结值。唯一参数源是 `Config/param.cfg` 的 `[dcache] wbb_data_slots`、`wbb_track_entries`、`num_bus_outstanding`，经 `scripts/gen_params.py` 生成到 C++ 和 Spinal；固定资源 WBB 用 `WBB_ENTRIES` 别名表示同一数据槽数。任一参数改变后，DataSlot 数、Track 数、写 ID 位宽和 Stage2 同址查询规模一起变化，非法组合由生成脚本和编译期断言拒绝。同名逻辑参数供 RTL 生成使用，而不是固定某个 4/16 取值。

### 3.2 地址与数据语义

- 块地址低 `log2(BLOCK_SIZE)` 位为零。`reserve_addr`、`qAddr` 和有效 `send_payload_addr` 均为块对齐字节地址。
- 数据槽保存完整 `LINE_WIDTH` 位载荷，发送时逐位等于对应 push 数据；最低字节地址对应行总线 `[7:0]`，默认 32 位字时 word0 对应 `[31:0]`；
- 数据槽不暴露给内存 ID；内存写 ID 只与 Track 表项对应。

### 3.3 ID 语义变化

原设计：内存写 ID = WBB 槽号零扩展到 `BUS_ID_WIDTH`，写响应按该 ID 释放该槽。

优化版：

| 编号 | 位宽 | 语义 |
| --- | --- | --- |
| DataSlot 号 | `DATA_SLOT_WIDTH`（默认 2） | `reserveSlot` 返回给上游，`push` 用该号定位数据槽；只在本机内部使用 |
| Track 号 / 写 ID | `TRACK_ID_WIDTH`（参考 4，由 Track 数派生） | `send_payload_id` 输出，`memWriteResp_payload_id` 返回；零扩展到 `BUS_ID_WIDTH` |
| 写回地址 | 块对齐 | 由 Track 保存，用于发送和同址查询 |

因此写请求 ID 与数据槽号不再相同：一个 Track（写 ID）只在 `reserve` 到 `send` 之间临时绑定一个 DataSlot；`send` 后 Track 不再拥有数据槽。上游（如 MSHR 的 `wbSlotIdx` 字段）只能把 `reserveSlot` 当作数据槽号用于 push，不能把它当写响应的 ID；若 RTL 中 MSHR 仍需保存预留信息，应保存数据槽号并明确其仅用于 push。

## 4. 接口定义

对外接口组与原 WBB 保持一致；语义变化如下：

| 接口组 | 信号 | 方向 | 优化版有效条件与含义 |
| --- | --- | --- | --- |
| 时钟复位 | clk / rst_n | 输入 | 上升沿采样 / 异步低有效复位 |
| 预留 | reserve_en / reserve_addr | 输入 | 尝试预留：沿前需同时存在空闲 Track 和空闲 DataSlot |
| 预留 | reserveOk | 输出 | `freeTrack && freeDataSlot`，与 reserve_en 无关 |
| 预留 | reserveSlot | 输出 | 成功时返回分配的数据槽号（供下一拍 push 使用），无空闲资源时为 -1/无效 |
| 数据装载 | push_en / push_slot / push_line | 输入 | `push_slot` 为先前 reserve 返回的数据槽号；该数据槽处于 RESERVED |
| 写请求 | send_valid / send_ready | 输出/输入 | 有 Track 处于 LOADED 且未 ISSUED；保持到握手 |
| 写请求 | send_payload_addr/wData/id | 输出 | addr 来自 Track，wData 来自绑定的 DataSlot，id = Track 下标零扩展 |
| 写响应 | memWriteResp_valid/ready | 输入/输出 | ready 可恒真；valid 时 ID 索引 Track；只释放已 ISSUED 的 Track |
| 写响应 | memWriteResp_payload_id | 输入 | Track 号；必须对应沿前已 ISSUED 且未响应 Track |
| 资源 | full | 输出 | `!reserveOk`：无空闲 Track 或无空闲 DataSlot |
| Stage2 单路查询 | qAddr / qSame | 输入/输出 | 将当前 Stage2 请求的块地址与全部 occupied Track 比较 |

【补充定义】原 WBB 的 `reserve`/`push`/查询是使能或组合接口，不是 Stream；该属性不变。`memWriteResp_ready` 允许恒真；即使响应与某个新事件同拍，仍按沿前状态判定并更新。

## 5. 时钟、复位与事件记法

### 5.1 沿前状态和事件

记第 n 个上升沿前状态 `Q[n]`，所有组合输出基于 `Q[n]`：

```text
R[n] = reserve_en[n] && reserveOk[n]         成功预留（同时分配 Track + DataSlot）
P[n] = push_en[n]                            数据装载到预留 DataSlot
S[n] = send_valid[n] && send_ready[n]        写请求被内存接受，Track 置 ISSUED，DataSlot 释放
A[n] = memWriteResp_valid[n] && memWriteResp_ready[n]  写响应握手，释放 Track
```

事件同拍时按沿前状态合法性与统一沿上更新：

1. 组合探测 `reserve()`/`freeTrack`/`freeDataSlot`/`sendReq` 都只用 `Q[n]`；
2. `A[n]` 释放 Track、`S[n]` 释放 DataSlot 均只影响 `Q[n+1]`；
3. `P[n]` 写入数据槽、`R[n]` 分配新的 Track/DataSlot 也基于沿前已预留/空闲资源；
4. 同拍释放出来的 Track/DataSlot 不能被同拍 `reserve` 选中（无同沿新资源旁路）。

### 5.2 异步低有效复位

复位清除所有 Track/DataSlot、轮询指针、发送保持寄存器和输入记录。复位后 `full=0`、`reserveOk=1`、`send_valid=0`、`qSame=0`、`occupiedCount=0`。热复位的旧响应隔离仍沿用 [v2 WBB §5.2](../Archive/Arch2.0/WBB_IP架构设计文档.md) 的约定。

## 6. 资源生命周期

### 6.1 DataSlot 状态

| 状态 | reserved | loaded | 含义 | 允许事件 |
| --- | --- | --- | --- | --- |
| FREE | 0 | 0 | 可用数据槽，owner=-1 | `reserve` 分配 |
| RESERVED | 1 | 0 | 已被某 Track 预留，等待 push | `push` 写入数据 |
| LOADED | 0 | 1 | 已装载整行，等待/正在 send | `send` 握手后 FREE |

数据槽不保存地址、不使用写 ID；`send` 握手后无论 Track 是否已收到响应都立即回到 FREE。

### 6.2 Track 状态

| 状态 | occupied | reserved | loaded | issued | dataSlot | 含义 |
| --- | --- | --- | --- | --- | --- | --- |
| FREE | 0 | 0 | 0 | 0 | -1 | 空闲 |
| RESERVED | 1 | 1 | 0 | 0 | d | 已预留地址和 DataSlot，等待 push |
| LOADED | 1 | 0 | 1 | 0 | d | 数据已装入 DataSlot，等待发送 |
| ISSUED | 1 | 0 | 1 | 1 | -1 | 已发送，等待 memWriteResp；数据槽已释放 |

Track 的 `addr` 在整个 occupied 期间保持有效，因此同址查询覆盖 `RESERVED/LOADED/ISSUED` 全部阶段。`issued` 后 `loaded` 作为历史状态保留不影响发送资格（发送资格要求 `!issued`）。

### 6.3 生命周期守恒

```text
Track occupied 数 = count(track.occupied == 1)
DataSlot 占用数   = count(dataSlot.reserved || dataSlot.loaded)
每个 RESERVED/LOADED Track 恰绑定一个 DataSlot（该 DataSlot.owner == track 下标）
每个 ISSUED Track 不再绑定 DataSlot
每个 RESERVED/LOADED DataSlot 的 owner 指向一个非 ISSUED 的 occupied Track
```

所有被 Track 占用的 DataSlot 数量不超过 D；Track 总数不超过 T。

## 7. 预留与 push 协议

### 7.1 成功、失败与数据槽号锁存

`reserveOk` 只在沿前同时存在空闲 Track 和空闲 DataSlot 时为 1；`reserve_en && reserveOk` 才建立一次成功预留。成功时返回分配给上游的 **DataSlot 号**（不是 Track 号；Track 号由 WBB 内部维护，供后续内存写 ID 使用）。

上游须在成功沿锁存 `reserveSlot`，并在后续 `push` 使用该数据槽号。`reserveSlot` 在未成功或不相关周期无意义；严格下一拍 push 模式下，reserve 成功后的下一拍必须 push 该数据槽；可选 `STRICT_NEXT_PUSH=0` 时允许后续拍 push，但在等待期间该数据槽与 Track 持续占用、地址查询持续命中，且不允许发送未装载的数据。

### 7.2 地址唯一性

所有 occupied Track 的块地址必须互异。`reserve_addr` 来自被淘汰的脏行，`qAddr` 来自 Stage2 已锁存的 CPU 请求，两者可以不同。顶层通过同址 Miss 等待写回完成来避免在 Cache 中重新装入一个尚未完成写回的块。重复预留属于输入违约。写响应与同址新预留同拍时，沿前 Track 仍被占用，下一拍才能重新预留。

### 7.3 默认严格下一拍 push

默认验证/使用配置为 `STRICT_NEXT_PUSH=1`：成功预留后的下一拍必须 push 对应数据槽；`push` 没有 ready，预留成功的槽即使 WBB 已 full 或内存 send_ready=0，也必须接受这次 push。由于 reserve 必须同时预留 DataSlot，不存在“有 Track 但无数据槽可 push”的合法缺失。

### 7.4 延迟 push 模式

`STRICT_NEXT_PUSH=0` 时，push 可延后到任何更晚沿（至少晚于 reserve 一拍）；在等待期间 Track 处于 RESERVED、DataSlot 处于 RESERVED，地址查询命中，数据槽不被别人占用。没有硬件规定的最大等待拍数，测试侧以 watchdog/排空检查兜底。

### 7.5 上游事务完成的含义

`reserve` 成功只表示承诺了数据槽和地址跟踪项；`push` 被采样只表示数据所有权转交 WBB；`send` 握手只表示内存接受了写请求并释放数据槽；**只有 `memWriteResp` 握手才表示该地址的写回义务完成**，同址查询解除、Track 可复用。对上游而言，“写回是否完成”必须继续观察写响应后的查询状态或由系统按响应 ID 跟踪，不能把 send 握手当成写完成。

## 8. 内存发送与响应协议

### 8.1 发送资格与数据归属

发送候选 Track 满足：`occupied && loaded && !issued && dataSlot >= 0`，对应 DataSlot 处于 LOADED 且 owner 为该 Track。发送请求：

```text
send_valid = 存在候选 Track
send_payload_addr = Track[t].addr
send_payload_wData = DataSlot[Track[t].dataSlot].line
send_payload_id = zero_extend(t)   // 总线 ID 指向 Track
```

发送仲裁按 Track 下标做轮询；`push` 完成的槽最早在下一拍成为发送候选，不做同沿 push→send 直通旁路。

### 8.2 请求保持与仲裁锁定

`send_valid && !send_ready` 时保持当前呈现的 Track ID、地址和数据直到握手；保持期间不能因新 Track 刚加载、轮询指针变化或 DataSlot 池状态变化而更换载荷。合法接口下该 Track 未被 ISSUED、数据槽不会释放，载荷稳定。`send` 握手后轮询指针前移；下一拍可呈现另一个候选或继续保持 valid 连续发送。

### 8.3 写响应与释放

写响应按 `memWriteResp_payload_id` 索引 Track，合法条件是该 Track 沿前 `occupied && issued`（不能响应未发送或已释放的 Track）。允许不同 Track 乱序响应，每拍最多一个写响应，每笔发送请求恰好对应一笔响应。响应沿释放 Track；`dataSlot` 已在发送沿释放，不会在响应沿重复释放。响应至少晚于发送一个采样沿（零拍响应不支持）。

### 8.4 发送同沿更新

`send` 握手同沿：Track 置 `issued=1`、`dataSlot=-1`；DataSlot 置 FREE；轮询指针前移。若同拍有新的 `reserve`，其空闲资源来自沿前状态，不能使用刚释放的 DataSlot；若同拍有 `push` 到其他数据槽，合法且互不影响；若同拍有 `memWriteResp` 响应其他 Track，合法；同拍响应刚发送的同一 Track 不合法（沿前尚未 issued）。

## 9. 地址查询、容量及可见性

### 9.1 容量与满

```text
freeDataSlot = 存在 DataSlot 处于 FREE
freeTrack    = 存在 Track 处于 FREE（!occupied）
reserveOk    = freeDataSlot && freeTrack
full         = !reserveOk
```

- 数据槽满：4 笔预留/push 后尚未 send，或内存 send_ready 长期为 0 导致数据槽不释放；
- Track 满：已发出很多笔写回但写响应未回，16 个 Track 都被 ISSUED/RESERVED/LOADED 占用，即使 4 个数据槽都空闲也不能新预留；
- `occupiedCount` 按 Track 的 occupied 计数（性能观测口径）；`dataOccupiedCount` 可按需要统计数据槽占用。

### 9.2 查询语义

`qSame` 表示 `qAddr` 命中任意 RESERVED、LOADED 或 ISSUED 的 Track。预留沿后即可查到该地址，发送并释放数据槽后仍然可查，直至写响应握手沿后才解除。写响应同拍的查询仍命中。

Stage1 只接收并保存请求。Stage2 对该请求逐拍查询，未命中 Cache 且 `qSame=1` 时保持请求，禁止提早分配和发读。`full=1` 只阻止需要预留的脏淘汰。命中、可合并请求、空路和干净替换无需预留，仍须满足 [DCache §11](DCache架构设计文档v2.1.md#11-反压stall-与仲裁) 的其他提交条件。

## 10. 并发裁决与 corner 定义

| 同拍事件 | 沿前条件 | 结果 |
| --- | --- | --- |
| reserve + push（不同数据槽） | reserve 有空闲 Track/DataSlot；push 针对已 RESERVED 槽 | 两者都成功；互不影响 |
| reserve + send 握手 | reserve 使用沿前空闲资源 | reserve 不选同拍 send 刚释放的数据槽；send 置 issued 并释放自己的数据槽 |
| reserve + memWriteResp | 响应释放沿前 occupied Track | reserve 不选同拍刚释放的 Track；响应按沿前 issued 释放 |
| push + send 握手（同一 Track） | send 候选要求沿前 loaded；同一 Track 尚 RESERVED | 不会同拍发送；push 后最早下一拍 send |
| send + memWriteResp（同一 Track） | 沿前 Track 未 issued | 非法；响应必须对应沿前已 issued Track |
| send + memWriteResp（不同 Track） | 合法 | send 释放自己的 DataSlot 并置 issued；响应释放另一个 Track |
| 同拍同址 reserve | 沿前该地址已 occupied | 上层违约；WBB 不自动合并，应在查询上看到占用并反压 |
| 写响应 + 同址 reserve | 沿前地址仍 occupied | 禁止同沿复用，下一拍查询解除后才允许 |
| 数据槽满但 Track 有空 | 任一 DataSlot 占用 | `reserveOk=0`，full=1 |
| Track 满但 DataSlot 全空 | 所有 Track occupied | `reserveOk=0`，full=1；已发送的 Track 等写响应释放 |
| send_valid 背压 + 新候选出现 | 旧 Track 保持 | 保持旧 Track ID/addr/data 不变直到握手 |
| 写响应乱序 | 响应 ID 对应任意已 issued Track | 按 ID 释放对应 Track，不影响其他 Track 顺序 |

## 11. 时序图与边沿示例

### 11.1 最短完整生命周期

```text
周期 T0: reserve(A) 成功，分配 Track0 + DataSlot0
         （返回 push 槽号 0）沿后 Track0 RESERVED
周期 T1: push(0, lineA) -> DataSlot0 LOADED, Track0 LOADED
周期 T2: send(A, lineA, id=0) 握手 -> Track0 ISSUED, DataSlot0 立即 FREE
周期 T3+: 可继续为其他地址保留 DataSlot0；Track0 继续占用等待 A 写响应
周期 T3+Lw: memWriteResp(id=0) 握手 -> Track0 释放，A 查询解除
```

### 11.2 长写响应下数据槽循环使用

```text
T=0: 地址 A -> Track0 + DataSlot0；send 后 DataSlot0 释放
T=1: 地址 B -> Track1 + DataSlot0；send 后 DataSlot0 释放
...
T=15: 地址 P -> Track15 + DataSlot0（此时 16 个 Track 占满，4 个数据槽均空闲）
T=16: 新地址 Q reserve 失败（无空闲 Track），即使 DataSlot 空闲
T=Lw: A 响应 -> Track0 释放，Q 下一拍可预留
```

### 11.3 同地址仍在跟踪时反压

```text
T=0: A reserve -> Track0（含随后 send 后 issued）
...
T=10: 另一个请求/淘汰检查 A
      qSame(A) 仍为 1（扫描 Track0.addr），上层反压/冻结，不发起新预留
T=Lw: memWriteResp 释放 Track0
T=Lw+1: qSame(A)=0，允许新地址 A 的预留/读
```

### 11.4 满与响应释放（无同沿旁路）

```text
沿前 4 个 DataSlot 全占用，某个 Track 的 send_valid=1 且 ready=0：
本拍 reserve_en=1 -> reserveOk=0，无副作用（不能先占位后依赖 send 释放）
下一拍 send 握手 -> DataSlot 释放
再下一拍 reserveOk=1 才允许成功预留
```

### 11.5 写响应乱序

```text
Track0(A) ISSUED, Track1(B) ISSUED, Track2(C) ISSUED
memWriteResp(id=2) -> 释放 Track2，A/B 仍占用且查询命中
memWriteResp(id=0) -> 释放 Track0 ...
```

## 12. 进展、公平性、异常边界与性能探索结果

### 12.1 轮询公平性

发送仲裁在 Track 间轮询，每次 send 握手后指针前移到 `track+1`，避免高位 Track 饥饿；轮询指针只决定扫描起点，新加载 Track 仍会进入候选，当前已呈现但未握手的请求由保持寄存器锁定，不因新候选出现被替换。

### 12.2 无死锁前提

在以下公平性前提下系统最终排空：上游成功 reserve 后最终履行 push 义务（严格模式下一拍）；内存最终接受 send 请求；每笔已发写请求最终收到 memWriteResp；上游不持续以非法输入破坏查询/预留协议。Track 容量与 DataSlot 容量分别受限，但一个已 LOADED 的 Track 不依赖新 DataSlot 即可发送，发送释放 DataSlot 又会唤醒因数据槽满冻结的 reserve，依赖图无“数据槽等待自身释放”的环。

### 12.3 复位与非法输入

复位丢弃本地 Track/DataSlot 状态但不回滚已被内存接受的在途写；旧响应可能到达，系统需通过热复位策略隔离。非法输入包括：push 到未 RESERVED 的 DataSlot、重复 push 同一数据槽、send/响应 ID 越界或状态不符、同地址重复预留、reserve 成功不 push、响应 ID 指向未 ISSUED Track 等；模型断言与 RTL 检查器应报告。ID 高位非零或越界属于待确认错误场景，不应当作合法响应静默接受。

### 12.4 性能探索结果（C++ 性能模型）

在 [test_dcachetop_perf_matrix.cpp](../../RefModel/v2.1/test/test_dcachetop_perf_matrix.cpp) 的 27 组微基准矩阵中，`wbb` 模型（原 MSHR + `WriteBackBufferShared`）仅改变 dirty 场景：

| 写确认延迟 | baseline 周期/吞吐/停顿 | wbb 周期/吞吐/停顿 | 变化 |
| ---: | --- | --- | --- |
| 1 拍 | 774 / 0.33075 / 504 | 774 / 0.33075 / 504 | 受原 MSHR 限制不变 |
| 8 拍 | 774 / 0.33075 / 504 | 774 / 0.33075 / 504 | 受原 MSHR 限制不变 |
| 32 拍 | 2223 / 0.11516 / 1953 | 774 / 0.33075 / 504 | 约 2.87×，WBB 满消失 |
| 128 拍 | 8271 / 0.03095 / 8001 | 2019 / 0.12680 / 1749 | 约 4.10× |

与共享 Slot MSHR 同时开启（`all` 模式）时 dirty 写延迟 8 拍为 270 周期（0.94815 笔/拍），32 拍 555 周期（0.46126 笔/拍），128 拍 1995 周期（0.12832 笔/拍）。注意该性能模型将内存侧写并发上限从 4 提升到 `NUM_BUS_OUTSTANDING=16` 才体现 Track 深度收益；UVM/RTL 环境若仍将写并发限制为 4，需同步修改内存侧约束或只能测出数据槽释放的部分收益。

## 13. IO 断言及责任划分

与 [WBB IP 架构设计文档](../Archive/Arch2.0/WBB_IP架构设计文档.md) §13 相同，WBB IO 检查器只依据输入输出事件检查协议，不预测内部具体 DataSlot/Track 选择或复刻仲裁实现。优化版需增加/调整的检查点：

| 检查点 | 责任方 | 说明 |
| --- | --- | --- |
| reserve 时 `reserveOk` 与实际可用资源一致 | WBB 输出/环境核对 | 环境记录 Track 与 DataSlot 占用；需要能观察或从事件推导 `occupiedCount`/数据槽占用 |
| 成功 reserve 的 `reserveSlot` 在 strict 模式下一拍被 push | 环境/上游 | push 必须落在沿前 RESERVED 数据槽，且不能重复 push |
| 写响应的 ID 必须对应沿前 ISSUED 的 Track | 环境核对 WBB 输出/响应 | 不再按 WBB_ENTRIES 窗口解释 ID，需按 Track 宽度 |
| send 握手后同地址仍被查询占用直到响应 | Stage2 单路 qSame 和事件序列 | 同址反压语义未变，不能提前解除 |
| 数据与地址匹配 | 环境检查 | send 的 addr 来自该 Track 成功 reserve、data 来自其绑定 DataSlot 成功 push 的数据；数据槽释放后不影响后续事务 |
| full/reserveOk 与新事务并发 | 环境 | 沿前状态裁决；同拍释放不旁路同拍 reserve |
| 同址唯一 | 上游/环境 | WBB 不自动合并，重复地址预留属于上游违约 |

WBB 内部应自检的保守不变量（模型/C++ 已实现）：Track 状态互斥、occupied 与 dataSlot 指针一致、DataSlot owner 指向合法非 ISSUED Track、无重复 occupied 地址、occupied 数量不超过 Track 容量、Track/DataSlot 资源表归属一致。

## 14. 集成要求与待对齐事项

### 14.1 与 DCache/MSHR 的连接变化

- `reserveSlot` 仍返回数据槽号给顶层 `pushSlot` 与 MSHR 的 `wbSlotIdx`（只用于 push/追踪，若要 RTL 减少字段可只保留在顶层 `pushSlot` 路径）；
- `send_payload_id` / `memWriteResp_payload_id` 使用 `TRACK_ID_WIDTH`（参考 4 位，随 Track 数变化），必须从固定 WBB 槽号语义升级到 `BUS_ID_WIDTH`；内存模型/适配层需要按 Track 号回送响应，不能仍按 4 槽索引；
- 顶层仅用 Stage2 请求的块地址查询 T 项 Track。`full/reserveOk` 参与脏淘汰预留，Stage1 不查 WBB；
- 内存写通道允许的未完成事务数需不超过 `TRACK_ENTRIES` 且不超过总线写 ID 空间；验证环境 `dcache_memory_driver` 当前写 ready 上限按 WBB_ENTRIES 4 估计，需要改成 Track 容量或 `NUM_BUS_OUTSTANDING` 才能覆盖新并发；
- 若采用共享 Slot MSHR，MSHR 的 `wbSlotIdx/hasWb` 仍只用于记录保留关系，不应参与 WBB 写响应 ID 的解释；WBB 写响应只按 Track 表索引。

### 14.2 待确认表

| 项目 | 当前结论/待确认内容 |
| --- | --- |
| 参数化契约 | `WBB_DATA_SLOTS` / `WBB_TRACK_ENTRIES` / 派生 ID 宽度已定义；具体取值不冻结，RTL 保持同一参数和约束 |
| ID 宽度与接口 | `memWriteReq/Resp.id` 宽度确认为 `BUS_ID_WIDTH`；MSHR/顶层是否需要保存 Track ID（若需要追踪响应） |
| 地址比较与时序 | Stage2 单路 T 项比较对冻结判断和 R1 地址选择的影响，按代表性配置评估 |
| 数据槽数量 | 数据槽数可配置；内存写通道慢或突发时是否采用更多 DATA_SLOTS（面积 512b/槽）由 PPA 评估决定 |
| 严格 push 保持 | RTL 默认严格下一拍 push 是否不变；延迟 push 模式是否需要保留配置 |
| 验证环境 | 需要把 UVM 内存写请求并发上限和 WBB DPI/检查器按 Track 容量参数化，并补充代表性配置的并发 case |
| 面积/功耗 | 按代表性参数配置评估 Track 寄存器、数据槽和同址比较的面积/时序；不预先把 4/16 当作唯一目标 |

> 本文的 C++ 性能模型表明了“写确认长延迟下释放数据槽 + 扩展 Track 跟踪表”的收益上限；RTL 落地前仍需把上述参数/ID/时序/验证环境变更同步到顶层连接说明、验证计划和综合脚本中。
