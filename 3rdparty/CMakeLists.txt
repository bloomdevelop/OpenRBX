set(OPENRBX_QTBASE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/qtbase")
set(OPENRBX_QTBASE_BINARY_DIR "${CMAKE_BINARY_DIR}/3rdparty/qtbase-build")
set(OPENRBX_QTBASE_PREFIX "${OPENRBX_QTBASE_BINARY_DIR}/install")

set(OPENRBX_QTBASE_OPTIONS
  -DCMAKE_BUILD_TYPE=Release
  -DCMAKE_INSTALL_PREFIX=${OPENRBX_QTBASE_PREFIX}
  -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
  -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
  -DBUILD_SHARED_LIBS=ON
  -DQT_BUILD_TESTS=OFF
  -DQT_BUILD_EXAMPLES=OFF
  -DFEATURE_sql=OFF
  -DFEATURE_network=OFF
  -DFEATURE_testlib=OFF
  -DFEATURE_concurrent=OFF
  -DFEATURE_dbus=OFF
  -DFEATURE_vulkan=OFF
  -DFEATURE_xml=OFF
  -DQT_GENERATE_SBOM=OFF
)
if (WIN32)
  list(APPEND OPENRBX_QTBASE_OPTIONS -DFEATURE_windeployqt=OFF -DFEATURE_printsupport=OFF)
else()
  list(APPEND OPENRBX_QTBASE_OPTIONS
    -DFEATURE_printsupport=ON
    -DFEATURE_cups=ON
    -DFEATURE_icu=OFF
    -DFEATURE_glib=ON
    -DFEATURE_libudev=OFF
    -DFEATURE_evdev=OFF
    -DFEATURE_eglfs=OFF
    -DFEATURE_linuxfb=OFF
    -DFEATURE_vnc=OFF
    -DFEATURE_xcb=ON
    -DFEATURE_system_zlib=OFF
    -DFEATURE_system_png=OFF
    -DFEATURE_system_jpeg=OFF
    -DFEATURE_system_pcre2=OFF
    -DFEATURE_system_harfbuzz=OFF
    -DFEATURE_system_doubleconversion=OFF
    -DFEATURE_system_libb2=OFF
  )
endif()

if (NOT EXISTS "${OPENRBX_QTBASE_PREFIX}/lib/cmake/Qt6/Qt6Config.cmake")
  message(STATUS "Building qtbase in ${OPENRBX_QTBASE_BINARY_DIR}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${OPENRBX_QTBASE_SOURCE_DIR}" -B "${OPENRBX_QTBASE_BINARY_DIR}" -G Ninja
            ${OPENRBX_QTBASE_OPTIONS}
    RESULT_VARIABLE result
  )
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "qtbase configure failed")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" --build "${OPENRBX_QTBASE_BINARY_DIR}" RESULT_VARIABLE result)
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "qtbase build failed")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" --install "${OPENRBX_QTBASE_BINARY_DIR}" RESULT_VARIABLE result)
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "qtbase install failed")
  endif()
endif()

if (NOT EXISTS "${OPENRBX_QTBASE_PREFIX}/lib/cmake/Qt6Core5Compat/Qt6Core5CompatConfig.cmake")
  set(OPENRBX_QT5COMPAT_BINARY_DIR "${CMAKE_BINARY_DIR}/3rdparty/qt5compat-build")
  message(STATUS "Building qt5compat in ${OPENRBX_QT5COMPAT_BINARY_DIR}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_SOURCE_DIR}/qt5compat" -B "${OPENRBX_QT5COMPAT_BINARY_DIR}" -G Ninja
            -DCMAKE_BUILD_TYPE=Release
            -DCMAKE_PREFIX_PATH=${OPENRBX_QTBASE_PREFIX}
            -DCMAKE_INSTALL_PREFIX=${OPENRBX_QTBASE_PREFIX}
            -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
            -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
            -DQT_BUILD_TESTS=OFF
            -DQT_BUILD_EXAMPLES=OFF
            -DQT_GENERATE_SBOM=OFF
    RESULT_VARIABLE result
  )
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "qt5compat configure failed")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" --build "${OPENRBX_QT5COMPAT_BINARY_DIR}" RESULT_VARIABLE result)
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "qt5compat build failed")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" --install "${OPENRBX_QT5COMPAT_BINARY_DIR}" RESULT_VARIABLE result)
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "qt5compat install failed")
  endif()
endif()

list(APPEND CMAKE_PREFIX_PATH "${OPENRBX_QTBASE_PREFIX}")
set(CMAKE_PREFIX_PATH "${CMAKE_PREFIX_PATH}" PARENT_SCOPE)

foreach(option ALSOFT_UTILS ALSOFT_EXAMPLES ALSOFT_INSTALL ALSOFT_INSTALL_CONFIG ALSOFT_INSTALL_HRTF_DATA
               ALSOFT_INSTALL_AMBDEC_PRESETS ALSOFT_INSTALL_EXAMPLES ALSOFT_INSTALL_UTILS ALSOFT_UPDATE_BUILD_VERSION)
  set(${option} OFF CACHE BOOL "" FORCE)
endforeach()
if (NOT WIN32)
  foreach(option ALSOFT_BACKEND_OSS ALSOFT_BACKEND_JACK ALSOFT_BACKEND_PORTAUDIO ALSOFT_BACKEND_SNDIO
                 ALSOFT_BACKEND_SOLARIS)
    set(${option} OFF CACHE BOOL "" FORCE)
  endforeach()
  foreach(option ALSOFT_REQUIRE_PIPEWIRE ALSOFT_REQUIRE_PULSEAUDIO ALSOFT_REQUIRE_ALSA)
    set(${option} ON CACHE BOOL "" FORCE)
  endforeach()
endif()
add_subdirectory(openal-soft EXCLUDE_FROM_ALL)
set_target_properties(OpenAL PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}"
  LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}"
)

set(LIBOPENMPT "${CMAKE_CURRENT_SOURCE_DIR}/libopenmpt")
file(GLOB OPENRBX_LIBOPENMPT_SOURCES
  "${LIBOPENMPT}/src/openmpt/all/*.cpp"
  "${LIBOPENMPT}/src/openmpt/base/*.cpp"
  "${LIBOPENMPT}/src/openmpt/logging/*.cpp"
  "${LIBOPENMPT}/src/openmpt/random/*.cpp"
  "${LIBOPENMPT}/src/openmpt/fileformat_base/*.cpp"
  "${LIBOPENMPT}/src/openmpt/soundbase/*.cpp"
  "${LIBOPENMPT}/src/openmpt/soundfile_data/*.cpp"
  "${LIBOPENMPT}/common/*.cpp"
  "${LIBOPENMPT}/soundlib/*.cpp"
  "${LIBOPENMPT}/soundlib/plugins/*.cpp"
  "${LIBOPENMPT}/soundlib/plugins/dmo/*.cpp"
  "${LIBOPENMPT}/sounddsp/*.cpp"
  "${LIBOPENMPT}/libopenmpt/*.cpp"
)
add_library(openmpt STATIC ${OPENRBX_LIBOPENMPT_SOURCES})
target_include_directories(openmpt PRIVATE "${LIBOPENMPT}/src" "${LIBOPENMPT}/common")
target_include_directories(openmpt PUBLIC "${LIBOPENMPT}")
target_compile_definitions(openmpt PRIVATE LIBOPENMPT_BUILD)
set_target_properties(openmpt PROPERTIES CXX_STANDARD 20)

add_library(stb_vorbis STATIC stb/stb_vorbis.c)
target_include_directories(stb_vorbis PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/stb")
target_compile_definitions(stb_vorbis PUBLIC STB_VORBIS_NO_STDIO STB_VORBIS_NO_PUSHDATA_API)

if (MSVC)
  set(CMAKE_CXX_FLAGS "/nologo")
  set(CMAKE_C_FLAGS "/nologo")
  set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "")
  set(CMAKE_C_FLAGS_RELWITHDEBINFO "")
  set(CMAKE_CXX_FLAGS_RELEASE "")
  set(CMAKE_C_FLAGS_RELEASE "")
endif()

set(G3D "${PROJECT_SOURCE_DIR}/Client/Rendering/g3d")

file(GLOB OPENRBX_GRAPHICS3D_SOURCES "${G3D}/g3dcpp/*.cpp" "${G3D}/IJG/*.c" "${G3D}/png/*.c" "${G3D}/zlib/*.c")
file(GLOB OPENRBX_GLG3D_SOURCES "${G3D}/glg3dcpp/*.cpp")

add_library(graphics3d STATIC ${OPENRBX_GRAPHICS3D_SOURCES})
add_library(glg3d STATIC ${OPENRBX_GLG3D_SOURCES})
set(OPENRBX_G3D_TARGETS graphics3d glg3d)
if (NOT WIN32)
  target_link_libraries(glg3d PUBLIC OpenGL::GL X11::X11)
endif()

foreach(name ${OPENRBX_G3D_TARGETS})
  target_include_directories(${name} PRIVATE
    "${G3D}/include" "${G3D}/png" "${G3D}/zlib" "${G3D}/IJG"
  )
  if (WIN32)
    target_compile_definitions(${name} PRIVATE WIN32 NDEBUG _LIB G3D_BUILDING_LIBRARY_DLL _VC80_UPGRADE=0x0710 _MBCS)
  else()
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/glu/include")
    target_compile_definitions(${name} PRIVATE NDEBUG _LIB G3D_DEBUG_NOGUI)
    set_target_properties(${name} PROPERTIES C_STANDARD 99)
  endif()
  if (MSVC)
    target_compile_options(${name} PRIVATE /O2 /Ob1 /GF /EHsc /Gy)
  endif()
endforeach()
if (MSVC)
  target_compile_options(graphics3d PRIVATE /W2)
  target_compile_options(glg3d PRIVATE /W3)
endif()

add_library(egl INTERFACE)
if (WIN32)
  set(OPENRBX_MESA_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/mesa")
  set(OPENRBX_MESA_BINARY_DIR "${CMAKE_BINARY_DIR}/3rdparty/mesa-build")
  set(OPENRBX_MESA_PREFIX "${OPENRBX_MESA_BINARY_DIR}/install")

  if (NOT EXISTS "${OPENRBX_MESA_PREFIX}/lib/libEGL.lib")
    find_program(MESON_EXECUTABLE meson REQUIRED)
    message(STATUS "Building Mesa in ${OPENRBX_MESA_BINARY_DIR}")
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -E env "NINJA=${CMAKE_MAKE_PROGRAM}" PYTHONDONTWRITEBYTECODE=1
              "${MESON_EXECUTABLE}" setup "${OPENRBX_MESA_BINARY_DIR}" "${OPENRBX_MESA_SOURCE_DIR}"
              --wipe --wrap-mode=nodownload --backend=ninja --buildtype=release --prefix=${OPENRBX_MESA_PREFIX}
              -Db_vscrt=md -Dplatforms=windows -Dgallium-drivers=softpipe -Dvulkan-drivers= -Dllvm=disabled
              -Degl=enabled -Dopengl=true -Dgles1=disabled -Dgles2=enabled -Dglx=disabled -Dgbm=disabled
              -Dgallium-va=disabled -Dgallium-mediafoundation=disabled -Dgallium-rusticl=false -Dvideo-codecs=
              -Dgallium-d3d12-video=disabled -Dgallium-d3d12-graphics=disabled -Dmicrosoft-clc=disabled
              -Dspirv-to-dxil=false -Dspirv-tools=disabled -Dteflon=false -Dzlib=disabled -Dzstd=disabled
              -Dexpat=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dbuild-tests=false
              -Dshader-cache=disabled -Dtools= -Dhtml-docs=disabled -Dxmlconfig=disabled -Dperfetto=false
              -Dsysprof=false -Dgpuvis=false -Dtorx=false
      RESULT_VARIABLE result
    )
    if (NOT result EQUAL 0)
      message(FATAL_ERROR "Mesa configure failed")
    endif()
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -E env "NINJA=${CMAKE_MAKE_PROGRAM}" PYTHONDONTWRITEBYTECODE=1
              "${MESON_EXECUTABLE}" install -C "${OPENRBX_MESA_BINARY_DIR}"
      RESULT_VARIABLE result
    )
    if (NOT result EQUAL 0)
      message(FATAL_ERROR "Mesa build failed")
    endif()
  endif()

  target_include_directories(egl INTERFACE "${OPENRBX_MESA_SOURCE_DIR}/include")
  target_link_libraries(egl INTERFACE "${OPENRBX_MESA_PREFIX}/lib/libEGL.lib" "${OPENRBX_MESA_PREFIX}/lib/opengl32.lib")
else()
  target_link_libraries(egl INTERFACE OpenGL::EGL OpenGL::OpenGL)
endif()

set(GLU "${CMAKE_CURRENT_SOURCE_DIR}/glu")
file(GLOB OPENRBX_GLU_SOURCES "${GLU}/src/libutil/*.c" "${GLU}/src/libtess/*.c" "${GLU}/src/libnurbs/*/*.cc")
list(REMOVE_ITEM OPENRBX_GLU_SOURCES "${GLU}/src/libtess/priorityq-heap.c")
if (WIN32)
  add_library(glu SHARED ${OPENRBX_GLU_SOURCES})
  set_target_properties(glu PROPERTIES OUTPUT_NAME "GLU32" SUFFIX ".DLL")
  target_compile_definitions(glu PRIVATE BUILD_GLU32 RESOLVE_3D_TEXTURE_SUPPORT)
  target_include_directories(glu PRIVATE "${OPENRBX_MESA_SOURCE_DIR}/include")
  target_link_libraries(glu PRIVATE "${OPENRBX_MESA_PREFIX}/lib/opengl32.lib")
else()
  add_library(glu STATIC ${OPENRBX_GLU_SOURCES})
  set_target_properties(glu PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()
target_include_directories(glu PRIVATE
  "${GLU}/src/include" "${GLU}/src/libnurbs/interface" "${GLU}/src/libnurbs/internals" "${GLU}/src/libnurbs/nurbtess"
)
target_include_directories(glu PUBLIC "${GLU}/include")
target_compile_definitions(glu PRIVATE LIBRARYBUILD)

foreach(name graphics3d glg3d glu)
  if (TARGET ${name})
    set_target_properties(${name} PROPERTIES
      C_CLANG_TIDY "" CXX_CLANG_TIDY "" CXX_INCLUDE_WHAT_YOU_USE "")
  endif()
endforeach()

foreach(option SDL_SHARED SDL_TEST_LIBRARY SDL_TESTS SDL_EXAMPLES SDL_INSTALL SDL_UNINSTALL
               SDL_AUDIO SDL_GPU SDL_RENDER SDL_CAMERA SDL_JOYSTICK SDL_HAPTIC SDL_HIDAPI SDL_POWER SDL_SENSOR
               SDL_DIALOG SDL_TRAY SDL_WAYLAND SDL_KMSDRM SDL_VULKAN SDL_OPENGLES SDL_OFFSCREEN SDL_PIPEWIRE
               SDL_LIBUDEV SDL_DBUS SDL_IBUS SDL_LIBURING SDL_FRIBIDI SDL_LIBTHAI)
  set(${option} OFF CACHE BOOL "" FORCE)
endforeach()
set(SDL_STATIC ON CACHE BOOL "" FORCE)
add_subdirectory(SDL3 EXCLUDE_FROM_ALL)
add_subdirectory(box3d)

find_package(Perl REQUIRED)

set(OPENRBX_OPENSSL_BINARY_DIR "${CMAKE_BINARY_DIR}/3rdparty/openssl-build")
set(OPENRBX_OPENSSL_PREFIX "${OPENRBX_OPENSSL_BINARY_DIR}/install")
if (NOT WIN32)
  set(ENV{PKG_CONFIG_PATH} "${OPENRBX_OPENSSL_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
endif()

if (NOT EXISTS "${OPENRBX_OPENSSL_PREFIX}/include/openssl/ssl.h")
  message(STATUS "Building OpenSSL in ${OPENRBX_OPENSSL_BINARY_DIR}")
  if (WIN32)
    set(OPENRBX_OPENSSL_TARGET VC-WIN64A no-asm)
    set(OPENRBX_OPENSSL_MAKE nmake)
  else()
    cmake_host_system_information(RESULT OPENRBX_JOBS QUERY NUMBER_OF_LOGICAL_CORES)
    set(OPENRBX_OPENSSL_TARGET)
    set(OPENRBX_OPENSSL_MAKE make -j${OPENRBX_JOBS})
  endif()
  file(MAKE_DIRECTORY "${OPENRBX_OPENSSL_BINARY_DIR}")
  execute_process(
    COMMAND "${PERL_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/openssl/Configure" ${OPENRBX_OPENSSL_TARGET}
            no-shared no-tests no-docs no-apps "--prefix=${OPENRBX_OPENSSL_PREFIX}" --libdir=lib
    WORKING_DIRECTORY "${OPENRBX_OPENSSL_BINARY_DIR}"
    RESULT_VARIABLE result
  )
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "OpenSSL configure failed")
  endif()
  execute_process(COMMAND ${OPENRBX_OPENSSL_MAKE} build_libs WORKING_DIRECTORY "${OPENRBX_OPENSSL_BINARY_DIR}" RESULT_VARIABLE result)
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "OpenSSL build failed")
  endif()
  execute_process(COMMAND ${OPENRBX_OPENSSL_MAKE} install_dev WORKING_DIRECTORY "${OPENRBX_OPENSSL_BINARY_DIR}" RESULT_VARIABLE result)
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "OpenSSL install failed")
  endif()
endif()

set(OPENRBX_CURL_BINARY_DIR "${CMAKE_BINARY_DIR}/3rdparty/curl-build")
set(OPENRBX_CURL_PREFIX "${OPENRBX_CURL_BINARY_DIR}/install")

if (NOT EXISTS "${OPENRBX_CURL_PREFIX}/lib/cmake/CURL/CURLConfig.cmake")
  message(STATUS "Building curl in ${OPENRBX_CURL_BINARY_DIR}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_SOURCE_DIR}/curl" -B "${OPENRBX_CURL_BINARY_DIR}" -G Ninja
            -DCMAKE_BUILD_TYPE=Release
            -DCMAKE_INSTALL_PREFIX=${OPENRBX_CURL_PREFIX}
            -DCMAKE_INSTALL_LIBDIR=lib
            -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
            -DCMAKE_DISABLE_FIND_PACKAGE_Perl=ON
            -DBUILD_SHARED_LIBS=OFF
            -DBUILD_STATIC_LIBS=ON
            -DBUILD_CURL_EXE=OFF
            -DBUILD_TESTING=OFF
            -DBUILD_EXAMPLES=OFF
            -DBUILD_LIBCURL_DOCS=OFF
            -DBUILD_MISC_DOCS=OFF
            -DENABLE_CURL_MANUAL=OFF
            -DCURL_USE_PKGCONFIG=OFF
            -DCURL_USE_OPENSSL=ON
            -DOPENSSL_ROOT_DIR=${OPENRBX_OPENSSL_PREFIX}
            -DOPENSSL_USE_STATIC_LIBS=ON
            -DCURL_CA_BUNDLE=none
            -DCURL_CA_PATH=none
            -DCURL_ZLIB=OFF
            -DCURL_BROTLI=OFF
            -DCURL_ZSTD=OFF
            -DUSE_NGHTTP2=OFF
            -DUSE_LIBIDN2=OFF
            -DCURL_USE_LIBPSL=OFF
            -DCURL_USE_LIBSSH2=OFF
            -DCURL_DISABLE_LDAP=ON
    RESULT_VARIABLE result
  )
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "curl configure failed")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" --build "${OPENRBX_CURL_BINARY_DIR}" RESULT_VARIABLE result)
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "curl build failed")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" --install "${OPENRBX_CURL_BINARY_DIR}" RESULT_VARIABLE result)
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "curl install failed")
  endif()
endif()

set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)
set(OPENSSL_ROOT_DIR "${OPENRBX_OPENSSL_PREFIX}")
set(OPENSSL_USE_STATIC_LIBS ON)
find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED CONFIG PATHS "${OPENRBX_CURL_PREFIX}" NO_DEFAULT_PATH)
set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL OFF)

