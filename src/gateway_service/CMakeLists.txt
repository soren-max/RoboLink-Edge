# 只在服务实现里引入 libhv 头文件，避免把网络库的宏扩散到串口代码。
add_library(gateway_service STATIC src/control_arbiter.cpp src/northbound_server.cpp)
target_include_directories(gateway_service PUBLIC include)
target_include_directories(gateway_service SYSTEM PRIVATE ${libhv_SOURCE_DIR}/include)
target_link_libraries(gateway_service PUBLIC protocol_core hal_linux ipc_core Threads::Threads PRIVATE hv_static)
robolink_target(gateway_service)

# 独立测试源交付后自动接入，先构建核心库时无需占位文件。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_arbiter.cpp")
    add_executable(test_arbiter tests/test_arbiter.cpp)
    target_link_libraries(test_arbiter PRIVATE gateway_service GTest::gtest_main)
    robolink_target(test_arbiter)
    add_test(NAME ArbiterTest COMMAND test_arbiter)
endif()
