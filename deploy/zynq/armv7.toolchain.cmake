# ARMv7 交叉编译工具链（Zynq-7020, Vitis 2020.2 Windows 原生 GCC 9.2）
# 来源: docs/ZYNQ-BASELINE.md 第3节（llama.cpp 交叉编译实测配置）
# 用法: cmake -DCMAKE_TOOLCHAIN_FILE=deploy/zynq/armv7.toolchain.cmake ..
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR arm)

set(TOOLCHAIN_ROOT "D:/Xilinx/Vitis/2020.2/gnu/aarch32/nt/gcc-arm-linux-gnueabi")
set(CMAKE_SYSROOT "${TOOLCHAIN_ROOT}/cortexa9t2hf-neon-xilinx-linux-gnueabi")

set(CMAKE_C_COMPILER   "${TOOLCHAIN_ROOT}/bin/arm-linux-gnueabihf-gcc.exe")
set(CMAKE_CXX_COMPILER "${TOOLCHAIN_ROOT}/bin/arm-linux-gnueabihf-g++.exe")
set(CMAKE_AR           "${TOOLCHAIN_ROOT}/bin/arm-linux-gnueabihf-ar.exe")
set(CMAKE_RANLIB       "${TOOLCHAIN_ROOT}/bin/arm-linux-gnueabihf-ranlib.exe")
set(CMAKE_STRIP        "${TOOLCHAIN_ROOT}/bin/arm-linux-gnueabihf-strip.exe")

set(ARCH_FLAGS "-march=armv7-a -mfpu=neon -mfloat-abi=hard")
set(CMAKE_C_FLAGS_INIT   "${ARCH_FLAGS}")
set(CMAKE_CXX_FLAGS_INIT "${ARCH_FLAGS} -fno-rtti -fno-exceptions")

# sysroot 无 libstdc++.a：共享 libstdc++.so.6（板上 rootfs 已有 6.0.27）
set(CMAKE_EXE_LINKER_FLAGS_INIT "-Wl,-rpath-link,${CMAKE_SYSROOT}/usr/lib -Wl,-rpath-link,${CMAKE_SYSROOT}/lib")

set(CMAKE_FIND_ROOT_PATH ${CMAKE_SYSROOT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
