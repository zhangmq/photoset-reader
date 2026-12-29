# photoset-reader

[中文](README.md)

Just another image viewer, focused on fast browsing of **manga** or **very large image sets**.
Scaling runs through a hand-written GPU pipeline (`QQuickRhiItem` + custom shaders) and falls back
to software rendering automatically when no usable GPU is available.

## Screenshots

| Single page | Webtoon (wide images stitched together) |
|---|---|
| [![Single page](assets/screenshots/single.webp)](assets/screenshots/single.webp) | [![Webtoon](assets/screenshots/webtoon.webp)](assets/screenshots/webtoon.webp) |
| Timeline hover preview | Image settings with an image open |
| [![Timeline hover preview](assets/screenshots/timeline-preview.webp)](assets/screenshots/timeline-preview.webp) | [![Image settings](assets/screenshots/image-settings-en.webp)](assets/screenshots/image-settings-en.webp) |

Screenshots use public-domain artworks from Art Institute of Chicago Open Access; sources and
credits are listed in [assets/screenshots/CREDITS.md](assets/screenshots/CREDITS.md).

## Features

- **Progress saving**: built-in favorites, or a `.prsave` progress file (it appears in your file
  manager's “Open with” list; open it with this app to jump straight back — installing does not
  make it the default). A progress file can be opened for **writing by one window at a
  time** (`QLockFile`); if another window holds it, the app goes **progress read-only** and says so in
  the top bar.
- **Timeline hover preview**: hovering the progress bar shows thumbnails of the neighbouring pages;
  click one to jump there (can be turned off in settings).
- **Wheel paging**: in page mode (single / double page), the wheel switches to the previous / next
  page; `Ctrl`+wheel still zooms anchored at the pointer, and left-drag pans. Webtoon mode keeps
  wheel scrolling and `Ctrl`+wheel column zoom.
- **Slideshow**: frame-driven, interval 0–60000 ms (`0` = no minimum delay; the real rate is limited by
  decoding and the screen refresh rate). Presets 100 ms / 0.5 / 1 / 2 / 3 / 4 / 5 s; `[` `]` and the
  bottom-bar ± buttons share one **gear grid** (97 steps, accelerate/decelerate are exact inverses).
- **Webtoon mode**: bottom-bar toggle that switches the whole view to **continuous vertical
  scrolling** — every item is scaled to the column width (1× = full width, can zoom out) and stacked
  with no gaps; wheel / drag / page keys all scroll, `Space` starts a constant-speed auto-scroll
  (`[` `]` change the speed), `PgUp`/`PgDn` scroll one screen, and the timeline jumps by item;
  `I` still toggles the OSD. No layout / zoom-lock / loop / slideshow controls in this mode.
  Position = item + pixel offset inside it (`.prsave` stores `mode` / `offset`).
- **The screen stays awake while playing**: slideshow and webtoon auto-scroll both count as playing;
  while playing the app blocks dimming / blanking / the screensaver / locking (Wayland:
  `zwp_idle_inhibit_manager_v1`; X11: D-Bus ScreenSaver or XScreenSaver; Windows:
  `SetThreadExecutionState`) and releases it as soon as playback stops. A still mouse for 2.5 s
  hides the cursor and the overlays (not while the pointer is over the top/bottom bars or the
  preview strip).
- **Manual navigation while playing**: during a slideshow, page keys, timeline clicks and folder
  switching enter a **single-slot fold** — only the last intent is kept, it takes priority over the
  automatic slideshow dwell timer, and playback keeps running; if the current screen is not ready
  yet, the intent is consumed once it is displayed/presented. Timeline jumps always act on the
  absolute target immediately, even while a screen is loading.
- **Scaling algorithms**: Nearest, Smooth (Qt), Bicubic, Lanczos 2, Lanczos 3 (GPU shaders).
  Under software rendering the app always uses Smooth (Qt) and disables the other choices.
- **Downsample on load** (Settings → Image, on by default): the first paint decodes only as large
  as the screen needs (JPEG uses DCT 1/2–1/8), which makes loading faster and prefetching lighter;
  when not playing and prefetch is idle the current screen is upgraded to the original (geometry and the zoom
  percentage always follow the source image). Images whose full decode would not fit are
  force-downsampled even with the setting off (formats without scaled decoding stay full).
- **Tile rendering** (Settings → Image, off by default): page and webtoon views upload/draw in tiles
  (at most 1024 source pixels per tile), avoiding oversized GPU textures. Images with a longest side
  ≥ 3840 prefer the DirectTile sequential stream into a temporary row store and fall back to a normal
  full decode on failure; “Reveal tiles as they arrive” shows completed tiles progressively. Ordinary
  images are still decoded in full in RAM.
- **Decode capability report**: Settings → Decode support lists the suffixes this machine can really
  decode and the component behind each one (built-in Qt / `windowscodecs.dll` / `libgdk_pixbuf-2.0.so.0`
  / the external program's path).
- **Image formats**: JPEG, PNG, GIF, BMP, WebP, TIFF, ICO, TGA, SVG, AVIF, JXL, QOI, PNM, plus whatever
  WIC provides on Windows (RAW and other codecs, depending on what is installed). SVG is handled by QtSvg (bundled
  in the AppImage; the dynamically linked build uses the system `qt6-svg`); the gdk-pixbuf librsvg
  loader is an extra fallback when available.
- **Archive formats**: ZIP/CBZ, RAR/CBR, 7Z/CB7, TAR/CBT. Solid RAR archives (including encrypted
  ones) are extracted sequentially by a background thread on demand and cached on disk (the read
  thread only reads that cache; the next volume is opened in the background ahead of time); the
  default cache is `~/.cache/photoset-reader/archive-cache` and can be changed in Settings → System.
  Solid 7z is still unsupported. Nested archives are supported one level deep. ZIP (ZipCrypto /
  AES-256) and RAR passwords are supported.
- **Settings**: edits go through a **draft** — only “OK” applies them and writes the file, “Discard”
  writes nothing, and “Restore defaults” only resets the form.
- **Log level**: Settings → System → Log level (default `warning`), or `--log-level` for one run.

## Platforms

| Platform | Status |
|---|---|
| **Linux** (X11 / Wayland) | primary; AppImage (self-contained) and an install tree |
| **Windows** (10 1809+) | supported: portable folder (exe + DLL closure), D3D11 rendering by default |

## Build

Linux requires CMake ≥ 3.21, C++20, **Qt 6.9+** (with Concurrent), libarchive, libexif, liblzma, zlib
and libunrar. `libheif` is **optional** (loaded at runtime; it only affects EXIF/ICC for HEIC/AVIF).
`libjpeg-turbo` and `libpng` are **optional** (DirectTile sequential streaming; loaded at runtime
with dlopen; missing libraries only disable streaming while Qt full decoding keeps working).

```bash
./scripts/install-deps.sh --build        # Arch / Debian·Ubuntu / Fedora / openSUSE

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
./build/photoset-reader <folder|archive|image>   # positional; launchers/file managers use this
```

Windows (local build script; dependency layout and known pitfalls live in `docs/windows/`):

```powershell
powershell -ExecutionPolicy Bypass -File scripts\ci-windows.ps1 -Step all -DepsRoot C:\psr-deps -BuildDir C:\psr-build
```

Command line (same on both platforms):

```
photoset-reader [<path>] [--fullscreen] [--log-level <level>] [--log-file <file>]
```

| Usage | Meaning |
|---|---|
| `<path>` | Open a folder / archive / image / `.prsave` progress file; omit for an empty window (drops accepted) |
| `--fullscreen` | Start in fullscreen |
| `--log-level debug\|info\|warning\|error\|off` | Log level for this run (overrides the setting, not persisted) |
| `--log-file <file>` | Also append logs to this file (for bug reports; works without a console on Windows) |
| `-h` / `-v` | Help / version |

The shipped binary contains **no test/acceptance switches** (screenshot, probes and dev timers were removed).

## Shortcuts

Two independent systems, both driven by the same list the settings page shows:

**A. Browsing / playback** — window-level shortcuts, active whenever the window is active
(no focus required):

| Key | Action |
|---|---|
| `←` `→` / `PageUp` `PageDown` | Previous / next page |
| `↑` `↓` | Previous / next folder |
| `Space` | Play / pause slideshow |
| `I` | Show / hide the info row |
| `+` `=` / `-` | Zoom in / out |
| `[` `]` | Slideshow interval −/+ |
| `F11` / `Alt+Enter` | Toggle fullscreen (Windows has no system-wide fullscreen shortcut, so the app provides one) |
| `Esc` | Leave fullscreen |
| `Menu` / `Shift+F10` | Open the context menu (**window centre**, unrelated to the mouse position) |

**In webtoon mode the same keys mean something else** (page-mode actions never leak through):

| Key | Action |
|---|---|
| `↑` `↓` | Scroll up / down a quarter screen (**not** previous/next folder) |
| `PageUp` `PageDown` | Scroll up / down one screen |
| `←` `→` | Previous / next item (**not** previous/next page) |
| `Ctrl`+`↑` `↓` | Previous / next folder |
| `Space` | Start / stop auto-scroll |
| `[` `]` | Auto-scroll speed −/+ (×1.25 steps, 10–2000 px/s) |
| `+` `=` / `-` | Column zoom in / out |
| `I` | Show / hide the info row (same as page mode) |

**B. Panels** — context menu, settings, about, confirm, password and the favorites list use **standard
focus navigation**: `Tab`/`Shift+Tab` to move, `↑`/`↓` to choose, `Enter` to confirm, `Esc` to close;
submenus open with `Enter`/`→`.

## Install

**Prebuilt packages**: every [Release](https://github.com/zhangmq/photoset-reader/releases) carries the
three artefacts below; `<version>` in the file name is that release's tag (without the leading `v`).
Version numbers and sizes are deliberately **not** written here — CI produces them at release time, so
the README never needs an edit per release.

| Form | File | How |
|---|---|---|
| **AppImage** (Linux, self-contained) | `photoset-reader-<version>-x86_64.AppImage` | `chmod +x`, then run it; needs FUSE (otherwise `--appimage-extract-and-run`) |
| **Install tree** (Linux, needs Qt 6 + third-party libs) | `photoset-reader-<version>-linux-x86_64-install-tree.tar.gz` | unpack into a temporary directory and run its `./install.sh` (installs to `~/.local` by default; `--prefix` changes that); the script checks dependencies and rewrites the desktop entry |
| **Windows portable** | `photoset-reader-<version>-windows-x64.zip` | unpack and run `photoset-reader.exe` (DLLs included) |

`<version>` is the release tag without the leading `v`; the file names are produced by CI at release
time, so they are not hard-coded here.

The Windows package deliberately **omits** the DirectX Shader Compiler (`dxcompiler.dll` / `dxil.dll`):
only the D3D12 backend needs it, and the default D3D11 path uses the OS-provided
`d3dcompiler_47.dll`. If `QSG_RHI_BACKEND=d3d12` is requested while `dxcompiler.dll` is missing, the
app downgrades to D3D11 and logs it.

**Installing never changes your default applications**: images, folders, archives and `.prsave`
progress files all keep their current default handlers. The app only shows up in the file manager's
“Open with” list (`MimeType` in the `.desktop` file); making it the default is up to you.

From source (for development):

```bash
git clone https://github.com/zhangmq/photoset-reader.git
cd photoset-reader
./scripts/install.sh                      # installs into ~/.local (no root), sets up desktop integration
./scripts/install.sh --prefix /usr/local  # system-wide (needs sudo)
```

## Documentation

The user guide lives in the **wiki**: <https://github.com/zhangmq/photoset-reader/wiki>
(Chinese; each page has an English counterpart, e.g. [Shortcuts](https://github.com/zhangmq/photoset-reader/wiki/Shortcuts)).

## Release

1. bump `project(photoset-reader VERSION x.y.z)` and `PHOTOSET_VERSION_SUFFIX` in `CMakeLists.txt`
   (the only places a version lives). When reusing a build directory locally, override it explicitly:
   `cmake -S . -B build -DPHOTOSET_VERSION_SUFFIX=-<suffix>` (it is a `CACHE` variable, so changing the
   default does not update an existing cache);
2. add an entry to [CHANGELOG.md](CHANGELOG.md) / [CHANGELOG.en.md](CHANGELOG.en.md);
3. `ctest`, `./scripts/update-translations.sh --check`, `./scripts/render-icons.sh --check`;
4. merge into `main`, then tag and push: `git tag v<version> && git push origin v<version>` — **CI attaches
   the assets to the release** (the `release` job in both workflows), so nothing is downloaded/uploaded
   from your machine;
5. add the notes (a few KB of text): `gh release edit v<version> --title … --notes-file <notes>`.
   The CI placeholder is created as a prerelease; for a stable release also pass
   `--prerelease=false --latest`.

`main` is protected: further changes go through pull requests.

## Known limitations

- EXIF / color space in the info panel: available for JPEG, PNG, WebP, TIFF and AVIF; not yet for CR3,
  JP2 or JXL (images still display fine).
- HEIC/HEIF is not supported: its pixels need an HEVC decoder, and HEVC is patent-encumbered, so no
  decoder is shipped with the app.
- Images without an ICC profile show `sRGB (no profile)` in the color space row.
- Under **software rendering** (no usable GPU, or forced via `QT_QUICK_BACKEND=software`) scaling is
  fixed to Qt's smooth path: on the CPU, Bicubic/Lanczos measured 67–188 ms per screen single-threaded
  (5–15 fps while dragging), so they are not enabled there.
- On Windows the D3D12 backend needs the DirectX Shader Compiler, which is not shipped ⇒ D3D11 is the default.

## License

Released under the **MIT** license, see [LICENSE](LICENSE).

Third-party components and their licenses: [THIRD-PARTY.en.md](THIRD-PARTY.en.md).
Full GPL-3.0 / LGPL-3.0 texts: [LICENSES/](LICENSES/).
