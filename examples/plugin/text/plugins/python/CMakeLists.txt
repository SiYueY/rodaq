cmake_minimum_required(VERSION 3.22)
project(Formatter LANGUAGES NONE)
find_package(Text CONFIG REQUIRED)
foreach(level IN ITEMS 0 1)
  plugin_add_library(format_python_${level} INTERFACE Text::Formatter TARGET_VERSION 1.${level}
    LANGUAGE PYTHON CLASS Formatter SOURCE formatter.py)
endforeach()
