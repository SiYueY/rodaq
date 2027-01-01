cmake_minimum_required(VERSION 3.22)
project(Scalar LANGUAGES C)
if(NOT TARGET Plugin::Plugin)
  find_package(Plugin CONFIG REQUIRED)
endif()
plugin_add_interface(Scale PACKAGE Scalar ID com.example.scalar.Scale
  VERSION 1.0 INDEX 1 INSTANCE INDEPENDENT API include/scalar/scale.h)
