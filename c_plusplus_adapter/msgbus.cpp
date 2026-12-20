/**
 * @file msgbus.cpp
 * @brief MsgBus 主模块：桥接 XZIDF msgbus C 核心并管理内部通道与总线管理器。
 *
 * 本文件只负责：
 * - 全局 BusState 生命周期管理
 * - C 回调桥接（channel_write_handler / external_write_handler）
 * - 系统线程 sys_worker 消费系统通道
 * - 订阅者接收线程调度
 * - 外部总线入站消息注入系统通道
 *
 * 消息编码（msgbus_msg_t 头 + payload）在内部队列与总线管理器内统一处理，
 * 本文件不感知 socket 细节。
 */

#include "msgbus.hpp"

#include "msgbus_manager.hpp"
#include "msgbus.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace msgbus {
namespace {

static_assert(detail::kMsgHeaderSize == sizeof(msgbus_msg_t), "msgbus_msg_t layout mismatch");

/** @brief 内部队列容量（包数）；满队列时丢弃新消息，不阻塞发布线程。 */
constexpr std::size_t kInternalQueueCapacity = 64;

/**
 * @brief 内部队列通道：XZIDF msgbus_channel_t 的进程内实现。
 *
 * mutex + condition_variable + 有界 deque；允许多个发布线程入队，
 * 每个通道只有一个接收线程出队。
 *
 * 容量满时丢弃新消息并返回失败，与原来的非阻塞发送语义一致；
 * 不阻塞发布线程，避免在消息回调内再次发布时自死锁。
 */
class MessageQueue
{
public:
    explicit MessageQueue(std::size_t capacity = kInternalQueueCapacity) : capacity_(capacity) {}

    ~MessageQueue() { close(); }

    MessageQueue(const MessageQueue&) = delete;
    MessageQueue& operator=(const MessageQueue&) = delete;

    int send(UserId user_id, Topic topic, const void* payload, int data_len)
    {
        if (!packet_topic_valid(topic) || !detail::payload_length_valid(data_len) ||
            (data_len > 0 && payload == nullptr))
        {
            return -1;
        }

        const std::size_t payload_bytes = static_cast<std::size_t>(data_len);
        const std::size_t total = detail::packet_total_size(static_cast<std::uint32_t>(payload_bytes));
        std::vector<std::uint8_t> buf(total);

        auto* hdr = reinterpret_cast<msgbus_msg_t*>(buf.data());
        hdr->topic = static_cast<msgbus_topic_t>(topic);
        hdr->len = static_cast<uint32_t>(payload_bytes);
        hdr->user_id = static_cast<msgbus_user_t>(user_id);
        if (payload_bytes > 0)
            std::memcpy(buf.data() + detail::kMsgHeaderSize, payload, payload_bytes);
        return push_packet(std::move(buf));
    }

    int push_raw(const void* raw_msg, const void* payload)
    {
        if (raw_msg == nullptr)
            return -1;

        const auto* hdr = reinterpret_cast<const msgbus_msg_t*>(raw_msg);
        if (!packet_topic_valid(hdr->topic) || !detail::payload_length_valid(hdr->len))
            return -1;

        const std::size_t total = detail::packet_total_size(hdr->len);
        std::vector<std::uint8_t> buf(total);
        std::memcpy(buf.data(), hdr, detail::kMsgHeaderSize);
        if (hdr->len > 0)
        {
            const void* src = (payload != nullptr)
                ? payload
                : reinterpret_cast<const std::uint8_t*>(raw_msg) + detail::kMsgHeaderSize;
            std::memcpy(buf.data() + detail::kMsgHeaderSize, src, hdr->len);
        }
        return push_packet(std::move(buf));
    }

    std::vector<std::uint8_t> recv_packet()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return closed_ || !queue_.empty(); });
        if (queue_.empty())
            return std::vector<std::uint8_t>();

        std::vector<std::uint8_t> packet = std::move(queue_.front());
        queue_.pop_front();
        return packet;
    }

    void close()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
            queue_.clear();
        }
        cv_.notify_all();
    }

private:
    int push_packet(std::vector<std::uint8_t>&& packet)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_ || queue_.size() >= capacity_)
                return -1;
            queue_.push_back(std::move(packet));
        }
        cv_.notify_one();
        return 0;
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::vector<std::uint8_t>> queue_;
    std::size_t capacity_;
    bool closed_ = false;
};

struct BusState
{
    bool inited = false;
    std::unique_ptr<BusManager> bus_manager;

    std::unique_ptr<MessageQueue> sys;
    std::thread worker;
    std::atomic<bool> stop{false};

    struct Subscriber
    {
        int handle = 0;
        bool active = true;
        std::unique_ptr<MessageQueue> channel;
        std::thread thread;
        ~Subscriber() { stop_thread(); }
        Subscriber() = default;
        Subscriber(const Subscriber&) = delete;
        Subscriber& operator=(const Subscriber&) = delete;

        void stop_thread()
        {
            if (channel != nullptr) channel->close();
            if (!thread.joinable()) return;
            if (thread.get_id() == std::this_thread::get_id()) return;
            thread.join();
        }
    };

    std::vector<std::unique_ptr<Subscriber>> subscribers;
    int next_sub_handle = 1;

    /**
     * @brief 单个同步请求主题的等待通道。
     *
     * 应答主题的订阅在首次 sync_request 时建立并缓存，保证每个应答主题只订阅一次。
     */
    struct SyncChannel
    {
        Topic request_topic = kTopicNull;
        Topic response_topic = kTopicNull;
        std::mutex mutex;
        std::condition_variable cv;
        bool in_flight = false;
        bool completed = false;
        std::vector<std::uint8_t> response;
    };

    /** @brief 同步等待通道表；按请求主题索引，SyncChannel 地址在进程内保持稳定。 */
    std::mutex sync_mutex;
    std::unordered_map<Topic, std::unique_ptr<SyncChannel>> sync_channels;

    /** @brief 系统线程 id，用于拒绝在该线程内发起同步请求，避免自阻塞。 */
    std::thread::id worker_thread_id;

    /**
     * handler 模式订阅者（msgbus_subscribe_with_handler，无线程无通道）。
     * 每个对象地址稳定（unique_ptr 持有），作为 user_data 传给 C 层。
     */
    struct HandlerSubscriber
    {
        int handle = 0;
        std::unique_ptr<MsgHandler> handler_holder;
    };
    std::vector<std::unique_ptr<HandlerSubscriber>> handler_subscribers;
    int next_handler_handle = 1;
};

/**
 * @brief C 层 handler 订阅的桥接回调。
 *
 * 从 XZIDF msgbus 的 msgbus_subscribe_with_handler 收到原始参数，
 * user_data 指向 BusState::HandlerSubscriber 对象。构造临时包转 MsgBusMsg 后调用户 handler。
 *
 * 注意：此回调在发布者线程中同步执行。msg_data 可能为 msgbus_msg_t 后接区域的裸指针，
 * 必须在函数内立即 memcpy 出来再构造 MsgBusMsg，避免 C 层函数栈帧失效。
 */
extern "C" void handler_cb(msgbus_topic_t topic, uint32_t len, void* msg_data, void* user_data)
{
    auto* sub = static_cast<BusState::HandlerSubscriber*>(user_data);
    if (sub == nullptr || sub->handler_holder == nullptr)
    {
        std::fprintf(stderr, "[MsgBus] handler_cb: null sub/handler, drop topic=%u\n",
                     (unsigned)topic);
        return;
    }

    std::fprintf(stderr, "[MsgBus] handler_cb: topic=%u len=%u\n", (unsigned)topic, (unsigned)len);

    /* 构造临时包缓冲：msgbus_msg_t 头 + payload。msg_function_handler_t 没有 user_id 概念，写 0。 */
    std::vector<std::uint8_t> buf(detail::kMsgHeaderSize + len);
    auto* hdr = reinterpret_cast<msgbus_msg_t*>(buf.data());
    hdr->topic = topic;
    hdr->len = len;
    hdr->user_id = 0;
    if (len > 0 && msg_data != nullptr)
        std::memcpy(buf.data() + detail::kMsgHeaderSize, msg_data, len);

    MsgBusMsg msg(std::move(buf));
    if (msg.valid())
        (*sub->handler_holder)(msg);
    else
        std::fprintf(stderr, "[MsgBus] handler_cb: MsgBusMsg invalid, drop topic=%u\n",
                     (unsigned)topic);
}

BusState* g_bus = nullptr;

/** @brief 业务发布接口允许的 topic 范围：非 0 且业务主题编号 <= kTopicUserMax。 */
bool publish_topic_valid(Topic topic)
{
    return topic != kTopicNull && user_topic(topic) <= kTopicUserMax;
}

bool peer_declared(const BusState* s, BusId bus_id)
{
    if (s == nullptr || s->bus_manager == nullptr) return false;
    for (BusId peer : s->bus_manager->peer_bus_ids())
        if (peer == bus_id) return true;
    return false;
}

/**
 * @brief 把外部总线收到的消息投递进系统通道。
 * 收到的字节流是 msgbus_msg_t {topic, len, user_id=src_bus_id} + payload。
 */
int enqueue_external_packet(BusState* s, BusId src_bus_id, Topic topic, const void* data, int data_len)
{
    if (s == nullptr || !s->inited || s->sys == nullptr) return -1;

    const BusId local_bus_id = (s->bus_manager != nullptr) ? s->bus_manager->local_bus_id() : 0;
    if (src_bus_id == 0 || src_bus_id == local_bus_id || !peer_declared(s, src_bus_id) ||
        !packet_topic_valid(topic) || !detail::payload_length_valid(data_len) ||
        (data_len > 0 && data == nullptr))
        return -1;

    /* 系统通道的 user_id 字段承载来源 bus id，msgbus_msg_t 头由通道 send 构造。 */
    return s->sys->send(src_bus_id, topic, data, data_len);
}

/**
 * @brief 把系统通道收到的完整包交给 XZIDF 系统消息处理器。
 *
 * 收到的包字节布局：msgbus_msg_t {topic, len, user_id} + payload（如果 len > 0）。
 * 直接 reinterpret_cast 头部，payload 指针 = header 后接区域。
 */
void handle_system_packet(const std::vector<std::uint8_t>& packet)
{
    if (packet.size() < detail::kMsgHeaderSize) return;

    const auto* hdr = reinterpret_cast<const msgbus_msg_t*>(packet.data());
    if (!packet_topic_valid(hdr->topic) || !detail::payload_length_valid(hdr->len)) return;
    if (packet.size() != detail::packet_total_size(hdr->len)) return;

    /* 构造可写的临时 msgbus_msg_t 头（XZIDF 内部可能修改 topic 字段）。 */
    msgbus_msg_t msg;
    std::memcpy(&msg, hdr, detail::kMsgHeaderSize);
    void* payload_ptr = (hdr->len > 0)
        ? const_cast<void*>(reinterpret_cast<const void*>(packet.data() + detail::kMsgHeaderSize))
        : nullptr;
    ::msgbus_system_msg_handler(&msg, payload_ptr);
}

void sys_worker(BusState* s)
{
    while (!s->stop.load(std::memory_order_relaxed))
    {
        std::vector<std::uint8_t> packet = s->sys->recv_packet();
        if (packet.empty())
        {
            if (s->stop.load(std::memory_order_relaxed)) break;
            continue;
        }
        handle_system_packet(packet);
    }
}

/**
 * @brief XZIDF C 核心 → 某个本地内部通道的桥接回调。
 * channel 指向 MessageQueue 裸指针，push_raw 直接拼 msgbus_msg_t + payload 发送。
 */
int channel_write_handler(msgbus_channel_t channel, const msgbus_msg_t* msg, const void* msg_data)
{
    auto* bus_channel = static_cast<MessageQueue*>(channel);
    return (bus_channel != nullptr) ? bus_channel->push_raw(msg, msg_data) : -1;
}

/**
 * @brief XZIDF C 核心 → 外部总线的桥接回调。
 * 从 msgbus_msg_t 头取出 topic/len，user_id 会由总线管理器替换为本地 bus id。
 */
int external_write_handler(msgbus_bus_id_t bus_id, const msgbus_msg_t* msg, void* msg_data)
{
    BusState* s = g_bus;
    if (s == nullptr || s->bus_manager == nullptr || msg == nullptr ||
        !packet_topic_valid(msg->topic) || !detail::payload_length_valid(msg->len))
        return -1;

    const void* data = nullptr;
    if (msg->len > 0)
    {
        data = (msg_data != nullptr)
            ? msg_data
            : reinterpret_cast<const std::uint8_t*>(msg) + detail::kMsgHeaderSize;
    }
    return s->bus_manager->send_to_peer(
        static_cast<BusId>(bus_id),
        static_cast<Topic>(msg->topic),
        data,
        msg->len);
}

void stop_state(BusState* s)
{
    if (s == nullptr) return;
    s->stop.store(true, std::memory_order_relaxed);
    if (s->bus_manager != nullptr) s->bus_manager->stop();
    if (s->sys != nullptr) s->sys->close();
    for (auto& sub : s->subscribers)
        if (sub != nullptr) sub->stop_thread();
    if (s->worker.joinable()) s->worker.join();
}

int bus_init(std::unique_ptr<BusManager> bus_manager)
{
    if (g_bus != nullptr)
    {
        std::fprintf(stderr, "[MsgBus] init REJECTED: already initialized\n");
        return -1;
    }

    if (bus_manager != nullptr && !detail::bus_id_valid(bus_manager->local_bus_id()))
    {
        std::fprintf(stderr,
            "[MsgBus] init REJECTED: invalid local_bus_id=%u\n",
            (unsigned)bus_manager->local_bus_id());
        return -1;
    }

    std::unique_ptr<BusState> s(new BusState());
    s->bus_manager = std::move(bus_manager);
    s->sys.reset(new MessageQueue());

    if (s->bus_manager != nullptr && s->bus_manager->open() != 0)
        return -1;

    const BusId local_bus_id = (s->bus_manager != nullptr) ? s->bus_manager->local_bus_id() : 0;
    const bool selfness = (s->bus_manager != nullptr) ? s->bus_manager->selfness() : false;
    const std::size_t peer_count = (s->bus_manager != nullptr) ? s->bus_manager->peer_bus_ids().size() : 0;
    std::fprintf(stderr,
        "[MsgBus] init local_bus_id=%u selfness=%d peers_size=%zu\n",
        (unsigned)local_bus_id, selfness ? 1 : 0, peer_count);

    msgbus_config_t cfg;
    std::memset(&cfg, 0, sizeof(cfg));
    cfg.local_bus_id = static_cast<std::uint16_t>(local_bus_id);
    cfg.is_selfness = selfness ? 1 : 0;
    cfg.system_channel = static_cast<msgbus_channel_t>(s->sys.get());
    cfg.channel_msg_write_handler = &channel_write_handler;
    cfg.extern_msg_write_handler = &external_write_handler;
    if (s->bus_manager != nullptr)
        for (BusId id : s->bus_manager->peer_bus_ids())
            bitmap_set(&cfg.ext_bus_map, id);

    g_bus = s.get();
    if (::msgbus_init(&cfg) != 0)
    {
        g_bus = nullptr;
        return -1;
    }
    s->inited = true;

    try
    {
        s->worker = std::thread(sys_worker, s.get());
        s->worker_thread_id = s->worker.get_id();
        if (s->bus_manager != nullptr)
        {
            BusState* state = s.get();
            if (s->bus_manager->start([state](BusId src_bus_id, Topic topic, const void* payload, int data_len) -> int {
                    return enqueue_external_packet(state, src_bus_id, topic, payload, data_len);
                }) != 0)
            {
                stop_state(s.get());
                g_bus = nullptr;
                return -1;
            }
        }
    } catch (const std::system_error&)
    {
        stop_state(s.get());
        g_bus = nullptr;
        return -1;
    }

    g_bus = s.release();
    return 0;
}

} // namespace

/* =========================================================================
 * MsgBusMsg — 一条被接收线程构造的完整消息
 * =======================================================================*/

MsgBusMsg::MsgBusMsg(std::vector<std::uint8_t>&& packet) : packet_(std::move(packet))
{
    if (packet_.size() < detail::kMsgHeaderSize)
    {
        packet_.clear();
        return;
    }
    const auto* hdr = reinterpret_cast<const msgbus_msg_t*>(packet_.data());
    if (!packet_topic_valid(hdr->topic) || !detail::payload_length_valid(hdr->len) ||
        packet_.size() != detail::packet_total_size(hdr->len))
    {
        packet_.clear();
        return;
    }
    valid_ = true;
    topic_ = static_cast<Topic>(hdr->topic);
    user_id_ = static_cast<UserId>(hdr->user_id);
    payload_len_ = hdr->len;
}

const void* MsgBusMsg::payload() const
{
    if (!valid_ || payload_len_ == 0 || packet_.size() < detail::kMsgHeaderSize)
        return nullptr;
    return packet_.data() + detail::kMsgHeaderSize;
}

/* =========================================================================
 * MsgBus 单例
 * =======================================================================*/

MsgBus& MsgBus::instance()
{
    static MsgBus instance;
    return instance;
}

MsgBus::~MsgBus() { deinit(); }

int MsgBus::init(std::unique_ptr<BusManager> bus_manager)
{
    return bus_init(std::move(bus_manager));
}

void MsgBus::deinit()
{
    BusState* s = g_bus;
    if (s == nullptr) return;
    g_bus = nullptr;
    stop_state(s);
    delete s;
}

bool MsgBus::inited() const
{
    return g_bus != nullptr && g_bus->inited;
}

int MsgBus::add_subscriber(UserId user_id, const Topic* topic_list, int topic_num, MsgHandler handler)
{
    BusState* s = g_bus;
    if (s == nullptr || !s->inited || !handler || topic_list == nullptr || topic_num <= 0)
        return -1;

    auto sub = std::make_unique<BusState::Subscriber>();
    sub->handle = s->next_sub_handle++;
    sub->channel.reset(new MessageQueue());

    s->subscribers.push_back(std::move(sub));
    BusState::Subscriber* sub_ptr = s->subscribers.back().get();

    try
    {
        sub_ptr->thread = std::thread([sub_ptr, handler] {
            for (;;)
            {
                MsgBusMsg msg(sub_ptr->channel->recv_packet());
                if (!msg.valid()) break;
                handler(msg);
            }
        });
    } catch (const std::system_error&)
    {
        sub_ptr->stop_thread();
        s->subscribers.pop_back();
        return -1;
    }

    if (::msgbus_subscribe(static_cast<msgbus_channel_t>(sub_ptr->channel.get()), user_id,
                           reinterpret_cast<const msgbus_topic_t*>(topic_list), topic_num) != 0)
    {
        sub_ptr->stop_thread();
        s->subscribers.pop_back();
        return -1;
    }
    return sub_ptr->handle;
}

int MsgBus::add_subscriber(const Topic* topic_list, int topic_num, MsgHandler handler)
{
    BusState* s = g_bus;
    if (s == nullptr || !s->inited || !handler || topic_list == nullptr || topic_num <= 0)
        return -1;

    auto sub = std::make_unique<BusState::HandlerSubscriber>();
    sub->handle = s->next_handler_handle++;
    sub->handler_holder = std::make_unique<MsgHandler>(std::move(handler));

    /* user_data = sub.get()，保证地址稳定（unique_ptr 持有，vector 扩容不会 change）。 */
    if (::msgbus_subscribe_with_handler(
            reinterpret_cast<const msgbus_topic_t*>(topic_list),
            topic_num,
            &handler_cb,
            sub.get()) != 0)
    {
        return -1;
    }

    s->handler_subscribers.push_back(std::move(sub));
    return s->handler_subscribers.back()->handle;
}

void MsgBus::remove_subscriber(int sub_handle)
{
    BusState* s = g_bus;
    if (s == nullptr || sub_handle <= 0) return;
    for (auto& sub : s->subscribers)
    {
        if (sub == nullptr || sub->handle != sub_handle || !sub->active) continue;
        sub->active = false;
        sub->stop_thread();
        return;
    }
}

int MsgBus::publish(Topic topic, const void* data, int data_len)
{
    if (!inited() || !publish_topic_valid(topic) || !detail::payload_length_valid(data_len) ||
        (data_len > 0 && data == nullptr))
    {
        std::fprintf(stderr,
            "[MsgBus] publish REJECTED topic=%u len=%d inited=%d\n",
            (unsigned)topic, data_len, inited() ? 1 : 0);
        return -1;
    }
    int rc = ::msgbus_publish(topic, data, data_len);
    if (rc != 0)
        std::fprintf(stderr, "[MsgBus] publish FAILED topic=%u len=%d rc=%d\n",
                     (unsigned)topic, data_len, rc);
    return rc;
}

int MsgBus::add_sync_responder(Topic request_topic, SyncRespondHandler handler)
{
    if (!handler || !is_sync_request_topic(request_topic) ||
        !publish_topic_valid(request_topic))
    {
        return -1;
    }

    const Topic response_topic = sync_response_topic(request_topic);
    if (!publish_topic_valid(response_topic))
        return -1;

    /* 应答主题由请求主题计算；收到请求后总是发布一条应答（允许空 payload 作为确认）。 */
    return add_subscriber(&request_topic, 1,
        [this, response_topic, handler = std::move(handler)](const MsgBusMsg& msg) {
            std::vector<std::uint8_t> out = handler(msg.payload(), msg.payload_len());
            const int rc = publish(response_topic,
                                   out.empty() ? nullptr : out.data(),
                                   static_cast<int>(out.size()));
            if (rc != 0)
            {
                std::fprintf(stderr,
                    "[MsgBus] sync respond publish FAILED topic=%u len=%zu\n",
                    (unsigned)response_topic, out.size());
            }
        });
}

int MsgBus::add_sync_requester(Topic request_topic)
{
    BusState* s = g_bus;
    if (s == nullptr || !s->inited) return -1;
    if (!is_sync_request_topic(request_topic) || !publish_topic_valid(request_topic))
        return -1;

    const Topic response_topic = sync_response_topic(request_topic);
    if (!publish_topic_valid(response_topic)) return -1;

    std::lock_guard<std::mutex> lock(s->sync_mutex);
    if (s->sync_channels.find(request_topic) != s->sync_channels.end())
        return 0;

    auto owned = std::make_unique<BusState::SyncChannel>();
    owned->request_topic = request_topic;
    owned->response_topic = response_topic;
    BusState::SyncChannel* raw = owned.get();

    /* 预先订阅同步应答主题；订阅必须发生在 topics_sync() 之前才能参与外部主题同步。 */
    const Topic sub_topic = response_topic;
    const int handle = add_subscriber(&sub_topic, 1, [raw](const MsgBusMsg& msg) {
        std::lock_guard<std::mutex> guard(raw->mutex);
        if (!raw->in_flight || raw->completed) return;
        if (msg.payload_len() > 0 && msg.payload() != nullptr)
        {
            const auto* data = static_cast<const std::uint8_t*>(msg.payload());
            raw->response.assign(data, data + msg.payload_len());
        }
        else
        {
            raw->response.clear();
        }
        raw->completed = true;
        raw->cv.notify_one();
    });
    if (handle <= 0) return -1;

    s->sync_channels.emplace(request_topic, std::move(owned));
    return 0;
}

int MsgBus::sync_request(Topic request_topic, const void* request, int request_len,
                         void* response, int response_capacity, int* response_len,
                         int timeout_ms)
{
    BusState* s = g_bus;
    if (s == nullptr || !s->inited) return -1;
    if (!is_sync_request_topic(request_topic) || !publish_topic_valid(request_topic))
        return -1;

    const Topic response_topic = sync_response_topic(request_topic);
    if (!publish_topic_valid(response_topic)) return -1;
    if (!detail::payload_length_valid(request_len) ||
        (request_len > 0 && request == nullptr))
        return -1;
    if (response_capacity < 0 || (response_capacity > 0 && response == nullptr))
        return -1;
    if (timeout_ms < 0) return -1;

    /* 系统线程内不能同步等待：应答也由系统线程分发，会造成自阻塞。 */
    if (std::this_thread::get_id() == s->worker_thread_id) return -1;

    /* 发布前检查请求主题是否有订阅者（sync_responder）；无人监听直接失败，避免白等超时。 */
    if (::msgbus_topic_is_subscribed(request_topic) == 0)
    {
        std::fprintf(stderr,
            "[MsgBus] sync_request REJECTED: request topic not subscribed req_topic=%u\n",
            (unsigned)request_topic);
        return -1;
    }

    /* 应答主题订阅只能由 add_sync_requester() 在 topics_sync() 之前完成，这里不再创建订阅。 */
    BusState::SyncChannel* channel = nullptr;
    {
        std::lock_guard<std::mutex> lock(s->sync_mutex);
        auto it = s->sync_channels.find(request_topic);
        if (it == s->sync_channels.end())
        {
            std::fprintf(stderr,
                "[MsgBus] sync_request REJECTED: requester not registered req_topic=%u\n",
                (unsigned)request_topic);
            return -1;
        }
        channel = it->second.get();
    }

    {
        std::lock_guard<std::mutex> lock(channel->mutex);
        if (channel->in_flight) return -1;
        channel->in_flight = true;
        channel->completed = false;
        channel->response.clear();
    }

    if (publish(request_topic, request, request_len) != 0)
    {
        std::lock_guard<std::mutex> lock(channel->mutex);
        channel->in_flight = false;
        return -1;
    }

    std::unique_lock<std::mutex> lock(channel->mutex);
    if (!channel->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                              [channel] { return channel->completed; }))
    {
        channel->in_flight = false;
        return -3;
    }

    int result = 0;
    const int actual = static_cast<int>(channel->response.size());
    if (actual > response_capacity)
    {
        result = -4;
    }
    else if (actual > 0)
    {
        std::memcpy(response, channel->response.data(), static_cast<std::size_t>(actual));
    }
    if (response_len != nullptr) *response_len = actual;
    channel->in_flight = false;
    channel->completed = false;
    channel->response.clear();
    return result;
}

int MsgBus::topics_sync()
{
    return inited() ? ::msgbus_sync() : -1;
}

} // namespace msgbus
