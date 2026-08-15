cmake_minimum_required(VERSION 3.10)
project(WiscKeyDB)

# 1. 强制使用 C++17 工业标准
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED True)

# 2.动态控制编译模式（解耦 ASan 与 -O3 的物理冲突）
option(ENABLE_ASAN "是否启用 AddressSanitizer 内存无死角诊断" ON)

# 开启严格警告选项，培养良好代码边界
add_compile_options(-Wall -Wextra)

if(ENABLE_ASAN)
    message(STATUS "[CMake] AddressSanitizer 诊断模式激活 (-O1 + 保留栈帧 + 调试符号)")
    # -fno-omit-frame-pointer: 强制保留栈帧指针，ASan 打印精准行号的灵魂
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer -g -O1)
    add_link_options(-fsanitize=address)
else()
    message(STATUS "[CMake] WSL2 生产释放模式激活 (-O3 极限优化)")
    add_compile_options(-O3)
endif()

# 3. 规定可执行文件的输出路径
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)

# 4. 包含头文件路径
include_directories(src)
include_directories(third_party)

# 5. 声明编译目标 (将全新的 db_bench 完美并入 cmd/ 家族体系)
add_executable(db_bench cmd/db_bench.cpp
    src/RaftLogEngine.h
    src/RaftStorageAdapter.h) #  压测工具并入编译目标！

# 6. 【Linux 核心补丁】：查找系统原生多线程依赖库
find_package(Threads REQUIRED)

# 7. 为所有编译目标绑定多线程依赖
target_link_libraries(db_bench PRIVATE Threads::Threads) #  压测工具绑定线程库

# 8. 【WSL2 兼容性补丁】：防止老版本 GCC 在使用 std::filesystem 时链接报错
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9.0)
    target_link_libraries(db_bench PRIVATE stdc++fs)
endif()

# Windows 平台特供保留（向下兼容网络库）
if(WIN32)
    target_link_libraries(db_bench PRIVATE ws2_32)
endif()