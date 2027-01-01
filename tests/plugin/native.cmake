# Exercise the same application with instrumentation on both sides of the ABI.
# The scanner loads its target in a different process. Native tests use neither
# the scanner nor Python, and do not install any sample as a platform component.
set(media "${PROJECT_SOURCE_DIR}/examples/plugin/media")
add_subdirectory("${media}/interface" media EXCLUDE_FROM_ALL)
add_subdirectory(worker EXCLUDE_FROM_ALL)
add_executable(worker_test faults/worker.cpp)
target_link_libraries(worker_test PRIVATE Media::Services Threads::Threads)
rodaq_enable_quality(worker_test)
add_dependencies(worker_test worker)
add_test(NAME plugin.worker COMMAND ${test_launcher} $<TARGET_FILE:worker_test>
  "$<TARGET_FILE_DIR:worker>")
set_tests_properties(plugin.worker PROPERTIES TIMEOUT 30)
rodaq_enable_quality(media_services)
add_executable(borrow faults/borrow.c)
target_link_libraries(borrow PRIVATE Media::Services PkgConfig::OBJECT)
rodaq_enable_quality(borrow)
add_test(NAME plugin.borrow COMMAND ${test_launcher} $<TARGET_FILE:borrow>
  "${CMAKE_CURRENT_BINARY_DIR}/implementations/plugins" native)
set_tests_properties(plugin.borrow PROPERTIES TIMEOUT 30)

add_executable(media_native "${media}/application/main.cpp")
target_link_libraries(media_native PRIVATE Media::Services)
rodaq_enable_quality(media_native)
add_subdirectory("${media}/plugins" implementations EXCLUDE_FROM_ALL)
foreach(target IN ITEMS calculator_c calculator_cpp calculator_old processor_c
    processor_cpp async_c async_cpp events_c events_cpp)
  rodaq_enable_quality(${target})
  add_dependencies(media_native ${target})
endforeach()
get_target_property(bridges media_services PLUGIN_BRIDGES)
foreach(bridge IN LISTS bridges)
  rodaq_enable_quality(${bridge})
endforeach()
add_test(NAME plugin.media_native COMMAND ${test_launcher}
  $<TARGET_FILE:media_native> "${CMAKE_CURRENT_BINARY_DIR}/implementations/plugins" native)
set_tests_properties(plugin.media_native PROPERTIES TIMEOUT 30)
