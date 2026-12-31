// The window and what's shown in it: SDL3 for the window and its events,
// Vulkan to present. Headless, it draws into an image of its own instead, for
// tests and for machines without a display.
//
// The picture is drawn into the window through a look (plain, or a CRT
// television), at a size the settings choose, after anti-aliasing and
// upscaling where they ask for them (SMAA, FSR 1), and anything drawn over
// it (the settings menu) after. F11 or Alt+Enter switch borderless full screen.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "qilin/host/pad.hpp"
#include "qilin/host/frame_times.hpp"
#include "qilin/host/picture.hpp"
#include "qilin/host/vulkan.hpp"

namespace qilin::host {

// Android gave the window another surface to draw on: the next picture shown makes its images for that. Any thread
// (GameActivity's surfaceCreated calls it; SDL's events don't say it for sure).
void surface_replaced();

inline constexpr int kPlayerPlaces = 4;  // the controllers that can each play a port of their own

class Display {
public:
    struct Options {
        const char* title = "Billy Hatcher and the Giant Egg";
        uint32_t width = 960, height = 720;  // the window's, or the headless target's, size
        // The window's place on the desktop (its top left corner), as last left; kCentered: centred
        // on its display. A place no display shows any more (a monitor unplugged) is centred too.
        static constexpr int kCentered = -32768;
        int x = kCentered, y = kCentered;
        bool maximized = false;
        bool headless = false;
        bool fullscreen = false;              // borderless, at the desktop's mode
        std::string monitor;                  // the display's name; empty or missing: the main one
        Picture picture;
        std::filesystem::path controller_history;  // the folder controller_history.hpp keeps; empty: for this run only
    };
    explicit Display(const Options& options);
    ~Display();
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;

    // Handle the window's events. False once the player has closed it.
    bool poll();
    // Every controller SDL lists is opened (the first listed can be a virtual
    // pad or a wheel's base, with the player's real one after it).
    // The buttons held on all of them together and the mouse's left button
    // (PadButton bits), as of the last poll.
    uint32_t buttons() const;
    // Physical mouse input also remains available to the settings controls.
    uint32_t buttons_for_menu() const;
    // Whose controller is whose: four places, each with a controller of its
    // own. A place set to a device's identity (Controller::key) is that
    // device's; one left empty is automatic: the controllers nobody named,
    // in the order each first had a button pressed (a controller nobody
    // touches never joins; one unplugged leaves its place reserved, so the
    // other players do not change places; plugged in again, it has its place
    // back, unless a controller new to the game joined meanwhile, which takes
    // the place, as a player picking up another one wants: the one back then
    // joins anew); "none": no controller.
    struct Controller { std::string key, name; uint32_t id; };
    std::vector<Controller> controllers() const;
    void set_player_controllers(const std::array<std::string, kPlayerPlaces>& identities);
    // Just before this display goes and another is made in its place (after a lost graphics device): the
    // controllers stay open, each with its id and its player's place, and the next display takes them over.
    void leave_pads();
    // After a lost graphics device, once all else that draws is gone (the renderer, the menu): lets go
    // of the device and waits until a card can be drawn with again, however long that takes; the
    // window stays, answers, and can be closed. `step` is run some hundred times a second, with how
    // often no card was there yet, and ends the wait by giving false. Without a window, which nobody
    // could close, 90 seconds at most. After it this display only goes (leave_pads, its destructor).
    enum class CardWait { Back, Closed, None };
    CardWait wait_for_card(const std::function<bool(unsigned none_yet)>& step);
    void reset_player_order();
    int joined_pads() const;  // how many have had a button pressed
    bool pad_connected(int place) const;
    std::string player_controller_name(int place) const;
    // The controller's inputs held, those kept from the game for the menu's shortcut too.
    uint32_t pad_buttons_for_menu(int place) const;
    std::string player_controller_key(int place) const;  // its Controller::key; empty: none there
    // The controller at a place, as of the last poll (not connected: at rest).
    PadState pad_state(int place) const;
    bool focused() const;
    // The mouse cursor hidden after three idle seconds over this window; the mouse brings it back.
    bool cursor_hidden() const;
    // iPadOS and iOS: the app isn't in front (the system's "will enter the
    // background" until "did enter the foreground", as of the last poll).
    // Nothing is presented meanwhile (the system allows no GPU work there);
    // the caller stops its own drawing too. Always false elsewhere.
    bool in_background() const;
    // The system said it is short of memory (a phone, a tablet) since the last call.
    bool take_low_memory();
    // Run as the app leaves the front, or the system ends it, before the system may stop it (which it does without another
    // word): what is only in memory is written there. Inside poll().
    void set_background_step(std::function<void()> step);
    // Where a stick's direction and a trigger count as buttons (percent of their travel, 5-95).
    void set_input_thresholds(unsigned stick, unsigned trigger);
    void set_rumble_strength(unsigned percent);
    // A key by its SDL name ("X", "Space", "Left Shift"): a code for key_down,
    // or -1 if there's no such key. Whether it's held, as of the last poll
    // (never, headless).
    int key_code(const char* name) const;
    bool key_down(int code) const;
    // Every key at once, by code: the keyboard as of the last poll, or null without the focus
    // (or headless), when no key is held. For a caller looking at many keys each pass, as
    // key_down asks for the window's focus each time.
    const bool* keys_down(int& count) const;
    // Rumble, on or off: on the controller at a place, or off on every one.
    void rumble_pad(int place, bool on);
    void rumble_off();
    // Half a second of rumble on the controller at a place (or, below 0, on every one), while the game is
    // paused too: the settings menu's button.
    void try_rumble(int place);
    // Show a frame of RGBA8 pixels, at `aspect` (displayed width / height);
    // `lines`: the console picture's height in its own pixels (whole
    // multiples and the CRT's raster go by it). Black around it. False if the window could not accept the picture.
    bool present(uint32_t width, uint32_t height, const uint8_t* rgba, float aspect, uint32_t lines);
    // Show an image drawn on this display's GPU (in TRANSFER_SRC_OPTIMAL
    // layout, with sampled usage and a colour view, its work submitted to the
    // same queue before this call), the same way. It's left as it was given.
    // The display keeps the handles for present_again and capture: the image
    // must stay alive, in that layout, until the next present or present_image.
    bool present_image(VkImage image, VkImageView view, uint32_t width, uint32_t height, float aspect, uint32_t lines);
    // Show the last picture again (for a menu over a paused game). Not
    // counted in frame_times().
    void present_again();
    // Waits until something happens (a key, the mouse, a controller, the window), `ms` at most: for a still picture.
    void rest(unsigned ms);
    // The intervals between new pictures presented (present and
    // present_image), over the last 20 s (frame_times.hpp).
    const FrameTimes& frame_times() const;
    // Fullscreen's mode, when it isn't the desktop's (or why it couldn't be
    // even): for the log. Empty otherwise.
    const std::string& mode_note() const;
    // Since the last call: frames presented and the time spent waiting to
    // present them (for the previous one to reach the screen, and for a
    // swapchain image): with vsync, mostly the wait for the display.
    struct PresentStats {
        uint32_t presents = 0;
        double wait_ms = 0;  // in all
    };
    PresentStats take_present_stats();
    Gpu& gpu();
    // The program's pipeline cache (the renderer's, kept on disk), for the window's own pipelines made from
    // now on: some phones' drivers keep none themselves and compiled SMAA's and FSR's again at every start.
    // Null again before the cache is destroyed.
    void set_pipeline_cache(VkPipelineCache cache);
    // Headless: the last frame presented, as RGBA8 at the target's size.
    std::vector<uint8_t> read_back();
    // The last picture as it is shown (through the settings' passes and look,
    // without what's drawn over it), as RGBA8 at the window's size (headless:
    // the target's): for a capture. Empty before the first picture.
    std::vector<uint8_t> capture(uint32_t& width, uint32_t& height);
    const std::string& device_name() const;
    // FSR 1 needs compute shaders on the queue that draws.
    bool fsr_available() const;

    // The picture's settings, from the next present.
    void set_picture(const Picture& p);
    const Picture& picture() const;
    bool fullscreen() const;
    void set_fullscreen(bool on);
    // The window went into or out of full screen since the last call (F11, Alt+Enter, the menu,
    // the window manager), so the setting can follow it.
    bool take_fullscreen_changed();
    // The window's place, size and whether it is maximized, to be opened so again (Options): false, and
    // nothing changed, in full screen or minimised; maximized, only `maximized` is set.
    bool window_geometry(int& x, int& y, uint32_t& width, uint32_t& height, bool& maximized) const;
    // Called while the window is moved or resized, when poll doesn't return until it is let go (Windows):
    // the main loop's drawing and showing of a frame. On the main thread, inside poll.
    void set_live_resize(std::function<void()> step);
    // The displays connected, by name, and moving the window to one (empty: the main one).
    std::vector<std::string> monitors() const;
    void move_to(const std::string& monitor);

    // For a UI drawn over the picture: the SDL window (SDL_Window*), the
    // window images' format and count. Null and 0 when headless.
    void* sdl_window() const;
    VkFormat swap_format() const;
    uint32_t swap_image_count() const;
    // The picture's size in pixels: the window's drawable, or the offscreen target's (a UI drawn into it).
    void target_size(uint32_t& width, uint32_t& height) const;
    // Called with every SDL event (an SDL_Event*) before the display's own
    // handling; true: taken, the display ignores it.
    void set_event_hook(std::function<bool(const void* sdl_event)> hook);
    // What the game sees of a controller's buttons (its Controller::id and the PadButton bits held), at
    // each poll: the settings menu keeps its shortcut's from it. (buttons and buttons_for_menu have them all.)
    void set_pad_filter(std::function<uint32_t(uint32_t id, uint32_t buttons)> filter);
    // Called inside each present's drawing (dynamic rendering into the window
    // image, after the picture), to draw over it.
    void set_overlay(std::function<void(VkCommandBuffer)> overlay);

private:
    void fullscreen_on(bool on, uint32_t display);  // (set_fullscreen and move_to: the mode chosen on that display)
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Before SDL starts (the display does this with the program's folder): a gamecontrollerdb.txt in
// `folder` (a UTF-8 path ending in its separator, as SDL_GetBasePath gives) is read as SDL starts.
// Its lines (SDL_GameControllerDB's, or a mapping tool's) give controllers SDL has no layout for
// one, so they can play. SDL_GAMECONTROLLERCONFIG_FILE in the environment, if set, wins. True if
// there is one.
bool use_controller_db(const char* folder);

// The window's pixel format, of those its surface offers: one that stores the picture's values as they
// are (UNORM: the picture is gamma-encoded already, and an _SRGB format would encode it again) in
// sRGB's colour space; 8 bits a channel where offered, else 10 or 16 (a display offering only those);
// failing those, the first in sRGB's colour space, else the first. UNDEFINED if none is offered.
// A single UNDEFINED (the surface leaving it to the program) is taken as 8-bit UNORM.
VkSurfaceFormatKHR choose_surface_format(const std::vector<VkSurfaceFormatKHR>& formats);

// The present mode, of those the surface offers: with vsync FIFO; without, on a variable-refresh
// display immediate (so the display keeps following the pictures), else mailbox (no tearing), else
// immediate, else FIFO after all.
VkPresentModeKHR present_mode(const std::vector<VkPresentModeKHR>& modes, bool vsync, bool variable_refresh);

// A controller's key (controllers() and the settings' choice), from `family` (its kind and serial,
// or its name where it has none) and a number telling identical ones apart: the number it had when
// last opened at the same SDL path (`path`: its USB port, where SDL gives one) if none of those
// `open` has it, else the lowest free. So two identical controllers without serials, unplugged and
// plugged in again in the other order, keep their places. `last_paths`: each key's path when last opened.
// `there`: the paths of every controller there is now: a number whose path is another one's isn't taken
// from it by one the system lists first (at the start).
std::string controller_key(const std::string& family, const char* path, const std::vector<std::string>& open,
                           const std::map<std::string, std::string>& last_paths, const std::vector<std::string>& there = {});

}  // namespace qilin::host
