cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" OFF)
option(ENABLE_QT "Use Qt if available" OFF)

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

# windows.h 的 min/max 宏会破坏 std::min/std::max，需禁用
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE NOMINMAX)

if(ENABLE_FRONTEND_API)
  find_package(obs-frontend-api REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::obs-frontend-api)
endif()

# ---------- OpenCV（人脸检测用） ----------
# CI 上通过环境变量 OpenCV_DIR 指向解压出来的 build/x64/vc16/lib
if(DEFINED ENV{OpenCV_DIR})
  set(OpenCV_DIR "$ENV{OpenCV_DIR}" CACHE PATH "OpenCV dir" FORCE)
endif()

find_package(OpenCV REQUIRED COMPONENTS core imgproc objdetect dnn)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE ${OpenCV_INCLUDE_DIRS})
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ${OpenCV_LIBS})

# 把 opencv_world 运行时 DLL 一起装进插件目录，保证可带走
get_filename_component(_ocv_lib_dir "${OpenCV_DIR}" DIRECTORY)
get_filename_component(_ocv_arch_dir "${_ocv_lib_dir}" DIRECTORY)
foreach(_cand
    "${_ocv_arch_dir}/bin"
    "${_ocv_lib_dir}/../bin"
    "${OpenCV_DIR}/../../bin")
  if(EXISTS "${_cand}")
    file(GLOB _ocv_dlls "${_cand}/opencv_world4*.dll")
    list(FILTER _ocv_dlls INCLUDE REGEX "opencv_world4[0-9]+\\.dll$")
    if(_ocv_dlls)
      install(FILES ${_ocv_dlls} DESTINATION "${CMAKE_PROJECT_NAME}/bin/64bit")
      message(STATUS "将打包 OpenCV 运行时: ${_ocv_dlls}")
      break()
    endif()
  endif()
endforeach()

target_sources(${CMAKE_PROJECT_NAME} PRIVATE src/obs-face-beauty.cpp)

if(WIN32)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE shell32)
endif()

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})
