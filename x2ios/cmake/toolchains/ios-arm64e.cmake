# Cross-compile to iOS arm64e in WSL (or arm64: -DX2_IOS_ARCH=arm64).
# Uses a builder environment with LLVM 22 + iPhoneOS26.0.sdk by default; environment variables override it.
set(CMAKE_SYSTEM_NAME Darwin)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(X2_ENV "$ENV{X2_ENV}")
if(NOT X2_ENV)
  set(X2_ENV /home/builder/nxnative-builder-env)
endif()
set(X2_LLVM_BIN "${X2_ENV}/llvm22/usr/lib/llvm-22/bin")
set(X2_IOS_SDK "${X2_ENV}/sdks/source/iPhoneOS26.0.sdk")
if(NOT X2_IOS_ARCH)
  set(X2_IOS_ARCH arm64e)
endif()
if(NOT X2_IOS_MIN)
  set(X2_IOS_MIN 26.0)
endif()

set(CMAKE_C_COMPILER "${X2_LLVM_BIN}/clang")
set(CMAKE_CXX_COMPILER "${X2_LLVM_BIN}/clang++")
set(CMAKE_AR "${X2_LLVM_BIN}/llvm-ar" CACHE FILEPATH "")
set(CMAKE_RANLIB "${X2_LLVM_BIN}/llvm-ranlib" CACHE FILEPATH "")
set(CMAKE_SYSROOT "${X2_IOS_SDK}")

set(X2_TARGET "${X2_IOS_ARCH}-apple-ios${X2_IOS_MIN}")
set(CMAKE_C_COMPILER_TARGET "${X2_TARGET}")
set(CMAKE_CXX_COMPILER_TARGET "${X2_TARGET}")

# Not yet on the ld64.lld link path: try_compile builds a static library only
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
