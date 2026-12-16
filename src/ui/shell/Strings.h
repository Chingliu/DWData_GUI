// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 全部用户可见文案的唯一集中点（设计 §5.4）。
//
// 为什么集中：P11 要做用户手册对照、将来若要 i18n 只改这一处。散落的字面量会让
// "文案在哪"变得不可答。`p9_gates --only strings`（W 级）就是扫这个的。

#pragma once

namespace dva {
namespace ui {
namespace shell {
namespace str {

// ---- 品牌与顶栏
constexpr const char *kBrand = "DVA Studio";
constexpr const char *kPlatform = "传动系统振动分析平台";
constexpr const char *kServiceConnected = "分析服务已连接";
constexpr const char *kServiceDegraded = "分析服务降级";
constexpr const char *kServiceNotAssembled = "分析服务未装配";

// ---- 导航
constexpr const char *kNavGroupWork = "工作台";
constexpr const char *kNavSourceData = "源数据";
constexpr const char *kNavOnline = "在线分析";
constexpr const char *kNavOffline = "离线分析";
constexpr const char *kNavResults = "结果记录";
constexpr const char *kNavWorkbench = "分析工作区";
constexpr const char *kNavSettings = "系统设置";
constexpr const char *kNavLogViewer = "日志记录";

// ---- 页面头
constexpr const char *kSourceEyebrow = "DATA INGESTION";
constexpr const char *kSourceTitle = "源数据";
constexpr const char *kSourceSubtitle = "采集目录、解析流水线与最近文件的实时状态";
constexpr const char *kOnlineEyebrow = "REAL-TIME ANALYSIS";
constexpr const char *kOnlineTitle = "在线分析";
constexpr const char *kOnlineSubtitle = "当前任务、进度与需要关注的任务";
constexpr const char *kWorkbenchEyebrow = "ANALYSIS WORKSPACE";
constexpr const char *kWorkbenchTitle = "分析工作区";
constexpr const char *kWorkbenchSubtitle = "任务与文件上下文固定；切换通道只改变观察对象";

// ---- 卡片标题
constexpr const char *kCardPipelineHealth = "流水线健康状态";
constexpr const char *kCardChannelCurves = "通道曲线";
constexpr const char *kCardRecentFiles = "最近文件";
constexpr const char *kCardTasks = "当前分析任务";
constexpr const char *kCardChannelTrend = "通道趋势";
constexpr const char *kCardFourPlots = "四图";
constexpr const char *kCardBatches = "分析批次";
constexpr const char *kCardBatchFailures = "失败明细";

// ---- 统计卡
constexpr const char *kStatDiscovered = "今日发现文件";
constexpr const char *kStatParsed = "解析完成";
constexpr const char *kStatQueued = "待处理队列";
constexpr const char *kStatAttention = "需要关注";
constexpr const char *kStatRunning = "运行中任务";
constexpr const char *kStatFeatures = "待分析特征";
constexpr const char *kStatLiveBatches = "运行中批次";
constexpr const char *kStatFeatureDone = "成功特征项";

// ---- 空态与降级（D-11 / §11：不许用假数据填充）
constexpr const char *kEmptyNoFiles = "监控目录暂无文件。检查路径与准入规则。";
constexpr const char *kEmptyNoTasks = "当前没有分析任务。";
constexpr const char *kEmptyNoBatches =
        "还没有批次。源数据页启动监控后，解析完成的文件会自动建批次。";
constexpr const char *kEmptyBatchNotAssembled =
        "在线批量分析未装配（缺特征配置 config/TestItems.ini，或结果服务未启用）";
constexpr const char *kEmptyNoFailure = "这一批没有失败项。";
constexpr const char *kEmptyNoResult = "暂无已发布结果（存储层未启用）";
constexpr const char *kEmptyQueryPort = "查询端口未装配（IFileQuery / IResultQuery）";
constexpr const char *kEmptyCatalog = "算子目录未加载——全部分析入口已禁用";
constexpr const char *kEmptyNoEngine = "无可用引擎：插件未加载";
constexpr const char *kNotAvailable = "—";
constexpr const char *kPendingImplementation = "该功能在后续切片交付";

// ---- 通道曲线（T-UI-021）
constexpr const char *kCurvesNotAssembled = "采集流水线未装配——通道曲线不可用";
constexpr const char *kEmptyChannelCurves =
        "监控启动并解析完成后，这里显示最新解析文件的全部通道曲线。";

// ---- 数据分析与对比窗口（T-UI-022；分组标题逐字取旧 FormRTA）
constexpr const char *kBtnDetail = "详情";
constexpr const char *kAnalysisWindowGroup = "数据分析与对比";
constexpr const char *kGroupFeatureLength = "特征分析数据长度";
constexpr const char *kGroupCompareMode = "对比方式";
constexpr const char *kGroupCompareChannels = "对比通道选择";
constexpr const char *kGroupCompareTime = "对比时间段";
constexpr const char *kGroupSourceSignal = "原信号";
constexpr const char *kGroupCompareSignal = "对比信号";
constexpr const char *kBtnCompare = "对比";
constexpr const char *kCompareChannelMode = "通道之间对比";
constexpr const char *kCompareTimeMode = "通道内时间段对比";
constexpr const char *kAnalysisStatusIdle = "空闲";
constexpr const char *kAnalysisStatusComputing = "计算中…";
constexpr const char *kAnalysisLoadFailed = "文件解析失败";
constexpr const char *kAnalysisNoSamples = "该通道无有效样本";
constexpr const char *kAnalysisCompareHint = "请先在对比通道里选择一个与当前不同的通道";
constexpr const char *kFeatureListFallback = "全部特征（项目子集未加载）";

// ---- 按钮
constexpr const char *kRefresh = "刷新状态";
constexpr const char *kPauseMonitor = "暂停监控";
constexpr const char *kResumeMonitor = "恢复监控";
constexpr const char *kBackToOnline = "← 返回在线分析";
constexpr const char *kOpenWorkbench = "打开工作区";

// ---- 离线分析页（S4a）
constexpr const char *kOfflineEyebrow = "OFFLINE ANALYSIS";
constexpr const char *kOfflineTitle = "离线分析";
constexpr const char *kOfflineSubtitle = "选一个文件，双击一种方法，看它算出来的谱";
constexpr const char *kBrowseFile = "浏览文件…";
constexpr const char *kRunAnalysis = "运行";
constexpr const char *kGroupSpectrum = "图谱分析方法";
constexpr const char *kGroupSignal = "信号处理方法";
constexpr const char *kGroupSpectrumHint = "用于定位频率、阶次、时间与运动轨迹特征";
constexpr const char *kGroupSignalHint = "对信号本身做分解、降噪与降采样";
constexpr const char *kNeedFileFirst = "先选一个文件，再双击方法";
constexpr const char *kMethodCardHint = "单击选中，双击进入分析";
constexpr const char *kNoFileSelected = "尚未选择文件";
constexpr const char *kNoMethodSelected = "尚未选择方法";
constexpr const char *kCostWarning = "耗时较长（本切片会阻塞界面）";
constexpr const char *kBusyRunning = "正在计算…";
constexpr const char *kFileOpenFailed = "文件打不开";
constexpr const char *kParamsLabel = "参数";
constexpr const char *kSelectedMethod = "已选方法";

// ---- 结果记录页（S3b）
constexpr const char *kResultsEyebrow = "RESULT HISTORY";
constexpr const char *kResultsTitle = "结果记录";
constexpr const char *kResultsSubtitle = "已落盘的分析结果。索引来自 .dvres 目录，不另存清单";
constexpr const char *kCardResultList = "已落盘结果";
constexpr const char *kStatResultCount = "结果条数";
constexpr const char *kStatBadFiles = "读不出的文件";
constexpr const char *kRebuildIndex = "重建索引";
constexpr const char *kEmptyNoResultDir =
        "没有配置结果目录——结果只在内存里，重启就没了。去“系统设置 → 数据接入”配一个目录。";
constexpr const char *kEmptyNoResults = "结果目录里还没有 .dvres 文件。跑一次分析之后再来。";
constexpr const char *kEmptyNoResultCatalog = "结果服务未装配（结果目录未配置或索引不可用）";

// ---- 分析窗口「取样数据」页（源波形来自 IOfflineWorkflow::source_series）
//
// 旧 WinForms 每个离线窗体的 `tabPage2` 都叫「取样数据」，里面一块
// groupBox6「原始数据」+ `PlotSource`（`ShowSourceDataPlot`）。DVA 用
// `CurvePanelGrid` 的 1×1 面板复刻，标题/轴标/空态文案集中在这里。
constexpr const char *kSampleTab = "取样数据";
/// `display.lttb` 的**主图** tab 也叫「取样数据」（旧窗体那一页里同时放
/// groupBox6「原始数据」+ groupBox7「LTTB 降采样」）；第二页不能再叫同名。
constexpr const char *kSampleTabLttb = "原始数据（源信号）";
constexpr const char *kSampleGroupRaw = "原始数据";
constexpr const char *kSampleAxisTime = "时间(S)";
constexpr const char *kSampleAxisIndex = "点号";
constexpr const char *kSampleEmptyNoPair = "通道配对尚未确定，无法展示两路原始取样序列。";
constexpr const char *kSampleEmptyNoChannel = "当前通道没有可展示的取样数据。";
constexpr const char *kSampleEmptyNoSeries = "工作流没有返回该通道的取样序列。";
constexpr const char *kSampleEmptyShape = "取样序列的横轴与幅值长度不一致，无法绘制。";
constexpr const char *kSampleUnavailable = "取样数据不可用：";

// ---- 预览弹窗（S4a 只做 result 模式）
constexpr const char *kPreviewTitle = "分析结果";
constexpr const char *kPreviewSessionOnly = "结果仅本次运行可见（存储层未启用）";
constexpr const char *kPreviewNoResult = "没有可显示的结果";
constexpr const char *kPreviewNoBinding = "该算子没有绘图绑定（ops/plot-bindings.json 未声明）";
constexpr const char *kPreviewNoBindingTable = "绘图绑定表未加载（ops/plot-bindings.json 读不到）";
constexpr const char *kClose = "关闭";

// ---- 关闭协议
constexpr const char *kCloseTitle = "有任务正在运行";
constexpr const char *kCloseBody = "关闭前请选择如何处理正在运行的分析任务。";
constexpr const char *kCloseCancel = "取消";
constexpr const char *kCloseMinimize = "最小化到后台";
constexpr const char *kCloseStopAndExit = "停止并退出";

} // namespace str
} // namespace shell
} // namespace ui
} // namespace dva
