cmake_minimum_required(VERSION 3.16)

project(perspicua C ASM)

# Toolchain check
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Generic")
    message(FATAL_ERROR "Please use the toolchain file: cmake -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-none-elf.cmake ..")
endif()

# Global Options
option(USE_COLOR "Enable colored output" ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Kernel Configuration (Kconfig-lite)
option(CONFIG_SMP      "Enable symmetric multiprocessing (multi-core)" ON)
option(CONFIG_TESTS    "Build in-kernel test suites and run them at boot" OFF)
# It costs every lock on every core, so by default it checks the test builds and stays out of the kernel that ships.
option(CONFIG_LOCKDEP  "Enable lock dependency validator (debug)" ${CONFIG_TESTS})
# With watchdog=on on the boot command line a panic resets the board: at once when
# this is OFF, and after 10 s without a key press when it is ON.
option(CONFIG_KDB_ON_PANIC "Drop into the interactive debugger on a kernel panic (blocks on UART input)" ON)
option(CONFIG_UBSAN    "Panic on undefined behaviour in the kernel (-fsanitize=undefined)" OFF)
set(CONFIG_CRASH_TEST "" CACHE STRING "Deliberate boot-time crash trigger: empty (none), stack, ubsan, heap, watchdog")
set_property(CACHE CONFIG_CRASH_TEST PROPERTY STRINGS "" stack ubsan heap watchdog)
get_property(_crash_tests CACHE CONFIG_CRASH_TEST PROPERTY STRINGS)
if(NOT CONFIG_CRASH_TEST IN_LIST _crash_tests)
    list(TRANSFORM _crash_tests PREPEND "'" OUTPUT_VARIABLE _shown)
    list(TRANSFORM _shown APPEND "'")
    list(JOIN _shown ", " _shown)
    message(FATAL_ERROR "Invalid CONFIG_CRASH_TEST='${CONFIG_CRASH_TEST}'. Allowed values: ${_shown}")
endif()
if(CONFIG_CRASH_TEST STREQUAL "ubsan" AND NOT CONFIG_UBSAN)
    message(FATAL_ERROR "CONFIG_CRASH_TEST=ubsan needs CONFIG_UBSAN=ON")
endif()
set(CONFIG_NR_CPUS 4 CACHE STRING "Number of CPU cores (1-4)")
set(CONFIG_MAX_PROCESSES 128 CACHE STRING "Process table slots (one pointer each; PCBs allocated on demand)")
set(CONFIG_MAX_FDS 64 CACHE STRING "Open file descriptors per process")

# One generated header carries the configuration, force-included into every
# translation unit compiled as kernel code. Passing these as -D per target was
# how libk came to be built without CONFIG_NR_CPUS while the kernel had it:
# arch/cpu.h then sized CPU_MAX_CORES at 4 on one side and at the configured
# value on the other. A single -include cannot drift that way.
configure_file(cmake/config.h.in ${CMAKE_BINARY_DIR}/include/config.h @ONLY)

set(KERNEL_CONFIG_INCLUDE ${CMAKE_BINARY_DIR}/include)
set(KERNEL_CONFIG_FORCE_INCLUDE -include ${CMAKE_BINARY_DIR}/include/config.h)

# For the kernel and libk only: userspace has no handlers.
set(KERNEL_SANITIZE_FLAGS "")
if(CONFIG_UBSAN)
    set(KERNEL_SANITIZE_FLAGS $<$<COMPILE_LANGUAGE:C>:-fsanitize=undefined>)
endif()

# Build Type Logic
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING
        "Build type: RelWithDebInfo (-O2 -g), Debug (-O0 -g), Release (-O2)" FORCE)
endif()

# Dependency Checks (Configuration Phase)
find_program(MFORMAT mformat)
find_program(MCOPY mcopy)
find_program(QEMU qemu-system-aarch64)

if(NOT MFORMAT OR NOT MCOPY)
    message(FATAL_ERROR "mtools (mformat, mcopy) not found. Required for SD image generation.")
endif()

if(NOT QEMU)
    message(WARNING "qemu-system-aarch64 not found. 'run' targets will fail.")
endif()


# Subdirectories
add_subdirectory(libc)
add_subdirectory(kernel)
add_subdirectory(user)

# Helper for QEMU targets
set(DTB "${CMAKE_SOURCE_DIR}/pi4-boot/bcm2711-rpi-4-b.dtb")
set(KERNEL_ELF "${CMAKE_BINARY_DIR}/kernel/kernel8.elf")
set(KERNEL_IMG "${CMAKE_BINARY_DIR}/kernel/kernel8.img")
set(SD_IMAGE "${CMAKE_BINARY_DIR}/sdcard.img")

set(QEMU_FLAGS -M raspi4b -serial stdio -display none -dtb ${DTB} -kernel ${KERNEL_IMG})
set(QEMU_FLAGS_GUI -M raspi4b -serial vc -dtb ${DTB} -kernel ${KERNEL_IMG})
set(QEMU_SD_FLAGS -drive file=${SD_IMAGE},format=raw,if=sd)

# SD card image, built whole from a fresh staging directory whenever a program or
# README.md changes: a removed or renamed program leaves nothing behind, and an
# unchanged tree leaves the image alone. Programs go on without debug info, keeping
# their link times (-p, then mcopy -m); the volume serial is fixed (-N 0).
set(SD_STAGE ${CMAKE_BINARY_DIR}/sdcard-stage)
set(SD_STAGE_CMDS "")
foreach(elf ${USER_ELFS})
    get_filename_component(elf_name ${elf} NAME)
    list(APPEND SD_STAGE_CMDS COMMAND ${CMAKE_OBJCOPY} -p --strip-debug ${elf} ${SD_STAGE}/bin/${elf_name})
endforeach()

add_custom_command(
    OUTPUT ${SD_IMAGE}
    COMMAND ${CMAKE_COMMAND} -E remove_directory ${SD_STAGE}
    COMMAND ${CMAKE_COMMAND} -E remove -f ${SD_IMAGE}.tmp
    COMMAND ${CMAKE_COMMAND} -E make_directory ${SD_STAGE}/bin
    ${SD_STAGE_CMDS}
    COMMAND dd if=/dev/zero of=${SD_IMAGE}.tmp bs=1M count=32 status=none
    COMMAND ${MFORMAT} -i ${SD_IMAGE}.tmp -N 0 -F ::
    COMMAND ${MCOPY} -m -s -i ${SD_IMAGE}.tmp ${SD_STAGE}/bin ::/
    COMMAND ${MCOPY} -m -i ${SD_IMAGE}.tmp ${CMAKE_SOURCE_DIR}/README.md ::/
    COMMAND ${CMAKE_COMMAND} -E rename ${SD_IMAGE}.tmp ${SD_IMAGE}
    DEPENDS ${USER_ELFS} ${CMAKE_SOURCE_DIR}/README.md
    COMMENT "Building FAT32 SD card image"
    VERBATIM
)

add_custom_target(sdcard DEPENDS ${SD_IMAGE})

# QEMU Run target
add_custom_target(run
    COMMAND ${QEMU} ${QEMU_FLAGS} ${QEMU_SD_FLAGS}
    DEPENDS kernel8.elf sdcard
    USES_TERMINAL
)

add_custom_target(run-gui
    COMMAND ${QEMU} ${QEMU_FLAGS_GUI} ${QEMU_SD_FLAGS}
    DEPENDS kernel8.elf sdcard
    USES_TERMINAL
)

add_custom_target(debug
    COMMAND ${QEMU} ${QEMU_FLAGS} ${QEMU_SD_FLAGS} -s -S
    DEPENDS kernel8.elf sdcard
    USES_TERMINAL
)

# Provide the GDB command directly as a target for convenience (run debug target in another terminal).
# A distribution's hosted cross toolchain ships no gdb of its own: gdb-multiarch stands in.
find_program(GDB NAMES ${CROSS_COMPILE}gdb aarch64-none-elf-gdb aarch64-elf-gdb gdb-multiarch)
set(GDB_HELPERS "${CMAKE_SOURCE_DIR}/scripts/gdb_helpers.py")
if(GDB)
    add_custom_target(gdb
        COMMAND ${GDB}
            -ex "source ${GDB_HELPERS}"
            -ex "target remote :1234"
            -ex "layout split"
            ${KERNEL_ELF}
        DEPENDS kernel8.elf
        USES_TERMINAL
    )
else()
    add_custom_target(gdb
        COMMAND ${CMAKE_COMMAND} -E echo "No AArch64 gdb found: install ${CROSS_COMPILE}gdb or gdb-multiarch"
        COMMAND ${CMAKE_COMMAND} -E false
    )
endif()

add_custom_target(disasm
    COMMAND ${CMAKE_OBJDUMP} -d -S ${KERNEL_ELF}
    DEPENDS kernel8.elf
    USES_TERMINAL
)

# Analysis targets
add_custom_target(size
    COMMAND ${CMAKE_SIZE} ${KERNEL_ELF}
    DEPENDS kernel8.elf
)

add_custom_target(symbols
    COMMAND ${CMAKE_NM} -n ${KERNEL_ELF}
    DEPENDS kernel8.elf
)
