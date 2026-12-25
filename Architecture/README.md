# Architecture 文档导航

本目录按架构版本组织；设计问题记录、DebugNote 与时序图属于跨版本公共资料，放在顶层。

## 顶层公共资料

- [设计问题与取舍记录](设计问题与取舍记录.md)
- [DebugNote](DebugNote/)
- [时序图 figures](figures/)

## v1.0

- [Cache架构文档v1.0.md](Cache架构文档v1.0.md)：包含 v1.0 的 ICache 与 DCache 基础架构。

## v2(Archive)

<!--配套 [v2.0 参考模型](../RefModel/v2.0/DCache/README.md)和[现有 UVM 环境](../verif_mshr/README.md)。 -->
v2 只包含 DCache 架构，现以优化，只保留架构文档在Archive
<!-- 
- [DCache架构设计文档v2.md](v2/DCache架构设计文档v2.md)
- [DCache顶层集成与连接说明.md](v2/DCache顶层集成与连接说明.md)
- [MSHR_IP架构设计文档.md](v2/MSHR_IP架构设计文档.md)
- [WBB_IP架构设计文档.md](v2/WBB_IP架构设计文档.md) -->

## v2.1

v2.1 的 DCache 和 ICache 都在 Stage2 统一判断命中与资源。DCache 使用共享 MSHR 和共享 WBB，ICache 使用只读整行取指和共享 FillData。两者使用 [v2.1 参考模型](../RefModel/README.md)。

- [DCache架构设计文档v2.1.md](DCache架构设计文档v2.1.md)
- [ICache架构设计文档v2.1.md](ICache架构设计文档v2.1.md)
- [MSHR共享Slot架构设计文档.md](MSHR共享Slot架构设计文档.md)
- [WBB数据槽与Track架构设计文档.md](WBB数据槽与Track架构设计文档.md)
- [DCache 共享时序图](figures/v2.1_dcache_shared/README.md)与 [FillData 满池反压](figures/v2.1_dcache_shared/filldata-backpressure.svg)
- [ICache 接收、冻结与 FillData 反压时序图](figures/v2.1_icache/stage2-admission.svg)
- [ICache 尾 Slot 重放与同行合并同拍](figures/v2.1_icache/fill-replay-merge.svg)
