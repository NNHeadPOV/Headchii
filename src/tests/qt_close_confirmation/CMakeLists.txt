# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

# Run it with QT_QPA_PLATFORM=offscreen, so that no window shows. Not in add_test: it is not part of
# the normal build, and a test program that is missing counts as failed.
add_executable(close_confirmation_tests close_confirmation.cpp)
target_include_directories(close_confirmation_tests PRIVATE ../..)
target_link_libraries(close_confirmation_tests PRIVATE Qt6::Widgets)

qt6_import_plugins(close_confirmation_tests INCLUDE_BY_TYPE platforms Qt6::QOffscreenIntegrationPlugin)
