# 保持压测进程独立，避免网关后台线程的分配和 CPU 时间混入统计。
add_executable(bench_protocol bench_protocol.cpp)
target_link_libraries(bench_protocol PRIVATE protocol_core Threads::Threads)
robolink_target(bench_protocol)
# 优化级别与协议库一致，保留调试信息和帧指针供 Linux perf 回溯。
target_compile_options(bench_protocol PRIVATE "$<$<CONFIG:Release>:-O3;-g;-fno-omit-frame-pointer>")
