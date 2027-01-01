cmake_minimum_required(VERSION 3.22)
project(ScalarPython LANGUAGES NONE)
find_package(Scalar CONFIG REQUIRED)
plugin_add_library(scalar_python INTERFACE Scalar::Scale LANGUAGE PYTHON SOURCE twice.py CLASS Twice)
