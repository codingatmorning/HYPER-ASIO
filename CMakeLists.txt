cmake_minimum_required(VERSION 3.20)
project(HyperAsio VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

option(HYPERASIO_NATIVE "Optimize for the CPU of this machine (the binary may not run elsewhere)" OFF)
option(HYPERASIO_TESTS "Build tests and the benchmark" ON)

find_package(Threads REQUIRED)

add_library(hyperasio_flags INTERFACE)
target_include_directories(hyperasio_flags INTERFACE include src)
target_link_libraries(hyperasio_flags INTERFACE Threads::Threads)
if(MSVC)
  target_compile_options(hyperasio_flags INTERFACE /W4 /permissive- /Zc:__cplusplus $<$<CONFIG:Release>:/O2 /Ob3 /Gy>)
else()
  target_compile_options(hyperasio_flags INTERFACE -Wall -Wextra $<$<CONFIG:Release>:-O3>)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^i.86$")
    # x87 would be slower, and a 32-bit build has no fence or 128-bit store without SSE2.
    target_compile_options(hyperasio_flags INTERFACE -msse2 -mfpmath=sse)
  endif()
  if(HYPERASIO_NATIVE)
    target_compile_options(hyperasio_flags INTERFACE -march=native)
  endif()
endif()

add_library(hyperasio_core STATIC
  src/core/cpu.cpp
  src/device/convert.cpp
  src/device/factory.cpp
  src/device/sim_device.cpp
  src/driver/driver.cpp
  src/driver/settings.cpp
  src/driver/status.cpp)
set_target_properties(hyperasio_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(hyperasio_core PUBLIC hyperasio_flags)
target_compile_definitions(hyperasio_core PRIVATE HYPERASIO_VERSION="${PROJECT_VERSION}")

add_library(hyperasio_panel_model STATIC src/panel/model.cpp)
target_link_libraries(hyperasio_panel_model PUBLIC hyperasio_core)

if(WIN32)
  target_compile_definitions(hyperasio_flags INTERFACE _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX)
  target_sources(hyperasio_core PRIVATE
    src/device/hardware.cpp
    src/device/ks_transport.cpp
    src/device/wavert_device.cpp
    src/device/windows_audio.cpp
    src/device/windows_line.cpp
    src/platform/realtime_win.cpp)
  target_link_libraries(hyperasio_core PUBLIC avrt winmm setupapi ksuser ole32 advapi32 user32 uuid)
  if(MINGW)
    # Self-contained binaries: no MinGW runtime DLLs next to the driver.
    target_link_libraries(hyperasio_core PUBLIC ksguid)
    target_link_options(hyperasio_flags INTERFACE -static)
  endif()

  add_library(hyperasio SHARED src/driver/dll.cpp src/driver/hyperasio.def)
  set_target_properties(hyperasio PROPERTIES PREFIX "")
  target_link_libraries(hyperasio PRIVATE hyperasio_core)

  add_executable(hyperasioctl tools/hyperasioctl.cpp)
  target_link_libraries(hyperasioctl PRIVATE hyperasio_core)

  enable_language(RC)
  set(panel_resources src/panel/panel.rc)
  if(MSVC)
    list(APPEND panel_resources src/panel/panel.manifest)
  endif()
  set_source_files_properties(src/panel/panel.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/src/panel/panel.manifest;${CMAKE_SOURCE_DIR}/src/panel/panel.ico")
  add_library(hyperasio_panel_window STATIC src/panel/panel.cpp src/panel/install.cpp)
  target_link_libraries(hyperasio_panel_window PUBLIC hyperasio_panel_model comctl32 gdi32 shell32)
  # The driver opens this program when a host asks for its control panel.
  add_executable(hyperasio_panel WIN32 src/panel/main.cpp ${panel_resources})
  set_target_properties(hyperasio_panel PROPERTIES OUTPUT_NAME hyperasio-panel)
  target_link_libraries(hyperasio_panel PRIVATE hyperasio_panel_window)

  install(TARGETS hyperasio hyperasio_panel hyperasioctl RUNTIME DESTINATION .)
else()
  # The driver object, engine and tests also build here, against the simulated device.
  target_sources(hyperasio_core PRIVATE src/platform/realtime_posix.cpp)
endif()

if(HYPERASIO_TESTS)
  enable_testing()
  function(hyperasio_test name)
    add_executable(${name} tests/${name}.cpp)
    target_include_directories(${name} PRIVATE tests)
    target_link_libraries(${name} PRIVATE hyperasio_core)
  endfunction()

  hyperasio_test(frame_copy_test)
  add_test(NAME frame_copy COMMAND frame_copy_test)

  hyperasio_test(paced_ring_test)
  add_test(NAME paced_ring COMMAND paced_ring_test)

  hyperasio_test(panel_model_test)
  target_link_libraries(panel_model_test PRIVATE hyperasio_panel_model)
  add_test(NAME panel_model COMMAND panel_model_test)

  hyperasio_test(engine_test)
  foreach(case sub_sample_lead round_trip hardware_sweep slow_callback stall long_stall stall_silence drift
               position_model register_glitch late_report)
    add_test(NAME engine.${case} COMMAND engine_test ${case})
  endforeach()

  # Real-time tests spin on fixed cores, so they must not run beside anything else.
  hyperasio_test(driver_test)
  set(realtime contract loopback output_ready lifecycle settings_change reset_inside_message)
  foreach(case ${realtime})
    add_test(NAME driver.${case} COMMAND driver_test ${case})
    set_tests_properties(driver.${case} PROPERTIES RUN_SERIAL ON)
  endforeach()

  if(WIN32)
    hyperasio_test(wavert_test)
    add_test(NAME wavert COMMAND wavert_test)
    hyperasio_test(hardware_test)
    add_test(NAME hardware.choice COMMAND hardware_test choice)
    add_test(NAME hardware.stream COMMAND hardware_test stream)
    hyperasio_test(dll_test)
    add_test(NAME dll COMMAND dll_test $<TARGET_FILE:hyperasio>)
    hyperasio_test(panel_test)
    target_sources(panel_test PRIVATE ${panel_resources})
    target_link_libraries(panel_test PRIVATE hyperasio_panel_window)
    add_test(NAME panel COMMAND panel_test)
    set_tests_properties(wavert hardware.choice hardware.stream dll panel PROPERTIES RUN_SERIAL ON)
  endif()

  add_executable(latency_bench bench/latency_bench.cpp)
  target_include_directories(latency_bench PRIVATE tests)
  target_link_libraries(latency_bench PRIVATE hyperasio_core)
endif()
