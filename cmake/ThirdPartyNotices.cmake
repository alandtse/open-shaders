# Embeds the license notices of everything built into the plugin and writes them under Docs for the archives.
# package/SKSE/Plugins/CommunityShaders/Licenses also credits shaders and assets, which this cannot find.
include(FetchContent)
FetchContent_Declare(
    EmbedLicenses
    GIT_REPOSITORY https://github.com/alandtse/embed-licenses.git
    GIT_TAG v0.2.0
)
FetchContent_MakeAvailable(EmbedLicenses)

# Staged as LICENSE.txt: license names are matched case-sensitively on Linux, and some folders hold other files.
set(_staged_notices "${CMAKE_CURRENT_BINARY_DIR}/notices")
file(REMOVE_RECURSE "${_staged_notices}")
file(
    MAKE_DIRECTORY
        "${_staged_notices}/Streamline"
        "${_staged_notices}/ngx-sdk"
        "${_staged_notices}/PeripheralCompression"
)
file(
    COPY_FILE "${CMAKE_SOURCE_DIR}/extern/Streamline-DX12/license.txt"
    "${_staged_notices}/Streamline/LICENSE.txt"
)
file(
    COPY_FILE
        "${CMAKE_SOURCE_DIR}/extern/Streamline-DX12/external/ngx-sdk/license.txt"
    "${_staged_notices}/ngx-sdk/LICENSE.txt"
)
file(
    COPY_FILE
        "${CMAKE_SOURCE_DIR}/package/SKSE/Plugins/CommunityShaders/Licenses/NeuralRendering/PeripheralCompression.txt"
    "${_staged_notices}/PeripheralCompression/LICENSE.txt"
)

# The default output of target_embed_licenses.
set(THIRD_PARTY_NOTICES
    "${CMAKE_BINARY_DIR}/Docs/${PROJECT_NAME}/THIRD-PARTY-NOTICES.txt"
)

# vendor/licenses/commonlib-shared is for CommonLib's pinned fetch; prebuilt bundles carry no copy of it.
target_embed_licenses(
    ${PROJECT_NAME}
    BUNDLED
        "${CMAKE_SOURCE_DIR}/extern/CommonLibSSE-NG"
        "${CMAKE_SOURCE_DIR}/extern/CommonLibSSE-NG/extern/openvr"
        "${CMAKE_SOURCE_DIR}/extern/AntiLag2-SDK"
        "${CMAKE_SOURCE_DIR}/extern/FidelityFX-SDK"
        "${imguivrhelper_SOURCE_DIR}/api"
        "${CMAKE_SOURCE_DIR}/vendor/include/TDM"
        "${CMAKE_SOURCE_DIR}/vendor/licenses/*"
        "${_staged_notices}/*"
    EXCLUDE catch2
)

install(DIRECTORY "${CMAKE_BINARY_DIR}/Docs" DESTINATION . COMPONENT SKSE)
