# SPDX-License-Identifier: CC0-1.0
%global commit      699a0e31fcdcf4e457ed2d851fbe85d7661acc43
%global shortcommit %(c=%{commit}; echo ${c:0:7})
%global snapdate    202612291812
# snapdate: date and time of the commit (YYYYMMDDHHMM), so that two snapshots of one day sort in order

# The effects are C++ plugins of KWin's: they use what KWin keeps for itself, and are good for the one version of
# KWin they were built with. They are not put where KWin looks for effects by itself: in a directory of their own,
# which a small script adds to the session's plugin path only while the installed KWin is that version. After an
# update of KWin the effects are simply not there until this package is built again; KWin is never held back and
# never loads an effect made for another KWin.
%global ngplugins   %{_libdir}/kwin-ng/plugins

Name:           kwin-ng
Version:        0.1^%{snapdate}git%{shortcommit}
Release:        1%{?dist}
Summary:        NG Launch, NG Title Tone and NG Edge Light, effects of KWin's for the NG desktop
License:        GPL-2.0-or-later AND LGPL-2.0-or-later
URL:            https://github.com/Morzilla/kwin-ng
Source0:        %{url}/archive/%{commit}/kwin-ng-%{shortcommit}.tar.gz

BuildRequires:  cmake >= 3.16
BuildRequires:  gcc-c++
BuildRequires:  extra-cmake-modules
BuildRequires:  kwin-devel
BuildRequires:  kdecoration-devel
BuildRequires:  libepoxy-devel
BuildRequires:  libdrm-devel
BuildRequires:  wayland-devel
BuildRequires:  vulkan-loader-devel
BuildRequires:  qt6-qtbase-devel
BuildRequires:  qt6-qtdeclarative-devel
BuildRequires:  kf6-kconfig-devel
BuildRequires:  kf6-kcoreaddons-devel
BuildRequires:  kf6-kservice-devel
BuildRequires:  kf6-kwindowsystem-devel
Requires:       kwin
Enhances:       breeze-ng

%description
Three effects of KWin's, for Wayland sessions.

NG Launch: when a program is started, a window with the shape of what is
coming appears at once where the program's window will be, in place of the
icon that bounces by the pointer, and turns into the real window when that has
something to show. Its kinds, what moves on it and its other options are in
Breeze NG's settings, page "Program start".

NG Title Tone: the title bar of Breeze NG's decoration continues the colours
of the top of the window.

NG Edge Light: with Breeze NG's look Aurora a soft light runs round the edge of
the window in front. It is in Breeze NG's settings, page "Windows".

The effects are built for one version of KWin. After an update of KWin they
stay switched off, without harm, until this package has been built again for
it. They come with the next login.

%prep
%autosetup -n kwin-ng-%{commit}

%build
%cmake -DCMAKE_BUILD_TYPE=Release -DKDE_INSTALL_PLUGINDIR=%{ngplugins}
%cmake_build

%install
%cmake_install
test -f %{buildroot}%{ngplugins}/kwin/effects/plugins/ng_launch.so
test -f %{buildroot}%{ngplugins}/kwin/effects/plugins/ng_titletone.so
test -f %{buildroot}%{ngplugins}/kwin/effects/plugins/ng_edgelight.so
# the script that shows KWin the effects, for the KWin this package was built with
built=$(rpm -q --qf '%%{VERSION}' kwin-devel)
mkdir -p %{buildroot}%{_sysconfdir}/xdg/plasma-workspace/env
cat > %{buildroot}%{_sysconfdir}/xdg/plasma-workspace/env/kwin-ng.sh <<SCRIPT
# KWin NG (package kwin-ng): KWin finds the effects here, as long as it is the KWin they were built for ($built)
if [ "\$(kwin_wayland --version 2>/dev/null | awk '{print \$NF}')" = "$built" ]; then
    export QT_PLUGIN_PATH="%{ngplugins}\${QT_PLUGIN_PATH:+:\$QT_PLUGIN_PATH}"
fi
SCRIPT

%files
%license LICENSES/*
%doc README.md
%dir %{_libdir}/kwin-ng
%{ngplugins}
%{_sysconfdir}/xdg/plasma-workspace/env/kwin-ng.sh

%changelog
* Tue Dec 29 2026 Morzilla <3956663+Morzilla@users.noreply.github.com> - 0.1^202612291812git699a0e3-1
- NG Title Tone: the bar changes in the same frame as the top of the window, also while it is resized
- NG Title Tone: what is kept of a program goes with the look, and nothing is kept for programs that change at every start
- NG Launch: none for a program in the tray, and closing the pre-screen closes the program's window
- NG Launch: the pre-screen glides to the window's size at a program's first start
- NG Edge Light: lighter on the graphics card, no spokes round the corners, no trace left behind

* Sun Dec 20 2026 Morzilla <3956663+Morzilla@users.noreply.github.com> - 0.1^202612201720git9847a89-1
- NG Edge Light: a light round the window in front (Aurora), fading out when the window goes to the background; halo, glass or both shapes

* Fri Dec 18 2026 Morzilla <3956663+Morzilla@users.noreply.github.com> - 0.1^202612180958git5da32bf-1
- Launch: a panel over the pre-screen can be clicked; a hidden panel is no longer drawn over it

* Thu Dec 17 2026 Morzilla <3956663+Morzilla@users.noreply.github.com> - 0.1^202612171521git16f9e41-1
- NG Launch: the words of the Discreet pill can be translated; Russian

* Wed Dec 16 2026 Morzilla <3956663+Morzilla@users.noreply.github.com> - 0.1^202612161440git4459a40-1
- Title Tone: no line between the title bar and a header that faded in
- Launch: the icons follow the NeoLine Accent theme in use; the outline kind is read on any desktop

* Tue Dec 15 2026 Morzilla <3956663+Morzilla@users.noreply.github.com> - 0.1^202612151731git9008a49-1
- First package
