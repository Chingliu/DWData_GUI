// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// C++/CLI 桥：把 MATLAB Compiler 生成的 **.NET 组件**暴露成纯 C ABI（DEV-009 的路线①）。
//
// 为什么需要它：`plotAnalysis` 是用 `mcc -W 'dotnet:...'` 编出来的 .NET 程序集
// （PackagingLog.html 留档），C++ 没有可链的 C++ 目标产物。C++/CLI 是唯一
// 既不需要 MATLAB 授权、又能直接调用它的办法：一个 /clr 的 TU，`#using` 那个程序集，
// 对外只暴露普通函数——**managed 类型不越过这个文件的边界**。
//
// 边界纪律：
//   * 只用 C 类型做参数（const double* / int / char*），不允许出现 gcnew 出来的东西；
//   * 所有托管异常在内部 catch 并转成"错误码 + 中文消息"，绝不让 .NET 异常穿过 C ABI；
//   * 输出缓冲按调用方给的容量写，写不下返回 BUFFER_TOO_SMALL（与 ABI 的约定一致）。
//
// ## v0.2：从"一个算子一个函数"改成"一个通用调用"
//
// 旧版只有 `dva_bridge_feature_analysis` 一个入口（T-MAT-005 的证据）。要覆盖 25 个算子，
// 两种写法：25 个 C 函数，或一个 `(func, nargout, args[])`。选后者，理由：
//   1. 参数顺序/plotmod/弧度这些**约定**属于绑定表（数据），不属于桥（代码）；
//   2. 桥里每多一个函数，就多一处"参数顺序抄错"的机会，而抄错不会编译失败。
//
// 组件换用 `plotAnalysisNative`（而不是 `plotAnalysis` 的 MWArray 接口），三条理由：
//   1. **金样就是它产的**（`matlab2cpp/tools/golden_export/GoldenExport.cs`）——
//      同一条 API 面，MCR 与 `expected/` 的对比才是同口径；
//   2. 免掉 `MWNumericArray::ToVector()` 的**列主序**陷阱（矩阵会整张转置，
//      而转置后的图"看着也像一张图"，最难发现）；
//   3. 矩阵的 rows/cols 直接来自 `double[,]` 的维度，不需要从 MWArray 反推。

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/// 返回值：0 = OK；1 = 参数非法；2 = MATLAB 侧异常；3 = 本构建未编入桥；4 = 输出缓冲不足。
enum {
    DVA_BRIDGE_OK = 0,
    DVA_BRIDGE_BAD_ARG = 1,
    DVA_BRIDGE_MATLAB_ERROR = 2,
    DVA_BRIDGE_DISABLED = 3,
    DVA_BRIDGE_BUFFER_TOO_SMALL = 4,
};

/// 入参种类。`scalar` 只读 `data[0]`；`vector` 读 `count` 个。
enum {
    DVA_BRIDGE_ARG_SCALAR = 0,
    DVA_BRIDGE_ARG_VECTOR = 1,
};

typedef struct dva_bridge_arg
{
    int kind;           ///< DVA_BRIDGE_ARG_SCALAR / _VECTOR
    const double *data; ///< 借用，生命周期 = 本次调用
    int count;          ///< vector 的元素数；scalar 忽略
} dva_bridge_arg;

/// 出参。调用方给 `data` + `capacity`；桥回填 `count` / `rows` / `cols` / `is_matrix`。
///
/// `BUFFER_TOO_SMALL` 时这四个字段报的是**所需**值（与 ABI 的 `dva_value` 同一条规矩），
/// 调用方据此扩容后**再调一次**；桥内部有结果缓存，第二次不会重跑 MATLAB。
typedef struct dva_bridge_out
{
    int from;      ///< 取 MATLAB 的第几个输出（0 起；`outs[]` 的顺序不必等于输出顺序）
    double *data;
    int capacity;  ///< 元素容量（矩阵按 rows*cols 算）
    int count;     ///< 实际/所需元素数
    int rows;      ///< 行数（向量为 1）
    int cols;      ///< 列数（向量为元素数）
    int is_matrix; ///< 1 = 二维
} dva_bridge_out;

/// 通用调用：`<func>(nargout, args...)`。
///
/// * `func` 是 MATLAB 函数名（区分大小写，必须与组件导出的名字一致）；
/// * `arg_count` 必须**恰好**等于该函数声明的形参个数（组件按 arity 重载，
///   少给/多给都是"输入参数的数目不足"这类看着像内部错误的报错）；
/// * `outs[i]` 按 MATLAB 输出的**位置顺序**填；`out_capacity` 是数组长度。
///
/// 失败时 `*out_count` 为 0，`error` 里是可直接上屏的中文原因。
int dva_bridge_call(const char *func, int nargout, const dva_bridge_arg *args, int arg_count,
                    dva_bridge_out *outs, int out_capacity, int *out_count, char *error,
                    int error_capacity);

/// 兼容入口（T-MAT-005 的证据仍在用）：`featureAnalysis(data,fs,N,L,feature_id,0)` 的第 2 个输出。
int dva_bridge_feature_analysis(const double *data, int n, double fs, int segment_length,
                                int feature_id, double *out_feature, int out_capacity,
                                int *out_count, char *error, int error_capacity);

/// 清空结果缓存（worker 在配置变更/重启会话时调用；也让"内存里留着一份大矩阵"有出口）。
void dva_bridge_clear_cache(void);

#ifdef __cplusplus
}
#endif
