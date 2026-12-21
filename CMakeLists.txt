# SPDX-License-Identifier: GPL-2.0-or-later
# KWin NG: four effects of KWin's for the NG desktop, built against the installed KWin (C++ plugins: they are tied to
# its exact version and are built again after every update of it).
cmake_minimum_required(VERSION 3.16)
project(kwin-ng VERSION 0.1)

find_package(ECM 6.0 REQUIRED NO_MODULE)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(KDEInstallDirs)
include(KDECMakeSettings)
include(KDECompilerSettings NO_POLICY_SCOPE)

# (KWin's own package asks for these without finding them: found first)
find_package(Qt6 REQUIRED COMPONENTS Core Gui DBus Quick Widgets)
find_package(KF6 REQUIRED COMPONENTS Config CoreAddons Service WindowSystem)
find_package(KWin REQUIRED)
find_package(KDecoration3 REQUIRED)
find_package(epoxy REQUIRED)

# NG Launch: the pre-screen of a starting program
kcoreaddons_add_plugin(ng_launch INSTALL_NAMESPACE "kwin/effects/plugins")
target_sources(ng_launch PRIVATE launch/launch.cpp)
target_include_directories(ng_launch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)
# (the languages of its texts, in the plugin)
file(GLOB NG_LANGUAGE_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/po/*.po)
if(NG_LANGUAGE_FILES)
    qt_add_resources(ng_launch "ng_launch_po" PREFIX "/kwin-ng-po" BASE ${CMAKE_CURRENT_SOURCE_DIR}/po FILES ${NG_LANGUAGE_FILES})
endif()
target_link_libraries(ng_launch PRIVATE Qt6::Core Qt6::Gui KF6::CoreAddons KF6::ConfigCore KF6::Service KWin::kwin KDecoration3::KDecoration epoxy::epoxy)

# NG Title Tone: the title bar continues the top of the window
kcoreaddons_add_plugin(ng_titletone INSTALL_NAMESPACE "kwin/effects/plugins")
target_sources(ng_titletone PRIVATE titletone/titletone.cpp)
target_link_libraries(ng_titletone PRIVATE Qt6::Core Qt6::Gui KF6::CoreAddons KF6::Service KWin::kwin KDecoration3::KDecoration epoxy::epoxy)

# NG Edge Light: a light runs round the edge of a window that takes the focus
kcoreaddons_add_plugin(ng_edgelight INSTALL_NAMESPACE "kwin/effects/plugins")
target_sources(ng_edgelight PRIVATE edgelight/edgelight.cpp)
target_link_libraries(ng_edgelight PRIVATE Qt6::Core Qt6::Gui KF6::CoreAddons KF6::ConfigCore KWin::kwin epoxy::epoxy)

# NG Menus: menus open and close at once, together with their button
kcoreaddons_add_plugin(ng_menus INSTALL_NAMESPACE "kwin/effects/plugins")
target_sources(ng_menus PRIVATE menus/menus.cpp)
target_link_libraries(ng_menus PRIVATE Qt6::Core Qt6::Gui KF6::CoreAddons KWin::kwin)
