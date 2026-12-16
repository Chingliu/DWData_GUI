// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// dva 最小宿主入口（P1-S4，T-ENG-039）。
//
// 它只证明"启动流程"这条链路成立：日志初始化 → 插件发现 → 加载协商 →
// 元数据呈现 → 卸载 → 干净退出。不依赖任何真实业务数据（也没有业务——
// 领域层从 P3 才开始存在）。真正的"调用"闭环证据在 tests/contract/。
//
// 退出码约定：0 = 流程走完（包括"一个插件都没有"——那是诊断信息不是错误，
// T-ENG-042 要求宿主在缺失插件时保持可用）；1 = 宿主自身初始化失败。

#include "adapters/LogDiagnosticsSink.h"
#include "adapters/test_item_context_store.h"
#include "adapters/sqlite_daily_stats.h"
#include "dva/bridge/PluginHost.h"
#include "dva/platform/Crash.h"
#include "dva/platform/Log.h"

// 配置（`SettingsStore`）在 `run()` 里被无条件使用：日志初始化早于壳层，
// 需要先读日志段（LOG-DESIGN §6.1）。所以这里**不能**放在 DVA_WITH_SHELL 块里。
#include "settings.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

// **必须无条件引入**：`run()` 里的插件目录枚举（`path_from_utf8`）在
// `#if defined(DVA_WITH_SHELL)` **之外**。原先它只出现在壳层块里，于是
// `DVA_BUILD_UI=OFF` 的构建在 C3861 上炸——而那个构建正是 CI 的无头 job。
#include "dva/application/PathText.h"

#if defined(DVA_WITH_SHELL)
// P9-S1：主壳路径（设计 §16 的 ①②③④）。只在 `DVA_BUILD_SHELL=ON` 的构建里存在，
// 所以不带 UI 的机器（CI 的 Linux 无头 job）编出来仍是 P1 的最小宿主。
#  include "adapters/engine_facade.h"
#  include "adapters/batch_query.h"
#  include "adapters/batch_terminal_pump.h"
#  include "adapters/result_catalog.h"
#  include "adapters/file_query.h"
#  include "adapters/sqlite_recent_files.h"   // 最近文件表的持久域（今日明细）
#  include "adapters/op_catalog.h"
#  include "adapters/reader.h"
#  include "engine_capabilities.h"
#  include "engine_router.h"
#  include "settings.h"
#  include "settings_panel_adapter.h"
#  include "offline_workflow.h"
#  include "pipeline_host.h"
// T-UI-021：预览捕获函数（注入 PipelineHost，定义在 channel_preview.cpp）
#  include "channel_preview.h"
#  include "pipeline_runner.h"
#  include "result_index.h"
#  include "pipeline_view.h"
#  include "plot_bindings.h"
#  include "store_bootstrap.h"   // P7-A2.5-2/-3：结果库的打开/迁移/恢复/装配
#  include "adapters/sqlite_result_catalog.h"   // P7-A2.5-3：结果页查库
#  include "adapters/sqlite_feature_query.h"    // 结果明细：特征序列查询
#  include "DvaMainWindow.h"   // dva::ui_shell 的 PUBLIC include 就是 src/ui/shell
#  include "dva/store/Database.h"   // P7-B1：系统库（config/dva.db）
#  include "dva/store/Migration.h"
#  include "dva/store/Schema.h"
#  include "ChangePasswordDialog.h"
#  include "LoginDialog.h"
#  include "ShellContext.h"
#  include "user_session.h"   // apps/dva：本地账号会话（P7-B1/B2）

#  include "dva/application/AnalysisService.h"
#  include "dva/application/BackendGate.h"
#  include "dva/application/BatchCoordinator.h"
#  include "dva/application/EventBus.h"
#  include "dva/application/Feature.h"
#  include "dva/application/SerialEngineFacade.h"
#  include "dva/application/ExecutionBackend.h"
#  include "dva/application/FileAdmission.h"
#  include "dva/application/IngestionService.h"
#  include "dva/application/InMemoryIdSource.h"
#  include "dva/application/Journal.h"
#  include "dva/application/ResultAssembler.h"
#  include "dva/application/RunRepository.h"
#  include "dva/application/Scheduler.h"
#  include "dva/application/TaskManager.h"
#  include "dva/application/ports/Clock.h"
#  include "dva/application/ports/DirectoryProbe.h"
#  include "dva/application/ports/ResultStore.h"

#  include "ElaApplication.h"

#  include <QApplication>
#  include <QByteArray>
#  include <QFile>
#  include <QFont>
#  include <QGuiApplication>
#  include <QIcon>
#  include <QObject>
#  include <QSize>
#  include <QString>
#  include <QSurfaceFormat>
#  include <QTimer>

#  include <fstream>
#endif

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#endif

namespace {

// watchdog 与本程序同目录（同一个构建产出的兄弟可执行文件）。
// 非 Windows 返回空串——start_watchdog 会因此返回 false，调用方照常继续。
std::string sibling_watchdog()
{
#if defined(DVA_OS_WINDOWS)
    char self[MAX_PATH] = { 0 };
    if (GetModuleFileNameA(nullptr, self, MAX_PATH) == 0) {
        return {};
    }
    std::string path(self);
    const std::size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) {
        return {};
    }
    return path.substr(0, slash + 1) + "dva_watchdog.exe";
#else
    return {};
#endif
}

#if defined(DVA_WITH_SHELL)

/// 按候选顺序找一个存在的文件/目录。
///
/// 为什么要候选：双击 exe 时 CWD 是 exe 所在目录（`build-p9/bin/Release`），
/// 而从 shell 里跑时 CWD 是 `dva/`。写死一条路径的后果是"命令行能跑、双击白屏"，
/// 而那种差异最难在别人的机器上复现。
std::string pick_path(std::initializer_list<const char *> candidates)
{
    for (const char *c : candidates) {
        if (QFile::exists(QString::fromUtf8(c))) {
            return c;
        }
    }
    return {};
}

/// `Scheduler` 的构造要一个 runner，但 S4a **不启动**调度线程（方案 D1：
/// `ITaskRunner` 拿不到 run/channel，构造不出 `ValidationContext`）。
/// 所以给一个什么都不做的实现——它的存在只为满足构造，不承担执行。
class NoopRunner final : public dva::application::ITaskRunner
{
public:
    dva::application::RunnerOutcome run(const dva::application::ExecutionTask &) override
    {
        return dva::application::RunnerOutcome{};
    }
};

std::string read_text_file(const std::string &path)
{
    std::ifstream in(dva::application::path_from_utf8(path), std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

/// 字体平滑策略（S1）。默认交给 Windows：`PreferDefaultHinting`。
///
/// 为什么必须覆盖：`ElaApplication::init()`（ElaApplication.cpp:117）把应用字体设成
/// `PreferNoHinting`。汉字在 11~13px 时笔画只有 1px，不做网格对齐就落在像素缝里，
/// 被抗锯齿摊成灰色晕圈。同一串 11px 文字的实测对照：
///   no-hinting → 墨迹 585px / 62 个灰度层次；default-hinting → 466px / 7 个层次。
/// 差一个数量级，肉眼就是"发虚、字黏在一起"。
///
/// 为什么不改子模块：上游随时会更新，补丁会丢；覆盖点放在宿主里最稳。
/// 注意 `ElaApplication::setFontPixelSize()` 是 `qApp->font()` 的拷贝再改像素，
/// **不会**清掉这里设的偏好，所以两者顺序不敏感。
///
/// `DVA_FONT_HINTING=none|default|full` 可临时改，用于现场 A/B 对比——
/// 不用重新编译就能验证"发虚"到底是不是 hinting 造成的。
QFont::HintingPreference hinting_from_env()
{
    const QByteArray raw = qgetenv("DVA_FONT_HINTING").trimmed().toLower();
    if (raw == "none") {
        return QFont::PreferNoHinting;
    }
    if (raw == "full") {
        return QFont::PreferFullHinting;
    }
    return QFont::PreferDefaultHinting;
}

/// 主壳路径：装配 → 建窗 → 事件循环 → 卸载 → 干净退出。
///
/// **装配失败不阻止建窗**（设计 §8.7.4）：目录读不到就显示"算子目录未加载"，
/// 比什么都起不来强——后者在现场几乎无法诊断。
int run_shell(int argc, char **argv,
              dva::bridge::plugin_host &host, std::size_t loaded,
              dva::application::IDiagnosticsSink &diag)
{
#if (QT_VERSION < QT_VERSION_CHECK(6, 0, 0))
    // 与 `tests/p9/ela_probe` 同口径。之前探针开着这两条、产品没开，于是
    // P9-12-dpi 测的渲染体制产品根本不跑：100% 缩放下看不出来，125%/150% 屏上
    // 产品会被 Windows 位图拉伸（整窗发虚），而探针依然绿。
    // 100% 缩放下 scale=1.0，外观零变化。
    QGuiApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
    QGuiApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(
        Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
#endif
#if defined(DVA_HAVE_QWT3D)
    // ---------------------------------------------------------------- 3D 的 GL 前置条件
    //
    // qwt7 的 plot3d shader **写死 `#version 330`**，且 `Qwt3DPlot` 是 QOpenGLWidget。
    // 而桌面 GL 的默认格式在 Mesa/llvmpipe（麒麟就是）上只给 3.0/3.1 →
    // shader 编译失败 → **3D 画布整块空白，但 2D 曲线和状态栏完全正常**。
    // 这就是 11-15 手册里说的「静默白屏」。
    //
    // `QSurfaceFormat::setDefaultFormat()` 对 QOpenGLWidget **必须在第一个
    // QApplication 之前**调用才可靠（Qt 文档明确要求），所以放在这里而不是
    // 3D 宿主的构造函数里。只在当前默认版本 < 3.3 时升级，**不降级**——
    // 已经有 4.x 的机器不受影响。
    {
        QSurfaceFormat fmt = QSurfaceFormat::defaultFormat();
        const bool too_old = fmt.majorVersion() < 3
                || (fmt.majorVersion() == 3 && fmt.minorVersion() < 3);
        if(too_old) {
            fmt.setRenderableType(QSurfaceFormat::OpenGL);
            fmt.setVersion(3, 3);
            fmt.setProfile(QSurfaceFormat::CoreProfile);
            fmt.setDepthBufferSize(24);
            fmt.setStencilBufferSize(8);
            fmt.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
            QSurfaceFormat::setDefaultFormat(fmt);
        }
    }
#endif

    // QApplication 必须在任何 QWidget 之前（Qwt/Ela 都是 QWidget）。
    QApplication app(argc, argv);

    // watchdog 心跳必须由 **UI 线程的事件循环** 驱动。登录框的 `QDialog::exec()`、
    // `app.exec()` 以及壳里所有嵌套事件循环都跑在这条线程上；只有在这条线程上
    // 定时打点，watchdog 才能区分「界面活着、正在等用户」和「UI 线程真卡住」。
    //
    // 只按阶段边界打点的旧做法：每次启动 +5s（stale_ms）必然误报一次挂死，
    // 2026-11-13 实测 82/82 次启动全中；watchdog dump 完就退出，真挂死时
    // 反而没人兜底。判据见 tests/watchdog_heartbeat_check.py。
    //
    // 栈上 QTimer 的生命周期覆盖到 app.exec() 返回；无捕获 lambda 不引用任何
    // 局部变量（Qt 规则 R-608）。UI 线程上的同步长算子同样会停跳——那正是
    // 期望语义，长耗时操作应移出 UI 线程或自行打点。
    QTimer heartbeat_timer;
    heartbeat_timer.setInterval(1000);
    QObject::connect(&heartbeat_timer, &QTimer::timeout,
                     []() { dva::platform::beat_watchdog(); });
    heartbeat_timer.start();
    dva::platform::beat_watchdog();   // 立即补一次：装配阶段别留 5s 空窗

    eApp->init();

    // 应用图标：`resources/dva.ico` 只解决 Windows 的"文件图标"（Explorer /
    // 快捷方式），任务栏与所有顶层窗口还要 Qt 这一份——麒麟侧没有 RC 资源，
    // 完全靠它。每个尺寸显式登记，16px 标题栏与 2x 高分屏各取对应位图，
    // 而不是把 256px 缩下来糊成一团。必须在任何 QWidget 创建之前设置。
    QIcon app_icon;
    for (int size : { 16, 24, 32, 48, 64, 128, 256 }) {
        app_icon.addFile(QStringLiteral(":/icons/dva-%1.png").arg(size),
                         QSize(size, size));
    }
    app.setWindowIcon(app_icon);

    // S1：把 Ela 设的 `PreferNoHinting` 覆盖掉（见 `hinting_from_env` 头注释）。
    // 必须在任何 QWidget 创建之前——之后的控件都从应用字体继承这个偏好。
    {
        QFont font = qApp->font();
        font.setHintingPreference(hinting_from_env());
        qApp->setFont(font);
    }

    // 1) 目录（`ops/catalog.json`）。CWD 与 exe 相对各试一遍。
    dva::app::OpCatalogAdapter catalog;
    const std::string catalog_path = pick_path({ "ops/catalog.json",
                                                 "../ops/catalog.json",
                                                 "../../../ops/catalog.json",
                                                 "../../../../ops/catalog.json" });
    std::string catalog_err;
    bool catalog_ok = false;
    std::string catalog_text_for_bindings; // 绑定解析器要用它把输出名换成目录下标
    if (!catalog_path.empty()) {
        catalog_text_for_bindings = read_text_file(catalog_path);
        catalog_ok = !catalog_text_for_bindings.empty()
                     && catalog.load(catalog_text_for_bindings, &catalog_err);
    } else {
        catalog_err = "找不到 ops/catalog.json";
    }
    std::printf("shell: catalog=%s（%s）\n", catalog_ok ? "loaded" : "NOT loaded",
                catalog_ok ? catalog_path.c_str() : catalog_err.c_str());

    // 2) 引擎门面 + 目录的"后端可用"谓词
    dva::app::EngineFacadeAdapter facade(host, catalog);
    catalog.set_engine_available([&facade](const std::string &id) {
        return facade.available(id, nullptr);
    });

    // 2.1) 配置 → 环境 → 能力探测 → 路由（T-UI-016/020，设计 §3.2）
    //
    // 顺序不能换：`apply_engine_environment` 必须在**任何 worker 启动之前**跑，
    // 否则插件会用一个空的 MCR 目录拉起会话，表现为"配了却没生效"。
    dva::app::SettingsStore settings_store;
    std::string settings_error;
    if (!settings_store.load(&settings_error)) {
        std::printf("shell: 配置读取失败（%s）—— 用默认值继续\n", settings_error.c_str());
    }
    dva::app::apply_engine_environment(settings_store.current());

    // 2.2) 结果库：打开 → 迁移 → 恢复 → 装配四个适配器（P7-A2.5-2/-3，设计 §10.1）
    //
    // **位置是判据**：必须在"建页面之前"。结果页要拿 `db()` 造
    // `SqliteResultCatalog`，而迁移与启动恢复必须在**任何人读库之前**跑完
    // （§5.9 的顺序：恢复要读 `payload_state` 列，那一列是迁移建出来的）。
    //
    // 打不开**不是启动失败**：结果退回内存（D-3 的另一半），但必须说出来——
    // "保存成功、重启全没了"是旧系统最典型的现场，而它不会自己冒出来。
    dva::app::StoreBootstrapReport store_report;
    std::unique_ptr<dva::app::StoreBootstrap> store_boot = dva::app::StoreBootstrap::open(
            settings_store.current().data_result_dir, &store_report, &diag);
    if (store_boot != nullptr) {
        // 用 `std::string` 拼再打：本文件的编码（UTF-8 无 BOM）会被 MSVC 按 ACP 解析，
        // 全角标点紧跟 `%d` 时编译器会数错格式符（C4477 假告警）。拼接没有这个问题，
        // 而且这条日志将来要改成写文件/UI 时也不用重写。
        std::string line = "shell: 结果库 " + store_report.db_path + "（";
        line += store_report.created ? "新建" : "已存在";
        line += "，版本 " + std::to_string(store_report.from_version) + " 到 "
                + std::to_string(store_report.to_version);
        line += "，wal=" + std::string(store_report.wal ? "on" : "off") + "）";
        std::printf("%s\n", line.c_str());
        if (!store_report.recovery_ok) {
            // 恢复失败不阻止打开（§5.9）：数据仍可读，只是库与载荷目录可能不一致。
            std::printf("shell: 启动恢复未完成（%s）—— 库与载荷目录可能不一致\n",
                        store_report.recovery_detail.c_str());
        }
        if (store_report.temp_files_removed > 0 || store_report.orphan_dirs_moved > 0
            || store_report.payloads_missing > 0) {
            std::string rec = "shell: 恢复：移除 " + std::to_string(store_report.temp_files_removed)
                    + " 个临时文件、迁移 " + std::to_string(store_report.orphan_dirs_moved)
                    + " 个孤儿目录、" + std::to_string(store_report.payloads_missing)
                    + " 条载荷缺失";
            std::printf("%s\n", rec.c_str());
        }
        if (store_report.unclean_shutdown) {
            // 不是错误：上次被 kill / 断电，这次开机跑了一遍 `quick_check`。
            // **必须说出来**——否则用户永远不知道自己的机器上发生过非正常退出。
            std::string qc = "shell: 上次没有正常退出 —— 已跑一次 quick_check（";
            qc += store_report.quick_check_ok ? "ok" : store_report.quick_check_detail;
            qc += "）";
            std::printf("%s\n", qc.c_str());
        }
    } else if (store_report.code == dva::app::kBootstrapNoResultDir) {
        std::printf("shell: 结果只在内存里（设置里没配结果目录）\n");
    } else {
        std::printf("shell: 结果库打不开（%s：%s）—— 结果只在内存里，重启后看不到\n",
                    store_report.code.c_str(), store_report.detail.c_str());
    }

    // 2.2.1) 试验项目上下文持久化（设计 §7 / G-1）：快照、监控会话、离线批次、
    // 来源事件。库没打开时为 nullptr——链路照常跑，只是不落库（不静默变假）。
    std::unique_ptr<dva::app::TestItemContextStore> context_store_holder =
            store_boot != nullptr
                    ? std::make_unique<dva::app::TestItemContextStore>(store_boot->db())
                    : nullptr;
    dva::app::TestItemContextStore *context_store = context_store_holder.get();

    dva::app::EngineCapabilities capabilities;
    dva::app::EngineRouter router(settings_store.current(),
                                  [&capabilities](const std::string &engine_id,
                                                  const std::string &op_id) {
                                      return capabilities.has(engine_id, op_id);
                                  });

    // 2.2.2) 统计卡的持久域（设计 §7 / 事故 2026-11-06：重启后"今日发现"显示 0）。
    //
    // 库没打开时为 nullptr——`PipelineHost::daily_stats()` 降级成 `kSession`
    // （本次运行计数 + 脚注写明范围）。**不静默变假**：脚注必须把"本次运行"
    // 与"今日"分开，否则用户会把 3 读成"今天只发现了 3 个"。
    std::unique_ptr<dva::app::SqliteDailyStats> daily_stats_holder =
            store_boot != nullptr ? std::make_unique<dva::app::SqliteDailyStats>(store_boot->db())
                                  : nullptr;
    // 2.2.3) 最近文件表的持久域（同一次事故的另一面：卡上写"今日 12"、表里只有
    // 本次运行的 1 行）。库没打开时为 nullptr —— 页面退回会话行并在表头写
    // "仅本次运行"（`page.scope == kSession`），不会谎称"今日"。
    std::unique_ptr<dva::app::SqliteRecentFiles> recent_files_holder =
            store_boot != nullptr
                    ? std::make_unique<dva::app::SqliteRecentFiles>(store_boot->db())
                    : nullptr;
    dva::app::SettingsPanelAdapter settings_panel(settings_store, facade, capabilities, router);
    settings_panel.initial_probe();
    // 探测结论打到启动日志：这是"设置页为什么显示不可用"的第一现场证据。
    // 不打印的话，用户只能看到一个灰按钮，而日志里什么都没有。
    for (const char *id : { dva::app::kEngineIdM2c, dva::app::kEngineIdMatlab }) {
        const dva::app::EngineCapabilities::Info *info = capabilities.info(id);
        if (info == nullptr || !info->probed) {
            std::printf("engine %s: 未探测\n", dva::app::engine_name_from_id(id).c_str());
        } else if (!info->ok) {
            std::printf("engine %s: 不可用（%s）\n", dva::app::engine_name_from_id(id).c_str(),
                        info->error.c_str());
        } else {
            std::printf("engine %s: ok，%zu 个算子，版本 %s%s%s\n",
                        dva::app::engine_name_from_id(id).c_str(), info->ops.size(),
                        info->engine_version.c_str(),
                        info->mcr_version.empty() ? "" : "，MCR ",
                        info->mcr_version.c_str());
        }
    }
    catalog.set_backend_probe([&router, &capabilities](const std::string &op_id,
                                                       dva::app::EngineScope scope) {
        const dva::app::EngineChoice choice = router.resolve(op_id, scope);
        return capabilities.has(choice.engine_id, op_id);
    });

    // 3) 上下文：服务就绪状态如实写，页面据此走降级文案（D-14 五态）
    dva::ui::shell::ShellContext ctx;
    ctx.set_catalog(&catalog);
    ctx.set_engine(&facade);
    ctx.set_settings_panel(&settings_panel);
    // 结果记录页：库能用就查库（跨重启可见）；库不可用才退回扫 `.dvres` 目录——
    // 那个实现同时负责"目录没配 → 页面说去设置里配"这条文案（D-14）。
    //
    // **两个都建出来、只 `set` 一个**：`ShellContext` 存的是裸指针，对象必须活到
    // 窗口关闭，所以它们是本函数的局部 `unique_ptr`，不是临时量。
    std::unique_ptr<dva::app::SqliteResultCatalog> sqlite_catalog;
    std::unique_ptr<dva::app::ResultCatalogAdapter> dvres_catalog;
    std::unique_ptr<dva::app::SqliteFeatureQuery> feature_query;
    if (store_boot != nullptr) {
        sqlite_catalog = std::make_unique<dva::app::SqliteResultCatalog>(
                store_boot->db(), settings_store.current().data_result_dir);
        ctx.set_results(sqlite_catalog.get());
        // 明细服务与结果目录同源：库开着才有特征点查询与旧行载荷兜底。
        feature_query = std::make_unique<dva::app::SqliteFeatureQuery>(
                store_boot->db(), store_boot->results(), catalog);
        ctx.set_feature_query(feature_query.get());
    } else {
        dvres_catalog = std::make_unique<dva::app::ResultCatalogAdapter>(
                settings_store.current().data_result_dir);
        ctx.set_results(dvres_catalog.get());
    }
    const dva::app::EngineChoice boot_choice =
            router.resolve("spectrum.bode", dva::app::EngineScope::kOffline);
    const bool engine_ok = capabilities.has(boot_choice.engine_id, "spectrum.bode")
            || facade.available(dva::app::kEngineIdM2c, nullptr);
    ctx.set_service_state(catalog_ok && engine_ok
                              ? dva::ui::shell::ServiceState::kReady
                              : dva::ui::shell::ServiceState::kNotAssembled);
    if (!catalog_ok) {
        ctx.set_status_text(QStringLiteral("算子目录未加载"));
    } else if (!engine_ok) {
        ctx.set_status_text(QStringLiteral("分析引擎不可用"));
    } else {
        ctx.set_status_text(QStringLiteral("分析服务已连接"));
    }
    // 结果库坏了/打不开时覆盖状态栏：否则用户看到的仍是"分析服务已连接"，
    // 而结果页显示"还没有结果"——两句话都不假，合起来是假的。
    if (store_boot == nullptr && store_report.code != dva::app::kBootstrapNoResultDir) {
        ctx.set_status_text(QStringLiteral("结果库打不开，本次结果不会保存"));
    }
    std::printf("shell: plugins=%zu engine=%s\n", loaded, engine_ok ? "ready" : "unavailable");

    // 3.5) S4a 的离线闭环栈：**对象都在这里**，生命周期长于窗口
    //      （§4.8.2 纪律 2：服务不得短于页面）。
    dva::application::ResourceLedger ledger(1ULL << 31);
    dva::application::SteadyClock clock;
    // ---- 结果存储：库可用就落 SQLite，不可用才退回内存（D-3）----
    //
    // 落盘的判据不是"更好"，而是**离线结果能不能被下一次启动看见**。
    // 内存版关掉进程就没了，于是"同一份文件、同一个方法，离线跑过、在线又跑"
    // 永远无法对账——而双引擎对账是验收 MCR 的核心手段。
    dva::application::InMemoryResultStore memory_store;
    dva::application::IResultStore *store =
            store_boot != nullptr
                    ? static_cast<dva::application::IResultStore *>(&store_boot->results())
                    : static_cast<dva::application::IResultStore *>(&memory_store);

    // ---- id 来源：库可用时取自 `id_sequences`（跨重启单调），否则进程内 ----
    //
    // **顺序不能反**：先换 store 再换 id 源，第二次启动的 result_id 会撞库里已有
    // 主键，而 commit 是 `ON CONFLICT DO NOTHING` → 返回成功、库里 0 行、UI 说保存成功。
    // 今天两者一起换（同一个 `store_boot`），所以这条约束在结构上成立，不靠纪律。
    dva::application::InMemoryIdSource memory_ids;
    dva::application::IRunIdSource &run_ids =
            store_boot != nullptr
                    ? static_cast<dva::application::IRunIdSource &>(store_boot->ids())
                    : static_cast<dva::application::IRunIdSource &>(memory_ids);
    dva::application::IResultIdSource &result_ids =
            store_boot != nullptr
                    ? static_cast<dva::application::IResultIdSource &>(store_boot->ids())
                    : static_cast<dva::application::IResultIdSource &>(memory_ids);

    // ---- 终态总线：任务终结 → 批次计数 → 数据集释放 ----
    //
    // `TaskManager` 只把终态**写进总线**（`TaskManager.cpp:351`），而 S2 之前
    // 全仓没有一个订阅者：于是 `BatchCoordinator` 永远等不到子任务终态，
    // 批次停在 `kRunning`。症状不是崩，是"在线分析页永远是 0 个完成"。
    dva::application::EventBus bus(diag, clock);
    dva::application::TaskManager tasks(ledger, clock, *store, &bus, &diag);
    dva::application::InMemoryRunRepository repo;

    // ---- 运行历史：每次数据集入仓都登记到库里（runs + channels + files）----
    //
    // **这一步不是可选的**。`results.run_id` 有外键，而 `SqliteResultStore::commit`
    // 在库里没有这条 run 时会把 `run_id` 写成 NULL（**不伪造 run 行**，见其 564 行）。
    // 不登记的话每条结果都能存下、但都没有来源文件——看起来像"导入的旧结果"，
    // 而 UI 与日志都不会报错。这正是"判据全绿、判据覆盖的东西没人调用"的第二层。
    //
    // 钩子挂在 `add()` 上而不是解析服务上：`add` 是"数据集入仓"的唯一入口
    // （离线 `OfflineWorkflow`、在线 `PipelineHost` 都走它）。
    if (store_boot != nullptr) {
        dva::app::SqliteRunHistory *history = &store_boot->runs();
        repo.set_on_added([history, &repo](dva::application::TestRunId id) {
            const dva::application::ParsedRun *parsed = repo.find_parsed(id);
            if (parsed == nullptr) {
                return;
            }
            std::string err;
            if (!history->record(*parsed, &err)) {
                std::printf("shell: 运行历史登记失败（run %llu：%s）—— 这条结果不会有来源文件\n",
                            static_cast<unsigned long long>(id), err.c_str());
            }
        });
    }

    // ---- 引擎的并发约束：串行化 + 容量门 ----
    //
    // 目录里每个算子都是 `thread_safe: false`，`engine.m2c` 里没有互斥，而调度器
    // 默认开 4 个线程（1 交互 + 1 批量 + 2 后台）。所以"打开派发线程"这个动作，
    // 本身就等于并发调用一个没写锁的库。两层各管一件事：
    //   * `SerialEngineFacade`：同引擎**不许并发**（含 `engine.plan`，它也是跨插件调用）；
    //   * `BackendGate`：回答"此刻有几个在跑"，供提交侧判容量。
    dva::application::SerialEngineFacade serial_facade(facade);
    dva::application::BackendGate gate([&catalog](const std::string &op_id) {
        const dva::app::OpMeta *m = catalog.meta(op_id);
        return m != nullptr && m->caps.thread_safe;
    });

    std::string reader_why;
    auto reader_factory = dva::app::PluginReaderFactory::from_host(host, &reader_why);
    dva::application::NativeDirectoryProbe probe;
    std::unique_ptr<dva::application::IngestionService> ingestion;
    std::unique_ptr<dva::application::ExecutionBackend> backend;
    std::unique_ptr<dva::application::ResultAssembler> assembler;
    std::unique_ptr<dva::app::PipelineRunner> pipeline_runner;
    std::unique_ptr<dva::app::OfflineWorkflow> workflow;

    if (reader_factory != nullptr) {
        ingestion = std::make_unique<dva::application::IngestionService>(
            *reader_factory, probe, ledger, clock, run_ids);
        // 门面传**串行化过的**那个：`invoke` 与 `engine.plan` 都经过它。
        backend = std::make_unique<dva::application::ExecutionBackend>(
            serial_facade, &clock, nullptr, &diag, &gate);
        assembler = std::make_unique<dva::application::ResultAssembler>(
                *backend, tasks, clock, result_ids, &diag);
        dva::app::PipelineRunner::Deps deps;
        deps.catalog = &catalog;
        deps.runs = &repo;
        deps.assembler = assembler.get();
        deps.engine = &serial_facade;
        deps.store = store;
        deps.clock = &clock;
        deps.caps = &capabilities;
        pipeline_runner = std::make_unique<dva::app::PipelineRunner>(deps);
    } else {
        // io.dxd 没装上：不装配工作流，页面会显示"服务未装配"（D-14 第一态）。
        std::printf("shell: io.dxd 不可用（%s）——离线闭环不可用\n", reader_why.c_str());
    }

    // ---- 调度：执行器 + 派发线程 ----
    //
    // 执行器**必须是** `PipelineRunner`：`NoopRunner` 什么都不做，于是"提交成功"
    // 与"算出结果"之间没有任何东西。派发线程**必须启动**：`submit()` 会入队，
    // 没有派发线程就没人取——离线改"提交后等终态"之后，等的是一个永远不动的队列。
    NoopRunner noop_runner;
    dva::application::ITaskRunner &runner =
            pipeline_runner ? static_cast<dva::application::ITaskRunner &>(*pipeline_runner)
                            : static_cast<dva::application::ITaskRunner &>(noop_runner);
    dva::application::Scheduler scheduler(tasks, clock, runner, &diag);
    dva::application::AnalysisService analysis(repo, catalog, tasks, scheduler, ledger,
                                               clock, &diag, &gate);
    scheduler.start();

    // ---- 批次协调器（S2）：一文件一批 = 有效通道 × 项目特征子集 ----
    //
    // `SubmitFn` 走 `AnalysisService::submit`（八步校验 + 建记录 + 入队），
    // 所以批次里的每一项与"手动提交一次分析"经过的是同一条路径——不是旁路。
    dva::application::BatchCoordinator batches(
            repo, [&analysis](const dva::application::AnalysisRequest &request) {
                dva::application::BatchSubmitResult out;
                const dva::application::SubmitOutcome submitted =
                        analysis.submit(request, dva::application::TaskClass::kBatch);
                out.ok = submitted.ok;
                out.task_id = submitted.task.tid;
                out.error_code = submitted.error.code;
                out.error_message = submitted.error.message_zh;
                return out;
            }, &diag);

    // ---- 终态泵：总线上的终态 → 协调器 ----
    //
    // 先注册、再 `start()`（§9.5.1）：反过来的话，注册点之前提交的任务
    // 会在"没人欠确认"的窗口里被投递一次而无人接收。
    std::unique_ptr<dva::app::BatchTerminalPump> batch_pump =
            std::make_unique<dva::app::BatchTerminalPump>(bus, batches, tasks);
    if (bus.register_subscriber(batch_pump.get())
        != dva::application::RegisterOutcome::kAccepted) {
        std::printf("shell: 批次终态泵注册失败 —— 在线批次不会收敛到终态\n");
        batch_pump.reset();
    }
    bus.start();

    // 在线页的窄接口：批次（不是任务）。页面只认 `IBatchQuery`，不认协调器。
    dva::app::BatchQueryAdapter batch_query(&batches);
    ctx.set_batches(&batch_query);

    // 3.55) S1：采集流水线（M1 监控 → M2 准入 → M4 复制 → M3 解析）
    //
    // 装配条件是"三个目录都配了 + io.dxd 可用"。缺任何一个都**不装配**，
    // 源数据页显示"未装配/未配置"，而不是一个永远空的表（D-14）。
    // 3.5) 项目特征子集（`TestItems.ini`）：在线批量分析"算哪些特征"由它决定。
    //
    // 旧系统这份文件在 `bin/Debug/Config/TestItems.ini`（UTF-16LE 带 BOM），
    // 新系统按 exe 同级 `config/` 找。**找不到就不分析**——不猜默认项目：
    // 算错项目的特征比不算危险得多（旧系统 `currentTestItemIndex` 竞态就是这个后果）。
    dva::application::TestItemsCatalog test_items;
    {
        const std::string path =
                pick_path({ "config/TestItems.ini", "../config/TestItems.ini",
                            "../../../config/TestItems.ini", "../../../../config/TestItems.ini" });
        if (path.empty()) {
            std::printf("shell: TestItems.ini 未找到 —— 在线批量分析不可用（只采集不分析）\n");
        } else {
            test_items = dva::application::load_test_items_ini(path);
            if (!test_items.ok) {
                std::printf("shell: TestItems.ini 解析失败（%s：%s）—— 在线批量分析不可用\n",
                            test_items.error_code.c_str(), test_items.error_message.c_str());
            } else {
                std::printf("shell: TestItems=%s（%zu 个项目，%zu 条解析诊断）\n", path.c_str(),
                            test_items.policies.size(), test_items.diagnostics.size());
                for (const std::string &d : test_items.diagnostics) {
                    std::printf("shell:   TestItems 诊断：%s\n", d.c_str());
                }
                // Fatal 诊断（缺名称/重复 ID/schema 版本）让整个目录不可用：
                // 「有诊断」与「入口拒绝」是两件事（设计 §8.3），这里必须按级别拒绝，
                // 而不是像旧代码那样只看 ok。
                if (test_items.has_fatal()) {
                    std::printf("shell: TestItems 有 fatal 诊断 —— 在线批量分析与项目选择不可用\n");
                    test_items.ok = false;
                }
            }
        }
    }

    // 离线工作流（T-UI-022 起还给"数据分析与对比"窗口供数据）。装配点在
    // TestItems 加载**之后**：`load_file` 要按项目号填 `visible_features`。
    if (pipeline_runner) {
        dva::app::OfflineServices svc;
        svc.catalog = &catalog;
        svc.ingestion = ingestion.get();
        svc.analysis = &analysis;
        svc.tasks = &tasks;
        svc.repo = &repo;
        svc.store = store;
        svc.clock = &clock;
        svc.router = &router;
        svc.test_items = test_items.ok ? &test_items : nullptr;
        svc.contexts = context_store;
        // S1：异步打开要等引擎终态，工作流因此是总线订阅者（id=3）。
        // 总线在 `:566` 已经 `start()`，注册在这里是"运行中注册"——总线允许，
        // 只是注册点之前提交的任务收不到（本类构造后才会提交，无此窗口）。
        svc.bus = &bus;
        // S2：缓存键要 `engine_version`，与 `PipelineRunner` 用同一份能力表，
        // 保证"键里记的版本"与"结果里记的版本"同源。
        svc.caps = &capabilities;
        workflow = std::make_unique<dva::app::OfflineWorkflow>(svc);
        ctx.set_offline_workflow(workflow.get());
    }

    dva::application::SeenSet seen;
    dva::application::FileAdmissionJournal pipeline_journal(
            settings_store.current().data_local_dir + "/journal");
    dva::application::InMemoryLedgerSink pipeline_ledger;
    dva::app::FileQueryAdapter file_query;
    std::unique_ptr<dva::application::ArchiveService> archive_service;
    std::unique_ptr<dva::app::PipelineHost> pipeline;
    std::unique_ptr<dva::app::PipelineView> pipeline_view;

    const dva::app::Settings &st = settings_store.current();
    if (reader_factory != nullptr && !st.data_source_dir.empty() && !st.data_local_dir.empty()) {
        const bool journal_ok =
                pipeline_journal.open() == dva::application::JournalStatus::kOk;
        if (!journal_ok) {
            // journal 打不开 = 崩溃会丢待入队文件。**不静默降级**（MonitorSession
            // 文件头的纪律），装配层直接报出来并放弃装配。
            std::printf("shell: 采集流水线未装配（journal 打不开：%s）\n",
                        pipeline_journal.path().c_str());
        } else {
            dva::application::ArchiveConfig acfg;
            acfg.root = st.data_local_dir;
            archive_service = std::make_unique<dva::application::ArchiveService>(acfg,
                                                                                pipeline_ledger);

            dva::app::PipelineDeps deps;
            deps.clock = &clock;
            deps.probe = &probe;
            deps.seen = &seen;
            deps.journal = &pipeline_journal;
            deps.ledger = &pipeline_ledger;
            deps.ingestion = ingestion.get();
            deps.archive = archive_service.get();
            deps.files = &file_query;
            // S2：解析完就提交批量分析。`test_items` 没加载时传 nullptr，
            // 流水线会走"只解析不分析"并在快照里如实标 `analysis_ready=false`。
            deps.runs = &repo;
            deps.batches = &batches;
            deps.test_items = test_items.ok ? &test_items : nullptr;
            deps.contexts = context_store;

            dva::app::PipelineConfig pcfg;
            pcfg.directory = st.data_source_dir;
            pcfg.archive_root = st.data_local_dir;
            pcfg.stable_source_id = "monitor";
            // 启动策略来自配置（系统设置页可改）：默认只新文件，现场接历史数据时
            // 改成 `backfill` 并给窗口。**空/非法值不静默变成别的策略**——
            // `SettingsStore::load` 已经把非法值挡在门外，这里再兜一层：
            // 认不出就按默认（只新文件），并在启动横幅里如实打印生效策略。
            if (st.data_start_policy == dva::app::kStartPolicyBackfill) {
                pcfg.start_policy = dva::application::SessionStartPolicy::kBackfill;
            } else if (st.data_start_policy == dva::app::kStartPolicyManual) {
                pcfg.start_policy = dva::application::SessionStartPolicy::kManual;
            } else {
                pcfg.start_policy = dva::application::SessionStartPolicy::kOnlyNew;
            }
            // 0 天 = 不限（窗口给到一个足够远的过去）。负值已在载入时归零。
            pcfg.backfill_window_ms = st.data_backfill_days <= 0
                    ? 100LL * 365 * 24 * 3600 * 1000
                    : static_cast<std::int64_t>(st.data_backfill_days) * 24 * 3600 * 1000;
            // 项目**不在装配时定**（设计 D-1）：用户在源数据页选择后由
            // `select_test_item()` 写进配置；Start 时解析成快照并冻结。
            pcfg.test_item_index = 0; // 待 UI 选择；目录缺失时 start 走旧行为
            // 在线批量用哪个引擎：由路由解析（设置页可把 online 指到 MCR）。
            // **不填不是"用默认"**：门面按空 id 找不到插件，每个子任务报 `no_lease`，
            // 而那个错误码看起来像引擎坏了（真数据端到端实测踩过）。
            pcfg.engine_id = router.resolve("feature.analysis",
                                            dva::app::EngineScope::kOnline)
                                     .engine_id;
            pipeline = std::make_unique<dva::app::PipelineHost>(deps, pcfg);
            // 统计卡数据源（持久域优先）：源数据页每 500 ms 拉一次"今日 N 个文件"，
            // 走这个查询而不是内存计数器——进程重启后内存归零是这次事故的第 4 步。
            if (daily_stats_holder != nullptr) {
                pipeline->set_daily_stats_source(daily_stats_holder.get());
            }
            // 最近文件表同理：持久域可用时表里是"今日"的明细（跨重启可见）。
            if (recent_files_holder != nullptr) {
                pipeline->set_recent_files_source(recent_files_holder.get());
            }
            // T-UI-021：解析完成当场捕获通道曲线预览。捕获函数要 `ui::sample`
            //（Qt 门内），所以注入而不是让 `dva_pipeline_host` 直接依赖（它必须
            // 保持 Qt-free）。未注入时 generation 恒 0，源数据页通道曲线为空态。
            pipeline->set_preview_capture(&dva::app::capture_channel_preview);
            pipeline_view = std::make_unique<dva::app::PipelineView>(pipeline.get());
            ctx.set_pipeline(pipeline_view.get());
            // 批次终态 → 放掉这一批用的数据集。**这是长驻进程不涨内存的唯一一处**：
            // 一个 109 MB 的 `.dxd` 解析后约 184 MB 常驻，一天几百个文件就是几十 GB。
            batches.set_on_terminal([&pipeline](const dva::application::BatchOutcome &outcome) {
                if (pipeline != nullptr) {
                    pipeline->on_batch_terminal(outcome.id);
                }
            });
            std::printf("shell: 采集流水线已装配（%s → %s，在线引擎 %s，启动策略 %s）\n",
                        pcfg.directory.c_str(), pcfg.archive_root.c_str(),
                        pcfg.engine_id.empty() ? "(未解析)" : pcfg.engine_id.c_str(),
                        st.data_start_policy.c_str());
        }
    } else {
        std::printf("shell: 采集流水线未装配（目录未配置或 io.dxd 不可用）\n");
    }

    // 3.6) 绘图绑定表：22 个算子有绑定，6 个被目录的 `no_plot` 声明不画。
    //      解析器在 app 层（`apps/dva/plot_bindings.*`），探针与这里共用同一份。
    dva::ui::PlotBindingTable bindings;
    {
        const std::string bindings_path = pick_path({ "ops/plot-bindings.json",
                                                      "../ops/plot-bindings.json",
                                                      "../../../ops/plot-bindings.json",
                                                      "../../../../ops/plot-bindings.json" });
        const std::string bindings_text =
            bindings_path.empty() ? std::string() : read_text_file(bindings_path);
        std::string bind_err;
        const bool ok = !bindings_text.empty()
                        && dva::app::load_bindings(bindings_text, catalog_text_for_bindings,
                                                   &bindings, &bind_err);
        std::printf("shell: plot-bindings=%zu（%s）\n", bindings.bindings.size(),
                    ok ? bindings_path.c_str() : bind_err.c_str());
        if (ok) {
            ctx.set_plot_bindings(&bindings);
        }
    }

    // 方法卡的摘要：op_id + 目录里的中文标题 + 耗时提示
    // 试验项目条目：给两个页面的下拉用（设计 D-1）。
    // **fatal 目录不给条目**——入口禁用（§8.3），而不是给出一个选不了的项目表。
    {
        std::vector<dva::ui::shell::ShellContext::TestItemEntry> entries;
        if (test_items.ok && !test_items.has_fatal()) {
            for (const dva::application::FeaturePolicy &policy : test_items.policies) {
                if (policy.state != dva::application::TestItemState::kUsable
                    || policy.label_zh.empty()) {
                    continue;
                }
                dva::ui::shell::ShellContext::TestItemEntry entry;
                entry.index = static_cast<int>(policy.test_item_index);
                entry.id = QString::fromStdString(policy.test_item_id);
                entry.name = QString::fromStdString(policy.label_zh);
                entries.push_back(std::move(entry));
            }
        }
        ctx.set_test_items(std::move(entries));
    }

    std::vector<dva::ui::shell::ShellContext::OpSummary> ops;
    for (const std::string &op_id : catalog.op_ids()) {
        dva::ui::shell::ShellContext::OpSummary s;
        s.op_id = op_id;
        if (const dva::app::OpMeta *m = catalog.meta(op_id)) {
            s.title = QString::fromStdString(m->title);
            s.cost_hint_ms = m->caps.cost_hint;
        }
        ops.push_back(std::move(s));
    }
    ctx.set_op_summaries(std::move(ops));
    std::printf("shell: offline ops=%zu workflow=%s\n", ctx.op_summaries().size(),
                workflow ? "ready" : "unavailable");

    // 3.9) 登录门禁（P7-B2 / 设计 §9.3）。
    //
    // **位置是判据**：放在"装配完 → 建窗之前"。放进 `DvaMainWindow` 的话，
    // 所有直接构造主窗口的 UI 探针都会被模态框卡死，而探针是 P6/P9 的证据来源。
    //
    // 系统库与结果库分开（§3.1 第 2 条）：登录只碰 `config/dva.db`，
    // 结果库打不开不该把登录一起拖死。
    // 系统库（`config/dva.db`，exe 同级）。与结果库分开：登录不该等一个 GB 级的库。
    // **不用 `<QDir>`**：本文件里 Qt 头必须在应用头之后——`MonitorSession.h:332`
    // 有个方法叫 `emit`，而 Qt 把 `emit` 定义成空宏，先 include Qt 就会把它变成
    // `void (SessionEventKind kind, ...)`，报一串"缺少 )"。用 std::filesystem 建目录
    // 既避开这个雷，也少一个 Qt 头。
    const QString exe_dir = QCoreApplication::applicationDirPath();
    {
        std::error_code mk_ec;
        std::filesystem::create_directories(exe_dir.toStdString() + "/config", mk_ec);
    }
    const std::string system_db_path = (exe_dir + QStringLiteral("/config/dva.db")).toStdString();

    dva::store::StoreError sys_err;
    auto system_db = dva::store::Database::open(system_db_path, dva::store::OpenMode::kReadWrite,
                                                dva::store::OpenOptions{}, &sys_err);
    if (!system_db) {
        std::fprintf(stderr, "login: 打不开系统库 %s（%s）\n", system_db_path.c_str(),
                     sys_err.detail.c_str());
        return 1;
    }
    {
        dva::store::migrate(*system_db, dva::store::system_migrations(), &sys_err);
        if (!sys_err.ok()) {
            std::fprintf(stderr, "login: 系统库迁移失败（%s）\n", sys_err.detail.c_str());
            return 1;
        }
    }

    dva::app::UserSession user_session(*system_db);
    {
        QString seed_error;
        if (!user_session.ensure_seed(&seed_error)) {
            std::fprintf(stderr, "login: %s\n", seed_error.toUtf8().constData());
            return 1;
        }
    }
    // 4) 先建窗并显示。
    //
    // **顺序改了**：以前是先弹登录框、登录成功才建窗，用户面对的是一个悬在
    // 空桌面上的小对话框，不知道自己登进的是什么程序。现在主窗口先出来，
    // 登录框盖在它上面。
    //
    // 门禁**仍然不在 `DvaMainWindow` 里**（§9.3 的判据没变）：UI 探针直接构造
    // 主窗口，模态框写进构造函数会把它们全部卡死。顺序由这里编排。
    dva::ui::shell::DvaMainWindow window(ctx);
    window.resize(1440, 900);
    window.show();

    // 4.5) 登录（模态，盖在主窗口上）。
    //
    // `DVA_TEST_AUTOLOGIN=1`：无界面自动化（ctest 的 app.minimal_loop /
    // app.no_plugins，以及 app.diag 依赖的会话日志）。**不设它时行为与以前完全一致**。
    // 为什么必须有这条路：登录与首登改密都是 `exec()` 的模态框，CI 里没有人能点，
    // 于是这两个用例只能等到超时、日志一条不落（2026-11-05 审计实测：
    // `app.minimal_loop` 4926s 超时，随后 app.diag 因"diag tail 读到 0 条事件"级联失败）。
    // 自动化下：走真实的 `sign_in()`（不绕口令校验），跳过强制改密（不去改用户库），
    // 并在启动后用 QTimer 关窗退出——「装配完成」与「干净退出」都被真实执行到。
    const bool ui_automation = qgetenv("DVA_TEST_AUTOLOGIN") == "1";
    {
        if (ui_automation) {
            QString login_error;
            if (!user_session.sign_in_seed(&login_error)) {
                std::printf("login: 自动登录失败（%s）\n", login_error.toUtf8().constData());
                window.close();
                return 1;
            }
            std::printf("login: 自动登录 admin（DVA_TEST_AUTOLOGIN=1，跳过强制改密与交互等待）\n");
            // 自动化模式把日志级别提到 info：配置里 default_level 可能是 "error"
            // （现场保守值），那样 app.start / app.shell_exit 这类 info 记录全被
            // 过滤，会话日志变成 0 行，app.diag 只能读到空气。手动改级别是
            // 运行时热切换，不写盘、不改用户配置。
            dva::log::set_default_level(dva::log::level::info);
            ctx.set_user_session(&user_session);
            // 会话到位后把用户卡刷出来（导航栏那块）。
            window.apply_user_card();
            // 等事件循环起来再关窗：`singleShot(0)` 在 `app.exec()` 之前触发时
            // 异步日志的 worker 线程还没跑起来，关窗即返回会让队列里的记录
            // 来不及落盘（实测 2026-11-05：日志 0 行）。给 200 ms 让队列先排空，
            // 顺带覆盖日志配置里 `async=false` 的同步路径（同样会先 flush）。
            // `DVA_TEST_HOLD_MS` 让自动化用例把窗口多留一会儿：心跳判据必须
            // 真的跑过 watchdog 的 stale_ms(5000) 才能区分"正常活着"与"误报挂死"。
            // 默认 200 ms，app.minimal_loop / app.no_plugins 的行为逐字不变。
            const int hold_ms = [] {
                const QByteArray raw = qgetenv("DVA_TEST_HOLD_MS");
                bool ok = false;
                const int value = raw.toInt(&ok);
                return (ok && value >= 0 && value <= 60000) ? value : 200;
            }();
            QTimer::singleShot(hold_ms, &window, [&window]() { window.close(); });
        } else {
            dva::ui::shell::LoginDialog login(user_session, &window);
            if (login.exec() != QDialog::Accepted) {
                // 用户取消登录：正常退出，不是错误。先关窗再返回，避免留下一个
                // 没有用户身份的界面在屏幕上闪一下。
                std::printf("login: cancelled\n");
                window.close();
                return 0;
            }
            ctx.set_user_session(&user_session);
            // 结果库记下"谁保存的"（§5.5）。登录**之前**写入的结果 `user_id` 是 NULL，
            // 那是对的——这个字段的含义是"操作员"，不是"跑这次分析的机器"。
            if (store_boot != nullptr) {
                const dva::ui::shell::UserInfo store_user = user_session.current();
                store_boot->results().set_operator(static_cast<std::int64_t>(store_user.id),
                                                   store_user.username.toStdString());
            }
            // 会话到位后把用户卡刷出来（导航栏那块）。
            window.apply_user_card();

            // 4.6) 首登强制改密（第二个模态框）。
            if (user_session.current().must_change_password) {
                dva::ui::shell::ChangePasswordDialog change(user_session, &window);
                change.set_forced(login.signed_in_password());
                if (change.exec() != QDialog::Accepted) {
                    std::printf("login: password change cancelled\n");
                    window.close();
                    return 0;
                }
            }

            const dva::ui::shell::UserInfo who = user_session.current();
            std::printf("login: %s (%s)\n", who.username.toUtf8().constData(),
                        who.role.toUtf8().constData());
        }
    }
    dva::platform::beat_watchdog();
    const int rc = app.exec();

    // 关闭顺序（顺序本身是判据）：
    //   ① 先停采集：之后不会再有新文件被解析、也就不会再有新批次；
    //   ② 再停总线：投递线程可能正拿着 `batches` / `pipeline` 的引用回调，
    //      而作用域结束的顺序（泵 → 协调器 → 流水线 → 总线）不足以表达这条依赖；
    //   ③ 最后注销订阅者（停之后注销是安全的，只碰总线自己的表）。
    if (pipeline != nullptr) {
        pipeline->shutdown();
    }
    bus.stop();
    if (batch_pump != nullptr) {
        bus.unregister_subscriber(batch_pump->id());
    }

    dva::log::write(dva::log::level::info, "app", "app.shell_exit", "主壳退出", nullptr, 0);
    // **必须显式 shutdown**：异步队列的 worker 线程要等排空才会停，而
    // 异步配置下 `log::write` 只入队——不 shutdown 的话队列里的记录（包括
    // 刚写的 app.shell_exit 与它之前全部条目）永远不落盘。上面 1051/1057 的
    // 非壳路径都调了，壳路径漏掉了（2026-11-05 审计：app.diag 读到 0 条事件
    // 的**第二个**根因——`app.minimal_loop` 超时只是第一个）。
    dva::log::shutdown();
    return rc;
}

#endif // DVA_WITH_SHELL

} // namespace

int run(int argc, char **argv)
{
    // 控制台输出**不缓冲**：启动日志是现场唯一的诊断线索，而宿主是长驻进程
    // （关窗才退出）。默认的全缓冲会让"启动到一半被结束"变成"一个字都没有"——
    // 排查时会误判成"进程根本没起来"。
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // 插件目录：argv[1]，默认 ./plugins。
    const std::string plugins_dir = argc > 1 ? argv[1] : "plugins";

    // 日志：先于一切初始化。失败不阻断（facade 退化为不落盘），但要在
    // stdout 上可见——静默退化比失败更糟。
    //
    // 配置先在**日志初始化之前**读一次（LOG-DESIGN §6.1）：日志目录、级别、
    // 开关都来自 `dva-settings.json`。载入失败不阻断——用默认配置。
    dva::log::config log_cfg;
    // `log_cfg.log_dir` 是借用指针：必须指向活到 init() 之后的存储。
    std::string log_dir_holder = "logs";
    {
        dva::app::SettingsStore boot_store;
        std::string boot_error;
        if (!boot_store.load(&boot_error)) {
            std::printf("warn: 配置读取失败（%s），日志用默认配置\n", boot_error.c_str());
        }
        const dva::app::LogSettings &ls = boot_store.current().log;
        if (!ls.log_dir.empty()) {
            log_dir_holder = ls.log_dir;
        }
        log_cfg.log_dir = log_dir_holder.c_str();
        log_cfg.queue_capacity = ls.queue_capacity;
        log_cfg.max_file_bytes = ls.max_file_bytes;
        log_cfg.max_files = ls.max_files;
        log_cfg.async = ls.async;
        log_cfg.enabled = ls.enabled;
        log_cfg.diag_enabled = ls.diag_enabled;
        if (ls.default_level == "trace") {
            log_cfg.default_level = dva::log::level::trace;
        } else if (ls.default_level == "debug") {
            log_cfg.default_level = dva::log::level::debug;
        } else if (ls.default_level == "warn") {
            log_cfg.default_level = dva::log::level::warn;
        } else if (ls.default_level == "error") {
            log_cfg.default_level = dva::log::level::error;
        } else if (ls.default_level == "critical") {
            log_cfg.default_level = dva::log::level::critical;
        } else {
            log_cfg.default_level = dva::log::level::info;
        }
    }
    const bool log_ready = dva::log::init(log_cfg);
    // 分类级别覆盖（配置里 category_levels）
    {
        dva::app::SettingsStore cat_store;
        std::string cat_error;
        (void)cat_store.load(&cat_error);
        for (const auto &kv : cat_store.current().log.category_levels) {
            dva::log::level lv = dva::log::level::info;
            if (kv.second == "trace") {
                lv = dva::log::level::trace;
            } else if (kv.second == "debug") {
                lv = dva::log::level::debug;
            } else if (kv.second == "warn") {
                lv = dva::log::level::warn;
            } else if (kv.second == "error") {
                lv = dva::log::level::error;
            } else if (kv.second == "critical") {
                lv = dva::log::level::critical;
            }
            dva::log::set_category_level(kv.first.c_str(), lv);
        }
    }

    // 崩溃转储（T-ENG-050）：尽力安装；失败不阻断启动，但要可见。
    // `DVA_CRASH_DIR` 只给自动化测试隔离产物用（默认仍是 exe 同级的 "crash"）：
    // 心跳判据要在"跑过 stale_ms 之后目录里有没有误报 dump"上判定，不能和
    // 现场已有的历史 dump 混在一起做差集（pid 复用会覆盖同名文件造成假绿）。
    const char *crash_dir_env = std::getenv("DVA_CRASH_DIR");
    const std::string crash_dir = (crash_dir_env != nullptr && crash_dir_env[0] != '\0')
                                      ? crash_dir_env
                                      : "crash";
    if (!dva::platform::install_crash_handler(crash_dir.c_str())) {
        std::printf("warn: crash handler not installed (dir '%s' not creatable)\n",
                    crash_dir.c_str());
    }

    // 外部兜底：进程内钩子管"崩了"，watchdog 管"没崩但挂了"。
    // 心跳从 QApplication 建好起由 UI 线程的 QTimer 每 1s 打一次（见 run_shell）：
    // UI 线程卡住 → 定时器不再触发 → 心跳停滞 → 外部转储，这才是挂死的正确语义。
    // 阶段边界的 beat 仍保留，覆盖 QApplication 创建之前的插件加载阶段。
    // 长耗时同步操作会停跳，应移出 UI 线程或在循环内自行打点。
    const std::string watchdog_exe = sibling_watchdog();
    dva::platform::watchdog_options watchdog_cfg;
    watchdog_cfg.exe_path = watchdog_exe.c_str();
    watchdog_cfg.out_dir = crash_dir.c_str();
    watchdog_cfg.stale_ms = 5000;
    if (!dva::platform::start_watchdog(watchdog_cfg)) {
        // 能力降级不是启动失败（Linux 本来就没有外部 watchdog）。
        std::printf("warn: external watchdog not started (in-process dump only)\n");
    } else {
        // 端到端心跳判据要读这一行：它必须确认 hold_ms 真的跨过了 stale_ms，
        // 否则「没有 dump」只是没等到超时，判据会假绿。
        std::printf("watchdog: monitor started (stale_ms=%d, cooldown_ms=%d)\n",
                    watchdog_cfg.stale_ms, watchdog_cfg.cooldown_ms);
    }
    // session 与日志目录同源（`Log.cpp::session_directory_name()`，UTC
    // `yyyyMMdd-HHmmss-pid`）：JSONL 的 `ts`、`session` 字段与日志文件名三者对齐，
    // 事后拿一份日志就能定位同一会话的 plugin.load 等引擎版本信息。
    // `context.session` 是 const char* 借用（L-D09），static 保证活到进程结束。
    // `init()` 失败时目录名为空、日志本就不落盘，此时 session 为空，不额外编造。
    static const std::string session_id = [] {
        const std::string dir = dva::log::current_session_dir();
        const std::size_t slash = dir.find_last_of("/\\");
        return slash == std::string::npos ? dir : dir.substr(slash + 1);
    }();
    dva::log::context ctx;
    ctx.proc = "host";
    ctx.session = session_id.c_str();
    dva::log::set_context(ctx);

    std::printf("dva minimal host (ABI v%u.%u)\n", DVA_ABI_MAJOR, DVA_ABI_MINOR);
    if (!log_ready) {
        std::printf("warn: log init failed, logs will not be written\n");
    }
    dva::log::write(dva::log::level::info, "app", "app.start", "宿主启动", nullptr, 0);

    // 发现：目录不存在/为空是诊断信息，不是错误。
    std::vector<std::string> candidates = dva::bridge::plugin_host::discover(plugins_dir);

    // **开发树的补充**：构建产物在 `plugins/<name>/<Config>/*.dll`，而
    // `discover()` 只扫一层（那是 bridge 的契约，不为开发便利改它）。
    // 这里往下再扫两层，把子目录里的库也收进来——**只在"给定目录里一个都没有"
    // 时启用**，所以产品布局（库与 exe 同目录）的行为不变。
    //
    // 注意每个 `directory_iterator` 用自己的 `error_code`：共用一个时，第一次
    // 失败会让后续迭代器直接构造为空——症状是"明明有文件却一个都没找到"。
    if (candidates.empty()) {
        namespace fs = std::filesystem;
        // 每个迭代器用自己的 error_code（`directory_iterator` 的重载是 `error_code&`，
        // 不是 `directory_options`——写成临时量编不过，见 C2440）。
        const auto iterate = [](const fs::path &p) {
            std::error_code ec;
            return fs::directory_iterator(p, ec);
        };
        for (const auto &lvl1 : iterate(dva::application::path_from_utf8(plugins_dir))) {
            if (!lvl1.is_directory()) {
                continue;
            }
            const auto collect = [&candidates](const fs::path &dir) {
                for (const std::string &p :
                     dva::bridge::plugin_host::discover(dir.string())) {
                    candidates.push_back(p);
                }
            };
            collect(lvl1.path()); // plugins/<name>/*.dll
            for (const auto &lvl2 : iterate(lvl1.path())) {
                if (lvl2.is_directory()) {
                    collect(lvl2.path()); // plugins/<name>/<Config>/*.dll
                }
            }
        }
    }

    if (candidates.empty()) {
        std::printf("plugins: none found in '%s'\n", plugins_dir.c_str());
        std::printf("diag: %s\n", "未发现任何插件——检查插件目录是否正确、插件是否已构建");
        dva::log::write(dva::log::level::warn, "app", "app.plugins_none", "未发现任何插件", nullptr,
                        0);
    } else {
        std::printf("plugins: %zu candidate(s) in '%s'\n", candidates.size(), plugins_dir.c_str());
    }

    dva::bridge::plugin_host host;
    // 诊断端口 → 日志适配器（P5-S1-01）。**装配在这里、实现不在 application**：
    // 应用层只认 `IDiagnosticsSink`，`log::write` 留在 app 侧。
    dva::app::LogDiagnosticsSink diagnostics;
    std::size_t loaded = 0;
    for (const std::string &path : candidates) {
        dva::platform::beat_watchdog();
        const dva::bridge::load_result r = host.load(path);
        if (r.ok) {
            ++loaded;
            std::printf("loaded: %s %s (ABI %u.%u%s)\n", r.info.module_id.c_str(),
                        r.info.module_version.c_str(), r.info.abi_major, r.info.abi_minor,
                        r.info.has_cancel_channel ? ", cancel-capable" : "");
        } else {
            std::printf("FAILED: %s\n", r.error.c_str());
            // 不能只 printf：宿主窗口可能根本没有控制台，日志才是唯一留痕。
            diagnostics.note(path.c_str(), "plugin_load_failed", r.error.c_str(), -1,
                             dva::application::DiagLevel::kError);
        }
    }

#if defined(DVA_WITH_SHELL)
    // 有壳就进壳：窗口关闭后回到这里做卸载与收尾。
    // 注意 `host` 必须活到壳退出——页面的引擎调用都指着它（§4.8.2 纪律 2：
    // 服务生命周期长于页面）。
    {
        const int shell_rc = run_shell(argc, argv, host, loaded, diagnostics);
        dva::platform::beat_watchdog();
        host.unload_all();
        dva::platform::stop_watchdog();
        dva::log::write(dva::log::level::info, "app", "app.stop", "宿主退出", nullptr, 0);
        dva::log::shutdown();
        return shell_rc;
    }
#endif

    dva::platform::beat_watchdog();
    host.unload_all();
    dva::platform::stop_watchdog();

    std::printf("shutdown: %zu loaded, %zu failed\n", loaded, host.failures().size());
    dva::log::write(dva::log::level::info, "app", "app.stop", "宿主退出", nullptr, 0);
    dva::log::shutdown();
    return 0;
}

// main 不许有异常逃逸路径（bugprone-exception-escape）："崩溃退出"和
// "诊断后干净退出"是两种完全不同的现场体验。
int main(int argc, char **argv)
{
    try {
        return run(argc, argv);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", "[FATAL] 未预期的异常：");
        std::fprintf(stderr, "%s\n", e.what());
        dva::log::shutdown();
        return 1;
    } catch (...) {
        std::fprintf(stderr, "%s\n", "[FATAL] 未识别的异常");
        dva::log::shutdown();
        return 1;
    }
}
