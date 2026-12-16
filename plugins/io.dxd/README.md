# io.dxd 插件（P3-S3）

- **职责**：把 Dewesoft `.dxd` / `.dxz` / `.d7d` 文件读成 `IO-DATA-PLANE-CONTRACT.md`
  定义的 5 个 op（`io.probe` / `io.open` / `io.channels` / `io.read` / `io.close`）。
  **不做任何信号处理**——那是 engine 插件的事。
- **公开接口**：只导出 `dva_module_entry`（ABI v1.2）。
- **依赖**：只允许 `abi` / `std`（`dependency-rules.json` 的 plugins 层规则）。
  不链接 `dva::platform`——诊断走 `error_buffer`，不用宿主的日志设施
  （否则插件被卸载时日志句柄会悬垂）。

## SDK 怎么来（ADR-0007）

Dewesoft SDK 的二进制**不入库**（包里没有 LICENSE 文件，再分发条款不明）。
运行时按以下顺序查找 `DWDataReaderLib64.{dll,so}`：

1. 环境变量 `DVA_DXD_SDK_PATH`（完整路径）
2. 可执行文件同目录
3. 系统搜索路径

**不从当前工作目录找**（T-REL-016：避免加载不可信目录里的库）。

编译期**完全不需要 SDK**：`sdk_types.h` 自己声明结构体与函数指针签名，运行时才 `dlopen`。
所以 CI 无 SDK 也能构建本插件——这是 ADR-0007 的正面后果。

## 三个必须知道的实现细节

1. **`DWInit` 不能忘**。SDK 的 reader 管理（`DWAddReader`）在未初始化时会失败，
   现象是"第一次 `io.open` 就报已达上限"。`sdk_binding.cpp` 在符号齐全后调用它。
2. **`DWAddReader` 只调一次，不要每次 open 都调**。旧全局 API 没有 `DWRemoveReader`，
   槽位只能复用不能释放（实测：连续 20 次 AddReader 后 reader 数线性增长、close 不回落）。
   槽位池在 `io_dxd.cpp` 的 `slot_pool`，上限 `kMaxSlots = 8`。
3. **每次 SDK 调用前 `DWSetActiveReader(my_slot)`，且持模块级互斥锁**。
   `DWSetActiveReader` 是全局状态，任何线程都可能改它。多个会话是**逻辑并发、物理串行**。

## 已知限制（诚实清单）

| 限制 | 原因 |
|---|---|
| `array_size > 1` 的数组通道不支持 | 领域模型是一维序列；展开会丢失"共享时间戳"，加维度要动 ABI。**必须在诊断里报告**（§4.7.3） |
| 复数 / 文本 / CAN 通道不支持 | 无真实消费者；`io.probe` 报告"含暂不支持的通道类型" |
| `DW_CH_TYPE_SV`（标量）分支无真实样本验证 | 两个样本共 342 个通道只出现 0/1。分支已实现，但**只被 mock 覆盖**，不是真实数据证据 |
| `rc=10` 的接受策略是**版本敏感**的 | 实测结论来自 SDK 5.0.8。升级 SDK 必须重跑 `io.dxd.smoke` |
| 任意恶意输入的崩溃安全**不保证** | 原生 SDK 崩溃无法用 try/catch 拦。要保证必须进程隔离（P8） |

## 怎么测

```bash
# L4（需要 SDK + 真实样本；CI 上跳过）
export DVA_DXD_SDK_PATH=/path/to/DWDataReaderLib64.so
./dva_io_dxd_smoke ./dva_io_dxd.so data/dxd/my_data_zhongjian.dxd
```

验证的是三条实测事实在**插件实现**里是否仍成立：4 个通道（3 振动 + 1 转速）、
转速通道 `rc=10` 但数据有效、同步通道不传时间戳。
