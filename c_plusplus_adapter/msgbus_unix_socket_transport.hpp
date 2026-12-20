#pragma once

/**
 * @file msgbus_unix_socket_transport.hpp
 * @brief 默认外部总线通道：Unix domain SOCK_SEQPACKET，每个 peer 一条独立双向通道。
 *
 * 职责：
 * - UnixSocketOptions 承载 Unix socket 传输相关配置。
 * - UnixSocketChannel 实现 TransportChannel：为单个 peer 建立独立监听路径并收发单包消息。
 * - make_unix_socket_bus_manager() 按 peer 列表创建默认外部总线管理器。
 *
 * 模块边界：
 * - 本文件只实现本机进程间 Unix socket 传输。
 * - 网络 socket、BLE、UART 等应新增独立的 TransportChannel 实现。
 */

#include "msgbus_manager.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace msgbus
{

    /**
     * @brief Unix socket 传输配置。
     *
     * 用途分类：只描述进程间 Unix socket 端点的传输参数。
     */
    struct UnixSocketOptions
    {
        /**
         * 字段语义：外部总线 Unix domain socket 文件所在目录。
         * 是否可为空：可为空；空字符串表示使用实现内默认目录。
         */
        std::string socket_dir;

        /**
         * 字段语义：外部总线监听 backlog。
         * 数据约束：必须大于 0。
         * 默认值：8，覆盖普通本机短连接场景。
         */
        int listen_backlog = 8;
    };

    /**
     * @brief 单个 peer 的 Unix domain socket 双向通道。
     *
     * 端点约定：本端监听 `<dir>/bus_<local>_<peer>.seqpacket`，
     * 向 peer 发送时连接 `<dir>/bus_<peer>_<local>.seqpacket`。
     * 线程模型：start() 创建 accept 线程；每次连接接收一条 seqpacket 后关闭。
     */
    class UnixSocketChannel final : public TransportChannel
    {
    public:
        explicit UnixSocketChannel(BusId peer_bus_id, UnixSocketOptions options = {});
        ~UnixSocketChannel() override;

        UnixSocketChannel(const UnixSocketChannel&) = delete;
        UnixSocketChannel& operator=(const UnixSocketChannel&) = delete;

        BusId peer_bus_id() const override { return peer_bus_id_; }

        int open(BusId local_bus_id) override;
        int start(ChannelReceiveHandler handler) override;
        void stop() override;
        int send(Topic topic, const void* data, std::uint32_t data_len) override;

    private:
        /** @brief 配置是否满足 Unix socket 端点要求。 */
        bool config_valid() const;

        void accept_loop(int listen_fd);
        void receive_one_packet(int fd);

        BusId peer_bus_id_ = 0;
        BusId local_bus_id_ = 0;
        UnixSocketOptions options_;
        ChannelReceiveHandler receive_handler_;
        std::thread accept_thread_;
        std::atomic<bool> running_{false};
        std::atomic<int> listen_fd_{-1};
        std::string local_socket_path_;
    };

    /**
     * @brief 创建默认外部总线管理器：每个 peer 一条 Unix socket 通道。
     * @param config 进程级配置。
     * @param peer_bus_ids 外部总线 ID 列表；重复项会被忽略。
     * @param options Unix socket 传输参数。
     */
    std::unique_ptr<BusManager> make_unix_socket_bus_manager(
        BusConfig config, std::vector<BusId> peer_bus_ids, UnixSocketOptions options = {});

} // namespace msgbus
