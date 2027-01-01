find_package(PkgConfig REQUIRED)
pkg_check_modules(OBJECT REQUIRED IMPORTED_TARGET gobject-2.0)
add_library(test_contract SHARED contract.c)
set_target_properties(test_contract PROPERTIES C_VISIBILITY_PRESET default)
target_link_libraries(test_contract PRIVATE Plugin::Plugin PkgConfig::OBJECT)
add_library(counter MODULE counter.c $<TARGET_OBJECTS:plugin_entry>)
target_link_libraries(counter PRIVATE Plugin::Plugin test_contract PkgConfig::OBJECT)
target_link_options(counter PRIVATE "LINKER:--version-script=${PROJECT_SOURCE_DIR}/src/plugin/plugin_module.map")
pkg_check_modules(TEST_PEAS REQUIRED IMPORTED_TARGET libpeas-2=2.0.7)
add_executable(plugin_test manager.cpp)
set_target_properties(plugin_test PROPERTIES ENABLE_EXPORTS TRUE)
target_link_libraries(plugin_test PRIVATE PkgConfig::TEST_PEAS ${CMAKE_DL_LIBS})
target_link_libraries(plugin_test PRIVATE Plugin::Plugin test_contract Threads::Threads)
foreach(target IN ITEMS plugin_test counter test_contract)
  rodaq_enable_quality(${target})
endforeach()
set(cases lifetime forward reverse rollback cascade)
if(RODAQ_SANITIZER STREQUAL "none")
  list(APPEND cases wrong_thread wrong_order)
endif()
foreach(case IN LISTS cases)
  add_test(NAME plugin.${case} COMMAND ${test_launcher} $<TARGET_FILE:plugin_test>
    $<TARGET_FILE:counter> ${CMAKE_CURRENT_BINARY_DIR}/${case} ${case})
  set_tests_properties(plugin.${case} PROPERTIES TIMEOUT 30)
endforeach()

if(RODAQ_SANITIZER STREQUAL "none" AND PLUGIN_PYTHON AND PLUGIN_TOOLS)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_test(NAME plugin.schema COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/compatibility/schema.py"
    --tools "$<TARGET_PROPERTY:Plugin::Plugin,PLUGIN_TOOLS>"
    --examples "${PROJECT_SOURCE_DIR}/examples/plugin")
  set_tests_properties(plugin.schema PROPERTIES TIMEOUT 60)
  add_test(NAME plugin.installed COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/integration.py" "${CMAKE_BINARY_DIR}")
  set_tests_properties(plugin.installed PROPERTIES TIMEOUT 360)
endif()

include(native.cmake)
