// Recording and playing back clicks.
//
// GD runs its physics in fixed steps (GJBaseGameLayer::processCommands, once per step).
// A click is stored with the number of the step it first affects; playback presses the
// same button at the start of that step, before the step's physics run.

#include "replay.hpp"
#include "render.hpp"

#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <algorithm>
#include <map>

using namespace geode::prelude;

namespace replay {
    Bot& bot() {
        static Bot instance;
        return instance;
    }

    namespace {
        bool isPlayLayer(GJBaseGameLayer* layer) {
            auto play = PlayLayer::get();
            return play && static_cast<GJBaseGameLayer*>(play) == layer;
        }

        PlayerSnapshot snapshot(PlayerObject* player) {
            PlayerSnapshot s;
            if (!player) return s;
            s.x = player->m_position.x;
            s.y = player->m_position.y;
            s.rotation = player->getRotation();
            s.yVelocity = player->m_yVelocity;
            s.xVelocity = player->m_platformerXVelocity;
            return s;
        }

        void restore(PlayerObject* player, PlayerSnapshot const& s) {
            if (!player || player->m_isDead) return;
            CCPoint pos(s.x, s.y);
            player->m_position = pos;
            player->setPosition(pos);
            player->setRotation(s.rotation);
            player->m_yVelocity = s.yVelocity;
            player->m_platformerXVelocity = s.xVelocity;
        }

        // Remember the step each new checkpoint was taken on, so respawning there puts
        // the step count back where it was.
        void noteCheckpoints(PlayLayer* layer) {
            auto& b = bot();
            auto array = layer->m_checkpointArray;
            if (!array || array->count() == 0) return;
            auto last = static_cast<CheckpointObject*>(array->lastObject());
            for (auto const& [cp, frame] : b.checkpoints) {
                if (cp.data() == last) return;
            }
            b.checkpoints.emplace_back(Ref<CheckpointObject>(last), b.frame);
        }

        uint32_t frameAfterReset(PlayLayer* layer) {
            auto& b = bot();
            auto array = layer->m_checkpointArray;
            if (!array || array->count() == 0) {
                b.checkpoints.clear();
                return 0;
            }
            auto last = static_cast<CheckpointObject*>(array->lastObject());
            for (auto const& [cp, frame] : b.checkpoints) {
                if (cp.data() == last) return frame;
            }
            return 0;
        }

        // Respawning drops everything recorded after the checkpoint. GD lets go of every
        // button when you respawn, so anything still held gets a release here too.
        void truncateRecording(Macro& macro, uint32_t frame) {
            auto& inputs = macro.inputs;
            auto cut = std::find_if(inputs.begin(), inputs.end(), [frame](Input const& in) {
                return in.frame >= frame;
            });
            inputs.erase(cut, inputs.end());
            macro.endFrame = 0;
            if (frame == 0) return;

            std::map<std::pair<uint8_t, bool>, bool> held;
            for (auto const& in : inputs) held[{in.button, in.player1}] = in.down;
            for (auto const& [key, down] : held) {
                if (!down) continue;
                Input release;
                release.frame = frame;
                release.button = key.first;
                release.player1 = key.second;
                release.down = false;
                inputs.push_back(release);
            }
        }

        size_t firstInputFrom(Macro const& macro, uint32_t frame) {
            auto it = std::lower_bound(
                macro.inputs.begin(), macro.inputs.end(), frame,
                [](Input const& in, uint32_t f) { return in.frame < f; }
            );
            return static_cast<size_t>(it - macro.inputs.begin());
        }

        void notify(std::string const& text, NotificationIcon icon = NotificationIcon::Info) {
            Notification::create(text, icon)->show();
        }
    }

    void startRecording(PlayLayer* layer) {
        auto& b = bot();
        b.mode = Mode::Record;
        b.macro = Macro{};
        b.next = 0;
    }

    Result<> startPlaying(PlayLayer* layer) {
        auto loaded = load(layer->m_level);
        if (loaded.isErr()) return Err(loaded.unwrapErr());
        auto& b = bot();
        b.macro = std::move(loaded).unwrap();
        b.mode = Mode::Play;
        b.next = 0;
        // Same as playing from a start position: no stars, no progress, no leaderboard
        // entries from a replay.
        b.usedReplay = true;
        layer->m_isTestMode = true;
        return Ok();
    }

    void stop() {
        auto& b = bot();
        b.mode = Mode::Off;
        b.next = 0;
    }

    Result<> saveRecording(PlayLayer* layer) {
        auto& b = bot();
        if (b.macro.inputs.empty()) return Err("Nothing has been recorded yet");
        return save(layer->m_level, b.macro);
    }

    std::string statusText() {
        auto const& b = bot();
        if (render::active()) return "";
        switch (b.mode) {
            case Mode::Record:
                return fmt::format("Recording - {} clicks", b.macro.inputs.size());
            case Mode::Play:
                if (b.next >= b.macro.inputs.size()) return "Replay done - your turn";
                return fmt::format("Playing - click {} of {}", b.next, b.macro.inputs.size());
            case Mode::Off:
            default:
                return b.usedReplay ? "Replay used - progress off in this level" : "";
        }
    }
}

using namespace replay;

class $modify(ReplayGameLayer, GJBaseGameLayer) {
    void playInputs(uint32_t frame) {
        auto& b = replay::bot();
        auto const& inputs = b.macro.inputs;
        bool corrected = false;
        bool fix = Mod::get()->getSettingValue<bool>("accuracy-fix");
        while (b.next < inputs.size() && inputs[b.next].frame <= frame) {
            auto const& in = inputs[b.next++];
            if (fix && !corrected && in.hasSnapshot && in.frame == frame) {
                replay::restore(m_player1, in.p1);
                if (m_gameState.m_isDualMode) replay::restore(m_player2, in.p2);
                corrected = true;
            }
            b.injecting = true;
            this->handleButton(in.down, in.button, in.player1);
            b.injecting = false;
        }
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (!replay::isPlayLayer(this)) return GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);

        auto& b = replay::bot();
        replay::noteCheckpoints(static_cast<PlayLayer*>(static_cast<GJBaseGameLayer*>(this)));
        b.stepFrame = b.frame;
        b.inStep = true;
        if (b.mode == replay::Mode::Play) this->playInputs(b.stepFrame);

        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);

        b.inStep = false;
        b.frame = b.stepFrame + 1;
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (!replay::isPlayLayer(this)) return GJBaseGameLayer::handleButton(down, button, isPlayer1);

        auto& b = replay::bot();
        if (!b.injecting) {
            // your own clicks are ignored while the replay still has clicks to play
            if (b.mode == replay::Mode::Play && b.next < b.macro.inputs.size()) return;

            if (b.mode == replay::Mode::Record) {
                replay::Input in;
                // inside a step the click lands on that step, between steps on the next one
                in.frame = b.inStep ? b.stepFrame : b.frame;
                in.button = static_cast<uint8_t>(button);
                in.down = down;
                in.player1 = isPlayer1;
                in.hasSnapshot = true;
                in.p1 = replay::snapshot(m_player1);
                in.p2 = replay::snapshot(m_player2);
                b.macro.inputs.push_back(in);
            }
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};

class $modify(ReplayPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        auto& b = replay::bot();
        b = replay::Bot{};
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        if (auto status = replay::createStatusNode()) this->addChild(status, 1000);
        return true;
    }

    void resetLevel() {
        auto& b = replay::bot();
        if (replay::render::replayActive()) {
            using replay::render::EndReason;
            auto reason = m_hasCompletedLevel ? EndReason::Finished
                : (m_player1 && m_player1->m_isDead) ? EndReason::Died
                : EndReason::Stopped;
            replay::render::finish(reason);
        }
        replay::noteCheckpoints(this);
        PlayLayer::resetLevel();

        uint32_t frame = replay::frameAfterReset(this);
        b.frame = frame;
        b.stepFrame = frame;
        b.inStep = false;
        if (b.mode == replay::Mode::Record) {
            replay::truncateRecording(b.macro, frame);
        }
        else if (b.mode == replay::Mode::Play) {
            b.next = replay::firstInputFrom(b.macro, frame);
        }
        if (b.usedReplay) m_isTestMode = true;

        // a video asked for from the pause menu starts on this restart
        if (replay::render::pending()) replay::render::begin(this);
    }

    void levelComplete() {
        auto& b = replay::bot();
        replay::render::onLevelComplete();
        if (b.mode == replay::Mode::Record && !b.macro.inputs.empty()) {
            b.macro.endFrame = b.frame;
            auto saved = replay::save(m_level, b.macro);
            if (saved.isOk()) {
                replay::notify(
                    fmt::format("Replay saved ({} clicks). Pick Play in the pause menu to watch it.", b.macro.inputs.size()),
                    NotificationIcon::Success
                );
            }
            else {
                replay::notify(fmt::format("Couldn't save the replay: {}", saved.unwrapErr()), NotificationIcon::Error);
            }
            b.mode = replay::Mode::Off;
        }
        if (b.usedReplay) m_isTestMode = true;
        PlayLayer::levelComplete();
    }

    void onQuit() {
        replay::render::cancelRequest();
        // a replay video ends with the level; a screen recording carries on
        if (replay::render::replayActive()) replay::render::finish(replay::render::EndReason::Quit);
        replay::bot() = replay::Bot{};
        PlayLayer::onQuit();
    }
};
