# KWin NG

Three effects for KWin (Plasma 6, Wayland), part of the [NG desktop](https://github.com/Morzilla/breeze-ng):

- **NG Launch** — when a program starts, a *pre-screen* opens at once where the program's window was the last
  time, with the same size and the look of its window. It is a real window of the compositor: it can be moved,
  resized or closed while the program loads, and the program's window takes its place when it has drawn its
  content. It replaces the icon that bounces beside the pointer.
- **NG Title Tone** — the title bar continues the top of the window: programs that paint their own colours
  (Slack, VS Code, Elisa, a video player) no longer sit under a title bar of another colour.
- **NG Edge Light** — with Breeze NG's look Aurora a soft light runs round the edge of the window in front, and fades
  out when the window goes to the background.

All are C++ plugins of KWin. **They are tied to the exact KWin version they were built for** and must be built
again after every update of KWin.

## What each one needs

| Effect | Works with | Notes |
|---|---|---|
| NG Launch | any window decoration | with Breeze NG Aurora the pre-screen has the glass and the lights of the windows |
| NG Edge Light | the Breeze NG window decoration, look Aurora | its switch and its colours are in Breeze NG's settings, page "Windows" |
| NG Title Tone | the Breeze NG window decoration | the effect hands the colours to the decoration, which draws them; other decorations ignore them |

## Install

The easiest way is the installer of the NG desktop, which builds this for the KWin you have, puts it in your home
folder and takes it out of the way when KWin changes version:

```sh
git clone https://github.com/Morzilla/breeze-ng
breeze-ng/ng/install-desktop.sh --only kwin
```

By hand:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build
sudo cmake --install build
```

The development files of KWin, KDecoration, epoxy, Qt 6 and KDE Frameworks 6 are needed (Fedora: `kwin-devel
kdecoration-devel libepoxy-devel libdrm-devel wayland-devel vulkan-loader-devel qt6-qtdeclarative-devel
kf6-kconfig-devel kf6-kcoreaddons-devel kf6-kservice-devel kf6-kwindowsystem-devel`).

Log out and in, then switch them on or off in *System Settings › Window Management › Desktop Effects*, or in the
settings of Breeze NG (*Desktop*).

## Settings

NG Launch reads `~/.config/breezengrc`, group `Launch` (the page *Program start* of Breeze NG's settings writes
it):

| Key | Values | Default | |
|---|---|---|---|
| `Feedback` | `prescreen`, `bounce`, `none` | `prescreen` | the pre-screen, KWin's bouncing icon, or nothing |
| `Kind` | `skeleton`, `splash`, `outline`, `tile`, `grow`, `discreet` | `skeleton` | what the pre-screen is, see below |
| `Style` | `shimmer`, `pulse`, `build`, `line`, `wave`, `aurora`, `still` | `shimmer` | what moves on it while the program loads |
| `Shimmer` | bool | `true` | the older switch, read when there is no `Style`: `false` is `still` |
| `Delay` | ms | `150` | a program quicker than this gets no pre-screen |
| `Dissolve` | `instant`, `quick`, `soft` | `quick` | how the pre-screen gives way to the window |
| `RememberPlaces` | bool | `true` | the pre-screen comes where the window last was |
| `WaitForContent` | bool | `true` | the window is held back until it has drawn something |
| `Exclude` | list of desktop file names | empty | programs without a pre-screen |

The kinds:

- `skeleton` — a window with the shapes of the program's content.
- `splash` — the same window, with the program's icon and name in the middle and three dots that light up in turn.
- `outline` — a nearly empty sheet without a title bar: a line round it, the icon and the name.
- `tile` — a small card where the window is going to be; the window comes at its own place and size.
- `grow` — as `splash`, growing out of the point where the program was started.
- `discreet` — no window: a small pill at the top of the screen says what is opening, and the program's window
  comes by itself, as without NG Launch.

The styles `shimmer`, `pulse`, `build` and `wave` move the shapes of the skeleton; `line`, `aurora` and `still`
apply to the other kinds too.

What it learns about each program (place, size, whether its window is opaque, how long it takes) is kept in
`~/.config/ng-launch/places.conf`.

NG Title Tone has one switch, `TitleTone` in group `Common` of the same file. So that a program's window has the
right title bar from its first frame, the last tone of each program is kept in `~/.cache/ng-titletone/` and used
again at its next start; it is thrown away after thirty days, when the program is updated and, for all the programs,
when the look changes (colours, accent, style, Breeze NG's settings). The folder can be deleted at any time.

Nothing is kept for programs whose top is another at every start: Elisa, and any program whose kept tone was wrong
twice in a row. `TitleToneFresh`, in the same group, is the list of those never kept, by the names of their desktop
files (as it is: `org.kde.elisa`):

```sh
kwriteconfig6 --file breezengrc --group Common --key TitleToneFresh org.kde.elisa,com.spotify.Client
```

## When something is wrong

A file `debug` in the folder `ng-launch` (or `ng-titletone`) of your runtime folder makes the effect tell what it
does in the journal:

```sh
mkdir -p "$XDG_RUNTIME_DIR/ng-launch" && touch "$XDG_RUNTIME_DIR/ng-launch/debug"
journalctl --user -f | grep ng_
```

Remove the file to stop. Please open an issue with those lines. (Starting KWin with `NG_LAUNCH_DEBUG=1` or
`NG_TITLETONE_DEBUG=1` in its environment does the same.)

Two more aids of NG Launch, for looking at what was on the screen: a folder `looks` beside `debug` (and `debug`
there too) keeps a picture of each starting window every time it is looked at, a folder `film` keeps the top of
the pre-screen's place frame by frame for four seconds. They are pictures of your windows: look at them before
you attach any. The runtime folder is yours alone and is emptied when you log out.

## Licence

GPL-2.0-or-later; `common/auroralights.h` is LGPL-2.0-or-later.

## Translations

The only words are those of the *Discreet* pill, "Opening …". English and Italian are in the code; another language is a copy of
`po/ru.po` with its own name (`po/de.po`), which is put in the plugin when it is built.
