// The app sent to the background (Android, iPadOS; main.cpp): when the game goes on, when it parks and
// when what it had under way is written. The decision alone, without the system, the game or a clock of
// its own, so that it is tested on a PC (background_test.cpp).
//
// A game parked in the middle of a save lost it if the system then ended the app, as it may at any time
// and without a word. So a save under way is let finish first, with no picture, no sound and no input,
// for kMostMs at the most; then, or at once with none, the game parks, what is still under way is written
// whole, and nothing runs there until the app is in front again.
#pragma once

#include <cstdint>

namespace billy {

class Background {
public:
    // How long the game goes on for a save's sake, and how long it is then given to park. Together well
    // within what the systems allow: iPadOS gives an app five seconds as it enters the background, and more
    // to one that asked for it (ios.hpp's background_time; how much, Apple doesn't say).
    static constexpr uint64_t kMostMs = 3000, kParkMs = 1000;

    struct Look {
        bool background;  // the app isn't in front
        bool saving;      // the game is in the middle of a save (card_saving)
        bool parked;      // the game stands still, for whatever reason: the settings menu is open, say
        uint64_t ms;      // any clock that doesn't go back
    };
    // What there is to do now, each told once.
    struct Act {
        bool enter = false;   // gone: sound, rumble and motors off, the menu's settings saved
        bool go_on = false;   // (with enter) the game goes on: its frames dropped, its controls let go
        bool park = false;    // the game is asked to park
        bool finish = false;  // it is parked: changes under way made, files written
        bool over = false;    // nothing is left to do there: the system may stop the app
        bool back = false;    // in front again: sound on, the game asked to park no longer
        bool dropped = false; // (with back) frames were dropped meanwhile, and their textures with them
    };

    Act look(const Look& now) {
        Act act;
        if (!now.background) {
            act.back = stage_ != Stage::front, act.dropped = dropped_;
            stage_ = Stage::front, dropped_ = false;
            return act;
        }
        if (stage_ == Stage::front) {
            act.enter = true;
            since_ = now.ms, stage_ = Stage::saving, over_ = false;
            act.go_on = dropped_ = now.saving && !now.parked;
        }
        if (stage_ == Stage::saving && (!now.saving || now.parked || now.ms - since_ >= kMostMs)) {
            act.park = true;
            since_ = now.ms, stage_ = Stage::parking;
        }
        if (stage_ == Stage::parking && now.parked) act.finish = true, stage_ = Stage::still;
        if (!over_ && (stage_ == Stage::still || (stage_ == Stage::parking && now.ms - since_ >= kParkMs))) act.over = over_ = true;
        return act;
    }
    // The game goes on in the background for now.
    bool going_on() const { return stage_ == Stage::saving; }

private:
    enum class Stage { front, saving, parking, still };
    Stage stage_ = Stage::front;
    bool dropped_ = false, over_ = false;
    uint64_t since_ = 0;
};

}  // namespace billy
