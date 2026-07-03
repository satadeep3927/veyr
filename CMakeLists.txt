cmake_minimum_required(VERSION 3.20)
project(veyr CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Boost REQUIRED)

add_executable(veyr
    src/main.cpp
    src/arena.cpp
    src/veh_cow.cpp
    src/bgsave.cpp
)

target_link_libraries(veyr PRIVATE Boost::boost)
target_include_directories(veyr PRIVATE src)

target_compile_definitions(veyr PRIVATE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00   # Target Windows 10
)

if(MSVC)
    target_compile_options(veyr PRIVATE /W4 /Zc:__cplusplus)
endif()
