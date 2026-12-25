# Furina-Cache

## 项目介绍

Furina-Cache 是一个用于学习 Cache 架构和 IC 开发流程的实践项目，涵盖架构分析、RTL 设计、UVM 验证、参考模型，以及后续的性能、功耗和面积评估。

项目目前不面向具体系统集成或工程应用，也不以工程交付为目标。部分设计选择、文档和评估方法可能还不够严谨，会随着学习、验证和实现结果持续修订。

仓库保留三个版本：**v1.0 已完成，v2.0 已完成并冻结，v2.1 为当前共享优化版本（架构文档与 C++ 参考模型已完成，RTL 与验证待推进）。**

## 版本演进

### Cache v1.0：基础架构与 UVM 实践，已完成

v1.0 使用 Verilog 实现简单的阻塞式 Cache，并搭建配套 UVM 验证环境，主要用于熟悉 Cache 的基本工作过程，以及激励、驱动、监视和结果检查等验证方法。

这一版本没有进行深入的微架构优化，也没有设定 PPA 或验证覆盖率的验收要求。**v1.0 已按其学习和实践范围完成**，保留设计与验证代码供阅读、比较和复用；它不代表经过完整覆盖率闭合或工程签核的 Cache IP。

设计位于 [Design/Cache_v1.0](Design/Cache_v1.0)，验证环境位于 [verif_env](verif_env)，架构说明见 [v1.0 技术文档](Architecture/Cache架构文档v1.0.md)。

### Cache v2.0：重新设计的非阻塞 DCache，已完成并冻结

v2.0 从架构和实现上重新组织，采用 SpinalHDL 进行参数化设计，围绕 MSHR、WBB、流水控制及响应通路构建非阻塞 DCache，同时建立模块 IP 与顶层集成分层的验证体系。

这一版本进一步学习并发事务、跨周期数据依赖和资源管理，并把 PPA 目标与验证覆盖率要求纳入开发过程。当前内存侧以整行 valid/ready（V-R）接口为主。

v2.0 已冻结，完整设计和验证保留在 `master` / `v2.0` 分支；相关旧版架构文档归档在 [Archive/Arch2.0](Archive/Arch2.0)。

### Cache v2.1：共享槽池 MSHR/WBB 与 ICache，当前版本

v2.1 是对 v2.0 的小架构更新：

- DCache 使用共享 Slot 池 + 动态 Entry 的 MSHR、共享 FillData 池，以及 DataSlot/Track 解耦的 WBB；
- 新增只读整行取指的 ICache（64B 行对齐，支持非共享基线与共享池方案 B）；
- C++ 参考模型与 gem5 适配默认使用 Tree-PLRU，FIFO/LRU 可显式切换；
- 参数统一由 [Config/param.cfg](Config/param.cfg) 管理，并生成 C++ 与 Spinal 参数配置。

当前已完成架构文档、C++ 参考模型、参数生成与模型自测；v2.1 RTL、DPI/UVM 验证、覆盖率闭合及 gem5 实验环境后续推进。详见 [Architecture 文档导航](Architecture/README.md)。

## 主要特性与设计动机

| 特性 | 引入原因 |
| --- | --- |
| 两级流水与 Stage2 冻结 | 划分处理阶段、控制组合路径长度，并处理接收请求后资源状态发生变化的情况 |
| MSHR 与同行请求合并 | 跟踪多个未完成请求，将同一缓存行的访问合并，减少重复内存读，并支持未命中期间处理其他访问 |
| 共享 Slot/FillData MSHR（v2.1） | 允许多个 Entry 共享请求 Slot 和填充数据槽，减少固定 Entry×Slot 划分造成的资源碎片 |
| WBB 数据槽/Track 解耦（v2.1） | 写回数据槽发送后即可释放，Track 保留到写响应，降低写回缓冲占用 |
| 只读整行 ICache（v2.1） | 按 64B 行对齐取指，支持流水线 Stage2 统一判断与 MSHR 合并重放 |
| 参数统一配置（v2.1） | 由 `Config/param.cfg` 生成 C++/Spinal 参数，避免多套默认值不一致 |
| Way Lock | 保护正在填充、重放的路，避免被再次分配、替换或错误命中 |
| 独立读写响应队列 | 保存命中与重放结果，处理 CPU 反压及不同响应来源的竞争 |
| FIFO、LRU、Tree-PLRU 替换策略 | 学习不同策略的行为、状态维护及与锁定资源配合时的取舍 |
| 整行 V-R 内存接口 | 用地址、整行数据、ID 和完成响应表达读写事务，使 Cache 核心与外部总线协议分开 |
| IP 与顶层分层验证 | 分别检查模块接口契约和实际连接，便于定位问题、安排场景及管理覆盖闭合 |
| C++ 参考模型与稀疏内存 | 提供数据和行为检查依据，并支持可控的内存响应延迟、背压及事务顺序 |

## PPA 与验证目标

### PPA 目标

| 维度 | 目标或当前口径 |
| --- | --- |
| 工艺 | TSMC 28 nm |
| 时钟频率 | **目标 700 MHz**；目前不作为已达成的实现结果 |
| 面积 | 待定，参考可比设计或产品资料，并结合本项目配置确定 |
| 功耗 | 待定，结合可比对象、工作负载和评估条件确定 |

后续 PPA 结果需要同时说明工艺库、PVT 条件、Cache 容量与配置、存储体实现，以及评估处于综合还是布局布线阶段。面积和功耗参考值应在可比条件下使用，具体预算尚未确定。

### 验证与覆盖率要求

v2.0 和 v2.1 将验证点闭合与覆盖率作为开发要求，包含功能覆盖率、代码覆盖率和断言检查。具体目标数值、有效覆盖项、排除项及验收标准仍需细化。

- **功能验证**：以验证点为依据组织 case，检查数据、时序、资源边界和并发组合，并保存场景实际命中的证据。
- **代码覆盖率**：用于发现未执行的逻辑和遗漏场景，结合功能需求审查，不单凭测试数量判断充分性。
- **断言与环境自检**：检查接口协议和关键不变量，确认检查器能识别错误，并避免断言因前提未发生而空通过。
- **分层闭合**：WBB、MSHR 的 IP 验证和 DCache/ICache 顶层集成验证分别登记。

现有 v2.0 验证点及 case 规划见 [DCache v2.0 验证计划](验证计划/DCacheWithMshr)；v2.1 验证计划待补。

## 当前进度

### Cache v1.0

| 对象 | 状态 | 当前范围 |
| --- | --- | --- |
| Cache v1.0 | 已完成 | 简单阻塞式 Cache 架构和 UVM 实践，无 PPA、覆盖率验收要求 |

### Cache v2.0（冻结）

| 对象 | 状态 | 当前范围 |
| --- | --- | --- |
| v2.0 架构与 RTL | 已完成 | 非阻塞 DCache、MSHR、WBB、存储体、替换策略及响应通路 |
| WBB IP 验证 | 已完成 | 覆盖查询、容量、背压、乱序响应、复用、流水及随机等场景 |
| MSHR IP 验证 | 已完成 | 已接入模型、内存代理及基础读写 smoke，专项 case 已按规划完成 |
| DCache 顶层集成验证 | 已完成 | 原 C++ 模型/稀疏内存、CPU 与内存 agent、检查器及基础入口已接入；空态与基础 smoke 在两种时钟下 4/4 通过；已接入 MSHR/WBB 被动检查链和集成 monitor，分层回归通过；见[框架说明](verif_mshr/DCACHE_README.md) |
| C++ 参考模型与内存 | 已完成 | v2.0 模型和稀疏内存用于行为、数据及后端交互检查 |
| PPA 评估与覆盖率闭合 | 搁置，但有初步结果 | 频率目标已定，面积/功耗预算和覆盖率验收标准待细化 |

### Cache v2.1（当前）

| 对象 | 状态 | 当前范围 |
| --- | --- | --- |
| v2.1 架构文档与共享优化规格 | 已完成 | DCache v2.1、ICache v2.1、共享 Slot MSHR、DataSlot/Track WBB 规格及 v2.1 时序图；v2.0 文档归档在 `Archive/Arch2.0` |
| v2.1 C++ 参考模型与参数 | 已完成 | `RefModel/` 提供 DCache/ICache/MEM 行为模型与测试；`Config/param.cfg` 统一生成 C++/Spinal 参数；`make -C RefModel check` 24/24 通过 |
| v2.1 Design/RTL | 未开始 | 当前仍保留 v2.0 的 `Design/Cache_v2.0`；共享 MSHR/WBB、ICache 与 Tree-PLRU RTL 待实现 |
| v2.1 DPI/UVM 与覆盖率 | 未开始 | v2.1 共享优化与 ICache 的验证点、case、DPI/UVM 和覆盖率闭合待推进 |
| gem5 实验环境 | 未开始 | `gem5-exp/` 实验环境与报告待迁入 |
| PPA 评估 | 未开始 | 目标 700 MHz，面积/功耗与覆盖率验收标准待细化 |

各模块的运行结果、适用配置和剩余场景以对应文档为准，详细回归数字与日志不在根 README 中重复维护。

## 目录与文档导航

| 路径 | 内容 |
| --- | --- |
| [Design/Cache_v1.0](Design/Cache_v1.0) | v1.0 Verilog 设计 |
| [verif_env](verif_env) | v1.0 UVM 验证环境 |
| [Design/Cache_v2.0](Design/Cache_v2.0/README.md) | v2.0 SpinalHDL 设计、参数及生成方法；v2.1 RTL 待实现 |
| [verif_mshr](verif_mshr/README.md) | v2.0 IP 验证入口；WBB、MSHR 分别使用 sim_wbb、sim_mshr |
| [RefModel/DCache](RefModel/DCache/README.md) | v2.1 DCache C++ 参考模型 |
| [RefModel/ICache](RefModel/ICache/README.md) | v2.1 ICache C++ 参考模型 |
| [RefModel/MEM](RefModel/MEM/README.md) | C++ 稀疏内存 |
| [Config](Config/README.md) | v2.1 参数配置 `param.cfg` 及生成约定 |
| [scripts](scripts) | 参数生成 `gen_params.py` 与 RefModel 检查汇总 `run_checks.py` |
| [Architecture](Architecture/README.md) | 当前 v1.0/v2.1 架构、接口契约、连接说明及设计取舍 |
| [Archive/Arch2.0](Archive/Arch2.0) | v2.0 历史架构文档归档 |
| [cache-blog](cache-blog/README.md) | Cache 系列技术文档 |
| [验证计划](验证计划) | 各版本验证点与 case 规划 |

主要阅读入口：

- [Architecture 文档导航](Architecture/README.md)
- [DCache v2.1 架构设计](Architecture/DCache架构设计文档v2.1.md)
- [ICache v2.1 架构设计](Architecture/ICache架构设计文档v2.1.md)
- [MSHR 共享 Slot 架构](Architecture/MSHR共享Slot架构设计文档.md)与 [WBB 数据槽/Track 架构](Architecture/WBB数据槽与Track架构设计文档.md)
- [v1.0 技术文档](Architecture/Cache架构文档v1.0.md)
- [v2.0 DCache 架构设计（归档）](Archive/Arch2.0/Cache架构设计文档v2.md)
- [设计问题与取舍记录](Architecture/设计问题与取舍记录.md)
- [Config 参数说明](Config/README.md)
- [WBB 验证说明](verif_mshr/WBB_README.md)与 [MSHR 验证说明](verif_mshr/MSHR_README.md)

## 后续探索

**v2.1 不是最终版本。** 在完成当前架构、RTL、验证和实现评估后，可能继续探索多级 Cache（如 L1/L2）及更多功能。外部总线接入按实际需要，通过独立 adapter 将现有整行 V-R 接口转换为 AXI 或其他协议，作为后续扩展考虑。

这些方向尚未确定具体范围、版本归属和时间安排，会根据学习进展、验证结果和实现成本再作选择。
