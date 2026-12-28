# Shot

A focused X11 screenshot + annotate + cite tool for Arch Linux / awesomeWM, written in [Blood](https://github.com/anomalyco/blood).

It is an additive rewrite — it takes only the one workflow we need from [Hex](https://github.com/anomalyco/hex)'s `blood` branch, rather than stripping the macOS-first app down.

## Interaction

Press **Print Screen**:

1. **Pick the region** — the cursor turns to a crosshair; drag a rectangle (this is the maximum bounds for the citation's PNGs). Click / Enter / Space picks the whole screen.
2. **Draw** — the cursor turns to a pencil; draw any number of freehand red lines.
3. Choose:
   - **Enter / Space** — conclude: writes the annotated PNGs to `~/Pictures/` and the citation groups to the clipboard, exits. If **no annotation was drawn** (plain screenshot), the clipboard gets the **PNG image pixels** (`image/png`, scrot-style) instead of the text report.
   - **`n`** — finalize this citation group (holds its PNG in memory), clear the annotations, and start the next numbered group (same region).
   - **`r`** — reset: discard all held PNGs and annotations, restart numbering at 1, back to region pick.
   - **Escape** — cancel: discard everything, exit.
   - **4 clicks in a row** (no drag between them) — cancel: discard everything, exit. A mouse-only escape hatch for when the keyboard is not working.
   - **30 seconds idle** (no key press or mouse movement) — cancel: discard everything, exit.

Each citation group produces **one PNG** whose bounds are the union of that group's red annotations **+ 20px margin**, clamped to the selected region (no annotations → the whole region). So drawing on the left then the right yields one PNG spanning both with a 20px border.

### Citation report (clipboard, written on Enter)

Each screenshot group is a numbered group in one fenced block, with the PNG's absolute path and the speech uttered during that group (polled from `perception-voice`). When any annotation was drawn, the report also includes **group [0]**, the whole unannotated capture region (the original rect draw, saved as `…-screenshot-0.png`) first, so the annotated crops can be oriented relative to it:

```
# screenshot (`shot`) reference

## [0] Capture Region

image:      /home/user/Pictures/20261227-161625-screenshot-0.png

## [1] Citation Group

image:      /home/user/Pictures/20261227-161625-screenshot-1.png
annotation: "the button on the left is the bug"

## [2] Citation Group

image:      /home/user/Pictures/20261227-161625-screenshot-2.png
annotation: "and this one is the wrong label"
```

The speech window for each group is that group's start (region picked / `n`) to its end (`n` / Enter).

## Build

```sh
bash scripts/install-toolchain.sh   # Blood 0.0.25 toolchain (once)
.toolchain/blood-0.0.25 check
.toolchain/blood-0.0.25 build shot_cmd.main -o .build/shot
install -Dm755 .build/shot ~/.local/bin/shot
```

## awesomeWM hotkey

`~/.config/awesome/rc.lua`:

```lua
awful.key({}, "Print", function() awful.spawn.with_shell("~/.local/bin/shot") end,
          {description = "screenshot annotate + cite", group = "screenshot"}),
```

## Configuration

| env | default | purpose |
| --- | --- | --- |
| `SHOT_VOICE_SOCK` | `/workspace/perception-voice/perception.sock` | perception-voice Unix socket |
| `HOME` | — | `~/Pictures/` output directory |

## Layout

```
workspace.blood
src/shot.blood                 core: capture, overlay loop, citation, clipboard
cmd/shot/main.blood            binary entry point
libs/shot_host/overlay.blood   X11 overlay bindings
libs/shot_host/voice.blood     perception-voice socket client binding
libs/shot_host/clock.blood     local timestamps + sleep
libs/shot_host/linux/overlay_linux.c   root capture (XGetImage) + region picker (XOR rubber band) + red freehand + PNG groups (X11, stb_image_write)
libs/shot_host/linux/voice_linux.c     4-byte-BE-length JSON over Unix socket
libs/shot_host/linux/clock_linux.c     strftime stamps + nanosleep
scripts/install-toolchain.sh   downloads Blood 0.0.25
```

## Dependencies (runtime)

- X11 (`libX11`) — the root window is captured directly with `XGetImage`; no screenshot tool needed
- `xclip` for the clipboard (the citation report, or the image pixels for a plain screenshot)
- `perception-voice` running (speech is optional — captures still work without it)
