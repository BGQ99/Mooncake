include_guard(GLOBAL)

if(APPLE)
  # macOS has no usable ibverbs; build yalantinglibs RPC over TCP only.
  set(YLT_ENABLE_IBV
      OFF
      CACHE BOOL "Enable yalantinglibs ibverbs support")
elseif(USE_SHCA)
  # SHCA redefines IB LID as u17, which stock yalanting ib_socket.hpp cannot
  # compile against. Control-plane RPC stays on TCP here; data-plane RDMA goes
  # through Transfer Engine / SHCA, not yalanting ibverbs.
  set(YLT_ENABLE_IBV
      OFF
      CACHE BOOL "Enable yalantinglibs ibverbs support" FORCE)
  message(STATUS "USE_SHCA=ON: forcing YLT_ENABLE_IBV=OFF")
else()
  set(YLT_ENABLE_IBV
      ON
      CACHE BOOL "Enable yalantinglibs ibverbs support")
endif()

option(YLT_ENABLE_URMA "Enable the yalantinglibs URMA RPC transport" OFF)

get_filename_component(_ylt_source_dir
                       "${CMAKE_CURRENT_LIST_DIR}/../extern/yalantinglibs"
                       ABSOLUTE)
option(MOONCAKE_YLT_UB_RELIABILITY "Build YLT's optional Reliable Device provider" OFF)
if(MOONCAKE_YLT_UB_RELIABILITY AND NOT YLT_ENABLE_URMA)
  message(FATAL_ERROR "MOONCAKE_YLT_UB_RELIABILITY requires YLT_ENABLE_URMA")
endif()
if(EXISTS "${_ylt_source_dir}/CMakeLists.txt")
  message(STATUS "Using yalantinglibs submodule: ${_ylt_source_dir}")
  add_subdirectory("${_ylt_source_dir}"
                   "${CMAKE_CURRENT_BINARY_DIR}/extern/ylt" EXCLUDE_FROM_ALL)
  set(_mooncake_ylt_asio_hints "${_ylt_source_dir}/include")

  # Suppress warnings for CMake before 3.25.
  get_target_property(_ylt_include_dirs yalantinglibs::yalantinglibs
                      INTERFACE_INCLUDE_DIRECTORIES)
  set_property(TARGET yalantinglibs
               PROPERTY INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_ylt_include_dirs}")
  if(MOONCAKE_YLT_UB_RELIABILITY)
    set(_ub_rel "${CMAKE_CURRENT_LIST_DIR}/../mooncake-transfer-engine/tent/src/transport/ub/ub-reliability")
    if(BUILD_UNIT_TESTS)
      # The parent enables testing only after including common.cmake.
      enable_testing()
    endif()
    set(UB_RELIABILITY_URMA_INCLUDE "${URMA_INCLUDE_PATH}")
    add_subdirectory("${_ub_rel}" "${CMAKE_CURRENT_BINARY_DIR}/extern/ylt_reliability")
    if(NOT TARGET ub_reliability_device)
      message(FATAL_ERROR "YLT reliability requires UB_RELIABILITY_DEVICE=ON")
    endif()
    target_compile_definitions(yalantinglibs INTERFACE
      "$<BUILD_INTERFACE:YLT_URMA_RELIABILITY_PROVIDER=\"ylt_urma_reliable_backend.h\">")
    target_include_directories(yalantinglibs INTERFACE
      "$<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/include>")
    target_link_libraries(yalantinglibs INTERFACE "$<BUILD_INTERFACE:ub_reliability_device>")
  endif()
  if(YLT_ENABLE_URMA AND MOONCAKE_ENABLE_SPDIAG)
    include(${CMAKE_CURRENT_LIST_DIR}/FindSpDiag.cmake)
    target_compile_definitions(
      yalantinglibs INTERFACE
      "$<BUILD_INTERFACE:YLT_RPC_PERF_PROVIDER=\"ylt_spdiag_provider.h\">")
    target_include_directories(
      yalantinglibs INTERFACE
      "$<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/include>"
      "$<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/../mooncake-integration/store>")
    target_link_libraries(yalantinglibs INTERFACE
                          "$<BUILD_INTERFACE:SpDiag::spdiag_lib>")
  endif()
elseif(YLT_ENABLE_URMA)
  message(
    FATAL_ERROR
    "YLT_ENABLE_URMA=ON requires the Mooncake YLT submodule. "
    "Run git submodule update --init -- extern/yalantinglibs from the repository root."
  )
else()
  if(NOT TARGET yalantinglibs::yalantinglibs)
    find_package(yalantinglibs CONFIG REQUIRED)
  endif()
  get_target_property(_mooncake_ylt_asio_hints yalantinglibs::yalantinglibs
                      INTERFACE_INCLUDE_DIRECTORIES)
endif()
