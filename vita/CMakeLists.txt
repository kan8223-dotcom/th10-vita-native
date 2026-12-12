cmake_minimum_required(VERSION 3.16)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VITASDK})
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE FILEPATH "Vita toolchain")
endif()
project(th10_vita_native LANGUAGES C CXX)
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(COMMON "${CMAKE_CURRENT_SOURCE_DIR}/shared-snapshot/touhou-modern-vita" CACHE PATH "Shared native GXM/ARM Vita backend")
set(TH10_VITA_TITLEID "TH10V0000" CACHE STRING "Vita title ID")
set(WEB ${ROOT}/th10_web/cpp)
file(GLOB GAME_SOURCES "${WEB}/game/*.cpp")
list(FILTER GAME_SOURCES EXCLUDE REGEX "/(LegacyBridge|LegacyCallbacks|Exports|Freestanding)\\.cpp$")
file(GLOB PLATFORM_SOURCES "${WEB}/platform/*.cpp")
# Game-core switches of the PSP release (tools/release/build_release.sh), minus the PSP-only
# memory/GE/ME and render-approximation ones. 2026-12-10, PC (i386): attract demo 16000 ticks, trace
# columns 1-13 identical to the build without them; four Lunatic replays pass replay_audit.py.
set(TH10_VITA_GAME_FLAGS TH10_ANM_SCROLL_SKIP=1 TH10_FAST_ALIGN=1 TH10_FAST_ANGLE=1 TH10_FAST_ANGLE_FLOAT=1 TH10_FAST_ANIMATE=1 TH10_FAST_BILLBOARD=1 TH10_FAST_BIND=1 TH10_FAST_CANCEL=1 TH10_FAST_EASING=1 TH10_FAST_EASING_INLINE=1 TH10_FAST_EASING_INT=1 TH10_FAST_FEATURES=1 TH10_FAST_FLOOR=1 TH10_FAST_ITEM=1 TH10_FAST_LASER=1 TH10_FAST_MODEL=1 TH10_FAST_OUTSIDE=1 TH10_FAST_PACK=1 TH10_FAST_PLAYFIELD=1 TH10_FAST_RING=1 TH10_FAST_RNG_UNIT=1 TH10_FAST_SHOT=1 TH10_FAST_STAGE_CULL=1 TH10_FAST_TIMER=1 TH10_FAST_TURN=1 TH10_HOT_MOVE=1 TH10_ITEM_POLAR_MEMO=1 TH10_TIMER_INLINE=1 TH10_TRANSFORM_MEMO=1 TH10_TRIG_MEMO=1 TH10_SINCOS_MEMO=1 TH10_DRAW_PAIR=1 TH10_UPDATE_PAIR=1 TH10_BULLET_GATE=1 TH10_SPRITE_ROT_RANGE=1 TH10_REPLAY_ALIGN_FIX=1 TH10_REPLAY_FAITH_CURSOR=1 TH10_REPLAY_STAGE_LEAD=1 TH10_SCORE_SAVE_EXACT=1 TH10_TRANSITION_DRAW=1 TH10_EXTENDED_INLINE=1 TH10_FAST_TEXT=1 TH10_FAST_TEXT_UPLOAD=1 TH10_DF_LEAN=1 TH10_BULLET_DIRECT=1 TH10_SPRITE_RUNS=1 TH10_RENDER_FAST_GE_STATE=1 TH10_STAGE_VERTICES=1 CACHE STRING "th10 game-core switches")
separate_arguments(TH10_VITA_GAME_FLAGS)
set(TH10_VITA_OPT -O3 CACHE STRING "Optimisation options of the game objects")
separate_arguments(TH10_VITA_OPT)
add_library(th10_vita_engine OBJECT ${GAME_SOURCES} ${PLATFORM_SOURCES})
add_library(th10_vita_host OBJECT Main.cpp Startup.cpp ExeIcon.cpp ${WEB}/sdl/GraphicsHost.cpp
  ${ROOT}/native/HeadlessFiles.cpp ${ROOT}/native/HeadlessFonts.cpp ${ROOT}/native/HeadlessAudio.cpp)
foreach(target th10_vita_engine th10_vita_host)
  target_compile_features(${target} PRIVATE cxx_std_17)
  target_include_directories(${target} BEFORE PRIVATE ${COMMON}/include ${COMMON} ${ROOT}/native/include ${ROOT}/portable/sdl)
  target_compile_options(${target} PRIVATE ${TH10_VITA_OPT} -fno-exceptions -fno-rtti -fno-strict-aliasing -ffp-contract=off
    -fno-short-enums -include ${COMMON}/include/VitaCompat.hpp -Wno-attributes)
  target_compile_definitions(${target} PRIVATE TH10_VITA=1 TH_NATIVE_PLATFORM=1 TH_SDL3=1 TH10_AUDIO_OUT=1
    TH10_FILE_CACHE_LIMIT=0 TH10_PRELOAD_TRANSITIONS=0 TH10_CALL_COUNTERS=0
    ${TH10_VITA_GAME_FLAGS})
endforeach()
option(TH10_VITA_CHAIN_TIMING "Diagnostic: per-callback CPU time in the tick log" OFF)
if(TH10_VITA_CHAIN_TIMING)
  target_compile_definitions(th10_vita_engine PRIVATE TH10_CHAIN_TIMING=1)
  target_compile_definitions(th10_vita_host PRIVATE TH10_CHAIN_TIMING=1)
endif()
# Diagnostic: every text resample is done again by the one-thread reference and compared (log line "text selfcheck").
option(TH10_BGM_SELFCHECK "Compare a track's first read from the second buffer with the file (diagnostic)" OFF)
if(TH10_BGM_SELFCHECK)
  target_compile_definitions(th10_vita_engine PRIVATE TH10_BGM_SELFCHECK=1)
  target_compile_definitions(th10_vita_host PRIVATE TH10_BGM_SELFCHECK=1)
endif()
option(TH10_TEXT_SELFCHECK "Compare each text resample with the reference walk (diagnostic)" OFF)
if(TH10_TEXT_SELFCHECK)
  target_compile_definitions(th10_vita_engine PRIVATE TH10_TEXT_SELFCHECK_BUILD=1)
  target_compile_definitions(th10_vita_host PRIVATE TH10_TEXT_SELFCHECK_BUILD=1)
endif()
# The text table from the user's own msgothic.ttc (Startup.cpp): the PSP launcher's builder with the FreeType 2.14.1
# subset of native/third_party/freetype (its own options in th10/), so the bytes match tools/fonts/make_font_msgothic.py.
set(FREETYPE ${ROOT}/native/third_party/freetype)
add_library(th10_vita_texttable OBJECT ${ROOT}/native/psp_launcher/text_table.cpp
  ${FREETYPE}/src/base/ftbase.c ${FREETYPE}/src/base/ftinit.c ${FREETYPE}/src/base/ftsystem.c ${FREETYPE}/src/base/ftglyph.c
  ${FREETYPE}/src/base/ftbitmap.c ${FREETYPE}/src/base/ftdebug.c ${FREETYPE}/src/base/ftmm.c
  ${FREETYPE}/src/truetype/truetype.c ${FREETYPE}/src/sfnt/sfnt.c ${FREETYPE}/src/smooth/smooth.c)
target_include_directories(th10_vita_texttable BEFORE PRIVATE ${FREETYPE}/th10 ${FREETYPE}/include)
target_compile_definitions(th10_vita_texttable PRIVATE FT2_BUILD_LIBRARY)
target_compile_options(th10_vita_texttable PRIVATE -O2 -w -ffp-contract=off -ffunction-sections -fdata-sections)
target_compile_definitions(th10_vita_host PRIVATE "TH10_VITA_TITLEID=\"${TH10_VITA_TITLEID}\"")
add_library(th10_vita_softfloat OBJECT ${WEB}/rebuild/third_party/softfloat.c)
target_compile_definitions(th10_vita_softfloat PRIVATE SOFTFLOAT_FAST_INT64 INLINE_LEVEL=5)
target_compile_options(th10_vita_softfloat PRIVATE -O2 -ffunction-sections -fdata-sections -fno-short-enums)
add_subdirectory(${COMMON} ${CMAKE_CURRENT_BINARY_DIR}/common)
set(TOUHOU_VITA_TITLE TH10_VITA)
# The frame recorder keeps states and vertices in two reused arenas instead of allocating per draw (about 35 us a draw
# on the game thread, 100-200 draws a frame), and screen draws do not prepare matrix kernels.
set(TOUHOU_FRAME_ARENA ON CACHE BOOL "Reuse two immutable per-packet state/vertex arenas instead of per-draw allocations")
set(TOUHOU_LAZY_MATRICES ON CACHE BOOL "Do not prepare unused strict transform kernels for screen vertices")
# The specialised TH10 fragment programs (alpha test and fog on the GPU): the configuration every device measurement used.
set(TOUHOU_FRAGMENT_PIPELINE ON CACHE BOOL "Specialised fragment programs instead of CPU alpha-mask/fog multipasses")
include(${COMMON}/ModernBackend.cmake)
add_executable(th10_vita $<TARGET_OBJECTS:th10_vita_engine> $<TARGET_OBJECTS:th10_vita_host> $<TARGET_OBJECTS:th10_vita_softfloat> $<TARGET_OBJECTS:th10_vita_texttable>)
# Opacity bounds are collected in the vertex conversion pass instead of a second scan of every vertex (as TH08).
target_compile_definitions(touhou_vita_backend PRIVATE TH08_COVERAGE_BOUNDS=1)
# Sprites are converted once, straight into the GPU vertex staging (ModernRenderer.cpp).
target_compile_definitions(touhou_vita_backend PRIVATE TOUHOU_DIRECT_SCREEN_STAGE=1)
# The renderer's per-part timers inside each draw (a dozen clock calls a draw) only in the diagnostic build.
if(TH10_VITA_CHAIN_TIMING)
  target_compile_definitions(touhou_vita_backend PRIVATE TOUHOU_DRAW_TIMERS=1)
endif()
# The text atlas takes rectangle writes (ModernRenderer.cpp write_rect): no wait for the render thread, no whole-surface copy and upload a line.
target_compile_definitions(touhou_vita_backend PRIVATE TH10_FAST_TEXT_UPLOAD=1 TH10_STAGE_VERTICES=1 TH10_RAW_SPRITES=1)
option(TH10_CONVERT_PROBE "Diagnostic: timing of the sprite vertex conversion (vita-convert-probe.txt)" OFF)
target_compile_definitions(touhou_vita_backend PRIVATE TOUHOU_CONVERT_PROBE=$<BOOL:${TH10_CONVERT_PROBE}>)
option(TH10_CACHED_VERTEX_RING "Vertex staging in cached memory (measured 2026-12-11: stale vertices on screen, no gain)" OFF)
target_compile_definitions(touhou_vita_backend PRIVATE TOUHOU_CACHED_VERTEX_RING=$<BOOL:${TH10_CACHED_VERTEX_RING}>)
target_link_libraries(th10_vita PRIVATE touhou_vita_backend -Wl,--start-group vita2d ScePgf_stub -Wl,--end-group z m)
target_link_options(th10_vita PRIVATE -Wl,--gc-sections -Wl,-Map=th10_vita.map)
# The VPK: the program, the neutral icon, the compiled shaders, the Noto text table and the licence texts.
# Nothing from the original game, no MS Gothic.
option(TOUHOU_VITA_PACKAGE "Build the SELF and the VPK" ON)
if(TOUHOU_VITA_PACKAGE)
  include(${VITASDK}/share/vita.cmake REQUIRED)
  set(TH10_VPK_FILES FILE ${CMAKE_CURRENT_SOURCE_DIR}/icon.png sce_sys/icon0.png
    FILE ${ROOT}/tools/fonts/th10_font32_noto.bin th10_font32_noto.bin
    FILE ${ROOT}/README.md README.md FILE ${ROOT}/README_EN.md README_EN.md
    FILE ${ROOT}/LICENSE LICENSE FILE ${ROOT}/THIRD_PARTY.md THIRD_PARTY.md)
  foreach(shader draw_v.gxp draw_f.gxp proven_uniform_f.gxp proven_diffuse_f.gxp proven_tint_f.gxp)
    list(APPEND TH10_VPK_FILES FILE ${COMMON}/shaders/${shader} shaders/${shader})
  endforeach()
  foreach(shader th10_diffuse_a1_f.gxp th10_texture_a1_f.gxp th10_fog_a1_f.gxp th10_texfog_a1_f.gxp th10_texture_blend_f.gxp
      th10_diffuse_blend_f.gxp th10_fog_blend_f.gxp th10_texfog_blend_f.gxp th10_sprite_v.gxp)
    list(APPEND TH10_VPK_FILES FILE ${COMMON}/shaders/th10-fragment/${shader} shaders/${shader})
  endforeach()
  file(GLOB_RECURSE TH10_LICENSE_FILES RELATIVE ${ROOT} CONFIGURE_DEPENDS ${ROOT}/licenses/*)
  foreach(f ${TH10_LICENSE_FILES})
    list(APPEND TH10_VPK_FILES FILE ${ROOT}/${f} ${f})
  endforeach()
  vita_create_self(eboot.bin th10_vita UNSAFE STRIPPED)
  vita_create_vpk(th10-vita-native.vpk ${TH10_VITA_TITLEID} eboot.bin NAME "Touhou 10 Native Vita" VERSION "01.00" ${TH10_VPK_FILES})
endif()
