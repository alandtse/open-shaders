# devbench-api — header-only cross-plugin API for SKSE consumers.
# Installs the LGPL API header + its companion .cpp (compiled into the consumer via the
# config's INTERFACE_SOURCES).
#
# Pinned to a published commit. devbench-api isn't in the official vcpkg registry, so
# consumers add this directory to VCPKG_OVERLAY_PORTS (see README). To ship a newer API
# revision, bump REF to the new commit and SHA512 to its archive hash.

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO alandtse/devbench
    REF ba00f48c6130f1f38ba94aff965da3cb1ef5cf3c
    SHA512 6da5f4a7dec3273577db74515ab4a8a302e83672a9d5c5572211e5cc12213c21d0e76d2c044f18a10a2d924b75bf952412afb462523911912b90c4bc6ff5944f
    HEAD_REF main
)

# LGPL API glue → header to include/, source to share/ (referenced by the config target).
file(
    INSTALL "${SOURCE_PATH}/include/DevBenchAPI.h"
    DESTINATION "${CURRENT_PACKAGES_DIR}/include"
)
file(
    INSTALL "${SOURCE_PATH}/include/DevBenchAPI.cpp"
    DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}/src"
)

# CMake package config — defines DevBench::API.
file(
    INSTALL "${CMAKE_CURRENT_LIST_DIR}/devbench-api-config.cmake"
    DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}"
)

# The API glue is LGPL-3.0-or-later (not the GPL-3.0 plugin) — ship that as the port copyright.
file(
    INSTALL "${SOURCE_PATH}/include/COPYING.LESSER"
    DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}"
    RENAME
    copyright
)
