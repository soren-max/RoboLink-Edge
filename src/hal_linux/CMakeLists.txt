# 编译硬件抽象层静态库（串口 + epoll）
add_library(hal_linux STATIC
    src/serial_port.cpp
    src/epoll_loop.cpp
)
target_include_directories(hal_linux PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# 测试沿用顶层的检测器和警告配置，保证库和调用方一起检查。

add_executable(test_hal_linux tests/test_hal_linux.cpp)
robolink_target(test_hal_linux)
target_link_libraries(test_hal_linux hal_linux GTest::gtest_main util)  # util 提供 openpty
add_test(NAME HalLinuxTest COMMAND test_hal_linux)
robolink_target(hal_linux)
