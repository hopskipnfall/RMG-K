#
# RMG-Video-Null CMakeLists.txt
#
# No-op video plugin for the headless .rmgr replay export on hosts with no
# display or GPU.
#
project(RMG-Video-Null)

add_library(RMG-Video-Null SHARED
    video_null_plugin.c
)

target_include_directories(RMG-Video-Null PRIVATE
    ${CMAKE_SOURCE_DIR}/Source/3rdParty/mupen64plus-core/src/api
)

set_target_properties(RMG-Video-Null PROPERTIES PREFIX "")
