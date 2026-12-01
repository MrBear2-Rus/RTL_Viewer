cmake_minimum_required(VERSION 3.20)
project(RTL_Viewer VERSION 1.0.0 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(WIN32 AND (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang"))
    add_compile_options(-Wa,-mbig-obj)
endif()

option(RTLVIEWER_ENABLE_WORKBENCH "Enable SigFlow Multi-RTL Sim Workbench (requires SigFlow core)" OFF)
option(SIGFLOW_RTL_VIEWER_WXGL "Build the wxGL graph rendering backend prototype" OFF)
option(RTLVIEWER_BUILD_TESTS "Build RTL Viewer unit and acceptance tests" ON)

include(FetchContent)

# ---------------------------------------------------------------------------
# 1. nlohmann/json (bundled in 3rd/nlohmann/json.hpp, or fetched if absent)
# ---------------------------------------------------------------------------
set(RTLVIEWER_3RD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd")
if(NOT EXISTS "${RTLVIEWER_3RD_DIR}/nlohmann/json.hpp")
    find_package(nlohmann_json QUIET)
    if(NOT nlohmann_json_FOUND)
        FetchContent_Declare(
            nlohmann_json
            URL https://github.com/nlohmann/json/releases/download/v3.11.3/include.zip
        )
        FetchContent_MakeAvailable(nlohmann_json)
        set(RTLVIEWER_3RD_DIR "${nlohmann_json_SOURCE_DIR}/include")
    endif()
endif()

# ---------------------------------------------------------------------------
# 2. wxWidgets (system package, WXWIDGETS_SOURCE_DIR local tree, or FetchContent)
# ---------------------------------------------------------------------------
set(WXWIDGETS_SOURCE_DIR "" CACHE PATH "Optional path to local wxWidgets 3.2+ source tree")
set(RTLVIEWER_WX_SUBPROJECT OFF)

if(WXWIDGETS_SOURCE_DIR AND EXISTS "${WXWIDGETS_SOURCE_DIR}/CMakeLists.txt")
    set(wxBUILD_SHARED ON CACHE BOOL "" FORCE)
    set(wxBUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(wxBUILD_SAMPLES OFF CACHE BOOL "" FORCE)
    add_subdirectory("${WXWIDGETS_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/wxWidgets")
    set(RTLVIEWER_WX_SUBPROJECT ON)
else()
    if(SIGFLOW_RTL_VIEWER_WXGL)
        find_package(wxWidgets COMPONENTS core base gl QUIET)
    else()
        find_package(wxWidgets COMPONENTS core base QUIET)
    endif()
    if(NOT wxWidgets_FOUND)
        message(STATUS "System wxWidgets not found; fetching wxWidgets v3.2.6 via FetchContent...")
        set(wxBUILD_SHARED ON CACHE BOOL "" FORCE)
        set(wxBUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(wxBUILD_SAMPLES OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(
            wxWidgets
            GIT_REPOSITORY https://github.com/wxWidgets/wxWidgets.git
            GIT_TAG v3.2.6
            GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(wxWidgets)
        set(RTLVIEWER_WX_SUBPROJECT ON)
    endif()
endif()

# ---------------------------------------------------------------------------
# 3. Embedded Yosys RTL Synthesis Engine (sigflow_rtl_engine + rtl-engine CLI)
# ---------------------------------------------------------------------------
include_directories("${RTLVIEWER_3RD_DIR}")
add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/rtl-engine"
    "${CMAKE_CURRENT_BINARY_DIR}/rtl-engine-embedded"
)
target_include_directories(rtl-engine PRIVATE "${RTLVIEWER_3RD_DIR}")

# ---------------------------------------------------------------------------
# 4. Graph-Edit C++ Core & Layered IR (identity -> u2 <-> core)
# ---------------------------------------------------------------------------
add_library(graph-edit-identity STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/identity.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/rtl-sync/src/source_map.cpp"
)
target_include_directories(graph-edit-identity PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/rtl-sync/src"
    "${RTLVIEWER_3RD_DIR}"
)
target_compile_features(graph-edit-identity PUBLIC cxx_std_20)

file(GLOB GRAPH_EDIT_U2_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/u2_*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/u6_*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/u7_*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/u8_*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/u9_*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/u9p_*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/analysis_cli.cpp"
)
add_library(graph-edit-u2 STATIC ${GRAPH_EDIT_U2_SOURCES})
target_include_directories(graph-edit-u2 PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/include"
    "${RTLVIEWER_3RD_DIR}"
)
target_compile_features(graph-edit-u2 PUBLIC cxx_std_20)

add_library(graph-edit-core STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/engine.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/project.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/frontend.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/graph.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/layout.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/draft.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/support.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/session_store.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/transaction.cpp"
)
target_include_directories(graph-edit-core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/rtl-sync/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/rtl-engine"
    "${RTLVIEWER_3RD_DIR}"
)
target_compile_features(graph-edit-core PUBLIC cxx_std_20)
target_link_libraries(graph-edit-core PUBLIC graph-edit-identity graph-edit-u2)
target_link_libraries(graph-edit-core PRIVATE sigflow_rtl_engine)
target_link_libraries(graph-edit-u2 PUBLIC graph-edit-identity graph-edit-core)

add_executable(graph-edit-cli
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/graph-edit-cpp/src/cli.cpp"
)
target_link_libraries(graph-edit-cli PRIVATE graph-edit-core)

# ---------------------------------------------------------------------------
# 5. RTL Viewer Main GUI Executable
# ---------------------------------------------------------------------------
set(RTLVIEWER_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/sg_editor.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/sg_editor_frame.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/sg_library_panel.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/sg_port_inspector.cpp"
)
if(RTLVIEWER_ENABLE_WORKBENCH)
    list(APPEND RTLVIEWER_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/RtlWorkbenchPanel.cpp")
endif()

if(WIN32)
    add_executable(rtlviewer WIN32 ${RTLVIEWER_SOURCES})
else()
    add_executable(rtlviewer ${RTLVIEWER_SOURCES})
endif()

target_include_directories(rtlviewer PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/rtl-engine"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/rtl-sync/src"
    "${RTLVIEWER_3RD_DIR}"
)
target_link_libraries(rtlviewer PRIVATE graph-edit-core graph-edit-u2 sigflow_rtl_engine)

if(RTLVIEWER_ENABLE_WORKBENCH)
    target_compile_definitions(rtlviewer PRIVATE RTLVIEWER_ENABLE_WORKBENCH=1)
endif()

if(WIN32)
    target_compile_definitions(rtlviewer PRIVATE
        WIN32 _WINDOWS NOPCH WXUSINGDLL __WXMSW__ UNICODE _UNICODE
        wxUSE_DPI_AWARE_MANIFEST=2
    )
endif()

if(RTLVIEWER_WX_SUBPROJECT)
    target_link_libraries(rtlviewer PRIVATE wx::core wx::base)
    if(WIN32)
        add_custom_command(TARGET rtlviewer POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:wx::core>" "$<TARGET_FILE_DIR:rtlviewer>/"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:wx::base>" "$<TARGET_FILE_DIR:rtlviewer>/"
        )
    endif()
else()
    include(${wxWidgets_USE_FILE})
    target_link_libraries(rtlviewer PRIVATE ${wxWidgets_LIBRARIES})
endif()

if(SIGFLOW_RTL_VIEWER_WXGL)
    target_sources(rtlviewer PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/sg_gl_canvas.cpp")
    target_compile_definitions(rtlviewer PRIVATE SIGFLOW_RTL_VIEWER_WXGL=1)
    if(TARGET wx::gl)
        target_link_libraries(rtlviewer PRIVATE wx::gl)
    endif()
    if(WIN32)
        target_link_libraries(rtlviewer PRIVATE opengl32)
    endif()
endif()

if(WIN32)
    add_custom_command(TARGET rtlviewer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:sigflow_rtl_engine>" "$<TARGET_FILE_DIR:rtlviewer>/"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:rtl-engine>" "$<TARGET_FILE_DIR:rtlviewer>/"
    )
endif()

if(RTLVIEWER_BUILD_TESTS)
    enable_testing()
    add_executable(rtlviewer-atomic-test "${CMAKE_CURRENT_SOURCE_DIR}/src/atomic_replace_test.cpp")
    target_include_directories(rtlviewer-atomic-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME rtlviewer-atomic COMMAND rtlviewer-atomic-test)
endif()
