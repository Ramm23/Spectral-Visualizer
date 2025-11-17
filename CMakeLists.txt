cmake_minimum_required(VERSION 3.20)

# Project name and language
project(SpectralVisualizer LANGUAGES CXX)

# Set C++ standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Your source file(s)
add_executable(SpectralVisualizer
        WASAPI.cpp
)

# Link required Windows system libs
target_link_libraries(SpectralVisualizer
        ole32.lib
        user32.lib
)

# Optional: warnings
if (MSVC)
    target_compile_options(SpectralVisualizer PRIVATE /W4 /permissive-)
endif()
