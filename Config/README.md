# v2.1 参数配置

`param.cfg` 是 Furina-Cache v2.1 的唯一参数源，C++ 参考模型和 Spinal 配置读取同一份配置生成结果，避免硬件与软件参数各自维护一套默认值。

## 文件

- `param.cfg`：人工编辑的 v2.1 参数；
- `../scripts/gen_params.py`：解析、校验并生成两种语言的参数文件；
- `../RefModel/v2.1/Common/GeneratedParams.hpp`：C++ 生成参数头文件；
- `../Design/Cache/src/main/scala/furina/dcache/GeneratedParamConfig.scala`：Spinal 生成参数对象。

修改参数后执行：

```sh
python3 scripts/gen_params.py
python3 scripts/gen_params.py --check
```

`--check` 在生成文件与 `param.cfg` 不一致时返回失败，可用于回归和提交前检查。

## 配置项与约束

当前平台公共参数固定为 64B Cache 行、32 位字宽、32 位地址。其余参数按 `[dcache]` 和 `[icache]` 分组，包含组/路数、固定资源 MSHR、共享 Slot/Entry/FillData、WBB DataSlot/Track、CPU ID 位宽、总线 outstanding、响应队列深度和默认替换策略。

校验由 `gen_params.py` 统一完成，包括：

- 容量参数为正 2 的幂，Entry 数量不超过 Slot 总数；
- FillData 槽数合法（DCache 为 `[1, mshr_max_entries]`，ICache 为不超过共享 Slot 数的正 2 的幂）；
- WBB Track 数不超过总线 outstanding，派生 Entry/Track ID 宽度不超过总线 ID 宽度；
- CPU 请求 ID 位宽覆盖 MSHR/共享池挂起、Stage2 寄存和响应队列的在途请求上界；
- 地址几何参数满足 tag/index/offset 拆分要求。

非法配置在生成阶段失败；C++ 保留 `static_assert` 和运行时构造检查作为兜底。`cache::Geometry` 和 `DCacheMSHRShared` 的 FillData 构造参数仍保留为模型实验的运行时覆盖接口，默认路径使用 `param.cfg` 生成值；这些运行时覆盖不代表 RTL 参数。
