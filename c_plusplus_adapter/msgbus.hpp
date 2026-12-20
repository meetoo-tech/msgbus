#pragma once

/**
 * @file msgbus.hpp
 * @brief 消息总线主模块：封装 XZIDF C 核心，向业务提供 C++ 接口。
 *
 * 职责：
 * - 提供初始化、订阅、发布、同步和停止接口。
 * - 统一主题、用户、总线号和单条 payload 容量约束。
 * - 隐藏 XZIDF C 接口、内部通道、socket 和消息包编码细节。
 *
 * 模块边界：
 * - 内部通道（进程内队列）是本模块的私有实现，直接使用 XZIDF 的 msgbus_channel_t 语义，
 *   不对业务暴露抽象接口。
 * - 外部总线由 msgbus_manager.hpp 的 BusManager 管理，每个外部总线 ID 对应一条双向传输通道。
 * - 业务主题由 msgbus_topic.hpp 汇总，消息总线本身不依赖该文件。
 * - 业务侧只需使用 MsgBus / MsgBusMsg；detail 命名空间仅供组件内部实现使用。
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace msgbus
{

    /**
     * @brief 主题编号。
     *
     * 数据约束：0 表示无效主题；业务主题从 1 开始，高位可能携带一次发布的属性位。
     * 用途分类：业务路由字段，订阅和发布必须使用同一主题编号才能匹配。
     */
    using Topic = std::uint32_t;

    /**
     * @brief 订阅者编号。
     *
     * 数据语义：由订阅方传入，收到消息时原样写入 MsgBusMsg::user_id()，用于区分同一通道上的业务消费者。
     * 零值语义：0 仅作为无效消息或未填充时的默认值，业务订阅应使用明确的非零编号。
     */
    using UserId = std::uint32_t;

    /**
     * @brief 进程级总线编号。
     *
     * 身份分类：稳定运行时身份字段，标识一个 HubApp 服务进程在消息总线中的地址。
     * 数据约束：0 表示无效总线；合法范围由 kBusIdMax 约束，具体由总线管理器解释。
     */
    using BusId = std::uint32_t;

    /** @brief 无效主题值。 */
    constexpr Topic kTopicNull = 0u;

    /** @brief 用户可分配主题上限；更高区间保留给系统主题和属性位。 */
    constexpr Topic kTopicUserMax = static_cast<Topic>(0xFFFFFFu - 0x100u);

    /** @brief 主题有效位掩码，低 24 位为业务主题，高位保留属性位。 */
    constexpr Topic kTopicMax = 0xFFFFFFu;

    /** @brief 去掉高位属性位后返回低 24 位业务主题编号。 */
    constexpr Topic user_topic(Topic topic) { return topic & kTopicMax; }

    /** @brief topic 是否为非 0 有效值（内部包允许系统主题）。 */
    constexpr bool packet_topic_valid(Topic topic) { return topic != kTopicNull; }

    /** @brief 总线同步完成通知主题。 */
    constexpr Topic kTopicSyncOver = kTopicUserMax + 1;

    /** @brief 总线重新同步通知主题。 */
    constexpr Topic kTopicResync = kTopicUserMax + 2;

    /** @brief 进程总线号的合法上限；0 保留为无效值。 */
    constexpr BusId kBusIdMax = 32;

    /**
     * @brief 同步请求主题区间起始编号。
     *
     * 约定：同步请求主题 = kSyncRequestTopicStart + request_id；
     *       对应同步应答主题 = kSyncResponseTopicStart + request_id。
     */
    constexpr Topic kSyncRequestTopicStart = 0x100000u;

    /** @brief 同步应答主题区间起始编号。 */
    constexpr Topic kSyncResponseTopicStart = 0x800000u;

    /**
     * @brief 判断主题是否落在同步请求区间。
     * @param topic 待判断主题。
     * @return true 表示该主题可作为同步请求主题。
     */
    constexpr bool is_sync_request_topic(Topic topic)
    {
        return topic >= kSyncRequestTopicStart && topic < kSyncResponseTopicStart;
    }

    /**
     * @brief 由同步请求主题计算对应的同步应答主题。
     *
     * 约定：应答主题 = 请求主题 + (kSyncResponseTopicStart - kSyncRequestTopicStart)。
     * @param request_topic 同步请求主题；调用方应保证 is_sync_request_topic() 为 true。
     * @return 对应的同步应答主题编号。
     */
    constexpr Topic sync_response_topic(Topic request_topic)
    {
        return request_topic + (kSyncResponseTopicStart - kSyncRequestTopicStart);
    }

    /** @brief 本地主题属性位；带该属性的发布只在本进程内投递。 */
    constexpr Topic kTopicAttrLocal = static_cast<Topic>(0x80u << 24);

    /** @brief 单条消息 payload 最大长度。 */
    constexpr std::size_t kMsgPayloadCapacity = 4096 - 3 * sizeof(std::uint32_t);

    /**
     * @brief 给主题附加本地属性位。
     * @param topic 原始主题；调用方负责保证不是 0。
     * @return 带本地属性位的主题值。
     */
    constexpr Topic make_topic_local(Topic topic)
    {
        return topic | kTopicAttrLocal;
    }

    /**
     * @brief 组件内部实现细节：包帧格式与基础校验。
     *
     * 包帧格式供内部队列和总线管理器共用；socket/fd 相关实现由总线管理模块私有持有，
     * 业务代码不应依赖本命名空间。
     */
    namespace detail
    {

        /** @brief 内部传输包头长度；与 XZIDF msgbus_msg_t 布局一致（3 个 uint32）。 */
        constexpr std::size_t kMsgHeaderSize = 3 * sizeof(std::uint32_t);

        /** @brief payload 长度是否落在单包容量内。 */
        inline bool payload_length_valid(std::uint32_t payload_len) { return payload_len <= kMsgPayloadCapacity; }

        /** @brief 带符号 payload 长度校验：非负且不超容量。 */
        inline bool payload_length_valid(int payload_len)
        {
            return payload_len >= 0 && payload_length_valid(static_cast<std::uint32_t>(payload_len));
        }

        /** @brief 给定 payload 长度，计算整包总字节数。 */
        inline std::size_t packet_total_size(std::uint32_t payload_len) { return kMsgHeaderSize + payload_len; }

        /** @brief 总线号是否在合法范围 1..kBusIdMax。 */
        constexpr bool bus_id_valid(BusId bus_id) { return bus_id > 0 && bus_id <= kBusIdMax; }

    } // namespace detail

    /** @brief 总线管理器抽象；定义在 msgbus_manager.hpp。 */
    class BusManager;

    /**
     * @brief 订阅者收到的一条消息。
     *
     * 消息对象拥有底层 payload 缓冲，移动后所有权转移。payload 指针只在本对象生命周期内有效，
     * handler 需要异步保存时必须自行拷贝。
     */
    class MsgBusMsg
    {
    public:
        /** @brief 构造空消息；valid() 为 false，用作接收失败或关闭后的哨兵值。 */
        MsgBusMsg() = default;

        /** @brief 释放消息拥有的内部包缓冲；不会通知总线或触发回调。 */
        ~MsgBusMsg() = default;

        /** @brief 禁止拷贝，避免 payload 指针生命周期被误判为共享所有权。 */
        MsgBusMsg(const MsgBusMsg &) = delete;

        /** @brief 禁止拷贝赋值，消息所有权只能移动。 */
        MsgBusMsg &operator=(const MsgBusMsg &) = delete;

        /** @brief 移动构造，转移内部包缓冲所有权。 */
        MsgBusMsg(MsgBusMsg &&) noexcept = default;

        /** @brief 移动赋值，转移内部包缓冲所有权。 */
        MsgBusMsg &operator=(MsgBusMsg &&) noexcept = default;

        /**
         * @brief 判断消息是否包含合法 topic 和 payload。
         * @return true 表示内部包已通过格式校验，可读取 topic/user/payload；false 表示接收失败或通道已关闭。
         */
        bool valid() const { return valid_; }

        /**
         * @brief 返回消息主题。
         * @return 有效消息返回原始 topic；无效消息返回 kTopicNull。
         */
        Topic topic() const { return valid_ ? topic_ : kTopicNull; }

        /**
         * @brief 返回订阅者用户编号。
         * @return 有效消息返回订阅时登记的 user id；无效消息返回 0。
         */
        UserId user_id() const { return valid_ ? user_id_ : 0u; }

        /**
         * @brief 返回 payload 长度。
         * @return 有效消息返回 payload 字节数；无效消息或空 payload 返回 0。
         */
        std::uint32_t payload_len() const { return valid_ ? payload_len_ : 0u; }

        /**
         * @brief 返回 payload 首地址。
         * @return 非拥有指针；无 payload 或无效消息返回 nullptr。
         *
         * 生命周期：指针只在当前 MsgBusMsg 对象生命周期内有效；异步保存必须由业务层自行复制。
         */
        const void *payload() const;

        /**
         * @brief 从完整 msgbus_msg_t + payload 字节序列构造消息。
         * @param packet 完整的 [msgbus_msg_t 头][payload...] 字节缓冲；构造后由 MsgBusMsg 独占保存。
         *
         * 输入约束：总长必须精确等于 sizeof(msgbus_msg_t) + header->len。
         * 失败策略：头字段非法或长度不匹配时清空缓冲并保持 valid_ 为 false。
         *
         * 说明：仅供组件内部接收路径构造；业务不应自行编码调用。
         */
        explicit MsgBusMsg(std::vector<std::uint8_t> &&packet);

    private:
        /** 运行时状态字段；true 表示 packet_ 已通过解析，getter 可返回业务字段。 */
        bool valid_ = false;

        /** 消息主题缓存；仅在 valid_ 为 true 时有效，0 表示未解析或无效消息。 */
        Topic topic_ = kTopicNull;

        /** 订阅用户编号缓存；仅在 valid_ 为 true 时有效，0 表示未解析或无效消息。 */
        UserId user_id_ = 0;

        /** payload 长度缓存，单位字节；0 表示空 payload 或无效消息。 */
        std::uint32_t payload_len_ = 0;

        /** 完整内部包缓冲；拥有 payload 的实际存储，保证 payload() 指针生命周期。 */
        std::vector<std::uint8_t> packet_;
    };

    /**
     * @brief 订阅消息处理回调。
     *
     * 线程模型：由 MsgBus 为订阅者创建的接收线程调用，不在发布方线程中执行。
     * 副作用边界：handler 由业务层提供；MsgBus 只负责调用，不捕获业务异常或复制业务状态。
     */
    using MsgHandler = std::function<void(const MsgBusMsg &msg)>;

    /**
     * @brief 同步应答处理回调。
     *
     * 输入语义：request 为请求 payload 首地址，request_len 为字节数；空请求时 request 可能为 nullptr。
     * 输出语义：返回应答 payload，空 vector 表示发布空应答（仅确认收到请求）。
     * 线程模型：由 MsgBus 的系统线程在发布者调用栈中执行，业务侧应避免阻塞和长耗时操作。
     */
    using SyncRespondHandler =
        std::function<std::vector<std::uint8_t>(const void *request, std::uint32_t request_len)>;

    /**
     * @brief 进程内消息总线单例。
     *
     * 一个进程只允许一个有效实例。所有订阅、发布、同步和外部入站消息先进入系统通道，
     * 再由系统线程串行交给 XZIDF 消息总线核心处理。
     *
     * 状态不变性：初始化成功后配置不再改变；如需更换配置，必须 deinit() 后重新 init()。
     */
    class MsgBus
    {
    public:
        /**
         * @brief 取得进程内消息总线单例。
         * @return 进程内唯一 MsgBus 对象引用；对象生命周期持续到进程退出。
         */
        static MsgBus &instance();

        /** @brief 禁止拷贝，确保底层 C 回调上下文只对应一个单例状态。 */
        MsgBus(const MsgBus &) = delete;

        /** @brief 禁止拷贝赋值，避免出现多个对象竞争释放同一底层状态。 */
        MsgBus &operator=(const MsgBus &) = delete;

        /**
         * @brief 初始化消息总线。
         * @param bus_manager 可选总线管理器；为空表示只启用进程内消息总线。
         * @return 0 表示初始化成功；-1 表示已初始化、配置非法或底层初始化失败。
         *
         * 所有权：bus_manager 一经传入即由 MsgBus 接管，调用方不得再持有或释放。
         * 配置来源：selfness、总线 ID、peer 列表等全部由 BusManager 提供。
         * 触发条件：服务进程启动后、发布或订阅任何业务消息之前调用。
         * 后续行为：创建系统通道和系统线程；bus_manager 非空时由其负责总线 ID 与外部通讯。
         * 失败策略：任一步失败均返回 -1，并释放已创建的内部资源和 bus_manager。
         * 副作用：会初始化 XZIDF msgbus 全局状态，重复初始化被拒绝。
         */
        int init(std::unique_ptr<BusManager> bus_manager = nullptr);

        /**
         * @brief 停止线程、关闭通道并释放总线状态。
         *
         * 触发条件：服务退出或需要重建总线配置时调用。
         * 线程约束：可重复调用，但不得从 MsgHandler 所在线程调用，否则订阅者线程无法 join 自身。
         * 副作用：停止总线管理器、关闭系统通道、唤醒接收线程并删除底层状态。
         */
        void deinit();

        /**
         * @brief 判断总线是否已经初始化。
         * @return true 表示 init() 已成功且当前全局状态可用；false 表示不能发布、订阅或同步。
         */
        bool inited() const;

        /**
         * @brief 注册异步接收订阅者（通道 + 独立线程）。
         * @param user_id 订阅者用户编号；收到消息时写入 MsgBusMsg::user_id()。
         * @param topic_list 主题列表；不能为空。
         * @param topic_num 主题数量；必须大于 0。
         * @param handler 收到订阅消息后的处理回调；不能为空。
         * @return 大于 0 表示订阅者句柄；-1 表示参数非法、通道创建失败或订阅失败。
         *
         * 线程模型：为该订阅者创建独立接收线程；handler 在该线程中调用，与发布者线程解耦。
         * 失败策略：线程创建或底层订阅失败时关闭通道并移除刚创建的订阅者对象。
         * 生命周期：返回的句柄只用于 remove_subscriber()；底层订阅记录会保留到 deinit()，避免 C 层悬空指针。
         */
        int add_subscriber(UserId user_id, const Topic *topic_list, int topic_num, MsgHandler handler);

        /**
         * @brief 注册同步回调订阅者（无通道、无线程）。
         * @param topic_list 主题列表；不能为空。
         * @param topic_num 主题数量；必须大于 0。
         * @param handler 收到订阅消息后的处理回调；不能为空。
         * @return 大于 0 表示订阅者句柄；-1 表示参数非法或底层订阅失败。
         *
         * 线程模型：直接桥接到底层 msgbus_subscribe_with_handler，回调在**发布者线程**中同步执行。
         *   业务侧应避免在回调中做阻塞、长耗时操作。
         * 开销：不创建通道、不创建线程、不占用 fd。
         * 消息字段：MsgBusMsg::user_id() 固定为 0（底层 C 接口不携带 user_id）。
         */
        int add_subscriber(const Topic *topic_list, int topic_num, MsgHandler handler);

        /**
         * @brief 停止自动接收订阅者。
         * @param sub_handle add_subscriber 返回的订阅者句柄。
         *
         * 后续行为：关闭该订阅者通道并等待接收线程退出。
         * 失败策略：未初始化、非法句柄或找不到句柄时直接返回，不影响其它订阅者。
         */
        void remove_subscriber(int sub_handle);

        /**
         * @brief 向主题发布消息。
         * @param topic 消息主题；0 无效。
         * @param data payload 首地址；data_len 为 0 时可为空。
         * @param data_len payload 长度，单位字节，范围为 0..kMsgPayloadCapacity。
         * @return 0 表示已进入消息总线；-1 表示未初始化、参数非法或通道背压。
         *
         * 副作用：发布仅入队；投递由内部线程异步完成，若底层主题同步关系允许，也可能经外部总线发送给 peer。
         * 错误边界：publish 只反映入队结果，不重试背压，也不反馈外部发送失败。
         */
        int publish(Topic topic, const void *data, int data_len);

        /**
         * @brief 注册同步应答者：订阅同步请求主题，收到请求后自动发布同步应答。
         * @param request_topic 同步请求主题，必须落在同步请求区间。
         * @param handler 生成应答的回调；不能为空。回调返回空 vector 时仍发布空应答。
         * @return 大于 0 表示订阅者句柄；-1 表示参数非法或订阅失败。
         *
         * 触发条件：应答方进程启动后、请求方发起同步请求之前调用。
         * 后续行为：同步应答主题由 sync_response_topic() 自动计算，无需调用方指定。
         * 线程模型：handler 在总线系统线程中执行，禁止在回调内调用 sync_request()。
         * 订阅者数量：同一请求主题通常只注册一个应答者。
         */
        int add_sync_responder(Topic request_topic, SyncRespondHandler handler);

        /**
         * @brief 预注册同步请求方：订阅同步应答主题并准备等待通道。
         * @param request_topic 同步请求主题，必须落在同步请求区间。
         * @return 0 表示成功或已注册；-1 表示未初始化、参数非法或订阅失败。
         *
         * 触发条件：必须在 topics_sync() 之前调用，保证应答主题订阅参与主题同步。
         * 幂等：同一请求主题重复调用不会重复订阅。
         * 后续行为：sync_request() 只使用此处建立的等待通道，不再创建任何订阅。
         */
        int add_sync_requester(Topic request_topic);

        /**
         * @brief 发起同步请求并等待同步应答。
         *
         * 行为：
         *  1. 使用 add_sync_requester() 预先建立的应答主题订阅与等待通道，本接口不再订阅主题。
         *  2. 发布请求后，在 timeout_ms 内等待应答主题的首条消息。
         *
         * 说明：应答方可能位于其它总线进程，本地无法获知其订阅状态，因此不做订阅者数量前置判断；
         *       无应答方时由等待超时返回 -3。
         *
         * @param request_topic 同步请求主题；应答主题由 sync_response_topic() 计算。
         * @param request 请求 payload；request_len 为 0 时可为 nullptr。
         * @param request_len 请求长度，范围 0..kMsgPayloadCapacity。
         * @param response 应答缓冲区；response_capacity 为 0 时可为 nullptr。
         * @param response_capacity 应答缓冲区容量，单位字节。
         * @param response_len 输出实际应答长度；可为 nullptr。
         * @param timeout_ms 等待超时，单位毫秒；必须大于等于 0。
         * @return 0 成功；-1 参数/状态非法（含未预注册请求方）、重复请求或发布失败；
         *         -3 等待超时；-4 应答超出缓冲区。
         *
         * 线程约束：禁止在 MsgHandler / SyncRespondHandler 回调线程中调用，否则会阻塞应答处理。
         * 并发约束：同一请求主题同一时刻只允许一个同步请求在途。
         */
        int sync_request(Topic request_topic, const void *request, int request_len,
                         void *response, int response_capacity, int *response_len,
                         int timeout_ms);

        /**
         * @brief 请求与已声明外部总线同步主题列表。
         * @return 0 表示同步请求已进入消息总线；-1 表示未初始化或通道背压。
         *
         * 触发条件：本进程所有订阅（包括 add_sync_requester / add_sync_responder）必须已完成后再调用。
         * 后续行为：底层总线会根据总线管理器声明的 peer 同步主题列表，并可能发布同步完成主题。
         */
        int topics_sync();

    private:
        /** @brief 私有构造，强制调用方通过 instance() 使用单例。 */
        MsgBus() = default;

        /** @brief 析构时调用 deinit()，保证进程退出时释放线程和 fd。 */
        ~MsgBus();
    };

} // namespace msgbus
