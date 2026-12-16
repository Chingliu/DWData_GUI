# io.dvc

`.dvc` 容器（DVA 自描述二进制）的**只读**读取插件。格式见
`docs/architecture/DVC-FORMAT.md`（v1，冻结）。

## 为什么它是全仓最好做对的 io 插件

- **零外部依赖**：只依赖 `abi` + `std` + `json`（plugins 层允许）。不 dlopen 厂商库、
  不链 miniz、不协商 dtype——只解析一个 JSON 头 + 一次 seek。
- **只读**：写 `.dvc` 是转换程序的职责（`tools/dvc_format.py` / `tools/mat2dvc.py`），
  读侧没有写路径，攻击面只剩"解析一个头"。
- **两侧独立实现**：Python 写侧（`tools/dvc_format.py`）与 C++ 读侧（本插件）各自实现，
  靠 `tests/io/dvc_read_test.cpp`（K8）互验——不是自证。

## op

| op | 行为 |
|---|---|
| `io.probe` | 读 16 字节头 + `header_len`，校验 magic/schema/不变量 1、2；返回 `format="dvc"`、`sdk_version=""` |
| `io.open` | 完整校验 5 条不变量，把 header 解析成通道表；不读 payload |
| `io.channels` | 由 header 直接映射成 `dva_channel_desc[]`（两段式 BYTES） |
| `io.read` | `seek(16+H+offset+start*8)` 读 `count` 个 f64；不做任何换算 |
| `io.close` | 幂等 |

## 依赖

`depends` 为空——**唯一一个零外部依赖的 io 插件**，也应当一直是。
