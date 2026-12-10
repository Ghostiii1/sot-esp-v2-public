cmake_minimum_required(VERSION 3.20)
project(sea_esp CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "x64 only.")
endif()

if(NOT MSVC)
    message(FATAL_ERROR "MSVC only.")
endif()

add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    UNICODE _UNICODE
)
add_compile_options(/W4 /permissive- /Zc:preprocessor /EHsc /MP)

# ImGui — expected under third_party/imgui (docking or master branch).
# Vendor it in: imgui.cpp, imgui_draw.cpp, imgui_tables.cpp, imgui_widgets.cpp,
# backends/imgui_impl_win32.cpp, backends/imgui_impl_dx11.cpp.
set(IMGUI_DIR "${CMAKE_SOURCE_DIR}/third_party/imgui")

if(NOT EXISTS "${IMGUI_DIR}/imgui.h")
    message(FATAL_ERROR
        "ImGui not found at ${IMGUI_DIR}. "
        "Clone https://github.com/ocornut/imgui into third_party/imgui before building.")
endif()

add_library(imgui STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)

add_executable(sea_esp WIN32
    usermode/main.cpp
)
target_include_directories(sea_esp PRIVATE usermode)
target_link_libraries(sea_esp PRIVATE imgui d3d11 dxgi dwmapi)
set_target_properties(sea_esp PROPERTIES OUTPUT_NAME "SeaOverlay")
