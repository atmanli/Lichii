# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(save_backup_tests
    save_backup.cpp
)
target_include_directories(save_backup_tests PRIVATE ../..)
target_link_libraries(save_backup_tests PRIVATE
    common core qt_common frontend_common video_core Qt6::Widgets Qt6::Concurrent Qt6::Test
    QuaZip::QuaZip
    ${PLATFORM_LIBRARIES}
)
add_test(NAME save_backup COMMAND save_backup_tests)
set_tests_properties(save_backup PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
