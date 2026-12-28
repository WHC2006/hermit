cmake_minimum_required(VERSION 3.16)
project(cst-agent C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(CST_BUILD_TUI "Build ncurses/PDCurses TUI" ON)
option(CST_BUILD_WEBUI "Build the HTTP/SSE engine API (--web, cst-webui/1)" ON)
option(CST_NATIVE_ARCH "Pass -march=native to sashidown" OFF)
option(CST_BUNDLE_BUSYBOX "Install placeholder/scripts for busybox beside binary" ON)

if(WIN32)
  enable_language(RC)
  # Cross builds link libgcc/winpthreads/curl statically; MSYS2's curl is a DLL.
  if(CMAKE_CROSSCOMPILING)
    set(_CST_STATIC_DEFAULT ON)
  else()
    set(_CST_STATIC_DEFAULT OFF)
  endif()
  option(CST_WIN_STATIC "Link Windows executables with -static" ${_CST_STATIC_DEFAULT})
endif()

# Windows: UTF-8 manifest (activeCodePage, longPathAware) and version resource
# on every executable, so tests run with the same process code page as the app.
function(cst_win_exe t)
  if(NOT WIN32)
    return()
  endif()
  target_sources(${t} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/res/windows/cst-agent.rc")
  target_include_directories(${t} PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/res/windows")
  target_compile_definitions(${t} PRIVATE _WIN32_WINNT=0x0A00)
  if(CST_WIN_STATIC)
    target_link_options(${t} PRIVATE -static)
  endif()
endfunction()

set(SD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/sashidown")
if(CST_NATIVE_ARCH)
  set(_SD_MAKE_EXTRA CST_NATIVE_ARCH=1)
else()
  set(_SD_MAKE_EXTRA "")
endif()

# sashidown has a plain Makefile; CMAKE_MAKE_PROGRAM may be ninja.
find_program(CST_MAKE NAMES make gmake mingw32-make REQUIRED)

# Separate archive for MinGW so Linux host builds keep libsashidown.a
if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
  set(SASHIDOWN_A "${SD_DIR}/libsashidown-mingw.a")
  # Use whatever archiver CMake found for the active toolchain. Hardcoding
  # "x86_64-w64-mingw32-ar" only works on cross-build hosts, where binutils
  # installs prefixed names; MSYS2's mingw-w64 toolchain ships plain ar.exe
  # and ranlib.exe, so the hardcoded names are not found.
  set(_MINGW_AR "${CMAKE_AR}")
  set(_MINGW_RANLIB "${CMAKE_RANLIB}")
  add_custom_command(
    OUTPUT "${SASHIDOWN_A}"
    COMMAND ${CST_MAKE} -C "${SD_DIR}" clean
    COMMAND ${CST_MAKE} -C "${SD_DIR}" libsashidown.a
            CC=${CMAKE_C_COMPILER} AR=${_MINGW_AR} RANLIB=${_MINGW_RANLIB}
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${SD_DIR}/libsashidown.a" "${SASHIDOWN_A}"
    COMMAND ${CST_MAKE} -C "${SD_DIR}" clean
    COMMENT "Building libsashidown for MinGW"
    VERBATIM)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Android")
  # The host archive has to stay host-built (the CLI, the tests and the
  # Makefile link it), so the NDK build keeps its own copy, one per ABI.
  # CMake's compiler is plain clang (the --target/--sysroot flags live in its
  # own variables), so the vendor make gets the per-target wrapper instead:
  # aarch64-linux-android24-clang carries both.
  get_filename_component(_SD_CC_BIN "${CMAKE_C_COMPILER}" DIRECTORY)
  string(REPLACE "-none" "" _SD_TRIPLE "${CMAKE_C_COMPILER_TARGET}")
  set(_SD_CC "${_SD_CC_BIN}/${_SD_TRIPLE}-clang")
  if(NOT EXISTS "${_SD_CC}")
    set(_SD_CC "${CMAKE_C_COMPILER}")
  endif()
  set(SASHIDOWN_A "${SD_DIR}/libsashidown-${ANDROID_ABI}.a")
  add_custom_command(
    OUTPUT "${SASHIDOWN_A}"
    COMMAND ${CST_MAKE} -C "${SD_DIR}" clean
    COMMAND ${CST_MAKE} -C "${SD_DIR}" libsashidown.a
            CC=${_SD_CC} AR=${CMAKE_AR} RANLIB=${CMAKE_RANLIB}
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${SD_DIR}/libsashidown.a" "${SASHIDOWN_A}"
    COMMAND ${CST_MAKE} -C "${SD_DIR}" clean
    COMMENT "Building libsashidown for Android (${ANDROID_ABI})"
    VERBATIM)
else()
  set(SASHIDOWN_A "${SD_DIR}/libsashidown.a")
  add_custom_command(
    OUTPUT "${SASHIDOWN_A}"
    COMMAND ${CST_MAKE} -C "${SD_DIR}" libsashidown.a CC=${CMAKE_C_COMPILER} ${_SD_MAKE_EXTRA}
    COMMENT "Building libsashidown.a"
    VERBATIM)
endif()
add_custom_target(sashidown DEPENDS "${SASHIDOWN_A}")

find_package(CURL REQUIRED)
find_package(Threads REQUIRED)

set(CJSON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/cjson")
set(CST_LUA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua/src")
set(CST_LUA_SOURCES "")
foreach(_lua_src
    lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject
    lopcodes lparser lstate lstring ltable ltm lundump lvm lzio
    lauxlib lbaselib lcorolib ldblib liolib lmathlib loadlib loslib
    lstrlib ltablib lutf8lib linit)
  list(APPEND CST_LUA_SOURCES "${CST_LUA_DIR}/${_lua_src}.c")
endforeach()
set_source_files_properties(${CST_LUA_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")


set(CST_CORE_SOURCES
  vendor/cjson/cJSON.c
  vendor/monocypher/monocypher.c
  vendor/monocypher/monocypher-ed25519.c
  src/util.c
  src/ctl_parse.c
  src/os_compat.c
  src/os_win.c
  src/sandbox.c
  src/sandbox_exec.c
  src/keymap.c
  src/skills.c
  src/skills_pack.c
  src/skill_builtin.c
  src/extensions.c
  src/plugins.c
  src/modes.c
  src/packages.c
  src/ext_runtime_lua.c
  src/mcp.c
  src/subagent.c
  src/side_ask.c
  src/runtime.c
  src/worktree.c
  src/realm.c
  src/discover.c
  src/peer_auth.c
  src/parliament.c
  src/parliament_daemon.c
  src/parliament_cli.c
  src/attach.c
  src/clipboard.c
  src/slash_rule.c
  src/pdf_text.c
  src/session.c
  src/tools/tools.c
  src/tools/patch.c
  src/tools/registry.c
  src/tools/fs_tools.c
  src/tools/agent_tools.c
  src/tools/web.c
  src/exa.c
  src/tools/session_tools.c
  src/tools/math_tools.c
  src/tools/refactor.c
  src/tools/forge_tool.c
  src/tools/lsp_tool.c
  src/lsp.c
  src/tools/diff.c
  src/undo.c
  src/permissions.c
  src/settings.c
  src/llm.c
  src/llm_openai.c
  src/llm_anthropic.c
  src/llm_gemini.c
  src/llm_retry.c
  src/agent_loop.c
  src/compact.c
  src/prompt_build.c
  src/request_build.c
  src/agent_store.c
  src/trajectory.c
  src/json_baseline.c
  src/creds.c
  src/provider_switch.c
  src/update.c
  src/mm_tool.c
  src/models.c
  src/model_registry.c
  src/toml_mini.c
  src/metrics.c src/i18n.c
  src/math_kernel.c
  src/cst_i128.c
  src/hermit_glyph.c
  src/pty.c
  src/net.c
  src/http_srv.c
  src/web_md.c
  src/forge/zip.c
  src/forge/rsa.c
  src/forge/axml.c
  src/forge/png.c
  src/forge/store.c
  src/forge/forge.c
  src/forge/cli.c
  ${CST_LUA_SOURCES}
)

# Built-in providers.toml as a C byte list (included by model_registry.c).
set(CST_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/gen")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/providers.toml")

# The WebUI shell (web/*) as C byte arrays, the same trick as the model data.
file(GLOB CST_WEB_ASSETS "${CMAKE_CURRENT_SOURCE_DIR}/web/*")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CST_WEB_ASSETS})
set(_cst_web_inc "/* Generated by CMake from web/ - do not edit. */\n")
set(_cst_web_table "")
foreach(_f ${CST_WEB_ASSETS})
  if(IS_DIRECTORY "${_f}")
    continue()
  endif()
  get_filename_component(_name "${_f}" NAME)
  string(REGEX REPLACE "[^A-Za-z0-9]" "_" _var "wui_asset_${_name}")
  file(READ "${_f}" _hex HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _hex "${_hex}")
  set(_ctype "application/octet-stream")
  if(_name MATCHES "\\.html$")
    set(_ctype "text/html; charset=utf-8")
  elseif(_name MATCHES "\\.js$")
    set(_ctype "text/javascript; charset=utf-8")
  elseif(_name MATCHES "\\.css$")
    set(_ctype "text/css; charset=utf-8")
  elseif(_name MATCHES "\\.svg$")
    set(_ctype "image/svg+xml")
  endif()
  string(APPEND _cst_web_inc "static const unsigned char ${_var}[] = {${_hex}0x00};\n")
  string(APPEND _cst_web_table "  {\"${_name}\", \"${_ctype}\", ${_var}, sizeof(${_var}) - 1},\n")
endforeach()
string(APPEND _cst_web_inc "static const wui_asset_t wui_assets[] = {\n${_cst_web_table}};\n")
string(APPEND _cst_web_inc "static const int wui_asset_count = (int)(sizeof(wui_assets) / sizeof(wui_assets[0]));\n")
file(WRITE "${CST_GEN_DIR}/web_assets.inc" "${_cst_web_inc}")
if(NOT CST_BUILD_WEBUI)
  list(APPEND CST_CORE_SOURCES src/webui_stub.c)
else()
  list(APPEND CST_CORE_SOURCES src/webui.c)
endif()

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/providers.toml" _cst_models_hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _cst_models_hex "${_cst_models_hex}")
file(WRITE "${CST_GEN_DIR}/models_builtin.inc" "${_cst_models_hex}\n")
include_directories("${CST_GEN_DIR}")

if(NOT CST_BUILD_WEBUI)
  add_compile_definitions(CST_NO_WEBUI=1)
endif()
# Static lazybox: optional at configure time so a plain cmake CI job still
# builds. Release packaging scripts build the archive first and expect it.
list(APPEND CST_CORE_SOURCES src/lazybox_embed.c)
set(CST_LAZYBOX_LIB "" CACHE FILEPATH "Path to liblazybox static archive")
option(CST_EMBED_LAZYBOX "Statically link liblazybox into hermit" ON)
set(_CST_LAZYBOX_CANDIDATES "")
if(CST_LAZYBOX_LIB)
  list(APPEND _CST_LAZYBOX_CANDIDATES "${CST_LAZYBOX_LIB}")
endif()
if(ANDROID)
  if(ANDROID_ABI)
    list(APPEND _CST_LAZYBOX_CANDIDATES
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lazybox-lib/android-${ANDROID_ABI}/liblazybox-android.a")
  endif()
  list(APPEND _CST_LAZYBOX_CANDIDATES
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lazybox-src/liblazybox-android.a")
elseif(WIN32)
  list(APPEND _CST_LAZYBOX_CANDIDATES
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lazybox-lib/mingw/liblazybox-win.a"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lazybox-src/liblazybox-win.a")
else()
  list(APPEND _CST_LAZYBOX_CANDIDATES
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lazybox-lib/host/liblazybox.a"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lazybox-src/liblazybox.a")
endif()
set(_CST_LAZYBOX_FOUND "")
if(CST_EMBED_LAZYBOX)
  foreach(_lb ${_CST_LAZYBOX_CANDIDATES})
    if(NOT _CST_LAZYBOX_FOUND AND EXISTS "${_lb}")
      set(_CST_LAZYBOX_FOUND "${_lb}")
    endif()
  endforeach()
endif()

if(WIN32)
  # MinGW has no <regex.h>: musl's TRE engine, UTF-8 aware (vendor/tre-regex)
  include_directories(vendor/tre-regex)
  set(_CST_TRE_SOURCES
    vendor/tre-regex/regcomp.c vendor/tre-regex/regexec.c
    vendor/tre-regex/regerror.c vendor/tre-regex/tre-mem.c)
  list(APPEND CST_CORE_SOURCES ${_CST_TRE_SOURCES})
  # Upstream code, kept as is: CST_WIN_CFLAGS=-Werror must not apply to it.
  set_source_files_properties(${_CST_TRE_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")
endif()

# --- the engine as a library ---------------------------------------------
# cstcore is the core without main()/TUI: the CLI links it, and an external
# client can embed the same objects in-process through cst_agent.h.
add_library(cstcore STATIC ${CST_CORE_SOURCES})
add_dependencies(cstcore sashidown)
target_include_directories(cstcore PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${SD_DIR}/include"
  "${CJSON_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/vendor/monocypher"
)
set_source_files_properties(
  vendor/monocypher/monocypher.c
  vendor/monocypher/monocypher-ed25519.c
  PROPERTIES COMPILE_OPTIONS "-w")
target_compile_definitions(cstcore PRIVATE _GNU_SOURCE)
target_include_directories(cstcore PRIVATE "${CST_LUA_DIR}")
if(NOT WIN32)
  target_compile_definitions(cstcore PRIVATE LUA_USE_POSIX)
endif()
if(ANDROID)
  # cstcore.a is linked into libhermit.so; every object in that archive,
  # including the lazybox embed, has to be PIC.
  set_property(TARGET cstcore PROPERTY POSITION_INDEPENDENT_CODE ON)
endif()
if(_CST_LAZYBOX_FOUND)
  target_compile_definitions(cstcore PRIVATE CST_HAS_LAZYBOX=1)
  target_include_directories(cstcore PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lazybox-src/include")
  message(STATUS "lazybox embed: ${_CST_LAZYBOX_FOUND}")
else()
  message(STATUS "lazybox embed: off (no liblazybox archive)")
endif()
if(WIN32)
  target_compile_definitions(cstcore PRIVATE _WIN32_WINNT=0x0A00)
  target_link_libraries(cstcore PUBLIC
    "${SASHIDOWN_A}" CURL::libcurl Threads::Threads
    ws2_32 crypt32 secur32 bcrypt advapi32 user32)
  if(_CST_LAZYBOX_FOUND)
    target_link_libraries(cstcore PUBLIC "${_CST_LAZYBOX_FOUND}")
  endif()
else()
  target_compile_definitions(cstcore PRIVATE _XOPEN_SOURCE_EXTENDED)
  target_link_libraries(cstcore PUBLIC
    "${SASHIDOWN_A}" CURL::libcurl Threads::Threads m)
  if(_CST_LAZYBOX_FOUND)
    target_link_libraries(cstcore PUBLIC "${_CST_LAZYBOX_FOUND}")
  endif()
endif()

set(CST_SOURCES src/main.c src/pkg_cli.c src/app_window.c)

if(CST_BUILD_TUI)
  list(APPEND CST_SOURCES src/textsel.c src/tui.c src/tui_cmd.c src/tui_draw.c)
else()
  list(APPEND CST_SOURCES src/tui_stub.c)
endif()

add_executable(cst-agent ${CST_SOURCES})
set_target_properties(cst-agent PROPERTIES OUTPUT_NAME hermit)
add_dependencies(cst-agent sashidown)
cst_win_exe(cst-agent)

# --app: the native window (src/app_window.c). Which toolkit, if any, is a
# property of the machine: scripts/app_gui.sh probes by compiling and linking
# a real webview program, so a header without its library does not count.
# When nothing is found the file builds its stub and `hermit --app` says so;
# the CLI, TUI and --web are untouched either way.
set(CST_APP_GUI OFF)
find_program(CST_BASH bash)
if(CST_BASH)
  # The probe must ask the *target* compiler, not the host cc: a cross build
  # for Windows would otherwise probe the build machine's GTK and link it
  # into a PE file -- and clang (the NDK) reaches the same host GTK unless it
  # is given the target triple.
  set(_app_env "CC=${CMAKE_C_COMPILER}")
  if(CMAKE_C_COMPILER_TARGET)
    list(APPEND _app_env "CC_TARGET=${CMAKE_C_COMPILER_TARGET}")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env ${_app_env}
      "${CST_BASH}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/app_gui.sh" cflags
    OUTPUT_VARIABLE _app_cf OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET RESULT_VARIABLE _app_rc)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env ${_app_env}
      "${CST_BASH}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/app_gui.sh" libs
    OUTPUT_VARIABLE _app_lf OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
  if(_app_rc EQUAL 0 AND _app_cf)
    separate_arguments(_app_cf_list NATIVE_COMMAND "${_app_cf}")
    separate_arguments(_app_lf_list NATIVE_COMMAND "${_app_lf}")
    target_compile_options(cst-agent PRIVATE ${_app_cf_list})
    target_link_libraries(cst-agent PRIVATE ${_app_lf_list})
    set(CST_APP_GUI ON)
  endif()
endif()
if(NOT CST_APP_GUI)
  message(STATUS "hermit --app: no webview toolkit found for ${CMAKE_C_COMPILER}; building the stub")
else()
  message(STATUS "hermit --app: native window enabled")
endif()

target_include_directories(cst-agent PRIVATE
  include
  "${SD_DIR}/include"
  "${CJSON_DIR}"
)

target_compile_definitions(cst-agent PRIVATE _GNU_SOURCE)
if(NOT WIN32)
  target_compile_definitions(cst-agent PRIVATE _XOPEN_SOURCE_EXTENDED)
endif()

# cstcore carries sashidown, curl, threads and libm as usage requirements.
target_link_libraries(cst-agent PRIVATE cstcore)

# --- the engine as a shared library for native shells ---------------------
# libhermit.so: the same cstcore plus a JNI bridge, so an Android (or any
# JNI host) window loads the engine in-process. No subprocess, no loopback
# HTTP: the host calls cst_webui_request()/cst_webui_poll() directly.
option(CST_BUILD_JNI "Build libhermit.so (the JNI bridge for native shells)" ON)
set(CST_CURL_STATIC_DIR "" CACHE PATH
    "lib/ containing libcurl.a and mbedTLS .a files (Android JNI shared link)")
# The JNI targets are phone artifacts: the NDK provides jni.h on Android, and
# on a desktop they are only built when CST_JNI_INCLUDE_DIR names a JDK's
# include directory explicitly. Probing for jni.h automatically was wrong --
# CI runners ship a JDK, so an ordinary `cmake --build` enabled a target that
# needs the platform header (jni_md.h) from a subdirectory and failed.
set(CST_JNI_INCLUDE_DIR "" CACHE PATH
    "JDK include directory holding jni.h (desktop JNI builds only)")
set(_CST_JNI_INCS "")
if(CST_JNI_INCLUDE_DIR AND EXISTS "${CST_JNI_INCLUDE_DIR}/jni.h")
  list(APPEND _CST_JNI_INCS "${CST_JNI_INCLUDE_DIR}")
  foreach(_md linux darwin win32)
    if(EXISTS "${CST_JNI_INCLUDE_DIR}/${_md}/jni_md.h")
      list(APPEND _CST_JNI_INCS "${CST_JNI_INCLUDE_DIR}/${_md}")
    endif()
  endforeach()
endif()
if(CST_BUILD_JNI AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/app/android/jni/hermit_jni.c"
   AND (ANDROID OR _CST_JNI_INCS))
  add_library(hermit_jni SHARED app/android/jni/hermit_jni.c)
  set_target_properties(hermit_jni PROPERTIES
    OUTPUT_NAME hermit
    PREFIX "lib"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/jni"
  )
  target_include_directories(hermit_jni PRIVATE
    include
    "${SD_DIR}/include"
    "${CJSON_DIR}"
    ${_CST_JNI_INCS}
  )
  target_compile_definitions(hermit_jni PRIVATE _GNU_SOURCE)
  if(NOT WIN32)
    target_compile_definitions(hermit_jni PRIVATE _XOPEN_SOURCE_EXTENDED)
  endif()
  target_link_libraries(hermit_jni PRIVATE cstcore)
  # cstcore names curl's dependencies as -l flags (see docs/android.md); an
  # executable gets their directory from CMAKE_EXE_LINKER_FLAGS, a shared
  # library needs it on its own link line. The Android build passes the
  # static prefix explicitly, since CURL_LIBRARY is set there anyway.
  if(CST_CURL_STATIC_DIR)
    target_link_directories(hermit_jni PRIVATE "${CST_CURL_STATIC_DIR}")
    # libcurl.a lists mbedTLS as -l flags; a shared libhermit.so link does not
    # pick those up from an executable-only -L the way cst-agent does.
    if(ANDROID)
      target_link_libraries(hermit_jni PRIVATE
        "${CST_CURL_STATIC_DIR}/libmbedtls.a"
        "${CST_CURL_STATIC_DIR}/libmbedx509.a"
        "${CST_CURL_STATIC_DIR}/libmbedcrypto.a")
    endif()
  elseif(DEFINED CURL_LIBRARY)
    get_filename_component(_CST_CURL_DIR "${CURL_LIBRARY}" DIRECTORY)
    target_link_directories(hermit_jni PRIVATE "${_CST_CURL_DIR}")
  endif()
  message(STATUS "libhermit.so: enabled (jni.h: ${_CST_JNI_INCS})")
else()
  message(STATUS "libhermit.so: skipped (no jni.h; pass -DCST_JNI_INCLUDE_DIR=DIR to build it)")
endif()

# --- Lua, for the apps the forge produces --------------------------------
# libforge_lua.so is a completely separate shared object: the vendored Lua
# 5.4 sources plus the JNI bridge in app/shell/jni/forge_lua.c. The shell
# APK loads it by name for forged apps; the engine itself statically links
# its own Lua copy into libhermit.so for `.hmpk` package scripts.
#
# Nothing outside third_party/lua is used: the bridge carries its own JSON
# reader rather than reaching for cjson, so this target has no include path
# into the engine and cannot accidentally grow a dependency on it.
option(CST_BUILD_FORGE_LUA "Build libforge_lua.so (Lua for forged apps)" ON)
set(CST_LUA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua/src")
if(CST_BUILD_FORGE_LUA AND EXISTS "${CST_LUA_DIR}/lua.h" AND
   (ANDROID OR _CST_JNI_INCS))
  # The library set from third_party/lua/src/Makefile (BASE_O), minus the
  # standalone interpreters. liolib and loadlib stay compiled — linit.c
  # names them in its opening table — but forge_lua.c removes `io` and
  # `package` from the globals, which is what actually closes the sandbox.
  set(CST_FORGE_LUA_SOURCES "")
  foreach(_lua_src
      lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject
      lopcodes lparser lstate lstring ltable ltm lundump lvm lzio
      lauxlib lbaselib lcorolib ldblib liolib lmathlib loadlib loslib
      lstrlib ltablib lutf8lib linit)
    list(APPEND CST_FORGE_LUA_SOURCES "${CST_LUA_DIR}/${_lua_src}.c")
  endforeach()
  add_library(forge_lua SHARED app/shell/jni/forge_lua.c
                               app/shell/jni/forge_lua_jni.c ${CST_FORGE_LUA_SOURCES})
  # The Lua sources are included by plain name, so the include directory has
  # to be the source directory itself rather than its parent.
  set_target_properties(forge_lua PROPERTIES
    OUTPUT_NAME forge_lua
    PREFIX "lib"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/jni"
  )
  # lprefix.h pulls in the target's headers; without this the NDK build finds
  # the host's /usr/include/lua.h if one is installed.
  target_include_directories(forge_lua PRIVATE
    "${CST_LUA_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/app/shell/jni"
    ${_CST_JNI_INCS}
  )
  target_compile_definitions(forge_lua PRIVATE LUA_USE_POSIX _GNU_SOURCE)
  target_link_libraries(forge_lua PRIVATE m ${CMAKE_DL_LIBS})
  message(STATUS "libforge_lua.so: enabled (jni.h: ${_CST_JNI_INCS})")
else()
  message(STATUS "libforge_lua.so: skipped (no jni.h; pass -DCST_JNI_INCLUDE_DIR=DIR to build it)")
endif()

set(CST_WIN_CURSES "ncurses" CACHE STRING "Windows TUI backend: ncurses or pdcurses")
set_property(CACHE CST_WIN_CURSES PROPERTY STRINGS ncurses pdcurses)
if(CST_BUILD_TUI AND WIN32 AND CST_WIN_CURSES STREQUAL "ncurses")
  # ncursesw built by scripts/build_third_party_mingw.sh ncurses (or MSYS2's
  # mingw-w64-ucrt-x86_64-ncurses); headers live in include/ncursesw.
  find_path(NCURSESW_INCLUDE_DIR ncurses.h PATH_SUFFIXES ncursesw include/ncursesw)
  find_library(NCURSESW_LIBRARY NAMES ncursesw)
  if(NOT NCURSESW_INCLUDE_DIR OR NOT NCURSESW_LIBRARY)
    message(FATAL_ERROR "CST_WIN_CURSES=ncurses needs ncursesw "
      "(scripts/build_third_party_mingw.sh ncurses), or -DCST_WIN_CURSES=pdcurses")
  endif()
  # ncurses.h includes <ncursesw/ncurses_dll.h>, so the parent is needed too
  get_filename_component(NCURSESW_PARENT_DIR ${NCURSESW_INCLUDE_DIR} DIRECTORY)
  target_include_directories(cst-agent PRIVATE ${NCURSESW_INCLUDE_DIR} ${NCURSESW_PARENT_DIR})
  target_link_libraries(cst-agent PRIVATE ${NCURSESW_LIBRARY})
  target_compile_definitions(cst-agent PRIVATE CST_USE_NCURSES=1 NCURSES_STATIC=1 NCURSES_WIDECHAR=1)
  message(STATUS "TUI: ncursesw (${NCURSESW_LIBRARY})")
elseif(CST_BUILD_TUI)
  if(WIN32)
    # PDCurses (pdcurses / curses). Users may set PDCurses_ROOT.
    # PATH_SUFFIXES also covers the layout MSYS2's mingw-w64-pdcurses uses,
    # which puts the headers under include/pdcurses/ rather than include/.
    find_path(PDCURSES_INCLUDE_DIR curses.h
      HINTS ENV PDCurses_ROOT "${PDCurses_ROOT}"
      PATH_SUFFIXES include pdcurses include/pdcurses)
    find_library(PDCURSES_LIBRARY
      NAMES pdcurses pdcurses.dll curses
      HINTS ENV PDCurses_ROOT "${PDCurses_ROOT}"
      PATH_SUFFIXES lib)
    if(PDCURSES_INCLUDE_DIR AND PDCURSES_LIBRARY)
      target_include_directories(cst-agent PRIVATE ${PDCURSES_INCLUDE_DIR})
      target_link_libraries(cst-agent PRIVATE ${PDCURSES_LIBRARY})
      # PDCurses suffixes its exported symbols with an ABI tag (endwin_u64_4400
      # etc.). MSYS2 builds the UTF-8 wide variant, so PDC_FORCE_UTF8 has to be
      # defined or curses.h maps to the w64 names and the link fails.
      target_compile_definitions(cst-agent PRIVATE
        CST_USE_PDCURSES=1 PDC_FORCE_UTF8=1)
      message(STATUS "TUI: PDCurses (${PDCURSES_LIBRARY})")
    else()
      message(FATAL_ERROR "CST_BUILD_TUI=ON on Windows requires PDCurses (set PDCurses_ROOT)")
    endif()
  else()
    set(CURSES_NEED_WIDE TRUE)
    find_package(Curses)
    if(CURSES_FOUND)
      target_include_directories(cst-agent PRIVATE ${CURSES_INCLUDE_DIRS})
      target_link_libraries(cst-agent PRIVATE ${CURSES_LIBRARIES})
    else()
      # Fallback common on Linux distros
      target_link_libraries(cst-agent PRIVATE ncursesw)
    endif()
    target_compile_definitions(cst-agent PRIVATE CST_USE_NCURSES=1)
  endif()
else()
  target_compile_definitions(cst-agent PRIVATE CST_HEADLESS_ONLY=1)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Windows" OR WIN32)
  # curl Schannel + networking; winmm is needed by PDCurses (PlaySoundW)
  target_link_libraries(cst-agent PRIVATE
    ws2_32 crypt32 secur32 bcrypt advapi32 user32 gdi32 winmm)
endif()

# --- tests ---
enable_testing()
set(_CST_SMALL_TESTS test_ctl_frontier test_ctl_heredoc test_json_baseline
    test_replay_starvation test_replay_real test_mm_tool test_textsel
    test_pdf_text test_markdown)
foreach(t ${_CST_SMALL_TESTS})
  if(t STREQUAL test_textsel)
    add_executable(${t} tests/${t}.c src/textsel.c src/os_compat.c src/os_win.c
      src/util.c src/lazybox_embed.c)
    if(WIN32)
      target_link_libraries(${t} PRIVATE advapi32 user32)
    endif()
  elseif(t STREQUAL test_pdf_text)
    add_executable(${t} tests/${t}.c src/pdf_text.c src/os_compat.c src/os_win.c
      src/util.c src/lazybox_embed.c)
    if(WIN32)
      target_link_libraries(${t} PRIVATE advapi32 user32)
    endif()
  elseif(t STREQUAL test_markdown)
    add_executable(${t} tests/${t}.c)
    target_include_directories(${t} PRIVATE "${SD_DIR}/include")
    target_link_libraries(${t} PRIVATE "${SASHIDOWN_A}")
    add_dependencies(${t} sashidown)
  elseif(t STREQUAL test_ctl_frontier OR t STREQUAL test_ctl_heredoc)
    add_executable(${t} tests/${t}.c src/ctl_parse.c)
  elseif(t STREQUAL test_json_baseline)
    add_executable(${t} tests/${t}.c src/json_baseline.c vendor/cjson/cJSON.c)
  elseif(t STREQUAL test_replay_starvation OR t STREQUAL test_replay_real)
    # cst_test_util.h static helpers reference os_*; gcc -O0 keeps unused ones.
    # On Windows os_win.c also needs util.c (cst_buf_*, cst_utf8_valid).
    add_executable(${t} tests/${t}.c src/ctl_parse.c src/json_baseline.c
      vendor/cjson/cJSON.c src/os_compat.c src/os_win.c src/util.c
      src/lazybox_embed.c)
    if(WIN32)
      target_link_libraries(${t} PRIVATE advapi32 user32)
    endif()
  else()
    add_executable(${t} tests/test_mm_tool.c src/mm_tool.c)
  endif()
  target_include_directories(${t} PRIVATE include "${CJSON_DIR}")
  target_compile_definitions(${t} PRIVATE _GNU_SOURCE)
  if(NOT WIN32)
    target_link_libraries(${t} PRIVATE m Threads::Threads)
  endif()
  cst_win_exe(${t})
  add_test(NAME ${t} COMMAND ${t} WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
endforeach()

# Tests that link the whole core (no TUI).
set(_CST_CORE_TESTS test_llm_body test_llm_anthropic test_llm_gemini test_llm_retry test_llm_http_retry test_prefix_stable test_sse_decode
    test_apply_patch test_session_roundtrip test_trajectory test_store test_attach
    test_slash_rule test_artifacts
    test_shell test_diff test_tools_fs test_tools_ext test_exa test_refactor
    test_registry
    test_undo test_config test_ctx_budget test_models test_model_registry
    test_toml_mini
    test_provider_switch
    test_sandbox
    test_keymap test_shell_compact test_skills
    test_plugins test_plugin_hooks test_packages test_package_lua test_mcp test_subagent test_runtime test_realm test_discover
    test_peer_auth test_parliament test_lowil
    test_win_utf8 test_os_dir test_tmpdir test_pty
    test_update test_lsp
    test_tool_meta test_embed test_loop_guards)
if(CST_BUILD_WEBUI)
  # test_webui drives the real server; the stub has nothing to test.
  list(APPEND _CST_CORE_TESTS test_webui)
endif()
foreach(t ${_CST_CORE_TESTS})
  # Link the shared cstcore archive instead of recompiling every core .c.
  add_executable(${t} tests/${t}.c)
  target_include_directories(${t} PRIVATE include "${CJSON_DIR}" "${SD_DIR}/include")
  target_compile_definitions(${t} PRIVATE _GNU_SOURCE)
  # The tests do their setup and checking inside assert(): a Release build
  # (-DNDEBUG) would delete the calls, not just the checks, and the test then
  # reads uninitialized state. Keep assertions in every configuration, the
  # same way the Makefile build does.
  target_compile_options(${t} PRIVATE -UNDEBUG)
  target_link_libraries(${t} PRIVATE cstcore)
  add_dependencies(${t} sashidown)
  if(WIN32)
    target_link_libraries(${t} PRIVATE ws2_32 crypt32 secur32 bcrypt advapi32 user32)
  endif()
  cst_win_exe(${t})
  add_test(NAME ${t} COMMAND ${t} WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
endforeach()

# --- busybox bundle helpers ---
if(CST_BUNDLE_BUSYBOX)
  install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/busybox/README.md"
    DESTINATION .
    OPTIONAL)
  if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/busybox/busybox.exe")
    install(PROGRAMS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/busybox/busybox.exe" DESTINATION .)
  endif()
endif()

if(WIN32)
  install(TARGETS cst-agent RUNTIME DESTINATION .)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/res/hermit-icons.ttf")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/res/hermit-icons.ttf" DESTINATION .)
  endif()
else()
  include(GNUInstallDirs)
  install(TARGETS cst-agent RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/res/hermit-icons.ttf")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/res/hermit-icons.ttf"
      DESTINATION ${CMAKE_INSTALL_DATADIR}/hermit)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/res/hermit-icons.ttf"
      DESTINATION ${CMAKE_INSTALL_DATADIR}/fonts/hermit)
  endif()
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/res/hermit-frames")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/res/hermit-frames/"
      DESTINATION ${CMAKE_INSTALL_DATADIR}/hermit/frames)
  endif()
endif()

message(STATUS "Compiler: ${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER}")
message(STATUS "CST_BUILD_TUI=${CST_BUILD_TUI}")
