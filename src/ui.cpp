// The "Replay" button in the pause menu, its popup, and the status label in levels.

#include "replay.hpp"
#include "render.hpp"

#include <Geode/modify/PauseLayer.hpp>

using namespace geode::prelude;
using namespace replay;

namespace {
    ButtonSprite* smallButton(char const* text, char const* texture = "GJ_button_04.png") {
        return ButtonSprite::create(text, 80, true, "goldFont.fnt", texture, 28.f, .6f);
    }

    std::string describe(Macro const& macro) {
        float seconds = macro.endFrame / 240.f;
        if (macro.endFrame > 0) {
            return fmt::format("{} clicks, beats the level in {:.1f}s", macro.inputs.size(), seconds);
        }
        return fmt::format("{} clicks (doesn't reach the end)", macro.inputs.size());
    }
}

class ReplayPopup : public Popup {
protected:
    Ref<PauseLayer> m_pause;
    CCLabelBMFont* m_info = nullptr;
    CCMenuItemSpriteExtra* m_saveButton = nullptr;
    CCMenuItemSpriteExtra* m_deleteButton = nullptr;
    CCMenuItemSpriteExtra* m_videoButton = nullptr;

    PlayLayer* level() {
        return PlayLayer::get();
    }

    void addButton(ButtonSprite* spr, CCPoint offset, geode::Function<void(CCMenuItemSpriteExtra*)> callback, CCMenuItemSpriteExtra** out = nullptr) {
        auto item = CCMenuItemExt::createSpriteExtra(spr, std::move(callback));
        m_buttonMenu->addChildAtPosition(item, Anchor::Center, offset);
        if (out) *out = item;
    }

    bool init(PauseLayer* pause) {
        if (!Popup::init(340.f, 220.f)) return false;
        m_pause = pause;
        this->setTitle("Replay");

        m_info = CCLabelBMFont::create("", "chatFont.fnt");
        m_info->setAlignment(kCCTextAlignmentCenter);
        m_info->setScale(.8f);
        m_mainLayer->addChildAtPosition(m_info, Anchor::Center, {0.f, 36.f});

        this->addButton(smallButton("Record", "GJ_button_06.png"), {-105.f, -26.f}, [this](CCMenuItemSpriteExtra*) {
            this->onRecord();
        });
        this->addButton(smallButton("Play", "GJ_button_01.png"), {0.f, -26.f}, [this](CCMenuItemSpriteExtra*) {
            this->onPlay();
        });
        this->addButton(smallButton("Off"), {105.f, -26.f}, [this](CCMenuItemSpriteExtra*) {
            // stopping a video saves what's been rendered so far
            if (replay::render::replayActive()) replay::render::finish(replay::render::EndReason::Stopped);
            replay::stop();
            this->refresh();
        });
        this->addButton(smallButton("Save now"), {-105.f, -68.f}, [this](CCMenuItemSpriteExtra*) {
            this->onSaveNow();
        }, &m_saveButton);
        this->addButton(smallButton("Video", "GJ_button_05.png"), {0.f, -68.f}, [this](CCMenuItemSpriteExtra*) {
            this->onVideo();
        }, &m_videoButton);
        this->addButton(smallButton("Delete", "GJ_button_02.png"), {105.f, -68.f}, [this](CCMenuItemSpriteExtra*) {
            this->onDelete();
        }, &m_deleteButton);

        this->refresh();
        return true;
    }

    void refresh() {
        auto play = this->level();
        if (!play) return;
        auto const& b = replay::bot();
        bool saved = replay::hasSaved(play->m_level);

        std::string line1;
        if (replay::render::active()) {
            line1 = replay::render::progressText() + (replay::render::replayActive()
                ? "\nPress Off to stop and keep the video."
                : "\nPress the record button to stop.");
        }
        else switch (b.mode) {
            case replay::Mode::Record:
                line1 = fmt::format("Recording: {} clicks so far.\nFinish the level to save it.", b.macro.inputs.size());
                break;
            case replay::Mode::Play:
                line1 = fmt::format("Playing the replay ({} clicks).", b.macro.inputs.size());
                break;
            case replay::Mode::Off:
            default:
                line1 = "Off. Your clicks play normally.";
                break;
        }

        std::string line2 = "No replay saved for this level yet.";
        if (saved) {
            auto loaded = replay::load(play->m_level);
            line2 = loaded.isOk() ? "Saved replay: " + describe(loaded.unwrap()) : "Saved replay can't be read.";
        }
        m_info->setString(fmt::format("{}\n{}\nReplays never save progress or stars.", line1, line2).c_str());

        m_saveButton->setVisible(b.mode == replay::Mode::Record);
        m_deleteButton->setVisible(saved && b.mode != replay::Mode::Play);
        m_videoButton->setVisible(saved && b.mode != replay::Mode::Record && !replay::render::active());
    }

    // Close the popup and restart the level from the very beginning.
    void restartFromStart() {
        Ref<PauseLayer> pause = m_pause;
        this->onClose(nullptr);
        if (pause) pause->onRestartFull(nullptr);
    }

    void onRecord() {
        auto play = this->level();
        if (!play) return;
        replay::startRecording(play);
        this->restartFromStart();
    }

    void onPlay() {
        auto play = this->level();
        if (!play) return;
        if (!replay::hasSaved(play->m_level)) {
            FLAlertLayer::create(
                "No replay yet",
                "Press <cg>Record</c>, then play the level to the end. Practice mode works too: deaths are cut out of the recording.",
                "OK"
            )->show();
            return;
        }
        auto started = replay::startPlaying(play);
        if (started.isErr()) {
            FLAlertLayer::create("Can't play the replay", started.unwrapErr(), "OK")->show();
            return;
        }
        this->restartFromStart();
    }

    // Plays the saved replay from the start and writes it to an .mp4 in Videos.
    void onVideo() {
        auto play = this->level();
        if (!play) return;
        if (!replay::hasSaved(play->m_level)) return;
        auto started = replay::startPlaying(play);
        if (started.isErr()) {
            FLAlertLayer::create("Can't play the replay", started.unwrapErr(), "OK")->show();
            return;
        }
        // a video is of a normal run, not practice mode
        if (play->m_isPracticeMode) play->togglePracticeMode(false);
        replay::render::request();
        this->restartFromStart();
    }

    void onSaveNow() {
        auto play = this->level();
        if (!play) return;
        auto saved = replay::saveRecording(play);
        if (saved.isErr()) {
            Notification::create(saved.unwrapErr(), NotificationIcon::Error)->show();
            return;
        }
        Notification::create("Replay saved", NotificationIcon::Success)->show();
        this->refresh();
    }

    void onDelete() {
        auto play = this->level();
        if (!play) return;
        Ref<ReplayPopup> self = this;
        Ref<GJGameLevel> level = play->m_level;
        createQuickPopup(
            "Delete replay?",
            "The saved replay for this level will be deleted. This can't be undone.",
            "Cancel", "Delete",
            [self, level](FLAlertLayer*, bool deleteIt) {
                if (!deleteIt) return;
                replay::removeSaved(level.data());
                self->refresh();
            }
        );
    }

public:
    static ReplayPopup* create(PauseLayer* pause) {
        auto ret = new ReplayPopup();
        if (ret->init(pause)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

class $modify(ReplayPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();

        auto spr = ButtonSprite::create("Replay", "goldFont.fnt", "GJ_button_04.png", .7f);
        spr->setScale(.75f);
        auto button = CCMenuItemExt::createSpriteExtra(spr, [this](CCMenuItemSpriteExtra*) {
            if (auto popup = ReplayPopup::create(this)) popup->show();
        });
        button->setID("replay-button"_spr);

        auto menu = CCMenu::create();
        menu->setID("replay-menu"_spr);
        menu->addChild(button);
        auto size = CCDirector::sharedDirector()->getWinSize();
        menu->setPosition({50.f, size.height / 2.f - 70.f});
        this->addChild(menu, 10);
    }
};

class ReplayStatus : public CCNode {
protected:
    CCLabelBMFont* m_label = nullptr;
    std::string m_text;

    bool init() override {
        if (!CCNode::init()) return false;
        m_label = CCLabelBMFont::create("", "bigFont.fnt");
        m_label->setAnchorPoint({0.f, 0.f});
        m_label->setScale(.3f);
        m_label->setOpacity(170);
        this->addChild(m_label);
        this->scheduleUpdate();
        return true;
    }

    void update(float) override {
        bool show = Mod::get()->getSettingValue<bool>("show-status");
        auto text = show ? replay::statusText() : std::string();
        if (text != m_text) {
            m_text = text;
            m_label->setString(m_text.c_str());
        }
        this->setVisible(!m_text.empty());
    }

public:
    static ReplayStatus* create() {
        auto ret = new ReplayStatus();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

CCNode* replay::createStatusNode() {
    auto status = ReplayStatus::create();
    if (!status) return nullptr;
    status->setID("replay-status"_spr);
    status->setPosition({5.f, 4.f});
    return status;
}
