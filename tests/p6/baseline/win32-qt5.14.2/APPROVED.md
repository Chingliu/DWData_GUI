# P6 图像基线（win32 / Qt 5.14.2 / Qwt 6.3.0）

> **基线只能人工签字，CI 永不自动更新**（设计 §11.4）。
> 签字的含义是：评审人**看过这张图**，确认它正确，并同意把它作为回归基准。
> 未签字时 `p6_gates --only visual` 返回 **not_run**——不是通过，也不是失败。

| 文件 | 字节 | sha256 |
|---|---:|---|
| `spec_spectrum.bode.png` | 24968 | `91c91530cd770321b1eca07b6309853ac63a2e4d0667c966d6fb542c13a94fb6` |
| `spec_spectrum.envelope.png` | 10628 | `c8d818e4b8a2988d00bc1ee3049d7352f032b83fb9a75cfc2d04ae044832ba64` |

## 对照来源

- 数据：**合成**（`apps/plot_probe` 的 `make_synthetic_result`），不是引擎输出；
  这一点在探针 JSON 里逐条标了 data_source=synthetic。
- 布局：`ops/plot-bindings.json` 的 claim（伯德图 = 上下双面板，Q1 裁决）。
- 生成命令见 `docs/status/P6-fonts-dpi.md` §3，最后一段传 `ops/plot-bindings.json ops/catalog.json <outdir>`。

## 签字

| 项 | 值 |
|---|---|
| 评审人 | **（未签字）** |
| 日期 | — |
| 结论 | — |

> 签字后把上表三行改成：`评审人 | <姓名>`、`日期 | YYYY-MM-DD`、`结论 | 接受为回归基线`。
> `p6_gates` 判的是「评审人」那一行是否含「未签字」，**不要**只改日期。
