# 第三方依赖路径解析（公开仓不含任何本机绝对路径）
#
# 解析优先级：
#   1) 命令行显式传入 -DBEAUTYPE_BOOST_INCLUDE_DIR=... -DBEAUTYPE_BOOST_STAGE_LIB=...
#   2) cmake/BuildPaths.local.cmake（本机私有文件，已被 .gitignore 忽略，模板见同目录 .example）
#   3) 环境变量 BOOST_ROOT（stage 库默认取 <BOOST_ROOT>/stage/lib）
#
# Boost 通过 beautype_boost 这个 INTERFACE 目标传向下游，避免 link_directories()
# 把目录注入到目录内后续所有目标（其作用域是目录级的，容易误伤）。

include("${CMAKE_CURRENT_LIST_DIR}/BuildPaths.local.cmake" OPTIONAL)

if(NOT BEAUTYPE_BOOST_INCLUDE_DIR AND DEFINED ENV{BOOST_ROOT})
  set(BEAUTYPE_BOOST_INCLUDE_DIR "$ENV{BOOST_ROOT}")
endif()
if(NOT BEAUTYPE_BOOST_STAGE_LIB AND DEFINED ENV{BOOST_ROOT})
  set(BEAUTYPE_BOOST_STAGE_LIB "$ENV{BOOST_ROOT}/stage/lib")
endif()

set(BEAUTYPE_BOOST_INCLUDE_DIR "${BEAUTYPE_BOOST_INCLUDE_DIR}" CACHE PATH
    "Boost 头文件根目录（其下应存在 boost/ 目录）")
set(BEAUTYPE_BOOST_STAGE_LIB "${BEAUTYPE_BOOST_STAGE_LIB}" CACHE PATH
    "Boost b2 静态库目录（x86 构建传 stage-x86/lib）")

if(NOT BEAUTYPE_BOOST_INCLUDE_DIR OR NOT BEAUTYPE_BOOST_STAGE_LIB)
  message(FATAL_ERROR
    "未找到 Boost 路径。任选一种方式指定后重新配置：\n"
    "  1) cmake -S . -B build -DBEAUTYPE_BOOST_INCLUDE_DIR=<boost 根目录> -DBEAUTYPE_BOOST_STAGE_LIB=<boost 根目录>/stage/lib\n"
    "  2) 设置环境变量 BOOST_ROOT=<boost 根目录>\n"
    "  3) 复制 cmake/BuildPaths.local.cmake.example 为 cmake/BuildPaths.local.cmake 并填写")
endif()

add_library(beautype_boost INTERFACE)
target_include_directories(beautype_boost INTERFACE "${BEAUTYPE_BOOST_INCLUDE_DIR}")
target_link_directories(beautype_boost INTERFACE "${BEAUTYPE_BOOST_STAGE_LIB}")

# 兼容既有变量名（多处 target_include_directories 直接引用）
set(BOOST_INCLUDE_DIR "${BEAUTYPE_BOOST_INCLUDE_DIR}")
set(BOOST_STAGE_LIB "${BEAUTYPE_BOOST_STAGE_LIB}")
