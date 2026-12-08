cmake_minimum_required(VERSION 3.22)
project(sheng_nightlight LANGUAGES CXX)

set(BUILD_SHARED_LIBS ON)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
list(APPEND CMAKE_AUTOMOC_MACRO_NAMES
    "KWIN_EFFECT_FACTORY"
    "KWIN_EFFECT_FACTORY_ENABLED"
    "KWIN_EFFECT_FACTORY_SUPPORTED"
    "KWIN_EFFECT_FACTORY_SUPPORTED_ENABLED"
)
set(CMAKE_INCLUDE_CURRENT_DIR ON)

find_package(ECM REQUIRED NO_MODULE)
list(APPEND CMAKE_MODULE_PATH ${ECM_MODULE_PATH})

find_package(Qt6 REQUIRED COMPONENTS Core Gui DBus Widgets)
find_package(KF6CoreAddons REQUIRED)
find_package(KWin REQUIRED)
find_package(epoxy REQUIRED)

kcoreaddons_add_plugin(sheng_nightlight
    SOURCES
        nightlight_tint.cpp
        nightlight_tint.h
    INSTALL_NAMESPACE "kwin/effects/plugins"
)
set_target_properties(sheng_nightlight PROPERTIES PREFIX "")

target_link_libraries(sheng_nightlight PRIVATE
    KWin::kwin
    Qt6::Core
    Qt6::Gui
    Qt6::DBus
    KF6::CoreAddons
    epoxy::epoxy
)

target_compile_options(sheng_nightlight PRIVATE -O2 -Wall -Wextra)
