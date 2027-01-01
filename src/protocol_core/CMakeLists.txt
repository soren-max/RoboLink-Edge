# 把拆包器和看门狗打成一个静态库，后面 Week 2/3/4 直接链接复用
add_library(protocol_core STATIC
    src/frame_codec.cpp
    # 两版共用同一个静态库，保证同台比较使用相同的编译选项。
    src/zero_alloc_codec.cpp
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

# 板端采样需要符号和帧指针，库内的 CRC 和解析函数也要能还原调用栈。
target_compile_options(protocol_core PRIVATE "$<$<CONFIG:Release>:-O3;-g;-fno-omit-frame-pointer>")

# 独立提交的测试文件到位后，重新配置即可自动加入 CTest 和越界检测。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_zero_alloc_codec.cpp")
    add_executable(test_zero_alloc_codec tests/test_zero_alloc_codec.cpp)
    robolink_target(test_zero_alloc_codec)
    target_link_libraries(test_zero_alloc_codec PRIVATE protocol_core GTest::gtest_main)
    add_test(NAME ZeroAllocCodecTest COMMAND test_zero_alloc_codec)
endif()

# 模糊测试独立交付，源文件到位后重新配置即接入 CTest，用同一套检测器检查异常帧越界。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fuzz_codec.cpp")
    add_executable(test_fuzz_codec tests/test_fuzz_codec.cpp)
    robolink_target(test_fuzz_codec)
    target_link_libraries(test_fuzz_codec PRIVATE protocol_core GTest::gtest_main)
    add_test(NAME FuzzCodecTest COMMAND test_fuzz_codec)
endif()
