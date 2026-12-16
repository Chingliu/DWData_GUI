# plugins 目录规则

根规则见 `dva/AGENTS.md`；层定义见 `docs/architecture/module-ownership.md` §3。
本目录放跨 ABI 插件（`io.dxd` / `engine.m2c` / `engine.matlab`，P2 起陆续建立）。

1. **只依赖 abi / std / third_party**：Qt、domain、application 一律禁止——
   插件是 ABI 的另一侧，不是宿主的一部分。
2. **每个插件一个子目录 + 一份 README**（模板见 module-ownership §6），
   子目录名即交付名（如 `io.dxd/`）。
3. **只导出 `dva_module_entry`**：构建后必须过 `check_exports.py`（p0/abi/tools）。
4. **Qt-free、MATLAB 语义只许进 engine.matlab**（C-10 防腐层的另一侧）。
5. 新插件落位时同时补 `dependency-rules.json` 的层映射 fixture（module-ownership §7）。
