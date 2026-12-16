**对。实际上你发现了一条比“重新设计跨平台 RPC”简单得多的路线：不需要把 MIDL 转换成 PIDL 生成代码，而是让 MIDL 和 PIDL 分别编译同一份 IDL。**

而且这不是纯理论。PIDL 本来就是 Samba 为实现 DCE/RPC 而开发的 MIDL 替代编译器。

我查了 PIDL 的文档和实现说明，确认了以下事实：

1. PIDL 能读取与 MIDL 使用的格式基本相同的 `.idl` 文件。
2. PIDL 能生成 DCE/RPC 客户端和服务端 Stub。
3. PIDL 负责生成 Samba 所需的 NDR 编解码代码。
4. Windows MIDL 和 Samba PIDL 可以围绕共同的 DCE/RPC 接口定义工作。

PIDL 文档甚至直接称其为与 MIDL 有一定兼容性的 IDL 编译器。

[image](https://www.google.com/s2/favicons?domain=https://manpages.altlinux.team\&sz=32)

manpages.altlinux.team+2



## **1. 实际上不需要 MIDL → PIDL 转换器**

它们的关系是：

**共同的接口定义**

`rime_rpc.idl`

**Windows**

MIDL

MIDL-generated Stub

Microsoft RPC Runtime

`rpcrt4.dll`

**ncalrpc**

Windows 本机 IPC

**Linux**

PIDL

PIDL-generated Stub

Samba DCE/RPC Runtime

`librpc`

**UDS**

Unix Domain Socket

同一份 IDL · 同一套 RPC 接口契约 · 不同平台的原生 Runtime

这里的关键是：Windows 使用 Microsoft RPC Runtime，Linux 使用 Samba 的 DCE/RPC 实现。两者都理解兼容的 DCE/RPC 和 NDR 协议。

它们不需要连接同一个 Transport。Windows 上的客户端和服务端通过 ncalrpc 通信，Linux 上的客户端和服务端通过 UDS 通信。

## **2. 两者究竟能兼容到什么程度？**

这里有一个重要条件：使用共同支持的 MIDL IDL 子集。

PIDL 官方文档列出了支持的属性：

| MIDL 属性 / 语法                  | PIDL     |
| ----------------------------- | -------- |
| `[in]`、`[out]`、`[ref]`        | 支持       |
| `[size_is]`、`[length_is]`     | 支持       |
| `[uuid]`、`[version]`          | 支持       |
| `[switch_is]`、`[switch_type]` | 支持       |
| `[unique]`、`[ptr]`            | 支持       |
| `[string]`                    | 支持       |
| `struct`、`union`、`enum`       | 支持相关常用形式 |
| 异步通信                          | 不完整      |
| Typelib                       | 不支持完整兼容  |
| Datagram RPC                  | 不支持      |

特别值得注意的是，Samba 自己也会使用 PIDL 扩展，因此不能随便拿 Samba 内部的任意 `.idl` 就直接交给 MIDL。

例如 Samba 的 `epmapper.idl` 就明确注明其中某些定义不能被 MIDL 编译。

[image](https://www.google.com/s2/favicons?domain=https://manpages.altlinux.team\&sz=32)

manpages.altlinux.team+1



所以最好的办法是定义一份刻意保持在两者公共子集内的 IDL。

## **3. 还有一个关键：强制使用 DCE NDR**

Windows MIDL 支持：

```
midl /protocol dce /env x64 rime_rpc.idl
```

这里的 `/protocol dce` 很重要。

Microsoft RPC 有两种主要的数据表示协议：

- DCE NDR
- Microsoft NDR64

NDR64 并不向后兼容 DCE NDR。

而 Samba 实现的是 DCE/RPC 及其 NDR 编解码体系。因此，使用 MIDL 的 `/protocol dce` 可以避免双方因选择不同 Transfer Syntax 而出现不兼容。

[image](https://www.google.com/s2/favicons?domain=https://learn.microsoft.com\&sz=32)

Microsoft Learn+1



这不是说所有数据类型就自动兼容，仍然需要对结构体、指针、数组、联合体等进行交叉验证。

## **4. 那是不是已经有现成的转换工具？**

有一个容易混淆的功能：

```
pidl --dump-idl rime_rpc.idl
```

它会把 PIDL 内部解析结果重新输出为 `.idl`。

但这不是把 MIDL 生成的 Stub 转换成 PIDL Stub，也不是完整的 MIDL 语法转换器。

真正推荐的工作流是：

```
rime_rpc.idl
    ├── midl.exe
    │     └── Windows C Stub
    │
    └── pidl
          └── Samba C Stub
```

PIDL 的 `--client`、`--server`、`--ndr-parser` 等选项负责生成对应代码。

[image](https://www.google.com/s2/favicons?domain=https://manpages.altlinux.team\&sz=32)

manpages.altlinux.team+1



## **5. 性能方面：确实可能成为很有竞争力的 IPC**

这条路线的优势是避免自己再造：

- RPC Stub 生成器。
- 数据 Marshal / Unmarshal。
- 请求和响应协议。
- 接口版本管理。
- RPC 调用分发机制。

而且两边都可以使用本机 IPC：

| 指标           | Windows       | Linux         |
| ------------ | ------------- | ------------- |
| Transport    | ncalrpc       | UDS           |
| RPC Runtime  | Microsoft RPC | Samba DCE/RPC |
| IDL Compiler | MIDL          | PIDL          |
| 数据编码         | NDR           | NDR           |
| 接口契约         | 共同 IDL        | 共同 IDL        |

但我不会直接把它称为已经证明的高性能方案。性能仍然需要测量，特别是 RPC Runtime 自身的调度、内存分配、编解码开销，以及 UDS 和 ncalrpc 的实际延迟。

## **6. 我建议直接做一个最小 PoC**

我认为这个方向已经值得动手验证，不必先设计新协议。

建议建立一个独立仓库：

`cross-platform-dcerpc-ipc`

第一阶段只做以下实验：

| 测试          | 目的                    |
| ----------- | --------------------- |
| Echo        | 最基本的调用正确性             |
| 整数 / 字符串    | 基础 NDR                |
| 结构体         | 字段布局与对齐               |
| 可变长度数组      | `size_is`、`length_is` |
| Union       | `switch_is`           |
| 连续 100 万次调用 | RPC 延迟和吞吐量            |
| 并发多个客户端     | 并发与调度                 |
| 客户端异常退出     | 生命周期和错误处理             |

最重要的是做双向交叉验证：

- Windows MIDL Client → Windows MIDL Server。
- Linux PIDL Client → Linux PIDL Server。
- 额外使用独立的 NDR 测试向量验证双方编解码一致性。

最后再接入 RIME 的真实接口。

**我的判断发生了变化：这条路线应该排在 Cap'n Proto RPC 前面研究。**

原因很直接：MIDL 和 PIDL 已经分别解决了两端的接口代码生成问题，Samba 已经拥有 NDR 编解码和 UDS 上的 DCE/RPC 实现。你真正需要做的可能主要是限定共同 IDL 子集、验证互操作性，以及集成两端 Runtime，而不是重新发明 RPC。

相关资料：

- [PIDL 官方手册（含 MIDL 兼容性表）](https://manpages.altlinux.team/sisyphus/s/samba-pidl/pidl.1.html?utm_source=chatgpt.com)
- [PIDL 编译器内部架构](https://sources.debian.org/src/wireshark/4.0.17-0%2Bdeb12u3/tools/pidl/README?utm_source=chatgpt.com)
- [Microsoft MIDL /protocol 文档](https://learn.microsoft.com/en-us/windows/win32/midl/-protocol?utm_source=chatgpt.com)
- [Samba RPC Client 与 Transport 文档](https://www.samba.org/samba/docs/current/man-html/rpcclient.1.html?utm_source=chatgpt.com)
- [Samba 实际使用的 RPC IDL 示例](https://github.com/samba-team/samba/blob/master/librpc/idl/epmapper.idl?utm_source=chatgpt.com)
