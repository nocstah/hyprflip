# Dwindle demo

The [preview video](dwindle-demo.mp4) shows three live terminal windows in one
native dwindle card: flip to two companion panes, unfold, fold and flip back.
Only the Hyprflip core is loaded. The windows contain synthetic instructions;
the clip contains no personal application content.

- [Video](dwindle-demo.mp4): silent H.264, 1600×1088, 60 fps.
- [Looping preview](dwindle-preview.gif): 960 pixels wide, 20 fps.
- [Poster](dwindle-poster.png): unedited capture of the unfolded card.
- [Capture details](dwindle-capture-info.json): environment, actions and exports.

The source is the documented `--native-cards` nested session on Hyprland 0.56.2,
recorded on a 1600×1000 headless output. An 88-pixel caption band is added above
the desktop in the video. Motion is recorded from the compositor; no app windows
or transitions are composited afterward. This demonstrates the native backend,
not a fresh Omarchy installation.

## Earlier workspace 2 demo

Real desktop footage: Gmail on the front, WhatsApp and Telegram sharing the
back. The clip shows flipping, temporarily unfolding all three apps, folding
back and returning to Gmail. It was recorded with the experimental hy3
container build, which has since been removed; the dwindle demo above shows
current behavior.

- [Video](hyprflip-demo.mp4): silent 1920×1080, 60 fps H.264.
- [Looping preview](hyprflip-preview.gif): 1000×562, 25 fps GIF.
- [Poster](hyprflip-poster.png): still showing the unfolded card.
- [Capture details](capture-info.json): export settings and editing details.

The app contents are shown as captured. The entire desktop frame is resized to
fit the presentation, with captions placed outside it. Motion comes from the
actual compositor recording at its original speed. The captions are aligned to
the visible transitions, and the last frame is held for 1.3 seconds to give the
loop a pause.

Only the public exports belong in Git. Raw captures and desktop state are kept
out of the repository history.

## Recording this desktop

This take uses `wf-recorder` 0.6.0 with software `libx264` encoding and
`--no-dmabuf`. The card's membership, pane order, split sizes, remembered focus,
visible face and folded state were checked after capture and restored.

For a manual recording, choose the intended monitor and an existing private
output directory, then stop with Ctrl+C:

```sh
wf-recorder --no-dmabuf -D -c libx264 \
  -p preset=ultrafast -p crf=16 -p threads=4 \
  -x yuv420p -r 60 -F scale=1920:1080 \
  -o YOUR_MONITOR -f /path/to/private-directory/workspace.mkv
```

The files linked above add a trim and caption pass to the original recording.
Keep source footage outside Git, and use a persistent directory rather than
`/tmp` so a reboot does not erase the take.

Recorder options are documented in the
[wf-recorder manual](https://github.com/ammen99/wf-recorder/blob/master/manpage/wf-recorder.1).

## Video-ready showcase demo

`scripts/showcase.py` launches a riced 3-pane Hyprflip card designed to stay
crisp and unmistakable even when shrunk down inside videos (Front: centered
resize-adaptive Fastfetch hero; Back: live `btop` beside a bold block clock +
spectrum equalizer + CPU/RAM telemetry pulse). It automatically follows the
active Omarchy theme and wallpaper (light or dark).

```sh
# Live desktop on a clean empty workspace (interactive; Ctrl+C cleans up)
python3 scripts/showcase.py

# Isolated 16:9 nested Hyprland window (no top bar, card frame, or notifications)
python3 scripts/showcase.py --nested --size 1920x1080

# Automated choreography directly to a cursor-free 1080p 60 fps H.264 MP4
python3 scripts/showcase.py --nested --size 1920x1080 --play --record ~/Videos/hyprflip-delta-1080.mp4

# Plain theme backdrop (zero wallpaper noise)
python3 scripts/showcase.py --nested --size 1920x1080 --no-wallpaper --play --record ~/Videos/hyprflip-delta-1080-plain.mp4
```
