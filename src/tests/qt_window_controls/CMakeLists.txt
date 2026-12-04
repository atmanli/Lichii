# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(window_controls_tests
    window_controls.cpp
    ../../lichii/configuration/shared_widget.cpp
    ../../lichii/configuration/shared_widget.h
    ../../lichii/spotlight/dialog.cpp
    ../../lichii/spotlight/dither.cpp
    ../../lichii/spotlight/dither.h
    ../../lichii/spotlight/menu.cpp
    ../../lichii/spotlight/notice.cpp
    ../../lichii/spotlight/settings_page.cpp
    ../../lichii/spotlight/settings_page.h
    ../../lichii/spotlight/style.cpp
    ../../lichii/spotlight/theme.cpp
    ../../lichii/spotlight/top_bar.cpp
    ../../lichii/spotlight/top_bar.h
    ../../lichii/spotlight/widgets.cpp
    ../../../dist/qt_themes/lichii/spotlight.qrc
)
target_include_directories(window_controls_tests PRIVATE ../..)
target_link_libraries(window_controls_tests PRIVATE
    common core qt_common frontend_common video_core Qt6::Widgets Qt6::Concurrent Qt6::Test
    ${PLATFORM_LIBRARIES}
)
if(NOT MSVC)
    target_compile_options(window_controls_tests PRIVATE
        -Wno-unused-variable -Wno-missing-field-initializers)
endif()
add_test(NAME window_controls COMMAND window_controls_tests)
set_tests_properties(window_controls PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
