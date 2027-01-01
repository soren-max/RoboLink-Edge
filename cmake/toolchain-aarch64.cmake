# 声明目标系统和架构，使 CMake 进入交叉编译模式，避免把板端程序当作主机程序运行。
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

# 使用同一 GNU 工具链的 C 和 C++ 驱动，保证启动文件、运行库和 ABI 一致。
set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)

# sysroot 是目标板根文件系统的开发副本，需要包含头文件、链接库和启动文件。
# 厂商 SDK 可传入 -DCMAKE_SYSROOT=/opt/board/sysroot，CMake 会传递 --sysroot。
# Debian 多架构工具链自带默认搜索布局，不能把架构子目录强制当成完整根目录。
if(CMAKE_SYSROOT)
    list(PREPEND CMAKE_FIND_ROOT_PATH "${CMAKE_SYSROOT}")
else()
    list(APPEND CMAKE_FIND_ROOT_PATH "/usr/aarch64-linux-gnu")
endif()
list(REMOVE_DUPLICATES CMAKE_FIND_ROOT_PATH)

# 生成器等程序必须在构建主机执行。头文件、库和包配置只在目标根下查找，
# 避免误用主机 x86_64 库造成链接格式错误，或混用不同架构的结构体定义。
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# 在仓库根目录使用独立构建目录，防止复用本机编译器缓存。
# cmake -S . -B /tmp/robolink_arm64_smoke -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake
# cmake --build /tmp/robolink_arm64_smoke --target protocol_core test_shm_ring_buffer hal_linux -j
# ipc_core 为纯头文件接口库，通过交叉编译其使用者 test_shm_ring_buffer 验证，主机不运行该程序。
# 顶层配置还会查找目标版 GTest 并获取第三方依赖。若 Foxglove 配置位于构建目录，
# 可通过 -DCMAKE_FIND_ROOT_PATH=/tmp/robolink_arm64_smoke/_deps/foxglove_sdk-src 指定包根。
# 顶层固定下载的 Foxglove 二进制仅适用 x86_64，核心库冒烟不链接该二进制。
