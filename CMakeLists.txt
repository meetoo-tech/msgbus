cmake_minimum_required(VERSION 3.16)
project(msgbus VERSION 0.1.0 LANGUAGES C CXX)

# ---- 构建选项 ----
option(MSGBUS_BUILD_CPP_ADAPTER "构建 C++ 适配层 msgbus" ON)
option(MSGBUS_USE_RBTREE "主题表使用红黑树实现（关闭则使用单链表）" ON)
option(MSGBUS_ENABLE_EXTERNAL_BUS "启用跨总线消息转发" ON)
option(MSGBUS_ENABLE_MEMORY_OPTIMIZATION "启用句柄映射表内存优化模式" OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# 生成位置无关代码，便于链接进 PIE 可执行文件或共享库
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

add_subdirectory(msgbus)

if(MSGBUS_BUILD_CPP_ADAPTER)
  add_subdirectory(c_plusplus_adapter)
endif()

