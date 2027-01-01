# 将纯内存状态机单独编译，单测可只链接它，完全不需要启动共享内存和网络。
add_library(pretrigger_buffer STATIC src/pretrigger_buffer.cpp)
target_include_directories(pretrigger_buffer PUBLIC include)
target_link_libraries(pretrigger_buffer PUBLIC ipc_core)
robolink_target(pretrigger_buffer)

# 复用 libhv 自带的单头文件 JSON 编码器，避免引入第二套网络运行时。
# 第三方头文件仅实现层可见，项目自己的两个库都保留警告和检测器。
add_library(blackbox_telemetry STATIC src/mcap_sink.cpp)
target_include_directories(blackbox_telemetry SYSTEM PRIVATE ${libhv_SOURCE_DIR}/include)
target_link_libraries(blackbox_telemetry PUBLIC pretrigger_buffer Threads::Threads PRIVATE foxglove_cpp)
robolink_target(blackbox_telemetry)

# 独立交付的测试文件就位后，重新配置即可自动纳入回归测试。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_blackbox_trigger.cpp")
    add_executable(test_blackbox_trigger tests/test_blackbox_trigger.cpp)
    target_link_libraries(test_blackbox_trigger PRIVATE blackbox_telemetry GTest::gtest_main)
    robolink_target(test_blackbox_trigger)
    add_test(NAME BlackboxTriggerTest COMMAND test_blackbox_trigger)
endif()
