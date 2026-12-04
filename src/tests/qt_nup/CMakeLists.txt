# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(nup_dialog_tests
    nup_dialog.cpp
    ../../lichii/game/artwork_image.cpp
    ../../lichii/nup_dialogs.cpp
    ../../lichii/nup_dialogs.h
    ../../lichii/util/icon_search.cpp
    ../../lichii/util/icon_search.h
    ../../lichii/configuration/configure_post_processing.cpp
    ../../lichii/configuration/configure_post_processing.h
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
target_include_directories(nup_dialog_tests PRIVATE ../..)
target_link_libraries(nup_dialog_tests PRIVATE
    common core qt_common frontend_common video_core Qt6::Widgets Qt6::Concurrent Qt6::Test
    ${PLATFORM_LIBRARIES}
)
if(NOT MSVC)
    target_compile_options(nup_dialog_tests PRIVATE
        -Wno-unused-variable -Wno-missing-field-initializers)
endif()
add_test(NAME nup_dialog COMMAND nup_dialog_tests)
set_tests_properties(nup_dialog PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
