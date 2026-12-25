# DCache v2.1 共享优化时序图

本目录记录 v2.1 的共享资源和请求握手时序。Stage1 只接收请求并发起 R1 读取，提交由 Stage2 统一判断。详见 [DCache v2.1 §11–12](../../DCache架构设计文档v2.1.md)。

- [stage2-admission.svg](stage2-admission.svg) 展示 MSHR 已满时的命中、等待和恢复。每个 E 标记对应上升沿，状态按沿前值展示。
- [filldata-backpressure.svg](filldata-backpressure.svg) 展示数据槽全满时第 5 笔响应的等待与恢复，状态取上升沿前值。
- `mshr-shared-fill-append-release.svg`：共享 Slot MSHR 在 FILL 期间追加只读 Slot，以及尾 Slot 重放与追加同拍时 Entry 延迟释放、Way Lock 保持到 post-tick 条目失效；
- `wbb-dataslot-track.svg`：DataSlot 在 send 握手后立即释放并被下一个 Track 复用，而 Track 保留地址/状态直到 memWriteResp。

重新生成 SVG：

```sh
wavedrom --input Architecture/figures/v2.1_dcache_shared/filldata-backpressure.json > Architecture/figures/v2.1_dcache_shared/filldata-backpressure.svg
wavedrom --input Architecture/figures/v2.1_dcache_shared/stage2-admission.json > Architecture/figures/v2.1_dcache_shared/stage2-admission.svg
wavedrom --input Architecture/figures/v2.1_dcache_shared/mshr-shared-fill-append-release.json \
  > Architecture/figures/v2.1_dcache_shared/mshr-shared-fill-append-release.svg
wavedrom --input Architecture/figures/v2.1_dcache_shared/wbb-dataslot-track.json \
  > Architecture/figures/v2.1_dcache_shared/wbb-dataslot-track.svg
```

图中每拍使用4个绘图刻度，`x` 表示无效字段，`conceptual` 表示抽象状态序列；图用于说明 v2.1 的时序差异，不代表已实现 RTL 或固定传播延迟。
