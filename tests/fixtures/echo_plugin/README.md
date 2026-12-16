# 共享测试夹具

这里的代码**不是产品代码**，是被多处复用的测试资产。放这一层的唯一理由：
同一份夹具被两个地方消费时，复制一份必然漂移——改了一边忘了另一边，最后
"契约测试通过"和"宿主能加载"说的不是同一个插件。

## echo_plugin

ABI 契约验证插件，被两处消费：

| 消费者 | 用途 |
|---|---|
| `dva/p0/abi`（9 个门禁） | 加载/协商/兼容矩阵/负向/多输出/并发/取消，共 97 条断言 |
| 产品宿主（P1-S5） | 最小宿主闭环：发现 → 加载 → 协商 → 调用 → 诊断 → 卸载 |

编译两次，同一份源码：

- `dva_abi_echo`：v1.1 插件（48 字节 API，带 `invoke_ex`）
- `dva_abi_echo_v10`：`-DDVA_ABI_EMULATE_V1_0=1`，行为等价的 v1.0 插件（40 字节）
  ——兼容矩阵的另一半，没有它"新宿主 × 旧插件"这一格永远测不到

算子：`test.echo` / `test.multi` / `test.throw` / `test.longrun` /
`test.failafter` / `test.uncancellable`。每个都对应契约里的一条规则，
不是随手加的测试入口（见 `dva/p0/abi/ABI-SPEC.md`）。

## 约束

- **不得引入 Qt、数据库、m2c、DWDataReader**。它必须只依赖 `dva/abi/dva_abi.h`
  与 `dva/abi/dva_output.h`，否则"插件只见 ABI"（C-11）这条红线就没被验证到。
- **使用根目录 `.clang-format`**（2026-10-23 从 p0 的冻结配置改为根配置）。
  它已不在 `p0/` 冻结区，而是被两个构建共用的活代码；为它永久保留一个格式例外，
  例外会烂掉。入口签名上的 `easily-swappable-parameters` 豁免写在文件里并注明原因
  （ABI v1.1 冻结，签名不可改）。
- 改这里的任何算子，都要同步 `ABI-SPEC.md` 与 `dva/p0/abi/tests/` 的断言。

## 决策记录

归属与复用方式见 `dva/docs/adr/ADR-0002-p1-fixture-and-ci-policy.md`。
