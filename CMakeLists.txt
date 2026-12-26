cmake_minimum_required(VERSION 3.20)
project(megaman C)

set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(ROM "${CMAKE_SOURCE_DIR}/Mega Man (USA).nes" CACHE FILEPATH "Path to the Mega Man (USA) iNES ROM")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)

set(GEN "${CMAKE_SOURCE_DIR}/gen")
set(GEN_SOURCES
  ${GEN}/prg_data.c ${GEN}/dispatch.c
  ${GEN}/bank0.c ${GEN}/bank1.c ${GEN}/bank2.c ${GEN}/bank3.c
  ${GEN}/bank4.c ${GEN}/bank5.c ${GEN}/bank6.c ${GEN}/bank7.c)

file(GLOB TOOL_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tools/*.py)
file(GLOB OVERRIDE_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.c)
file(GLOB COVERAGE_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/coverage*.txt)

add_custom_command(
  OUTPUT ${GEN_SOURCES} ${GEN}/funcs.h ${GEN}/symbols.h
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/recomp.py --rom ${ROM} --out ${GEN} --src ${CMAKE_SOURCE_DIR}/src
  DEPENDS ${TOOL_SOURCES} ${OVERRIDE_SOURCES} ${COVERAGE_FILES} ${CMAKE_SOURCE_DIR}/config/megaman.yaml ${ROM}
  COMMENT "Recompiling 6502 code from the ROM"
  VERBATIM)

add_executable(megaman
  runtime/main.c runtime/cpu.c runtime/ppu.c runtime/apu.c runtime/state.c runtime/bot.c
  ${OVERRIDE_SOURCES}
  ${GEN_SOURCES})

target_include_directories(megaman PRIVATE runtime ${GEN} ${SDL2_INCLUDE_DIRS})
target_compile_options(megaman PRIVATE -Wall -Wno-unused-label -Wno-unused-parameter)
# generated code has very large functions; -O1 keeps compile time sane
set_source_files_properties(${GEN_SOURCES} PROPERTIES COMPILE_OPTIONS "-O1")

option(STATIC_SDL "Link SDL2 statically" ON)
if(STATIC_SDL)
  string(REPLACE "-mwindows" "" SDL_LIBS "${SDL2_STATIC_LDFLAGS}")
  string(REPLACE "-lSDL2main" "" SDL_LIBS "${SDL_LIBS}")
  separate_arguments(SDL_LIBS)
  target_link_libraries(megaman PRIVATE -static ${SDL_LIBS})
else()
  target_link_libraries(megaman PRIVATE ${SDL2_LINK_LIBRARIES})
endif()

option(WIN32_GUI "Build as a Windows GUI app (no console window)" OFF)
if(WIN32_GUI)
  target_link_options(megaman PRIVATE -mwindows)
endif()
