// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// C++/CLI 桥的实现。**本文件必须用 /clr 编译**（CMake 里靠 COMMON_LANGUAGE_RUNTIME）。
//
// 五条注意（前四条是 v0.1 踩出来的，第五条是 v0.2 新增）：
//   1. `#using` 的路径由 /AI（assembly include）给出，源码里只写文件名——
//      绝对路径写进源码会被 check_tree_hygiene 的 R2 判红，而且换机器就断。
//   2. MATLAB Compiler 的 .NET 组件在**静态构造**里初始化 MCR，所以第一次调用会慢
//      （数百 ms 到数秒），之后走缓存。这也是"启动开销"要单独测的原因（T-MAT-008）。
//   3. 组件按 arity 生成一堆重载：**多给/少给一个参数**就是"输入参数的数目不足"
//      （在 .m 内部报，看着像组件坏了）。所以这里用反射按 (func, arity) 精确取方法，
//      而不是手写 100 多个重载调用——25 个算子 × 各自 arity，手写必然有一处抄错。
//   4. **MATLAB 会往标准输出打印**（libsvm 的迭代日志）。worker 的 stdout 是帧管道，
//      不接管就会把协议流冲成乱码——症状是"读到的帧头长度是天文数字"。
//   5. **结果缓存是必需的，不是优化**：宿主给的缓冲容量可能不够（矩阵输出算完才知道
//      多大），重试时若重跑 MATLAB，EMD 这类算子会跑两遍。缓存按"函数名 + nargout +
//      每个入参的字节"做键，命中就直接回放，一次逻辑调用只跑一次 MATLAB。

#include "dotnet_bridge.h"

#ifdef DVA_WITH_DOTNET

#  include <cstdint>
#  include <cstring>
#  include <msclr/gcroot.h>

#using <System.dll>
// MWArray.dll 是 MATLAB Compiler .NET 组件的公共依赖（MathWorks.MATLAB.NET.Utility.MWMCR
// 就在里面），它不在组件输出目录里，而在 MCR 的 toolbox/dotnetbuilder 下。
#using <MWArray.dll>
#using <plotAnalysisNative.dll>

using namespace System;
using namespace System::Reflection;
using namespace plotAnalysisNative;

namespace {

/// 一次结果缓存。**只留一份**：协议保证"每个 worker 同时只有一个在飞请求"，
/// 所以"上一次结果"就是全部需要的缓存。留多份只会让内存上限变得不可推理。
///
/// 为什么用 `gcroot` 而不是直接写 `String^ g_cache_key`：C++/CLI **不允许**命名空间
/// 作用域或函数静态区出现托管句柄类型的变量（C3145）。`gcroot<T^>` 是"本地壳 + GCHandle"，
/// 在静态区合法——这是托管句柄能活过函数调用的唯一正路。
msclr::gcroot<String ^> g_cache_key;
msclr::gcroot<array<Object ^> ^> g_cache;

void copy_error(char *error, int capacity, String ^message)
{
    if (error == nullptr || capacity <= 0) {
        return;
    }
    String ^text = (message == nullptr) ? gcnew String(L"未知错误") : message;
    array<unsigned char> ^utf8 = System::Text::Encoding::UTF8->GetBytes(text);
    int written = 0;
    const int limit = capacity - 1;
    for each (unsigned char byte in utf8) {
        if (written >= limit) {
            break;
        }
        error[written++] = static_cast<char>(byte);
    }
    error[written] = '\0';
}

void copy_error_cstr(char *error, int capacity, const char *text)
{
    if (error == nullptr || capacity <= 0) {
        return;
    }
    int i = 0;
    for (; text != nullptr && text[i] != '\0' && i < capacity - 1; ++i) {
        error[i] = text[i];
    }
    error[i] = '\0';
}

/// 常驻组件实例。`plotMethod` 的构造函数会触发 MCR 初始化，
/// 每次调用都 new 一遍等于每次重新初始化——那几秒的启动开销会被重复付。
msclr::gcroot<plotMethod ^> g_component;

plotMethod ^ component()
{
    // gcroot 没有 `operator==(nullptr)`：先取本地句柄再判空。
    plotMethod ^current = g_component;
    if (current == nullptr) {
        g_component = gcnew plotMethod();
        current = g_component;
    }
    return current;
}

/// 入参指纹（FNV-1a）。只用于"是不是同一次调用"的判定，不做安全用途。
std::uint64_t hash_bytes(std::uint64_t seed, const void *data, std::size_t bytes)
{
    const auto *cursor = static_cast<const unsigned char *>(data);
    std::uint64_t hash = seed;
    for (std::size_t i = 0; i < bytes; ++i) {
        hash ^= static_cast<std::uint64_t>(cursor[i]);
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::uint64_t request_key(const char *func, int nargout, const dva_bridge_arg *args,
                          int arg_count)
{
    std::uint64_t hash = 1469598103934665603ULL;
    hash = hash_bytes(hash, func, std::strlen(func));
    hash = hash_bytes(hash, &nargout, sizeof(nargout));
    hash = hash_bytes(hash, &arg_count, sizeof(arg_count));
    for (int i = 0; i < arg_count; ++i) {
        hash = hash_bytes(hash, &args[i].kind, sizeof(args[i].kind));
        const int count = (args[i].kind == DVA_BRIDGE_ARG_SCALAR) ? 1 : args[i].count;
        hash = hash_bytes(hash, &count, sizeof(count));
        if (args[i].data != nullptr && count > 0) {
            hash = hash_bytes(hash, args[i].data,
                              static_cast<std::size_t>(count) * sizeof(double));
        }
    }
    return hash;
}

/// 把一个 MATLAB 输出写进调用方缓冲。
///
/// `too_small` 是**累计**的：任何一个输出放不下都要报出来，但**其余输出的尺寸仍要填完**
/// （ABI 规定 BUFFER_TOO_SMALL 时 `element_count` 报"所需值"，只报第一个等于让调用方
/// 猜后面几个）。返回 false = 类型不支持（复数、结构体、cell 等）。
bool fill_out(Object ^value, dva_bridge_out *out, bool *too_small)
{
    if (out == nullptr) {
        return true;
    }
    if (value == nullptr) {
        out->count = 0;
        out->rows = 0;
        out->cols = 0;
        out->is_matrix = 0;
        return true;
    }
    // 标量：MATLAB 的 1x1 会以 boxed double 返回（fixed_gear 的 6 个输出就是这种）。
    if (value->GetType() == double::typeid) {
        const double scalar = safe_cast<double>(value);
        out->is_matrix = 0;
        out->rows = 1;
        out->cols = 1;
        out->count = 1;
        if (out->data == nullptr || out->capacity < 1) {
            *too_small = true;
            return true;
        }
        out->data[0] = scalar;
        return true;
    }
    // 向量
    array<double> ^vector = dynamic_cast<array<double> ^>(value);
    if (vector != nullptr) {
        const int n = vector->Length;
        out->is_matrix = 0;
        out->rows = 1;
        out->cols = n;
        out->count = n;
        if (out->data == nullptr || out->capacity < n) {
            *too_small = true;
            return true;
        }
        for (int i = 0; i < n; ++i) {
            out->data[i] = vector[i];
        }
        return true;
    }
    // 矩阵：**行主序**展平。`double[,]` 的下标是 [row, col]，与 .NET 的数组布局无关，
    // 所以按 i/j 双循环写就是行主序——这正是金样导出器 Dump() 的写法（同口径）。
    array<double, 2> ^matrix = dynamic_cast<array<double, 2> ^>(value);
    if (matrix != nullptr) {
        const int rows = matrix->GetLength(0);
        const int cols = matrix->GetLength(1);
        const long long total = static_cast<long long>(rows) * cols;
        out->is_matrix = 1;
        out->rows = rows;
        out->cols = cols;
        out->count = static_cast<int>(total);
        if (out->data == nullptr || static_cast<long long>(out->capacity) < total) {
            *too_small = true;
            return true;
        }
        int k = 0;
        for (int i = 0; i < rows; ++i) {
            for (int j = 0; j < cols; ++j) {
                out->data[k++] = matrix[i, j];
            }
        }
        return true;
    }
    return false;
}

/// 反射调用 `<func>(nargout, args...)`，返回结果数组（单输出时长度也是 1）。
int invoke_raw(const char *func, int nargout, const dva_bridge_arg *args, int arg_count,
               array<Object ^> ^*results, char *error, int error_capacity)
{
    Type ^type = plotMethod::typeid;
    array<Type ^> ^param_types = gcnew array<Type ^>(arg_count + 1);
    param_types[0] = int::typeid;
    for (int i = 0; i < arg_count; ++i) {
        param_types[i + 1] = Object::typeid;
    }
    MethodInfo ^method = type->GetMethod(gcnew String(func), param_types);
    if (method == nullptr) {
        copy_error(error, error_capacity,
                   gcnew String(L"组件里没有这个签名的函数（名字拼错或参数个数不对）"));
        return DVA_BRIDGE_BAD_ARG;
    }

    array<Object ^> ^argv = gcnew array<Object ^>(arg_count + 1);
    argv[0] = nargout;
    for (int i = 0; i < arg_count; ++i) {
        if (args[i].kind == DVA_BRIDGE_ARG_SCALAR) {
            if (args[i].data == nullptr) {
                copy_error(error, error_capacity, gcnew String(L"标量入参的 data 为空"));
                return DVA_BRIDGE_BAD_ARG;
            }
            argv[i + 1] = args[i].data[0];
            continue;
        }
        if (args[i].data == nullptr || args[i].count < 0) {
            copy_error(error, error_capacity, gcnew String(L"向量入参的 data/count 非法"));
            return DVA_BRIDGE_BAD_ARG;
        }
        array<double> ^vector = gcnew array<double>(args[i].count);
        for (int k = 0; k < args[i].count; ++k) {
            vector[k] = args[i].data[k];
        }
        argv[i + 1] = vector;
    }

    Object ^raw = method->Invoke(component(), argv);
    // 单输出时组件返回的是**值本身**（double / double[] / double[,]），不是 Object[]。
    array<Object ^> ^as_array = dynamic_cast<array<Object ^> ^>(raw);
    if (as_array == nullptr) {
        as_array = gcnew array<Object ^>(1);
        as_array[0] = raw;
    }
    *results = as_array;
    return DVA_BRIDGE_OK;
}

} // namespace

extern "C" int dva_bridge_call(const char *func, int nargout, const dva_bridge_arg *args,
                               int arg_count, dva_bridge_out *outs, int out_capacity,
                               int *out_count, char *error, int error_capacity)
{
    if (out_count != nullptr) {
        *out_count = 0;
    }
    if (func == nullptr || nargout <= 0 || arg_count < 0 || args == nullptr || outs == nullptr
        || out_capacity <= 0) {
        copy_error_cstr(error, error_capacity, "桥：参数非法（func/nargout/args/outs 有空的）");
        return DVA_BRIDGE_BAD_ARG;
    }
    // 每次都把 Console 接到一个丢弃用的 StringWriter 上：MATLAB 的 libsvm 之类会直接
    // 往标准输出打印，而标准输出是帧管道。桥里兜一层，worker 里再兜一层。
    System::IO::TextWriter ^saved_out = Console::Out;
    Console::SetOut(System::IO::TextWriter::Synchronized(gcnew System::IO::StringWriter()));
    try {
        const std::uint64_t key = request_key(func, nargout, args, arg_count);
        String ^key_text = key.ToString();
        array<Object ^> ^results = nullptr;
        String ^cached_key = g_cache_key;
        array<Object ^> ^cached = g_cache;
        if (cached != nullptr && cached_key != nullptr && cached_key == key_text) {
            results = cached;
        } else {
            const int rc = invoke_raw(func, nargout, args, arg_count, &results, error,
                                      error_capacity);
            if (rc != DVA_BRIDGE_OK) {
                Console::SetOut(saved_out);
                return rc;
            }
            g_cache_key = key_text;
            g_cache = results;
        }
        if (results->Length < nargout) {
            copy_error(error, error_capacity,
                       gcnew String(L"组件返回的输出路数少于请求的路数"));
            Console::SetOut(saved_out);
            return DVA_BRIDGE_MATLAB_ERROR;
        }
        bool too_small = false;
        for (int i = 0; i < out_capacity; ++i) {
            const int from = outs[i].from;
            if (from < 0 || from >= results->Length) {
                copy_error(error, error_capacity, gcnew String(L"绑定表的 from 越界"));
                Console::SetOut(saved_out);
                return DVA_BRIDGE_BAD_ARG;
            }
            if (!fill_out(results[from], &outs[i], &too_small)) {
                String ^type_name = (results[from] == nullptr)
                                            ? gcnew String(L"null")
                                            : results[from]->GetType()->FullName;
                copy_error(error, error_capacity,
                           gcnew String(L"不支持的输出类型（") + type_name
                                   + gcnew String(L"）；复数/结构体/cell 目前不接"));
                Console::SetOut(saved_out);
                return DVA_BRIDGE_MATLAB_ERROR;
            }
        }
        if (out_count != nullptr) {
            *out_count = out_capacity;
        }
        Console::SetOut(saved_out);
        return too_small ? DVA_BRIDGE_BUFFER_TOO_SMALL : DVA_BRIDGE_OK;
    } catch (TargetInvocationException ^wrapped) {
        Console::SetOut(saved_out);
        Exception ^inner = wrapped->InnerException;
        copy_error(error, error_capacity,
                   (inner != nullptr) ? inner->Message : wrapped->Message);
        return DVA_BRIDGE_MATLAB_ERROR;
    } catch (Exception ^ex) {
        Console::SetOut(saved_out);
        copy_error(error, error_capacity, ex->Message);
        return DVA_BRIDGE_MATLAB_ERROR;
    } catch (...) {
        Console::SetOut(saved_out);
        copy_error_cstr(error, error_capacity, "未识别的托管异常");
        return DVA_BRIDGE_MATLAB_ERROR;
    }
}

extern "C" void dva_bridge_clear_cache(void)
{
    g_cache = nullptr;
    g_cache_key = nullptr;
}

extern "C" int dva_bridge_feature_analysis(const double *data, int n, double fs,
                                           int segment_length, int feature_id,
                                           double *out_feature, int out_capacity, int *out_count,
                                           char *error, int error_capacity)
{
    if (out_count != nullptr) {
        *out_count = 0;
    }
    if (data == nullptr || n <= 0 || segment_length <= 0 || feature_id <= 0) {
        copy_error_cstr(error, error_capacity, "参数非法：data/n/L/feature_id 必须为正");
        return DVA_BRIDGE_BAD_ARG;
    }
    const double count_arg = static_cast<double>(n);
    const double length_arg = static_cast<double>(segment_length);
    const double feature_arg = static_cast<double>(feature_id);
    const double plotmod_arg = 0.0; // 不出图：部署环境没有 figure，引擎也不该出图
    dva_bridge_arg args[6] = {
        { DVA_BRIDGE_ARG_VECTOR, data, n },
        { DVA_BRIDGE_ARG_SCALAR, &fs, 1 },
        { DVA_BRIDGE_ARG_SCALAR, &count_arg, 1 },
        { DVA_BRIDGE_ARG_SCALAR, &length_arg, 1 },
        { DVA_BRIDGE_ARG_SCALAR, &feature_arg, 1 },
        { DVA_BRIDGE_ARG_SCALAR, &plotmod_arg, 1 },
    };
    dva_bridge_out out{};
    out.from = 1; // 第 2 个输出 = feature
    out.data = out_feature;
    out.capacity = out_capacity;
    int produced = 0;
    const int rc = dva_bridge_call("featureAnalysis", 4, args, 6, &out, 1, &produced, error,
                                   error_capacity);
    if (rc != DVA_BRIDGE_OK) {
        return rc;
    }
    if (out_count != nullptr) {
        *out_count = out.count;
    }
    return DVA_BRIDGE_OK;
}

#else // !DVA_WITH_DOTNET

extern "C" int dva_bridge_call(const char *, int, const dva_bridge_arg *, int, dva_bridge_out *,
                               int, int *out_count, char *error, int error_capacity)
{
    if (out_count != nullptr) {
        *out_count = 0;
    }
    if (error != nullptr && error_capacity > 0) {
        const char *text = "本构建未编入 C++/CLI 桥（DVA_WITH_DOTNET=OFF）";
        int i = 0;
        for (; text[i] != '\0' && i < error_capacity - 1; ++i) {
            error[i] = text[i];
        }
        error[i] = '\0';
    }
    return DVA_BRIDGE_DISABLED;
}

extern "C" void dva_bridge_clear_cache(void)
{
}

extern "C" int dva_bridge_feature_analysis(const double *, int, double, int, int, double *, int,
                                           int *out_count, char *error, int error_capacity)
{
    if (out_count != nullptr) {
        *out_count = 0;
    }
    if (error != nullptr && error_capacity > 0) {
        const char *text = "本构建未编入 C++/CLI 桥（DVA_WITH_DOTNET=OFF）";
        int i = 0;
        for (; text[i] != '\0' && i < error_capacity - 1; ++i) {
            error[i] = text[i];
        }
        error[i] = '\0';
    }
    return DVA_BRIDGE_DISABLED;
}

#endif
