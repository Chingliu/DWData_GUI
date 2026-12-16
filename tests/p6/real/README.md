# P6 真实数据出图（人工比对用）

| 文件 | 内容 | 数据来源 |
|---|---|---|
| `bode.png` | 伯德图（上下双面板：幅值 dB / 相位 deg，x 0–6000 Hz） | `m2c` 在 `fs=12000, N=12000` 下跑出的 `bode.{freq,mag,phase}.qbin` |
| `envelope.png` | 包络谱（单面板，x 0–5999 Hz） | 同上，`envelope.{freq,mag}.qbin` |

## 生成命令

```bash
# DVA_BUILD_UI=ON 构建后
export PATH="<Qt>/bin:<Qwt>/lib:$PATH"
./build-ui/probe/Release/plot_probe.exe --qbin \
  "D:/private_work/16/测试验证结果/方案调研/m2c_qwt_probe/out/data_m2c" \
  bode ops/plot-bindings.json ops/catalog.json out
```

## 这两张图是什么、不是什么

- **是**：旧算法（`m2c`，即 `plotAnalysis` 的 C++ 翻译）的**真实输出**，经 P6 的
  `绑定表 → Builder → 渲染器` 画出来的。曲线数据没有经过任何合成或简化。
- **不是**：本仓 `engine.m2c` 的实时调用——生产装配（`IOpCatalog` / `IEngineFacade`）
  还没接，见 `docs/status/P6-real-data-and-compare.md`。
  结果元数据里如实写着 `engine_id="m2c.reference"`。

## 人工比对时要注意的一件事

`测试验证结果/img/form_01_bode.png` 那张旧系统截图是**模拟数据**
（试验项目写着"图谱 UI 联调（模拟数据）"，12000 Hz / 121265 点 / 3 通道），
与上面这两张图的输入**不是同一份**。所以：

- **可以比**：布局（上下双面板、轴标题、单位、刻度密度）、相位是否展开、
  幅值量级是否同一档；
- **不能比**：曲线形状本身——输入不同，形状本来就该不同。

要"同数据逐点比"，得在 Win7 VM 上用同一份 `inputs/*.mbin` 跑一次旧系统并导出曲线，
见 `P6-real-data-and-compare.md` §3。
