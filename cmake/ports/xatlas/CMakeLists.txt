cmake_minimum_required(VERSION 3.21)
project(xatlas CXX)

option(XATLAS_MULTITHREADED "Use the library's internal worker threads" OFF)

add_library(xatlas source/xatlas/xatlas.cpp)
target_compile_features(xatlas PUBLIC cxx_std_11)
target_include_directories(
    xatlas
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/source/xatlas>
        $<INSTALL_INTERFACE:include>
)
target_compile_definitions(
    xatlas
    PRIVATE XA_MULTITHREADED=$<BOOL:${XATLAS_MULTITHREADED}>
)

install(TARGETS xatlas EXPORT unofficial-xatlas-targets)
install(FILES source/xatlas/xatlas.h DESTINATION include)
install(
    EXPORT unofficial-xatlas-targets
    NAMESPACE unofficial::xatlas::
    FILE unofficial-xatlas-config.cmake
    DESTINATION share/unofficial-xatlas
)
