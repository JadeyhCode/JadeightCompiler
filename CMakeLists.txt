cmake_minimum_required(VERSION 3.22)
project(JadeightCompiler C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBFFI REQUIRED libffi)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

set(JADEIGHT_ASM_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../JadeightAbstractionCode)
set(JADEIGHT_VM_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../Jadeight2ReWrite)

# ---------- j8c：Jadeight C 风格编译器（协议 / ECS / 优化） ----------
# 目标 ISA = ISA v3（合并式指令集，定义在 Jadeight2ReWrite/isa.hpp）
add_executable(j8c
    src/driver.cpp
    src/lexer.cpp
    src/parser.cpp
    src/sema.cpp
    src/optimize.cpp
    src/codegen.cpp
    src/aot.cpp
)
target_include_directories(j8c PRIVATE src ${JADEIGHT_ASM_DIR} ${JADEIGHT_VM_DIR})
target_compile_options(j8c PRIVATE -Wall -Wextra -Wno-unused-parameter)
# AOT 链接时要用到的 C 运行时源码目录
target_compile_definitions(j8c PRIVATE J8_RUNTIME_DIR="${CMAKE_CURRENT_SOURCE_DIR}/runtime")
target_compile_definitions(j8c PRIVATE J8_STDLIB_A="${CMAKE_CURRENT_BINARY_DIR}/libj8std.a")

# ---------- j8run：在 ISA v3 VM 上运行 .bc 模块的宿主运行器 ----------
add_executable(j8run runtime/j8run.cpp)
target_include_directories(j8run PRIVATE ${JADEIGHT_VM_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(j8run PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(j8run PRIVATE ${LIBFFI_LIBRARIES} dl Threads::Threads)
# 产物瘦身：去掉未用段 + 符号表（Release 下不影响性能）
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    target_link_options(j8run PRIVATE -Wl,--gc-sections -s)
    target_link_options(j8c PRIVATE -Wl,--gc-sections -s)
endif()

# ---------- Jadeight 标准库：原生 FFI 库（Jadure v2 + TinyVG C） ----------
# 源码头位于 src/driver.cpp 的 kBuiltin（<jadure.h>/<tvg.h>）；
# 这里构建 C ABI 实现，供 j8run 动态加载（libj8std.so）与 AOT 静态链接（libj8std.a）。
set(JADURE_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../Jadure)
set(TINYVG_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../TinyVG/c/src)
set(J8STD_SOURCES
    stdlib/jadure_ffi.cpp
    ${JADURE_SRC_DIR}/jadure.cpp
    ${TINYVG_SRC_DIR}/tvg.c)
add_library(j8std_objs OBJECT ${J8STD_SOURCES})
set_target_properties(j8std_objs PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(j8std_objs PRIVATE stdlib ${JADURE_SRC_DIR} ${TINYVG_SRC_DIR})
target_compile_definitions(j8std_objs PRIVATE USE_LUT=0 USE_THREADS=0 ZIG_POW=0)
target_compile_options(j8std_objs PRIVATE -Wall -Wextra -Wno-unused-parameter)
set_source_files_properties(${TINYVG_SRC_DIR}/tvg.c PROPERTIES COMPILE_OPTIONS "-ffp-contract=off;-fno-fast-math")
add_library(j8std SHARED $<TARGET_OBJECTS:j8std_objs>)
set_target_properties(j8std PROPERTIES OUTPUT_NAME j8std LINKER_LANGUAGE CXX)
target_link_libraries(j8std PRIVATE ZLIB::ZLIB Threads::Threads m)
add_library(j8std_static STATIC $<TARGET_OBJECTS:j8std_objs>)
set_target_properties(j8std_static PROPERTIES OUTPUT_NAME j8std)
target_compile_definitions(j8run PRIVATE J8_STDLIB_DIR="${CMAKE_CURRENT_BINARY_DIR}")
add_dependencies(j8c j8std_static)
add_dependencies(j8run j8std)

add_custom_target(tools DEPENDS j8c j8run)
