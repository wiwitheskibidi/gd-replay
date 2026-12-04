# Replay

A [Geode](https://geode-sdk.org) mod for Geometry Dash (Steam, version 2.2091, Geode v6.1.0)
that records your clicks in a level, plays them back frame by frame, and renders them to
video.

See [about.md](about.md) for how to use it.

## Install

Download `william.gd-replay.geode` from the newest release:
`https://github.com/<owner>/<repo>/releases/latest/download/william.gd-replay.geode`
and put it in `Geometry Dash\geode\mods`.

## How it works

- GD runs physics in fixed steps (`GJBaseGameLayer::processCommands`). The mod counts
  steps since the attempt started.
- Recording hooks `GJBaseGameLayer::handleButton` and stores each click with the step it
  first affects, plus where the player was at that moment.
- Playback presses the same buttons at the start of those steps. With **Accuracy fix**
  on, the player is first put back where they were when the click was recorded.
- Respawning at a practice checkpoint drops the clicks after that checkpoint.

### Videos (`src/render.cpp`)

- While rendering, `CCScheduler::update` always gets exactly `1 / fps` seconds, so the
  game advances one video frame per drawn frame.
- Each frame is read back from the back buffer just before `CCEGLView::swapBuffers`.
- A worker thread converts it to NV12 and feeds Windows' Media Foundation H.264 encoder
  (`IMFSinkWriter`), so there's no ffmpeg to install.
- The level's song is decoded with GD's FMOD (`Sound::readData`) from the level's song
  offset and written as an AAC track.

## Build

Every push builds the mod on GitHub Actions (`.github/workflows/build.yml`) and, on
`main`, publishes it as a release named `build-<number>`.
