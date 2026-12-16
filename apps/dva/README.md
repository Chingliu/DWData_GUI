# app（dva 最小宿主）

- 职责：可执行入口与依赖装配——日志初始化、崩溃处理器安装、插件发现/加载/卸载、干净退出。
- 公开接口：无（可执行）。`main` 无异常逃逸路径（业务体在 `run()`）。
- 依赖：`dva::bridge`、`dva::platform`。
- 禁止：直接 dlopen；业务规则进 app（领域逻辑归 domain/application）。
- 测试：`app.minimal_loop`（真实插件目录）、`app.no_plugins`（缺目录 → 明确诊断 + 干净退出）、
  `app.diag`（tail → bundle → check_bundle 全链）。
- 已知限制：无业务功能（领域层 P3 起）；启动参数只有插件目录一项。

## 应用图标

`resources/dva.svg` 是唯一矢量源（来自 [SVG Repo](https://www.svgrepo.com/)，
按 [SVG Repo License](https://www.svgrepo.com/page/licensing) 使用：可自由分享与改编、
可用于商业项目、无强制署名要求）。同目录的 `dva-*.png` 与 `dva.ico` 都由它光栅化生成：

- `dva.ico`（16/24/32/48/64/128/256 px，32bpp 带透明）经 `resources/dva.rc.in`
  编入 Windows 可执行文件资源，决定 Explorer / 快捷方式里显示的图标；
- `dva-*.png` 经 `resources/dva.qrc` 编入程序，`run_shell()` 用它们设置
  `QApplication::windowIcon()`，决定标题栏 / 任务栏图标（麒麟侧只有这一条路）。

换图标时改 SVG 重新生成三份位图，不要在构建产物里手改。
