# 纯头文件库（INTERFACE），后面网关进程和黑匣子进程直接 include 即可
add_library(ipc_core INTERFACE)
target_include_directories(ipc_core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(ipc_core INTERFACE rt)  # 链接 POSIX 实时库（shm_open）

# 测试沿用顶层的检测器和警告配置，保证库和调用方一起检查。

add_executable(test_shm_ring_buffer tests/test_shm_ring_buffer.cpp)
robolink_target(test_shm_ring_buffer)
target_link_libraries(test_shm_ring_buffer ipc_core GTest::gtest_main)
add_test(NAME ShmRingBufferTest COMMAND test_shm_ring_buffer)
