# tests 目录规则

根规则见 `dva/AGENTS.md`。

1. **`fixtures/` 零依赖**：echo 夹具只依赖 `dva/abi/*.h` 与标准库（ADR-0002），
   引入 Qt/m2c/IO = 缺陷；它是 p0 门禁与产品树共用的**唯一一份**源码，不许复制分叉。
2. **测试临时文件只写构建目录**（`DVA_TEST_TMP_DIR`），写进源码树会弄脏干净构建检查。
3. **测试自身的线程安全**：取消令牌用 `std::atomic`（`volatile` 是数据竞争）。
4. **"必然失败"的路径要两端成立**：构造失败输入时选两端行为一致的构造
   （2026-10-23 教训：不存在的目录在 Windows 会落到盘根）。
5. 测试日志目录名不得与可执行文件同名（Linux 无 .exe 后缀，mkdir EEXIST）。
6. **起 `dva.exe` 的用例必须注入 `DVA_TEST_AUTOLOGIN=1`**。

   `DVA_BUILD_UI=ON` + `DVA_BUILD_SHELL=ON` 时 `dva.exe` 是完整应用，装配完会弹
   **两个模态框**：`LoginDialog`（`main.cpp:860`），登录成功后若
   `must_change_password` 再弹 `ChangePasswordDialog`（`main.cpp:881`）。两者都是
   `exec()` 的模态循环——测试进程里没有人能点"确定"，也没有人去关窗，于是：

   * 用例**超时**（不是失败，是挂死到 ctest 的 TIMEOUT）；
   * 异步日志队列从不排空，`dva.log` 是 **0 字节**；
   * 依赖日志的用例**级联失败**（`app.diag` 报 "diag tail 读到 0 条事件"）。

   2026-11-05 实测：`app.minimal_loop` 挂 4926 s、`app.no_plugins` 挂 1500 s。
   这正是 `tests/CMakeLists.txt:526` 的 `DVA_APP_HEADLESS_ENV` 存在的原因，
   并由此产出「为什么必须有这条路」的长注释（`main.cpp:829-836`）。

   **规则**：新增任何以 `COMMAND dva ...` 方式启动的用例，`ENVIRONMENT` 里必须带
   `DVA_APP_HEADLESS_ENV`（或等价的 `DVA_TEST_AUTOLOGIN=1`）。不要用
   `timeout`/`sleep` 去"等它自己退出"——那只是把挂死变成更慢的挂死。

   ```cmake
   add_test(NAME app.something COMMAND dva <args>)
   set_tests_properties(app.something PROPERTIES
       ENVIRONMENT "${DVA_APP_HEADLESS_ENV}")   # 少这一行 = 下一个 4926 秒
   ```

   注意 `DVA_APP_HEADLESS_ENV` 是 `;` 拼接的 CMake 列表，**值里不能再有 `;`**，
   否则整段 `ENVIRONMENT` 会被拆坏（同样的坑，别再踩一次）。

   **这条规则不适用于 UI 探针**：`DvaMainWindow` 构造时**不弹**登录框（§9.3 的
   门禁纪律——模态框写进构造函数会把所有 UI 探针一起卡死）。`p9.shell_smoke` /
   `p9.user_card` 这类直接 `new DvaMainWindow(ctx)` 的用例不受影响，
   **不需要**也不要加这个变量。

   产品默认行为不变：不设这个变量时登录流程逐字不变，只是 `sign_in_seed()`
   代替手输（仍是**真实**的登录，不绕口令校验），并跳过强制改密（不去改用户库）。
