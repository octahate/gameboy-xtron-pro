cmake_minimum_required(VERSION 3.16)
project(gameboy_xtron C CXX ASM)

set(ROOT_DIR "${CMAKE_CURRENT_LIST_DIR}/..")
set(THIRD_PARTY "${ROOT_DIR}/third_party")
set(CODAL_UTILS_LOCATION "${CMAKE_CURRENT_LIST_DIR}/codal_utils.cmake")
set(CODAL_TARGET_PROCESSOR "STM32F4")
set(device.processor "STM32F4")
set(CODAL_VERSION_STRING "xtron-gameboy")

set(CPU_FLAGS "-mcpu=cortex-m4 -mthumb -mfloat-abi=softfp -mfpu=fpv4-sp-d16")
set(COMMON_DEFS "-DSTM32F4 -DSTM32F412Rx -include ${CMAKE_CURRENT_LIST_DIR}/codal_extra_definitions.h -include ${THIRD_PARTY}/codal-xtron/inc/localconf.h")

set(CMAKE_C_FLAGS   "${CPU_FLAGS} ${COMMON_DEFS} -O3 -std=gnu99 -fwrapv -ffunction-sections -fdata-sections -Wno-array-bounds -Wno-unused-label -Wno-unused-variable")
set(CMAKE_CXX_FLAGS "${CPU_FLAGS} ${COMMON_DEFS} -O3 -std=gnu++11 -fwrapv -fno-rtti -fno-threadsafe-statics -fno-exceptions -fno-unwind-tables -fno-use-cxa-atexit -ffunction-sections -fdata-sections -Wno-array-bounds -Wno-register")
set(CMAKE_ASM_FLAGS "${CPU_FLAGS} ${COMMON_DEFS} -fno-exceptions -fno-unwind-tables")

set(CMAKE_EXE_LINKER_FLAGS "${CPU_FLAGS} -Wl,--no-wchar-size-warning -Wl,--gc-sections -Wl,--sort-common -Wl,--sort-section=alignment -specs=nosys.specs -specs=nano.specs")

include("${CODAL_UTILS_LOCATION}")
RECURSIVE_FIND_DIR(STM32_CUBE_INC "${THIRD_PARTY}/codal-stm32/stm32cube/stm32f4xx" "*.h")
RECURSIVE_FIND_DIR(STM32_INC      "${THIRD_PARTY}/codal-stm32/inc" "*.h")
RECURSIVE_FIND_DIR(XTRON_INC      "${THIRD_PARTY}/codal-xtron/inc" "*.h")
RECURSIVE_FIND_DIR(XTRON_MOD_INC  "${THIRD_PARTY}/codal-xtron/model" "*.h")
include_directories(${THIRD_PARTY} ${STM32_INC} ${STM32_CUBE_INC} ${XTRON_INC} ${XTRON_MOD_INC})

add_subdirectory("${THIRD_PARTY}/codal-core"  "${CMAKE_BINARY_DIR}/codal-core")
add_subdirectory("${THIRD_PARTY}/codal-stm32" "${CMAKE_BINARY_DIR}/codal-stm32")
add_subdirectory("${THIRD_PARTY}/codal-xtron" "${CMAKE_BINARY_DIR}/codal-xtron")

set(CMAKE_EXE_LINKER_FLAGS "${CPU_FLAGS} -Wl,--no-wchar-size-warning -Wl,--gc-sections -Wl,--sort-common -Wl,--sort-section=alignment -specs=nosys.specs -specs=nano.specs -T\"${CMAKE_CURRENT_LIST_DIR}/stm32f412.ld\"")

add_executable(gameboy_xtron.elf
    "${CMAKE_CURRENT_LIST_DIR}/main.cpp"
    "${ROOT_DIR}/runtime/gb_core.c"
)

target_include_directories(gameboy_xtron.elf PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
    "${ROOT_DIR}/runtime"
)

target_link_libraries(gameboy_xtron.elf
    -Wl,--start-group
    codal-xtron
    codal-stm32
    codal-core
    -Wl,--end-group
    m
)

add_custom_command(TARGET gameboy_xtron.elf POST_BUILD
    COMMAND ${CMAKE_SIZE} gameboy_xtron.elf
    COMMAND ${CMAKE_OBJCOPY} -O binary gameboy_xtron.elf gameboy_xtron.bin
    COMMAND python3 "${ROOT_DIR}/tools/uf2conv.py" -b 0x08010000 -o gameboy_xtron.uf2 gameboy_xtron.bin
    COMMENT "Generating gameboy_xtron.bin and gameboy_xtron.uf2"
)
