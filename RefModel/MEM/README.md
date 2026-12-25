# 稀疏内存 C++ 模型

`cache::SparseMemory` 定义于 `SparseMemory.hpp`，使用 C++17 和 Cache 模型公共类型。
没有 SystemC、TLM、线程、时钟或延迟调度依赖。
旧实现及其 testbench/helper 保留在 v2.0 分支的 `RefModel/legacy/systemc`，不参与当前构建。

## API

| 接口 | 语义 |
| --- | --- |
| `SparseMemory(pageSize = 4096)` | 页面大小为正的2次幂，否则抛 invalid_argument |
| `read(uint64_t addr, uint8_t* dst, size_t size) const` | 字节区间读取；未分配区域读零，不分配页面 |
| `write(uint64_t addr, const uint8_t* src, size_t size)` | 字节区间写入，按需分配页面，支持跨任意多页 |
| `readLine(Addr)` / `writeLine(Addr, const Line&)` | Cache公共Line类型，要求块对齐 |
| `reset()` | 释放所有页面，回到全零逻辑内存 |
| `allocatedPages()` / `pageSize()` | 观测分配页数与页面大小 |

字节接口为64位地址；整行接口使用当前32位 `Addr`。
地址区间不能发生64位溢出；长度为零时允许空指针且不做操作。
非零长度的空指针、未对齐整行访问会抛异常，调用者负责处理。
每字显式按低字节在低地址转换，不依赖CPU主机端序。
最低字节地址对应 `Line[0][7:0]`，也对应 SV packed line 的 `[7:0]`。

该类只维护存储内容。请求握手、延迟及乱序响应由测试或仿真环境控制。v2.1 的 Stage2 测试分别创建后端内存和 CPU 顺序视图，排空后检查写回结果。原 UVM 的 DPI 使用 v2.0 分支的 `RefModel/MEM/SparseMemory.hpp`。

```sh
make -C RefModel run-memory run-dcache-stage2
```

`run-memory` 覆盖跨页读写、初值、覆盖写、实例隔离、字节顺序、复位和非法参数。
