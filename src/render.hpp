#pragma once

#include <Geode/Geode.hpp>
#include <cstdint>
#include <string>

// Writing .mp4 videos (render.cpp). Two kinds:
// - replay videos: the saved replay, rendered in perfectly even steps with the level's song
// - screen recordings: whatever is on screen, in real time, with the game's sound
namespace replay::render {
    enum class EndReason {
        Finished, // the level was completed and the extra seconds after it are done
        Died,     // the player died, so the video stops at the respawn
        Stopped,  // stopped with a button, or the level was restarted
        Quit,     // left the level
    };

    // any video is being written
    bool active();
    // a replay video is being written
    bool replayActive();

    // a replay video will start at the next restart of the level
    bool pending();
    void request();
    void cancelRequest();

    // starts the replay video; called from PlayLayer::resetLevel when one was requested
    void begin(PlayLayer* layer);
    // starts recording the screen
    void startScreen();
    void finish(EndReason reason);
    void onLevelComplete();

    // called by the hooks: a fixed step of the game is about to run / a frame was drawn
    float stepTime();
    void markStep();
    void captureIfReady();

    // length of the video so far
    uint64_t seconds();
    // "Rendering a video: 0:12 so far."
    std::string progressText();
}

// The record button that floats over every screen (button.cpp). It's drawn after the
// picture is copied for the video, so it never shows up in one.
namespace replay::overlay {
    void draw();
}
