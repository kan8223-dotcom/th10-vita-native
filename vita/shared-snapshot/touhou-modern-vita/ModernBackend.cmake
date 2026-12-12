# Included by a title after declaring touhou_vita_gxm. GraphicsState.hpp is
# intentionally resolved from that title, never replaced by a superset ABI.
add_library(touhou_vita_backend STATIC
  ${COMMON}/ModernRenderer.cpp ${COMMON}/ModernGxmRenderer.cpp ${COMMON}/VitaDrawPlan.cpp ${COMMON}/Platform.cpp
  ${COMMON}/AudioMixer.cpp ${COMMON}/AudioOutput.cpp ${COMMON}/DisplayTiming.cpp)
option(TOUHOU_PLAN_TIMING "Fine-grained planner timers (diagnostic overhead; OFF for normal builds)" OFF)
option(TOUHOU_COMPACT_COLOUR "Generate exact compact position/colour arrays instead of repacking full vertices" OFF)
option(TOUHOU_FUSE_ALPHA_SCALE "Fuse a proved add/alpha-scale pattern without reordering RGB draws" OFF)
option(TOUHOU_EXACT_DIRECTION "Reuse bit-identical colour normalization and exact division endpoints" OFF)
option(TOUHOU_CERTIFIED_PLANES "Skip depth-mask clip planes proved inside even after other clipping" OFF)
option(TOUHOU_DOUBLE_BUFFER_CLIP "Swap position clip scratch buffers instead of copying each polygon" OFF)
option(TOUHOU_FRAME_ARENA "Reuse two immutable per-packet state/vertex arenas instead of per-draw allocations" OFF)
option(TOUHOU_CHANNEL_SHARE "Share identical adjacent channel scales and exact unit-weight alpha" OFF)
option(TOUHOU_STATE_CENSUS "Log the draw states of each 600-frame window (diagnostic)" OFF)
option(TOUHOU_LAZY_MATRICES "Do not prepare unused strict transform kernels for screen vertices" OFF)
target_include_directories(touhou_vita_backend PUBLIC ${COMMON}/include ${COMMON})
if(NOT TOUHOU_GRAPHICS_INCLUDE)
  set(TOUHOU_GRAPHICS_INCLUDE ${ROOT}/portable/sdl)
endif()
target_include_directories(touhou_vita_backend PRIVATE ${TOUHOU_GRAPHICS_INCLUDE})
target_compile_features(touhou_vita_backend PUBLIC cxx_std_17)
target_compile_definitions(touhou_vita_backend PRIVATE ${TOUHOU_VITA_TITLE}=1 TOUHOU_PIXELS_LE=1 TOUHOU_PLAN_COMPACT_MASK=1 TOUHOU_PLAN_TIMING=$<BOOL:${TOUHOU_PLAN_TIMING}> TOUHOU_PLAN_COMPACT_COLOUR=$<BOOL:${TOUHOU_COMPACT_COLOUR}> TOUHOU_PLAN_FUSE_ALPHA_SCALE=$<BOOL:${TOUHOU_FUSE_ALPHA_SCALE}> TOUHOU_PLAN_EXACT_DIRECTION=$<BOOL:${TOUHOU_EXACT_DIRECTION}> TOUHOU_PLAN_CERTIFIED_PLANES=$<BOOL:${TOUHOU_CERTIFIED_PLANES}> TOUHOU_PLAN_DOUBLE_BUFFER_CLIP=$<BOOL:${TOUHOU_DOUBLE_BUFFER_CLIP}>)
target_compile_options(touhou_vita_backend PRIVATE -O2 -fno-exceptions -fno-rtti -ffp-contract=off -fno-short-enums
  -include ${COMMON}/include/VitaCompat.hpp)
target_compile_definitions(touhou_vita_backend PRIVATE TOUHOU_FRAME_ARENA=$<BOOL:${TOUHOU_FRAME_ARENA}>)
target_compile_definitions(touhou_vita_backend PRIVATE TOUHOU_PLAN_CHANNEL_SHARE=$<BOOL:${TOUHOU_CHANNEL_SHARE}>)
target_compile_definitions(touhou_vita_backend PRIVATE TOUHOU_PLAN_LAZY_MATRICES=$<BOOL:${TOUHOU_LAZY_MATRICES}>)
# std::thread (the log writer) needs the whole pthread archive, as the TH06 Vita build links it.
target_link_libraries(touhou_vita_backend PUBLIC touhou_vita_gxm SceAudio_stub
  SceCtrl_stub ScePower_stub SceKernelThreadMgr_stub SceProcessmgr_stub
  -Wl,--whole-archive pthread -Wl,--no-whole-archive m)
target_link_options(touhou_vita_backend INTERFACE
  -Wl,--wrap=sceDisplayWaitVblankStart -Wl,--wrap=sceGxmDisplayQueueAddEntry -Wl,--wrap=sceGxmBeginScene)
target_compile_definitions(touhou_vita_backend PRIVATE TOUHOU_STATE_CENSUS=$<BOOL:${TOUHOU_STATE_CENSUS}>)
# Real fragment alpha test/fog for a title other than TH08 (which defines the macro itself).
option(TOUHOU_FRAGMENT_PIPELINE "Specialised fragment programs instead of CPU alpha-mask/fog multipasses" OFF)
if(TOUHOU_FRAGMENT_PIPELINE)
  target_compile_definitions(touhou_vita_backend PRIVATE TH08_FRAGMENT_PIPELINE=1)
endif()
