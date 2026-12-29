# Changelog

[中文](CHANGELOG.md)

Format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/); versioning follows
[Semantic Versioning](https://semver.org/) (`MAJOR.MINOR.PATCH`).

**The single source of the version number is `project(... VERSION x.y.z)` in `CMakeLists.txt`**:
`--version` prints it, and the packaged file names use it (see "Releasing" in the README).

## [Unreleased]

Staging area for upcoming changes (merged into the matching version when releasing).

## [0.1.1] — 2026-12-29

### Added

- **Wheel paging in page mode**: in single / double-page modes the wheel switches to the previous /
  next page; `Ctrl`+wheel still zooms anchored at the pointer, and left-drag pans. Webtoon mode
  keeps wheel scrolling and `Ctrl`+wheel column zoom.

### Fixed

- **All shortcuts stopped working after entering an archive password**: the A shortcuts no longer
  decide availability from `activeFocusItem` (focus could remain on a hidden control after the
  password dialog closed). They now use an explicit `KeyboardCapture` registered by panels; when a
  programmatic panel such as the password dialog closes, focus falls back to the viewer. Panel
  Tab / arrow navigation still uses Qt focus.

## [0.1.0] — 2026-12-26

First stable release. No runtime or behaviour changes relative to `0.1.0-beta.7`; this release
removes the pre-release suffix and adds interface screenshots to the READMEs.

### Documentation

- Added four DPI 2 screenshots to the READMEs: single page, webtoon (wide images stitched
  together), timeline hover preview, and image settings with an image open. The English README
  uses the English settings screenshot.
- The screenshots use public-domain works from Art Institute of Chicago Open Access; sources and
  attribution are listed in `assets/screenshots/CREDITS.md`.

## [0.1.0-beta.7] — 2026-12-23

Tile rendering / DirectTile huge-image streaming / pseudo-random solid RAR cache / presentation
receipt state machine.

### Added

- **Tile rendering (Settings → Image, off by default)**: page and webtoon views upload and draw in
  tiles so a single GPU texture never exceeds the limit. Images with a longest side ≥ 3840 prefer the
  **DirectTile sequential stream into a temporary row store**, falling back to a normal full decode
  when streaming is unsupported; “Reveal tiles as they arrive” (off by default) shows progressive
  output. Ordinary images are still decoded in full in RAM; tiles mainly bound GPU textures.
- **Pseudo-random reader wrapper for solid RAR (including encrypted)**: callers keep the ordinary
  indexed `dataAt(i)` interface. A background thread extracts on demand from its sequential cursor to
  `i` and writes a disk cache; the read thread only reads already-decoded cache entries, and the next
  volume is opened in the background ahead of time. Entries outside the sequence are not cached;
  nested archives are supported one level deep; skipped directories/nested archives are reported by
  a persistent scan notice.
- **New settings**: Image page — “Downsample on load” (on), “Tile rendering” (off), “Reveal tiles as
  they arrive” (off); System page — “Archive cache folder” (empty by default = `archive-cache` under
  the cache directory).
- **Webtoon mode**: an independent reading interaction (bottom-bar toggle) that switches the whole
  view to **continuous vertical scrolling** — every item is scaled to the column width (1× = full
  width, can zoom out) and stacked with **no gaps**. Wheel / drag / page keys all scroll, `PgUp/PgDn`
  scroll one screen, and the timeline jumps by item. This mode has no layout / zoom-lock /
  loop / slideshow controls; the OSD and auto-scroll speed remain available.
- **The screen stays awake while playing**: slideshow and webtoon auto-scroll both count as playing;
  while playing the app blocks dimming / blanking / the screensaver / locking and releases it as soon
  as playback stops. Native per platform: Wayland `zwp_idle_inhibit_manager_v1` (the compositor
  suppresses idle directly), X11 D-Bus ScreenSaver (falling back to XScreenSaver), Windows
  `SetThreadExecutionState`.

### Fixed

- **Page keys and progress-bar clicks did nothing during a slideshow**: restored the single-slot
  fold for playback — manual paging, timeline jumps and folder switching collapse into one final
  intent (last wins), take priority over the automatic slideshow dwell timer, and keep playback
  running; if the current screen is not ready/presented, the intent is consumed once it is. Timeline
  jumps always act on the absolute target immediately even while loading (no silent drops or
  delayed snaps while stopped). Automatic slideshow advancement still waits for the current
  screen's presentation receipt.
- **Page turns stuck after DirectTile falls back**: if a DirectTile placeholder had been handed to the
  screen and consumed a frame, the receipt gate treated the screen as needing no more frames after
  the fallback, so the QML frame loop stopped and the page stayed `presented=0`. Presentation now
  uses an explicit state machine (None / WaitingCoverage / WaitingFrame / Presented); DirectTile
  fallback, original-image upgrades and webtoon→page switches all re-enter the waiting state. Added
  a regression test with a large ICC JPEG that triggers DirectTile failure.
- **Downsample on load (Settings → Image, on by default)**: the first paint uses a downsampled
  decode (JPEG uses libjpeg's DCT 1/2, 1/4, 1/8). A 50 MP page (1500×950 window): 123 → 66 ms to
  first screen and 346 → 169 MB peak; **once prefetch is idle the current screen is upgraded to
  the original** (+125 ms). Geometry and the zoom percentage always follow the source image, so
  the upgrade does not jump; prefetch and pages flipped past stay downsampled. At fit the quality
  is practically unchanged (whole page PSNR 44.5 dB / SSIM 0.998). Cost: zooming before the
  upgrade finishes is softer; huge images are not decoded in full (visible-region slices come
  later); formats without scaled decoding (PNG / WebP) are still decoded in full.
- **Huge images are no longer decoded in full**: images whose full decode would exceed the decode
  budget (from about 268 MP on this machine; lower on machines with less RAM) are force-downsampled
  **even with the setting above turned off** (otherwise the window cannot open at all; formats
  without native scaled decoding, such as PNG, still fall back to a full decode). A 300 MP
  test image: peak memory ~2.5 GB → 260 MB (97 MB of which is the compressed data itself),
  ~0.36 s to first screen.
- **Playback started from the favorites did not inhibit idle**: the inhibition hung off a
  `playingChanged` connection that only existed on the command-line open path, so opening a `.prsave`
  (the favourites workflow) never applied it. Inhibition is now driven by the playback state outlet
  (`setPlaying` / `stopPlaying`) through an interface injected at construction — a new open path that
  forgets it no longer compiles.
- **A still mouse while playing did not hide the cursor**: the unified-canvas refactor dropped the
  `Qt.BlankCursor` branch of the interaction layer's `cursorShape` (overlays hid, the pointer stayed)
  and `hoverEnabled` with it (after hiding, moving the mouse could not wake it back). Restored, with a
  regression assertion in `ib-test-ui`.
- **The prefetch byte budget was pinned at its 128 MiB floor on Windows**:
  `cputopology::totalRamBytes()` only had a Linux implementation, so it returned 0 and the
  RAM-scaled budget (`ram/8`, clamped to [128 MiB, 1 GiB]) fell to the minimum, shrinking the
  prefetch window for large images. Added the Windows `GlobalMemoryStatusEx` path.
- **The `[ui] mem` diagnostic kept printing every second after playback stopped**: it now only logs
  when the numbers change (RSS ≥8 MB, system available ≥256 MB, or decode-image memory changed).
- **Double-page mode did not treat the pair as one canvas**: each page sat in its own half-width box,
  so zooming and panning kept each page clamped inside its own half and the two never slid together.
  They are now **stitched into a single canvas** (widths summed, height = max), and fit / zoom / pan all
  work on that canvas: at high zoom the left page slides out and the right one comes in. An empty slot
  still keeps its half.
- **Turning the page with zoom locked kept the previous page's scroll position** ([#9](https://github.com/zhangmq/photoset-reader/issues/9)):
  after reading to the bottom, the next page also opened at the bottom. "Lock zoom" used to keep
  both `zoom` **and** `pan`; the lock now only keeps the zoom level and the position follows the turn
  direction — **forward lands at the top-left, backward at the bottom-right** (same rule on both axes).
  With the lock off, fit still recomputes the zoom and the position still follows the direction.
- **The desktop entry in the install tree pointed at the packaging staging path**: the CI tarball is
  built with `cmake --install --prefix dist`, so `Exec=` became `dist/bin/photoset-reader` (a relative
  path) and the menu entry always failed after extracting into `~/.local`. The tree now ships the bare
  command plus an `install.sh` that rewrites `Exec` to the real prefix, and CI asserts it.
- **With zoom locked, resizing the window stopped "Fit width / Fit height" from re-fitting**: enlarging
  the window left the image at its old size with empty margins. "Lock zoom" means "don't recompute the
  zoom on page turns", not "ignore window resizes" — the check in `setViewport()` is now `!m_freeZoom`
  only. A zoom the user set with the wheel or the zoom steps is still preserved across resizes.

## [0.1.0-beta.6] — 2026-12-05

After `0.1.0-beta.5`: **the GPU scaling path no longer drops alpha** — images with a transparency
channel (icons, screenshots) are no longer drawn as if they were opaque.

### Fixed

- **The GPU path threw alpha away**: all four scaling shaders ended with
  `fragColor = vec4(c, 1.0)` (alpha hard-coded to 1), the source texture was uploaded as **straight**
  `RGBA8888`, and `GpuScalerItem` never declared transparency (`QQuickRhiItem::setAlphaBlending`).
  Result: PNGs with alpha looked "black-edged / dirty-edged" on the GPU path, while `Smooth (Qt)`
  (the CPU path, where Qt handles premultiplication and blending itself) looked fine — and qimgv
  showed them correctly too.
- Now: (1) the texture is uploaded as `RGBA8888_Premultiplied`; (2) all four shaders carry 4 channels
  and sum in **premultiplied space**, with `encode` (linear→sRGB) going
  "unpremultiply → transfer function → premultiply"; (3) transparency is declared per image with
  `setAlphaBlending(img.hasAlphaChannel())` — photos (no alpha) keep the opaque fast path, only
  transparent images make Qt give the scene-graph texture an alpha channel and blend with
  premultiplied alpha. Compositing stays in Qt's scene graph (we render into an offscreen texture and
  cannot reach the destination framebuffer).

## [0.1.0-beta.5] — 2026-11-28

After `0.1.0-beta.4`: symlinks inside archives are no longer treated as images; the AppImage
decodes SVG on its own.

### Fixed

- **Symlink entries inside archives were listed as images** (real case: in
  `breezy-v2.11.9.tar.gz`, `gnome/src/textures/*.png` are symlinks with a zero-sized entry), so
  they never decoded and added two bogus entries to the page count. Symlinks **inside
  containers** are now excluded from the sequence (symlinks on the file system are still followed).
- **"File exists but has no readable bytes" was treated as missing**: zero-byte files and
  zero-byte container members became `NoBytes`, which skipped the screen and left the timeline
  blank. Now "path exists / entry exists" means *placeholder* (1080-square on screen, target-sized
  in the timeline); only genuinely missing files are skipped.

### Changed

- **Static Qt now includes `qtsvg`**: the AppImage decodes SVG by itself, including SVG members
  inside archives (the system gdk-pixbuf/librsvg path cannot), and no longer depends on librsvg.
- CI: the static-Qt cache key is versioned, and a cached tarball whose sha256 no longer matches the
  release is re-downloaded instead of failing the job.

## [0.1.0-beta.4] — 2026-11-28

After `0.1.0-beta.3`: fixes the AppImage failing to start on KDE/Plasma (the QQC2 style was
dragged in by a session environment variable).

### Fixed

- **On KDE/Plasma the AppImage failed to start** (`QQmlApplicationEngine failed to load component:
  module "org.kde.desktop" is not installed`): Plasma exports
  `QT_QUICK_CONTROLS_STYLE=org.kde.desktop` to the **whole session**, and that variable takes
  precedence over `QQuickStyle::setStyle()`. The `org.kde.desktop` style only exists in the
  system Qt's QML directory (`/usr/lib/qt6/qml/org/kde/`), while the static build bundles `Basic`
  only.
- **Qt Quick Controls style is now pinned to `Basic` in both Linux artifacts** (decided by the
  user, 2026-11-28): the UI is almost entirely custom-drawn, Controls only backs
  `Popup` / `ScrollBar`, and letting the desktop pick a style makes the same package look
  different on every desktop. The code now `unsetenv`s the variable before `setStyle` (the
  environment variable wins over `setStyle`) and logs `[app] ignoring QT_QUICK_CONTROLS_STYLE=…`.
- CI now covers "start with a desktop session environment": both the dynamic build's `[cap]`
  health check and the AppImage smoke run with `QT_QUICK_CONTROLS_STYLE=org.kde.desktop` (the
  previous smoke missed it, which is why the green artifact died on the first real machine).

## [0.1.0-beta.3] — 2026-11-08

After `0.1.0-beta.2`: fixes the wrong favorites-conflict test when opening a progress file.

### Fixed

- **Opening any progress file disabled favorites** (and claimed "same source as a favorites record"),
  even when that source had never been favorited. The conflict test now compares the **source path
  recorded in the file**: only an *additional* record for the same source in the favorites folder
  disables favorites. Opening the favorites record itself, or a record of a source that was never
  favorited, keeps favorites fully available.
  (`ib-test-ui` ⑫ pins this; verified red against the old implementation.)

## [0.1.0-beta.2] — 2026-11-07

The first round of fixes after `0.1.0-beta.1`. Fixes only — no new features.

### Added

- **Opening a folder that lives in favorites resumes from the record**: when the record is *fresh*
  (its `sourceMtime` matches the folder's mtime, the path matches and the source still exists) the rows
  and the position are restored straight from it — **no scan at all**. Stale or unreadable records are
  ignored and the normal scan runs. An explicit position from the caller (`openPath(path, index)`)
  wins over auto-resume.
- The first log line now carries the **binary build time** (`built 2026-11-07 20:22:06`, taken from the
  executable's own mtime) so "I rebuilt but forgot to repackage, and you tested the old binary" cannot
  happen unnoticed again.
- **`--log-file <file>`**: logs are also appended to a file (timestamp + category + level).
  The Windows build is a GUI-subsystem binary with no console, and under Wine nothing is visible at
  all — this is how a bug report carries its logs.

### Changed

- **Installing no longer sets up any automatic file association** (progress files included): the app keeps
  the ability to appear in the file manager's “Open with” list (`MimeType=` in the `.desktop` file plus a
  bundled MIME type), but choosing a default application is entirely up to the user.
- **Dropping files works at any time**: previously drops were accepted only when no source was open; now
  they work with an image on screen too (drag-and-drop and mouse dragging are separate event chains, so
  the original worry did not hold). Drops are ignored while a panel has the keyboard, and the progress of
  the replaced source is written first.
- **One confirmation dialog for both removal paths**: the ★ “remove favorite” button and the favorites
  list's “Remove” are the same operation; only the wording differs (the list names the entry).
- **Favorites are disabled while a progress file is open** (the same-source/different-progress **escape
  hatch**): the ★ shows as *not favorited*, dimmed, clicking does nothing and the tooltip explains why; the
  model refuses to write a favorites record in that state.
- **Saving progress reloads from the new archive**: saving to favorites turns the ★ into “favorited” (no
  longer disabled); saving to an arbitrary file puts the session into the “non-favorites archive” state
  (same rules as the escape hatch).

### Fixed

- **Dropping a `.prsave` into the window decoded it as an image**: drops go through
  `UiModel::openPath()`, while the progress-file branch only existed on the command-line path — now
  `openPath()` routes progress files to `openProgress()`.
- **The favorites list's “Remove” did nothing at all**: when the confirmation dialog was moved out,
  `FullscreenView` never got the listener (the list emitted a signal nobody handled).
- **That dialog was English-only**: the strings were newly created while moving it, and the translations
  were missing.
- **The favorites list's “Remove” deleted the record without taking the lock**: deletion is a write; it
  now follows the same rules as “remove favorite” (detach ourselves → take the lock → delete) and is
  refused while another window is using the file.
- **Leaving fullscreen wiped the window manager's maximised state** (`Window.Windowed` =
  `Qt::WindowNoState`): the state from before fullscreen is remembered and restored.
- **The context-menu submenu had no keyboard navigation**: `Enter`/`→` opens and enters it, `↑↓` chooses,
  `Enter` confirms, `←` goes back.
- **`[`/`]` modified the global default interval**, so they appeared to do nothing once a source was open;
  they now share the bottom-bar ± entry point.
- **Slideshow accelerate/decelerate were asymmetric**: replaced with a symmetric 97-step gear grid
  (exact inverses).
- **GPU scaling failed on Windows**: the tap loop used `texture()` (implicit derivatives), which made
  HLSL fail with `X3511 unable to unroll loop` → pipeline creation failed → D3D device lost.
  Switched to `textureLod(..., 0.0)`.
- **Double-clicking on Windows opened a console window first**: the app target is now a GUI subsystem
  binary (`WIN32_EXECUTABLE`).

## [0.1.0-beta.1] — 2026-11-07

Second pre-release. Highlights since alpha: a working **Windows port**, reworked
**settings / progress / decode** pipelines, a **keyboard overhaul**, and a much smaller AppImage.

### Added

- **Windows build** (beta): portable folder (exe + DLL closure + icon), D3D11 by default; fixes the
  freeze where the whole app hung when opening the “Open file / Open folder” dialog (COM apartment
  initialisation order on the GUI thread).
- **Decode capability report**: Settings → Decode support lists the suffixes this machine can really
  decode together with the component behind each one (built-in Qt / `windowcodecs.dll` /
  `libgdk_pixbuf-2.0.so.0` / the external program's real path); one `[cap]` line per provider at startup.
- **Progress read-only mode**: a `.prsave` file may be written by only one window at a time (sidecar
  `QLockFile`); when another window holds it the app shows a warning-coloured “Progress read-only”
  badge in the top bar.
- **Software-rendering fallback**: without a usable GPU the app switches to `CpuScalerItem` (Qt smooth)
  and disables the other scaling algorithms in settings.
- **Two keyboard systems**: A = window-level shortcuts, focus-independent, dispatching straight into
  `UiModel` (including `F11` / `Alt+Enter` for fullscreen and `Menu` / `Shift+F10` opening the context
  menu **at the window centre**); B = standard focus navigation inside panels (Tab / ↑↓ / Enter / Esc),
  including **submenus** opening with `Enter`/`→`, navigable with `↑↓`, leaving with `←`.
- The shortcut list is now a **single source of truth** (`ShortcutCatalog`): the settings page table
  and the implementation cannot drift apart any more.

### Changed

- **Settings use a draft model**: edits apply and persist only on “OK”; “Discard” writes nothing and
  “Restore defaults” only resets the form. Default slideshow interval 300 → **1000 ms**.
- **Slideshow accelerate/decelerate use a symmetric gear grid** (97 steps, exact inverses); `[`/`]` and
  the bottom-bar ± share the same entry point (previously `[`/`]` modified the global default, so they
  appeared to do nothing once a source was open).
- **Panel classification unified**: `ModalDialog` (settings / about / confirm / password) and
  `PopupPanel` (menus / favorites) bases, all with `popupType: Popup.Item` (no more separate surfaces).
- The AppImage is built against **static Qt** (from the separate `photoset-reader-qt` repository) with a
  trimmed dependency set: 37.3 MB → **22.2 MB**.
- The Windows package **drops** the DirectX Shader Compiler (−15 MB), `qmltooling` and
  `qtuiotouchplugin`; requesting D3D12 without DXC downgrades to D3D11 with a log line.

### Fixed

- Windows: the “Open file / Open folder” dialog froze the whole application.
- Leaving fullscreen wiped the window manager's maximised state (`Window.Windowed` =
  `Qt::WindowNoState`).
- The context-menu submenu had **no keyboard navigation** (mouse only).
- Software rendering still offered unusable scaling algorithms (now disabled).
- The decode-support page displayed `N suffixes` where a component name belonged.

### Known limitations

- Under software rendering scaling is fixed to Qt's smooth path (measured 67–188 ms per screen for
  CPU Bicubic/Lanczos, i.e. 5–15 fps while dragging).
- HEIC/HEIF still requires an HEVC decoder, which is not shipped; D3D12 requires an external DXC.

## [0.1.0-alpha.1] — 2026-11-04

First alpha (pre-release). Two forms: **AppImage** (self-contained) and a **system-deps tar package**
(shipped with `install.sh`).

### Added

- **Encrypted archives**: passwords for ZIP (ZipCrypto / AES-256) and RAR; one default password per
  source, per-container exceptions, the password is kept with the source and applied automatically when
  a progress file is opened.
- **Timeline hover preview**: hovering the progress bar shows thumbnails of neighbouring pages (current
  page centred, pinned to the edge near the ends, brand-coloured focus frame); clicking a thumbnail
  jumps there. 600 ms throttle on page changes; can be turned off in settings.
- **Friendlier progress files**: `.prsave` is registered as `application/x-photoset-progress`, so
  double-clicking it in a file manager restores the session; it opens **at the saved position right
  away** (position and layout are applied before the sequence is attached).
- **Log level**: Settings → System → Log level (`debug/info/warning/error/off`, default `warning`);
  `--log-level` overrides it for a single run.
- **CLI**: `--fullscreen` (start full screen).

### Changed

- **CLI narrowed down**: `photoset-reader [<path>] [--fullscreen] [--log-level <level>]` — the path is
  positional (no more `-d` / `--index`), and the shipped binary contains **no test or acceptance
  switches** (screenshot, probe, bench, development timers and the related environment variables are all
  gone).
- **Slideshow interval 0–60000 ms** (`0` = no minimum delay), presets 100 ms / 0.5–5 s, and `[` / `]`
  step by magnitude (10 / 50 / 500 / 1000 ms).
- **Desktop integration**: the `.desktop` `Exec=` uses an absolute path (launchers do not inherit the
  shell PATH); installation rebuilds the MIME database and makes `.prsave` open with this application.
- Defaults are now explicit: follow-system theme, follow-system language, fit-screen, single page, no
  loop, `lanczos3`, prefetch window 8, recursion depth 5, nested-archive limit 512 MB, preview strip on,
  log level warning.
- **Distribution compliance**: every package ships the full `GPL-3.0` / `LGPL-3.0` texts — Qt inside the
  AppImage is **statically linked**, and `THIRD-PARTY.md` now walks through LGPL §4(a)–(e) (notice,
  license texts, relinking path); the project itself remains **MIT**.

### Fixed

- Quitting while background decoding was running could race library static destruction: in-flight work
  is now drained before exit (bounded to 300 ms).
- Thumbnail batch decoding was serialized by one global lock (1–2 s for the first archive images) — the
  lock now covers only the genuinely shared part.
- Bad bytes read concurrently from an archive made Qt's RAW plugin segfault — bytes are magic-checked
  before being handed to Qt.
- Opening a progress file showed `1/total` before jumping to the target — it now starts at the saved
  position.
- With the pointer resting on the chrome during playback, the cursor and overlays are no longer
  auto-hidden.
