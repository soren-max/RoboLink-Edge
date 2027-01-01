# 保持压测进程独立，避免网关后台线程的分配和 CPU 时间混入统计。
add_executable(bench_protocol bench_protocol.cpp)
target_link_libraries(bench_protocol PRIVATE protocol_core Threads::Threads)
robolink_target(bench_protocol)
# 优化级别与协议库一致，保留调试信息和帧指针供 Linux perf 回溯。
target_compile_options(bench_protocol PRIVATE "$<$<CONFIG:Release>:-O3;-g;-fno-omit-frame-pointer>")

# 纯引擎只依赖协议定义，测试可传入虚拟时间，无需打开 Linux 串口。
add_library(fault_engine STATIC src/fault_engine.cpp)
target_include_directories(fault_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(fault_engine PUBLIC protocol_core)
robolink_target(fault_engine)

# 代理单独链接硬件抽象层，复用非阻塞发送队列和定时器，不改变旧程序。
add_executable(serial_fault_injector serial_fault_injector.cpp)
target_link_libraries(serial_fault_injector PRIVATE fault_engine hal_linux)
robolink_target(serial_fault_injector)

# 单测文件独立交付，到位后重新配置即可加入相同的检测器和 CTest 门禁。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fault_engine.cpp")
    add_executable(test_fault_engine tests/test_fault_engine.cpp)
    target_link_libraries(test_fault_engine PRIVATE fault_engine GTest::gtest_main)
    robolink_target(test_fault_engine)
    add_test(NAME FaultEngineTest COMMAND test_fault_engine)
endif()

# 独立进程隔离网关线程的调度和常驻内存，统一继承共享内存依赖与警告、检测器配置。
foreach(bench IN ITEMS bench_ipc_compare soak_test)
    add_executable(${bench} ${bench}.cpp)
    target_link_libraries(${bench} PRIVATE ipc_core Threads::Threads)
    robolink_target(${bench})
    # 与协议基准采用相同优化级别，保留帧指针方便在板端用 perf 定位热点。
    target_compile_options(${bench} PRIVATE "$<$<CONFIG:Release>:-O3;-g;-fno-omit-frame-pointer>")
endforeach()
# 烤机直接走生产协议库，避免复制一份编解码实现导致测试和真实路径偏离。
target_link_libraries(soak_test PRIVATE protocol_core)
