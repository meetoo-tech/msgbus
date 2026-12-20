#ifndef __MSGBUS_H__
#define __MSGBUS_H__

#ifdef __cplusplus
extern "C"
{
#endif

#include "bitmap.h"
#include <stdint.h>

    typedef uint32_t msgbus_topic_t;
    typedef uint32_t msgbus_user_t;
    typedef msgbus_user_t msgbus_bus_id_t;
    typedef void *msgbus_channel_t;

    typedef struct
    {
        msgbus_topic_t topic;  /* 主题 值不能为0*/
        uint32_t len;          /* msg_data数据长度 */
        msgbus_user_t user_id; /* 用户ID，对外部总线发送时，用作自身总线ID */
        char msg_data[0];      /* 可能的数据 */
    } msgbus_msg_t;

    /**
     * @brief 使用句柄订阅的消息处理回调。
     *
     * @param topic 消息主题
     * @param len 消息数据长度
     * @param msg_data 消息数据指针
     * @param user_data 订阅时传入的上下文指针
     */
    typedef void (*msg_function_handler_t)(msgbus_topic_t topic, uint32_t len, void *msg_data, void *user_data);
    /**
     * @brief 向通道发送消息接口定义。
     *
     * @param channel 消息通道
     * @param msg 消息体
     * @param msg_data 单独用来传入消息数据，若使用msg的msg_data字段，则传NULL
     * @return int32_t

     */
    typedef int (*channel_msg_write_handler_t)(msgbus_channel_t channel, const msgbus_msg_t *msg, const void *msg_data);

    /**
     * @brief 向外部总线发送消息接口定义。
     *
     * @param bus_id 外部总线ID
     * @param msg 消息体
     * @param msg_data 单独用来传入消息数据，若使用msg的msg_data字段，则传NULL
     * @return int32_t

     */
    typedef int (*extern_msg_write_handler_t)(msgbus_bus_id_t bus_id, const msgbus_msg_t *msg, void *msg_data);

    typedef struct
    {
        uint16_t local_bus_id;                                 /* 本地总线编号 */
        uint16_t is_selfness : 1;                              /* 自私模式，不同步外部总线的主题，对外发布为强制发送 */
        bitmap_t ext_bus_map;                                  /* 外部总线表 */
        msgbus_channel_t system_channel;                       /* 系统消息通道 */
        channel_msg_write_handler_t channel_msg_write_handler; /* 底层通道消息发送接口 */
        extern_msg_write_handler_t extern_msg_write_handler;   /* 外部总线消息发送接口 */
    } msgbus_config_t;

/* 设置本次发布，主题属性为本地 */
#define MSG_TOPIC_SET_LOCAL(__topic) ((__topic) | (msgbus_topic_t)(0x80u << 24))

/* 设置本次发布，主题属性为强制派发 */
#define MSG_TOPIC_SET_DISPATCHED(__topic) ((__topic) | (msgbus_topic_t)(0x40u << 24))

    /* 主题的限定以及提供一些专用主题 */
    typedef enum
    {
        MSG_TOPIC_NULL = 0,                           /* 主题不能为0 */
        MSG_TOPIC_USER_MAX = 0xFFFFFF - 0x100,        // 供用户使用的最大topic编号
        MSG_TOPIC_SYNC_OVER,                          // 通知总线同步结束专用主题，在下发同步指令且总线与相邻总线同步结束时，向本地发布，由用户订阅
        MSG_TOPIC_RESYNC,                             // 通知总线出现过重新同步的专用主题，比如对端总线出现过复位。
        MSG_TOPIC_SYSTEM_TOPIC_MAX = 0xFFFFFF - 0x20, // 系统主题最大值
        MSG_TOPIC_MAX = 0xFFFFFF,                     // 主题最大值
    } msgbus_topic_internal_t;

    /**
     * @brief 消息总线初始化。
     *
     * @return int32_t
     */
    int msgbus_init(msgbus_config_t *config);

    /**
     * @brief 使用指定消息通道，向消息总线订阅主题。
     *
     * @param channel 消息通道，当订阅的主题有消息发布时，会通过port层的接口向该通道发送。
     * @param topic_list 主题列表
     * @param topic_num 主题数量
     * @return int32_t =0：成功，其他：错误
     */
    int msgbus_subscribe(msgbus_channel_t channel, msgbus_user_t user_id, const msgbus_topic_t *topic_list, int topic_num);

    /**
     * @brief 使用句柄向消息总线订阅主题。
     *
     * 不同于 msgbus_subscribe 通过通道异步接收消息，本接口注册直接回调。
     * 回调在发布者线程中同步执行，业务侧应避免在回调中做阻塞操作。
     *
     * @param topic_list 主题列表
     * @param topic_num 主题数量
     * @param handler 消息到达时的处理回调
     * @param user_data 订阅时传入的上下文指针，会原样传给 handler；可为 NULL
     * @return int32_t =0：成功，其他：错误
     */
    int msgbus_subscribe_with_handler(const msgbus_topic_t *topic_list, int topic_num,
                                      msg_function_handler_t handler, void *user_data);

    /**
     * @brief 查询指定主题是否已被订阅。
     *
     * @param topic 主题
     * @return int =0：未被订阅，=1：已被订阅
     */
    int msgbus_topic_is_subscribed(msgbus_topic_t topic);

    /**
     * @brief 在当前总线所有订阅完成后，与其他总线同步主题列表。
     *
     * @return int32_t
     */
    int msgbus_sync(void);

    /**
     * @brief 向指定主题发布消息。
     *
     * @param topic 主题
     * @param data 消息数据
     * @param data_len 数据长度
     * @return int32_t
     */
    int msgbus_publish(msgbus_topic_t topic, const void *data, int data_len);

    /**
     * @brief 消息总线处理内部的系统消息，供外部线程等调用。
     *
     * @param msg 消息体
     * @param msg_data 单独用来传入消息数据，若使用msg的msg_data字段，则传NULL
     */
    void msgbus_system_msg_handler(msgbus_msg_t *msg, void *msg_data);

#ifdef __cplusplus
} /* __cplusplus */
#endif
#endif