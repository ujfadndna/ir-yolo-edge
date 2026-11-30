# ir_infer 交叉编译（Windows 原生 Vitis 2020.2 GCC 9.2，工具链见 armv7.toolchain.cmake）
# 用法（仓库根目录）:
#   cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=deploy/zynq/armv7.toolchain.cmake -DIRNCNN_BUILD=build/ncnn-arm -DIRNCNN_SRC=third_party/ncnn-20261020 -B build/ir-infer -S deploy/zynq
#   cmake --build build/ir-infer
cmake_minimum_required(VERSION 3.13)
project(ir_infer CXX)

set(IRNCNN_BUILD "" CACHE PATH "ncnn ARM build dir (build/ncnn-arm)")
set(IRNCNN_SRC "" CACHE PATH "ncnn source dir (third_party/ncnn-20261020)")

add_executable(ir_infer ir_infer.cpp decode.cpp pl_dma.cpp pl_path.cpp pl_full.cpp v4l2_cap.cpp)
add_executable(test_pl_full test_pl_full.cpp pl_full.cpp)
target_link_libraries(test_pl_full PRIVATE pthread)
target_compile_options(test_pl_full PRIVATE -O2 -std=c++14)

target_include_directories(ir_infer PRIVATE
    "${IRNCNN_SRC}/src"
    "${IRNCNN_BUILD}/src"
)

target_link_libraries(ir_infer PRIVATE
    "${IRNCNN_BUILD}/src/libncnn.a"
    pthread
)

target_compile_options(ir_infer PRIVATE -O2 -std=c++14 -fno-rtti -fno-exceptions)