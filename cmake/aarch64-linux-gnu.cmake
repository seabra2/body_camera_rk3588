# 在 x86 电脑上交叉编译 RK3588（arm64）的程序：
#   cmake -B build-arm64 -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake
# libjpeg 等 arm64 的库放在别处时，用 -DCMAKE_FIND_ROOT_PATH=<目录> 指定。
# 编译器的 glibc 不能比板子上的新，否则程序在板子上无法运行。
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)

list(APPEND CMAKE_FIND_ROOT_PATH /usr/aarch64-linux-gnu)
# Debian 把 jconfig.h 这类和架构有关的头文件放在单独的目录，编译器只会自动查找自己的，不查这里
foreach(root IN LISTS CMAKE_FIND_ROOT_PATH)
  if(EXISTS "${root}/usr/include/aarch64-linux-gnu")
    string(APPEND CMAKE_C_FLAGS_INIT " -isystem ${root}/usr/include/aarch64-linux-gnu")
    string(APPEND CMAKE_CXX_FLAGS_INIT " -isystem ${root}/usr/include/aarch64-linux-gnu")
  endif()
endforeach()
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
