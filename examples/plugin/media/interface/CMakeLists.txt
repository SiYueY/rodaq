cmake_minimum_required(VERSION 3.22)
project(Media LANGUAGES C)
include(GNUInstallDirs)
if(NOT TARGET Plugin::Plugin)
  find_package(Plugin CONFIG REQUIRED)
endif()
set(common PACKAGE Media VERSION 2.2 VERSIONS 0 1 2 ERRORS 11 10 15 14 13 16 ERROR_TYPE media::Error
  CONSUMER_ERROR media::Error PYTHON_SUPPORT "from media_support import convert, translate_error"
  OBJECT_HEADER objects.h OBJECTS MediaPacket MediaOutput MediaRequest MediaStream)
plugin_add_interface(Calculator ${common} ID com.example.media.Calculator INDEX 1
  INSTANCE SHARED API include/media/calculator.h SINCE 0,1,2)
plugin_add_interface(DataProcessor ${common} ID com.example.media.DataProcessor INDEX 2
  INSTANCE INDEPENDENT API include/media/data_processor.h SINCE 0,1)
plugin_add_interface(AsyncService ${common} ID com.example.media.AsyncService INDEX 3 CONTEXT media::Context
  PREPARE_HEADER prepare.h
  INSTANCE INDEPENDENT API include/media/async_service.h SINCE 0,1)
plugin_add_interface(EventSource ${common} ID com.example.media.EventSource INDEX 4 CONTEXT media::Context
  PREPARE_HEADER prepare.h
  INSTANCE INDEPENDENT API include/media/event_source.h SINCE 0,0,1)
find_package(Threads REQUIRED)
target_link_libraries(media_services PRIVATE Threads::Threads)
target_sources(media_services PRIVATE packet.c request.c stream.c)
set_property(TARGET media_services APPEND PROPERTY PLUGIN_GI_HEADERS "${CMAKE_CURRENT_SOURCE_DIR}/objects.h")
get_target_property(python Plugin::Plugin PLUGIN_PYTHON)
if(python)
  plugin_install_file(media_services media_support.py "${CMAKE_INSTALL_DATADIR}/plugin/python")
endif()
