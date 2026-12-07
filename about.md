# Replay

Record your clicks in a level, play them back frame by frame, and turn them into videos.

## How to use

1. Open a level, pause, and press **Replay**.
2. Press **Record**. The level restarts and every click is recorded.
3. Beat the level. The replay saves itself when you reach the end.
   Practice mode works too: when you die, everything after the checkpoint is cut out,
   so the saved replay is one clean run.
4. Pause, press **Replay**, then **Play** to watch it.

While a replay plays, your own clicks are ignored until the replay runs out of clicks.

Replays never count: playing one turns off progress, stars and completions for that
level until you leave it, the same as playing from a start position.

Each level keeps one replay. They're stored in the mod's save folder under `replays`.

## Videos

Videos go in your **Videos** folder, under **Geometry Dash Replays**, as `.mp4` files.
When one is saved, press **Show file** to open the folder.

### The record button

A round button floats over every screen: menus, levels, the editor, everywhere. Click it
to start recording, click it again to stop. Drag it to move it. **It never shows up in the
video**, and neither do other mods' overlays.

These recordings are in real time, with everything you hear (music, sound effects,
menus). The video is the size of the game window, so play fullscreen for full-size
footage.

### Replay videos

Once a level has a saved replay, pause, press **Replay**, then **Video**. The level
restarts and the replay is rendered frame by frame, with the level's song. These are
always perfectly smooth: while rendering, the game moves exactly one video frame each
time it draws, so it may look slower or faster on screen. That's expected.

A replay video stops a couple of seconds after the end, when the replay dies, or when you
press **Off** (or the record button). Pausing doesn't show up in it.

### Settings

FPS, quality, the GPU encoder, game sound and the record button are in the mod's settings.
