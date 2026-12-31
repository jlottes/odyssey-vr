cmake_minimum_required(VERSION 3.27)

# vrframework (anvil edition) — a compact, D3D11 + OpenXR VR/modding core that provides the
# API surface anvilengine2vr's per-game code expects (g_framework, Mod/ModValue, VR pose +
# frame-counter accessors, pattern-scan relocation). Derived from praydog/REFramework (MIT)
# via elliotttate/vrframework (MIT). All third-party sources are vendored in ../deps so the
# build needs no network access.
project(vrframework LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

set(VRF_DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../deps" CACHE PATH "Vendored dependency sources")

# --- glm (header only) -------------------------------------------------------------------
add_library(vrf_glm INTERFACE)
target_include_directories(vrf_glm SYSTEM INTERFACE "${VRF_DEPS_DIR}/glm")

# --- spdlog (compiled) -------------------------------------------------------------------
if(NOT TARGET spdlog::spdlog)
    set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${VRF_DEPS_DIR}/spdlog" "${CMAKE_BINARY_DIR}/_dep_spdlog" EXCLUDE_FROM_ALL)
endif()

# --- imgui (static, win32 + dx11 backends) -----------------------------------------------
set(_imgui "${VRF_DEPS_DIR}/imgui")
add_library(vrf_imgui STATIC
    "${_imgui}/imgui.cpp"
    "${_imgui}/imgui_draw.cpp"
    "${_imgui}/imgui_tables.cpp"
    "${_imgui}/imgui_widgets.cpp"
    "${_imgui}/imgui_demo.cpp"
    "${_imgui}/backends/imgui_impl_win32.cpp"
    "${_imgui}/backends/imgui_impl_dx11.cpp")
target_include_directories(vrf_imgui PUBLIC "${_imgui}" "${_imgui}/backends")
if(DEFINED IMGUI_USER_CONFIG_PATH)
    target_compile_definitions(vrf_imgui PUBLIC "IMGUI_USER_CONFIG=\"${IMGUI_USER_CONFIG_PATH}\"")
endif()
target_link_libraries(vrf_imgui PUBLIC d3d11 d3dcompiler dwmapi)

# --- safetyhook (+ Zydis) ----------------------------------------------------------------
if(NOT TARGET safetyhook)
    if(NOT TARGET Zydis)
        set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
        set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
        set(ZYDIS_BUILD_MAN OFF CACHE BOOL "" FORCE)
        add_subdirectory("${VRF_DEPS_DIR}/zydis" "${CMAKE_BINARY_DIR}/_dep_zydis" EXCLUDE_FROM_ALL)
    endif()
    set(SAFETYHOOK_FETCH_ZYDIS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${VRF_DEPS_DIR}/safetyhook" "${CMAKE_BINARY_DIR}/_dep_safetyhook" EXCLUDE_FROM_ALL)
endif()

# --- OpenXR: headers for the core; loader built as openxr_loader.dll and LoadLibrary'd -----
add_library(vrf_openxr_headers INTERFACE)
target_include_directories(vrf_openxr_headers SYSTEM INTERFACE "${VRF_DEPS_DIR}/openxr/include")

option(VRF_BUILD_OPENXR_LOADER "Build openxr_loader.dll from the vendored OpenXR-SDK" ON)
if(VRF_BUILD_OPENXR_LOADER AND WIN32)
    set(DYNAMIC_LOADER ON CACHE BOOL "" FORCE)
    set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
    set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_ALL_EXTENSIONS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${VRF_DEPS_DIR}/openxr" "${CMAKE_BINARY_DIR}/_dep_openxr" EXCLUDE_FROM_ALL)
endif()

# --- the core ----------------------------------------------------------------------------
file(GLOB_RECURSE VRF_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
add_library(vr_framework STATIC ${VRF_SOURCES})
add_library(vr_framework::vr_framework ALIAS vr_framework)

target_include_directories(vr_framework PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_definitions(vr_framework PUBLIC
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    GLM_FORCE_QUAT_DATA_XYZW
    GLM_ENABLE_EXPERIMENTAL
    XR_NO_PROTOTYPES
    XR_USE_PLATFORM_WIN32
    XR_USE_GRAPHICS_API_D3D11
    SIGNATURE_SCAN)

target_link_libraries(vr_framework PUBLIC
    vrf_glm vrf_imgui spdlog::spdlog safetyhook vrf_openxr_headers
    d3d11 xinput shlwapi dbghelp)

if(MSVC)
    target_compile_options(vr_framework PRIVATE /bigobj /EHa)
    # The mod target uses /DELAYLOAD, which needs the delay-load helper.
    target_link_libraries(vr_framework PUBLIC delayimp dbghelp)
    # Map file so crash offsets in dxgi.dll can be resolved to function names.
    target_link_options(vr_framework INTERFACE /MAP)
endif()
