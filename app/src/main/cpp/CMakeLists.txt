cmake_minimum_required(VERSION 3.22.1)
project("vcrexx_native")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(vcrexx_native SHARED vcrexx_native.cpp)
find_library(log-lib log)
target_link_libraries(vcrexx_native ${log-lib})
