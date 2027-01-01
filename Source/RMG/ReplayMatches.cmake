#
# Builds the Rust library in ../RMG-Replays with cargo and links it into RMG.
# Without cargo, RMG builds without the match replays in the Replays window.
#
find_program(CARGO_EXECUTABLE cargo HINTS "$ENV{CARGO_HOME}/bin" "$ENV{HOME}/.cargo/bin" "$ENV{USERPROFILE}/.cargo/bin")
if (NOT CARGO_EXECUTABLE)
    message(WARNING "cargo not found: the Replays window won't show match replays. "
        "Install Rust (https://rustup.rs), or set -DREPLAY_MATCHES=OFF")
    return()
endif()
# what the library's dependencies need
execute_process(COMMAND "${CARGO_EXECUTABLE}" --version OUTPUT_VARIABLE CARGO_VERSION_LINE ERROR_QUIET)
if (NOT CARGO_VERSION_LINE MATCHES "cargo ([0-9]+\\.[0-9]+)" OR CMAKE_MATCH_1 VERSION_LESS 1.82)
    message(WARNING "cargo 1.82 or newer is needed: the Replays window won't show match replays. "
        "Update Rust (https://rustup.rs), or set -DREPLAY_MATCHES=OFF")
    return()
endif()

set(REPLAY_MATCHES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../RMG-Replays")
set(REPLAY_MATCHES_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/RMG-Replays")
set(REPLAY_MATCHES_ARGS build --locked --release
    --manifest-path "${REPLAY_MATCHES_DIR}/Cargo.toml"
    --target-dir "${REPLAY_MATCHES_TARGET_DIR}")
set(REPLAY_MATCHES_OUTPUT_DIR "${REPLAY_MATCHES_TARGET_DIR}")
if (WIN32)
    # the toolchain may default to MSVC's ABI, which MinGW can't link
    set(REPLAY_MATCHES_TRIPLE x86_64-pc-windows-gnu)
    list(APPEND REPLAY_MATCHES_ARGS --target ${REPLAY_MATCHES_TRIPLE})
    string(APPEND REPLAY_MATCHES_OUTPUT_DIR "/${REPLAY_MATCHES_TRIPLE}")
endif()
set(REPLAY_MATCHES_LIBRARY "${REPLAY_MATCHES_OUTPUT_DIR}/release/librmgk_replays.a")

file(GLOB REPLAY_MATCHES_SOURCES CONFIGURE_DEPENDS "${REPLAY_MATCHES_DIR}/src/*.rs")
add_custom_command(
    OUTPUT "${REPLAY_MATCHES_LIBRARY}"
    COMMAND "${CARGO_EXECUTABLE}" ${REPLAY_MATCHES_ARGS}
    DEPENDS "${REPLAY_MATCHES_DIR}/Cargo.toml" "${REPLAY_MATCHES_DIR}/Cargo.lock" ${REPLAY_MATCHES_SOURCES}
    COMMENT "Building the match replay library (cargo)"
    VERBATIM
)
add_custom_target(RMG_replay_matches DEPENDS "${REPLAY_MATCHES_LIBRARY}")
add_dependencies(RMG RMG_replay_matches)

target_compile_definitions(RMG PRIVATE RMGK_HAVE_REPLAY_MATCHES)
target_include_directories(RMG PRIVATE "${REPLAY_MATCHES_DIR}")
# playing a match from its .rmgr needs the library to read it
target_sources(RMG PRIVATE
    Utilities/KailleraExport/RmgrPlaybackFile.cpp
    Utilities/KailleraExport/RmgrPlaybackExport.cpp
)

# The library and what Rust's standard library needs, also for the tests
add_library(RMG_replay_matches_link INTERFACE)
target_link_libraries(RMG_replay_matches_link INTERFACE "${REPLAY_MATCHES_LIBRARY}")
if (WIN32)
    target_link_libraries(RMG_replay_matches_link INTERFACE
        ws2_32 userenv ntdll bcrypt advapi32 synchronization kernel32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(RMG_replay_matches_link INTERFACE Threads::Threads ${CMAKE_DL_LIBS} m)
endif()
target_link_libraries(RMG RMG_replay_matches_link)
