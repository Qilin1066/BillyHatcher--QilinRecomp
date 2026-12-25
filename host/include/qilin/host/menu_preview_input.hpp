// Keep presses that dismiss picture preview out of the settings menu.
#pragma once

#include <algorithm>
#include <vector>

#include <SDL3/SDL_events.h>

namespace qilin {

class MenuPreviewInput {
public:
    struct Result {
        bool reveal = false;
        bool consume = false;
    };

    Result update(const SDL_Event& event, bool preview) {
        switch (event.type) {
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            return press({Device::gamepad, event.gbutton.which, event.gbutton.button}, preview);
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
            return release({Device::gamepad, event.gbutton.which, event.gbutton.button}, preview);
        case SDL_EVENT_GAMEPAD_REMOVED:
        case SDL_EVENT_GAMEPAD_REMAPPED:
            return forget(Device::gamepad, event.gdevice.which, preview);
        case SDL_EVENT_KEY_DOWN:
            return press({Device::keyboard, event.key.which, event.key.scancode}, preview, event.key.repeat);
        case SDL_EVENT_KEY_UP:
            return release({Device::keyboard, event.key.which, event.key.scancode}, preview);
        case SDL_EVENT_KEYBOARD_REMOVED:
            return forget(Device::keyboard, event.kdevice.which, preview);
        case SDL_EVENT_TEXT_INPUT:
            return {false, preview || holding(Device::keyboard)};
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            return {preview, preview};
        default:
            return {};
        }
    }

    bool waiting() const { return holding(Device::gamepad); }
    void clear() { pressed_.clear(); }

private:
    enum class Device { gamepad, keyboard };
    struct Press {
        Device device;
        Uint32 id;
        int button;
        bool operator==(const Press&) const = default;
    };

    bool holding(Device device) const {
        return std::any_of(pressed_.begin(), pressed_.end(), [device](const Press& p) {
            return p.device == device;
        });
    }

    Result press(Press input, bool preview, bool repeat = false) {
        if (!preview && !holding(input.device)) return {};
        if (!repeat && std::find(pressed_.begin(), pressed_.end(), input) == pressed_.end())
            pressed_.push_back(input);
        return {false, true};
    }

    Result release(Press input, bool preview) {
        if (std::erase(pressed_, input)) return {preview && pressed_.empty(), true};
        return {false, preview || holding(input.device)};
    }

    Result forget(Device device, Uint32 id, bool preview) {
        const auto erased = std::erase_if(pressed_, [device, id](const Press& p) {
            return p.device == device && p.id == id;
        });
        return {preview && erased && pressed_.empty(), false};
    }

    std::vector<Press> pressed_;
};

}  // namespace qilin
