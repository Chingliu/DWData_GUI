# DVA 工程规则（AGENTS）

> 本文件是 DVA 产品树的**精简根规则**（T-ENG-019）。它只放"每次会话都要生效、
> 一条命令能判真假"的常驻约束；详细机制在引用的文档里，不在这里复制——
> 复制会漂移。工作空间级规则（构建环境、算法对标铁律、提交规范）见仓库根
> `AGENTS.md`，本文件不重复。

## 架构红线（违反即缺陷）

1. **只有 `src/bridge` 允许 dlopen / LoadLibrary**（宪法 C-09）。其余层直接加载插件 = 绕过端口。
2. **MATLAB 语义不得越出 engine 插件**（C-10）：`mxArray`/`mcl*` 只存在于插件目录。
3. **`ui` 不得依赖 `store`**：数据流必须经 `application`，否则 SQL 会长进窗口类。
4. **`domain` 只依赖标准库**：Qt、文件 IO、数据库、插件实现一律禁止。
5. **`platform` 是叶子**：被所有人依赖，不依赖任何人。
6. **数值可复现**：禁 `-ffast-math`/`-Ofast`/`-march=native`，必须 `-ffp-contract=off`（AGENTS 根 §14）。
7. **ABI 头两份镜像逐字节一致**（`dva/p0/include/dva/abi/` ↔ `dva/include/dva/abi/`），
   由 `tools/check_abi_sync.py` 强制；契约变更走 `p0/abi/ABI-SPEC.md` §8 + ADR。
8. **JSON 只有一个实现**（C-25 / ADR-0008）：vendored `nlohmann/json`，且只有
   `src/json/Json.cpp` 能直接 include 它；其余代码走 `dva::json` facade。
   **禁止自研 JSON 解析器、禁止手写转义**（`Log.cpp` 的 `append_json_escaped`、`dva-cli` 的
   "手写转义"属历史遗留，由 T-ENG-052 迁移）。由 `arch_check.py` 的 C-25 强制。

机器可读规则与自查命令：

```bash
python dva/p0/tools/arch_check.py --root dva --rules dva/docs/architecture/dependency-rules.json
python dva/p0/tests/arch/selftest.py          # 检查器自己的负向自测，必须全绿
python dva/tools/check_abi_sync.py            # ABI 头双副本一致
python dva/tools/check_licenses.py            # 依赖许可登记一致
python dva/tools/trace_specs.py               # spec → test → implementation 追踪
```

## 目录地图

见 `docs/architecture/module-ownership.md`（DVA-OWN-001，已冻结）：8 层定义、
所有权表、依赖图、include 前缀规则、CMake target 命名（§9）、模块 README 模板（§6）。
改层集合或依赖规则**必须**走该文件 §7 的变更流程（同 PR 改规则 + 必须带负向 fixture）。

## 测试与构建入口

```bash
bash dva/tools/build.sh win-release             # 唯一的固定构建树入口（DVA-BTL-001 H）
                                                # 配置 + 构建 + /utf-8 门禁 + ctest
bash dva/tools/build.sh win-release --ui --package
                                                # 产品形态 + 可分发目录 build/win-release/dist/
                                                # （Qt/Qwt/Ela/插件/ops/config/logs 自带）
bash dva/tools/build.sh win-release --package-only
                                                # 树已建好，只补做打包（不重新 configure）
bash dva/tools/build.sh win-release --only fast # 只跑某个标签
bash dva/tools/build.sh kylin-release --env kylin  # 麒麟（ssh + bundle，一条命令）
bash dva/tools/build_clean.sh                   # 一次性临时目录构建（验证从零可建）
python -m unittest discover -s dva/tools/tests -v   # 门禁工具的负向自测（CI 每次 PR 跑）
bash dva/tools/ci_status.sh                     # 读 GitHub Actions 结果（私有仓库）
```

树名白名单：`build/win-*`、`build/kylin-*`、`build/p0*`、`build/_*`。其他名字
（含旧的 `build-p9`、`build/win`）由 `tools/check_build_layout.py` 判红。
布局与理由见 `docs/architecture/build-and-test-layout.md`（DVA-BTL-001）。

CI：`.github/workflows/README.md`（两个 workflow 的分工与五条硬规则）。

### 麒麟（Linux）构建与测试：VirtualBox 虚拟机 + SSH

**为什么必须跑**：本文件末尾第 78 条 CI 纪律写着"单平台绿灯不算跨平台"。MSVC 与
GCC 9.3 的判定差异是**真实存在**的（`-Werror=reorder` / `-Wunused-parameter` /
字符字面量跨行 / clang-tidy 的精度检查都只在 GCC 侧拦），2026-11-05 的合并审计
里就有"Windows 全绿、Linux 连红六轮"的实例。所以 Linux 侧要么本机跑，要么用
麒麟虚拟机跑，**不能**用"CI 会跑"代替。

虚拟机 `kylinv10sp1`（VirtualBox，宿主 Windows）就是 CI 的同款环境：
GCC 9.3.0（`Ubuntu 9.3.0-10kylin2`）、CMake 3.16.3、Python 3.8.10、2 vCPU / 3 GiB。

**访问（已配好，无需密码）**——`~/.ssh/config` 里的 `kylin-dev` 别名：

```bash
# 端口转发 2222 + 密钥认证（宿主 127.0.0.1:2222 → 客机 22）
ssh -F ~/.ssh/config kylin-dev 'uname -a; g++ --version | head -1; cmake --version | head -1'
# 等价写法（config 缺失时）：
ssh -i ~/.ssh/id_ed25519_kylin -p 2222 tester@127.0.0.1
```

虚拟机生命周期（宿主执行）：

```bash
VBM="C:/Program Files/Oracle/VirtualBox/VBoxManage.exe"
"$VBM" list runningvms                                  # 先看是否已在跑
"$VBM" startvm kylinv10sp1 --type headless              # 无窗口启动
ssh -F ~/.ssh/config kylin-dev 'sudo -n shutdown -h now' # 用完关机，别让它一直吃内存
```

**把源码送进去**：用 bundle 走 scp（客机能连 GitHub 的 git 协议，但**私有仓库要凭据**，
客机上没有；见下面的"网络"）。

```bash
# 宿主（仓库根 D:/private_work/16）
git bundle create /tmp/dva.bundle <branch>       # 必须写分支名：只写 HEAD 的话
                                                 # 客机 clone 出来是空仓库（没有 ref）
scp -F ~/.ssh/config /tmp/dva.bundle kylin-dev:/tmp/

# 客机：代码在 `<repo>/dva`，CMake 的源目录是 **里面的 dva 子目录**
ssh -F ~/.ssh/config kylin-dev '
  rm -rf ~/dva-w && mkdir -p ~/dva-w && cd ~/dva-w &&
  git clone -q -b <branch> /tmp/dva.bundle repo &&
  cd repo/dva &&
  cmake -S . -B build/kylin-release -DCMAKE_BUILD_TYPE=Release \
        -DDVA_BUILD_TESTS=ON -DDVA_WERROR=ON &&
  cmake --build build/kylin-release --parallel 2 &&
  (cd build/kylin-release && ctest -LE soak --output-on-failure)'
```

要点（都是踩过的坑）：

- **`-DDVA_WERROR=ON`**：与 CI 一致，且**只在麒麟侧默认打开**。
  2026-11-07 实测：MSVC 19.29 上开 `/WX` 会让三条**既有**测试编译失败
  （`tests/p7/restart_recovery.cpp:534`、`tests/p5/reader_adapter_test.cpp:92/99`，
  全是 `printf` 格式串 C4477/C4313）。这些告警 GCC 不报，所以
  "Windows 绿"确实不代表能在 GCC 上编过——反过来也成立：
  Windows 上开 `/WX` 红，不等于代码不能用。`tools/build.sh` 因此默认
  `DVA_WERROR=OFF`，要复刻 CI 就用 `--env kylin`。
  `/utf-8` 是否仍在编译命令行由 `tools/check_msvc_utf8.py` 独立守。
- **`--parallel 2`**：客机只有 2 vCPU，写更大只会更慢。
- **`-LE soak`**：浸泡用例默认 30 分钟，本地验证一律排除。
- **磁盘只有 29G，`/home` 常年 90%+**：一次完整 clone + 构建要 ~7G，2026-11-05
  实测就因为"设备上没有空间"在 95% 处链接失败。**优先复用 `~/dva-w/dva`**
  （已有工作树，`git fetch <bundle> <branch> && git checkout FETCH_HEAD` 即可更新），
  而不是每次新 clone；`/tmp` 里的 bundle 用完就删。
- 复用旧工作树前先 `git checkout -- . && git clean -fd`：审计/实验留下的沙箱改动
  会挡住 checkout。
- **网络是通的，但通得不均匀**（2026-11-07 实测，证据
  `docs/status/kylin-network-2026-11-07/probe.log`）。网卡是 VirtualBox **NAT**
  （`10.0.2.15`，网关 `10.0.2.2`），**不是** Host-Only：

  | 目标 | 结果 | 用例 |
  |---|---|---|
  | 麒麟软件源 `archive.kylinos.cn` | ✅ 稳定 | `sudo -n apt-get update` / `apt-get install -d` |
  | PyPI `pypi.org` + `files.pythonhosted.org` | ✅ 稳定 | `pip3 install --user`、venv 里装 `clang-format==18.1.8` |
  | GitHub `git clone/ls-remote` | ✅ 4/4 | 公开仓库 |
  | GitHub `raw.githubusercontent.com` | ❌ 三次全被 reset | 直连失败；走宿主 Clash `10.0.2.2:7897` 后 301 |
  | GitHub 私有仓库 | ❌ 要凭据 | 客机没有 token/密钥，所以**源码头还是走 bundle** |

  含义：`apt` / `pip` 装依赖**可以直接在客机上做**（`python3.8-venv` 这类基础包缺了就
  `sudo apt-get install`，不用回宿主）；只有"拉本仓库源码"仍必须用 bundle，
  以及 `raw.githubusercontent.com` 上的东西（脚本一键安装、单个文件下载）需要
  `-x http://10.0.2.2:7897` 或回宿主搬运。上面那条"无外网"的旧结论已作废。
- **UI 侧能构建**（2026-11-07 核实，此前写的"没装 Qt"是错的）：Qt 在
  `/home/tester/Qt/5.15.2/gcc_64`（官方安装器装的，**不在 apt 里**），Qwt 6.3.0 在
  `~/qwt-install/qt5.15.2`（源码编的）。所以命令行要显式给两条路径：

  ```bash
  -DQt5_DIR=/home/tester/Qt/5.15.2/gcc_64/lib/cmake/Qt5 -DQWT_ROOT=$HOME/qwt-install/qt5.15.2
  ```

  **不要试图用 `apt` 装 Qt**：软件源里只有 Qt 5.12.12 / Qwt 6.1.4，低于
  `DVA_QT_MIN_VERSION=5.14.2`，装了也编不过，还会盖掉 `Qt5_DIR` 的语义。
  不传 `-DDVA_BUILD_UI=ON` 时 UI 侧（`p9.*` / `mcr.e2e`）本来就不存在，那不是失败。
- **dxd 用例不再 SKIP**（2026-11-07 起）：厂商运行时已随仓库分发（见
  `third_party/dwdatareader-5.0.8/README.dva.md`），全新 clone 就有。注意**样本数据**是
  另一个坑：`data/dxd/my_data_zhongjian.dxd` 走 **git-lfs**，而 bundle 只带指针文件
  （134 字节的 `version https://git-lfs.github.com/spec/v1`）。客机上没装 `git-lfs`，
  于是 `io.dxd.slots` / `io.dxd.smoke` / `io.dxd.consistency` 会拿到一个假文件并
  **FAIL**（不是 SKIP——插件认为"文件损坏"）。送样本用 scp 直传，别指望 bundle：

  ```bash
  scp -F ~/.ssh/config data/dxd/my_data_zhongjian.dxd kylin-dev:~/dva-w/repo/data/dxd/
  ```

  判据：`sha256sum` 应为 `335a374fa382a8feb30770bf9075b579990b5a6fcd7c780ed877ac0fabd86119`。
- **要跑全量就必须显式链接 m2c**：`-DDVA_M2C_ROOT=<repo>/matlab2cpp`。
  `engine.m2c/CMakeLists.txt:51` 的默认值**只在 MSVC 上非空**（Linux 侧等
  T-ANA-015），不传就得到 `DVA_ENGINE_WITH_M2C=0`，于是 `engine.meta` /
  `engine.ops.*` / `p7.restart_*` / `p5.e2e_*` / 多条 p9 全部 SKIP。
  `tools/build.sh --env kylin` 用环境变量 `KYLIN_M2C_ROOT` 打开它。
- **`p9` / `p7` 的插件路径由 `$<TARGET_FILE:...>` 注入**（`tests/plugin_paths.h`）：
  别再写 `"<插件>/Release/xxx.dll"`——单配置生成器没有 `Release/` 子目录，
  Linux 产物也不带 `.dll` 后缀。2026-11-07 之前八条用例因此集体 SKIP。
- **`dlopen` 不认 `PATH`**：p9 用例靠 `DVA_DXD_SDK_PATH` 拿厂商库的完整路径
  （`sdk_binding.cpp:204`），`tests/p9/CMakeLists.txt` 已把它注入 `DVA_P9_TEST_ENV`。
  走两段式打开的用例（`p9.ingest_real_dxd`）**必须**也带 `ENVIRONMENT`——
  `dva_dxd_rehearsal` 是子进程，父进程有环境不等于它有。
- **submodule `ElaWidgetTools` bundle 带不进去**：`.gitmodules` 指向独立仓库，
  `git bundle` 只含主仓。客机上 `git submodule update --init` 会从 GitHub 拉 112 MB，
  实测约 27 KB/s（20 分钟 32 MB，会卡住整个构建）。对策同样是 bundle 直传：
  在 submodule 目录里 `git bundle create /tmp/ela.bundle HEAD`（该克隆是 shallow 的，
  直接 clone 主仓 bundle 会 `Failed to traverse parents`，必须 `--depth 1` 再 checkout），
  或宿主上 `git clone` 好之后整目录 scp 过去。

**取证据**：把日志和 JSON 拷回宿主再归档，别只在客机上看一眼：

```bash
scp -F ~/.ssh/config -r kylin-dev:~/dva-w/repo/dva/build/Testing /tmp/kylin-proof/
ssh -F ~/.ssh/config kylin-dev 'cat /tmp/k-build.log' > /tmp/kylin-build.log
```

历史记录：`p0/abi/VERIFICATION-P0-3.md`（双端 ABI 验证）、
`docs/status/log-audit-2026-11-05/README.md`（麒麟复跑方法）。

## 文档入口

| 主题 | 文档 |
|---|---|
| 路线图与进度台账 | `docs/ROADMAP.md`（改任务行后跑 `roadmap_status.py` 重生成 `docs/status/STATUS.md`） |
| 架构与层 | `docs/architecture/module-ownership.md`、`dependency-rules.json` |
| 工程基线（编码/内存安全/日志） | `docs/architecture/engineering-baseline.md`（DVA-EBS-001） |
| 构建/测试布局与证据目录 | `docs/architecture/build-and-test-layout.md`（DVA-BTL-001） |
| 设计 | `docs/architecture/framework-design-v1.3.md` |
| 决策记录 | `docs/adr/`（模板：`docs/adr/TEMPLATE.md`） |
| 需求追踪 | `docs/specs/`（ID 规范：`docs/specs/README.md`） |
| 偏离台账 | `p0/docs/status/DEVIATIONS.md`（登记模板在文件头） |
| 任务卡 | `docs/templates/task-card.md` |

## AI 任务边界（T-ENG-027）

1. **一次任务一张任务卡，只改卡上 `touched` 白名单里的文件**。发现范围外问题，
   记入卡上 `NOTICED BUT NOT TOUCHING`，不顺手改。
2. **范围扩大必须先改卡**：实现中发现白名单不够用，停下来更新任务卡（写清为什么），
   卡更新本身就是一次可审查的变更。
3. 一次增量 ≈ 一个可独立回滚的提交：构建、测试、`arch_check`、`clang-format/tidy`
   四样在提交前必须全绿（提交前跑，不等 CI）。

## AI 生成代码的验收（T-ENG-028）

1. **"生成完成"不是验收标准**。验收 = 测试真实运行过 + 证据归档 + diff 被审查过。
2. 新行为必须有测试（TDD：先红后绿）；bug 修复必须附"修复前会失败"的复现测试。
3. 每个任务卡的 `done` 必须指向真实存在的证据路径（`roadmap_status.py --check` 会验证）。
4. 负向验证优先：新增门禁必须证明"改坏一处它真的会拦"（先在坏输入上跑出失败，再修）。
5. 单平台绿灯不算跨平台：Windows 与麒麟的证据分别归档，报告里不得合并表述。

## 任务流程技能（T-ENG-057）

高频任务的项目专属流程在 `dva/skills/`。每个技能只写本仓库的事实（读取顺序、
`touched` 白名单、证据纪律、构建坑）；通用方法论仍在 `~/.codex/skills/`，不在这里复制。

| 技能 | 用在哪 |
|---|---|
| `dva-repo-survey` | 动手前调查：台账读取顺序、先找已有工具、事实/推断/未知三分 |
| `dva-tdd-implement` | 实现：建卡 → 写红测试 → 最小实现 → `--mode fast` / `--mode full` 两档验证 |
| `dva-evidence-review` | 收口：四态区分、读报告里的 `ok` / `not_wired` / `evidence_valid` |

技能里的路径由 `python dva/tools/check_skills.py` 校验：路径腐烂、或技能没被本文件引用，都会红。
