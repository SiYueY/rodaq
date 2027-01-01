cmake_minimum_required(VERSION 3.22)
project(ScalarC LANGUAGES C)
find_package(Scalar CONFIG REQUIRED)
plugin_add_library(scalar_c INTERFACE Scalar::Scale LANGUAGE C SOURCES twice.c STATELESS)
