cmake_minimum_required(VERSION 3.22)
project(Formatter LANGUAGES CXX)
find_package(Text CONFIG REQUIRED)
foreach(level IN ITEMS 0 1)
  plugin_add_library(format_cpp_${level} INTERFACE Text::Formatter TARGET_VERSION 1.${level}
    CLASS Formatter HEADER formatter.hpp)
endforeach()
