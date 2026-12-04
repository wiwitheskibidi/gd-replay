#pragma once

#include <Geode/Geode.hpp>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace replay {
    enum class Mode { Off, Record, Play };

    // Where a player was at the moment of a click, so playback can correct any drift.
    struct PlayerSnapshot {
        float x = 0.f;
        float y = 0.f;
        float rotation = 0.f;
        double yVelocity = 0.0;
        double xVelocity = 0.0;
    };

    struct Input {
        // physics steps since the attempt started; the click takes effect on this step
        uint32_t frame = 0;
        uint8_t button = 1;
        bool down = false;
        bool player1 = true;
        bool hasSnapshot = false;
        PlayerSnapshot p1;
        PlayerSnapshot p2;
    };

    struct Macro {
        std::vector<Input> inputs;
        // step on which the level was completed, 0 if the recording never reached the end
        uint32_t endFrame = 0;
    };

    struct Bot {
        Mode mode = Mode::Off;
        Macro macro;
        // next input to play
        size_t next = 0;
        // physics steps finished since the attempt started
        uint32_t frame = 0;
        // index of the step being simulated, valid while inStep is true
        uint32_t stepFrame = 0;
        bool inStep = false;
        // true while the bot itself is pressing a button
        bool injecting = false;
        // a replay played in this level, so progress isn't saved until you leave it
        bool usedReplay = false;
        // the step each practice / platformer checkpoint was taken on
        std::vector<std::pair<geode::Ref<CheckpointObject>, uint32_t>> checkpoints;
    };

    Bot& bot();

    // storage (storage.cpp)
    std::string levelKey(GJGameLevel* level);
    bool hasSaved(GJGameLevel* level);
    geode::Result<> save(GJGameLevel* level, Macro const& macro);
    geode::Result<Macro> load(GJGameLevel* level);
    void removeSaved(GJGameLevel* level);

    // control (bot.cpp)
    void startRecording(PlayLayer* layer);
    geode::Result<> startPlaying(PlayLayer* layer);
    void stop();
    geode::Result<> saveRecording(PlayLayer* layer);
    std::string statusText();

    // the "Recording" / "Playing" label shown in levels (ui.cpp)
    cocos2d::CCNode* createStatusNode();
}
