cmake_minimum_required(VERSION 3.22)
project(Demo LANGUAGES C)
find_package(Scalar CONFIG REQUIRED)
plugin_add_interface(Math PACKAGE Demo VERSION 1.0 ID com.example.demo.Math
  ERROR_TYPE plugin::PluginError PYTHON_SUPPORT "from demo_errors import convert, translate_error"
  INSTANCE SHARED INDEX 1 API include/demo/math.h)
plugin_add_interface(Flow PACKAGE Demo VERSION 1.0 ID com.example.demo.Flow
  ERROR_TYPE plugin::PluginError PYTHON_SUPPORT "from demo_errors import convert, translate_error"
  INSTANCE INDEPENDENT INDEX 2 API include/demo/flow.h OBJECT_HEADER input.h OBJECTS DemoInput)
target_sources(demo_services PRIVATE input.c)
target_link_libraries(demo_services PRIVATE Scalar::Services)
set_property(TARGET demo_services APPEND PROPERTY PLUGIN_GI_HEADERS "${CMAKE_CURRENT_SOURCE_DIR}/input.h")
include(GNUInstallDirs)
get_target_property(python Plugin::Plugin PLUGIN_PYTHON)
if(python)
  plugin_install_file(demo_services demo_errors.py "${CMAKE_INSTALL_DATADIR}/plugin/python")
endif()
