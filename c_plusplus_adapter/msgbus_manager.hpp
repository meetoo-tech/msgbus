#pragma once

/**
 * @file msgbus_manager.hpp
 * @brief 外部总线管理：总线配置、传输通道接口与多外部总线管理。
 *
 * 职责：
 * - BusManager 是具体类，负责管理本进程的全部外部总线。
 * - 每个外部总线 ID 对应一条外部总线和一条双向 TransportChannel。
 * - TransportChannel 抽象不同传输方式：进程间通信、网络 socket、BLE、UART 等。
 *
 * 模块边界：
 * - 本文件不包含任何具体传输实现。
 * - 默认的进程间 Unix socket 通道见 msgbus_unix_socket_transport.hpp。
 */

#include "msgbus.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace msgbus
{

    /**
     * @brief 进程级总线配置，与具体传输方式无关。
     *
     * 用途分类：运行时启动配置，由业务侧构造并交给 BusManager。
     * 数据边界：只包含进程身份和核心行为开关；peer 列表由各外部总线通道声明。
     */
    struct BusConfig
    {
        /**
         * 字段语义：本进程 bus id，作为本地服务在跨进程总线中的稳定身份。
         * 数据约束：0 无效；合法范围为 1..kBusIdMax。
         */
        BusId local_bus_id = 0;

        /**
         * 字段语义：是否启用 XZIDF selfness 模式。
         * 后续影响：true 时发布不依赖外部主题同步结果，由底层核心强制发送到已声明 peer。
         * 默认值：false，表示按底层主题同步关系进行外部派发。
         */
        bool selfness = false;
    };

    /**
     * @brief 外部总线入站消息处理回调。
     *
     * 输入语义：src_bus_id 为来源总线号；payload 仅在回调期间有效。
     * 返回值：0 表示已接收，非 0 表示接收失败。
     */
    using ExternalReceiveHandler =
        std::function<int(BusId src_bus_id, Topic topic, const void* payload, int data_len)>;

    /**
     * @brief 单条外部总线通道的入站消息回调。
     *
     * 来源总线号由通道自身确定，无需在回调参数中重复传递。
     */
    using ChannelReceiveHandler =
        std::function<int(Topic topic, const void* payload, int data_len)>;

    /**
     * @brief 一条外部总线的双向传输通道。
     *
     * 生命周期：由 BusManager 持有；MsgBus 统一调用 open/start/stop。
     * 身份：peer_bus_id() 在构造后保持不变，BusManager 以它作为外部总线 ID。
     */
    class TransportChannel
    {
    public:
        virtual ~TransportChannel() = default;

        /** @brief 本通道对端的外部总线号。 */
        virtual BusId peer_bus_id() const = 0;

        /**
         * @brief 打开双向端点；不启动接收线程。
         * @param local_bus_id 本进程总线号，由 BusManager 注入。
         * @return 0 成功，-1 配置非法或资源创建失败。
         */
        virtual int open(BusId local_bus_id) = 0;

        /** @brief 启动接收；收到消息时回调 handler。 */
        virtual int start(ChannelReceiveHandler handler) = 0;

        /** @brief 停止接收并释放端点；幂等，可在 open() 前调用。 */
        virtual void stop() = 0;

        /** @brief 通过本通道向对端发送一条消息。 */
        virtual int send(Topic topic, const void* data, std::uint32_t data_len) = 0;
    };

    /**
     * @brief 外部总线管理器（具体类）。
     *
     * 每个外部总线 ID 对应一个 TransportChannel；open() 校验 ID 合法性与唯一性。
     * 未添加任何外部总线时等价于仅进程内消息总线。
     *
     * 生命周期：由 MsgBus::init() 接管；init() 返回后调用方不得再使用该对象。
     */
    class BusManager
    {
    public:
        explicit BusManager(BusConfig config);

        BusManager(const BusManager&) = delete;
        BusManager& operator=(const BusManager&) = delete;

        /** @brief 本进程总线号；0 表示未配置。 */
        BusId local_bus_id() const { return config_.local_bus_id; }

        /** @brief 所有外部总线的 ID 列表。 */
        const std::vector<BusId>& peer_bus_ids() const { return peer_bus_ids_; }

        /** @brief 是否启用 XZIDF selfness 模式。 */
        bool selfness() const { return config_.selfness; }

        /** @brief 追加一条外部总线通道；只能在 MsgBus::init() 之前调用。 */
        void add_external_bus(std::unique_ptr<TransportChannel> channel);

        /** @brief 打开全部外部总线通道，不启动接收线程。 */
        int open();

        /** @brief 启动全部外部总线通道的接收。 */
        int start(ExternalReceiveHandler handler);

        /** @brief 停止全部外部总线通道并释放端点。幂等。 */
        void stop();

        /** @brief 通过目标外部总线对应的通道发送一条消息。 */
        int send_to_peer(BusId dst_bus_id, Topic topic, const void* data, std::uint32_t data_len);

    private:
        BusConfig config_;
        std::vector<BusId> peer_bus_ids_;
        std::vector<std::unique_ptr<TransportChannel>> channels_;
    };

} // namespace msgbus
