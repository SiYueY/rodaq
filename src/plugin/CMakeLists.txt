cmake_minimum_required(VERSION 3.22)
project(Plugin VERSION 1.0.0 LANGUAGES C CXX)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(PkgConfig REQUIRED)
pkg_check_modules(PEAS REQUIRED IMPORTED_TARGET libpeas-2=2.0.7)
pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0>=2.74)
option(PLUGIN_PYTHON "Install Python author support" ON)
option(PLUGIN_TOOLS "Build deployment checker" ON)

get_filename_component(root "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(scripts "${root}/cmake/plugin")
set(resources "${CMAKE_INSTALL_DATADIR}/plugin")
set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/Plugin")
set(objects "${CMAKE_INSTALL_LIBDIR}/plugin")

add_library(plugin SHARED plugin_manager.cpp plugin_manifest.cpp plugin_activation.cpp
  plugin_instance.cpp plugin_registration.cpp event_loop.cpp)
add_library(Plugin::Plugin ALIAS plugin)
set_target_properties(plugin PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 1 EXPORT_NAME Plugin)
target_compile_features(plugin PRIVATE cxx_std_17)
include(GenerateExportHeader)
set_target_properties(plugin PROPERTIES C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN YES)
set(public_headers "${CMAKE_CURRENT_BINARY_DIR}/include")
generate_export_header(plugin EXPORT_MACRO_NAME PLUGIN_PUBLIC
  EXPORT_FILE_NAME "${public_headers}/plugin/visibility.h")
target_include_directories(plugin PUBLIC "$<BUILD_INTERFACE:${public_headers}>")
set(CMAKE_INSTALL_DEFAULT_COMPONENT_NAME Development)
install(FILES "${public_headers}/plugin/visibility.h" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/plugin")
target_include_directories(plugin PUBLIC "$<BUILD_INTERFACE:${root}/include>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(plugin PRIVATE PkgConfig::PEAS)
if(NOT PLUGIN_EXECUTABLE_SANITIZER)
  target_link_options(plugin PRIVATE LINKER:-z,defs)
endif()
target_compile_definitions(plugin PRIVATE PLUGIN_ENABLE_PYTHON=$<BOOL:${PLUGIN_PYTHON}>)
target_link_options(plugin PRIVATE
  "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/plugin_library.map")
set_property(TARGET plugin APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/plugin_library.map")

add_library(plugin_entry OBJECT plugin_entry.c)
add_library(Plugin::Entry ALIAS plugin_entry)
set_target_properties(plugin_entry PROPERTIES EXPORT_NAME Entry POSITION_INDEPENDENT_CODE ON)
target_include_directories(plugin_entry PRIVATE "${public_headers}" "${root}/include")
target_link_libraries(plugin_entry PRIVATE "$<BUILD_INTERFACE:PkgConfig::PEAS>")

if(PLUGIN_TOOLS)
  add_executable(plugin_check "${root}/tools/plugin/check_plugins.cpp" plugin_manifest.cpp)
  add_executable(Plugin::Check ALIAS plugin_check)
  set_target_properties(plugin_check PROPERTIES OUTPUT_NAME plugin-check EXPORT_NAME Check)
  target_include_directories(plugin_check PRIVATE "${root}/include" "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(plugin_check PRIVATE cxx_std_17)
  target_link_libraries(plugin_check PRIVATE PkgConfig::GLIB)
  install(TARGETS plugin_check EXPORT PluginTools RUNTIME COMPONENT Tools)
  install(EXPORT PluginTools NAMESPACE Plugin:: DESTINATION "${package_dir}" COMPONENT Tools)
  install(PROGRAMS "${root}/tools/plugin/package.sh" DESTINATION "${CMAKE_INSTALL_BINDIR}"
    RENAME plugin-pack COMPONENT Tools)
endif()

install(TARGETS plugin plugin_entry EXPORT PluginTargets
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT Runtime NAMELINK_COMPONENT Development
  OBJECTS DESTINATION "${objects}")
install(EXPORT PluginTargets NAMESPACE Plugin:: DESTINATION "${package_dir}")
install(DIRECTORY "${root}/include/plugin" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp")
install(FILES plugin_module.map DESTINATION "${objects}")
install(DIRECTORY "${scripts}/templates" DESTINATION "${resources}/cmake")
install(DIRECTORY "${root}/tools/plugin/" DESTINATION "${resources}/tools"
  FILES_MATCHING PATTERN "*.py" PATTERN "*.hpp" PATTERN "*.in" PATTERN "*.sh.in" EXCLUDE)
if(EXISTS "${root}/LICENSE")
  install(FILES "${root}/LICENSE" DESTINATION "${resources}/licenses" COMPONENT Runtime)
endif()
if(PLUGIN_PYTHON)
  if(EXISTS "${root}/third_party/libpeas/COPYING")
    install(FILES "${root}/third_party/libpeas/COPYING"
      DESTINATION "${resources}/licenses" RENAME libpeas-COPYING COMPONENT Runtime)
  endif()
  install(FILES "${PEAS_LIBDIR}/libpeas-2/loaders/libpythonloader.so"
    DESTINATION "${objects}/loaders/python" COMPONENT Runtime)
  install(DIRECTORY "${root}/python/plugin" DESTINATION "${resources}/python" COMPONENT Runtime FILES_MATCHING PATTERN "*.py")
endif()
configure_file("${root}/tools/plugin/plugin_run.sh.in" plugin-run @ONLY)
install(PROGRAMS "${CMAKE_CURRENT_BINARY_DIR}/plugin-run" DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT Runtime)
configure_package_config_file("${scripts}/PluginConfig.cmake.in" PluginConfig.cmake
  INSTALL_DESTINATION "${package_dir}" PATH_VARS resources objects)
write_basic_package_version_file(PluginConfigVersion.cmake COMPATIBILITY SameMajorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/PluginConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/PluginConfigVersion.cmake"
  "${scripts}/PluginBuild.cmake" "${scripts}/PluginInterface.cmake" DESTINATION "${package_dir}")

set_target_properties(plugin PROPERTIES PLUGIN_PYTHON "${PLUGIN_PYTHON}"
  PLUGIN_TOOLS "${root}/tools/plugin"
  PLUGIN_TEMPLATES "${scripts}/templates" PLUGIN_MODULE_MAP "${CMAKE_CURRENT_SOURCE_DIR}/plugin_module.map")
include("${scripts}/PluginBuild.cmake")
include("${scripts}/PluginInterface.cmake")

if(EXISTS "${root}/examples/plugin/README.md")
  install(DIRECTORY "${root}/examples/plugin" DESTINATION "${resources}/examples" COMPONENT Examples EXCLUDE_FROM_ALL
    PATTERN ".clang-format" EXCLUDE PATTERN "__pycache__" EXCLUDE)
  if(EXISTS "${root}/tests/plugin/contract.c")
    install(DIRECTORY "${root}/tests/plugin" DESTINATION "${resources}/tests" COMPONENT Tests EXCLUDE_FROM_ALL
      PATTERN ".clang-format" EXCLUDE PATTERN "__pycache__" EXCLUDE)
  endif()
endif()
