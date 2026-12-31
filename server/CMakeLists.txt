# GameComms endpoint server
#
#   cmake -S server -B build/server -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/server
#
# POSIX builds use zlib to inspect optional synced Pocket Kingdom saves and to
# unpack PhantomOS; downloading that needs the program curl at run time.

cmake_minimum_required(VERSION 3.14) # target_link_options, CheckPIESupported
project(gamecomms_server C)

set(GC_PROTOCOL_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../protocol)

add_library(gc_protocol STATIC
    ${GC_PROTOCOL_DIR}/src/gc_codec.c
    ${GC_PROTOCOL_DIR}/src/gc_link.c
    ${GC_PROTOCOL_DIR}/src/gc_msg.c
    ${GC_PROTOCOL_DIR}/src/gc_arena.c
    ${GC_PROTOCOL_DIR}/src/gc_net.c)
target_include_directories(gc_protocol PUBLIC ${GC_PROTOCOL_DIR}/include)

add_library(gcs_core STATIC src/gcs_core.c src/gcs_arena.c src/gcs_native.c src/gcs_accounts.c src/gcs_snap.c src/gcs_rifts.c src/gcs_rcodec.c src/gcs_direct.c src/gcs_habbo.c src/gcs_scores.c src/gcs_pk.c src/gcs_wwp.c src/gcs_ptg.c src/gcs_roster.c src/gcs_tourney.c src/gcs_pages.c src/gcs_ssx.c src/gcs_ssxcrypt.c)
target_link_libraries(gcs_core PUBLIC gc_protocol)
target_include_directories(gcs_core PUBLIC src)

add_executable(gamecommsd src/gcs_main.c src/gcs_sync.c src/gcs_update.c)
target_link_libraries(gamecommsd PRIVATE gcs_core)
if(WIN32)
    target_link_libraries(gamecommsd PRIVATE ws2_32)
else()
    find_package(ZLIB REQUIRED)
    target_sources(gamecommsd PRIVATE src/gcs_pk_save.c)
    target_link_libraries(gamecommsd PRIVATE ZLIB::ZLIB)
endif()

if(WIN32)
    target_link_libraries(gamecommsd PRIVATE bcrypt) # BCryptGenRandom
endif()

# Exploit mitigations.  Every flag is probed so that older or unusual
# toolchains still build; none of them changes program behaviour.
include(CheckCCompilerFlag)
include(CheckPIESupported OPTIONAL RESULT_VARIABLE GCS_HAVE_PIE_CHECK)
set(GCS_HARDEN_C "")
set(GCS_HARDEN_LD "")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    foreach(flag -fstack-protector-strong -fstack-clash-protection -fcf-protection=full
                 -Wformat=2 -Werror=format-security -Wvla -fno-strict-overflow -fno-delete-null-pointer-checks)
        string(MAKE_C_IDENTIFIER "GCS_HAS${flag}" var)
        check_c_compiler_flag(${flag} ${var})
        if(${var})
            list(APPEND GCS_HARDEN_C ${flag})
        endif()
    endforeach()
    # Decide from the compiler's actual optimization level, not the build type.
    list(APPEND GCS_HARDEN_C -include "${CMAKE_CURRENT_SOURCE_DIR}/src/gcs_fortify.h")
    if(NOT WIN32 AND NOT APPLE)
        list(APPEND GCS_HARDEN_LD -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)
    endif()
elseif(MSVC)
    list(APPEND GCS_HARDEN_C /GS /sdl /guard:cf)
    list(APPEND GCS_HARDEN_LD /guard:cf /DYNAMICBASE /NXCOMPAT)
endif()
if(GCS_HAVE_PIE_CHECK)
    check_pie_supported(LANGUAGES C)
endif()
foreach(t gc_protocol gcs_core gamecommsd)
    set_property(TARGET ${t} PROPERTY POSITION_INDEPENDENT_CODE ON)
endforeach()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    foreach(t gc_protocol gcs_core gamecommsd)
        target_compile_options(${t} PRIVATE -Wall -Wextra ${GCS_HARDEN_C})
    endforeach()
elseif(MSVC)
    foreach(t gc_protocol gcs_core gamecommsd)
        target_compile_options(${t} PRIVATE /W3 /D_CRT_SECURE_NO_WARNINGS ${GCS_HARDEN_C})
    endforeach()
endif()
target_link_options(gamecommsd PRIVATE ${GCS_HARDEN_LD})

install(TARGETS gamecommsd RUNTIME DESTINATION bin)
install(FILES deploy/pk/index.html deploy/pk/app.js
              deploy/pk/style.css deploy/pk/kingdom-logo-web.png
              deploy/pk/make-map.py deploy/pk/README.md
        DESTINATION share/gamecomms/pk)

option(GCS_BUILD_TESTS "Build server unit tests" ON)
if(GCS_BUILD_TESTS)
    enable_testing()
    add_executable(test_gcs_core tests/test_core.c)
    target_link_libraries(test_gcs_core PRIVATE gcs_core)
    add_test(NAME server_core COMMAND test_gcs_core)
    add_executable(test_gcs_arena tests/test_arena.c)
    target_link_libraries(test_gcs_arena PRIVATE gcs_core)
    add_test(NAME server_arena COMMAND test_gcs_arena)
    if(UNIX)
        find_package(Python3 COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME server_sync COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_sync.py $<TARGET_FILE:gamecommsd>)
            set_tests_properties(server_sync PROPERTIES TIMEOUT 120)
            find_program(GCS_CURL curl)
            if(GCS_CURL)
                add_test(NAME server_update COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_update.py $<TARGET_FILE:gamecommsd>)
                set_tests_properties(server_update PROPERTIES TIMEOUT 120)
            endif()
        endif()
    endif()
endif()
