cmake_minimum_required(VERSION 3.25)
project(X2IOS LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_library(x2runtime STATIC runtime/src/x2_runtime.c)
target_include_directories(x2runtime PUBLIC runtime/include)

# iOS cross builds produce static libraries only; unit tests build only on hosts that can run them
if(NOT CMAKE_CROSSCOMPILING)
  enable_testing()
  add_executable(x2_smoke tests/runtime/smoke.c)
  target_link_libraries(x2_smoke PRIVATE x2runtime)
  add_test(NAME runtime.smoke COMMAND x2_smoke)
endif()
