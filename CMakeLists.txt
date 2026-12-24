cmake_minimum_required(VERSION 3.20)
project(repairsavegame VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# The platform: gives us fh2mod_api (fh2mod.h). Its own DLLs are built too but are not shipped by this repo.
add_subdirectory(fh2-mod-platform)

add_library(repairsavegame SHARED src/repairsavegame.cpp)
target_link_libraries(repairsavegame PRIVATE fh2mod_api)
target_compile_definitions(repairsavegame PRIVATE
    REPAIRSAVEGAME_VERSION="${PROJECT_VERSION}" UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
set_target_properties(repairsavegame PROPERTIES OUTPUT_NAME RepairSaveGame PREFIX "")
if(NOT MSVC)
    target_compile_options(repairsavegame PRIVATE -Wall -Wextra -fms-extensions)
    target_link_options(repairsavegame PRIVATE -static)
endif()
