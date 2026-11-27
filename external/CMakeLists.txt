# SPDX-License-Identifier: AGPL-3.0-or-later
# SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

set(PROJECT_NAME external)
project(${PROJECT_NAME})

set(EXTERNAL_PROJECT "${PROJECT_NAME}" CACHE INTERNAL "")
set(EXTERNAL_DIR "${PROJECT_SOURCE_DIR}" CACHE INTERNAL "")
set(EXTERNAL_INCLUDE "${CMAKE_SOURCE_DIR}" CACHE INTERNAL "")

file(GLOB EXTERNAL_HEADERS ${EXTERNAL_DIR}/*.h)

set(EXTERNAL_SRC
  miniconv.c
  tinyfiledialogs.c
  external.cpp
  tracy/TracyClient.cpp
  zlib_amalg.c
)

# Isolated KTX2 + BasisU/UASTC transcoder static target behind C++14 header (MOD-032 / ADR-003)
add_library(basisu_transcoder STATIC
  basisu/basisu_transcoder.cpp
  basisu/basisu_transcoder.h
)
set_property(TARGET basisu_transcoder PROPERTY POSITION_INDEPENDENT_CODE ON)
target_include_directories(basisu_transcoder PUBLIC ${EXTERNAL_DIR}/basisu)
if(NOT MSVC)
  target_compile_options(basisu_transcoder PRIVATE "-w")
endif()

add_library(${PROJECT_NAME} STATIC ${EXTERNAL_SRC} ${EXTERNAL_HEADERS})
set_property(TARGET ${PROJECT_NAME} PROPERTY POSITION_INDEPENDENT_CODE ON)
target_link_libraries(${PROJECT_NAME} PUBLIC basisu_transcoder)
if(NOT MSVC)
  target_compile_options(${PROJECT_NAME} PRIVATE "-w")
endif()
