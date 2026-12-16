# P6 测试编号索引（PV-*）

> 设计 §12 定义了 55 个 `PV-*` 编号。**索引是编号 → 断言文案的映射**：
> 断言文案里带编号的，索引直接引用；还没带编号的，在这里登记归属，
> 由 `tools/check_p6_test_ids.py` 校验「设计里的每个编号都在索引里」与「索引引用的文件存在」。

> **为什么不是逐个改断言文案**：100+ 条断言改名会产生一次巨大的、与行为无关的 diff，
> 而它的价值（可追溯）用索引 + 门禁同样拿得到。改名留到下一次触碰该文件时顺手做。

| PV 编号 | 归属测试文件 | 说明 |
|---|---|---|
| `PV-F-04` | `dva/tests/p6/plot_spec_test.cpp` | 功能/契约用例（I-1…I-12） |
| `PV-N-01` | `dva/tests/p6/display_sampler_test.cpp` | 负向/变异用例（采样与索引） |
| `PV-N-02` | `dva/tests/p6/display_sampler_test.cpp` | 负向/变异用例（采样与索引） |
| `PV-N-03` | `dva/tests/p6/display_sampler_test.cpp` | 负向/变异用例（采样与索引） |
| `PV-N-04` | `dva/tests/p6/display_sampler_test.cpp` | 负向/变异用例（采样与索引） |
| `PV-N-05` | `dva/tests/p6/display_sampler_test.cpp` | 负向/变异用例（采样与索引） |
| `PV-N-06` | `dva/tests/p6/display_sampler_test.cpp` | 负向/变异用例（采样与索引） |
| `PV-SC-01` | `dva/tests/p6/interaction_test.cpp` | 场景用例（缩放/读数/生命周期） |
| `PV-SC-02` | `dva/tests/p6/interaction_test.cpp` | 场景用例（缩放/读数/生命周期） |
| `PV-SC-03` | `dva/tests/p6/interaction_test.cpp` | 场景用例（缩放/读数/生命周期） |
| `PV-SC-04` | `dva/tests/p6/interaction_test.cpp` | 场景用例（缩放/读数/生命周期） |
| `PV-SC-05` | `dva/tests/p6/interaction_test.cpp` | 场景用例（缩放/读数/生命周期） |
| `PV-SC-06` | `dva/tests/p6/interaction_test.cpp` | 场景用例（缩放/读数/生命周期） |
| `PV-SC-07` | `dva/tests/p6/interaction_test.cpp` | 场景用例（缩放/读数/生命周期） |
| `PV-SC-08` | `dva/tests/p6/interaction_test.cpp` | 场景用例（缩放/读数/生命周期） |
