cmake_minimum_required(VERSION 3.16)
project(penguinblox C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
add_compile_options(-g -fno-strict-aliasing -Wall -Wno-unused-parameter)

set(PBX_ROOT ${CMAKE_SOURCE_DIR}/..)
set(SHIM_OUT ${PBX_ROOT}/build/shims)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${SHIM_OUT})
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${PBX_ROOT}/workspace/bin)

# ---- JNI headers (OpenJDK on the host) ----
file(GLOB _java_homes /usr/lib/jvm/*)
set(JNI_INCLUDE_DIR "")
foreach(h ${_java_homes})
  if(EXISTS ${h}/include/jni.h)
    set(JNI_INCLUDE_DIR ${h}/include)
    break()
  endif()
endforeach()
if(NOT JNI_INCLUDE_DIR)
  message(FATAL_ERROR "jni.h not found under /usr/lib/jvm — install a JDK")
endif()
message(STATUS "JNI include: ${JNI_INCLUDE_DIR}")

find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND REQUIRED wayland-client wayland-egl)
pkg_check_modules(X11 REQUIRED x11)
# FreeType draws the IME text overlay (the engine leaves a focused TextBox's
# glyphs to the platform, so the loader has to render them).
pkg_check_modules(FREETYPE REQUIRED freetype2)
# Audio output for FMOD's Java AudioDevice path (loader/jni/audio.c).
pkg_check_modules(PULSE REQUIRED libpulse-simple)

# ---- wayland protocol code generation ----
# xdg-shell (window), xdg-decoration (titlebar), viewporter + fractional-scale
# (HiDPI / fractional scaling).
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
set(WP_DIR "/usr/share/wayland-protocols")
set(GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${GEN_DIR})

# pbx_proto(<xml> <basename>): generate <basename>-client-protocol.h / -protocol.c
# and append them to PBX_PROTO_{SRC,HDR} in the parent scope.
function(pbx_proto xml base)
  if(NOT EXISTS ${xml})
    message(FATAL_ERROR "wayland protocol ${xml} not found (install wayland-protocols)")
  endif()
  add_custom_command(
    OUTPUT ${GEN_DIR}/${base}-client-protocol.h
    COMMAND ${WAYLAND_SCANNER} client-header ${xml}
            ${GEN_DIR}/${base}-client-protocol.h
    DEPENDS ${xml})
  add_custom_command(
    OUTPUT ${GEN_DIR}/${base}-protocol.c
    COMMAND ${WAYLAND_SCANNER} private-code ${xml}
            ${GEN_DIR}/${base}-protocol.c
    DEPENDS ${xml})
  set(PBX_PROTO_SRC ${PBX_PROTO_SRC} ${GEN_DIR}/${base}-protocol.c PARENT_SCOPE)
  set(PBX_PROTO_HDR ${PBX_PROTO_HDR} ${GEN_DIR}/${base}-client-protocol.h PARENT_SCOPE)
endfunction()

pbx_proto(${WP_DIR}/stable/xdg-shell/xdg-shell.xml xdg-shell)
pbx_proto(${WP_DIR}/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
          xdg-decoration-unstable-v1)
pbx_proto(${WP_DIR}/stable/viewporter/viewporter.xml viewporter)
pbx_proto(${WP_DIR}/staging/fractional-scale/fractional-scale-v1.xml
          fractional-scale-v1)
pbx_proto(${WP_DIR}/unstable/relative-pointer/relative-pointer-unstable-v1.xml
          relative-pointer-unstable-v1)
pbx_proto(${WP_DIR}/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
          pointer-constraints-unstable-v1)

# ---- shims (each must carry the right SONAME) ----
function(pbx_shim name)
  add_library(${name} SHARED ${ARGN})
  set_target_properties(${name} PROPERTIES
    PREFIX "lib"
    OUTPUT_NAME ${name}
    LIBRARY_OUTPUT_DIRECTORY ${SHIM_OUT})
  target_compile_options(${name} PRIVATE -fno-strict-aliasing)
  target_link_options(${name} PRIVATE "LINKER:-soname,lib${name}.so")
  target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/shims/common)
endfunction()

pbx_shim(log shims/liblog/log.c)
set_target_properties(log PROPERTIES OUTPUT_NAME log) # liblog.so

add_library(android SHARED
  shims/libandroid/assets.c
  shims/libandroid/anw.c
  shims/libandroid/looper.c
  shims/libandroid/config.c
  shims/libandroid/system.c)
set_target_properties(android PROPERTIES PREFIX "lib" OUTPUT_NAME android
  LIBRARY_OUTPUT_DIRECTORY ${SHIM_OUT})
target_compile_options(android PRIVATE -fno-strict-aliasing)
target_link_options(android PRIVATE "LINKER:-soname,libandroid.so")
target_include_directories(android PRIVATE ${CMAKE_SOURCE_DIR}/shims/common)
target_link_libraries(android PRIVATE dl)

pbx_shim(mediandk shims/libmediandk/mediandk.c)
set_target_properties(mediandk PROPERTIES OUTPUT_NAME mediandk)

add_library(jnigraphics SHARED shims/libjnigraphics/jnigraphics.c)
set_target_properties(jnigraphics PROPERTIES
  PREFIX "lib" OUTPUT_NAME jnigraphics
  LIBRARY_OUTPUT_DIRECTORY ${SHIM_OUT})
target_link_options(jnigraphics PRIVATE "LINKER:-soname,libjnigraphics.so")
target_include_directories(jnigraphics PRIVATE ${JNI_INCLUDE_DIR} ${JNI_INCLUDE_DIR}/linux)

add_library(EGL SHARED shims/libEGL/eglwrap.c)
set_target_properties(EGL PROPERTIES
  PREFIX "lib" OUTPUT_NAME EGL
  LIBRARY_OUTPUT_DIRECTORY ${SHIM_OUT})
target_link_options(EGL PRIVATE "LINKER:-soname,libEGL.so")
target_include_directories(EGL PRIVATE ${CMAKE_SOURCE_DIR}/shims/common)
target_link_libraries(EGL PRIVATE dl)

add_library(OpenSLES SHARED shims/libOpenSLES/empty.c)
set_target_properties(OpenSLES PROPERTIES
  PREFIX "lib" OUTPUT_NAME OpenSLES
  LIBRARY_OUTPUT_DIRECTORY ${SHIM_OUT})
target_link_options(OpenSLES PRIVATE "LINKER:-soname,libOpenSLES.so")

add_library(OpenMAXAL SHARED shims/libOpenMAXAL/empty.c)
set_target_properties(OpenMAXAL PROPERTIES
  PREFIX "lib" OUTPUT_NAME OpenMAXAL
  LIBRARY_OUTPUT_DIRECTORY ${SHIM_OUT})
target_link_options(OpenMAXAL PRIVATE "LINKER:-soname,libOpenMAXAL.so")

# ---- loader ----
add_executable(penguinblox-loader
  loader/main.c
  loader/bionic_compat.c
  loader/mallinfo_compat.c
  loader/gl_shader_compat.c
  loader/signal_compat.c
  loader/jni/fake_jvm.c
  loader/jni/stubs.c
  loader/jni/bootstrap.c
  loader/jni/app_bridge.c
  loader/jni/join.c
  loader/jni/flags.c
  loader/jni/input.c
  loader/jni/textinput.c
  loader/jni/webview.c
  loader/jni/launch.c
  loader/jni/linking.c
  loader/jni/audio.c
  loader/browser.c
  loader/overlay.c
  loader/window/x11.c
  loader/window/wayland.c
  loader/window/display.c
  loader/window/input.c
  ${PBX_PROTO_HDR}
  ${PBX_PROTO_SRC})

set_target_properties(penguinblox-loader PROPERTIES ENABLE_EXPORTS ON OUTPUT_NAME loader)
target_include_directories(penguinblox-loader PRIVATE
  ${CMAKE_SOURCE_DIR}/loader
  ${CMAKE_SOURCE_DIR}/loader/jni
  ${CMAKE_SOURCE_DIR}/loader/window
  ${CMAKE_SOURCE_DIR}/shims/common
  ${GEN_DIR}
  ${JNI_INCLUDE_DIR}
  ${JNI_INCLUDE_DIR}/linux
  ${WAYLAND_INCLUDE_DIRS}
  ${X11_INCLUDE_DIRS}
  ${PULSE_INCLUDE_DIRS}
  ${FREETYPE_INCLUDE_DIRS})
target_link_libraries(penguinblox-loader PRIVATE
  android dl pthread m
  ${WAYLAND_LIBRARIES} ${X11_LIBRARIES} ${PULSE_LIBRARIES}
  ${FREETYPE_LIBRARIES})
target_link_directories(penguinblox-loader PRIVATE
  ${WAYLAND_LIBRARY_DIRS} ${X11_LIBRARY_DIRS})

# ---- embedded browser ----
# The Android client's in-app pages (and the login verification challenge) are
# WebViews: the Java layer hosts one and shares its cookie jar with the HTTP
# client. GTK/WebKit want to own a main loop, so this lives in its own process
# and talks to the loader over a socketpair (see loader/browser.c).
# Optional: without the dev packages the loader just falls back to xdg-open.
pkg_check_modules(WEBKIT IMPORTED_TARGET gtk4 webkitgtk-6.0 libsoup-3.0)
if(WEBKIT_FOUND)
  add_executable(pbx-browser browser/main.c)
  target_link_libraries(pbx-browser PRIVATE PkgConfig::WEBKIT)
  message(STATUS "embedded browser: WebKitGTK ${WEBKIT_webkitgtk-6.0_VERSION}")
else()
  message(STATUS "embedded browser: WebKitGTK 6.0 not found (xdg-open fallback only)")
endif()
