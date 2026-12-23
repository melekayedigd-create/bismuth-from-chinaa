cmake_minimum_required(VERSION 3.21)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

project(TurboDashExtreme VERSION 1.1.0)

add_library(${PROJECT_NAME} SHARED src/main.cpp src/GpuObjects.cpp src/GuestSave.cpp src/Speed.cpp)

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "Unable to find Geode SDK! Please define GEODE_SDK environment variable to point to Geode")
endif()
add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

if (ANDROID)
    target_link_libraries(${PROJECT_NAME} GLESv2 dl)
endif()

setup_geode_mod(${PROJECT_NAME})
