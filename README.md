# DWData_GUI（DVA）

DVA（Drivetrain Vibration Analysis，传动链振动分析）应用与图形组件的公开仓库。它把
Dewesoft 采集文件（`.dxd` / `.dxz` / `.d7d`）读成统一的数据平面，在分析引擎里做
谱分析 / 阶次分析 / 时频分析，再用 **Qt 5 + Qwt 7** 把结果画成可交互的图谱。

- 许可证：GPL-3.0-or-later（第三方依赖与再分发授权见 `third_party/LICENSE-AUDIT.md`）
- 语言 / 标准：C++17，CMake ≥ 3.16
- 平台：Windows x64（MSVC + Qt 5.14.2）与银河麒麟 V10 SP1（GCC 9.3 + Qt 5.15.2）

> 仓库说明：本仓库从第 0 次提交起只跟踪本 README；源码、cmake 脚本、第三方源码与
> 测试均已放在工作区，按模块逐步纳入版本管理。因此本文描述的是**工作区里的当前代码**。

---

## 1. 快速开始

### 1.1 依赖

| 依赖 | 版本 | 获取方式 |
|---|---|---|
| Qt5 | ≥ 5.14.2（Core/Gui/Widgets/PrintSupport/Svg/OpenGL/Concurrent） | 本机安装，配置时给 `-DQt5_DIR` |
| Qwt | 7.5.2（非官方 fork，三模块） | 源码随仓库：`third_party/qwt-7.5.2/`，无需另装 |
| Dewesoft DWDataReader | ≥ 5.0.8 | 运行时随仓库：`third_party/dwdatareader-5.0.8/`，无需另装 |
| ElaWidgetTools | 随仓库 | `third_party/ElaWidgetTools/`（仅壳层需要） |
| nlohmann/json · spdlog · SQLite · FFTW | 随仓库 | `third_party/*.cmake` 统一接入 |

UI 默认关闭（CI 与无 Qt 机器也要能构建）。要编出带图谱的产品壳：

```bash
cmake -S . -B build \
  -DDVA_BUILD_UI=ON \
  -DQt5_DIR=<Qt 安装>/lib/cmake/Qt5
cmake --build build --parallel
```

常用开关：

| 开关 | 默认 | 含义 |
|---|---|---|
| `DVA_BUILD_UI` | OFF | 构建 `dva::ui` 与图谱探针（需要 Qt5 + Qwt） |
| `DVA_BUILD_SHELL` | ON | 构建 Ela 壳层与 P9 探针（需要 `DVA_BUILD_UI=ON`） |
| `DVA_QWT_WITH_3D` | ON | 构建 `qwtplot3d`，热力图改用 3D 瀑布；缺 GLU 时设 OFF 退回二维热力图 |
| `DVA_BUILD_TESTS` | ON | 构建 ctest 用例 |
| `DVA_DEPS_PROBE` | OFF | 只探测 Qt/Qwt 可达性，不构建 UI |
| `DVA_DXD_SDK` | 自动 | 显式指定 `DWDataReaderLib64.{dll,so}` 路径；默认用 vendored 运行时 |

### 1.2 运行形态

- `dva`：主程序。带壳层时是完整 GUI；不带壳层时是最小宿主（日志 → 插件发现 → 加载协商 → 卸载 → 干净退出）。
- `dva-cli`：命令行宿主。
- `dva-watchdog`：Windows 上的进程兜底看门狗（与主程序同目录）。
- `dxd_rehearsal`：两段式打开的第一段子进程——先探测"这个文件会不会让原生 SDK 崩溃"。
- `plot_probe` / `plot3d_probe`：Qwt 渲染 / 3D 瀑布探针，验证离屏出图、交互类、字体与 DPI。
- `mcr_worker`：MATLAB Compiler Runtime 的 worker 进程（默认 `--stub`，无需 MCR）。

---

## 2. 目录结构与架构

### 2.1 目录地图

```
CMakeLists.txt            顶层构建，按依赖顺序 add_subdirectory
cmake/                    编译选项、Qt/Qwt/Ela 依赖探测、运行时清单
include/dva/              各层的公开头（abi / api / application / bridge / domain / json / platform / store / ui）
src/                      platform · json · domain · store · application · bridge · ui 的实现
apps/                     dva · dva-cli · dva-watchdog · dxd_rehearsal · plot_probe · plot3d_probe · mcr_worker
plugins/                  io.dxd · io.dvc · engine.m2c · engine.matlab（ABI 边界之外）
ops/                      catalog.json（算子契约）· plot-bindings.json（绘图语义）· 各类 schema
tests/                    contract / domain / dxd / p5 / p6 / p7 / p9 / bench 等
third_party/              qwt-7.5.2 · dwdatareader-5.0.8 · nlohmann · spdlog · sqlite · fftw · Ela
skills/                   仓库专属 AI 任务流程
```

### 2.2 分层与依赖方向

顶层 `CMakeLists.txt` 的 `add_subdirectory` 顺序就是依赖顺序：

```
platform ──────────────────────────────┐  (叶子：被所有人依赖，不依赖任何人)
json (叶子工具) ───────────────────────┤
domain ──> store ──┐                   │
domain ──> application ──> bridge ──> apps ──> ui / shell
                        \──── plugins (只经 bridge 的 ABI 边界)
```

| 层 | 职责 | 关键约束 |
|---|---|---|
| `platform` | 日志、崩溃处理、进程、版本 | 叶子层，不依赖任何业务层 |
| `json` | `dva::json` 门面 | 只有 `src/json/Json.cpp` 直接 include nlohmann；禁止自研解析器 |
| `domain` | `Channel` / `Axis` / `PlotSpec` / `TestRun` / `Diagnostic` 等值对象 | 只依赖标准库：禁止 Qt、文件 IO、数据库、插件实现 |
| `store` | SQLite 持久化（P7） | 只依赖 domain + sqlite，不认识 application |
| `application` | P5 业务编排：`Ingestion` / `Scheduler` / `AnalysisService` / `ResultAssembler`，端口在 `ports/` | 不能 include bridge；插件租约经端口注入，适配器在 apps |
| `bridge` | ABI 边界：`PluginHost` / `Catalog` / `Manifest` / `Call` / `Value` | **只有这里允许 dlopen / LoadLibrary** |
| `ui` | P6：`PlotSpec` 构造、渲染器注册表、Qwt 宿主、主题、交互 | 不得依赖 store；may_include 不含 json，所以绑定表解析在 apps |
| `plugins` | ABI 另一侧的能力实现 | 每个插件只导出 `dva_module_entry`；不链接产品库、不使用 Qt |
| `apps` | 可执行入口与依赖装配 | 不直接 dlopen；不含业务规则 |

**八条架构红线**（违反即缺陷，详见根目录 `AGENTS.md`）：

1. 只有 `src/bridge` 允许 `dlopen` / `LoadLibrary`；plugin 内部只有 `io.dxd` 的 SDK 绑定文件被放行。
2. MATLAB 语义（`mxArray` / `mcl*`）不得越出 `engine` 插件。
3. `ui` 不得依赖 `store`，数据流必须经 `application`。
4. `domain` 只依赖标准库。
5. `platform` 是叶子。
6. 数值可复现：禁 `-ffast-math` / `-Ofast` / `-march=native`，统一 `-ffp-contract=off`。
7. ABI 头两份镜像逐字节一致。
8. JSON 只有一个实现（vendored nlohmann + `dva::json` 门面）。

**一条数据流**：`io.dxd` 把文件读成数据平面 → `application` 的 `IngestionService` 登记测试运行与通道、
`Scheduler` 调度 `engine` 插件执行算子 → `ResultAssembler` 产出 `AnalysisResult`
→ `ui` 用绑定表把结果组装成 `PlotSpec` → 渲染器画出图谱 → `store` 持久化结果供结果页重建。

---

## 3. dxd 文档怎么解析

解析由 **`plugins/io.dxd`** 完成。它只做"读数据"，不做任何信号处理——那是分析引擎插件的事。

### 3.1 SDK 怎么来：运行时 dlopen，编译期零依赖

Dewesoft 只提供 `DWDataReaderLib64.dll` / `DWDataReaderLib64.so`，没有 `.lib` 导入库。
所以 `io.dxd` 在 `sdk_binding.cpp` 里用 `LoadLibraryW`（Windows）/ `dlopen(RTLD_NOW | RTLD_LOCAL)`
（Linux）**运行时加载**，函数指针存在全局唯一的 `sdk::api` 表里：

1. `sdk_types.h` 自己声明 `DWFileInfo` / `DWChannel` 与全部函数指针签名，不 include 官方头
   （官方头用 `__int64` 与 `dllimport`，GCC 编不过）。
2. `static_assert` 把布局钉死：`DWFileInfo` = 24 字节、`DWChannel` = 336 字节，逐字段偏移量
   来自 MSVC 与 GCC 双平台原生编译器实测；SDK 升级改了布局会**编译期报错**，而不是运行时读垃圾。
3. 加载后做符号完整性自检：12 个必需导出函数（`DWGetVersionEx` 可选）缺任意一个就整体失败；随后必须调用 `DWInit`
   （漏掉会让第一次 `io.open` 报"已达上限"）；再用 `DWGetVersionEx` 校验版本 ≥ 5.0.8。
4. 查找顺序：`DVA_DXD_SDK_PATH` 环境变量（完整路径）→ 可执行文件同目录 → 系统搜索路径。
   **不从当前工作目录找**，避免加载不可信目录里的库；加载失败只让插件能力缺失，不崩溃、
   不中止宿主启动（降级是模块级的）。
5. 载入结果（成功 / 失败原因 / 实际路径）缓存在 `std::call_once` 里，幂等。

### 3.2 五个 op 与会话状态机

插件只导出 `dva_module_entry`（ABI v1.2），按 op id 分派到五个操作，`io.dxd.cpp` 里的
`session` 状态为 `empty → open → closed`：

| op | 作用 | 要点 |
|---|---|---|
| `io.probe` | 探测能否打开 | 只查路径非空、扩展名（dxd/dxz/d7d）、SDK 可用、**真开一次再关**（借临时槽位）；损坏文件返回 `UNSUPPORTED` + 原因。槽位满则返回 OK + "未验证"诊断，不误报打不开 |
| `io.open` | 打开文件 | 借 reader 槽位，`DWOpenDataFile` 拿 `sample_rate / duration / start_store_time`；立即取 `native_channel_count` 回填 `file[3]`；SDK 返回码按契约映射（文件损坏→`UNSUPPORTED`，路径问题→`INVALID_VALUE`） |
| `io.channels` | 枚举可读通道 | 两阶段：`BUFFER_TOO_SMALL` 报所需字节数，正式调用填 `dva_channel_desc[]`；只枚举一次（`enumerated` 标志），指针指向 `unique_ptr` 持有的 string，生命周期内地址稳定 |
| `io.read` | 读样本 | 参数校验 → count 上限（`INT32_MAX`）→ `want = min(count, total-start)` → 容量检查（samples 与 timestamps **原子失败**）→ 调 SDK → 判定；`want < count` 返回 `PARTIAL`，不是失败 |
| `io.close` | 关闭 | 幂等；清通道表时 `channels` 与 `enumerated` **一起复位**（否则复用会话重开后会被误判为"没有通道"） |

### 3.3 reader 槽位与并发

SDK 的 reader 槽位是**进程级全局状态**：

- `DWAddReader` 只在借不到空闲槽位时调一次；`slot_pool` 上限 `kMaxSlots = 8`，`close` 只归还槽位
  （SDK 没有 `DWRemoveReader`，槽位只能复用不能释放）。
- 每次 SDK 调用前必须 `DWSetActiveReader(slot)`，且全程持模块级互斥锁 `sdk_mutex()`。
  多个会话因此是**逻辑并发、物理串行**。

### 3.4 通道与时间戳契约

- 通道类型映射：`DW_CH_TYPE_SYNC → DVA_CH_SYNC`、`ASYNC → ASYNC`、`SV → SCALAR`。
  未知值保守映射成 ASYNC，但标 `kind_known=false`，**不获得 rc=10 的接受资格**。
- 不支持的通道**不列进 `io.channels`，但要按五类点名诊断**（`classify.h` 纯函数）：
  `array`（`array_size>1`）、`text`、`complex`、`binary`（含 CAN/bytes）、`unknown_kind`；
  各计计数并记录最多 8 个原生索引，避免"338 通道列表只有 335 条却不知为何"。
- 样本统一是 scaled `double`（F64），异步通道额外带 `timestamps`（F64 秒）。
- 时间戳判定原则：**无法解释就失败，可疑就降级**。
  - 有效域检查：NaN（哨兵残留）、Inf、负值、跨度超过文件时长均失败；
    上界用**跨度**而非绝对时刻（真实样本里异步通道时间戳可能从 62 s 起，绝对判据会错杀合法文件）。
  - `rc == 10`（`CAN_NOT_SUPPORTED`）是版本敏感例外（实测于 SDK 5.0.8）：只有**已识别的异步通道
    且带时间戳输出**才接受，否则失败；升级 SDK 必须重跑 `io.dxd.smoke`。
  - 样本里的 NaN 是合法缺失（传感器掉线），保留；Inf 物理上不可能，拒绝。
  - 时间戳非严格递增：写诊断但状态码仍是 OK/PARTIAL（可定位、已降级）。

### 3.5 怎么验证

```bash
# 运行时默认取 third_party/dwdatareader-5.0.8/<平台>/ 下的二进制；
# 也可用 -DDVA_DXD_SDK=<path> 或环境变量 DVA_DXD_SDK_PATH 显式指定
ctest --test-dir build -R 'io.dxd' --output-on-failure
```

相关用例：`tests/dxd/io_dxd_smoke.cpp`、`io_dxd_consistency.cpp`、`io_dxd_negative.cpp`，
以及 golden 数据 `tests/fixtures/dxd_golden/my_data_zhongjian.golden.json`。
`dxd_rehearsal` 子进程负责"两段式打开"：先用退出码判断文件会不会让原生 SDK 崩溃，再在宿主里真正打开。

**已知限制**（诚实清单，来自 `plugins/io.dxd/README.md`）：

- `array_size > 1` 的数组通道、复数 / 文本 / CAN 通道暂不支持（会在诊断里点名）。
- `DW_CH_TYPE_SV` 分支只有 mock 覆盖，无真实样本证据。
- 任意恶意输入的崩溃安全不保证——原生 SDK 崩溃无法用 try/catch 拦，需进程隔离才能根治。

---

## 4. Qwt 7 怎么把结果画成图

### 4.1 Qwt 7 的接入方式

`third_party/qwt7.cmake` 把 Qwt 7.5.2 源码编成**三个共享库**（对齐上游三模块布局）：

| target | 内容 | 依赖 |
|---|---|---|
| `dva_qwtcore` | 颜色映射、序列容器、栅格数据、刻度引擎，及 SIMD argminmax | Qt5::Core/Gui |
| `dva_qwtplot` | 2D 绘图：`QwtPlot` 系、极坐标、SVG/OpenGL 画布 | core + Widgets/PrintSupport/Svg/OpenGL/Concurrent |
| `dva_qwt3d` | 3D 曲面（`Qwt3DPlot` + waterfall/surface），可选 | core + OpenGL::GLU（**不依赖 qwtplot**） |

`dva::qwt` 是指向 `dva_qwtplot` 的别名，所以业务代码写 `target_link_libraries(... PRIVATE dva::qwt)`
即可，与旧版单 DLL 时写法一致。几个关键点：

- `dva_require_qwt()`（`cmake/DvaDependencies.cmake`）优先用树内源码；删掉 `qwt-7.5.2/` 才回退到
  6.3.0 或外部 `QWT_ROOT`。
- 导出宏三对：`QWTCORE_DLL`/`QWTCORE_MAKEDLL`、`QWT_DLL`/`QWT_MAKEDLL`、`QWT3D_DLL`/`QWT3D_MAKEDLL`；
  `*_DLL` 必须 PUBLIC，`*_MAKEDLL` 必须 PRIVATE。
- `qwt_simd_argminmax_avx2.cpp` 必须**单文件**带 `/arch:AVX2` / `-mavx2`（CPUID 运行期分发，漏了只是变慢）。
- 3D 的 shader `shaders.qrc` 必须进源列表并开 `AUTORCC`，否则运行时找不到 `:/shaders/*.vert`，
  **3D 整块空白但进程正常退出 0**（典型静默失败）。
- 树内有一处针对 qwt7 的本地补丁：`qwt3d_plot.cpp` 在 item 绘制后绑定共享 VAO，否则 core profile 下
  只有曲面、没有坐标轴。`apps/plot3d_probe` 用"切面前后差分 `axes_diff ≥ 200`"守这个回归。
- 使用方必须带 `/utf-8`（MSVC）——qwt7 有上百个含非 ASCII 字节的头文件；顶层已全局加好。

### 4.2 从分析结果到一张图：完整链路

```
ops/catalog.json ─┐
ops/plot-bindings.json ─┴─> load_bindings()        [apps/dva/plot_bindings.cpp]
                               │  PlotBindingTable
AnalysisResult（共享句柄）─────┤
                               v
                    build_plot_spec()             [src/ui/PlotSpecBuilder.cpp]
                               │  PlotSpec = Header(A/B/C 区) + Payload
                               v
                    domain::validate_spec()       [src/domain/PlotSpec.cpp]
                               │  纯函数；kError 拒绝渲染，kInfo 可画空坐标系
                               v
                    PlotRendererRegistry::find(form)
                               │  IPlotRenderer::create_host()
                               v
                    QwtPlotHost::set_spec() → rebuild()
                               │
                    QwtPlotCurve / QwtPlotSpectrogram / QwtPlotBarChart / Qwt3DWaterfall
```

**绘图语义的唯一事实源是 `ops/plot-bindings.json`**（ADR-0033）：哪个输出当 x / y、几个面板、
矩阵行列方向、显示采样策略都在这里；单位归 `ops/catalog.json`，这里的 `unit` 只作交叉校验。
`apps/dva/plot_bindings.cpp` 把两份 JSON 解析成 `PlotBindingTable`（放在 apps 而不是 ui，因为 ui
层不允许 include json），并把"输出名"换成算子目录里的下标。

`build_plot_spec()` 是纯函数：输入 `AnalysisResult` 共享句柄与 `PlotBinding`，输出 `PlotSpec` +
诊断。`PlotPayload` 里的指针指向结果里的数组，`keep_alive` 持有 `shared_ptr<const AnalysisResult>`，
所以即使结果被从可查询集合里摘掉，图仍然有效。

`PlotSpecHeader` 分三区，分区理由只有一个但很硬：

- **A 图谱定义**：`kind` / `form` / `title` / `panels` / `series` → 进 `spec_digest`，进 P7 持久化。
- **B 结果追溯** `trace`：`result_id` / `op_id` / `engine_id` / 参数摘要 / 质量 / 上下游诊断 → 进摘要。
- **C 运行时事实** `runtime` / `theme_id`：**不进** `spec_digest`——`display_facts` 随视口变化，
  若进摘要，同一张图缩放一次就产生新摘要，P7 重载必然判 `spec_digest_mismatch`。

### 4.3 渲染器：按 RenderForm 注册，不按 PlotKind

`PlotKind`（16 种：伯德图、包络、阶次谱、轨道图、瀑布图……）是**业务身份**；
`RenderForm`（6 种：`kLine` / `kMultiPanelLine` / `kHeatmap` / `kPolar` / `kParametric` / `kBar`）
才是**用哪个渲染器**的依据。`IPlotRenderer` 只负责"画"（`form()` / `can_render()` /
`create_host()` / `render_offscreen()`），缩放、平移、读数都在 `IPlotHost` 里——这样离屏导出
不会连带构造交互对象。能力协商也按 `RenderForm` 做：renderer 声明 → host 结合数据裁定
`supported()` → 页面只按 `supported()` 启用按钮。

`make_builtin_renderers()`（`src/ui/qwt/QwtLineRenderer.cpp`）注册：

- `QwtLineRenderer(kLine)` / `(kMultiPanelLine)` / `(kParametric)` / `(kBar)`：共用 `QwtPlotHost`，
  装配差异在 `host.rebuild()` 里按 form 分支。
- `kPolar`：`make_polar_renderer()` 单独实现（Qwt 7 里 `QwtArraySeriesData<T>` 变抽象类，补了
  一个 override `boundingRect()` 的子类）。
- `kHeatmap`：`DVA_QWT_WITH_3D=ON` 时用 `Qwt3DWaterfallRenderer`（3D 瀑布），否则退回
  `QwtHeatmapRenderer`（二维 `QwtPlotSpectrogram`）。**形态不变，只换渲染器实现**——这样加画法
  不需要新增 `RenderForm`，不动绑定表 / digest / 金样。回退是开关，不是 patch。

注册表 `PlotRendererRegistry::find()` 找不到形态时**不静默回落到别的形态**（画错图比白屏更难查），
而是记 `no_renderer_for_form` 诊断并返回失败。

### 4.4 QwtPlotHost：装配、交互与离屏共用一条路

`QwtPlotHost`（`src/ui/qwt/`）是 2D / 柱状 / 极坐标 / 二维热力图的宿主：

- **控件层级**：`container_` → `QScrollArea` → `page_` → 面板。每面板最小高度 220 px，放不下就滚；
  分解类算子（EMD/EEMD/VMD）十几个面板也不会把窗口撑出屏幕。`cols > 1` 时改用 `QGridLayout`。
- **装配**：`set_spec()` 先 `domain::validate_spec()`，**校验通过才替换 spec**；失败保留上一张图。
  `generation` 单调递增，旧代更新丢弃。所有更新（首次 / 增量 / 离屏）都走 `rebuild()`——
  分开写两条必然漂移，旧系统"导出的图和屏幕不一样"就是这么来的。
- **曲线**：`QwtPlotCurve` + `setRawSamples`。裸指针必须地址稳定，所以隐式 x 与显示序列都放
  `shared_ptr` 里；`keep_alive` 保证结果数组在回调期间不被释放。
- **大点数**：`DisplaySampler` 按 `DisplayMode`（`kFull` / `kMinMaxBucket` / `kLttb` / `kStride`）
  做显示采样。自动符号在 >2000 点时必须关掉。`display_facts` 回写源点数与实际绘制点数。
- **共享 x 轴**：按 `sd.x` 指针分组联动——同一根 x 数组的面板共享范围，不同 x 互不干扰
  （避免把 0..3385 的阶次面板和 0..12000 的频率面板压成一条头发丝）。
- **主题**：全仓只有 `QwtThemeAdapter::apply_theme()` 把明暗主题落到 Qwt（画布、网格、轴、标题），
  曲线颜色走 `theme.series_color(slot)`（8 个色槽）。换主题时逐条重设 pen。
- **交互**：每面板一套 `QwtPlotAxisZoomer`（qwt7 rename 自 `QwtPlotZoomer`）/ `QwtPlotPanner` /
  `QwtPlotMagnifier`，绑在该面板 canvas 上；`CanvasWatcher` 把 MouseMove 转成读数，
  60 Hz 节流；`PlotHoverReadout` 负责十字线与 `X:/Y:` 浮层。
- **离屏导出**：`render_offscreen()` 建一个无 parent 的 host，复用同一份 `rebuild()`，
  再 `QwtPlotRenderer` 出 `QImage`；**不调 `show()`**。字体两查：`inFont()` 判中文字形缺失，
  `QFontInfo` 判族被替换——"字体存在"不能靠 family 名字，缺字形时宽度仍是正的、画出来是方块。

### 4.5 3D 瀑布（可选）

`Qwt3DWaterfallRenderer` 接管 `kHeatmap`：`MatrixData` 是行优先 `z[row*cols+col]`，而
`Qwt3DWaterfall` 的口径是 x = bin 值、y = 深度（帧序）、z = 幅值。因此：

- 一条 trace = **一列** = 某一时刻的频谱；
- `setBinValues(y[])`（深度轴承载时间 / 转速，bin 轴承载频率 / 阶次），
  `setTraceCapacity(cols)` 后逐列 `pushTrace`。

搞反的症状是"图能出来但轴对调"，而那种图看起来完全正常，所以映射只按契约写、并对 `rows/cols`
做下界检查。宿主 `widget()` 返回 `QSplitter`（上 3D、下二维频率切面），切面是读数的唯一入口
（3D 只能看形状）；切面值来自分析参数 `select_fs`，不是从图里猜；离屏导出只含 3D 帧缓冲。

> 3D 需要在 `QApplication` 之前设置 3.3 CoreProfile 的 `QSurfaceFormat`（在 `apps/dva/main.cpp` 里），
> 否则麒麟默认只给 GL 3.1 → shader 编译失败 → 静默白屏。缺 GLU 时设 `-DDVA_QWT_WITH_3D=OFF`
> 可退回二维热力图，不必改任何源码。

---

## 5. 测试与证据

```bash
cmake -S . -B build -DDVA_BUILD_UI=ON -DQt5_DIR=<...> -DDVA_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure -LE soak
```

测试分布：

- `tests/contract/`：bridge 生命周期、manifest、capability、invoke、数据平面等 ABI 契约。
- `tests/dxd/`：dxd 冒烟 / 一致性 / 负向用例（依赖原生 SDK 与样本）。
- `tests/p5/`：应用编排（摄取、调度、结果装配、批处理、比较、重启恢复…）。
- `tests/p6/`：图谱规格 / 显示采样 / 交互 / 主题 / 诊断；`tests/p6/real/<平台>-qt<版本>/` 是
  按平台与 Qt 版本分开的视觉基线（Windows 与麒麟的字体 / DPI 不同，不能共用）。
- `tests/p7/`：SQLite 持久化；`tests/p9/`：壳层与端到端工作流。
- `tests/bench/`：日志基准；`test_p6_gates` 类的视觉门禁逐像素比较，阈值 L1 ≤ 2.0。

**证据纪律**：单平台绿灯不算跨平台；新行为先写会失败的测试再实现；视觉基线重生成必须人工复核，
不能让新图直接变成新基线。详见根目录 `AGENTS.md` 的"AI 生成代码的验收"。

---

## 6. 进一步阅读

| 主题 | 位置 |
|---|---|
| 工程规则（构建、算法对标、提交规范） | 根目录 `AGENTS.md` |
| 插件契约与 SDK 细节 | `plugins/io.dxd/README.md`、`plugins/AGENTS.md` |
| Qwt 7 接入、补丁与切换步骤 | `third_party/qwt7.cmake`（文件尾有 6.3.0 → 7.5.2 的完整切换清单与双平台实测记录） |
| Dewesoft 运行时与许可 | `third_party/dwdatareader-5.0.8/README.dva.md` |
| 绘图语义 | `ops/plot-bindings.json`（文件头注释说明与 catalog 的分工） |
| 图谱规格与不变量 | `include/dva/domain/PlotSpec.h`、`include/dva/ui/IPlotRenderer.h` |
| 应用入口与壳层装配 | `apps/dva/main.cpp`、`apps/dva/README.md` |
| 仓库专属 AI 流程 | `skills/dva-repo-survey/`、`dva-tdd-implement/`、`dva-evidence-review/` |
