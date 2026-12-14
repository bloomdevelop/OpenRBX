# Box3D (https://github.com/erincatto/box3d), vendored core library.
# Only the C runtime (and libm on Unix) is required. Samples/tests are excluded.
file(GLOB OPENRBX_BOX3D_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")

add_library(box3d STATIC ${OPENRBX_BOX3D_SOURCES})
add_library(box3d::box3d ALIAS box3d)

set_target_properties(box3d PROPERTIES
  C_STANDARD 17
  C_STANDARD_REQUIRED YES
  C_EXTENSIONS YES
  POSITION_INDEPENDENT_CODE ON
)

target_include_directories(box3d
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

# Match upstream: deterministic math and function multiversioning on GCC/Clang.
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  if (CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    target_compile_options(box3d PRIVATE /clang:-ffp-contract=off)
  else()
    target_compile_options(box3d PRIVATE -ffp-contract=off)
  endif()
endif()

if (UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
  target_link_libraries(box3d PUBLIC m)
endif()
