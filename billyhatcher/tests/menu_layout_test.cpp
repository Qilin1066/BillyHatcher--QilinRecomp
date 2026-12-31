// The settings menu's pages drawn (nowhere: no window, no graphics card) in its five languages at a
// phone's, a tablet's and a computer's size: no row wider than the window, no window past the screen's
// edge or under a phone's cutout. A failure names the size, the language and the page. Built twice:
// billyhatcher_menu_layout_phone_test has QILIN_MENU_HANDHELD, a phone's or tablet's pages.
#include "../src/menu.cpp"

#include <cstring>
#include <functional>
#include <memory>

#include <imgui_internal.h>

// The host's display, as far as the menu asks it.
namespace qilin::host {
struct Display::Impl {
    Gpu gpu;
    FrameTimes times;
    Picture picture;
    std::string note = "fullscreen at 3840x2160 120.00 Hz: the desktop's 144.00 Hz isn't a multiple of 60 Hz (frames would be uneven)";
    std::string name = "NVIDIA GeForce RTX 4070 SUPER";
};
Display::Display(const Options&) : impl_(std::make_unique<Impl>()) {
    impl_->gpu.max_anisotropy = 16;
    impl_->gpu.preferred_why = "it has no Vulkan 1.3";
}
Display::~Display() = default;
void Display::set_overlay(std::function<void(VkCommandBuffer)>) {}
void Display::set_event_hook(std::function<bool(const void*)>) {}
void Display::set_pad_filter(std::function<uint32_t(uint32_t, uint32_t)>) {}
void* Display::sdl_window() const { return nullptr; }
void Display::target_size(uint32_t& w, uint32_t& h) const { w = 1280, h = 720; }
bool Display::window_geometry(int&, int&, uint32_t&, uint32_t&, bool&) const { return false; }
Gpu& Display::gpu() { return impl_->gpu; }
VkFormat Display::swap_format() const { return VK_FORMAT_UNDEFINED; }
uint32_t Display::swap_image_count() const { return 3; }
const FrameTimes& Display::frame_times() const { return impl_->times; }
const std::string& Display::mode_note() const { return impl_->note; }
const std::string& Display::device_name() const { return impl_->name; }
uint32_t Display::buttons_for_menu() const { return 0; }
int Display::joined_pads() const { return 1; }
std::vector<Display::Controller> Display::controllers() const { return {{"a", "Xbox Wireless Controller", 1}, {"b", "DualSense Edge Wireless Controller", 2}}; }
void Display::set_player_controllers(const std::array<std::string, kPlayerPlaces>&) {}
bool Display::pad_connected(int place) const { return place == 0; }
PadState Display::pad_state(int) const { return {}; }
uint32_t Display::pad_buttons_for_menu(int) const { return 0; }
std::string Display::player_controller_name(int) const { return "Xbox Wireless Controller"; }
std::string Display::player_controller_key(int) const { return "a"; }
void Display::reset_player_order() {}
void Display::set_input_thresholds(unsigned, unsigned) {}
void Display::set_rumble_strength(unsigned) {}
void Display::try_rumble(int) {}
bool Display::focused() const { return true; }
bool Display::cursor_hidden() const { return false; }
bool Display::fsr_available() const { return true; }
std::vector<std::string> Display::monitors() const { return {"DELL U2723QE", "LG TV"}; }
void Display::move_to(const std::string&) {}
bool Display::fullscreen() const { return true; }
void Display::set_fullscreen(bool) {}
void Display::set_picture(const Picture&) {}
std::vector<uint8_t> Display::capture(uint32_t& w, uint32_t& h) { return w = h = 0, std::vector<uint8_t>{}; }
}  // namespace qilin::host

namespace billy {
namespace interp { double tick_ns() { return 1e9 / 59.94; } }  // (the game's rate, for the page's words)

// The game behind the menu.
void request_pause(bool) {}
void request_pause_at(uint32_t) {}
bool game_parked() { return true; }
uint32_t frame_count() { return 0; }
[[noreturn]] void restart_program(uint32_t) { std::exit(1); }
int64_t days_from_civil(int64_t, unsigned, unsigned) { return 0; }
void civil_from_days(int64_t, int64_t& y, unsigned& m, unsigned& d) { y = 2026, m = 12, d = 24; }
namespace interp {
bool supported() { return true; }
bool between_frames() { return true; }
bool custom() { return false; }
bool unlimited() { return false; }
}  // namespace interp

// Its memory cards: a save of its own, two files of one, another game's.
bool card_present(uint32_t slot) { return slot == 0; }
bool card_in_use() { return true; }
bool card_saving(uint64_t) { return false; }
unsigned card_finish_now() { return 0; }
std::filesystem::path card_folder(uint32_t) { return "C:/Users/Player/Saved Games/Billy Hatcher/card-a"; }
std::filesystem::path card_export_folder() { return "C:/Users/Player/Saved Games/Billy Hatcher/exported-saves"; }
std::vector<CardSave> card_saves(uint32_t slot, std::vector<std::string>* problems) {
    if (slot) return {};
    if (problems) problems->push_back("damaged.gci: it is 12 bytes, shorter than the entry");
    CardSave one{"billy.gci", "GEZE8P", "BILLY_HATCHER", "BILLY HATCHER AND THE GIANT EGG", 11, 800000000, true, CardSave::Copy::used};
    CardSave two = one;
    two.file = "billy~2.gci", two.copy = CardSave::Copy::left_out;
    return {one, two, {"other.gci", "GM4E01", "", "", 3, 700000000, false, CardSave::Copy::only}};
}
bool card_export(const std::filesystem::path&, const std::filesystem::path&, std::filesystem::path&, std::string&) { return false; }
bool card_import(uint32_t, const std::filesystem::path&, bool, std::string&, std::string&) { return false; }
bool card_delete(uint32_t, const std::filesystem::path&, std::string&) { return false; }
bool set_card_inserted(uint32_t, bool, std::string&) { return false; }

struct Screen {
    const char* name;
    float w, h;  // what the system leaves free (a phone's cutout taken off)
    float dpi;
};

struct MenuLayoutTest {
    int failures = 0, drawn = 0;

    void run(const Screen& screen, unsigned language) {
        Settings s = default_settings();
        s.menu_language = language;
        qilin::host::Display display({});
        Menu menu(display, s, "C:/Users/Player/Saved Games/Game");
        qilin::text::choose_language(language);  // (without a window the menu doesn't)
        IMGUI_CHECKVERSION();
        ::ImGui::CreateContext();
        ImGuiIO& io = ::ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.DisplaySize = ImVec2(screen.w, screen.h);
        menu.dpi_ = screen.dpi, menu.scaled_for_ = s.menu_scale;
        scale_style(screen.dpi, s.menu_scale);
        menu.open_ = menu.history_loaded_ = menu.sound_devices_loaded_ = true;
        menu.save_history_ = {{{}, "Card A: BILLY_HATCHER / 2026-12-24 18:03:22"}, {{}, "Card A: BILLY_HATCHER / 2026-12-24 17:55:01 (no longer on the card)"}};
        menu.sound_devices_ = {"Speakers (Realtek High Definition Audio)"};
        menu.note_ = "Pad paddle P1 moved here from Right stick right (player 2).";
        menu.card_note_ = "Not imported: the card has that game's save of that name already (billy.gci): export or delete it first";
        menu.about_note_ = "Copied: paste it into your report.";
        menu.restore_pending_ = menu.card_restart_offered_ = true;

        // A few frames (a window's size settles over two), then every window's.
        const auto page = [&](const char* name, const std::function<void()>& before, bool hint = false) {
            for (int frame = 0; frame < 6; ++frame) {
                io.DeltaTime = 1.0f / 60;
                ::ImGui::NewFrame();
                if (frame == 1 && before) before();
                if (hint) menu.draw_hint();
                else menu.draw_menu();
                ::ImGui::Render();
                if (auto* textures = ::ImGui::GetDrawData()->Textures)
                    for (ImTextureData* t : *textures)
                        if (t->Status != ImTextureStatus_OK) t->SetTexID(ImTextureID(1)), t->SetStatus(t->Status == ImTextureStatus_WantDestroy ? ImTextureStatus_Destroyed : ImTextureStatus_OK);
            }
            ++drawn;
            const auto fail = [&](const ImGuiWindow& w, const char* what, float is, float room) {
                std::printf("FAIL %s, %s, %s: %s %s (%.0f of %.0f)\n", screen.name, qilin::text::kLanguages[language - 1].name, name, w.Name, what, double(is), double(room));
                ++failures;
            };
            for (const ImGuiWindow* w : ::ImGui::GetCurrentContext()->Windows) {
                if (!w->Active || w->Hidden) continue;
                if (w->ContentSize.x > w->WorkRect.GetWidth() + 1) fail(*w, "has a row wider than it", w->ContentSize.x, w->WorkRect.GetWidth());
                if (w->Flags & ImGuiWindowFlags_ChildWindow || w->Size.x < 60) continue;
                if (w->Pos.x < -0.5f || w->Pos.x + w->Size.x > screen.w + 0.5f) fail(*w, "is past the screen's side", w->Pos.x + w->Size.x, screen.w);
                if (w->Pos.y < -0.5f || w->Pos.y + w->Size.y > screen.h + 0.5f) fail(*w, "is past the screen's top or foot", w->Pos.y + w->Size.y, screen.h);
            }
        };
        const auto tab = [](int index) {
            return [index] {
                auto& bars = ::ImGui::GetCurrentContext()->TabBars;
                for (int b = 0; b < bars.GetMapSize(); ++b)
                    if (auto* bar = bars.TryGetMapData(b); bar && index < bar->Tabs.Size) ::ImGui::TabBarQueueFocus(bar, &bar->Tabs[index]);
            };
        };
        // Pressed as by a click: `label` on the menu, or on page `index`.
        const auto press = [](const char* label) {
            return [label] { ::ImGui::ActivateItemByID(::ImGui::FindWindowByName("Settings")->GetID(qilin::widgets::named(label).c_str())); };
        };
        const auto press_on = [](int index, const char* label) {
            return [index, label] {
                auto& bars = ::ImGui::GetCurrentContext()->TabBars;
                for (int b = 0; b < bars.GetMapSize(); ++b)
                    if (auto* bar = bars.TryGetMapData(b); bar && index < bar->Tabs.Size)
                        ::ImGui::ActivateItemByID(ImHashStr(qilin::widgets::named(label).c_str(), 0, bar->Tabs[index].ID));
            };
        };
        const auto asked = [&](const char* what) {
            if (::ImGui::GetCurrentContext()->OpenPopupStack.Size != 1) std::printf("FAIL the question didn't open: %s\n", what), ++failures;
            ::ImGui::ClosePopupToLevel(0, false);
        };
        page("the hint", {}, true);
        menu.notify("The settings couldn't be saved to C:/Users/Player/Saved Games/Billy Hatcher/billy.ini: they last until the game closes. Change one again to retry.", 60000);
        page("a notice", {}, true);
        page("Controls", {});
        menu.capture_ = 0, menu.capture_until_ = SDL_GetTicks() + 60000;
        page("Controls, one being set", {});
        menu.capture_ = -1;
        page("Controls, back to the defaults", press_on(0, "Back to the defaults"));
        asked("the controls");
        page("Display", tab(1));
        page("Display, back to the defaults", press_on(1, "Picture back to the defaults"));
        asked("the picture");
        s.look = qilin::host::Look::crt, s.fsr = true, s.msaa = 4, s.scale = 3, s.frame_rate = FrameRate::custom, s.hud_placement = HudPlacement::custom;
        s.fsr3 = Fsr3::quality;
        page("Display, a television", {});
        menu.expand_ = true;
        page("Game, the lists open", tab(2));
        page("Quit?", press("Quit the game"));
        asked("quit");
        ::ImGui::DestroyContext();
    }

    // The menu, just opened, and its question answer the first press of a key or of a controller's button, the question
    // with its first answer, whatever opened it and whatever the mouse did before; what was held as the menu came up
    // presses nothing.
    void first_press() {
        Settings s = default_settings();
        s.menu_language = 1;
        qilin::host::Display display({});
        Menu menu(display, s, "C:/Users/Player/Saved Games/Game");
        qilin::text::choose_language(1);  // (without a window the menu doesn't)
        IMGUI_CHECKVERSION();
        ::ImGui::CreateContext();
        ImGuiIO& io = ::ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_HasGamepad;
        io.DisplaySize = ImVec2(1280, 800);
        menu.dpi_ = 1.0f, menu.scaled_for_ = s.menu_scale;
        scale_style(1.0f, s.menu_scale);
        menu.open_ = menu.history_loaded_ = menu.sound_devices_loaded_ = true;
        menu.save_history_ = {{{}, "Card A: BILLY_HATCHER / 2026-12-24 18:03:22"}, {{}, "Card A: BILLY_HATCHER / 2026-12-24 17:55:01 (no longer on the card)"}};
        menu.sound_devices_ = {"Speakers (Realtek High Definition Audio)"};
        menu.note_ = "Pad paddle P1 moved here from Right stick right (player 2).";
        menu.card_note_ = "Not imported: the card has that game's save of that name already (billy.gci): export or delete it first";
        menu.about_note_ = "Copied: paste it into your report.";
        menu.restore_pending_ = menu.card_restart_offered_ = true;

        const ImGuiContext& g = *::ImGui::GetCurrentContext();
        const auto frames = [&](int count) {
            for (; count; --count) {
                io.DeltaTime = 1.0f / 60;
                ::ImGui::NewFrame();
                menu.draw_menu();
                ::ImGui::Render();
                if (auto* textures = ::ImGui::GetDrawData()->Textures)
                    for (ImTextureData* t : *textures)
                        if (t->Status != ImTextureStatus_OK) t->SetTexID(ImTextureID(1)), t->SetStatus(t->Status == ImTextureStatus_WantDestroy ? ImTextureStatus_Destroyed : ImTextureStatus_OK);
            }
        };
        const auto tap = [&](ImGuiKey key) {
            io.AddKeyEvent(key, true), frames(2);
            io.AddKeyEvent(key, false), frames(2);
        };
        const auto click = [&](float x, float y) {
            io.AddMousePosEvent(x, y), frames(2);
            io.AddMouseButtonEvent(0, true), frames(2);
            io.AddMouseButtonEvent(0, false), frames(2);
        };
        const auto visit = [&] {  // as tick() and close() begin and end one
            menu.close_asked_ = menu.quit_ = false;
            ::ImGui::SetWindowFocus(nullptr);
            io.ClearInputKeys(), io.ClearInputMouse();
            menu.focus_next_ = true;
        };
        const char* const kWays[] = {"the mouse", "the mouse, then moved", "the mouse, then clicked beside", "a key"};
        for (const ImGuiKey press : {ImGuiKey_Enter, ImGuiKey_GamepadFaceDown}) {
            const auto fail = [&](const char* where, const char* what) { std::printf("FAIL %s, %s: %s\n", where, ::ImGui::GetKeyName(press), what), ++failures; };
            for (int way = 0; way < 4; ++way) {
                visit(), frames(4);
                const ImGuiID quit = ::ImGui::FindWindowByName("Settings")->GetID(qilin::widgets::named("Quit the game").c_str());
                if (way == 3) {
                    for (int k = 0; k < 6 && g.NavId != quit; ++k) tap(k % 3 == 2 ? ImGuiKey_UpArrow : ImGuiKey_RightArrow);
                    if (g.NavId == quit) tap(ImGuiKey_Enter);
                } else {
                    bool found = false;  // (its place on the page's first lines, from the right)
                    for (float y = 14; y < 120 && !found; y += 14)
                        for (float x = 1270; x > 300 && !found; x -= 24) io.AddMousePosEvent(x, y), frames(1), found = g.HoveredId == quit;
                    click(io.MousePos.x, io.MousePos.y);
                }
                frames(3);
                if (g.OpenPopupStack.Size != 1) {
                    fail(kWays[way], "the question isn't there");
                    continue;
                }
                if (way == 1) io.AddMousePosEvent(300, 500), frames(2), io.AddMousePosEvent(320, 510), frames(2);
                if (way == 2) {
                    const ImGuiWindow& w = *g.OpenPopupStack[0].Window;
                    click(w.Pos.x + w.Size.x / 2, w.Pos.y + 4), click(5, 795);
                }
                if (!g.NavCursorVisible) fail(kWays[way], "no answer is highlighted");
                tap(press);
                if (menu.quit_) fail(kWays[way], "the first press quits");
                if (g.OpenPopupStack.Size) fail(kWays[way], "the first press does nothing"), ::ImGui::ClosePopupToLevel(0, false);
            }
            click(640, 790);  // (no highlight, as a mouse leaves it)
            visit(), io.AddKeyEvent(press, true), frames(30);
            if (menu.close_asked_ || menu.quit_ || g.OpenPopupStack.Size) fail("held as the menu opens", "it presses something");
            io.AddKeyEvent(press, false), frames(2);
            if (!g.NavCursorVisible || !g.NavId) fail("the menu opened", "nothing is highlighted");
        }
        ++drawn;
    }
};

}  // namespace billy

int main() {
    using billy::Screen;
#if defined(QILIN_MENU_HANDHELD)
    // A 2400x1080 phone with its cutout at the left, a 4:3 tablet with its bar at the top, a small tablet.
    constexpr Screen kScreens[] = {{"phone", 2280, 1080, 2.75f}, {"tablet", 2048, 1488, 2.0f}, {"small tablet", 1280, 800, 1.33f}};
#else
    // A small window, a handheld computer, a large monitor at 150%.
    constexpr Screen kScreens[] = {{"960x720", 960, 720, 1.0f}, {"1280x800", 1280, 800, 1.0f}, {"4K", 3840, 2160, 1.5f}};
#endif
    billy::MenuLayoutTest test;
    for (const Screen& screen : kScreens)
        for (unsigned language = 1; language <= qilin::text::kLanguages.size(); ++language) test.run(screen, language);
    test.first_press();
    std::printf("%s: %d pages drawn\n", test.failures ? "FAILED" : "ok", test.drawn);
    return test.failures ? 1 : 0;
}
