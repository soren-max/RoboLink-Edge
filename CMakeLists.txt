cmake_minimum_required(VERSION 3.16...3.28)
project(RoboLinkEdge LANGUAGES C CXX)

# 统一保留优化和调试符号，便于在板端分析崩溃栈，同时尊重命令行配置。
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "构建类型" FORCE)
endif()
option(ENABLE_ASAN "检查越界和未定义行为" OFF)
find_package(Threads REQUIRED)
find_package(GTest REQUIRED)
enable_testing()

# 用目标属性隔离警告和检测器，避免第三方子目录继承本项目的编译参数。
function(robolink_target target)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    if(ENABLE_ASAN)
        target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    endif()
endfunction()

# 固定上游标签，只保留事件循环与 HTTP/WS，静态链接减少板端部署依赖。
include(FetchContent)
foreach(flag BUILD_SHARED BUILD_EXAMPLES BUILD_UNITTEST WITH_OPENSSL WITH_CURL WITH_NGHTTP2 WITH_MQTT)
    set(${flag} OFF CACHE BOOL "关闭未用组件" FORCE)
endforeach()
foreach(flag BUILD_STATIC WITH_EVPP WITH_HTTP WITH_HTTP_SERVER WITH_HTTP_CLIENT)
    set(${flag} ON CACHE BOOL "启用网关组件" FORCE)
endforeach()
FetchContent_Declare(libhv GIT_REPOSITORY https://github.com/ithewei/libhv.git
    GIT_TAG v1.3.4 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(libhv)

# 串口模拟器只依赖协议与硬件抽象，网关额外使用共享内存和网络控制面。
add_subdirectory(src/protocol_core)
# 基准只链接协议库，方便在 Linux 上单独采集两条路径的性能数据。
add_subdirectory(src/fault_and_bench)
add_subdirectory(src/ipc_core)
add_subdirectory(src/hal_linux)
add_subdirectory(src/gateway_service)
add_executable(mock_mcu_sim src/app/mock_mcu_sim.cpp)
target_link_libraries(mock_mcu_sim PRIVATE protocol_core hal_linux)
robolink_target(mock_mcu_sim)
add_executable(gateway_daemon src/app/gateway_daemon.cpp)
target_link_libraries(gateway_daemon PRIVATE gateway_service)
robolink_target(gateway_daemon)

# 固定官方 Linux x86_64 发布包和校验值，避免下载损坏或同名包被替换。
# 旧版 CMake 尚不支持解压时间选项，保留原项目的最低版本兼容性。
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    set(foxglove_timestamp DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
endif()
FetchContent_Declare(foxglove_sdk
    ${foxglove_timestamp}
    URL "https://github.com/foxglove/foxglove-sdk/releases/download/sdk%2Fv0.35.0/foxglove-v0.35.0-cpp-x86_64-unknown-linux-gnu.zip"
    URL_HASH SHA256=3c2cfbbf88c5d0ba5a59ed42710f3dda3800baafd5e5801875e4fe77abf2f54a)
FetchContent_MakeAvailable(foxglove_sdk)
# 包内 lib/cmake 提供导入函数，只编译 C++ 包装层，板端无需安装 Rust 或 ROS。
find_package(foxglove-sdk CONFIG REQUIRED HINTS "${foxglove_sdk_SOURCE_DIR}" NO_DEFAULT_PATH)
foxglove_sdk_add_cpp_library(foxglove_cpp TYPE STATIC)

# 黑匣子独立消费共享内存，磁盘或网络出错时不影响网关的串口控制循环。
add_subdirectory(src/blackbox_telemetry)
add_executable(blackbox_recorder src/app/blackbox_recorder.cpp)
target_link_libraries(blackbox_recorder PRIVATE blackbox_telemetry)
robolink_target(blackbox_recorder)
