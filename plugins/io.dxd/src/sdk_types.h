// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// Dewesoft SDK 类型声明（P3-S3）
//
// **为什么自己声明而不 include 官方头**：官方头用 `__int64` 与
// `__declspec(dllimport)`，GCC 9.3 编不过（`__int64` 不是标准类型，
// dllimport 在非 Windows 上无意义）。而本项目要双平台。
//
// 声明逐字段照抄 `pkg/examples/C/DWDataReaderLibTypes.h`，并用 static_assert
// 把布局钉死。数字来自双平台原生编译器实测（不是估算）：
//   dva/p0/docs/status/p3-sdk-layout-20261024.log
//   MSVC 19.29.30159 与 GCC 9.3.0-10kylin2 的 30 行输出逐行一致。
//
// 一旦 SDK 升级改了布局，这里编译期就会炸——这比运行时读垃圾好得多。

#pragma once

#include <cstddef>
#include <cstdint>

namespace dva {
namespace io_dxd {
namespace sdk {

// ---- 状态码（DWStatus）----
enum : std::int32_t
{
    DWSTAT_OK = 0,
    DWSTAT_ERROR = 1,
    DWSTAT_ERROR_FILE_CANNOT_OPEN = 2,
    DWSTAT_ERROR_FILE_ALREADY_IN_USE = 3,
    DWSTAT_ERROR_FILE_CORRUPT = 4,
    DWSTAT_ERROR_NO_MEMORY_ALLOC = 5,
    DWSTAT_ERROR_CREATE_DEST_FILE = 6,
    DWSTAT_ERROR_EXTRACTING_FILE = 7,
    DWSTAT_ERROR_CANNOT_OPEN_EXTRACTED_FILE = 8,
    DWSTAT_ERROR_INVALID_IB_LEVEL = 9,
    // 实测：异步通道的 DWGetScaledSamples 恒定返回它，但数据有效（F-2）。
    DWSTAT_ERROR_CAN_NOT_SUPPORTED = 10,
    DWSTAT_ERROR_INVALID_READER = 11,
    DWSTAT_ERROR_INVALID_INDEX = 12,
    DWSTAT_ERROR_INSUFFICENT_BUFFER = 13,
};

// ---- 数据类型（DWDataType）----
enum : std::int32_t
{
    dtByte = 0,
    dtShortInt = 1,
    dtSmallInt = 2,
    dtWord = 3,
    dtInteger = 4,
    dtSingle = 5,
    dtInt64 = 6,
    dtDouble = 7,
    dtLongword = 8,
    dtComplexSingle = 9,
    dtComplexDouble = 10,
    dtText = 11,
    dtBinary = 12,
    dtCANPortData = 13,
    dtCANFDPortData = 14,
    dtBytes8 = 15,
    dtBytes16 = 16,
    dtBytes32 = 17,
    dtBytes64 = 18,
};

// ---- 通道属性 ID（DWChannelProps）----
enum : std::int32_t
{
    DW_DATA_TYPE = 0,
    DW_DATA_TYPE_LEN_BYTES = 1,
    DW_CH_INDEX = 2,
    DW_CH_INDEX_LEN = 3,
    DW_CH_TYPE = 4, // 注意：这是"要查哪个属性"，不是值
    DW_CH_SCALE = 5,
    DW_CH_OFFSET = 6,
};

// ---- 通道类型值（DWChannelType）----
// 官方头 DWDataReaderLibTypes.h:77-79。**data_type 不能替代它**
// （实测 338 通道样本全部 data_type=5 但 CH_TYPE=1）。
enum : std::int32_t
{
    DW_CH_TYPE_SYNC = 0,
    DW_CH_TYPE_ASYNC = 1,
    DW_CH_TYPE_SV = 2, // 单值通道
};

// ---- 结构体 ----
struct DWFileInfo
{
    double sample_rate;
    double start_store_time; // 天，纪元未定义（官方四份示例都只原样打印）
    double duration; // 秒
};

struct DWChannel
{
    std::int32_t index;
    char name[100];
    char unit[20];
    char description[200];
    std::uint32_t color;
    std::int32_t array_size;
    std::int32_t data_type;
};

// ---- 布局断言（数字来自双平台实测，见文件头）----
static_assert(sizeof(DWFileInfo) == 24, "DWFileInfo 布局变化（SDK 升级？重跑 sdk_layout_probe）");
static_assert(alignof(DWFileInfo) == 8, "DWFileInfo 对齐变化");

static_assert(sizeof(DWChannel) == 336, "DWChannel 布局变化（SDK 升级？重跑 sdk_layout_probe）");
static_assert(alignof(DWChannel) == 4, "DWChannel 对齐变化");
static_assert(offsetof(DWChannel, index) == 0, "DWChannel.index 偏移变化");
static_assert(offsetof(DWChannel, name) == 4, "DWChannel.name 偏移变化");
static_assert(offsetof(DWChannel, unit) == 104, "DWChannel.unit 偏移变化");
static_assert(offsetof(DWChannel, description) == 124, "DWChannel.description 偏移变化");
static_assert(offsetof(DWChannel, color) == 324, "DWChannel.color 偏移变化");
static_assert(offsetof(DWChannel, array_size) == 328, "DWChannel.array_size 偏移变化");
static_assert(offsetof(DWChannel, data_type) == 332, "DWChannel.data_type 偏移变化");

} // namespace sdk
} // namespace io_dxd
} // namespace dva
