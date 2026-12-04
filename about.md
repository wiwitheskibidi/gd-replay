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

Once a level has a saved replay, pause, press **Replay**, then **Video**. The level
restarts, the replay plays, and every frame is written to an `.mp4` file with the
level's song. When it's done, press **Show file**. Videos go in your **Videos** folder,
under **Geometry Dash Replays**.

- The video is the size of the game window, so play fullscreen for full-size footage.
- It's always smooth: while rendering, the game moves exactly one video frame each time
  it draws, so it may run slower or faster than normal on screen. That's expected.
- Recording stops a couple of seconds after the end, when the replay dies, or when you
  press **Off** in the Replay menu. Pausing doesn't show up in the video.
- Only the song is in the video, not sound effects or song triggers.
- FPS, quality and the time after the end are in the mod's settings.
