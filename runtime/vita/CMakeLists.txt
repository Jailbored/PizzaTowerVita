cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(pizzatower_vita C)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "Pizza Tower")
set(VITA_TITLEID  "PZTW00001")
set(VITA_VERSION  "01.10")
set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")   # extended memory mode

set(SRC ${CMAKE_SOURCE_DIR}/../src)
set(SOURCES
  ${SRC}/value.c ${SRC}/data.c ${SRC}/vm.c ${SRC}/instance.c ${SRC}/builtins.c ${SRC}/builtins_vars.c
  ${SRC}/builtins_core.c ${SRC}/builtins_game.c ${SRC}/draw.c ${SRC}/bzip2.c ${SRC}/collision.c
  ${SRC}/particles.c ${SRC}/pack.c ${SRC}/prof.c ${SRC}/prof_thread.c ${SRC}/levelselect.c ${SRC}/native.c ${SRC}/gfx_gl.c ${SRC}/gfx_mt.c ${SRC}/codefile.c ${SRC}/aot_load.c ${SRC}/audio.c ${SRC}/audio_vorbis.c ${SRC}/audio_fx.c ${SRC}/png.c ${SRC}/ttf.c ${SRC}/main_vita.c
  ${CMAKE_SOURCE_DIR}/../../tools/qoi.c ${CMAKE_SOURCE_DIR}/linkpad.c)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu11 -O2 -g -Wall -Wno-unused-function -fno-strict-aliasing -mcpu=cortex-a9 -mfpu=neon")
# (-flto was tried: Vita3K's step time nearly doubled, so it stays off)
add_definitions(-DPT_VITA=1 -DGM_QOI_STATIC -D_USE_MATH_DEFINES)

add_executable(pizzatower ${SOURCES})
# sound decoding and mixing: float loops NEON can only vectorize with fast math
set_source_files_properties(${SRC}/audio.c ${SRC}/audio_vorbis.c PROPERTIES COMPILE_FLAGS "-O3 -ffast-math")
# not the effects: with fast math, GCC's ARM build of the FFT pitch shifter put out noise as loud
# as the sound (bellcollect, kashingcombo, myea "crunchy"/"sharp" on the console; the x86 build
# with the same flags was fine). Found by dumping bakes from Vita3K (a "bakedump" file).
set_source_files_properties(${SRC}/audio_fx.c PROPERTIES COMPILE_FLAGS "-O3")
set_source_files_properties(${SRC}/png.c PROPERTIES COMPILE_FLAGS "-O3")
target_include_directories(pizzatower PRIVATE ${SRC} ${CMAKE_BINARY_DIR})   # linkpad.h (build.sh)
# Prefer the splash-free vitaGL from vitagl.sh (Vita3K rejects the stock splash's second GXM context).
if(EXISTS "$ENV{HOME}/vitagl-nosplash/libvitaGL.a")
  message(STATUS "Using splash-free vitaGL from ~/vitagl-nosplash")
  target_link_directories(pizzatower BEFORE PRIVATE "$ENV{HOME}/vitagl-nosplash")
endif()
target_link_libraries(pizzatower
  vitaGL vitashark SceShaccCgExt taihen_stub SceShaccCg_stub mathneon
  SceKernelDmacMgr_stub SceGxm_stub SceDisplay_stub SceAppMgr_stub SceAppUtil_stub SceCommonDialog_stub
  SceCtrl_stub SceHid_stub SceTouch_stub SceMotion_stub SceAudio_stub ScePower_stub SceSysmodule_stub SceIme_stub
  SceRtc_stub ScePvf_stub stdc++ pthread m c)

vita_create_self(eboot.bin pizzatower UNSAFE)
vita_create_vpk(PizzaTower.vpk ${VITA_TITLEID} eboot.bin
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  FILE ${CMAKE_SOURCE_DIR}/licenses.txt licenses.txt
  FILE ${CMAKE_SOURCE_DIR}/sce_sys/icon0.png sce_sys/icon0.png
  FILE ${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
  FILE ${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
  FILE ${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
)
