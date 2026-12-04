#pragma once

#include <Geode/Geode.hpp>
#include <string>

// Turning a replay into an .mp4 video (render.cpp).
//
// While a video renders, the game advances by exactly one video frame each time it
// draws, whatever its real framerate is, and every drawn frame is written to the file.
// The level's song is mixed in from its file, starting at the level's song offset.
namespace replay::render {
    enum class EndReason {
        Finished, // the level was completed and the extra seconds after it are done
        Died,     // the player died, so the video stops at the respawn
        Stopped,  // stopped from the pause menu, or the level was restarted
        Quit,     // left the level
    };

    // a video file is being written
    bool active();
    // a video will start at the next restart of the level
    bool pending();
    void request();
    void cancelRequest();

    // called from PlayLayer::resetLevel when a video was requested
    void begin(PlayLayer* layer);
    void finish(EndReason reason);
    void onLevelComplete();

    // called by the hooks: a fixed step of the game is about to run / a frame was drawn
    float stepTime();
    void markStep();
    void captureIfReady();

    // "Rendering: 0:12 of video so far"
    std::string progressText();
}
