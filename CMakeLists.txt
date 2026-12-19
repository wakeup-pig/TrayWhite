cmake_minimum_required(VERSION 3.24)
project(TrayWhite VERSION 2.0.0 LANGUAGES CXX)

add_executable(TrayWhite WIN32
    src/main.cpp
)

target_compile_features(TrayWhite PRIVATE cxx_std_20)
target_compile_definitions(TrayWhite PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
    target_compile_options(TrayWhite PRIVATE /W4 /permissive- /EHsc /utf-8)
    target_link_libraries(TrayWhite PRIVATE shell32 user32 advapi32)
endif()
