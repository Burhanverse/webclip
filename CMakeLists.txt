cmake_minimum_required(VERSION 3.22)

set(CMAKE_DISABLE_FIND_PACKAGE_WrapVulkanHeaders TRUE)
list(APPEND CMAKE_IGNORE_PATH "/var/lib/flatpak")
list(APPEND CMAKE_IGNORE_PREFIX_PATH "/var/lib/flatpak")
foreach(prefix IN LISTS CMAKE_SYSTEM_PREFIX_PATH)
    if(prefix MATCHES "flatpak")
        list(REMOVE_ITEM CMAKE_SYSTEM_PREFIX_PATH "${prefix}")
    endif()
endforeach()

project(webclip VERSION 2.1.2 LANGUAGES CXX)

foreach(prefix IN LISTS CMAKE_SYSTEM_PREFIX_PATH)
    if(prefix MATCHES "flatpak")
        list(REMOVE_ITEM CMAKE_SYSTEM_PREFIX_PATH "${prefix}")
    endif()
endforeach()

option(USE_LEGACY_TOOLCHAIN "Use legacy toolchain (GCC on Linux, MSVC cl.exe on Windows)" OFF)
option(WEBCLIP_BUILD_TESTS "Build automated unit and fault-injection tests" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

find_package(Threads REQUIRED)
find_package(CURL REQUIRED)
find_package(Qt6 6.2 REQUIRED COMPONENTS Core Gui Svg Widgets Network)

if(QT_KNOWN_POLICY_QTP0004)
    qt_policy(SET QTP0004 NEW)
endif()

if(COMMAND qt_standard_project_setup)
    qt_standard_project_setup(REQUIRES 6.5)
endif()

add_library(webclip_core STATIC
    src/clipboard/clipboard.hpp
    src/clipboard/clipboard.cpp
    src/net/http_client.hpp
    src/net/http_client.cpp
    src/net/file_download_manager.hpp
    src/net/file_download_manager.cpp
    src/net/file_upload_manager.hpp
    src/net/file_upload_manager.cpp
    src/net/sse_parser.hpp
    src/net/sse_parser.cpp
    src/sync/sync_manager.hpp
    src/sync/sync_manager.cpp
    src/util/json.hpp
    src/util/cli.hpp
)

target_include_directories(webclip_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CURL_INCLUDE_DIRS}
)

target_link_libraries(webclip_core PUBLIC
    Threads::Threads
    ${CURL_LIBRARIES}
    Qt6::Core
)

if(WIN32)
    target_link_libraries(webclip_core PUBLIC
        ws2_32
        user32
        psapi
        gdi32
        gdiplus
        ole32
    )
endif()

set(WINDOWS_RESOURCE "")
if(WIN32)
    set(WINDOWS_RESOURCE src/gui/resources/webclip.rc)
endif()

add_executable(webclip src/gui/main_gui.cpp ${WINDOWS_RESOURCE})

if(WIN32)
    set_target_properties(webclip PROPERTIES WIN32_EXECUTABLE TRUE)
endif()

target_include_directories(webclip PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/ui/basic
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/ui/md3
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/ui/chrome
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/ui/dialogs
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/ui/gallery
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/ui/clips
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/models
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/controllers
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/clips
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/effects
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/theme
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/util
)

qt_add_resources(webclip "webclip_resources"
    PREFIX "/qt/qml"
    FILES
        src/gui/resources/fonts/GoogleSansFlexRegular.ttf
        src/gui/resources/fonts/GoogleSansFlexMedium.ttf
        src/gui/resources/fonts/GoogleSansItalic.ttf
        src/gui/resources/fonts/GoogleSansMediumItalic.ttf
        src/gui/resources/fonts/Vazirmatn-UI-NL-Regular.ttf
        src/gui/resources/fonts/Vazirmatn-UI-NL-SemiBold.ttf
        src/gui/resources/fonts/Twemoji.ttf
        src/gui/resources/langs/en.json
        src/gui/resources/icons/webclip.svg
        src/gui/resources/icons/webclip.ico
        src/gui/resources/icons/android.svg
        src/gui/resources/icons/attach_file.svg
        src/gui/resources/icons/check.svg
        src/gui/resources/icons/clear_all.svg
        src/gui/resources/icons/clips.svg
        src/gui/resources/icons/close.svg
        src/gui/resources/icons/content_copy.svg
        src/gui/resources/icons/content_paste.svg
        src/gui/resources/icons/copy.svg
        src/gui/resources/icons/dark_mode.svg
        src/gui/resources/icons/delete.svg
        src/gui/resources/icons/download.svg
        src/gui/resources/icons/edit.svg
        src/gui/resources/icons/folder.svg
        src/gui/resources/icons/image.svg
        src/gui/resources/icons/laptop.svg
        src/gui/resources/icons/light_mode.svg
        src/gui/resources/icons/link.svg
        src/gui/resources/icons/link_off.svg
        src/gui/resources/icons/minimize.svg
        src/gui/resources/icons/moon.svg
        src/gui/resources/icons/palette.svg
        src/gui/resources/icons/paste.svg
        src/gui/resources/icons/phone.svg
        src/gui/resources/icons/send.svg
        src/gui/resources/icons/settings.svg
        src/gui/resources/icons/smartphone.svg
        src/gui/resources/icons/sun.svg
        src/gui/resources/icons/sync.svg
        src/gui/resources/icons/view_agenda.svg
)

target_sources(webclip PRIVATE
    src/gui/theme/matugen_loader.hpp
    src/gui/theme/matugen_loader.cpp
    src/gui/theme/matugen_watcher.hpp
    src/gui/theme/matugen_watcher.cpp
    src/gui/theme/md3_theme.hpp
    src/gui/theme/md3_theme.cpp
    src/gui/models/clipboard_history_model.hpp
    src/gui/models/clipboard_history_model.cpp
    src/gui/controllers/image_echo_guard.hpp
    src/gui/controllers/image_echo_guard.cpp
    src/gui/controllers/webclip_controller.hpp
    src/gui/controllers/webclip_controller.cpp
    src/gui/clips/bubble_corners.hpp
    src/gui/clips/bubble_corners.cpp
    src/gui/clips/clip_text_layout.hpp
    src/gui/clips/clip_text_layout.cpp
    src/gui/clips/clip_element.hpp
    src/gui/clips/clip_element.cpp
    src/gui/util/i18n.hpp
    src/gui/util/i18n.cpp
    src/gui/util/tray_icon_manager.hpp
    src/gui/util/tray_icon_manager.cpp
    src/gui/util/style_core_font.hpp
    src/gui/util/style_core_font.cpp
    src/gui/ui/basic/rpl_lite.hpp
    src/gui/ui/basic/animation.hpp
    src/gui/ui/basic/animation.cpp
    src/gui/ui/basic/painter_helpers.hpp
    src/gui/ui/basic/rp_widget.hpp
    src/gui/ui/basic/rp_widget.cpp
    src/gui/ui/basic/ripple_animation.hpp
    src/gui/ui/basic/ripple_animation.cpp
    src/gui/ui/basic/ripple_button.hpp
    src/gui/ui/basic/ripple_button.cpp
    src/gui/ui/md3/icon_loader.hpp
    src/gui/ui/md3/icon_loader.cpp
    src/gui/ui/md3/md3_switch.hpp
    src/gui/ui/md3/md3_switch.cpp
    src/gui/ui/md3/md3_button.hpp
    src/gui/ui/md3/md3_button.cpp
    src/gui/ui/md3/md3_icon_button.hpp
    src/gui/ui/md3/md3_icon_button.cpp
    src/gui/ui/md3/md3_badge.hpp
    src/gui/ui/md3/md3_badge.cpp
    src/gui/ui/md3/md3_text_field.hpp
    src/gui/ui/md3/md3_text_field.cpp
    src/gui/ui/md3/md3_card.hpp
    src/gui/ui/md3/md3_card.cpp
    src/gui/ui/md3/md3_slider.hpp
    src/gui/ui/md3/md3_slider.cpp
    src/gui/ui/md3/drop_overlay_widget.hpp
    src/gui/ui/md3/drop_overlay_widget.cpp
    src/gui/ui/chrome/header_bar.hpp
    src/gui/ui/chrome/header_bar.cpp
    src/gui/ui/chrome/input_dock.hpp
    src/gui/ui/chrome/input_dock.cpp
    src/gui/ui/chrome/toast_widget.hpp
    src/gui/ui/chrome/toast_widget.cpp
    src/gui/ui/chrome/popup_menu.hpp
    src/gui/ui/chrome/popup_menu.cpp
    src/gui/ui/dialogs/image_preview_modal.hpp
    src/gui/ui/dialogs/image_preview_modal.cpp
    src/gui/ui/dialogs/color_picker_dialog.hpp
    src/gui/ui/dialogs/color_picker_dialog.cpp
    src/gui/ui/dialogs/settings_dialog.hpp
    src/gui/ui/dialogs/settings_dialog.cpp
    src/gui/ui/clips/clip_widget.hpp
    src/gui/ui/clips/clip_widget.cpp
    src/gui/ui/main_window.hpp
    src/gui/ui/main_window.cpp
)

target_link_libraries(webclip PRIVATE
    webclip_core
    Qt6::Core
    Qt6::Gui
    Qt6::Svg
    Qt6::Widgets
    Qt6::Network
)

if(MSVC)
    target_compile_definitions(webclip_core PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(webclip PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    target_compile_options(webclip_core PRIVATE /W4 /O2 /Oi /Ot /Oy /Gy /GF /permissive-)
    target_compile_options(webclip PRIVATE /W4 /O2 /Oi /Ot /Oy /Gy /GF /permissive-)
    target_link_options(webclip PRIVATE /OPT:REF /OPT:ICF "LINKER:/MANIFEST:NO")
    if(NOT USE_LEGACY_TOOLCHAIN AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_link_options(webclip PRIVATE "-fuse-ld=lld-link")
    endif()
else()
    target_compile_options(webclip_core PRIVATE -Wall -Wextra -Wpedantic -O3)
    target_compile_options(webclip PRIVATE -Wall -Wextra -Wpedantic -O3)
    if(NOT USE_LEGACY_TOOLCHAIN AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_link_options(webclip PRIVATE "-fuse-ld=lld")
    endif()
endif()

include(GNUInstallDirs)

if(WEBCLIP_BUILD_TESTS)
    find_package(Qt6 6.2 REQUIRED COMPONENTS Test)
    enable_testing()

    add_executable(test_persistence
        tests/test_persistence.cpp
        src/gui/models/clipboard_history_model.cpp
    )
    target_link_libraries(test_persistence PRIVATE Qt6::Test Qt6::Core Qt6::Gui)
    target_include_directories(test_persistence PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME test_persistence COMMAND test_persistence)

    add_executable(test_file_transfer tests/test_file_transfer.cpp)
    target_link_libraries(test_file_transfer PRIVATE webclip_core Qt6::Test Qt6::Core)
    if(WIN32)
        target_link_libraries(test_file_transfer PRIVATE ws2_32)
    endif()
    target_include_directories(test_file_transfer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME test_file_transfer COMMAND test_file_transfer)

    add_executable(test_image_echo
        tests/test_image_echo.cpp
        src/gui/controllers/image_echo_guard.cpp
        src/gui/controllers/webclip_controller.cpp
        src/gui/models/clipboard_history_model.cpp
        src/gui/theme/md3_theme.cpp
        src/gui/theme/matugen_watcher.cpp
        src/gui/theme/matugen_loader.cpp
        src/gui/util/style_core_font.cpp
    )
    target_link_libraries(test_image_echo PRIVATE
        webclip_core
        Qt6::Test
        Qt6::Core
        Qt6::Gui
        Qt6::Widgets
        Qt6::Network
    )
    target_include_directories(test_image_echo PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/gui
    )
    add_test(NAME test_image_echo COMMAND test_image_echo)
endif()

install(TARGETS webclip
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

if(UNIX AND NOT APPLE)
    install(FILES packaging/io.github.burhanverse.webclip.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
    )
    install(FILES packaging/io.github.burhanverse.webclip.metainfo.xml
        DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo
    )
    install(FILES src/gui/resources/icons/webclip.svg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
    )
    install(FILES src/gui/resources/icons/webclip.svg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/pixmaps
    )
endif()

# CPack packaging configuration
set(CPACK_PACKAGE_NAME "webclip")
set(CPACK_PACKAGE_VENDOR "Burhanverse")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Real-Time Gboard Clipboard Sync")
set(CPACK_PACKAGE_VERSION_MAJOR ${PROJECT_VERSION_MAJOR})
set(CPACK_PACKAGE_VERSION_MINOR ${PROJECT_VERSION_MINOR})
set(CPACK_PACKAGE_VERSION_PATCH ${PROJECT_VERSION_PATCH})
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
set(CPACK_RESOURCE_FILE_README "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
include(CPack)

