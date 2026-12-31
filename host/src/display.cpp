// The window and presentation (display.hpp).
//
// Each present draws into the window's image (or, headless, the target)
// with dynamic rendering: first the passes the settings ask for on the
// picture itself (post.hpp: SMAA, FSR 1), then black, the picture through its
// look in the rectangle the scaling gives, and the overlay. One present is in
// flight at a time (the fence is waited for before the next is recorded), so
// the one descriptor set is rewritten for each.
#include "qilin/host/display.hpp"
#include "qilin/host/controller_history.hpp"
#include "qilin/host/game_mode.hpp"
#include "qilin/host/linux_pads.hpp"
#include "qilin/host/window_watch.hpp"
#include "qilin/host/analog.hpp"
#include "qilin/host/rumble.hpp"
#include "qilin/host/phone_motor.hpp"
#include <array>
#include <atomic>

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

#include "qilin/host/pacing.hpp"
#include "qilin/host/text_file.hpp"
#include "qilin/host/vulkan.hpp"
#include "post.hpp"
#include "qilin/host/driver_ahead.hpp"
#include "shaders.inc"

namespace qilin::host {

namespace {
bool accepts_event(const SDL_Event& event, SDL_WindowID window) {
    if (event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST)
        return event.window.windowID == window;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: return event.key.windowID == window;
    case SDL_EVENT_TEXT_INPUT: return event.text.windowID == window;
    case SDL_EVENT_TEXT_EDITING: return event.edit.windowID == window;
    case SDL_EVENT_TEXT_EDITING_CANDIDATES: return event.edit_candidates.windowID == window;
    case SDL_EVENT_MOUSE_MOTION: return event.motion.windowID == window;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: return event.button.windowID == window;
    case SDL_EVENT_MOUSE_WHEEL: return event.wheel.windowID == window;
    default: return true;
    }
}

constexpr VkFormat kFrameFormat = VK_FORMAT_R8G8B8A8_UNORM;

std::atomic<bool> g_surface_replaced{false};

#if !defined(QILIN_IOS)
#if defined(QILIN_ANDROID)
// Android takes the window's native surface away while the app isn't in front, and gives another
// when it is again (SDL keeps this property on its UI thread): without one there is nothing to make
// a Vulkan surface for yet, which is no failure.
bool native_surface(void* window) {
    return SDL_GetPointerProperty(SDL_GetWindowProperties(static_cast<SDL_Window*>(window)), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
}
#endif
VkSurfaceKHR make_sdl_surface(VkInstance instance, void* window) {
    VkSurfaceKHR s = VK_NULL_HANDLE;
#if defined(QILIN_ANDROID)
    // The app sent to the background as it starts: made once it is in front, ten seconds of tries with a
    // native surface there.
    for (int tries = 0; tries < 200; tries += native_surface(window)) {
        g_surface_replaced.store(false);  // (the one it is made on)
        if (native_surface(window) && SDL_Vulkan_CreateSurface(static_cast<SDL_Window*>(window), instance, nullptr, &s)) return s;
        SDL_Delay(50);
    }
#endif
    if (!SDL_Vulkan_CreateSurface(static_cast<SDL_Window*>(window), instance, nullptr, &s))
        die("cannot create a Vulkan surface for the window: %s", SDL_GetError());
    return s;
}
#else
// iPadOS and iOS: the window is a Metal one, and its surface is made from its
// layer here, so SDL never looks for a Vulkan library of its own (MoltenVK
// is linked in, and SDL's search would find volk's names first). A surface
// made again (recreate_surface) is the same view's.
SDL_MetalView g_metal_view = nullptr;
VkSurfaceKHR make_metal_surface(VkInstance instance, void* window) {
    if (!g_metal_view) g_metal_view = SDL_Metal_CreateView(static_cast<SDL_Window*>(window));
    if (!g_metal_view) die("cannot make a Metal view for the window: %s", SDL_GetError());
    VkMetalSurfaceCreateInfoEXT ci{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
    ci.pLayer = static_cast<const CAMetalLayer*>(SDL_Metal_GetLayer(g_metal_view));
    if (!ci.pLayer) die("the window's Metal view has no layer: %s", SDL_GetError());
    VkSurfaceKHR s = VK_NULL_HANDLE;
    check(vkCreateMetalSurfaceEXT(instance, &ci, nullptr, &s), "vkCreateMetalSurfaceEXT");
    return s;
}
#endif

void need_format(const Gpu& gpu, VkFormat f, VkFormatFeatureFlags want, const char* what) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(gpu.physical, f, &p);
    if ((p.optimalTilingFeatures & want) != want) die("%s: the GPU can't use format %d for that", what, static_cast<int>(f));
}

struct Push {
    float lines[2];
    float scanlines, mask;
    float rows[3][4], power;  // the player's colours (grade.glsl)
};
static_assert(sizeof(Push) == 68);

VkShaderModule module(const Gpu& gpu, const uint32_t* words, size_t bytes) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = words;
    VkShaderModule m;
    check(vkCreateShaderModule(gpu.device, &ci, nullptr, &m), "vkCreateShaderModule");
    return m;
}

// What the console says about controllers, so a player can see what SDL found.
void say(const char* format, ...) {
    va_list a;
    va_start(a, format);
    std::fputs("billy: ", stderr);
    std::vfprintf(stderr, format, a);
    std::fputc('\n', stderr);
    va_end(a);
    std::fflush(stderr);
}

// Every joystick SDL sees, and whether it knows its layout (a gamepad).
void list_controllers() {
    int n = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&n);
    if (n == 0) say("controllers: none found (keyboard and mouse only). One plugged in later is picked up.");
    for (int i = 0; i < n; ++i) {
        const char* name = SDL_GetJoystickNameForID(ids[i]);
        say("controllers: \"%s\" (vendor %04x, product %04x)%s", name ? name : "?", SDL_GetJoystickVendorForID(ids[i]),
            SDL_GetJoystickProductForID(ids[i]),
            SDL_IsGamepad(ids[i]) ? "" : ": SDL doesn't know its button layout, so it can't be used as a pad (its line in a "
                                         "gamecontrollerdb.txt next to the program gives it one)");
    }
    SDL_free(ids);
}

// Every display with its name as the settings keep it: SDL's, and where displays share one (two
// monitors of the same model), " (2)", " (3)" ... after the second's and later ones', so that each
// can be chosen (by its name alone, the first was always the one taken).
std::vector<std::pair<SDL_DisplayID, std::string>> named_displays() {
    std::vector<std::pair<SDL_DisplayID, std::string>> out;
    std::vector<std::string> plain;  // SDL's names of those so far
    int n = 0;
    if (SDL_DisplayID* ids = SDL_GetDisplays(&n)) {
        for (int i = 0; i < n; ++i) {
            const char* name = SDL_GetDisplayName(ids[i]);
            if (!name) continue;
            const auto same = std::count(plain.begin(), plain.end(), name);
            plain.push_back(name);
            out.emplace_back(ids[i], same ? std::string(name) + " (" + std::to_string(same + 1) + ")" : std::string(name));
        }
        SDL_free(ids);
    }
    return out;
}

SDL_DisplayID display_named(const std::string& name) {
    if (name.empty()) return SDL_GetPrimaryDisplay();
    SDL_DisplayID found = 0;
    for (const auto& [id, named] : named_displays())
        if (!found && named == name) found = id;
    if (!found) {
        SDL_Log("the settings' display \"%s\" isn't connected: using the main one", name.c_str());
        return SDL_GetPrimaryDisplay();
    }
    return found;
}
}  // namespace

namespace {
struct Map {
    SDL_GamepadButton sdl;
    uint32_t bit;
};
static constexpr Map kGamepadButtons[] = {
    {SDL_GAMEPAD_BUTTON_DPAD_UP, kPadUp},         {SDL_GAMEPAD_BUTTON_DPAD_DOWN, kPadDown},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT, kPadLeft},     {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, kPadRight},
    {SDL_GAMEPAD_BUTTON_SOUTH, kPadA},            {SDL_GAMEPAD_BUTTON_EAST, kPadB},
    {SDL_GAMEPAD_BUTTON_WEST, kPadX},             {SDL_GAMEPAD_BUTTON_NORTH, kPadY},
    {SDL_GAMEPAD_BUTTON_START, kPadStart},        {SDL_GAMEPAD_BUTTON_BACK, kPadBack},
    {SDL_GAMEPAD_BUTTON_GUIDE, kPadGuide},        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, kPadLB},
    {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, kPadRB},  {SDL_GAMEPAD_BUTTON_LEFT_STICK, kPadL3},
    {SDL_GAMEPAD_BUTTON_RIGHT_STICK, kPadR3},
    // (They weren't read at all: a back paddle or the Share button couldn't be bound, nor work the menu's capture.)
    {SDL_GAMEPAD_BUTTON_MISC1, kPadMisc},         {SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1, kPadP1},
    {SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, kPadP2},    {SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2, kPadP3},
    {SDL_GAMEPAD_BUTTON_LEFT_PADDLE2, kPadP4},    {SDL_GAMEPAD_BUTTON_TOUCHPAD, kPadTouchpad},
};

// The face buttons' inputs on this controller, by the letters SDL says are printed on them
// (pad.hpp, face_buttons): a Switch Pro controller's A is east, an Xbox pad's south.
std::array<uint32_t, 4> pad_faces(SDL_Gamepad* pad) {
    const auto label = [pad](SDL_GamepadButton b) {
        switch (SDL_GetGamepadButtonLabel(pad, b)) {
        case SDL_GAMEPAD_BUTTON_LABEL_A: return FaceLabel::a;
        case SDL_GAMEPAD_BUTTON_LABEL_B: return FaceLabel::b;
        case SDL_GAMEPAD_BUTTON_LABEL_X: return FaceLabel::x;
        case SDL_GAMEPAD_BUTTON_LABEL_Y: return FaceLabel::y;
        case SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN: return FaceLabel::unknown;
        default: return FaceLabel::other;
        }
    };
    return face_buttons({label(SDL_GAMEPAD_BUTTON_SOUTH), label(SDL_GAMEPAD_BUTTON_EAST), label(SDL_GAMEPAD_BUTTON_WEST),
                         label(SDL_GAMEPAD_BUTTON_NORTH)});
}
}  // namespace

struct Display::Impl {
    std::array<bool, SDL_SCANCODE_COUNT> tapped_keys{};
    std::array<bool, SDL_SCANCODE_COUNT> consumed_keys{};
    SDL_MouseButtonFlags consumed_mouse = 0;
    SDL_MouseButtonFlags menu_mouse_buttons = 0;
    uint32_t menu_pad_buttons = 0;
    std::array<bool, SDL_SCANCODE_COUNT> game_keys{};

    Options options;
    Picture picture;
    SDL_Window* window = nullptr;
    // The system's cursor hides after three seconds without the mouse over the focused window.
    uint64_t cursor_activity_at = 0;
    bool cursor_idle_hidden = false;
    void show_idle_cursor(bool hidden) {
        if (hidden == cursor_idle_hidden) return;
        if (hidden ? SDL_HideCursor() : SDL_ShowCursor()) cursor_idle_hidden = hidden;
    }
    void cursor_activity() {
        cursor_activity_at = SDL_GetTicks();
        show_idle_cursor(false);
    }
    void update_idle_cursor(bool has_focus) {
        const uint64_t now = SDL_GetTicks();
        const bool over = has_focus && SDL_GetMouseFocus() == window;
        const bool held = SDL_GetMouseState(nullptr, nullptr) != 0;
        if (!over || held) cursor_activity_at = now;
        show_idle_cursor(over && !held && now - cursor_activity_at >= 3000);
    }
    Gpu gpu;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swap_format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    std::vector<VkImage> swap_images;
    std::vector<VkImageView> swap_views;
    std::vector<VkSemaphore> rendered;  // one per swapchain image
    // Gpu::present_fences: each image's last present's fence, so that its `rendered` semaphore is
    // signalled again, or destroyed with the old swapchain, only once that present is done with it.
    // Without them (or once one doesn't come: bounded, then off) the device's idleness stands in.
    std::vector<VkFence> presented;
    bool present_fences = false;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    Buffer staging;
    Image frame;      // the uploaded frame
    Image target;     // headless: what's presented
    bool need_rebuild = false;
    bool fullscreen_changed = false;  // (take_fullscreen_changed)
    std::atomic<bool> low_memory{false};  // (take_low_memory)
    bool vsync_built = true;  // the present mode the swapchain has: vsync's (FIFO) or not
    bool vrr_built = false;   // ... and chosen for a variable-refresh display (present_mode)
    // iPadOS: the app isn't in front (in the background, or the system's view
    // over it). Nothing is drawn or submitted then (in_background).
    bool background = false;
    // The system's word on the app itself (app_event_watch), and what is done as it goes (set_background_step).
    std::thread::id loop_thread;  // the one that made the window: SDL's events come on it, inside poll
    bool app_watched = false;
    std::function<void()> on_background;
    static bool SDLCALL app_event_watch(void* user, SDL_Event* event);
    void finish_submitted();
    // Rebuilds for a suboptimal swapchain since the window last changed size:
    // a few, then it is used as it is (a surface that stays suboptimal would
    // otherwise cost a rebuild, with a wait for the GPU, every frame).
    unsigned suboptimal_rebuilds = 0;
    SurfaceLoss surface_loss;    // how long a lost surface is tried again
    ShowWatch watch;             // pictures that don't reach the window, for the log
    const char* rebuild_why = "it was asked for";  // why the swapchain is made again
#if defined(QILIN_ANDROID)
    // The app was in the background: its surface is the native one's the system has taken away since, which
    // not every driver answers with VK_ERROR_SURFACE_LOST_KHR. Made again before the next picture.
    bool surface_stale = false;
#endif
    // set_live_resize's step, its event watch once added, and whether the step is running (never
    // re-entered: it presents, and a present may pump the window's messages).
    std::function<void()> live_step;
    SDL_EventFilter live_watch = nullptr;
    bool in_live_step = false;
    std::chrono::steady_clock::time_point hidden_next{};  // minimised: the next present's time
    bool acquire_stuck = false;  // the last acquire got no image in time (show)
    // With vsync and VK_KHR_present_wait: each present has an id, and the next
    // frame waits until the one before is on screen, so at most one waits in
    // the queue (a frame less latency than a full FIFO queue). 0: none yet on
    // this swapchain.
    uint64_t present_id = 0, waitable_id = 0;
    PresentStats present_stats;
    uint32_t buttons = 0;
    std::function<uint32_t(uint32_t, uint32_t)> pad_filter;
    struct Pad {
        SDL_Gamepad* pad = nullptr;
        SDL_JoystickID id = 0;
        std::string key;
        uint32_t analog_held = 0;
        PadState state;
        RumbleOutput rumble;  // what it last took (rumble.hpp)
        uint64_t trying_until = 0;  // try_rumble
        bool pressed = false;  // a button seen since it was opened (said once; it has joined)
        uint32_t consumed_buttons = 0, menu_tapped = 0;
        // Pressed in this poll's events, for the game: a press and its release both before the poll
        // (a quick tap; a controller's report every 8 ms and a frame of 16) are gone from SDL's held
        // state by then, and the press was lost. Likewise a trigger's farthest point in a squeeze.
        uint32_t tapped = 0;
        int trigger_peak_l = 0, trigger_peak_r = 0;
        std::array<uint32_t, 4> faces{kPadA, kPadB, kPadX, kPadY};  // south, east, west, north (pad_faces)
    };
    // A button's input on this controller: the face buttons by its letters (pad_faces), the rest
    // as kGamepadButtons has them. Every reading of the buttons goes through here, so that the
    // menu's and the game's agree.
    static uint32_t bit_for(const Pad& pad, SDL_GamepadButton button, uint32_t positional) {
        switch (button) {
        case SDL_GAMEPAD_BUTTON_SOUTH: return pad.faces[0];
        case SDL_GAMEPAD_BUTTON_EAST: return pad.faces[1];
        case SDL_GAMEPAD_BUTTON_WEST: return pad.faces[2];
        case SDL_GAMEPAD_BUTTON_NORTH: return pad.faces[3];
        default: return positional;
        }
    }
    std::vector<Pad> pads;                // every controller, as opened
    unsigned stick_threshold = 50, trigger_threshold = 50, rumble_strength = 100;
    std::array<std::string, kPlayerPlaces> selected;
    std::vector<std::string> joined;   // in the order each first had a button pressed
    ControllerPaths last_paths;  // a controller's key: its SDL path (a fingerprint of it) when last opened
    // The controllers from a display to the one made in its place (Display::leave_pads).
    struct KeptPads {
        std::vector<Pad> pads;
        std::vector<std::string> joined;
        ControllerPaths last_paths;
        decltype(Impl::selected) selected;
    };
    static std::optional<KeptPads>& kept_pads() {
        static std::optional<KeptPads> kept;
        return kept;
    }
    bool pads_left = false;  // left for the next display: SDL's gamepads aren't stopped with this one
    void let_go_of_card();
    bool history_warned = false;
    bool log_input = false;    // BILLY_INPUT_LOG: every change of the buttons
    uint32_t logged = 0;

    // Every controller is played with: the first SDL lists can be a virtual pad or a wheel's base.
    void open_pad(SDL_JoystickID id) {
        for (const Pad& p : pads)
            if (p.id == id) return;
        SDL_Gamepad* pad = SDL_OpenGamepad(id);
        if (!pad) {
            say("controllers: can't open \"%s\": %s", SDL_GetGamepadNameForID(id) ? SDL_GetGamepadNameForID(id) : "?", SDL_GetError());
            return;
        }
        char guid[33]{};
        SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), guid, sizeof guid);
        const char* identity = SDL_GetGamepadSerial(pad);
        std::string key = std::string(guid) + ":s:";
        if (!identity || !*identity) { identity = SDL_GetGamepadName(pad); key = std::string(guid) + ":n:"; }
        // Hex keeps serials/paths safe in the ini format, including #, commas and spaces.
        constexpr char hex[] = "0123456789abcdef";
        if (identity) for (const unsigned char* at = reinterpret_cast<const unsigned char*>(identity); *at; ++at) {
            key += hex[*at >> 4]; key += hex[*at & 15];
        }
        std::vector<std::string> open;
        for (const Pad& existing : pads) open.push_back(existing.key);
        const auto fingerprint = [](const char* path) { return path && *path ? controller_path_fingerprint(path) : std::string(); };
        const std::string path = fingerprint(SDL_GetGamepadPath(pad));
        std::vector<std::string> there;
        int count = 0;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
            for (int i = 0; i < count; ++i)
                if (std::string at = fingerprint(SDL_GetGamepadPathForID(ids[i])); !at.empty()) there.push_back(std::move(at));
            SDL_free(ids);
        }
        key = controller_key(key, path.c_str(), open, last_paths, there);
        if (!path.empty()) last_paths[key] = path;
        Pad entry;
        entry.pad = pad; entry.id = id; entry.key = key;
        entry.faces = pad_faces(pad);
        pads.push_back(std::move(entry));
        remember_chosen();
        const char* name = SDL_GetGamepadName(pad);
        say("controllers: \"%s\" connected (press a button to check it)", name ? name : "a controller");
    }
    // A new mapping can bring other labels.
    void remap_pad(SDL_JoystickID id) {
        for (Pad& p : pads)
            if (p.id == id) p.faces = pad_faces(p.pad);
    }
    void close_pad(SDL_JoystickID id) {
        for (size_t i = 0; i < pads.size(); ++i)
            if (pads[i].id == id) {
                const char* name = SDL_GetGamepadName(pads[i].pad);
                say("controllers: \"%s\" disconnected", name ? name : "the controller");
                SDL_RumbleGamepad(pads[i].pad, 0, 0, 0);
                SDL_CloseGamepad(pads[i].pad);
                pads.erase(pads.begin() + static_cast<std::ptrdiff_t>(i));
                return;
            }
    }
    // One whose removal the system never told of (a hub unplugged, a Bluetooth link dropped as the
    // computer slept) stayed at its place, dead, and its own return got another number.
    void keep_trying_rumble();
    void close_disconnected_pads() {
        for (size_t i = pads.size(); i-- > 0;)
            if (!SDL_GamepadConnected(pads[i].pad)) close_pad(pads[i].id);
    }
    // The controllers chosen by name for a player, for the next start (controller_history.hpp).
    void remember_chosen() {
        if (options.controller_history.empty()) return;
        for (const Pad& pad : pads) {
            const auto at = last_paths.find(pad.key);
            if (at == last_paths.end() || std::find(selected.begin(), selected.end(), pad.key) == selected.end()) continue;
            if (!remember_controller_path(options.controller_history, pad.key, at->second) && !history_warned) {
                history_warned = true;
                say("controllers: which of two alike is whose can't be kept for the next start");
            }
        }
    }
    void open_all_pads() {
        int n = 0;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
            for (int i = 0; i < n; ++i) open_pad(ids[i]);
            SDL_free(ids);
        }
    }
    // The controller at a place (display.hpp, set_player_controllers).
    Pad* pad_at(int place) {
        if (place < 0 || place >= kPlayerPlaces) return nullptr;
        const std::string* key = &selected[static_cast<size_t>(place)];  // (not a copy: a pass asks for each place twice)
        if (*key == "none") return nullptr;
        if (key->empty()) {
            // The automatic places before this one take the first to have joined.
            int automatic = 0;
            for (int before = 0; before < place; ++before)
                if (selected[static_cast<size_t>(before)].empty()) ++automatic;
            for (const std::string& joined_key : joined) {
                if (std::find(selected.begin(), selected.end(), joined_key) != selected.end()) continue;  // somebody's by name
                if (automatic-- == 0) { key = &joined_key; break; }
            }
        }
        if (key->empty()) return nullptr;
        for (Pad& pad : pads) if (pad.key == *key) return &pad;
        return nullptr;
    }

    float pic_x = 0, pic_y = 0, pic_w = 1, pic_h = 1;  // the picture's place, last present
    std::function<bool(const void*)> hook;
    std::function<void(VkCommandBuffer)> overlay;

    // The picture's drawing.
    VkShaderModule vert = VK_NULL_HANDLE, plain = VK_NULL_HANDLE, crt = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkSampler linear = VK_NULL_HANDLE, nearest = VK_NULL_HANDLE;
    VkFormat pipeline_format = VK_FORMAT_UNDEFINED;
    VkPipeline pipelines[4] = {};  // by Look, then those with the player's colours (Picture::brightness and the rest)
    Colours colours;               // ... as set_picture's (record)
    // The passes before the look, and a capture's own target (RGBA8 whatever the window's format) with its pipelines.
    Post post;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;  // (set_pipeline_cache)
    Image shot;
    VkPipeline shot_pipelines[4] = {};

    // What was shown last, for present_again.
    VkImage last_image = VK_NULL_HANDLE;  // null: the uploaded frame
    VkImageView last_view = VK_NULL_HANDLE;
    uint32_t last_w = 0, last_h = 0, last_lines = 0;
    float last_aspect = 4.0f / 3.0f;
    bool shown_any = false;
    FrameTimes times;
    std::string mode_note;  // what fullscreen chose, and why (even_mode)
    // What full screen's mode was last chosen for (fullscreen_on): the display, and its desktop mode
    // then. A window taken to another display (the system's own shortcut, a display unplugged) or a
    // desktop mode changed under it (another refresh rate) has it chosen again.
    SDL_DisplayID mode_display = 0;
    int mode_desk_w = 0, mode_desk_h = 0;
    float mode_desk_hz = 0, mode_desk_density = 0;
    std::chrono::steady_clock::time_point last_new{};  // when the last new picture was presented
    bool counting = false;                            // last_new is set
    void count_new() {  // a new picture was presented
        const auto now = std::chrono::steady_clock::now();
        if (counting) times.add(std::chrono::duration<double, std::milli>(now - last_new).count());
        last_new = now, counting = true;
    }
    // After a present: a picture that didn't reach the screen (minimised, covered so no image came)
    // isn't a frame, and the gap it leaves isn't one either. Counted, the F3 readout and the log's
    // performance reports showed the minimised window's pace, or a stuck acquire's, as frame times.
    void counted(bool shown) {
        if (shown) count_new();
        else counting = false;
    }

    // False when nothing reached the screen (minimised, in the background, no image to be had).
    bool show(VkImage src, VkImageView view, uint32_t sw, uint32_t sh, float aspect, uint32_t lines);

    void make_drawing() {
        vert = module(gpu, kPresentVert, sizeof kPresentVert);
        plain = module(gpu, kPlainFrag, sizeof kPlainFrag);
        crt = module(gpu, kCrtFrag, sizeof kCrtFrag);
        VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 1;
        sli.pBindings = &b;
        check(vkCreateDescriptorSetLayout(gpu.device, &sli, nullptr, &set_layout), "vkCreateDescriptorSetLayout");
        VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &set_layout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pr;
        check(vkCreatePipelineLayout(gpu.device, &pli, nullptr, &layout), "vkCreatePipelineLayout");
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = 1;
        dpi.poolSizeCount = 1;
        dpi.pPoolSizes = &size;
        check(vkCreateDescriptorPool(gpu.device, &dpi, nullptr, &dpool), "vkCreateDescriptorPool");
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = dpool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &set_layout;
        check(vkAllocateDescriptorSets(gpu.device, &ai, &set), "vkAllocateDescriptorSets");
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &linear), "vkCreateSampler");
        sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &nearest), "vkCreateSampler");
    }

    void destroy_pipelines(VkPipeline* four) {
        for (int i = 0; i < 4; ++i) {
            if (four[i]) vkDestroyPipeline(gpu.device, four[i], nullptr);
            four[i] = VK_NULL_HANDLE;
        }
    }

    // The two looks' pipelines, for the format drawn into.
    void make_pipelines(VkFormat format) {
        if (format == pipeline_format) return;
        destroy_pipelines(pipelines);
        pipeline_format = format;
        build_pipelines(format, pipelines);
    }
    // The look's pipeline of `of`, for `format`: those with the player's colours are made when first asked for.
    VkPipeline look_of(VkPipeline* of, VkFormat format) {
        const unsigned which = picture.look == Look::crt ? 1 : 0;
        if (colours.any && !of[2]) build_pipelines(format, of + 2, true);
        return of[which + (colours.any ? 2u : 0u)];
    }
    void build_pipelines(VkFormat format, VkPipeline* out, bool graded = false) {
        VkPipelineShaderStageCreateInfo stages[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                  {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vert;
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].pName = "main";
        const VkBool32 constant = graded;
        const VkSpecializationMapEntry entry{0, 0, sizeof constant};
        const VkSpecializationInfo constants{1, &entry, sizeof constant, &constant};
        stages[1].pSpecializationInfo = &constants;
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState att{};
        att.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &att;
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = 1;
        ri.pColorAttachmentFormats = &format;
        VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
        pci.stageCount = 2;
        pci.pStages = stages;
        pci.pVertexInputState = &vi;
        pci.pInputAssemblyState = &ia;
        pci.pViewportState = &vp;
        pci.pRasterizationState = &rs;
        pci.pMultisampleState = &ms;
        pci.pColorBlendState = &cb;
        pci.pDynamicState = &ds;
        pci.layout = layout;
        const VkShaderModule frags[2] = {plain, crt};
        for (int i = 0; i < 2; ++i) {
            stages[1].module = frags[i];
            check(vkCreateGraphicsPipelines(gpu.device, pipeline_cache, 1, &pci, nullptr, &out[i]), "vkCreateGraphicsPipelines");
        }
    }

    void destroy_views() {
        for (VkImageView v : swap_views) vkDestroyImageView(gpu.device, v, nullptr);
        swap_views.clear();
    }

    // A picture that didn't reach the window, for the log.
    bool not_shown(const char* why) {
        if (const std::string said = watch.missed(std::chrono::steady_clock::now(), why); !said.empty()) say("display: %s", said.c_str());
        return false;
    }
    // Waits for `fences` (some of `presented`) to be signalled: false, and the fences no longer used,
    // if they aren't within a second (a driver that never signals them).
    bool wait_presented(const VkFence* fences, uint32_t n) {
        if (!present_fences || n == 0) return false;
        const VkResult r = vkWaitForFences(gpu.device, n, fences, VK_TRUE, 1'000'000'000);
        if (r == VK_SUCCESS) return true;
        if (r == VK_ERROR_DEVICE_LOST) return false;  // (no present will end; the next call that draws says it)
        if (r != VK_TIMEOUT) check(r, "vkWaitForFences");
        present_fences = false;
        say("display: a present's fence never came: presents are no longer fenced");
        return false;
    }
    // Every present done with its semaphores (before they or the swapchain go).
    void wait_all_presented() { wait_presented(presented.data(), uint32_t(presented.size())); }
    // One signalled fence for each of `n` images.
    void make_present_fences(size_t n) {
        if (!present_fences) return;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        for (; presented.size() > n; presented.pop_back()) vkDestroyFence(gpu.device, presented.back(), nullptr);
        while (presented.size() < n) check(vkCreateFence(gpu.device, &fi, nullptr, &presented.emplace_back()), "vkCreateFence");
    }

    // Whether an answer means that the window's surface is gone. A swapchain that can't be made for an
    // Android native surface that is going away is refused with either of two others.
    static bool surface_gone(VkResult r) {
#if defined(QILIN_ANDROID)
        if (r == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR || r == VK_ERROR_INITIALIZATION_FAILED) return true;
#endif
        return r == VK_ERROR_SURFACE_LOST_KHR;
    }

    // The window's surface is gone (the display driver restarted, the window
    // moved to a display another adapter drives, an Android app back from the
    // background): a new one, and a swapchain on it at the next present.
    // There may be none to be had yet: `surface` is null until there is
    // (build_swapchain asks again at each picture).
    void recreate_surface() {
#if defined(QILIN_ANDROID)
        if (!native_surface(window)) {  // (the app isn't in front: nothing to make one for, and no failure)
            drop_surface();
            return;
        }
#endif
        const SurfaceLoss::Next next = surface_loss.lost(std::chrono::steady_clock::now());
        if (next == SurfaceLoss::Next::give_up)
            die("the window's Vulkan surface is lost again and again, for half a minute: the display driver may have stopped");
        if (next == SurfaceLoss::Next::wait) std::this_thread::sleep_for(std::chrono::milliseconds(100));  // (the display needs its time)
        drop_surface();
#if defined(QILIN_IOS)
        surface = make_metal_surface(gpu.instance, window);
#else
        g_surface_replaced.store(false);  // (the one it is made on)
        if (!SDL_Vulkan_CreateSurface(window, gpu.instance, nullptr, &surface)) {
            surface = VK_NULL_HANDLE;
            if (surface_loss.losses() == 1) say("the window's surface can't be made yet: %s", SDL_GetError());
            return;
        }
#endif
#if defined(QILIN_ANDROID)
        surface_stale = false;
#endif
        VkBool32 can = VK_FALSE;
        const VkResult asked = vkGetPhysicalDeviceSurfaceSupportKHR(gpu.physical, gpu.family, surface, &can);
        if (surface_gone(asked)) {  // (gone again already, as when an app is left while it comes back: asked for at the next picture)
            vkDestroySurfaceKHR(gpu.instance, surface, nullptr);
            surface = VK_NULL_HANDLE;
            return;
        }
        check(asked, "vkGetPhysicalDeviceSurfaceSupportKHR");
        if (!can) die("%s can't show the window any more (it is on a display another graphics adapter drives?)", gpu.name.c_str());
        if (surface_loss.losses() <= 5) say("the window's surface was lost: made again");
        else if (surface_loss.losses() == 6) say("the window's surface keeps being lost: tried for half a minute");
    }
    void drop_surface() {
        vkDeviceWaitIdle(gpu.device);
        wait_all_presented();
        destroy_views();
        if (swapchain) vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
        if (surface) vkDestroySurfaceKHR(gpu.instance, surface, nullptr);
        surface = VK_NULL_HANDLE;
        need_rebuild = true, rebuild_why = "its surface was lost";
        waitable_id = 0;
    }

    // Minimised, nothing is shown and a present returns at once: wait as a
    // 59.94 Hz display would, so the main loop doesn't spin (the menu, and
    // pictures between frames, are otherwise paced by the display).
    void wait_hidden() {
        constexpr auto kPeriod = std::chrono::nanoseconds(16'683'350);
        const auto now = std::chrono::steady_clock::now();
        // (After a stall, the next wait is a period from now: missed periods aren't caught up. Up to
        // four of them were, each present returning at once, the main loop spinning through them.)
        hidden_next += kPeriod;
        if (hidden_next <= now) hidden_next = now + kPeriod;
        std::this_thread::sleep_until(hidden_next);
    }

    void build_swapchain() {
#if defined(QILIN_ANDROID)
        const bool stale = surface_stale;
#else
        constexpr bool stale = false;
#endif
        if (!surface || stale) {
            recreate_surface();
            if (!surface) return;
        }
        const VkExtent2D had = swapchain ? extent : VkExtent2D{};
        vkDeviceWaitIdle(gpu.device);
        VkSurfaceCapabilitiesKHR caps;
        // A surface lost here (the window moved to a display another adapter drives, which asks for
        // this rebuild) is made again, as one lost at a present is; the swapchain follows next time.
        const VkResult asked = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu.physical, surface, &caps);
        if (surface_gone(asked)) return recreate_surface();
        check(asked, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        // Nothing offered for a window that was drawn in before: its display was unplugged, or the driver is
        // being changed. Asked again as for a lost surface, for as long; it ended the game.
        const bool shown_before = swap_format != VK_FORMAT_UNDEFINED;
        if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
            if (shown_before) return recreate_surface();
            die("the window's surface can't be drawn into");
        }
        // The surface's formats (and below, its present modes): lost meanwhile, it is made again as
        // above; a list that changed under the call is read again (detail::enumerate). Neither was
        // looked at. The format first, minimised or not: it doesn't depend on the size, and a game
        // started minimised gave the settings menu VK_FORMAT_UNDEFINED to make its pipeline for.
        std::vector<VkSurfaceFormatKHR> formats;
        const VkResult listed = detail::enumerate(formats, [&](uint32_t* count, VkSurfaceFormatKHR* out) {
            return vkGetPhysicalDeviceSurfaceFormatsKHR(gpu.physical, surface, count, out);
        });
        if (surface_gone(listed)) return recreate_surface();
        check(listed, "vkGetPhysicalDeviceSurfaceFormatsKHR");
        const VkSurfaceFormatKHR chosen = choose_surface_format(formats);
        // (None at all was said as "the GPU can't use format 0", which named nothing a player could act on.)
        if (chosen.format == VK_FORMAT_UNDEFINED && shown_before) {
            if (surface_loss.losses() <= 1) say("the window offers no pixel format just now: tried again");
            return recreate_surface();
        }
        if (chosen.format == VK_FORMAT_UNDEFINED)
            die("the window's surface offers no pixel format to draw in (%zu listed): the graphics driver may need updating", formats.size());
        swap_format = chosen.format;
        need_format(gpu, swap_format, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, "the window's pixel format");
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        // The surface's own size, or where it leaves that to the swapchain (Wayland), the window's
        // within the sizes the surface takes (none still none: minimised).
        const auto within = [](int v, uint32_t least, uint32_t most) { return v <= 0 ? 0u : std::clamp(static_cast<uint32_t>(v), least, most); };
        extent = caps.currentExtent.width != 0xFFFFFFFFu
                     ? caps.currentExtent
                     : VkExtent2D{within(w, caps.minImageExtent.width, caps.maxImageExtent.width),
                                  within(h, caps.minImageExtent.height, caps.maxImageExtent.height)};
        if (extent.width == 0 || extent.height == 0) return;  // minimised
        std::vector<VkPresentModeKHR> modes;
        const VkResult moded = detail::enumerate(modes, [&](uint32_t* count, VkPresentModeKHR* out) {
            return vkGetPhysicalDeviceSurfacePresentModesKHR(gpu.physical, surface, count, out);
        });
        if (surface_gone(moded)) return recreate_surface();
        check(moded, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        const VkPresentModeKHR mode = present_mode(modes, picture.vsync, picture.variable_refresh);
        vsync_built = picture.vsync, vrr_built = picture.variable_refresh;
        VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        sci.surface = surface;
        // One more than the least, and three at least for mailbox: with two, the one being shown and
        // the one queued, there is none to draw the next picture into and mailbox waits as FIFO does.
        const uint32_t least = std::max(caps.minImageCount + 1, mode == VK_PRESENT_MODE_MAILBOX_KHR ? 3u : 2u);
        sci.minImageCount = std::min(least, caps.maxImageCount ? caps.maxImageCount : 8u);
        sci.imageFormat = chosen.format;
        sci.imageColorSpace = chosen.colorSpace;
        sci.imageExtent = extent;
        sci.imageArrayLayers = 1;
        sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        // Android's compositor turns the picture to the screen (an identity
        // pre-transform): the game doesn't draw it rotated, and with the
        // surface's own currentTransform (a phone's 90 degrees in landscape)
        // it was shown sideways and stretched. The desktops' is identity.
        sci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                                                                               : caps.currentTransform;
        // A pre-transform other than the surface's own makes Android answer every acquire and
        // present with VK_SUBOPTIMAL_KHR: it is what is wanted, so that answer asks for no
        // rebuild (each one waits for the GPU: three hitches after every rotation or resume).
        if (sci.preTransform != caps.currentTransform) suboptimal_rebuilds = 3;
        // Android gives a turned surface's size as the screen's own (a phone's
        // portrait) way round: drawn unturned, the images are the window's way
        // round (landscape), or the compositor squeezes a portrait picture into
        // the landscape window. Which way the window is decides, so a system that
        // already gives it turned is left as it is.
        constexpr VkSurfaceTransformFlagsKHR kTurned = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR |
                                                       VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR |
                                                       VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR;
        if (sci.preTransform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR && (caps.currentTransform & kTurned) && w > 0 && h > 0 &&
            (w > h) != (extent.width > extent.height) && extent.height <= caps.maxImageExtent.width &&
            extent.width <= caps.maxImageExtent.height)
            std::swap(extent.width, extent.height), sci.imageExtent = extent;
        // Opaque, where the surface has it (not every one does: some Android ones only inherit).
        sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
            for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                                                  VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
                if (caps.supportedCompositeAlpha & a) {
                    sci.compositeAlpha = a;
                    break;
                }
        sci.presentMode = mode;
        sci.clipped = VK_TRUE;
        sci.oldSwapchain = swapchain;
        VkSwapchainKHR next;
        const VkResult made = vkCreateSwapchainKHR(gpu.device, &sci, nullptr, &next);
        // Some drivers refuse one for a moment on a desktop too: while the screen changes mode, another
        // program holds it full screen, or the card's memory is full. The old one is retired all the
        // same (it goes there); tried again at the next pictures, for as long as a lost surface is.
        const bool refused = made == VK_ERROR_INITIALIZATION_FAILED || made == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR ||
                             made == VK_ERROR_OUT_OF_DEVICE_MEMORY || made == VK_ERROR_OUT_OF_HOST_MEMORY;
        if (surface_gone(made) || refused) {
            if (refused && surface_loss.losses() <= 1) say("the window's images were refused (%s): tried again", result_name(made));
            return recreate_surface();
        }
        check(made, "vkCreateSwapchainKHR");
        wait_all_presented();  // (the old swapchain's presents, and the semaphores they wait on)
        destroy_views();
        if (swapchain) vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);
        swapchain = next;
        check(detail::enumerate(swap_images, [&](uint32_t* count, VkImage* out) { return vkGetSwapchainImagesKHR(gpu.device, swapchain, count, out); }),
              "vkGetSwapchainImagesKHR");
        const uint32_t n = uint32_t(swap_images.size());
        for (VkImage im : swap_images) {
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = im;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = swap_format;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView v;
            check(vkCreateImageView(gpu.device, &vci, nullptr, &v), "vkCreateImageView");
            swap_views.push_back(v);
        }
        for (VkSemaphore s : rendered) vkDestroySemaphore(gpu.device, s, nullptr);
        rendered.resize(n);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (auto& s : rendered) check(vkCreateSemaphore(gpu.device, &si, nullptr, &s), "vkCreateSemaphore");
        make_present_fences(n);
        make_pipelines(swap_format);
        need_rebuild = false;
        waitable_id = 0;  // ids belong to a swapchain
        if (had.width == extent.width && had.height == extent.height)
            if (const std::string said = watch.made_again(std::chrono::steady_clock::now(), rebuild_why); !said.empty()) say("display: %s", said.c_str());
        rebuild_why = "it was asked for";
    }

    // The picture's place in a target this size: see Scaling.
    VkRect2D place(VkExtent2D size, float aspect, uint32_t lines) const {
        const float W = float(size.width), H = float(size.height);
        if (picture.scaling == Scaling::stretch) return {{0, 0}, size};
        if (picture.scaling == Scaling::integer && lines) {
            const uint32_t bh = lines, bw = uint32_t(std::lround(lines * aspect));
            // (bw is 0 for a shape under half a pixel across: fitted as below)
            const uint32_t k = bw ? std::min(size.width / bw, size.height / bh) : 0;
            if (k >= 1) return {{int32_t((size.width - bw * k) / 2), int32_t((size.height - bh * k) / 2)}, {bw * k, bh * k}};
        }
        float w = W, h = W / aspect;  // fit, and whole multiples where even 1x doesn't fit
        if (h > H) h = H, w = H * aspect;
        const int32_t x = int32_t((W - w) / 2), y = int32_t((H - h) / 2);
        // (At least a pixel each way: a sliver of a window, or a wide picture in a narrow one, would
        // round to nothing, and a viewport with no width or height isn't allowed.)
        return {{x, y}, {uint32_t(std::max(1L, std::lround(w))), uint32_t(std::max(1L, std::lround(h)))}};
    }

    // Before a frame's commands, with nothing in flight: the passes before the
    // look made ready for this picture and size, and the look's source set.
    void prepare(VkImageView view, uint32_t sw, uint32_t sh, VkExtent2D dst_size, float aspect, uint32_t lines) {
        const VkRect2D r = place(dst_size, aspect, lines);
        // FSR where the picture is shown larger than it is: at whole multiples its pixels are the point.
        // Larger both ways, not one: stretched into a window wider and less tall than the render (3x's
        // 1920x1440 in 1920x1080), EASU was asked to shrink the height, which it isn't made for (its
        // edges ring), where the plain filter does that well.
        const bool fsr = picture.fsr && picture.scaling != Scaling::integer && r.extent.width >= sw && r.extent.height >= sh &&
                         (r.extent.width > sw || r.extent.height > sh);
        const Post::Result shown = post.prepare(view, sw, sh, picture.smaa, fsr, r.extent.width, r.extent.height, picture.sharpness);
        VkDescriptorImageInfo ii{picture.smooth || picture.look == Look::crt ? linear : nearest, shown.view,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr.dstSet = set;
        wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = &ii;
        vkUpdateDescriptorSets(gpu.device, 1, &wr, 0, nullptr);
    }

    // Record: the source ready to sample (uploading the frame if it's ours),
    // the passes on it, then the drawing into dst, left in final_layout.
    void record(VkImage dst, VkImageView dst_view, VkExtent2D dst_size, VkImageLayout final_layout, float aspect, uint32_t lines,
                VkImage src, VkPipeline look, bool with_overlay) {
        if (src == VK_NULL_HANDLE) {
            transition(cmd, frame.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {frame.width, frame.height, 1};
            vkCmdCopyBufferToImage(cmd, staging.buffer, frame.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            transition(cmd, frame.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        } else {  // drawn by the caller: wait for it
            transition(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        post.record(cmd);
        transition(cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = dst_view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, dst_size};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color;
        vkCmdBeginRendering(cmd, &ri);
        const VkRect2D r = place(dst_size, aspect, lines);
        pic_x = float(r.offset.x), pic_y = float(r.offset.y), pic_w = float(r.extent.width), pic_h = float(r.extent.height);
        const VkViewport vp{pic_x, pic_y, pic_w, pic_h, 0, 1};
        const VkRect2D whole{{0, 0}, dst_size};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &whole);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, look);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        Push p{{lines ? float(std::lround(lines * aspect)) : pic_w, lines ? float(lines) : pic_h}, picture.scanlines, picture.mask, {}, colours.power};
        for (size_t i = 0; i < 3; ++i)
            for (size_t j = 0; j < 4; ++j) p.rows[i][j] = colours.rows[i][j];
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        if (overlay && with_overlay) {
            const VkViewport full{0, 0, float(dst_size.width), float(dst_size.height), 0, 1};
            vkCmdSetViewport(cmd, 0, 1, &full);
            overlay(cmd);
        }
        vkCmdEndRendering(cmd);
        transition(cmd, dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, final_layout);
        if (src != VK_NULL_HANDLE)  // back as the caller gave it
            transition(cmd, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    }
};

VkSurfaceFormatKHR choose_surface_format(const std::vector<VkSurfaceFormatKHR>& formats) {
    const auto rank = [](const VkSurfaceFormatKHR& f) {
        if (f.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) return 0;
        switch (f.format) {
            case VK_FORMAT_UNDEFINED: return -1;  // (among others: none at all)
            case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_R8G8B8A8_UNORM: return 4;
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return 3;
            case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return 1;  // (pale)
            default: return 2;
        }
    };
    // A single UNDEFINED is the surface leaving the format to the program (Vulkan 1.0's drivers, some
    // old Android ones): 8-bit UNORM, as is wanted. Taken as a format, it was "no pixel format".
    if (formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED) return {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    VkSurfaceFormatKHR chosen{VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    int best = -1;
    for (const VkSurfaceFormatKHR& f : formats)
        if (const int r = rank(f); r > best || (r == best && r == 4)) chosen = f, best = r;  // (8-bit: the last listed, as before)
    return chosen;
}

VkPresentModeKHR present_mode(const std::vector<VkPresentModeKHR>& modes, bool vsync, bool variable_refresh) {
    const auto has = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
    if (vsync) return VK_PRESENT_MODE_FIFO_KHR;  // (every driver has it; a variable-refresh display follows it)
    // Off on a variable-refresh display: immediate, which keeps the display following each picture
    // (mailbox turns that off on the desktop drivers, the display back at its fixed rate and frames
    // shown unevenly). Otherwise mailbox, which doesn't tear, else immediate.
    if (variable_refresh && has(VK_PRESENT_MODE_IMMEDIATE_KHR)) return VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (has(VK_PRESENT_MODE_MAILBOX_KHR)) return VK_PRESENT_MODE_MAILBOX_KHR;
    if (has(VK_PRESENT_MODE_IMMEDIATE_KHR)) return VK_PRESENT_MODE_IMMEDIATE_KHR;
    return VK_PRESENT_MODE_FIFO_KHR;
}

bool use_controller_db(const char* folder) {
    if (!folder) return false;
    const std::string path = std::string(folder) + "gamecontrollerdb.txt";
    SDL_PathInfo info{};
    if (!SDL_GetPathInfo(path.c_str(), &info)) return false;
    // (SDL reads it whole; the community's list of every controller is under 1 MB.)
    if (info.type != SDL_PATHTYPE_FILE || info.size > (16u << 20)) {
        say("controllers: %s isn't a list of controllers (a folder, or far too large): left alone", path.c_str());
        return false;
    }
    if (SDL_getenv("SDL_GAMECONTROLLERCONFIG_FILE")) return true;  // (the environment's, which SDL reads itself)
    // Saved by Notepad as "Unicode" (UTF-16) SDL finds no layout in it, and a UTF-8 mark at its beginning loses the
    // first one: such a file's lines for this system are handed over as text.
    size_t size = 0;
    if (void* const bytes = SDL_LoadFile(path.c_str(), &size)) {
        const std::string_view text(static_cast<const char*>(bytes), size);
        std::string layouts;
        if (text.starts_with("\xFF\xFE") || text.starts_with("\xFE\xFF") || text.starts_with("\xEF\xBB\xBF")) {
            const std::string plain = text_as_utf8(text), here = std::string("platform:") + SDL_GetPlatform() + ",";
            for (size_t at = 0, end; at < plain.size(); at = end + 1) {
                end = std::min(plain.find('\n', at), plain.size());
                if (const std::string_view line = std::string_view(plain).substr(at, end - at); line.find(here) != line.npos) (layouts += line) += '\n';
            }
        }
        SDL_free(bytes);
        if (!layouts.empty()) {
            SDL_SetHint(SDL_HINT_GAMECONTROLLERCONFIG, layouts.c_str());
            say("controllers: layouts from %s too", path.c_str());
            return true;
        }
    }
    SDL_SetHint(SDL_HINT_GAMECONTROLLERCONFIG_FILE, path.c_str());
    say("controllers: layouts from %s too", path.c_str());
    return true;
}

std::string controller_key(const std::string& family, const char* path, const std::vector<std::string>& open,
                           const std::map<std::string, std::string>& last_paths, const std::vector<std::string>& there) {
    const auto unused = [&](const std::string& key) { return std::find(open.begin(), open.end(), key) == open.end(); };
    const std::string numbered = family + ":";
    if (path && *path)
        for (const auto& [key, last] : last_paths)
            if (last == path && key.starts_with(numbered) && unused(key)) return key;
    for (unsigned index = 0;; ++index) {
        std::string key = numbered + std::to_string(index);
        if (!unused(key)) continue;
        if (const auto last = last_paths.find(key); last != last_paths.end() && (!path || last->second != path) &&
                                                    std::find(there.begin(), there.end(), last->second) != there.end())
            continue;  // (its own controller is there, not opened yet)
        return key;
    }
}

// (Steam's game mode shows every window over the whole screen: a smaller one was drawn small and enlarged,
// blurred. The game starts full screen there.)
Display::Display(const Options& options) : impl_(std::make_unique<Impl>()) {
#if defined(QILIN_ANDROID)
    const bool full_screen = true;  // the whole screen, always: the phone's own bars lay over the picture otherwise
#else
    [[maybe_unused]] const bool full_screen = options.fullscreen || steam_game_mode();
#endif
    Impl& d = *impl_;
    d.options = options;
    d.picture = options.picture, d.colours = colours_of(d.picture);
    if (options.headless) {
        d.gpu = Gpu::create({}, false);
        d.target = Image::create(d.gpu, options.width, options.height, kFrameFormat,
                                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    } else {
        driver_ahead::begin();  // (loaded while the window is made)
        // Controllers work whichever window has the focus (the game is often
        // started from a console, which may keep it).
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        use_controller_db(SDL_GetBasePath());
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) die("SDL can't start: %s", SDL_GetError());
        d.log_input = std::getenv("BILLY_INPUT_LOG") != nullptr;
        list_controllers();
#if defined(__linux__) && !defined(__ANDROID__)
        for (const std::string& name : refused_pads())
            say("controllers: \"%s\" is connected, but this account may not read it, so it isn't used; the steam-devices package has the udev "
                "rules that allow it", name.c_str());
#endif
        d.last_paths = load_controller_paths(options.controller_history);
        if (auto kept = std::exchange(Impl::kept_pads(), std::nullopt)) {
            SDL_QuitSubSystem(SDL_INIT_GAMEPAD);  // (counted twice now: once is this display's)
            d.pads = std::move(kept->pads), d.joined = std::move(kept->joined), d.last_paths = std::move(kept->last_paths);
            d.selected = std::move(kept->selected);
        }
        d.open_all_pads();  // those already connected (not only the ones SDL announces later)
        const SDL_DisplayID on = display_named(options.monitor);
        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, options.title);
        // A size remembered from a larger display (or one since unplugged) kept inside this one's usable
        // area, the shape kept: a window taller than the screen opened with its title bar out of reach.
        uint32_t width = std::max<uint32_t>(options.width, 160), height = std::max<uint32_t>(options.height, 120);
        if (SDL_Rect usable{}; SDL_GetDisplayUsableBounds(on, &usable) && usable.w > 0 && usable.h > 0) {
            const int room = usable.h > 240 ? usable.h - 48 : usable.h;  // (the title bar's, above the window's own size)
            const double k = std::min({1.0, double(usable.w) / double(width), double(room) / double(height)});
            width = std::max<uint32_t>(160, uint32_t(double(width) * k)), height = std::max<uint32_t>(120, uint32_t(double(height) * k));
        }
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height);
        // Where it was last left, if its title bar can still be reached there and the monitor setting
        // doesn't name another display; else centred on the display.
        bool placed = false;
        if (options.x != Options::kCentered && options.y != Options::kCentered) {
            const SDL_Rect at{options.x, options.y, int(width), int(height)};
            const SDL_DisplayID over = SDL_GetDisplayForRect(&at);
            SDL_Rect usable{};
            placed = over != 0 && (options.monitor.empty() || over == on) && SDL_GetDisplayUsableBounds(over, &usable) &&
                     place_reachable(options.x, options.y, int(width), {usable.x, usable.y, usable.w, usable.h});
        }
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, placed ? options.x : int(SDL_WINDOWPOS_CENTERED_DISPLAY(on)));
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, placed ? options.y : int(SDL_WINDOWPOS_CENTERED_DISPLAY(on)));
#if defined(QILIN_IOS)
        // The whole screen, always (the status bar hidden with it), its
        // surface from a Metal layer (make_metal_surface).
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_METAL_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);
#else
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, full_screen);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_MAXIMIZED_BOOLEAN, options.maximized && !full_screen);
#endif
        d.window = SDL_CreateWindowWithProperties(props);
#if defined(QILIN_ANDROID)
        // (SDL waits for the app to be in front, but its native surface can go between that and the
        // window: a few more tries, each waiting so again.)
        for (int tries = 0; !d.window && tries < 100; ++tries) SDL_Delay(50), d.window = SDL_CreateWindowWithProperties(props);
#endif
        SDL_DestroyProperties(props);
        if (!d.window) die("can't open a window: %s", SDL_GetError());
        d.loop_thread = std::this_thread::get_id();
        d.app_watched = SDL_AddEventWatch(Impl::app_event_watch, &d);
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)
        // No smaller than half the console's picture: in a window dragged down to a few pixels the
        // settings menu couldn't be used, and there was nothing to see.
        SDL_SetWindowMinimumSize(d.window, 320, 240);
#endif
        d.cursor_activity_at = SDL_GetTicks();
#if defined(QILIN_IOS)
        static const char* const ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
        d.gpu = Gpu::create(ext, true, make_metal_surface, d.window, &d.surface);
#else
        Uint32 n = 0;
        const char* const* ext = SDL_Vulkan_GetInstanceExtensions(&n);
        if (!ext) die("SDL has no Vulkan surface support here: %s", SDL_GetError());
        driver_ahead::wait();
        d.gpu = Gpu::create(std::span(ext, n), true, make_sdl_surface, d.window, &d.surface);
#endif
    }
    need_format(d.gpu, kFrameFormat, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT,
                "frames");
    d.make_drawing();
    d.post.create(d.gpu);
    d.present_fences = d.window && d.gpu.present_fences;
    if (d.window) d.build_swapchain();
    else d.make_pipelines(kFrameFormat);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = d.gpu.family;
    check(vkCreateCommandPool(d.gpu.device, &pci, nullptr, &d.pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = d.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(d.gpu.device, &cai, &d.cmd), "vkAllocateCommandBuffers");
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    check(vkCreateSemaphore(d.gpu.device, &si, nullptr, &d.acquired), "vkCreateSemaphore");
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(d.gpu.device, &fi, nullptr, &d.done), "vkCreateFence");
#if !defined(QILIN_IOS)  // (iPadOS: the whole screen, always)
    if (d.window && full_screen) set_fullscreen(true);  // created borderless: now the mode that shows frames evenly
#endif
}

// Everything of the graphics device, and it: the window stays.
void Display::Impl::let_go_of_card() {
    Impl& d = *this;
    if (d.gpu.device) {
        vkDeviceWaitIdle(d.gpu.device);
        d.staging.destroy(d.gpu);
        d.frame.destroy(d.gpu);
        d.target.destroy(d.gpu);
        d.shot.destroy(d.gpu);
        d.post.destroy();
        d.destroy_pipelines(d.pipelines);
        d.destroy_pipelines(d.shot_pipelines);
        vkDestroySampler(d.gpu.device, d.linear, nullptr);
        vkDestroySampler(d.gpu.device, d.nearest, nullptr);
        vkDestroyDescriptorPool(d.gpu.device, d.dpool, nullptr);
        vkDestroyPipelineLayout(d.gpu.device, d.layout, nullptr);
        vkDestroyDescriptorSetLayout(d.gpu.device, d.set_layout, nullptr);
        for (VkShaderModule m : {d.vert, d.plain, d.crt}) vkDestroyShaderModule(d.gpu.device, m, nullptr);
        d.wait_all_presented();
        for (VkFence f : d.presented) vkDestroyFence(d.gpu.device, f, nullptr);
        for (VkSemaphore s : d.rendered) vkDestroySemaphore(d.gpu.device, s, nullptr);
        vkDestroySemaphore(d.gpu.device, d.acquired, nullptr);
        vkDestroyFence(d.gpu.device, d.done, nullptr);
        vkDestroyCommandPool(d.gpu.device, d.pool, nullptr);
        d.destroy_views();
        if (d.swapchain) vkDestroySwapchainKHR(d.gpu.device, d.swapchain, nullptr);
    }
    if (d.surface) vkDestroySurfaceKHR(d.gpu.instance, d.surface, nullptr);
    d.surface = VK_NULL_HANDLE;
#if defined(QILIN_IOS)
    if (g_metal_view) SDL_Metal_DestroyView(g_metal_view);
    g_metal_view = nullptr;
#endif
    d.gpu.destroy();
}

Display::~Display() {
    Impl& d = *impl_;
    if (d.app_watched) SDL_RemoveEventWatch(Impl::app_event_watch, &d);
    d.let_go_of_card();
    while (!d.pads.empty()) d.close_pad(d.pads.back().id);
    if (d.window) {
        if (d.live_watch) SDL_RemoveEventWatch(d.live_watch, &d);
        d.show_idle_cursor(false);
        SDL_DestroyWindow(d.window);
        // Only what this display started: SDL_Quit would also end the sound
        // output's audio subsystem, which it owns and quits itself.
        SDL_QuitSubSystem(d.pads_left ? SDL_INIT_VIDEO : SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    }
}

bool Display::poll() {
    Impl& d = *impl_;
    if (!d.window) return true;
    d.menu_pad_buttons = 0;
    for (Impl::Pad& pad : d.pads) pad.menu_tapped = pad.tapped = 0, pad.trigger_peak_l = pad.trigger_peak_r = 0;
    d.menu_mouse_buttons = 0;
    d.tapped_keys.fill(false);
    SDL_MouseButtonFlags mouse_pressed = 0;
    const SDL_WindowID keyboard_window = SDL_GetWindowID(d.window);
    bool accepts_keys = focused();
    SDL_Event e;
    const SDL_WindowID window_id = SDL_GetWindowID(d.window);
    [[maybe_unused]] bool rechoose_mode = false;
    while (SDL_PollEvent(&e)) {
        if (!accepts_event(e, window_id)) continue;
        if ((e.type == SDL_EVENT_MOUSE_MOTION && (e.motion.xrel != 0 || e.motion.yrel != 0)) ||
            e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP ||
            e.type == SDL_EVENT_MOUSE_WHEEL || e.type == SDL_EVENT_WINDOW_MOUSE_ENTER ||
            e.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
            d.cursor_activity();
        if (e.type == SDL_EVENT_WILL_ENTER_BACKGROUND || e.type == SDL_EVENT_DID_ENTER_BACKGROUND ||
            (e.type == SDL_EVENT_WINDOW_FOCUS_LOST && e.window.windowID == keyboard_window)) {
            d.tapped_keys.fill(false);
            d.menu_mouse_buttons = 0;
            mouse_pressed = 0;
            for (Impl::Pad& pad : d.pads) pad.menu_tapped = pad.tapped = 0, pad.trigger_peak_l = pad.trigger_peak_r = 0;
            accepts_keys = false;
        } else if (e.type == SDL_EVENT_DID_ENTER_FOREGROUND ||
                   (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED && e.window.windowID == keyboard_window)) {
            accepts_keys = focused();
        }
        if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return false;
        // A new size, or a display with another mode or scale (moved, or changed under it): a new swapchain.
        if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED || e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED ||
            e.type == SDL_EVENT_WINDOW_RESTORED || e.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED)
            d.need_rebuild = true, d.suboptimal_rebuilds = 0;
        if (e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED || e.type == SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED) rechoose_mode = true;
        if (e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN || e.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) d.fullscreen_changed = true;
        if (e.type == SDL_EVENT_JOYSTICK_ADDED && !SDL_IsGamepad(e.jdevice.which)) list_controllers();  // say why it isn't used
        if (e.type == SDL_EVENT_GAMEPAD_ADDED) d.close_disconnected_pads(), d.open_pad(e.gdevice.which);
        if (e.type == SDL_EVENT_GAMEPAD_REMOVED) d.close_pad(e.gdevice.which);
        if (e.type == SDL_EVENT_GAMEPAD_REMAPPED) d.remap_pad(e.gdevice.which);
        const bool local_key = (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) &&
            e.key.windowID == keyboard_window && e.key.scancode > SDL_SCANCODE_UNKNOWN && e.key.scancode < SDL_SCANCODE_COUNT;
        // A non-repeating down starts a new press even if focus changes hid
        // the preceding release. Repeats keep the original press's owner.
        if (local_key && (e.type == SDL_EVENT_KEY_UP || !e.key.repeat))
            d.consumed_keys[e.key.scancode] = false;
        // Full screen, whatever else is going on.
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat &&
            (e.key.key == SDLK_F11 || ((e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER) && (e.key.mod & SDL_KMOD_ALT)))) {
            if (local_key) d.consumed_keys[e.key.scancode] = true;
            set_fullscreen(!fullscreen());
            continue;
        }
        const SDL_MouseButtonFlags mouse_button = [&] {
            if ((e.type != SDL_EVENT_MOUSE_BUTTON_DOWN && e.type != SDL_EVENT_MOUSE_BUTTON_UP) ||
                e.button.windowID != keyboard_window) return SDL_MouseButtonFlags{0};
            switch (e.button.button) {
            case SDL_BUTTON_LEFT: return SDL_BUTTON_LMASK;
            case SDL_BUTTON_RIGHT: return SDL_BUTTON_RMASK;
            case SDL_BUTTON_MIDDLE: return SDL_BUTTON_MMASK;
            default: return SDL_MouseButtonFlags{0};
            }
        }();
        // A press starts fresh, and a release clears any menu ownership.
        d.consumed_mouse &= ~mouse_button;
        if (e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE && e.window.windowID == keyboard_window)
            d.menu_mouse_buttons = 0;
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && accepts_keys) d.menu_mouse_buttons |= mouse_button;
        const bool handled = d.hook && d.hook(&e);
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
            for (Impl::Pad& pad : d.pads) {
                if (pad.id != e.gbutton.which) continue;
                for (const auto& mapping : kGamepadButtons) {
                    if (mapping.sdl != e.gbutton.button) continue;
                    const uint32_t bit = Impl::bit_for(pad, mapping.sdl, mapping.bit);
                    pad.consumed_buttons &= ~bit;
                    if (handled && e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                        pad.consumed_buttons |= bit;
                        if (accepts_keys) pad.menu_tapped |= bit;
                    }
                }
                break;
            }
        }
        if (handled) {
            if (local_key && e.type == SDL_EVENT_KEY_DOWN) d.consumed_keys[e.key.scancode] = true;
            if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) d.consumed_mouse |= mouse_button;
            continue;
        }
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && accepts_keys) mouse_pressed |= mouse_button;
        if (accepts_keys && (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
                             (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
                              (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)))) {
            const SDL_JoystickID which = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ? e.gbutton.which : e.gaxis.which;
            for (Impl::Pad& pad : d.pads) {
                if (pad.id != which) continue;
                if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                    for (const auto& mapping : kGamepadButtons)
                        if (mapping.sdl == e.gbutton.button) pad.tapped |= Impl::bit_for(pad, mapping.sdl, mapping.bit);
                } else {
                    int& peak = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? pad.trigger_peak_l : pad.trigger_peak_r;
                    peak = std::max(peak, static_cast<int>(e.gaxis.value));
                }
                break;
            }
        }
        if (e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE && e.window.windowID == keyboard_window) mouse_pressed = 0;
        // SDL's held state is already up for a press and release in this poll.
        if (local_key && e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && accepts_keys)
            d.tapped_keys[e.key.scancode] = true;
    }
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)
    // Full screen's mode chosen again for the display the window is on now, or for its new desktop
    // mode: it kept the choice made for the old display or refresh rate, and the frames were uneven
    // until full screen was switched off and on.
    if (rechoose_mode && fullscreen()) {
        const SDL_DisplayID now_on = SDL_GetDisplayForWindow(d.window);
        const SDL_DisplayMode* desk = now_on ? SDL_GetDesktopDisplayMode(now_on) : nullptr;
        if (desk && (now_on != d.mode_display || desk->w != d.mode_desk_w || desk->h != d.mode_desk_h ||
                     desk->refresh_rate != d.mode_desk_hz || desk->pixel_density != d.mode_desk_density))
            fullscreen_on(true, now_on);
    }
#endif
    d.update_idle_cursor(focused());
    int key_count = 0;
    const bool* held_keys = SDL_GetKeyboardState(&key_count);
    for (int i = 0; i < SDL_SCANCODE_COUNT; ++i)
        d.game_keys[i] = d.tapped_keys[i] || (held_keys && i < key_count && held_keys[i] && !d.consumed_keys[i]);
    if (!focused()) {  // nothing is held while another window has the focus
        d.buttons = 0;
        for (Impl::Pad& pad : d.pads) pad.analog_held = 0, pad.state = PadState{true, 0, 0, 0, 0, 0, 0, 0};
        rumble_off();
        return true;
    }
    uint32_t b = 0;
    d.close_disconnected_pads();
    d.keep_trying_rumble();
    for (Impl::Pad& pad : d.pads) {
        SDL_Gamepad* p = pad.pad;
        uint32_t held = 0;
        uint32_t physical_buttons = 0;
        for (const auto& m : kGamepadButtons)
            if (SDL_GetGamepadButton(p, m.sdl)) physical_buttons |= Impl::bit_for(pad, m.sdl, m.bit);
        pad.consumed_buttons &= physical_buttons;
        d.menu_pad_buttons |= pad.menu_tapped | pad.consumed_buttons;
        held |= physical_buttons & ~pad.consumed_buttons;
        held |= pad.tapped;  // (SDL's held state may be up again already after a quick tap)
        // A trigger squeezed and let go within the poll: its farthest point, for this poll only. (The
        // farther of that and where it is now: one resting a little in, as worn ones do, read where
        // it rests and the squeeze was lost.)
        const auto trigger = [&](SDL_GamepadAxis axis, int peak) { return std::max(static_cast<int>(SDL_GetGamepadAxis(p, axis)), peak); };
        const int left_trigger = trigger(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, pad.trigger_peak_l);
        const int right_trigger = trigger(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, pad.trigger_peak_r);
        uint32_t analog = 0;
        const auto axis_button = [&](int value, unsigned threshold, uint32_t bit) {
            if (axis_pressed(value, threshold, (pad.analog_held & bit) != 0)) analog |= bit;
        };
        axis_button(left_trigger, d.trigger_threshold, kPadLT);
        axis_button(right_trigger, d.trigger_threshold, kPadRT);
        // Each stick's directions as buttons too (SDL's y runs down).
        const int lx = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTX), ly = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTY);
        const int rx = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHTX), ry = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHTY);
        axis_button(-lx, d.stick_threshold, kPadLSLeft); axis_button(lx, d.stick_threshold, kPadLSRight);
        axis_button(-ly, d.stick_threshold, kPadLSUp); axis_button(ly, d.stick_threshold, kPadLSDown);
        axis_button(-rx, d.stick_threshold, kPadRSLeft); axis_button(rx, d.stick_threshold, kPadRSRight);
        axis_button(-ry, d.stick_threshold, kPadRSUp); axis_button(ry, d.stick_threshold, kPadRSDown);
        pad.analog_held = analog;
        held |= analog;
        const auto unit = [](int v) { return std::clamp(float(v) / 32767.0f, -1.0f, 1.0f); };
        pad.state.connected = true;
        pad.state.buttons = d.pad_filter ? d.pad_filter(pad.id, held) : held;
        pad.state.lx = unit(lx), pad.state.ly = -unit(ly), pad.state.rx = unit(rx), pad.state.ry = -unit(ry);
        pad.state.lt = std::max(unit(left_trigger), 0.0f);
        pad.state.rt = std::max(unit(right_trigger), 0.0f);
        b |= held;
        if (!pad.pressed && held) {
            pad.pressed = true;
            if (std::find(d.joined.begin(), d.joined.end(), pad.key) == d.joined.end()) {
                // A controller new to the game takes the place of one that joined and has gone (its
                // battery flat, its cable out) rather than the next place: player 1 picking up another
                // controller was given port 2, which the game doesn't read alone, and player 1 had
                // none. The one that went, back, joins anew. Places chosen by name are kept.
                const auto gone = std::find_if(d.joined.begin(), d.joined.end(), [&](const std::string& key) {
                    return std::find(d.selected.begin(), d.selected.end(), key) == d.selected.end() &&
                           std::none_of(d.pads.begin(), d.pads.end(), [&](const Impl::Pad& other) { return other.key == key; });
                });
                if (gone != d.joined.end()) *gone = pad.key;
                else d.joined.push_back(pad.key);
            }
            say("controllers: \"%s\" works (buttons 0x%x)", SDL_GetGamepadName(p) ? SDL_GetGamepadName(p) : "the controller", held);
        }
    }
    if (SDL_GetMouseFocus() == d.window && (((SDL_GetMouseState(nullptr, nullptr) & ~d.consumed_mouse) | mouse_pressed) & SDL_BUTTON_LMASK)) b |= kPadClick;
    if (d.log_input && b != d.logged) say("input: buttons 0x%05x", b);
    d.logged = b;
    if (SDL_GetMouseFocus() == d.window)
        d.menu_mouse_buttons |= SDL_GetMouseState(nullptr, nullptr);
    else
        d.menu_mouse_buttons = 0;
    d.buttons = b;
    return true;
}

uint32_t Display::buttons() const { return impl_->buttons; }
uint32_t Display::pad_buttons_for_menu(int place) const {
    const Impl::Pad* p = impl_->pad_at(place);
    return p ? p->state.buttons | p->menu_tapped | p->consumed_buttons : 0;
}
uint32_t Display::buttons_for_menu() const {
    uint32_t buttons = impl_->buttons | impl_->menu_pad_buttons;
    if (impl_->menu_mouse_buttons & SDL_BUTTON_LMASK) buttons |= kPadClick;
    return buttons;
}
int Display::key_code(const char* name) const {
    const SDL_Scancode sc = SDL_GetScancodeFromName(name);
    return sc == SDL_SCANCODE_UNKNOWN ? -1 : static_cast<int>(sc);
}
bool Display::key_down(int code) const {
    int n = 0;
    const bool* k = keys_down(n);
    return k && code >= 0 && code < n && k[code];
}
const bool* Display::keys_down(int& count) const {
    count = focused() ? SDL_SCANCODE_COUNT : 0;
    return count ? impl_->game_keys.data() : nullptr;
}
int Display::joined_pads() const { return static_cast<int>(std::count_if(impl_->pads.begin(), impl_->pads.end(), [](const Impl::Pad& pad) { return pad.pressed; })); }
bool Display::cursor_hidden() const { return impl_->cursor_idle_hidden; }
#if defined(QILIN_IOS)
// The app's only window has the input whenever the app is in front.
bool Display::focused() const { return impl_->window && !impl_->background; }
#else
// (Android's too: the other app in split screen, the notifications and a call's screen take it. The keyboard on the
// screen and the touch controls don't.)
bool Display::focused() const { return impl_->window && !impl_->background && (SDL_GetWindowFlags(impl_->window) & SDL_WINDOW_INPUT_FOCUS); }
#endif
void surface_replaced() { g_surface_replaced.store(true); }
bool Display::take_low_memory() { return impl_->low_memory.exchange(false); }
bool Display::in_background() const { return impl_->background; }
void Display::rest(unsigned ms) {
    Impl& d = *impl_;
    // With a controller open SDL's own wait looks at it (and at every window message) a thousand times a second.
    // Looked at here, every 8 ms; the keyboard, the mouse and the window end the wait at once as ever.
    if (std::none_of(d.pads.begin(), d.pads.end(), [](const Impl::Pad& pad) { return pad.pad != nullptr; })) {
        SDL_WaitEventTimeout(nullptr, int(ms));
        return;
    }
    SDL_SetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "0");
    for (const uint64_t end = SDL_GetTicks() + ms;;) {
        SDL_UpdateGamepads();
        const uint64_t now = SDL_GetTicks();
        if (now >= end || SDL_WaitEventTimeout(nullptr, int(std::min<uint64_t>(end - now, 8)))) break;
    }
    SDL_SetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "1");
}
std::vector<Display::Controller> Display::controllers() const {
    std::vector<Controller> out;
    for (const Impl::Pad& pad : impl_->pads) {
        const char* name = SDL_GetGamepadName(pad.pad);
        out.push_back({pad.key, name ? name : "Controller", pad.id});
    }
    return out;
}
void Display::set_player_controllers(const std::array<std::string, kPlayerPlaces>& identities) {
    if (impl_->selected == identities) return;
    rumble_off();
    impl_->selected = identities;
    impl_->remember_chosen();
}
Display::CardWait Display::wait_for_card(const std::function<bool(unsigned none_yet)>& step) {
    using clock = std::chrono::steady_clock;
    Impl& d = *impl_;
    const bool software = d.gpu.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    d.let_go_of_card();
    const auto from = clock::now();
    auto look = from + std::chrono::seconds(1);  // (a driver starting again needs a moment)
    for (unsigned none = 0;;) {
        if (!poll() || !step(none)) return CardWait::Closed;
        if (clock::now() >= look) {
            if (Gpu::offered(software)) return CardWait::Back;
            if (++none == 1 && d.window)
                SDL_SetWindowTitle(d.window, (std::string(SDL_GetWindowTitle(d.window)) + " (waiting for the graphics driver)").c_str());
            if (!d.window && clock::now() - from > std::chrono::seconds(90)) return CardWait::None;
            look = clock::now() + std::chrono::seconds(1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}
void Display::leave_pads() {
    Impl& d = *impl_;
    if (!d.window || d.pads_left) return;
    rumble_off();
    Impl::KeptPads kept;
    kept.pads = std::exchange(d.pads, {}), kept.joined = std::exchange(d.joined, {}), kept.last_paths = d.last_paths;
    kept.selected = d.selected;
    Impl::kept_pads() = std::move(kept);
    d.pads_left = true;
}
void Display::reset_player_order() { rumble_off(); impl_->joined.clear(); for (auto& pad : impl_->pads) pad.pressed = false; }
bool Display::pad_connected(int place) const { return impl_->pad_at(place) != nullptr; }
std::string Display::player_controller_name(int place) const {
    const Impl::Pad* pad = impl_->pad_at(place);
    const char* name = pad ? SDL_GetGamepadName(pad->pad) : nullptr;
    return name ? name : "Disconnected";
}
std::string Display::player_controller_key(int place) const {
    const Impl::Pad* pad = impl_->pad_at(place);
    return pad ? pad->key : std::string();
}
void Display::set_input_thresholds(unsigned stick, unsigned trigger) {
    impl_->stick_threshold = std::clamp(stick, 5u, 95u);
    impl_->trigger_threshold = std::clamp(trigger, 5u, 95u);
}
void Display::set_rumble_strength(unsigned percent) {
    percent = std::min(percent, 100u);
    if (percent != impl_->rumble_strength) { rumble_off(); impl_->rumble_strength = percent; }
}
PadState Display::pad_state(int place) const {
    const Impl::Pad* p = impl_->pad_at(place);
    if (!p) return {};
    PadState state = p->state;
    state.id = SDL_GetGamepadID(p->pad);
    return state;
}

// SDL's rumble runs for a set time: each call asks for a quarter of a second,
// renewed every 100 ms while it's on, so a program that stops stops the rumble.
void Display::rumble_pad(int place, bool on) {
    auto* pad = impl_->pad_at(place);
    if (!pad || pad->trying_until) return;
    const bool active = on && focused() && impl_->rumble_strength != 0;
    const auto strength = active ? static_cast<Uint16>(65535u * impl_->rumble_strength / 100u) : Uint16{0};
    pad->rumble.update(SDL_GetTicks(), strength, strength,
                       [&](Uint16 low, Uint16 high) { return SDL_RumbleGamepad(pad->pad, low, high, low || high ? 250 : 0); });
}
void Display::rumble_off() {
    rumble_phone(false, 0);
    for (auto& pad : impl_->pads)
        if (pad.rumble.on() && !pad.trying_until) pad.rumble.update(SDL_GetTicks(), 0, 0, [&](Uint16, Uint16) { return SDL_RumbleGamepad(pad.pad, 0, 0, 0); });
}

void Display::try_rumble(int place) {
    const auto* const at = place < 0 ? nullptr : impl_->pad_at(place);
    for (auto& pad : impl_->pads)
        if (place < 0 || &pad == at) pad.trying_until = SDL_GetTicks() + 500;
}
// (Each poll: renewed as rumble_pad does, and stopped at the end, once the controller has taken that.)
void Display::Impl::keep_trying_rumble() {
    const uint64_t now = SDL_GetTicks();
    for (Pad& pad : pads) {
        if (!pad.trying_until) continue;
        const bool active = now < pad.trying_until;
        const auto strength = active ? static_cast<Uint16>(65535u * rumble_strength / 100u) : Uint16{0};
        pad.rumble.update(now, strength, strength,
                          [&](Uint16 low, Uint16 high) { return SDL_RumbleGamepad(pad.pad, low, high, low || high ? 250 : 0); });
        if (!active) pad.trying_until = 0;  // (a stop refused is the next rumble_off's)
    }
}

bool Display::Impl::show(VkImage src, VkImageView view, uint32_t sw, uint32_t sh, float aspect, uint32_t lines) {
    Impl& d = *this;
    last_image = src, last_view = view, last_w = sw, last_h = sh, last_aspect = aspect, last_lines = lines, shown_any = true;
    VkImage dst;
    VkImageView dst_view;
    VkExtent2D dst_size;
    uint32_t index = 0;
    if (d.window) {
        if (d.background) return d.watch.idle(), false;  // iPadOS, Android: nothing drawn in the background
        // Minimised: nothing can be shown, and the swapchain is made again once the window is
        // restored (its event asks for that). Asking for one meanwhile waited for the GPU to go idle
        // and asked the surface for its size and lists, every picture (60 a second) while minimised.
#if defined(QILIN_ANDROID)
        if (g_surface_replaced.exchange(false)) {
            d.surface_stale = true;
            d.need_rebuild = true, d.rebuild_why = "the window has a new surface";
        }
#endif
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)
        if (SDL_GetWindowFlags(d.window) & SDL_WINDOW_MINIMIZED) {
            d.need_rebuild = true;
            d.watch.idle();
            d.wait_hidden();
            return false;
        }
#endif
        if (d.need_rebuild || d.vsync_built != d.picture.vsync || (!d.picture.vsync && d.vrr_built != d.picture.variable_refresh) ||
            !d.swapchain)
            d.build_swapchain();
        if (d.extent.width == 0 || d.extent.height == 0 || !d.swapchain) {  // minimised, or no height (build_swapchain stops at either)
            if (d.surface) d.watch.idle();
            else (void)d.not_shown("the system gives no surface for the window");
            d.wait_hidden();
            return false;
        }
        const auto waited_from = std::chrono::steady_clock::now();
        if (d.gpu.present_wait && d.vsync_built && d.picture.low_latency && d.waitable_id && !d.acquire_stuck) {
            // Bounded: a display that stops refreshing (asleep, covered) only costs 50 ms.
            const VkResult w = vkWaitForPresentKHR(d.gpu.device, d.swapchain, d.waitable_id, 50'000'000);
            if (w == VK_ERROR_OUT_OF_DATE_KHR) {
                d.need_rebuild = true, d.rebuild_why = result_name(w);
                return d.not_shown("the window's images are out of date as soon as they are made");
            }
            if (surface_gone(w)) return d.recreate_surface(), d.not_shown("the window's surface is lost");
            if (w != VK_TIMEOUT && w != VK_SUBOPTIMAL_KHR) check(w, "vkWaitForPresentKHR");
        }
        // Bounded too: a compositor that stops releasing images (a covered window on some
        // Wayland ones, a display asleep) drops this picture instead of stopping the game. Once
        // one has timed out, the next ones only ask (no wait, and no wait for the last present,
        // which isn't shown either) until an image comes again, paced as a minimised window is:
        // the quarter second is paid once, not by every picture (4 a second, the game crawling).
        const VkResult r =
            vkAcquireNextImageKHR(d.gpu.device, d.swapchain, d.acquire_stuck ? 0 : 250'000'000, d.acquired, VK_NULL_HANDLE, &index);
        const bool was_stuck = std::exchange(d.acquire_stuck, r == VK_TIMEOUT || r == VK_NOT_READY);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            d.need_rebuild = true, d.rebuild_why = result_name(r);
            return d.not_shown("the window's images are out of date as soon as they are made");
        }
        if (surface_gone(r)) return d.recreate_surface(), d.not_shown("the window's surface is lost");
        if (d.acquire_stuck) {  // (the semaphore wasn't signalled: nothing to undo)
            if (was_stuck) d.wait_hidden();
            (void)d.not_shown("the display hands no image back to draw in (asleep, or the window covered?)");
            if (d.watch.remake(std::chrono::steady_clock::now())) d.need_rebuild = true, d.rebuild_why = "no image came back";
            return false;
        }
        if (r != VK_SUBOPTIMAL_KHR) check(r, "vkAcquireNextImageKHR");
        // This image's last present done with its semaphore, before it is signalled again (at once:
        // the image came back), and its fence ready for this one.
        if (d.present_fences && d.wait_presented(&d.presented[index], 1)) check(vkResetFences(d.gpu.device, 1, &d.presented[index]), "vkResetFences");
        ++d.present_stats.presents;
        d.present_stats.wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waited_from).count();
        dst = d.swap_images[index];
        dst_view = d.swap_views[index];
        dst_size = d.extent;
    } else {
        dst = d.target.image;
        dst_view = d.target.view;
        dst_size = {d.target.width, d.target.height};
    }
    // The source, through the passes and the sampler the settings ask for
    // (the fence was waited for: the sets aren't in use).
    d.prepare(src ? view : d.frame.view, sw, sh, dst_size, aspect, lines);

    check(vkResetFences(d.gpu.device, 1, &d.done), "vkResetFences");
    check(vkResetCommandBuffer(d.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(d.cmd, &bi), "vkBeginCommandBuffer");
    d.record(dst, dst_view, dst_size, d.window ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aspect,
             lines, src, d.look_of(d.pipelines, d.pipeline_format), true);
    check(vkEndCommandBuffer(d.cmd), "vkEndCommandBuffer");

    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = d.cmd;
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = d.acquired;
    // Only the drawing into the window's image waits for the display to hand it back: the frame's upload,
    // SMAA and FSR before it go ahead. (The image's first transition waits on all commands, and so on this.)
    wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    if (d.window) {
        signal.semaphore = d.rendered[index];
        signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        si.waitSemaphoreInfoCount = 1;
        si.pWaitSemaphoreInfos = &wait;
        si.signalSemaphoreInfoCount = 1;
        si.pSignalSemaphoreInfos = &signal;
    }
    queue_submit(d.gpu, si, d.done);
    if (d.window) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &d.rendered[index];
        pi.swapchainCount = 1;
        pi.pSwapchains = &d.swapchain;
        pi.pImageIndices = &index;
        const uint64_t id = ++d.present_id;
        VkPresentIdKHR pid{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
        pid.swapchainCount = 1;
        pid.pPresentIds = &id;
        if (d.gpu.present_wait) pi.pNext = &pid;
        VkSwapchainPresentFenceInfoEXT fenced{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT};
        if (d.present_fences) {
            fenced.swapchainCount = 1;
            fenced.pFences = &d.presented[index];
            fenced.pNext = pi.pNext;
            pi.pNext = &fenced;
        }
        const VkResult r = vkQueuePresentKHR(d.gpu.queue, &pi);
        if (r != VK_SUCCESS) d.rebuild_why = result_name(r);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) d.need_rebuild = true;
        else if (r == VK_SUBOPTIMAL_KHR) d.need_rebuild = d.suboptimal_rebuilds++ < 3;  // (see suboptimal_rebuilds)
        else if (surface_gone(r)) d.recreate_surface();
        else check(r, "vkQueuePresentKHR");
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return d.not_shown(r == VK_ERROR_OUT_OF_DATE_KHR ? "the window's images are out of date as soon as they are made" : "the window's surface is lost");
        d.waitable_id = id;
        if (const std::string said = d.watch.shown(std::chrono::steady_clock::now()); !said.empty()) say("display: %s", said.c_str());
    }
    return true;
}

bool Display::present(uint32_t width, uint32_t height, const uint8_t* rgba, float aspect, uint32_t lines) {
    Impl& d = *impl_;
    if (d.background) return false;  // iPadOS: no GPU work in the background (not even the upload)
    wait_fence(d.gpu, d.done, "the window's last picture");
    const VkDeviceSize bytes = VkDeviceSize{width} * height * 4;
    if (d.staging.size < bytes) {
        d.staging.destroy(d.gpu);
        d.staging = Buffer::host_visible(d.gpu, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    }
    if (d.frame.width != width || d.frame.height != height) {
        d.frame.destroy(d.gpu);
        d.frame = Image::create(d.gpu, width, height, kFrameFormat, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    }
    std::memcpy(d.staging.mapped, rgba, bytes);
    const bool shown = d.show(VK_NULL_HANDLE, VK_NULL_HANDLE, width, height, aspect, lines);
    d.counted(shown);
    return shown;
}

bool Display::present_image(VkImage image, VkImageView view, uint32_t width, uint32_t height, float aspect, uint32_t lines) {
    Impl& d = *impl_;
    wait_fence(d.gpu, d.done, "the window's last picture");
    const bool shown = d.show(image, view, width, height, aspect, lines);
    d.counted(shown);
    return shown;
}

Display::PresentStats Display::take_present_stats() {
    const PresentStats s = impl_->present_stats;
    impl_->present_stats = {};
    return s;
}
const FrameTimes& Display::frame_times() const { return impl_->times; }

void Display::present_again() {
    Impl& d = *impl_;
    d.counting = false;  // the pause isn't a frame time
    wait_fence(d.gpu, d.done, "the window's last picture");
    if (!d.shown_any) {  // nothing yet: black
        static const uint8_t black[4] = {0, 0, 0, 255};
        present(1, 1, black, 4.0f / 3.0f, 0);
        d.counting = false;  // The startup picture is not a game frame either.
        return;
    }
    d.show(d.last_image, d.last_view, d.last_w, d.last_h, d.last_aspect, d.last_lines);
}

Gpu& Display::gpu() { return impl_->gpu; }
void Display::set_pipeline_cache(VkPipelineCache cache) {
    impl_->pipeline_cache = cache;
    impl_->post.set_pipeline_cache(cache);
}

// An image of ours (in TRANSFER_SRC_OPTIMAL layout, nothing in flight) as RGBA8 bytes.
static std::vector<uint8_t> read_image(const Gpu& gpu, VkCommandBuffer cmd, VkFence done, const Image& image) {
    Buffer out = Buffer::host_visible(gpu, VkDeviceSize{image.width} * image.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    check(vkResetFences(gpu.device, 1, &done), "vkResetFences");
    check(vkResetCommandBuffer(cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {image.width, image.height, 1};
    vkCmdCopyImageToBuffer(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.buffer, 1, &region);
    // The copy made visible to the CPU's reads: a fence covers only the device's own accesses, so
    // without this the host could read the buffer before the copy's writes reached it (stale or
    // torn screenshots where the GPU's caches aren't the host's: tilers, Android, the Pi).
    VkMemoryBarrier2 to_host{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    to_host.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    to_host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    to_host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    to_host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &to_host;
    vkCmdPipelineBarrier2(cmd, &dep);
    check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    queue_submit(gpu, si, done);
    wait_fence(gpu, done, "the window's last picture");
    const auto* p = static_cast<const uint8_t*>(out.mapped);
    std::vector<uint8_t> pixels(p, p + out.size);
    out.destroy(gpu);
    return pixels;
}

std::vector<uint8_t> Display::read_back() {
    Impl& d = *impl_;
    if (d.window) die("read_back is for headless displays");
    wait_fence(d.gpu, d.done, "the window's last picture");
    return read_image(d.gpu, d.cmd, d.done, d.target);
}

std::vector<uint8_t> Display::capture(uint32_t& width, uint32_t& height) {
    Impl& d = *impl_;
    const VkExtent2D size = d.window ? d.extent : VkExtent2D{d.target.width, d.target.height};
    width = size.width, height = size.height;
    if (!d.shown_any || size.width == 0 || size.height == 0) return {};
    wait_fence(d.gpu, d.done, "the window's last picture");
    if (d.shot.width != size.width || d.shot.height != size.height) {
        d.shot.destroy(d.gpu);
        if (!Image::try_create(d.shot, d.gpu, size.width, size.height, kFrameFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
            say("display: no capture: not enough graphics memory");
            return {};
        }
    }
    if (!d.shot_pipelines[0]) d.build_pipelines(kFrameFormat, d.shot_pipelines);
    // The last picture again, as show() draws it, into the capture's own image.
    d.prepare(d.last_image ? d.last_view : d.frame.view, d.last_w, d.last_h, size, d.last_aspect, d.last_lines);
    check(vkResetFences(d.gpu.device, 1, &d.done), "vkResetFences");
    check(vkResetCommandBuffer(d.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(d.cmd, &bi), "vkBeginCommandBuffer");
    d.record(d.shot.image, d.shot.view, size, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.last_aspect, d.last_lines, d.last_image,
             d.look_of(d.shot_pipelines, kFrameFormat), false);
    check(vkEndCommandBuffer(d.cmd), "vkEndCommandBuffer");
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = d.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    queue_submit(d.gpu, si, d.done);
    wait_fence(d.gpu, d.done, "the window's last picture");
    return read_image(d.gpu, d.cmd, d.done, d.shot);
}

bool Display::fsr_available() const { return impl_->post.fsr_available(); }

const std::string& Display::device_name() const { return impl_->gpu.name; }

void Display::set_picture(const Picture& p) {
    impl_->colours = colours_of(p);
    [[maybe_unused]] const Picture had = std::exchange(impl_->picture, p);  // (for a desktop's full screen)
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)
    // What full screen's mode is chosen by, changed in full screen: chosen again now, not at the next F11.
    if ((had.match_refresh != p.match_refresh || had.variable_refresh != p.variable_refresh) && fullscreen())
        fullscreen_on(true, SDL_GetDisplayForWindow(impl_->window));
#endif
}
bool Display::window_geometry(int& x, int& y, uint32_t& width, uint32_t& height, bool& maximized) const {
    SDL_Window* w = impl_->window;
    if (!w) return false;
    const SDL_WindowFlags flags = SDL_GetWindowFlags(w);
    if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED)) return false;
    maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
    int px = 0, py = 0, pw = 0, ph = 0;
    if (!SDL_GetWindowPosition(w, &px, &py) || !SDL_GetWindowSize(w, &pw, &ph) || pw <= 0 || ph <= 0) return false;
    // Maximized: its place and size aren't the ones to come back to when it's restored, so only
    // the flag changes (the kept size is the restored window's, from before).
    if (!maximized) x = px, y = py, width = uint32_t(pw), height = uint32_t(ph);
    return true;
}
// The system's word on the app itself (iPadOS, Android): SDL queues none of these events, it only tells its event watches,
// as the system may stop the app the moment they return. poll looked for them in the queue, where they never came, so the
// game and its sound went on behind the home screen.
bool Display::Impl::app_event_watch(void* user, SDL_Event* event) {
    Impl& d = *static_cast<Impl*>(user);
    switch (event->type) {
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
    case SDL_EVENT_DID_ENTER_BACKGROUND:
    case SDL_EVENT_TERMINATING:
        if (std::this_thread::get_id() != d.loop_thread) break;
        rumble_phone(false, 0);  // (at once: what follows may take a second)
        // iPadOS allows no GPU work in the background, and Android takes the window's surface away: from "will enter the
        // background" (the app no longer in front: Control Centre, a call, the home screen) nothing is presented, and what
        // was submitted is let finish. The caller stops its own drawing too (in_background).
        if (!std::exchange(d.background, true)) {
            d.finish_submitted();
            say("the app is in the background: the game is paused");
            if (d.on_background) d.on_background();
        }
        break;
    case SDL_EVENT_DID_ENTER_FOREGROUND:
        if (std::this_thread::get_id() != d.loop_thread) break;
        // The window's images are made again (they may have changed size, or be out of date).
        if (std::exchange(d.background, false)) {
            d.need_rebuild = true, d.suboptimal_rebuilds = 0;
#if defined(QILIN_ANDROID)
            d.surface_stale = true;
#endif
            say("the app is in front again: the game goes on");
        }
        break;
    case SDL_EVENT_LOW_MEMORY:
        if (!d.low_memory.exchange(true)) say("the system is short of memory: it may end this app when it isn't in front");
        break;
    case SDL_EVENT_WILL_ENTER_FOREGROUND: break;
    default: return true;
    }
    // Into the queue, for poll and the menu, in its place among the others. (Not SDL_PushEvent, which would come back here.)
    if (!event->common.timestamp) event->common.timestamp = SDL_GetTicksNS();
    (void)SDL_PeepEvents(event, 1, SDL_ADDEVENT, 0, 0);
    return true;
}
// Everything submitted so far finished, two seconds at the most: vkDeviceWaitIdle has no limit, and the system ends an app
// that keeps it waiting as it leaves the front. (A device that is lost is found out by the next picture.)
void Display::Impl::finish_submitted() {
    if (!gpu.device) return;
    const VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence all = VK_NULL_HANDLE;
    if (vkCreateFence(gpu.device, &fi, nullptr, &all) != VK_SUCCESS) return;
    VkResult r = vkQueueSubmit2(gpu.queue, 0, nullptr, all);
    if (r == VK_SUCCESS && (r = vkWaitForFences(gpu.device, 1, &all, VK_TRUE, 2'000'000'000)) == VK_TIMEOUT) {
        say("the graphics card hasn't finished the last pictures in two seconds: left to it");
        return;  // (the fence too: it is still the card's)
    }
    vkDestroyFence(gpu.device, all, nullptr);
}
void Display::set_background_step(std::function<void()> step) { impl_->on_background = std::move(step); }

// Windows runs a window's move and resize in a loop of its own, inside the message pump: poll's
// SDL_PollEvent didn't return until the mouse was let go, so nothing took the game's frames, the
// GPU thread waited for the main thread and the game for the GPU thread, and the game, its
// pictures and its sound stood still for as long as the window was held. SDL ticks that loop
// (every 10 ms or so) with an expose event marked as a live resize, which an event watch sees as it
// is sent: set_live_resize's step runs then.
void Display::set_live_resize(std::function<void()> step) {
    Impl& d = *impl_;
    d.live_step = std::move(step);
    if (d.live_watch || !d.window) return;
    const SDL_EventFilter watch = [](void* user, SDL_Event* e) -> bool {
        Impl& w = *static_cast<Impl*>(user);
        if (e->type != SDL_EVENT_WINDOW_EXPOSED || e->window.data1 != 1 || !w.window || e->window.windowID != SDL_GetWindowID(w.window))
            return true;
        if (!w.live_step || w.in_live_step) return true;
        w.in_live_step = true;
        w.live_step();
        w.in_live_step = false;
        return true;
    };
    if (SDL_AddEventWatch(watch, &d)) d.live_watch = watch;
}
const Picture& Display::picture() const { return impl_->picture; }

#if defined(QILIN_IOS) || defined(QILIN_ANDROID)
bool Display::fullscreen() const { return impl_->window != nullptr; }  // the whole screen, always
#else
bool Display::fullscreen() const { return impl_->window && (SDL_GetWindowFlags(impl_->window) & SDL_WINDOW_FULLSCREEN) != 0; }
#endif
// The fullscreen mode for even frames: the desktop's (borderless) when its
// refresh is a whole multiple of the console's 59.94 Hz (or of 60) within
// half a percent (pacing.hpp), or with variable refresh; else the highest
// mode at the same size that is, if any. On display `id`.
static const SDL_DisplayMode* even_mode(SDL_DisplayID id, const Picture& p, std::string& why) {
    const SDL_DisplayMode* desk = SDL_GetDesktopDisplayMode(id);
    if (!desk || p.variable_refresh || !p.match_refresh || !p.vsync) return nullptr;
    // A desktop whose refresh the system doesn't say (SDL's 0: some Linux drivers, a remote session)
    // is left as it is: it was taken for an uneven one, and the display switched to another mode
    // with a note about "0.00 Hz".
    if (!(desk->refresh_rate > 0.0f)) return nullptr;
    const auto even = [](const SDL_DisplayMode& m) {
        return even_refresh(m.refresh_rate_numerator && m.refresh_rate_denominator
                                ? double(m.refresh_rate_numerator) / double(m.refresh_rate_denominator) : double(m.refresh_rate));
    };
    if (even(*desk)) return nullptr;
    int n = 0;
    SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(id, &n);
    const SDL_DisplayMode* best = nullptr;
    for (int i = 0; modes && i < n; ++i)
        // (At the desktop's pixel density too: a Retina desktop's 1x mode of the same size is a quarter of its pixels.)
        if (modes[i]->w == desk->w && modes[i]->h == desk->h && modes[i]->pixel_density == desk->pixel_density && even(*modes[i]) &&
            (!best || modes[i]->refresh_rate > best->refresh_rate))
            best = modes[i];
    char line[320];
    if (best)
        std::snprintf(line, sizeof line, "fullscreen at %dx%d %.2f Hz: the desktop's %.2f Hz isn't a multiple of 60 Hz (frames would be uneven)",
                      best->w, best->h, double(best->refresh_rate), double(desk->refresh_rate));
    else
        std::snprintf(line, sizeof line, "the desktop's %.2f Hz isn't a multiple of 60 Hz and the display has no mode at %dx%d that is: "
                      "frames are uneven (variable refresh, if the display has it, shows them evenly)",
                      double(desk->refresh_rate), desk->w, desk->h);
    why = line;
    static SDL_DisplayMode chosen;  // SDL keeps a pointer to the mode it's given only for the call
    if (best) chosen = *best;
    SDL_free(modes);
    return best ? &chosen : nullptr;
}

void Display::set_fullscreen(bool on) {
    if (!impl_->window) return;
#if defined(QILIN_IOS) || defined(QILIN_ANDROID)
    (void)on;
    return;  // the whole screen, always: no modes to choose
#endif
    // (In Steam's game mode over the whole screen whatever is asked: a smaller window would be blurred up to it.)
    on = on || steam_game_mode();
    fullscreen_on(on, SDL_GetDisplayForWindow(impl_->window));
}
// A mode is its display's: SDL takes the window to the display of the mode it's given.
void Display::fullscreen_on(bool on, uint32_t display) {
    std::string why;
    // (Steam's game mode has the screen itself and only pretends to change its mode.)
    const SDL_DisplayMode* mode = on && !steam_game_mode() ? even_mode(display, impl_->picture, why) : nullptr;
    impl_->mode_note = why;
    impl_->mode_display = display;
    if (const SDL_DisplayMode* desk = SDL_GetDesktopDisplayMode(display)) {
        impl_->mode_desk_w = desk->w, impl_->mode_desk_h = desk->h;
        impl_->mode_desk_hz = desk->refresh_rate, impl_->mode_desk_density = desk->pixel_density;
    }
    SDL_SetWindowFullscreenMode(impl_->window, mode);  // nullptr: borderless, at the desktop's mode
    SDL_SetWindowFullscreen(impl_->window, on);
}
const std::string& Display::mode_note() const { return impl_->mode_note; }
bool Display::take_fullscreen_changed() { return std::exchange(impl_->fullscreen_changed, false); }

std::vector<std::string> Display::monitors() const {
    std::vector<std::string> out;
    if (!impl_->window) return out;
    for (auto& display : named_displays()) out.push_back(std::move(display.second));
    return out;
}
void Display::move_to(const std::string& monitor) {
    SDL_Window* w = impl_->window;
    if (!w) return;
    const SDL_DisplayID id = display_named(monitor);
    const bool full = fullscreen();
    if (full) SDL_SetWindowFullscreen(w, false);
    // A window from a larger display made to fit the smaller one's usable area, its shape kept, as at
    // the start: centred there as it was, its title bar was above the screen's top, out of reach.
    if (SDL_Rect usable{}; !(SDL_GetWindowFlags(w) & SDL_WINDOW_MAXIMIZED) && SDL_GetDisplayUsableBounds(id, &usable) && usable.w > 0 &&
                           usable.h > 0) {
        int ww = 0, wh = 0;
        if (SDL_GetWindowSize(w, &ww, &wh) && ww > 0 && wh > 0) {
            const int room = usable.h > 240 ? usable.h - 48 : usable.h;  // (the title bar's, above the window's own size)
            const double k = std::min({1.0, double(usable.w) / double(ww), double(room) / double(wh)});
            if (k < 1.0) SDL_SetWindowSize(w, std::max(160, int(double(ww) * k)), std::max(120, int(double(wh) * k)));
        }
    }
    const int at = int(SDL_WINDOWPOS_CENTERED_DISPLAY(id));
    SDL_SetWindowPosition(w, at, at);
    // (Not the mode chosen before: that is the old display's, and would take the window back there.)
    if (full) fullscreen_on(true, id);
}

void* Display::sdl_window() const { return impl_->window; }
VkFormat Display::swap_format() const { return impl_->window ? impl_->swap_format : VK_FORMAT_UNDEFINED; }
uint32_t Display::swap_image_count() const { return static_cast<uint32_t>(impl_->swap_images.size()); }
void Display::target_size(uint32_t& width, uint32_t& height) const {
    width = impl_->window ? impl_->extent.width : impl_->target.width;
    height = impl_->window ? impl_->extent.height : impl_->target.height;
}
void Display::set_event_hook(std::function<bool(const void*)> hook) { impl_->hook = std::move(hook); }
void Display::set_pad_filter(std::function<uint32_t(uint32_t, uint32_t)> filter) { impl_->pad_filter = std::move(filter); }
void Display::set_overlay(std::function<void(VkCommandBuffer)> overlay) { impl_->overlay = std::move(overlay); }

}  // namespace qilin::host
