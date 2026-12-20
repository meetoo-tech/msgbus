/**
 * @file msgbus_manager.cpp
 * @brief 外部总线管理器实现。
 */

#include "msgbus_manager.hpp"

#include <utility>

namespace msgbus
{

    BusManager::BusManager(BusConfig config) : config_(std::move(config)) {}

    void BusManager::add_external_bus(std::unique_ptr<TransportChannel> channel)
    {
        if (!channel)
            return;

        peer_bus_ids_.push_back(channel->peer_bus_id());
        channels_.push_back(std::move(channel));
    }

    int BusManager::open()
    {
        if (!detail::bus_id_valid(config_.local_bus_id))
            return -1;

        /* 每个外部总线 ID 只能对应一条通道，且不能是本地总线号。 */
        std::vector<BusId> seen;
        for (const auto& channel : channels_)
        {
            const BusId peer = channel->peer_bus_id();
            if (!detail::bus_id_valid(peer) || peer == config_.local_bus_id)
                return -1;
            for (BusId id : seen)
            {
                if (id == peer)
                    return -1;
            }
            seen.push_back(peer);
        }

        for (auto& channel : channels_)
        {
            if (channel->open(config_.local_bus_id) != 0)
            {
                stop();
                return -1;
            }
        }
        return 0;
    }

    int BusManager::start(ExternalReceiveHandler handler)
    {
        if (!handler && !channels_.empty())
            return -1;

        for (auto& channel : channels_)
        {
            const BusId peer = channel->peer_bus_id();
            if (channel->start([handler, peer](Topic topic, const void* data, int data_len) {
                    return handler(peer, topic, data, data_len);
                }) != 0)
            {
                stop();
                return -1;
            }
        }
        return 0;
    }

    void BusManager::stop()
    {
        for (auto& channel : channels_)
            channel->stop();
    }

    int BusManager::send_to_peer(BusId dst_bus_id, Topic topic, const void* data, std::uint32_t data_len)
    {
        for (auto& channel : channels_)
        {
            if (channel->peer_bus_id() == dst_bus_id)
                return channel->send(topic, data, data_len);
        }
        return -1;
    }

} // namespace msgbus
