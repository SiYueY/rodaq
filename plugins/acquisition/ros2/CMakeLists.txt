cmake_minimum_required(VERSION 3.22)
project(rodaq_ros2_acquisition VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(PROJECT_IS_TOP_LEVEL)
    # Official source bundles carry the same private build policy as the main tree.
    set(_rodaq_quality_dir "${CMAKE_CURRENT_SOURCE_DIR}")
    if(NOT EXISTS "${_rodaq_quality_dir}/RoDAQQuality.cmake")
        set(_rodaq_quality_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../../cmake")
    endif()
    option(RODAQ_WARNINGS_AS_ERRORS "Treat project compiler warnings as errors" OFF)
    include("${_rodaq_quality_dir}/RoDAQQuality.cmake")
    include("${_rodaq_quality_dir}/RoDAQWarnings.cmake")
endif()

if(NOT TARGET rodaq::plugin OR NOT TARGET rodaq::ros2_support)
    find_package(RoDAQ REQUIRED CONFIG COMPONENTS ros2_support)
endif()
if(NOT TARGET nlohmann_json::nlohmann_json)
    find_package(nlohmann_json REQUIRED CONFIG)
endif()
find_package(rclcpp REQUIRED)

add_library(rodaq_ros2_config STATIC config.cpp)
rodaq_enable_project_warnings(rodaq_ros2_config)
target_link_libraries(rodaq_ros2_config PUBLIC rodaq::ros2_support
    PRIVATE rclcpp::rclcpp nlohmann_json::nlohmann_json)
target_include_directories(rodaq_ros2_config PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# Shared private source helper, bundled with isolated official plugin sources.
set(RODAQ_STRICT_JSON_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../internal")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/strict_json.hpp")
    set(RODAQ_STRICT_JSON_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
endif()
if(NOT EXISTS "${RODAQ_STRICT_JSON_INCLUDE_DIR}/strict_json.hpp")
    message(FATAL_ERROR "Official plugin source requires private strict_json.hpp")
endif()
target_include_directories(rodaq_ros2_config PRIVATE "${RODAQ_STRICT_JSON_INCLUDE_DIR}")

add_library(rodaq_ros2_runtime STATIC runtime.cpp subscription.cpp native_resources.cpp)
rodaq_enable_project_warnings(rodaq_ros2_runtime)
target_link_libraries(rodaq_ros2_runtime PUBLIC rodaq_ros2_config rclcpp::rclcpp
    PRIVATE nlohmann_json::nlohmann_json)

add_library(rodaq_ros2_acquisition SHARED plugin.cpp)
rodaq_enable_project_warnings(rodaq_ros2_acquisition)
target_link_libraries(rodaq_ros2_acquisition PRIVATE rodaq_ros2_runtime)
rodaq_register_plugin(rodaq_ros2_acquisition
    PLUGIN_ID "com.rodaq.acquisition.ros2" PLUGIN_NAME "RoDAQ ROS 2 Acquisition" PLUGIN_VERSION "1.0.0")
