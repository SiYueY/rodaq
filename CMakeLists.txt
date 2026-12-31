cmake_minimum_required(VERSION 3.22)
project(RoDAQ LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
include(cmake/RoDAQQuality.cmake)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
