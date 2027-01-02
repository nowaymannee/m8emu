add_executable(test_fat
    test_fat.c
    ${CMAKE_SOURCE_DIR}/core/storage/fat.c
)
target_include_directories(test_fat PRIVATE ${CMAKE_SOURCE_DIR}/core/storage)
set_target_properties(test_fat PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
if(NOT MSVC)
    target_compile_options(test_fat PRIVATE -Wall -Wextra -Werror -UNDEBUG)
endif()
add_test(NAME fat_unit COMMAND test_fat)
set_tests_properties(fat_unit PROPERTIES TIMEOUT 30)

if(UNIX)
    add_executable(test_vvfat
        test_vvfat.c
        ${CMAKE_SOURCE_DIR}/core/storage/vvfat.c
        ${CMAKE_SOURCE_DIR}/core/storage/fat.c
    )
    target_include_directories(test_vvfat PRIVATE ${CMAKE_SOURCE_DIR}/core/storage)
    set_target_properties(test_vvfat PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    if(NOT MSVC)
        target_compile_options(test_vvfat PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    endif()
    add_test(NAME vvfat_unit COMMAND test_vvfat)
    set_tests_properties(vvfat_unit PROPERTIES TIMEOUT 60)
endif()

add_executable(test_queue
    test_queue.c
    ${CMAKE_SOURCE_DIR}/hosts/sdl/common/queue.c
)
target_include_directories(test_queue PRIVATE ${CMAKE_SOURCE_DIR}/hosts/sdl/common)
set_target_properties(test_queue PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
if(NOT MSVC)
    target_compile_options(test_queue PRIVATE -Wall -Wextra -Werror -UNDEBUG)
endif()
add_test(NAME queue_unit COMMAND test_queue)
set_tests_properties(queue_unit PROPERTIES TIMEOUT 30)

if(TARGET SDL3::SDL3)
    add_executable(test_audio
        test_audio.c
        ${CMAKE_SOURCE_DIR}/hosts/sdl/common/audio.c
        ${CMAKE_SOURCE_DIR}/hosts/sdl/common/audio_clock_sdl.c
    )
    target_include_directories(test_audio PRIVATE
        ${CMAKE_SOURCE_DIR}/hosts/sdl/common
        ${CMAKE_SOURCE_DIR}/core/platform
    )
    target_link_libraries(test_audio PRIVATE SDL3::SDL3 m)
    set_target_properties(test_audio PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    if(NOT MSVC)
        target_compile_options(test_audio PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    endif()
    add_test(NAME audio_unit COMMAND test_audio)
    set_tests_properties(audio_unit PROPERTIES TIMEOUT 30)
endif()

if(TARGET m8emu AND NOT M8_RUNTIME_ONLY)
    add_test(NAME smoke_headless_demo
        COMMAND $<TARGET_FILE:m8emu> --headless --demo simple --consumer simulated --play --queue-ms 100 --seconds 1
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
    set_tests_properties(smoke_headless_demo PROPERTIES TIMEOUT 60)
endif()

add_executable(test_firmware_profile
    test_firmware_profile.c
    ${CMAKE_SOURCE_DIR}/core/machine/firmware_profile.c
)
target_include_directories(test_firmware_profile PRIVATE
    ${CMAKE_SOURCE_DIR}/core/machine
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/core/include/m8emu
    ${CMAKE_SOURCE_DIR}/core/engine
    ${CMAKE_SOURCE_DIR}/core/storage
    ${CMAKE_SOURCE_DIR}/core/platform
    ${CMAKE_SOURCE_DIR}/aot
)
target_compile_definitions(test_firmware_profile PRIVATE M8RT_PURE_NATIVE=1 M8RT_NATIVE_ENGINE=1)
set_target_properties(test_firmware_profile PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
if(NOT MSVC)
    target_compile_options(test_firmware_profile PRIVATE -Wall -Wextra -Werror -UNDEBUG)
endif()
add_test(NAME firmware_profile_unit COMMAND test_firmware_profile)
set_tests_properties(firmware_profile_unit PROPERTIES TIMEOUT 30)

if(UNIX)
    add_executable(test_card_platform
        test_card_platform.c
        ${CMAKE_SOURCE_DIR}/core/platform/card_platform_posix.c
    )
    target_include_directories(test_card_platform PRIVATE ${CMAKE_SOURCE_DIR}/core/platform)
    set_target_properties(test_card_platform PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    if(NOT MSVC)
        target_compile_options(test_card_platform PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    endif()
    add_test(NAME card_platform_unit COMMAND test_card_platform)
    set_tests_properties(card_platform_unit PROPERTIES TIMEOUT 30)
endif()

if(TARGET m8rt AND EXISTS "${CMAKE_BINARY_DIR}/firmware/M8_V6_5_2C_HEADLESS.bin")
    add_executable(test_midi_core test_midi_core.c)
    target_include_directories(test_midi_core PRIVATE ${CMAKE_SOURCE_DIR}/core/include)
    target_link_libraries(test_midi_core PRIVATE m8rt)
    target_compile_definitions(test_midi_core PRIVATE M8_TEST_FIRMWARE="${CMAKE_BINARY_DIR}/firmware/M8_V6_5_2C_HEADLESS.bin")
    set_target_properties(test_midi_core PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON BUILD_RPATH_USE_ORIGIN ON)
    if(NOT MSVC)
        target_compile_options(test_midi_core PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    endif()
    add_test(NAME midi_core_unit COMMAND test_midi_core)
    set_tests_properties(midi_core_unit PROPERTIES TIMEOUT 30)
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64|ARM64")
    add_executable(test_jit_arm64
        test_jit_arm64.c
        ${CMAKE_SOURCE_DIR}/core/engine/jit-arm64.c
        ${CMAKE_SOURCE_DIR}/core/engine/thumb-interpreter.c
    )
    target_include_directories(test_jit_arm64 PRIVATE
        ${CMAKE_SOURCE_DIR}/core/machine
        ${CMAKE_SOURCE_DIR}/core/include
        ${CMAKE_SOURCE_DIR}/core/include/m8emu
        ${CMAKE_SOURCE_DIR}/core/engine
        ${CMAKE_SOURCE_DIR}/core/storage
        ${CMAKE_SOURCE_DIR}/core/platform
        ${CMAKE_SOURCE_DIR}/aot
    )
    target_compile_definitions(test_jit_arm64 PRIVATE M8RT_PURE_NATIVE=1 M8RT_NATIVE_ENGINE=1)
    set_target_properties(test_jit_arm64 PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    if(NOT MSVC)
        target_compile_options(test_jit_arm64 PRIVATE -Wall -Wextra -Werror -UNDEBUG)
        set_source_files_properties(${CMAKE_SOURCE_DIR}/core/engine/thumb-interpreter.c PROPERTIES
            COMPILE_OPTIONS "-fno-fast-math;-frounding-math;-ffp-contract=off")
    endif()
    target_link_libraries(test_jit_arm64 PRIVATE m)
    add_test(NAME jit_arm64_unit COMMAND test_jit_arm64)
    set_tests_properties(jit_arm64_unit PROPERTIES TIMEOUT 30)
endif()
