# SPDX-License-Identifier: GPL-3.0-or-later
# Enforces the library layering (docs/architecture.md): every #include "..."
# in src/<dir> must name a directory that <dir>'s library may depend on.
# Run with: cmake -DSOURCE_DIR=<repo> -P cmake/check_layers.cmake

set(emu util bus cpu rom machine)
set(allowed_util ${emu})
set(allowed_bus ${emu})
set(allowed_cpu ${emu})
set(allowed_rom ${emu})
set(allowed_machine ${emu})
set(allowed_input ${emu} input)
set(allowed_hw ${emu} input hw)
set(allowed_models ${emu} input hw models)
# The workstation controller drives a tn5250::DisplaySession, a header-only
# interface (tn5250/session_api.hpp); em34xx_host does not link the client.
set(allowed_host ${emu} host tn5250/session_api.hpp telnet/telnet_config.hpp)
# em34xx_telnet: one library, walled by directory. telnet/ (sockets,
# transport, TLS, the codec) and ebcdic/ (code pages) are the shared base;
# the 5250 and 3270 sessions build on them and never on each other.
set(allowed_telnet ${emu} telnet)
set(allowed_ebcdic ${emu} ebcdic)
set(allowed_tn5250 ${emu} telnet ebcdic tn5250)
set(allowed_tn3270 ${emu} telnet ebcdic tn3270)
set(allowed_bridge ${emu} host telnet tn5250)
set(allowed_coax ${emu} host telnet tn3270)
# host/remote: a controller reached over TCP; built into em34xx_bridge.
set(allowed_remotehost ${emu} host telnet)
set(allowed_present ${emu} present)
# The runtime: everything an end-user GUI build links. No monitor, no GDB.
set(app_layer ${emu} input hw models host telnet ebcdic tn5250 tn3270 coax present pcl tray sound config app)
set(allowed_config ${app_layer})
set(allowed_app ${app_layer} frontend/frontend.hpp)
# Front ends see the runtime (Application, HostLink, everything it links:
# models, input, the TN5250 client) but never the tooling.
set(allowed_frontend ${app_layer} frontend)
# Developer tooling (em34xx_devtools): may use everything but front ends.
set(devtools_layer ${app_layer} monitor gdb devtools)
set(allowed_monitor ${devtools_layer})
set(allowed_gdb ${devtools_layer})
set(allowed_devtools ${devtools_layer})
set(allowed_tools ${emu} host telnet ebcdic tn5250)
# The PCL printer is standalone (docs/pcl.md): nothing from the rest of the tree.
set(allowed_pcl pcl)
# The terminal's sound: the machine's sound events and util only.
set(allowed_sound ${emu} sound)
# The output tray: the PCL printer and util only, no machine, no front end.
set(allowed_tray ${emu} pcl tray)

file(GLOB_RECURSE sources RELATIVE "${SOURCE_DIR}/src" "${SOURCE_DIR}/src/*.cpp" "${SOURCE_DIR}/src/*.hpp"
  "${SOURCE_DIR}/src/*.mm" "${SOURCE_DIR}/src/*.h")
set(violations "")
foreach(f IN LISTS sources)
  if(NOT f MATCHES "/")
    continue()   # executables' main files at the top of src/
  endif()
  string(REGEX MATCH "^[^/]+" dir "${f}")
  if(f MATCHES "^host/twinax/wsc/tn5250_bridge\\.")
    set(dir bridge)   # em34xx_bridge: the controller plus the TN5250 client
  endif()
  if(f MATCHES "^host/coax/")
    set(dir coax)     # em34xx_coax: the CUT controller plus the TN3270 client
  endif()
  if(f MATCHES "^host/remote/")
    set(dir remotehost)   # in em34xx_bridge: a controller reached over TCP
  endif()
  if(NOT DEFINED allowed_${dir})
    string(APPEND violations "  ${f}: directory '${dir}' has no layer in cmake/check_layers.cmake\n")
    continue()
  endif()
  file(STRINGS "${SOURCE_DIR}/src/${f}" lines REGEX "^[ \t]*#[ \t]*(include|import)[ \t]+\"")
  foreach(line IN LISTS lines)
    string(REGEX REPLACE "^[ \t]*#[ \t]*(include|import)[ \t]+\"([^\"]+)\".*" "\\2" inc "${line}")
    if(NOT inc MATCHES "/")
      continue()   # same-directory include
    endif()
    string(REGEX MATCH "^[^/]+" target "${inc}")
    list(FIND allowed_${dir} "${target}" i_dir)
    list(FIND allowed_${dir} "${inc}" i_file)
    if(i_dir EQUAL -1 AND i_file EQUAL -1)
      string(APPEND violations "  src/${f}: includes \"${inc}\" (layer '${dir}' may not depend on '${target}')\n")
    endif()
  endforeach()
endforeach()
if(violations)
  message(FATAL_ERROR "Layering violations:\n${violations}")
endif()
message(STATUS "Layering OK (${CMAKE_CURRENT_LIST_FILE})")
