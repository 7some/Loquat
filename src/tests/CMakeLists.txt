# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-FileCopyrightText: 2018 yuzu Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

file(GLOB_RECURSE test_sources RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" CONFIGURE_DEPENDS "*.cpp")
# Sources of other targets or added below under a condition.
list(REMOVE_ITEM test_sources
    audio_core/cubeb_recovery.cpp
    audio_core/sdl_recovery.cpp
    common/host_memory_commit.cpp
    core/jit_emit_exception.cpp
    core/jit_exclusive_fpsr.cpp
    core/jit_exclusive_reservations.cpp
    core/jit_fp_to_fixed.cpp
    core/ssl_peek.cpp
    debug_stream_contract.cpp
    frontend_common/config_persistence.cpp
    input_common/gc_adapter_libusb.cpp
    input_common/silent_controller.cpp
    qt_common/content_firmware_tmp.cpp
    qt_common/emu_thread_stop.cpp
    qt_common/frontend_stub.cpp
    qt_common/game_list_patch_cache.cpp
    qt_common/mod_install.cpp
    qt_common/qt_config_ban_list.cpp
    qt_common/session_transitions.cpp
    qt_common/shared_translation.cpp
    video_core/stall_diagnostics_session.cpp
    yuzu/input_profiles_utf8.cpp
    yuzu/input_update_timer.cpp)
add_executable(tests ${test_sources})

create_target_directory_groups(tests)

if (WIN32)
    target_sources(tests PRIVATE common/host_memory_commit.cpp)
endif()

if (ENABLE_LIBUSB AND LINUX)
    target_sources(tests PRIVATE input_common/gc_adapter_libusb.cpp)
    target_link_libraries(tests PRIVATE libusb::usb)
    target_link_options(tests PRIVATE -Wl,--wrap=libusb_init,--wrap=libusb_exit,--wrap=libusb_open_device_with_vid_pid)
endif()

if (LINUX AND ENABLE_CUBEB)
    target_sources(tests PRIVATE audio_core/cubeb_recovery.cpp)
    target_link_libraries(tests PRIVATE cubeb::cubeb)
    foreach(function init destroy get_max_channel_count get_min_latency
                     stream_init stream_destroy stream_start stream_stop)
        target_link_options(tests PRIVATE "-Wl,--wrap=cubeb_${function}")
    endforeach()
    # Each default-path watchdog case runs alone so CTest kills a hanging join.
    foreach(watchdog_case poll spacing wait_stop immediate_stop)
        add_test(NAME cubeb_watchdog_${watchdog_case} COMMAND tests "[cubeb_watchdog_${watchdog_case}]")
        set_tests_properties(cubeb_watchdog_${watchdog_case} PROPERTIES TIMEOUT 5)
    endforeach()
endif()

if (LINUX)
    target_sources(tests PRIVATE audio_core/sdl_recovery.cpp)
    target_link_libraries(tests PRIVATE SDL3::SDL3)
    foreach(function WasInit GetAudioPlaybackDevices GetAudioDeviceName OpenAudioDeviceStream
                     AddEventWatch RemoveEventWatch DestroyAudioStream
                     ResumeAudioStreamDevice PauseAudioStreamDevice GetAudioStreamFormat)
        target_link_options(tests PRIVATE "-Wl,--wrap=SDL_${function}")
    endforeach()
    target_sources(tests PRIVATE input_common/silent_controller.cpp
                                 frontend_common/config_persistence.cpp)
    target_link_options(tests PRIVATE -Wl,--wrap=fflush,--wrap=fsync)
endif()

if (TARGET OpenSSL::SSL)
    target_sources(tests PRIVATE core/ssl_peek.cpp)
    target_link_libraries(tests PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif()

if (TARGET dynarmic::dynarmic)
    target_sources(tests PRIVATE core/jit_fp_to_fixed.cpp)
    if (LINUX AND ARCHITECTURE_x86_64)
        target_sources(tests PRIVATE core/jit_emit_exception.cpp core/jit_exclusive_fpsr.cpp
                                     core/jit_exclusive_reservations.cpp)
        add_test(NAME jit_exclusive_fpsr COMMAND tests "[exclusive_fpsr]")
    endif()
    target_link_libraries(tests PRIVATE dynarmic::dynarmic)
endif()

target_link_libraries(tests PRIVATE common core frontend_common input_common video_core tz)
target_include_directories(tests PRIVATE ${PROJECT_BINARY_DIR}/src/video_core/host_shaders/include)
add_dependencies(tests host_shaders)

set(PERMUTED_SHADER_DIR ${CMAKE_CURRENT_BINARY_DIR}/permuted_shaders)
foreach(shader queries_prefix_scan_sum_nosubgroups)
    set(source ${PROJECT_SOURCE_DIR}/src/video_core/host_shaders/${shader}.comp)
    set(permuted ${PERMUTED_SHADER_DIR}/${shader}_permuted.comp)
    set(header ${PERMUTED_SHADER_DIR}/${shader}_permuted_comp_spv.h)
    string(TOUPPER ${shader}_PERMUTED_COMP_SPV variable)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${source})
    file(READ ${source} text)
    string(REPLACE "gl_LocalInvocationID.x" "(gl_LocalInvocationID.x ^ 1u)" text "${text}")
    file(CONFIGURE OUTPUT ${permuted} CONTENT "${text}" @ONLY)
    add_custom_command(
        OUTPUT ${header}
        COMMAND ${GLSLANGVALIDATOR} -V --variable-name ${variable} -o ${header} ${permuted}
                --target-env spirv1.3
        MAIN_DEPENDENCY ${permuted})
    target_sources(tests PRIVATE ${header})
endforeach()
target_include_directories(tests PRIVATE ${PERMUTED_SHADER_DIR})

if (ENABLE_QT)
    target_sources(tests PRIVATE qt_common/content_firmware_tmp.cpp
                                 qt_common/emu_thread_stop.cpp
                                 qt_common/frontend_stub.cpp
                                 qt_common/mod_install.cpp
                                 qt_common/qt_config_ban_list.cpp
                                 qt_common/game_list_patch_cache.cpp
                                 qt_common/session_transitions.cpp
                                 qt_common/shared_translation.cpp
                                 ../yuzu/configuration/input_profiles.cpp
                                 yuzu/input_profiles_utf8.cpp
                                 yuzu/input_update_timer.cpp)
    target_link_libraries(tests PRIVATE qt_common input_common Qt6::Core Qt6::Gui Qt6::Widgets SimpleIni::SimpleIni)
    # QtConfig rewrites global Settings/UISettings, so it runs in its own process.
    add_test(NAME qt_config_ban_list COMMAND tests "[qt_config]")
endif()
target_link_libraries(tests PRIVATE ${PLATFORM_LIBRARIES} Catch2::Catch2WithMain Threads::Threads)

# Reference texts of the expect tests (tests/expect.h); ORCHID_EXPECT_UPDATE=1 rewrites them.
target_compile_definitions(tests PRIVATE ORCHID_EXPECT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/expect")

target_compile_definitions(tests PRIVATE
    ORCHID_NX_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/core/nx_fixtures")

# Pipeline ordering tests read the Vulkan sources: the pipelines need a device to run.
target_compile_definitions(tests PRIVATE
    ORCHID_VIDEO_CORE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../video_core")

add_test(NAME tests COMMAND tests)
add_test(NAME service_auto_stub COMMAND tests "[service]")
add_test(NAME game_log COMMAND tests "[game_log]")
add_test(NAME kernel_finish_termination COMMAND tests "[finish_termination]")
set_tests_properties(kernel_finish_termination PROPERTIES TIMEOUT 15)
add_test(NAME debugger_stop_reply COMMAND tests "[debugger_stop_reply]")
set_tests_properties(debugger_stop_reply PROPERTIES TIMEOUT 30)
if (NOT YUZU_STATIC_ROOM AND NOT (YUZU_USE_BUNDLED_FFMPEG OR YUZU_USE_EXTERNAL_FFMPEG))
    add_test(NAME find_ffmpeg_single_component
        COMMAND ${CMAKE_CTEST_COMMAND} --build-and-test
            ${CMAKE_CURRENT_SOURCE_DIR}/cmake/find_ffmpeg_component
            ${CMAKE_CURRENT_BINARY_DIR}/find_ffmpeg_component
            --build-generator ${CMAKE_GENERATOR}
            --build-options -DORCHID_FIND_MODULE_DIR=${PROJECT_SOURCE_DIR}/CMakeModules/find
                "-DFFMPEG_DIR=${FFMPEG_DIR}"
                "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}")
    if (FFMPEG_DIR)
        add_test(NAME find_ffmpeg_dir_trailing_separator
            COMMAND ${CMAKE_CTEST_COMMAND} --build-and-test
                ${CMAKE_CURRENT_SOURCE_DIR}/cmake/find_ffmpeg_component
                ${CMAKE_CURRENT_BINARY_DIR}/find_ffmpeg_dir_trailing_separator
                --build-generator ${CMAKE_GENERATOR}
                --build-options -DORCHID_FIND_MODULE_DIR=${PROJECT_SOURCE_DIR}/CMakeModules/find
                    "-DFFMPEG_DIR=${FFMPEG_DIR}/"
                    "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}")
    endif()
endif()
foreach(keys_test eticket keyblob nax keys_file)
    add_test(NAME crypto_${keys_test} COMMAND tests "[${keys_test}]")
endforeach()

# Separate processes exercise the cached opt-in and destruction order without a GPU or profile.
add_executable(stall_diagnostics_session
    video_core/stall_diagnostics_session.cpp
    ../video_core/stall_diagnostics.cpp)
target_link_libraries(stall_diagnostics_session PRIVATE common ${PLATFORM_LIBRARIES} Threads::Threads)
add_test(NAME stall_diagnostics_enabled COMMAND ${CMAKE_COMMAND} -E env
    EDEN_NX2_STALL_DIAGNOSTICS=1 $<TARGET_FILE:stall_diagnostics_session> enabled)

# The sparse-unbacked switch is read once per process, so the disabled policy needs its own run.
add_test(NAME astc_allocator_sparse_disabled COMMAND ${CMAKE_COMMAND} -E env
    EDEN_NX2_SPARSE_UNBACKED=0 $<TARGET_FILE:tests> "[sparse_fallback]")

# Standalone: the frame telemetry and handle trace streams read their switches once per process.
add_executable(debug_stream_contract debug_stream_contract.cpp)
target_link_libraries(debug_stream_contract PRIVATE common ${PLATFORM_LIBRARIES} Threads::Threads)
if (NOT MSVC)
    target_compile_options(debug_stream_contract PRIVATE -Wno-sign-compare)
endif()
set(debug_stream_contract_dir "${CMAKE_CURRENT_BINARY_DIR}/debug_stream_contract")
add_test(NAME debug_stream_contract_clean
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${debug_stream_contract_dir}")
set_tests_properties(debug_stream_contract_clean PROPERTIES FIXTURES_SETUP debug_stream_contract_dir)
add_test(NAME debug_stream_contract_disabled
    COMMAND debug_stream_contract "${debug_stream_contract_dir}" disabled)
add_test(NAME debug_stream_contract_enabled
    COMMAND debug_stream_contract "${debug_stream_contract_dir}")
set_tests_properties(debug_stream_contract_disabled debug_stream_contract_enabled
    PROPERTIES FIXTURES_REQUIRED debug_stream_contract_dir)
# The disabled run checks that nothing is created, so it runs before the enabled one.
set_tests_properties(debug_stream_contract_enabled PROPERTIES DEPENDS debug_stream_contract_disabled)

# Measures the CPU time of a waiting thread, so it runs alone in its own process.
if (WIN32 OR LINUX) # gpu_split_ring.cpp needs a per-thread CPU clock
    add_test(NAME gpu_split_ring COMMAND tests "[gpu_split]")
endif()

# needed for vma
if (NOT MSVC)
    target_compile_options(tests PRIVATE
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-conversion>
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-unused-variable>
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-unused-parameter>
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-missing-field-initializers>)
endif()

if (TARGET OpenSSL::Crypto)
    include(${CMAKE_SOURCE_DIR}/tools/loader-audit.cmake)
endif()
