cmake_minimum_required(VERSION 3.22)
project(Analysis LANGUAGES C)
include(GNUInstallDirs)
find_package(Plugin CONFIG REQUIRED)
plugin_add_interface(Statistics PACKAGE Analysis VERSION 1.0 INDEX 1 INSTANCE INDEPENDENT
  ID com.example.analysis.Statistics API include/analysis/statistics.h SLOTS 10
  ERROR_TYPE plugin::PluginError PYTHON_SUPPORT "from analysis_errors import convert, translate_error"
  OBJECT_HEADER samples.h OBJECTS AnalysisSamples PAIR analysis::Bounds)
target_sources(analysis_services PRIVATE samples.c)
set_property(TARGET analysis_services APPEND PROPERTY PLUGIN_GI_HEADERS "${CMAKE_CURRENT_SOURCE_DIR}/samples.h")
get_target_property(python Plugin::Plugin PLUGIN_PYTHON)
if(python)
  plugin_install_file(analysis_services analysis_errors.py "${CMAKE_INSTALL_DATADIR}/plugin/python")
endif()
