cmake_minimum_required(VERSION 3.24)
cmake_policy(SET CMP0091 NEW)
project(TrayWhite VERSION 3.0.0 LANGUAGES CXX)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(TrayWhite WIN32
    src/main.cpp
    src/core/color_policy.cpp
    src/diagnostics/logger.cpp
    src/diagnostics/taskbar_inspector.cpp
    src/diagnostics/overlay_renderer.cpp
)
target_include_directories(TrayWhite PRIVATE include)
target_compile_features(TrayWhite PRIVATE cxx_std_20)
target_compile_definitions(TrayWhite PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(TrayWhite PRIVATE /W4 /permissive- /EHsc /utf-8 /O2)
  target_link_libraries(TrayWhite PRIVATE user32 shell32 advapi32 gdi32 ole32 dwmapi uiautomationcore)
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(TrayWhiteCoreTests tests/color_policy_tests.cpp src/core/color_policy.cpp)
  target_include_directories(TrayWhiteCoreTests PRIVATE include)
  target_compile_features(TrayWhiteCoreTests PRIVATE cxx_std_20)
  add_test(NAME TrayWhiteCoreTests COMMAND TrayWhiteCoreTests)
endif()
