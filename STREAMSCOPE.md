# Streamscope

AGS's private Gamescope runtime comes from this fork. The feature branches
below each start at Valve's Gamescope 3.17.0 (e6674a98118ca7b098b98a3874b8f195ae1bf750).

| Branch | Change |
| --- | --- |
| `ags/capture-timestamps` | Carry monotonic capture timestamps and optional timing diagnostics through PipeWire |
| `ags/capture-on-ready` | Export ready frames on the capture cadence and track cursor, overlay and focus damage |
| `ags/hdr10-p010` | Export HDR10 as P010 and report whether the game layer is HDR |
| `ags/output-mode` | Apply live output modes in the headless compositor |
| `ags/screenshot-lut` | Use configured SDR brightness and preserve the SDR gamut in the HDR screenshot LUT |
| `ags/pipewire-startup` | Guard PipeWire allocations before backend startup |
| `ags/capture-gap` | Copy a single opaque 8-bit game surface into the SDR capture instead of running the blit (same codes, less GPU time); starts at `ags/main`; `AGS_CAPTURE_DIRECT_COPY=0` restores the blit |
| `fix/centered-fullscreen-child` | WSI: a game's child window at its own mode inside a root-sized fullscreen toplevel flips (HDR, centred) as the toplevel's direct child when nothing else is mapped there; the cursor follows a committed buffer smaller than the window, like the picture; starts at `fix/offscreen-toplevel` |
| `ags/cross-gpu` | Wayland backend on a host compositor that renders on another GPU: copy engine, explicit sync, per-second log (see Cross-GPU presentation); starts at `ags/main`, includes the `ags/prime-present` prototype |
| `ags/wine-wayland` | Native Wayland clients, chiefly Wine's Wayland driver (see Native Wayland clients); starts at `ags/cross-gpu` |
| `ags/game-identity` | Name the window and process after the game AGS runs (see Game identity); starts at `ags/main` |
| `ags/launcher-highlight` | Draw the launcher selection on the display and in PipeWire capture. Starts at `48399902` |

The integration branch is `ags/main`. Its source integration commit
`0852177a9af81a45545ae0c25f629ede2ee9ee79` has the same tree as Valve 3.17.0 with the former AGS patch applied.

## Launcher highlight

MyGS sets `AGS_STREAMSCOPE_HIGHLIGHT_SOCKET` (local play and streams) to a Unix
stream socket path. The existing parent directory must belong to the user and
have mode 0700. Streamscope refuses symlinks and listens with mode 0600. A new
client replaces the previous one. Children do not inherit the variable. Send one JSON object per line, up to 64 KiB
and 32 valid boxes. Bad boxes are skipped. A malformed line clears the outline.

```json
{"version":1,"window":{"title":"Launcher","width":800,"height":450,"client":{"x":3,"y":30,"width":794,"height":417}},"boxes":[{"kind":"target","x":78,"y":158,"width":304,"height":58}]}
```

Coordinates start at the outer window's top left. Focus changes repaint the
latest complete state. Prefer exact outer and client sizes, then a client with
a menu above it, then the closest aspect ratio within 0.5%. Subtract the
source origin before scaling. The helper resends on foreground changes.
Until that update arrives, another window with matching geometry can briefly
show the old selection. The protocol has no shared window identity. Disconnect
or an empty list clears it. The title is informational.

The display and PipeWire paint the outline after X11 decorations and before
system overlays. Both use the base transform before popups or overlays replace
it. This includes 1:1 follow and the 0225 picture shape. When Wine draws a
1920x1080 buffer on a 2560x1080 surface, local content follow uses the drawn
shape. A visible native surface tree uses the toplevel dimensions instead.
Use an all-layers screenshot to include the outline.

The build uses yyjson for strict parsing. Streamscope rasterizes a cropped
outline into a cached linear Vulkan texture. Whole-pixel moves of an unclipped
single box reuse it. Other changes can rewrite an idle texture that fits
once GPU and scanout references have gone. Empty selections add no layer. See
`tests/test_ags_highlight.cpp` for socket, focus, mapping and pixel tests.

## Game identity

AGS sets these so a nested game looks like itself on the desktop. Unset (or invalid)
means the Streamscope defaults, exactly as before.

| Variable | Effect |
| --- | --- |
| `AGS_STREAMSCOPE_APP_ID` | Wayland xdg_toplevel app_id on the Wayland backend (also re-set after an unmap); the SDL backend keeps its default. 1 to 255 bytes of `[A-Za-z0-9._-]`; anything else is ignored with one log line and `streamscope` is used |
| `AGS_STREAMSCOPE_TITLE` | Window title when the focused game has no title of its own (also the initial title and the SDL app name). Cut to 256 bytes on a UTF-8 boundary; empty means `Streamscope` |
| `AGS_STREAMSCOPE_NAME` | Main thread name, which `ps`, `top` and system monitors show. Cut to 15 bytes on a UTF-8 boundary; empty means `streamscope`. Other threads keep their names |
| `AGS_STREAMSCOPE_ICON_THEME` | An icon theme folder (AGS passes `~/.local/share/icons`). The focused game window's own icon (the largest `_NET_WM_ICON` image) is saved as `hicolor/<size>x<size>/apps/<app_id>.png`, replacing the one before, and `hicolor` is touched so the shell reloads the themed icon the desktop entry names. For shells that ignore `xdg_toplevel_icon` (GNOME) and cache an icon given by path. AGS removes the file when the game ends |
| `AGS_ONE_MODE` | Set: the game's Xwayland does not force XRandR emulation, so it offers only the session's game size (`-w`/`-h`) and a mode the game saved on another device is not valid. AGS sets it for local play, with Wine's fullscreen hack off, so a game renders at the screen's size and the picture and pointer map 1:1. Unset keeps upstream behaviour (streams keep the emulated modes for Follow the game) |
| (vblank) | Streamscope keeps its own clock for `-r` (nested refresh) only when that rate differs from the host's real refresh by more than 1 Hz; otherwise it follows the host's vblank. Two free-running clocks a few mHz apart (60.000 against 60.001) drift through each other, and while the phase is bad a FIFO game locks to half rate for tens of seconds. Logged once as `AGS rate:` |

## Follow the game window

`AGS_STREAMSCOPE_FOLLOW_WINDOW=1` (Wayland backend; AGS sets it for local play) makes the host
window follow the focused X window of the game, for every game with no per-store rule. Unset
or any other value keeps the behaviour exactly as before.

- A focused window smaller than the X screen (`-w`/`-h`) by more than 1/32 on either axis,
  and not asking for fullscreen (`_NET_WM_STATE_FULLSCREEN`), is not a full-screen game
  window: the host window becomes a normal window of that window's size in physical pixels
  (rounded up to the next size whose logical size at the host's fractional scale is whole, so
  the host maps it pixel for pixel), and every window is drawn at scale 1, centred, with no
  upscale. A game's launcher or loading window keeps its own small size and stays sharp.
- A window that covers the screen, or asks for fullscreen, makes the host window fullscreen
  at once, scaled as before.
- Windowed and resized states must hold for 300 ms before they apply, so a launcher that
  closes just before the game opens does not flash. No focused window, or one under 64 pixels
  on a side (Wine's hidden helpers), keeps the current state. Nothing changes until the first
  window is seen, so the start state (`-f` or not) holds until then.
- While windowed the host's suggested size for a floating window is ignored. Maximized and
  tiled states keep the size the host gives them, with the game window drawn 1:1, centred. The pointer maps 1:1 through the same focused-window transform as
  before. The output images and cross-GPU rings are remade for the new size as on any resize,
  and a cross-GPU frame is still copied when the window is exactly the output size, else
  composited.
- The `fullscreen` ConVar (`gamescopectl fullscreen 0|1`) is ignored with one log line; the
  window size decides. Super+F is overridden on the next frame.
- The window title and icon still follow the focused window, as before.

## Full screen output

- Nested on Wayland, full screen asks for one output instead of letting the compositor take
  the focused one: the first `-O`/`--prefer-output` name that is connected, else the first
  output of the desktop's order (`kde_output_order_v1`, KDE's primary), else the
  compositor's choice (GNOME has no such protocol). One `xdg_backend` line names the output.
  `ags_fullscreen_output::pick` is unit tested (`tests/test_ags_fullscreen_output.cpp`).

## Cross-GPU presentation

The Wayland backend binds linux-dmabuf version 4 and compares the default feedback's
main device with its own Vulkan device (primary or render node). When they differ, the
host compositor only ever gets images from rings of three linear images in host memory,
exported as dma-bufs with the LINEAR modifier: one in the output format (10-bit when the
host's main device takes a 10-bit format LINEAR) for composites, and one in the opaque 8-bit
format it takes LINEAR (XRGB8888, else XBGR8888) for copies. When both formats are the same,
or the main device takes no opaque 8-bit format LINEAR, there is one ring (and with no such
format nothing is copied). Both are made with the output images, remade on resize, and
each image is imported into the host compositor once. Game and other client buffers never reach
it, and the formats offered to games are not limited to what it imports. The decision is
made before the Vulkan queues are created. Same GPU, or no version 4: planes as before,
unchanged.

Each frame takes one of two paths:

- **Copy**: one opaque layer that fills the output 1:1 in the copy ring's format
  (B8G8R8A8 or R8G8B8A8, UNORM or sRGB views alike), SDR content (LINEAR, that is an 8-bit
  buffer read through its sRGB view, SRGB or passthrough) on an SDR output with no colour
  matrix, and nothing Streamscope would composite on one GPU either (no overlay, cursor layer,
  upscaler, blur, fade, colour slider, ReShade, rotation). For such a layer the composite
  decodes sRGB, applies the Gamma 2.2 shaper and 3D LUTs (identity unless looks, night mode,
  SDR gain or a colour override are set, which the same-GPU plane path ignores too) and
  encodes sRGB again, so it writes the game's own codes. Copies start after three eligible
  frames in a row, so a frame that alternates (a cursor every other frame) does not switch
  the buffer format the host gets on every frame; leaving is immediate. The game's buffer is copied as
  is into a ring image with `vkCmdCopyImage` on a transfer-only queue family (the copy
  engine; video and optical flow families that also list transfer do not count) when the
  device has one, else on the composite queue. The pixels are the
  game's own, as in its own window.
- **Composite**: everything else. Streamscope composites into device memory, then one
  copy on the same copy queue puts it into a ring image. Optionally the shaders write
  linear host images directly instead; those are Streamscope's own three output images,
  presented with no release tracking and no explicit sync (for measurement only).

The present never waits for the GPU. With `wp_linux_drm_syncobj_manager_v1` the commit
goes out at once with an acquire point (the copy's sync_file in a DRM timeline syncobj,
on the Vulkan device's render node or, without timeline support there, the host's) and a
release point on a timeline per ring image. Without it a waiter thread watches the copy's
timeline and wakes the main loop, which commits. Either way at most one frame is in
flight, a ring image (not a `COMPOSITE=linear` output image) is reused only after the host released it (its release point, or
`wl_buffer.release`) and our copy into it finished, and when all three are busy the frame
is shown at the next vblank instead (counted as dropped). Draw time for frame pacing runs
until the image is complete, as before, and the vblank clock still comes from
`wp_presentation` feedback on the toplevel.

Once a second a `xdg_backend` line reports the path (copy, composite or mixed and the last
reason to composite), frames, dropped frames, waits at the start of a present for the
previous frame, the mean and maximum GPU time of the present work (composite and copy,
from timestamps; `n/a` without them) and the mean and maximum CPU time of the present
call, the sync method and the copy queue. If a sync_file export ever fails, the present
waits for the GPU and signals the acquire point itself from then on (logged once).

| Variable | Effect |
| --- | --- |
| `AGS_STREAMSCOPE_CROSS_GPU` | `1` forces the cross-GPU mode, `0` forces the same-GPU mode; anything else detects |
| `AGS_STREAMSCOPE_CROSS_GPU_COPY` | `0` composites every frame; default copies where it is lossless |
| `AGS_STREAMSCOPE_CROSS_GPU_QUEUE` | `general` copies on the composite queue; default `transfer` uses a transfer-only family when there is one |
| `AGS_STREAMSCOPE_CROSS_GPU_COMPOSITE` | `linear` has the shaders write linear host images, presented without a copy (the prototype; falls back when the device cannot); default `device` composites in device memory and copies |
| `AGS_STREAMSCOPE_CROSS_GPU_SYNC` | `thread` never uses explicit sync; `block` waits for the GPU in the present call (the prototype); default `auto` uses linux-drm-syncobj when the host offers it (not with `COMPOSITE=linear`), else `thread` |
| `AGS_STREAMSCOPE_CROSS_GPU_STATS` | `0` turns the once-a-second line off |
| `AGS_STREAMSCOPE_CROSS_GPU_SHARED_RING` | `0` gives copies their own XRGB8888 ring again. Default: when the output format and the copy format are both 32 bpp, copies use the composite ring (3 images instead of 6, about 100 MB less at 4K): each image has a second wl_buffer in the copy format over the same dmabuf, and the copy is a bit-exact `vkCmdCopyImage` into it. Logged as `(shared ring)` on the `Cross-GPU rings:` line |

## Native Wayland clients

Wine's Wayland driver (Proton-Wineland, GE-Proton, proton-cachyos with
`PROTON_ENABLE_WAYLAND=1`) needs `wl_subcompositor` and `wp_viewporter`, and draws a game's
GL or Vulkan frames into a subsurface of its `xdg_toplevel`. Streamscope offers both globals.
Xwayland sees neither (`wp_viewporter` would turn on its resolution-change emulation), so
X11 games are unchanged. A Wayland client only reaches Streamscope when the game's
environment has `WAYLAND_DISPLAY` set to Streamscope's socket: `--expose-wayland` (which also
sets `XDG_SESSION_TYPE=wayland`), `AGS_STREAMSCOPE_WAYLAND_GAMES=1` (sets only
`WAYLAND_DISPLAY`, in Streamscope's own environment, so every process it starts inherits it and
GTK or SDL3 children pick Wayland; set it only for Wine-Wayland launches; `XDG_SESSION_TYPE`
stays `x11` and nothing else changes; any other value is ignored), or `GAMESCOPE_WAYLAND_DISPLAY` copied into
the game's environment.

- A toplevel's content is the subsurface with a live gamescope swapchain (the game's Vulkan
  frames), and of two such the newer swapchain (Wine makes a client surface per swapchain and
  can keep the old one attached), else the largest one it has committed while mapped (logged as
  `Content surface of window`).
  A surface is content of one window only; it stops being content when Wine detaches it
  (destroys its `wl_subsurface`). Its frames are the window's frames: paced, scaled, scanned out and captured
  like an X11 game's.
- A window paints its content alone, exactly as above, when nothing else of it shows: every
  other surface with a buffer is under an opaque surface that covers it, and the content
  covers the toplevel (a fullscreen game) with its whole buffer: no viewport crop, and in a 1:1
  follow window a buffer of the content's own size (the content alone is fitted by its buffer).
  Opaque means the buffer format has no alpha, the
  opaque region covers the surface, or a swapchain asked for opaque composite alpha.
- Otherwise (a launcher drawn with GDI into the toplevel's shm buffer, child windows, a popup
  over a game) every visible surface of the toplevel's tree is a layer of the window, in
  stacking order, at its place in the toplevel and its viewport destination size. The window
  is then sized, scaled and fitted by its toplevel size, and the pointer and cursor use
  toplevel coordinates. Logged as `Window N paints M surface(s)` when the count changes.
- Surfaces other than the content keep their newest buffer (the one before is released) and
  are imported when first painted: a shm buffer uploads only its viewport source box, a dmabuf
  is copied (its source box) into an image of the surface's own after the client's fences.
  Their presentation feedback is discarded. A surface leaving the tree releases its buffer at
  the window's next paint. With more surfaces than free layers (8, less the window's place and
  3 kept for cursor and overlays) the content and the largest stay; the log says how many fit.
- Every surface of the tree gets the window's frame callbacks.
- Capture exports a new frame when a surface of a window painted as a tree commits, not only
  when its content does, so the stream shows what the window shows.
- An unmapped toplevel is never the focus; among mapped ones the newest is, as before.
- A shm buffer is imported at every commit (Wine reuses its GDI buffers; a memoized copy
  showed the first picture forever). Dmabufs keep their memoized texture.
- A toplevel that asks for fullscreen or maximized is configured at the size of the `wl_output`
  it sees (server 0's, the nested size), again when that size changes, and again after a re-map.
- The window's size is its surface size. The cursor and touch input map between the painted
  content buffer and the toplevel through the content's position and surface size, so a
  viewport-scaled buffer (Wine's mode-change emulation) and an offset client area line up.
- A Wayland client's fullscreen request counts as fullscreen for Follow the game.
- The cursor a client sets with `wl_pointer.set_cursor` is shown while it has pointer focus.
- A native surface that belongs to no window (a cursor, a detached client surface) has its
  buffers released at once and gets no frame callbacks, like a hidden surface elsewhere.
  `N commits wait for a window` (every 64) means Xwayland commits pile up.

Not done: xdg_popup surfaces (Wine uses subsurfaces), the content's viewport source box
when it is smaller than its buffer while the tree is painted (the buffer around it shows),
popups for pointer input, HDR for Wayland surfaces in the WSI layer.

## Play a local game on another device (AGS_REMOTE)

A game playing in Streamscope's window on this host can move to a paired device and back without
a restart. AGS sets one root window property on Xwayland display 0 (the game's `DISPLAY`) and
clears it again; while it is never set nothing below runs.

| Variable | Effect |
| --- | --- |
| `AGS_CAPTURE_ON_DEMAND` | `1`: no PipeWire node at startup (no session graph client, no PipeWire thread). One is made only while `AGS_REMOTE` is set. AGS sets it for local play. Unset keeps the startup node on the session graph and refuses `AGS_REMOTE` |

`AGS_REMOTE` is an 8-bit `STRING` or `UTF8_STRING`, one line of space separated `key=value`
tokens, any order, each key once, nothing else:

```
seq=<u32> pipewire=<socket> events=<socket> mode=<W>x<H>@<Hz> [game=<W>x<H>]
```

- `pipewire`: the PipeWire socket to serve the capture node on (the private media graph), an
  absolute path of at most 107 bytes with no whitespace.
- `events`: a listening `SOCK_STREAM` Unix socket (same limits) Streamscope connects to for the
  lines below.
- `mode`: the device's output, W and H 2 to 8192 (odd values rounded down), Hz 1 to 240.
- `game`: the game screen size, default the mode's size.

Set (`xprop -root -f AGS_REMOTE 8s -set AGS_REMOTE "seq=1 pipewire=... events=... mode=1920x1080@60"`):
Streamscope connects to `events`, drops its current PipeWire node, takes the output and game sizes
from `mode` and `game` (as `AGS_OUTPUT_MODE` does), hides its window (unmapped with a null buffer,
held over the focus pass), draws the cursor into the picture, and serves a fresh `Video/Source`
node on `pipewire`, waiting at most 2 s for it. While set, the window's own configures and refresh
changes are only remembered, and `AGS_OUTPUT_MODE` keeps working (its `output-mode` lines also go
to `events`). The same value again does nothing; a new value moves the capture to the new graph and
socket and keeps the window hidden.

While the window is hidden by a remote, the Wayland backend also destroys the window's
`xdg_toplevel` and `xdg_surface` (libdecor frame; the `wl_surface` stays), because an unmapped
toplevel still has a taskbar entry on KDE Plasma. Hidden without a remote (no focused game) keeps
the toplevel as before. The window comes back with a new toplevel of the same app id, the last
title and the last icon, mapped by its first configure, and the remembered window size applies.

Clear (`xprop -root -remove AGS_REMOTE`, or an empty value): the node is dropped, the window's
last configured size and refresh and the game size from before are applied again, and the window
shows.

Streamscope deletes the property itself after a refusal and when the remote is lost: the PipeWire
connection ends on its own (graph gone or stream error) or the host closes `events`. The game is
then back in its window; it is never left hidden without a working capture node. It deletes only
the value it handled (same `seq`), but X has no compare-and-delete: after `refused` or `lost`, wait
for the property to disappear before setting a new `seq`.

While set, a ready game frame that a vblank pass latches (every FIFO frame) is captured later in
that pass, after the game's frame callbacks and presentation feedback went out and before the pass
paints. Rayman Legends Retold (4K, Wine Wayland, DXVK) fell to about 30 fps on the remote while it
ran at 60 in the window; the likely cause, not yet measured, is that a capture inside the latch
delayed those events, so its wait came out of the game's next frame. Without `AGS_REMOTE` the
capture order is unchanged.

At fixed refresh, the hidden window uses a constant vblank lead (the initial draw budget plus
the red zone). Otherwise the Wayland draw time includes the capture wait, so a slow capture can
move the next FIFO latch earlier. Deferred captures and their vblank fallback use the scheduled
wake time for the FPS limit. A late callback can no longer set a deadline that rejects the next
on-time tick. Immediate captures and VRR still use the time of the decision.

For a diagnostic run, set `AGS_REMOTE_TIMING_FILE` in Streamscope before local launch. It appends
one line per remote capture attempt. Times are monotonic nanoseconds. Compare `target_ns` steps
with the device period. `wake_ns` is zero outside fixed timer captures. `decision_ns` is sampled
before the cadence check and `deadline_ns` is the next eligible time before the attempt. Zero
means unavailable or unset. `ready` counts latched commits across windows, zero for fallback.
`result=sent` means handed to the PipeWire thread. Skips distinguish `buffer` (no usable buffer),
`focus`, `appid`, `fallback` (waiting for ready cadence), `deadline`, `unchanged` and `submit`.
Use a separate `AGS_CAPTURE_TIMING_FILE` for commit, GPU and pre-queue timestamps. Both traces
are off by default and file I/O can affect timing.

Taking over stops the old node and makes the new one on the compositor thread, which composites
nothing meanwhile (at most about 4 s; the `AGS_REMOTE seq` log line gives the time taken).

Lines on `events`, in the `AGS_EVENT_FD` format (one write each, at most 127 bytes):

| Line | When |
| --- | --- |
| `remote seq=<n> result=connected node=<id> width=<W> height=<H> refresh=<Hz>` | the node exists on `pipewire` |
| `render seq=<n> width=<W> height=<H>` | after `connected` and whenever the focused game's committed buffer size changes, using the remote sequence |
| `remote seq=<n> result=refused:<reason>` | `format` (bad value), `on-demand` (`AGS_CAPTURE_ON_DEMAND=1` not set), `events` (no connection, so not seen), `pipewire` (no node within 2 s) |
| `remote seq=<n> result=replaced` | to the old socket, when a new value takes over |
| `remote seq=<n> result=cleared` | the property was cleared, or a bad value ended a running remote |
| `remote seq=<n> result=lost` | the PipeWire connection ended (or the host closed `events`, so not seen); the window is back |
| `output-mode seq=...` | as on `AGS_EVENT_FD`, for `AGS_OUTPUT_MODE` with a sequence |

The `render` dimensions are pixels before scaling. Wine Wayland uses the selected content surface's
buffer and X11 uses the Xwayland window's buffer. If no completed buffer is available at connection,
the first valid size is sent when available. Zero dimensions and 1x1 buffers are ignored without
forgetting the last reported size. Each new connection gets its own initial report.

Tests: `tests/test_ags_remote.cpp` (format, render size changes, output ownership and fixed-refresh capture timing). The set and clear cycle against a
live PipeWire consumer is not tested yet.

## Upstream candidates

The PipeWire startup guard is a candidate for upstream review because it fixes
an initialization-order issue independent of AGS's capture contract. No changes
have been submitted upstream.
