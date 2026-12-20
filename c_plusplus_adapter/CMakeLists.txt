find_package(Threads REQUIRED)

add_library(msgbus
  msgbus.cpp
  msgbus_manager.cpp
  msgbus_unix_socket_transport.cpp
)

target_compile_features(msgbus PUBLIC cxx_std_17)

target_include_directories(msgbus
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
)

target_link_libraries(msgbus
  PUBLIC
    msgbus_core
    Threads::Threads
)
