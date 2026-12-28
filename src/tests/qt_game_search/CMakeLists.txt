# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

set(CMAKE_AUTOMOC ON)

add_executable(game_search_tests
    game_search.cpp
)
target_include_directories(game_search_tests PRIVATE ../..)
# game/common.h pulls in the game list headers, which need the project's own libraries.
target_link_libraries(game_search_tests PRIVATE
    common core qt_common frontend_common Qt6::Widgets Qt6::Test ${PLATFORM_LIBRARIES}
)

add_test(NAME game_search COMMAND game_search_tests)
set_tests_properties(game_search PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
