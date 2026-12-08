// The round record button that floats over every screen: menus, levels, the editor.
// Click it to start or stop a video; drag it to move it.
//
// It lives in Geode's OverlayManager (the director's notification node), which stays on
// top of every scene and is one of the two places Geode's touch dispatcher sends clicks
// to. It's kept invisible, so the game itself never draws it: the swapBuffers hook in
// render.cpp copies the frame for the video first and only then draws the button by hand,
// so it's on screen but never in a recording.

#include "render.hpp"

#include <Geode/ui/OverlayManager.hpp>
#include <algorithm>

using namespace geode::prelude;

namespace {
    constexpr float RADIUS = 14.f;
    constexpr int TOUCH_PRIORITY = -100000;
    // above Geode's notifications in the overlay
    constexpr int Z_ORDER = 100000;

    CCPoint clampToWindow(CCPoint point) {
        auto win = CCDirector::sharedDirector()->getWinSize();
        float margin = RADIUS + 2.f;
        point.x = std::clamp(point.x, margin, std::max(margin, win.width - margin));
        point.y = std::clamp(point.y, margin, std::max(margin, win.height - margin));
        return point;
    }

    class RecordButton : public CCNode, public CCTouchDelegate {
    public:
        static RecordButton* create() {
            auto ret = new RecordButton();
            if (ret->init()) {
                ret->autorelease();
                return ret;
            }
            delete ret;
            return nullptr;
        }

        // brings the look up to date; called every frame before it's drawn
        void refresh() {
            // 0 = ready, 1 = a replay video starts when the level restarts, 2 = recording
            int look = replay::render::active() ? 2 : (replay::render::pending() ? 1 : 0);
            if (look != m_look) {
                m_look = look;
                this->redraw();
            }

            std::string text;
            if (look == 2) {
                auto secs = replay::render::seconds();
                text = fmt::format("{}:{:02}", secs / 60, secs % 60);
            }
            if (text != m_text) {
                m_text = text;
                m_time->setString(m_text.c_str());
            }

            // the window may have changed size
            this->setPosition(clampToWindow(this->getPosition()));
        }

    protected:
        CCDrawNode* m_shape = nullptr;
        CCLabelBMFont* m_time = nullptr;
        int m_look = -1;
        std::string m_text;

        bool m_tracking = false;
        bool m_dragging = false;
        CCPoint m_touchStart;
        CCPoint m_startPosition;

        bool init() override {
            if (!CCNode::init()) return false;

            m_shape = CCDrawNode::create();
            this->addChild(m_shape);

            m_time = CCLabelBMFont::create("", "bigFont.fnt");
            m_time->setAnchorPoint({0.f, .5f});
            m_time->setScale(.35f);
            m_time->setPosition({RADIUS + 6.f, 0.f});
            this->addChild(m_time);

            // saved as a share of the window, so it stays put when the size changes
            auto win = CCDirector::sharedDirector()->getWinSize();
            float x = Mod::get()->getSavedValue<float>("button-x", 26.f / win.width);
            float y = Mod::get()->getSavedValue<float>("button-y", (win.height - 72.f) / win.height);
            this->setPosition(clampToWindow({x * win.width, y * win.height}));

            this->refresh();
            return true;
        }

        void redraw() {
            ccColor4F ring = {1.f, 1.f, 1.f, .45f};
            ccColor4F back = {0.f, 0.f, 0.f, .65f};
            ccColor4F red = {.95f, .22f, .22f, 1.f};
            ccColor4F orange = {1.f, .62f, .15f, 1.f};

            m_shape->clear();
            m_shape->drawDot({0.f, 0.f}, RADIUS + 1.5f, ring);
            m_shape->drawDot({0.f, 0.f}, RADIUS, back);
            if (m_look == 2) {
                // recording: a stop square
                CCPoint square[4] = {{-5.5f, -5.5f}, {5.5f, -5.5f}, {5.5f, 5.5f}, {-5.5f, 5.5f}};
                m_shape->drawPolygon(square, 4, red, 0.f, red);
            }
            else {
                m_shape->drawDot({0.f, 0.f}, 7.f, m_look == 1 ? orange : red);
            }
        }

        void savePosition() {
            auto win = CCDirector::sharedDirector()->getWinSize();
            auto pos = this->getPosition();
            Mod::get()->setSavedValue<float>("button-x", pos.x / win.width);
            Mod::get()->setSavedValue<float>("button-y", pos.y / win.height);
        }

        void toggle() {
            if (replay::render::active()) {
                replay::render::finish(replay::render::EndReason::Stopped);
            }
            else if (replay::render::pending()) {
                replay::render::cancelRequest();
            }
            else {
                replay::render::startScreen();
            }
        }

        bool ccTouchBegan(CCTouch* touch, CCEvent*) override {
            if (!Mod::get()->getSettingValue<bool>("record-button")) return false;
            auto location = touch->getLocation();
            if (ccpDistance(location, this->getPosition()) > RADIUS + 6.f) return false;
            m_tracking = true;
            m_dragging = false;
            m_touchStart = location;
            m_startPosition = this->getPosition();
            return true;
        }

        void ccTouchMoved(CCTouch* touch, CCEvent*) override {
            if (!m_tracking) return;
            auto location = touch->getLocation();
            if (!m_dragging && ccpDistance(location, m_touchStart) > 8.f) m_dragging = true;
            if (m_dragging) {
                this->setPosition(clampToWindow(m_startPosition + (location - m_touchStart)));
            }
        }

        void ccTouchEnded(CCTouch*, CCEvent*) override {
            if (!m_tracking) return;
            m_tracking = false;
            if (m_dragging) {
                this->savePosition();
                return;
            }
            this->toggle();
        }

        void ccTouchCancelled(CCTouch*, CCEvent*) override {
            if (m_tracking && m_dragging) this->savePosition();
            m_tracking = false;
        }
    };

    RecordButton* g_button = nullptr;

    void removeButton() {
        if (!g_button) return;
        CCDirector::sharedDirector()->getTouchDispatcher()->removeDelegate(g_button);
        g_button->removeFromParentAndCleanup(false);
        g_button->release();
        g_button = nullptr;
    }
}

namespace replay::overlay {
    void draw() {
        auto director = CCDirector::sharedDirector();
        if (!director->getRunningScene()) return;
        if (!Mod::get()->getSettingValue<bool>("record-button")) return;

        // Geode empties the overlay when the game reloads its textures (graphics
        // settings); make the button again then, with the new textures.
        auto overlay = OverlayManager::get();
        if (g_button && g_button->getParent() != overlay) removeButton();
        if (!g_button) {
            g_button = RecordButton::create();
            if (!g_button) return;
            g_button->retain();
            g_button->setVisible(false);
            overlay->addChild(g_button, Z_ORDER);
            director->getTouchDispatcher()->addTargetedDelegate(g_button, TOUCH_PRIORITY, true);
        }

        // only ever drawn here, after the video has its copy of the frame
        g_button->refresh();
        g_button->setVisible(true);
        g_button->visit();
        g_button->setVisible(false);
    }
}
