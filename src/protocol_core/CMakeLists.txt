# 把拆包器和看门狗打成一个静态库，后面 Week 2/3/4 直接链接复用
add_library(protocol_core STATIC
    src/frame_codec.cpp
    src/payload.cpp
    src/watchdog.cpp
)
target_include_directories(protocol_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# 测试沿用顶层的检测器和警告配置，保证库和调用方一起检查。

# 单元测试 2：二进制拆包器测试
add_executable(test_frame_codec tests/test_frame_codec.cpp)
robolink_target(test_frame_codec)
target_link_libraries(test_frame_codec protocol_core GTest::gtest_main)
add_test(NAME FrameCodecTest COMMAND test_frame_codec)

# 单元测试 3：看门狗急停与退避恢复测试
add_executable(test_watchdog tests/test_watchdog.cpp)
robolink_target(test_watchdog)
target_link_libraries(test_watchdog protocol_core GTest::gtest_main)
add_test(NAME WatchdogTest COMMAND test_watchdog)
robolink_target(protocol_core)
