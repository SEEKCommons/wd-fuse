cmake_minimum_required(VERSION 3.20)

project(wd-fuse LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

find_library(FUSE3_LIB
    NAMES fuse3
    REQUIRED
)

add_executable(wd-fuse
    src/main.c
)

target_include_directories(wd-fuse PRIVATE
    ${PROJECT_SOURCE_DIR}/third_party/libfuse/include
)

target_compile_definitions(wd-fuse PRIVATE
    _GNU_SOURCE
    _FILE_OFFSET_BITS=64
    WD_FUSE_DEFAULT_MATERIALIZER="${PROJECT_SOURCE_DIR}/scripts/materialize_entity.py"
)

target_link_libraries(wd-fuse PRIVATE
    ${FUSE3_LIB}
    Threads::Threads
)
