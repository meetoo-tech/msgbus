#ifndef __MSGBUS_PORT_H__
#define __MSGBUS_PORT_H__

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(__unix__) || defined(__APPLE__) || defined(__NuttX__)
#define MBUS_DEBUG printf
#define MBUS_ERROR printf
#define MBUS_REALLOC realloc
#define MBUS_MALLOC malloc
#define MBUS_FREE free
#else
#error "NonIX API not supported"
#endif

#define MBUS_ASSERT(_cond)                                           \
    do                                                               \
    {                                                                \
        if (!(_cond))                                                \
        {                                                            \
            MBUS_ERROR("MBUS_ASSERT:%s %d\r\n", __func__, __LINE__); \
        }                                                            \
    } while (0)

#endif