# Beelzebub's Better Hud as a CMake project: open this folder in Rider, CLion or VS Code, or build it with
#   cmake --preset default && cmake --build --preset default
# (or ./build.sh <HellForge app/sdk folder>).
cmake_minimum_required(VERSION 3.25)
project(beelzebubs_better_hud C)
include(../../app/sdk/cmake/HellForgeMod.cmake)

file(GLOB BHUD_SOURCES CONFIGURE_DEPENDS source/*.c)
set(RT source/rt)
set(RT_SOURCES ${RT}/tm_val.c ${RT}/tm_str.c ${RT}/tm_gc.c ${RT}/tm_rt.c ${RT}/tm_os.c ${RT}/tm_engine.c ${RT}/tm_tick.c)
hellforge_add_mod(beelzebubs_better_hud ${BHUD_SOURCES} ${RT_SOURCES})
target_include_directories(beelzebubs_better_hud PRIVATE source ${RT})
set_target_properties(beelzebubs_better_hud PROPERTIES C_EXTENSIONS ON)
