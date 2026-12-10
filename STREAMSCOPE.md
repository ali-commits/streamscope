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

The integration branch is `ags/main`. Its source integration commit
`0852177a9af81a45545ae0c25f629ede2ee9ee79` has the same tree as Valve 3.17.0 with the former AGS patch applied.

## Upstream candidates

The PipeWire startup guard is a candidate for upstream review because it fixes
an initialization-order issue independent of AGS's capture contract. No changes
have been submitted upstream.
