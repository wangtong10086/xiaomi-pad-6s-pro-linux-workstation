cmake_minimum_required(VERSION 3.22)
project(kwin_wayland_sheng LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_INCLUDE_CURRENT_DIR ON)

set(KWIN_SRC "/tmp/kwin-src/src_tree" CACHE PATH "Path to extracted Debian kwin source tree")
list(APPEND CMAKE_MODULE_PATH "${KWIN_SRC}/cmake/modules")

find_package(ECM REQUIRED NO_MODULE)
list(APPEND CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(GNUInstallDirs)
include(ECMQtDeclareLoggingCategory)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets DBus Quick Qml Concurrent)
find_package(KF6 REQUIRED COMPONENTS Config CoreAddons Crash GlobalAccel I18n IdleTime Notifications Service WindowSystem)
find_package(KGlobalAccelD REQUIRED)
find_package(KWin REQUIRED)
find_package(Wayland REQUIRED Server Client)
find_package(epoxy REQUIRED)
find_package(EGL REQUIRED)
find_package(XKB REQUIRED)
find_package(XCB REQUIRED COMPONENTS XCB RANDR XFIXES COMPOSITE)
find_package(Freetype REQUIRED)
find_package(Fontconfig REQUIRED)
find_package(Libdrm REQUIRED)
find_package(gbm REQUIRED)
find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
    pkg_check_modules(PIPEWIRE QUIET IMPORTED_TARGET libpipewire-0.3)
endif()

# Include installed KWin public/export headers first, then full Debian KWin source tree for internal headers.
include_directories(BEFORE SYSTEM /usr/include/kwin "${KWIN_SRC}/src" "${CMAKE_CURRENT_BINARY_DIR}")

# XwaylandCommon + ServerModule (matches Debian kwin_wayland static integration)
add_library(KWinXwaylandCommon STATIC
    "${KWIN_SRC}/src/xwayland/lib/xwaylandsocket.cpp"
    "${KWIN_SRC}/src/xwayland/lib/xauthority.cpp"
)
ecm_qt_declare_logging_category(KWinXwaylandCommon
    HEADER xwayland_logging.h
    IDENTIFIER KWIN_XWL
    CATEGORY_NAME kwin_xwl
    DEFAULT_SEVERITY Warning
)
target_include_directories(KWinXwaylandCommon PUBLIC "${KWIN_SRC}/src/xwayland/lib" "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(KWinXwaylandCommon PUBLIC Qt6::Core)

add_library(KWinXwaylandServerModule OBJECT
    "${KWIN_SRC}/src/xwayland/clipboard.cpp"
    "${KWIN_SRC}/src/xwayland/databridge.cpp"
    "${KWIN_SRC}/src/xwayland/datasource.cpp"
    "${KWIN_SRC}/src/xwayland/dnd.cpp"
    "${KWIN_SRC}/src/xwayland/drag.cpp"
    "${KWIN_SRC}/src/xwayland/drag_wl.cpp"
    "${KWIN_SRC}/src/xwayland/drag_x.cpp"
    "${KWIN_SRC}/src/xwayland/primary.cpp"
    "${KWIN_SRC}/src/xwayland/selection.cpp"
    "${KWIN_SRC}/src/xwayland/selection_source.cpp"
    "${KWIN_SRC}/src/xwayland/transfer.cpp"
    "${KWIN_SRC}/src/xwayland/xwayland.cpp"
    "${KWIN_SRC}/src/xwayland/xwldrophandler.cpp"
    "${KWIN_SRC}/src/xwayland/xwaylandlauncher.cpp"
)
target_link_libraries(KWinXwaylandServerModule PUBLIC
    KWin::kwin
    Qt6::Concurrent
    KF6::I18n
    KF6::Notifications
    KWinXwaylandCommon
    XCB::XCB
    XCB::RANDR
    XCB::XFIXES
    XCB::COMPOSITE
    XKB::XKB
)

# Static Qt plugins compiled directly from KWin source (matching kwin_wayland)
add_library(KWinQpaPlugin OBJECT
    "${KWIN_SRC}/src/plugins/qpa/backingstore.cpp"
    "${KWIN_SRC}/src/plugins/qpa/clipboard.cpp"
    "${KWIN_SRC}/src/plugins/qpa/eglhelpers.cpp"
    "${KWIN_SRC}/src/plugins/qpa/eglplatformcontext.cpp"
    "${KWIN_SRC}/src/plugins/qpa/integration.cpp"
    "${KWIN_SRC}/src/plugins/qpa/main.cpp"
    "${KWIN_SRC}/src/plugins/qpa/offscreensurface.cpp"
    "${KWIN_SRC}/src/plugins/qpa/platformcursor.cpp"
    "${KWIN_SRC}/src/plugins/qpa/screen.cpp"
    "${KWIN_SRC}/src/plugins/qpa/swapchain.cpp"
    "${KWIN_SRC}/src/plugins/qpa/window.cpp"
)
ecm_qt_declare_logging_category(KWinQpaPlugin
    HEADER logging.h
    IDENTIFIER KWIN_QPA
    CATEGORY_NAME kwin_qpa_plugin
    DEFAULT_SEVERITY Critical
)
target_compile_definitions(KWinQpaPlugin PRIVATE QT_STATICPLUGIN)
target_include_directories(KWinQpaPlugin PRIVATE "${KWIN_SRC}/src/plugins/qpa" "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(KWinQpaPlugin PRIVATE
    Qt6::Concurrent
    Qt6::CorePrivate
    Qt6::GuiPrivate
    Freetype::Freetype
    Fontconfig::Fontconfig
    KWin::kwin
)

add_library(KF6WindowSystemKWinPlugin OBJECT
    "${KWIN_SRC}/src/plugins/windowsystem/plugin.cpp"
    "${KWIN_SRC}/src/plugins/windowsystem/windoweffects.cpp"
    "${KWIN_SRC}/src/plugins/windowsystem/windowshadow.cpp"
    "${KWIN_SRC}/src/plugins/windowsystem/windowsystem.cpp"
)
target_compile_definitions(KF6WindowSystemKWinPlugin PRIVATE QT_STATICPLUGIN)
target_link_libraries(KF6WindowSystemKWinPlugin PRIVATE KWin::kwin)

add_library(KF6IdleTimeKWinPlugin OBJECT
    "${KWIN_SRC}/src/plugins/idletime/poller.cpp"
)
target_compile_definitions(KF6IdleTimeKWinPlugin PRIVATE QT_STATICPLUGIN)
target_link_libraries(KF6IdleTimeKWinPlugin PRIVATE KF6::IdleTime KWin::kwin)

add_library(KF6GlobalAccelKWinPlugin OBJECT
    "${KWIN_SRC}/src/plugins/kglobalaccel/kglobalaccel_plugin.cpp"
)
target_compile_definitions(KF6GlobalAccelKWinPlugin PRIVATE QT_STATICPLUGIN)
target_link_libraries(KF6GlobalAccelKWinPlugin PRIVATE K::KGlobalAccelD KWin::kwin)

# Built-in C++ KWin effects (compiled STATIC and registered via kcoreaddons_target_static_plugins,
# matching Debian kwin_wayland since Debian does not ship runtime .so effect plugins).
set(KWIN_BUILD_KCMS OFF CACHE BOOL "" FORCE)
set(HAVE_ACCESSIBILITY OFF CACHE BOOL "" FORCE)
if (NOT DEFINED KDE_INSTALL_DATADIR)
    set(KDE_INSTALL_DATADIR "${CMAKE_INSTALL_DATADIR}")
endif()
if (NOT TARGET kwin)
    add_library(kwin ALIAS KWin::kwin)
endif()

find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(KSEM_EXE "${KWIN_SRC}/src/plugins/strip-effect-metadata.py")

function(kwin_add_effect_config name)
endfunction()

function(kwin_strip_builtin_effect_metadata target metadata)
    set(stripped_metadata "${CMAKE_CURRENT_BINARY_DIR}/${metadata}.stripped")
    add_custom_command(
        OUTPUT ${stripped_metadata}
        COMMAND ${Python3_EXECUTABLE} ${KSEM_EXE} --source=${metadata} --output=${stripped_metadata}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        DEPENDS ${metadata}
        COMMENT "Stripping ${target}/${metadata}..."
    )
    set_property(TARGET ${target} APPEND PROPERTY AUTOGEN_TARGET_DEPENDS ${stripped_metadata})
endfunction()

macro(kwin_add_builtin_effect name)
    kcoreaddons_add_plugin(${name} STATIC SOURCES ${ARGN} INSTALL_NAMESPACE "kwin/effects/plugins")
    target_compile_definitions(${name} PRIVATE -DTRANSLATION_DOMAIN=\"kwin\")
    kwin_strip_builtin_effect_metadata(${name} metadata.json)
endmacro()

set(SHENG_BUILTIN_EFFECTS
    backgroundcontrast
    blendchanges
    colorblindnesscorrection
    colorpicker
    diminactive
    fallapart
    glide
    hidecursor
    highlightwindow
    invert
    kscreen
    magiclamp
    mouseclick
    mousemark
    outputlocator
    overview
    screenshot
    screentransform
    shakecursor
    sheet
    showcompositing
    showfps
    showpaint
    slide
    slideback
    slidingpopups
    snaphelper
    startupfeedback
    thumbnailaside
    tileseditor
    touchpoints
    trackmouse
    windowview
    wobblywindows
)

foreach(_sheng_effect IN LISTS SHENG_BUILTIN_EFFECTS)
    add_subdirectory("${KWIN_SRC}/src/plugins/${_sheng_effect}" "plugins/${_sheng_effect}")
endforeach()

add_executable(kwin_wayland_sheng
    main_sheng.cpp
    sheng_hwc_backend.cpp
    sheng_hwc_output.cpp
    sheng_hwc_egl_backend.cpp
    sheng_hwc_input.cpp
    sheng_clipboard_bridge.cpp
)

target_include_directories(kwin_wayland_sheng PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_compile_definitions(kwin_wayland_sheng PRIVATE
    -DTRANSLATION_DOMAIN=\"kwin\"
)

target_compile_options(kwin_wayland_sheng PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
)

target_link_libraries(kwin_wayland_sheng
    KWin::kwin
    KWinXwaylandServerModule
    KWinQpaPlugin
    KF6WindowSystemKWinPlugin
    KF6IdleTimeKWinPlugin
    KF6GlobalAccelKWinPlugin
    KF6::Crash
    KF6::I18n
    KF6::CoreAddons
    KF6::ConfigCore
    KF6::ConfigGui
    KF6::GlobalAccel
    KF6::Service
    KF6::WindowSystem
    Qt6::Core
    Qt6::CorePrivate
    Qt6::DBus
    Qt6::Gui
    Qt6::GuiPrivate
    Qt6::Quick
    Qt6::Qml
    Qt6::Widgets
    Qt6::Concurrent
    Libdrm::Libdrm
    gbm::gbm
    epoxy::epoxy
    EGL::EGL
    XKB::XKB
    Wayland::Server
    Wayland::Client
    ${CMAKE_DL_LIBS}
)

if (TARGET PkgConfig::PIPEWIRE)
    target_compile_definitions(kwin_wayland_sheng PRIVATE SHENG_HAVE_PIPEWIRE=1)
    target_link_libraries(kwin_wayland_sheng PkgConfig::PIPEWIRE)
endif()

kcoreaddons_target_static_plugins(kwin_wayland_sheng NAMESPACE "kwin/effects/plugins")

set_target_properties(kwin_wayland_sheng PROPERTIES
    ENABLE_EXPORTS ON
    INSTALL_RPATH "/usr/lib/aarch64-linux-gnu;/usr/local/lib"
    BUILD_WITH_INSTALL_RPATH ON
)

install(TARGETS kwin_wayland_sheng DESTINATION ${CMAKE_INSTALL_BINDIR})
