#include "msgbus.h"
#include "bitmap.h"
#include "msgbus_port.h"
#include "sslist.h"

#ifdef CONFIG_MSGBUS_RB_TREE_ENABLE
#include "rbtree.h"
#endif

enum
{
    TOPIC_BUS_SUB = MSG_TOPIC_SYSTEM_TOPIC_MAX, /* 订阅主题使用通道 */
    TOPIC_BUS_SYNC,                             /* 通知总线可以同步主题 */
    TOPIC_BUS_EXT_SYNC,                         /* 向外部总线同步主题 */
    TOPIC_BUS_EXT_SYNC_REQ,                     /* 向外部总线同步请求，不包含主题列表 */
    TOPIC_BUS_EXT_SYNC_RESP,                    /* 外部总线同步请求的响应 */
    /* 新增系统主题只能追加在末尾，禁止插入已有主题之间：
     */
    TOPIC_BUS_SUB_WITH_HANDLER, /* 订阅主题并指定处理函数 */
};

/* 获取用户主题，通过最大值限制来实现 */
#define GET_USER_TOPIC(__topic) ((__topic) & MSG_TOPIC_MAX)

/* 检查topic是否为为本地 */
#define MSG_TOPIC_IS_LOCAL(__topic) ((__topic) & (0x80u << 24))

/* 检查topic是否为强制分发 */
#define MSG_TOPIC_IS_DISPATCHED(__topic) ((__topic) & (0x40u << 24))

typedef struct
{
    struct slist_head node; // 订阅列表节点
    union
    {
#ifdef CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE
        struct
        {
            uint8_t handler;           /* 处理函数 */
            uint8_t handler_user_data; /* 上下文指针 */
        };
        struct
        {
            uint8_t user_id; /* 用户标识符 */
            uint8_t channel; /* 接收数据队列 */
        };
#else
        struct
        {
            msg_function_handler_t handler; /* 处理函数 */
            void *handler_user_data;        /* 上下文指针 */
        };
        struct
        {
            msgbus_user_t user_id;    /* 用户标识符 */
            msgbus_channel_t channel; /* 接收数据队列 */
        };
#endif
    };

    uint8_t user_local_sub : 1; /* 用户本地订阅 */
    uint8_t handler_flag : 1;   /* 是否指定处理函数 */

} sub_user_node_t;

typedef struct
{
#ifdef CONFIG_MSGBUS_RB_TREE_ENABLE
    struct rb_node node; // 树节点
#else
    struct slist_head node; // 队列节点
#endif
    uint32_t topic_key;              // 主题键
    struct slist_head sub_user_list; // 订阅的用户列表
#ifdef CONFIG_MSGBUS_EXTERNAL_CHANNEL_ENABLE
    bitmap_t sub_bus_map; // 外部总线订阅表
#endif
} topic_node_t;

typedef struct
{
#ifdef CONFIG_MSGBUS_RB_TREE_ENABLE
    struct rb_root root; // 主题红黑树
#else
    struct slist_head root; // 主题列表
#endif

    msgbus_channel_t sys_channel;                      // 内部事件队列
    extern_msg_write_handler_t ext_bus_write_handler;  // 外部总线消息发送接口
    channel_msg_write_handler_t channel_write_handler; // 发送数据回调
    uint16_t bus_id;                                   // 当前总线编号
    uint16_t topic_total;                              // 当前主题总数量（本地+外部总线）
    uint16_t topic_local_num;                          // 本地已订阅的主题数量
    uint16_t init_flag : 1;                            // 已初始化标记
    uint16_t selfness_flag : 1;                        // 自私模式，不同步外部总线的主题
    uint16_t sync_start_flag : 1;                      // 开始同步主题标记
    uint16_t sync_over_flag : 1;                       // 已完成同步主题标记
    bitmap_t ext_bus_map;                              // 外部总线表
    bitmap_t ext_bus_map_sync;                         // 已同步外部总线表
#ifdef CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE
    msgbus_channel_t *channel_map;       // 队列映射表
    uint32_t channel_map_cnt;            // 队列映射表大小
    msgbus_user_t *user_id_map;          // 用户映射表
    uint32_t user_id_map_cnt;            // 用户映射表大小
    msg_function_handler_t *handler_map; // 处理函数映射表
    uint32_t handler_map_cnt;            // 处理函数映射表大小
    void **handler_user_data_map;        // handler user_data 映射表
    uint32_t handler_user_data_map_cnt;  // handler user_data 映射表大小
#endif
} msgbus_context_t;

typedef struct
{
    msgbus_channel_t channel;     // 收到订阅数据的发送队列
    msgbus_user_t user_id;        // 订阅的用户
    uint32_t topic_num;           // 主题数量
    msgbus_topic_t topic_list[0]; // 订阅的主题列表
} topic_sub_data_t;

typedef struct
{
    msg_function_handler_t handler; // 处理函数
    void *user_data;                // handler 上下文指针
    uint32_t topic_num;             // 主题数量
    msgbus_topic_t topic_list[0];   // 订阅的主题列表
} topic_sub_with_handler_data_t;

// 总线同步主题数据体
typedef struct
{
    uint32_t topic_num;           // 主题数量
    msgbus_topic_t topic_list[0]; // 订阅的主题列表
} topic_sync_data_t;

static msgbus_context_t msgbus_ctx;
/* 本地总线编号 */
#define LOCAL_BUS_ID (msgbus_ctx.bus_id)

#ifdef CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE

#define MSGBUS_CHANNEL_MAP_SIZE (8)           /* 队列映射表初始大小 */
#define MSGBUS_USER_ID_MAP_SIZE (8)           /* 用户映射表初始大小 */
#define MSGBUS_HANDLER_MAP_SIZE (8)           /* 处理函数映射表初始大小 */
#define MSGBUS_HANDLER_USER_DATA_MAP_SIZE (8) /* handler user_data 映射表初始大小 */

static int msgbus_channel_map_add(msgbus_channel_t channel)
{
    for (int i = 0; i < msgbus_ctx.channel_map_cnt; i++)
    {
        if (msgbus_ctx.channel_map[i] == channel)
        {
            return i;
        }
    }
    if (msgbus_ctx.channel_map_cnt >= 0xff)
    { /* 队列映射表已满 */
        return -1;
    }
    if (msgbus_ctx.channel_map_cnt >= MSGBUS_CHANNEL_MAP_SIZE)
    { /* 队列映射表已超初始值，需要重新分配内存空间 */
        msgbus_ctx.channel_map = MBUS_REALLOC(msgbus_ctx.channel_map, (msgbus_ctx.channel_map_cnt + 1) * sizeof(msgbus_channel_t));
    }
    msgbus_ctx.channel_map[msgbus_ctx.channel_map_cnt++] = channel;
    return msgbus_ctx.channel_map_cnt - 1;
}

static int msgbus_user_map_add(msgbus_user_t user_id)
{
    for (int i = 0; i < msgbus_ctx.user_id_map_cnt; i++)
    {
        if (msgbus_ctx.user_id_map[i] == user_id)
        {
            return i;
        }
    }
    if (msgbus_ctx.user_id_map_cnt >= 0xff)
    { /* 用户映射表已满 */
        return -1;
    }
    if (msgbus_ctx.user_id_map_cnt >= MSGBUS_USER_ID_MAP_SIZE)
    { /* 用户映射表已超初始值，需要重新分配内存空间 */
        msgbus_ctx.user_id_map = MBUS_REALLOC(msgbus_ctx.user_id_map,
                                              (msgbus_ctx.user_id_map_cnt + 1) * sizeof(msgbus_user_t));
    }
    msgbus_ctx.user_id_map[msgbus_ctx.user_id_map_cnt++] = user_id;

    return msgbus_ctx.user_id_map_cnt - 1;
}

static int msgbus_handler_map_add(msg_function_handler_t handler)
{
    for (int i = 0; i < msgbus_ctx.handler_map_cnt; i++)
    {
        if (msgbus_ctx.handler_map[i] == handler)
        {
            return i;
        }
    }
    if (msgbus_ctx.handler_map_cnt >= 0xff)
    { /* 处理函数映射表已满 */
        return -1;
    }
    if (msgbus_ctx.handler_map_cnt >= MSGBUS_HANDLER_MAP_SIZE)
    { /* 处理函数映射表已超初始值，需要重新分配内存空间 */
        msgbus_ctx.handler_map = MBUS_REALLOC(msgbus_ctx.handler_map,
                                              (msgbus_ctx.handler_map_cnt + 1) * sizeof(msg_function_handler_t));
    }
    msgbus_ctx.handler_map[msgbus_ctx.handler_map_cnt++] = handler;
    return msgbus_ctx.handler_map_cnt - 1;
}

static int msgbus_handler_user_data_map_add(void *user_data)
{
    for (int i = 0; i < msgbus_ctx.handler_user_data_map_cnt; i++)
    {
        if (msgbus_ctx.handler_user_data_map[i] == user_data)
        {
            return i;
        }
    }
    if (msgbus_ctx.handler_user_data_map_cnt >= 0xff)
    { /* handler user_data 映射表已满 */
        return -1;
    }
    if (msgbus_ctx.handler_user_data_map_cnt >= MSGBUS_HANDLER_USER_DATA_MAP_SIZE)
    { /* 已超初始值，需要重新分配内存空间 */
        msgbus_ctx.handler_user_data_map = MBUS_REALLOC(msgbus_ctx.handler_user_data_map,
                                                        (msgbus_ctx.handler_user_data_map_cnt + 1) * sizeof(void *));
    }
    msgbus_ctx.handler_user_data_map[msgbus_ctx.handler_user_data_map_cnt++] = user_data;
    return msgbus_ctx.handler_user_data_map_cnt - 1;
}
#endif

#ifdef CONFIG_MSGBUS_RB_TREE_ENABLE
static topic_node_t *msg_topic_search(struct rb_root *root, uint32_t topic)
{
    struct rb_node *node = root->rb_node;

    while (node)
    {
        topic_node_t *data = rb_entry(node, topic_node_t, node);
        int32_t result;

        result = topic - data->topic_key;

        if (result < 0)
            node = node->rb_left;
        else if (result > 0)
            node = node->rb_right;
        else
            return data;
    }
    return NULL;
}

static int32_t msg_topic_insert(struct rb_root *root, topic_node_t *data)
{
    struct rb_node **new = &(root->rb_node), *parent = NULL;

    /* Figure out where to put new node */
    while (*new)
    {
        topic_node_t *this = rb_entry(*new, topic_node_t, node);
        int32_t result = data->topic_key - this->topic_key;

        parent = *new;
        if (result < 0)
            new = &((*new)->rb_left);
        else if (result > 0)
            new = &((*new)->rb_right);
        else
            return -1;
    }

    /* Add new node and rebalance tree. */
    rb_link_node(&data->node, parent, new);
    rb_insert_color(&data->node, root);

    return 0;
}
#else
static topic_node_t *msg_topic_search(struct slist_head *root, uint32_t topic)
{
    struct slist_head *pos;
    slist_for_each(pos, root)
    {
        topic_node_t *data = slist_entry(pos, topic_node_t, node);
        if (data->topic_key == topic)
        {
            return data;
        }
    }
    return NULL;
}

static int32_t msg_topic_insert(struct slist_head *root, topic_node_t *data)
{
    slist_add(&data->node, root);
    return 0;
}
#endif

static int32_t msgbus_proc_event_publish(msgbus_msg_t *bus_msg, void *msg_data)
{
    int32_t err = -1;
    topic_node_t *topic_node;
    uint32_t user_topic;
    uint32_t sender_bus_id = bus_msg->user_id;

    user_topic = GET_USER_TOPIC(bus_msg->topic);
    MBUS_DEBUG("[MBUS] proc event pub, topic: %" PRIu32 " bus id:%" PRIu32 "\r\n",
               bus_msg->topic, bus_msg->user_id);
    topic_node = msg_topic_search(&msgbus_ctx.root, user_topic);
    // 分发给本地订阅该主题的用户
    if (topic_node)
    {
        sub_user_node_t *sub_user;
        struct slist_head *pos;

        slist_for_each(pos, &topic_node->sub_user_list)
        {
            // 遍历订阅用户列表，依次发送消息
            sub_user = slist_entry(pos, sub_user_node_t, node);
            if (!sub_user->handler_flag)
            {
                bus_msg->topic = user_topic;
#ifdef CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE
                msgbus_channel_t channel = msgbus_ctx.channel_map[sub_user->channel];
                bus_msg->user_id = msgbus_ctx.user_id_map[sub_user->user_id];
#else
                msgbus_channel_t channel = sub_user->channel;
                bus_msg->user_id = sub_user->user_id;
#endif
                err = msgbus_ctx.channel_write_handler(channel, bus_msg, msg_data);
                // MBUS_ASSERT(err == 0);
                if (err != 0)
                {
                    MBUS_ERROR("[MBUS] Publish channel:%p,Topic:%" PRIu32 " failed\n",
                               channel, bus_msg->topic);
                }
            }
            else
            {
#ifdef CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE
                msg_function_handler_t handler = msgbus_ctx.handler_map[sub_user->handler];
                void *udata = msgbus_ctx.handler_user_data_map[sub_user->handler_user_data];
                handler(user_topic, bus_msg->len, msg_data, udata);
#else
                sub_user->handler(user_topic, bus_msg->len, msg_data, sub_user->handler_user_data);
#endif
            }
        }
    }
    else
    {
        if (!msgbus_ctx.selfness_flag)
        { // 不存在的主题，发布错误
            MBUS_ERROR("[MBUS] publish error unsubscribe topic, topic: %" PRIu32 "\r\n",
                       bus_msg->topic);
            return -1;
        }
    }
#ifdef CONFIG_MSGBUS_EXTERNAL_CHANNEL_ENABLE
    // 分发给外部总线
    if (!MSG_TOPIC_IS_LOCAL(bus_msg->topic) &&
        bitmap_cnt(&msgbus_ctx.ext_bus_map))
    {
        uint32_t sub_bus_id = msgbus_ctx.selfness_flag
                                  ? bitmap_next(&msgbus_ctx.ext_bus_map, 0)
                                  : bitmap_next(&topic_node->sub_bus_map, 0);

        while (sub_bus_id)
        {
            if (sub_bus_id != sender_bus_id)
            { // 转发时，排除原始发送者
                bus_msg->user_id = LOCAL_BUS_ID;
                err = msgbus_ctx.ext_bus_write_handler(sub_bus_id, bus_msg, msg_data);
                if (err != 0)
                {
                    MBUS_ERROR("[MBUS] Publish Ext bus id:%" PRIu32 " ,Topic:%" PRIu32 " failed\n",
                               bus_msg->user_id, bus_msg->topic);
                }
            }
            sub_bus_id = msgbus_ctx.selfness_flag
                             ? bitmap_next(&msgbus_ctx.ext_bus_map, sub_bus_id)
                             : bitmap_next(&topic_node->sub_bus_map, sub_bus_id);
        }
    }
#endif

    return err;
}

static topic_node_t *msgbus_create_topic_node(uint32_t topic)
{
    topic_node_t *topic_node;

    topic_node = MBUS_MALLOC(sizeof(topic_node_t));
    MBUS_ASSERT(topic_node);
    memset(topic_node, 0, sizeof(topic_node_t));
    topic_node->topic_key = topic;
    msg_topic_insert(&msgbus_ctx.root, topic_node);
#ifdef CONFIG_MSGBUS_EXTERNAL_CHANNEL_ENABLE
    bitmap_set(&topic_node->sub_bus_map, 0);
#endif
    SINIT_LIST_HEAD(&topic_node->sub_user_list);
    msgbus_ctx.topic_total++;

    return topic_node;
}

static msgbus_msg_t *msgbus_create_topic_sync_data(uint32_t except_bus_id)
{
    topic_sync_data_t *topic_sync_data = NULL;
    msgbus_msg_t *msg_port = NULL;

    MBUS_DEBUG("[MBUS] msgbus_create_topic_sync_data except bus id:%" PRIu32 "\r\n", except_bus_id);

    msg_port = MBUS_MALLOC(sizeof(msgbus_msg_t) + sizeof(topic_sync_data_t) +
                           sizeof(msgbus_topic_t) * msgbus_ctx.topic_total);
    MBUS_ASSERT(msg_port);
    topic_sync_data = (topic_sync_data_t *)msg_port->msg_data;
    // 遍历红黑树中的主题节点，创建订阅主题列表
    topic_node_t *topic_node;
    uint32_t count = 0;
#ifdef CONFIG_MSGBUS_RB_TREE_ENABLE
    struct rb_node *tree_node = rb_first(&msgbus_ctx.root);
    while (tree_node)
    {
        topic_node = container_of(tree_node, topic_node_t, node);
#else
    struct slist_head *pos;
    slist_for_each(pos, &msgbus_ctx.root)
    {
        topic_node = slist_entry(pos, topic_node_t, node);
#endif
        // 打包除指定消息总线外的其他主题列表
        struct slist_head *pos;
        int sub_user_cnt = 0;
        slist_for_each(pos, &topic_node->sub_user_list)
        {
            sub_user_node_t *sub_user = slist_entry(pos, sub_user_node_t, node);
            if (!sub_user->user_local_sub)
            { /* 存在用户的非本地订阅 */
                topic_sync_data->topic_list[count++] = topic_node->topic_key;
                sub_user_cnt++;
                break;
            }
        }
#ifdef CONFIG_MSGBUS_EXTERNAL_CHANNEL_ENABLE
        if (!sub_user_cnt)
        { /*没有内部用户订阅，检查外部总线订阅 */
            int sub_bus_cnt = bitmap_cnt(&topic_node->sub_bus_map);
            if (sub_bus_cnt &&
                (!except_bus_id || sub_bus_cnt > 1 || !bitmap_is_set(&topic_node->sub_bus_map, except_bus_id)))
            {
                topic_sync_data->topic_list[count++] = topic_node->topic_key;
            }
        }
#endif
        if (count >= msgbus_ctx.topic_total)
        {
            break;
        }
#ifdef CONFIG_MSGBUS_RB_TREE_ENABLE
        /* 取下条主题节点 */
        tree_node = rb_next(tree_node);
#endif
    }
    topic_sync_data->topic_num = count;
    msg_port->len = sizeof(topic_sync_data_t) + sizeof(msgbus_topic_t) * count;
    msg_port->topic = TOPIC_BUS_EXT_SYNC;

    return msg_port;
}

static void msgbus_ext_bus_map_sync(void)
{
    uint32_t bus_total = 0, bus_sync_num = 0;
    msgbus_msg_t *msg_port = NULL;

    if (msgbus_ctx.sync_start_flag &&
        !msgbus_ctx.sync_over_flag)
    {
        bus_total = bitmap_cnt(&msgbus_ctx.ext_bus_map);
        bus_sync_num = bitmap_cnt(&msgbus_ctx.ext_bus_map_sync);
        if (msgbus_ctx.selfness_flag || !bus_total || bus_total == bus_sync_num)
        { /* 自私模式，没有外部总线，或者首次同步时就已经全部收到其他总线的同步（只有一个外部总线的情况下） */
            uint32_t except_bus_id = bitmap_next(&msgbus_ctx.ext_bus_map, 0);
            while (except_bus_id)
            {
                msg_port = msgbus_create_topic_sync_data(except_bus_id);
                msg_port->user_id = LOCAL_BUS_ID;
                msgbus_ctx.ext_bus_write_handler(except_bus_id, msg_port, NULL);
                MBUS_FREE(msg_port);
                except_bus_id = bitmap_next(&msgbus_ctx.ext_bus_map, except_bus_id);
            }
            msg_port = MBUS_MALLOC(sizeof(msgbus_msg_t));
            MBUS_ASSERT(msg_port);
            memset(msg_port, 0, sizeof(msgbus_msg_t));
            msg_port->user_id = LOCAL_BUS_ID;
            msg_port->topic = MSG_TOPIC_SET_LOCAL(MSG_TOPIC_SYNC_OVER);
            msg_port->len = 0;
            msgbus_proc_event_publish(msg_port, NULL);
            MBUS_FREE(msg_port);
            msgbus_ctx.sync_over_flag = 1;
        }
        else if (bus_total && ((bus_total - 1) == bus_sync_num))
        { /* 只剩下一个未同步外部总线，向该总线发送当前主题列表 */
            uint32_t except_bus_id = bitmap_cmp(&msgbus_ctx.ext_bus_map,
                                                &msgbus_ctx.ext_bus_map_sync);
            msg_port = msgbus_create_topic_sync_data(except_bus_id);
            msg_port->user_id = LOCAL_BUS_ID;
            msgbus_ctx.ext_bus_write_handler(except_bus_id, msg_port, NULL);
            MBUS_FREE(msg_port);
        }
        else
        {
            uint32_t except_bus_id = bitmap_next(&msgbus_ctx.ext_bus_map, 0);
            while (except_bus_id)
            {
                if (!bitmap_is_set(&msgbus_ctx.ext_bus_map_sync, except_bus_id))
                {
                    msgbus_msg_t msg = {0};

                    msg.user_id = LOCAL_BUS_ID;
                    msg.topic = TOPIC_BUS_EXT_SYNC_REQ;
                    msgbus_ctx.ext_bus_write_handler(except_bus_id, &msg, NULL);
                }

                except_bus_id = bitmap_next(&msgbus_ctx.ext_bus_map, except_bus_id);
            }
        }
    }
}

static int32_t msgbus_proc_event_sync(void)
{
    MBUS_DEBUG("[MBUS] proc event topic sync\r\n");
    msgbus_ctx.sync_start_flag = 1;

    msgbus_ext_bus_map_sync();
    return 0;
}

#ifdef CONFIG_MSGBUS_EXTERNAL_CHANNEL_ENABLE
static void msgbus_add_ext_sync_topic(msgbus_msg_t *bus_msg, void *msg_data)
{
    topic_node_t *topic_node;
    topic_sync_data_t *topic_sync_data =
        (topic_sync_data_t *)(msg_data != NULL ? msg_data : bus_msg->msg_data);

    /* 校验主题表长度，避免空帧/长度异常的同步控制帧被当成主题表解析，
     * 从接收缓冲区残留数据中读出非法 topic_num 并建立错误的主题节点。 */
    if (bus_msg->len < sizeof(topic_sync_data_t) ||
        topic_sync_data->topic_num >
            (bus_msg->len - sizeof(topic_sync_data_t)) / sizeof(msgbus_topic_t))
    {
        MBUS_ERROR("[MBUS] invalid ext sync data, len:%" PRIu32 ", topic num:%" PRIu32 "\r\n",
                   bus_msg->len, topic_sync_data->topic_num);
        return;
    }

    MBUS_DEBUG("[MBUS] add extern topic, topic num: %" PRIu32 "\r\n", topic_sync_data->topic_num);
    // 将主题列表更新到本地总线主题列表
    for (size_t i = 0; i < topic_sync_data->topic_num; i++)
    {
        if (topic_sync_data->topic_list[i] == 0)
        {
            break;
        }

        topic_node = msg_topic_search(&msgbus_ctx.root,
                                      GET_USER_TOPIC(topic_sync_data->topic_list[i]));
        if (topic_node == NULL)
        { // 当前主题不存在，新建
            topic_node = msgbus_create_topic_node(GET_USER_TOPIC(topic_sync_data->topic_list[i]));
            MBUS_DEBUG("[MBUS] extern topic not exist, create. topic: %" PRIu32 ", topic total:%d\r\n",
                       topic_sync_data->topic_list[i],
                       msgbus_ctx.topic_total);
        }
        if (!bitmap_is_set(&topic_node->sub_bus_map, bus_msg->user_id))
        {
            bitmap_set(&topic_node->sub_bus_map, bus_msg->user_id);
        }
    }
}

static int32_t msgbus_proc_event_ext_sync_req(msgbus_msg_t *bus_msg)
{
    uint32_t bus_total, bus_sync_num;
    int only_peer_left;

    MBUS_DEBUG("[MBUS] recv ext sync req, peer id:%" PRIu32 "\r\n", bus_msg->user_id);

    /* 应答条件：
     * 1) 本总线已完成同步；
     * 2) 或已开始同步且外部总线中仅剩请求方未同步 —— 用于避免环形拓扑互相等待死锁。
     * 注意：必须要求 sync_start_flag，即本总线已处理完所有订阅消息。
     * 否则在本总线尚未发起同步、主题表还没建立时会应答一个空的/不完整的主题表，
     * 请求方会误以为本总线已完成同步，从而提前发布 SYNC_OVER。
     */
    bus_total = bitmap_cnt(&msgbus_ctx.ext_bus_map);
    bus_sync_num = bitmap_cnt(&msgbus_ctx.ext_bus_map_sync);
    only_peer_left = msgbus_ctx.sync_start_flag &&
                     bitmap_is_set(&msgbus_ctx.ext_bus_map, bus_msg->user_id) &&
                     !bitmap_is_set(&msgbus_ctx.ext_bus_map_sync, bus_msg->user_id) &&
                     (bus_total == bus_sync_num + 1);

    if (msgbus_ctx.sync_over_flag || only_peer_left)
    {
        msgbus_msg_t *msg_port = NULL;

        msg_port = msgbus_create_topic_sync_data(bus_msg->user_id);
        msg_port->user_id = LOCAL_BUS_ID;
        msg_port->topic = TOPIC_BUS_EXT_SYNC_RESP;
        msgbus_ctx.ext_bus_write_handler(bus_msg->user_id, msg_port, NULL);
        MBUS_FREE(msg_port);
    }

    return 0;
}

static int32_t msgbus_proc_event_ext_sync_resp(msgbus_msg_t *bus_msg, void *msg_data)
{
    MBUS_DEBUG("[MBUS] recv ext sync resp, peer id:%" PRIu32 "\r\n", bus_msg->user_id);
    if (!msgbus_ctx.selfness_flag)
    {
        msgbus_add_ext_sync_topic(bus_msg, msg_data);
    }
    if (!msgbus_ctx.sync_over_flag)
    {
        if (!bitmap_is_set(&msgbus_ctx.ext_bus_map_sync, bus_msg->user_id))
        { // 该外部总线没有同步过
            bitmap_set(&msgbus_ctx.ext_bus_map_sync, bus_msg->user_id);
            msgbus_ext_bus_map_sync();
        }
    }
    return 0;
}

static int32_t msgbus_proc_event_ext_sync(msgbus_msg_t *bus_msg, void *msg_data)
{
    MBUS_DEBUG("[MBUS] recv ext sync, peer id:%" PRIu32 "\r\n", bus_msg->user_id);

    if (!msgbus_ctx.selfness_flag)
    {
        msgbus_add_ext_sync_topic(bus_msg, msg_data);
    }
    if (!bitmap_is_set(&msgbus_ctx.ext_bus_map_sync, bus_msg->user_id))
    { // 该外部总线没有同步过
        bitmap_set(&msgbus_ctx.ext_bus_map_sync, bus_msg->user_id);
        msgbus_ext_bus_map_sync();
    }
    else
    {
        msgbus_proc_event_ext_sync_req(bus_msg);
    }

    return 0;
}
#endif
static int32_t msgbus_proc_event_subscribe(msgbus_msg_t *bus_msg, void *msg_data)
{
    topic_node_t *topic_node;
    uint32_t in_list = 0;
    struct slist_head *pos;
    uint32_t user_topic = 0;
    sub_user_node_t *sub_user_node;
    topic_sub_data_t *topic_sub_data =
        (topic_sub_data_t *)(msg_data != NULL ? msg_data : bus_msg->msg_data);

    if (bus_msg->len < sizeof(topic_sub_data_t) ||
        topic_sub_data->topic_num >
            (bus_msg->len - sizeof(topic_sub_data_t)) / sizeof(msgbus_topic_t))
    {
        MBUS_ERROR("[MBUS] invalid subscribe data, len:%" PRIu32 ", topic num:%" PRIu32 "\r\n",
                   bus_msg->len, topic_sub_data->topic_num);
        return -1;
    }

    MBUS_DEBUG("[MBUS] proc event sub, user: %" PRIu32 " topic num: %" PRIu32 ",\r\n",
               (uint32_t)topic_sub_data->user_id,
               topic_sub_data->topic_num);
    for (size_t i = 0; i < topic_sub_data->topic_num; i++)
    {
        if (topic_sub_data->topic_list[i] == 0)
        {
            break;
        }
        in_list = 0;
        user_topic = GET_USER_TOPIC(topic_sub_data->topic_list[i]);
        MBUS_DEBUG("[MBUS] subscribe, topic key: %" PRIu32 "\r\n", user_topic);
        topic_node = msg_topic_search(&msgbus_ctx.root, user_topic);
        if (topic_node == NULL)
        { // 当前主题不存在，新建
            topic_node = msgbus_create_topic_node(user_topic);
            msgbus_ctx.topic_local_num++;
        }
        else
        {
            // 检查主题下的订阅列表，判断订阅用户是否为重复订阅
            slist_for_each(pos, &topic_node->sub_user_list)
            {
                sub_user_node = slist_entry(pos, sub_user_node_t, node);
                if (sub_user_node->handler_flag)
                {
                    continue;
                }

#ifdef CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE
                msgbus_channel_t channel = msgbus_ctx.channel_map[sub_user_node->channel];
                msgbus_user_t user_id = msgbus_ctx.user_id_map[sub_user_node->user_id];
#else
                msgbus_channel_t channel = sub_user_node->channel;
                msgbus_user_t user_id = sub_user_node->user_id;
#endif
                if (user_id == topic_sub_data->user_id &&
                    channel == topic_sub_data->channel)
                {
                    in_list = 1;
                    break;
                }
            }
        }

        if (!in_list)
        { // 当前用户没有订阅当前主题，创建一个订阅节点
            sub_user_node = MBUS_MALLOC(sizeof(sub_user_node_t));
            MBUS_ASSERT(sub_user_node);
            memset(sub_user_node, 0, sizeof(sub_user_node_t));
            SINIT_LIST_HEAD(&sub_user_node->node);

#ifdef CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE
            int user_idx = msgbus_user_map_add(topic_sub_data->user_id);
            int ch_idx = msgbus_channel_map_add(topic_sub_data->channel);
            if (user_idx < 0 || ch_idx < 0)
            {
                MBUS_FREE(sub_user_node);
                return -1;
            }
            sub_user_node->user_id = (uint8_t)user_idx;
            sub_user_node->channel = (uint8_t)ch_idx;
#else
            sub_user_node->user_id = topic_sub_data->user_id;
            sub_user_node->channel = topic_sub_data->channel;
#endif
            slist_add_tail(&sub_user_node->node, &topic_node->sub_user_list);
        }
        if (MSG_TOPIC_IS_LOCAL(topic_sub_data->topic_list[i]))
        {
            sub_user_node->user_local_sub = 1;
        }
    }

    return 0;
}

static int32_t msgbus_proc_event_subscribe_with_handler(msgbus_msg_t *bus_msg, void *msg_data)
{
    topic_node_t *topic_node;
    struct slist_head *pos;
    uint32_t in_list = 0;
    uint32_t user_topic = 0;
    sub_user_node_t *sub_user_node;
    topic_sub_with_handler_data_t *topic_sub_with_handler_data =
        (topic_sub_with_handler_data_t *)(msg_data != NULL ? msg_data : bus_msg->msg_data);

    if (bus_msg->len < sizeof(topic_sub_with_handler_data_t) ||
        topic_sub_with_handler_data->topic_num >
            (bus_msg->len - sizeof(topic_sub_with_handler_data_t)) / sizeof(msgbus_topic_t))
    {
        MBUS_ERROR("[MBUS] invalid subscribe with handler data, len:%" PRIu32
                   ", topic num:%" PRIu32 "\r\n",
                   bus_msg->len, topic_sub_with_handler_data->topic_num);
        return -1;
    }

    MBUS_DEBUG("[MBUS] proc event sub with handler, topic num: %" PRIu32 ", user_data:%p\r\n",
               topic_sub_with_handler_data->topic_num, topic_sub_with_handler_data->user_data);

    for (size_t i = 0; i < topic_sub_with_handler_data->topic_num; i++)
    {
        if (topic_sub_with_handler_data->topic_list[i] == 0)
        {
            break;
        }
        in_list = 0;
        user_topic = GET_USER_TOPIC(topic_sub_with_handler_data->topic_list[i]);
        MBUS_DEBUG("[MBUS] subscribe, topic key: %" PRIu32 "\r\n", user_topic);
        topic_node = msg_topic_search(&msgbus_ctx.root, user_topic);
        if (topic_node == NULL)
        { // 当前主题不存在，新建
            topic_node = msgbus_create_topic_node(user_topic);
            msgbus_ctx.topic_local_num++;
        }
        else
        {
            // 检查主题下的订阅列表，判断 (handler + user_data) 是否为重复订阅
            slist_for_each(pos, &topic_node->sub_user_list)
            {
                sub_user_node = slist_entry(pos, sub_user_node_t, node);
                if (!sub_user_node->handler_flag)
                {
                    continue;
                }

#ifdef CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE
                msg_function_handler_t handler = msgbus_ctx.handler_map[sub_user_node->handler];
                void *udata = msgbus_ctx.handler_user_data_map[sub_user_node->handler_user_data];
#else
                msg_function_handler_t handler = sub_user_node->handler;
                void *udata = sub_user_node->handler_user_data;
#endif
                if (handler == topic_sub_with_handler_data->handler &&
                    udata == topic_sub_with_handler_data->user_data)
                {
                    in_list = 1;
                    break;
                }
            }
        }
        if (!in_list)
        { // 当前用户没有订阅当前主题，创建一个订阅节点
            sub_user_node = MBUS_MALLOC(sizeof(sub_user_node_t));
            MBUS_ASSERT(sub_user_node);
            memset(sub_user_node, 0, sizeof(sub_user_node_t));
            SINIT_LIST_HEAD(&sub_user_node->node);

            sub_user_node->handler_flag = 1;

#ifdef CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE
            int handler_idx = msgbus_handler_map_add(topic_sub_with_handler_data->handler);
            int udata_idx = msgbus_handler_user_data_map_add(topic_sub_with_handler_data->user_data);
            if (handler_idx < 0 || udata_idx < 0)
            {
                MBUS_FREE(sub_user_node);
                return -1;
            }
            sub_user_node->handler = (uint8_t)handler_idx;
            sub_user_node->handler_user_data = (uint8_t)udata_idx;
#else
            sub_user_node->handler = topic_sub_with_handler_data->handler;
            sub_user_node->handler_user_data = topic_sub_with_handler_data->user_data;
#endif
            slist_add_tail(&sub_user_node->node, &topic_node->sub_user_list);
        }
        if (MSG_TOPIC_IS_LOCAL(topic_sub_with_handler_data->topic_list[i]))
        {
            sub_user_node->user_local_sub = 1;
        }
    }

    return 0;
}

void msgbus_system_msg_handler(msgbus_msg_t *bus_msg, void *msg_data)
{
    /* 订阅与同步触发属于本地系统消息，只能由本总线内部产生（user_id == 0）。
     * 外部总线报文携带发送方总线编号，禁止其创建订阅或触发同步；否则当对端
     * 版本不一致时，同步报文可能被误当作订阅数据解析，注册出非法的处理函数订阅。 */
    if (bus_msg->user_id != 0 &&
        (bus_msg->topic == TOPIC_BUS_SUB ||
         bus_msg->topic == TOPIC_BUS_SUB_WITH_HANDLER ||
         bus_msg->topic == TOPIC_BUS_SYNC))
    {
        MBUS_ERROR("[MBUS] reject local system topic %" PRIu32 " from bus %" PRIu32 "\r\n",
                   bus_msg->topic, bus_msg->user_id);
        return;
    }

    switch (bus_msg->topic)
    {
    case TOPIC_BUS_SUB:
        msgbus_proc_event_subscribe(bus_msg, msg_data);
        break;

    case TOPIC_BUS_SUB_WITH_HANDLER:
        msgbus_proc_event_subscribe_with_handler(bus_msg, msg_data);
        break;

    case TOPIC_BUS_SYNC:
        msgbus_proc_event_sync();
        break;

#ifdef CONFIG_MSGBUS_EXTERNAL_CHANNEL_ENABLE
    case TOPIC_BUS_EXT_SYNC:
        msgbus_proc_event_ext_sync(bus_msg, msg_data);
        break;

    case TOPIC_BUS_EXT_SYNC_REQ:
        msgbus_proc_event_ext_sync_req(bus_msg);
        break;

    case TOPIC_BUS_EXT_SYNC_RESP:
        msgbus_proc_event_ext_sync_resp(bus_msg, msg_data);
        break;
#endif

    default:
        msgbus_proc_event_publish(bus_msg, msg_data);
        break;
    }
}

int msgbus_init(msgbus_config_t *config)
{
    MBUS_ASSERT(config);
    MBUS_ASSERT(config->channel_msg_write_handler);

    memset(&msgbus_ctx, 0, sizeof(msgbus_ctx));

    msgbus_ctx.sys_channel = config->system_channel;
    msgbus_ctx.channel_write_handler = config->channel_msg_write_handler;
    msgbus_ctx.selfness_flag = config->is_selfness;
    msgbus_ctx.bus_id = config->local_bus_id;
#ifdef CONFIG_MSGBUS_EXTERNAL_CHANNEL_ENABLE
    MBUS_ASSERT(config->extern_msg_write_handler);
    msgbus_ctx.ext_bus_write_handler = config->extern_msg_write_handler;
    bitmap_copy(&msgbus_ctx.ext_bus_map, &config->ext_bus_map);
#endif
#ifdef CONFIG_MSGBUS_RB_TREE_ENABLE
    msgbus_ctx.root = RB_ROOT;
#else
    SINIT_LIST_HEAD(&msgbus_ctx.root);
#endif

#ifdef CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE
    msgbus_ctx.channel_map = MBUS_MALLOC(MSGBUS_CHANNEL_MAP_SIZE * sizeof(msgbus_channel_t));
    memset(msgbus_ctx.channel_map, 0, MSGBUS_CHANNEL_MAP_SIZE * sizeof(msgbus_channel_t));
    msgbus_ctx.channel_map_cnt = 0;
    msgbus_ctx.user_id_map = MBUS_MALLOC(MSGBUS_USER_ID_MAP_SIZE * sizeof(msgbus_user_t));
    memset(msgbus_ctx.user_id_map, 0, MSGBUS_USER_ID_MAP_SIZE * sizeof(msgbus_user_t));
    msgbus_ctx.user_id_map_cnt = 0;
    msgbus_ctx.handler_map = MBUS_MALLOC(MSGBUS_HANDLER_MAP_SIZE * sizeof(msg_function_handler_t));
    memset(msgbus_ctx.handler_map, 0, MSGBUS_HANDLER_MAP_SIZE * sizeof(msg_function_handler_t));
    msgbus_ctx.handler_map_cnt = 0;
    msgbus_ctx.handler_user_data_map = MBUS_MALLOC(MSGBUS_HANDLER_USER_DATA_MAP_SIZE * sizeof(void *));
    memset(msgbus_ctx.handler_user_data_map, 0, MSGBUS_HANDLER_USER_DATA_MAP_SIZE * sizeof(void *));
    msgbus_ctx.handler_user_data_map_cnt = 0;
#endif
    return 0;
}

int msgbus_subscribe(msgbus_channel_t channel, msgbus_user_t user_id,
                     const msgbus_topic_t *topic_list, int topic_num)
{
    int32_t res = 0;

    MBUS_DEBUG("[MBUS] msgbus_subscribe ,user:%" PRIu32 ",topic num:%d\r\n", user_id, topic_num);
    MBUS_ASSERT(topic_num);

    msgbus_msg_t msg = {0};
    msg.topic = TOPIC_BUS_SUB;
    msg.len = sizeof(topic_sub_data_t) + sizeof(msgbus_topic_t) * topic_num;
    topic_sub_data_t *topic_sub_data = (topic_sub_data_t *)MBUS_MALLOC(msg.len);

    topic_sub_data->channel = channel;
    topic_sub_data->user_id = user_id;
    topic_sub_data->topic_num = topic_num;
    memcpy(topic_sub_data->topic_list, topic_list, sizeof(msgbus_topic_t) * topic_num);
    res = msgbus_ctx.channel_write_handler(msgbus_ctx.sys_channel, &msg, topic_sub_data);
    MBUS_FREE(topic_sub_data);
    return res;
}

int msgbus_subscribe_with_handler(const msgbus_topic_t *topic_list, int topic_num,
                                  msg_function_handler_t handler, void *user_data)
{
    int32_t res = 0;

    MBUS_DEBUG("[MBUS] msgbus_subscribe_with_handler ,topic num:%d, user_data:%p\r\n", topic_num, user_data);
    MBUS_ASSERT(topic_num);

    msgbus_msg_t msg = {0};
    msg.topic = TOPIC_BUS_SUB_WITH_HANDLER;
    msg.len = sizeof(topic_sub_with_handler_data_t) + sizeof(msgbus_topic_t) * topic_num;
    topic_sub_with_handler_data_t *topic_sub_with_handler_data = (topic_sub_with_handler_data_t *)MBUS_MALLOC(msg.len);

    topic_sub_with_handler_data->handler = handler;
    topic_sub_with_handler_data->user_data = user_data;
    topic_sub_with_handler_data->topic_num = topic_num;
    memcpy(topic_sub_with_handler_data->topic_list, topic_list, sizeof(msgbus_topic_t) * topic_num);
    res = msgbus_ctx.channel_write_handler(msgbus_ctx.sys_channel, &msg, topic_sub_with_handler_data);
    MBUS_FREE(topic_sub_with_handler_data);
    return res;
}

int msgbus_sync(void)
{
    msgbus_msg_t msg = {0};

    msg.topic = TOPIC_BUS_SYNC;

    return msgbus_ctx.channel_write_handler(msgbus_ctx.sys_channel, &msg, NULL);
}

int msgbus_publish(msgbus_topic_t topic, const void *data, int data_len)
{
    if (topic == MSG_TOPIC_NULL || GET_USER_TOPIC(topic) > MSG_TOPIC_USER_MAX)
    {
        return -1;
    }
    msgbus_msg_t msg = {0};
    msg.topic = topic;
    msg.len = data_len;
    msg.user_id = LOCAL_BUS_ID;

    return msgbus_ctx.channel_write_handler(msgbus_ctx.sys_channel, &msg, data);
}

int msgbus_topic_is_subscribed(msgbus_topic_t topic)
{
    topic_node_t *topic_node;

    if (topic == MSG_TOPIC_NULL)
    {
        return 0;
    }

    topic_node = msg_topic_search(&msgbus_ctx.root, GET_USER_TOPIC(topic));
    if (topic_node == NULL)
    { // 主题不存在
        return 0;
    }

    if (!slist_empty(&topic_node->sub_user_list))
    { // 存在本地订阅用户
        return 1;
    }
#ifdef CONFIG_MSGBUS_EXTERNAL_CHANNEL_ENABLE
    if (bitmap_cnt(&topic_node->sub_bus_map))
    { // 存在订阅该主题的外部总线
        return 1;
    }
#endif

    return 0;
}
