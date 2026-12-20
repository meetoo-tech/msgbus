add_library(msgbus_core
  src/msgbus.c
)

if(MSGBUS_USE_RBTREE)
  target_sources(msgbus_core PRIVATE src/rbtree.c)
  target_compile_definitions(msgbus_core PRIVATE CONFIG_MSGBUS_RB_TREE_ENABLE)
endif()

if(MSGBUS_ENABLE_EXTERNAL_BUS)
  target_compile_definitions(msgbus_core PRIVATE CONFIG_MSGBUS_EXTERNAL_CHANNEL_ENABLE)
endif()

if(MSGBUS_ENABLE_MEMORY_OPTIMIZATION)
  target_compile_definitions(msgbus_core PRIVATE CONFIG_MSGBUS_MEMORY_OPTIMIZATION_ENABLE)
endif()

target_include_directories(msgbus_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/inc>
)

set_target_properties(msgbus_core PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS ON
)

add_library(msgbus::core ALIAS msgbus_core)
