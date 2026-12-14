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
| `ags/prime-present` | Wayland backend on a host compositor that renders on another GPU (see Cross-GPU presentation); starts at `ags/main` |
| `ags/game-identity` | Name the window and process after the game AGS runs (see Game identity); starts at `ags/main` |

The integration branch is `ags/main`. Its source integration commit
`0852177a9af81a45545ae0c25f629ede2ee9ee79` has the same tree as Valve 3.17.0 with the former AGS patch applied.

## Game identity

AGS sets these so a nested game looks like itself on the desktop. Unset (or invalid)
means the Streamscope defaults, exactly as before.

| Variable | Effect |
| --- | --- |
| `AGS_STREAMSCOPE_APP_ID` | Wayland xdg_toplevel app_id on the Wayland backend (also re-set after an unmap); the SDL backend keeps its default. 1 to 255 bytes of `[A-Za-z0-9._-]`; anything else is ignored with one log line and `streamscope` is used |
| `AGS_STREAMSCOPE_TITLE` | Window title when the focused game has no title of its own (also the initial title and the SDL app name). Cut to 256 bytes on a UTF-8 boundary; empty means `Streamscope` |
| `AGS_STREAMSCOPE_NAME` | Main thread name, which `ps`, `top` and system monitors show. Cut to 15 bytes on a UTF-8 boundary; empty means `streamscope`. Other threads keep their names |
| `AGS_STREAMSCOPE_ICON_THEME` | An icon theme folder (AGS passes `~/.local/share/icons`). The focused game window's own icon (the largest `_NET_WM_ICON` image) is saved as `hicolor/<size>x<size>/apps/<app_id>.png`, replacing the one before, and `hicolor` is touched so the shell reloads the themed icon the desktop entry names. For shells that ignore `xdg_toplevel_icon` (GNOME) and cache an icon given by path. AGS removes the file when the game ends |

## Cross-GPU presentation

The Wayland backend binds linux-dmabuf version 4 and compares the default feedback's
main device with its own Vulkan device (primary or render node). When they differ, the
host compositor gets one composited image per frame: linear, exported as a dma-buf with
the LINEAR modifier, in host memory when the driver allows it (otherwise composited in
device memory and copied into a linear image). Game and other client buffers are given
to the host compositor only if presented, which this mode never does, and the formats
offered to games are no longer limited to what the host compositor imports. One log line
at start says which mode was chosen and why. Same GPU, or no version 4: planes as before.

| Variable | Effect |
| --- | --- |
| `AGS_STREAMSCOPE_CROSS_GPU` | `1` forces the cross-GPU mode, `0` forces the same-GPU mode; anything else detects |

## Upstream candidates

The PipeWire startup guard is a candidate for upstream review because it fixes
an initialization-order issue independent of AGS's capture contract. No changes
have been submitted upstream.
