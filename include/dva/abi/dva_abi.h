/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Chingliu
 *
 * DVA cross-toolchain C ABI — **v1.2 冻结契约**（v1.1 的纯尾部追加扩展）。
 *
 * 这个头文件是本 ABI 的唯一事实源（single source of truth）。规范条文见
 * dva/p0/abi/ABI-SPEC.md，变更流程见同文件 §8 与 ADR-0001。
 *
 * 设计约束（不得为了"方便"而破坏）：
 *   - 只包含 C 兼容的定宽字段、裸指针与函数指针，必须能以 C11 与 C++17 编译；
 *   - 跨边界结构体的第一个字段必须是 uint32_t struct_size（宪法 C-21）；
 *   - 新增能力只许在结构体尾部追加字段，禁止重排、改宽、改类型（R3）；
 *   - 任何 C++ 异常都不得穿越 extern "C" 边界。
 */
#ifndef DVA_ABI_H
#define DVA_ABI_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  define DVA_CALL __cdecl
#  if defined(DVA_ABI_BUILDING_PLUGIN)
#    define DVA_ABI_EXPORT __declspec(dllexport)
#  else
#    define DVA_ABI_EXPORT
#  endif
#else
#  define DVA_CALL
#  if defined(__GNUC__) || defined(__clang__)
#    define DVA_ABI_EXPORT __attribute__((visibility("default")))
#  else
#    define DVA_ABI_EXPORT
#  endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 版本与入口
 * ======================================================================*/

#define DVA_ABI_MAJOR 1u
#define DVA_ABI_MINOR 2u
#define DVA_ABI_ENTRY_SYMBOL "dva_module_entry"

/* 版本协商规则（ABI-SPEC §3）：
 *   1. host_abi_major 必须与插件编译时的 major 精确相等，否则 ABI_MISMATCH；
 *   2. host_abi_minor 是**宿主最低要求的 minor**。插件满足该要求即可加载：
 *      host_abi_minor <= DVA_ABI_MINOR。插件不得因为"宿主较旧"而拒绝加载，
 *      正确做法是降级——旧宿主读不到的能力（如 invoke_ex）置空或忽略。
 *   3. 双方只读 min(自己的 struct_size, 对方的 struct_size) 字节（R3）。 */
#define DVA_ABI_HOST_MINOR_ACCEPTED(host_minor) \
    ((host_minor) <= DVA_ABI_MINOR)

/* ========================================================================
 * 状态码
 * ======================================================================*/

#define DVA_STATUS_OK                 ((uint32_t)0u)
#define DVA_STATUS_INVALID_ARGUMENT   ((uint32_t)1u)
#define DVA_STATUS_ABI_MISMATCH       ((uint32_t)2u)
#define DVA_STATUS_UNSUPPORTED        ((uint32_t)3u)
#define DVA_STATUS_BUFFER_TOO_SMALL   ((uint32_t)4u)
#define DVA_STATUS_INVALID_VALUE      ((uint32_t)5u)
#define DVA_STATUS_INTERNAL_ERROR     ((uint32_t)6u)
/* v1.1 追加：调用方取消。与失败区分开——取消不是错误，不该写错误日志或告警。 */
#define DVA_STATUS_CANCELLED          ((uint32_t)7u)

/* v1.2 追加：本次调用成功，但只返回了请求的一部分（例如只读到一个分块）。
 * 与 BUFFER_TOO_SMALL 的区别：后者是"没读，容量不够"，本码是"读了，但没读全"。
 * 调用方必须把 PARTIAL 当**成功但需继续**处理，不得当成完整结果。
 * 向后兼容方向安全：v1.1 调用方按"大于 MAX_KNOWN 即失败"处理，最坏是把部分
 * 读取当失败——不会把截断当成功。 */
#define DVA_STATUS_PARTIAL            ((uint32_t)8u)

/* 已知状态码上界。调用方必须把大于该值的状态码**当作失败**处理
 * （不能当 OK，也不能当"未知但可继续"），这样将来新增状态码时旧调用方行为安全。 */
#define DVA_STATUS_MAX_KNOWN          DVA_STATUS_PARTIAL

/* ========================================================================
 * 值类型与诊断
 * ======================================================================*/

#define DVA_VALUE_F64                 ((uint32_t)1u)
#define DVA_VALUE_UTF8                ((uint32_t)2u)
#define DVA_VALUE_BYTES               ((uint32_t)3u)

/* 诊断缓冲的约定上限（含结尾 NUL）。实现可以更短，但不得要求调用方提供更长缓冲。
 * 截断规则见 ABI-SPEC §5.3：能写多少写多少，但 error_required 必须报告**完整**
 * 所需长度（含 NUL），调用方据此判断是否被截断。 */
#define DVA_DIAG_MAX                  ((uint64_t)4096u)

/* ========================================================================
 * 值描述符
 * ======================================================================*/

/*
 * 内存与生命周期规则（ABI-SPEC §5）：
 * - 所有调用都是同步的。插件不得保存任何传入指针，返回后立即失效。
 * - 调用方拥有全部输入/输出缓冲，用**自己的**分配器分配与释放；插件绝不为
 *   调用方分配内存（跨 CRT / 跨编译器的 free() 是崩溃常客）。
 * - name 是可选的、调用期间有效的 NUL 结尾 UTF-8。
 * - UTF8/BYTES 的载荷是**长度限定**的字节，**不带**结尾 NUL；
 *   且必须满足 element_count == byte_size（1 字节 = 1 元素）。
 * - F64 载荷是连续的 IEEE-754 binary64，byte_size 必须等于
 *   element_count * sizeof(double)；本 ABI 不隐含矩阵/行列语义。
 * - 输入与输出**不得别名**（同一块内存既作输入又作输出）。插件检测到重叠时
 *   应返回 DVA_STATUS_INVALID_ARGUMENT；未检测到而写坏的后果由调用方承担。
 * - 输出：data 指向调用方可写存储，byte_capacity 是其容量。
 *   成功时插件写 byte_size 与 element_count；
 *   容量不足时返回 BUFFER_TOO_SMALL，这两个字段报告**所需**值，载荷一个字节不动。
 * - struct_size 至少为 sizeof(dva_value)；未来只许尾部追加，接收方不得读取
 *   struct_size 之外的内容。reserved 必须为 0，非 0 视为 INVALID_VALUE。
 */
typedef struct dva_value {
    uint32_t struct_size;
    uint32_t type;
    uint32_t flags;
    uint32_t reserved;
    const char *name;
    void *data;
    uint64_t element_count;
    uint64_t byte_size;
    uint64_t byte_capacity;
} dva_value;

/*
 * 诊断文本：可选的、调用方拥有的存储；UTF-8、NUL 结尾；error_capacity 含 NUL。
 * error_required 含 NUL；0 表示无诊断。诊断是 best-effort，**不得改变主状态码**。
 * 失败路径上诊断必须非空，便于现场定位（ABI-SPEC §5.4）。
 */
typedef uint32_t (DVA_CALL *dva_invoke_fn)(
    void *instance,
    const char *op_id,
    const dva_value *inputs,
    uint32_t input_count,
    dva_value *outputs,
    uint32_t output_count,
    char *error_buffer,
    uint64_t error_capacity,
    uint64_t *error_required);

/* ========================================================================
 * v1.1：每次调用的任务上下文
 * ======================================================================*/

/*
 * 为什么必须每次调用单独传，而不是塞进 module_api：取消与进度是**每次调用**
 * 的状态，不是模块状态。放在模块级会让并发调用互相干扰。
 *
 * 生命周期（ABI-SPEC §6.2）：
 * - ctx 只在本次调用期间有效；插件不得保存、不得在返回后访问；
 * - cancelled() 可能被插件在**自己的工作线程**上调用，实现方必须保证线程安全；
 * - 插件必须周期性轮询（约定 ≤200 ms 一次）；返回非 0 时尽快返回 CANCELLED；
 * - 取消后 instance 仍然可用（可重试），不得因为取消而泄漏中间内存。
 *
 * 终态优先级（ABI-SPEC §6.3）：先发生的终态优先；同一时刻按
 *   失败（INTERNAL_ERROR / INVALID_*）> 取消（CANCELLED）> 成功（OK）
 * 处理。即"取消请求到达时已经出错"应报错误，不能报成取消把问题藏起来。
 */
typedef struct dva_task_ctx {
    uint32_t struct_size;
    void *user;
    int32_t (DVA_CALL *cancelled)(void *user);
    void (DVA_CALL *progress)(void *user, double ratio);
} dva_task_ctx;

typedef uint32_t (DVA_CALL *dva_invoke_ex_fn)(
    void *instance,
    const char *op_id,
    const dva_value *inputs,
    uint32_t input_count,
    dva_value *outputs,
    uint32_t output_count,
    const dva_task_ctx *task,
    char *error_buffer,
    uint64_t error_capacity,
    uint64_t *error_required);

/* ========================================================================
 * v1.2：实例生命周期与通道描述符
 * ======================================================================*/

/*
 * 为什么需要实例：v1.1 只有"模块"没有"实例"，`invoke` 的 instance 参数永远是
 * NULL。于是"打开一个文件"这种**有状态**动作无法表达——唯一绕法是把 SDK 句柄
 * 塞进 F64 值里传递（DEV-001 的成因）。实例把状态从"隐式约定"变成"显式句柄"。
 *
 * 不变量（ABI-SPEC §6.5）：
 * - create_instance 与 destroy_instance **必须成对出现**。只填一个视为声明不一致，
 *   宿主必须拒绝加载（DVA_STATUS_INVALID_VALUE）。
 * - create_instance == NULL 时，调用方必须传 instance = NULL；
 * - destroy_instance 返回后，该实例的所有指针立即失效；宿主**必须**在卸载动态库
 *   之前对每个已创建实例调用它；
 * - create_instance 失败必须写诊断，且不得留下半初始化实例；
 * - destroy_instance **不是**取消通道，不得用于中断进行中的调用。
 */
typedef uint32_t (DVA_CALL *dva_create_instance_fn)(
    void *host_context,
    void **out_instance,
    char *error_buffer,
    uint64_t error_capacity,
    uint64_t *error_required);

typedef uint32_t (DVA_CALL *dva_destroy_instance_fn)(
    void *instance,
    char *error_buffer,
    uint64_t error_capacity,
    uint64_t *error_required);

/* 通道类别（dva_channel_desc.kind） */
#define DVA_CH_SYNC                   ((uint32_t)0u)
#define DVA_CH_ASYNC                  ((uint32_t)1u)
#define DVA_CH_SCALAR                 ((uint32_t)2u)

/* 通道样本类型（dva_channel_desc.sample_type）。
 * 注意：这只声明**样本数组**的元素类型；dva_value 仍只有 F64/UTF8/BYTES 三种载荷，
 * 本版**不**新增 DVA_VALUE_I64（无真实消费者，见 ADR-0005 §3.5）。 */
#define DVA_SAMPLE_F64                ((uint32_t)0u)
#define DVA_SAMPLE_F32                ((uint32_t)1u)
#define DVA_SAMPLE_I32                ((uint32_t)2u)
#define DVA_SAMPLE_I64                ((uint32_t)3u)

/* dva_channel_desc.flags 位 */
#define DVA_CHANNEL_DESC_NAME_UTF8    ((uint32_t)1u)  /* bit0: name 已 UTF-8 规范化 */
#define DVA_CHANNEL_DESC_HAS_TIMESTAMPS ((uint32_t)2u) /* bit1: 含独立时间戳数组 */

/*
 * 通道描述符。传输方式：dva_value{ type = DVA_VALUE_BYTES,
 * element_count = N, byte_size = N * sizeof(dva_channel_desc) }，data 指向描述符数组。
 *
 * 为什么定义在头文件里而不是"用 BYTES 打包私有结构"：结构体一旦进头文件，它的
 * 布局就被 check_layout.py 逐字段比对、被两份头副本同步约束。把同样的字节藏在
 * BYTES 里等于创造一份**未冻结的 ABI**——评审与门禁都看不见它（ADR-0005 §4）。
 *
 * 所有权：数组由调用方分配，插件只写；name/unit 是插件内的静态 UTF-8，生命周期
 * = 插件加载期（与 module_id 同级），插件不要求调用方释放。
 */
typedef struct dva_channel_desc {
    uint32_t struct_size;      /* 宪法 C-21 */
    uint32_t kind;             /* DVA_CH_SYNC / DVA_CH_ASYNC / DVA_CH_SCALAR */
    uint32_t sample_type;      /* DVA_SAMPLE_F64 / F32 / I32 / I64 */
    uint32_t flags;            /* DVA_CHANNEL_DESC_* 位 */
    const char *name;          /* UTF-8，调用期间有效，插件不分配 */
    const char *unit;          /* UTF-8，可为 NULL（无量纲） */
    double sample_rate;        /* Hz；单值/标量通道为 0 */
    uint64_t sample_count;     /* 该通道样本数 */
    uint64_t native_index;     /* 厂商原生索引，仅供诊断；宿主不得据此做业务判断 */
} dva_channel_desc;

/* ========================================================================
 * 模块描述
 * ======================================================================*/

typedef struct dva_module_api {
    uint32_t struct_size;
    uint32_t abi_major;
    uint32_t abi_minor;
    uint32_t reserved;
    const char *module_id;       /* static UTF-8, valid while module is loaded */
    const char *module_version;  /* static UTF-8, valid while module is loaded */
    dva_invoke_fn invoke;

    /* ---- v1.1 追加（以上 40 字节是 v1.0 的已知前缀，旧宿主读不到以下字段）----
     * 这是"只许在尾部追加"规则的第一个实例：新增能力不改旧字段布局，
     * 旧宿主按自己的 struct_size 读取，安全忽略尾部。 */
    dva_invoke_ex_fn invoke_ex;  /* NULL 表示不支持取消/进度 */

    /* ---- v1.2 追加（前 48 字节是 v1.1 的已知前缀）----
     * 同上：v1.1 宿主按 48 字节读，看不到这两个槽位，插件退化为"无实例状态"。
     * 两个槽位必须同时为 NULL 或同时非 NULL（ABI-SPEC §6.5）。 */
    dva_create_instance_fn create_instance;   /* NULL = 插件无实例状态 */
    dva_destroy_instance_fn destroy_instance; /* 与 create 成对出现 */
} dva_module_api;

/* v1.0 宿主的容量（40 字节）。插件**必须**能在这个容量上工作：
 * 只写前 DVA_ABI_API_V1_0_SIZE 字节，不得假设尾部字段存在。 */
#define DVA_ABI_API_V1_0_SIZE \
    (offsetof(dva_module_api, invoke) + sizeof(dva_invoke_fn))

/* v1.1 宿主的容量（48 字节）：到 invoke_ex 为止。v1.2 插件必须能在这个容量上工作。 */
#define DVA_ABI_API_V1_1_SIZE \
    (offsetof(dva_module_api, invoke_ex) + sizeof(dva_invoke_ex_fn))

/* v1.2 宿主的容量（64 字节）= sizeof(dva_module_api)。
 * 用途与上面两个相同：给"按容量协商"的调用方一个不依赖 sizeof 的稳定常量。 */
#define DVA_ABI_API_V1_2_SIZE \
    (offsetof(dva_module_api, destroy_instance) + sizeof(dva_destroy_instance_fn))

/*
 * 能力模型（ABI-SPEC §6.4）：
 * - invoke_ex != NULL 只表示该模块**具备**取消/进度通道，**不表示**每个算子都
 *   响应取消。宿主不得据此对任意算子承诺可取消。
 * - 某算子是否支持取消，由插件对该算子的返回值表达：不支持时返回
 *   DVA_STATUS_UNSUPPORTED，而不是静默忽略 task 当作完成（那会让用户点了取消
 *   却停不下来）。逐算子的结构化能力声明属于 P2 的 list_ops，本版不承诺。
 */

/* ========================================================================
 * 入口
 * ======================================================================*/

/*
 * Entry-point contract（ABI-SPEC §3.2）：
 * - 每个插件只导出 dva_module_entry 这一个符号；
 * - host_abi_major 必须相等；host_abi_minor 是宿主最低要求（见上面的宏）；
 * - out_api->struct_size 是**调用方容量**：插件只许写入
 *   min(容量, sizeof(dva_module_api)) 字节，且必须回填自己实际填写的
 *   struct_size（旧插件填 40，新插件填 48），宿主据此判断尾部字段是否有效；
 * - 容量小于 DVA_ABI_API_V1_0_SIZE 时返回 INVALID_ARGUMENT；
 * - 不得有 C++ 异常穿越此边界。
 */
typedef uint32_t (DVA_CALL *dva_module_entry_fn)(
    uint32_t host_abi_major,
    uint32_t host_abi_minor,
    dva_module_api *out_api);

DVA_ABI_EXPORT uint32_t DVA_CALL dva_module_entry(
    uint32_t host_abi_major,
    uint32_t host_abi_minor,
    dva_module_api *out_api);

/* ========================================================================
 * 契约验证用算子 ID（只有 P0 的 test 插件实现，不是产品算子）
 * ======================================================================*/

#define DVA_ABI_OP_ECHO     "test.echo"     /* 单输入单输出，按类型原样回显 */
#define DVA_ABI_OP_THROW    "test.throw"    /* 故意抛异常，验证异常不越界 */
#define DVA_ABI_OP_MULTI    "test.multi"    /* 三输出，验证全量预检与原子性 */
#define DVA_ABI_OP_LONGRUN  "test.longrun"  /* 长任务，验证取消/进度/并发 */
#define DVA_ABI_OP_FAILAFTER "test.failafter" /* 长任务，第 N 片返回错误，验证"失败 > 取消" */
#define DVA_ABI_OP_UNCANCELLABLE "test.uncancellable" /* 长任务但拒绝取消，验证能力声明诚实 */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DVA_ABI_H */
