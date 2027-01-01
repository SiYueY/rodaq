cmake_minimum_required(VERSION 3.22)
project(Text LANGUAGES C)
include(GNUInstallDirs)
include(GenerateExportHeader)
find_package(Plugin CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(OBJECT REQUIRED IMPORTED_TARGET gobject-2.0)

add_library(text SHARED formatter.c)
set_target_properties(text PROPERTIES C_VISIBILITY_PRESET hidden SOVERSION 1 EXPORT_NAME Services)
generate_export_header(text EXPORT_MACRO_NAME TEXT_PUBLIC
  EXPORT_FILE_NAME "${CMAKE_CURRENT_BINARY_DIR}/include/text/visibility.h")
target_include_directories(text PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(text PRIVATE PkgConfig::OBJECT PUBLIC Plugin::Plugin)
plugin_install_headers(text)
foreach(input IN ITEMS formatter.h formatter.c registration.c adapter.cpp.in stateless.c)
  set_property(TARGET text APPEND PROPERTY PLUGIN_INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/${input}")
endforeach()
install(TARGETS text EXPORT TextTargets)
install(EXPORT TextTargets NAMESPACE Text:: DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Text")
plugin_install_file(text "${CMAKE_CURRENT_BINARY_DIR}/include/text/visibility.h"
  "${CMAKE_INSTALL_INCLUDEDIR}/text")
plugin_install_file(text TextConfig.cmake "${CMAKE_INSTALL_LIBDIR}/cmake/Text")

foreach(level IN ITEMS 0 1)
  add_library(text_bridge_${level} OBJECT registration.c)
  set_target_properties(text_bridge_${level} PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_definitions(text_bridge_${level} PRIVATE TEXT_MINOR=${level})
  target_link_libraries(text_bridge_${level} PRIVATE text PkgConfig::OBJECT)
  set(dest "${CMAKE_INSTALL_LIBDIR}/text/${level}")
  install(FILES "$<TARGET_OBJECTS:text_bridge_${level}>" DESTINATION "${dest}" RENAME registration.o)
  install(FILES adapter.cpp.in stateless.c DESTINATION "${dest}")
endforeach()

get_target_property(python Plugin::Plugin PLUGIN_PYTHON)
if(NOT python)
  plugin_verify_package(text text_bridge_0 text_bridge_1)
  return()
endif()
find_program(scanner g-ir-scanner REQUIRED)
find_program(compiler g-ir-compiler REQUIRED)
add_custom_command(OUTPUT Text-1.0.typelib Text-1.0.gir
  COMMAND "${scanner}" --no-libtool --quiet --warn-all --namespace=Text --nsversion=1.0
    --include=GObject-2.0 --pkg=gobject-2.0 --identifier-prefix=Text --symbol-prefix=text
    -I${CMAKE_CURRENT_BINARY_DIR}/include --library=text --library-path=$<TARGET_FILE_DIR:text>
    "${CMAKE_CURRENT_SOURCE_DIR}/formatter.h" -o Text-1.0.gir
  COMMAND "${compiler}" Text-1.0.gir -o Text-1.0.typelib
  DEPENDS text formatter.h VERBATIM)
add_custom_target(text_typelib ALL DEPENDS Text-1.0.typelib Text-1.0.gir)
set_property(TARGET text PROPERTY PLUGIN_METADATA
  "${CMAKE_CURRENT_BINARY_DIR}/Text-1.0.gir" "${CMAKE_CURRENT_BINARY_DIR}/Text-1.0.typelib")
plugin_install_file(text text_formatter.py "${CMAKE_INSTALL_DATADIR}/plugin/python")
plugin_verify_package(text text_bridge_0 text_bridge_1 text_typelib)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/Text-1.0.gir" DESTINATION "${CMAKE_INSTALL_DATADIR}/gir-1.0")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/Text-1.0.typelib" DESTINATION "${CMAKE_INSTALL_LIBDIR}/girepository-1.0")
