include(CMakeFindDependencyMacro)
find_dependency(Plugin CONFIG)
include("${CMAKE_CURRENT_LIST_DIR}/TextTargets.cmake")
foreach(level IN ITEMS 1 0)
  plugin_publish_interface(Text::Formatter ID org.example.text.Formatter VERSION 1.${level}
    SERVICES Text::Services BINDING text_formatter FILES "${CMAKE_CURRENT_LIST_DIR}/../../text/${level}")
endforeach()
