# plugins 层（跨 ABI 插件）

- 职责：ABI 另一侧的进程外能力实现（`io.dxd` / `engine.m2c` / `engine.matlab`，P2 起陆续建立）。
- 现状：**空目录**——P1 只冻结层与规则，还没有任何插件；`tests/fixtures/echo_plugin/`
  是测试夹具，不是产品插件（ADR-0002）。
- 公开接口：每个插件只导出 `dva_module_entry`（ABI v1.1，见 `p0/abi/ABI-SPEC.md`），
  构建后必须过 `p0/abi/tools/check_exports.py`。
- 依赖：只允许 `abi` / `std` / `third_party`。Qt、domain、application 一律禁止
  （C-05/C-07/C-11b，见 `docs/architecture/dependency-rules.json`）。
- 禁止：`mxArray`/`mcl*` 出现在 engine.matlab 之外（C-10）；宿主侧直接 dlopen 插件
  路径以外的动态库（C-09）。
- 测试：每个插件自带 smoke + 导出面检查；跨 ABI 兼容矩阵在 `tests/contract/`。
- 建立顺序：先建子目录与 README（模板 `docs/architecture/module-ownership.md` §6），
  同一 PR 补 `dependency-rules.json` 的层映射与负向 fixture（同文件 §7）。
