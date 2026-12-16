cmake_minimum_required(VERSION 3.16)
project(spdlog_probe LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 走 dva::spdlog 接口目标：路径与宏的唯一事实源在 dva/third_party/spdlog.cmake
include("${CMAKE_CURRENT_LIST_DIR}/../../spdlog.cmake")

add_executable(spdlog_probe probe.cpp)
target_link_libraries(spdlog_probe PRIVATE dva::spdlog)
if(MSVC)
    target_compile_options(spdlog_probe PRIVATE /W4 /utf-8 /permissive-)
else()
    target_compile_options(spdlog_probe PRIVATE -Wall -Wextra -Wpedantic)
endif()

enable_testing()
add_test(NAME spdlog.probe COMMAND spdlog_probe)
