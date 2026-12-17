cmake_minimum_required(VERSION 3.20)

set(CMAKE_C_COMPILER gcc)
set(CMAKE_CXX_COMPILER g++-14)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

project(zoomer
    VERSION 0.0.1
    LANGUAGES C CXX
)

set(SRCS
    src/main.cpp
)

add_executable(${PROJECT_NAME} ${SRCS})
target_compile_options(${PROJECT_NAME} PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)

# Libraries
set(THIRDPARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty")

# LIB: GNOME I/O
find_package(PkgConfig REQUIRED)
pkg_check_modules(GIO REQUIRED gio-2.0)
target_include_directories(${PROJECT_NAME} PRIVATE
    ${GIO_INCLUDE_DIRS}
)
target_link_libraries(${PROJECT_NAME} PRIVATE
    ${GIO_LIBRARIES}
)

# LIB: X11
find_package(X11 REQUIRED COMPONENTS Xrandr)
target_link_libraries(${PROJECT_NAME} PRIVATE
    X11::X11
    X11::Xrandr
)

# LIB: SDL2
find_package(SDL2 REQUIRED)
target_link_libraries(${PROJECT_NAME} PRIVATE
    SDL2::SDL2-static
)

# LIB: stb
target_include_directories(${PROJECT_NAME} PRIVATE
    ${THIRDPARTY_DIR}/stb
)

# LIB: parseq.cpp
add_subdirectory(${THIRDPARTY_DIR}/parseq.cpp EXCLUDE_FROM_ALL)
target_link_libraries(${PROJECT_NAME} PRIVATE
    parseq::parseq
)

# Dev env
add_subdirectory(dev)
