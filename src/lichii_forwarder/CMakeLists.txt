# SPDX-License-Identifier: GPL-3.0-or-later

# Compatibility launcher: starts headchii.exe next to it for existing shortcuts and launchers.
add_executable(lichii_forwarder WIN32 main.cpp forwarder.rc)
set_target_properties(lichii_forwarder PROPERTIES OUTPUT_NAME "lichii")
target_compile_definitions(lichii_forwarder PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
# Built with the app, so a build of the app always refreshes it.
add_dependencies(yuzu lichii_forwarder)
