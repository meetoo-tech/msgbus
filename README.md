# msgbus 消息总线 / msgbus Message Bus

[中文](#中文) | [English](#english)

---

## 中文

`msgbus` 是一个面向分布式场景的发布/订阅消息总线组件。核心逻辑使用纯 C 实现，与操作系统解耦；同时提供 C++17 适配层和基于 Unix domain socket 的跨进程传输实现，用于 hub 工程内的模块间及跨进程通信。

### 特性

- **发布/订阅解耦**：通过主题（`Topic`）进行消息路由，进程内 `MsgBus` 为单例。
- **分布式总线**：支持最多 32 个总线节点（`BusId` 1..32）通过星型连接组成总线网络，不支持网状多路径连接；支持跨总线订阅、发布与自动主题同步。
- **主题同步**：各总线在 `topics_sync()` 后自动同步主题表，全部完成后发布 `kTopicSyncOver` 通知；支持重新同步 `kTopicResync`。
- **本地主题属性**：`make_topic_local()` / `MSG_TOPIC_SET_LOCAL()` 标记的主题只在本地发布/投递，不转发到外部总线。
- **selfness 模式**：`BusConfig::selfness = true` 时不同步外部主题表，发布消息时向已声明的 peer 强制分发。
- **两种订阅方式**：
  - 通道异步订阅：每个订阅者拥有独立接收线程，回调在接收线程中执行。
  - 直接回调订阅：`add_subscriber(topic_list, topic_num, handler)`，回调在发布者/系统线程中同步执行，不创建线程和 fd。
- **同步请求/应答（RPC）**：基于预注册的请求/应答主题实现跨进程同步请求，支持超时等待（C++ 适配层）。
- **可扩展传输层**：`TransportChannel` 抽象外部总线传输；默认提供 `UnixSocketChannel`（`SOCK_SEQPACKET`，每个 peer 一条双向通道）。
- **可裁剪编译**：支持红黑树/单链表主题表切换、外部总线开关、句柄映射表内存优化模式。

### 目录结构

```text
msgbus/
├── CMakeLists.txt                  # 组件顶层构建与选项
├── msgbus/
│   ├── CMakeLists.txt              # C 核心库 msgbus_core（别名 msgbus::core）
│   ├── inc/                        # C 公共头文件（msgbus.h / msgbus_port.h / bitmap.h 等）
│   └── src/                        # C 核心实现（msgbus.c / rbtree.c）
└── c_plusplus_adapter/
    ├── CMakeLists.txt              # C++ 适配库 msgbus
    ├── msgbus.hpp/.cpp             # MsgBus / MsgBusMsg
    ├── msgbus_manager.hpp/.cpp     # BusManager / TransportChannel
    └── msgbus_unix_socket_transport.hpp/.cpp  # Unix socket 传输实现
```

### 构建

组件提供以下 CMake 选项：

| 选项 | 默认值 | 说明 |
|---|---|---|
| `MSGBUS_BUILD_CPP_ADAPTER` | `ON` | 构建 C++17 适配层 `msgbus` |
| `MSGBUS_USE_RBTREE` | `ON` | 主题表使用红黑树（关闭则使用单链表） |
| `MSGBUS_ENABLE_EXTERNAL_BUS` | `ON` | 启用外部总线消息转发 |
| `MSGBUS_ENABLE_MEMORY_OPTIMIZATION` | `OFF` | 启用句柄映射表内存优化模式 |

构建目标：

- `msgbus_core`（别名 `msgbus::core`）：C 核心静态/共享库（由 `BUILD_SHARED_LIBS` 决定）。
- `msgbus`：C++17 适配层，公开依赖 `msgbus_core` 与 `Threads::Threads`；需开启 `MSGBUS_BUILD_CPP_ADAPTER`。

单独构建：

```bash
cmake -S components/msgbus -B build/msgbus -DCMAKE_BUILD_TYPE=Release
cmake --build build/msgbus -j
```

在 hub-gateway 工程中已通过 `add_subdirectory(components/msgbus)` 引入，业务模块可直接链接 `msgbus`（C++）或 `msgbus_core`（C）。

### C++ 快速使用

```cpp
#include "msgbus.hpp"
#include "msgbus_manager.hpp"  // MsgBus::init() 默认参数需要 BusManager 完整类型
#include <vector>

int main() {
    auto& bus = msgbus::MsgBus::instance();
    if (bus.init() != 0) {
        return 1;
    }

    const msgbus::Topic topics[] = {1};
    const int handle = bus.add_subscriber(
        100, topics, 1,
        [](const msgbus::MsgBusMsg& msg) {
            // 在订阅者接收线程中执行
        });
    if (handle <= 0) {
        return 1;
    }

    bus.topics_sync();              // 所有订阅完成后调用
    bus.publish(1, "hello", 5);
    bus.remove_subscriber(handle);
    bus.deinit();
    return 0;
}
```

跨进程总线示例：

```cpp
msgbus::BusConfig config;
config.local_bus_id = 1;

// 默认 socket 目录为 /tmp/hubapp_msg_bus，可传入 UnixSocketOptions 自定义
auto manager = msgbus::make_unix_socket_bus_manager(config, {2});
msgbus::MsgBus::instance().init(std::move(manager));
```

默认 Unix socket 路径规则为 `<socket_dir>/bus_<local>_<peer>.seqpacket`，每个连接收发一条完整消息包。

### 使用约束

- 每个进程只能初始化一次 `MsgBus`；`deinit()` 可重复调用，但禁止在消息回调线程中调用。
- 所有订阅（包括 `add_sync_requester()` / `add_sync_responder()`）应在 `topics_sync()` 之前完成；`add_sync_requester()` 必须在 `topics_sync()` 之前调用。
- `sync_request()` 禁止在 `MsgHandler` / `SyncRespondHandler` 回调线程中调用；同一请求主题同一时刻只允许一个同步请求在途。返回码：`0` 成功，`-1` 参数/状态错误，`-3` 超时，`-4` 应答超出缓冲区。
- 异步订阅回调运行在独立接收线程；直接回调订阅运行在发布者/系统线程，回调中应避免阻塞和耗时操作。
- 单条消息 payload 最大长度为 `kMsgPayloadCapacity = 4096 - 3 * sizeof(uint32_t)` 字节（即 4084 字节，含 12 字节内部帧头后整包为 4096 字节）。
- 主题 0 无效；业务主题受 `kTopicUserMax` 约束，高位保留给本地属性、系统主题与同步主题区间。
- 异步订阅可通过 `remove_subscriber()` 停止接收线程，但底层主题订阅记录会保留到 `deinit()`，暂不支持运行时完全取消主题订阅。

### 移植说明

C 核心只依赖堆内存和移植层宏，位于 `msgbus/inc/msgbus_port.h`：

- 当前在 `__unix__`、`__APPLE__`、`__NuttX__` 平台使用标准库 `malloc/free/realloc/printf`。
- 移植到其他平台时需提供 `MBUS_MALLOC`、`MBUS_FREE`、`MBUS_REALLOC`、`MBUS_DEBUG`、`MBUS_ERROR`、`MBUS_ASSERT` 宏实现。
- 外部总线消息收发由用户通过 `channel_msg_write_handler` / `extern_msg_write_handler` 注入，核心不直接依赖 OS 队列或网络接口。

### 资源与限制

- 主题同步完成后，每个总线维护一张主题表（默认红黑树）；红黑树模式下每个主题节点约消耗 20 字节以上，内存极度紧张的设备可关闭 `MSGBUS_USE_RBTREE` 或开启 `MSGBUS_ENABLE_MEMORY_OPTIMIZATION`。
- 分布式组网只支持星型连接，不支持两节点间存在多条路径的网状连接。
- 暂不支持基于 OS 队列/POSIX 接口的阻塞等待消息接口。

---

## English

`msgbus` is a publish/subscribe message bus component for distributed systems. Its core is implemented in portable C with no OS dependency, while a C++17 adapter and a Unix domain socket transport are provided for inter-module and inter-process communication in the hub project.

### Features

- **Publish/Subscribe decoupling**: messages are routed by `Topic`; `MsgBus` is a process-wide singleton.
- **Distributed bus**: up to 32 bus nodes (`BusId` 1..32) connected in a star topology (no mesh/multi-path topology); supports cross-bus subscribe/publish and automatic topic synchronization.
- **Topic synchronization**: after `topics_sync()`, buses exchange topic tables and publish `kTopicSyncOver` when synchronization completes; re-synchronization is notified via `kTopicResync`.
- **Local topic attribute**: topics marked with `make_topic_local()` / `MSG_TOPIC_SET_LOCAL()` are delivered only inside the local process and are not forwarded to external buses.
- **selfness mode**: when `BusConfig::selfness = true`, external topic tables are not synchronized; published messages are forcibly dispatched to all declared peers.
- **Two subscription models**:
  - Channel-based async subscription: each subscriber has its own receive thread; the handler runs on that thread.
  - Direct callback subscription: `add_subscriber(topic_list, topic_num, handler)` runs synchronously in the publisher/system thread without creating a thread or file descriptor.
- **Synchronous request/response (RPC)**: supports cross-process synchronous requests via pre-registered request/response topics with timeout waiting (implemented by the C++ adapter).
- **Pluggable transport**: `TransportChannel` abstracts external bus transport; the default `UnixSocketChannel` uses `SOCK_SEQPACKET` with one bidirectional channel per peer.
- **Configurable build**: switch between red-black tree and singly linked list topic tables, enable/disable external bus forwarding, and enable the handle-mapping memory optimization mode.

### Directory Layout

```text
msgbus/
├── CMakeLists.txt                  # Component top-level build and options
├── msgbus/
│   ├── CMakeLists.txt              # C core library msgbus_core (alias msgbus::core)
│   ├── inc/                        # Public C headers (msgbus.h / msgbus_port.h / bitmap.h ...)
│   └── src/                        # C core implementation (msgbus.c / rbtree.c)
└── c_plusplus_adapter/
    ├── CMakeLists.txt              # C++ adapter library msgbus
    ├── msgbus.hpp/.cpp             # MsgBus / MsgBusMsg
    ├── msgbus_manager.hpp/.cpp     # BusManager / TransportChannel
    └── msgbus_unix_socket_transport.hpp/.cpp  # Unix socket transport implementation
```

### Building

CMake options:

| Option | Default | Description |
|---|---|---|
| `MSGBUS_BUILD_CPP_ADAPTER` | `ON` | Build the C++17 adapter target `msgbus` |
| `MSGBUS_USE_RBTREE` | `ON` | Use a red-black tree for topic tables (singly linked list if `OFF`) |
| `MSGBUS_ENABLE_EXTERNAL_BUS` | `ON` | Enable forwarding of messages to external buses |
| `MSGBUS_ENABLE_MEMORY_OPTIMIZATION` | `OFF` | Enable handle-mapping memory optimization mode |

Targets:

- `msgbus_core` (alias `msgbus::core`): C core library, static or shared depending on `BUILD_SHARED_LIBS`.
- `msgbus`: C++17 adapter, publicly linking `msgbus_core` and `Threads::Threads`; requires `MSGBUS_BUILD_CPP_ADAPTER=ON`.

Standalone build:

```bash
cmake -S components/msgbus -B build/msgbus -DCMAKE_BUILD_TYPE=Release
cmake --build build/msgbus -j
```

The component is already included in hub-gateway via `add_subdirectory(components/msgbus)`. Business modules can link `msgbus` (C++) or `msgbus_core` (C) directly.

### C++ Quick Start

```cpp
#include "msgbus.hpp"
#include "msgbus_manager.hpp"  // Required for BusManager complete type used by MsgBus::init()
#include <vector>

int main() {
    auto& bus = msgbus::MsgBus::instance();
    if (bus.init() != 0) {
        return 1;
    }

    const msgbus::Topic topics[] = {1};
    const int handle = bus.add_subscriber(
        100, topics, 1,
        [](const msgbus::MsgBusMsg& msg) {
            // Executed on the subscriber receive thread
        });
    if (handle <= 0) {
        return 1;
    }

    bus.topics_sync();              // Call after all subscriptions are registered
    bus.publish(1, "hello", 5);
    bus.remove_subscriber(handle);
    bus.deinit();
    return 0;
}
```

Inter-process bus example:

```cpp
msgbus::BusConfig config;
config.local_bus_id = 1;

// The default socket directory is /tmp/hubapp_msg_bus; pass UnixSocketOptions to customize
auto manager = msgbus::make_unix_socket_bus_manager(config, {2});
msgbus::MsgBus::instance().init(std::move(manager));
```

The default Unix socket path is `<socket_dir>/bus_<local>_<peer>.seqpacket`; each connection carries one complete message packet.

### Usage Constraints

- `MsgBus` can be initialized only once per process. `deinit()` is idempotent but must not be called from a message callback thread.
- Register all subscriptions (including `add_sync_requester()` / `add_sync_responder()`) before calling `topics_sync()`. `add_sync_requester()` must be called before `topics_sync()`.
- `sync_request()` must not be called from `MsgHandler` / `SyncRespondHandler` callbacks. Only one synchronous request per request topic may be in flight at a time. Return codes: `0` success, `-1` invalid arguments/state, `-3` timeout, `-4` response exceeds buffer capacity.
- Async subscriber handlers run on a dedicated receive thread; direct-callback handlers run on the publisher/system thread and must not block or perform long-running work.
- Maximum payload length is `kMsgPayloadCapacity = 4096 - 3 * sizeof(uint32_t)` bytes (4084 bytes; 4096 bytes including the 12-byte internal frame header).
- Topic 0 is invalid. User topics are bounded by `kTopicUserMax`; higher ranges are reserved for local attributes, system topics, and sync request/response topics.
- `remove_subscriber()` stops the receive thread of an async subscriber, but the underlying topic subscription record remains until `deinit()`; full runtime topic unsubscription is not yet supported.

### Porting Notes

The C core depends only on heap allocation and the port-layer macros in `msgbus/inc/msgbus_port.h`:

- On `__unix__`, `__APPLE__`, and `__NuttX__`, standard `malloc/free/realloc/printf` are used.
- For other platforms, provide implementations for `MBUS_MALLOC`, `MBUS_FREE`, `MBUS_REALLOC`, `MBUS_DEBUG`, `MBUS_ERROR`, and `MBUS_ASSERT`.
- External bus I/O is injected via `channel_msg_write_handler` / `extern_msg_write_handler`; the core does not directly depend on OS queues or network APIs.

### Memory and Limitations

- After topic synchronization, each bus maintains a topic table (red-black tree by default). A red-black tree topic node consumes about 20+ bytes; for memory-constrained devices, disable `MSGBUS_USE_RBTREE` or enable `MSGBUS_ENABLE_MEMORY_OPTIMIZATION`.
- Distributed networking supports only star topology, not mesh topologies with multiple paths between two nodes.
- Blocking message-wait APIs based on OS queues/POSIX interfaces are not yet provided.
