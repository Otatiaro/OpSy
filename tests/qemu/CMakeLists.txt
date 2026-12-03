# On-target OpSy test suite, run under QEMU.
#
# The cross build one directory up proves the code compiles; the host suite
# proves the portable half behaves. Neither runs the scheduler. This one boots
# a real image on an emulated Cortex-M, with SysTick firing and context
# switches happening, which is the only way to exercise task termination,
# condition variable timeouts and priority changes.
#
#   cmake -S tests/qemu -B build-qemu -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE="$PWD/tests/cortex-m-toolchain.cmake" \
#         -DOPSY_COMPILER=gcc -DOPSY_TARGET=m4
#   cmake --build build-qemu
#   ctest --test-dir build-qemu --output-on-failure
#
# The ctest step needs qemu-system-arm on PATH.

cmake_minimum_required(VERSION 3.20)
project(opsy_qemu_tests LANGUAGES CXX ASM)

include(CTest)

if(NOT DEFINED OPSY_TARGET)
    set(OPSY_TARGET "m4" CACHE STRING "Cortex-M target: m3, m4, m7, m33")
endif()

# Per target: compiler flags, QEMU machine, and which linker script applies.
# mps2-an505 is ARMv8-M and boots Secure, where code lives at 0x10000000 and
# SRAM at 0x30000000 — the ARMv7-M addresses are the Non-secure aliases and
# lock the core up on entry.
if(OPSY_TARGET STREQUAL "m3")
    set(OPSY_CPU_FLAGS -mcpu=cortex-m3 -mthumb -mfloat-abi=soft)
    set(OPSY_QEMU_MACHINE mps2-an385)
    set(OPSY_LINKER_SCRIPT armv7m.ld)
elseif(OPSY_TARGET STREQUAL "m4")
    set(OPSY_CPU_FLAGS -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard)
    set(OPSY_QEMU_MACHINE mps2-an386)
    set(OPSY_LINKER_SCRIPT armv7m.ld)
elseif(OPSY_TARGET STREQUAL "m7")
    set(OPSY_CPU_FLAGS -mcpu=cortex-m7 -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard)
    set(OPSY_QEMU_MACHINE mps2-an500)
    set(OPSY_LINKER_SCRIPT armv7m.ld)
elseif(OPSY_TARGET STREQUAL "m33")
    set(OPSY_CPU_FLAGS -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard)
    set(OPSY_QEMU_MACHINE mps2-an505)
    set(OPSY_LINKER_SCRIPT armv8m.ld)
else()
    message(FATAL_ERROR "Unknown OPSY_TARGET: ${OPSY_TARGET} (expected m3, m4, m7 or m33)")
endif()

set(OPSY_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(OPSY_LINKER_SCRIPT_PATH ${CMAKE_CURRENT_SOURCE_DIR}/${OPSY_LINKER_SCRIPT})

# Optimisation level. The default (empty) is no -O at all, which is what makes
# the image debuggable. The CI also builds this suite at -O2: a whole class of
# defect -- a missing volatile on a memory-mapped register, a missing "memory"
# clobber on inline assembly -- exists only once the optimiser is allowed to
# reorder, cache and eliminate, so a suite built without -O proves nothing
# about them.
if(DEFINED OPSY_OPTIMISATION)
    add_compile_options(${OPSY_OPTIMISATION})
endif()

# Debug information in every image. It changes nothing in the code. The GDB
# scenarios stop inside OpSy and walk up to the caller, and with the
# compiler's frame descriptions in the image the debugger does that from
# them; without, it reads the prologue by hand, which not every debugger
# does alike -- gdb-multiarch 17 could not, from a stop in the scheduler on
# a Cortex-M3, where arm-none-eabi-gdb 14 could.
add_compile_options(-g)

add_executable(opsy_qemu_tests
    ${OPSY_ROOT}/scheduler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/startup.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/qemu_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/qemu_irq.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_condition_variable.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_critical_section.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_isr_lock.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_mutex.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_queue.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_routine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_scheduler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_semaphore.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_task.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_time.cpp
)

# OpSy is written in C++26. -DOPSY_CXX_STANDARD=23 builds it under the previous
# standard for an experiment; nothing promises that it still does.
if(NOT DEFINED OPSY_CXX_STANDARD)
    set(OPSY_CXX_STANDARD 26 CACHE STRING "C++ standard to build with")
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/../warnings.cmake)

# Everything an image of this suite is built with: the target flags, the
# warnings, the linker script and the bare-metal link.
function(opsy_qemu_image target)
    set_target_properties(${target} PROPERTIES SUFFIX ".elf")

    target_include_directories(${target} PRIVATE ${OPSY_ROOT} ${CMAKE_CURRENT_SOURCE_DIR})

    set_target_properties(${target} PROPERTIES
        CXX_STANDARD ${OPSY_CXX_STANDARD}
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )

    target_compile_options(${target} PRIVATE
        ${OPSY_CPU_FLAGS}
        -fno-exceptions -fno-rtti
        -ffunction-sections -fdata-sections
    )

    # GCC 16's libstdc++ checks its own preconditions in unoptimised builds
    # (_GLIBCXX_ASSERTIONS). A failed check calls a handler in the library
    # that is built with exceptions, so linking it drags the unwinder into an
    # image that has discarded its tables, and the link fails on __exidx_start.
    # The documented switch turns the checks off: the images keep OpSy's own
    # assertions, and the slow-core run stays within its budget at -O0.
    target_compile_definitions(${target} PRIVATE _GLIBCXX_NO_ASSERTIONS)

    opsy_strict_warnings(${target})

    target_link_options(${target} PRIVATE
        ${OPSY_CPU_FLAGS}
        # Repeated at link time, not just when compiling: the LLVM Embedded
        # Toolchain for Arm ships one runtime per configuration and picks which
        # to link from the flags it is given here. Without these it links the
        # variant built with exceptions and RTTI, which drags in the unwinder --
        # and the unwinder needs stderr, which a bare-metal image has not got.
        # Harmless with GCC, which has a single runtime.
        -fno-exceptions
        -fno-rtti
        -T${OPSY_LINKER_SCRIPT_PATH}
        -nostartfiles
        -Wl,--gc-sections
        # The image is one RWX load segment by design: code, .data's load image
        # and the vector table share the board's ZBT SRAM, and there is no MPU or
        # loader here to care. Binutils 2.39+ warns about it on every link, so the
        # warning is turned off -- but only for GNU ld: lld does not warn about
        # it, does not know the option, and fails the link on the unknown
        # argument rather than ignoring it.
        $<$<CXX_COMPILER_ID:GNU>:-Wl,--no-warn-rwx-segments>
        -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/${target}.map
    )

    # Relink when the linker script changes.
    set_target_properties(${target} PROPERTIES LINK_DEPENDS ${OPSY_LINKER_SCRIPT_PATH})
endfunction()

opsy_qemu_image(opsy_qemu_tests)

# scheduler::start on a vector table that will not take its handlers. A
# separate image, because it must stop there: see test_start_check.cpp.
add_executable(opsy_qemu_start_check
    ${OPSY_ROOT}/scheduler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/startup.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_start_check.cpp
)

opsy_qemu_image(opsy_qemu_start_check)

# What a program does to its tasks before scheduler::start. A separate image,
# because it is about the time before start: see test_before_start.cpp.
add_executable(opsy_qemu_before_start
    ${OPSY_ROOT}/scheduler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/startup.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_before_start.cpp
)

opsy_qemu_image(opsy_qemu_before_start)

# notify_one in an interrupt more urgent than the condition variable's lock. A
# separate image, because it must stop there: see test_notify_check.cpp.
add_executable(opsy_qemu_notify_check
    ${OPSY_ROOT}/scheduler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/startup.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/qemu_irq.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_notify_check.cpp
)

opsy_qemu_image(opsy_qemu_notify_check)

# Every fault through opsy::fault_isrs, decoded and stepped over. A separate
# image: it owns the vector table and the fault configuration, and its last
# case ends the run from the handler. See test_faults.cpp.
add_executable(opsy_qemu_faults
    ${OPSY_ROOT}/scheduler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/startup.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_faults.cpp
)

opsy_qemu_image(opsy_qemu_faults)
# Its opsy_hooks.hpp records hook::fault, for the handler to check.
target_include_directories(opsy_qemu_faults PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/faults)

# hook::task_priority_changed against the effective priorities the scheduler
# goes through. A separate image: its opsy_hooks.hpp records the hook, and the
# main suite's image takes the hooks of whoever builds it. See
# test_priority_hook.cpp.
add_executable(opsy_qemu_priority
    ${OPSY_ROOT}/scheduler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/startup.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/qemu_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/qemu_irq.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_priority_hook.cpp
)

opsy_qemu_image(opsy_qemu_priority)
target_include_directories(opsy_qemu_priority PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/priority)

# The paths through OpSy that cost, each between two markers: see bench.cpp.
# A separate image with its own include directory, so that its opsy_hooks.hpp
# is the one scheduler.cpp sees in this target and in no other. Under QEMU,
# bench/profile.py counts the instructions between the markers from the
# execution trace; on a board (-DOPSY_BENCH_BOARD=stm32h563zi) the markers
# read the cycle counter and the image prints cycles. -DOPSY_BENCH_POINTS=ON
# adds the timestamps along a wake-up, which run inside the measure: the
# baselines are taken without them.
option(OPSY_BENCH_POINTS "Timestamps along a wake-up in the bench image, inside the measure" OFF)
add_executable(opsy_qemu_bench
    ${OPSY_ROOT}/scheduler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/startup.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/bench/bench.cpp
)

if(DEFINED OPSY_BENCH_BOARD)
    set(OPSY_LINKER_SCRIPT_PATH ${CMAKE_CURRENT_SOURCE_DIR}/bench/${OPSY_BENCH_BOARD}.ld)
    target_compile_definitions(opsy_qemu_bench PRIVATE OPSY_BENCH_BOARD)
endif()
if(OPSY_BENCH_POINTS)
    if(NOT DEFINED OPSY_BENCH_BOARD)
        message(WARNING "OPSY_BENCH_POINTS without OPSY_BENCH_BOARD: QEMU has no cycle counter, every point reads 0")
    endif()
    target_compile_definitions(opsy_qemu_bench PRIVATE OPSY_BENCH_POINTS)
endif()

opsy_qemu_image(opsy_qemu_bench)
target_include_directories(opsy_qemu_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/bench)

if(DEFINED OPSY_BENCH_BOARD)
    set(OPSY_LINKER_SCRIPT_PATH ${CMAKE_CURRENT_SOURCE_DIR}/${OPSY_LINKER_SCRIPT})
endif()

# The runner turns QEMU's output into a verdict. QEMU maps every non-zero
# application exit code onto a process status of 1, and a hung image would
# otherwise look like a pass, so the script insists on seeing the RESULT line.
add_test(
    NAME opsy_qemu_tests_${OPSY_TARGET}
    COMMAND ${CMAKE_COMMAND}
            -DQEMU_MACHINE=${OPSY_QEMU_MACHINE}
            -DIMAGE=$<TARGET_FILE:opsy_qemu_tests>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_qemu.cmake
)

# The same image on a core sixteen times slower. A case that passes at the
# nominal speed and fails here depends on how much a task gets done per tick
# rather than on what the scheduler decides -- see run_qemu.cmake.
add_test(
    NAME opsy_qemu_tests_slow_${OPSY_TARGET}
    COMMAND ${CMAKE_COMMAND}
            -DQEMU_MACHINE=${OPSY_QEMU_MACHINE}
            -DIMAGE=$<TARGET_FILE:opsy_qemu_tests>
            -DQEMU_ICOUNT_SHIFT=9
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_qemu.cmake
)

add_test(
    NAME opsy_qemu_start_check_${OPSY_TARGET}
    COMMAND ${CMAKE_COMMAND}
            -DQEMU_MACHINE=${OPSY_QEMU_MACHINE}
            -DIMAGE=$<TARGET_FILE:opsy_qemu_start_check>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_qemu.cmake
)

add_test(
    NAME opsy_qemu_before_start_${OPSY_TARGET}
    COMMAND ${CMAKE_COMMAND}
            -DQEMU_MACHINE=${OPSY_QEMU_MACHINE}
            -DIMAGE=$<TARGET_FILE:opsy_qemu_before_start>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_qemu.cmake
)

add_test(
    NAME opsy_qemu_notify_check_${OPSY_TARGET}
    COMMAND ${CMAKE_COMMAND}
            -DQEMU_MACHINE=${OPSY_QEMU_MACHINE}
            -DIMAGE=$<TARGET_FILE:opsy_qemu_notify_check>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_qemu.cmake
)

add_test(
    NAME opsy_qemu_faults_${OPSY_TARGET}
    COMMAND ${CMAKE_COMMAND}
            -DQEMU_MACHINE=${OPSY_QEMU_MACHINE}
            -DIMAGE=$<TARGET_FILE:opsy_qemu_faults>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_qemu.cmake
)

add_test(
    NAME opsy_qemu_priority_${OPSY_TARGET}
    COMMAND ${CMAKE_COMMAND}
            -DQEMU_MACHINE=${OPSY_QEMU_MACHINE}
            -DIMAGE=$<TARGET_FILE:opsy_qemu_priority>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_qemu.cmake
)

add_test(
    NAME opsy_qemu_bench_${OPSY_TARGET}
    COMMAND ${CMAKE_COMMAND}
            -DQEMU_MACHINE=${OPSY_QEMU_MACHINE}
            -DIMAGE=$<TARGET_FILE:opsy_qemu_bench>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/run_qemu.cmake
)

set_tests_properties(
    opsy_qemu_tests_${OPSY_TARGET}
    opsy_qemu_tests_slow_${OPSY_TARGET}
    opsy_qemu_start_check_${OPSY_TARGET}
    opsy_qemu_notify_check_${OPSY_TARGET}
    opsy_qemu_faults_${OPSY_TARGET}
    opsy_qemu_priority_${OPSY_TARGET}
    opsy_qemu_bench_${OPSY_TARGET}
    PROPERTIES TIMEOUT 120)

# OpSy never allocates, so an image built on it should contain no allocator.
# Checked on the linked image because that is where one appears: a single
# construct reaching the global operator new or delete is enough for the
# linker to pull in malloc, free and the _sbrk under them, and nothing about
# it fails to build. See check_no_heap.cmake.
get_filename_component(OPSY_TOOLCHAIN_BIN ${CMAKE_CXX_COMPILER} DIRECTORY)

find_program(OPSY_NM
    NAMES ${CMAKE_CXX_COMPILER_TARGET}-nm arm-none-eabi-nm llvm-nm nm
    HINTS ${OPSY_TOOLCHAIN_BIN}
)

if(OPSY_NM)
    add_test(
        NAME opsy_no_heap_${OPSY_TARGET}
        COMMAND ${CMAKE_COMMAND}
                -DNM=${OPSY_NM}
                -DIMAGE=$<TARGET_FILE:opsy_qemu_tests>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/check_no_heap.cmake
    )
else()
    message(STATUS "no-heap check skipped: no nm found next to ${CMAKE_CXX_COMPILER}")
endif()

# The debugger-driven scenarios run against this same image: they stop it at
# chosen instructions to reach states the suite above cannot produce on its
# own. See tests/gdb/scenarios.cmake.
include(${CMAKE_CURRENT_SOURCE_DIR}/../gdb/scenarios.cmake)
